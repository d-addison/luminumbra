//  (  — the pilot-pass seam): the two default-OFF pilot
// passes (DebugView + GroundDecal) now take a const RenderContext& and read their
// whole input from it. A byte-identical headless flip is VACUOUS for both (DebugView
// is mode None by default; GroundDecal has no scent mirror headless), so this drives
// each pass's execute(ctx) ACTIVE path against a real hidden GL context with synthetic
// inputs and proves it reads the context handles it declares:
//   * DebugView Albedo mode outputs ctx.gbuffer_albedo verbatim -> the readback pixel
//     equals the distinctive albedo we planted (proves gbuffer_albedo is wired);
//   * GroundDecal with a strong food mirror + in-grid positions tints the target amber
//     (proves gbuffer_position + the scent path run);
//   * each pass is a true no-op when OFF (mode None / inactive mirror) -> target stays
//     as cleared.
#include "../fixtures/TerrainFixtureParams.h"
#include "../support/UniqueTempPath.h"
#include "TerrainCullingTestPeer.h"
#include "luminumbra_client/app/BushFoliage.h"
#include "luminumbra_client/core/IsolationConfig.h"
#include "luminumbra_client/core/PresentationClock.h"
#include "luminumbra_client/debug/GpuInspector.h"
#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/FarWorldSessionController.h"
#include "luminumbra_client/rendering/GBufferInstanceData.h"
#include "luminumbra_client/rendering/Mesh.h"
#include "luminumbra_client/rendering/PerfLeverProbe.h"
#include "luminumbra_client/rendering/RenderContext.h"
#include "luminumbra_client/rendering/RenderPipeline.h"
#include "luminumbra_client/rendering/RenderResourceRegistry.h"
#include "luminumbra_client/rendering/ScentFieldRenderMirror.h"
#include "luminumbra_client/rendering/WaterVisibility.h"
#include "luminumbra_client/rendering/passes/DebugViewPass.h"
#include "luminumbra_client/rendering/passes/FoliagePass.h"
#include "luminumbra_client/rendering/passes/FroxelPass.h"
#include "luminumbra_client/rendering/passes/GBufferPass.h"
#include "luminumbra_client/rendering/passes/GlassOitPass.h"
#include "luminumbra_client/rendering/passes/GroundDecalPass.h"
#include "luminumbra_client/rendering/passes/LightingPass.h"
#include "luminumbra_client/rendering/passes/LuminanceMeterPass.h"
#include "luminumbra_client/rendering/passes/ParticlePass.h"
#include "luminumbra_client/rendering/passes/PlantProcgenPass.h"
#include "luminumbra_client/rendering/passes/PostPass.h"
#include "luminumbra_client/rendering/passes/ShadowPass.h"
#include "luminumbra_client/rendering/passes/SkyboxPass.h"
#include "luminumbra_client/rendering/passes/SsaoPass.h"
#include "luminumbra_client/rendering/passes/StaticDrawPass.h"
#include "luminumbra_client/rendering/passes/TaauPass.h"
#include "luminumbra_client/rendering/passes/WaterPass.h"
#include "luminumbra_client/rendering/rhi/FrameStages.h"
#include "luminumbra_client/rendering/rhi/GlassDraw.h"
#include "luminumbra_client/rendering/rhi/Program.h"
#include "luminumbra_client/rendering/rhi/Replay.h"
#include "luminumbra_client/rendering/rhi/SceneStorage.h"
#include "luminumbra_client/rendering/rhi/ShadowDraw.h"
#include "luminumbra_client/rendering/rhi/Timestamps.h"
#include "luminumbra_client/rendering/rhi/gl/Compute.h"
#include "luminumbra_client/rendering/rhi/gl/FrameBuffers.h"
#include "luminumbra_client/rendering/rhi/gl/Resources.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/core/GraphicsPresets.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/systems/WaterSystem.h"
#include "pass_resource_probe.h"
#include "rhi_program_probe.h"
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <luminumbra/rendering/RenderView.h>
#include <luminumbra/rendering/StaticScene.h>

#define GLFW_INCLUDE_NONE
#include "luminumbra_client/rendering/Shader.h"
#include "rhi_migration_capture.h"
#include <GLFW/glfw3.h>
#include <cstdlib>
#include <cstring>
#include <glad/glad.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <source_location>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <variant>
#include <vector>

#ifndef LUMINUMBRA_SOURCE_ROOT
#define LUMINUMBRA_SOURCE_ROOT "."
#endif

namespace {

using Luminumbra::Rendering::DebugViewPass;
using Luminumbra::Rendering::GroundDecalPass;
using Luminumbra::Rendering::RenderContext;
using Luminumbra::Rendering::ScentFieldRenderMirror;

struct PresentationClockGuard {
    Luminumbra::Client::PresentationClock saved = Luminumbra::Client::presentation_clock();
    ~PresentationClockGuard() {
        Luminumbra::Client::presentation_clock() = saved;
    }
};

class HiddenGlContext {
public:
    HiddenGlContext() {
        if (!glfwInit()) {
            m_error = "glfwInit failed";
            return;
        }
        m_glfw_initialized = true;
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
        glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
        m_window = glfwCreateWindow(64, 64, "pass_context_test", nullptr, nullptr);
        if (!m_window) {
            m_error = "glfwCreateWindow failed (no GL 4.5 context)";
            return;
        }
        glfwMakeContextCurrent(m_window);
        if (!gladLoadGLLoader(reinterpret_cast<GLADloadproc>(glfwGetProcAddress))) {
            m_error = "gladLoadGLLoader failed";
            return;
        }
        glEnable(GL_DEBUG_OUTPUT);
        glEnable(GL_DEBUG_OUTPUT_SYNCHRONOUS);
        glDebugMessageCallback(
            [](GLenum, GLenum type, GLuint, GLenum, GLsizei, const GLchar* message, const void*) {
                if (type == GL_DEBUG_TYPE_ERROR)
                    ADD_FAILURE() << "GL debug error: " << message;
            },
            nullptr);
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        glDepthFunc(GL_GREATER);
        glClearDepth(0.0);
        m_ready = true;
    }
    ~HiddenGlContext() {
        if (m_window)
            glfwDestroyWindow(m_window);
        if (m_glfw_initialized)
            glfwTerminate();
    }
    bool ready() const {
        return m_ready;
    }
    const std::string& error() const {
        return m_error;
    }

private:
    GLFWwindow* m_window = nullptr;
    bool m_glfw_initialized = false;
    bool m_ready = false;
    std::string m_error;
};

// A small RGBA16F texture holding per-texel float content.
GLuint MakeFloatTexture(int w, int h, const std::vector<float>& rgba /*w*h*4*/) {
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, w, h, 0, GL_RGBA, GL_FLOAT, rgba.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);
    return tex;
}

// An RGBA8 render target + FBO, cleared to opaque black.
struct RenderTarget {
    GLuint tex = 0;
    GLuint fbo = 0;
    int w = 0, h = 0;
};
RenderTarget MakeTarget(int w, int h, GLenum format = GL_RGBA8) {
    RenderTarget rt;
    rt.w = w;
    rt.h = h;
    glGenTextures(1, &rt.tex);
    glBindTexture(GL_TEXTURE_2D, rt.tex);
    glTexImage2D(GL_TEXTURE_2D,
                 0,
                 static_cast<GLint>(format),
                 w,
                 h,
                 0,
                 GL_RGBA,
                 format == GL_RGBA16F ? GL_FLOAT : GL_UNSIGNED_BYTE,
                 nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glBindTexture(GL_TEXTURE_2D, 0);
    glGenFramebuffers(1, &rt.fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, rt.fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rt.tex, 0);
    const GLenum bufs[1] = {GL_COLOR_ATTACHMENT0};
    glDrawBuffers(1, bufs);
    glViewport(0, 0, w, h);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    return rt;
}
std::vector<unsigned char> ReadTarget(const RenderTarget& rt) {
    std::vector<unsigned char> px(
        static_cast<std::size_t>(rt.w) * static_cast<std::size_t>(rt.h) * 4, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, rt.fbo);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glReadPixels(0, 0, rt.w, rt.h, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    return px;
}

// Fixed-size state oracle: include enables these passes own as well as those they preserve.
std::array<GLint, 9> PassBoundaryState() {
    constexpr std::array<GLenum, 7> enables{GL_DEPTH_TEST,
                                            GL_CULL_FACE,
                                            GL_BLEND,
                                            GL_POLYGON_OFFSET_FILL,
                                            GL_SCISSOR_TEST,
                                            GL_FRAMEBUFFER_SRGB,
                                            GL_RASTERIZER_DISCARD};
    std::array<GLint, 9> state{};
    for (std::size_t index = 0; index < enables.size(); ++index)
        state[index] = glIsEnabled(enables[index]);
    glGetIntegerv(GL_DEPTH_FUNC, &state[7]);
    glGetIntegerv(GL_DEPTH_WRITEMASK, &state[8]);
    return state;
}

TEST(RhiMigration, RebindDoesNotRedirect) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    RenderResourceRegistry resources;
    RenderResourceRegistry foreign;
    Rhi::SceneStorage scene(resources);
    ASSERT_TRUE(scene.init_screen_quad());
    LightingPass lighting;
    lighting.init_lighting_fbo(resources, 8, 8);
    PostPass post;
    post.init(LUMINUMBRA_SOURCE_ROOT, resources);
    const auto preview = Rhi::create_color(
        resources, "preview", {8, 8}, Rhi::ColorFormat::RGBA16, Rhi::Sampling::Nearest, "preview");
    ASSERT_TRUE(resources.valid(preview));
    const auto bind_preview = [&] {
        return Rhi::create_color_target(resources, "preview_target", "preview", "preview_target");
    };
    RenderContext ctx;
    scene.populate_fullscreen(ctx);
    ctx.screen_width = ctx.screen_height = ctx.offscreen_w = ctx.offscreen_h = 8;
    ctx.offscreen_active = true;
    ctx.exposure = 1.f;
    ctx.presentation = bind_preview();
    ASSERT_TRUE(resources.valid(ctx.presentation));
    std::array<float, 8 * 8 * 4> pattern{};
    for (std::size_t i = 0; i < pattern.size(); ++i)
        pattern[i] = static_cast<float>(i + 1) / 256.f;
    ASSERT_TRUE(
        Rhi::upload_color(resources, "lighting_color", ctx.fullscreen.scene.color, pattern));
    const auto read = [&](Rhi::TextureHandle image) {
        std::array<std::uint16_t, 8 * 8 * 4> pixels{};
        glGetTextureImage(RenderProbe::Name(ctx, image),
                          0,
                          GL_RGBA,
                          GL_HALF_FLOAT,
                          static_cast<GLsizei>(sizeof(pixels)),
                          pixels.data());
        return pixels;
    };
    const auto window = [] {
        std::array<std::uint8_t, 8 * 8 * 4> pixels{};
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        glReadPixels(0, 0, 8, 8, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        return pixels;
    };
    lighting.copy_lighting_color_to_opaque_texture(ctx);
    const auto composition = read(ctx.fullscreen.scene.color);
    ASSERT_EQ(read(ctx.fullscreen.scene.opaque), composition);
    ASSERT_TRUE(post.execute(ctx, ctx.presentation, true));
    const auto graded = read(preview);
    ctx.static_studio = true;
    ASSERT_TRUE(post.execute(ctx, ctx.presentation, false));
    const auto studio = read(preview);
    ASSERT_NE(graded, studio);

    const auto prepared = ctx;
    ASSERT_TRUE(resources.release(prepared.presentation));
    ctx.presentation = bind_preview();
    ASSERT_TRUE(resources.valid(ctx.presentation));
    ASSERT_FALSE(resources.valid(prepared.presentation));
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glClearColor(.25f, .5f, .75f, 1.f);
    glClear(GL_COLOR_BUFFER_BIT);
    const auto untouched = window();
    const std::array<float, 4> clear{};
    glClearTexImage(RenderProbe::Name(ctx, preview), 0, GL_RGBA, GL_FLOAT, clear.data());
    const auto blank = read(preview);
    ASSERT_NE(blank, studio);
    EXPECT_FALSE(post.execute(prepared, prepared.presentation, false));
    EXPECT_FALSE(post.execute(prepared, ctx.presentation, false));
    auto borrowed = ctx;
    borrowed.presentation = RenderProbe::Resources::import_target(
        foreign, "other_target", RenderProbe::Name(ctx, ctx.presentation));
    ASSERT_TRUE(foreign.valid(borrowed.presentation));
    EXPECT_FALSE(post.execute(borrowed, borrowed.presentation, false));
    borrowed = ctx;
    borrowed.fullscreen.scene.color = RenderProbe::Resources::import_texture(
        foreign, "other_image", RenderProbe::Name(ctx, ctx.fullscreen.scene.color));
    ASSERT_TRUE(foreign.valid(borrowed.fullscreen.scene.color));
    EXPECT_FALSE(post.execute(borrowed, borrowed.presentation, false));
    EXPECT_EQ(window(), untouched);
    EXPECT_EQ(read(preview), blank);

    glClearTexImage(
        RenderProbe::Name(ctx, ctx.fullscreen.scene.opaque), 0, GL_RGBA, GL_FLOAT, clear.data());
    scene.populate_fullscreen(ctx);
    lighting.copy_lighting_color_to_opaque_texture(ctx);
    EXPECT_EQ(read(ctx.fullscreen.scene.opaque), composition);
    ASSERT_TRUE(post.execute(ctx, ctx.presentation, false));
    EXPECT_EQ(read(preview), studio);
    ctx.static_studio = false;
    ASSERT_TRUE(post.execute(ctx, ctx.presentation, true));
    EXPECT_EQ(read(preview), graded);

    // Exercise the same deferred lighting and neutral presentation as the static preview host.
    lighting.init_shader(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(lighting.shader()->IsValid());
    Camera camera;
    RenderViewDescription description;
    description.width = description.height = 8;
    description.revision = 1;
    description.near_plane = camera.GetNearPlane();
    description.far_plane = camera.GetFarPlane();
    const auto view_matrix = camera.GetViewMatrix();
    const auto projection = camera.GetProjectionMatrix(8, 8);
    std::copy_n(glm::value_ptr(view_matrix), 16, description.view.begin());
    std::copy_n(glm::value_ptr(projection), 16, description.projection.begin());
    const auto view = RenderView::Validate(description);
    const auto surface = Rhi::create_color(resources,
                                           "gbuffer_depth",
                                           {8, 8},
                                           Rhi::ColorFormat::RGBA16,
                                           Rhi::Sampling::Nearest,
                                           "studio_surface");
    ASSERT_TRUE(resources.valid(surface));
    glClearTexImage(RenderProbe::Name(ctx, surface), 0, GL_RGBA, GL_FLOAT, clear.data());
    scene.populate_fullscreen(ctx);
    std::size_t draws = 0;
    ctx.lighting_draws = &draws;
    ctx.render_view = &view;
    ctx.static_studio = true;
    ctx.studio_background = {.25f, .5f, .75f};
    ctx.authored_surface = surface;
    ctx.sun.direction = {0, -1, 0};
    lighting.execute(ctx);
    ASSERT_EQ(draws, 1u);
    const auto lit = read(ctx.fullscreen.scene.color);
    ASSERT_NE(lit, blank);
    ASSERT_TRUE(post.execute(ctx, ctx.presentation, false, 1));
    const auto frame = read(preview);
    ASSERT_NE(frame, blank);

    const auto old_scene = ctx;
    lighting.destroy_lighting_fbo(resources);
    lighting.init_lighting_fbo(resources, 8, 8);
    ASSERT_FALSE(resources.valid(old_scene.fullscreen.scene.target));
    scene.populate_fullscreen(ctx);
    glClearTexImage(
        RenderProbe::Name(ctx, ctx.fullscreen.scene.color), 0, GL_RGBA, GL_FLOAT, clear.data());
    glClearTexImage(RenderProbe::Name(ctx, preview), 0, GL_RGBA, GL_FLOAT, clear.data());
    lighting.execute(old_scene);
    EXPECT_EQ(draws, 1u);
    EXPECT_FALSE(post.execute(old_scene, old_scene.presentation, false, 1));
    EXPECT_EQ(read(ctx.fullscreen.scene.color), blank);
    EXPECT_EQ(read(preview), blank);
    lighting.execute(ctx);
    ASSERT_EQ(draws, 2u);
    EXPECT_EQ(read(ctx.fullscreen.scene.color), lit);
    ASSERT_TRUE(post.execute(ctx, ctx.presentation, false, 1));
    EXPECT_EQ(read(preview), frame);

    // A redirected preview has its own lifetime, independent of the local import.
    const auto owner = std::make_shared<RenderResourceRegistry>();
    ASSERT_TRUE(Rhi::create_color(
        *owner, "display", {8, 8}, Rhi::ColorFormat::RGBA16, Rhi::Sampling::Nearest, "display"));
    const Rhi::FrameStages::OffscreenTarget redirect{
        .extent = {8, 8},
        .preview = Rhi::create_color_target(*owner, "target", "display", "target"),
        .owner = owner};
    ASSERT_TRUE(Rhi::FrameStages::prepare_output(ctx, &redirect));
    ASSERT_TRUE(post.execute(ctx, ctx.presentation, false, 1));
    ASSERT_TRUE(owner->release(redirect.preview));
    ASSERT_TRUE(Rhi::create_color_target(*owner, "target", "display", "target"));
    ASSERT_TRUE(resources.valid(ctx.presentation));
    EXPECT_FALSE(post.execute(ctx, ctx.presentation, false, 1));
    EXPECT_FALSE(Rhi::FrameStages::begin_debug_view(ctx));
    EXPECT_EQ(window(), untouched);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    post.destroy(resources);
    lighting.destroy_lighting_fbo(resources);
}

TEST(PassContext, LightingAndSkyboxKnownAndExternalEntriesAreEquivalent) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    RenderResourceRegistry resources;
    LightingPass lighting;
    SkyboxPass skybox;
    const auto target = MakeTarget(32, 32);
    // A complete zero-depth input selects the studio background in the actual lighting shader.
    const GLuint input = MakeFloatTexture(1, 1, {0, 0, 0, 0});
    GLuint quad = 0, buffer = 0;
    struct Cleanup {
        RenderResourceRegistry& resources;
        LightingPass& lighting;
        SkyboxPass& skybox;
        RenderTarget target;
        GLuint input;
        GLuint& quad;
        GLuint& buffer;
        ~Cleanup() {
            lighting.destroy_lighting_fbo(resources);
            skybox.destroy_geometry();
            glDeleteFramebuffers(1, &target.fbo);
            glDeleteTextures(1, &target.tex);
            glDeleteTextures(1, &input);
            glDeleteVertexArrays(1, &quad);
            glDeleteBuffers(1, &buffer);
        }
    } cleanup{resources, lighting, skybox, target, input, quad, buffer};
    lighting.init_shader(LUMINUMBRA_SOURCE_ROOT);
    lighting.init_lighting_fbo(resources, 32, 32);
    skybox.init_shader(LUMINUMBRA_SOURCE_ROOT);
    skybox.init_geometry(&resources);
    ASSERT_TRUE(lighting.shader()->IsValid());
    ASSERT_TRUE(skybox.shader()->IsValid());
    constexpr std::array<float, 20> vertices{-1, -1, 0, 0, 0, 1, -1, 0, 1, 0,
                                             -1, 1,  0, 0, 1, 1, 1,  0, 1, 1};
    glGenVertexArrays(1, &quad);
    glGenBuffers(1, &buffer);
    glBindVertexArray(quad);
    glBindBuffer(GL_ARRAY_BUFFER, buffer);
    glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices.data(), GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), nullptr);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1,
                          2,
                          GL_FLOAT,
                          GL_FALSE,
                          5 * sizeof(float),
                          reinterpret_cast<const void*>(3 * sizeof(float)));
    Camera camera;
    RenderViewDescription description;
    description.width = description.height = 32;
    description.revision = 1;
    description.near_plane = camera.GetNearPlane();
    description.far_plane = camera.GetFarPlane();
    const auto view_matrix = camera.GetViewMatrix();
    const auto projection = camera.GetProjectionMatrix(32, 32);
    std::copy_n(glm::value_ptr(view_matrix), 16, description.view.begin());
    std::copy_n(glm::value_ptr(projection), 16, description.projection.begin());
    const auto view = RenderView::Validate(description);
    Luminumbra::Client::ScenarioHarness::IsolationConfig isolation;
    WeatherRenderState weather;
    std::size_t sky_draws = 0;
    RenderContext ctx;
    ctx.registry = &resources;
    ctx.fullscreen.scene = resources.lit_scene();
    ctx.screen_width = ctx.screen_height = 32;
    ctx.camera = &camera;
    ctx.render_view = &view;
    ctx.static_studio = true;
    ctx.studio_background = {0.25f, 0.5f, 0.75f};
    ctx.authored_surface = RenderProbe::Texture(ctx, "authored_surface", input);
    ctx.fullscreen.sampled_depth = RenderProbe::Texture(ctx, "gbuffer_depth", input);
    ctx.fullscreen.quad = RenderProbe::Quad(ctx, quad);
    ctx.isolation = &isolation;
    ctx.weather_state = &weather;
    ctx.skybox_draw_counter = &sky_draws;
    ctx.sun.direction = {0, -1, 0};
    ctx.sky_day_factor = 1;
    ctx.moon_direction = {0, 1, 0};
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    // Two enable values, normal/frozen dispatch, and both skybox overlay entry choices.
    for (const bool replay : {false, true}) {
        ctx.frozen_replay = replay;
        for (const GLboolean enabled : {GLboolean{GL_FALSE}, GLboolean{GL_TRUE}}) {
            for (const bool dome : {false, true}) {
                std::vector<unsigned char> reference;
                std::array<GLint, 9> reference_state{};
                for (const bool external : {false, true}) {
                    glBindFramebuffer(GL_FRAMEBUFFER, target.fbo);
                    glViewport(0, 0, 32, 32);
                    glClearColor(0, 0, 0, 0);
                    glClear(GL_COLOR_BUFFER_BIT);
                    glDisable(GL_BLEND);
                    glDepthMask(GL_TRUE);
                    glEnable(GL_DEPTH_TEST);
                    glEnable(GL_CULL_FACE);
                    if (dome) {
                        if (!enabled)
                            glDisable(GL_CULL_FACE);
                        // No depth attachment reproduces the reduced-resolution dome target.
                        glDisable(GL_DEPTH_TEST);
                        const SkyboxPass::CallerState caller{.cull_enabled = enabled != GL_FALSE};
                        const auto before = sky_draws;
                        if (external)
                            skybox.execute_external(ctx, camera, replay);
                        else
                            skybox.execute(ctx, camera, replay, caller);
                        EXPECT_EQ(sky_draws, before + 1);
                        EXPECT_EQ(glIsEnabled(GL_CULL_FACE), enabled);
                    } else {
                        if (!enabled)
                            glDisable(GL_DEPTH_TEST);
                        const LightingPass::CallerState caller{.depth_test_enabled =
                                                                   enabled != GL_FALSE};
                        if (external)
                            lighting.execute_external(ctx);
                        else
                            lighting.execute(ctx, caller);
                        EXPECT_EQ(glIsEnabled(GL_DEPTH_TEST), enabled);
                    }
                    const auto state = PassBoundaryState();
                    const RenderTarget output =
                        dome ? target
                             : RenderTarget{RenderProbe::Name(lighting.lighting_fbo(),
                                                              lighting.lighting_fbo().scene.color),
                                            RenderProbe::Framebuffer(lighting.lighting_fbo()),
                                            32,
                                            32};
                    const auto pixels = ReadTarget(output);
                    EXPECT_TRUE(std::any_of(pixels.begin(), pixels.end(), [](unsigned char value) {
                        return value != 0;
                    }));
                    if (external) {
                        EXPECT_EQ(state, reference_state);
                        EXPECT_EQ(pixels, reference);
                    } else {
                        reference_state = state;
                        reference = pixels;
                    }
                }
            }
        }
    }
    ctx.frozen_replay = false;
    const auto dome = [&](bool expect_hit) {
        glBindFramebuffer(GL_FRAMEBUFFER, target.fbo);
        glDisable(GL_DEPTH_TEST);
        const auto draws = sky_draws;
        EXPECT_EQ(skybox.execute_dome(ctx,
                                      camera,
                                      {.cull_enabled = GL_TRUE},
                                      RenderProbe::Texture(ctx, "dome", target.tex)),
                  expect_hit);
        EXPECT_EQ(sky_draws, draws + (expect_hit ? 0U : 1U));
        return ReadTarget(target);
    };
    const auto original = dome(false);
    ctx.time_seconds += 1.f;
    EXPECT_EQ(original, dome(true));
    ctx.sun.intensity += .25f;
    EXPECT_EQ(original, dome(true));
    ctx.cloud_state.shadow_strength += .25f;
    EXPECT_EQ(original, dome(true));
    camera.Position.x += 512;
    dome(false);
    camera.Position.y += 100;
    dome(false);
    ctx.cloud_state.scroll_offset.x += .01f;
    dome(false);
    camera.Zoom += 1.f;
    dome(false);
    ctx.sky_day_factor = 0.f;
    dome(false);
    ctx.time_seconds += 1.f;
    const auto night = dome(false);
    EXPECT_EQ(night, dome(true));
    skybox.invalidate_dome();
    EXPECT_EQ(night, dome(false));
    {
        const auto off = PerfLeverSwitches::Parse("cloud_reuse");
        const PerfLeverProbe::Queries ids{};
        PerfLeverProbe switch_off(off, ids, [](std::uint32_t) {});
        EXPECT_EQ(night, dome(false));
        EXPECT_EQ(night, dome(false));
    }
    // Existing early validation remains a refusal before any GL state mutation.
    ctx.render_view = nullptr;
    ctx.camera = nullptr;
    const auto before = PassBoundaryState();
    EXPECT_THROW(lighting.execute(ctx, LightingPass::CallerState{}), std::invalid_argument);
    EXPECT_EQ(PassBoundaryState(), before);
    EXPECT_THROW(lighting.execute_external(ctx), std::invalid_argument);
    EXPECT_EQ(PassBoundaryState(), before);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(PassContext, FoliageKnownAndExternalEntriesAreEquivalentOnBothBackends) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    const auto target = MakeTarget(64, 64);
    struct TargetCleanup {
        RenderTarget target;
        ~TargetCleanup() {
            glDeleteFramebuffers(1, &target.fbo);
            glDeleteTextures(1, &target.tex);
        }
    } target_cleanup{target};
    Camera camera({8, 12.4f, 8}, {0, 1, 0}, 35, -18);
    RenderContext ctx;
    Luminumbra::Rendering::RenderResourceRegistry fixture_resources;
    ctx.registry = &fixture_resources;
    ctx.screen_width = ctx.screen_height = 64;
    ctx.fullscreen.scene.target = RenderProbe::Target(ctx, target.fbo);
    ctx.sun.direction = {0, -1, 0};
    ctx.sun.color = {1, 1, 1};
    ctx.sun.intensity = 1;
    ctx.moon_light_dir = {0, -1, 0};
    ctx.exposure = 1;
    ctx.sky_ambient_color = {.2f, .2f, .2f};
    const auto ground = +[](void*, float, float) {
        return FoliagePass::SurfaceSample{10, 0, 1, true};
    };
    FoliagePass::ChunkScatter chunk;
    chunk.density = 1;
    chunk.biome_id = 1;
    for (const bool gpu : {false, true}) {
        FoliagePass pass;
        struct PassCleanup {
            FoliagePass& pass;
            ~PassCleanup() {
                pass.destroy_compute();
                pass.destroy_buffers();
            }
        } cleanup{pass};
        pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
        pass.init_buffers();
        ASSERT_TRUE(pass.shader()->IsValid());
        ASSERT_TRUE(pass.load_scatter_set(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                                          "data/common/foliage/scatter_set.json"));
        if (gpu) {
            pass.init_compute(LUMINUMBRA_SOURCE_ROOT);
            ASSERT_TRUE(pass.gpu_scatter_active());
        }
        pass.rebuild_instances(
            {chunk}, ground, nullptr, camera.Position, FoliagePass::Preparation::Complete);
        for (const bool replay : {false, true}) {
            ctx.frozen_replay = replay;
            for (const GLboolean enabled : {GLboolean{GL_FALSE}, GLboolean{GL_TRUE}}) {
                std::vector<unsigned char> reference;
                std::array<GLint, 9> reference_state{};
                for (const bool external : {false, true}) {
                    glBindFramebuffer(GL_FRAMEBUFFER, target.fbo);
                    glClearColor(0, 0, 0, 0);
                    glClear(GL_COLOR_BUFFER_BIT);
                    if (enabled)
                        glEnable(GL_CULL_FACE);
                    else
                        glDisable(GL_CULL_FACE);
                    const FoliagePass::CallerState caller{.cull_enabled = enabled};
                    if (external)
                        pass.execute_external(ctx, camera);
                    else
                        pass.execute(ctx, camera, caller);
                    EXPECT_EQ(glIsEnabled(GL_CULL_FACE), enabled);
                    EXPECT_GT(pass.last_draw_calls(), 0u);
                    const auto state = PassBoundaryState();
                    const auto pixels = ReadTarget(target);
                    EXPECT_TRUE(std::any_of(pixels.begin(), pixels.end(), [](unsigned char value) {
                        return value != 0;
                    }));
                    if (external) {
                        EXPECT_EQ(state, reference_state);
                        EXPECT_EQ(pixels, reference);
                    } else {
                        reference_state = state;
                        reference = pixels;
                    }
                }
            }
        }
        // Missing target, disabled pass and missing shader all retain the no-op boundary.
        for (const int phase : {0, 1, 2}) {
            ctx.fullscreen.scene.target = phase == 0 ? RenderProbe::Rhi::TargetHandle{}
                                                     : RenderProbe::Target(ctx, target.fbo);
            pass.set_enabled(phase != 1);
            if (phase == 2)
                pass.reset_shader();
            const auto before = PassBoundaryState();
            EXPECT_EQ(pass.execute(ctx, camera, FoliagePass::CallerState{}), 0u);
            EXPECT_EQ(PassBoundaryState(), before);
            EXPECT_EQ(pass.execute_external(ctx, camera), 0u);
            EXPECT_EQ(PassBoundaryState(), before);
        }
        ctx.fullscreen.scene.target = RenderProbe::Target(ctx, target.fbo);
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(GBufferInstances, NewAndExistingBatchesRetryAbortedAppends) {
    using namespace Luminumbra::Rendering;
    struct Batch {
        StaticPropStreamSelection selection;
        std::vector<glm::mat4> matrices;
        std::vector<glm::vec3> tints;
    };
    for (const bool existing : {false, true}) {
        for (const bool matrix_written : {false, true}) {
            std::unordered_map<std::uint64_t, Batch> batches;
            if (existing) {
                auto& previous = BeginStaticPropBatch(batches, 1);
                ASSERT_TRUE(previous.selection.Select(2));
                previous.matrices.emplace_back(1.0f);
                previous.tints.emplace_back(1.0f);
                previous.selection.Finish();
                previous.selection.Begin();
            }
            auto& interrupted = BeginStaticPropBatch(batches, 1);
            ASSERT_TRUE(interrupted.selection.Select(7));
            interrupted.matrices.clear();
            interrupted.tints.clear();
            if (matrix_written)
                interrupted.matrices.emplace_back(1.0f);
            // Abort after selecting the ID, before either append or between
            // the two appends. The next frame must rewrite both streams.
            interrupted.selection.Begin();
            auto& retry = BeginStaticPropBatch(batches, 1);
            ASSERT_TRUE(retry.selection.Select(7));
            retry.matrices.resize(retry.selection.size() - 1);
            retry.tints.resize(retry.selection.size() - 1);
            retry.matrices.emplace_back(2.0f);
            retry.tints.emplace_back(0.5f);
            EXPECT_TRUE(retry.selection.Finish());
            ASSERT_EQ(retry.matrices.size(), 1u);
            ASSERT_EQ(retry.tints.size(), 1u);
            EXPECT_EQ(retry.matrices[0], glm::mat4(2.0f));
            EXPECT_EQ(retry.tints[0], glm::vec3(0.5f));
            retry.selection.Begin();
            EXPECT_FALSE(BeginStaticPropBatch(batches, 1).selection.Select(7));
            EXPECT_FALSE(retry.selection.Finish());
            retry.selection.Begin();
            EXPECT_TRUE(retry.selection.Finish()); // removal to an empty batch
        }
    }
}

TEST(GBufferInstances, TransformChangesRefreshCacheWithoutPopulationChanges) {
    using namespace Luminumbra::Rendering;
    namespace C = Luminumbra::Components;
    entt::registry registry;
    GBufferPass pass;
    const auto entity = registry.create();
    registry.emplace<C::TransformComponent>(entity).position = glm::vec3(0, -1000, 0);
    registry.emplace<C::StaticMeshComponent>(entity).meshPath = "arrow";
    EXPECT_EQ(pass.prepare_static_props(registry), 1u);
    ASSERT_NE(pass.cached_static_prop_model(entity), nullptr);
    EXPECT_EQ(glm::vec3((*pass.cached_static_prop_model(entity))[3]), glm::vec3(0, -1000, 0));
    registry.patch<C::TransformComponent>(entity, [](auto& transform) {
        transform.position = glm::vec3(2, 3, 4);
        transform.rotation = glm::angleAxis(glm::radians(90.0f), glm::vec3(0, 1, 0));
        transform.scale = glm::vec3(-2, 3, 4);
    });
    // Frozen replays must refuse pending changes without acknowledging them.
    EXPECT_THROW(pass.prepare_static_props(registry, true), std::logic_error);
    EXPECT_EQ(glm::vec3((*pass.cached_static_prop_model(entity))[3]), glm::vec3(0, -1000, 0));
    EXPECT_EQ(registry.view<C::StaticMeshComponent>().size(), 1u);
    EXPECT_EQ(pass.prepare_static_props(registry), 1u);
    const auto& transform = registry.get<C::TransformComponent>(entity);
    const glm::mat4 expected = glm::scale(glm::translate(glm::mat4(1), transform.position) *
                                              glm::mat4_cast(transform.rotation),
                                          transform.scale);
    ASSERT_NE(pass.cached_static_prop_model(entity), nullptr);
    EXPECT_EQ(*pass.cached_static_prop_model(entity), expected);
    // The returned rebuild count is a visited-instance oracle. Repeated frames
    // and edits to unrelated entities must never visit cached prop transforms.
    const auto unrelated = registry.create();
    registry.emplace<C::TransformComponent>(unrelated);
    for (int frame = 0; frame < 64; ++frame) {
        registry.patch<C::TransformComponent>(unrelated);
        EXPECT_EQ(pass.prepare_static_props(registry), 0u);
    }
    EXPECT_EQ(pass.prepare_static_props(registry, true), 0u);
    registry.remove<C::TransformComponent>(entity);
    EXPECT_EQ(pass.prepare_static_props(registry), 0u);
    EXPECT_EQ(pass.cached_static_prop_model(entity), nullptr);
    registry.emplace<C::TransformComponent>(entity);
    EXPECT_EQ(pass.prepare_static_props(registry), 1u);
    registry.patch<C::StaticMeshComponent>(entity, [](auto& mesh) {
        mesh.meshPath = "replacement";
        mesh.materialId = 5;
    });
    EXPECT_EQ(pass.prepare_static_props(registry), 1u);
    registry.remove<C::StaticMeshComponent>(entity);
    registry.emplace<C::StaticMeshComponent>(unrelated);
    EXPECT_EQ(pass.prepare_static_props(registry), 1u);
    EXPECT_EQ(pass.cached_static_prop_model(entity), nullptr);
    EXPECT_NE(pass.cached_static_prop_model(unrelated), nullptr);
    registry.destroy(unrelated);
    EXPECT_EQ(pass.prepare_static_props(registry), 0u);
    EXPECT_EQ(pass.cached_static_prop_model(unrelated), nullptr);
    registry.emplace<C::StaticMeshComponent>(entity);
    EXPECT_EQ(pass.prepare_static_props(registry), 1u);
    // Each pass tracks its own acknowledgement, and registry identity matters
    // even when its population and revision happen to match another registry.
    GBufferPass second_pass;
    EXPECT_EQ(second_pass.prepare_static_props(registry), 1u);
    EXPECT_EQ(pass.prepare_static_props(registry), 0u);
    entt::registry replacement;
    const auto replacement_entity = replacement.create();
    replacement.emplace<C::StaticMeshComponent>(replacement_entity);
    replacement.emplace<C::TransformComponent>(replacement_entity).position = glm::vec3(9);
    EXPECT_EQ(pass.prepare_static_props(replacement), 1u);
    ASSERT_NE(pass.cached_static_prop_model(replacement_entity), nullptr);
    EXPECT_EQ(glm::vec3((*pass.cached_static_prop_model(replacement_entity))[3]), glm::vec3(9));
}

// Streamed scatter loads and unloads cells every few seconds. A change must cost
// its own size and never the population, and the result must match a fresh cache.
TEST(GBufferInstances, StreamedCellsRebuildOnlyThemselvesAndMatchAFreshCache) {
    using namespace Luminumbra::Rendering;
    namespace C = Luminumbra::Components;
    entt::registry registry;
    GBufferPass pass;
    constexpr std::size_t kCell = 200, kCells = 40;
    std::vector<entt::entity> pool(kCell * kCells);
    registry.create(pool.begin(), pool.end());
    const auto load = [&](std::size_t cell, float x) {
        for (std::size_t i = 0; i < kCell; ++i) {
            const auto entity = pool[cell * kCell + i];
            registry.emplace<C::TransformComponent>(entity).position =
                glm::vec3(x + static_cast<float>(i % 16) * 8.0f, 0, static_cast<float>(i) * 0.6f);
            registry.emplace<C::StaticMeshComponent>(entity).meshPath =
                "part_" + std::to_string(i % 3);
        }
    };
    const auto unload = [&](std::size_t cell) {
        for (std::size_t i = 0; i < kCell; ++i)
            registry.remove<C::StaticMeshComponent, C::TransformComponent>(pool[cell * kCell + i]);
    };
    for (std::size_t cell = 0; cell < kCells; ++cell)
        load(cell, static_cast<float>(cell) * 128.0f);
    EXPECT_EQ(pass.prepare_static_props(registry), kCell * kCells);
    for (std::size_t step = 0; step < 3 * kCells; ++step) {
        const auto cell = step % kCells;
        unload(cell);
        EXPECT_EQ(pass.prepare_static_props(registry), 0u);
        EXPECT_EQ(pass.cached_static_prop_model(pool[cell * kCell]), nullptr);
        load(cell, static_cast<float>(kCells + step) * 128.0f);
        EXPECT_EQ(pass.prepare_static_props(registry), kCell);
        EXPECT_EQ(pass.prepare_static_props(registry), 0u);
    }
    GBufferPass fresh;
    EXPECT_EQ(fresh.prepare_static_props(registry), kCell * kCells);
    for (const auto entity : pool) {
        ASSERT_NE(pass.cached_static_prop_model(entity), nullptr);
        ASSERT_NE(fresh.cached_static_prop_model(entity), nullptr);
        ASSERT_EQ(*pass.cached_static_prop_model(entity), *fresh.cached_static_prop_model(entity));
    }
}

TEST(GBufferInstances, EmptyCachesAndBothRegistryLifetimesRemainValid) {
    using namespace Luminumbra::Rendering;
    namespace C = Luminumbra::Components;
    GBufferPass survivor;
    {
        entt::registry registry;
        EXPECT_THROW(survivor.prepare_static_props(registry, true), std::logic_error);
        EXPECT_EQ(survivor.prepare_static_props(registry), 0u);
        EXPECT_EQ(survivor.prepare_static_props(registry, true), 0u);
        {
            GBufferPass temporary;
            EXPECT_EQ(temporary.prepare_static_props(registry), 0u);
        }
        const auto entity = registry.create();
        registry.emplace<C::StaticMeshComponent>(entity);
        registry.emplace<C::TransformComponent>(entity);
        EXPECT_EQ(survivor.prepare_static_props(registry), 1u);
    }
    entt::registry replacement;
    EXPECT_EQ(survivor.prepare_static_props(replacement), 0u);
    EXPECT_EQ(survivor.prepare_static_props(replacement, true), 0u);
}

TEST(GBufferInstances, OffCentreSkinnedSphereUsesDrawRotationAndAbsoluteScale) {
    using namespace Luminumbra::Rendering;
    glm::vec4 planes[6];
    std::fill_n(planes, 6, glm::vec4(0, 0, 0, 1));
    planes[0] = glm::vec4(1, 0, 0, 0); // visible half-space: x >= 0
    const glm::vec4 local_sphere(0, 0, 2, 0.25f);
    for (const float axis_scale : {-4.0f, 4.0f}) {
        const auto rotation = glm::mat4_cast(
            glm::angleAxis(glm::radians(axis_scale < 0 ? -90.0f : 90.0f), glm::vec3(0, 1, 0)));
        glm::mat4 model =
            glm::scale(glm::translate(glm::mat4(1), glm::vec3(-8.5f, 0, 0)) * rotation,
                       glm::vec3(1, 2, axis_scale));
        const auto sphere = TransformInstanceSphere(model, local_sphere, 1.5f);
        EXPECT_NEAR(sphere.x, -0.5f, 0.00001f);
        EXPECT_FLOAT_EQ(sphere.w, 1.5f);
        EXPECT_FALSE(InstanceSphereCulled(sphere, planes));
        // The old centre (translation + local offset) would reject this draw.
        EXPECT_TRUE(InstanceSphereCulled(glm::vec4(-8.5f, 0, 2, 1.5f), planes));
        model[3].x -= 3.0f;
        EXPECT_TRUE(
            InstanceSphereCulled(TransformInstanceSphere(model, local_sphere, 1.5f), planes));
    }
    glm::mat4 collapsed(1.0f);
    collapsed = glm::scale(collapsed, glm::vec3(0));
    EXPECT_EQ(TransformInstanceSphere(collapsed, local_sphere, 1.5f), glm::vec4(0));
    EXPECT_FALSE(InstanceSphereCulled(glm::vec4(-1, 0, 0, 1), planes)); // tangent
    EXPECT_TRUE(InstanceSphereCulled(glm::vec4(-1.01f, 0, 0, 1), planes));
    for (glm::length_t axis = 0; axis < 3; ++axis) {
        glm::vec3 scale(0.5f);
        scale[axis] = -4.0f;
        EXPECT_FLOAT_EQ(InstanceAxisScale(glm::scale(glm::mat4(1), scale)), 4.0f);
    }
}

// Movement must invalidate both the spatial bounds (underground -> visible)
// and retained selection bytes (visible -> another visible pose).
void ExpectGBufferMovementInvalidatesCaches(auto& pass,
                                            auto& ctx,
                                            auto& camera,
                                            glm::vec4 (&planes)[6],
                                            entt::registry& entities,
                                            auto& input,
                                            const auto& readback) {
    using namespace Luminumbra::Rendering;
    constexpr unsigned extent = 32;
    planes[0] = glm::vec4(0, 1, 0, 2);
    for (const auto mode : {FarWorldMode::Legacy, FarWorldMode::Ladder}) {
        camera.SelectFarWorldPlane(mode);
        ctx.far_world_ladder = mode == FarWorldMode::Ladder;
        ctx.gbuffer_projection = camera.GetProjectionMatrix(extent, extent);
        input.far_selection = SelectFarWorld(mode, FarWorldPurpose::World, FarWorldRefusal::None);
        for (const float height : {-1000.0f, 0.0f, 0.25f}) {
            for (const auto entity : entities.view<Luminumbra::Components::StaticMeshComponent>()) {
                entities.patch<Luminumbra::Components::TransformComponent>(
                    entity, [height](auto& transform) { transform.position.y = height; });
            }
            pass.execute_external(ctx, entities, input);
            const auto data = readback();
            const auto depth_begin = data.begin() + extent * extent * 20;
            const auto covered =
                std::count_if(depth_begin, data.end(), [](float depth) { return depth > 0; });
            EXPECT_EQ(covered > 0, height >= 0);
            EXPECT_EQ(pass.static_prop_work().instances, height >= 0 ? 2u : 0u);
            if (height >= 0) {
                glm::mat4 uploaded(0);
                glGetNamedBufferSubData(
                    pass.instance_matrix_vbo(), 0, sizeof(uploaded), glm::value_ptr(uploaded));
                EXPECT_FLOAT_EQ(uploaded[3].y, height);
            }
        }
    }
}

TEST(PassContext, GBufferKnownAndExternalEntriesAreEquivalentOnBothBackends) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    namespace SH = Luminumbra::Client::ScenarioHarness;
    constexpr unsigned extent = 32;
    RenderResourceRegistry resources;
    GBufferPass pass;
    const GLuint material = MakeFloatTexture(1, 1, {.2f, .6f, .9f, 1});
    struct Cleanup {
        GBufferPass& pass;
        RenderResourceRegistry& resources;
        GLuint material;
        ~Cleanup() {
            pass.destroy_gbuffer(resources);
            pass.destroy_instanced_static_mesh();
            pass.destroy_skinned_mesh();
            glDeleteTextures(1, &material);
        }
    } cleanup{pass, resources, material};
    pass.init_geometry_shader(LUMINUMBRA_SOURCE_ROOT);
    pass.init_instanced_static_mesh(LUMINUMBRA_SOURCE_ROOT);
    pass.init_skinned_mesh(LUMINUMBRA_SOURCE_ROOT);
    pass.init_gbuffer(resources, extent, extent);
    entt::registry entities;
    for (const char* key : {"state_mesh", "state_leaf"}) {
        auto mesh = MeshLoader::CreateFromArrays({{{-.5f, -.5f, 0}, {0, 0, 1}, {0, 0}},
                                                  {{.5f, -.5f, 0}, {0, 0, 1}, {1, 0}},
                                                  {{0, .5f, 0}, {0, 0, 1}, {.5f, 1}}},
                                                 {0, 1, 2});
        ASSERT_NE(mesh, nullptr);
        pass.register_cached_mesh(key, std::move(mesh));
        const auto entity = entities.create();
        entities.emplace<Luminumbra::Components::TransformComponent>(entity).position =
            glm::vec3(std::strcmp(key, "state_mesh") == 0 ? -.6f : .6f, 0, -3);
        entities.emplace<Luminumbra::Components::StaticMeshComponent>(entity).meshPath = key;
    }
    Camera camera({0, 0, 0}, {0, 1, 0}, -90, 0);
    glm::vec4 planes[6];
    // All fixture triangles are visible; the pass still traverses its normal cull loop.
    std::fill_n(planes, 6, glm::vec4(0, 0, 0, 1));
    SH::IsolationConfig isolation;
    RenderContext ctx;
    ctx.camera = &camera;
    ctx.registry = &resources;
    ctx.screen_width = ctx.screen_height = extent;
    ctx.frustum_planes = planes;
    ctx.isolation = &isolation;
    ctx.material_lut = RenderProbe::Texture(ctx, "material_lut", material);
    GBufferPassInput input;
    input.root_path = LUMINUMBRA_SOURCE_ROOT;
    input.submit_terrain_chunks = [](const glm::vec4(&)[6]) {
        return TerrainSubmitStats{};
    };
    input.submit_ladder = [](const FarWorldPrepareDraw&) {
        return FarWorldSubmitStats{};
    };
    input.static_model_tex = [](const std::string&) -> const StaticModelTex* {
        return nullptr;
    };
    const auto readback = [&] {
        // Five RGBA attachments and depth, bounded by this 32 x 32 fixture.
        constexpr std::size_t pixels = extent * extent;
        std::vector<float> data(pixels * 21);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, RenderProbe::Framebuffer(pass.gbuffer()));
        for (unsigned attachment = 0; attachment < 5; ++attachment) {
            glReadBuffer(GL_COLOR_ATTACHMENT0 + attachment);
            glReadPixels(
                0, 0, extent, extent, GL_RGBA, GL_FLOAT, data.data() + pixels * 4 * attachment);
        }
        glReadPixels(0, 0, extent, extent, GL_DEPTH_COMPONENT, GL_FLOAT, data.data() + pixels * 20);
        return data;
    };
    for (const auto mode : {FarWorldMode::Legacy, FarWorldMode::Ladder}) {
        ASSERT_TRUE(pass.geometry_shader(mode)->IsValid());
        ASSERT_TRUE(pass.instanced_static_mesh_shader(mode)->IsValid());
        ASSERT_TRUE(pass.skinned_mesh_shader(mode)->IsValid());
        camera.SelectFarWorldPlane(mode);
        ctx.far_world_ladder = mode == FarWorldMode::Ladder;
        ctx.gbuffer_projection = camera.GetProjectionMatrix(extent, extent);
        input.far_selection = SelectFarWorld(mode, FarWorldPurpose::World, FarWorldRefusal::None);
        for (const bool replay : {false, true}) {
            ctx.frozen_replay = replay;
            for (const bool empty : {false, true}) {
                isolation.layer_mask = empty ? 0 : SH::IsolationLayer::All;
                for (const GLboolean enabled : {GLboolean{GL_FALSE}, GLboolean{GL_TRUE}}) {
                    std::vector<float> reference;
                    std::array<GLint, 9> reference_state{};
                    for (const bool external : {false, true}) {
                        glBindFramebuffer(GL_FRAMEBUFFER, 0);
                        glViewport(0, 0, extent, extent);
                        glClearColor(0, 0, 0, 0);
                        glDisable(GL_BLEND);
                        glDisable(GL_SCISSOR_TEST);
                        glCullFace(GL_BACK);
                        if (enabled) {
                            glEnable(GL_CULL_FACE);
                        } else {
                            glDisable(GL_CULL_FACE);
                        }
                        const GBufferPass::CallerState caller{.cull_enabled = enabled};
                        const auto stats = external ? pass.execute_external(ctx, entities, input)
                                                    : pass.execute(ctx, entities, input, caller);
                        EXPECT_EQ(stats.invalid_program_refusals, 0u);
                        EXPECT_EQ(glIsEnabled(GL_CULL_FACE), enabled);
                        const auto state = PassBoundaryState();
                        const auto data = readback();
                        const auto depth_begin = data.begin() + extent * extent * 20;
                        const auto covered = std::count_if(
                            depth_begin, data.end(), [](float depth) { return depth > 0; });
                        EXPECT_EQ(covered > 0, !empty);
                        if (external) {
                            EXPECT_EQ(state, reference_state);
                            EXPECT_EQ(data, reference);
                        } else {
                            reference_state = state;
                            reference = data;
                        }
                    }
                }
            }
        }
    }
    ctx.frozen_replay = false;
    isolation.layer_mask = SH::IsolationLayer::All;
    ExpectGBufferMovementInvalidatesCaches(pass, ctx, camera, planes, entities, input, readback);
    // Invalid authored input refuses before changing state or any target attachment.
    auto authored = std::make_shared<StaticDrawSnapshot>();
    authored->draws.emplace_back();
    input.authored_draws = authored;
    for (const GLboolean enabled : {GLboolean{GL_FALSE}, GLboolean{GL_TRUE}}) {
        if (enabled) {
            glEnable(GL_CULL_FACE);
        } else {
            glDisable(GL_CULL_FACE);
        }
        const auto pixels = readback();
        const auto before = PassBoundaryState();
        const GBufferPass::CallerState caller{.cull_enabled = enabled};
        EXPECT_THROW(pass.execute(ctx, entities, input, caller), std::invalid_argument);
        EXPECT_EQ(PassBoundaryState(), before);
        EXPECT_EQ(readback(), pixels);
        EXPECT_THROW(pass.execute_external(ctx, entities, input), std::invalid_argument);
        EXPECT_EQ(PassBoundaryState(), before);
        EXPECT_EQ(readback(), pixels);
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(PassContext, ParticleKnownAndExternalEntriesAreEquivalent) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    const auto target = MakeTarget(64, 64);
    const GLuint depth = MakeFloatTexture(1, 1, {0, 0, 0, 0});
    ParticlePass pass;
    struct Cleanup {
        ParticlePass& pass;
        RenderTarget target;
        GLuint depth;
        ~Cleanup() {
            pass.destroy_buffers();
            glDeleteFramebuffers(1, &target.fbo);
            glDeleteTextures(1, &target.tex);
            glDeleteTextures(1, &depth);
        }
    } cleanup{pass, target, depth};
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    pass.init_buffers();
    ASSERT_TRUE(pass.shader()->IsValid());
    Camera camera({0, 2, 0}, {0, 1, 0}, -90, 0);
    const std::vector<PointLight> lights;
    RenderContext ctx;
    Luminumbra::Rendering::RenderResourceRegistry fixture_resources;
    ctx.registry = &fixture_resources;
    ctx.screen_width = ctx.screen_height = 64;
    ctx.fullscreen.scene.target = RenderProbe::Target(ctx, target.fbo);
    ctx.fullscreen.sampled_depth = RenderProbe::Texture(ctx, "gbuffer_depth", depth);
    ctx.point_lights = &lights;
    ctx.sky_ambient_color = {.3f, .3f, .3f};
    for (const bool alpha : {false, true}) {
        pass.clear_emitters();
        const auto data_root =
            std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "data/common/particles";
        ASSERT_NE(pass.add_emitter(data_root / "fixture_sparkle.json", {0, 0, -4}),
                  ParticlePass::kInvalidEmitter);
        if (alpha) {
            ASSERT_NE(pass.add_emitter(data_root / "precip_snow.json", {0, -4, -12}),
                      ParticlePass::kInvalidEmitter);
        }
        pass.rebuild_emitter_descriptors(1337, 120);
        pass.update(.25f);
        ASSERT_GT(pass.frame_instance_count(), 0u);
        for (const bool replay : {false, true}) {
            ctx.frozen_replay = replay;
            for (const GLboolean enabled : {GLboolean{GL_FALSE}, GLboolean{GL_TRUE}}) {
                std::vector<unsigned char> reference;
                std::array<GLint, 9> reference_state{};
                for (const bool external : {false, true}) {
                    glBindFramebuffer(GL_FRAMEBUFFER, target.fbo);
                    glClearColor(0, 0, 0, 0);
                    glClear(GL_COLOR_BUFFER_BIT);
                    glDisable(GL_SCISSOR_TEST);
                    if (enabled) {
                        glEnable(GL_CULL_FACE);
                    } else {
                        glDisable(GL_CULL_FACE);
                    }
                    const ParticlePass::CallerState caller{.cull_enabled = enabled};
                    const auto drawn = external ? pass.execute_external(ctx, camera)
                                                : pass.execute(ctx, camera, caller);
                    EXPECT_EQ(drawn, pass.frame_instance_count());
                    EXPECT_EQ(glIsEnabled(GL_CULL_FACE), enabled);
                    const auto state = PassBoundaryState();
                    const auto pixels = ReadTarget(target);
                    EXPECT_TRUE(std::any_of(pixels.begin(), pixels.end(), [](unsigned char value) {
                        return value != 0;
                    }));
                    if (external) {
                        EXPECT_EQ(state, reference_state);
                        EXPECT_EQ(pixels, reference);
                    } else {
                        reference_state = state;
                        reference = pixels;
                    }
                }
            }
        }
    }
    // Missing target, empty instances, missing shader and destroyed buffers are true no-ops.
    for (const int phase : {0, 1, 2, 3}) {
        ctx.fullscreen.scene.target =
            phase == 0 ? RenderProbe::Rhi::TargetHandle{} : RenderProbe::Target(ctx, target.fbo);
        if (phase == 1) {
            pass.clear_emitters();
            pass.update(0);
        } else if (phase == 2) {
            pass.add_emitter(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                                 "data/common/particles/fixture_sparkle.json",
                             {0, 0, -4});
            pass.update(.25f);
            ASSERT_GT(pass.frame_instance_count(), 0u);
            pass.reset_shader();
        } else if (phase == 3) {
            pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
            ASSERT_TRUE(pass.shader()->IsValid());
            pass.destroy_buffers();
        }
        for (const GLboolean enabled : {GLboolean{GL_FALSE}, GLboolean{GL_TRUE}}) {
            if (enabled) {
                glEnable(GL_CULL_FACE);
            } else {
                glDisable(GL_CULL_FACE);
            }
            const auto before = PassBoundaryState();
            const auto pixels = ReadTarget(target);
            const ParticlePass::CallerState caller{.cull_enabled = enabled};
            EXPECT_EQ(pass.execute(ctx, camera, caller), 0u);
            EXPECT_EQ(PassBoundaryState(), before);
            EXPECT_EQ(ReadTarget(target), pixels);
            EXPECT_EQ(pass.execute_external(ctx, camera), 0u);
            EXPECT_EQ(PassBoundaryState(), before);
            EXPECT_EQ(ReadTarget(target), pixels);
        }
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

// Scoped override of an environment variable, restored on destruction, so the test
// does not inherit (or leak) a render-scale setting from the surrounding session.
class ScopedEnv {
public:
    ScopedEnv(const char* name, const char* value)
        : m_name(name) {
        if (const char* previous = std::getenv(name)) {
            m_had_previous = true;
            m_previous = previous;
        }
        assign(name, value);
    }
    ~ScopedEnv() {
        assign(m_name, m_had_previous ? m_previous.c_str() : nullptr);
    }

private:
    // setenv/unsetenv are POSIX only; MSVC provides _putenv_s, where an empty value
    // removes the variable.
    static void assign(const char* name, const char* value) {
#if defined(_WIN32)
        _putenv_s(name, value ? value : "");
#else
        if (value)
            setenv(name, value, 1);
        else
            unsetenv(name);
#endif
    }

    const char* m_name;
    bool m_had_previous = false;
    std::string m_previous;
};

TEST(PassContext, FloatDepthFramebuffersSurviveResizeAndRenderScaleChange) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    // Pin the render scale for the duration of the test so the expected attachment
    // sizes below hold regardless of the caller's environment.
    ScopedEnv pinned_scale("LUMIN_RENDER_SCALE", "1.0");
    // Establish the CONVENTIONAL depth state first: the assertions after startup
    // then prove that startup itself installed the reversed convention, rather than
    // observing state some earlier fixture happened to leave behind.
    glClipControl(GL_LOWER_LEFT, GL_NEGATIVE_ONE_TO_ONE);
    glDepthFunc(GL_LESS);
    glClearDepth(1.0);
    RenderPipeline pipeline;
    ASSERT_TRUE(pipeline.startup(64, 48, LUMINUMBRA_SOURCE_ROOT));
    const auto check = [&](int width, int height) {
        const auto& gbuffer = pipeline.gbuffer();
        const auto& lighting = pipeline.lighting_fbo();
        GLint value = 0;
        glBindTexture(GL_TEXTURE_2D, RenderProbe::DepthImage(gbuffer));
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_INTERNAL_FORMAT, &value);
        EXPECT_EQ(value, GL_DEPTH_COMPONENT32F);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &value);
        EXPECT_EQ(value, width);
        glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &value);
        EXPECT_EQ(value, height);
        std::array<float, 4> border{};
        glGetTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, border.data());
        EXPECT_EQ(border, (std::array<float, 4>{0, 0, 0, 0}));
        glBindRenderbuffer(GL_RENDERBUFFER, RenderProbe::DepthImage(lighting));
        glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_INTERNAL_FORMAT, &value);
        EXPECT_EQ(value, GL_DEPTH_COMPONENT32F);
        glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &value);
        EXPECT_EQ(value, width);
        glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &value);
        EXPECT_EQ(value, height);
        for (GLuint fbo : {RenderProbe::Framebuffer(gbuffer), RenderProbe::Framebuffer(lighting)}) {
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            EXPECT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
        }
        // Blitting depth requires matching formats, not just individually complete FBOs.
        glBindFramebuffer(GL_FRAMEBUFFER, RenderProbe::Framebuffer(gbuffer));
        glDepthMask(GL_TRUE);
        glClearDepth(0.125);
        glClear(GL_DEPTH_BUFFER_BIT);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, RenderProbe::Framebuffer(gbuffer));
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, RenderProbe::Framebuffer(lighting));
        glBlitFramebuffer(
            0, 0, width, height, 0, 0, width, height, GL_DEPTH_BUFFER_BIT, GL_NEAREST);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, RenderProbe::Framebuffer(lighting));
        float copied = 0;
        glReadPixels(width / 2, height / 2, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &copied);
        EXPECT_FLOAT_EQ(copied, 0.125f);
        glClearDepth(0.0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };
    GLint mode = 0, func = 0;
    GLdouble clear = 1;
    glGetIntegerv(GL_CLIP_DEPTH_MODE, &mode);
    glGetIntegerv(GL_DEPTH_FUNC, &func);
    glGetDoublev(GL_DEPTH_CLEAR_VALUE, &clear);
    EXPECT_EQ(mode, GL_ZERO_TO_ONE);
    EXPECT_EQ(func, GL_GREATER);
    EXPECT_DOUBLE_EQ(clear, 0.0);
    check(64, 48);
    pipeline.on_resize(80, 60);
    check(80, 60);
    pipeline.set_render_scale(0.5f);
    check(40, 30);
    pipeline.shutdown();
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(PassContext, GlassUsesSharedRenderbufferDepthAndSurvivesRecreation) {
    HiddenGlContext gl;
    if (!gl.ready())
        GTEST_SKIP() << gl.error();
    using namespace Luminumbra::Rendering;
    GlassOitPass pass;
    EXPECT_FALSE(pass.has_targets());
    Camera camera(glm::vec3(0, 0, 2));
    GLuint pane_vao = 0, quad_vao = 0;
    std::array<GLuint, 2> buffers{};
    glGenBuffers(2, buffers.data());
    glGenVertexArrays(1, &pane_vao);
    glBindVertexArray(pane_vao);
    constexpr float pane_vertices[] = {-1, -1, 0, 1, -1, 0, 1, 1, 0, -1, -1, 0, 1, 1, 0, -1, 1, 0};
    glBindBuffer(GL_ARRAY_BUFFER, buffers[0]);
    glBufferData(GL_ARRAY_BUFFER, sizeof(pane_vertices), pane_vertices, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), nullptr);
    glGenVertexArrays(1, &quad_vao);
    glBindVertexArray(quad_vao);
    constexpr float quad[] = {-1, -1, 0, 0, 0, 1, -1, 0, 1, 0, -1, 1, 0, 0, 1, 1, 1, 0, 1, 1};
    glBindBuffer(GL_ARRAY_BUFFER, buffers[1]);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), nullptr);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(
        1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float), reinterpret_cast<void*>(3 * sizeof(float)));
    std::vector<GlassPaneItem> panes(1);
    panes[0].model = glm::mat4(1);
    panes[0].tint = glm::vec3(0.2f, 0.8f, 0.3f);
    panes[0].thickness = 1;
    RenderResourceRegistry pane_resources;
    GlassOitPassInput input{
        &panes, RenderProbe::Pane(pane_resources, pane_vao), LUMINUMBRA_SOURCE_ROOT};
    for (int extent : {16, 32}) {
        const RenderTarget target = MakeTarget(extent, extent);
        const GLuint opaque = MakeFloatTexture(
            extent,
            extent,
            std::vector<float>(
                static_cast<std::size_t>(extent) * static_cast<std::size_t>(extent) * 4, 0.8f));
        GLuint depth = 0;
        glGenRenderbuffers(1, &depth);
        glBindRenderbuffer(GL_RENDERBUFFER, depth);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT32F, extent, extent);
        glBindFramebuffer(GL_FRAMEBUFFER, target.fbo);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
        ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
        RenderContext ctx;
        ctx.registry = &pane_resources;
        ctx.camera = &camera;
        ctx.screen_width = static_cast<unsigned>(extent);
        ctx.screen_height = static_cast<unsigned>(extent);
        ctx.fullscreen.scene.target = RenderProbe::Target(ctx, target.fbo);
        ctx.fullscreen.scene.depth = RenderProbe::Depth(ctx, depth);
        ctx.fullscreen.scene.opaque = RenderProbe::Texture(ctx, "opaque_scene", opaque);
        ctx.fullscreen.quad = RenderProbe::Quad(ctx, quad_vao);
        // Convert the synthetic identity projection's [-1,1] clip depth to
        // reversed [1,0], preserving the pane's screen footprint and depth .5.
        ctx.projection[2][2] = -0.5f;
        ctx.projection[3][2] = 0.5f;
        // A .75 foreground surface hides the pane; cleared sky at 0 admits it.
        for (bool occluded : {true, false}) {
            glBindFramebuffer(GL_FRAMEBUFFER, target.fbo);
            glDepthMask(GL_TRUE);
            glClearDepth(occluded ? 0.75 : 0.0);
            glClearColor(0.8f, 0.8f, 0.8f, 1);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            pass.execute_accum(ctx, input);
            EXPECT_TRUE(pass.has_targets());
            pass.execute_resolve(ctx, input);
            EXPECT_EQ(glGetError(), GL_NO_ERROR);
            const auto pixels = ReadTarget(target);
            const std::size_t center =
                (static_cast<std::size_t>(extent / 2) * static_cast<std::size_t>(extent) +
                 static_cast<std::size_t>(extent / 2)) *
                4;
            if (occluded) {
                for (int channel = 0; channel < 3; ++channel) {
                    EXPECT_NEAR(pixels[center + static_cast<std::size_t>(channel)], 204, 1);
                }
            } else {
                EXPECT_LT(pixels[center], 100) << "visible glass must tint the lit scene";
                EXPECT_GT(pixels[center + 1], pixels[center] + 60);
            }
        }
        // A spatially varying background must stay registered with the pane when
        // the output resolution changes independently of the internal OIT extent.
        std::vector<float> background(static_cast<std::size_t>(extent) *
                                      static_cast<std::size_t>(extent) * 4);
        for (int y = 0; y < extent; ++y) {
            for (int x = 0; x < extent; ++x) {
                const auto offset =
                    (static_cast<std::size_t>(y) * static_cast<std::size_t>(extent) +
                     static_cast<std::size_t>(x)) *
                    4;
                background[offset] = static_cast<float>(x) / static_cast<float>(extent - 1);
                background[offset + 1] = static_cast<float>(y) / static_cast<float>(extent - 1);
                background[offset + 2] = 0.2f;
                background[offset + 3] = 1.0f;
            }
        }
        glBindTexture(GL_TEXTURE_2D, opaque);
        glTexSubImage2D(
            GL_TEXTURE_2D, 0, 0, 0, extent, extent, GL_RGBA, GL_FLOAT, background.data());
        panes[0].tint = glm::vec3(1.0f);
        ctx.internal_width = static_cast<unsigned>(extent);
        ctx.internal_height = static_cast<unsigned>(extent);
        std::vector<unsigned char> full_scale;
        for (int output_multiple : {1, 2, 4}) {
            SCOPED_TRACE(output_multiple);
            ctx.screen_width = static_cast<unsigned>(extent * output_multiple);
            ctx.screen_height = static_cast<unsigned>(extent * output_multiple);
            glBindFramebuffer(GL_FRAMEBUFFER, target.fbo);
            glDepthMask(GL_TRUE);
            glClearDepth(0.0);
            glClearColor(0, 0, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            pass.execute_accum(ctx, input);
            pass.execute_resolve(ctx, input);
            EXPECT_EQ(glGetError(), GL_NO_ERROR);
            const auto pixels = ReadTarget(target);
            if (output_multiple == 1) {
                full_scale = pixels;
                const std::size_t near_corner =
                    (static_cast<std::size_t>(extent / 4) * static_cast<std::size_t>(extent) +
                     static_cast<std::size_t>(extent / 4)) *
                    4;
                const std::size_t far_corner =
                    (static_cast<std::size_t>(3 * extent / 4) * static_cast<std::size_t>(extent) +
                     static_cast<std::size_t>(3 * extent / 4)) *
                    4;
                EXPECT_GT(pixels[far_corner], pixels[near_corner] + 60);
                EXPECT_GT(pixels[far_corner + 1], pixels[near_corner + 1] + 60);
            } else {
                EXPECT_EQ(pixels, full_scale)
                    << "glass refraction must use the internal scene's pixel coordinates";
            }
        }
        panes[0].tint = glm::vec3(0.2f, 0.8f, 0.3f);
        pass.destroy(); // the pipeline destroys OIT before replacing its shared depth on resize
        EXPECT_FALSE(pass.has_targets());
        glDeleteRenderbuffers(1, &depth);
        glDeleteTextures(1, &opaque);
        glDeleteTextures(1, &target.tex);
        glDeleteFramebuffers(1, &target.fbo);
    }
    glDeleteVertexArrays(1, &pane_vao);
    glDeleteVertexArrays(1, &quad_vao);
    glDeleteBuffers(2, buffers.data());
}

TEST(PassContext, DebugViewAlbedoModeReadsGbufferAlbedoFromContext) {
    HiddenGlContext gl;
    if (!gl.ready())
        GTEST_SKIP() << gl.error();

    DebugViewPass pass;
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    pass.init_buffers();

    // A distinctive flat albedo the Albedo debug mode should echo verbatim.
    const int W = 16, H = 16;
    std::vector<float> albedo(static_cast<std::size_t>(W) * H * 4);
    for (std::size_t i = 0; i < static_cast<std::size_t>(W) * H; ++i) {
        albedo[i * 4 + 0] = 0.30f;
        albedo[i * 4 + 1] = 0.60f;
        albedo[i * 4 + 2] = 0.90f;
        albedo[i * 4 + 3] = 1.0f;
    }
    const std::vector<float> zeros(static_cast<std::size_t>(W) * H * 4, 0.0f);
    const GLuint albedoTex = MakeFloatTexture(W, H, albedo);
    const GLuint zeroTex = MakeFloatTexture(W, H, zeros);

    RenderTarget rt = MakeTarget(W, H);

    RenderContext ctx;
    Luminumbra::Rendering::RenderResourceRegistry fixture_resources;
    ctx.registry = &fixture_resources;
    ctx.camera = nullptr; // near/far fall back to defaults (unused in Albedo mode)
    ctx.screen_width = W;
    ctx.screen_height = H;
    ctx.gbuffer_albedo = RenderProbe::Texture(ctx, "gbuffer_albedo", albedoTex);
    ctx.gbuffer_position = RenderProbe::Texture(ctx, "gbuffer_position", zeroTex);
    ctx.gbuffer_normal = RenderProbe::Texture(ctx, "gbuffer_normal", zeroTex);
    ctx.fullscreen.sampled_depth = RenderProbe::Texture(ctx, "gbuffer_depth", zeroTex);

    // OFF (mode None): true no-op, the target stays cleared black.
    pass.set_mode(DebugViewPass::None);
    glBindFramebuffer(GL_FRAMEBUFFER, rt.fbo);
    glViewport(0, 0, W, H);
    pass.execute(ctx);
    glFinish();
    {
        const auto px = ReadTarget(rt);
        EXPECT_EQ(px[0], 0) << "mode None must be a no-op";
        EXPECT_EQ(px[1], 0);
        EXPECT_EQ(px[2], 0);
    }

    // ON (Albedo): the pass samples ctx.gbuffer_albedo and writes it out.
    pass.set_mode(DebugViewPass::Albedo);
    glBindFramebuffer(GL_FRAMEBUFFER, rt.fbo);
    glViewport(0, 0, W, H);
    pass.execute(ctx);
    glFinish();
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    const auto px = ReadTarget(rt);
    // 0.30/0.60/0.90 -> ~77/153/230 in 8-bit; allow generous slack for gamma/encoding.
    EXPECT_NEAR(px[0], 77, 24) << "Albedo mode should echo ctx.gbuffer_albedo.r";
    EXPECT_NEAR(px[1], 153, 24) << "Albedo mode should echo ctx.gbuffer_albedo.g";
    EXPECT_NEAR(px[2], 230, 24) << "Albedo mode should echo ctx.gbuffer_albedo.b";

    pass.destroy_buffers();
    glDeleteTextures(1, &albedoTex);
    glDeleteTextures(1, &zeroTex);
}

TEST(PassContext, GroundDecalTintsFromContextPositionAndScentMirror) {
    HiddenGlContext gl;
    if (!gl.ready())
        GTEST_SKIP() << gl.error();

    GroundDecalPass pass;
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    pass.init_buffers();

    // A 16-cell food-only scent mirror over a 16x16 world span at origin (0,0).
    const int CELLS = 16;
    ScentFieldRenderMirror mirror;
    mirror.resize(CELLS);
    mirror.cell_size = 1.0f;
    mirror.origin_x = 0.0f;
    mirror.origin_z = 0.0f;
    mirror.valid = true;
    mirror.any_scent = true;
    for (std::size_t k = 0; k < static_cast<std::size_t>(CELLS) * CELLS; ++k) {
        mirror.rg[k * 2 + 0] = 5.0f; // strong food trail (R); home (G) left at 0
    }

    // View-space positions covering the whole [0,16] world span (camera == identity),
    // so every screen pixel projects into the grid. y = 1 keeps dot(viewPos)>0.
    const int W = 32, H = 32;
    std::vector<float> pos(static_cast<std::size_t>(W) * H * 4);
    for (int j = 0; j < H; ++j) {
        for (int i = 0; i < W; ++i) {
            const std::size_t o =
                (static_cast<std::size_t>(j) * W + static_cast<std::size_t>(i)) * 4;
            pos[o + 0] = (static_cast<float>(i) + 0.5f) / W * 16.0f; // world X in [0,16]
            pos[o + 1] = 1.0f; // nonzero -> not rejected as sky
            pos[o + 2] = (static_cast<float>(j) + 0.5f) / H * 16.0f; // world Z in [0,16]
            pos[o + 3] = 1.0f;
        }
    }
    const GLuint posTex = MakeFloatTexture(W, H, pos);

    RenderTarget rt = MakeTarget(W, H);

    RenderContext ctx;
    Luminumbra::Rendering::RenderResourceRegistry fixture_resources;
    ctx.registry = &fixture_resources;
    ctx.camera = nullptr; // inverse_view falls back to identity -> world == view
    ctx.screen_width = W;
    ctx.screen_height = H;
    ctx.gbuffer_position = RenderProbe::Texture(ctx, "gbuffer_position", posTex);

    // update_scent uploads the RG16F mirror and flips active on.
    pass.update_scent(mirror);
    ASSERT_TRUE(pass.active());

    // The host sets additive blend before the decal draw (mirrors RenderPipeline).
    glBindFramebuffer(GL_FRAMEBUFFER, rt.fbo);
    glViewport(0, 0, W, H);
    glDisable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE);
    pass.execute(ctx);
    glDisable(GL_BLEND);
    glFinish();
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));

    const auto px = ReadTarget(rt);
    // Amber FOOD_COLOR (0.95,0.62,0.18) at full intensity -> R clearly dominant, non-black.
    std::size_t tinted = 0;
    for (std::size_t p = 0; p < static_cast<std::size_t>(W) * H; ++p) {
        if (px[p * 4 + 0] > 80 && px[p * 4 + 0] > px[p * 4 + 2])
            ++tinted;
    }
    EXPECT_GT(tinted, static_cast<std::size_t>(W) * H / 2)
        << "food trail should tint most of the ground amber";

    // No-op guard: an all-zero (any_scent=false) mirror deactivates the pass.
    ScentFieldRenderMirror empty;
    empty.resize(CELLS);
    empty.valid = true;
    empty.any_scent = false;
    pass.update_scent(empty);
    EXPECT_FALSE(pass.active());
    RenderTarget rt2 = MakeTarget(W, H);
    glBindFramebuffer(GL_FRAMEBUFFER, rt2.fbo);
    glViewport(0, 0, W, H);
    pass.execute(ctx);
    glFinish();
    const auto px2 = ReadTarget(rt2);
    EXPECT_EQ(px2[0], 0) << "inactive mirror must be a no-op";

    pass.destroy_buffers();
    glDeleteTextures(1, &posTex);
}

TEST(PassContext, ShadowCascadesDiscardPreviousFrameDepth) {
    HiddenGlContext gl;
    if (!gl.ready())
        GTEST_SKIP() << gl.error();

    using namespace Luminumbra::Rendering;
    RenderResourceRegistry registry;
    ShadowPass pass;
    constexpr int resolution = 8;
    pass.shadow_map().resolution = resolution;
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    pass.init_shadow_map(registry);
    ASSERT_NE(RenderProbe::Framebuffer(pass.shadow_map()), 0u);
    ASSERT_EQ(glGetError(), GL_NO_ERROR) << "shadow initialization must use complete framebuffers";
    std::vector<unsigned char> tint(resolution * resolution * ShadowMap::CASCADE_COUNT * 4);
    glBindTexture(GL_TEXTURE_2D_ARRAY,
                  RenderProbe::Name(pass.shadow_map(), pass.shadow_map().targets.tint));
    glGetTexImage(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA, GL_UNSIGNED_BYTE, tint.data());
    EXPECT_TRUE(std::all_of(tint.begin(), tint.end(), [](unsigned char v) { return v == 255; }))
        << "empty shadow tint must transmit all light in every cascade";

    ShadowPassInput input;
    input.light_space_matrices.assign(ShadowMap::CASCADE_COUNT, glm::mat4(1.0f));
    input.submit_terrain = [](const glm::vec4* planes) {
        GLint mode = 0, func = 0;
        glGetIntegerv(GL_CLIP_DEPTH_MODE, &mode);
        glGetIntegerv(GL_DEPTH_FUNC, &func);
        EXPECT_EQ(mode, GL_NEGATIVE_ONE_TO_ONE);
        EXPECT_EQ(func, GL_LESS);
        EXPECT_FLOAT_EQ(planes[4].w, 1.0f); // identity light matrix: near at -1
        EXPECT_FLOAT_EQ(planes[5].w, 1.0f); // far at +1
        return TerrainSubmitStats{};
    };
    const RenderContext ctx;
    std::vector<float> depths(resolution * resolution * ShadowMap::CASCADE_COUNT);
    for (int frame = 0; frame < 3; ++frame) {
        // An occluder from the previous frame has left every cascade occupied.
        // The next empty frame must restore visibility in every layer.
        const float stale_depth = 0.2f + 0.1f * static_cast<float>(frame);
        glClearTexImage(RenderProbe::Name(pass.shadow_map(), pass.shadow_map().targets.depth),
                        0,
                        GL_DEPTH_COMPONENT,
                        GL_FLOAT,
                        &stale_depth);
        glDepthMask(GL_FALSE); // A preceding transparent pass may disable writes.
        glClearDepth(0.0);     // The shadow pass owns its depth-clear convention.
        pass.execute_external(ctx, input);
        GLint mode = 0, func = 0;
        GLdouble clear = 1;
        glGetIntegerv(GL_CLIP_DEPTH_MODE, &mode);
        glGetIntegerv(GL_DEPTH_FUNC, &func);
        glGetDoublev(GL_DEPTH_CLEAR_VALUE, &clear);
        EXPECT_EQ(mode, GL_ZERO_TO_ONE);
        EXPECT_EQ(func, GL_GREATER);
        EXPECT_DOUBLE_EQ(clear, 0.0);
        glBindTexture(GL_TEXTURE_2D_ARRAY,
                      RenderProbe::Name(pass.shadow_map(), pass.shadow_map().targets.depth));
        glGetTexImage(GL_TEXTURE_2D_ARRAY, 0, GL_DEPTH_COMPONENT, GL_FLOAT, depths.data());
        ASSERT_EQ(glGetError(), GL_NO_ERROR);
        for (int cascade = 0; cascade < ShadowMap::CASCADE_COUNT; ++cascade) {
            const auto begin = depths.begin() + cascade * resolution * resolution;
            EXPECT_TRUE(std::all_of(
                begin, begin + resolution * resolution, [](float v) { return v == 1.0f; }))
                << "frame " << frame << ", cascade " << cascade;
        }
    }
    pass.destroy_shadow_map(registry);
}

TEST(ShadowCascadeSchedule, ShadowPassSkipsUnscheduledCascadesAndPresetsFeedTheSchedule) {
    using namespace Luminumbra::Rendering;
    using namespace luminumbra::core;
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    GraphicsSettings settings;
    ASSERT_TRUE(SelectGraphicsPreset(settings, GraphicsPreset::Low));
    ResolvedGraphics resolved;
    std::string error;
    ASSERT_TRUE(ResolveGraphics(settings, {}, resolved, error)) << error;
    RenderPipeline pipeline;
    ASSERT_TRUE(pipeline.apply_graphics(resolved));
    auto& pass = TerrainCullingTestPeer::InitShadow(pipeline, LUMINUMBRA_SOURCE_ROOT, 8);
    ShadowPassInput input;
    input.light_space_matrices.assign(ShadowMap::CASCADE_COUNT, glm::mat4(1));
    input.submit_terrain = [](const glm::vec4*) {
        return TerrainSubmitStats{.draws = 1};
    };
    std::vector<glm::mat4> expected(ShadowMap::CASCADE_COUNT, glm::mat4(1));
    const auto render = [&](ShadowCascadeSchedule::Mask due) {
        const auto stats = pass.execute_external({}, input);
        const auto& stored = pass.shadow_map().light_space_matrices;
        ASSERT_EQ(stored.size(), due.size());
        for (std::size_t i = 0; i < due.size(); ++i) {
            if (due[i]) {
                expected[i] = input.light_space_matrices[i];
            }
            EXPECT_EQ(stats[i].draws, due[i] ? 1u : 0u) << i;
            EXPECT_EQ(stored[i], expected[i]) << i;
        }
    };
    render({true, true, true, true});
    ++input.frame_index;
    for (auto& matrix : input.light_space_matrices) {
        matrix[3].x = .5f;
    }
    render({true, true, false, false});
    input.force_full_refresh = true;
    render({true, true, true, true});
    input.force_full_refresh = false;
    ++input.frame_index;
    for (auto& matrix : input.light_space_matrices) {
        matrix[3].x = 1.f;
    }
    render({true, false, true, false});
}

TEST(PassContext, ShadowReuseInvalidatesMovedCastersLightCameraAndIndividualLayers) {
    using namespace Luminumbra::Rendering;
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    RenderResourceRegistry registry;
    ShadowPass pass;
    pass.shadow_map().resolution = 8;
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(pass.init_shadow_map(registry));
    ShadowPassInput input;
    input.terrain_revision = 1;
    input.light_space_matrices.assign(ShadowMap::CASCADE_COUNT, glm::mat4(1));
    // A triangle covering the atlas, translated with the same instance
    // origin attribute used by the live chunk caster shader.
    constexpr auto triangle = std::to_array<float>({-2, -2, 0, 6, -2, 0, -2, 6, 0});
    GLuint vao = 0, vertices = 0;
    glCreateVertexArrays(1, &vao);
    glCreateBuffers(1, &vertices);
    glNamedBufferStorage(vertices, sizeof(triangle), triangle.data(), 0);
    glVertexArrayVertexBuffer(vao, 0, vertices, 0, 3 * sizeof(float));
    glVertexArrayAttribFormat(vao, 0, 3, GL_FLOAT, GL_FALSE, 0);
    glEnableVertexArrayAttrib(vao, 0);
    int draws = 0;
    float caster_depth = .25f;
    input.submit_terrain = [&](const glm::vec4*) {
        glBindVertexArray(vao);
        glVertexAttrib3f(3, 0, 0, 2 * caster_depth - 1);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glBindVertexArray(0);
        ++draws;
        return TerrainSubmitStats{};
    };
    const auto run = [&](int count) {
        draws = 0;
        ++input.frame_index;
        pass.execute_external({}, input);
        EXPECT_EQ(draws, count);
        std::array<float, 8 * 8 * ShadowMap::CASCADE_COUNT> image{};
        glGetTextureImage(Rhi::Gl::Resources::texture_name(registry, "shadow_depth_cascades"),
                          0,
                          GL_DEPTH_COMPONENT,
                          GL_FLOAT,
                          static_cast<GLsizei>(sizeof(image)),
                          image.data());
        for (auto depth : image)
            EXPECT_FLOAT_EQ(depth, caster_depth);
    };
    run(4);
    run(0);
    input.light_space_matrices[2][3].x = .01f;
    run(1);
    caster_depth = .75f;
    ++*input.terrain_revision;
    run(4);
    run(0);
    input.light_direction.x += .001f;
    run(4);
    input.camera_position.z += .01f;
    run(4);
    run(0);
    input.force_full_refresh = true;
    run(4);
    input.force_full_refresh = false;
    run(4);
    run(0);
    const auto off = PerfLeverSwitches::Parse("shadow_reuse");
    const PerfLeverProbe::Queries ids{};
    PerfLeverProbe switch_off(off, ids, [](std::uint32_t) {});
    run(4);
    run(4);
    glDeleteVertexArrays(1, &vao);
    glDeleteBuffers(1, &vertices);
    pass.destroy_shadow_map(registry);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(PassContext, ShadowTreeCasterPresetGate) {
    using luminumbra::core::GraphicsPreset;
    using Luminumbra::Rendering::TreeCastersForPreset;
    static_assert(!TreeCastersForPreset(GraphicsPreset::Low));
    static_assert(TreeCastersForPreset(GraphicsPreset::Medium));
    static_assert(TreeCastersForPreset(GraphicsPreset::High));
    static_assert(TreeCastersForPreset(GraphicsPreset::Ultra));
    EXPECT_FALSE(TreeCastersForPreset(GraphicsPreset::Low));
    EXPECT_TRUE(TreeCastersForPreset(GraphicsPreset::Medium));
    EXPECT_TRUE(TreeCastersForPreset(GraphicsPreset::High));
    EXPECT_TRUE(TreeCastersForPreset(GraphicsPreset::Ultra));
}

TEST(PassContext, ShadowTreeCasterLeafCardCastsDappledShadowAndRespectsGates) {
    HiddenGlContext gl;
    if (!gl.ready()) {
        GTEST_SKIP() << gl.error();
    }
    using namespace Luminumbra::Rendering;
    RenderResourceRegistry registry;
    ShadowPass pass;
    constexpr int resolution = 16;
    constexpr int layerPixels = resolution * resolution;
    pass.shadow_map().resolution = resolution;
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(pass.init_shadow_map(registry));
    auto mesh = MeshLoader::CreateFromArrays({{{-.5f, -.5f, 0}, {0, 0, 1}, {0, 0}},
                                              {{.5f, -.5f, 0}, {0, 0, 1}, {1, 0}},
                                              {{.5f, .5f, 0}, {0, 0, 1}, {1, 1}},
                                              {{-.5f, .5f, 0}, {0, 0, 1}, {0, 1}}},
                                             {0, 1, 2, 2, 3, 0});
    ASSERT_NE(mesh, nullptr);
    GLuint matrixVbo = 0, texture = 0;
    glGenBuffers(1, &matrixVbo);
    glGenTextures(1, &texture);
    struct Cleanup {
        ShadowPass& pass;
        RenderResourceRegistry& registry;
        GLuint matrix_vbo;
        GLuint texture;
        ~Cleanup() {
            glDeleteBuffers(1, &matrix_vbo);
            glDeleteTextures(1, &texture);
            pass.destroy_shadow_map(registry);
        }
    } cleanup{pass, registry, matrixVbo, texture};
    glm::mat4 model(1.0f);
    glBindVertexArray(Luminumbra::Rendering::Rhi::Gl::Resources::mesh_names(mesh->geometry()).vao);
    glBindBuffer(GL_ARRAY_BUFFER, matrixVbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(model), glm::value_ptr(model), GL_STATIC_DRAW);
    for (GLuint column = 0; column < 4; ++column) {
        glEnableVertexAttribArray(3 + column);
        glVertexAttribPointer(3 + column,
                              4,
                              GL_FLOAT,
                              GL_FALSE,
                              sizeof(glm::mat4),
                              reinterpret_cast<void*>(sizeof(glm::vec4) * column));
        glVertexAttribDivisor(3 + column, 1);
    }
    glBindVertexArray(0);
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D_ARRAY, texture);
    const std::array<unsigned char, 8> pixels{255, 255, 255, 255, 255, 255, 255, 0};
    glTexImage3D(
        GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, 2, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    std::array<int, ShadowMap::CASCADE_COUNT> casterCalls{};
    int terrainCalls = 0;
    int alphaTest = 2;
    const auto drawCaster = [&](Shader& caster, int cascade) {
        ASSERT_GE(cascade, 0);
        ASSERT_LT(cascade, kTreeCasterCascades);
        ++casterCalls[static_cast<std::size_t>(cascade)];
        caster.setInt("u_alphaTest", alphaTest);
        caster.setInt("u_albedoLayer", 0);
        caster.setFloat("u_windStrength", 0.0f);
        caster.setFloat("u_time", 0.0f);
        glDisable(GL_CULL_FACE);
        glBindVertexArray(
            Luminumbra::Rendering::Rhi::Gl::Resources::mesh_names(mesh->geometry()).vao);
        glDrawElementsInstanced(GL_TRIANGLES, 6, GL_UNSIGNED_INT, nullptr, 1);
        glBindVertexArray(0);
    };
    pass.set_tree_caster_draw(drawCaster);
    ShadowPassInput input;
    input.light_space_matrices.assign(ShadowMap::CASCADE_COUNT, glm::mat4(1.0f));
    input.submit_terrain = [&](const glm::vec4*) {
        ++terrainCalls;
        GLint program = 0, face = 0, depth = 0, clip = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        glGetIntegerv(GL_CULL_FACE_MODE, &face);
        glGetIntegerv(GL_DEPTH_FUNC, &depth);
        glGetIntegerv(GL_CLIP_DEPTH_MODE, &clip);
        EXPECT_EQ(static_cast<GLuint>(program), RenderProbe::Program(pass.shader()->handle()));
        EXPECT_EQ(face, GL_FRONT);
        EXPECT_EQ(glIsEnabled(GL_CULL_FACE), GL_TRUE);
        EXPECT_EQ(depth, GL_LESS);
        EXPECT_EQ(clip, GL_NEGATIVE_ONE_TO_ONE);
        return TerrainSubmitStats{};
    };
    RenderContext ctx;
    std::array<float, layerPixels * ShadowMap::CASCADE_COUNT> depths{};
    const auto runFrame = [&](bool expectCasters) {
        casterCalls.fill(0);
        terrainCalls = 0;
        glEnable(GL_CULL_FACE);
        glCullFace(GL_BACK);
        pass.execute_external(ctx, input);
        EXPECT_EQ(terrainCalls, ShadowMap::CASCADE_COUNT);
        glBindTexture(GL_TEXTURE_2D_ARRAY,
                      RenderProbe::Name(pass.shadow_map(), pass.shadow_map().targets.depth));
        glGetTexImage(GL_TEXTURE_2D_ARRAY, 0, GL_DEPTH_COMPONENT, GL_FLOAT, depths.data());
        // Reading the depth array replaced unit 3's alpha texture binding.
        glBindTexture(GL_TEXTURE_2D_ARRAY, texture);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        for (int cascade = 0; cascade < ShadowMap::CASCADE_COUNT; ++cascade) {
            SCOPED_TRACE(cascade);
            const bool casts = expectCasters && cascade < kTreeCasterCascades;
            EXPECT_EQ(casterCalls[static_cast<std::size_t>(cascade)], casts ? 1 : 0);
            const auto begin = depths.begin() + cascade * layerPixels;
            if (!casts) {
                EXPECT_TRUE(
                    std::all_of(begin, begin + layerPixels, [](float d) { return d == 1.0f; }));
            } else if (alphaTest == 2) {
                EXPECT_LT(begin[8 * resolution + 8], 1.0f);
                EXPECT_FLOAT_EQ(begin[4 * resolution + 4], 1.0f);
                EXPECT_FLOAT_EQ(begin[0], 1.0f);
            } else if (alphaTest == 3) {
                EXPECT_LT(begin[8 * resolution + 5], 1.0f);
                EXPECT_FLOAT_EQ(begin[8 * resolution + 10], 1.0f);
            } else {
                EXPECT_LT(begin[8 * resolution + 5], 1.0f);
                EXPECT_LT(begin[8 * resolution + 10], 1.0f);
            }
        }
    };
    EXPECT_FALSE(pass.tree_casters_enabled());
    runFrame(false);
    pass.set_tree_casters_enabled(true);
    runFrame(true);
    alphaTest = 3;
    runFrame(true);
    alphaTest = 0;
    runFrame(true);
    ctx.frozen_replay = true;
    runFrame(false);
    ctx.frozen_replay = false;
    pass.set_tree_casters_enabled(false);
    runFrame(false);
    pass.set_tree_casters_enabled(true);
    pass.set_cascade_update_intervals({1, 2, 8, 8});
    input.frame_index = 101;
    runFrame(true);
    alphaTest = 3;
    input.frame_index = 102;
    casterCalls.fill(0);
    terrainCalls = 0;
    pass.execute_external(ctx, input);
    EXPECT_EQ(terrainCalls, 1);
    EXPECT_EQ(casterCalls, (std::array<int, ShadowMap::CASCADE_COUNT>{1, 0, 0, 0}));
    glBindTexture(GL_TEXTURE_2D_ARRAY,
                  RenderProbe::Name(pass.shadow_map(), pass.shadow_map().targets.depth));
    glGetTexImage(GL_TEXTURE_2D_ARRAY, 0, GL_DEPTH_COMPONENT, GL_FLOAT, depths.data());
    glBindTexture(GL_TEXTURE_2D_ARRAY, texture);
    EXPECT_FLOAT_EQ(depths[8 * resolution + 10], 1.0f);
    EXPECT_LT(depths[layerPixels + 8 * resolution + 10], 1.0f)
        << "a skipped cascade retains its previous opaque caster depth";
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    ASSERT_TRUE(pass.caster_shader()->Reload());
    pass.on_shader_reload("shadow_caster", true);
    ++input.frame_index;
    runFrame(true);
    // Disabling the feature invalidates amortised layers so old casters disappear immediately.
    pass.set_tree_casters_enabled(false);
    runFrame(false);
    // A missing callback leaves the terrain-only path intact.
    pass.set_tree_casters_enabled(true);
    pass.set_tree_caster_draw({});
    runFrame(false);
    ASSERT_NE(pass.caster_shader(), nullptr);
    EXPECT_TRUE(pass.caster_shader()->IsValid());
    pass.reset_shader();
    EXPECT_EQ(pass.caster_shader(), nullptr);
}

TEST(PassContext, ShadowCasterReloadInvalidatesOnlySuccessfulCasterSwaps) {
    using namespace Luminumbra::Rendering;
    ShadowCascadeSchedule schedule;
    schedule.set_intervals({8, 8, 8, 8});
    ShadowCascadeSchedule::Inputs input;
    const auto all = ShadowCascadeSchedule::Mask{true, true, true, true};
    EXPECT_EQ(schedule.plan(input), all);
    input.frame_index = 1;
    EXPECT_NE(schedule.plan(input), all);
    for (const auto* name : {"shadow", "shadow_tint", "gbuffer", "unknown", ""}) {
        InvalidateShadowScheduleAfterReload(schedule, name, true);
        EXPECT_FALSE(schedule.refresh_pending());
        EXPECT_NE(schedule.plan(input), all);
    }
    InvalidateShadowScheduleAfterReload(schedule, "shadow_caster", false);
    EXPECT_FALSE(schedule.refresh_pending());
    EXPECT_NE(schedule.plan(input), all);
    InvalidateShadowScheduleAfterReload(schedule, "shadow_caster", true);
    EXPECT_TRUE(schedule.refresh_pending());
    ++input.frame_index;
    EXPECT_EQ(schedule.plan(input), all);
    ++input.frame_index;
    EXPECT_NE(schedule.plan(input), all);
}

TEST(PassContext, ShadowBushCapsAreIndependentAndFadeAcrossTheDistanceTie) {
    using namespace Luminumbra::Rendering;
    using namespace Luminumbra::Components;
    constexpr std::size_t budget = GBufferPass::kBushCasterBudget;
    ASSERT_EQ(budget, 512u);
    for (const bool reverse : {false, true}) {
        GBufferPass pass;
        entt::registry entities;
        Camera camera;
        RenderContext ctx;
        ctx.camera = &camera;
        ShadowPassInput input;
        input.light_space_matrices.push_back(glm::scale(glm::mat4(1), glm::vec3(.125f)));
        input.light_space_matrices.push_back(glm::translate(glm::mat4(1), glm::vec3(-16, 0, 0)));
        const auto resident = [&](const std::string& path, std::uint32_t triangles) {
            auto mesh = std::make_unique<Mesh>();
            mesh->indexCount = triangles * 3;
            mesh->boundingSphere = {0, 0, 0, .25f};
            pass.register_cached_mesh(path, std::move(mesh));
        };
        const auto add = [&](const char* path, float x) {
            const auto entity = entities.create();
            entities.emplace<TransformComponent>(entity).position = {x, 0, 0};
            entities.emplace<StaticMeshComponent>(entity).meshPath = path;
            return entity;
        };
        const auto prepare = [&] {
            input.camera_position = camera.Position;
            pass.prepare_shadow_casters(ctx, entities, false);
            pass.prepare_bush_casters(ctx, input);
            EXPECT_LE(pass.bush_caster_visits(), GBufferPass::kBushCasterCandidateBudget);
        };
        resident("procgen://tree_keep_leaf", 4);
        constexpr auto treeCount = GBufferPass::kTreeCasterInstanceBudget / kTreeCasterCascades;
        for (std::size_t i = 0; i < treeCount; ++i) {
            add("procgen://tree_keep_leaf", 4);
        }
        prepare();
        const auto trees = pass.shadow_caster_positions();
        ASSERT_EQ(trees.size(), treeCount);
        const auto treeVisits = pass.shadow_caster_prepared_visits();
        const auto first = add("procgen://bush_0", reverse ? 5.f : -5.f);
        const auto second = add("procgen://bush_0", reverse ? -5.f : 5.f);
        const auto left = reverse ? second : first;
        const auto right = reverse ? first : second;
        add("procgen://bush_tree", 0);
        for (std::size_t i = 2; i < budget; ++i) {
            add("procgen://bush_0", 0);
        }
        const auto distant = add("procgen://bush_0", 16);
        for (std::size_t i = 0; i < budget; ++i) {
            add("procgen://bush_0", 16.5f);
        }
        resident("procgen://bush_0", 1600);
        resident("procgen://bush_0.lod1", 400);
        resident("procgen://bush_0.lod2", 121);
        prepare();
        EXPECT_TRUE(pass.bush_casters(0).empty());
        resident("procgen://bush_0.lod2", 120);
        resident("procgen://bush_tree.lod2", 120);
        for (int frame = 0; frame < 8; ++frame) {
            ++input.frame_index;
            prepare();
        }
        ASSERT_EQ(pass.bush_casters(0).size(), budget);
        ASSERT_EQ(pass.bush_casters(1).size(), budget);
        EXPECT_EQ(pass.shadow_caster_positions(), trees);
        EXPECT_EQ(pass.shadow_caster_prepared_visits(), treeVisits);
        const auto coverage = [&](std::size_t layer, entt::entity entity) {
            const auto chosen = pass.bush_casters(layer);
            const auto found = std::ranges::find(chosen, entity, &GBufferPass::BushCaster::entity);
            return found == chosen.end() ? 0.f : found->coverage;
        };
        EXPECT_EQ(coverage(0, left), 1.f);
        EXPECT_EQ(coverage(0, right), 0.f);
        EXPECT_EQ(coverage(0, distant), 0.f);
        EXPECT_EQ(coverage(1, distant), 1.f);
        EXPECT_EQ(coverage(1, left), 0.f);
        for (const float x : {.05f, -.05f, .1f}) {
            camera.Position.x = x;
            ctx.time_seconds += .02f;
            prepare();
            EXPECT_EQ(coverage(0, left), 1.f);
            EXPECT_EQ(coverage(0, right), 0.f);
        }
        camera.Position.x = 1.f;
        ctx.time_seconds += .02f;
        prepare();
        EXPECT_GT(coverage(0, left), 0.f);
        EXPECT_LT(coverage(0, left), 1.f);
        EXPECT_EQ(coverage(0, right), 0.f);
        for (int frame = 0; frame < 20; ++frame) {
            ctx.time_seconds += .02f;
            prepare();
            ASSERT_EQ(pass.bush_casters(0).size(), budget);
            ASSERT_EQ(pass.bush_casters(1).size(), budget);
        }
        EXPECT_EQ(coverage(0, left), 0.f);
        EXPECT_EQ(coverage(0, right), 1.f);
        EXPECT_EQ(pass.shadow_caster_positions(), trees);

        // Enough resident leaves above the light volumes to exhaust the BVH allowance. The
        // distant cascade must keep its eligible incumbents beyond that cutoff.
        for (std::size_t i = 0; i < GBufferPass::kBushCasterCandidateBudget; ++i) {
            const auto rejected = add("procgen://bush_0", 1.f);
            entities.get<TransformComponent>(rejected).position.y = 50.f;
        }
        prepare();
        EXPECT_EQ(pass.bush_caster_visits(), GBufferPass::kBushCasterCandidateBudget);
        EXPECT_EQ(coverage(1, distant), 1.f);
        EXPECT_EQ(pass.bush_casters(0).size(), budget);
    }
}

struct BushSelectionScene {
    using Pass = Luminumbra::Rendering::GBufferPass;
    Pass pass;
    entt::registry entities;
    Luminumbra::Rendering::Camera camera;
    Luminumbra::Rendering::ShadowPassInput input;
    RenderContext ctx;

    BushSelectionScene() {
        ctx.camera = &camera;
        input.light_space_matrices.assign(Luminumbra::Rendering::kTreeCasterCascades,
                                          glm::scale(glm::mat4(1), glm::vec3(.02f)));
        resident("procgen://bush_0.lod2");
    }

    void resident(const std::string& path, glm::vec4 bounds = {0, 0, 0, .25f}) {
        auto mesh = std::make_unique<Luminumbra::Rendering::Mesh>();
        mesh->boundingSphere = bounds;
        mesh->indexCount = 3 * Pass::kBushCasterTriangles;
        pass.register_cached_mesh(path, std::move(mesh));
    }

    entt::entity add(glm::vec3 position, const char* path = "procgen://bush_0") {
        const auto entity = entities.create();
        entities.emplace<Luminumbra::Components::TransformComponent>(entity).position = position;
        entities.emplace<Luminumbra::Components::StaticMeshComponent>(entity).meshPath = path;
        return entity;
    }

    void prepare() {
        input.camera_position = camera.Position;
        pass.prepare_shadow_casters(ctx, entities, false);
        pass.prepare_bush_casters(ctx, input);
        EXPECT_LE(pass.bush_caster_visits(), Pass::kBushCasterCandidateBudget);
        EXPECT_LE(pass.bush_casters(0).size(), Pass::kBushCasterBudget);
        EXPECT_LE(pass.bush_casters(1).size(), Pass::kBushCasterBudget);
    }

    void settle() {
        for (int frame = 0; frame < 8; ++frame) {
            ++input.frame_index;
            prepare();
        }
    }

    float coverage(std::size_t layer, entt::entity entity) const {
        const auto selected = pass.bush_casters(layer);
        const auto found = std::ranges::find(selected, entity, &Pass::BushCaster::entity);
        return found == selected.end() ? 0.f : found->coverage;
    }

    void split_volumes() {
        input.light_space_matrices[0] = glm::scale(glm::mat4(1), glm::vec3(1.f / 15.f));
        input.light_space_matrices[1] =
            glm::translate(glm::scale(glm::mat4(1), glm::vec3(.1f)), glm::vec3(0, 0, 25));
    }
};

TEST(PassContext, ShadowBushCrossesEitherWayWithoutDimmingTheSettledCascade) {
    constexpr float step = .125f;
    for (std::size_t settled : {0u, 1u}) {
        SCOPED_TRACE(settled);
        const auto entering = 1 - settled;
        BushSelectionScene scene;
        scene.split_volumes();
        const auto bush = scene.add({0, 0, -15});
        const auto both = scene.input.light_space_matrices;
        // Start just outside the receiving light volume, then move through the split.
        const float direction = settled == 0 ? 1.f : -1.f;
        scene.input.light_space_matrices[entering][3].z += direction * .1f;
        scene.camera.Position.z = -direction * .25f;
        scene.settle();
        ASSERT_EQ(scene.coverage(settled, bush), 1.f);
        ASSERT_EQ(scene.coverage(entering, bush), 0.f);
        const auto revision = scene.pass.bush_caster_revision(settled);
        scene.input.light_space_matrices = both;
        float previous = 0.f;
        for (int frame = 1; frame <= 8; ++frame) {
            SCOPED_TRACE(frame);
            scene.camera.Position.z += direction / 16.f;
            ++scene.input.frame_index;
            scene.prepare();
            const float amount = scene.coverage(entering, bush);
            EXPECT_EQ(amount - previous, step);
            EXPECT_EQ(scene.coverage(settled, bush), 1.f);
            EXPECT_EQ(scene.pass.bush_caster_revision(settled), revision);
            previous = amount;
        }
        EXPECT_EQ(previous, 1.f);
    }
}

TEST(PassContext, ShadowBushSharesSplitCoverageUnderOneSidedPressure) {
    BushSelectionScene scene;
    scene.split_volumes();
    const auto crossing = scene.add({0, 0, -15});
    const auto inside = scene.add({0, 0, -13.5f});
    scene.settle();
    ASSERT_EQ(scene.coverage(0, crossing), 1.f);
    ASSERT_EQ(scene.coverage(1, crossing), 1.f);
    EXPECT_EQ(scene.coverage(0, inside), 1.f);
    EXPECT_EQ(scene.coverage(1, inside), 0.f);

    // The second cascade has no competing bushes. Both maps still need the
    // same stipple while the first retires the one that straddles the split.
    for (std::size_t i = 1; i < BushSelectionScene::Pass::kBushCasterBudget; ++i) {
        scene.add({0, 0, -3});
    }
    float previous = 1.f;
    for (int frame = 0; frame < 4; ++frame) {
        scene.ctx.time_seconds += .05f;
        scene.prepare();
        const float amount = scene.coverage(0, crossing);
        EXPECT_LT(amount, previous);
        EXPECT_EQ(scene.coverage(1, crossing), amount);
        previous = amount;
    }
    EXPECT_EQ(previous, 0.f);
    scene.camera.Position.z = .2f;
    scene.prepare();
    EXPECT_EQ(scene.coverage(1, crossing), 0.f);
    scene.camera.Position.z = 1.35f;
    scene.prepare();
    EXPECT_GT(scene.coverage(1, crossing), 0.f);
    EXPECT_LE(scene.coverage(1, crossing), .125f);
    scene.camera.Position.z = 2.5f;
    scene.settle();
    EXPECT_EQ(scene.coverage(1, crossing), 1.f);
}

TEST(PassContext, ShadowBushOnlyFadesForItsOwnContestedHandoff) {
    BushSelectionScene scene;
    scene.split_volumes();
    const auto edge = scene.add({0, 0, -14.6f});
    for (std::size_t i = 1; i < BushSelectionScene::Pass::kBushCasterBudget; ++i) {
        scene.add({0, 0, -20});
    }
    scene.settle();
    ASSERT_EQ(scene.coverage(0, edge), 1.f);
    ASSERT_EQ(scene.coverage(1, edge), 0.f);
    const auto before = scene.pass.bush_caster_revision(0);
    const auto extra = scene.add({0, 0, -21});
    ++scene.input.frame_index;
    scene.prepare();
    ASSERT_EQ(scene.coverage(1, extra), .125f);
    scene.settle();
    ASSERT_EQ(scene.coverage(1, extra), 1.f);
    EXPECT_EQ(scene.coverage(0, edge), 1.f);
    EXPECT_EQ(scene.pass.bush_caster_revision(0), before);

    // Now the same bush really is eligible in the full layer. Its challenger
    // slot must wait for a retirement, and coverage must change gradually.
    scene.input.light_space_matrices[1][3].z -= .1f;
    float previous = 1.f;
    float lowest = 1.f;
    for (int frame = 0; frame < 18; ++frame) {
        ++scene.input.frame_index;
        scene.prepare();
        const float amount = scene.coverage(0, edge);
        EXPECT_LE(std::abs(previous - amount), .126f);
        lowest = std::min(lowest, amount);
        previous = amount;
    }
    EXPECT_LT(lowest, .5f);
    EXPECT_EQ(previous, 1.f);
    EXPECT_EQ(scene.coverage(1, edge), 1.f);

    // Re-entering the second layer cannot borrow the first layer's full coverage.
    scene.input.light_space_matrices[1][3].z += .1f;
    scene.prepare();
    ASSERT_EQ(scene.coverage(1, edge), 0.f);
    scene.input.light_space_matrices[1][3].z -= .1f;
    scene.prepare();
    EXPECT_EQ(scene.coverage(1, edge), .125f);
}

TEST(PassContext, ShadowBushLowSunUsesReceiverFootprintAtBothSplits) {
    BushSelectionScene scene;
    scene.resident("procgen://bush_0.lod2", {0, .3f, 0, .3f});
    scene.input.light_direction = glm::normalize(glm::vec3(0, -1, -10));
    const auto whole = scene.add({0, 0, -28});
    const auto partial = scene.add({0, 0, -31});
    const auto end = scene.add({0, 0, -34});
    scene.settle();
    EXPECT_EQ(scene.coverage(1, whole), 1.f);
    EXPECT_GT(scene.coverage(1, partial), 0.f);
    EXPECT_LT(scene.coverage(1, partial), 1.f);
    EXPECT_EQ(scene.coverage(1, end), 0.f); // The top projects six metres to the split.
    scene.input.light_direction.z *= -1.f;
    scene.prepare();
    EXPECT_EQ(scene.coverage(1, end), .125f);
    scene.settle();
    EXPECT_EQ(scene.coverage(1, end), 1.f);

    // Only the shadow reaches the first split. Force a retirement in the
    // first cascade while the second still has ample room for the caster.
    scene.input.light_direction.z *= -1.f;
    scene.input.light_space_matrices[1] =
        glm::translate(glm::scale(glm::mat4(1), glm::vec3(.1f)), glm::vec3(0, 0, 18));
    const auto crossing = scene.add({0, 0, -9});
    scene.settle();
    ASSERT_EQ(scene.coverage(0, crossing), 1.f);
    ASSERT_EQ(scene.coverage(1, crossing), 1.f);
    for (std::size_t i = 0; i < BushSelectionScene::Pass::kBushCasterBudget; ++i) {
        scene.add({0, 0, -1});
    }
    scene.ctx.time_seconds += .05f;
    scene.prepare();
    EXPECT_GT(scene.coverage(0, crossing), 0.f);
    EXPECT_LT(scene.coverage(0, crossing), 1.f);
    EXPECT_EQ(scene.coverage(0, crossing), scene.coverage(1, crossing));
}

TEST(PassContext, ShadowBushTapersByViewDepthBeforeLastSupportedSplit) {
    BushSelectionScene scene;
    scene.input.camera_forward = {1, 0, 0};
    const auto bush = scene.add({35, 0, -20});
    scene.settle();
    ASSERT_EQ(scene.coverage(1, bush), 1.f);
    const auto full = scene.pass.bush_caster_revision(1);
    scene.camera.Position.x = -3.f;
    scene.prepare();
    const float partial = scene.coverage(1, bush);
    EXPECT_GT(partial, 0.f);
    EXPECT_LT(partial, 1.f);
    EXPECT_NE(scene.pass.bush_caster_revision(1), full);
    scene.camera.Position.x = -4.8f;
    scene.prepare();
    EXPECT_EQ(scene.pass.bush_caster_revision(1), 0u);
    scene.camera.Position.x = -5.1f;
    scene.prepare();
    EXPECT_EQ(scene.coverage(1, bush), 0.f);
    scene.camera.Position.x = -3.f;
    scene.prepare();
    EXPECT_GT(scene.coverage(1, bush), 0.f);
    EXPECT_LE(scene.coverage(1, bush), .125f);
    scene.settle();
    EXPECT_EQ(scene.coverage(1, bush), partial);
}

TEST(PassContext, ShadowBushResumesPastRejectedResidentsAndAdmitsChallenger) {
    using Pass = BushSelectionScene::Pass;
    BushSelectionScene scene;
    for (std::size_t i = 0; i < Pass::kBushCasterBudget; ++i) {
        scene.add({12, 0, 0});
    }
    scene.prepare();
    for (std::size_t i = 0; i < Pass::kBushCasterCandidateBudget; ++i) {
        scene.add({1, 60, 0});
    }
    const auto challenger = scene.add({2, 0, 0});
    const auto advance = [&] {
        ++scene.input.frame_index;
        scene.ctx.time_seconds += .05f;
        scene.prepare();
        for (std::size_t layer = 0; layer < Luminumbra::Rendering::kTreeCasterCascades; ++layer) {
            EXPECT_EQ(scene.pass.bush_casters(layer).size(), Pass::kBushCasterBudget);
        }
    };
    const auto startsAtRoot = [&] {
        advance();
        EXPECT_EQ(scene.pass.bush_caster_visits(), Pass::kBushCasterCandidateBudget);
        EXPECT_EQ(scene.coverage(0, challenger), 0.f);
    };
    startsAtRoot();
    scene.camera.Position.z = 1.f;
    startsAtRoot();
    scene.input.light_direction = glm::normalize(glm::vec3(.1f, -1, 0));
    startsAtRoot();
    scene.add({1, 60, 0});
    startsAtRoot();
    scene.resident("procgen://bush_0.lod2");
    startsAtRoot();
    for (int frame = 0; frame < 10; ++frame) {
        advance();
    }
    EXPECT_EQ(scene.coverage(0, challenger), 1.f);
    EXPECT_EQ(scene.coverage(1, challenger), 1.f);
}

TEST(PassContext, ShadowBushUnresolvedMeshesCannotStarveCloserResident) {
    using Pass = BushSelectionScene::Pass;
    BushSelectionScene scene;
    for (std::size_t i = 0; i < Pass::kBushCasterBudget; ++i) {
        scene.add({12, 0, 0});
    }
    scene.prepare();
    ASSERT_EQ(scene.pass.bush_casters(0).size(), Pass::kBushCasterBudget);
    for (std::size_t i = 0; i < Pass::kBushCasterCandidateBudget; ++i) {
        scene.add({1, 0, 0}, "procgen://bush_missing");
    }
    const auto newcomer = scene.add({2, 0, 0});
    for (int frame = 0; frame < 10; ++frame) {
        scene.ctx.time_seconds += .05f;
        scene.prepare();
        EXPECT_LT(scene.pass.bush_caster_visits(), Pass::kBushCasterCandidateBudget);
    }
    EXPECT_EQ(scene.coverage(0, newcomer), 1.f);
    EXPECT_EQ(scene.coverage(1, newcomer), 1.f);
    // Registration alone makes all the closer bushes searchable again.
    scene.resident("procgen://bush_missing.lod2");
    for (int frame = 0; frame < 10; ++frame) {
        scene.ctx.time_seconds += .05f;
        scene.prepare();
    }
    EXPECT_EQ(scene.coverage(0, newcomer), 0.f);
    EXPECT_EQ(scene.pass.bush_casters(0).size(), Pass::kBushCasterBudget);
}

TEST(PassContext, ShadowBushFixedClockAdvancesOncePerChangedView) {
    BushSelectionScene scene;
    for (std::size_t i = 1; i < BushSelectionScene::Pass::kBushCasterBudget; ++i) {
        scene.add({0, 0, 0});
    }
    const auto incumbent = scene.add({-5, 0, 0});
    const auto challenger = scene.add({5, 0, 0});
    scene.settle();
    ASSERT_EQ(scene.coverage(0, incumbent), 1.f);
    scene.camera.Position.x = .5f;
    scene.prepare();
    const float fading = scene.coverage(0, incumbent);
    ASSERT_GT(fading, 0.f);
    ASSERT_LT(fading, 1.f);
    const auto revision = scene.pass.bush_caster_revision(0);
    for (int repeat = 0; repeat < 3; ++repeat) {
        scene.prepare();
        EXPECT_EQ(scene.coverage(0, incumbent), fading);
        EXPECT_EQ(scene.pass.bush_caster_revision(0), revision);
    }
    for (int frame = 0; frame < 8; ++frame) {
        scene.camera.Position.x += .05f;
        scene.prepare();
    }
    EXPECT_EQ(scene.coverage(0, incumbent), 0.f);
    EXPECT_GT(scene.coverage(0, challenger), 0.f);
    EXPECT_LT(scene.coverage(0, challenger), 1.f);
    for (int frame = 0; frame < 8; ++frame) {
        ++scene.input.frame_index;
        scene.prepare();
    }
    EXPECT_EQ(scene.coverage(0, challenger), 1.f);
}

TEST(PassContext, ShadowBushCaptureSettlesTheBudgetEvenOnARepeatedFrame) {
    BushSelectionScene scene;
    constexpr auto budget = BushSelectionScene::Pass::kBushCasterBudget;
    for (std::size_t i = 1; i < budget; ++i) {
        scene.add({0, 0, 0});
    }
    const auto incumbent = scene.add({-5, 0, 0});
    const auto challenger = scene.add({5, 0, 0});
    const auto capture = [&](entt::entity winner, entt::entity loser) {
        scene.input.force_full_refresh = true;
        scene.prepare();
        for (std::size_t layer : {0u, 1u}) {
            const auto selected = scene.pass.bush_casters(layer);
            EXPECT_EQ(selected.size(), budget);
            EXPECT_EQ(scene.coverage(layer, winner), 1.f);
            EXPECT_EQ(scene.coverage(layer, loser), 0.f);
            for (const auto& caster : selected) {
                EXPECT_EQ(caster.coverage, 1.f);
            }
        }
    };
    scene.camera.Position.x = -1.f;
    capture(incumbent, challenger);
    scene.input.force_full_refresh = false;
    ++scene.input.frame_index;
    scene.prepare();
    EXPECT_EQ(scene.coverage(0, incumbent), .125f);
    scene.settle();
    scene.camera.Position.x = 1.f;
    scene.prepare();
    ASSERT_EQ(scene.coverage(0, incumbent), .875f);
    ASSERT_EQ(scene.coverage(0, challenger), 0.f);
    capture(challenger, incumbent);
    capture(challenger, incumbent); // Multi-frame capture must not overwrite live history.
    scene.input.force_full_refresh = false;
    ++scene.input.frame_index;
    scene.prepare();
    EXPECT_EQ(scene.coverage(0, incumbent), .75f);
    EXPECT_EQ(scene.coverage(0, challenger), 0.f);
}

TEST(PassContext, ShadowBushCaptureLeavesLiveStateClockAndSearchUntouched) {
    using Pass = BushSelectionScene::Pass;
    {
        BushSelectionScene scene;
        constexpr auto budget = Pass::kBushCasterBudget;
        for (std::size_t i = 1; i < budget; ++i) {
            scene.add({0, 0, 0});
        }
        const auto incumbent = scene.add({-5, 0, 0});
        const auto challenger = scene.add({5, 0, 0});
        const auto farBush = scene.add({40, 0, 0});
        scene.camera.Position.x = -1.f;
        scene.ctx.time_seconds = 10.f;
        scene.input.frame_index = 100;
        scene.settle();
        ASSERT_EQ(scene.coverage(0, incumbent), 1.f);
        ASSERT_EQ(scene.coverage(1, incumbent), 1.f);
        scene.camera.Position.x = 1.f;
        ++scene.input.frame_index;
        scene.prepare();
        ASSERT_EQ(scene.coverage(0, incumbent), .875f);
        ASSERT_EQ(scene.coverage(1, incumbent), .875f);
        ASSERT_EQ(scene.coverage(0, challenger), 0.f);
        const auto liveFrame = scene.input.frame_index;
        const auto liveMatrices = scene.input.light_space_matrices;

        // Nearby shifted capture on a fixed clock must not mark an unchanged live view changed.
        scene.input.force_full_refresh = true;
        scene.camera.Position.x = 3.f;
        scene.prepare();
        EXPECT_EQ(scene.coverage(0, challenger), 1.f);
        scene.input.force_full_refresh = false;
        scene.camera.Position.x = 1.f;
        scene.prepare();
        EXPECT_EQ(scene.coverage(0, incumbent), .875f);
        EXPECT_EQ(scene.coverage(1, incumbent), .875f);
        EXPECT_EQ(scene.coverage(0, challenger), 0.f);

        // Multi-frame preview with a >16 m camera jump, earlier/zeroed clock, forward clock
        // and skipped frame numbers must leave live state intact.
        scene.input.force_full_refresh = true;
        scene.camera.Position = {40.f, 0.f, 0.f};
        scene.ctx.time_seconds = 0.f;
        scene.input.frame_index = 500;
        scene.input.light_space_matrices.assign(
            Luminumbra::Rendering::kTreeCasterCascades,
            glm::translate(glm::scale(glm::mat4(1), glm::vec3(.02f)), glm::vec3(-40.f, 0.f, 0.f)));
        scene.prepare();
        EXPECT_EQ(scene.coverage(0, farBush), 1.f);
        scene.ctx.time_seconds = 25.f;
        scene.input.frame_index = 900;
        scene.prepare();
        EXPECT_EQ(scene.coverage(0, farBush), 1.f);

        // Pre-frame still matching the upcoming live view, clock and frame must not stall liveStep.
        scene.camera.Position = {1.f, 0.f, 0.f};
        scene.ctx.time_seconds = 10.02f;
        scene.input.frame_index = liveFrame + 1;
        scene.input.light_space_matrices = liveMatrices;
        scene.prepare();
        EXPECT_EQ(scene.coverage(0, challenger), 1.f);
        EXPECT_EQ(scene.coverage(0, incumbent), 0.f);

        scene.input.force_full_refresh = false;
        scene.prepare();
        EXPECT_NEAR(scene.coverage(0, incumbent), .75f, 1e-4f);
        EXPECT_NEAR(scene.coverage(1, incumbent), .75f, 1e-4f);
        EXPECT_EQ(scene.coverage(0, challenger), 0.f);
    }
    {
        using Luminumbra::Components::TransformComponent;
        BushSelectionScene scene;
        const auto savedCamera = scene.camera.Position;
        const auto savedMatrices = scene.input.light_space_matrices;
        const auto distantMatrices = std::vector<glm::mat4>(
            Luminumbra::Rendering::kTreeCasterCascades,
            glm::translate(glm::scale(glm::mat4(1), glm::vec3(.02f)), glm::vec3(-640.f, 0.f, 0.f)));
        // Pre-index a distant region with two bushes, then dirty one before starting
        // the bounded live walk elsewhere so its later capture replaces an existing part.
        const auto distant = scene.add({640, 0, 0});
        const auto distantDirty = scene.add({642, 0, 0});
        scene.camera.Position = {640.f, 0.f, 0.f};
        scene.input.light_space_matrices = distantMatrices;
        scene.input.force_full_refresh = true;
        scene.prepare();
        ASSERT_EQ(scene.coverage(0, distant), 1.f);
        ASSERT_EQ(scene.coverage(0, distantDirty), 1.f);

        scene.input.force_full_refresh = false;
        scene.camera.Position = savedCamera;
        scene.input.light_space_matrices = savedMatrices;
        for (std::size_t i = 0; i < Pass::kBushCasterBudget; ++i) {
            scene.add({12, 0, 0});
        }
        scene.settle();
        for (std::size_t i = 0; i < Pass::kBushCasterCandidateBudget; ++i) {
            scene.add({1, 60, 0});
        }
        const auto challenger = scene.add({2, 0, 0});
        scene.entities.patch<TransformComponent>(
            distantDirty, [](auto& transform) { transform.position.x = 643.f; });
        ++scene.input.frame_index;
        scene.ctx.time_seconds += .05f;
        scene.prepare();
        ASSERT_EQ(scene.pass.bush_caster_visits(), Pass::kBushCasterCandidateBudget);
        ASSERT_EQ(scene.coverage(0, challenger), 0.f);
        const auto allFull = [&] {
            return std::ranges::all_of(scene.pass.bush_casters(0),
                                       [](const auto& caster) { return caster.coverage == 1.f; });
        };
        ASSERT_TRUE(allFull());

        const auto snapshot = [&](std::size_t layer) {
            const auto casters = scene.pass.bush_casters(layer);
            return std::vector<Pass::BushCaster>(casters.begin(), casters.end());
        };
        const auto sameSelection = [](const std::vector<Pass::BushCaster>& a,
                                      const std::vector<Pass::BushCaster>& b) {
            return a.size() == b.size() &&
                   std::ranges::equal(a, b, [](const auto& lhs, const auto& rhs) {
                       return lhs.entity == rhs.entity && lhs.coverage == rhs.coverage;
                   });
        };

        // First capture must seed compatible live incumbents rather than losing all shadows.
        scene.input.force_full_refresh = true;
        scene.prepare();
        ASSERT_EQ(scene.pass.bush_caster_visits(), Pass::kBushCasterCandidateBudget);
        const auto firstCapture0 = snapshot(0);
        const auto firstCapture1 = snapshot(1);
        const auto firstRevision0 = scene.pass.bush_caster_revision(0);
        const auto firstRevision1 = scene.pass.bush_caster_revision(1);
        ASSERT_EQ(firstCapture0.size(), Pass::kBushCasterBudget);
        ASSERT_EQ(firstCapture1.size(), Pass::kBushCasterBudget);
        EXPECT_TRUE(allFull());
        EXPECT_EQ(scene.coverage(0, challenger), 0.f);

        // Identical re-dispatch of one prepared frame must reuse the exact capture selection.
        scene.prepare();
        EXPECT_EQ(scene.pass.bush_caster_visits(), 0u);
        EXPECT_TRUE(sameSelection(snapshot(0), firstCapture0));
        EXPECT_TRUE(sameSelection(snapshot(1), firstCapture1));
        EXPECT_EQ(scene.pass.bush_caster_revision(0), firstRevision0);
        EXPECT_EQ(scene.pass.bush_caster_revision(1), firstRevision1);

        // Advancing the preview frame progresses capture's own search and admits the challenger.
        ++scene.input.frame_index;
        scene.prepare();
        EXPECT_LT(scene.pass.bush_caster_visits(), Pass::kBushCasterCandidateBudget);
        EXPECT_EQ(scene.pass.bush_casters(0).size(), Pass::kBushCasterBudget);
        EXPECT_EQ(scene.pass.bush_casters(1).size(), Pass::kBushCasterBudget);
        EXPECT_EQ(scene.coverage(0, challenger), 1.f);
        EXPECT_EQ(scene.coverage(1, challenger), 1.f);

        // Shifted-cell and distant-region replacement captures must leave live's cursor intact.
        scene.camera.Position = {3.f, 0.f, 0.f};
        scene.prepare();
        scene.camera.Position = {640.f, 0.f, 0.f};
        scene.input.light_space_matrices = distantMatrices;
        scene.prepare();
        EXPECT_EQ(scene.pass.bush_casters(0).size(), 2u);
        EXPECT_EQ(scene.coverage(0, distant), 1.f);
        EXPECT_EQ(scene.coverage(0, distantDirty), 1.f);

        scene.input.force_full_refresh = false;
        scene.camera.Position = savedCamera;
        scene.input.light_space_matrices = savedMatrices;
        ++scene.input.frame_index;
        scene.ctx.time_seconds += .05f;
        scene.prepare();
        EXPECT_LT(scene.pass.bush_caster_visits(), Pass::kBushCasterCandidateBudget);
        EXPECT_FALSE(allFull());
    }
}

TEST(PassContext, ShadowBushLiveHistoryEvictsChangesMadeDuringCapture) {
    using Pass = BushSelectionScene::Pass;
    using Luminumbra::Components::StaticMeshComponent;
    using Luminumbra::Components::TransformComponent;
    {
        BushSelectionScene scene;
        const auto kept = scene.add({0, 0, 0});
        for (std::size_t i = 2; i < Pass::kBushCasterBudget; ++i) {
            scene.add({0, 0, 0});
        }
        const auto pooled = scene.add({-5, 0, 0});
        const auto challenger = scene.add({5, 0, 0});
        scene.camera.Position.x = -1.f;
        scene.settle();
        ASSERT_EQ(scene.coverage(0, pooled), 1.f);
        ASSERT_EQ(scene.coverage(1, pooled), 1.f);
        scene.input.force_full_refresh = true;
        scene.prepare();
        scene.entities.remove<StaticMeshComponent>(pooled);
        scene.entities.emplace<StaticMeshComponent>(pooled).meshPath = "procgen://bush_0";
        scene.camera.Position.x = .2f;
        scene.prepare();
        for (std::size_t layer = 0; layer < Luminumbra::Rendering::kTreeCasterCascades; ++layer) {
            EXPECT_EQ(scene.coverage(layer, kept), 1.f);
            EXPECT_EQ(scene.coverage(layer, pooled), 0.f);
            EXPECT_EQ(scene.coverage(layer, challenger), 1.f);
        }
        scene.input.force_full_refresh = false;
        ++scene.input.frame_index;
        scene.ctx.time_seconds += .05f;
        scene.prepare();
        for (std::size_t layer = 0; layer < Luminumbra::Rendering::kTreeCasterCascades; ++layer) {
            EXPECT_EQ(scene.coverage(layer, kept), 1.f);
            EXPECT_EQ(scene.coverage(layer, pooled), 0.f);
            EXPECT_EQ(scene.coverage(layer, challenger), .25f);
        }
    }
    {
        using namespace Luminumbra::Rendering;
        BushSelectionScene scene;
        const auto bush = scene.add({0, 0, 0});
        scene.settle();
        ASSERT_EQ(scene.coverage(0, bush), 1.f);
        ASSERT_EQ(scene.coverage(1, bush), 1.f);
        scene.input.force_full_refresh = true;
        scene.prepare();
        const auto off = PerfLeverSwitches::Parse("bush_shadows");
        ASSERT_TRUE(off.Error().empty());
        const PerfLeverProbe::Queries ids{};
        {
            PerfLeverProbe disable(off, ids, [](std::uint32_t) {});
            scene.prepare();
            EXPECT_EQ(scene.pass.bush_caster_visits(), 0u);
        }
        scene.input.force_full_refresh = false;
        ++scene.input.frame_index;
        scene.prepare();
        EXPECT_EQ(scene.coverage(0, bush), .125f);
        EXPECT_EQ(scene.coverage(1, bush), .125f);
    }
    {
        BushSelectionScene scene;
        const auto first = scene.add({0, 0, 0});
        scene.settle();
        ASSERT_EQ(scene.coverage(0, first), 1.f);
        ASSERT_EQ(scene.coverage(1, first), 1.f);
        scene.input.force_full_refresh = true;
        scene.prepare();
        entt::registry other;
        const auto replacement = other.create();
        ASSERT_EQ(replacement, first);
        other.emplace<TransformComponent>(replacement).position = {0, 0, 0};
        other.emplace<StaticMeshComponent>(replacement).meshPath = "procgen://bush_0";
        scene.pass.prepare_shadow_casters(scene.ctx, other, false);
        scene.pass.prepare_bush_casters(scene.ctx, scene.input);
        EXPECT_EQ(scene.coverage(0, replacement), 1.f);
        scene.input.force_full_refresh = false;
        ++scene.input.frame_index;
        scene.pass.prepare_shadow_casters(scene.ctx, other, false);
        scene.pass.prepare_bush_casters(scene.ctx, scene.input);
        EXPECT_EQ(scene.coverage(0, replacement), .125f);
        EXPECT_EQ(scene.coverage(1, replacement), .125f);
    }
}

TEST(PassContext, ShadowBushFrameGapRestartsBothSettledFades) {
    BushSelectionScene scene;
    const auto bush = scene.add({0, 0, -15});
    scene.settle();
    ASSERT_EQ(scene.coverage(0, bush), 1.f);
    ASSERT_EQ(scene.coverage(1, bush), 1.f);
    scene.input.frame_index += 2;
    scene.prepare();
    EXPECT_EQ(scene.coverage(0, bush), .125f);
    EXPECT_EQ(scene.coverage(1, bush), .125f);

    // Consecutive skipped offscreen attempts bridge the frame counter without resetting live.
    scene.settle();
    ASSERT_EQ(scene.coverage(0, bush), 1.f);
    ++scene.input.frame_index;
    scene.pass.note_offscreen_bush_frame(scene.input.frame_index);
    ++scene.input.frame_index;
    scene.pass.note_offscreen_bush_frame(scene.input.frame_index);
    ++scene.input.frame_index;
    scene.prepare();
    EXPECT_EQ(scene.coverage(0, bush), 1.f);
    EXPECT_EQ(scene.coverage(1, bush), 1.f);

    // An offscreen attempt after a genuine live gap must not bridge the missed live frame.
    scene.input.frame_index += 2;
    scene.pass.note_offscreen_bush_frame(scene.input.frame_index);
    scene.input.force_full_refresh = true;
    scene.prepare();
    EXPECT_EQ(scene.coverage(0, bush), 1.f);
    scene.input.force_full_refresh = false;
    ++scene.input.frame_index;
    scene.prepare();
    EXPECT_EQ(scene.coverage(0, bush), .125f);
    EXPECT_EQ(scene.coverage(1, bush), .125f);
}

TEST(PassContext, ShadowBushPreviewKeepsWinnersAcrossBoundedSearches) {
    BushSelectionScene scene;
    scene.input.force_full_refresh = true;
    const auto bush = scene.add({0, 0, 0});
    // The second walk resumes among residents above both light volumes.
    constexpr auto budget = BushSelectionScene::Pass::kBushCasterCandidateBudget;
    for (std::size_t i = 0; i < budget; ++i) {
        scene.add({1, 60, 0});
    }
    scene.prepare();
    ASSERT_EQ(scene.pass.bush_caster_visits(), budget);
    ASSERT_EQ(scene.coverage(0, bush), 1.f);
    ++scene.input.frame_index;
    scene.prepare();
    EXPECT_EQ(scene.coverage(0, bush), 1.f);
    EXPECT_EQ(scene.coverage(1, bush), 1.f);
    scene.input.force_full_refresh = false;
    ++scene.input.frame_index;
    scene.prepare();
    EXPECT_EQ(scene.coverage(0, bush), .125f);
    EXPECT_EQ(scene.coverage(1, bush), .125f);
}

TEST(PassContext, ShadowBushPooledComponentLosesBothLayerReservations) {
    using Luminumbra::Components::StaticMeshComponent;
    BushSelectionScene scene;
    for (std::size_t i = 1; i < BushSelectionScene::Pass::kBushCasterBudget; ++i) {
        scene.add({0, 0, 0});
    }
    const auto pooled = scene.add({-5, 0, 0});
    const auto challenger = scene.add({5, 0, 0});
    scene.settle();
    scene.camera.Position.x = 1.f;
    scene.ctx.time_seconds = .05f;
    scene.prepare();
    ASSERT_GT(scene.coverage(0, pooled), 0.f);
    ASSERT_LT(scene.coverage(0, pooled), 1.f);
    ASSERT_EQ(scene.coverage(0, pooled), scene.coverage(1, pooled));
    ASSERT_EQ(scene.coverage(0, challenger), 0.f);
    ASSERT_EQ(scene.coverage(1, challenger), 0.f);
    scene.entities.remove<StaticMeshComponent>(pooled);
    scene.entities.emplace<StaticMeshComponent>(pooled).meshPath = "procgen://bush_0";
    // The challenger wins by less than the hysteresis of a retained component.
    scene.camera.Position.x = .2f;
    scene.ctx.time_seconds += .05f;
    scene.prepare();
    for (std::size_t layer = 0; layer < Luminumbra::Rendering::kTreeCasterCascades; ++layer) {
        EXPECT_EQ(scene.coverage(layer, pooled), 0.f);
        EXPECT_EQ(scene.coverage(layer, challenger), .25f);
    }
}

TEST(PassContext, ShadowBushSwitchRestoresLegacyBaseMeshFallback) {
    using namespace Luminumbra::Rendering;
    BushSelectionScene scene;
    const char* path = "procgen://bush_tree_support_leaf";
    const auto bush = scene.add({1, 0, 0}, path);
    scene.resident(path);
    scene.prepare();
    EXPECT_TRUE(scene.pass.shadow_caster_positions().empty());
    EXPECT_TRUE(scene.pass.bush_casters(0).empty());
    const auto off = PerfLeverSwitches::Parse("bush_shadows");
    ASSERT_TRUE(off.Error().empty());
    const PerfLeverProbe::Queries ids{};
    const auto legacy = [&] {
        PerfLeverProbe disable(off, ids, [](std::uint32_t) {});
        scene.prepare();
        EXPECT_EQ(scene.pass.bush_caster_visits(), 0u);
        EXPECT_EQ(scene.pass.bush_caster_revision(0), 0u);
        EXPECT_EQ(scene.pass.bush_caster_revision(1), 0u);
        const auto& trees = scene.pass.shadow_caster_positions();
        ASSERT_EQ(trees.size(), 1u);
        EXPECT_EQ(trees.front(), glm::vec3(1, 0, 0));
    };
    legacy();
    // Toggle on the same cache, without any component change.
    scene.resident("procgen://bush_tree_support_leaf.lod2");
    ++scene.input.frame_index;
    scene.prepare();
    EXPECT_TRUE(scene.pass.shadow_caster_positions().empty());
    EXPECT_EQ(scene.coverage(0, bush), .125f);
    legacy();
    ++scene.input.frame_index;
    scene.prepare();
    EXPECT_TRUE(scene.pass.shadow_caster_positions().empty());
    EXPECT_EQ(scene.coverage(0, bush), .125f);
}

TEST(PassContext, ShadowBushStreamingBuildsOnlyRequestedCasterRegions) {
    using namespace Luminumbra::Rendering;
    using Luminumbra::Components::TransformComponent;
    BushSelectionScene scene;
    const PerfLeverProbe::Queries ids{};
    const auto off = PerfLeverSwitches::Parse("bush_shadows");
    ASSERT_TRUE(off.Error().empty());
    scene.resident("procgen://tree_keep_leaf");
    scene.add({640, 0, 0}, "procgen://tree_keep_leaf");
    entt::entity bush = entt::null;
    {
        PerfLeverProbe disabled(off, ids, [](std::uint32_t) {});
        scene.pass.prepare_shadow_casters(scene.ctx, scene.entities, false);
        ASSERT_EQ(disabled.tree_caster_regions, 1u);
        bush = scene.add({641, 0, 0});
        scene.pass.prepare_shadow_casters(scene.ctx, scene.entities, false);
        EXPECT_EQ(disabled.tree_caster_regions, 1u);
        EXPECT_EQ(disabled.bush_caster_regions, 0u);
    }
    const PerfLeverSwitches on{};
    PerfLeverProbe enabled(on, ids, [](std::uint32_t) {});
    const auto move = [&] {
        scene.entities.patch<TransformComponent>(
            bush, [](auto& transform) { transform.position.x += .5f; });
    };
    move();
    // Low and other views without bush shadows only prepare the static cache.
    scene.pass.prepare_static_props(scene.entities);
    EXPECT_EQ(enabled.bush_caster_regions, 0u);
    scene.prepare();
    EXPECT_EQ(enabled.bush_caster_regions, 0u);
    scene.camera.Position.x = 640.f;
    scene.input.light_space_matrices.assign(kTreeCasterCascades,
                                            glm::translate(glm::mat4(1), glm::vec3(-641.5f, 0, 0)));
    scene.prepare();
    ASSERT_EQ(scene.coverage(0, bush), .125f);
    EXPECT_EQ(enabled.bush_caster_regions, 1u);
    scene.prepare();
    EXPECT_EQ(enabled.bush_caster_regions, 1u);
    move();
    scene.prepare();
    EXPECT_EQ(enabled.bush_caster_regions, 2u);
    EXPECT_EQ(enabled.tree_caster_regions, 0u);
    ASSERT_EQ(scene.pass.shadow_caster_positions().size(), 1u);
    scene.entities.destroy(bush);
    scene.prepare();
    EXPECT_TRUE(scene.pass.bush_casters(0).empty());
    EXPECT_EQ(enabled.tree_caster_regions, 0u);
}

TEST(PassContext, ShadowBushPipelineRespectsTerrainIsolation) {
    using namespace Luminumbra;
    using namespace Luminumbra::Rendering;
    namespace SH = Luminumbra::Client::ScenarioHarness;
    PresentationClockGuard clock_guard;
    Client::presentation_clock().set_capture_tick(0, 60);
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    RenderPipeline pipeline;
    pipeline.enable_static_model_content(false);
    ASSERT_TRUE(pipeline.apply_graphics(luminumbra::core::ResolvedGraphics{}));
    ASSERT_TRUE(pipeline.startup(64, 48, LUMINUMBRA_SOURCE_ROOT));
    pipeline.set_far_world_mode(FarWorldMode::Legacy);
    pipeline.set_far_lod_enabled(false);
    pipeline.set_taau_enabled(false);
    const auto shape = Client::App::BuildBushShape(0);
    const auto levels = GenerateBush(shape.lobes, shape.lo, shape.hi, 0);
    const auto& mesh = levels.at(GBufferPass::kBushCasterLevel);
    constexpr auto paths =
        std::to_array<const char*>({"procgen://bush_0", "procgen://bush_0.lod2"});
    for (const char* path : paths) {
        pipeline.register_procgen_mesh(path,
                                       MeshLoader::CreateFromArrays(mesh.vertices, mesh.indices));
    }
    Systems::TerrainGenParams params;
    params.biomes_enabled = params.structures_enabled = params.hydro_enabled = false;
    Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 1337);
    entt::registry entities;
    const auto bush = entities.create();
    entities.emplace<Components::TransformComponent>(bush).position = {0, 0, 0};
    entities.emplace<Components::StaticMeshComponent>(bush).meshPath = "procgen://bush_0";
    Camera camera({0, 1, 5}, {0, 1, 0}, -90, 0);
    const auto render = [&](std::uint32_t mask) {
        pipeline.set_isolation_config({.layer_mask = mask});
        // Force changed depth so an erroneous submission cannot hide behind reuse.
        entities.patch<Components::TransformComponent>(
            bush, [](auto& transform) { transform.position.x += .1f; });
        pipeline.render_frame(entities, world, camera, 0.f, false, UploadPresentation::Settled);
        return pipeline.get_last_render_pass_stats().model_detail;
    };
    const auto visible = render(SH::IsolationLayer::All);
    ASSERT_GT(visible.shadow_cascades[0].submitted_triangles, 0u);
    ASSERT_GT(visible.gbuffer.visible_instances(), 0u);
    const auto isolated = render(SH::IsolationLayer::Skinned);
    EXPECT_EQ(isolated.gbuffer.visible_instances(), 0u);
    for (const auto& layer : isolated.shadow_cascades) {
        EXPECT_EQ(layer.submitted_triangles, 0u);
    }
    const auto restored = render(SH::IsolationLayer::Terrain);
    EXPECT_EQ(restored.shadow_cascades[0], visible.shadow_cascades[0]);
    // Advance one more live frame so resuming (.375) is distinct from a reset (.125).
    const auto fading = render(SH::IsolationLayer::Terrain);
    EXPECT_EQ(fading.shadow_cascades[0], visible.shadow_cascades[0]);

    // Redirect frames (including a scrubbed clock, held upload wait and terrain-excluded
    // preview) while the returning bush is fading in.
    const auto& scene = TerrainCullingTestPeer::GBuffer(pipeline);
    ASSERT_EQ(scene.bush_casters(0).size(), 1u);
    ASSERT_EQ(scene.bush_casters(0).front().coverage, .25f);
    const auto owner = std::make_shared<RenderResourceRegistry>();
    ASSERT_TRUE(Rhi::create_color(
        *owner, "still", {64, 48}, Rhi::ColorFormat::RGBA16, Rhi::Sampling::Nearest, "still"));
    const auto target = Rhi::create_color_target(*owner, "capture", "still", "capture");
    ASSERT_TRUE(target);
    pipeline.set_offscreen_target({.extent = {64, 48}, .preview = target, .owner = owner});
    for (int preview = 0; preview < 2; ++preview) {
        if (preview == 1) {
            Client::presentation_clock().set_capture_tick(600, 60);
        }
        const auto captured = render(SH::IsolationLayer::Terrain);
        EXPECT_EQ(captured.shadow_cascades[0], visible.shadow_cascades[0]);
        ASSERT_EQ(scene.bush_casters(0).size(), 1u);
        EXPECT_EQ(scene.bush_casters(0).front().coverage, 1.f);
    }
    // Hold at least one offscreen frame in upload preparation (5 missing LODs > 2 attempts/frame).
    const auto pending = entities.create();
    entities.emplace<Components::TransformComponent>(pending).position = {0, 0, 0};
    entities.emplace<Components::StaticMeshComponent>(pending).meshPath =
        "missing_preview_prop.lmesh";
    int heldFrames = 0;
    for (int attempt = 0; attempt < 6; ++attempt) {
        const auto probe = render(SH::IsolationLayer::Terrain);
        if (!pipeline.render_uploads_settled()) {
            ++heldFrames;
            EXPECT_TRUE(pipeline.frame_stage_trace().empty());
            EXPECT_EQ(probe.shadow_cascades[0].submitted_triangles, 0u);
            continue;
        }
        EXPECT_FALSE(pipeline.frame_stage_trace().empty());
        break;
    }
    EXPECT_GT(heldFrames, 0);
    ASSERT_TRUE(pipeline.render_uploads_settled());
    entities.destroy(pending);
    // An offscreen skinned-only preview advances the frame counter while excluding bushes.
    const auto skippedPreview = render(SH::IsolationLayer::Skinned);
    EXPECT_FALSE(pipeline.frame_stage_trace().empty());
    for (const auto& layer : skippedPreview.shadow_cascades) {
        EXPECT_EQ(layer.submitted_triangles, 0u);
    }
    pipeline.clear_offscreen_target();
    Client::presentation_clock().set_capture_tick(0, 60);
    const auto resumed = render(SH::IsolationLayer::Terrain);
    EXPECT_EQ(resumed.shadow_cascades[0], visible.shadow_cascades[0]);
    ASSERT_EQ(scene.bush_casters(0).size(), 1u);
    EXPECT_EQ(scene.bush_casters(0).front().coverage, .375f);
    // Genuine live gaps must still reset fades after offscreen bridging.
    const auto liveGap = render(SH::IsolationLayer::Skinned);
    for (const auto& layer : liveGap.shadow_cascades) {
        EXPECT_EQ(layer.submitted_triangles, 0u);
    }
    const auto resetAfterGap = render(SH::IsolationLayer::Terrain);
    EXPECT_EQ(resetAfterGap.shadow_cascades[0], visible.shadow_cascades[0]);
    ASSERT_EQ(scene.bush_casters(0).size(), 1u);
    EXPECT_EQ(scene.bush_casters(0).front().coverage, .125f);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(PassContext, ShadowBushDepthTracksWindStreamingAndPerLayerReuse) {
    using namespace Luminumbra::Rendering;
    using namespace Luminumbra::Components;
    using luminumbra::core::GraphicsPreset;
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    RenderResourceRegistry resources;
    GBufferPass scene;
    ShadowPass shadow;
    constexpr int side = 64;
    constexpr std::size_t pixels = side * side;
    shadow.shadow_map().resolution = side;
    shadow.init_shader(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(shadow.init_shadow_map(resources));
    scene.init_instanced_static_mesh(LUMINUMBRA_SOURCE_ROOT);
    scene.init_gbuffer(resources, side, side);
    const auto shape = Luminumbra::Client::App::BuildBushShape(0);
    const auto levels = GenerateBush(shape.lobes, shape.lo, shape.hi, 0);
    const auto& mesh = levels.at(GBufferPass::kBushCasterLevel);
    ASSERT_GT(mesh.indices.size(), 0u);
    ASSERT_LE(mesh.indices.size(), 360u);
    scene.register_cached_mesh("procgen://bush_0.lod2",
                               MeshLoader::CreateFromArrays(mesh.vertices, mesh.indices));
    entt::registry entities;
    const auto plant = [&](float x) {
        const auto entity = entities.create();
        entities.emplace<TransformComponent>(entity).position = {x, -.4f, 0};
        entities.emplace<StaticMeshComponent>(entity).meshPath = "procgen://bush_0";
        return entity;
    };
    const auto bush = plant(0);
    Camera camera;
    RenderContext ctx;
    ctx.registry = &resources;
    ctx.camera = &camera;
    ShadowPassInput input;
    input.bush_casters = &scene;
    input.terrain_revision = 1;
    input.light_space_matrices.assign(ShadowMap::CASCADE_COUNT, glm::mat4(1));
    input.light_space_matrices[1][3].x = -4.f;
    int draws = 0;
    input.submit_terrain = [&](const glm::vec4*) {
        ++draws;
        return TerrainSubmitStats{};
    };
    ModelDetailFrame detail;
    input.cascade_detail = detail.shadow_cascades;
    std::vector<float> depth(pixels * ShadowMap::CASCADE_COUNT);
    const auto run = [&](int expectedDraws) {
        ++input.frame_index;
        draws = 0;
        detail = {};
        scene.prepare_shadow_casters(ctx, entities, false);
        shadow.set_tree_caster_frame(camera.Position, ctx.time_seconds, false);
        shadow.execute_external(ctx, input);
        EXPECT_EQ(draws, expectedDraws);
        const auto& map = shadow.shadow_map();
        glGetTextureImage(RenderProbe::Name(map, map.targets.depth),
                          0,
                          GL_DEPTH_COMPONENT,
                          GL_FLOAT,
                          static_cast<GLsizei>(depth.size() * sizeof(float)),
                          depth.data());
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };
    const auto covered = [&](std::size_t layer) {
        return std::ranges::count_if(std::span(depth).subspan(layer * pixels, pixels),
                                     [](float value) { return value < 1.f; });
    };
    shadow.set_tree_casters_enabled(TreeCastersForPreset(GraphicsPreset::Low));
    run(4);
    EXPECT_EQ(covered(0), 0);
    EXPECT_FALSE(resources.texture("shadow_background"));
    shadow.set_tree_casters_enabled(TreeCastersForPreset(GraphicsPreset::Medium));
    run(4);
    for (int frame = 1; frame < 8; ++frame) {
        run(0);
    }
    ASSERT_GT(covered(0), 10);
    EXPECT_EQ(covered(1), 0);
    EXPECT_EQ(covered(2), 0);
    EXPECT_EQ(covered(3), 0);
    EXPECT_EQ(detail.shadow_cascades[0].submitted_triangles, mesh.indices.size() / 3);
    EXPECT_EQ(detail.shadow_cascades[0].lod_histogram[2], 1u);
    const auto still = depth;
    run(0);
    EXPECT_EQ(depth, still);
    // A newly resident mesh can have the same path and index count but different vertices.
    auto streamed = mesh.vertices;
    for (auto& vertex : streamed) {
        vertex.pos.x *= .5f;
    }
    scene.register_cached_mesh("procgen://bush_0.lod2",
                               MeshLoader::CreateFromArrays(streamed, mesh.indices));
    run(0);
    EXPECT_GT(covered(0), 10);
    EXPECT_NE(depth, still);
    scene.register_cached_mesh("procgen://bush_0.lod2",
                               MeshLoader::CreateFromArrays(mesh.vertices, mesh.indices));
    run(0);
    EXPECT_EQ(depth, still);
    input.force_full_refresh = true;
    run(4);
    EXPECT_EQ(depth, still);
    input.force_full_refresh = false;
    run(4);
    run(0);
    ctx.time_seconds = .9f;
    run(0);
    EXPECT_NE(depth, still);
    const auto windy = depth;
    entities.patch<TransformComponent>(bush, [](auto& transform) { transform.position.x = .35f; });
    run(0);
    EXPECT_GT(covered(0), 0);
    EXPECT_NE(depth, windy);
    run(0);
    const auto other = plant(4.f);
    for (int frame = 0; frame < 8; ++frame) {
        run(0);
    }
    EXPECT_GT(covered(0), 0);
    EXPECT_GT(covered(1), 10);
    entities.destroy(bush);
    run(0);
    EXPECT_EQ(covered(0), 0);
    EXPECT_GT(covered(1), 10);
    run(0);
    const auto background = resources.texture("shadow_background");
    ASSERT_TRUE(background);
    {
        const auto off = PerfLeverSwitches::Parse("bush_shadows");
        ASSERT_TRUE(off.Error().empty());
        const PerfLeverProbe::Queries ids{};
        PerfLeverProbe disable(off, ids, [](std::uint32_t) {});
        run(0);
        EXPECT_EQ(covered(1), 0);
        EXPECT_FALSE(resources.valid(background));
        run(0);
        EXPECT_FALSE(resources.texture("shadow_background"));
    }
    for (int frame = 0; frame < 8 || input.frame_index % 8 != 7; ++frame) {
        run(0);
    }
    EXPECT_GT(covered(1), 10);
    // Only the bushes refresh on skipped layers, using the retained projection.
    shadow.set_cascade_update_intervals({1, 8, 1, 1});
    run(4);
    run(4); // Layer one is due one frame after layer zero.
    const auto previous = depth;
    const auto retained = input.light_space_matrices[1];
    input.light_space_matrices[1][3].x = -10.f;
    ctx.time_seconds = 2.5f;
    run(3);
    EXPECT_EQ(shadow.shadow_map().light_space_matrices[1], retained);
    EXPECT_GT(covered(1), 10);
    EXPECT_NE(depth, previous);
    EXPECT_EQ(detail.shadow_cascades[1].submitted_triangles, mesh.indices.size() / 3);
    run(3);
    EXPECT_EQ(detail.shadow_cascades[1].submitted_triangles, 0u);
    entities.destroy(other);
    run(3);
    EXPECT_EQ(covered(1), 0);
    input.light_space_matrices[1] = retained;

    // Keep the light projection fixed to measure only the coverage mask. An
    // adjusted shadow distance must move the taper with the actual second split.
    auto splits = shadow.cascade_splits();
    splits[1] = 3.f;
    splits[2] = 12.f;
    shadow.set_cascade_splits(splits);
    input.force_full_refresh = true;
    plant(4.f);
    const auto atDepth = [&](float metres) {
        camera.Position = {4, 0, metres};
        input.camera_position = camera.Position;
        run(4);
        return covered(1);
    };
    const auto whole = atDepth(6.f);
    ASSERT_GT(whole, 10);
    const auto partial = atDepth(9.f);
    EXPECT_GT(partial, 0);
    EXPECT_LT(partial, whole);
    EXPECT_EQ(atDepth(12.f), 0);
    EXPECT_EQ(atDepth(9.f), partial);
    EXPECT_EQ(atDepth(6.f), whole);
    scene.destroy_gbuffer(resources);
    scene.destroy_instanced_static_mesh();
    shadow.destroy_shadow_map(resources);
}

TEST(PassContext, ShadowBushRetirementFadesDepthAndKeepsTreePixels) {
    using namespace Luminumbra::Rendering;
    using namespace Luminumbra::Components;
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    RenderResourceRegistry resources;
    GBufferPass scene;
    ShadowPass shadow;
    constexpr int side = 64;
    shadow.shadow_map().resolution = side;
    shadow.init_shader(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(shadow.init_shadow_map(resources));
    shadow.set_tree_casters_enabled(true);
    scene.init_instanced_static_mesh(LUMINUMBRA_SOURCE_ROOT);
    constexpr auto paths = std::to_array<const char*>({"procgen://tree_test_bark",
                                                       "procgen://bush_0.lod2",
                                                       "procgen://tree_test_leaf",
                                                       "procgen://bush_tree_support_leaf"});
    for (const char* key : paths) {
        scene.register_cached_mesh(
            key,
            MeshLoader::CreateFromArrays({{{-.2f, -.2f, 0}, {0, 0, 1}, {0, 0}},
                                          {{.2f, -.2f, 0}, {0, 0, 1}, {1, 0}},
                                          {{.2f, .2f, 0}, {0, 0, 1}, {1, 1}},
                                          {{-.2f, .2f, 0}, {0, 0, 1}, {0, 1}}},
                                         {0, 2, 1, 0, 3, 2}));
    }
    entt::registry entities;
    const auto add = [&](const char* path, glm::vec3 position) {
        const auto entity = entities.create();
        entities.emplace<TransformComponent>(entity).position = position;
        entities.emplace<StaticMeshComponent>(entity).meshPath = path;
    };
    add("procgen://tree_test_bark", {0, -.7f, 0});
    Camera camera;
    RenderContext ctx;
    ctx.camera = &camera;
    ShadowPassInput input;
    input.bush_casters = &scene;
    input.light_space_matrices.assign(ShadowMap::CASCADE_COUNT, glm::mat4(1));
    input.submit_terrain = [](const glm::vec4*) {
        return TerrainSubmitStats{};
    };
    ModelDetailFrame detail;
    input.cascade_detail = detail.shadow_cascades;
    shadow.set_tree_caster_draw([&](Shader& caster, int layer) {
        scene.draw_shadow_casters(caster,
                                  {.camera_position = camera.Position,
                                   .time_seconds = ctx.time_seconds,
                                   .cascade = layer,
                                   .static_model_tex = input.static_model_tex});
        EXPECT_EQ(scene.shadow_caster_work().submitted_instances, 1u);
    });
    std::array<float, side * side> depth{};
    const auto render = [&] {
        ++input.frame_index;
        input.camera_position = camera.Position;
        detail = {};
        scene.prepare_shadow_casters(ctx, entities, false);
        shadow.execute_external(ctx, input);
        const auto& map = shadow.shadow_map();
        glGetTextureSubImage(RenderProbe::Name(map, map.targets.depth),
                             0,
                             0,
                             0,
                             0,
                             side,
                             side,
                             1,
                             GL_DEPTH_COMPONENT,
                             GL_FLOAT,
                             static_cast<GLsizei>(sizeof(depth)),
                             depth.data());
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };
    render();
    const auto tree = depth;
    ASSERT_GT(std::ranges::count_if(tree, [](float z) { return z < 1.f; }), 50);
    for (std::size_t i = 1; i < GBufferPass::kBushCasterBudget; ++i) {
        add("procgen://bush_0", {0, 0, 0});
    }
    add("procgen://bush_0", {-.7f, 0, 0});
    add("procgen://bush_0", {.7f, 0, 0});
    const auto leftPixels = [&] {
        render();
        for (std::size_t i = 0; i < kTreeCasterCascades; ++i) {
            EXPECT_EQ(detail.shadow_cascades[i].visible_instances(), 512u);
            EXPECT_EQ(detail.shadow_cascades[i].submitted_triangles, 1024u);
        }
        int count = 0;
        for (std::size_t i = 0; i < depth.size(); ++i) {
            if (tree[i] < 1.f) {
                EXPECT_EQ(depth[i], tree[i]);
            }
            if (i % side < side / 4 && depth[i] < 1.f) {
                ++count;
            }
        }
        return count;
    };
    for (int frame = 1; frame < 8; ++frame) {
        render();
    }
    const int full = leftPixels();
    ASSERT_GT(full, 50);
    camera.Position.x = .5f;
    ctx.time_seconds = .05f;
    const int fading = leftPixels();
    EXPECT_GT(fading, 0);
    EXPECT_LT(fading, full);
    for (int i = 0; i < 3; ++i) {
        ctx.time_seconds += .05f;
        render();
    }
    EXPECT_EQ(leftPixels(), 0);
    // Both names used the same leaf-card tree path before separate bush shadows.
    // Compare the whole layer with only the base meshes available.
    entities.clear();
    add("procgen://tree_test_leaf", {0, 0, 0});
    render();
    const auto leafDepth = depth;
    ASSERT_GT(std::ranges::count_if(leafDepth, [](float z) { return z < 1.f; }), 50);
    entities.clear();
    add("procgen://bush_tree_support_leaf", {0, 0, 0});
    {
        const auto off = PerfLeverSwitches::Parse("bush_shadows");
        ASSERT_TRUE(off.Error().empty());
        const PerfLeverProbe::Queries ids{};
        PerfLeverProbe disable(off, ids, [](std::uint32_t) {});
        render();
        EXPECT_EQ(depth, leafDepth);
    }
    scene.destroy_instanced_static_mesh();
    shadow.destroy_shadow_map(resources);
}

TEST(PassContext, ShadowBushLeafMaskAndMovingDepthMatchTheVisiblePass) {
    using namespace Luminumbra::Rendering;
    using namespace Luminumbra::Components;
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    RenderResourceRegistry resources;
    ShadowPass shadow;
    GBufferPass scene;
    constexpr int side = 64;
    constexpr std::size_t pixels = side * side;
    shadow.shadow_map().resolution = side;
    shadow.init_shader(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(shadow.init_shadow_map(resources));
    shadow.set_tree_casters_enabled(true);
    scene.init_geometry_shader(LUMINUMBRA_SOURCE_ROOT);
    scene.init_instanced_static_mesh(LUMINUMBRA_SOURCE_ROOT);
    scene.init_skinned_mesh(LUMINUMBRA_SOURCE_ROOT);
    scene.init_gbuffer(resources, side, side);
    Camera camera;
    camera.Front = {0, 0, -1};
    camera.Zoom = 60;
    Luminumbra::Client::ScenarioHarness::IsolationConfig isolation;
    std::array<glm::vec4, 6> planes{};
    planes.fill(glm::vec4(0, 0, 0, 1));
    RenderContext ctx;
    ctx.camera = &camera;
    ctx.registry = &resources;
    ctx.frustum_planes = planes.data();
    ctx.isolation = &isolation;
    ctx.screen_width = ctx.screen_height = side;
    const auto projection = camera.GetProjectionMatrix(side, side);
    ctx.set_gbuffer_depth_contract(false, projection, {});
    const GLuint lut = MakeFloatTexture(1, 1, {.2f, .6f, .9f, 1});
    ctx.material_lut = RenderProbe::Texture(ctx, "material_lut", lut);
    GBufferPassInput shown;
    shown.root_path = LUMINUMBRA_SOURCE_ROOT;
    shown.submit_terrain_chunks = [](const glm::vec4(&)[6]) {
        return TerrainSubmitStats{};
    };
    shown.submit_ladder = [](const FarWorldPrepareDraw&) {
        return FarWorldSubmitStats{};
    };
    ShadowPassInput sun;
    sun.bush_casters = &scene;
    sun.submit_terrain = [](const glm::vec4*) {
        return TerrainSubmitStats{};
    };
    // Identical view, converting camera reversed depth to conventional light depth.
    glm::mat4 clip(1);
    clip[2][2] = -2.f;
    clip[3][2] = 1.f;
    sun.light_space_matrices.assign(ShadowMap::CASCADE_COUNT,
                                    clip * projection * camera.GetViewMatrix());
    entt::registry entities;
    const auto bush = entities.create();
    auto& place = entities.emplace<TransformComponent>(bush);
    place.position = {.1f, -.1f, -2.f};
    place.scale = {1.1f, .95f, .8f};
    place.rotation = glm::angleAxis(.2f, glm::vec3(0, 1, 0));
    entities.emplace<StaticMeshComponent>(bush).meshPath = "procgen://bush_0";
    // Identical test cards isolate the two programs' cutout and wind from LOD differences.
    for (const char* key : {"procgen://bush_0", "procgen://bush_0.lod2"}) {
        scene.register_cached_mesh(
            key,
            MeshLoader::CreateFromArrays({{{-.7f, -.7f, 0}, {0, 0, 1}, {0, 0}},
                                          {{.7f, -.7f, 0}, {0, 0, 1}, {1, 0}},
                                          {{.7f, .7f, 0}, {0, 0, 1}, {1, 1}},
                                          {{-.7f, .7f, 0}, {0, 0, 1}, {0, 1}}},
                                         {0, 1, 2, 0, 2, 3}));
    }
    GLuint texture = 0;
    glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &texture);
    const auto texels = std::to_array<GLubyte>({255, 255, 255, 255, 255, 255, 255, 0});
    glTextureStorage3D(texture, 1, GL_RGBA8, 2, 1, 1);
    glTextureSubImage3D(texture, 0, 0, 0, 0, 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, texels.data());
    glTextureParameteri(texture, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTextureParameteri(texture, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    StaticModelTex leaves;
    leaves.albedoLayer = 0;
    leaves.doubleSided = true;
    shown.static_model_tex = [&](const std::string& key) -> const StaticModelTex* {
        return key == "procgen://bush_0" ? &leaves : nullptr;
    };
    sun.static_model_tex = shown.static_model_tex;
    const auto compare = [&](float seconds) {
        ctx.time_seconds = seconds;
        sun.frame_index = ++ctx.frame_index;
        sun.static_model_texture_array = shown.static_model_texture_array;
        scene.prepare_shadow_casters(ctx, entities, false);
        glEnable(GL_CULL_FACE);
        glCullFace(GL_BACK);
        shadow.execute_external(ctx, sun);
        glViewport(0, 0, side, side);
        const auto stats = scene.execute_external(ctx, entities, shown);
        EXPECT_EQ(stats.static_prop_triangles, 2u);
        std::array<float, pixels> visible{};
        std::vector<float> cast(pixels);
        glGetTextureImage(RenderProbe::DepthImage(scene.gbuffer()),
                          0,
                          GL_DEPTH_COMPONENT,
                          GL_FLOAT,
                          static_cast<GLsizei>(sizeof(visible)),
                          visible.data());
        const auto& map = shadow.shadow_map();
        glGetTextureSubImage(RenderProbe::Name(map, map.targets.depth),
                             0,
                             0,
                             0,
                             0,
                             side,
                             side,
                             1,
                             GL_DEPTH_COMPONENT,
                             GL_FLOAT,
                             static_cast<GLsizei>(cast.size() * sizeof(float)),
                             cast.data());
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        std::size_t covered = 0;
        float error = 0;
        for (std::size_t i = 0; i < pixels; ++i) {
            if (!std::isfinite(cast[i]) || !std::isfinite(visible[i])) {
                ADD_FAILURE() << "Non-finite depth at pixel " << i;
                break;
            }
            if (cast[i] < 1.f) {
                ++covered;
            }
            error = std::max(error, std::abs(1.f - cast[i] - visible[i]));
        }
        EXPECT_GT(covered, 100u);
        EXPECT_LT(error, 1e-5f);
        return std::pair{covered, std::move(cast)};
    };
    // Compare cutouts after the admission fade has finished.
    scene.prepare_shadow_casters(ctx, entities, false);
    for (int frame = 1; frame < 8; ++frame) {
        sun.frame_index = ++ctx.frame_index;
        scene.prepare_bush_casters(ctx, sun);
    }
    const auto procedural = compare(0.f);
    shown.static_model_texture_array = RenderProbe::Array(resources, "bush", texture);
    const auto opaque = compare(0.f);
    leaves.alphaTest = true;
    const auto masked = compare(0.f);
    EXPECT_LT(procedural.first, opaque.first);
    EXPECT_LT(masked.first, procedural.first);
    EXPECT_NE(compare(.9f).second, masked.second);
    scene.destroy_gbuffer(resources);
    scene.destroy_instanced_static_mesh();
    scene.destroy_skinned_mesh();
    shadow.destroy_shadow_map(resources);
    glDeleteTextures(1, &texture);
    glDeleteTextures(1, &lut);
}

TEST(PassContext, ShadowTreeCasterContentOrderWinsAcrossDenseForestPermutations) {
    using namespace Luminumbra::Rendering;
    using namespace Luminumbra::Components;
    constexpr std::size_t count = GBufferPass::kTreeCasterCandidateBudget + 1024;
    constexpr std::size_t selectedCount =
        GBufferPass::kTreeCasterInstanceBudget / kTreeCasterCascades;
    std::vector<glm::vec3> forest;
    forest.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        const float radius = 1.0f + static_cast<float>(i % 32);
        // Equal horizontal distances, distinct transforms, including both sides of the camera.
        forest.emplace_back(i % 2 == 0 ? radius : -radius, static_cast<float>(i), 0.0f);
    }
    Camera camera({0, 0, 0}, {0, 1, 0}, -90, 0);
    RenderContext ctx;
    ctx.camera = &camera;
    const auto reads = MeshLoader::file_read_count();
    for (const std::size_t population : {selectedCount + 1, count}) {
        auto expectedPopulation = forest;
        expectedPopulation.resize(population);
        std::sort(
            expectedPopulation.begin(), expectedPopulation.end(), [](const auto& a, const auto& b) {
                const double da = double{a.x} * a.x + double{a.z} * a.z;
                const double db = double{b.x} * b.x + double{b.z} * b.z;
                return da != db ? da < db : std::tie(a.x, a.y, a.z) < std::tie(b.x, b.y, b.z);
            });
        expectedPopulation.resize(selectedCount);
        for (std::size_t permutation = 0; permutation < 3; ++permutation) {
            GBufferPass pass;
            auto mesh = std::make_unique<Mesh>();
            mesh->indexCount = 3; // CPU-only resident metadata: no GL names allocated.
            pass.register_cached_mesh("procgen://tree_selection_leaf", std::move(mesh));
            entt::registry registry;
            for (std::size_t i = 0; i < population; ++i) {
                const auto index = permutation == 0   ? i
                                   : permutation == 1 ? population - 1 - i
                                                      : (i + population / 2) % population;
                const auto entity = registry.create();
                registry.emplace<TransformComponent>(entity).position = forest[index];
                registry.emplace<StaticMeshComponent>(entity).meshPath =
                    "procgen://tree_selection_leaf";
            }
            for (int repeat = 0; repeat < 3; ++repeat) {
                pass.prepare_shadow_casters(ctx, registry, false);
                EXPECT_EQ(pass.shadow_caster_positions(), expectedPopulation);
                EXPECT_LE(pass.shadow_caster_prepared_visits(),
                          GBufferPass::kTreeCasterCandidateBudget);
                EXPECT_EQ(pass.shadow_caster_positions().size(), selectedCount);
            }
        }
    }
    EXPECT_EQ(MeshLoader::file_read_count(), reads);
}

TEST(PassContext, ShadowTreeCasterWorkCutoffAndResidentFallbacks) {
    using namespace Luminumbra::Rendering;
    using namespace Luminumbra::Components;
    GBufferPass pass;
    Camera camera({0, 0, 0}, {0, 1, 0}, -90, 0);
    RenderContext ctx;
    ctx.camera = &camera;
    entt::registry registry;
    const auto add = [&](const char* path, const glm::vec3& position, std::uint32_t material = 0) {
        const auto entity = registry.create();
        registry.emplace<TransformComponent>(entity).position = position;
        auto& component = registry.emplace<StaticMeshComponent>(entity);
        component.meshPath = path;
        component.materialId = material;
        return entity;
    };
    const auto resident = [&](const char* path, std::uint32_t indices = 3) {
        auto mesh = std::make_unique<Mesh>();
        mesh->indexCount = indices;
        pass.register_cached_mesh(path, std::move(mesh));
    };
    const auto reads = MeshLoader::file_read_count();
    pass.prepare_shadow_casters(ctx, registry, false);
    EXPECT_TRUE(pass.shadow_caster_positions().empty());
    EXPECT_EQ(pass.shadow_caster_prepared_visits(), 0u);
    resident("procgen://tree_resident_leaf.lod1");
    // Missing selected LOD0 uses an already resident LOD1, without a load/request.
    const auto tree = add("procgen://tree_resident_leaf", {1, 0, 0});
    add("procgen://ordinary_prop", {0, 0, 0});
    add("procgen://tree_unresolved", {0, 0, 0});
    add("procgen://tree_resident_leaf", {40, 0, 0});
    add("procgen://tree_resident_leaf", {40.01f, 0, 0});
    add("procgen://tree_resident_leaf", {std::numeric_limits<float>::quiet_NaN(), 0, 0});
    pass.prepare_shadow_casters(ctx, registry, false);
    EXPECT_EQ(pass.shadow_caster_positions(), (std::vector<glm::vec3>{{1, 0, 0}, {40, 0, 0}}));
    registry.destroy(tree);
    pass.prepare_shadow_casters(ctx, registry, false);
    EXPECT_EQ(pass.shadow_caster_positions(), (std::vector<glm::vec3>{{40, 0, 0}}));
    camera.Position.x = std::numeric_limits<float>::infinity();
    pass.prepare_shadow_casters(ctx, registry, false);
    EXPECT_TRUE(pass.shadow_caster_positions().empty());
    camera.Position.x = 0;
    ctx.camera = nullptr;
    pass.prepare_shadow_casters(ctx, registry, false);
    EXPECT_TRUE(pass.shadow_caster_positions().empty());
    ctx.camera = &camera;
    registry.clear();
    resident("procgen://tree_oversized", std::numeric_limits<std::uint32_t>::max());
    add("procgen://tree_oversized", {0, 0, 0});
    for (std::size_t i = 0; i < GBufferPass::kTreeCasterCandidateBudget + 1; ++i)
        add("procgen://tree_unresolved", {1, static_cast<float>(i), 0});
    add("procgen://tree_resident_leaf", {2, 0, 0});
    pass.prepare_shadow_casters(ctx, registry, false);
    EXPECT_TRUE(pass.shadow_caster_positions().empty());
    EXPECT_EQ(pass.shadow_caster_prepared_visits(), GBufferPass::kTreeCasterCandidateBudget);
    registry.clear();
    for (std::uint32_t i = 0; i < GBufferPass::kTreeCasterGroupBudget + 20; ++i)
        add("procgen://tree_resident_leaf", {static_cast<float>(i) / 10.0f, 0, 0}, i);
    pass.prepare_shadow_casters(ctx, registry, false);
    ASSERT_EQ(pass.shadow_caster_positions().size(), GBufferPass::kTreeCasterGroupBudget);
    EXPECT_EQ(pass.shadow_caster_positions().back(), glm::vec3(25.5f, 0, 0));
    EXPECT_LE(pass.shadow_caster_prepared_visits(), GBufferPass::kTreeCasterCandidateBudget);
    EXPECT_EQ(MeshLoader::file_read_count(), reads);
    EXPECT_FALSE(pass.has_cached_mesh("procgen://tree_unresolved"));
    EXPECT_FALSE(pass.has_cached_mesh("procgen://tree_resident_leaf.lod2"));
}

TEST(PassContext, ShadowTreeCasterSupportAndCacheChangesApplyOutsideTheView) {
    using namespace Luminumbra;
    using namespace Luminumbra::Rendering;
    using namespace Luminumbra::Components;
    GBufferPass pass;
    auto mesh = std::make_unique<Mesh>();
    mesh->indexCount = 3;
    const char* path = "procgen://rock_tree_support_leaf";
    pass.register_cached_mesh(path, std::move(mesh));
    auto shrub = std::make_unique<Mesh>();
    shrub->indexCount = 3;
    shrub->boundingSphere = {0, 0, 0, .5f};
    pass.register_cached_mesh("procgen://bush_tree_support_leaf.lod2", std::move(shrub));
    entt::registry registry;
    const auto entity = registry.create();
    registry.emplace<TransformComponent>(entity).position = {1, 1, 1};
    registry.emplace<StaticMeshComponent>(entity).meshPath = path;
    const auto bush = registry.create();
    registry.emplace<TransformComponent>(bush).position = {1, 1, 1};
    registry.emplace<StaticMeshComponent>(bush).meshPath = "procgen://bush_tree_support_leaf";
    ShadowPassInput sun;
    sun.light_space_matrices.assign(kTreeCasterCascades, glm::mat4(1));
    Camera camera({0, 1, 0}, {0, 1, 0}, -90, 0);
    RenderContext ctx;
    ctx.camera = &camera;
    const auto expectCount = [&](std::size_t count) {
        pass.prepare_shadow_casters(ctx, registry, false);
        EXPECT_EQ(pass.shadow_caster_positions().size(), count);
        if (!ctx.frozen_replay) {
            pass.prepare_bush_casters(ctx, sun);
            EXPECT_EQ(pass.bush_casters(0).size(), count);
            EXPECT_EQ(pass.bush_caster_revision(0) != 0, count != 0);
        }
    };
    expectCount(1); // No support owner: retain generated dressing.
    Systems::TerrainGenParams params;
    params.biomes_enabled = params.structures_enabled = params.hydro_enabled = false;
    Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 1337);
    ctx.world_system = &world;
    expectCount(1); // Unstreamed support is unknown.
    auto chunk = std::make_shared<Chunk>(IVec3(0));
    chunk->set_state(ChunkState::Ready);
    ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
    expectCount(1); // No authoritative SDF yet.
    chunk->sdf_data.assign(1, 2.0f);
    chunk->mark_voxel_data_dirty();
    expectCount(1); // Partial support is unknown too.
    chunk->sdf_data.assign(17u * 17u * 17u, 2.0f);
    chunk->mark_voxel_data_dirty();
    expectCount(0); // Complete edited air removes the anchored tree.
    std::fill(chunk->sdf_data.begin(), chunk->sdf_data.end(), -2.0f);
    chunk->mark_voxel_data_dirty();
    expectCount(1); // Revision change restores it without a registry change.
    ctx.frozen_replay = true;
    expectCount(0);
    ctx.frozen_replay = false;
    expectCount(1);
    registry.patch<StaticMeshComponent>(
        entity, [](auto& component) { component.meshPath = "procgen://ordinary_prop"; });
    registry.patch<StaticMeshComponent>(
        bush, [](auto& component) { component.meshPath = "procgen://ordinary_prop"; });
    expectCount(0); // Same population, changed classification.
}

TEST(PassContext, ShadowTreeCasterSelectionBoundsDistanceAndMaterialRules) {
    HiddenGlContext gl;
    if (!gl.ready()) {
        GTEST_SKIP() << gl.error();
    }
    using namespace Luminumbra::Rendering;
    using namespace Luminumbra::Components;
    RenderResourceRegistry resources;
    GBufferPass pass;
    pass.init_geometry_shader(LUMINUMBRA_SOURCE_ROOT);
    pass.init_instanced_static_mesh(LUMINUMBRA_SOURCE_ROOT);
    pass.init_skinned_mesh(LUMINUMBRA_SOURCE_ROOT);
    pass.init_gbuffer(resources, 16, 16);
    const GLuint material = MakeFloatTexture(1, 1, {.2f, .6f, .9f, 1});
    GLuint array = 0, query = 0;
    glGenTextures(1, &array);
    glBindTexture(GL_TEXTURE_2D_ARRAY, array);
    const std::array<unsigned char, 4> white{255, 255, 255, 255};
    glTexImage3D(
        GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, 1, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white.data());
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glGenQueries(1, &query);
    struct Cleanup {
        GBufferPass& pass;
        RenderResourceRegistry& resources;
        GLuint material;
        GLuint array;
        GLuint query;
        ~Cleanup() {
            glDisable(GL_RASTERIZER_DISCARD);
            glDeleteQueries(1, &query);
            glDeleteTextures(1, &array);
            glDeleteTextures(1, &material);
            pass.destroy_gbuffer(resources);
            pass.destroy_instanced_static_mesh();
            pass.destroy_skinned_mesh();
        }
    } cleanup{pass, resources, material, array, query};
    for (const char* key : {"procgen://tree_shadow_leaf",
                            "procgen://tree_shadow_bark",
                            "procgen://bush_shadow",
                            "procgen://prop_shadow"}) {
        auto mesh = MeshLoader::CreateFromArrays({{{-.5f, -.5f, 0}, {0, 0, 1}, {0, 0}},
                                                  {{.5f, -.5f, 0}, {0, 0, 1}, {1, 0}},
                                                  {{0, .5f, 0}, {0, 0, 1}, {.5f, 1}}},
                                                 {0, 1, 2});
        ASSERT_NE(mesh, nullptr);
        pass.register_cached_mesh(key, std::move(mesh));
    }
    Shader caster((std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "res/shaders/shadow_map.vert")
                      .string()
                      .c_str(),
                  (std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "res/shaders/shadow_map.frag")
                      .string()
                      .c_str(),
                  {},
                  {"LUMIN_SHADOW_CASTER 1"});
    ASSERT_TRUE(caster.IsValid());
    entt::registry entities;
    Camera camera({0, 0, 0}, {0, 1, 0}, -90, 0);
    glm::vec4 planes[6];
    std::fill_n(planes, 6, glm::vec4(0, 0, 0, 1));
    Luminumbra::Client::ScenarioHarness::IsolationConfig isolation;
    RenderContext ctx;
    ctx.camera = &camera;
    ctx.registry = &resources;
    ctx.screen_width = ctx.screen_height = 16;
    ctx.frustum_planes = planes;
    ctx.isolation = &isolation;
    ctx.material_lut = RenderProbe::Texture(ctx, "material_lut", material);
    GBufferPassInput input;
    input.root_path = LUMINUMBRA_SOURCE_ROOT;
    input.submit_terrain_chunks = [](const glm::vec4(&)[6]) {
        return TerrainSubmitStats{};
    };
    input.submit_ladder = [](const FarWorldPrepareDraw&) {
        return FarWorldSubmitStats{};
    };
    StaticModelTex authored;
    authored.albedoLayer = 0;
    authored.alphaTest = true;
    authored.doubleSided = true;
    bool useAuthored = false;
    input.static_model_tex = [&](const std::string&) -> const StaticModelTex* {
        return useAuthored ? &authored : nullptr;
    };
    ModelDetailStats casterDetail;
    GBufferPass::ShadowCasterView view{.camera_position = glm::vec3(0),
                                       .time_seconds = 42.25f,
                                       .cascade = 0,
                                       .static_model_texture_array = {},
                                       .static_model_tex = input.static_model_tex,
                                       .detail = &casterDetail};
    GBufferDrawStats lastStats;
    const auto populate = [&](const char* key, std::size_t count, const glm::vec3& position) {
        entities.clear();
        for (std::size_t i = 0; i < count; ++i) {
            const auto entity = entities.create();
            entities.emplace<TransformComponent>(entity).position = position;
            entities.emplace<StaticMeshComponent>(entity).meshPath = key;
        }
        input.static_model_texture_array = view.static_model_texture_array;
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        glCullFace(GL_BACK);
        const auto stats = pass.execute_external(ctx, entities, input);
        lastStats = stats;
        EXPECT_EQ(stats.invalid_program_refusals, 0u);
        pass.prepare_shadow_casters(ctx, entities, input.tree_impostor_enabled);
    };
    const auto countCasters = [&] {
        casterDetail = {};
        caster.use();
        caster.setMat4("u_lightSpaceMatrix", glm::mat4(1));
        glEnable(GL_RASTERIZER_DISCARD);
        glBeginQuery(GL_PRIMITIVES_GENERATED, query);
        pass.draw_shadow_casters(caster, view);
        glEndQuery(GL_PRIMITIVES_GENERATED);
        glDisable(GL_RASTERIZER_DISCARD);
        GLuint primitives = 0;
        glGetQueryObjectuiv(query, GL_QUERY_RESULT, &primitives);
        EXPECT_EQ(primitives, pass.shadow_caster_work().submitted_instances);
        EXPECT_EQ(primitives, casterDetail.visible_instances());
        EXPECT_EQ(primitives, casterDetail.submitted_triangles);
        EXPECT_LE(pass.shadow_caster_work().submitted_instances,
                  GBufferPass::kTreeCasterInstanceBudget / kTreeCasterCascades);
        EXPECT_LE(pass.shadow_caster_work().candidate_visits,
                  GBufferPass::kTreeCasterCandidateBudget);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        return primitives;
    };
    const auto expectMaterial = [&](int alpha, float wind) {
        GLint actualAlpha = -1, actualLayer = -2;
        GLfloat actualWind = -1, actualTime = -1;
        const auto program = RenderProbe::Program(caster.handle());
        glGetUniformiv(program, glGetUniformLocation(program, "u_alphaTest"), &actualAlpha);
        glGetUniformiv(program, glGetUniformLocation(program, "u_albedoLayer"), &actualLayer);
        glGetUniformfv(program, glGetUniformLocation(program, "u_windStrength"), &actualWind);
        glGetUniformfv(program, glGetUniformLocation(program, "u_time"), &actualTime);
        EXPECT_EQ(actualAlpha, alpha);
        EXPECT_EQ(actualLayer,
                  useAuthored && view.static_model_texture_array ? authored.albedoLayer : -1);
        EXPECT_FLOAT_EQ(actualWind, wind);
        EXPECT_FLOAT_EQ(actualTime, view.time_seconds);
    };
    const auto expectCoverage = [&](bool covered) {
        caster.use();
        caster.setMat4("u_lightSpaceMatrix", glm::translate(glm::mat4(1), glm::vec3(0, 0, 3)));
        glBindFramebuffer(GL_FRAMEBUFFER, RenderProbe::Framebuffer(pass.gbuffer()));
        glViewport(0, 0, 16, 16);
        glClipControl(GL_LOWER_LEFT, GL_NEGATIVE_ONE_TO_ONE);
        glDepthFunc(GL_LESS);
        glClearDepth(1.0);
        glClear(GL_DEPTH_BUFFER_BIT);
        pass.draw_shadow_casters(caster, view);
        float depth = 1.0f;
        glReadPixels(8, 8, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &depth);
        EXPECT_EQ(depth < 1.0f, covered);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };
    // A bush takes its coarser meshes by distance, on the way from the cache to the draw.
    for (std::uint32_t level = 1; level <= 3; ++level) {
        std::vector<std::uint32_t> indices;
        for (std::uint32_t i = 0; i < 3 * (level + 1); ++i)
            indices.push_back(i % 3);
        pass.register_cached_mesh(
            "procgen://bush_shadow.lod" + std::to_string(level),
            MeshLoader::CreateFromArrays({{{-.5f, -.5f, 0}, {0, 0, 1}, {0, 0}},
                                          {{.5f, -.5f, 0}, {0, 0, 1}, {1, 0}},
                                          {{0, .5f, 0}, {0, 0, 1}, {.5f, 1}}},
                                         indices));
    }
    ctx.lod_view = LodView::FromProjection(1080, 2.4f);
    for (const auto& [distance, triangles] :
         {std::pair{19.f, 1u}, {21.f, 2u}, {49.f, 2u}, {51.f, 3u}, {149.f, 3u}, {151.f, 4u}}) {
        populate("procgen://bush_shadow", 1, {0, 0, -distance});
        EXPECT_EQ(lastStats.static_prop_triangles, triangles) << distance;
    }
    ctx.lod_view = {};
    populate("procgen://tree_shadow_leaf", 0, {0, 0, -3});
    EXPECT_EQ(countCasters(), 0u);
    for (const char* key : {"procgen://bush_shadow", "procgen://prop_shadow"}) {
        populate(key, 1, {0, 0, -3});
        EXPECT_EQ(countCasters(), 0u);
    }
    populate("procgen://tree_shadow_leaf", 1, {0, 0, -3});
    EXPECT_EQ(countCasters(), 1u);
    expectMaterial(2, .85f);
    expectCoverage(true);
    // A genuine orthographic camera volume covers x=[2,4], y=[-2,2], z=[-5,-1].
    // The tree at x=0 is outside even after its mesh sphere radius is included.
    planes[0] = {1, 0, 0, -2};
    planes[1] = {-1, 0, 0, 4};
    planes[2] = {0, 1, 0, 2};
    planes[3] = {0, -1, 0, 2};
    planes[4] = {0, 0, 1, 5};
    planes[5] = {0, 0, -1, -1};
    populate("procgen://tree_shadow_leaf", 1, {0, 0, -3});
    // Re-executing with the same volume produces no camera-group draw primitives.
    glEnable(GL_RASTERIZER_DISCARD);
    glBeginQuery(GL_PRIMITIVES_GENERATED, query);
    const auto culled = pass.execute_external(ctx, entities, input);
    glEndQuery(GL_PRIMITIVES_GENERATED);
    glDisable(GL_RASTERIZER_DISCARD);
    GLuint cameraPrimitives = 1;
    glGetQueryObjectuiv(query, GL_QUERY_RESULT, &cameraPrimitives);
    EXPECT_EQ(cameraPrimitives, 0u);
    EXPECT_EQ(culled.model_detail.visible_instances(), 0u);
    EXPECT_EQ(pass.static_prop_work().instances, 0u);
    EXPECT_EQ(countCasters(), 1u);
    expectCoverage(true);
    // A view of a point light draws only what stands inside it.
    const glm::vec4(&light)[6] = planes;
    view.planes = &light;
    view.detail = nullptr;
    expectCoverage(false);
    std::fill_n(planes, 6, glm::vec4(0, 0, 0, 1));
    expectCoverage(true);
    EXPECT_EQ(pass.shadow_caster_work().submitted_instances, 1u) << "that is the sun's count";
    view.planes = nullptr;
    view.detail = &casterDetail;
    populate("procgen://tree_shadow_bark", 1, {0, 0, -3});
    EXPECT_EQ(countCasters(), 1u);
    expectMaterial(0, 0.0f);
    expectCoverage(false);
    useAuthored = true;
    view.static_model_texture_array = RenderProbe::Array(resources, "caster", array);
    populate("procgen://tree_shadow_leaf", 1, {0, 0, -3});
    EXPECT_EQ(countCasters(), 1u);
    expectMaterial(3, 1.0f);
    expectCoverage(true);
    authored.alphaTest = authored.doubleSided = false;
    EXPECT_EQ(countCasters(), 1u);
    expectMaterial(0, 1.0f);
    expectCoverage(false);
    view.static_model_texture_array = {};
    EXPECT_EQ(countCasters(), 1u);
    expectMaterial(2, .85f);
    expectCoverage(true);
    // Empty metadata lookup is also a quiet procedural fallback for direct hosts.
    input.static_model_tex = {};
    EXPECT_EQ(countCasters(), 1u);
    expectMaterial(2, .85f);
    input.static_model_tex = [&](const std::string&) -> const StaticModelTex* {
        return nullptr;
    };
    useAuthored = false;
    populate("procgen://tree_shadow_leaf", 1, {40, 1000, 0});
    EXPECT_EQ(countCasters(), 1u) << "distance is horizontal and inclusive at 40 m";
    populate("procgen://tree_shadow_leaf", 1, {40.01f, 0, 0});
    EXPECT_EQ(countCasters(), 0u);
    populate("procgen://tree_shadow_leaf", GBufferPass::kTreeCasterCandidateBudget + 1, {41, 0, 0});
    EXPECT_EQ(countCasters(), 0u);
    EXPECT_EQ(pass.shadow_caster_work().candidate_visits, 0u) << "distance prunes the entire index";
    populate("procgen://tree_shadow_leaf", GBufferPass::kTreeCasterInstanceBudget + 1, {0, 0, -3});
    GLuint framePrimitives = 0;
    for (int cascade = 0; cascade < ShadowMap::CASCADE_COUNT; ++cascade) {
        view.cascade = cascade;
        const auto primitives = countCasters();
        EXPECT_EQ(primitives,
                  cascade < kTreeCasterCascades
                      ? GBufferPass::kTreeCasterInstanceBudget / kTreeCasterCascades
                      : 0u);
        framePrimitives += primitives;
    }
    EXPECT_EQ(framePrimitives, GBufferPass::kTreeCasterInstanceBudget);
    view.cascade = -1;
    EXPECT_EQ(countCasters(), 0u);
}

void ExpectShadowRasterState(const Luminumbra::Rendering::ShadowPass::CallerState& expected) {
    const auto actual = Luminumbra::Rendering::ShadowPass::CallerState::QueryExternal();
    EXPECT_EQ(actual.depth.function, expected.depth.function);
    EXPECT_EQ(actual.depth.write_mask, expected.depth.write_mask);
    EXPECT_EQ(actual.depth.test_enabled, expected.depth.test_enabled);
    EXPECT_EQ(actual.clip_origin, expected.clip_origin);
    EXPECT_EQ(actual.clip_depth, expected.clip_depth);
    EXPECT_EQ(actual.clear_depth, expected.clear_depth);
    EXPECT_EQ(actual.cull_face, expected.cull_face);
    EXPECT_EQ(actual.cull_enabled, expected.cull_enabled);
    // Neither entry point may change polygon offset, including its dormant values.
    EXPECT_EQ(glIsEnabled(GL_POLYGON_OFFSET_FILL), GL_TRUE);
    GLfloat factor = 0, units = 0;
    glGetFloatv(GL_POLYGON_OFFSET_FACTOR, &factor);
    glGetFloatv(GL_POLYGON_OFFSET_UNITS, &units);
    EXPECT_EQ(factor, -2.5f);
    EXPECT_EQ(units, 3.25f);
}

TEST(PassContext, ShadowRejectsInvalidInputsBeforeClearingOrSubmitting) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    RenderResourceRegistry registry, foreign;
    ShadowPass pass;
    pass.shadow_map().resolution = 8;
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(pass.init_shadow_map(registry));
    ShadowPassInput input;
    input.light_space_matrices.assign(ShadowMap::CASCADE_COUNT, glm::mat4(1));
    unsigned submissions = 0;
    input.submit_terrain = [&](const glm::vec4*) {
        ++submissions;
        return TerrainSubmitStats{1, 1, 3};
    };
    RenderContext context;
    const auto caller = ShadowPass::CallerState::QueryExternal();
    glViewport(2, 3, 5, 7);
    glUseProgram(0);
    const float occupied = .375f;
    glClearTexImage(RenderProbe::Name(pass.shadow_map(), pass.shadow_map().targets.depth),
                    0,
                    GL_DEPTH_COMPONENT,
                    GL_FLOAT,
                    &occupied);
    const auto reject = [&](const ShadowPass::CallerState& state) {
        pass.execute(context, input, state);
        EXPECT_EQ(submissions, 0u);
        std::array<GLint, 4> viewport{};
        glGetIntegerv(GL_VIEWPORT, viewport.data());
        EXPECT_EQ(viewport, (std::array<GLint, 4>{2, 3, 5, 7}));
        GLint program = -1;
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        EXPECT_EQ(program, 0);
        std::array<float, 8 * 8 * ShadowMap::CASCADE_COUNT> depth{};
        glGetTextureImage(Rhi::Gl::Resources::texture_name(registry, "shadow_depth_cascades"),
                          0,
                          GL_DEPTH_COMPONENT,
                          GL_FLOAT,
                          static_cast<GLsizei>(sizeof(depth)),
                          depth.data());
        EXPECT_TRUE(std::ranges::all_of(depth, [=](float d) { return d == occupied; }));
        EXPECT_TRUE(pass.shadow_map().light_space_matrices.empty());
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };
    context.registry = &foreign;
    reject(caller);
    context.registry = &registry;
    auto invalid = caller;
    invalid.clear_depth = -1;
    reject(invalid);
    auto& map = pass.shadow_map();
    std::swap(map.targets.depth, map.targets.tint);
    reject(caller);
    std::swap(map.targets.depth, map.targets.tint);

    const std::vector<GlassPaneItem> panes(1);
    input.glass_items = &panes;
    GLuint buffer = 0;
    GLuint pane = 0;
    glCreateVertexArrays(1, &pane);
    input.pane = Rhi::Gl::Resources::import_geometry(registry, "shadow_quad", pane);
    glCreateBuffers(1, &buffer);
    glNamedBufferData(buffer, 5 * 3 * sizeof(float), nullptr, GL_STATIC_DRAW);
    glVertexArrayVertexBuffer(pane, 0, buffer, 0, 3 * sizeof(float));
    glVertexArrayAttribFormat(pane, 0, 3, GL_FLOAT, GL_FALSE, 0);
    glEnableVertexArrayAttrib(pane, 0);
    reject(caller); // A sixth position would overrun the borrowed store.
    glNamedBufferData(buffer, 6 * 3 * sizeof(float), nullptr, GL_STATIC_DRAW);
    const auto borrowed = Rhi::shadow_quad(registry, input);
    ASSERT_TRUE(registry.valid(borrowed));
    input.glass_items = nullptr;
    const auto stale = map.targets;
    pass.destroy_shadow_map(registry);
    EXPECT_FALSE(registry.valid(borrowed));
    EXPECT_TRUE(glIsVertexArray(pane));
    glDeleteVertexArrays(1, &pane);
    glDeleteBuffers(1, &buffer);
    ASSERT_TRUE(pass.init_shadow_map(registry));
    glClearTexImage(
        RenderProbe::Name(map, map.targets.depth), 0, GL_DEPTH_COMPONENT, GL_FLOAT, &occupied);
    const auto live = map.targets;
    map.targets = stale;
    reject(caller);
    map.targets = live;
    pass.execute(context, input, caller);
    EXPECT_EQ(submissions, ShadowMap::CASCADE_COUNT);
    registry.reset();
    ASSERT_TRUE(pass.init_shadow_map(registry));
    EXPECT_FALSE(registry.valid(live.depth_target));
    EXPECT_TRUE(registry.valid(map.targets.depth_target));
    pass.destroy_shadow_map(registry);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(PassContext, ShadowKnownAndExternalRasterRestorationAreEquivalent) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    RenderResourceRegistry registry;
    ShadowPass pass;
    pass.shadow_map().resolution = 8;
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(pass.init_shadow_map(registry));
    struct Cleanup {
        ShadowPass& pass;
        RenderResourceRegistry& registry;
        GLuint vao = 0;
        GLuint vbo = 0;
        ~Cleanup() {
            glDeleteVertexArrays(1, &vao);
            glDeleteBuffers(1, &vbo);
            pass.destroy_shadow_map(registry);
        }
    } cleanup{pass, registry, 0, 0};
    glGenVertexArrays(1, &cleanup.vao);
    glGenBuffers(1, &cleanup.vbo);
    const std::array<float, 18> vertices{
        -1, -1, 0, 1, -1, 0, 1, 1, 0, -1, -1, 0, 1, 1, 0, -1, 1, 0};
    glBindVertexArray(cleanup.vao);
    glBindBuffer(GL_ARRAY_BUFFER, cleanup.vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices.data(), GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), nullptr);
    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    ShadowPassInput input;
    input.light_space_matrices.assign(ShadowMap::CASCADE_COUNT, glm::mat4(1.0f));
    unsigned submissions = 0;
    input.submit_terrain = [&](const glm::vec4(&)[6]) {
        ++submissions;
        return TerrainSubmitStats{};
    };
    const std::vector<GlassPaneItem> glass{
        {.model = glm::mat4(1.0f), .tint = glm::vec3(0.25f, 0.5f, 0.75f), .thickness = 1.0f}};
    input.pane = Rhi::Gl::Resources::import_geometry(registry, "shadow_quad", cleanup.vao);
    // Three caller conventions, two entry points and four tint transitions.
    const std::array<ShadowPass::CallerState, 3> callers{
        ShadowPass::CallerState{.depth = {.function = Rhi::DepthCompare::Greater,
                                          .write_mask = true,
                                          .test_enabled = true},
                                .clip_origin = Rhi::ClipOrigin::LowerLeft,
                                .clip_depth = Rhi::ClipDepth::ZeroToOne,
                                .clear_depth = 0.0,
                                .cull_face = Rhi::CullFace::Back,
                                .cull_enabled = true},
        ShadowPass::CallerState{.depth = {.function = Rhi::DepthCompare::Always,
                                          .write_mask = false,
                                          .test_enabled = false},
                                .clip_origin = Rhi::ClipOrigin::UpperLeft,
                                .clip_depth = Rhi::ClipDepth::NegativeOneToOne,
                                .clear_depth = 0.375,
                                .cull_face = Rhi::CullFace::Front,
                                .cull_enabled = false},
        ShadowPass::CallerState{.depth = {.function = Rhi::DepthCompare::LessEqual,
                                          .write_mask = false,
                                          .test_enabled = true},
                                .clip_origin = Rhi::ClipOrigin::LowerLeft,
                                .clip_depth = Rhi::ClipDepth::NegativeOneToOne,
                                .clear_depth = 1.0,
                                .cull_face = Rhi::CullFace::Both,
                                .cull_enabled = true}};
    const RenderContext context;
    glEnable(GL_POLYGON_OFFSET_FILL);
    glPolygonOffset(-2.5f, 3.25f);
    for (const auto& caller : callers) {
        // Eight texels per side, four cascades: fixed-size readback oracle.
        std::array<std::array<float, 8 * 8 * ShadowMap::CASCADE_COUNT>, 4> reference_depth{};
        std::array<std::array<unsigned char, 8 * 8 * ShadowMap::CASCADE_COUNT * 4>, 4>
            reference_tint{};
        for (const bool external : {false, true}) {
            for (int phase = 0; phase < 4; ++phase) {
                SCOPED_TRACE(phase);
                input.glass_items = phase == 1 ? &glass : nullptr;
                caller.Restore();
                const unsigned before = submissions;
                if (external)
                    pass.execute_external(context, input);
                else
                    pass.execute(context, input, caller);
                EXPECT_EQ(submissions - before, ShadowMap::CASCADE_COUNT);
                EXPECT_EQ(pass.tint_dirty(), phase == 1);
                ExpectShadowRasterState(caller);
                const auto index = static_cast<std::size_t>(phase);
                auto depths = reference_depth[index];
                auto tints = reference_tint[index];
                glGetTextureImage(
                    RenderProbe::Name(pass.shadow_map(), pass.shadow_map().targets.depth),
                    0,
                    GL_DEPTH_COMPONENT,
                    GL_FLOAT,
                    static_cast<GLsizei>(sizeof(depths)),
                    depths.data());
                glGetTextureImage(
                    RenderProbe::Name(pass.shadow_map(), pass.shadow_map().targets.tint),
                    0,
                    GL_RGBA,
                    GL_UNSIGNED_BYTE,
                    static_cast<GLsizei>(sizeof(tints)),
                    tints.data());
                if (external) {
                    EXPECT_EQ(depths, reference_depth[index]);
                    EXPECT_EQ(tints, reference_tint[index]);
                } else {
                    reference_depth[index] = depths;
                    reference_tint[index] = tints;
                }
                if (phase == 1) {
                    EXPECT_TRUE(std::any_of(tints.begin(), tints.end(), [](unsigned char value) {
                        return value != 255;
                    }));
                } else {
                    EXPECT_TRUE(std::all_of(tints.begin(), tints.end(), [](unsigned char value) {
                        return value == 255;
                    }));
                }
            }
        }
    }
    const auto& caller = callers[1];
    caller.Restore();
    input.submit_terrain = [](const glm::vec4(&)[6]) -> TerrainSubmitStats {
        throw std::runtime_error("terrain submission failed");
    };
    EXPECT_THROW(pass.execute(context, input, caller), std::runtime_error);
    ExpectShadowRasterState(caller);
    EXPECT_THROW(pass.execute_external(context, input), std::runtime_error);
    ExpectShadowRasterState(caller);
    // Missing matrices and resources must refuse before changing caller state.
    for (const std::size_t count : {0u, 3u}) {
        input.light_space_matrices.assign(count, glm::mat4(1.0f));
        pass.execute(context, input, caller);
        ExpectShadowRasterState(caller);
        pass.execute_external(context, input);
        ExpectShadowRasterState(caller);
    }
    pass.reset_shader();
    pass.execute(context, input, caller);
    ExpectShadowRasterState(caller);
    pass.execute_external(context, input);
    ExpectShadowRasterState(caller);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

} // namespace

TEST(PassContext, LivePrecipitationStartsStopsAndRetainsOtherEmitters) {
    HiddenGlContext gl;
    if (!gl.ready())
        GTEST_SKIP() << gl.error();
    using Luminumbra::Rendering::ParticlePass;
    ParticlePass pass;
    pass.init_buffers();
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "data/common/particles";
    const auto ambient = pass.add_emitter(root / "fixture_sparkle.json", glm::vec3(0));
    ASSERT_NE(ambient, ParticlePass::kInvalidEmitter);
    pass.set_precipitation(root, glm::vec3(0), 0, 0);
    pass.rebuild_emitter_descriptors(1337, 0);
    ASSERT_EQ(pass.emitter_descriptors().size(), 1u);
    pass.set_precipitation(root, glm::vec3(0), 1, 0);
    pass.rebuild_emitter_descriptors(1337, 0);
    ASSERT_EQ(pass.emitter_descriptors().size(), 2u);
    pass.update(0.1f);
    EXPECT_GT(pass.frame_instance_count(), 400u)
        << "live rain must actually emit world-space drops";
    // A weather change retains emitter identities and unrelated particles.
    pass.set_precipitation(root, glm::vec3(100, 200, -100), 0, 1);
    pass.rebuild_emitter_descriptors(1337, 1);
    ASSERT_EQ(pass.emitter_descriptors().size(), 3u);
    EXPECT_EQ(pass.emitter_descriptors().front().id, ambient);
    for (int i = 0; i < 20; ++i) {
        pass.set_precipitation(root, glm::vec3(100, 200, -100), 0, 1);
        pass.update(0.1f);
    }
    EXPECT_GT(pass.frame_instance_count(), 1000u) << "snow must emit beyond the old rain lifetime";
    pass.rebuild_emitter_descriptors(1337, 2);
    EXPECT_EQ(pass.emitter_descriptors().size(), 3u)
        << "repeated weather updates must not duplicate emitters";
    pass.set_precipitation(root, glm::vec3(100, 200, -100), 0, 0);
    for (int i = 0; i < 60; ++i)
        pass.update(0.1f);
    EXPECT_LT(pass.frame_instance_count(), 400u)
        << "precipitation must stop while ambient emission survives";
    EXPECT_GT(pass.frame_instance_count(), 0u);
    pass.clear_emitters();
    pass.set_precipitation(root, glm::vec3(0), 1, 0);
    pass.rebuild_emitter_descriptors(1337, 3);
    EXPECT_EQ(pass.emitter_descriptors().size(), 1u)
        << "world reset must recreate the weather emitter";
    pass.update(0.1f);
    EXPECT_GT(pass.frame_instance_count(), 400u);
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    pass.destroy_buffers();
}

TEST(PassContext, SnowSwitchRetiresStaleRainParticles) {
    HiddenGlContext gl;
    if (!gl.ready()) {
        GTEST_SKIP() << gl.error();
    }
    using Luminumbra::Rendering::ParticlePass;
    ParticlePass pass;
    pass.init_buffers();
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "data/common/particles";
    const glm::vec3 camera(0.0f, 100.0f, 0.0f);
    for (const bool start_with_snow : {false, true}) {
        for (const bool clear_between : {false, true}) {
            SCOPED_TRACE(::testing::Message()
                         << "snow=" << start_with_snow << " clear=" << clear_between);
            pass.clear_emitters();
            // Removing spray leaves emitter ids distinct from vector indices.
            ASSERT_NE(pass.add_waterfall_spray(root / "waterfall_spray.json", camera, 8.0f, 4.0f),
                      ParticlePass::kInvalidEmitter);
            ASSERT_NE(pass.add_emitter(root / "fixture_sparkle.json", camera),
                      ParticlePass::kInvalidEmitter);
            pass.set_precipitation(root, camera, start_with_snow ? 0 : 1, start_with_snow ? 1 : 0);
            pass.clear_waterfall_spray();
            pass.rebuild_emitter_descriptors(1337, 0);
            const auto count_type = [&](uint32_t type) {
                const auto states = pass.live_particle_states();
                return std::count_if(states.begin(), states.end(), [&](const auto& particle) {
                    return pass.emitter_descriptors().at(particle.emitter_index).type == type;
                });
            };
            const uint32_t old_type = start_with_snow ? 2u : 1u;
            const uint32_t new_type = start_with_snow ? 1u : 2u;
            for (int frame = 0; frame < 3; ++frame) {
                pass.update(0.1f);
            }
            ASSERT_GT(count_type(old_type), 0);
            EXPECT_EQ(pass.live_precipitation_particle_count(),
                      static_cast<std::size_t>(count_type(old_type)));
            const auto ambient_count = count_type(0u);
            ASSERT_GT(ambient_count, 0);
            if (clear_between) {
                const auto drops = count_type(old_type);
                pass.set_precipitation(root, camera, 0, 0);
                pass.update(0.0f);
                EXPECT_EQ(count_type(old_type), drops) << "clear weather keeps natural fade-out";
            }
            pass.set_precipitation(root, camera, start_with_snow ? 1 : 0, start_with_snow ? 0 : 1);
            pass.rebuild_emitter_descriptors(1337, 0);
            const auto descriptor_hash = pass.emitter_descriptor_hash();
            EXPECT_GT(count_type(old_type), 0) << "retirement waits for the frame update";
            pass.update(0.0f); // Retires the switched-off type without aging or spawning.
            EXPECT_EQ(pass.frame_instance_count(), static_cast<std::size_t>(ambient_count))
                << "prepared streaks must be invalidated";
            EXPECT_EQ(count_type(old_type), 0);
            EXPECT_EQ(count_type(0u), ambient_count);
            EXPECT_EQ(pass.live_precipitation_particle_count(), 0u);
            pass.update(0.0f); // Nothing can age out or spawn at zero dt.
            EXPECT_EQ(count_type(old_type), 0);
            EXPECT_EQ(count_type(0u), ambient_count);
            EXPECT_EQ(pass.live_particle_count(), pass.live_particle_states().size());
            pass.update(0.1f);
            EXPECT_GT(count_type(new_type), 0);
            EXPECT_EQ(count_type(old_type), 0);
            EXPECT_EQ(pass.live_precipitation_particle_count(),
                      static_cast<std::size_t>(count_type(new_type)));
            const auto prepared = pass.frame_instance_count();
            pass.set_precipitation(root, camera, start_with_snow ? 1 : 0, start_with_snow ? 0 : 1);
            pass.update(0.0f);
            EXPECT_EQ(pass.frame_instance_count(), prepared) << "retire once per switch";
            pass.rebuild_emitter_descriptors(1337, 0);
            EXPECT_EQ(pass.emitter_descriptor_hash(), descriptor_hash);
            // Mixed precipitation preserves both kinds, including existing drops.
            const auto retained = count_type(new_type);
            pass.set_precipitation(root, camera, 1, 1);
            pass.update(0.0f);
            EXPECT_EQ(count_type(new_type), retained);
            pass.update(0.1f);
            EXPECT_GT(count_type(1u), 0);
            EXPECT_GT(count_type(2u), 0);
            EXPECT_EQ(pass.live_precipitation_particle_count(),
                      static_cast<std::size_t>(count_type(1u) + count_type(2u)));
        }
    }
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    pass.destroy_buffers();
}

TEST(PassContext, LivePrecipitationParticleCountExcludesOtherEmittersAndDrains) {
    HiddenGlContext gl;
    if (!gl.ready()) {
        GTEST_SKIP() << gl.error();
    }
    using Luminumbra::Rendering::ParticlePass;
    ParticlePass pass;
    EXPECT_EQ(pass.live_precipitation_particle_count(), 0u);
    pass.init_buffers();
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "data/common/particles";
    const glm::vec3 camera(0.0f);
    ASSERT_NE(pass.add_waterfall_spray(root / "waterfall_spray.json", camera, 8.0f, 4.0f),
              ParticlePass::kInvalidEmitter);
    ASSERT_NE(pass.add_emitter(root / "fixture_sparkle.json", camera),
              ParticlePass::kInvalidEmitter);
    pass.update(0.1f);
    EXPECT_GT(pass.live_particle_count(), 0u);
    EXPECT_EQ(pass.live_precipitation_particle_count(), 0u);
    pass.set_precipitation(root, camera, 1, 1);
    const auto splash = pass.add_splash_emitter(root / "precip_splash.json");
    ASSERT_NE(splash, ParticlePass::kInvalidEmitter);
    // Exercise id-to-index resolution after removal, with another live spray retained below.
    pass.clear_waterfall_spray();
    ASSERT_NE(pass.add_waterfall_spray(root / "waterfall_spray.json", camera, 8.0f, 4.0f),
              ParticlePass::kInvalidEmitter);
    pass.rebuild_emitter_descriptors(1337, 0);
    for (int frame = 0; frame < 10; ++frame) {
        pass.update(0.1f);
    }
    const auto states = pass.live_particle_states();
    std::size_t expected = 0;
    std::size_t splashes = 0;
    float longest_lifetime = 0.0f;
    for (const auto& particle : states) {
        const auto& descriptor = pass.emitter_descriptors().at(particle.emitter_index);
        if (descriptor.type == 1u || descriptor.type == 2u || descriptor.id == splash) {
            ++expected;
            longest_lifetime = std::max(longest_lifetime, particle.lifetime);
        }
        if (descriptor.id == splash) {
            ++splashes;
        }
    }
    ASSERT_GT(splashes, 0u);
    ASSERT_GT(expected, splashes);
    EXPECT_EQ(pass.live_precipitation_particle_count(), expected);
    EXPECT_EQ(pass.live_particle_count(), states.size());
    EXPECT_LT(expected, pass.live_particle_count());
    pass.set_precipitation(root, camera, 0, 0);
    pass.update(0.1f);
    EXPECT_GT(pass.live_precipitation_particle_count(), 0u);
    const int drain_steps = static_cast<int>(std::ceil(longest_lifetime / 0.1f)) + 5;
    for (int step = 0; step < drain_steps; ++step) {
        pass.update(0.1f);
    }
    EXPECT_EQ(pass.live_precipitation_particle_count(), 0u);
    EXPECT_GT(pass.live_particle_count(), 0u);
    pass.clear_emitters();
    EXPECT_EQ(pass.live_precipitation_particle_count(), 0u);
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    pass.destroy_buffers();
}

TEST(PassContext, CpuAndGpuGrassTrackUploadedMeshReplacementAndRemoval) {
    HiddenGlContext gl;
    if (!gl.ready())
        GTEST_SKIP() << gl.error();
    using Luminumbra::Rendering::FoliageGroundMesh;
    using Luminumbra::Rendering::FoliagePass;
    const auto fallback = +[](void*, float, float) {
        FoliagePass::SurfaceSample s;
        s.height = 100; // visibly wrong analytic surface; the uploaded mesh must win
        return s;
    };
    const std::vector<Luminumbra::u32> indices{0, 2, 3, 0, 3, 1};
    for (bool gpu : {false, true}) {
        SCOPED_TRACE(gpu ? "GPU" : "CPU");
        FoliagePass pass;
        pass.init_buffers();
        pass.set_readback_enabled(true);
        pass.use_rendered_ground();
        ASSERT_TRUE(pass.load_scatter_set(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                                          "data/common/foliage/scatter_set.json"));
        if (gpu) {
            pass.init_compute(LUMINUMBRA_SOURCE_ROOT);
            ASSERT_TRUE(pass.gpu_scatter_active());
        }
        FoliagePass::ChunkScatter chunk;
        chunk.density = 0.5f;
        chunk.biome_id = 1;
        const auto rebuild = [&] {
            for (int frame = 0; frame < 5; ++frame) {
                pass.rebuild_instances({chunk}, fallback, nullptr, glm::vec3(16, 10, 16));
                glFinish(); // drain the actual asynchronous GPU readback on the next rebuild
            }
        };
        std::vector<Luminumbra::VoxelVertex> vertices{{{0, 8, 0}, {0, 1, 0}, 3},
                                                      {{32, 11.2f, 0}, {0, 1, 0}, 3},
                                                      {{0, 11.2f, 32}, {0, 1, 0}, 3},
                                                      {{32, 8, 32}, {0, 1, 0}, 3}};
        pass.update_ground_mesh(1, glm::ivec3(0), vertices, indices);
        rebuild();
        ASSERT_GT(pass.instances().size(), 100u);
        const FoliageGroundMesh original(glm::vec3(0), vertices, indices);
        for (const auto& blade : pass.instances()) {
            const auto ground = original.sample(blade.pos[0], blade.pos[2]);
            ASSERT_TRUE(ground.valid);
            EXPECT_NEAR(blade.pos[1], ground.height, 0.0001f);
        }
        const auto original_count = pass.instances().size();
        for (auto& vertex : vertices)
            vertex.position.y -= 2;
        pass.update_ground_mesh(1, glm::ivec3(0), vertices, indices);
        rebuild();
        ASSERT_EQ(pass.instances().size(), original_count);
        for (const auto& blade : pass.instances())
            EXPECT_NEAR(
                blade.pos[1], original.sample(blade.pos[0], blade.pos[2]).height - 2, 0.0001f);
        const auto first_position = pass.instances().front();
        chunk.biome_id = 2;
        rebuild();
        ASSERT_GT(pass.instances().size(), 100u);
        EXPECT_NE(pass.instances().front().pos[0], first_position.pos[0]);
        for (const auto& blade : pass.instances())
            EXPECT_NEAR(
                blade.pos[1], original.sample(blade.pos[0], blade.pos[2]).height - 2, 0.0001f);
        chunk.density = 0.1f;
        rebuild();
        EXPECT_LT(pass.instances().size(), original_count / 2);
        pass.remove_ground_mesh(1);
        rebuild();
        EXPECT_TRUE(pass.instances().empty()) << "unloaded terrain must not leave floating grass";
        pass.update_ground_mesh(1, glm::ivec3(0), vertices, indices);
        rebuild();
        ASSERT_FALSE(pass.instances().empty());
        pass.clear_ground_meshes();
        EXPECT_EQ(pass.frame_instance_count(), 0u);
        rebuild();
        EXPECT_TRUE(pass.instances().empty())
            << "world changes must discard all mesh and readback history";
        pass.destroy_compute();
        pass.destroy_buffers();
    }
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
}

TEST(PassContext, AuthoredStaticDrawsRespectTerrainIsolation) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    namespace SH = Luminumbra::Client::ScenarioHarness;
    constexpr unsigned extent = 64;
    RenderResourceRegistry resources;
    GBufferPass pass;
    struct Cleanup {
        GBufferPass& pass;
        RenderResourceRegistry& resources;
        ~Cleanup() {
            pass.reset_shaders();
            pass.destroy_instanced_static_mesh();
            pass.destroy_gbuffer(resources);
        }
    } cleanup{pass, resources};
    pass.init_geometry_shader(LUMINUMBRA_SOURCE_ROOT);
    pass.init_instanced_static_mesh(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(pass.geometry_shader() && pass.geometry_shader()->IsValid());
    ASSERT_TRUE(pass.instanced_static_mesh_shader() &&
                pass.instanced_static_mesh_shader()->IsValid());
    pass.init_gbuffer(resources, extent, extent);
    ASSERT_NE(RenderProbe::Framebuffer(pass.gbuffer()), 0u);

    Camera camera({0, 0, 0}, {0, 1, 0}, -90, 0);
    RenderViewDescription description;
    description.width = description.height = extent;
    description.revision = 1;
    description.near_plane = camera.GetNearPlane();
    description.far_plane = camera.GetFarPlane();
    const auto view_matrix = camera.GetViewMatrix();
    const auto projection = camera.GetProjectionMatrix(extent, extent);
    std::copy_n(glm::value_ptr(view_matrix), 16, description.view.begin());
    std::copy_n(glm::value_ptr(projection), 16, description.projection.begin());
    const auto view = RenderView::Validate(description);
    glm::vec4 planes[6];
    for (size_t i = 0; i < 6; ++i)
        planes[i] = glm::make_vec4(view.frustum_planes()[i].data());

    auto mesh = std::make_shared<StaticMesh>();
    mesh->identity = "isolation-quad";
    mesh->vertices = {{{-1, -1, -3}, {0, 0, 1}, {0, 0}},
                      {{1, -1, -3}, {0, 0, 1}, {1, 0}},
                      {{1, 1, -3}, {0, 0, 1}, {1, 1}},
                      {{-1, 1, -3}, {0, 0, 1}, {0, 1}}};
    mesh->indices = {0, 1, 2, 0, 2, 3};
    auto material = std::make_shared<StaticMaterial>();
    material->identity = "isolation-material";
    material->base_color = {.2, .6, .9, 1};
    auto snapshot = std::make_shared<StaticDrawSnapshot>();
    snapshot->revision = 1;
    StaticDraw draw;
    draw.key = {"placed", "quad", 0};
    draw.mesh = mesh;
    draw.material = material;
    draw.normal = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    snapshot->draws.push_back(std::move(draw));

    entt::registry entities;
    SH::IsolationConfig isolation;
    isolation.layer_mask = SH::IsolationLayer::Terrain;
    RenderContext context;
    context.camera = &camera;
    context.registry = &resources;
    context.screen_width = context.screen_height = extent;
    context.frustum_planes = planes;
    context.isolation = &isolation;
    unsigned terrain_submissions = 0;
    GBufferPassInput input;
    input.root_path = LUMINUMBRA_SOURCE_ROOT;
    input.authored_view = &view;
    input.authored_draws = snapshot;
    // No legacy terrain or entities: every covered pixel must come from the
    // actual authored pass reached through GBufferPass::execute.
    input.submit_terrain_chunks = [&](const glm::vec4(&)[6]) {
        ++terrain_submissions;
        return TerrainSubmitStats{};
    };
    glViewport(0, 0, extent, extent);
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0, 0, 0, 0);
    const auto render = [&] {
        pass.execute(context, entities, input);
        std::vector<float> depth(extent * extent), authored(extent * extent * 4);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, RenderProbe::Framebuffer(pass.gbuffer()));
        glReadPixels(0, 0, extent, extent, GL_DEPTH_COMPONENT, GL_FLOAT, depth.data());
        glReadBuffer(GL_COLOR_ATTACHMENT5);
        glReadPixels(0, 0, extent, extent, GL_RGBA, GL_FLOAT, authored.data());
        for (size_t i = 0; i < depth.size(); ++i)
            EXPECT_EQ(authored[i * 4 + 3], depth[i] > 0 ? 1.0f : 0.0f);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        return depth;
    };
    const auto enabled = render();
    const auto covered =
        std::count_if(enabled.begin(), enabled.end(), [](float depth) { return depth > 0; });
    ASSERT_GT(covered, 256);
    ASSERT_LT(covered, extent * extent);
    EXPECT_EQ(terrain_submissions, 1u);

    isolation.layer_mask = SH::IsolationLayer::Foliage;
    const auto suppressed = render();
    EXPECT_TRUE(
        std::all_of(suppressed.begin(), suppressed.end(), [](float depth) { return depth == 0; }));
    EXPECT_EQ(terrain_submissions, 1u);

    isolation.layer_mask = SH::IsolationLayer::Terrain;
    EXPECT_EQ(render(), enabled);
    EXPECT_EQ(terrain_submissions, 2u);

    // The top level is black and the 2K level is white. Magnify a tiny UV
    // patch to prove the uploaded base changes on the same immutable snapshot.
    auto map = std::make_shared<StaticTexture>();
    map->identity = "held-albedo";
    std::size_t full_bytes = 0;
    for (unsigned edge = 4096; edge > 0; edge /= 2) {
        const auto bytes = edge * edge * 4;
        full_bytes += bytes;
        map->mips.push_back({edge, edge, std::vector<std::uint8_t>(bytes, edge == 4096 ? 0 : 255)});
    }
    auto hero = std::make_shared<StaticMaterial>();
    hero->identity = "held-material";
    hero->textures.front().texture = map;
    hero->textures.front().scale = {0.0001, 0.0001};
    auto held = std::make_shared<StaticDrawSnapshot>(*snapshot);
    held->draws.front().hero_held = true;
    held->draws.front().material = hero;
    input.authored_draws = held;
    const auto sample = [&] {
        render();
        std::vector<float> pixels(extent * extent * 4);
        EXPECT_TRUE(Rhi::Gl::read_texture_rgba32f(
            RenderProbe::Name(pass.gbuffer(), pass.gbuffer().albedo()), pixels));
        return pixels[4 * (extent / 2 * extent + extent / 2)];
    };
    input.texture_pool = TexturePoolFor(6144 * kTextureMiB, 0, 512);
    EXPECT_GT(sample(), 0.9f);
    EXPECT_EQ(pass.texture_residency().bytes, full_bytes - 4096u * 4096u * 4u);
    EXPECT_EQ(pass.texture_residency().textures, 1u);
    EXPECT_EQ(pass.texture_residency().dropped, 1u);
    input.texture_pool.debug = true;
    EXPECT_NEAR(sample(), 0.125f, 0.01f);
    input.texture_pool = TexturePoolFor(8192 * kTextureMiB, 0, 512);
    EXPECT_LT(sample(), 0.1f);
    EXPECT_EQ(pass.texture_residency().bytes, full_bytes);
    input.texture_pool.budget = 4 * kTextureMiB;
    render();
    EXPECT_GT(pass.texture_residency().dropped, 1u);
    EXPECT_EQ(pass.texture_residency().bias, 0u);
    render();
    EXPECT_GT(pass.texture_residency().bias, 0u);
    input.texture_pool = {};
    EXPECT_LT(sample(), 0.1f);
    EXPECT_EQ(pass.texture_residency().bias, 0u);
    EXPECT_EQ(pass.texture_residency().bytes, full_bytes);
    EXPECT_EQ(pass.texture_residency().textures, 1u);
    input.authored_draws = snapshot;
    render();
    EXPECT_EQ(pass.texture_residency().textures, 0u);
    EXPECT_EQ(pass.texture_residency().bytes, 0u);

    // Exercise both StaticDrawPass boundaries against the same actual draws.
    // The pipeline already knows depth/target; an installed host may not.
    StaticDrawPass direct(LUMINUMBRA_SOURCE_ROOT);
    const StaticDrawPass::CallerState caller{
        .depth = {.function = GL_LEQUAL, .write_mask = GL_FALSE, .test_enabled = GL_FALSE},
        .draw_framebuffer = RenderProbe::Framebuffer(pass.gbuffer())};
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, caller.draw_framebuffer);
    caller.depth.Restore();
    const auto expect_restored = [&] {
        const auto restored = PassDepthState::QueryExternal();
        EXPECT_EQ(restored.function, caller.depth.function);
        EXPECT_EQ(restored.write_mask, caller.depth.write_mask);
        EXPECT_EQ(restored.test_enabled, caller.depth.test_enabled);
        GLint framebuffer = 0;
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &framebuffer);
        EXPECT_EQ(static_cast<GLuint>(framebuffer), caller.draw_framebuffer);
    };
    const auto empty = std::make_shared<StaticDrawSnapshot>();
    const auto invalid = std::make_shared<StaticDrawSnapshot>(*snapshot);
    invalid->draws[0].model[0] = std::numeric_limits<double>::infinity();
    for (const bool known : {false, true}) {
        const auto stats =
            direct.Render(view, snapshot, pass.gbuffer(), false, known ? &caller : nullptr);
        EXPECT_EQ(stats.draws, 1u);
        expect_restored();
        EXPECT_EQ(
            direct.Render(view, empty, pass.gbuffer(), false, known ? &caller : nullptr).draws, 0u);
        expect_restored();
        EXPECT_THROW(direct.Render(view, snapshot, pass.gbuffer(), true, known ? &caller : nullptr),
                     std::invalid_argument);
        expect_restored();
        // This refusal happens after the GL guard has changed bindings/depth.
        EXPECT_THROW(direct.Render(view, invalid, pass.gbuffer(), false, known ? &caller : nullptr),
                     std::invalid_argument);
        expect_restored();
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(PassContext, SpecularAntialiasingSettingsReachAuthoredRoughness) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    using namespace luminumbra::core;
    namespace SH = Luminumbra::Client::ScenarioHarness;

    // The graphics settings are bounded overrides that reach the G-buffer pass
    // through the pipeline's runtime configuration.
    GraphicsSettings settings;
    ASSERT_TRUE(SelectGraphicsPreset(settings, GraphicsPreset::High));
    ResolvedGraphics resolved;
    std::string error;
    ASSERT_TRUE(ResolveGraphics(settings, {}, resolved, error)) << error;
    EXPECT_EQ(resolved.values.specular_aa_variance, 0.15);
    EXPECT_EQ(resolved.values.specular_aa_threshold, 0.2);
    EXPECT_FALSE(resolved.custom);
    for (const char* key : {"specular_aa_variance", "specular_aa_threshold"})
        for (double invalid : {-0.01, 1.01})
            EXPECT_FALSE(ResolveGraphics(settings, {{key, invalid}}, resolved, error)) << key;
    settings.overrides = {{"specular_aa_variance", 1.0}, {"specular_aa_threshold", 0.0005}};
    ASSERT_TRUE(ResolveGraphics(settings, {}, resolved, error)) << error;
    EXPECT_TRUE(resolved.custom);
    RenderPipeline pipeline;
    ASSERT_TRUE(pipeline.apply_graphics(resolved));
    const auto runtime = pipeline.graphics_runtime_config();
    EXPECT_EQ(runtime, GraphicsRuntimeValues(resolved));
    EXPECT_EQ(runtime.specular_aa_variance, 1.0f);
    EXPECT_EQ(runtime.specular_aa_threshold, 0.0005f);

    constexpr unsigned extent = 64;
    RenderResourceRegistry resources;
    GBufferPass pass;
    struct Cleanup {
        GBufferPass& pass;
        RenderResourceRegistry& resources;
        ~Cleanup() {
            pass.reset_shaders();
            pass.destroy_instanced_static_mesh();
            pass.destroy_gbuffer(resources);
        }
    } cleanup{pass, resources};
    pass.init_geometry_shader(LUMINUMBRA_SOURCE_ROOT);
    pass.init_instanced_static_mesh(LUMINUMBRA_SOURCE_ROOT);
    pass.init_gbuffer(resources, extent, extent);
    ASSERT_NE(RenderProbe::Framebuffer(pass.gbuffer()), 0u);

    Camera camera({0, 0, 0}, {0, 1, 0}, -90, 0);
    RenderViewDescription description;
    description.width = description.height = extent;
    description.revision = 1;
    description.near_plane = camera.GetNearPlane();
    description.far_plane = camera.GetFarPlane();
    const auto view_matrix = camera.GetViewMatrix();
    const auto projection = camera.GetProjectionMatrix(extent, extent);
    std::copy_n(glm::value_ptr(view_matrix), 16, description.view.begin());
    std::copy_n(glm::value_ptr(projection), 16, description.projection.begin());
    const auto view = RenderView::Validate(description);
    glm::vec4 planes[6];
    for (size_t i = 0; i < 6; ++i)
        planes[i] = glm::make_vec4(view.frustum_planes()[i].data());

    // Vertex normals fan out across the quad, so the screen-space kernel sees
    // a curved surface. The unit normal texel adds no Toksvig shortening.
    const float bent = 0.894f, up = 0.447f;
    auto mesh = std::make_shared<StaticMesh>();
    mesh->identity = "specular-aa-quad";
    mesh->vertices = {{{-1, -1, -3}, {-bent, 0, up}, {0, 0}},
                      {{1, -1, -3}, {bent, 0, up}, {1, 0}},
                      {{1, 1, -3}, {bent, 0, up}, {1, 1}},
                      {{-1, 1, -3}, {-bent, 0, up}, {0, 1}}};
    mesh->indices = {0, 1, 2, 0, 2, 3};
    auto normal_map = std::make_shared<StaticTexture>();
    normal_map->identity = "specular-aa-flat-normal";
    normal_map->mips.push_back({1, 1, {128, 128, 255, 255}});
    auto material = std::make_shared<StaticMaterial>();
    material->identity = "specular-aa-material";
    material->metallic = 0;
    material->roughness = 0.2;
    material->textures[static_cast<std::size_t>(StaticTextureRole::Normal)].texture = normal_map;
    auto snapshot = std::make_shared<StaticDrawSnapshot>();
    snapshot->revision = 1;
    StaticDraw draw;
    draw.key = {"placed", "quad", 0};
    draw.mesh = mesh;
    draw.material = material;
    draw.normal = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    snapshot->draws.push_back(std::move(draw));

    entt::registry entities;
    SH::IsolationConfig isolation;
    isolation.layer_mask = SH::IsolationLayer::Terrain;
    RenderContext context;
    context.camera = &camera;
    context.registry = &resources;
    context.screen_width = context.screen_height = extent;
    context.frustum_planes = planes;
    context.isolation = &isolation;
    GBufferPassInput input;
    input.root_path = LUMINUMBRA_SOURCE_ROOT;
    input.authored_view = &view;
    input.authored_draws = snapshot;
    input.submit_terrain_chunks = [](const glm::vec4(&)[6]) {
        return TerrainSubmitStats{};
    };
    glViewport(0, 0, extent, extent);
    glDisable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0, 0, 0, 0);
    // Stored roughness at the centre of the quad for one pair of settings.
    const auto roughness = [&](SpecularAntialiasing aa) {
        pass.set_specular_antialiasing(aa);
        pass.execute(context, entities, input);
        std::array<float, 4> texel{};
        glBindFramebuffer(GL_READ_FRAMEBUFFER, RenderProbe::Framebuffer(pass.gbuffer()));
        glReadBuffer(GL_COLOR_ATTACHMENT2);
        glReadPixels(extent / 2, extent / 2, 1, 1, GL_RGBA, GL_FLOAT, texel.data());
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        return texel[3];
    };
    const float factor = 0.2f, alpha_squared = factor * factor * factor * factor;
    const float defaults = roughness({});
    // A zero variance leaves the authored roughness untouched.
    EXPECT_NEAR(roughness({.variance = 0.0f, .threshold = 0.2f}), factor, 0.004f);
    EXPECT_GT(defaults, factor + 0.02f);
    EXPECT_GT(roughness({.variance = 1.0f, .threshold = 1.0f}), defaults + 0.02f);
    // The configured cap binds: the curvature's variance exceeds it.
    const float capped = roughness(
        {.variance = runtime.specular_aa_variance, .threshold = runtime.specular_aa_threshold});
    EXPECT_NEAR(capped, std::pow(alpha_squared + 0.0005f, 0.25f), 0.004f);
    EXPECT_LT(capped, defaults - 0.01f);
    EXPECT_EQ(roughness({}), defaults);
}

TEST(PassContext, FoliageCappedCompactionAndIndependentRebuildAreByteStable) {
    HiddenGlContext gl;
    if (!gl.ready())
        GTEST_SKIP() << gl.error();
    using Luminumbra::Rendering::FoliagePass;
    const auto ground = +[](void*, float, float) {
        return FoliagePass::SurfaceSample{10, 0, 1, true};
    };
    std::vector<FoliagePass::ChunkScatter> chunks;
    for (int x = -3; x <= 3; ++x)
        for (int z = -3; z <= 3; ++z) {
            FoliagePass::ChunkScatter chunk;
            chunk.chunk_xz = {x, z};
            chunk.origin = {static_cast<float>(x) * 32.0f, 0, static_cast<float>(z) * 32.0f};
            chunk.density = 1;
            chunk.biome_id = 1;
            chunks.push_back(chunk);
        }
    std::vector<FoliagePass::InstanceRecord> reference;
    for (int run = 0; run < 2; ++run) {
        FoliagePass pass;
        pass.init_buffers();
        pass.init_compute(LUMINUMBRA_SOURCE_ROOT);
        ASSERT_TRUE(pass.gpu_scatter_active());
        ASSERT_TRUE(pass.load_scatter_set(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                                          "data/common/foliage/scatter_set.json"));
        pass.set_fade_distances(100, 200);
        pass.set_density_scale(1.6f);
        pass.set_wind({0, 0});
        pass.set_readback_enabled(true);
        pass.set_evidence_enabled(true);
        for (std::uint64_t frame = 1; frame <= 4; ++frame) {
            pass.set_evidence_frame(frame, 1);
            pass.rebuild_instances(chunks, ground, nullptr, {8, 12.4f, 8});
            glFinish(); // Native test only: next loop consumes the actual async result.
        }
        ASSERT_EQ(pass.instances().size(), FoliagePass::kMaxInstances)
            << "must exercise saturation";
        if (run == 0) {
            reference = pass.instances();
        } else {
            ASSERT_EQ(std::memcmp(reference.data(),
                                  pass.instances().data(),
                                  reference.size() * sizeof(reference[0])),
                      0)
                << "fresh output allocation and reversed chunk input order must preserve capped "
                   "bytes";
        }
        ASSERT_TRUE(pass.begin_qualification());
        glFinish();
        pass.set_evidence_frame(5, 1);
        pass.rebuild_instances(chunks, ground, nullptr, {8, 12.4f, 8});
        const auto proof = pass.qualification_evidence().rebuild;
        EXPECT_TRUE(proof.completed);
        EXPECT_TRUE(proof.output_cleared);
        EXPECT_TRUE(proof.byte_equal);
        EXPECT_LT(proof.first_generation, proof.second_generation);
        EXPECT_EQ(proof.first_hash, proof.second_hash);
        pass.destroy_compute();
        pass.destroy_buffers();
        std::reverse(chunks.begin(), chunks.end());
    }
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
}

TEST(PassContext, FoliageGpuCapacityCountsOnlyColumnsInsideTheScatterHorizon) {
    HiddenGlContext gl;
    if (!gl.ready())
        GTEST_SKIP() << gl.error();
    using Luminumbra::Rendering::FoliagePass;
    const auto ground = +[](void* context, float, float) {
        ++*static_cast<std::size_t*>(context);
        return FoliagePass::SurfaceSample{10, 0, 1, true};
    };
    std::vector<FoliagePass::InstanceRecord> reference;
    std::size_t reference_queries = 0;
    // The live initial surface spans 25 x 25 columns. Its outer columns must
    // not force CPU fallback when the unchanged foliage horizon fits the GPU.
    for (const int radius : {6, 12}) {
        std::vector<FoliagePass::ChunkScatter> chunks;
        for (int x = -radius; x <= radius; ++x)
            for (int z = -radius; z <= radius; ++z) {
                FoliagePass::ChunkScatter chunk;
                chunk.chunk_xz = {x, z};
                chunk.origin = {static_cast<float>(x) * 16.0f, 0, static_cast<float>(z) * 16.0f};
                chunk.extent_m = 16;
                chunk.density = 1;
                chunk.biome_id = 1;
                chunks.push_back(chunk);
            }
        if (radius == 12)
            std::reverse(chunks.begin(), chunks.end());
        FoliagePass pass;
        pass.init_buffers();
        pass.init_compute(LUMINUMBRA_SOURCE_ROOT);
        ASSERT_TRUE(pass.gpu_scatter_active());
        ASSERT_TRUE(pass.load_scatter_set(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                                          "data/common/foliage/scatter_set.json"));
        pass.set_fade_distances(48, 92);
        pass.set_density_scale(1.6f);
        pass.set_readback_enabled(true);
        pass.set_evidence_enabled(true);
        pass.set_wind({0, 0});
        std::size_t queries = 0;
        for (std::uint64_t frame = 1; frame <= 4; ++frame) {
            pass.set_evidence_frame(frame, 1);
            pass.rebuild_instances(chunks, ground, &queries, {8, 12.4f, 8});
            glFinish(); // Test only: retain the production nonblocking ring.
        }
        EXPECT_TRUE(pass.instances_from_gpu_readback()) << "surface radius " << radius;
        EXPECT_TRUE(pass.begin_qualification()) << "surface radius " << radius;
        EXPECT_EQ(pass.instances().size(), FoliagePass::kMaxInstances);
        if (radius == 6) {
            reference = pass.instances();
            reference_queries = queries;
        } else {
            EXPECT_EQ(queries, reference_queries) << "out-of-range columns must not sample ground";
            ASSERT_EQ(pass.instances().size(), reference.size());
            EXPECT_EQ(std::memcmp(reference.data(),
                                  pass.instances().data(),
                                  reference.size() * sizeof(reference[0])),
                      0)
                << "outer columns and reversed input order must preserve capped GPU membership";
        }
        pass.destroy_compute();
        pass.destroy_buffers();
    }
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
}

TEST(PassContext, FoliageGpuCapacityKeepsTheExistingUploadedColumnLimit) {
    HiddenGlContext gl;
    if (!gl.ready())
        GTEST_SKIP() << gl.error();
    using Luminumbra::Rendering::FoliagePass;
    const auto ground = +[](void*, float, float) {
        return FoliagePass::SurfaceSample{10, 0, 1, true};
    };
    for (const int live_columns : {512, 513}) {
        std::vector<FoliagePass::ChunkScatter> chunks;
        for (int i = 0; i < live_columns + 600; ++i) {
            FoliagePass::ChunkScatter chunk;
            chunk.chunk_xz = {i % 32, i / 32};
            chunk.origin = {
                static_cast<float>(i % 32) * 16.0f, 0, static_cast<float>(i / 32) * 16.0f};
            chunk.extent_m = 16;
            chunk.density = i < live_columns ? 1.0f : 0.0f;
            chunk.biome_id = 1;
            chunks.push_back(chunk);
        }
        FoliagePass pass;
        pass.init_buffers();
        pass.init_compute(LUMINUMBRA_SOURCE_ROOT);
        ASSERT_TRUE(pass.gpu_scatter_active());
        ASSERT_TRUE(pass.load_scatter_set(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                                          "data/common/foliage/scatter_set.json"));
        // Deliberately enlarge only this synthetic fixture's horizon so every
        // positive-density column reaches admission. Production stays at 92 m.
        pass.set_fade_distances(900, 1000);
        pass.set_density_scale(1.6f);
        pass.set_readback_enabled(true);
        pass.set_evidence_enabled(true);
        pass.set_wind({0, 0});
        for (std::uint64_t frame = 1; frame <= 4; ++frame) {
            pass.set_evidence_frame(frame, 1);
            pass.rebuild_instances(chunks, ground, nullptr, {8, 12.4f, 8});
            glFinish();
        }
        EXPECT_EQ(pass.instances_from_gpu_readback(), live_columns == 512);
        if (live_columns == 512) {
            EXPECT_EQ(pass.qualification_blocker(), nullptr);
            EXPECT_TRUE(pass.begin_qualification());
            EXPECT_EQ(pass.instances().size(), FoliagePass::kMaxInstances);
        } else {
            EXPECT_STREQ(pass.qualification_blocker(), "gpu_path_inactive");
            EXPECT_FALSE(pass.begin_qualification());
            EXPECT_FALSE(pass.instances().empty()) << "over-cap keeps the existing CPU fallback";
        }
        pass.destroy_compute();
        pass.destroy_buffers();
    }
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
}

TEST(PassContext, FoliageActualDrawFeedbackSurvivesReloadAndPreservesFrameIdentity) {
    HiddenGlContext gl;
    if (!gl.ready())
        GTEST_SKIP() << gl.error();
    using namespace Luminumbra::Rendering;
    FoliagePass pass;
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    pass.init_buffers();
    pass.init_compute(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(pass.shader()->IsValid());
    ASSERT_TRUE(pass.shader()->Reload());
    ASSERT_TRUE(pass.gpu_scatter_active());
    ASSERT_TRUE(pass.load_scatter_set(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                                      "data/common/foliage/scatter_set.json"));
    pass.set_fade_distances(48, 92);
    pass.set_density_scale(1.6f);
    pass.set_readback_enabled(true);
    pass.set_evidence_enabled(true);
    Camera camera({8, 12.4f, 8}, {0, 1, 0}, 35, -18);
    camera.Zoom = 60;
    const auto ground = +[](void*, float, float) {
        return FoliagePass::SurfaceSample{10, 0, 1, true};
    };
    std::vector<FoliagePass::ChunkScatter> chunks;
    for (int x = -3; x <= 3; ++x)
        for (int z = -3; z <= 3; ++z) {
            FoliagePass::ChunkScatter chunk;
            chunk.chunk_xz = {x, z};
            chunk.origin = {static_cast<float>(x) * 32.0f, 0, static_cast<float>(z) * 32.0f};
            chunk.density = 1;
            chunk.biome_id = 1;
            chunks.push_back(chunk);
        }
    const auto target = MakeTarget(64, 64);
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    RenderContext ctx;
    Luminumbra::Rendering::RenderResourceRegistry fixture_resources;
    ctx.registry = &fixture_resources;
    ctx.screen_width = ctx.screen_height = 64;
    ctx.fullscreen.scene.target = RenderProbe::Target(ctx, target.fbo);
    ctx.sun.direction = {0, -1, 0};
    ctx.sun.color = {1, 1, 1};
    ctx.sun.intensity = 1;
    ctx.sky_ambient_color = {.2f, .2f, .2f};
    std::uint32_t phase = 1;
    for (std::uint64_t frame = 1; frame <= 100; ++frame) {
        pass.set_evidence_frame(frame, phase);
        pass.set_wind(phase == 1 ? glm::vec2(0) : glm::vec2(6, 0));
        pass.rebuild_instances(chunks, ground, nullptr, camera.Position);
        ctx.time_seconds = static_cast<float>(frame); // Gate pins actual shader time independently.
        const auto drawn = pass.execute(ctx, camera);
        if (pass.vertex_submission_frame(phase) == frame) {
            EXPECT_GE(pass.last_draw_calls(), 2u);
            EXPECT_GT(drawn, 100000u);
            if (phase == 1)
                phase = 2;
        }
        glFlush();
        if (frame == 4) {
            ASSERT_TRUE(pass.begin_qualification());
        }
        if (pass.vertex_evidence_ready())
            break;
    }
    const auto proof = pass.qualification_evidence();
    ASSERT_TRUE(proof.rebuild.byte_equal);
    ASSERT_EQ(proof.vertices[0].vertices.size(), 768u);
    ASSERT_EQ(proof.vertices[1].vertices.size(), 768u);
    ASSERT_EQ(proof.gpu.size(), 64u);
    EXPECT_LT(proof.vertices[0].source_frame, proof.vertices[1].source_frame);
    // Software drivers keep per-frame timers, so every renderer supplies GPU times.
    EXPECT_TRUE(Rhi::Timestamps::supported());
    for (std::size_t i = 0; i < proof.gpu.size(); ++i) {
        EXPECT_GT(proof.gpu[i].milliseconds, 0);
        EXPECT_EQ(proof.gpu[i].query_id, i + 1);
        EXPECT_NE(proof.gpu[i].source_frame, proof.vertices[0].source_frame);
        EXPECT_NE(proof.gpu[i].source_frame, proof.vertices[1].source_frame);
    }
    for (std::size_t blade = 0; blade < 64; ++blade)
        for (std::size_t j = 0; j < 12; ++j) {
            const auto& a = proof.vertices[0].vertices[blade * 12 + j];
            const auto& b = proof.vertices[1].vertices[blade * 12 + j];
            const double displacement =
                glm::distance(glm::dvec3(a[0], a[1], a[2]), glm::dvec3(b[0], b[1], b[2]));
            if (a[3] == 0 || !proof.vertices[0].sways[blade]) {
                EXPECT_LE(displacement, .00001);
            } else {
                EXPECT_GT(displacement, .00001);
                EXPECT_LE(displacement, proof.vertices[0].blade_heights[blade] * .45 + .0001);
            }
        }
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    pass.destroy_compute();
    pass.destroy_buffers();
    pass.reset_shader();
    glDeleteFramebuffers(1, &target.fbo);
    glDeleteTextures(1, &target.tex);
}

TEST(PassContext, SsaoFastFilterPreservesDepthEdgesAndBoxBlur) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    RenderResourceRegistry resources;
    SsaoPass pass;
    pass.init_shaders(LUMINUMBRA_SOURCE_ROOT);
    constexpr int w = 31, h = 17;
    pass.init_ssao(resources, w, h);
    ASSERT_TRUE(pass.ssao().gtaoShader && pass.ssao().upsampleShader && pass.ssao().blurShader);
    GLuint quad = 0, buffer = 0;
    constexpr auto vertices =
        std::to_array<float>({-1, -1, 0, 0, 0, 1, -1, 0, 1, 0, -1, 1, 0, 0, 1, 1, 1, 0, 1, 1});
    glGenVertexArrays(1, &quad);
    glGenBuffers(1, &buffer);
    glBindVertexArray(quad);
    glBindBuffer(GL_ARRAY_BUFFER, buffer);
    glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices.data(), GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), nullptr);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1,
                          2,
                          GL_FLOAT,
                          GL_FALSE,
                          5 * sizeof(float),
                          reinterpret_cast<const void*>(3 * sizeof(float)));
    std::vector<float> positions(w * h * 4), depths(w * h * 4);
    for (std::size_t i = 0; i < w * h; ++i) {
        positions[4 * i] = static_cast<float>(i % w) * .03f;
        positions[4 * i + 1] = static_cast<float>(i / w) * .03f;
        positions[4 * i + 2] = i % w < 15 ? -1.f : -1.4f;
        depths[4 * i] = i % w < 3 ? 0.f : .1f;
    }
    Camera camera;
    RenderContext ctx;
    ctx.registry = &resources;
    ctx.occlusion = pass.ssao().targets;
    ctx.camera = &camera;
    ctx.screen_width = w;
    ctx.screen_height = h;
    ctx.fullscreen.quad = RenderProbe::Quad(ctx, quad);
    ctx.gbuffer_position =
        RenderProbe::Texture(ctx, "gbuffer_position", MakeFloatTexture(w, h, positions));
    ctx.fullscreen.sampled_depth =
        RenderProbe::Texture(ctx, "gbuffer_depth", MakeFloatTexture(w, h, depths));
    ctx.gbuffer_normal =
        RenderProbe::Texture(ctx, "gbuffer_normal", MakeFloatTexture(1, 1, {.5f, .5f, 0, 0}));
    ctx.gbuffer_projection = camera.GetProjectionMatrix(w, h);
    ctx.gbuffer_inverse_projection = glm::inverse(ctx.gbuffer_projection);
    glViewport(0, 0, w, h);
    glDisable(GL_DEPTH_TEST);
    const auto draw = [&]() {
        pass.execute_ssao(ctx);
        pass.execute_blur(ctx);
        std::array<float, w * h> image{};
        glGetTextureImage(RenderProbe::Name(pass.ssao(), pass.ssao().targets.blur),
                          0,
                          GL_RED,
                          GL_FLOAT,
                          static_cast<GLsizei>(sizeof(image)),
                          image.data());
        return image;
    };
    for (bool ladder : {false, true}) {
        ctx.far_world_ladder = ladder;
        for (int q = 0; q <= 3; ++q) {
            ctx.ssao_quality = q;
            const auto fast = draw();
            const auto off = PerfLeverSwitches::Parse("ssao_fast_filter");
            const PerfLeverProbe::Queries ids{};
            PerfLeverProbe switch_off(off, ids, [](std::uint32_t) {});
            EXPECT_EQ(fast, draw()) << q;
            if (q == 3) {
                EXPECT_NE(*std::min_element(fast.begin(), fast.end()),
                          *std::max_element(fast.begin(), fast.end()));
            }
        }
    }
    for (GLuint texture : {RenderProbe::Name(ctx, ctx.gbuffer_position),
                           RenderProbe::Name(ctx, ctx.gbuffer_normal),
                           RenderProbe::Name(ctx, ctx.fullscreen.sampled_depth)})
        glDeleteTextures(1, &texture);
    pass.destroy_ssao(resources);
    glDeleteBuffers(1, &buffer);
    glDeleteVertexArrays(1, &quad);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(PassContext, SsaoReinitializationKeepsExactlyTheOriginalKernelAndNoise) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    RenderResourceRegistry resources;
    SsaoPass pass;
    struct Cleanup {
        SsaoPass& pass;
        RenderResourceRegistry& resources;
        ~Cleanup() {
            pass.destroy_ssao(resources);
        }
    } cleanup{pass, resources};
    pass.init_ssao(resources, 8, 6);
    const auto original = pass.ssao().kernel;
    ASSERT_EQ(original.size(), 64u);
    std::array<float, 16 * 3> original_noise{};
    glBindTexture(GL_TEXTURE_2D, RenderProbe::Name(pass.ssao(), pass.ssao().noise));
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGB, GL_FLOAT, original_noise.data());
    // Both unchanged and changed extents use the same default-seeded stream.
    for (const unsigned width : {8u, 12u, 1u}) {
        pass.destroy_ssao(resources);
        pass.init_ssao(resources, width, 6);
        ASSERT_EQ(pass.ssao().kernel.size(), 64u);
        EXPECT_EQ(pass.ssao().kernel, original);
        std::array<float, 16 * 3> noise{};
        glBindTexture(GL_TEXTURE_2D, RenderProbe::Name(pass.ssao(), pass.ssao().noise));
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGB, GL_FLOAT, noise.data());
        EXPECT_EQ(noise, original_noise);
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

namespace {
std::size_t ReplayTargetBytes(const Luminumbra::Rendering::RenderResourceRegistry& resources) {
    const auto* desc = resources.owned_texture_desc("taau_replay_output");
    return desc ? static_cast<std::size_t>(desc->width) * desc->height * 8u : 0u;
}

void ExpectReplayAllocationFailure(Luminumbra::Rendering::TaauPass& pass,
                                   Luminumbra::Rendering::RenderResourceRegistry& resources) {
    const auto original = pass.history_state();
    struct RejectStorage {
        PFNGLTEXIMAGE2DPROC original = glad_glTexImage2D;
        GLboolean debug = glIsEnabled(GL_DEBUG_OUTPUT);
        RejectStorage() {
            glDisable(GL_DEBUG_OUTPUT);
            glad_glTexImage2D =
                [](GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*) {
                    // A zero level count deterministically refuses storage.
                    glTexStorage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, 1, 1);
                };
        }
        ~RejectStorage() {
            glad_glTexImage2D = original;
            if (debug)
                glEnable(GL_DEBUG_OUTPUT);
        }
    } reject_storage;
    EXPECT_FALSE(pass.prepare_replay(resources));
    EXPECT_FALSE(pass.replay_available());
    EXPECT_FALSE(resources.texture("taau_replay_output"));
    EXPECT_EQ(pass.history_state(), original);
}

bool PrepareReplayPreservingBindings(Luminumbra::Rendering::TaauPass& pass,
                                     Luminumbra::Rendering::RenderResourceRegistry& resources,
                                     GLuint texture,
                                     GLuint buffer) {
    using namespace Luminumbra::Rendering;
    glActiveTexture(GL_TEXTURE4);
    glBindTexture(GL_TEXTURE_2D, texture);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, buffer);
    bool ready = false;
    {
        auto access = Rhi::make_replay_state();
        const ReplayStateGuard guard(*access);
        ready = pass.prepare_replay(resources);
    }
    GLint binding = 0;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &binding);
    EXPECT_EQ(binding, GL_TEXTURE4);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &binding);
    EXPECT_EQ(static_cast<GLuint>(binding), texture);
    glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &binding);
    EXPECT_EQ(static_cast<GLuint>(binding), buffer);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    glActiveTexture(GL_TEXTURE0);
    return ready;
}
} // namespace

TEST(PassContext, TaauReplayTargetBytesReturnToZeroAfterCompletionAndUnwind) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    RenderResourceRegistry resources;
    TaauPass pass;
    struct Cleanup {
        TaauPass& pass;
        RenderResourceRegistry& resources;
        ~Cleanup() {
            pass.destroy(resources);
        }
    } cleanup{pass, resources};
    pass.release_replay(resources);
    EXPECT_EQ(ReplayTargetBytes(resources), 0u);
    // Reinitialize while armed, then rearm against the new output extent.
    for (const unsigned width : {4u, 7u}) {
        pass.destroy(resources);
        pass.init(resources, width, 3);
        EXPECT_EQ(ReplayTargetBytes(resources), 0u);
        ASSERT_TRUE(pass.prepare_replay(resources));
        EXPECT_EQ(ReplayTargetBytes(resources), width * 3u * 8u);
    }
    pass.release_replay(resources);
    EXPECT_EQ(ReplayTargetBytes(resources), 0u);
    const auto history = pass.history_state();
    for (const bool interrupted : {false, true}) {
        GLuint scratch = 0;
        try {
            const ReplayRollback release([&]() noexcept { pass.release_replay(resources); });
            auto access = Rhi::make_replay_state();
            RunFarWorldReplay(
                *access,
                [] {
                    return []() noexcept {
                    };
                },
                [] {},
                [&] {
                    EXPECT_TRUE(pass.prepare_replay(resources));
                    scratch = Rhi::Gl::Resources::texture_name(resources, "taau_replay_output");
                    EXPECT_NE(scratch, 0u);
                    EXPECT_EQ(ReplayTargetBytes(resources), 7u * 3u * 8u);
                    if (interrupted) {
                        throw std::runtime_error("interrupted replay");
                    }
                });
            EXPECT_FALSE(interrupted);
        } catch (const std::runtime_error&) {
            EXPECT_TRUE(interrupted);
        }
        EXPECT_EQ(ReplayTargetBytes(resources), 0u);
        EXPECT_FALSE(pass.replay_available());
        EXPECT_FALSE(glIsTexture(scratch));
        EXPECT_EQ(pass.history_state(), history);
        pass.release_replay(resources);
        EXPECT_EQ(ReplayTargetBytes(resources), 0u);
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(PassContext, TaauReplayStorageIsLazyReusableAndMatchesNormalResolveAfterResize) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    RenderResourceRegistry resources;
    TaauPass pass;
    struct Cleanup {
        TaauPass& pass;
        RenderResourceRegistry& resources;
        GLuint quad = 0, buffer = 0;
        std::array<GLuint, 3> inputs{};
        RenderTarget target;
        ~Cleanup() {
            pass.destroy(resources);
            glDeleteVertexArrays(1, &quad);
            glDeleteBuffers(1, &buffer);
            glDeleteTextures(static_cast<GLsizei>(inputs.size()), inputs.data());
            glDeleteFramebuffers(1, &target.fbo);
            glDeleteTextures(1, &target.tex);
        }
    } cleanup{pass, resources, 0, 0, {}, {}};
    EXPECT_FALSE(pass.prepare_replay(resources));
    pass.init(resources, 0, 6);
    EXPECT_FALSE(pass.prepare_replay(resources));
    EXPECT_FALSE(resources.texture("taau_replay_output"));
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    constexpr std::array<float, 20> vertices{-1, 1, 0, 0, 1, -1, -1, 0, 0, 0,
                                             1,  1, 0, 1, 1, 1,  -1, 0, 1, 0};
    glGenVertexArrays(1, &cleanup.quad);
    glGenBuffers(1, &cleanup.buffer);
    glBindVertexArray(cleanup.quad);
    glBindBuffer(GL_ARRAY_BUFFER, cleanup.buffer);
    glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices.data(), GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), nullptr);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(
        1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float), reinterpret_cast<void*>(3 * sizeof(float)));
    // Two resize cycles cover full-size and scaled lighting inputs. Each cycle
    // checks both invalid first-frame history and accumulated valid history.
    for (const unsigned output_width : {8u, 12u}) {
        SCOPED_TRACE(output_width);
        pass.init(resources, output_width, 8);
        ASSERT_FALSE(pass.replay_available());
        ASSERT_FALSE(resources.texture("taau_replay_output"));
        EXPECT_EQ(ReplayTargetBytes(resources), 0u);
        const unsigned input_width = output_width == 8 ? output_width : output_width / 2;
        const unsigned input_height = output_width == 8 ? 8u : 4u;
        std::vector<float> pixels(input_width * input_height * 4);
        for (std::size_t i = 0; i < pixels.size(); ++i) {
            pixels[i] = static_cast<float>((i * 7) % 16) / 16.0f;
        }
        cleanup.inputs[0] =
            MakeFloatTexture(static_cast<int>(input_width), static_cast<int>(input_height), pixels);
        cleanup.inputs[1] = MakeFloatTexture(1, 1, {0, 0, 0, 0});
        cleanup.inputs[2] = MakeFloatTexture(1, 1, {1, 1, 1, 1});
        cleanup.target = MakeTarget(static_cast<int>(input_width), static_cast<int>(input_height));
        RenderContext ctx;
        ctx.registry = &resources;
        ctx.screen_width = output_width;
        ctx.screen_height = 8;
        ctx.internal_width = input_width;
        ctx.internal_height = input_height;
        ctx.fullscreen.quad = RenderProbe::Quad(ctx, cleanup.quad);
        ctx.fullscreen.scene.color =
            RenderProbe::Texture(ctx, "lit_scene_color", cleanup.inputs[0]);
        ctx.motion_vectors = RenderProbe::Texture(ctx, "motion_vectors", cleanup.inputs[1]);
        ctx.fullscreen.sampled_depth =
            RenderProbe::Texture(ctx, "gbuffer_depth", cleanup.inputs[2]);
        ctx.fullscreen.scene.target = RenderProbe::Target(ctx, cleanup.target.fbo);
        const auto history = pass.history_state();
        const std::array<float, 4> seed{.25f, .5f, .75f, 1};
        const std::array names{Rhi::Gl::Resources::texture_name(resources, "taau_history_0"),
                               Rhi::Gl::Resources::texture_name(resources, "taau_history_1")};
        EXPECT_NE(history.textures[0], history.textures[1]);
        for (const GLuint texture : names) {
            glClearTexImage(texture, 0, GL_RGBA, GL_FLOAT, seed.data());
        }
        for (bool valid : {false, true}) {
            const auto frozen = pass.history_state();
            ASSERT_EQ(frozen.valid(), valid);
            pass.execute(ctx);
            const auto after_normal = pass.history_state();
            const auto expected_lighting = ReadTarget(cleanup.target);
            std::vector<std::uint16_t> expected(output_width * 8 * 4);
            const auto write_index = static_cast<std::size_t>(frozen.write_index);
            glBindTexture(GL_TEXTURE_2D, names[write_index]);
            glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_HALF_FLOAT, expected.data());
            if (!valid) {
                ASSERT_FALSE(resources.texture("taau_replay_output"));
                ExpectReplayAllocationFailure(pass, resources);
            }
            ASSERT_TRUE(PrepareReplayPreservingBindings(
                pass, resources, cleanup.inputs[2], cleanup.buffer));
            const auto scratch = Rhi::Gl::Resources::texture_name(resources, "taau_replay_output");
            ASSERT_NE(scratch, 0u);
            EXPECT_NE(scratch, names[0]);
            EXPECT_NE(scratch, names[1]);
            ASSERT_TRUE(pass.prepare_replay(resources));
            EXPECT_EQ(Rhi::Gl::Resources::texture_name(resources, "taau_replay_output"), scratch);
            const auto* desc = resources.owned_texture_desc("taau_replay_output");
            ASSERT_NE(desc, nullptr);
            EXPECT_EQ(desc->width, output_width);
            EXPECT_EQ(desc->height, 8u);
            EXPECT_EQ(desc->format, Rhi::StorageFormat::RGBA16F);
            EXPECT_EQ(ReplayTargetBytes(resources), output_width * 8u * 8u);
            pass.execute(ctx, &frozen);
            EXPECT_EQ(pass.history_state(), after_normal);
            EXPECT_EQ(ReadTarget(cleanup.target), expected_lighting);
            std::vector<std::uint16_t> actual(expected.size());
            glBindTexture(GL_TEXTURE_2D, scratch);
            glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_HALF_FLOAT, actual.data());
            EXPECT_EQ(actual, expected);
            EXPECT_TRUE(std::any_of(actual.begin(), actual.end(), [](auto v) { return v != 0; }));
            glBindTexture(GL_TEXTURE_2D, names[write_index]);
            glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_HALF_FLOAT, actual.data());
            EXPECT_EQ(actual, expected);
            glBindTexture(GL_TEXTURE_2D, 0);
            pass.release_replay(resources);
            EXPECT_EQ(ReplayTargetBytes(resources), 0u);
            EXPECT_FALSE(glIsTexture(scratch));
            EXPECT_EQ(pass.history_state(), after_normal);
        }
        pass.destroy(resources);
        EXPECT_FALSE(pass.prepare_replay(resources));
        EXPECT_FALSE(resources.texture("taau_replay_output"));
        glDeleteTextures(static_cast<GLsizei>(cleanup.inputs.size()), cleanup.inputs.data());
        cleanup.inputs.fill(0);
        glDeleteFramebuffers(1, &cleanup.target.fbo);
        glDeleteTextures(1, &cleanup.target.tex);
        cleanup.target = {};
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(PassContext, GpuTimerPollHalvesAvailabilityCallsWithoutReadingPendingQueries) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra;
    using namespace Luminumbra::Rendering;
    RenderPipeline pipeline;
    ASSERT_TRUE(pipeline.startup(64, 48, LUMINUMBRA_SOURCE_ROOT));
    pipeline.set_far_lod_enabled(false);
    Systems::TerrainGenParams params;
    params.biomes_enabled = params.structures_enabled = params.hydro_enabled = false;
    Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 1337);
    entt::registry registry;
    Camera camera({8, 80, 8}, {0, 1, 0}, -90, 0);
    const auto render = [&] {
        pipeline.render_frame(registry, world, camera, 0.f);
    };
    // Prime the same set of passes on two consecutive slots.
    render();
    render();
    static unsigned polls;
    static bool resolved;
    struct Stub {
        PFNGLGETQUERYOBJECTIVPROC get = glGetQueryObjectiv;
        PFNGLGETQUERYOBJECTUI64VPROC result = glGetQueryObjectui64v;
        static void GLAPIENTRY Poll(GLuint, GLenum mode, GLint* value) {
            EXPECT_EQ(mode, GLenum{GL_QUERY_RESULT_AVAILABLE});
            *value = resolved ? GL_TRUE : GL_FALSE;
            ++polls;
        }
        static void GLAPIENTRY Read(GLuint, GLenum, GLuint64* value) {
            if (!resolved)
                ADD_FAILURE() << "read pending GPU query";
            *value = 0;
        }
        Stub() {
            glGetQueryObjectiv = Poll;
            glGetQueryObjectui64v = Read;
        }
        ~Stub() {
            glGetQueryObjectiv = get;
            glGetQueryObjectui64v = result;
        }
    } stub;
    // Pending pairs are polled but never read.
    resolved = false;
    polls = 0;
    render();
    ASSERT_GT(polls, 0u);
    const auto pending_polls = polls;
    luminumbra::core::InspectorRegistry inspections;
    const Client::Debug::GpuInspector inspector(inspections);
    const auto& timing = pipeline.get_last_render_pass_stats().gpu_timing;
    const auto pending = inspector.Observe(timing, timing.observed);
    EXPECT_EQ(polls, pending_polls);
    EXPECT_FALSE(pending.total_ms);
    std::size_t pending_count = 0;
    for (const auto& panel : pending.panels) {
        if (!panel) {
            FAIL() << "panel is missing";
        }
        for (std::size_t i = 0; i < panel->metric_count; ++i) {
            const auto& metric = panel->metrics[i];
            EXPECT_FALSE(metric.value);
            if (metric.availability == luminumbra::core::MetricAvailability::Pending) {
                ++pending_count;
                EXPECT_EQ(metric.age_frames, 2u);
            }
        }
    }
    EXPECT_GT(pending_count, 0u);
    // Resolved pairs: the lever polls only the end stamp; the fallback polls both.
    resolved = true;
    polls = 0;
    render();
    const unsigned single = polls;
    ASSERT_GT(single, 0u);
    // The stub returned equal timestamps. They cannot be a passing zero-duration sample.
    const auto invalid = inspector.Observe(timing, timing.observed);
    EXPECT_EQ(polls, single);
    EXPECT_FALSE(invalid.total_ms);
    for (const auto& panel : invalid.panels) {
        if (!panel) {
            FAIL() << "panel is missing";
        }
        for (std::size_t i = 0; i < panel->metric_count; ++i) {
            EXPECT_EQ(panel->metrics[i].availability,
                      luminumbra::core::MetricAvailability::Unavailable);
            EXPECT_FALSE(panel->metrics[i].value);
        }
    }
    const auto off = PerfLeverSwitches::Parse("gpu_timer_poll");
    const PerfLeverProbe::Queries ids{};
    PerfLeverProbe switch_off(off, ids, [](std::uint32_t) {});
    polls = 0;
    render();
    EXPECT_EQ(polls, 2 * single);
}

TEST(PassContext, CloudScrollIsDownwindAndContinuousAcrossWindChanges) {
    HiddenGlContext gl;
    if (!gl.ready()) {
        GTEST_SKIP() << gl.error();
    }
    using namespace Luminumbra;
    using namespace Luminumbra::Rendering;
    PresentationClockGuard clock_guard;
    Client::presentation_clock().use_wall_clock();
    ScopedEnv pinned_scale("LUMIN_RENDER_SCALE", "1.0");
    RenderPipeline pipeline;
    ASSERT_TRUE(pipeline.startup(64, 48, LUMINUMBRA_SOURCE_ROOT));
    pipeline.set_far_lod_enabled(false);
    Systems::TerrainGenParams params;
    params.biomes_enabled = params.structures_enabled = params.hydro_enabled = false;
    Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 1337);
    entt::registry registry;
    Camera camera({8, 80, 8}, {0, 1, 0}, -90, 0);
    CloudRenderState clouds;
    clouds.enabled = true;
    clouds.scroll_offset = {12345.0f, -54321.0f}; // Incoming offsets are ignored.
    WeatherRenderState weather;
    weather.wind_direction = {1.0f, 0.0f, 0.0f};
    weather.wind_strength = 0.5f;
    constexpr float dt = 1.0f / 30.0f;
    const auto render = [&](float frame_dt) {
        pipeline.set_weather_state(weather);
        pipeline.set_cloud_state(clouds);
        pipeline.render_frame(registry, world, camera, frame_dt);
        return pipeline.get_cloud_state().scroll_offset;
    };
    const auto initial = pipeline.get_cloud_state().scroll_offset;
    for (int frame = 0; frame < 8; ++frame) {
        render(dt);
    }
    const auto before_turn = pipeline.get_cloud_state().scroll_offset;
    EXPECT_LT(before_turn.x, initial.x);
    EXPECT_NEAR(before_turn.y, initial.y, 1e-5f);
    weather.wind_direction = {0.0f, 0.0f, 1.0f};
    const auto after_turn = render(dt);
    constexpr float max_step = 60.0f * 1.0f * dt * 1.01f;
    EXPECT_LE(std::abs(after_turn.x - before_turn.x), max_step);
    EXPECT_LE(std::abs(after_turn.y - before_turn.y), max_step);
    EXPECT_NEAR(after_turn.x, before_turn.x, 1e-5f);
    EXPECT_LT(after_turn.y, before_turn.y);
    weather.wind_strength = 1.0f;
    const auto after_speed_change = render(dt);
    EXPECT_NEAR(after_speed_change.y - after_turn.y, -60.0f * dt, 1e-5f);
    EXPECT_EQ(render(0.0f), after_speed_change);
    weather.wind_direction = glm::vec3(0.0f);
    weather.wind_strength = 0.0f;
    const auto fallback = render(dt);
    EXPECT_NEAR(fallback.x - after_speed_change.x, -60.0f * 0.12f * dt, 1e-5f);
    EXPECT_FLOAT_EQ(fallback.y, after_speed_change.y);
    clouds.enabled = false;
    EXPECT_EQ(render(dt), fallback);
    clouds.enabled = true;
    weather.wind_direction = {0.0f, 0.0f, 4.0f};
    weather.wind_strength = 0.5f;
    Client::presentation_clock().set_capture_tick(18000, 30);
    const auto captured = render(dt);
    EXPECT_FLOAT_EQ(captured.x, 0.0f);
    EXPECT_FLOAT_EQ(captured.y, -18000.0f);
    EXPECT_EQ(render(dt), captured) << "repeated capture time ignores render history";
    Client::presentation_clock().set_capture_tick(9000, 30);
    EXPECT_FLOAT_EQ(render(0.0f).y, -9000.0f) << "capture time may move backwards";
    EXPECT_EQ(pipeline.get_cloud_state().sun_travel_dir, pipeline.sun_direction());
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

void AdoptTerrainUploads(Luminumbra::Systems::SHIELD_WorldSystem& world, int chunks) {
    using namespace Luminumbra;
    for (int x = 0; x < chunks; ++x) {
        auto chunk = std::make_shared<Chunk>(IVec3{x, 0, 0});
        chunk->mesh_vertices = {
            {{0, 0, 0}, {0, 1, 0}, 1}, {{0, 0, 1}, {0, 1, 0}, 1}, {{1, 0, 0}, {0, 1, 0}, 1}};
        chunk->mesh_indices = {0, 1, 2};
        chunk->mesh_version.store(1);
        chunk->set_state(ChunkState::Ready);
        ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
    }
}

TEST(PassContext, FarWorkerWaitCoalescesUntilTargetFinishesOrRefuses) {
    using namespace Luminumbra::Rendering;
    using Phase = FarWorldSessionController::Phase;
    FarStreamWait wait;
    for (const auto terminal : {Phase::Complete, Phase::Refused}) {
        EXPECT_FALSE(wait.Take(Phase::Waiting, true, true));
        EXPECT_FALSE(wait.Take(Phase::Waiting, true, true));
        EXPECT_FALSE(wait.Take(Phase::Waiting, false, true));
        EXPECT_TRUE(wait.Take(terminal, false, true));
        EXPECT_FALSE(wait.Take(terminal, false, true));
    }
    EXPECT_TRUE(wait.Take(Phase::Waiting, true, false));
    for (const auto phase : {Phase::Idle, Phase::Source, Phase::Planning, Phase::Admission})
        EXPECT_TRUE(wait.Take(phase, true, true));
}

void CheckFarSessionEntry(bool benchmark, bool post_warmup_reload = false) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra;
    using namespace Luminumbra::Rendering;
    using Producer = World::FarWorldAuthorityProducer;
    TestSupport::ScopedTempFile saved("far_warmup_", "");
    ASSERT_TRUE(Persistence::WorldSaveService{}.save_world(WorldStreamingState{}, saved.Path()));
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.base_amplitude = 0;
    params.height_offset = 8;
    JobSystem jobs;
    jobs.startup(1);
    Systems::WaterSystem water(nullptr, nullptr);
    struct Host {
        std::shared_ptr<Systems::SHIELD_WorldSystem> world;
        std::filesystem::path root;
        int pumps = 0;
    } host{std::make_shared<Systems::SHIELD_WorldSystem>(&jobs, &water, params, 1337),
           saved.Path()};
    bool warmup = benchmark && !post_warmup_reload;
    RenderPipeline pipeline;
    ASSERT_TRUE(pipeline.startup(64, 48, LUMINUMBRA_SOURCE_ROOT));
    pipeline.set_far_lod_enabled(!benchmark);
    pipeline.set_far_world_mode(FarWorldMode::Ladder);
    pipeline.enable_far_world_session(
        jobs,
        {.context = &host,
         .ready = [](void*, const Systems::SHIELD_WorldSystem&) { return true; },
         .attach =
             [](void* context,
                const World::FarWorldAuthorityConfig& config,
                std::string& error,
                std::shared_ptr<Producer>& producer,
                std::shared_ptr<const Systems::SHIELD_WorldSystem>& world) {
                 const auto& source = *static_cast<Host*>(context);
                 world = source.world;
                 producer = std::allocate_shared<Producer>(
                     World::FarVolumePoolAllocator<Producer>(config.source.memory), config.source);
                 return producer->admit_saved_source(source.root, config.capture.read, error);
             },
         .prepare =
             [](void* context, bool&) {
                 ++static_cast<Host*>(context)->pumps;
                 return true;
             },
         .fence = [](void*, bool) {},
         .benchmark_warmup = [&] { return warmup; },
         .defer_loading_warmup = post_warmup_reload});
    entt::registry registry;
    Camera camera({8, 80, 8}, {0, 1, 0}, -90, 0);
    pipeline.render_frame(registry, *host.world, camera, 0, false, UploadPresentation::Loading);
    ASSERT_TRUE(pipeline.far_ladder_binding_report().attached)
        << pipeline.far_ladder_binding_report().error;
    if (!benchmark) {
        // The spawn camera is already final. Pump once per loading frame and
        // never publish a Legacy frame while the first capture is pending.
        EXPECT_EQ(host.pumps, 1);
        EXPECT_FALSE(pipeline.far_world_diagnostic().captured);
        pipeline.render_frame(registry, *host.world, camera, 0, false, UploadPresentation::Loading);
        EXPECT_EQ(host.pumps, 2);
        EXPECT_FALSE(pipeline.far_world_diagnostic().captured);
        return;
    }
    // Benchmarks defer capture until the measured pose is selected, including
    // post-warmup reloads where benchmark_warmup() already returns false.
    EXPECT_EQ(host.pumps, 0);
    EXPECT_TRUE(pipeline.far_world_diagnostic().captured);
    EXPECT_EQ(pipeline.far_world_diagnostic().frame, pipeline.far_world_render_frame());
    EXPECT_FALSE(pipeline.far_world_diagnostic().refresh_work);
    if (post_warmup_reload) {
        pipeline.render_frame(registry, *host.world, camera, 0, false, UploadPresentation::Loading);
        EXPECT_EQ(host.pumps, 0);
        EXPECT_TRUE(pipeline.far_world_diagnostic().captured);
        EXPECT_EQ(pipeline.far_world_diagnostic().frame, pipeline.far_world_render_frame());
        return;
    }

    // The count ceiling guarantees a backlog even on the first measured frame.
    ASSERT_NO_FATAL_FAILURE(AdoptTerrainUploads(*host.world, 3 * kTerrainUploadLimits.count + 1));
    for (int attempt = 0; attempt < 2; ++attempt) {
        pipeline.render_frame(registry, *host.world, camera, 0, false, UploadPresentation::Settled);
        ASSERT_FALSE(pipeline.render_uploads_settled());
        EXPECT_EQ(host.pumps, 1);
        const auto& stats = pipeline.get_last_render_pass_stats();
        EXPECT_GE(stats.cpu_far_session_ms, stats.cpu_far_wait_ms + stats.cpu_far_pump_ms);
        if (attempt) {
            EXPECT_EQ(stats.cpu_far_wait_ms, 0);
            EXPECT_EQ(stats.cpu_far_pump_ms, 0);
        }
    }
    // A real tick-keyed mesh batch remains outstanding until publication,
    // regardless of worker speed. Moving the camera queues a successor while
    // this frame only samples the already accepted source.
    const Vec3 anchor(8.0f);
    ASSERT_TRUE(host.world->PrepareTerrainVoxelEdit(anchor, 1.0f));
    host.world->begin_tick(0);
    host.world->update(registry, anchor, nullptr, false);
    ASSERT_GT(host.world->get_streaming_telemetry_stats().meshing_batches, 0u);
    camera.Position.x += 512.0f;
    warmup = false;
    pipeline.render_frame(registry, *host.world, camera, 1.0f / 30.0f);
    EXPECT_FALSE(pipeline.render_uploads_settled());
    EXPECT_EQ(host.pumps, 2);
    EXPECT_EQ(pipeline.get_last_render_pass_stats().cpu_far_wait_ms, 0.0);
    const auto& diagnostic = pipeline.far_world_diagnostic();
    const auto* refresh_work = diagnostic.refresh_work ? &*diagnostic.refresh_work : nullptr;
    ASSERT_NE(refresh_work, nullptr);
    EXPECT_TRUE(diagnostic.source_failure.ok());
    // The held frame captured the source. Only the measured slice may sample it.
    EXPECT_GT(refresh_work->capture_work, 0u);
    EXPECT_LE(refresh_work->capture_work, FarWorldSessionLimits(nullptr).operations_per_pump);
}

TEST(PassContext, LoadingPumpsLadderBeforeFirstWorldFrame) {
    CheckFarSessionEntry(false);
}

TEST(PassContext, HeldWarmupFramePumpsFarSessionOnlyOnce) {
    CheckFarSessionEntry(true);
}

TEST(PassContext, PostWarmupBenchmarkReloadSkipsLoadingLadderPumpAndDraws) {
    CheckFarSessionEntry(/*benchmark=*/true, /*post_warmup_reload=*/true);
}

TEST(PassContext, QualificationUploadsDrainBeforeDispatchAndTemporalHistory) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra;
    using namespace Luminumbra::Rendering;
    ScopedEnv pinned_scale("LUMIN_RENDER_SCALE", "1.0");
    RenderPipeline pipeline;
    ASSERT_TRUE(pipeline.startup(64, 48, LUMINUMBRA_SOURCE_ROOT));
    pipeline.set_far_lod_enabled(false);
    pipeline.set_taau_enabled(true);
    Systems::TerrainGenParams params;
    params.biomes_enabled = params.structures_enabled = params.hydro_enabled = false;
    Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 1337);
    entt::registry registry;
    Camera camera({8, 80, 8}, {0, 1, 0}, -90, 0);
    CloudRenderState clouds;
    clouds.enabled = true;
    pipeline.set_cloud_state(clouds);
    pipeline.set_time_of_day(0.37f);
    pipeline.render_frame(registry, world, camera, 1.0f / 30.0f);
    const float time_of_day = pipeline.get_time_of_day();
    const auto sun_direction = pipeline.sun_direction();
    const auto cloud_offset = pipeline.get_cloud_state().scroll_offset;
    pipeline.set_taau_enabled(false);
    pipeline.set_taau_enabled(true);
    // Nine tiny public streaming adoptees exceed the eight-attempt ceiling,
    // independent of machine speed. No generation, workers or physics are needed.
    constexpr int chunks = 9;
    ASSERT_NO_FATAL_FAILURE(AdoptTerrainUploads(world, chunks));
    pipeline.render_frame(registry, world, camera, 0.0f, false, UploadPresentation::Settled);
    ASSERT_FALSE(pipeline.render_uploads_settled());
    EXPECT_TRUE(pipeline.frame_stage_trace().empty());
    EXPECT_FALSE(pipeline.taau_history_valid());
    EXPECT_EQ(pipeline.get_time_of_day(), time_of_day);
    EXPECT_EQ(pipeline.sun_direction(), sun_direction);
    EXPECT_EQ(pipeline.get_cloud_state().scroll_offset, cloud_offset);
    // The progress floor guarantees completion within one pass per chunk.
    for (int frame = 1; frame < chunks && !pipeline.render_uploads_settled(); ++frame) {
        pipeline.render_frame(registry, world, camera, 0.0f, false, UploadPresentation::Settled);
        EXPECT_EQ(pipeline.get_time_of_day(), time_of_day);
        EXPECT_EQ(pipeline.sun_direction(), sun_direction);
        EXPECT_EQ(pipeline.get_cloud_state().scroll_offset, cloud_offset);
        if (!pipeline.render_uploads_settled()) {
            EXPECT_TRUE(pipeline.frame_stage_trace().empty());
            EXPECT_FALSE(pipeline.taau_history_valid());
        }
    }
    ASSERT_TRUE(pipeline.render_uploads_settled());
    EXPECT_FALSE(pipeline.frame_stage_trace().empty());
    EXPECT_TRUE(pipeline.taau_history_valid());
    // A normal measured/interactive frame still dispatches with pending work.
    for (auto* chunk : world.get_renderable_chunks())
        chunk->mesh_version.store(2);
    pipeline.render_frame(registry, world, camera, 1.0f / 30.0f);
    EXPECT_GT(pipeline.get_time_of_day(), time_of_day);
    EXPECT_NE(pipeline.sun_direction(), sun_direction);
    EXPECT_NE(pipeline.get_cloud_state().scroll_offset, cloud_offset);
    EXPECT_FALSE(pipeline.render_uploads_settled());
    EXPECT_FALSE(pipeline.frame_stage_trace().empty());
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

namespace {
void CheckExposurePreserved(Luminumbra::Rendering::RenderPipeline& pipeline, const auto& change) {
    using Luminumbra::Rendering::HistoryResource;
    ASSERT_TRUE(pipeline.auto_exposure_metered());
    const auto before = pipeline.history_state(HistoryResource::Exposure);
    ASSERT_TRUE(before.key.has_value());
    change();
    EXPECT_TRUE(pipeline.auto_exposure_metered());
    const auto after = pipeline.history_state(HistoryResource::Exposure);
    EXPECT_EQ(after.key, before.key);
    EXPECT_EQ(after.last_reset, before.last_reset);
}

void CheckGraphicsHistoryResets(Luminumbra::Rendering::RenderPipeline& pipeline,
                                entt::registry& registry,
                                Luminumbra::Systems::SHIELD_WorldSystem& world,
                                Luminumbra::Rendering::Camera& camera) {
    // Settings transactions invalidate history even when render scale is unchanged.
    // Exercise every non-scale graphics control through the public renderer API.
    using namespace luminumbra::core;
    for (const GraphicsOverrides& overrides :
         {GraphicsOverrides{{"grass_density", 0.8}},
          GraphicsOverrides{{"grass_fade_start_m", 32.0}},
          GraphicsOverrides{{"grass_fade_end_m", 64.0}},
          GraphicsOverrides{{"far_terrain_radius_m", 1500.0}},
          GraphicsOverrides{{"shadow_resolution", 1024.0}},
          GraphicsOverrides{{"volumetric_quality", 0.0}},
          GraphicsOverrides{{"grass_enabled", false}},
          GraphicsOverrides{{"ui_blur", std::string("off")}}}) {
        GraphicsSettings settings;
        settings.overrides = overrides;
        ResolvedGraphics resolved;
        std::string error;
        ASSERT_TRUE(ResolveGraphics(settings, {}, resolved, error)) << error;
        ASSERT_TRUE(pipeline.apply_graphics(resolved));
        EXPECT_FALSE(pipeline.taau_history_valid());
        pipeline.render_frame(registry, world, camera, 1.0f / 30.0f);
        EXPECT_TRUE(pipeline.taau_history_valid());
        ASSERT_TRUE(pipeline.apply_graphics(resolved));
        EXPECT_TRUE(pipeline.taau_history_valid()); // Unchanged application preserves history.
    }
}
} // namespace

TEST(PassContext, ShippingTemporalResolveBuildsHistoryJittersAndResets) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra;
    using namespace Luminumbra::Rendering;
    ScopedEnv pinned_scale("LUMIN_RENDER_SCALE", "1.0");
    RenderPipeline pipeline;
    ASSERT_TRUE(pipeline.startup(64, 48, LUMINUMBRA_SOURCE_ROOT));
    pipeline.set_far_lod_enabled(false);
    pipeline.set_auto_exposure_metered(true);
    EXPECT_TRUE(pipeline.taau_enabled());
    EXPECT_EQ(pipeline.volumetric_quality(), 1);
    EXPECT_FALSE(pipeline.taau_history_valid());
    Systems::TerrainGenParams params;
    params.biomes_enabled = params.structures_enabled = params.hydro_enabled = false;
    Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 1337);
    entt::registry registry;
    Camera camera({8, 80, 8}, {0, 1, 0}, -90, 0);
    pipeline.render_frame(registry, world, camera, 1.0f / 30.0f);
    EXPECT_TRUE(pipeline.taau_history_valid());
    const auto first_jitter = pipeline.taau_jitter_ndc();
    EXPECT_NE(first_jitter, glm::vec2(0.0f));
    for (int replay = 0; replay < 2; ++replay) {
        ASSERT_TRUE(pipeline.render_far_world_off_pair(camera));
        EXPECT_TRUE(pipeline.taau_history_valid());
        EXPECT_EQ(pipeline.taau_jitter_ndc(), first_jitter);
    }
    pipeline.render_frame(registry, world, camera, 1.0f / 30.0f);
    EXPECT_NE(pipeline.taau_jitter_ndc(), first_jitter);
    pipeline.restart_taau();
    EXPECT_FALSE(pipeline.taau_history_valid());
    glFinish(); // The next frame consumes the completed luminance readback.
    pipeline.render_frame(registry, world, camera, 1.0f / 30.0f);
    EXPECT_TRUE(pipeline.taau_history_valid());
    EXPECT_EQ(pipeline.taau_jitter_ndc(), first_jitter);
    ASSERT_NO_FATAL_FAILURE(CheckExposurePreserved(pipeline, [&] { pipeline.on_resize(80, 64); }));
    EXPECT_EQ(pipeline.history_state(HistoryResource::Depth).last_reset, HistoryReset::Resize);
    EXPECT_FALSE(pipeline.taau_history_valid());
    EXPECT_FALSE(pipeline.render_far_world_off_pair(camera));
    pipeline.render_frame(registry, world, camera, 1.0f / 30.0f);
    EXPECT_TRUE(pipeline.taau_history_valid());
    EXPECT_TRUE(pipeline.render_far_world_off_pair(camera));
    pipeline.set_taau_enabled(false);
    EXPECT_FALSE(pipeline.taau_history_valid());
    EXPECT_EQ(pipeline.taau_jitter_ndc(), glm::vec2(0.0f));
    pipeline.render_frame(registry, world, camera, 1.0f / 30.0f);
    EXPECT_FALSE(pipeline.taau_history_valid());
    pipeline.set_taau_enabled(true);
    pipeline.render_frame(registry, world, camera, 1.0f / 30.0f);
    EXPECT_TRUE(pipeline.taau_history_valid());
    EXPECT_NE(pipeline.taau_jitter_ndc(), glm::vec2(0.0f));
    ASSERT_NO_FATAL_FAILURE(CheckGraphicsHistoryResets(pipeline, registry, world, camera));
    ASSERT_NO_FATAL_FAILURE(
        CheckExposurePreserved(pipeline, [&] { pipeline.on_window_mode_change(); }));
    EXPECT_FALSE(pipeline.taau_history_valid());
    EXPECT_FALSE(pipeline.history_state(HistoryResource::Motion).key);
    for (auto resource : {HistoryResource::Ao, HistoryResource::Volumetrics}) {
        EXPECT_FALSE(pipeline.history_state(resource).key);
        EXPECT_EQ(pipeline.history_state(resource).last_reset, HistoryReset::WindowModeChange);
    }
    EXPECT_EQ(pipeline.history_state(HistoryResource::Color).last_reset,
              HistoryReset::WindowModeChange);
    pipeline.render_frame(registry, world, camera, 1.0f / 30.0f);
    camera.Position.x += 32.0f;
    pipeline.render_frame(registry, world, camera, 1.0f / 30.0f);
    EXPECT_EQ(pipeline.history_state(HistoryResource::Depth).last_reset, HistoryReset::Teleport);
    EXPECT_FALSE(pipeline.history_state(HistoryResource::Exposure).key);
    EXPECT_EQ(pipeline.history_state(HistoryResource::Exposure).last_reset, HistoryReset::Teleport);
    glFinish(); // Make a readback slot available for the new view.
    camera.Front = -camera.Front;
    pipeline.render_frame(registry, world, camera, 1.0f / 30.0f);
    EXPECT_EQ(pipeline.history_state(HistoryResource::Color).last_reset, HistoryReset::CameraCut);
    EXPECT_FALSE(pipeline.history_state(HistoryResource::Exposure).key);
    EXPECT_EQ(pipeline.history_state(HistoryResource::Exposure).last_reset,
              HistoryReset::CameraCut);
    glFinish();
    pipeline.render_frame(registry, world, camera, 1.0f / 30.0f);
    ASSERT_NO_FATAL_FAILURE(
        CheckExposurePreserved(pipeline, [&] { pipeline.set_render_scale(0.5f); }));
    EXPECT_EQ(pipeline.history_state(HistoryResource::Depth).last_reset,
              HistoryReset::RenderScaleChange);
    pipeline.prepare_world_swap();
    EXPECT_EQ(pipeline.history_state(HistoryResource::Depth).last_reset, HistoryReset::WorldSwap);
    EXPECT_FALSE(pipeline.history_state(HistoryResource::Exposure).key);
    EXPECT_EQ(pipeline.history_state(HistoryResource::Exposure).last_reset,
              HistoryReset::WorldSwap);
    EXPECT_FALSE(pipeline.taau_history_valid());
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(PassContext, DeferredOnlyDiagnosticPolicyOmitsUnsupportedDrawsForOneAdmittedFrame) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra;
    using namespace Luminumbra::Rendering;
    using Policy = RenderPipeline::DiagnosticCapturePolicy;
    ScopedEnv pinned_scale("LUMIN_RENDER_SCALE", "1.0");
    RenderPipeline pipeline;
    pipeline.enable_static_model_content(false);
    ASSERT_TRUE(pipeline.startup(64, 48, LUMINUMBRA_SOURCE_ROOT));
    pipeline.set_far_world_mode(FarWorldMode::Legacy);
    pipeline.set_far_lod_enabled(false);
    pipeline.set_taau_enabled(false);
    pipeline.set_capture_diagnostics({.enabled = true, .probe = std::nullopt});
    Systems::TerrainGenParams params;
    params.biomes_enabled = params.structures_enabled = params.hydro_enabled = false;
    Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 1337);
    entt::registry registry;
    Camera camera({0, 0, 2}, {0, 1, 0}, -90, 0);
    const std::string mesh_path = "test/diagnostic_policy_triangle.lmesh";
    pipeline.register_procgen_mesh(mesh_path,
                                   MeshLoader::CreateFromArrays({{{-2, -2, -1}, {0, 0, 1}, {0, 0}},
                                                                 {{2, -2, -1}, {0, 0, 1}, {1, 0}},
                                                                 {{0, 2, -1}, {0, 0, 1}, {.5f, 1}}},
                                                                {0, 1, 2}));
    ASSERT_TRUE(pipeline.has_procgen_mesh(mesh_path));
    const auto prop = registry.create();
    registry.emplace<Components::TransformComponent>(prop);
    registry.emplace<Components::StaticMeshComponent>(prop).meshPath = mesh_path;
    pipeline.render_frame(registry, world, camera, 0.0f);
    ASSERT_TRUE(pipeline.diagnostic_capture_ready());
    const auto trace = pipeline.frame_stage_trace();
    const auto read_depth = [&] {
        float depth = 0;
        glBindFramebuffer(GL_READ_FRAMEBUFFER, RenderProbe::Framebuffer(pipeline.gbuffer()));
        glReadPixels(32, 24, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &depth);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        return depth;
    };
    const float supported_depth = read_depth();
    ASSERT_GT(supported_depth, 0.0f);
    // Settled frames draw only after every requested static-prop LOD probe resolves.
    for (int frame = 0; frame < kStaticPropLodCount; ++frame) {
        pipeline.render_frame(registry,
                              world,
                              camera,
                              0.0f,
                              false,
                              UploadPresentation::Settled,
                              Policy::DeferredOnlyFixedSite);
        if (pipeline.render_uploads_settled()) {
            break;
        }
    }
    ASSERT_TRUE(pipeline.render_uploads_settled());
    ASSERT_TRUE(pipeline.diagnostic_capture_ready()) << pipeline.diagnostic_capture_refusal();
    EXPECT_FLOAT_EQ(read_depth(), supported_depth);

    Camera mismatched_camera = camera;
    mismatched_camera.Position.x += 1.0f;
    EXPECT_FALSE(pipeline.render_far_world_off_pair(mismatched_camera));
    EXPECT_TRUE(pipeline.diagnostic_capture_ready());
    EXPECT_TRUE(pipeline.diagnostic_capture_manifest().render_settings.contains("capture_policy"));
    ASSERT_TRUE(pipeline.render_far_world_off_pair(camera));
    EXPECT_FALSE(pipeline.diagnostic_capture_ready());
    EXPECT_FALSE(pipeline.diagnostic_capture_manifest().render_settings.contains("capture_policy"));

    // A visible plant plus active decals/glass would make A4 refuse. The
    // policy must omit the draws, preserve their inputs, and keep the trace.
    const std::vector<PlantProcgenPass::Vertex> vertices = {
        {{-1, -1, 0}, {0, 0, 1}, {0, 0}, {1, 0, 0}},
        {{1, -1, 0}, {0, 0, 1}, {0, 0}, {1, 0, 0}},
        {{0, 1, 0}, {0, 0, 1}, {0, 0}, {1, 0, 0}}};
    pipeline.plant_procgen()->set_plants(vertices, {0, 1, 2}, 1);
    pipeline.plant_procgen()->set_enabled(true);
    ScentFieldRenderMirror scent;
    scent.resize(2);
    scent.valid = scent.any_scent = true;
    std::fill(scent.rg.begin(), scent.rg.end(), 1.0f);
    pipeline.UpdateScentDecals(scent);
    pipeline.set_glass_panes({GlassPaneItem{}});
    for (const auto policy : {Policy::DeferredOnlyFixedSite,
                              Policy::Complete,
                              Policy::DeferredOnlyFixedSite,
                              static_cast<Policy>(99)}) {
        pipeline.render_frame(
            registry, world, camera, 0.0f, false, UploadPresentation::Settled, policy);
        const bool deferred = policy == Policy::DeferredOnlyFixedSite;
        EXPECT_EQ(pipeline.diagnostic_capture_ready(), deferred);
        EXPECT_EQ(pipeline.frame_stage_trace(), trace);
        const auto settings = pipeline.diagnostic_capture_manifest().render_settings;
        EXPECT_EQ(settings.contains("capture_policy"), deferred);
        if (deferred) {
            const auto* policy_name = std::get_if<std::string>(&settings.at("capture_policy"));
            ASSERT_NE(policy_name, nullptr);
            EXPECT_EQ(*policy_name, "deferred_only_fixed_site");
            EXPECT_FLOAT_EQ(read_depth(), supported_depth);
        } else {
            EXPECT_GT(read_depth(), supported_depth);
        }
        EXPECT_TRUE(pipeline.plant_procgen()->enabled());
        EXPECT_EQ(pipeline.plant_procgen()->index_count(), 3u);
    }
    // The default call must retain the refusal after an explicit policy call.
    // Settled frames draw only after every requested static-prop LOD probe resolves.
    for (int frame = 0; frame < kStaticPropLodCount; ++frame) {
        pipeline.render_frame(registry,
                              world,
                              camera,
                              0.0f,
                              false,
                              UploadPresentation::Settled,
                              Policy::DeferredOnlyFixedSite);
        if (pipeline.render_uploads_settled()) {
            break;
        }
    }
    ASSERT_TRUE(pipeline.render_uploads_settled());
    ASSERT_TRUE(pipeline.diagnostic_capture_ready()) << pipeline.diagnostic_capture_refusal();
    pipeline.render_frame(registry, world, camera, 0.0f);
    EXPECT_FALSE(pipeline.diagnostic_capture_ready());
    EXPECT_FALSE(pipeline.diagnostic_capture_manifest().render_settings.contains("capture_policy"));
    // No suppression when instrumentation is disarmed, disabled or inadmissible.
    for (int failure = 0; failure < 3; ++failure) {
        pipeline.set_diagnostic_capture_armed(failure != 0);
        pipeline.set_capture_diagnostics({.enabled = failure != 1, .probe = std::nullopt});
        pipeline.set_taau_enabled(failure == 2);
        pipeline.render_frame(registry,
                              world,
                              camera,
                              0.0f,
                              false,
                              UploadPresentation::Settled,
                              Policy::DeferredOnlyFixedSite);
        EXPECT_FALSE(
            pipeline.diagnostic_capture_manifest().render_settings.contains("capture_policy"));
        if (failure != 1) {
            EXPECT_FALSE(pipeline.diagnostic_capture_ready());
        }
        EXPECT_GT(read_depth(), supported_depth);
    }
    pipeline.end_diagnostic_capture();
    EXPECT_FALSE(pipeline.diagnostic_capture_manifest().render_settings.contains("capture_policy"));
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(PassContext, DeferredOnlyWeatherOmitsSceneOverlayAndCompleteRetainsRefusal) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra;
    using namespace Luminumbra::Rendering;
    using Policy = RenderPipeline::DiagnosticCapturePolicy;
    ScopedEnv pinned_scale("LUMIN_RENDER_SCALE", "1.0");
    RenderPipeline pipeline;
    pipeline.enable_static_model_content(false);
    ASSERT_TRUE(pipeline.startup(64, 48, LUMINUMBRA_SOURCE_ROOT));
    pipeline.set_far_world_mode(FarWorldMode::Legacy);
    pipeline.set_far_lod_enabled(false);
    pipeline.set_taau_enabled(false);
    pipeline.set_capture_diagnostics({.enabled = true, .probe = std::nullopt});
    Systems::TerrainGenParams params;
    params.biomes_enabled = params.structures_enabled = params.hydro_enabled = false;
    Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 1337);
    entt::registry registry;
    Camera camera({0, 0, 2}, {0, 1, 0}, -90, 0);
    for (const auto weather : {WeatherType::None,
                               WeatherType::Rain,
                               WeatherType::Snow,
                               WeatherType::Fog,
                               WeatherType::Storm}) {
        for (const float intensity : {0.0f, 1.0f}) {
            pipeline.set_weather(weather, intensity);
            for (const auto policy : {Policy::DeferredOnlyFixedSite, Policy::Complete}) {
                pipeline.render_frame(
                    registry, world, camera, 0.0f, false, UploadPresentation::Settled, policy);
                const bool complete = policy == Policy::Complete;
                const bool active = weather != WeatherType::None && intensity > 0;
                EXPECT_EQ(pipeline.diagnostic_capture_ready(), !complete || !active);
                EXPECT_EQ(pipeline.diagnostic_capture_refusal(),
                          complete && active ? "producer_coverage_incomplete" : "");
                EXPECT_EQ(pipeline.get_weather_type(), weather);
            }
        }
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(PassContext, OmittedWaterInvalidatesVisibilityAcrossPolicyAndIsolationChanges) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra;
    using namespace Luminumbra::Rendering;
    using namespace Luminumbra::Client::ScenarioHarness;
    using Policy = RenderPipeline::DiagnosticCapturePolicy;
    ScopedEnv pinned_scale("LUMIN_RENDER_SCALE", "1.0");
    RenderPipeline pipeline;
    pipeline.enable_static_model_content(false);
    ASSERT_TRUE(pipeline.startup(64, 48, LUMINUMBRA_SOURCE_ROOT));
    pipeline.set_far_world_mode(FarWorldMode::Legacy);
    pipeline.set_far_lod_enabled(false);
    pipeline.set_taau_enabled(false);
    pipeline.set_water_visibility_capture_enabled(true);
    pipeline.set_capture_diagnostics({.enabled = true, .probe = std::nullopt});
    Systems::TerrainGenParams params;
    params.biomes_enabled = params.structures_enabled = params.hydro_enabled = false;
    Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 1337);
    auto chunk = std::make_shared<Chunk>(IVec3(0));
    chunk->set_state(ChunkState::Ready);
    chunk->water_mesh_vertices = {{{0, 6, 0}, {0, 1, 0}, 0u},
                                  {{0, 6, 16}, {0, 1, 0}, 0u},
                                  {{16, 6, 0}, {0, 1, 0}, 0u},
                                  {{16, 6, 16}, {0, 1, 0}, 0u}};
    chunk->water_mesh_indices = {0u, 1u, 2u, 2u, 1u, 3u};
    chunk->water_mesh_version.store(1u);
    ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
    entt::registry registry;
    Camera camera({8, 12, 8}, {0, 1, 0}, -90, -89);
    for (const bool isolate_water : {false, true}) {
        pipeline.set_diagnostic_capture_armed(false);
        pipeline.render_frame(registry, world, camera, 0.0f);
        ASSERT_EQ(pipeline.get_last_render_pass_stats().water_draws, 1u);
        ASSERT_TRUE(pipeline.water_visibility_mask().valid());
        ASSERT_GT(pipeline.water_visibility_mask().visible_pixels_in_target(), 0u);
        pipeline.set_diagnostic_capture_armed(true);
        if (isolate_water) {
            pipeline.set_isolation_config(
                {.layer_mask = IsolationLayer::All & ~IsolationLayer::Water,
                 .backdrop = BackdropMode::Scene});
        }
        for (int repeat = 0; repeat < 2; ++repeat) {
            pipeline.render_frame(registry,
                                  world,
                                  camera,
                                  0.0f,
                                  false,
                                  UploadPresentation::Settled,
                                  isolate_water ? Policy::Complete : Policy::DeferredOnlyFixedSite);
            EXPECT_EQ(pipeline.get_last_render_pass_stats().water_draws, 0u);
            pipeline.end_diagnostic_capture();
            pipeline.set_isolation_config({});
            EXPECT_FALSE(pipeline.water_visibility_mask().valid());
            if (isolate_water) {
                pipeline.set_isolation_config(
                    {.layer_mask = IsolationLayer::All & ~IsolationLayer::Water,
                     .backdrop = BackdropMode::Scene});
            }
        }
        pipeline.set_isolation_config({});
    }
    pipeline.set_diagnostic_capture_armed(false);
    pipeline.render_frame(registry, world, camera, 0.0f);
    ASSERT_TRUE(pipeline.water_visibility_mask().valid());
    pipeline.set_water_visibility_capture_enabled(false);
    pipeline.render_frame(registry, world, camera, 0.0f);
    pipeline.set_water_visibility_capture_enabled(true);
    EXPECT_FALSE(pipeline.water_visibility_mask().valid());
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(PassContext, PairedReplayRefusesColdGlassWithoutChangingReducedCapture) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra;
    using namespace Luminumbra::Rendering;
    using Policy = RenderPipeline::DiagnosticCapturePolicy;
    ScopedEnv pinned_scale("LUMIN_RENDER_SCALE", "1.0");
    RenderPipeline pipeline;
    pipeline.enable_static_model_content(false);
    ASSERT_TRUE(pipeline.startup(64, 48, LUMINUMBRA_SOURCE_ROOT));
    pipeline.set_far_world_mode(FarWorldMode::Legacy);
    pipeline.set_far_lod_enabled(false);
    pipeline.set_taau_enabled(false);
    pipeline.set_capture_diagnostics({.enabled = true, .probe = std::nullopt});
    Systems::TerrainGenParams params;
    params.biomes_enabled = params.structures_enabled = params.hydro_enabled = false;
    Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 1337);
    entt::registry registry;
    Camera camera({0, 0, 2}, {0, 1, 0}, -90, 0);
    pipeline.set_glass_panes({GlassPaneItem{}});
    const auto reduced = [&] {
        pipeline.render_frame(registry,
                              world,
                              camera,
                              0.0f,
                              false,
                              UploadPresentation::Settled,
                              Policy::DeferredOnlyFixedSite);
    };
    reduced();
    ASSERT_TRUE(pipeline.diagnostic_capture_ready());
    const auto trace = pipeline.frame_stage_trace();
    for (int repeat = 0; repeat < 2; ++repeat) {
        EXPECT_FALSE(pipeline.render_far_world_off_pair(camera));
        EXPECT_TRUE(pipeline.diagnostic_capture_ready());
        EXPECT_TRUE(
            pipeline.diagnostic_capture_manifest().render_settings.contains("capture_policy"));
        EXPECT_EQ(pipeline.frame_stage_trace(), trace);
    }
    pipeline.end_diagnostic_capture();
    EXPECT_FALSE(pipeline.render_far_world_off_pair(camera));
    pipeline.set_glass_panes({});
    EXPECT_TRUE(pipeline.render_far_world_off_pair(camera));
    pipeline.set_glass_panes({GlassPaneItem{}});
    pipeline.render_frame(registry, world, camera, 0.0f);
    EXPECT_FALSE(pipeline.diagnostic_capture_ready());
    reduced();
    ASSERT_TRUE(pipeline.diagnostic_capture_ready());
    EXPECT_TRUE(pipeline.render_far_world_off_pair(camera));
    EXPECT_FALSE(pipeline.diagnostic_capture_ready());
    pipeline.on_resize(80, 60);
    reduced();
    ASSERT_TRUE(pipeline.diagnostic_capture_ready());
    EXPECT_FALSE(pipeline.render_far_world_off_pair(camera));
    EXPECT_TRUE(pipeline.diagnostic_capture_ready());
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

namespace {

// Real compilation/storage with deterministic failures at the public GL boundary.
// At most two initialization attempts create four programs and four textures.
class FroxelInitCalls {
public:
    FroxelInitCalls() {
        current() = this;
        glad_glGetShaderiv = ShaderStatus;
        glad_glGetProgramResourceiv = ResourceProperties;
        glad_glCreateProgram = CreateProgram;
        glad_glDeleteProgram = DeleteProgram;
        glad_glGenTextures = GenTextures;
        glad_glDeleteTextures = DeleteTextures;
        glad_glTexStorage3D = TexStorage;
        glad_glObjectLabel = ObjectLabel;
        glad_glDispatchCompute = Dispatch;
        glad_glGetUniformLocation = UniformLocation;
    }
    ~FroxelInitCalls() {
        glad_glGetShaderiv = shader_status;
        glad_glGetProgramResourceiv = resource_properties;
        glad_glCreateProgram = create_program;
        glad_glDeleteProgram = delete_program;
        glad_glGenTextures = gen_textures;
        glad_glDeleteTextures = delete_textures;
        glad_glTexStorage3D = tex_storage;
        glad_glObjectLabel = object_label;
        glad_glDispatchCompute = dispatch;
        glad_glGetUniformLocation = uniform_location;
        current() = nullptr;
    }
    FroxelInitCalls(const FroxelInitCalls&) = delete;
    FroxelInitCalls& operator=(const FroxelInitCalls&) = delete;

    int failed_shader = 0;
    int failed_texture = 0;
    int failed_storage = 0;
    bool invalid_layout = false;
    bool label_exception = false;
    int shader_checks = 0;
    int texture_calls = 0;
    int storage_calls = 0;
    int live_programs = 0;
    int live_textures = 0;
    int dispatches = 0;
    int uniform_lookups = 0;
    bool missing_uniform = false;
    GLuint uniform_program = 0;
    std::unordered_map<std::string, GLint> locations;

private:
    static FroxelInitCalls*& current() {
        static FroxelInitCalls* instance = nullptr;
        return instance;
    }
    static void GLAPIENTRY ShaderStatus(GLuint shader, GLenum property, GLint* value) {
        auto& calls = *current();
        calls.shader_status(shader, property, value);
        if (property == GL_COMPILE_STATUS && ++calls.shader_checks == calls.failed_shader)
            *value = GL_FALSE;
    }
    static void GLAPIENTRY ResourceProperties(GLuint program,
                                              GLenum interface_type,
                                              GLuint index,
                                              GLsizei count,
                                              const GLenum* properties,
                                              GLsizei size,
                                              GLsizei* length,
                                              GLint* values) {
        auto& calls = *current();
        calls.resource_properties(
            program, interface_type, index, count, properties, size, length, values);
        if (calls.invalid_layout && interface_type == GL_UNIFORM) {
            for (GLsizei offset = 0; offset < count && offset < size; ++offset) {
                if (properties[offset] == GL_TYPE && values[offset] == GL_SAMPLER_2D_ARRAY)
                    values[offset] = GL_SAMPLER_2D;
            }
        }
    }
    static GLuint GLAPIENTRY CreateProgram() {
        auto& calls = *current();
        const GLuint program = calls.create_program();
        if (program)
            ++calls.live_programs;
        return program;
    }
    static void GLAPIENTRY DeleteProgram(GLuint program) {
        auto& calls = *current();
        if (program)
            --calls.live_programs;
        calls.delete_program(program);
    }
    static void GLAPIENTRY GenTextures(GLsizei count, GLuint* textures) {
        auto& calls = *current();
        EXPECT_EQ(count, 1);
        if (++calls.texture_calls == calls.failed_texture) {
            textures[0] = 0;
            return;
        }
        calls.gen_textures(count, textures);
        calls.live_textures += count;
    }
    static void GLAPIENTRY DeleteTextures(GLsizei count, const GLuint* textures) {
        auto& calls = *current();
        for (GLsizei index = 0; index < count; ++index) {
            if (textures[index])
                --calls.live_textures;
        }
        calls.delete_textures(count, textures);
    }
    static void GLAPIENTRY TexStorage(GLenum target,
                                      GLsizei levels,
                                      GLenum format,
                                      GLsizei width,
                                      GLsizei height,
                                      GLsizei depth) {
        auto& calls = *current();
        if (++calls.storage_calls != calls.failed_storage)
            calls.tex_storage(target, levels, format, width, height, depth);
    }
    static void GLAPIENTRY ObjectLabel(GLenum type,
                                       GLuint name,
                                       GLsizei length,
                                       const char* label) {
        auto& calls = *current();
        if (calls.label_exception && std::strcmp(label, "froxel.integrated") == 0)
            throw std::runtime_error("volume label failure");
        calls.object_label(type, name, length, label);
    }
    static GLint GLAPIENTRY UniformLocation(GLuint program, const char* name) {
        auto& calls = *current();
        ++calls.uniform_lookups;
        calls.uniform_program = program;
        const GLint location = calls.missing_uniform && std::strcmp(name, "u_baseHeight") == 0
                                   ? -1
                                   : calls.uniform_location(program, name);
        calls.locations.insert_or_assign(name, location);
        return location;
    }
    static void GLAPIENTRY Dispatch(GLuint, GLuint, GLuint) {
        auto& calls = *current();
        // Verify injection/integration bind real allocated images without running
        // a kernel against unrelated shadow fixtures.
        GLint texture = 0;
        glGetIntegeri_v(GL_IMAGE_BINDING_NAME, 0, &texture);
        EXPECT_NE(texture, 0);
        EXPECT_EQ(glIsTexture(static_cast<GLuint>(texture)), GL_TRUE);
        ++calls.dispatches;
    }
    PFNGLGETSHADERIVPROC shader_status = glad_glGetShaderiv;
    PFNGLGETPROGRAMRESOURCEIVPROC resource_properties = glad_glGetProgramResourceiv;
    PFNGLCREATEPROGRAMPROC create_program = glad_glCreateProgram;
    PFNGLDELETEPROGRAMPROC delete_program = glad_glDeleteProgram;
    PFNGLGENTEXTURESPROC gen_textures = glad_glGenTextures;
    PFNGLDELETETEXTURESPROC delete_textures = glad_glDeleteTextures;
    PFNGLTEXSTORAGE3DPROC tex_storage = glad_glTexStorage3D;
    PFNGLOBJECTLABELPROC object_label = glad_glObjectLabel;
    PFNGLDISPATCHCOMPUTEPROC dispatch = glad_glDispatchCompute;
    PFNGLGETUNIFORMLOCATIONPROC uniform_location = glad_glGetUniformLocation;
};

struct ScopedFroxelPass {
    Luminumbra::Rendering::FroxelPass pass;
    ~ScopedFroxelPass() {
        pass.destroy();
    }
};

} // namespace

TEST(RegistryOwnership, HeterogeneousAdoptedLookupsPreserveKeysAndSnapshots) {
    using namespace Luminumbra::Rendering;
    Luminumbra::Rendering::RenderResourceRegistry registry;
    const std::string key = "case_sensitive_resource_name_beyond_small_string_storage";
    const std::string_view view(key);
    const char* text = key.c_str();
    Rhi::Gl::Resources::import_texture(registry, view, 123u);
    Rhi::Gl::Resources::import_target(registry, text, 456u);
    const auto check = [&](const auto& name) {
        EXPECT_EQ(Rhi::Gl::Resources::texture_name(registry, name), 123u);
        EXPECT_EQ(Rhi::Gl::Resources::target_name(registry, name), 456u);
        EXPECT_TRUE(registry.has_fbo(name));
        EXPECT_FALSE(registry.owns_texture(name));
        EXPECT_FALSE(registry.owns_fbo(name));
        EXPECT_FALSE(registry.owns_renderbuffer(name));
        EXPECT_EQ(registry.owned_texture_desc(name), nullptr);
        EXPECT_FALSE(static_cast<bool>(registry.renderbuffer(name)));
    };
    check(key);
    check(view);
    check(text);
    for (const std::string missing :
         {"", "missing", "Case_sensitive_resource_name_beyond_small_string_storage"}) {
        EXPECT_FALSE(static_cast<bool>(registry.texture(std::string_view(missing))));
        EXPECT_FALSE(static_cast<bool>(registry.fbo(missing.c_str())));
        EXPECT_FALSE(registry.has_fbo(missing));
    }
    // Views need no terminator, and embedded nulls retain their full key length.
    const std::string decorated = key + "suffix";
    EXPECT_EQ(Rhi::Gl::Resources::name(
                  registry, registry.texture(std::string_view(decorated.data(), key.size()))),
              123u);
    const std::string embedded("key\0suffix", 10);
    Rhi::Gl::Resources::import_texture(registry, std::string_view(embedded), 789u);
    EXPECT_EQ(Rhi::Gl::Resources::texture_name(registry, embedded), 789u);
    EXPECT_FALSE(static_cast<bool>(registry.texture(embedded.c_str())));

    const auto texture = registry.texture(view);
    const auto fbo = registry.fbo(view);
    auto state = registry.adopted_state();
    Rhi::Gl::Resources::import_texture(registry, text, 321u);
    Rhi::Gl::Resources::import_target(registry, view, 654u);
    EXPECT_EQ(Rhi::Gl::Resources::texture_name(registry, view), 321u);
    EXPECT_EQ(Rhi::Gl::Resources::target_name(registry, text), 654u);
    registry.restore_adopted_state(state);
    check(view);
    EXPECT_FALSE(registry.valid(texture));
    EXPECT_FALSE(registry.valid(fbo));
    registry.clear_adopted();
    EXPECT_FALSE(static_cast<bool>(registry.texture(view)));
    EXPECT_FALSE(registry.has_fbo(text));
}

TEST(RegistryOwnership, HeterogeneousOwnedLookupsWinOverAdoptedEntries) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    RenderResourceRegistry registry;
    struct Cleanup {
        RenderResourceRegistry& registry;
        ~Cleanup() {
            registry.destroy_all_owned();
        }
    } cleanup{registry};
    const TextureDesc desc{.width = 16,
                           .height = 16,
                           .format = Rhi::StorageFormat::RGBA8Unorm,
                           .min_filter = Rhi::SamplerFilter::Nearest,
                           .mag_filter = Rhi::SamplerFilter::Nearest};
    const auto texture = registry.create_texture("owned_color", desc);
    const auto depth = registry.create_renderbuffer(
        "owned_depth", {.width = 16, .height = 16, .format = Rhi::StorageFormat::Depth24});
    ASSERT_TRUE(static_cast<bool>(texture));
    ASSERT_TRUE(static_cast<bool>(depth));
    FboDesc fbo_desc;
    fbo_desc.attachments = {
        {Rhi::AttachmentAspect::Color0, "owned_color"},
        {Rhi::AttachmentAspect::Depth, "owned_depth", Rhi::ResourceKind::DepthAttachment}};
    fbo_desc.draw_buffers = {Rhi::AttachmentAspect::Color0};
    const auto fbo = registry.create_fbo("owned_fbo", fbo_desc);
    ASSERT_TRUE(static_cast<bool>(fbo));
    Rhi::Gl::Resources::import_texture(registry, "owned_color", 999999u);
    Rhi::Gl::Resources::import_target(registry, "owned_fbo", 999998u);
    const auto check = [&]<typename T>() {
        const T color_key("owned_color");
        const T fbo_key("owned_fbo");
        const T depth_key("owned_depth");
        const T missing("missing");
        EXPECT_EQ(registry.texture(color_key), texture);
        EXPECT_EQ(registry.fbo(fbo_key), fbo);
        EXPECT_EQ(registry.renderbuffer(depth_key), depth);
        EXPECT_TRUE(registry.owns_texture(color_key));
        EXPECT_TRUE(registry.owns_fbo(fbo_key));
        EXPECT_TRUE(registry.owns_renderbuffer(depth_key));
        EXPECT_TRUE(registry.has_fbo(fbo_key));
        ASSERT_NE(registry.owned_texture_desc(color_key), nullptr);
        EXPECT_EQ(registry.owned_texture_desc(color_key)->width, desc.width);
        EXPECT_FALSE(static_cast<bool>(registry.texture(missing)));
        EXPECT_FALSE(static_cast<bool>(registry.fbo(missing)));
        EXPECT_FALSE(static_cast<bool>(registry.renderbuffer(missing)));
        EXPECT_FALSE(registry.owns_texture(missing));
        EXPECT_FALSE(registry.owns_fbo(missing));
        EXPECT_FALSE(registry.owns_renderbuffer(missing));
        EXPECT_FALSE(registry.has_fbo(missing));
        EXPECT_EQ(registry.owned_texture_desc(missing), nullptr);
    };
    check.operator()<std::string>();
    check.operator()<std::string_view>();
    check.operator()<const char*>();
    registry.clear_adopted();
    check.operator()<std::string_view>();
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(PassContext, FroxelUniformLocationsAreCachedUntilProgramRecreation) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    FroxelInitCalls calls;
    ScopedFroxelPass scoped;
    RenderContext ctx;
    Luminumbra::Rendering::Camera camera;
    ctx.camera = &camera;
    ctx.screen_width = 64;
    ctx.screen_height = 64;
    ctx.volumetric_quality = 1;
    ctx.cascade_splits = glm::vec4(10.0f, 20.0f, 30.0f, 40.0f);
    std::vector<glm::mat4> matrices(4, glm::mat4(1.0f));
    ctx.light_space_matrices = &matrices;
    // Recreate twice, also exercising an ignored -1 location on the second link.
    for (int generation = 1; generation <= 2; ++generation) {
        calls.missing_uniform = generation == 2;
        ASSERT_TRUE(scoped.pass.execute_inject(ctx, LUMINUMBRA_SOURCE_ROOT));
        EXPECT_EQ(calls.uniform_lookups, 18 * generation);
        EXPECT_EQ(calls.locations.size(), 18u);
        if (calls.missing_uniform) {
            EXPECT_EQ(calls.locations.at("u_baseHeight"), -1);
        }
        std::array<float, 4> splits{};
        glGetUniformfv(calls.uniform_program, calls.locations.at("u_cascadeSplits"), splits.data());
        EXPECT_EQ(splits, (std::array<float, 4>{10.0f, 20.0f, 30.0f, 40.0f}));
        // Empty, partial, full and excess cascade inputs never refresh the cache.
        // Only the first four matrices can be uploaded, in their existing order.
        for (std::size_t count : {0u, 1u, 4u, 5u}) {
            matrices.assign(count, glm::mat4(static_cast<float>(count + 1)));
            ASSERT_TRUE(scoped.pass.execute_inject(ctx, LUMINUMBRA_SOURCE_ROOT));
            scoped.pass.execute_integrate(ctx);
            EXPECT_EQ(calls.uniform_lookups, 18 * generation);
            if (count > 0) {
                std::array<float, 16> matrix{};
                glGetUniformfv(calls.uniform_program,
                               calls.locations.at("u_lightSpaceMatrices[0]"),
                               matrix.data());
                EXPECT_EQ(matrix[0], static_cast<float>(count + 1));
                EXPECT_EQ(matrix[15], static_cast<float>(count + 1));
            }
        }
        ctx.light_space_matrices = nullptr;
        ctx.frozen_replay = true;
        ASSERT_TRUE(scoped.pass.execute_inject(ctx, LUMINUMBRA_SOURCE_ROOT));
        EXPECT_EQ(calls.uniform_lookups, 18 * generation);
        ctx.frozen_replay = false;
        ctx.volumetric_quality = 0;
        ASSERT_TRUE(scoped.pass.execute_inject(ctx, LUMINUMBRA_SOURCE_ROOT));
        EXPECT_EQ(calls.uniform_lookups, 18 * generation);
        ctx.volumetric_quality = 1;
        ctx.light_space_matrices = &matrices;
        scoped.pass.destroy();
        EXPECT_EQ(calls.live_programs, 0);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
}

TEST(PassContext, FroxelInitializationFailureCleansUpAndRequiresExplicitRetry) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    // Either shader, either texture name/storage, reflection, missing files, and unwind.
    for (int failure = 0; failure < 9; ++failure) {
        SCOPED_TRACE(failure);
        FroxelInitCalls calls;
        ScopedFroxelPass scoped;
        auto& pass = scoped.pass;
        Luminumbra::Rendering::Camera camera;
        RenderContext ctx;
        ctx.camera = &camera;
        ctx.screen_width = 64;
        ctx.screen_height = 64;
        ctx.volumetric_quality = 1;
        calls.failed_shader = failure < 2 ? failure + 1 : 0;
        calls.failed_texture = failure >= 2 && failure < 4 ? failure - 1 : 0;
        calls.failed_storage = failure >= 4 && failure < 6 ? failure - 3 : 0;
        calls.invalid_layout = failure == 6;
        calls.label_exception = failure == 8;
        const std::filesystem::path root = LUMINUMBRA_SOURCE_ROOT;
        if (calls.label_exception) {
            EXPECT_THROW(pass.execute_inject(ctx, root), std::runtime_error);
        } else {
            EXPECT_FALSE(pass.execute_inject(ctx, failure == 7 ? root / "res" : root));
        }
        EXPECT_FALSE(pass.integrated_texture());
        EXPECT_EQ(calls.live_programs, 0);
        EXPECT_EQ(calls.live_textures, 0);
        EXPECT_EQ(calls.dispatches, 0);
        const int checks = calls.shader_checks;
        const int textures = calls.texture_calls;
        calls.failed_shader = calls.failed_texture = calls.failed_storage = 0;
        calls.invalid_layout = false;
        calls.label_exception = false;
        // Fixing the input alone does not clear failure, create, or dispatch.
        EXPECT_FALSE(pass.execute_inject(ctx, root));
        pass.execute_integrate(ctx);
        EXPECT_EQ(calls.shader_checks, checks);
        EXPECT_EQ(calls.texture_calls, textures);
        EXPECT_EQ(calls.dispatches, 0);

        pass.destroy();
        pass.destroy();
        ASSERT_TRUE(pass.execute_inject(ctx, root));
        EXPECT_EQ(calls.shader_checks, checks + 2);
        EXPECT_EQ(calls.texture_calls, textures + 2);
        EXPECT_EQ(calls.live_programs, 2);
        EXPECT_EQ(calls.live_textures, 2);
        ASSERT_TRUE(pass.integrated_texture());
        GLint immutable = GL_FALSE;
        glGetTextureParameteriv(
            Luminumbra::Rendering::Rhi::Gl::image_name(pass.integrated_texture()),
            GL_TEXTURE_IMMUTABLE_FORMAT,
            &immutable);
        EXPECT_EQ(immutable, GL_TRUE);
        pass.execute_integrate(ctx);
        EXPECT_EQ(calls.dispatches, 2);
        ASSERT_TRUE(pass.execute_inject(ctx, root));
        EXPECT_EQ(calls.shader_checks, checks + 2);
        EXPECT_EQ(calls.texture_calls, textures + 2);
        pass.destroy();
        EXPECT_EQ(calls.live_programs, 0);
        EXPECT_EQ(calls.live_textures, 0);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
}

TEST(PassContext, FroxelOffAndUninitializedFrozenReplayDoNotAllocateOrLatchFailure) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    FroxelInitCalls calls;
    ScopedFroxelPass scoped;
    RenderContext ctx;
    ctx.volumetric_quality = 0;
    EXPECT_TRUE(scoped.pass.execute_inject(ctx, LUMINUMBRA_SOURCE_ROOT));
    scoped.pass.execute_integrate(ctx);
    ctx.volumetric_quality = 1;
    ctx.frozen_replay = true;
    EXPECT_FALSE(scoped.pass.execute_inject(ctx, LUMINUMBRA_SOURCE_ROOT));
    scoped.pass.execute_integrate(ctx);
    EXPECT_EQ(calls.shader_checks, 0);
    EXPECT_EQ(calls.texture_calls, 0);
    EXPECT_EQ(calls.dispatches, 0);
    Luminumbra::Rendering::Camera camera;
    ctx.camera = &camera;
    ctx.screen_width = 64;
    ctx.screen_height = 64;
    ctx.frozen_replay = false;
    ASSERT_TRUE(scoped.pass.execute_inject(ctx, LUMINUMBRA_SOURCE_ROOT));
    EXPECT_EQ(calls.live_programs, 2);
    EXPECT_EQ(calls.live_textures, 2);
    EXPECT_EQ(calls.dispatches, 1);
    ctx.frozen_replay = true;
    ASSERT_TRUE(scoped.pass.execute_inject(ctx, LUMINUMBRA_SOURCE_ROOT));
    EXPECT_EQ(calls.shader_checks, 2);
    EXPECT_EQ(calls.texture_calls, 2);
    scoped.pass.destroy();
    EXPECT_EQ(calls.live_programs, 0);
    EXPECT_EQ(calls.live_textures, 0);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(PassContext, FroxelPrewarmIsIdempotentAndFirstInjectionCreatesNoNewProgram) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    FroxelInitCalls calls;
    ScopedFroxelPass scoped;
    auto& pass = scoped.pass;
    Luminumbra::Rendering::Camera camera;
    RenderContext ctx;
    ctx.camera = &camera;
    ctx.screen_width = 64;
    ctx.screen_height = 64;
    ctx.volumetric_quality = 1;
    ctx.cascade_splits = glm::vec4(10.0f, 20.0f, 30.0f, 40.0f);
    std::vector<glm::mat4> matrices(4, glm::mat4(1.0f));
    ctx.light_space_matrices = &matrices;

    ASSERT_TRUE(pass.prewarm(ctx, LUMINUMBRA_SOURCE_ROOT));
    // Both compute programs and both volumes exist before any injection runs.
    EXPECT_EQ(calls.shader_checks, 2);
    EXPECT_EQ(calls.texture_calls, 2);
    EXPECT_EQ(calls.live_programs, 2);
    EXPECT_EQ(calls.live_textures, 2);
    EXPECT_EQ(calls.uniform_lookups, 18);
    EXPECT_EQ(calls.dispatches, 0);
    EXPECT_TRUE(pass.integrated_texture());

    // A second prewarm is a no-op: no compile, no allocation, no new lookup.
    const auto integrated = pass.integrated_texture();
    ASSERT_TRUE(pass.prewarm(ctx, LUMINUMBRA_SOURCE_ROOT));
    EXPECT_EQ(calls.shader_checks, 2);
    EXPECT_EQ(calls.texture_calls, 2);
    EXPECT_EQ(calls.live_programs, 2);
    EXPECT_EQ(calls.uniform_lookups, 18);
    EXPECT_EQ(pass.integrated_texture(), integrated);

    // The first injection after prewarm creates nothing and still dispatches once.
    ASSERT_TRUE(pass.execute_inject(ctx, LUMINUMBRA_SOURCE_ROOT));
    EXPECT_EQ(calls.shader_checks, 2);
    EXPECT_EQ(calls.texture_calls, 2);
    EXPECT_EQ(calls.live_programs, 2);
    EXPECT_EQ(calls.live_textures, 2);
    EXPECT_EQ(calls.uniform_lookups, 18);
    EXPECT_EQ(calls.dispatches, 1);
    EXPECT_EQ(pass.integrated_texture(), integrated);
    pass.execute_integrate(ctx);
    EXPECT_EQ(calls.dispatches, 2);
    // Prewarm after the pass is in use stays a no-op.
    ASSERT_TRUE(pass.prewarm(ctx, LUMINUMBRA_SOURCE_ROOT));
    EXPECT_EQ(calls.shader_checks, 2);
    EXPECT_EQ(calls.texture_calls, 2);

    pass.destroy();
    EXPECT_EQ(calls.live_programs, 0);
    EXPECT_EQ(calls.live_textures, 0);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(PassContext, FroxelPrewarmKeepsQualityFrozenReplayAndLatchedFailureGates) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    FroxelInitCalls calls;
    ScopedFroxelPass scoped;
    auto& pass = scoped.pass;
    Luminumbra::Rendering::Camera camera;
    RenderContext ctx;
    ctx.camera = &camera;
    ctx.screen_width = 64;
    ctx.screen_height = 64;
    const std::filesystem::path root = LUMINUMBRA_SOURCE_ROOT;

    // Quality 0 succeeds without GL work; frozen replay refuses without latching.
    ctx.volumetric_quality = 0;
    EXPECT_TRUE(pass.prewarm(ctx, root));
    ctx.volumetric_quality = 1;
    ctx.frozen_replay = true;
    EXPECT_FALSE(pass.prewarm(ctx, root));
    EXPECT_EQ(calls.shader_checks, 0);
    EXPECT_EQ(calls.texture_calls, 0);
    EXPECT_EQ(calls.live_programs, 0);
    EXPECT_FALSE(pass.integrated_texture());

    // A failed prewarm latches: fixing the input does not retry it, the first
    // injection reports the same failure, and only destroy() permits a new attempt.
    ctx.frozen_replay = false;
    calls.failed_shader = 1;
    EXPECT_FALSE(pass.prewarm(ctx, root));
    const int checks = calls.shader_checks;
    const int textures = calls.texture_calls;
    EXPECT_EQ(calls.live_programs, 0);
    EXPECT_EQ(calls.live_textures, 0);
    calls.failed_shader = 0;
    EXPECT_FALSE(pass.prewarm(ctx, root));
    EXPECT_FALSE(pass.execute_inject(ctx, root));
    EXPECT_EQ(calls.shader_checks, checks);
    EXPECT_EQ(calls.texture_calls, textures);
    EXPECT_EQ(calls.dispatches, 0);
    pass.destroy();
    ASSERT_TRUE(pass.prewarm(ctx, root));
    EXPECT_EQ(calls.live_programs, 2);
    EXPECT_EQ(calls.live_textures, 2);
    EXPECT_EQ(calls.dispatches, 0);
    pass.destroy();
    EXPECT_EQ(calls.live_programs, 0);
    EXPECT_EQ(calls.live_textures, 0);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

namespace Luminumbra::Rendering {
// Reaches the pipeline's glass and lighting passes and shader root, so a test can rebuild
// their programs from a scratch shader root.
struct ShaderRosterTestPeer {
    static GlassOitPass& glass(RenderPipeline& pipeline) {
        return *pipeline.m_glass_oit_pass;
    }
    static LightingPass& lighting(RenderPipeline& pipeline) {
        return *pipeline.m_lighting_pass;
    }
    static void set_root(RenderPipeline& pipeline, const std::filesystem::path& root) {
        pipeline.m_root_path = root;
    }
};
} // namespace Luminumbra::Rendering

namespace {

// Counts real program creations at the public GL boundary so a test can tell a
// build from a reuse. The programs themselves still compile and link for real.
class ProgramCreations {
public:
    ProgramCreations() {
        current() = this;
        glad_glCreateProgram = Create;
    }
    ~ProgramCreations() {
        glad_glCreateProgram = create_program;
        current() = nullptr;
    }
    ProgramCreations(const ProgramCreations&) = delete;
    ProgramCreations& operator=(const ProgramCreations&) = delete;

    int count = 0;
    GLuint last_program = 0;

private:
    static ProgramCreations*& current() {
        static ProgramCreations* instance = nullptr;
        return instance;
    }
    static GLuint GLAPIENTRY Create() {
        auto& self = *current();
        ++self.count;
        self.last_program = self.create_program();
        return self.last_program;
    }
    PFNGLCREATEPROGRAMPROC create_program = glad_glCreateProgram;
};

TEST(PassContext, NoProgramCreationOnFirstActiveFrameAfterLoading) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra;
    using namespace Luminumbra::Rendering;

    // Match the benchmark clock so the sky publishes on the frame under test.
    PresentationClockGuard clock_guard;
    Client::presentation_clock().set_capture_tick(0, 30);
    RenderPipeline pipeline;
    pipeline.enable_static_model_content(false);
    pipeline.set_volumetric_quality(1);
    pipeline.set_sky_lut_gpu_enabled(false);
    ASSERT_TRUE(pipeline.startup(64, 48, LUMINUMBRA_SOURCE_ROOT));
    pipeline.set_far_lod_enabled(false);
    pipeline.set_taau_enabled(false);
    Systems::TerrainGenParams params;
    params.biomes_enabled = params.structures_enabled = params.hydro_enabled = false;
    Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 1337);
    entt::registry registry;
    Camera camera({0, 0, 2}, {0, 1, 0}, -90, 0);
    LightningRenderState lightning;
    lightning.active = true;
    lightning.pulse_intensity = 1.0f;
    lightning.flashes.entries[0] = {glm::vec2(0), 1.0f, true};
    lightning.flashes.count = 1;
    pipeline.set_lightning_state(lightning);
    pipeline.set_glass_panes({GlassPaneItem{}});
    pipeline.set_auto_exposure_metered(true);

    // Direct entry and the menu can render before the staged world-entry hook.
    // Drive the actual passes, with an independent count at the GL boundary.
    ProgramCreations creations;
    const auto render = [&] {
        pipeline.render_frame(registry, world, camera, 0.0f);
        EXPECT_TRUE(ShaderRosterTestPeer::glass(pipeline).has_targets());
        EXPECT_TRUE(ShaderRosterTestPeer::lighting(pipeline).lightning_overlay_shader());
        EXPECT_TRUE(pipeline.auto_exposure_metered());
        EXPECT_EQ(pipeline.volumetric_quality(), 1);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };
    render();
    EXPECT_EQ(creations.count, 0);

    // Enable the GPU sky after startup and release both glass programs.
    // Staged loading should build exactly those five, even on a quiet sky.
    auto& glass = ShaderRosterTestPeer::glass(pipeline);
    glass.destroy();
    pipeline.set_sky_lut_gpu_enabled(true);
    creations.count = 0;
    pipeline.prewarm_lazy_programs();
    EXPECT_EQ(creations.count, 5);
    EXPECT_FALSE(glass.has_targets());
    pipeline.prewarm_lazy_programs();
    EXPECT_EQ(creations.count, 5);
    const auto sun = pipeline.sky_lut().sky_view_sun_dir();
    pipeline.set_time_of_day_hold(true);
    pipeline.set_time_of_day(0.1f);
    render();
    EXPECT_NE(sun, pipeline.sky_lut().sky_view_sun_dir());
    EXPECT_EQ(creations.count, 5);
    EXPECT_EQ(pipeline.mid_frame_program_creations(), 0u);

    // Positive control for the diagnostic. Deliberately omit the loading
    // hook after destruction and check that only the two lazy loads count.
    glass.destroy();
    creations.count = 0;
    render();
    EXPECT_EQ(creations.count, 2);
    EXPECT_EQ(pipeline.mid_frame_program_creations(), 2u);
    render();
    EXPECT_EQ(creations.count, 2);
    EXPECT_EQ(pipeline.mid_frame_program_creations(), 2u);
    pipeline.shutdown();
}

struct LuminancePrewarmScene {
    Luminumbra::Rendering::RenderResourceRegistry registry;
    GLuint texture = MakeFloatTexture(2, 2, std::vector<float>(16, 1.0f));
    RenderContext ctx;

    LuminancePrewarmScene() {
        ctx.registry = &registry;
        ctx.fullscreen.scene.color = Luminumbra::Rendering::Rhi::Gl::Resources::import_texture(
            registry, "lighting_color", texture);
    }
    ~LuminancePrewarmScene() {
        glDeleteTextures(1, &texture);
    }
};

TEST(PassContext,
     LuminanceMeterPrewarmBuildsProgramBeforeFirstMeteredFrameAndFirstFrameCreatesNothing) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    LuminancePrewarmScene scene;
    ProgramCreations creations;
    LuminanceMeterPass reference;
    ASSERT_TRUE(reference.execute(scene.ctx, LUMINUMBRA_SOURCE_ROOT));
    EXPECT_EQ(creations.count, 1);
    EXPECT_TRUE(reference.program_ready());
    reference.destroy();

    LuminanceMeterPass pass;
    ASSERT_TRUE(pass.prewarm(scene.ctx, LUMINUMBRA_SOURCE_ROOT));
    EXPECT_EQ(creations.count, 2);
    EXPECT_TRUE(pass.program_ready());
    EXPECT_FALSE(pass.initialized());
    ASSERT_TRUE(pass.prewarm(scene.ctx, LUMINUMBRA_SOURCE_ROOT));
    EXPECT_EQ(creations.count, 2);
    EXPECT_FALSE(pass.initialized());
    ASSERT_TRUE(pass.execute(scene.ctx, LUMINUMBRA_SOURCE_ROOT));
    EXPECT_EQ(creations.count, 2);
    EXPECT_TRUE(pass.initialized());
    const void* result = nullptr;
    std::size_t bytes = 0;
    pass.consume(&result, &bytes);
    pass.destroy();
    EXPECT_FALSE(pass.program_ready());
    EXPECT_FALSE(pass.initialized());
    ASSERT_TRUE(pass.prewarm(scene.ctx, LUMINUMBRA_SOURCE_ROOT));
    EXPECT_EQ(creations.count, 3);
    EXPECT_TRUE(pass.program_ready());
    EXPECT_FALSE(pass.initialized());
    pass.destroy();
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(PassContext, LuminanceMeterPrewarmKeepsFrozenReplayAndLazyFallbackGates) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    LuminancePrewarmScene scene;
    ProgramCreations creations;
    LuminanceMeterPass pass;
    RenderContext frozen = scene.ctx;
    frozen.frozen_replay = true;
    EXPECT_FALSE(pass.prewarm(frozen, LUMINUMBRA_SOURCE_ROOT));
    EXPECT_EQ(creations.count, 0);
    EXPECT_FALSE(pass.program_ready());
    EXPECT_FALSE(pass.initialized());

    const std::filesystem::path missing = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "missing";
    EXPECT_FALSE(pass.prewarm(scene.ctx, missing));
    EXPECT_EQ(creations.count, 0);
    EXPECT_FALSE(pass.program_ready());
    EXPECT_FALSE(pass.initialized());
    ASSERT_TRUE(pass.execute(scene.ctx, LUMINUMBRA_SOURCE_ROOT));
    EXPECT_EQ(creations.count, 1);
    EXPECT_TRUE(pass.program_ready());
    EXPECT_TRUE(pass.initialized());
    // Frozen replay also refuses prewarm when the program already exists.
    EXPECT_FALSE(pass.prewarm(frozen, LUMINUMBRA_SOURCE_ROOT));
    EXPECT_EQ(creations.count, 1);
    pass.destroy();
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(PassContext, LuminanceMeterPrewarmBufferFailureLeavesNoProgramAndCanRetry) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    LuminancePrewarmScene scene;
    ProgramCreations creations;
    LuminanceMeterPass pass;
    {
        struct BufferGenerationFailure {
            PFNGLGENBUFFERSPROC original = glad_glGenBuffers;
            BufferGenerationFailure() {
                glad_glGenBuffers = Fail;
            }
            ~BufferGenerationFailure() {
                glad_glGenBuffers = original;
            }
            static void GLAPIENTRY Fail(GLsizei count, GLuint* buffers) {
                std::fill_n(buffers, count, GLuint{0});
            }
        } failure;
        EXPECT_FALSE(pass.prewarm(scene.ctx, LUMINUMBRA_SOURCE_ROOT));
        EXPECT_EQ(creations.count, 1);
        EXPECT_NE(creations.last_program, 0u);
        EXPECT_FALSE(glIsProgram(creations.last_program));
        EXPECT_FALSE(pass.program_ready());
        EXPECT_FALSE(pass.initialized());
    }
    ASSERT_TRUE(pass.prewarm(scene.ctx, LUMINUMBRA_SOURCE_ROOT));
    EXPECT_EQ(creations.count, 2);
    EXPECT_TRUE(pass.program_ready());
    EXPECT_FALSE(pass.initialized());
    pass.destroy();
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

// One tinted pane in front of cleared sky over a lit scene, rendered through the glass
// accumulation and resolve entries.
struct GlassPrewarmScene {
    static constexpr int extent = 64;
    Luminumbra::Rendering::Camera camera{glm::vec3(0, 0, 2)};
    std::vector<Luminumbra::Rendering::GlassPaneItem> panes{1};
    RenderTarget target;
    GLuint pane_vao = 0;
    GLuint quad_vao = 0;
    GLuint opaque = 0;
    GLuint depth = 0;
    RenderContext ctx;
    Luminumbra::Rendering::RenderResourceRegistry fixture_resources;
    Luminumbra::Rendering::GlassOitPassInput input;

    explicit GlassPrewarmScene(GLenum target_format = GL_RGBA8) {
        std::array<GLuint, 2> buffers{};
        glGenBuffers(2, buffers.data());
        glGenVertexArrays(1, &pane_vao);
        glBindVertexArray(pane_vao);
        constexpr float pane_vertices[] = {
            -1, -1, 0, 1, -1, 0, 1, 1, 0, -1, -1, 0, 1, 1, 0, -1, 1, 0};
        glBindBuffer(GL_ARRAY_BUFFER, buffers[0]);
        glBufferData(GL_ARRAY_BUFFER, sizeof(pane_vertices), pane_vertices, GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), nullptr);
        glGenVertexArrays(1, &quad_vao);
        glBindVertexArray(quad_vao);
        constexpr float quad[] = {-1, -1, 0, 0, 0, 1, -1, 0, 1, 0, -1, 1, 0, 0, 1, 1, 1, 0, 1, 1};
        glBindBuffer(GL_ARRAY_BUFFER, buffers[1]);
        glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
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
        panes[0].model = glm::mat4(1);
        panes[0].tint = glm::vec3(0.2f, 0.8f, 0.3f);
        panes[0].thickness = 1;
        input = {&panes, RenderProbe::Pane(fixture_resources, pane_vao), LUMINUMBRA_SOURCE_ROOT};
        target = MakeTarget(extent, extent, target_format);
        opaque = MakeFloatTexture(extent,
                                  extent,
                                  std::vector<float>(static_cast<std::size_t>(extent) *
                                                         static_cast<std::size_t>(extent) * 4,
                                                     0.8f));
        glGenRenderbuffers(1, &depth);
        glBindRenderbuffer(GL_RENDERBUFFER, depth);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT32F, extent, extent);
        glBindFramebuffer(GL_FRAMEBUFFER, target.fbo);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
        ctx.camera = &camera;
        ctx.registry = &fixture_resources;
        ctx.screen_width = static_cast<unsigned>(extent);
        ctx.screen_height = static_cast<unsigned>(extent);
        ctx.fullscreen.scene.target = RenderProbe::Target(ctx, target.fbo);
        ctx.fullscreen.scene.depth = RenderProbe::Depth(ctx, depth);
        ctx.fullscreen.scene.opaque = RenderProbe::Texture(ctx, "opaque_scene", opaque);
        ctx.fullscreen.quad = RenderProbe::Quad(ctx, quad_vao);
        // Identity projection converted to reversed depth, as in the shared-depth test.
        ctx.projection[2][2] = -0.5f;
        ctx.projection[3][2] = 0.5f;
    }

    // Clears the scene and depth, then runs accumulation and resolve; returns the pixels.
    std::vector<unsigned char> frame(Luminumbra::Rendering::GlassOitPass& pass) {
        glBindFramebuffer(GL_FRAMEBUFFER, target.fbo);
        glDepthMask(GL_TRUE);
        glClearDepth(0.0);
        glClearColor(0.8f, 0.8f, 0.8f, 1);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        pass.execute_accum(ctx, input);
        pass.execute_resolve(ctx, input);
        return ReadTarget(target);
    }
};

TEST(PassContext, KitMapsAreRequiredOnlyWhenDeclared) {
    using namespace Luminumbra::Rendering;
    namespace A = Luminumbra::Authoring;
    const auto source = std::filesystem::path(KIT_FIXTURE_DIR) / "materials" / "lamp.lmesh";
    Luminumbra::TestSupport::ScopedTempFile isolated("kit-lamp-", ".lmesh");
    const auto& path = isolated.Path();
    ASSERT_TRUE(std::filesystem::copy_file(source, path));
    EXPECT_EQ(MeshLoader::Read(path.string()), nullptr);

    // The same geometry and material in an earlier LMS4 file are self-contained.
    constexpr auto geometry =
        sizeof(A::LMeshHeader) + 3 * sizeof(Vertex) + 3 * sizeof(std::uint32_t);
    ASSERT_EQ(std::filesystem::file_size(path),
              geometry + sizeof(A::LMeshMaterial) + sizeof(A::LMeshMaps));
    std::filesystem::resize_file(path, geometry + sizeof(A::LMeshMaterial));
    const auto legacy = MeshLoader::Read(path.string());
    ASSERT_NE(legacy, nullptr);
    EXPECT_EQ(legacy->material.emissive, (std::array<float, 3>{1.f, .5f, 1.f}));
    EXPECT_FLOAT_EQ(legacy->material.emission_intensity, 6.f);
    EXPECT_FALSE(legacy->maps.emission.texture);
}

TEST(PassContext, GeneratedKitLodUsesBaseEmissionMapAndBudgetsAllMips) {
    using namespace Luminumbra::Rendering;
    const auto path = std::filesystem::path(KIT_FIXTURE_DIR) / "materials" / "lamp.lod4.lmesh";
    const auto payload = MeshLoader::Read(path.string());
    ASSERT_NE(payload, nullptr);
    EXPECT_FLOAT_EQ(payload->material.emission_intensity, 6.f);
    EXPECT_FALSE(payload->maps.base.texture);
    const auto& mask = payload->maps.emission.texture;
    ASSERT_TRUE(mask);
    EXPECT_EQ(mask->encoding, StaticEncoding::Srgb);
    ASSERT_EQ(mask->mips.size(), 3u);
    EXPECT_EQ(payload->upload_bytes(),
              3 * sizeof(Vertex) + 3 * sizeof(std::uint32_t) + 4 * (4 * 4 + 2 * 2 + 1));
}

TEST(PassContext, CompiledKitMapsDriveHdrCutoutAndGlassAccumulation) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    namespace SH = Luminumbra::Client::ScenarioHarness;
    namespace C = Luminumbra::Components;
    namespace A = Luminumbra::Authoring;
    // Use an HDR destination target matching the production lit_scene format so
    // >1.0 glass emission is not clamped to 1.0 before fixed-point blending.
    GlassPrewarmScene scene(GL_RGBA16F);
    constexpr int side = GlassPrewarmScene::extent;
    constexpr int mid = side / 2;
    scene.input.glass_items = nullptr;
    scene.input.pane = {};
    auto& resources = scene.fixture_resources;
    GBufferPass geometry;
    GlassOitPass glass;
    geometry.init_geometry_shader(LUMINUMBRA_SOURCE_ROOT);
    geometry.init_instanced_static_mesh(LUMINUMBRA_SOURCE_ROOT);
    geometry.init_gbuffer(resources, side, side);
    entt::registry entities;
    const auto entity = entities.create();
    entities.emplace<C::StaticMeshComponent>(entity).meshPath = "fixture.lmesh";
    entities.emplace<C::TransformComponent>(entity).position = {-.25f, -.25f, 0};
    glm::vec4 planes[6];
    std::fill_n(planes, 6, glm::vec4(0, 0, 0, 1));
    SH::IsolationConfig isolation;
    isolation.layer_mask = SH::IsolationLayer::Terrain;
    RenderContext ctx = scene.ctx;
    ctx.registry = &resources;
    ctx.isolation = &isolation;
    ctx.frustum_planes = planes;
    GBufferPassInput input;
    input.root_path = LUMINUMBRA_SOURCE_ROOT;
    input.submit_terrain_chunks = [](const glm::vec4(&)[6]) {
        return TerrainSubmitStats{};
    };
    const auto draw = [&](const char* file, A::LMeshAlphaMode mode) {
        const auto path = std::filesystem::path(KIT_FIXTURE_DIR) / "materials" / file;
        auto mesh = MeshLoader::Load(path.string());
        if (!mesh) {
            ADD_FAILURE() << path;
            return -1.f;
        }
        EXPECT_EQ(mesh->material.alpha_mode, mode);
        geometry.register_cached_mesh("fixture.lmesh", std::move(mesh));
        glClearColor(0, 0, 0, 0);
        const auto stats = geometry.execute_external(ctx, entities, input);
        EXPECT_EQ(stats.refusal, FarWorldRefusal::None);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, RenderProbe::Framebuffer(geometry.gbuffer()));
        float depth = 0;
        glReadPixels(mid, mid, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &depth);
        return depth;
    };

    // Linear emission before lighting. The green byte is sRGB mid-grey.
    ASSERT_GT(draw("lamp.lmesh", A::LMeshAlphaMode::Opaque), 0.f);
    ASSERT_NE(RenderProbe::Name(geometry.gbuffer(), geometry.gbuffer().authored()), 0u);
    std::array<float, 4> sample{};
    glReadBuffer(GL_COLOR_ATTACHMENT5);
    glReadPixels(mid, mid, 1, 1, GL_RGBA, GL_FLOAT, sample.data());
    EXPECT_NEAR(sample[0], 6.f, .15f);
    EXPECT_NEAR(sample[1], .648f, .08f);
    EXPECT_NEAR(sample[2], 0.f, .03f);
    EXPECT_FALSE(geometry.static_glass());

    // Alpha .625 clears the default cutoff but fails the authored .75 cutoff.
    EXPECT_FLOAT_EQ(draw("mask.lmesh", A::LMeshAlphaMode::Mask), 0.f);
    EXPECT_FALSE(geometry.static_glass());
    EXPECT_FLOAT_EQ(draw("glass.lmesh", A::LMeshAlphaMode::Blend), 0.f);
    scene.input.meshes = geometry.static_glass();
    const auto pixels = scene.frame(glass);
    ASSERT_TRUE(glass.accumulated());
    // Resolve samples the floating point accumulation target on unit zero.
    GLint accum = 0;
    glGetIntegeri_v(GL_TEXTURE_BINDING_2D, 0, &accum);
    ASSERT_GT(accum, 0);
    glGetTextureSubImage(static_cast<GLuint>(accum),
                         0,
                         mid,
                         mid,
                         0,
                         1,
                         1,
                         1,
                         GL_RGBA,
                         GL_FLOAT,
                         static_cast<GLsizei>(sizeof(sample)),
                         sample.data());
    EXPECT_GT(sample[3], 0.f);
    EXPECT_GT(sample[1], sample[2]);
    // The base factor and map each halve coverage. Three quarters of the
    // opaque red survives, and only the green emission passes the mask.
    constexpr std::size_t center = (side * mid + mid) * 4;
    EXPECT_NEAR(pixels[center], 154, 6);
    EXPECT_NEAR(pixels[center + 1], 237, 6);
    EXPECT_NEAR(pixels[center + 2], 205, 6);
    EXPECT_NEAR(pixels.front(), 204, 1);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glass.destroy();
    geometry.destroy_instanced_static_mesh();
    geometry.destroy_gbuffer(resources);
}

TEST(PassContext, RuntimeMeshGlassFiltersAndAttenuatesTheOpaqueSnapshot) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    namespace SH = Luminumbra::Client::ScenarioHarness;
    namespace C = Luminumbra::Components;
    namespace A = Luminumbra::Authoring;
    GlassPrewarmScene scene;
    constexpr int side = GlassPrewarmScene::extent;
    scene.input.glass_items = nullptr;
    scene.input.pane = {};
    std::vector<float> stripes(side * side * 4, 1.f);
    for (std::size_t pixel = 0; pixel < stripes.size() / 4; ++pixel) {
        const float light = pixel % 8 < 4 ? .9f : .1f;
        std::fill_n(stripes.data() + pixel * 4, 3, light);
    }
    glTextureSubImage2D(scene.opaque, 0, 0, 0, side, side, GL_RGBA, GL_FLOAT, stripes.data());

    auto& resources = scene.fixture_resources;
    GBufferPass geometry;
    GlassOitPass glass;
    geometry.init_geometry_shader(LUMINUMBRA_SOURCE_ROOT);
    geometry.init_instanced_static_mesh(LUMINUMBRA_SOURCE_ROOT);
    geometry.init_gbuffer(resources, side, side);
    entt::registry entities;
    const auto entity = entities.create();
    entities.emplace<C::StaticMeshComponent>(entity).meshPath = "window.lmesh";
    entities.emplace<C::TransformComponent>(entity).rotation =
        glm::angleAxis(glm::radians(30.f), glm::vec3(0, 1, 0));
    MeshPayload payload;
    payload.vertices = {{{-1, -1, 0}, {0, 0, 1}, {0, 0}},
                        {{1, -1, 0}, {0, 0, 1}, {1, 0}},
                        {{1, 1, 0}, {0, 0, 1}, {1, 1}},
                        {{-1, 1, 0}, {0, 0, 1}, {0, 1}}};
    payload.indices = {0, 1, 2, 0, 2, 3};
    payload.boundingSphere = {0, 0, 0, 1.5f};
    payload.material.alpha_mode = A::LMeshAlphaMode::Blend;
    payload.glass.transmission = 1;
    payload.glass.roughness = 0;
    payload.glass.ior = 1;
    payload.glass.thickness = .5f;
    auto mesh = MeshLoader::Adopt(payload);
    ASSERT_NE(mesh, nullptr);
    auto& optics = mesh->glass;
    geometry.register_cached_mesh("window.lmesh", std::move(mesh));

    glm::vec4 planes[6];
    std::fill_n(planes, 6, glm::vec4(0, 0, 0, 1));
    SH::IsolationConfig isolation;
    isolation.layer_mask = SH::IsolationLayer::Terrain;
    RenderContext ctx = scene.ctx;
    ctx.registry = &resources;
    ctx.isolation = &isolation;
    ctx.frustum_planes = planes;
    GBufferPassInput input;
    input.root_path = LUMINUMBRA_SOURCE_ROOT;
    input.submit_terrain_chunks = [](const glm::vec4(&)[6]) {
        return TerrainSubmitStats{};
    };
    const auto render = [&] {
        const auto stats = geometry.execute_external(ctx, entities, input);
        EXPECT_EQ(stats.refusal, FarWorldRefusal::None);
        float depth = 1;
        glBindFramebuffer(GL_READ_FRAMEBUFFER, RenderProbe::Framebuffer(geometry.gbuffer()));
        glReadPixels(side / 2, side / 2, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &depth);
        EXPECT_FLOAT_EQ(depth, 0.f);
        scene.input.meshes = geometry.static_glass();
        const auto pixels = scene.frame(glass);
        EXPECT_TRUE(glass.accumulated());
        EXPECT_EQ(stats.model_detail.visible_instances(), 0u);
        EXPECT_EQ(geometry.glass_detail().lod_histogram.front(), 1u);
        EXPECT_EQ(geometry.glass_detail().submitted_triangles, 2u);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        return pixels;
    };
    const auto sample = [](const auto& pixels, std::size_t x, std::size_t channel = 0) {
        return static_cast<int>(pixels[(side * (side / 2) + x) * 4 + channel]);
    };
    const auto energy = [&](const auto& pixels) {
        int sum = 0;
        for (std::size_t x = 16; x < 48; ++x) {
            const int delta = sample(pixels, x) - sample(pixels, x - 1);
            sum += delta * delta;
        }
        return sum;
    };
    const auto clear = render();
    optics.roughness = .95f;
    const auto frosted = render();
    EXPECT_GT(energy(clear), 250000);
    EXPECT_LT(energy(frosted), energy(clear) / 2);

    // The rotated normal gives two and four pixels of displacement on this chart.
    optics.roughness = 0;
    optics.ior = 4.f / 3.f;
    const auto shifted = render();
    EXPECT_NEAR(sample(shifted, 33), sample(clear, 35), 10);
    EXPECT_NEAR(sample(shifted, 34), sample(clear, 36), 10);
    optics.ior = 2;
    const auto refracted = render();
    EXPECT_GT(sample(clear, 33) - sample(refracted, 33), 150);
    EXPECT_GT(sample(refracted, 37) - sample(clear, 37), 150);

    optics.ior = 1;
    optics.transmission = .25f;
    const auto partial = render();
    EXPECT_LT(sample(partial, 33), sample(clear, 33) - 80);
    EXPECT_GT(sample(partial, 37), sample(clear, 37) + 30);

    optics.transmission = 1;
    optics.attenuation_color = {.5f, 1, 1};
    optics.attenuation_distance = .5f;
    const auto thin = render();
    optics.thickness = 1;
    const auto thick = render();
    EXPECT_NEAR(sample(thin, 33), sample(clear, 33) * .5, 2);
    EXPECT_NEAR(sample(thick, 33), sample(clear, 33) * .25, 2);
    EXPECT_NEAR(sample(thick, 33, 2), sample(clear, 33, 2), 2);
    optics.attenuation_distance = 0;
    EXPECT_EQ(render(), clear);

    // Mirroring changes winding. Doubling the normal scale doubles the optical path.
    entities.patch<C::TransformComponent>(entity,
                                          [](auto& transform) { transform.scale = {-1, 1, 2}; });
    optics.thickness = .5f;
    optics.attenuation_distance = .5f;
    const auto scaled = render();
    EXPECT_NEAR(sample(scaled, 33), sample(thick, 33), 2);
    EXPECT_NEAR(sample(scaled, 33, 2), sample(thick, 33, 2), 2);

    isolation.layer_mask = 0;
    geometry.execute_external(ctx, entities, input);
    EXPECT_FALSE(geometry.static_glass());
    EXPECT_EQ(geometry.glass_detail().visible_instances(), 0u);
    glass.destroy();
    geometry.destroy_instanced_static_mesh();
    geometry.destroy_gbuffer(resources);
}

TEST(PassContext, GlassPrewarmBuildsOnlyShadersAndFirstFrameReusesThemWithIdenticalPixels) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    GlassPrewarmScene scene;
    std::vector<unsigned char> lazy_pixels;
    {
        // Reference: the lazy first-glass-frame path with no prewarm.
        GlassOitPass lazy;
        ProgramCreations creations;
        EXPECT_EQ(creations.count, 0);
        lazy_pixels = scene.frame(lazy);
        EXPECT_EQ(creations.count, 2);
        EXPECT_TRUE(lazy.has_targets());
        lazy.destroy();
    }
    ASSERT_EQ(glGetError(), GL_NO_ERROR);

    GlassOitPass pass;
    {
        ProgramCreations creations;
        ASSERT_TRUE(pass.prewarm(scene.ctx, scene.input.root_path));
        EXPECT_EQ(creations.count, 2);
        ASSERT_NE(pass.accum_shader(), nullptr);
        ASSERT_NE(pass.resolve_shader(), nullptr);
        EXPECT_TRUE(pass.accum_shader()->IsValid());
        EXPECT_TRUE(pass.resolve_shader()->IsValid());
        // Only the shaders: the targets borrow the lighting depth and stay lazy.
        EXPECT_FALSE(pass.has_targets());
        const Shader* accum = pass.accum_shader().get();
        const Shader* resolve = pass.resolve_shader().get();

        // A second prewarm is a no-op.
        ASSERT_TRUE(pass.prewarm(scene.ctx, scene.input.root_path));
        EXPECT_EQ(creations.count, 2);
        EXPECT_EQ(pass.accum_shader().get(), accum);
        EXPECT_EQ(pass.resolve_shader().get(), resolve);

        // The first glass frame builds no program, creates the targets and renders
        // exactly what the lazy path rendered.
        const auto pixels = scene.frame(pass);
        EXPECT_EQ(creations.count, 2);
        EXPECT_EQ(pass.accum_shader().get(), accum);
        EXPECT_EQ(pass.resolve_shader().get(), resolve);
        EXPECT_TRUE(pass.has_targets());
        EXPECT_EQ(pixels, lazy_pixels);
        constexpr auto half = static_cast<std::size_t>(GlassPrewarmScene::extent / 2);
        const std::size_t center =
            (half * static_cast<std::size_t>(GlassPrewarmScene::extent) + half) * 4;
        EXPECT_LT(pixels[center], 100) << "the pane must tint the lit scene";

        // Later frames neither rebuild nor change the result.
        EXPECT_EQ(scene.frame(pass), lazy_pixels);
        EXPECT_EQ(creations.count, 2);
    }
    pass.destroy();
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(PassContext, GlassPrewarmKeepsFrozenReplayAndLazyFallbackGates) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    GlassPrewarmScene scene;
    ProgramCreations creations;
    GlassOitPass pass;

    // Frozen replay never initializes, through prewarm or through the first frame.
    RenderContext frozen = scene.ctx;
    frozen.frozen_replay = true;
    EXPECT_FALSE(pass.prewarm(frozen, scene.input.root_path));
    pass.execute_accum(frozen, scene.input);
    EXPECT_EQ(creations.count, 0);
    EXPECT_EQ(pass.accum_shader(), nullptr);
    EXPECT_EQ(pass.resolve_shader(), nullptr);

    // Without prewarm the first glass frame still builds everything itself.
    scene.frame(pass);
    EXPECT_EQ(creations.count, 2);
    EXPECT_TRUE(pass.has_targets());

    // After destroy() a prewarmed pass in frozen replay builds no targets either.
    pass.destroy();
    ASSERT_TRUE(pass.prewarm(scene.ctx, scene.input.root_path));
    EXPECT_EQ(creations.count, 4);
    pass.execute_accum(frozen, scene.input);
    EXPECT_FALSE(pass.has_targets());
    EXPECT_EQ(creations.count, 4);

    // A prewarm with an unusable shader root leaves nothing half-built, and the lazy
    // path still reports the same failure on the first frame instead of drawing.
    pass.destroy();
    const std::filesystem::path missing = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "missing";
    EXPECT_FALSE(pass.prewarm(scene.ctx, missing));
    EXPECT_FALSE(pass.has_targets());
    GlassOitPassInput broken = scene.input;
    broken.root_path = missing;
    pass.destroy();
    pass.execute_accum(scene.ctx, broken);
    EXPECT_FALSE(pass.has_targets());
    pass.destroy();
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

// A one-pixel-high strike target: lighting FBO, depth sampler and quad for the overlay.
struct LightningPrewarmScene {
    static constexpr int width = 4;
    Luminumbra::Rendering::RenderResourceRegistry registry;
    Luminumbra::Rendering::LightningRenderState lightning;
    RenderContext ctx;
    GLuint quad_vao = 0;
    GLuint depth = 0;

    LightningPrewarmScene() {
        GLuint buffer = 0;
        glGenBuffers(1, &buffer);
        glGenVertexArrays(1, &quad_vao);
        glBindVertexArray(quad_vao);
        constexpr float quad[] = {-1, -1, 1, -1, -1, 1, 1, 1};
        glBindBuffer(GL_ARRAY_BUFFER, buffer);
        glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), nullptr);
        glBindVertexArray(0);
        depth = MakeFloatTexture(1, 1, {0, 0, 0, 0});
        lightning.active = true;
        lightning.pulse_intensity = 1.0f;
        // A strike on the first pixel so the flash visibly brightens it.
        lightning.flashes.entries[0] = {glm::vec2(-0.75f, 0.0f), 1.0f, true};
        lightning.flashes.count = 1;
        ctx.screen_width = static_cast<unsigned>(width);
        ctx.registry = &registry;
        ctx.screen_height = 1;
        ctx.lightning_state = &lightning;
        ctx.fullscreen.quad = RenderProbe::Quad(ctx, quad_vao);
        ctx.fullscreen.sampled_depth = RenderProbe::Texture(ctx, "gbuffer_depth", depth);
    }

    // Clears the lighting color, runs the overlay and reads the first pixel back.
    std::array<float, 4> strike(Luminumbra::Rendering::LightingPass& lighting) {
        glBindFramebuffer(GL_FRAMEBUFFER, RenderProbe::Framebuffer(lighting.lighting_fbo()));
        glViewport(0, 0, width, 1);
        glClearColor(0.25f, 0.25f, 0.25f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        lighting.execute_lightning_overlay(ctx);
        std::array<float, 4> pixel{};
        glBindFramebuffer(GL_FRAMEBUFFER, RenderProbe::Framebuffer(lighting.lighting_fbo()));
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glReadPixels(0, 0, 1, 1, GL_RGBA, GL_FLOAT, pixel.data());
        return pixel;
    }
};

TEST(PassContext, LightningPrewarmBuildsOverlayBeforeFirstStrikeAndMatchesLazyPixels) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    LightningPrewarmScene scene;
    std::array<float, 4> lazy_pixel{};
    {
        // Reference: the lazy first-strike path with no prewarm.
        LightingPass lazy;
        lazy.init_shader(LUMINUMBRA_SOURCE_ROOT);
        lazy.init_lighting_fbo(scene.registry, LightningPrewarmScene::width, 1);
        scene.ctx.fullscreen.scene = scene.registry.lit_scene();
        ProgramCreations creations;
        lazy_pixel = scene.strike(lazy);
        EXPECT_EQ(creations.count, 1);
        lazy.destroy_lighting_fbo(scene.registry);
    }
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    EXPECT_GT(lazy_pixel[0], 0.25f) << "the strike pulse must brighten the lit scene";

    LightingPass pass;
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    pass.init_lighting_fbo(scene.registry, LightningPrewarmScene::width, 1);
    scene.ctx.fullscreen.scene = scene.registry.lit_scene();
    {
        ProgramCreations creations;
        ASSERT_TRUE(pass.prewarm_lightning_overlay(scene.ctx));
        EXPECT_EQ(creations.count, 1);
        // A second prewarm keeps the program.
        ASSERT_TRUE(pass.prewarm_lightning_overlay(scene.ctx));
        EXPECT_EQ(creations.count, 1);
        // The first strike builds nothing and renders what the lazy path rendered.
        const auto pixel = scene.strike(pass);
        EXPECT_EQ(creations.count, 1);
        EXPECT_EQ(pixel, lazy_pixel);
        EXPECT_EQ(scene.strike(pass), lazy_pixel);
        EXPECT_EQ(creations.count, 1);
    }
    // Shader cleanup at shutdown drops the prewarmed overlay, and the next prewarm
    // builds it again.
    pass.reset_shader();
    EXPECT_EQ(pass.lightning_overlay_shader(), nullptr);
    {
        ProgramCreations creations;
        ASSERT_TRUE(pass.prewarm_lightning_overlay(scene.ctx));
        EXPECT_EQ(creations.count, 1);
    }
    pass.destroy_lighting_fbo(scene.registry);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(PassContext, LightningPrewarmKeepsFrozenReplayAndLazyFallbackGates) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    LightningPrewarmScene scene;
    ProgramCreations creations;

    // Without init_shader there is no shader root: prewarm builds nothing.
    LightingPass uninitialized;
    EXPECT_FALSE(uninitialized.prewarm_lightning_overlay(scene.ctx));
    EXPECT_EQ(creations.count, 0);

    LightingPass pass;
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    pass.init_lighting_fbo(scene.registry, LightningPrewarmScene::width, 1);
    scene.ctx.fullscreen.scene = scene.registry.lit_scene();
    const int after_init = creations.count;

    // Frozen replay never initializes, through prewarm or through a strike.
    RenderContext frozen = scene.ctx;
    frozen.frozen_replay = true;
    EXPECT_FALSE(pass.prewarm_lightning_overlay(frozen));
    pass.execute_lightning_overlay(frozen);
    EXPECT_EQ(creations.count, after_init);

    // With no strike active the prewarm still builds the program, and a quiet frame
    // creates nothing more.
    LightningRenderState quiet;
    RenderContext quiet_ctx = scene.ctx;
    quiet_ctx.lightning_state = &quiet;
    ASSERT_TRUE(pass.prewarm_lightning_overlay(quiet_ctx));
    EXPECT_EQ(creations.count, after_init + 1);
    pass.execute_lightning_overlay(quiet_ctx);
    EXPECT_EQ(creations.count, after_init + 1);

    // Without prewarm the first strike builds it itself.
    RenderResourceRegistry lazy_registry;
    LightingPass lazy;
    lazy.init_shader(LUMINUMBRA_SOURCE_ROOT);
    lazy.init_lighting_fbo(lazy_registry, LightningPrewarmScene::width, 1);
    const int before_lazy = creations.count;
    scene.strike(lazy);
    EXPECT_EQ(creations.count, before_lazy + 1);

    pass.destroy_lighting_fbo(scene.registry);
    lazy.destroy_lighting_fbo(lazy_registry);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

// A scratch shader root holding copies of the named shader sources, so a test can break
// a source, watch the pass fail, then restore it and reload. Removed on destruction.
class ScratchShaderRoot {
public:
    explicit ScratchShaderRoot(const std::vector<std::string>& files)
        : m_root(std::filesystem::temp_directory_path() /
                 ("lum-pass-shader-root-" +
                  std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
        std::filesystem::create_directories(m_root / "res/shaders");
        for (const std::string& file : files) {
            restore(file);
        }
    }
    ~ScratchShaderRoot() {
        std::error_code ec;
        std::filesystem::remove_all(m_root, ec);
    }
    ScratchShaderRoot(const ScratchShaderRoot&) = delete;
    ScratchShaderRoot& operator=(const ScratchShaderRoot&) = delete;

    const std::filesystem::path& path() const {
        return m_root;
    }
    std::string original(const std::string& file) const {
        std::ifstream in(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "res/shaders" / file,
                         std::ios::binary);
        std::ostringstream text;
        text << in.rdbuf();
        return text.str();
    }
    void write(const std::string& file, const std::string& text) const {
        std::ofstream out(m_root / "res/shaders" / file, std::ios::binary | std::ios::trunc);
        out << text;
    }
    void restore(const std::string& file) const {
        write(file, original(file));
    }
    void remove(const std::string& file) const {
        std::filesystem::remove(m_root / "res/shaders" / file);
    }

private:
    std::filesystem::path m_root;
};

// Lets a test build a deliberately broken shader. The fixture fails the test on any GL
// error message, so this swaps in a counting callback and restores the fixture's on exit.
class ExpectGlShaderErrors {
public:
    ExpectGlShaderErrors() {
        count() = 0;
        glDebugMessageCallback(Count, nullptr);
    }
    ~ExpectGlShaderErrors() {
        glDebugMessageCallback(Fail, nullptr);
    }
    ExpectGlShaderErrors(const ExpectGlShaderErrors&) = delete;
    ExpectGlShaderErrors& operator=(const ExpectGlShaderErrors&) = delete;

    int errors() const {
        return count();
    }

private:
    static int& count() {
        static int errors = 0;
        return errors;
    }
    static void GLAPIENTRY
    Count(GLenum, GLenum type, GLuint, GLenum, GLsizei, const GLchar*, const void*) {
        if (type == GL_DEBUG_TYPE_ERROR) {
            ++count();
        }
    }
    static void GLAPIENTRY
    Fail(GLenum, GLenum type, GLuint, GLenum, GLsizei, const GLchar* message, const void*) {
        if (type == GL_DEBUG_TYPE_ERROR) {
            ADD_FAILURE() << "GL debug error: " << message;
        }
    }
};

TEST(RhiMigration, ProbeGeneration) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    const ScopedEnv disable_cache("LUMINUMBRA_SHADER_CACHE", "0");
    const ScratchShaderRoot root({});
    const auto directory = root.path() / "res/shaders";
    const std::string vertex = "#version 450 core\nvoid main() { gl_Position = vec4(1); }\n";
    const std::string initial = R"(#version 450 core
uniform float gain;
layout(location = 0) out vec4 color;
void main() { color = vec4(gain); }
)";
    const std::string replacement = R"(#version 450 core
uniform float gain;
layout(location = 2) out vec4 highlight;
void main() { highlight = vec4(2.0 * gain); }
)";
    root.write("probe.vert", vertex);
    root.write("probe.frag", initial);
    Shader shader((directory / "probe.vert").string().c_str(),
                  (directory / "probe.frag").string().c_str());
    ASSERT_TRUE(shader.IsValid()) << shader.Diagnostic();

    const auto inspect =
        [&](const std::string& fragment, const char* output, GLint slot, float expected_gain) {
            const auto handle = shader.handle();
            const auto program = RenderProbe::Program(handle);
            ASSERT_NE(program, 0u);
            GLint active = 0;
            glGetIntegerv(GL_CURRENT_PROGRAM, &active);
            EXPECT_EQ(static_cast<GLuint>(active), program);
            EXPECT_EQ(RenderProbe::LinkedSource(handle, GL_VERTEX_SHADER), vertex);
            EXPECT_EQ(RenderProbe::LinkedSource(handle, GL_FRAGMENT_SHADER), fragment);
            const auto location = glGetUniformLocation(program, "gain");
            ASSERT_GE(location, 0);
            GLfloat gain = 0;
            glGetUniformfv(program, location, &gain);
            EXPECT_EQ(gain, expected_gain);
            GLint count = 0;
            glGetProgramInterfaceiv(program, GL_PROGRAM_OUTPUT, GL_ACTIVE_RESOURCES, &count);
            EXPECT_EQ(count, 1);
            EXPECT_EQ(glGetFragDataLocation(program, output), slot);
            const auto& outputs = shader.Reflected().outputs;
            ASSERT_EQ(outputs.size(), 1u);
            EXPECT_EQ(outputs.front().name, output);
            EXPECT_EQ(outputs.front().location, slot);
        };

    const Rhi::ProgramHandle old_handle = shader.handle();
    const auto generation = shader.ProgramGeneration();
    shader.use();
    shader.setFloat("gain", 0.25f);
    ASSERT_NO_FATAL_FAILURE(inspect(initial, "color", 0, 0.25f));

    root.write("probe.frag", replacement);
    ASSERT_TRUE(shader.Reload()) << shader.Diagnostic();
    const auto live_handle = shader.handle();
    ASSERT_NE(live_handle, old_handle);
    EXPECT_EQ(shader.ProgramGeneration(), generation + 1);
    EXPECT_EQ(RenderProbe::Program(old_handle), 0u);
    const auto live_name = RenderProbe::Program(live_handle);
    ASSERT_NE(live_name, 0u);
    shader.use();
    shader.setFloat("gain", 0.75f);
    ASSERT_NO_FATAL_FAILURE(inspect(replacement, "highlight", 2, 0.75f));

    root.write("probe.frag", "#version 450 core\n#error invalid replacement\n");
    {
        const ExpectGlShaderErrors expected;
        ASSERT_FALSE(shader.Reload());
    }
    ASSERT_EQ(shader.handle(), live_handle);
    EXPECT_EQ(shader.ProgramGeneration(), generation + 1);
    EXPECT_EQ(RenderProbe::Program(old_handle), 0u);
    ASSERT_EQ(RenderProbe::Program(live_handle), live_name);
    // Do not bind or rewrite the uniform before observing the failed reload.
    inspect(replacement, "highlight", 2, 0.75f);

    // Reuse the first registry slot. Neither earlier handle may follow it.
    root.write("probe.frag", initial);
    ASSERT_TRUE(shader.Reload()) << shader.Diagnostic();
    EXPECT_EQ(shader.ProgramGeneration(), generation + 2);
    EXPECT_EQ(RenderProbe::Program(old_handle), 0u);
    EXPECT_EQ(RenderProbe::Program(live_handle), 0u);
    shader.use();
    inspect(initial, "color", 0, 0.0f);
    glUseProgram(0);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(PassContext, LuminanceMeterPrewarmCompileFailureLeavesNoProgramAndCanRetry) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    LuminancePrewarmScene scene;
    ScratchShaderRoot root({"luminance_reduce.comp"});
    root.write("luminance_reduce.comp", "#version 450 core\ninvalid compute shader\n");
    LuminanceMeterPass pass;
    {
        ExpectGlShaderErrors expected;
        EXPECT_FALSE(pass.prewarm(scene.ctx, root.path()));
        EXPECT_FALSE(pass.program_ready());
        EXPECT_FALSE(pass.initialized());
    }
    ASSERT_TRUE(pass.execute(scene.ctx, LUMINUMBRA_SOURCE_ROOT));
    EXPECT_TRUE(pass.program_ready());
    EXPECT_TRUE(pass.initialized());
    pass.destroy();
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

const std::vector<std::string> kGlassShaderFiles = {"glass_oit.vert",
                                                    "glass_oit.frag",
                                                    "lod_fade.glsl",
                                                    "glass_motion.glsl",
                                                    "volumetric_lighting.vert",
                                                    "glass_oit_resolve.frag"};

// The accumulation fragment shader with u_opaqueScene declared as a cube sampler: it still
// compiles and links, but the pass adopts that sampler as a 2D texture, so layout
// validation rejects it.
std::string GlassAccumWithWrongSamplerType(const ScratchShaderRoot& root) {
    std::string text = root.original("glass_oit.frag");
    const auto replace = [&text](const std::string& from, const std::string& to) {
        const auto at = text.find(from);
        EXPECT_NE(at, std::string::npos) << from;
        if (at != std::string::npos) {
            text.replace(at, from.size(), to);
        }
    };
    replace("uniform sampler2D u_opaqueScene;", "uniform samplerCube u_opaqueScene;");
    replace("texture(u_opaqueScene, clamp(uv + offset, vec2(0.001), vec2(0.999)))",
            "texture(u_opaqueScene, vec3(clamp(uv + offset, vec2(0.001), vec2(0.999)), 0.0))");
    return text;
}

// The lightning overlay fragment shader with u_scene declared as a cube sampler: it still
// compiles and links, but the pass adopts that sampler as a 2D texture, so layout
// validation rejects it.
std::string LightningOverlayWithWrongSamplerType(const ScratchShaderRoot& root) {
    std::string text = root.original("lightning_overlay.frag");
    const auto replace = [&text](const std::string& from, const std::string& to) {
        const auto at = text.find(from);
        EXPECT_NE(at, std::string::npos) << from;
        if (at != std::string::npos) {
            text.replace(at, from.size(), to);
        }
    };
    replace("uniform sampler2D u_scene;", "uniform samplerCube u_scene;");
    replace("texture(u_scene, TexCoords).rgb", "texture(u_scene, vec3(TexCoords, 0.0)).rgb");
    return text;
}

TEST(PassContext, GlassFailedFirstBuildAllocatesTargetsAndRendersAfterReload) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    GlassPrewarmScene scene;
    std::vector<unsigned char> reference;
    {
        GlassOitPass lazy;
        reference = scene.frame(lazy);
        lazy.destroy();
    }
    ASSERT_EQ(glGetError(), GL_NO_ERROR);

    ScratchShaderRoot root(kGlassShaderFiles);
    root.write("glass_oit.frag", "this is not GLSL\n");
    scene.input.root_path = root.path();
    GlassOitPass pass;
    {
        const ExpectGlShaderErrors expected;
        EXPECT_FALSE(pass.prewarm(scene.ctx, root.path()));
        EXPECT_GT(expected.errors(), 0);
    }
    ASSERT_NE(pass.accum_shader(), nullptr);
    ASSERT_NE(pass.resolve_shader(), nullptr);
    EXPECT_FALSE(pass.accum_shader()->IsValid());
    EXPECT_TRUE(pass.resolve_shader()->IsValid());

    // The failed first build draws nothing and allocates no targets.
    const auto empty = scene.frame(pass);
    EXPECT_FALSE(pass.has_targets());
    EXPECT_NE(empty, reference);

    // A fix that breaks the pass-adopted layout is rolled back, not adopted unchecked.
    root.write("glass_oit.frag", GlassAccumWithWrongSamplerType(root));
    EXPECT_FALSE(pass.accum_shader()->Reload());
    EXPECT_FALSE(pass.accum_shader()->IsValid());
    EXPECT_FALSE(pass.has_targets());

    // Correcting the source and reloading restores the shader, and the next glass frame
    // allocates the targets and renders what a clean pass renders.
    root.restore("glass_oit.frag");
    EXPECT_TRUE(pass.accum_shader()->Reload());
    EXPECT_TRUE(pass.accum_shader()->IsValid());
    EXPECT_FALSE(pass.has_targets());
    const auto pixels = scene.frame(pass);
    EXPECT_TRUE(pass.has_targets());
    EXPECT_EQ(pixels, reference);
    EXPECT_NE(pixels, empty);
    pass.destroy();
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(PassContext, GlassLayoutRejectedShaderIsRebuiltIndependentlyOfItsSibling) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    GlassPrewarmScene scene;
    std::vector<unsigned char> reference;
    {
        GlassOitPass lazy;
        reference = scene.frame(lazy);
        lazy.destroy();
    }
    ASSERT_EQ(glGetError(), GL_NO_ERROR);

    ScratchShaderRoot root(kGlassShaderFiles);
    scene.input.root_path = root.path();
    RenderContext frozen = scene.ctx;
    frozen.frozen_replay = true;

    // A pass that never attempted its shaders stays lazy on reload.
    {
        GlassOitPass untouched;
        ProgramCreations creations;
        EXPECT_FALSE(untouched.reload_missing_shaders(scene.ctx, root.path()));
        EXPECT_EQ(creations.count, 0);
        EXPECT_EQ(untouched.accum_shader(), nullptr);
    }

    root.write("glass_oit.frag", GlassAccumWithWrongSamplerType(root));
    GlassOitPass pass;
    ProgramCreations creations;
    EXPECT_FALSE(pass.prewarm(scene.ctx, root.path()));
    EXPECT_EQ(creations.count, 2);
    // Layout validation deleted the accumulation program; its sibling survives.
    EXPECT_EQ(pass.accum_shader(), nullptr);
    ASSERT_NE(pass.resolve_shader(), nullptr);
    const Shader* resolve = pass.resolve_shader().get();
    // The rejection stays visible after the program is gone, for the reload report and
    // shader health; the surviving sibling reports none.
    EXPECT_NE(pass.accum_rejection().find("layout rejected"), std::string::npos);
    EXPECT_TRUE(pass.resolve_rejection().empty());

    // The attempt is latched: glass frames neither recompile nor allocate targets.
    scene.frame(pass);
    scene.frame(pass);
    EXPECT_EQ(creations.count, 2);
    EXPECT_FALSE(pass.has_targets());

    // Frozen replay never rebuilds; a reload with the source still broken rebuilds only
    // the missing program and rejects it again.
    EXPECT_FALSE(pass.reload_missing_shaders(frozen, root.path()));
    EXPECT_EQ(creations.count, 2);
    EXPECT_FALSE(pass.reload_missing_shaders(scene.ctx, root.path()));
    EXPECT_EQ(creations.count, 3);
    EXPECT_EQ(pass.accum_shader(), nullptr);
    EXPECT_NE(pass.accum_rejection().find("layout rejected"), std::string::npos);
    EXPECT_EQ(pass.resolve_shader().get(), resolve);

    // After the source is corrected, the reload restores glass without touching the
    // surviving program, and the next frame renders it.
    root.restore("glass_oit.frag");
    EXPECT_TRUE(pass.reload_missing_shaders(scene.ctx, root.path()));
    EXPECT_EQ(creations.count, 4);
    ASSERT_NE(pass.accum_shader(), nullptr);
    EXPECT_TRUE(pass.accum_shader()->IsValid());
    EXPECT_TRUE(pass.accum_rejection().empty());
    EXPECT_EQ(pass.resolve_shader().get(), resolve);
    EXPECT_EQ(scene.frame(pass), reference);
    EXPECT_TRUE(pass.has_targets());
    EXPECT_EQ(creations.count, 4);

    // With nothing missing the reload builds nothing.
    EXPECT_TRUE(pass.reload_missing_shaders(scene.ctx, root.path()));
    EXPECT_EQ(creations.count, 4);
    pass.destroy();
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(PassContext, GlassTargetRebuildKeepsPrewarmedShadersAndPixels) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    GlassPrewarmScene scene;
    GlassOitPass pass;
    ProgramCreations creations;
    ASSERT_TRUE(pass.prewarm(scene.ctx, scene.input.root_path));
    EXPECT_EQ(creations.count, 2);
    const Shader* accum = pass.accum_shader().get();
    const Shader* resolve = pass.resolve_shader().get();
    const auto before = scene.frame(pass);
    ASSERT_TRUE(pass.has_targets());

    // A resize or render-scale change releases only the targets: no shader is destroyed or
    // compiled, and the next glass frame recreates the targets and draws the same image.
    pass.destroy_targets();
    EXPECT_FALSE(pass.has_targets());
    EXPECT_EQ(pass.accum_shader().get(), accum);
    EXPECT_EQ(pass.resolve_shader().get(), resolve);
    EXPECT_TRUE(pass.accum_shader()->IsValid());
    EXPECT_TRUE(pass.resolve_shader()->IsValid());
    EXPECT_EQ(scene.frame(pass), before);
    EXPECT_TRUE(pass.has_targets());
    EXPECT_EQ(creations.count, 2);

    // Frozen replay still never builds targets after the shaders survive a rebuild.
    pass.destroy_targets();
    RenderContext frozen = scene.ctx;
    frozen.frozen_replay = true;
    pass.execute_accum(frozen, scene.input);
    EXPECT_FALSE(pass.has_targets());
    EXPECT_EQ(creations.count, 2);

    // destroy() still releases the shaders as well.
    pass.destroy();
    EXPECT_EQ(pass.accum_shader(), nullptr);
    EXPECT_EQ(pass.resolve_shader(), nullptr);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(PassContext, LightningFailedBuildStaysReloadableAndRendersAfterReload) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    LightningPrewarmScene scene;
    std::array<float, 4> reference{};
    {
        LightingPass clean;
        clean.init_shader(LUMINUMBRA_SOURCE_ROOT);
        clean.init_lighting_fbo(scene.registry, LightningPrewarmScene::width, 1);
        scene.ctx.fullscreen.scene = scene.registry.lit_scene();
        reference = scene.strike(clean);
        clean.destroy_lighting_fbo(scene.registry);
    }
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    ASSERT_GT(reference[0], 0.25f) << "the strike pulse must brighten the lit scene";

    ScratchShaderRoot root({"lightning_overlay.vert", "lightning_overlay.frag"});
    // The compile failure and the file-read failure both leave an invalid overlay program.
    for (const bool unreadable : {false, true}) {
        SCOPED_TRACE(unreadable ? "source file missing" : "source does not compile");
        if (unreadable) {
            root.remove("lightning_overlay.frag");
        } else {
            root.write("lightning_overlay.frag", "this is not GLSL\n");
        }
        LightingPass pass;
        pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
        pass.m_root_path = root.path();
        pass.init_lighting_fbo(scene.registry, LightningPrewarmScene::width, 1);
        scene.ctx.fullscreen.scene = scene.registry.lit_scene();
        const ExpectGlShaderErrors expected;
        EXPECT_FALSE(pass.prewarm_lightning_overlay(scene.ctx));
        if (!unreadable) {
            EXPECT_GT(expected.errors(), 0);
        }
        // The failed program stays exposed (so the shader roster enumerates it) and the
        // strike draws nothing.
        ASSERT_NE(pass.lightning_overlay_shader(), nullptr);
        EXPECT_FALSE(pass.lightning_overlay_shader()->IsValid());
        EXPECT_FLOAT_EQ(scene.strike(pass)[0], 0.25f);

        // The failure is latched, not retried on every strike: a corrected source alone
        // changes nothing until the enumerated shader is reloaded.
        root.restore("lightning_overlay.frag");
        EXPECT_FLOAT_EQ(scene.strike(pass)[0], 0.25f);
        EXPECT_TRUE(pass.lightning_overlay_shader()->Reload());
        EXPECT_TRUE(pass.lightning_overlay_shader()->IsValid());
        EXPECT_EQ(scene.strike(pass), reference);
        pass.destroy_lighting_fbo(scene.registry);
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(PassContext, LightningLayoutRejectionIsLatchedUntilExplicitReload) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    LightningPrewarmScene scene;
    std::array<float, 4> reference{};
    {
        LightingPass clean;
        clean.init_shader(LUMINUMBRA_SOURCE_ROOT);
        clean.init_lighting_fbo(scene.registry, LightningPrewarmScene::width, 1);
        scene.ctx.fullscreen.scene = scene.registry.lit_scene();
        reference = scene.strike(clean);
        clean.destroy_lighting_fbo(scene.registry);
    }
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    ASSERT_GT(reference[0], 0.25f);
    RenderContext frozen = scene.ctx;
    frozen.frozen_replay = true;

    ScratchShaderRoot root({"lightning_overlay.vert", "lightning_overlay.frag"});
    root.write("lightning_overlay.frag", LightningOverlayWithWrongSamplerType(root));
    LightingPass pass;
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    pass.m_root_path = root.path();
    pass.init_lighting_fbo(scene.registry, LightningPrewarmScene::width, 1);
    scene.ctx.fullscreen.scene = scene.registry.lit_scene();

    // A reload before any build attempt stays lazy.
    {
        ProgramCreations untouched;
        EXPECT_TRUE(pass.reload_rejected_lightning_overlay(scene.ctx));
        EXPECT_EQ(untouched.count, 0);
        EXPECT_EQ(pass.lightning_overlay_shader(), nullptr);
    }

    ProgramCreations creations;
    // The first strike builds the program once; validation rejects and deletes it, and
    // the rejected program never draws.
    EXPECT_FLOAT_EQ(scene.strike(pass)[0], 0.25f);
    EXPECT_EQ(creations.count, 1);
    EXPECT_EQ(pass.lightning_overlay_shader(), nullptr);
    EXPECT_NE(pass.lightning_overlay_rejection().find("layout rejected"), std::string::npos);

    // Active strike frames and prewarm do not rebuild a latched rejection.
    for (int frame = 0; frame < 5; ++frame) {
        EXPECT_FLOAT_EQ(scene.strike(pass)[0], 0.25f);
    }
    EXPECT_FALSE(pass.prewarm_lightning_overlay(scene.ctx));
    EXPECT_EQ(creations.count, 1);

    // Frozen replay never reloads; an explicit reload with the source still broken builds
    // once, rejects again, and re-latches.
    EXPECT_FALSE(pass.reload_rejected_lightning_overlay(frozen));
    EXPECT_EQ(creations.count, 1);
    EXPECT_FALSE(pass.reload_rejected_lightning_overlay(scene.ctx));
    EXPECT_EQ(creations.count, 2);
    EXPECT_FALSE(pass.lightning_overlay_rejection().empty());
    for (int frame = 0; frame < 5; ++frame) {
        EXPECT_FLOAT_EQ(scene.strike(pass)[0], 0.25f);
    }
    EXPECT_EQ(creations.count, 2);

    // After the source is corrected the next strike alone changes nothing; the explicit
    // reload clears the latch and the overlay draws.
    root.restore("lightning_overlay.frag");
    EXPECT_FLOAT_EQ(scene.strike(pass)[0], 0.25f);
    EXPECT_EQ(creations.count, 2);
    EXPECT_TRUE(pass.reload_rejected_lightning_overlay(scene.ctx));
    EXPECT_EQ(creations.count, 3);
    EXPECT_TRUE(pass.lightning_overlay_rejection().empty());
    ASSERT_NE(pass.lightning_overlay_shader(), nullptr);
    EXPECT_TRUE(pass.lightning_overlay_shader()->IsValid());
    EXPECT_EQ(scene.strike(pass), reference);
    EXPECT_EQ(creations.count, 3);

    // reset_shader (shutdown) clears a latch too, so a later prewarm builds afresh.
    root.write("lightning_overlay.frag", LightningOverlayWithWrongSamplerType(root));
    pass.reset_shader();
    EXPECT_FALSE(pass.prewarm_lightning_overlay(scene.ctx));
    EXPECT_EQ(creations.count, 4);
    EXPECT_FALSE(pass.lightning_overlay_rejection().empty());
    pass.reset_shader();
    EXPECT_TRUE(pass.lightning_overlay_rejection().empty());
    EXPECT_EQ(pass.lightning_overlay_shader(), nullptr);
    root.restore("lightning_overlay.frag");
    EXPECT_TRUE(pass.prewarm_lightning_overlay(scene.ctx));
    EXPECT_EQ(creations.count, 5);
    EXPECT_EQ(scene.strike(pass), reference);
    pass.destroy_lighting_fbo(scene.registry);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(PassContext, GlassDestroyClearsLayoutRejection) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    GlassPrewarmScene scene;
    ScratchShaderRoot root(kGlassShaderFiles);
    root.write("glass_oit.frag", GlassAccumWithWrongSamplerType(root));
    GlassOitPass pass;
    EXPECT_FALSE(pass.prewarm(scene.ctx, root.path()));
    EXPECT_FALSE(pass.accum_rejection().empty());
    pass.destroy();
    EXPECT_TRUE(pass.accum_rejection().empty());
    EXPECT_TRUE(pass.resolve_rejection().empty());
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(PassContext, ReloadReportCountsRejectedShadersSeparatelyFromKept) {
    Luminumbra::Rendering::RenderPipeline::ShaderReloadReport report;
    report.add_failure("x", "layout rejected: y");
    EXPECT_EQ(report.attempted, 1);
    EXPECT_EQ(report.rejected, 1);
    EXPECT_EQ(report.kept, 0);
    EXPECT_EQ(report.reloaded, 0);
    ASSERT_EQ(report.failures.size(), 1u);
    EXPECT_EQ(report.failures.front(), "x: layout rejected: y");
}

TEST(PassContext, ReloadReportAndHealthShowLayoutRejectedShaders) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    ScopedEnv pinned_scale("LUMIN_RENDER_SCALE", "1.0");
    RenderPipeline pipeline;
    ASSERT_TRUE(pipeline.startup(64, 48, LUMINUMBRA_SOURCE_ROOT));
    const auto rejected_health = [&pipeline](const std::string& name) {
        for (const auto& entry : pipeline.get_shader_health()) {
            if (entry.name == name && !entry.ok) {
                return entry.diagnostic;
            }
        }
        return std::string();
    };
    const auto has_failure = [](const RenderPipeline::ShaderReloadReport& report,
                                const std::string& name) {
        for (const std::string& failure : report.failures) {
            if (failure.rfind(name + ": layout rejected", 0) == 0) {
                return true;
            }
        }
        return false;
    };

    // Break both programs' sampler layouts and rebuild them from the scratch root.
    std::vector<std::string> files = kGlassShaderFiles;
    files.push_back("lightning_overlay.vert");
    files.push_back("lightning_overlay.frag");
    ScratchShaderRoot root(files);
    root.write("glass_oit.frag", GlassAccumWithWrongSamplerType(root));
    root.write("lightning_overlay.frag", LightningOverlayWithWrongSamplerType(root));
    ShaderRosterTestPeer::glass(pipeline).destroy();
    ShaderRosterTestPeer::lighting(pipeline).reset_shader();
    ShaderRosterTestPeer::lighting(pipeline).m_root_path = root.path();
    ShaderRosterTestPeer::set_root(pipeline, root.path());
    pipeline.prewarm_lazy_programs();

    // Shader health lists each rejected program as not ok with the reason, even though
    // the deleted program is gone from the roster.
    EXPECT_NE(rejected_health("glass_oit").find("layout rejected"), std::string::npos);
    EXPECT_NE(rejected_health("lightning_overlay").find("layout rejected"), std::string::npos);

    // A reload that still rejects them reports each failure instead of looking clean.
    const RenderPipeline::ShaderReloadReport broken = pipeline.reload_all_shaders();
    EXPECT_TRUE(has_failure(broken, "glass_oit"));
    EXPECT_TRUE(has_failure(broken, "lightning_overlay"));
    EXPECT_GE(broken.rejected, 2);

    // Once the sources are corrected the reload recovers both and health clears.
    root.restore("glass_oit.frag");
    root.restore("lightning_overlay.frag");
    const RenderPipeline::ShaderReloadReport fixed = pipeline.reload_all_shaders();
    EXPECT_EQ(fixed.rejected, 0);
    EXPECT_FALSE(has_failure(fixed, "glass_oit"));
    EXPECT_FALSE(has_failure(fixed, "lightning_overlay"));
    EXPECT_TRUE(rejected_health("glass_oit").empty());
    EXPECT_TRUE(rejected_health("lightning_overlay").empty());

    // Shutdown drops a rejection along with the programs.
    root.write("glass_oit.frag", GlassAccumWithWrongSamplerType(root));
    ShaderRosterTestPeer::glass(pipeline).destroy();
    pipeline.prewarm_lazy_programs();
    ASSERT_FALSE(rejected_health("glass_oit").empty());
    pipeline.shutdown();
    EXPECT_TRUE(rejected_health("glass_oit").empty());
}

struct HistoryStorageExtent {
    Luminumbra::u32 width, height;
    float scale;
    Luminumbra::u32 render_width, render_height, redefinitions;
};

std::array<GLuint, 6> HistoryResourceIds(const Luminumbra::Rendering::RenderPipeline& pipeline) {
    std::array<GLuint, 6> ids{};
    for (const auto& record : pipeline.allocation_ledger()) {
        if (record.name == "gbuffer_motion") {
            ids[0] = record.gl_id;
        } else if (record.name == "taau_history_0") {
            ids[1] = record.gl_id;
        } else if (record.name == "taau_history_1") {
            ids[2] = record.gl_id;
        } else if (record.name == "palette_history") {
            ids[3] = record.gl_id;
        } else if (record.name == "taau_depth_0") {
            ids[4] = record.gl_id;
        } else if (record.name == "taau_depth_1") {
            ids[5] = record.gl_id;
        }
    }
    return ids;
}

void VerifyHistoryStorageExtent(Luminumbra::Rendering::RenderPipeline& pipeline,
                                entt::registry& entities,
                                Luminumbra::Systems::SHIELD_WorldSystem& world,
                                Luminumbra::Rendering::Camera& camera,
                                const std::array<GLuint, 6>& original,
                                Luminumbra::u32 cap,
                                const HistoryStorageExtent& size) {
    using namespace Luminumbra::Rendering;
    SCOPED_TRACE(size.width);
    SCOPED_TRACE(size.scale);
    const auto before = pipeline.history_storage();
    const auto previous_motion = pipeline.gbuffer().images[4];
    const auto generation = pipeline.resize_generation();
    pipeline.on_resize(size.width, size.height);
    pipeline.set_render_scale(size.scale);
    ASSERT_EQ(pipeline.internal_width(), size.render_width);
    ASSERT_EQ(pipeline.internal_height(), size.render_height);
    ASSERT_FALSE(pipeline.taau_history_valid());
    ASSERT_EQ(HistoryResourceIds(pipeline), original);
    if (generation != pipeline.resize_generation()) {
        EXPECT_FALSE(pipeline.gbuffer().owner->valid(previous_motion));
    }
    const auto bound = HistoryStorageBound(size.width, size.height, size.scale, cap);
    ASSERT_TRUE(bound);
    if (!bound) {
        return;
    }
    const auto live = pipeline.history_storage();
    EXPECT_EQ(live.targets, 5u);
    EXPECT_EQ(live.allocations, before.allocations + size.redefinitions);
    EXPECT_EQ(live.texture_bytes, bound->texture_bytes);
    EXPECT_EQ(live.palette_bytes, bound->palette_bytes);
    EXPECT_TRUE(live.within(*bound));
    for (auto image : {original[0], original[1], original[2], original[4], original[5]}) {
        const bool motion = image == original[0];
        GLint width = 0, height = 0, format = 0;
        glGetTextureLevelParameteriv(image, 0, GL_TEXTURE_WIDTH, &width);
        glGetTextureLevelParameteriv(image, 0, GL_TEXTURE_HEIGHT, &height);
        glGetTextureLevelParameteriv(image, 0, GL_TEXTURE_INTERNAL_FORMAT, &format);
        EXPECT_EQ(width, static_cast<GLint>(motion ? size.render_width : size.width));
        EXPECT_EQ(height, static_cast<GLint>(motion ? size.render_height : size.height));
        const bool depth = image == original[4] || image == original[5];
        EXPECT_EQ(format, motion ? GL_RG16F : depth ? GL_R32F : GL_RGBA16F);
    }
    if (cap) {
        GLint64 bytes = 0;
        glGetNamedBufferParameteri64v(original[3], GL_BUFFER_SIZE, &bytes);
        EXPECT_EQ(bytes, static_cast<GLint64>(cap * 32768u));
    }
    for (int frame = 0; frame < 4; ++frame) {
        pipeline.on_resize(size.width, size.height);
        pipeline.set_render_scale(size.scale);
        const auto jitter = pipeline.taau_jitter_ndc();
        pipeline.render_frame(entities, world, camera, 1.0f / 30.0f);
        ASSERT_TRUE(pipeline.taau_history_valid());
        EXPECT_NE(pipeline.taau_jitter_ndc(), jitter);
        EXPECT_EQ(pipeline.history_storage(), live);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
}
} // namespace

TEST(HistoryStorageGl, PipelineReusesTargetsAndStaysFlatAcrossResolvedFrames) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra;
    using namespace Luminumbra::Rendering;
    ScopedEnv pinned_scale("LUMIN_RENDER_SCALE", "1.0");
    Systems::TerrainGenParams params;
    params.biomes_enabled = params.structures_enabled = params.hydro_enabled = false;
    Systems::SHIELD_WorldSystem world(nullptr, nullptr, params, 1337);
    entt::registry entities;
    Camera camera({8, 80, 8}, {0, 1, 0}, -90, 0);

    constexpr auto sizes = std::to_array<HistoryStorageExtent>({
        {64, 48, 1.0f, 64, 48, 0},
        {64, 48, 0.5f, 32, 24, 1},
        {64, 48, 0.501f, 32, 24, 0},
        {65, 49, 0.501f, 33, 25, 5},
        {65, 49, 0.75f, 49, 37, 1},
        {80, 60, 0.75f, 60, 45, 5},
        {64, 48, 1.0f, 64, 48, 6},
    });
    for (const auto cap : {0u, 3u}) {
        SCOPED_TRACE(cap);
        RenderPipeline pipeline;
        pipeline.enable_static_model_content(false);
        ASSERT_TRUE(pipeline.set_palette_history_cap(cap));
        ASSERT_TRUE(pipeline.startup(64, 48, LUMINUMBRA_SOURCE_ROOT));
        EXPECT_FALSE(pipeline.set_palette_history_cap(cap + 1));
        pipeline.set_far_lod_enabled(false);
        pipeline.set_taau_enabled(true);
        const auto original = HistoryResourceIds(pipeline);
        ASSERT_NE(original[0], 0u);
        ASSERT_NE(original[1], 0u);
        ASSERT_NE(original[2], 0u);
        ASSERT_NE(original[1], original[2]);
        ASSERT_EQ(original[3] != 0, cap != 0);
        ASSERT_NE(original[4], 0u);
        ASSERT_NE(original[5], 0u);
        ASSERT_NE(original[4], original[5]);
        EXPECT_EQ(pipeline.history_storage().allocations, cap ? 6u : 5u);
        for (const auto& size : sizes) {
            VerifyHistoryStorageExtent(pipeline, entities, world, camera, original, cap, size);
        }
        pipeline.shutdown();
        EXPECT_EQ(pipeline.history_storage().targets, 0u);
        EXPECT_EQ(pipeline.history_storage().texture_bytes, 0u);
        EXPECT_EQ(pipeline.history_storage().palette_bytes, 0u);
    }
}

TEST(HistoryStorageGl, PaletteWritesStopAtCapAndTransientAllocationsRemainObservable) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    RenderResourceRegistry registry;
    ASSERT_TRUE(registry.reserve_palette_history(2));
    const auto ledger = registry.allocation_ledger();
    ASSERT_EQ(ledger.size(), 1u);
    const auto buffer = ledger.front().gl_id;
    ASSERT_TRUE(glIsBuffer(buffer));
    TextureDesc image;
    image.width = 8;
    image.height = 6;
    image.lifetime = ResourceLifetime::History;
    image.format = Rhi::StorageFormat::RGBA16F;
    ASSERT_TRUE(registry.create_texture("first", image));
    ASSERT_TRUE(registry.create_texture("second", image));
    image.format = Rhi::StorageFormat::RG16F;
    ASSERT_TRUE(registry.create_texture("velocity", image));
    image.format = Rhi::StorageFormat::R32F;
    ASSERT_TRUE(registry.create_texture("first_depth", image));
    ASSERT_TRUE(registry.create_texture("second_depth", image));
    const auto bound = HistoryStorageBound(8, 6, 1.0f, 2);
    ASSERT_TRUE(bound);
    if (!bound) {
        return;
    }
    const auto baseline = registry.history_storage();
    ASSERT_EQ(baseline.allocations, 6u);
    ASSERT_TRUE(baseline.within(*bound));
    ASSERT_EQ(registry.allocated_bytes(), bound->bytes());
    std::array<float, 256 * 16> pose{};
    for (unsigned frame = 1; frame <= 8; ++frame) {
        registry.begin_motion();
        ASSERT_TRUE(registry.reserve_palette_history(2));
        EXPECT_FALSE(registry.reserve_palette_history(3));
        pose.back() = static_cast<float>(frame);
        ASSERT_TRUE(registry.store_palette(12, pose));
        pose.back() += 10;
        ASSERT_TRUE(registry.store_palette(13, pose));
        EXPECT_FALSE(registry.store_palette(14, pose));
        ASSERT_TRUE(registry.publish_motion());
        ASSERT_EQ(registry.palette_slots().size(), 2u);
        EXPECT_EQ(registry.palette_slots().back().entity, 13u);
        EXPECT_EQ(registry.history_storage(), baseline);
    }
    float last = 0;
    glGetNamedBufferSubData(buffer, 16384 - 4, sizeof(last), &last);
    EXPECT_EQ(last, 7.0f);
    glGetNamedBufferSubData(buffer, 32768 - 4, sizeof(last), &last);
    EXPECT_EQ(last, 17.0f);
    glGetNamedBufferSubData(buffer, 49152 - 4, sizeof(last), &last);
    EXPECT_EQ(last, 8.0f);
    glGetNamedBufferSubData(buffer, 65536 - 4, sizeof(last), &last);
    EXPECT_EQ(last, 18.0f);

    // Inject a real extra allocation, then free it before the frame-end sample.
    ASSERT_TRUE(registry.create_texture("unexpected", image));
    EXPECT_FALSE(registry.history_storage().within(*bound));
    EXPECT_GT(registry.history_storage().texture_bytes, bound->texture_bytes);
    registry.destroy_owned("unexpected");
    const auto after = registry.history_storage();
    EXPECT_EQ(after.texture_bytes, baseline.texture_bytes);
    EXPECT_TRUE(after.within(*bound));
    EXPECT_NE(after, baseline);
    EXPECT_EQ(after.allocations, baseline.allocations + 1);
    ASSERT_TRUE(registry.resize_texture("velocity", image.width, image.height));
    EXPECT_EQ(registry.history_storage().allocations, after.allocations + 1);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(HistoryStorageGl, DepthHistoryTargetsKeepFullFloatPrecision) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    RenderResourceRegistry registry;
    const auto depth = Rhi::create_color(registry,
                                         "depth",
                                         {4, 2},
                                         Rhi::ColorFormat::R32,
                                         Rhi::Sampling::Nearest,
                                         "depth",
                                         Rhi::ColorUse::History);
    ASSERT_TRUE(registry.valid(depth));
    const auto* desc = registry.owned_texture_desc("depth");
    ASSERT_NE(desc, nullptr);
    EXPECT_EQ(desc->format, Rhi::StorageFormat::R32F);
    EXPECT_EQ(registry.history_storage().texture_bytes, 4u * 2u * 4u);
    const auto image = Rhi::Gl::Resources::name(registry, depth);
    GLint format = 0;
    glGetTextureLevelParameteriv(image, 0, GL_TEXTURE_INTERNAL_FORMAT, &format);
    EXPECT_EQ(format, GL_R32F);
    // Half precision rounds this device depth to 1, which would hide the difference.
    constexpr float kDepth = 0.99999F;
    const auto target = Rhi::create_color_target(registry, "target", "depth", "target");
    ASSERT_TRUE(registry.valid(target));
    glClearNamedFramebufferfv(Rhi::Gl::Resources::name(registry, target), GL_COLOR, 0, &kDepth);
    std::array<float, 4 * 2> pixels{};
    glGetTextureImage(
        image, 0, GL_RED, GL_FLOAT, static_cast<GLsizei>(sizeof(pixels)), pixels.data());
    for (const float pixel : pixels)
        EXPECT_EQ(pixel, kDepth);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(HistoryStorageGl, IncompleteResizeLeavesTheOriginalMotionAttachmentLive) {
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    using namespace Luminumbra::Rendering;
    RenderResourceRegistry registry;
    GBuffer gbuffer;
    Rhi::create_gbuffer(gbuffer, registry, {16, 12}, false);
    ASSERT_TRUE(registry.valid(gbuffer.target));
    const auto original = registry.history_storage();
    ASSERT_EQ(original.texture_bytes, 16u * 12u * 4u);
    const auto incomplete = std::to_array<RenderResourceRegistry::TargetExtent>({
        {"gbuffer_motion", 8, 6},
        {"gbuffer_position", 8, 6},
    });
    EXPECT_FALSE(registry.replace_targets(incomplete));
    EXPECT_EQ(registry.history_storage(), original);
    EXPECT_TRUE(registry.valid(gbuffer.target));
    EXPECT_TRUE(registry.valid(gbuffer.images[4]));
    GLint width = 0;
    glGetTextureLevelParameteriv(
        RenderProbe::Name(gbuffer, gbuffer.motion()), 0, GL_TEXTURE_WIDTH, &width);
    EXPECT_EQ(width, 16);

    auto stale = gbuffer;
    ASSERT_TRUE(Rhi::resize_gbuffer(gbuffer, registry, {16, 12}));
    Rhi::destroy_gbuffer(stale, registry);
    EXPECT_TRUE(registry.valid(gbuffer.target));
    EXPECT_TRUE(registry.valid(gbuffer.images[4]));
    EXPECT_EQ(registry.history_storage(), original);
    Rhi::destroy_gbuffer(gbuffer, registry);
    EXPECT_EQ(registry.history_storage().texture_bytes, 0u);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

namespace {
// Drop a real element store after its vertex store succeeded. The driver
// reports no error, so only validating the allocated size catches the loss.
struct SceneUploadProbe {
    static inline PFNGLBUFFERDATAPROC allocate;
    static inline PFNGLBUFFERSUBDATAPROC overwrite;
    static inline PFNGLDRAWELEMENTSPROC elements;
    static inline PFNGLDRAWARRAYSPROC arrays;
    static inline unsigned stores, writes, draws, array_draws;
    static inline bool drop_indices;
    static inline GLint failed_vertex, failed_index, failed_vao;
    static void APIENTRY store(GLenum target, GLsizeiptr size, const void* data, GLenum usage) {
        ++stores;
        if (drop_indices && target == GL_ELEMENT_ARRAY_BUFFER) {
            glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &failed_vertex);
            glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &failed_index);
            glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &failed_vao);
            GLint64 bytes = 0;
            glGetNamedBufferParameteri64v(
                static_cast<GLuint>(failed_vertex), GL_BUFFER_SIZE, &bytes);
            EXPECT_GT(bytes, 0);
            drop_indices = false;
            return;
        }
        allocate(target, size, data, usage);
    }
    static void APIENTRY write(GLenum target, GLintptr offset, GLsizeiptr size, const void* data) {
        ++writes;
        overwrite(target, offset, size, data);
    }
    static void APIENTRY indexed(GLenum mode, GLsizei count, GLenum type, const void* data) {
        ++draws;
        elements(mode, count, type, data);
    }
    static void APIENTRY nonindexed(GLenum mode, GLint first, GLsizei count) {
        ++array_draws;
        arrays(mode, first, count);
    }
    SceneUploadProbe() {
        stores = writes = draws = array_draws = 0;
        drop_indices = false;
        allocate = glBufferData;
        overwrite = glBufferSubData;
        elements = glDrawElements;
        arrays = glDrawArrays;
        glBufferData = store;
        glBufferSubData = write;
        glDrawElements = indexed;
        glDrawArrays = nonindexed;
    }
    ~SceneUploadProbe() {
        glBufferData = allocate;
        glBufferSubData = overwrite;
        glDrawElements = elements;
        glDrawArrays = arrays;
    }
    SceneUploadProbe(const SceneUploadProbe&) = delete;
    SceneUploadProbe& operator=(const SceneUploadProbe&) = delete;
};

void CheckSceneQuads(Luminumbra::Rendering::RenderResourceRegistry& registry,
                     const Luminumbra::Rendering::Rhi::SceneStorage& scene,
                     Luminumbra::TestSupport::MigrationCapture& capture) {
    using namespace Luminumbra::Rendering;
    const std::string vertex = R"(#version 450 core
layout(location=0) in vec3 position;
layout(location=1) in vec2 uv;
out vec2 coord;
void main() { coord = uv; gl_Position = vec4(position, 1); })";
    const std::string fragment = R"(#version 450 core
in vec2 coord;
out vec4 color;
void main() { color = vec4(step(vec2(0.5), coord), 1, 1); })";
    std::string error;
    auto program = Rhi::Program::graphics({vertex, fragment, {}, "quad", "quad"}, error);
    ASSERT_TRUE(program) << error;
    const auto target = MakeTarget(8, 8);
    program.use();
    RenderContext ctx;
    scene.populate_fullscreen(ctx);
    const auto inputs = Rhi::glass_inputs(ctx, registry, scene.glass());
    ShadowPassInput shadow;
    shadow.pane = scene.glass();
    EXPECT_EQ(Rhi::shadow_quad(registry, shadow), inputs.pane);
    EXPECT_EQ(ctx.fullscreen.quad, scene.screen());
    for (const bool screen : {true, false}) {
        const auto geometry = screen ? inputs.shared.quad : inputs.pane;
        ASSERT_TRUE(registry.valid(geometry));
        glClear(GL_COLOR_BUFFER_BIT);
        glBindVertexArray(Rhi::Gl::Resources::name(registry, geometry));
        glVertexAttrib2f(1, 0, 0);
        glDrawArrays(screen ? GL_TRIANGLE_STRIP : GL_TRIANGLES, 0, screen ? 4 : 6);
        const auto pixels = ReadTarget(target);
        capture.plane(
            screen ? "strip" : "pane", 8, 8, "RGBA8", 32, std::as_bytes(std::span(pixels)));
        for (std::size_t y = 0; y < 8; ++y) {
            for (std::size_t x = 0; x < 8; ++x) {
                const auto offset = 4 * (8 * y + x);
                EXPECT_EQ(pixels[offset], screen && x >= 4 ? 255 : 0);
                EXPECT_EQ(pixels[offset + 1], screen && y >= 4 ? 255 : 0);
                EXPECT_EQ(pixels[offset + 2], screen || (x >= 2 && x < 6 && y >= 4) ? 255 : 0);
                EXPECT_EQ(pixels[offset + 3], 255);
            }
        }
    }
    glBindVertexArray(0);
    glUseProgram(0);
    glDeleteFramebuffers(1, &target.fbo);
    glDeleteTextures(1, &target.tex);
}

TEST(RhiMigration, UploadRollbackAndQuads) {
    using namespace Luminumbra;
    using namespace Luminumbra::Rendering;
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    TestSupport::MigrationCapture capture(reinterpret_cast<const char*>(glGetString(GL_RENDERER)),
                                          reinterpret_cast<const char*>(glGetString(GL_VERSION)));
    RenderResourceRegistry registry;
    Rhi::SceneStorage scene(registry);
    SceneUploadProbe probe;
    ASSERT_TRUE(scene.init_screen_quad());
    const auto screen = scene.screen(), glass = scene.glass();
    ASSERT_NE(screen, glass);
    ASSERT_TRUE(scene.init_screen_quad());
    ASSERT_NO_FATAL_FAILURE(CheckSceneQuads(registry, scene, capture));
    EXPECT_EQ(SceneUploadProbe::stores, 2u);
    const auto quad_bytes = registry.allocated_bytes();
    EXPECT_EQ(quad_bytes, (4u * 5u + 6u * 3u) * sizeof(float));

    Rhi::ChunkMeshPayload mesh;
    mesh.mesh_version = 1;
    mesh.vertices = {
        {{0, 0, 0}, {0, 1, 0}, 1}, {{1, 0, 0}, {0, 1, 0}, 1}, {{0, 0, 1}, {0, 1, 0}, 1}};
    mesh.indices = {2, 1, 0};
    std::size_t created = 0, grown = 0, reused = 0, failures = 0;
    const Rhi::SceneStorage::SlotStats counters{created, grown, reused, failures};
    const auto upload = [&] {
        scene.upload_water_mesh(1, {0, 0, 0}, mesh, true, true, counters);
    };
    upload();
    ASSERT_TRUE(scene.water.contains(1));
    const auto first = scene.water.at(1);
    ASSERT_TRUE(first.LadderUploadValid());
    const auto bytes = registry.allocated_bytes();
    EXPECT_EQ(bytes, quad_bytes + 3u * (sizeof(VoxelVertex) + sizeof(u32)));
    mesh.vertices.push_back({{1, 0, 1}, {0, 1, 0}, 1});
    mesh.indices = {0, 2, 1, 1, 2, 3};
    ++mesh.mesh_version;
    SceneUploadProbe::drop_indices = true;
    upload();
    EXPECT_FALSE(SceneUploadProbe::drop_indices);
    ASSERT_EQ(failures, 1u);
    EXPECT_FALSE(glIsBuffer(static_cast<GLuint>(SceneUploadProbe::failed_vertex)));
    EXPECT_FALSE(glIsBuffer(static_cast<GLuint>(SceneUploadProbe::failed_index)));
    EXPECT_FALSE(glIsVertexArray(static_cast<GLuint>(SceneUploadProbe::failed_vao)));
    EXPECT_EQ(registry.allocated_bytes(), bytes);
    EXPECT_EQ(scene.water.at(1).geometry, first.geometry);
    EXPECT_EQ(scene.water.at(1).mesh_version, first.mesh_version);
    EXPECT_EQ(scene.water.at(1).water_surface_cells, first.water_surface_cells);
    ASSERT_TRUE(registry.valid(first.geometry));
    std::array<u32, 3> original{};
    glGetNamedBufferSubData(
        Rhi::Gl::buffer_name(first.indices), 0, sizeof(original), original.data());
    EXPECT_EQ(original, std::to_array<u32>({2, 1, 0}));

    upload();
    EXPECT_FALSE(registry.valid(first.geometry));
    ++mesh.mesh_version;
    upload(); // Grow the first slot while the second is still live.
    const auto grown_slot = scene.water.at(1);
    ASSERT_EQ(grown_slot.element_count, mesh.indices.size());
    std::array<u32, 6> indices{};
    glGetNamedBufferSubData(
        Rhi::Gl::buffer_name(grown_slot.indices), 0, sizeof(indices), indices.data());
    EXPECT_TRUE(std::ranges::equal(indices, mesh.indices));
    capture.plane("water", 6, 1, "R32UI", sizeof(indices), std::as_bytes(std::span(indices)));
    const auto native = Rhi::Gl::Resources::name(registry, grown_slot.geometry);
    scene.unload_water(1);
    EXPECT_TRUE(scene.water.empty());
    EXPECT_FALSE(registry.valid(grown_slot.geometry));
    ++mesh.mesh_version;
    upload();
    const auto live = scene.water.at(1);
    EXPECT_EQ(Rhi::Gl::Resources::name(registry, live.geometry), native);
    EXPECT_NE(live.geometry, grown_slot.geometry);
    EXPECT_EQ(created, 2u);
    EXPECT_EQ(grown, 1u);
    EXPECT_EQ(reused, 1u);
    EXPECT_EQ(failures, 1u);
    EXPECT_EQ(SceneUploadProbe::stores, 10u);
    EXPECT_EQ(SceneUploadProbe::writes, 2u);

    created = grown = reused = failures = 0;
    ASSERT_TRUE(scene.upload_chunk_mesh(1, mesh, counters));
    const auto resident = [&] {
        return scene.pool.allocation_handle(scene.chunks.at(1).pool_handle);
    };
    const auto initial = resident();
    const auto extra = mesh.vertices.front();
    mesh.vertices.resize(65, extra);
    mesh.indices = {64, 2, 1, 0, 2, 3};
    ++mesh.mesh_version;
    ASSERT_TRUE(scene.upload_chunk_mesh(1, mesh, counters));
    EXPECT_EQ(scene.pool.resolve(initial), nullptr);
    const auto enlarged = resident();
    ASSERT_TRUE(scene.unload_chunk(1));
    EXPECT_EQ(scene.pool.live_allocation_count(), 0u);
    ASSERT_TRUE(scene.upload_chunk_mesh(1, mesh, counters));
    EXPECT_EQ(scene.pool.resolve(enlarged), nullptr);
    const auto current = resident();
    const auto* allocation = scene.pool.resolve(current);
    ASSERT_NE(allocation, nullptr);
    ASSERT_EQ(allocation->index_count, mesh.indices.size());
    const auto names = Rhi::Gl::Resources::terrain_names(scene.pool, current.geometry);
    glGetNamedBufferSubData(names.ebo,
                            static_cast<GLintptr>(allocation->index_offset * sizeof(u32)),
                            sizeof(indices),
                            indices.data());
    EXPECT_TRUE(std::ranges::equal(indices, mesh.indices));
    capture.plane("terrain", 6, 1, "R32UI", sizeof(indices), std::as_bytes(std::span(indices)));
    EXPECT_EQ(created, 1u);
    EXPECT_EQ(grown, 1u);
    EXPECT_EQ(reused, 1u);
    EXPECT_EQ(failures, 0u);

    GBufferPass gbuffer;
    LightingPass lighting;
    WaterPass water;
    gbuffer.init_gbuffer(registry, 16, 16);
    lighting.init_lighting_fbo(registry, 16, 16);
    water.init_shader(LUMINUMBRA_SOURCE_ROOT);
    water.init_water_fallback_textures(registry);
    RenderContext ctx;
    scene.populate_fullscreen(ctx);
    ctx.screen_width = ctx.screen_height = 16;
    ctx.sun.direction = glm::normalize(glm::vec3(0, -1, -1));
    ctx.sun.color = glm::vec3(1);
    ctx.sun.intensity = 1;
    Camera camera;
    const auto submit = [&](const WaterRenderData& slot) {
        WaterPassInput input;
        input.draw_items.push_back({glm::mat4(1), slot.geometry, slot.element_count});
        glBindFramebuffer(GL_FRAMEBUFFER, RenderProbe::Framebuffer(lighting.lighting_fbo()));
        glViewport(0, 0, 16, 16);
        return water.execute(ctx, input, camera);
    };
    const auto before = SceneUploadProbe::stores + SceneUploadProbe::writes;
    EXPECT_EQ(submit(grown_slot).water_draws, 0u);
    EXPECT_EQ(submit(live).water_indices, 6u);
    EXPECT_EQ(submit(live).water_draws, 1u);
    scene.clear();
    EXPECT_EQ(submit(live).water_draws, 0u);
    EXPECT_EQ(SceneUploadProbe::draws, 2u);
    EXPECT_EQ(SceneUploadProbe::array_draws, 4u); // Two layouts and two caustic passes.
    EXPECT_EQ(SceneUploadProbe::stores + SceneUploadProbe::writes, before);
    EXPECT_TRUE(scene.water.empty());
    EXPECT_TRUE(scene.chunks.empty());
    EXPECT_TRUE(scene.free_water().empty());
    EXPECT_EQ(scene.pool.resolve(current), nullptr);
    EXPECT_FALSE(registry.valid(live.geometry));
    EXPECT_EQ(Rhi::Gl::buffer_name(live.vertices), 0u);
    EXPECT_EQ(Rhi::Gl::buffer_name(live.indices), 0u);
    EXPECT_FALSE(glIsVertexArray(native));
    EXPECT_EQ(scene.fullscreen().quad, screen);
    EXPECT_EQ(scene.glass(), glass);
    water.destroy_water_fallback_textures(registry);
    lighting.destroy_lighting_fbo(registry);
    gbuffer.destroy_gbuffer(registry);
    EXPECT_EQ(registry.allocated_bytes(), quad_bytes);
    scene.destroy();
    EXPECT_FALSE(registry.valid(screen));
    EXPECT_FALSE(registry.valid(glass));
    EXPECT_EQ(registry.allocated_bytes(), 0u);
    capture.finish(
        SceneUploadProbe::array_draws + SceneUploadProbe::draws, 0, "retired", glGetError());
}
} // namespace

namespace {
// One allocation of the round-trip scene, compared with the object GL really made.
void ExpectLedgerEntry(Luminumbra::Rendering::RenderResourceRegistry& registry,
                       Luminumbra::TestSupport::MigrationCapture& capture,
                       const auto& entry,
                       unsigned width,
                       unsigned height,
                       const std::string& label) {
    using namespace Luminumbra::Rendering;
    using Rhi::StorageFormat;
    using Rhi::Gl::Resources;
    using AllocationKind = RenderResourceRegistry::AllocationKind;
    const auto pixels = static_cast<std::size_t>(width) * height;
    SCOPED_TRACE(entry.name);
    const bool is_color = entry.name == "color";
    EXPECT_EQ(entry.bytes, pixels * (is_color ? 8u : 4u));
    GLint w = 0, h = 0, format = 0;
    if (entry.name == "packed") {
        EXPECT_EQ(entry.kind, AllocationKind::Renderbuffer);
        EXPECT_EQ(entry.format, StorageFormat::Depth24Stencil8);
        EXPECT_EQ(entry.gl_id, Resources::depth_name(registry, entry.name));
        glGetNamedRenderbufferParameteriv(entry.gl_id, GL_RENDERBUFFER_WIDTH, &w);
        glGetNamedRenderbufferParameteriv(entry.gl_id, GL_RENDERBUFFER_HEIGHT, &h);
        glGetNamedRenderbufferParameteriv(entry.gl_id, GL_RENDERBUFFER_INTERNAL_FORMAT, &format);
        EXPECT_EQ(format, GL_DEPTH24_STENCIL8);
    } else {
        ASSERT_TRUE(is_color || entry.name == "depth");
        EXPECT_EQ(entry.kind, AllocationKind::Texture);
        const auto* desc = registry.owned_texture_desc(entry.name);
        ASSERT_NE(desc, nullptr);
        EXPECT_EQ(desc->width, width);
        EXPECT_EQ(desc->height, height);
        EXPECT_EQ(entry.format, desc->format);
        EXPECT_EQ(desc->format, is_color ? StorageFormat::RGBA16F : StorageFormat::Depth32F);
        const auto id = Resources::sampled_name(
            registry, registry.texture(entry.name), Rhi::ViewDimension::Image2D);
        ASSERT_NE(id, 0u);
        EXPECT_EQ(entry.gl_id, id);
        glGetTextureLevelParameteriv(id, 0, GL_TEXTURE_WIDTH, &w);
        glGetTextureLevelParameteriv(id, 0, GL_TEXTURE_HEIGHT, &h);
        glGetTextureLevelParameteriv(id, 0, GL_TEXTURE_INTERNAL_FORMAT, &format);
        EXPECT_EQ(format, is_color ? GL_RGBA16F : GL_DEPTH_COMPONENT32F);
        GLint filter = 0, wrap = 0;
        glGetTextureParameteriv(id, GL_TEXTURE_MIN_FILTER, &filter);
        glGetTextureParameteriv(id, GL_TEXTURE_WRAP_T, &wrap);
        EXPECT_EQ(filter, GL_NEAREST);
        EXPECT_EQ(wrap, GL_CLAMP_TO_EDGE);
        std::vector<std::byte> plane(entry.bytes);
        glGetTextureImage(id,
                          0,
                          is_color ? GL_RGBA : GL_DEPTH_COMPONENT,
                          is_color ? GL_HALF_FLOAT : GL_FLOAT,
                          static_cast<GLsizei>(plane.size()),
                          plane.data());
        capture.plane(label + "_" + entry.name,
                      width,
                      height,
                      is_color ? "RGBA16F" : "Depth32F",
                      entry.bytes / height,
                      plane);
        glBindTextureUnit(is_color ? 0u : 1u, id);
    }
    EXPECT_EQ(w, static_cast<GLint>(width));
    EXPECT_EQ(h, static_cast<GLint>(height));
}

void ExpectValid(const Luminumbra::Rendering::RenderResourceRegistry& registry,
                 const auto handle,
                 bool valid,
                 const std::source_location caller = std::source_location::current()) {
    EXPECT_EQ(registry.valid(handle), valid) << "line " << caller.line();
}
} // namespace

TEST(RhiMigration, DescriptorRoundTrip) {
    using namespace Luminumbra::Rendering;
    using Rhi::AttachmentAspect;
    using Rhi::ResourceKind;
    using Rhi::StorageFormat;
    using Rhi::Gl::Resources;
    using TargetExtent = RenderResourceRegistry::TargetExtent;
    HiddenGlContext gl;
    ASSERT_TRUE(gl.ready()) << gl.error();
    Luminumbra::TestSupport::MigrationCapture capture(
        reinterpret_cast<const char*>(glGetString(GL_RENDERER)),
        reinterpret_cast<const char*>(glGetString(GL_VERSION)));
    RenderResourceRegistry registry;
    TextureDesc image{.width = 7,
                      .height = 5,
                      .format = StorageFormat::RGBA16F,
                      .min_filter = Rhi::SamplerFilter::Nearest,
                      .mag_filter = Rhi::SamplerFilter::Nearest,
                      .wrap_s = Rhi::SamplerWrap::ClampToEdge,
                      .wrap_t = Rhi::SamplerWrap::ClampToEdge,
                      .lifetime = ResourceLifetime::History};
    const auto color = registry.create_texture("color", image);
    ASSERT_TRUE(color);
    image.compare = Rhi::SamplerCompare::LessEqual;
    EXPECT_FALSE(registry.create_texture("invalid_compare", image));
    image.compare = Rhi::SamplerCompare::Disabled;
    image.format = StorageFormat::Depth32F;
    image.lifetime = ResourceLifetime::Persistent;
    image.expected_layout = "depth_attachment";
    const auto depth = registry.create_texture("depth", image);
    ASSERT_TRUE(depth);
    image.compare = Rhi::SamplerCompare::LessEqual;
    const auto shadow = registry.create_texture("compare", image);
    ASSERT_TRUE(shadow);
    GLint mode = 0, function = 0;
    glGetTextureParameteriv(Resources::name(registry, shadow), GL_TEXTURE_COMPARE_MODE, &mode);
    glGetTextureParameteriv(Resources::name(registry, shadow), GL_TEXTURE_COMPARE_FUNC, &function);
    EXPECT_EQ(mode, GL_COMPARE_REF_TO_TEXTURE);
    EXPECT_EQ(function, GL_LEQUAL);
    ASSERT_TRUE(registry.release(shadow));
    const RenderbufferDesc packed{7, 5, StorageFormat::Depth24Stencil8};
    const auto stencil = registry.create_renderbuffer("packed", packed);
    ASSERT_TRUE(stencil);
    FboDesc scene;
    scene.attachments = {{AttachmentAspect::Color0, "color"}, {AttachmentAspect::Depth, "depth"}};
    scene.draw_buffers = {AttachmentAspect::Color0};
    const auto target = registry.create_fbo("scene", scene);
    ASSERT_TRUE(target);
    // A second target depends on the same color, with attachment-only depth.
    auto shared = scene;
    shared.attachments.back() = {
        AttachmentAspect::DepthStencil, "packed", ResourceKind::DepthAttachment};
    const auto dependent = registry.create_fbo("dependent", shared);
    ASSERT_TRUE(dependent);
    const auto original = registry.history_storage();
    EXPECT_EQ(original.allocations, 1u);
    EXPECT_EQ(RenderResourceRegistry::format_bytes(StorageFormat::RGBA16F), 8u);
    EXPECT_EQ(RenderResourceRegistry::format_bytes(StorageFormat::Depth32F), 4u);
    EXPECT_EQ(RenderResourceRegistry::format_bytes(StorageFormat::Depth24Stencil8), 4u);

    constexpr auto clear_color = std::to_array<float>({0.125f, 0.5f, 0.75f, 1.0f});
    constexpr float clear_depth = 0.375f;
    const auto clear = [&] {
        const auto fbo = Resources::target_name(registry, "scene");
        glClearNamedFramebufferfv(fbo, GL_COLOR, 0, clear_color.data());
        glClearNamedFramebufferfv(fbo, GL_DEPTH, 0, &clear_depth);
    };
    clear();

    const auto resize = std::to_array<TargetExtent>({
        {"color", 13, 9},
        {"depth", 13, 9},
        {"packed", 13, 9, ResourceKind::DepthAttachment},
    });
    auto swapped = resize;
    swapped[1].kind = ResourceKind::DepthAttachment;
    EXPECT_FALSE(registry.replace_targets(swapped));
    EXPECT_FALSE(registry.create_renderbuffer("depth", {7, 5, StorageFormat::Depth32F}));
    EXPECT_FALSE(registry.create_renderbuffer("color_buffer", {7, 5, StorageFormat::RGBA16F}));
    shared.attachments.back().aspect = AttachmentAspect::Depth;
    EXPECT_FALSE(registry.create_fbo("wrong_aspect", shared));
    shared.attachments.back().aspect = AttachmentAspect::DepthStencil;
    shared.attachments.back().kind = ResourceKind::Texture;
    EXPECT_FALSE(registry.create_fbo("sampled_renderbuffer", shared));
    scene.draw_buffers = {AttachmentAspect::Color1};
    EXPECT_FALSE(registry.create_fbo("missing_output", scene));
    EXPECT_FALSE(registry.replace_targets(std::span(resize).first(2)));
    auto mismatched = resize;
    mismatched.back().height = 8;
    EXPECT_FALSE(registry.replace_targets(mismatched));
    EXPECT_FALSE(registry.resize_texture("color", 13, 9));
    EXPECT_EQ(registry.history_storage(), original);
    ExpectValid(registry, color, true);
    ExpectValid(registry, depth, true);
    ExpectValid(registry, stencil, true);
    ExpectValid(registry, target, true);
    ExpectValid(registry, dependent, true);

    const std::string vertex = R"(#version 450 core
void main() {
    vec2 position = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
    gl_Position = vec4(position * 2.0 - 1.0, 0.0, 1.0);
})";
    const std::string fragment = R"(#version 450 core
layout(binding = 0) uniform sampler2D sceneColor;
layout(binding = 1) uniform sampler2D sceneDepth;
layout(location = 0) out vec4 result;
void main() {
    vec2 uv = gl_FragCoord.xy / vec2(textureSize(sceneColor, 0));
    result = vec4(texture(sceneColor, uv).rgb, texture(sceneDepth, uv).r);
})";
    std::string error;
    auto program = Rhi::Program::graphics({vertex, fragment, {}, "sample", "sample"}, error);
    ASSERT_TRUE(program) << error;
    GLuint vao = 0;
    glCreateVertexArrays(1, &vao);
    ASSERT_NE(vao, 0u);
    glBindVertexArray(vao);
    program.use();
    unsigned draws = 0;
    const auto check = [&](unsigned width, unsigned height, const std::string& label) {
        const auto pixels = static_cast<std::size_t>(width) * height;
        const auto ledger = registry.allocation_ledger();
        ASSERT_EQ(ledger.size(), 3u);
        EXPECT_EQ(registry.allocated_bytes(), pixels * 16);
        EXPECT_EQ(registry.history_storage().texture_bytes, pixels * 8);
        EXPECT_EQ(registry.history_storage().targets, 1u);
        const auto output =
            MakeTarget(static_cast<int>(width), static_cast<int>(height), GL_RGBA32F);
        for (const auto& entry : ledger)
            ASSERT_NO_FATAL_FAILURE(
                ExpectLedgerEntry(registry, capture, entry, width, height, label));
        for (const auto* key : {"scene", "dependent"}) {
            const auto fbo = Resources::target_name(registry, key);
            ASSERT_NE(fbo, 0u);
            EXPECT_EQ(glCheckNamedFramebufferStatus(fbo, GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
        }
        glDrawArrays(GL_TRIANGLES, 0, 3);
        ++draws;
        std::vector<std::array<float, 4>> samples(pixels);
        glReadPixels(0, 0, output.w, output.h, GL_RGBA, GL_FLOAT, samples.data());
        for (const auto& sample : samples)
            EXPECT_EQ(sample, std::to_array<float>({0.125f, 0.5f, 0.75f, clear_depth}));
        capture.plane(label,
                      width,
                      height,
                      "RGBA32F",
                      width * sizeof(samples.front()),
                      std::as_bytes(std::span(samples)));
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glBindTextureUnit(0, 0);
        glBindTextureUnit(1, 0);
        glDeleteFramebuffers(1, &output.fbo);
        glDeleteTextures(1, &output.tex);
    };
    ASSERT_NO_FATAL_FAILURE(check(7, 5, "retained"));
    ASSERT_TRUE(registry.replace_targets(resize));
    ExpectValid(registry, color, false);
    ExpectValid(registry, depth, false);
    ExpectValid(registry, stencil, false);
    ExpectValid(registry, target, false);
    ExpectValid(registry, dependent, false);
    EXPECT_EQ(registry.history_storage().allocations, original.allocations + 1);
    // History is invalidated on resize. Populate new storage with the same known inputs.
    clear();
    ASSERT_NO_FATAL_FAILURE(check(13, 9, "resized"));
    glBindVertexArray(0);
    glDeleteVertexArrays(1, &vao);
    glUseProgram(0);
    EXPECT_EQ(draws, 2u);
    capture.finish(draws, 0, "default framebuffer, program and vertex array unbound", glGetError());
}
