#include "../performance/shieldrt_gl_harness.h"
#include "core/IsolationConfig.h"
#include "core/PresentationClock.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "pass_resource_probe.h"
#include "rendering/Camera.h"
#include "rendering/DiagnosticDrawTable.h"
#include "rendering/GBufferTargets.h"
#include "rendering/RenderPipeline.h"
#include "rendering/RenderResourceRegistry.h"
#include "rendering/Shader.h"
#include "rendering/passes/GBufferPass.h"
#include "rendering/passes/LightingPass.h"
#include "rendering/passes/WaterPass.h"
#include "rendering/rhi/DrawResources.h"
#include "rendering/rhi/ReadPixels.h"
#include "rendering/rhi/gl/Resources.h"
#include "rhi_migration_capture.h"

#include <algorithm>
#include <array>
#include <limits>
#include <utility>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
using TestSupport::MigrationCapture;

GLint state(GLenum key) {
    GLint value = 0;
    glGetIntegerv(key, &value);
    return value;
}

template<class T>
std::vector<T> rgba(GLuint texture, unsigned w, unsigned h, GLenum type) {
    std::vector<T> pixels(w * h * 4u);
    glGetTextureImage(
        texture, 0, GL_RGBA, type, static_cast<GLsizei>(pixels.size() * sizeof(T)), pixels.data());
    return pixels;
}

template<class T>
void plane(MigrationCapture& capture,
           const std::string& name,
           unsigned w,
           unsigned h,
           const char* format,
           const std::vector<T>& data) {
    const auto bytes = std::as_bytes(std::span(data));
    capture.plane(name, w, h, format, bytes.size() / h, bytes);
}

// Observe the real replay before alpha is reduced to a binary mask. Count actual
// submissions, including the second mesh traversal and the generator strip.
struct SubmissionProbe {
    static inline PFNGLREADPIXELSPROC read;
    static inline PFNGLDRAWARRAYSPROC arrays;
    static inline PFNGLDRAWELEMENTSPROC elements;
    static inline std::vector<unsigned char> visibility;
    static inline unsigned strips, meshes;
    static void APIENTRY
    pixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type, void* dst) {
        EXPECT_EQ(state(GL_PIXEL_PACK_BUFFER_BINDING), 0);
        EXPECT_EQ(state(GL_PACK_SKIP_ROWS), 0);
        EXPECT_EQ(state(GL_PACK_SKIP_PIXELS), 0);
        EXPECT_EQ(state(GL_PACK_ROW_LENGTH), 0);
        EXPECT_EQ(state(GL_PACK_ALIGNMENT), 1);
        EXPECT_EQ(format, GL_RGBA);
        EXPECT_EQ(type, GL_UNSIGNED_BYTE);
        read(x, y, w, h, format, type, dst);
        const auto* first = static_cast<unsigned char*>(dst);
        visibility.assign(first,
                          first + static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4u);
    }
    static void APIENTRY strip(GLenum mode, GLint first, GLsizei count) {
        EXPECT_EQ(mode, GL_TRIANGLE_STRIP);
        EXPECT_EQ(count, 4);
        EXPECT_EQ(meshes, 0u);
        ++strips;
        arrays(mode, first, count);
    }
    static void APIENTRY mesh(GLenum mode, GLsizei count, GLenum type, const void* indices) {
        EXPECT_EQ(state(GL_DEPTH_WRITEMASK), GL_FALSE);
        EXPECT_EQ(state(GL_DEPTH_FUNC), GL_GREATER);
        EXPECT_TRUE(glIsEnabled(GL_DEPTH_TEST));
        EXPECT_FALSE(glIsEnabled(GL_CULL_FACE));
        EXPECT_EQ(glIsEnabled(GL_BLEND), meshes < 2);
        ++meshes;
        elements(mode, count, type, indices);
    }
    SubmissionProbe() {
        strips = meshes = 0;
        visibility.clear();
        read = std::exchange(glReadPixels, pixels);
        arrays = std::exchange(glDrawArrays, strip);
        elements = std::exchange(glDrawElements, mesh);
    }
    ~SubmissionProbe() {
        glReadPixels = read;
        glDrawArrays = arrays;
        glDrawElements = elements;
    }
};

struct WaterScene {
    RenderResourceRegistry resources;
    LightingPass lighting;
    GBufferPass gbuffer;
    WaterPass water;
    RenderContext ctx;
    Camera camera{{0, 12, 16}, {0, 1, 0}, -90, -36.87f};
    WaterPassInput input;
    GLuint quad = 0, mesh = 0;
    std::array<GLuint, 4> buffers{};
    unsigned draws = 0;

    WaterScene() {
        water.init_shader(LUMINUMBRA_SOURCE_ROOT);
        constexpr auto screen =
            std::to_array<float>({-1, 1, 0, 0, 1, -1, -1, 0, 0, 0, 1, 1, 0, 1, 1, 1, -1, 0, 1, 0});
        constexpr auto vertices =
            std::to_array<float>({-30, 0, -40, 0, 0, -40, 0, 0, 40, -30, 0, 40});
        constexpr std::array indices{0u, 1u, 2u, 0u, 2u, 3u};
        glCreateBuffers(4, buffers.data());
        glNamedBufferStorage(buffers[0], sizeof(screen), screen.data(), 0);
        glNamedBufferStorage(buffers[1], sizeof(vertices), vertices.data(), 0);
        glNamedBufferStorage(buffers[2], sizeof(indices), indices.data(), 0);
        glNamedBufferStorage(buffers[3], 64, nullptr, 0);
        glGenVertexArrays(1, &quad);
        glBindVertexArray(quad);
        glBindBuffer(GL_ARRAY_BUFFER, buffers[0]);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), nullptr);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1,
                              2,
                              GL_FLOAT,
                              GL_FALSE,
                              5 * sizeof(float),
                              reinterpret_cast<const void*>(3 * sizeof(float)));
        glGenVertexArrays(1, &mesh);
        glBindVertexArray(mesh);
        glBindBuffer(GL_ARRAY_BUFFER, buffers[1]);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, nullptr);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buffers[2]);
        glBindVertexArray(0);
        glm::mat4 right(1);
        right[3][0] = 32;
        const auto geometry = Rhi::Gl::Resources::import_geometry(resources, "water", mesh);
        input.draw_items = {{glm::mat4(1), geometry, 6},
                            {glm::mat4(1), {}, 0},
                            {glm::mat4(1), {}, std::numeric_limits<u32>::max()},
                            {right, geometry, 6}};
        ctx.registry = &resources;
        ctx.screen_width = 40;
        ctx.screen_height = 30;
        ctx.fullscreen.quad = RenderProbe::Quad(ctx, quad);
        ctx.sun.direction = glm::normalize(glm::vec3(0, -1, -1));
        ctx.sun.color = glm::vec3(1);
        ctx.sun.intensity = 1;
        ctx.time_seconds = 3.25f;
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    }
    ~WaterScene() {
        water.destroy_water_fallback_textures(resources);
        lighting.destroy_lighting_fbo(resources);
        gbuffer.destroy_gbuffer(resources);
        glDeleteVertexArrays(1, &mesh);
        glDeleteVertexArrays(1, &quad);
        glDeleteBuffers(4, buffers.data());
    }
    void resize(unsigned w, unsigned h, bool ladder) {
        lighting.destroy_lighting_fbo(resources);
        gbuffer.destroy_gbuffer(resources);
        lighting.init_lighting_fbo(resources, w, h);
        gbuffer.init_gbuffer(resources, w, h);
        const auto& lit = lighting.lighting_fbo();
        ctx.internal_width = w;
        ctx.internal_height = h;
        ctx.fullscreen.scene = lit.scene;
        ctx.fullscreen.sampled_depth = gbuffer.gbuffer().depth();
        ctx.set_gbuffer_depth_contract(ladder,
                                       camera.GetProjectionMatrix(40, 30),
                                       ladder ? glm::vec2(.013f, -.009f) : glm::vec2(0));
    }

    std::vector<unsigned short> render(MigrationCapture& capture,
                                       const std::string& label,
                                       bool empty = false,
                                       bool occluded = false,
                                       bool alternate = false,
                                       bool requested = true) {
        SCOPED_TRACE(label);
        const auto w = ctx.internal_w(), h = ctx.internal_h();
        const auto& lit = lighting.lighting_fbo();
        // Snapshot a spatially varying opaque scene. Hold the actual blend
        // destination fixed while varying only the texture used by refraction.
        std::vector<float> pattern(w * h * 4u);
        for (unsigned i = 0; i < w * h; ++i) {
            pattern[4 * i] = alternate ? .125f : .875f;
            pattern[4 * i + 1] = (i % 3 == 0) ? .75f : .375f;
            pattern[4 * i + 2] = (i / w % 2 == 0) ? .625f : .25f;
            pattern[4 * i + 3] = 1;
        }
        glTextureSubImage2D(RenderProbe::Name(lit, lit.scene.color),
                            0,
                            0,
                            0,
                            static_cast<int>(w),
                            static_cast<int>(h),
                            GL_RGBA,
                            GL_FLOAT,
                            pattern.data());
        lighting.copy_lighting_color_to_opaque_texture(ctx);
        const auto snapshot =
            rgba<unsigned short>(RenderProbe::Name(lit, lit.scene.color), w, h, GL_HALF_FLOAT);
        glBindFramebuffer(GL_FRAMEBUFFER, RenderProbe::Framebuffer(lit));
        glViewport(0, 0, static_cast<int>(w), static_cast<int>(h));
        glDepthMask(GL_TRUE);
        glClearColor(.125f, .25f, .375f, .25f);
        glClearDepth(occluded ? 1 : 0);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        // The left quarter has nearer opaque geometry. Leave sampled depth
        // at sky so the depth test alone must protect those pixels.
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, 0, static_cast<int>(w / 4), static_cast<int>(h));
        glClearDepth(1);
        glClear(GL_DEPTH_BUFFER_BIT);
        glDisable(GL_SCISSOR_TEST);
        const float zero = 0;
        glClearTexImage(RenderProbe::Name(ctx, ctx.fullscreen.sampled_depth),
                        0,
                        GL_DEPTH_COMPONENT,
                        GL_FLOAT,
                        &zero);
        const auto before =
            rgba<unsigned short>(RenderProbe::Name(lit, lit.scene.color), w, h, GL_HALF_FLOAT);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, buffers[3]);
        glPixelStorei(GL_PACK_ALIGNMENT, 8);
        glPixelStorei(GL_PACK_ROW_LENGTH, 73);
        glPixelStorei(GL_PACK_SKIP_PIXELS, 4);
        glPixelStorei(GL_PACK_SKIP_ROWS, 3);
        const bool replay = requested && !ctx.frozen_replay;
        const bool generate = water.caustics_fbo() && (requested || !empty);
        {
            SubmissionProbe calls;
            const auto stats =
                water.execute(ctx, empty ? WaterPassInput{} : input, camera, requested);
            EXPECT_EQ(stats.water_draws, empty ? 0u : 2u);
            EXPECT_EQ(stats.water_indices, empty ? 0u : 12u);
            EXPECT_EQ(calls.strips, generate ? 1u : 0u);
            EXPECT_EQ(calls.meshes, empty ? 0u : replay ? 4u : 2u);
            draws += calls.strips + calls.meshes;
        }
        EXPECT_EQ(water.caustics_valid(), generate);
        EXPECT_EQ(state(GL_ACTIVE_TEXTURE), GL_TEXTURE5);
        EXPECT_EQ(static_cast<GLuint>(state(GL_TEXTURE_BINDING_2D)), water.underwater_texture());
        EXPECT_EQ(state(GL_VERTEX_ARRAY_BINDING), 0);
        EXPECT_EQ(static_cast<GLuint>(state(GL_DRAW_FRAMEBUFFER_BINDING)),
                  RenderProbe::Framebuffer(lit));
        EXPECT_EQ(static_cast<GLuint>(state(GL_READ_FRAMEBUFFER_BINDING)),
                  RenderProbe::Framebuffer(lit));
        EXPECT_TRUE(glIsEnabled(GL_CULL_FACE));
        EXPECT_FALSE(glIsEnabled(GL_BLEND));
        EXPECT_EQ(state(GL_DEPTH_WRITEMASK), GL_TRUE);
        EXPECT_EQ(state(GL_DEPTH_FUNC), GL_GREATER);
        EXPECT_EQ(static_cast<GLuint>(state(GL_PIXEL_PACK_BUFFER_BINDING)), buffers[3]);
        EXPECT_EQ(state(GL_PACK_ALIGNMENT), 8);
        EXPECT_EQ(state(GL_PACK_ROW_LENGTH), 73);
        EXPECT_EQ(state(GL_PACK_SKIP_PIXELS), 4);
        EXPECT_EQ(state(GL_PACK_SKIP_ROWS), 3);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        glPixelStorei(GL_PACK_ROW_LENGTH, 0);
        glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
        glPixelStorei(GL_PACK_SKIP_ROWS, 0);

        const auto color =
            rgba<unsigned short>(RenderProbe::Name(lit, lit.scene.color), w, h, GL_HALF_FLOAT);
        const auto opaque =
            rgba<unsigned short>(RenderProbe::Name(lit, lit.scene.opaque), w, h, GL_HALF_FLOAT);
        std::vector<float> depth(w * h);
        glReadPixels(0,
                     0,
                     static_cast<int>(w),
                     static_cast<int>(h),
                     GL_DEPTH_COMPONENT,
                     GL_FLOAT,
                     depth.data());
        EXPECT_EQ(opaque, snapshot);
        EXPECT_EQ(color == before, empty || occluded);
        plane(capture, label + "_color", w, h, "RGBA16F", color);
        plane(capture, label + "_opaque", w, h, "RGBA16F", opaque);
        plane(capture, label + "_depth", w, h, "D32F", depth);
        const auto& mask = water.visibility_mask();
        const auto& raw = SubmissionProbe::visibility;
        EXPECT_EQ(mask.valid(), replay);
        EXPECT_EQ(raw.empty(), !replay);
        if (replay && mask.valid() && raw.size() == w * h * 4u) {
            EXPECT_EQ(mask.visible_pixels_in_target() > 0, !empty && !occluded);
            plane(capture, label + "_mask", w, h, "R8", mask.pixels);
            plane(capture, label + "_visibility", w, h, "RGBA8", raw);
        }
        for (unsigned i = 0; i < w * h; ++i) {
            const bool blocked = occluded || i % w < w / 4;
            EXPECT_EQ(depth[i], blocked ? 1.f : 0.f);
            if (blocked || empty) {
                EXPECT_TRUE(std::equal(
                    before.begin() + 4 * i, before.begin() + 4 * i + 4, color.begin() + 4 * i));
            }
            if (replay && mask.valid() && raw.size() == w * h * 4u) {
                const auto alpha = raw[4 * i + 3];
                EXPECT_EQ(mask.pixels[i], alpha ? 255 : 0);
                if (blocked || empty) {
                    EXPECT_EQ(alpha, 0);
                }
                if (alpha) {
                    EXPECT_LT(alpha, 255);
                    EXPECT_NE(color[4 * i + 3], before[4 * i + 3]);
                }
            }
        }
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        return color;
    }
};

void isolation(MigrationCapture& capture) {
    using namespace Client::ScenarioHarness;
    struct RestoreTime {
        Client::PresentationClock saved = Client::presentation_clock();
        ~RestoreTime() {
            Client::presentation_clock() = saved;
        }
    } restore;
    Client::presentation_clock().set_capture_tick(90, 30);
    RenderPipeline pipeline;
    pipeline.enable_static_model_content(false);
    ASSERT_TRUE(pipeline.startup(64, 48, LUMINUMBRA_SOURCE_ROOT));
    pipeline.set_render_scale(1);
    pipeline.set_far_world_mode(FarWorldMode::Legacy);
    pipeline.set_far_lod_enabled(false);
    pipeline.set_taau_enabled(false);
    pipeline.set_water_visibility_capture_enabled(true);
    Systems::TerrainGenParams params;
    params.biomes_enabled = params.structures_enabled = params.hydro_enabled = false;
    Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 1337);
    auto chunk = std::make_shared<Chunk>(IVec3(0));
    chunk->set_state(ChunkState::Ready);
    chunk->water_mesh_vertices = {{{0, 6, 0}, {0, 1, 0}, 0u},
                                  {{0, 6, 16}, {0, 1, 0}, 0u},
                                  {{16, 6, 0}, {0, 1, 0}, 0u},
                                  {{16, 6, 16}, {0, 1, 0}, 0u}};
    chunk->water_mesh_indices = {0, 1, 2, 2, 1, 3};
    chunk->water_mesh_version.store(1);
    ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
    entt::registry registry;
    Camera camera({8, 12, 8}, {0, 1, 0}, -90, -89);
    pipeline.render_frame(registry, world, camera, 0.f);
    ASSERT_EQ(pipeline.get_last_render_pass_stats().water_draws, 1u);
    ASSERT_GT(pipeline.water_visibility_mask().visible_pixels_in_target(), 0u);
    plane(capture, "live_mask", 64, 48, "R8", pipeline.water_visibility_mask().pixels);
    const auto& lit = pipeline.lighting_fbo();
    const auto live =
        rgba<unsigned short>(RenderProbe::Name(lit, lit.scene.color), 64, 48, GL_HALF_FLOAT);
    plane(capture, "live_color", 64, 48, "RGBA16F", live);
    pipeline.set_isolation_config({.layer_mask = IsolationLayer::All & ~IsolationLayer::Water,
                                   .backdrop = BackdropMode::Scene});
    pipeline.render_frame(registry, world, camera, 0.f);
    EXPECT_EQ(pipeline.get_last_render_pass_stats().water_draws, 0u);
    pipeline.set_isolation_config({});
    EXPECT_FALSE(pipeline.water_visibility_mask().valid());
    const auto isolated =
        rgba<unsigned short>(RenderProbe::Name(lit, lit.scene.color), 64, 48, GL_HALF_FLOAT);
    EXPECT_NE(live, isolated);
    plane(capture, "isolated_color", 64, 48, "RGBA16F", isolated);
    const auto& trace = pipeline.frame_stage_trace();
    EXPECT_LT(std::ranges::find(trace, "opaque_snapshot"), std::ranges::find(trace, "water"));
    std::string stages;
    for (const auto& stage : trace)
        stages += stage + "\n";
    capture.plane("stages",
                  static_cast<unsigned>(stages.size()),
                  1,
                  "UTF8",
                  stages.size(),
                  std::as_bytes(std::span(stages)));
}

TEST(RhiMigration, WaterSnapshotVisibility) {
    luminumbra_shieldrt::HiddenGlContext context("water");
    ASSERT_TRUE(context.ready()) << context.error();
    MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                             luminumbra_shieldrt::GlString(GL_VERSION));
    isolation(capture);
    WaterScene scene;
    ASSERT_TRUE(scene.water.shader() && scene.water.shader()->IsValid());
    scene.resize(40, 30, false);
    // Refuse exactly the caustics framebuffer, after real texture allocation.
    const auto check = std::exchange(
        glCheckFramebufferStatus,
        +[](GLenum) -> GLenum { return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT; });
    scene.water.init_water_fallback_textures(scene.resources);
    glCheckFramebufferStatus = check;
    ASSERT_EQ(scene.water.caustics_fbo(), 0u);
    ASSERT_EQ(scene.water.caustics_texture(), 0u);
    ASSERT_EQ(scene.water.black_texture(), scene.water.black_fallback_texture());
    std::vector<unsigned char> fallbacks;
    for (auto texture : {scene.water.flat_normal_texture(),
                         scene.water.neutral_flow_texture(),
                         scene.water.black_fallback_texture(),
                         scene.water.underwater_texture()}) {
        ASSERT_TRUE(glIsTexture(texture));
        auto pixel = rgba<unsigned char>(texture, 1, 1, GL_UNSIGNED_BYTE);
        fallbacks.insert(fallbacks.end(), pixel.begin(), pixel.end());
    }
    plane(capture, "fallbacks", 4, 1, "RGBA8", fallbacks);
    const auto fallback = scene.render(capture, "fallback");
    const auto black = scene.water.black_texture();
    scene.water.destroy_water_fallback_textures(scene.resources);
    EXPECT_FALSE(glIsTexture(black));
    scene.water.init_water_fallback_textures(scene.resources);
    const auto caustics = scene.water.caustics_texture();
    ASSERT_TRUE(glIsTexture(caustics));
    constexpr auto side = WaterPass::kCausticsResolution;
    const auto initial = rgba<unsigned char>(caustics, side, side, GL_UNSIGNED_BYTE);
    EXPECT_EQ(std::ranges::count_if(initial, [](auto v) { return v != 0; }), 0);
    plane(capture, "initial", side, side, "RGBA8", initial);
    const auto real = scene.render(capture, "real");
    EXPECT_NE(fallback, real);
    const auto pattern = rgba<unsigned char>(caustics, side, side, GL_UNSIGNED_BYTE);
    EXPECT_NE(pattern, initial);
    plane(capture, "caustics", side, side, "RGBA8", pattern);
    EXPECT_NE(real, scene.render(capture, "refracted", false, false, true));
    scene.render(capture, "occluded", false, true);
    scene.render(capture, "empty", true);
    {
        DiagnosticTargets deferred, forward;
        DiagnosticDrawTable table;
        GBufferDiagnosticCapture diagnostics(deferred, table, &forward);
        ASSERT_TRUE(diagnostics.attach(scene.gbuffer.gbuffer(), {40, 30}));
        diagnostics.detach();
        EXPECT_EQ(real, scene.render(capture, "visible"));
        ASSERT_TRUE(diagnostics.complete());
        ASSERT_TRUE(forward.texture());
        std::vector<u32> ids(40 * 30 * 4);
        glGetTextureImage(forward.texture(),
                          0,
                          GL_RGBA_INTEGER,
                          GL_UNSIGNED_INT,
                          static_cast<GLsizei>(ids.size() * sizeof(u32)),
                          ids.data());
        plane(capture, "contributors", 40, 30, "RGBA32UI", ids);
        const auto& mask = scene.water.visibility_mask();
        ASSERT_TRUE(mask.valid());
        bool first = false, second = false;
        for (unsigned i = 0; i < 40 * 30; ++i) {
            const auto draw = ids[4 * i];
            EXPECT_EQ(draw != 0, mask.pixels[i] != 0);
            first |= draw == 1;
            second |= draw == 2;
        }
        EXPECT_TRUE(first && second);
    }
    scene.ctx.frozen_replay = true;
    EXPECT_EQ(real, scene.render(capture, "frozen"));
    scene.ctx.frozen_replay = false;
    scene.resize(27, 21, true);
    scene.ctx.time_seconds += 2;
    scene.render(capture, "scaled");
    const auto animated = rgba<unsigned char>(caustics, side, side, GL_UNSIGNED_BYTE);
    EXPECT_NE(pattern, animated);
    plane(capture, "animated", side, side, "RGBA8", animated);
    scene.render(capture, "disabled", false, false, false, false);
    capture.finish(scene.draws,
                   0,
                   "lit/greater/depth-write/no-blend/cull/vao0/unit5/pack-restored",
                   glGetError());
}

TEST(RhiMigration, WaterRejectsWritableSnapshot) {
    luminumbra_shieldrt::HiddenGlContext context("water-alias");
    ASSERT_TRUE(context.ready()) << context.error();
    WaterScene scene;
    scene.resize(40, 30, false);
    scene.water.init_water_fallback_textures(scene.resources);
    ASSERT_TRUE(scene.water.shader()->IsValid());
    ASSERT_TRUE(scene.water.caustics_fbo());
    // A second import names the live writable attachment. Reject the entire
    // batch before changing the program, generating caustics or drawing.
    scene.ctx.fullscreen.scene.opaque = scene.lighting.lighting_fbo().scene.color;
    glBindFramebuffer(GL_FRAMEBUFFER,
                      RenderProbe::Name(scene.ctx, scene.ctx.fullscreen.scene.target));
    glViewport(0, 0, 40, 30);
    glDisable(GL_DEPTH_TEST);
    glActiveTexture(GL_TEXTURE7);
    const auto program = state(GL_CURRENT_PROGRAM);
    SubmissionProbe calls;
    const auto stats = scene.water.execute(scene.ctx, scene.input, scene.camera, true);
    EXPECT_EQ(stats.water_draws, 0u);
    EXPECT_EQ(calls.strips, 0u);
    EXPECT_EQ(calls.meshes, 0u);
    EXPECT_TRUE(calls.visibility.empty());
    EXPECT_FALSE(scene.water.caustics_valid());
    EXPECT_FALSE(scene.water.visibility_mask().valid());
    EXPECT_EQ(state(GL_ACTIVE_TEXTURE), GL_TEXTURE7);
    EXPECT_FALSE(glIsEnabled(GL_DEPTH_TEST));
    EXPECT_EQ(state(GL_CURRENT_PROGRAM), program);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RhiMigration, WaterRejectsInvalidMeshAndStaleInputs) {
    luminumbra_shieldrt::HiddenGlContext context("water-validation");
    ASSERT_TRUE(context.ready()) << context.error();
    WaterScene scene;
    scene.resize(40, 30, false);
    scene.water.init_water_fallback_textures(scene.resources);
    ASSERT_TRUE(scene.water.caustics_fbo());
    const auto reject = [&] {
        glDisable(GL_DEPTH_TEST);
        glActiveTexture(GL_TEXTURE7);
        const auto program = state(GL_CURRENT_PROGRAM);
        const auto target = state(GL_DRAW_FRAMEBUFFER_BINDING);
        SubmissionProbe calls;
        const auto stats = scene.water.execute(scene.ctx, scene.input, scene.camera, true);
        EXPECT_EQ(stats.water_draws, 0u);
        EXPECT_EQ(calls.strips + calls.meshes, 0u);
        EXPECT_TRUE(calls.visibility.empty());
        EXPECT_FALSE(scene.water.caustics_valid());
        EXPECT_FALSE(scene.water.visibility_mask().valid());
        EXPECT_EQ(state(GL_ACTIVE_TEXTURE), GL_TEXTURE7);
        EXPECT_FALSE(glIsEnabled(GL_DEPTH_TEST));
        EXPECT_EQ(state(GL_CURRENT_PROGRAM), program);
        EXPECT_EQ(state(GL_DRAW_FRAMEBUFFER_BINDING), target);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };
    // One invalid item at the end must suppress even the generator and first mesh.
    scene.input.draw_items.back().element_count = 7;
    reject();
    scene.input.draw_items.back().element_count = 6;
    glVertexArrayVertexBuffer(scene.mesh, 0, scene.buffers[1], 0, 8);
    reject();
    glVertexArrayVertexBuffer(scene.mesh, 0, scene.buffers[1], 0, 12);
    const auto stale = scene.ctx.fullscreen;
    scene.resize(40, 30, false);
    const auto fresh = scene.ctx.fullscreen;
    scene.ctx.fullscreen = stale;
    reject();
    // Rebuilding the context with the new generations permits the same meshes.
    scene.ctx.fullscreen = fresh;
    EXPECT_EQ(scene.water.execute(scene.ctx, scene.input, scene.camera, true).water_draws, 2u);
    EXPECT_TRUE(scene.water.visibility_mask().valid());
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RhiMigration, WaterReadRegionAndPackRestore) {
    luminumbra_shieldrt::HiddenGlContext context("water-read");
    ASSERT_TRUE(context.ready()) << context.error();
    WaterScene scene;
    scene.resize(40, 30, false);
    const auto target = scene.resources.lit_scene().target;
    const auto fbo = RenderProbe::Name(scene.ctx, scene.ctx.fullscreen.scene.target);
    const Rhi::ColorAttachment source{scene.resources, target};
    const Rhi::PixelRegion area{37, 29, {3, 1}};
    constexpr auto format = Rhi::PixelFormat::RGB8;
    std::array<unsigned char, 9> pixels{};
    constexpr std::array<float, 4> green{0, 1, 0, 1};
    glClearNamedFramebufferfv(fbo, GL_COLOR, 0, green.data());
    glNamedFramebufferReadBuffer(fbo, GL_NONE);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glReadBuffer(GL_FRONT);
    glClearColor(1, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, scene.buffers[3]);
    glPixelStorei(GL_PACK_SKIP_PIXELS, 7);
    ASSERT_TRUE(Rhi::read_pixels(source, area, format, pixels));
    EXPECT_EQ(pixels, std::to_array<unsigned char>({0, 255, 0, 0, 255, 0, 0, 255, 0}));
    EXPECT_EQ(state(GL_READ_FRAMEBUFFER_BINDING), 0);
    EXPECT_EQ(state(GL_READ_BUFFER), GL_FRONT);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    EXPECT_EQ(state(GL_READ_BUFFER), GL_NONE);
    ASSERT_TRUE(Rhi::read_pixels(Rhi::WindowBackBuffer{{64, 64}}, area, format, pixels));
    EXPECT_EQ(pixels, std::to_array<unsigned char>({255, 0, 0, 255, 0, 0, 255, 0, 0}));
    EXPECT_EQ(static_cast<GLuint>(state(GL_READ_FRAMEBUFFER_BINDING)), fbo);
    EXPECT_EQ(state(GL_READ_BUFFER), GL_NONE);
    EXPECT_EQ(state(GL_DRAW_FRAMEBUFFER_BINDING), 0);
    EXPECT_EQ(state(GL_PACK_SKIP_PIXELS), 7);
    EXPECT_EQ(static_cast<GLuint>(state(GL_PIXEL_PACK_BUFFER_BINDING)), scene.buffers[3]);
    pixels.fill(17);
    const auto sentinel = pixels;
    EXPECT_FALSE(Rhi::read_pixels(source, area, format, std::span(pixels).first(8)));
    EXPECT_FALSE(Rhi::read_pixels(source, {38, 29, {3, 1}}, format, pixels));
    EXPECT_FALSE(Rhi::read_pixels(source, {0, 0, {~0u, ~0u}}, format, pixels));
    EXPECT_FALSE(
        Rhi::read_pixels(Rhi::ColorAttachment{scene.resources, target, 1}, area, format, pixels));
    EXPECT_FALSE(Rhi::read_pixels(Rhi::ColorAttachment{scene.resources, {}}, area, format, pixels));
    scene.lighting.destroy_lighting_fbo(scene.resources);
    EXPECT_FALSE(Rhi::read_pixels(source, area, format, pixels));
    EXPECT_EQ(pixels, sentinel);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}
} // namespace
