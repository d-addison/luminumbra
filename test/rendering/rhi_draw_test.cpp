#include "../performance/shieldrt_gl_harness.h"
#include "core/IsolationConfig.h"
#include "pass_resource_probe.h"
#include "rendering/Camera.h"
#include "rendering/MotionFixtures.h"
#include "rendering/PassShaderLayouts.h"
#include "rendering/passes/LightingPass.h"
#include "rendering/passes/PostPass.h"
#include "rendering/passes/SkyboxPass.h"
#include "rendering/passes/SsaoPass.h"
#include "rendering/passes/TaauPass.h"
#include "rendering/rhi/gl/Resources.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <gtest/gtest.h>
#include <thread>

namespace {
using namespace Luminumbra::Rendering;
using Rhi::Gl::Resources;
constexpr int w = 8, h = 6;
constexpr int output_w = 13, output_h = 9;

// Read the attachment in its storage format. Only inspect the persistent
// pack buffer once a zero-timeout poll reports completion.
std::string capture(const std::string& label,
                    GLuint fbo,
                    int width,
                    int height,
                    GLenum format = GL_RGBA,
                    GLenum type = GL_HALF_FLOAT) {
    const int channels = format == GL_RGBA ? 4 : 1;
    const int bytes = type == GL_UNSIGNED_BYTE ? 1 : type == GL_HALF_FLOAT ? 2 : 4;
    const int size = width * height * channels * bytes;
    GLuint buffer = 0;
    glCreateBuffers(1, &buffer);
    constexpr GLbitfield flags = GL_MAP_PERSISTENT_BIT | GL_MAP_READ_BIT | GL_MAP_COHERENT_BIT;
    glNamedBufferStorage(buffer, size, nullptr, flags);
    auto* mapped = static_cast<const unsigned char*>(glMapNamedBufferRange(buffer, 0, size, flags));
    GLint previous = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, buffer);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, width, height, format, type, nullptr);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(previous));
    auto fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glFlush();
    std::string hex;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (mapped && fence && std::chrono::steady_clock::now() < until) {
        const auto status = glClientWaitSync(fence, 0, 0);
        if (status == GL_WAIT_FAILED)
            break;
        if (status == GL_TIMEOUT_EXPIRED) {
            std::this_thread::yield();
            continue;
        }
        constexpr char digits[] = "0123456789abcdef";
        for (int i = 0; i < size; ++i) {
            hex += digits[mapped[i] >> 4];
            hex += digits[mapped[i] & 15];
        }
        break;
    }
    glDeleteSync(fence);
    glDeleteBuffers(1, &buffer);
    EXPECT_EQ(glGetError(), GL_NO_ERROR) << label;
    EXPECT_EQ(hex.size(), static_cast<std::size_t>(2 * size));
    testing::Test::RecordProperty(label,
                                  std::to_string(width) + "x" + std::to_string(height) + "/" +
                                      std::to_string(format) + "/" + std::to_string(type) + "/" +
                                      hex);
    return hex;
}

class RhiDraw : public testing::Test {
protected:
    luminumbra_shieldrt::HiddenGlContext gl{"RhiDraw"};
    RenderResourceRegistry registry;
    LightingPass lighting;
    SkyboxPass sky;
    SsaoPass ao;
    TaauPass taau;
    PostPass post;
    Camera camera;
    Luminumbra::Client::ScenarioHarness::IsolationConfig isolation;
    WeatherRenderState weather;
    LightningRenderState strike;
    std::vector<glm::mat4> matrices = std::vector<glm::mat4>(4, glm::mat4(1));
    std::size_t sky_count = 0, lighting_count = 0;
    RenderContext ctx;
    GLuint quad = 0, buffer = 0, destination = 0, gbuffer = 0;
    std::array<GLuint, 6> images{};
    GLuint lit = 0, color = 0;
    std::array<float, w * h * 4> pixels{};

    void SetUp() override {
        ASSERT_TRUE(gl.ready()) << gl.error();
        RecordProperty("renderer", luminumbra_shieldrt::GlString(GL_RENDERER));
        glDisable(GL_DITHER);
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        glViewport(0, 0, w, h);
        constexpr float vertices[] = {-1, -1, 0, 0, 0, 1, -1, 0, 1, 0,
                                      -1, 1,  0, 0, 1, 1, 1,  0, 1, 1};
        glGenVertexArrays(1, &quad);
        glBindVertexArray(quad);
        glGenBuffers(1, &buffer);
        glBindBuffer(GL_ARRAY_BUFFER, buffer);
        glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), nullptr);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1,
                              2,
                              GL_FLOAT,
                              GL_FALSE,
                              5 * sizeof(float),
                              reinterpret_cast<void*>(3 * sizeof(float)));
        glBindVertexArray(0);
        lighting.init_lighting_fbo(registry, w, h);
        lit = RenderProbe::Framebuffer(lighting.lighting_fbo());
        color = RenderProbe::Name(lighting.lighting_fbo(), lighting.lighting_fbo().scene.color);
        glCreateTextures(GL_TEXTURE_2D, static_cast<GLsizei>(images.size()), images.data());
        const auto [depth, position, normal, motion, lut, preview] = images;
        glTextureStorage2D(depth, 1, GL_DEPTH_COMPONENT32F, w, h);
        glTextureStorage2D(preview, 1, GL_RGBA8, output_w, output_h);
        for (auto texture : {position, normal, motion, lut})
            glTextureStorage2D(texture, 1, GL_RGBA16F, w, h);
        std::array<float, w * h> depths{};
        std::array<glm::vec4, w * h> positions{};
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const auto i = static_cast<std::size_t>(y * w + x);
                depths[i] = x < 3 ? 0.0f : 0.7f;
                positions[i] = {
                    float(x - 4) * 0.2f, float(y - 3) * 0.2f, x == 5 ? -0.6f : -1.0f, 1};
                pixels[4 * i] = float(x) / w;
                pixels[4 * i + 1] = float(y) / h;
                pixels[4 * i + 2] = float((x + y) % 3) / 3;
                pixels[4 * i + 3] = 0.75f;
            }
        glTextureSubImage2D(depth, 0, 0, 0, w, h, GL_DEPTH_COMPONENT, GL_FLOAT, depths.data());
        glTextureSubImage2D(position, 0, 0, 0, w, h, GL_RGBA, GL_FLOAT, positions.data());
        glTextureSubImage2D(lut, 0, 0, 0, w, h, GL_RGBA, GL_FLOAT, pixels.data());
        glTextureSubImage2D(color, 0, 0, 0, w, h, GL_RGBA, GL_FLOAT, pixels.data());
        const float value[] = {0.5f, 0.5f, 0, 1};
        glClearTexImage(normal, 0, GL_RGBA, GL_FLOAT, value);
        glClearTexImage(motion, 0, GL_RGBA, GL_FLOAT, nullptr);
        glCreateFramebuffers(1, &destination);
        glNamedFramebufferTexture(destination, GL_COLOR_ATTACHMENT0, preview, 0);
        glCreateFramebuffers(1, &gbuffer);
        glNamedFramebufferTexture(gbuffer, GL_COLOR_ATTACHMENT0, position, 0);
        glNamedFramebufferTexture(gbuffer, GL_DEPTH_ATTACHMENT, depth, 0);
        ctx.registry = &registry;
        ctx.screen_width = output_w;
        ctx.screen_height = output_h;
        ctx.internal_width = w;
        ctx.internal_height = h;
        ctx.camera = &camera;
        ctx.isolation = &isolation;
        ctx.weather_state = &weather;
        ctx.lightning_state = &strike;
        ctx.skybox_draw_counter = &sky_count;
        ctx.lighting_draws = &lighting_count;
        ctx.light_space_matrices = &matrices;
        ctx.sun.direction = {0, -1, 0};
        ctx.sun.intensity = 1;
        ctx.sky_day_factor = 1;
        ctx.moon_direction = {0, 1, 0};
        ctx.gbuffer_fbo =
            RenderProbe::Resources::import_target(*ctx.registry, "gbuffer_fbo", gbuffer);
        ctx.gbuffer_position = RenderProbe::Texture(ctx, "gbuffer_position", position);
        ctx.gbuffer_normal = RenderProbe::Texture(ctx, "gbuffer_normal", normal);
        ctx.gbuffer_albedo = RenderProbe::Texture(ctx, "gbuffer_albedo", lut);
        ctx.gbuffer_material = RenderProbe::Texture(ctx, "gbuffer_material", normal);
        ctx.motion_vectors = RenderProbe::Texture(ctx, "motion_vectors", motion);
        ctx.sky_view = Resources::import_texture(registry, "sky_view_lut", lut);
        ctx.transmittance = Resources::import_texture(registry, "transmittance_lut", normal);
        Resources::import_texture(registry, "gbuffer_depth", depth);
        ctx.fullscreen = Resources::fullscreen_inputs(registry, quad);
        ctx.offscreen_active = true;
        ctx.presentation = Resources::import_target(registry, "presentation", destination);
        ctx.offscreen_w = output_w;
        ctx.offscreen_h = output_h;
        ASSERT_EQ(glGetError(), GL_NO_ERROR);
    }
    template<class F>
    void rejected(const char* pass, F execute) {
        SCOPED_TRACE(pass);
        glUseProgram(0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(2, 3, 4, 5);
        execute();
        GLint program = -1, read = -1, draw = -1;
        std::array<GLint, 4> viewport{};
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
        glGetIntegerv(GL_VIEWPORT, viewport.data());
        EXPECT_EQ(program, 0);
        EXPECT_EQ(read, 0);
        EXPECT_EQ(draw, 0);
        EXPECT_EQ(viewport, (std::array<GLint, 4>{2, 3, 4, 5}));
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
    void retire_quad() {
        ASSERT_TRUE(registry.release(ctx.fullscreen.quad));
        ASSERT_TRUE(Resources::import_geometry(registry, "screen_quad", quad));
        ASSERT_FALSE(registry.valid(ctx.fullscreen.quad));
    }
    void TearDown() override {
        if (!gl.ready())
            return;
        post.destroy(registry);
        taau.destroy(registry);
        ao.destroy_ssao(registry);
        sky.destroy_geometry();
        lighting.destroy_lighting_fbo(registry);
        lighting.destroy_environment_brdf(registry);
        glDeleteFramebuffers(1, &destination);
        glDeleteFramebuffers(1, &gbuffer);
        glDeleteTextures(static_cast<GLsizei>(images.size()), images.data());
        glDeleteVertexArrays(1, &quad);
        glDeleteBuffers(1, &buffer);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
};

TEST_F(RhiDraw, PresentationAndLookLut) {
    post.init(LUMINUMBRA_SOURCE_ROOT, registry);
    glEnable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
    glEnable(GL_CULL_FACE);
    post.execute(ctx, ctx.presentation, false);
    const auto scaled =
        capture("scaled", destination, output_w, output_h, GL_RGBA, GL_UNSIGNED_BYTE);
    EXPECT_NE(scaled, std::string(scaled.size(), '0'));
    post.execute(ctx, ctx.presentation, true);
    const auto identity =
        capture("identity", destination, output_w, output_h, GL_RGBA, GL_UNSIGNED_BYTE);
    const float replacement[] = {0.8f, 0.1f, 0.3f, 1};
    glClearTexImage(Resources::name(registry, post.lut()), 0, GL_RGBA, GL_FLOAT, replacement);
    post.execute(ctx, ctx.presentation, true);
    EXPECT_NE(identity,
              capture("graded", destination, output_w, output_h, GL_RGBA, GL_UNSIGNED_BYTE));
    EXPECT_TRUE(glIsEnabled(GL_DEPTH_TEST));
    EXPECT_TRUE(glIsEnabled(GL_BLEND));
    EXPECT_TRUE(glIsEnabled(GL_CULL_FACE));
    ctx.offscreen_active = false;
    ctx.presentation = {};
    ctx.screen_width = w;
    ctx.screen_height = h;
    post.execute(ctx, ctx.presentation, false);
    const auto screen = capture("screen", 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE);
    EXPECT_NE(screen, std::string(screen.size(), '0'));
}

TEST_F(RhiDraw, OcclusionAndBlur) {
    ao.init_shaders(LUMINUMBRA_SOURCE_ROOT);
    ao.init_ssao(registry, w, h);
    ctx.occlusion = ao.ssao().targets;
    for (int quality : {0, 1, 2, 3}) {
        ctx.ssao_quality = quality;
        ctx.set_gbuffer_depth_contract(quality == 2, camera.GetProjectionMatrix(w, h), {});
        ao.execute_ssao(ctx);
        const auto& data = ao.ssao();
        const auto raw = capture("ao" + std::to_string(quality),
                                 quality == 3 ? RenderProbe::Name(data, data.targets.half_target)
                                              : RenderProbe::Name(data, data.targets.raw_target),
                                 quality == 3 ? w / 2 : w,
                                 quality == 3 ? h / 2 : h,
                                 GL_RED);
        EXPECT_NE(raw, std::string(raw.size(), '0'));
        ao.execute_blur(ctx);
        const auto blur = capture("blur" + std::to_string(quality),
                                  RenderProbe::Name(data, data.targets.blur_target),
                                  w,
                                  h,
                                  GL_RED);
        EXPECT_NE(blur, std::string(blur.size(), '0'));
    }
}

TEST_F(RhiDraw, TemporalHistoryAndReset) {
    taau.init_shader(LUMINUMBRA_SOURCE_ROOT);
    taau.init(registry, output_w, output_h);
    const std::array histories{Rhi::Gl::Resources::texture_name(registry, "taau_history_0"),
                               Rhi::Gl::Resources::texture_name(registry, "taau_history_1")};
    for (const auto history : histories)
        glClearTexImage(history, 0, GL_RGBA, GL_FLOAT, nullptr);
    auto resolve = [&](const std::string& label) {
        taau.execute(ctx);
        EXPECT_TRUE(taau.history_valid());
        const auto state = taau.history_state();
        EXPECT_TRUE(state.write_index == 0 || state.write_index == 1);
        const auto resolved = state.write_index == 0 ? 1u : 0u;
        glNamedFramebufferTexture(destination, GL_COLOR_ATTACHMENT0, histories[resolved], 0);
        capture(label + "History", destination, output_w, output_h);
        return capture(label, lit, w, h);
    };
    const auto first = resolve("first");
    std::reverse(pixels.begin(), pixels.end());
    glTextureSubImage2D(color, 0, 0, 0, w, h, GL_RGBA, GL_FLOAT, pixels.data());
    const auto accumulated = resolve("accumulated");
    glTextureSubImage2D(color, 0, 0, 0, w, h, GL_RGBA, GL_FLOAT, pixels.data());
    taau.invalidate_history();
    ASSERT_FALSE(taau.history_valid());
    EXPECT_NE(accumulated, resolve("reset"));
    EXPECT_NE(first, accumulated);
}

TEST_F(RhiDraw, MovingOccluderMatchesReferenceMaskAndInvalidatedPlanesStayUnbound) {
    taau.init_shader(LUMINUMBRA_SOURCE_ROOT);
    taau.init(registry, w, h);
    ctx.screen_width = w;
    ctx.screen_height = h;
    auto script = Motion::MakeScript({"occluder", Motion::Scene::Occluder});
    // The camera moves back. Raw current and previous depths no longer match.
    for (auto& layer : script[1].layers)
        layer.depth /= 2;
    script[1].previous_clip[2][2] = 2.0f;
    const auto frames = Motion::Rasterize(script);
    std::array<float, w * h> depths{};
    std::array<glm::vec2, w * h> vectors{};
    // Crop around the occluder's trailing edge, flipping top-down rows for GL.
    const auto sample = [&](std::size_t frame, int x, int y) -> const Motion::Pixel& {
        const auto& reference = frames[frame];
        return reference.pixels.at(reference.index({8 + x, 4 + h - 1 - y}));
    };
    for (std::size_t frame = 0; frame < 2; ++frame) {
        ctx.prev_view_proj = frames[frame].previous_clip;
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const auto i = static_cast<std::size_t>(y * w + x);
                const auto& pixel = sample(frame, x, y);
                depths[i] = static_cast<float>(pixel.depth) / 255.0f;
                vectors[i] = pixel.motion;
                // The checkerboard admits the previous grey through every
                // neighbourhood clamp. Only rejection leaves a pixel unchanged.
                const float checker = (x + y) % 2 == 0 ? 0.25f : 0.75f;
                const float value = frame == 0 ? 0.5f : checker;
                pixels[4 * i] = pixels[4 * i + 1] = pixels[4 * i + 2] = value;
            }
        }
        glTextureSubImage2D(images[0], 0, 0, 0, w, h, GL_DEPTH_COMPONENT, GL_FLOAT, depths.data());
        glTextureSubImage2D(images[3], 0, 0, 0, w, h, GL_RG, GL_FLOAT, vectors.data());
        glTextureSubImage2D(color, 0, 0, 0, w, h, GL_RGBA, GL_FLOAT, pixels.data());
        taau.execute(ctx);
        ASSERT_TRUE(taau.history_valid());
        std::array<float, w * h * 4> actual{};
        glGetTextureImage(
            color, 0, GL_RGBA, GL_FLOAT, static_cast<GLsizei>(sizeof(actual)), actual.data());
        int rejected_count = 0;
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const auto i = static_cast<std::size_t>(y * w + x) * 4;
                // Allow half-float rounding, well below the smallest blend.
                const bool unchanged = std::abs(actual[i] - pixels[i]) < 0.001f;
                EXPECT_EQ(unchanged, sample(frame, x, y).disoccluded)
                    << frame << " at " << x << "," << y;
                if (unchanged)
                    ++rejected_count;
            }
        }
        EXPECT_EQ(rejected_count, frame == 0 ? w * h : 8);
    }

    ctx.prev_view_proj = glm::mat4(1.0f);
    ASSERT_TRUE(taau.prepare_replay(registry));
    for (const auto plane : {HistoryResource::Depth, HistoryResource::Color}) {
        const auto frozen = taau.history_state();
        taau.execute(ctx);
        ASSERT_TRUE(taau.history_valid());
        taau.invalidate_history(plane, HistoryReset::Reuse);
        EXPECT_FALSE(taau.history_valid());
        EXPECT_EQ(taau.history_state().color.has_value(), plane != HistoryResource::Color);
        EXPECT_EQ(taau.history_state().depth.has_value(), plane != HistoryResource::Depth);
        rejected("stale frozen input", [&] { taau.execute(ctx, &frozen); });
        taau.execute(ctx);
        ASSERT_TRUE(taau.history_valid());
        GLint bound_color = 0, bound_depth = 0;
        glGetIntegeri_v(GL_TEXTURE_BINDING_2D, 1, &bound_color);
        glGetIntegeri_v(GL_TEXTURE_BINDING_2D, 4, &bound_depth);
        EXPECT_EQ(static_cast<GLuint>(bound_color), color);
        EXPECT_EQ(static_cast<GLuint>(bound_depth), images[0]);
    }
    const auto* output = taau.history_state().write_index == 0 ? "taau_depth_0" : "taau_depth_1";
    ASSERT_TRUE(registry.release(registry.texture(output)));
    rejected("retired depth output", [&] { taau.execute(ctx); });
    EXPECT_FALSE(taau.history_valid());
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(RhiDraw, LightingDepthDomeAndOverlays) {
    lighting.init_shader(LUMINUMBRA_SOURCE_ROOT);
    lighting.init_environment_brdf(registry);
    sky.init_shader(LUMINUMBRA_SOURCE_ROOT);
    sky.init_geometry(&registry);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_GREATER);
    lighting.execute(ctx, true);
    ASSERT_TRUE(lighting.depth_copied_from_gbuffer());
    ASSERT_EQ(lighting_count, 1u);
    EXPECT_EQ(capture("sourceDepth", gbuffer, w, h, GL_DEPTH_COMPONENT, GL_FLOAT),
              capture("copiedDepth", lit, w, h, GL_DEPTH_COMPONENT, GL_FLOAT));
    const auto base = capture("lighting", lit, w, h);
    glBindFramebuffer(GL_FRAMEBUFFER, lit);
    sky.execute(ctx, camera, false);
    const auto analytic = capture("analytic", lit, w, h);
    EXPECT_NE(base, analytic);
    ctx.sky_lut_ready = true;
    sky.execute(ctx, camera, false);
    const auto dome = capture("domeLut", lit, w, h);
    EXPECT_NE(analytic, dome);
    EXPECT_EQ(sky_count, 2u);
    // Simulate coverage in one of the cleared-depth columns. Fullscreen
    // overlays must keep both the mark and the uncovered dome next to it.
    const glm::vec4 water(.1f, .2f, .3f, .125f);
    glTextureSubImage2D(color, 0, 0, 0, 1, 1, GL_RGBA, GL_FLOAT, &water.x);
    const auto check_coverage = [&] {
        std::array<glm::vec4, 2> pair{};
        glGetTextureSubImage(
            color, 0, 0, 0, 0, 2, 1, 1, GL_RGBA, GL_FLOAT, sizeof(pair), pair.data());
        EXPECT_FLOAT_EQ(pair[0].a, water.a);
        EXPECT_FLOAT_EQ(pair[1].a, 1);
    };
    const auto marked = capture("marked", lit, w, h);
    lighting.copy_lighting_color_to_opaque_texture(ctx);
    ctx.weather_type = WeatherType::Fog;
    ctx.weather_intensity = 0.85f;
    sky.execute_weather_overlay(ctx, camera);
    const auto fog = capture("weather", lit, w, h);
    EXPECT_NE(fog, marked);
    check_coverage();
    strike.active = true;
    strike.pulse_intensity = 0.9f;
    strike.ground_flash = 1.0f;
    // Centre the impact on the unlit pixel at column 4, row 3 of the 8x6 target, so the
    // overlay's own footprint, not a rounding difference in a sky pixel, separates the captures.
    strike.ground_ndc = {0.125f, 1.0f / 6.0f};
    lighting.execute_lightning_overlay(ctx);
    EXPECT_NE(fog, capture("strike", lit, w, h));
    check_coverage();
}

TEST_F(RhiDraw, RetiredBindings) {
    post.init(LUMINUMBRA_SOURCE_ROOT, registry);
    taau.init_shader(LUMINUMBRA_SOURCE_ROOT);
    taau.init(registry, output_w, output_h);
    ao.init_shaders(LUMINUMBRA_SOURCE_ROOT);
    ao.init_ssao(registry, w, h);
    ctx.occlusion = ao.ssao().targets;
    lighting.init_shader(LUMINUMBRA_SOURCE_ROOT);
    lighting.init_environment_brdf(registry);
    sky.init_shader(LUMINUMBRA_SOURCE_ROOT);
    sky.init_geometry(&registry);

    const auto scene = ctx.fullscreen.scene.target;
    ctx.fullscreen.scene.target = Resources::import_target(registry, "present_source", lit);
    ASSERT_TRUE(registry.release(ctx.fullscreen.scene.target));
    ASSERT_TRUE(Resources::import_target(registry, "present_source", lit));
    rejected("presentation", [&] { post.execute(ctx, ctx.presentation, false); });
    ctx.fullscreen.scene.target = scene;
    const auto presentation = Resources::import_target(registry, "presentation", destination);
    ASSERT_TRUE(registry.release(presentation));
    ASSERT_TRUE(Resources::import_target(registry, "presentation", destination));
    rejected("retired preview", [&] { post.execute(ctx, presentation, false); });
    rejected("retired graded preview", [&] { post.execute(ctx, presentation, true); });
    ctx.presentation = registry.fbo("presentation");
    ctx.sky_lut_ready = true;
    ASSERT_TRUE(registry.release(ctx.sky_view));
    ASSERT_TRUE(Resources::import_texture(registry, "sky_view_lut", images[4]));
    rejected("dome LUT", [&] { sky.execute(ctx, camera, false); });
    EXPECT_EQ(sky_count, 0u);
    ctx.sky_view = registry.texture("sky_view_lut");
    ctx.sky_lut_ready = false;
    retire_quad();
    rejected("post", [&] { post.execute(ctx, ctx.presentation, true); });
    rejected("occlusion", [&] { ao.execute_ssao(ctx); });
    rejected("blur", [&] { ao.execute_blur(ctx); });
    rejected("resolve", [&] { taau.execute(ctx); });
    EXPECT_FALSE(taau.history_valid());
    rejected("lighting", [&] { lighting.execute(ctx, true); });
    EXPECT_FALSE(lighting.depth_copied_from_gbuffer());
    EXPECT_EQ(lighting_count, 0u);
    ctx.weather_type = WeatherType::Fog;
    ctx.weather_intensity = 0.85f;
    rejected("weather", [&] { sky.execute_weather_overlay(ctx, camera); });
    strike.active = true;
    strike.pulse_intensity = 0.9f;
    strike.ground_flash = 1.0f;
    rejected("lightning", [&] { lighting.execute_lightning_overlay(ctx); });

    ctx.fullscreen = Resources::fullscreen_inputs(registry, quad);
    ASSERT_TRUE(registry.release(post.lut()));
    rejected("look LUT", [&] { post.execute(ctx, registry.fbo("presentation"), true); });
    ASSERT_TRUE(registry.release(registry.texture("taau_history_0")));
    rejected("resolve output", [&] { taau.execute(ctx); });
    EXPECT_FALSE(taau.history_valid());
}

TEST_F(RhiDraw, ReducedCloudComposite) {
    const std::filesystem::path root = LUMINUMBRA_SOURCE_ROOT;
    Shader shader((root / "res/shaders/ssao.vert").string().c_str(),
                  (root / "res/shaders/cloud_composite.frag").string().c_str());
    ASSERT_TRUE(shader.IsValid());
    sky.init_shader(root);
    sky.init_geometry(&registry);
    glEnable(GL_CULL_FACE);
    glEnable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
    GLuint reduced = 0;
    glCreateTextures(GL_TEXTURE_2D, 1, &reduced);
    glTextureStorage2D(reduced, 1, GL_RGBA16F, w / 2, h / 2);
    glNamedFramebufferTexture(destination, GL_COLOR_ATTACHMENT0, reduced, 0);
    ASSERT_TRUE(shader.ValidateLayout(*FindPassExpectedLayout("cloud_composite")));
    const auto target = Resources::import_target(registry, "reduced", destination);
    const auto clouds = Resources::import_texture(registry, "cloud", reduced);
    sky.execute(
        ctx,
        camera,
        false,
        {.cull_enabled = true, .target = target, .extent = {w / 2, h / 2}, .reduced = true});
    SkyboxPass::composite(ctx, shader, clouds);
    EXPECT_EQ(sky_count, 1u);
    EXPECT_TRUE(glIsEnabled(GL_CULL_FACE));
    EXPECT_TRUE(glIsEnabled(GL_DEPTH_TEST));
    EXPECT_TRUE(glIsEnabled(GL_BLEND));
    capture("reduced", destination, w / 2, h / 2);
    capture("composite", lit, w, h);
    ASSERT_TRUE(registry.release(clouds));
    ASSERT_TRUE(Resources::import_texture(registry, "cloud", reduced));
    rejected("cloud composite", [&] { SkyboxPass::composite(ctx, shader, clouds); });
    glDeleteTextures(1, &reduced);
}
} // namespace
