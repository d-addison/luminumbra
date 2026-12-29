#include "../fixtures/TerrainFixtureParams.h"
#include "../performance/shieldrt_gl_harness.h"
#include "luminumbra_client/core/PresentationClock.h"
#include "pass_resource_probe.h"
#include "rendering/Camera.h"
#include "rendering/RenderPipeline.h"
#include "rendering/ScentFieldRenderMirror.h"
#include "rendering/passes/DebugViewPass.h"
#include "rendering/passes/PlantProcgenPass.h"
#include "rendering/rhi/PreviewImage.h"
#include "rendering/rhi/gl/Resources.h"
#include "rhi_migration_capture.h"

#include <algorithm>
#include <array>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
using Rhi::Gl::Resources;
using TestSupport::MigrationCapture;
using Color = std::array<u8, 4>;

GLint state(GLenum key) {
    GLint value = 0;
    glGetIntegerv(key, &value);
    return value;
}

void expect_surface_outputs() {
    for (unsigned slot = 0; slot < 4; ++slot)
        EXPECT_EQ(state(GL_DRAW_BUFFER0 + slot), static_cast<GLint>(GL_COLOR_ATTACHMENT0 + slot));
    EXPECT_EQ(state(GL_DRAW_BUFFER4), GL_NONE);
}

// This empty world submits only the test triangle and the scent overlay into
// the G-buffer. Observe their actual draw state before later stages reset it.
struct FrameProbe {
    static inline PFNGLCLEARPROC clear;
    static inline PFNGLDRAWARRAYSPROC arrays;
    static inline PFNGLDRAWELEMENTSPROC elements;
    static inline PFNGLDISPATCHCOMPUTEPROC compute;
    static inline unsigned draws, dispatches, plants, decals;
    static inline GLint surface;
    static inline std::array<GLint, 4> scene_viewport;
    static void APIENTRY clear_buffers(GLbitfield bits) {
        if ((bits & GL_DEPTH_BUFFER_BIT) && state(GL_DRAW_FRAMEBUFFER_BINDING) == surface)
            glGetIntegerv(GL_VIEWPORT, scene_viewport.data());
        clear(bits);
    }
    static void APIENTRY submit_arrays(GLenum mode, GLint first, GLsizei count) {
        ++draws;
        if (state(GL_DRAW_FRAMEBUFFER_BINDING) == surface) {
            ++decals;
            EXPECT_EQ(state(GL_DRAW_BUFFER0), GL_COLOR_ATTACHMENT2);
            EXPECT_EQ(state(GL_DRAW_BUFFER1), GL_NONE);
            EXPECT_TRUE(glIsEnabled(GL_BLEND));
            EXPECT_EQ(state(GL_BLEND_SRC_RGB), GL_SRC_ALPHA);
            EXPECT_EQ(state(GL_BLEND_DST_RGB), GL_ONE);
            EXPECT_FALSE(glIsEnabled(GL_DEPTH_TEST));
            EXPECT_EQ(state(GL_DEPTH_WRITEMASK), GL_FALSE);
        }
        arrays(mode, first, count);
    }
    static void APIENTRY submit_elements(GLenum mode,
                                         GLsizei count,
                                         GLenum type,
                                         const void* data) {
        ++draws;
        if (state(GL_DRAW_FRAMEBUFFER_BINDING) == surface) {
            ++plants;
            expect_surface_outputs();
            EXPECT_TRUE(glIsEnabled(GL_DEPTH_TEST));
            EXPECT_EQ(state(GL_DEPTH_FUNC), GL_GREATER);
            EXPECT_EQ(state(GL_DEPTH_WRITEMASK), GL_TRUE);
            EXPECT_FALSE(glIsEnabled(GL_CULL_FACE));
        }
        elements(mode, count, type, data);
    }
    static void APIENTRY dispatch(GLuint x, GLuint y, GLuint z) {
        ++dispatches;
        compute(x, y, z);
    }
    FrameProbe() {
        surface = -1;
        draws = dispatches = plants = decals = 0;
        clear = std::exchange(glClear, clear_buffers);
        arrays = std::exchange(glDrawArrays, submit_arrays);
        elements = std::exchange(glDrawElements, submit_elements);
        compute = std::exchange(glDispatchCompute, dispatch);
    }
    ~FrameProbe() {
        glClear = clear;
        glDrawArrays = arrays;
        glDrawElements = elements;
        glDispatchCompute = compute;
    }
    FrameProbe(const FrameProbe&) = delete;
    FrameProbe& operator=(const FrameProbe&) = delete;
};

struct FrameScene {
    MigrationCapture capture{luminumbra_shieldrt::GlString(GL_RENDERER),
                             luminumbra_shieldrt::GlString(GL_VERSION)};
    Systems::SHIELD_WorldSystem world{nullptr, nullptr, Test::SyntheticTerrainParams(), 1337};
    entt::registry entities;
    Camera camera{{0, 0, 2}, {0, 1, 0}, -90, 0};
    RenderPipeline pipeline;
    Client::PresentationClock saved = Client::presentation_clock();

    FrameScene() {
        Client::presentation_clock().set_capture_tick(30, 30);
        pipeline.enable_static_model_content(false);
    }
    bool startup() {
        if (!pipeline.startup(64, 48, LUMINUMBRA_SOURCE_ROOT))
            return false;
        pipeline.set_far_world_mode(FarWorldMode::Legacy);
        pipeline.set_far_lod_enabled(false);
        pipeline.set_exposure_override(1.f);
        return true;
    }
    ~FrameScene() {
        Client::presentation_clock() = saved;
    }
    void render() {
        FrameProbe::surface = static_cast<GLint>(RenderProbe::Framebuffer(pipeline.gbuffer()));
        FrameProbe::scene_viewport = {};
        glViewport(3, 5, 7, 9);
        pipeline.render_frame(entities, world, camera, 0.f);
        pipeline.wait_for_world_readers();
        const auto width = static_cast<GLint>(pipeline.internal_width());
        const auto height = static_cast<GLint>(pipeline.internal_height());
        EXPECT_EQ(FrameProbe::scene_viewport, std::to_array<GLint>({0, 0, width, height}));
        EXPECT_EQ(state(GL_DRAW_FRAMEBUFFER_BINDING), 0);
        EXPECT_EQ(state(GL_READ_FRAMEBUFFER_BINDING), 0);
        EXPECT_EQ(state(GL_VERTEX_ARRAY_BINDING), 0);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }

    template<typename Pixel>
    std::vector<Pixel>
    plane(const std::string& label, GLuint image, GLenum format, GLenum type, const char* layout) {
        GLint w = 0, h = 0;
        glGetTextureLevelParameteriv(image, 0, GL_TEXTURE_WIDTH, &w);
        glGetTextureLevelParameteriv(image, 0, GL_TEXTURE_HEIGHT, &h);
        const auto width = static_cast<unsigned>(w);
        const auto height = static_cast<unsigned>(h);
        std::vector<Pixel> pixels(width * height);
        const auto bytes = std::as_bytes(std::span(pixels));
        glGetTextureImage(
            image, 0, format, type, static_cast<GLsizei>(bytes.size()), pixels.data());
        capture.plane(label, width, height, layout, width * sizeof(Pixel), bytes);
        return pixels;
    }
};

TEST(RhiMigration, StageOrderAndTargets) {
    luminumbra_shieldrt::HiddenGlContext context("stage-order");
    ASSERT_TRUE(context.ready()) << context.error();
    FrameScene scene;
    auto& pipeline = scene.pipeline;
    ASSERT_TRUE(scene.startup());
    pipeline.set_render_scale(1.f);
    pipeline.set_taau_enabled(false);
    GLdouble clear = 1;
    glGetDoublev(GL_DEPTH_CLEAR_VALUE, &clear);
    EXPECT_EQ(clear, 0.0);
    EXPECT_EQ(state(GL_CLIP_ORIGIN), GL_LOWER_LEFT);
    EXPECT_EQ(state(GL_CLIP_DEPTH_MODE), GL_ZERO_TO_ONE);
    EXPECT_EQ(state(GL_DEPTH_FUNC), GL_GREATER);
    const auto& g = pipeline.gbuffer();
    ASSERT_NE(RenderProbe::Framebuffer(g), 0u);
    FrameProbe probe;
    const std::vector<std::string> order{"shadow",
                                         "gbuffer",
                                         "plant_procgen",
                                         "ground_decals",
                                         "ssao",
                                         "ssao_blur",
                                         "lighting",
                                         "depth_blit_to_lighting",
                                         "skybox",
                                         "opaque_snapshot",
                                         "water",
                                         "waterfall",
                                         "glass_oit_accum",
                                         "glass_oit_resolve",
                                         "god_rays_opaque_snapshot",
                                         "god_rays",
                                         "foliage",
                                         "weather_opaque_snapshot",
                                         "weather_overlay",
                                         "froxel_inject",
                                         "froxel_integrate",
                                         "aerial",
                                         "taau_resolve",
                                         "luminance_meter",
                                         "particles",
                                         "lightning_overlay",
                                         "final_blit",
                                         "debug_view"};
    const auto frame = [&] {
        scene.render();
        EXPECT_EQ(pipeline.frame_stage_trace(), order);
        EXPECT_EQ(pipeline.get_last_render_pass_stats().final_blits, 1u);
    };
    const auto depth = [&](const char* label) {
        return scene.plane<float>(
            label, RenderProbe::DepthImage(g), GL_DEPTH_COMPONENT, GL_FLOAT, "D32F");
    };
    const auto albedo = [&](const char* label) {
        return scene.plane<Color>(
            label, RenderProbe::Name(g, g.albedo()), GL_RGBA, GL_UNSIGNED_BYTE, "RGBA8");
    };
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    frame();
    EXPECT_EQ(FrameProbe::plants, 0u);
    EXPECT_EQ(FrameProbe::decals, 0u);
    const auto sky = depth("empty");
    ASSERT_EQ(sky.size(), 64u * 48u);
    EXPECT_TRUE(std::ranges::all_of(sky, [](float d) { return d == 0.f; }));

    auto* plants = pipeline.plant_procgen();
    ASSERT_NE(plants, nullptr);
    const Vec3 color{.1f, .2f, .3f};
    plants->set_plants({{{-1, -1, 0}, {0, 0, 1}, {0, 0}, color},
                        {{1, -1, 0}, {0, 0, 1}, {0, 0}, color},
                        {{0, 1, 0}, {0, 0, 1}, {0, 0}, color}},
                       {0, 2, 1},
                       1);
    plants->set_enabled(true);
    frame();
    ASSERT_EQ(FrameProbe::plants, 1u);
    EXPECT_EQ(FrameProbe::decals, 0u);
    constexpr unsigned center = 24 * 64 + 32;
    const auto plant_depth = depth("plant_depth");
    ASSERT_GT(plant_depth.at(center), 0.f);
    const auto position = scene.plane<std::array<u16, 3>>(
        "position", RenderProbe::Name(g, g.position()), GL_RGB, GL_HALF_FLOAT, "RGB16F");
    const auto normal = scene.plane<Color>(
        "normal", RenderProbe::Name(g, g.normal()), GL_RGBA, GL_UNSIGNED_BYTE, "RGBA8");
    const auto material = scene.plane<std::array<u16, 2>>(
        "material", RenderProbe::Name(g, g.material()), GL_RG, GL_HALF_FLOAT, "RG16F");
    const auto base = albedo("base").at(center);
    EXPECT_NE(position.at(center)[2], 0u);
    EXPECT_EQ(normal.at(center)[3], 3u);
    EXPECT_EQ(material.at(center)[1], 0x3c00u); // Half-float AO of one.
    EXPECT_NEAR(base[1], 51, 1);

    ScentFieldRenderMirror scent;
    scent.resize(2);
    scent.origin_x = scent.origin_z = -1;
    scent.valid = scent.any_scent = true;
    for (std::size_t i = 0; i < scent.rg.size(); i += 2)
        scent.rg[i] = 1.f;
    pipeline.UpdateScentDecals(scent);
    frame();
    EXPECT_EQ(FrameProbe::plants, 2u);
    EXPECT_EQ(FrameProbe::decals, 1u);
    const auto tinted = albedo("tinted").at(center);
    EXPECT_NEAR(tinted[0] - base[0], 255 * .95 * .9 * .9, 1.5);
    EXPECT_NEAR(tinted[1] - base[1], 255 * .62 * .9 * .9, 1.5);
    EXPECT_NEAR(tinted[2] - base[2], 255 * .18 * .9 * .9, 1.5);
    EXPECT_EQ(depth("decal_depth"), plant_depth);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, RenderProbe::Framebuffer(g));
    expect_surface_outputs();
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);

    plants->set_enabled(false);
    pipeline.UpdateScentDecals({});
    frame();
    EXPECT_EQ(FrameProbe::plants, 2u);
    EXPECT_EQ(FrameProbe::decals, 1u);
    EXPECT_EQ(depth("skipped"), sky);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, RenderProbe::Framebuffer(g));
    EXPECT_EQ(state(GL_DRAW_BUFFER4), GL_COLOR_ATTACHMENT4);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    scene.capture.finish(
        FrameProbe::draws, FrameProbe::dispatches, "reversed/mrt4/motion", glGetError());
}

void expect_viewport(GLint width, GLint height) {
    std::array<GLint, 4> viewport{};
    glGetIntegerv(GL_VIEWPORT, viewport.data());
    EXPECT_EQ(viewport, std::to_array<GLint>({0, 0, width, height}));
}

Color window_pixel() {
    Color pixel{};
    glReadPixels(12, 10, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel.data());
    return pixel;
}

TEST(RhiMigration, FrameExitAndPreviewRedirect) {
    luminumbra_shieldrt::HiddenGlContext context("frame-output");
    ASSERT_TRUE(context.ready()) << context.error();
    FrameScene scene;
    auto& pipeline = scene.pipeline;
    pipeline.set_cloud_quality(1);
    ASSERT_TRUE(scene.startup());
    pipeline.set_cloud_state({.enabled = true});
    pipeline.set_time_of_day(.5f);
    pipeline.set_render_scale(.5f);
    pipeline.set_taau_enabled(true);
    ASSERT_NE(pipeline.gbuffer().owner, nullptr);
    const auto& resources = *pipeline.gbuffer().owner;
    FrameProbe probe;
    scene.render();
    const auto initial_cloud = resources.texture("cloud_halfres");
    ASSERT_TRUE(resources.valid(initial_cloud));
    ASSERT_TRUE(pipeline.taau_history_valid());
    const auto generation = pipeline.resize_generation();
    pipeline.on_resize(0, 32);
    pipeline.on_resize(64, 48);
    EXPECT_EQ(pipeline.resize_generation(), generation);
    EXPECT_TRUE(pipeline.taau_history_valid());

    Rhi::PreviewImage preview(Rhi::PreviewUse::World);
    ASSERT_TRUE(preview.ensure(40, 32));
    ASSERT_TRUE(preview.redirect(pipeline));
    ASSERT_TRUE(pipeline.has_offscreen_target());
    EXPECT_EQ(pipeline.resize_generation(), generation + 1);
    EXPECT_FALSE(pipeline.taau_history_valid());
    EXPECT_FALSE(resources.valid(initial_cloud));
    const auto target = preview.resources().fbo("target");
    const auto framebuffer = Resources::name(preview.resources(), target);
    ASSERT_NE(framebuffer, 0u);
    glClearNamedFramebufferfi(framebuffer, GL_DEPTH_STENCIL, 0, 1.f, 0);
    constexpr auto marker = std::to_array<float>({1, 0, 1, 1});
    glClearNamedFramebufferfv(framebuffer, GL_COLOR, 0, marker.data());
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glClearBufferfv(GL_COLOR, 0, marker.data());
    const auto sentinel = window_pixel();
    EXPECT_EQ(sentinel, std::to_array<u8>({255, 0, 255, 255}));

    scene.render();
    EXPECT_EQ(pipeline.get_last_render_pass_stats().final_blits, 1u);
    EXPECT_GT(pipeline.get_last_render_pass_stats().skybox_draws, 0u);
    EXPECT_TRUE(pipeline.taau_history_valid());
    EXPECT_EQ(window_pixel(), sentinel);
    const auto cloud = resources.texture("cloud_halfres");
    const auto dome = Resources::name(resources, cloud);
    ASSERT_NE(dome, 0u);
    const auto sky =
        scene.plane<std::array<u16, 4>>("dome", dome, GL_RGBA, GL_HALF_FLOAT, "RGBA16F");
    EXPECT_EQ(sky.size(), 20u * 16u);
    EXPECT_TRUE(std::ranges::any_of(sky, [](const auto& pixel) { return pixel[2] != 0; }));
    const auto color = Resources::name(preview.resources(), preview.texture());
    ASSERT_NE(color, 0u);
    const auto composed = scene.plane<Color>("preview", color, GL_RGBA, GL_UNSIGNED_BYTE, "RGBA8");
    ASSERT_EQ(composed.size(), 40u * 32u);
    EXPECT_TRUE(std::ranges::none_of(composed, [&](Color pixel) { return pixel == sentinel; }));
    EXPECT_TRUE(std::ranges::any_of(composed, [](Color pixel) { return pixel[2] > 0; }));
    glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
    std::vector<u32> packed(40 * 32);
    glReadPixels(0, 0, 40, 32, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8, packed.data());
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    scene.capture.plane(
        "preview_depth", 40, 32, "D24S8", 40 * sizeof(u32), std::as_bytes(std::span(packed)));
    EXPECT_TRUE(std::ranges::all_of(packed, [](u32 value) { return (value >> 8) == 0; }));

    pipeline.set_taau_enabled(false);
    pipeline.set_debug_view(DebugViewPass::Albedo);
    pipeline.set_cloud_quality(2);
    EXPECT_FALSE(resources.valid(cloud));
    scene.render();
    expect_viewport(40, 32);
    EXPECT_EQ(window_pixel(), sentinel);
    EXPECT_NE(scene.plane<Color>("debug", color, GL_RGBA, GL_UNSIGNED_BYTE, "RGBA8"), composed);
    const auto quarter = Resources::texture_name(resources, "cloud_halfres");
    ASSERT_NE(quarter, 0u);
    const auto reduced =
        scene.plane<std::array<u16, 4>>("quarter", quarter, GL_RGBA, GL_HALF_FLOAT, "RGBA16F");
    EXPECT_EQ(reduced.size(), 10u * 8u);

    // Neither the normal post draw nor its debug override can use the replacement
    // or the window until the host explicitly chooses a new destination.
    ASSERT_TRUE(preview.ensure(36, 24));
    EXPECT_FALSE(preview.resources().valid(target));
    const auto replacement = Resources::target_name(preview.resources(), "target");
    ASSERT_NE(replacement, 0u);
    glClearNamedFramebufferfv(replacement, GL_COLOR, 0, marker.data());
    scene.render();
    EXPECT_TRUE(pipeline.has_offscreen_target());
    EXPECT_EQ(pipeline.get_last_render_pass_stats().final_blits, 0u);
    EXPECT_EQ(window_pixel(), sentinel);
    const auto untouched =
        scene.plane<Color>("replacement",
                           Resources::name(preview.resources(), preview.texture()),
                           GL_RGBA,
                           GL_UNSIGNED_BYTE,
                           "RGBA8");
    EXPECT_TRUE(std::ranges::all_of(untouched, [&](Color pixel) { return pixel == sentinel; }));
    ASSERT_TRUE(preview.redirect(pipeline));
    preview.reset();
    EXPECT_FALSE(preview.redirect(pipeline));
    scene.render();
    EXPECT_EQ(pipeline.get_last_render_pass_stats().final_blits, 0u);
    EXPECT_EQ(window_pixel(), sentinel);
    {
        Rhi::PreviewImage temporary(Rhi::PreviewUse::World);
        ASSERT_TRUE(temporary.ensure(36, 24));
        ASSERT_TRUE(temporary.redirect(pipeline));
    }
    scene.render();
    EXPECT_EQ(pipeline.get_last_render_pass_stats().final_blits, 0u);
    EXPECT_EQ(window_pixel(), sentinel);
    pipeline.clear_offscreen_target();
    pipeline.set_cloud_quality(0);
    EXPECT_FALSE(resources.texture("cloud_halfres"));
    EXPECT_FALSE(resources.fbo("cloud_halfres"));
    EXPECT_FALSE(pipeline.has_offscreen_target());
    scene.render();
    expect_viewport(36, 24);
    EXPECT_EQ(pipeline.get_last_render_pass_stats().final_blits, 1u);
    EXPECT_NE(window_pixel(), sentinel);

    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    glEnable(GL_NONE); // Queue one invalid enum for the opt-in health check.
    EXPECT_EQ(pipeline.get_render_health_snapshot(false).gl_debug_errors, 0u);
    EXPECT_EQ(pipeline.get_render_health_snapshot(true).gl_debug_errors, 1u);
    EXPECT_EQ(pipeline.get_render_health_snapshot(true).gl_debug_errors, 0u);
    scene.capture.finish(
        FrameProbe::draws, FrameProbe::dispatches, "window/viewport36x24", glGetError());
}
} // namespace
