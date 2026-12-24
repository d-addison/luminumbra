#include "../performance/shieldrt_gl_harness.h"
#include "pass_resource_probe.h"
#include "rendering/Camera.h"
#include "rendering/GhostingMetrics.h"
#include "rendering/passes/GlassOitPass.h"
#include "rendering/passes/TaauPass.h"
#include "rendering/rhi/DrawResources.h"
#include "rendering/rhi/gl/Resources.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <vector>

namespace {
using namespace Luminumbra::Rendering;
using Rhi::Gl::Resources;

constexpr int width = 40;
constexpr int height = 24;
constexpr Rhi::Extent extent{width, height};
constexpr std::size_t count = width * height;
using Plane = std::array<float, count>;
using Bytes = std::array<std::uint8_t, count>;

std::size_t bottom_up(std::size_t index) {
    return (height - 1 - index / width) * width + index % width;
}

class GlassMotion : public testing::Test {
protected:
    luminumbra_shieldrt::HiddenGlContext gl{"glass-over-moving-object"};
    RenderResourceRegistry registry;
    GlassOitPass glass;
    TaauPass temporal;
    Camera camera{glm::vec3(0, 0, 100)};
    RenderContext ctx;
    std::vector<GlassPaneItem> panes{1};
    std::array<GLuint, 2> arrays{}, buffers{};
    GLuint color = 0, motion = 0, depth = 0;

    void SetUp() override {
        ASSERT_TRUE(gl.ready()) << gl.error();
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        glGenVertexArrays(2, arrays.data());
        glGenBuffers(2, buffers.data());
        const auto geometry = [&](std::size_t slot, const auto& vertices, GLsizei stride) {
            glBindVertexArray(arrays[slot]);
            glBindBuffer(GL_ARRAY_BUFFER, buffers[slot]);
            glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices.data(), GL_STATIC_DRAW);
            glEnableVertexAttribArray(0);
            glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, nullptr);
        };
        constexpr auto pane =
            std::to_array<float>({-1, -1, 0, 1, -1, 0, 1, 1, 0, -1, -1, 0, 1, 1, 0, -1, 1, 0});
        constexpr auto quad =
            std::to_array<float>({-1, -1, 0, 0, 0, 1, -1, 0, 1, 0, -1, 1, 0, 0, 1, 1, 1, 0, 1, 1});
        geometry(0, pane, 3 * sizeof(float));
        geometry(1, quad, 5 * sizeof(float));
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1,
                              2,
                              GL_FLOAT,
                              GL_FALSE,
                              5 * sizeof(float),
                              reinterpret_cast<void*>(3 * sizeof(float)));
        glBindVertexArray(0);

        const auto image = [&](const char* key, Rhi::ColorFormat format) {
            const auto handle =
                Rhi::create_color(registry, key, extent, format, Rhi::Sampling::NearestRepeat, key);
            return Resources::name(registry, handle);
        };
        color = image("lighting_color", Rhi::ColorFormat::RGBA16);
        motion = image("gbuffer_motion", Rhi::ColorFormat::RG16);
        TextureDesc depth_desc;
        depth_desc.width = width;
        depth_desc.height = height;
        depth_desc.format = Rhi::StorageFormat::Depth32F;
        depth_desc.min_filter = depth_desc.mag_filter = Rhi::SamplerFilter::Nearest;
        depth = Resources::name(registry, registry.create_texture("gbuffer_depth", depth_desc));
        const auto snapshot = image("lighting_opaque_color", Rhi::ColorFormat::RGBA16);
        ASSERT_TRUE(color && motion && depth && snapshot);
        ASSERT_TRUE(Rhi::create_depth(registry, "lighting_depth", extent, "lighting.depth"));
        ASSERT_TRUE(Rhi::create_color_target(
            registry, "lighting_fbo", "lighting_color", "lighting", "lighting_depth"));
        const float clear = 0;
        glClearNamedFramebufferfv(
            Resources::target_name(registry, "lighting_fbo"), GL_DEPTH, 0, &clear);
        // A uniform transmission source minus the normal-incidence Fresnel term
        // gives the scripted pane radiance independently of the stripe pattern.
        const glm::vec4 tint(96.0f / 255.0f - 0.04f * 0.35f);
        glClearTexImage(snapshot, 0, GL_RGBA, GL_FLOAT, &tint.x);

        ctx.screen_width = width;
        ctx.screen_height = height;
        ctx.registry = &registry;
        ctx.camera = &camera;
        ctx.prev_view_proj = glm::mat4(1.0f);
        ctx.fullscreen = Resources::fullscreen_inputs(registry, arrays[1]);
        ctx.motion_vectors = RenderProbe::Texture(ctx, "motion_vectors", motion);
        panes.front().opacity = 0.5f;
        panes.front().model[0][0] = 18.0f / width;
        panes.front().model[1][1] = 16.0f / height;
        panes.front().model[3] = glm::vec4(-2.0f / width, 0, 0.75f, 1);
        temporal.init_shader(LUMINUMBRA_SOURCE_ROOT);
        temporal.init(registry, width, height);
        ASSERT_TRUE(glass.prewarm(ctx, LUMINUMBRA_SOURCE_ROOT));
        ASSERT_EQ(glGetError(), GL_NO_ERROR);
    }

    void TearDown() override {
        if (!gl.ready())
            return;
        glass.destroy();
        temporal.destroy(registry);
        registry.destroy_all_owned();
        glDeleteBuffers(2, buffers.data());
        glDeleteVertexArrays(2, arrays.data());
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }

    Bytes mask(Rhi::TextureHandle handle) const {
        const auto name = Resources::name(registry, handle);
        GLint format = 0;
        glGetTextureLevelParameteriv(name, 0, GL_TEXTURE_INTERNAL_FORMAT, &format);
        EXPECT_EQ(format, GL_R8);
        Bytes result{};
        glGetTextureImage(name, 0, GL_RED, GL_UNSIGNED_BYTE, sizeof(result), result.data());
        return result;
    }

    void render(const Motion::Reference& opaque, bool enabled, Motion::LumaSequence& output) {
        ctx.temporal_resolve = true;
        for (std::size_t frame = 0; frame < opaque.size(); ++frame) {
            SCOPED_TRACE(frame);
            const auto& source = opaque[frame];
            if (source.reset)
                temporal.invalidate_history(*source.reset);
            ASSERT_EQ(source.pixels.size(), count);
            Plane luma{}, z{};
            std::array<float, count * 2> vectors{};
            for (std::size_t i = 0; i < count; ++i) {
                const auto& pixel = source.pixels[i];
                const auto j = bottom_up(i);
                luma[j] = static_cast<float>(pixel.luma) / 255;
                z[j] = static_cast<float>(pixel.depth) / 255;
                vectors[j * 2] = pixel.motion.x;
                vectors[j * 2 + 1] = pixel.motion.y;
            }
            glTextureSubImage2D(color, 0, 0, 0, width, height, GL_RED, GL_FLOAT, luma.data());
            glTextureSubImage2D(
                depth, 0, 0, 0, width, height, GL_DEPTH_COMPONENT, GL_FLOAT, z.data());
            glTextureSubImage2D(motion, 0, 0, 0, width, height, GL_RG, GL_FLOAT, vectors.data());
            const auto masks = Rhi::prepare_transparency_masks(registry, extent, false);
            ASSERT_TRUE(masks);
            ctx.transparency = enabled ? masks : Rhi::TransparencyMasks{};
            const GlassOitPassInput input{
                &panes, RenderProbe::Pane(registry, arrays.front()), LUMINUMBRA_SOURCE_ROOT};
            glass.execute_accum(ctx, input);
            ASSERT_TRUE(glass.accumulated());
            glass.execute_resolve(ctx, input);
            ctx.transparency = masks;
            const auto before = temporal.history_state();
            temporal.execute(ctx);
            ASSERT_TRUE(temporal.history_valid());
            ASSERT_NE(temporal.history_state().write_index, before.write_index);

            Bytes result{};
            glGetTextureImage(color, 0, GL_RED, GL_UNSIGNED_BYTE, sizeof(result), result.data());
            for (std::size_t i = 0; i < count; ++i)
                output[frame].push_back(result[bottom_up(i)]);
            if (enabled) {
                const auto composition = mask(ctx.transparency.composition);
                const auto reactive = mask(ctx.transparency.reactive);
                const auto rejected = mask(ctx.transparency.disocclusion);
                glGetTextureImage(motion, 0, GL_RG, GL_FLOAT, sizeof(vectors), vectors.data());
                Plane retained{};
                glGetTextureImage(
                    depth, 0, GL_DEPTH_COMPONENT, GL_FLOAT, sizeof(retained), retained.data());
                for (std::size_t i = 0; i < count; ++i) {
                    const auto j = bottom_up(i);
                    const auto& pixel = source.pixels[i];
                    const bool covered =
                        i % width >= 10 && i % width < 28 && i / width >= 4 && i / width < 20;
                    ASSERT_EQ(composition[j], covered ? 128 : 0) << i;
                    ASSERT_EQ(reactive[j], composition[j]) << i;
                    ASSERT_NEAR(retained[j], z[j], 0.0005f);
                    const auto dx = vectors[j * 2];
                    ASSERT_NEAR(dx, pixel.motion.x, pixel.motion.x == 0 ? 0 : 0.0625f);
                    ASSERT_EQ(vectors[j * 2 + 1], 0);
                    const auto prior =
                        static_cast<int>(i % width) + static_cast<int>(pixel.motion.x);
                    const bool crossed =
                        covered != (prior >= 10 && prior < 28 && i / width >= 4 && i / width < 20);
                    const bool invalid = pixel.depth == 0 || pixel.disoccluded || crossed;
                    ASSERT_EQ(rejected[j], invalid ? 255 : 0) << i;
                }
            }
            ASSERT_EQ(glGetError(), GL_NO_ERROR);
        }
    }
};

TEST_F(GlassMotion, GlassOverMovingObject) {
    auto script = Motion::MakeScript({"glass", Motion::Scene::Glass});
    const auto truth = Motion::Rasterize(script);
    for (auto& frame : script) {
        ASSERT_EQ(frame.layers.size(), 2u);
        ASSERT_EQ(frame.layers.back().material, Motion::Material::Glass);
        frame.layers.pop_back();
    }
    const auto opaque = Motion::Rasterize(script);
    constexpr Motion::GhostingMetrics limits{.trail_px = 0, .max_error = 2};
    Motion::LumaSequence capture, control;
    ASSERT_NO_FATAL_FAILURE(render(opaque, true, capture));
    const auto measured = Motion::MeasureGhosting(truth, capture);
    ASSERT_TRUE(measured);
    if (!measured) {
        return;
    }
    EXPECT_LE(measured->max_error, limits.max_error);
    EXPECT_LE(measured->trail_px, limits.trail_px);

    // Withhold only the glass outputs. The same TAAU clamp and opaque depth
    // rejection still run, but crossings of the pane edge are now invisible.
    ASSERT_NO_FATAL_FAILURE(render(opaque, false, control));
    const auto disabled = Motion::MeasureGhosting(truth, control);
    ASSERT_TRUE(disabled);
    if (!disabled) {
        return;
    }
    EXPECT_FALSE(disabled->within(limits));
    RecordProperty("max_error", measured->max_error);
    RecordProperty("trail_px", measured->trail_px);
    RecordProperty("disabled_max_error", disabled->max_error);
    RecordProperty("disabled_trail_px", disabled->trail_px);
}

TEST_F(GlassMotion, StableWeightAndRejectionAtOpaqueDepthEdges) {
    ctx.temporal_resolve = true;
    constexpr std::size_t center = 12 * width + 20;
    const auto sample =
        [&](float level, float surface, float velocity, int rejection, bool edge = false) {
            Plane pixels{};
            pixels.fill(0.7f);
            pixels[center] = level;
            glTextureSubImage2D(color, 0, 0, 0, width, height, GL_RED, GL_FLOAT, pixels.data());
            glClearTexImage(depth, 0, GL_DEPTH_COMPONENT, GL_FLOAT, &surface);
            if (edge) {
                const float adjacent = 0.8f;
                glTextureSubImage2D(
                    depth, 0, 21, 12, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &adjacent);
            }
            const auto vector = std::to_array<float>({velocity, 0.0f});
            glClearTexImage(motion, 0, GL_RG, GL_FLOAT, vector.data());
            ctx.transparency = Rhi::prepare_transparency_masks(registry, extent, false);
            EXPECT_TRUE(ctx.transparency);
            const GlassOitPassInput input{
                &panes, RenderProbe::Pane(registry, arrays.front()), LUMINUMBRA_SOURCE_ROOT};
            glass.execute_accum(ctx, input);
            EXPECT_TRUE(glass.accumulated());
            glass.execute_resolve(ctx, input);
            temporal.execute(ctx);
            EXPECT_TRUE(temporal.history_valid());
            EXPECT_EQ(mask(ctx.transparency.disocclusion)[center], rejection);
            glGetTextureImage(color, 0, GL_RED, GL_FLOAT, sizeof(pixels), pixels.data());
            return pixels[center];
        };
    const float pane = 96.0f / 255;
    const float current = (0.4f + pane) / 2;
    EXPECT_NEAR(sample(0.5f, 0.4f, 0, 255), (0.5f + pane) / 2, 0.001f);
    EXPECT_NEAR(sample(0.4f, 0.4f, 0, 0), current + 0.05f * 127 / 510, 0.001f);
    EXPECT_NEAR(sample(0.38f, 0.2f, 0, 255), current - 0.01f, 0.001f);
    EXPECT_NEAR(sample(0.4f, 0.2f, static_cast<float>(width), 255), current, 0.001f);
    // A camera change halves the raw depth without breaking correspondence.
    // Both the signed coverage metadata and the depth bank must reproject.
    ctx.prev_view_proj[2][2] = 2.0f;
    EXPECT_NEAR(sample(0.3f, 0.1f, 0, 0), current - 0.05f + 0.05f * 127 / 510, 0.001f);
    ctx.prev_view_proj = glm::mat4(1.0f);
    temporal.invalidate_history(HistoryReset::Teleport);
    EXPECT_NEAR(sample(0.5f, 0.2f, 0, 255), (0.5f + pane) / 2, 0.001f);

    panes.push_back(panes.front());
    EXPECT_NEAR(sample(0.4f, 0.2f, 0, 0), 0.1f + 0.75f * pane, 0.001f);
    EXPECT_EQ(mask(ctx.transparency.reactive)[center], 255);
    EXPECT_NEAR(mask(ctx.transparency.composition)[center], 191, 1);
    sample(0.4f, 0.2f, 0, 0);
    EXPECT_EQ(mask(ctx.transparency.reactive)[center], 255);

    panes.resize(1);
    panes.front().model[3][0] += 4.0f / width;
    sample(0.4f, 0.2f, 0, 0);
    EXPECT_EQ(mask(ctx.transparency.reactive)[center], 255);
    sample(0.4f, 0.2f, 0, 0);
    EXPECT_EQ(mask(ctx.transparency.reactive)[center], 128);

    // Even an otherwise stable single pane loses correspondence when its
    // refracted lookup crosses the one-pixel tolerance.
    panes.front().model[2][0] = 0.25f;
    sample(0.4f, 0.2f, 0, 0);
    sample(0.4f, 0.2f, 0, 0);
    EXPECT_EQ(mask(ctx.transparency.reactive)[center], 255);
    // A subpixel offset remains usable until the bilinear footprint straddles depth.
    panes.front().model[2][0] = 0.03f;
    sample(0.4f, 0.2f, 0, 0);
    sample(0.4f, 0.2f, 0, 0);
    EXPECT_EQ(mask(ctx.transparency.reactive)[center], 128);
    sample(0.4f, 0.2f, 0, 0, true);
    EXPECT_EQ(mask(ctx.transparency.reactive)[center], 255);
    const auto cleared = Rhi::prepare_transparency_masks(registry, extent, false);
    EXPECT_EQ(mask(cleared.reactive)[center], 0);
    EXPECT_EQ(mask(cleared.composition)[center], 0);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}
} // namespace
