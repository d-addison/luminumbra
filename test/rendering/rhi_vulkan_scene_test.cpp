#include "rhi_vulkan_mirror.h"

#include "luminumbra_client/core/IsolationConfig.h"
#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/RenderContext.h"
#include "luminumbra_client/rendering/passes/SkyboxPass.h"
#include "luminumbra_client/rendering/passes/SsaoPass.h"
#include "luminumbra_client/rendering/passes/TaauPass.h"

// Whole production pass objects, run on OpenGL and then on Vulkan.
namespace VulkanTest {
namespace {
std::vector<float> ramp(int columns, int rows, int channels, float shift = 0) {
    std::vector<float> values;
    for (int y = 0; y < rows; ++y)
        for (int x = 0; x < columns; ++x)
            for (int c = 0; c < channels; ++c)
                values.push_back(c == 3
                                     ? 1.f
                                     : .1f + shift + .5f * float(x * (c + 1) % columns) / columns +
                                           .3f * float(y) / rows);
    return values;
}

struct RegistryPass {
    RenderResourceRegistry& registry;
    SsaoPass ssao;
    TaauPass taau;
    SkyboxPass sky;
    bool sky_ready = false;
    ~RegistryPass() {
        ssao.destroy_ssao(registry);
        taau.destroy(registry);
        if (sky_ready)
            sky.destroy_geometry();
    }
};
} // namespace

TEST_F(VulkanParity, AmbientOcclusionMatchesAtEveryQuality) {
    constexpr int w = 31, h = 17;
    // The frame sets the size before its passes; they inherit it on OpenGL.
    glViewport(0, 0, w, h);
    RegistryPass owned{registry, {}, {}, {}};
    auto& pass = owned.ssao;
    pass.init_shaders(LUMINUMBRA_SOURCE_ROOT);
    pass.init_ssao(registry, w, h);
    const auto& ssao = pass.ssao();
    ASSERT_TRUE(ssao.ssaoShader && ssao.gtaoShader && ssao.upsampleShader && ssao.blurShader);
    for (const auto* shader : {ssao.ssaoShader.get(),
                               ssao.gtaoShader.get(),
                               ssao.upsampleShader.get(),
                               ssao.blurShader.get()})
        ASSERT_NO_FATAL_FAILURE(add(*shader));

    // A step in depth across the image and a ledge along it, with sky on the left.
    std::vector<float> positions, depths;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const float z = (x < 15 ? -1.f : -1.4f) - (y > 9 ? .25f : 0.f);
            positions.insert(positions.end(), {float(x) * .03f, float(y) * .03f, z, 0});
            depths.push_back(x < 3 ? 0.f : .1f / -z);
        }
    Camera camera;
    RenderContext ctx;
    ctx.registry = &registry;
    ctx.occlusion = ssao.targets;
    ctx.camera = &camera;
    ctx.screen_width = w;
    ctx.screen_height = h;
    ctx.fullscreen.quad = quad;
    ctx.gbuffer_position = input("gbuffer_position", w, h, GL_RGBA32F, GL_RGBA, positions);
    ctx.fullscreen.sampled_depth = input("gbuffer_depth", w, h, GL_R32F, GL_RED, depths);
    // Tilted on purpose. For a normal straight at the camera ssao_gtao.frag takes the sign of a
    // product that is zero except for rounding, so any two drivers may shade it differently.
    ctx.gbuffer_normal = input("gbuffer_normal", 1, 1, GL_RGBA16F, GL_RGBA, {.62f, .41f, 0, 0});
    ctx.gbuffer_projection = camera.GetProjectionMatrix(w, h);
    ctx.gbuffer_inverse_projection = glm::inverse(ctx.gbuffer_projection);

    const auto& targets = ssao.targets;
    mirror(targets.raw, "ssao_raw");
    mirror(targets.blur, "ssao_blur");
    mirror(targets.half, "ssao_half");
    mirror(ssao.noise, "ssao_noise");
    ASSERT_TRUE(draws->bind_target(targets.raw_target, targets.raw));
    ASSERT_TRUE(draws->bind_target(targets.blur_target, targets.blur));
    ASSERT_TRUE(draws->bind_target(targets.half_target, targets.half));

    for (const bool ladder : {false, true})
        for (int quality = 0; quality <= 3; ++quality) {
            SCOPED_TRACE(testing::Message() << "quality " << quality << " ladder " << ladder);
            ctx.far_world_ladder = ladder;
            ctx.ssao_quality = quality;
            const auto run = [&] {
                pass.execute_ssao(ctx);
                pass.execute_blur(ctx);
            };
            run();
            const auto raw = gl_values(targets.raw), blur = gl_values(targets.blur);
            expect_detail(blur, .02f, "occlusion");
            on_vulkan(run);
            const auto label = "occlusion_" + std::to_string(quality) + (ladder ? "_ladder" : "");
            expect_same(vulkan_values(targets.raw), raw, .02f, (label + "_raw").c_str());
            expect_same(vulkan_values(targets.blur), blur, .02f, (label + "_blur").c_str());
        }
}

TEST_F(VulkanParity, TemporalResolveMatchesOverSeveralFrames) {
    for (const bool masked : {false, true}) {
        SCOPED_TRACE(masked ? "masked" : "plain");
        // The resolve and the copy back both pick nearest texels. A pick halfway between two
        // is a tie, which OpenGL leaves to the driver. At five to three neither way has one.
        constexpr int in_w = 12, in_h = 6, out_w = 20, out_h = 10;
        RegistryPass owned{registry, {}, {}, {}};
        auto& pass = owned.taau;
        pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
        pass.init(registry, out_w, out_h);
        ASSERT_TRUE(pass.shader() && pass.shader()->IsValid());
        ASSERT_NO_FATAL_FAILURE(add(*pass.shader()));

        RenderContext ctx;
        ctx.registry = &registry;
        ctx.screen_width = out_w;
        ctx.screen_height = out_h;
        ctx.internal_width = in_w;
        ctx.internal_height = in_h;
        ctx.fullscreen.quad = quad;
        ctx.prev_view_proj = glm::mat4(1);
        const auto scene =
            input("lit_scene_color", in_w, in_h, GL_RGBA16F, GL_RGBA, ramp(in_w, in_h, 4));
        ctx.fullscreen.scene.color = scene;
        std::vector<float> motion;
        for (int i = 0; i < in_w * in_h; ++i)
            motion.insert(motion.end(), {.04f, -.05f});
        ctx.motion_vectors = input("motion_vectors", in_w, in_h, GL_RG16F, GL_RG, motion);
        ctx.fullscreen.sampled_depth =
            input("gbuffer_depth", in_w, in_h, GL_R32F, GL_RED, ramp(in_w, in_h, 1));
        if (masked) {
            ctx.temporal_resolve = true;
            std::vector<float> reactive(in_w * in_h, 0.f);
            reactive[in_w * 2 + 4] = 1;
            // The masks are the registry's own images, as the resolve requires.
            ctx.transparency = Rhi::prepare_transparency_masks(registry, {in_w, in_h}, false);
            ASSERT_TRUE(ctx.transparency);
            glTextureSubImage2D(Resources::name(registry, ctx.transparency.reactive),
                                0,
                                0,
                                0,
                                in_w,
                                in_h,
                                GL_RED,
                                GL_FLOAT,
                                reactive.data());
            mirror(ctx.transparency.reactive, "mask.reactive");
            mirror(ctx.transparency.composition, "mask.composition");
            mirror(ctx.transparency.disocclusion, "mask.disocclusion");
        }
        GLuint scene_target = 0;
        glCreateFramebuffers(1, &scene_target);
        glNamedFramebufferTexture(
            scene_target, GL_COLOR_ATTACHMENT0, Resources::name(registry, scene), 0);
        ctx.fullscreen.scene.target = Resources::import_target(registry, "scene", scene_target);
        ASSERT_TRUE(draws->bind_target(ctx.fullscreen.scene.target, scene));
        const auto resolve_target = registry.fbo("taau.fbo");
        ASSERT_TRUE(resolve_target);
        draws->bind_empty_target(resolve_target);
        const std::array history{registry.texture("taau_history_0"),
                                 registry.texture("taau_history_1")};
        const std::array depth{registry.texture("taau_depth_0"), registry.texture("taau_depth_1")};
        for (int i = 0; i < 2; ++i) {
            mirror(history[i], "taau.history");
            mirror(depth[i], "taau.depth");
        }

        constexpr int frames = 4;
        const auto new_frame = [&](int frame) {
            const auto colors = ramp(in_w, in_h, 4, .05f * float(frame));
            glTextureSubImage2D(Resources::name(registry, scene),
                                0,
                                0,
                                0,
                                in_w,
                                in_h,
                                GL_RGBA,
                                GL_FLOAT,
                                colors.data());
        };
        struct Frame {
            std::vector<float> history, depth, scene, rejected;
        };
        std::vector<Frame> expected;
        for (int frame = 0; frame < frames; ++frame) {
            new_frame(frame);
            const auto bank = static_cast<std::size_t>(pass.history_state().write_index);
            pass.execute(ctx);
            ASSERT_TRUE(pass.history_valid()) << frame;
            expected.push_back(
                {gl_values(history[bank]), gl_values(depth[bank]), gl_values(scene), {}});
            if (masked)
                expected.back().rejected = gl_values(ctx.transparency.disocclusion);
        }
        expect_detail(expected.back().history, .1f, "history");
        // Blending must have happened, or the later frames would prove nothing.
        EXPECT_NE(expected[0].history, expected[3].history);

        pass.invalidate_history();
        for (int frame = 0; frame < frames; ++frame) {
            SCOPED_TRACE(frame);
            new_frame(frame);
            refresh(scene);
            const auto bank = static_cast<std::size_t>(pass.history_state().write_index);
            on_vulkan([&] { pass.execute(ctx); });
            ASSERT_TRUE(pass.history_valid());
            const auto label = (masked ? "masked_frame_" : "frame_") + std::to_string(frame);
            const auto& want = expected[static_cast<std::size_t>(frame)];
            expect_same(
                vulkan_values(history[bank]), want.history, .004f, (label + "_history").c_str());
            expect_same(vulkan_values(depth[bank]), want.depth, .0001f, (label + "_depth").c_str());
            expect_same(vulkan_values(scene), want.scene, .004f, (label + "_scene").c_str());
            if (masked)
                expect_same(vulkan_values(ctx.transparency.disocclusion),
                            want.rejected,
                            0,
                            (label + "_rejected").c_str());
        }
        glDeleteFramebuffers(1, &scene_target);
    }
}

TEST_F(VulkanParity, SkyDomeMatchesByDayDuskAndNight) {
    constexpr int w = 48, h = 32;
    // The frame sets the size before its passes; they inherit it on OpenGL.
    glViewport(0, 0, w, h);
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_GREATER);
    RegistryPass owned{registry, {}, {}, {}};
    auto& sky = owned.sky;
    sky.init_shader(LUMINUMBRA_SOURCE_ROOT);
    sky.init_geometry(&registry);
    owned.sky_ready = true;
    ASSERT_TRUE(sky.shader() && sky.shader()->IsValid());
    ASSERT_NO_FATAL_FAILURE(add(*sky.shader()));

    GLint dome_buffer = 0;
    glBindVertexArray(Resources::name(registry, sky.mesh().geometry));
    glGetVertexAttribiv(0, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &dome_buffer);
    glBindVertexArray(0);
    std::array<float, 108> dome{};
    glGetNamedBufferSubData(static_cast<GLuint>(dome_buffer), 0, sizeof(dome), dome.data());
    ASSERT_TRUE(draws->bind_dome(sky.mesh().geometry, dome));

    // The right side holds geometry nearer than the dome, so it must stay untouched.
    std::vector<float> marked, near_depth;
    for (int i = 0; i < w * h; ++i) {
        marked.insert(marked.end(), {.25f, .5f, .75f, 1});
        near_depth.push_back(i % w < w * 3 / 4 ? 0.f : .5f);
    }
    const auto color = input("sky_color", w, h, GL_RGBA16F, GL_RGBA, marked);
    const auto depth =
        input("sky_depth", w, h, GL_DEPTH_COMPONENT32F, GL_DEPTH_COMPONENT, near_depth);
    GLuint framebuffer_name = 0;
    glCreateFramebuffers(1, &framebuffer_name);
    glNamedFramebufferTexture(
        framebuffer_name, GL_COLOR_ATTACHMENT0, Resources::name(registry, color), 0);
    glNamedFramebufferTexture(
        framebuffer_name, GL_DEPTH_ATTACHMENT, Resources::name(registry, depth), 0);
    ASSERT_EQ(glCheckNamedFramebufferStatus(framebuffer_name, GL_FRAMEBUFFER),
              static_cast<GLenum>(GL_FRAMEBUFFER_COMPLETE));
    const auto sky_target = Resources::import_target(registry, "sky_target", framebuffer_name);
    ASSERT_TRUE(draws->bind_target(sky_target, color, depth));

    Camera camera;
    camera.Pitch = 20;
    camera.updateCameraVectors();
    Luminumbra::Client::ScenarioHarness::IsolationConfig isolation;
    WeatherRenderState weather;
    std::size_t drawn_domes = 0;
    RenderContext ctx;
    ctx.registry = &registry;
    ctx.screen_width = w;
    ctx.screen_height = h;
    ctx.weather_state = &weather;
    ctx.isolation = &isolation;
    ctx.skybox_draw_counter = &drawn_domes;
    ctx.time_seconds = 12;
    ctx.exposure = 1;
    // Exercise the exposed LUT as well as the fallback gradient in both dome paths.
    ctx.sky_view = input("sky_view_lut", 1, 1, GL_RGBA16F, GL_RGBA, {.04f, .03f, .02f, 1});
    ctx.transmittance = input("transmittance_lut", 1, 1, GL_RGBA16F, GL_RGBA, {1, .4f, .1f, 1});
    struct Moment {
        const char* name;
        float day, up;
        bool use_lut = false;
        float moon = 1;
        int quality = 1;
    };
    for (const auto [name, day, up, use_lut, moon, quality] :
         {Moment{"day", 1, .7f},
          Moment{"dusk", .3f, .02f},
          Moment{"dusk_lut", .3f, .02f, true},
          Moment{"night", 0, -.6f},
          Moment{"moonless", 0, -.6f, true, 0, 0}})
        for (const bool reduced : {false, true}) {
            SCOPED_TRACE(testing::Message() << name << (reduced ? " reduced" : ""));
            ctx.sky_lut_ready = use_lut;
            ctx.moon_illumination = moon;
            ctx.volumetric_quality = quality;
            const glm::vec3 toward_sun = glm::normalize(glm::vec3(1, up, .2f));
            ctx.sun.direction = -toward_sun;
            ctx.moon_direction = toward_sun;
            ctx.sun.intensity = day;
            ctx.sky_day_factor = day;
            const SkyboxPass::CallerState caller{
                .cull_enabled = false, .target = sky_target, .extent = {w, h}, .reduced = reduced};
            const auto reset = [&] {
                glTextureSubImage2D(Resources::name(registry, color),
                                    0,
                                    0,
                                    0,
                                    w,
                                    h,
                                    GL_RGBA,
                                    GL_FLOAT,
                                    marked.data());
            };
            reset();
            refresh(color);
            // The reduced dome leaves the depth test off; the next frame starts with it on.
            glEnable(GL_DEPTH_TEST);
            glDepthMask(GL_TRUE);
            sky.execute(ctx, camera, false, caller);
            const auto expected = gl_values(color);
            expect_detail(expected, .02f, "sky");
            on_vulkan([&] { sky.execute(ctx, camera, false, caller); });
            // Stars and cloud noise are hashed from the view ray, so a last-bit
            // difference between the two drivers moves single texels a little.
            expect_same(vulkan_values(color),
                        expected,
                        .02f,
                        (std::string("sky_") + name + (reduced ? "_reduced" : "")).c_str());
        }
    EXPECT_EQ(drawn_domes, 20u);
    glDeleteFramebuffers(1, &framebuffer_name);
}
} // namespace VulkanTest
