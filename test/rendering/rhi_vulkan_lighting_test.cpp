#include "rhi_vulkan_lockstep.h"

#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/LocalShadows.h"
#include "luminumbra_client/rendering/RenderContext.h"
#include "luminumbra_client/rendering/ShadowMap.h"
#include "luminumbra_client/rendering/passes/DebugViewPass.h"
#include "luminumbra_client/rendering/passes/LightingPass.h"
#include "pass_resource_probe.h"

#include <cmath>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <limits>
#include <optional>
#include <set>

namespace VulkanTest {
namespace {
using namespace Luminumbra::Rendering;

// A floor, a wall on the right and sky above, as the G-buffer holds them.
class RhiVulkanLighting : public VulkanLockstep {
protected:
    static constexpr int wide = 48, high = 32;

    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(VulkanLockstep::SetUp());
        image_tolerance = 2e-3f;
        relative_tolerance = 2e-3f; // Two steps at half precision.
        glViewport(0, 0, wide, high);
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_GREATER);

        camera.Position = {1, 3, 6};
        camera.Front = glm::normalize(glm::vec3(0.1f, -0.25f, -1));
        context.registry = &registry;
        context.camera = &camera;
        context.screen_width = context.internal_width = wide;
        context.screen_height = context.internal_height = high;
        context.set_gbuffer_depth_contract(
            false, camera.GetProjectionMatrix(float(wide), float(high)), glm::vec2(0));
        make_scene();
        make_shadows();

        pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
        pass.init_environment_brdf(registry);
        pass.init_lighting_fbo(registry, wide, high);
        ASSERT_TRUE(pass.lighting_fbo().scene.target);
        context.fullscreen.scene = registry.lit_scene();
        context.fullscreen.quad = quad;
    }

    void TearDown() override {
        glUseProgram(0);
        pass.reset_shader();
        pass.destroy_lighting_fbo(registry);
        pass.destroy_environment_brdf(registry);
        glDeleteFramebuffers(1, &surface);
        VulkanLockstep::TearDown();
    }

    void make_scene() {
        const auto view = camera.GetViewMatrix();
        const auto projection = camera.GetProjectionMatrix(float(wide), float(high));
        const auto back = glm::inverse(projection * view);
        std::vector<float> places, normals, colors, materials, depths, occlusion;
        for (int y = 0; y < high; ++y)
            for (int x = 0; x < wide; ++x) {
                const glm::vec2 at((float(x) + .5f) / wide * 2 - 1,
                                   (float(y) + .5f) / high * 2 - 1);
                const auto through = back * glm::vec4(at, .5f, 1);
                const auto ray = glm::normalize(glm::vec3(through) / through.w - camera.Position);
                const float to_floor = ray.y < 0 ? -camera.Position.y / ray.y : 1e9f;
                const float to_wall = ray.z < 0 ? (-5 - camera.Position.z) / ray.z : 1e9f;
                const bool wall = x > wide * 5 / 8 && to_wall < to_floor && y < high * 7 / 8;
                const float reach = wall ? to_wall : to_floor;
                if (reach > 200) {
                    for (auto* values : {&places, &normals, &colors})
                        values->insert(values->end(), {0, 0, 0, 0});
                    materials.insert(materials.end(), {0, 0});
                    depths.push_back(0);
                    occlusion.push_back(1);
                    continue;
                }
                const auto place = view * glm::vec4(camera.Position + ray * reach, 1);
                const auto clip = projection * place;
                grounds[std::size_t(y) * wide + std::size_t(x)] = camera.Position + ray * reach;
                places.insert(places.end(), {place.x, place.y, place.z, 1});
                auto normal = glm::mat3(view) * (wall ? glm::vec3(0, 0, 1) : glm::vec3(0, 1, 0));
                normal /= std::abs(normal.x) + std::abs(normal.y) + std::abs(normal.z);
                normals.insert(
                    normals.end(),
                    {normal.x * .5f + .5f, normal.y * .5f + .5f, 0, float((x / 6) % 4) / 255});
                colors.insert(
                    colors.end(),
                    {.2f + .6f * float(x) / wide, .5f, .3f, .15f + .8f * float(y) / high});
                materials.insert(materials.end(),
                                 {x % 12 < 4 ? 1.f : 0.f, 1 - float(y) / high / 3});
                depths.push_back(clip.z / clip.w);
                occlusion.push_back(1 - .4f * float(x % 7) / 7);
            }
        context.gbuffer_position =
            input("gbuffer_position", wide, high, GL_RGBA16F, GL_RGBA, places);
        context.gbuffer_normal = input("gbuffer_normal", wide, high, GL_RGBA8, GL_RGBA, normals);
        context.gbuffer_albedo = input("gbuffer_albedo", wide, high, GL_RGBA8, GL_RGBA, colors);
        context.gbuffer_material =
            input("gbuffer_material", wide, high, GL_RG16F, GL_RG, materials);
        context.ssao_blur = input("ssao_blur", wide, high, GL_R8, GL_RED, occlusion);
        const auto depth =
            input("gbuffer_depth", wide, high, GL_DEPTH_COMPONENT32F, GL_DEPTH_COMPONENT, depths);
        context.fullscreen.sampled_depth = depth;
        glCreateFramebuffers(1, &surface);
        glNamedFramebufferTexture(
            surface, GL_COLOR_ATTACHMENT0, Resources::name(registry, context.gbuffer_albedo), 0);
        glNamedFramebufferTexture(
            surface, GL_DEPTH_ATTACHMENT, Resources::name(registry, depth), 0);
        context.gbuffer_fbo = Resources::import_target(registry, "gbuffer", surface);
        // Four rows of properties for 256 materials. Every other material glows.
        std::vector<float> properties;
        for (int row = 0; row < 4; ++row)
            for (int i = 0; i < 256; ++i)
                properties.insert(properties.end(), {i % 2 ? .6f : .1f, .4f, .2f, 0});
        context.material_lut =
            input("material_lut", 256, 4, GL_RGBA8, GL_RGBA, properties, GL_NEAREST);
        std::vector<float> field;
        for (int i = 0; i < 16 * 16; ++i)
            field.insert(field.end(), {float(i % 5) / 4, float(i % 3) - 1});
        field_image = input("aether_field", 16, 16, GL_RG16F, GL_RG, field);
    }

    // Four maps with blocks in them. One texel covers a different area in each.
    void make_shadows() {
        constexpr int size = 32, layers = ShadowMap::CASCADE_COUNT;
        std::vector<float> depths, tints;
        for (int layer = 0; layer < layers; ++layer)
            for (int y = 0; y < size; ++y)
                for (int x = 0; x < size; ++x) {
                    const bool block = (x / 5 + y / 6 + layer) % 3 == 0;
                    depths.push_back(block ? .2f : 1.f);
                    tints.insert(tints.end(), {1, block ? .4f : 1.f, .7f, 1});
                }
        const auto array = [&](const char* name, GLenum internal, GLenum format, auto& values) {
            GLuint image = 0;
            glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &image);
            names.push_back(image);
            glTextureStorage3D(image, 1, internal, size, size, layers);
            glTextureSubImage3D(
                image, 0, 0, 0, 0, size, size, layers, format, GL_FLOAT, values.data());
            glTextureParameteri(image, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTextureParameteri(image, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            return RenderProbe::Array(registry, name, image);
        };
        context.shadow_depth_array =
            array("shadow_depth_array", GL_DEPTH_COMPONENT32F, GL_DEPTH_COMPONENT, depths);
        tint_image = array("shadow_tint_array", GL_RGBA8, GL_RGBA, tints);
        for (int i = 0; i < layers; ++i) {
            const float reach = 7.3f * float(1 << i);
            matrices.push_back(glm::ortho(-reach, reach, -reach, reach, -60.f, 60.f) *
                               glm::lookAt(glm::vec3(3, 8, 4), glm::vec3(0), glm::vec3(0, 1, 0)));
        }
        context.light_space_matrices = &matrices;
        context.cascade_splits = {8, 16, 40, 200};
    }

    std::vector<float> light(bool sky_follows) {
        lockstep([&] { pass.execute(context, {.depth_test_enabled = true}, sky_follows); });
        EXPECT_EQ(pass.depth_copied_from_gbuffer(), sky_follows);
        auto lit = gl_values(context.fullscreen.scene.color);
        const auto bright = [](float value) {
            return value > .01f;
        };
        EXPECT_GT(std::ranges::count_if(lit, bright), wide * high) << "the picture is black";
        EXPECT_EQ(glGetError(), GLenum{GL_NO_ERROR});
        return lit;
    }

    Camera camera;
    RenderContext context;
    LightingPass pass;
    std::vector<glm::mat4> matrices;
    std::vector<PointLight> lamps;
    std::vector<std::optional<glm::vec3>> grounds{std::size_t{wide} * high}; // empty for sky
    Rhi::TextureHandle field_image, tint_image;
    GLuint surface = 0;
};

TEST_F(RhiVulkanLighting, MatchesByDayWithEveryKindOfLight) {
    context.sun.direction = glm::normalize(glm::vec3(-3, -8, -4));
    context.sun.color = {3, 2.8f, 2.4f};
    context.sky_ambient_color = {.2f, .3f, .5f};
    const auto plain = light(false);
    const auto scene_color = [&] {
        return attachment(Resources::name(registry, context.fullscreen.scene.target),
                          GL_COLOR_ATTACHMENT0);
    };
    const auto plain_vk = vulkan_values(scene_color());

    // A uniform cloud field covers the projected sun rays of the entire scene.
    // Exercise the production texture and map bindings without any other changes.
    context.cloud_field.texture =
        input("cloud_field", 2, 2, GL_R32F, GL_RED, {.8f, .8f, .8f, .8f}, GL_LINEAR);
    context.cloud_field.map = {-1024, -1024, 1.f / 2048};
    context.cloud_state.enabled = context.cloud_state.shadow_enabled = true;
    context.cloud_state.plane_height = 900.f;
    context.cloud_state.sun_travel_dir = context.sun.direction;
    context.cloud_state.shadow_strength = .7f;
    const auto cloudy = light(false);
    const auto attenuation = [&](const auto& before, const auto& after) {
        ASSERT_EQ(before.size(), 4 * grounds.size());
        ASSERT_EQ(after.size(), before.size());
        std::size_t dimmed = 0;
        for (std::size_t i = 0; i < grounds.size(); ++i) {
            if (!grounds[i])
                continue;
            const float loss = before[4 * i + 1] - after[4 * i + 1];
            EXPECT_GE(loss, -.002f) << "pixel " << i;
            dimmed += loss > .01f;
        }
        EXPECT_GT(dimmed, 50u) << "cloud shadows must attenuate direct sun";
    };
    attenuation(plain, cloudy);
    attenuation(plain_vk, vulkan_values(scene_color()));

    context.shadow_tint_array = tint_image;
    context.snow_cover = .6f;
    context.aether_field = field_image;
    context.aether_active = context.aether_polarity_active = true;
    context.aether_extent = 16;
    context.aether_cell_size = 1;
    context.aether_world_origin = {-8, -8};
    for (const float x : {-2.f, 3.f}) {
        PointLight lamp{};
        lamp.position = {x, 1.5f, -2};
        lamp.color = {1, .5f, x > 0 ? .1f : .9f};
        lamp.radius = 9;
        lamp.intensity = 4;
        lamps.push_back(lamp);
    }
    context.point_lights = &lamps;
    context.strike_light_count = 1;
    const auto combined = light(false);
    EXPECT_NE(combined, plain);
    EXPECT_NE(combined, cloudy) << "the other lights were not used";
}

TEST_F(RhiVulkanLighting, MatchesByNight) {
    context.sun.direction = glm::normalize(glm::vec3(3, 8, 4));
    context.sun.color = {0, 0, 0};
    context.moon_light_dir = glm::normalize(glm::vec3(-3, -8, -4));
    context.moon_illumination = .8f;
    context.moon_radiance = {.4f, .5f, .7f};
    (void)light(false);
}

struct Post {
    glm::vec3 low, high;

    // How far along the ray it is, as a multiple of the ray's length.
    [[nodiscard]] std::optional<float> hit(glm::vec3 from, glm::vec3 ray, float grow = 0) const {
        const auto a = (low - grow - from) / ray, b = (high + grow - from) / ray;
        const auto in = glm::min(a, b), out = glm::max(a, b);
        const float enter = std::max({in.x, in.y, in.z}), leave = std::min({out.x, out.y, out.z});
        return enter < leave && enter > 0 ? std::optional(enter) : std::nullopt;
    }
};

// The image is computed here, apart from any draw: what each texel of the six views sees of
// a post and of the floor.
TEST_F(RhiVulkanLighting, APostTakesTheLightFromWhatIsBehindIt) {
    context.sun.direction = glm::normalize(glm::vec3(3, 8, 4));
    context.sun.color = {0, 0, 0};
    context.sky_ambient_color = {.2f, .3f, .5f};
    context.point_lights = &lamps;
    const auto dark = light(false);

    constexpr int size = 256;
    const auto shade = [&](const glm::vec3& at, const Post& post) {
        lamps = {{.position = at, .radius = 9, .color = {6, 5, 4}, .intensity = 4}};
        const auto faces = LocalShadowFaces(at, 9);
        std::vector<float> depths;
        for (const auto& face : faces) {
            const auto back = glm::inverse(face);
            for (int y = 0; y < size; ++y)
                for (int x = 0; x < size; ++x) {
                    const auto far_end = back * glm::vec4((float(x) + .5f) / size * 2 - 1,
                                                          (float(y) + .5f) / size * 2 - 1,
                                                          1,
                                                          1);
                    const auto ray = glm::vec3(far_end) / far_end.w - at;
                    float reach = post.hit(at, ray).value_or(1.f);
                    if (ray.y < 0)
                        reach = std::min(reach, -at.y / ray.y);
                    const auto clip = face * glm::vec4(at + ray * reach, 1);
                    depths.push_back(std::clamp(clip.z / clip.w * .5f + .5f, 0.f, 1.f));
                }
        }
        GLuint image = 0;
        glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &image);
        names.push_back(image);
        glTextureStorage3D(image, 1, GL_DEPTH_COMPONENT32F, size, size, 6);
        glTextureSubImage3D(
            image, 0, 0, 0, 0, size, size, 6, GL_DEPTH_COMPONENT, GL_FLOAT, depths.data());
        glTextureParameteri(image, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTextureParameteri(image, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        context.local_shadow = RenderProbe::Array(
            registry, ("local_shadow_" + std::to_string(names.size())).c_str(), image);
        context.local_shadow_matrices = &faces;

        context.local_shadow_light = -1;
        const auto open = light(false);
        context.local_shadow_light = 0;
        const auto shaded = light(false);
        context.local_shadow_light = -1;

        std::size_t behind = 0, clear = 0;
        for (std::size_t i = 0; i < grounds.size(); ++i) {
            if (!grounds[i])
                continue;
            const auto ray = *grounds[i] - at;
            const float without = dark[4 * i + 1], with = open[4 * i + 1], now = shaded[4 * i + 1];
            if (with - without < .02f)
                continue;
            EXPECT_GE(now, without - .01f) << "pixel " << i;
            EXPECT_LE(now, with) << "pixel " << i;
            // The foot of the wall is the edge of what the floor hides, and is soft as well.
            if (grounds[i]->y > .001f && grounds[i]->y < .08f)
                continue;
            // Within a few centimetres of the edge of the shadow either answer is right.
            if (const auto inner = post.hit(at, ray, -.08f); inner && *inner < .97f) {
                EXPECT_NEAR(now, without, .01f) << "pixel " << i << " is behind the post";
                ++behind;
            } else if (const auto outer = post.hit(at, ray, .08f); !outer || *outer > 1.03f) {
                EXPECT_EQ(now, with) << "pixel " << i << " has nothing before it";
                ++clear;
            }
        }
        EXPECT_GT(behind, 3u);
        EXPECT_GT(clear, 50u);
        return shaded;
    };
    {
        SCOPED_TRACE("low fire, post across the edge of two views");
        const glm::vec3 fire{0, .7f, 1};
        const auto first = shade(fire, {{.6f, 0, -.4f}, {1.2f, 1.2f, .2f}});
        SCOPED_TRACE("the post has moved");
        EXPECT_NE(shade(fire, {{-1.2f, 0, -.4f}, {-.6f, 1.2f, .2f}}), first);
    }
    {
        SCOPED_TRACE("light above, cover below");
        (void)shade({1, 3, -1}, {{.5f, 1.5f, -1.5f}, {1.5f, 1.7f, -.5f}});
    }
    {
        SCOPED_TRACE("post on the far side of the light");
        (void)shade({1, .7f, -3}, {{.6f, 0, -2.2f}, {1.4f, 1.4f, -1.8f}});
    }
    {
        SCOPED_TRACE("to the left");
        (void)shade({3, .7f, -1}, {{1.8f, 0, -1.5f}, {2.2f, 1.2f, -.5f}});
    }
    {
        SCOPED_TRACE("wall above a low light");
        (void)shade({4, .5f, -4.6f}, {{3, 1.2f, -5}, {5, 1.3f, -4.3f}});
    }
}

// The pass copies the depth of the scene and leaves the sky for the pass after it.
TEST_F(RhiVulkanLighting, MatchesWhenTheSkyFollows) {
    context.sun.direction = glm::normalize(glm::vec3(-3, -8, -4));
    context.sky_ambient_color = {.2f, .3f, .5f};
    (void)light(true);
    compare_image(
        attachment(Resources::name(registry, context.fullscreen.scene.target), GL_DEPTH_ATTACHMENT),
        0,
        "copied depth");
}

TEST_F(RhiVulkanLighting, MatchesASnapshotAndLightning) {
    context.sun.direction = glm::normalize(glm::vec3(-3, -8, -4));
    context.sky_ambient_color = {.2f, .3f, .5f};
    const auto before = light(false);
    lockstep([&] { pass.copy_lighting_color_to_opaque_texture(context); });
    EXPECT_EQ(gl_values(context.fullscreen.scene.opaque), before);

    LightningRenderState storm;
    storm.active = true;
    storm.pulse_intensity = 1.4f;
    storm.flashes.entries[0].strike_ndc = {.2f, .3f};
    storm.flashes.entries[0].pulse = 1;
    storm.flashes.entries[0].onscreen = true;
    storm.flashes.count = 1;
    storm.bolt_width_ndc = .03f;
    storm.bolt_glow_ndc = .1f;
    storm.ground_ndc = {.1f, -.3f};
    storm.ground_flash = .8f;
    storm.ground_inverse_depth = .1f; // In front of the wall for part of the way.
    for (const glm::vec2 corner :
         {glm::vec2(.33f, .97f), {.13f, .41f}, {.27f, .05f}, {.1f, -.3f}}) {
        auto& point = storm.bolt_points_ndc.emplace_back(corner);
        point.inverse_depth = .1f;
    }
    context.lightning_state = &storm;
    lockstep([&] { pass.execute_lightning_overlay(context); });
    EXPECT_NE(gl_values(context.fullscreen.scene.color), before) << "the strike left no trace";
    EXPECT_EQ(glGetError(), GLenum{GL_NO_ERROR});
}

// The views draw past the lockstep device on OpenGL, so each device runs a pass of its own
// here and the two pictures are compared.
TEST_F(RhiVulkanLighting, ShowsTheSameDebugViews) {
    const auto shown = input("debug_view",
                             wide,
                             high,
                             GL_RGBA8,
                             GL_RGBA,
                             std::vector<float>(std::size_t{wide} * high * 4, 0.f));
    GLuint frame = 0;
    glCreateFramebuffers(1, &frame);
    glNamedFramebufferTexture(frame, GL_COLOR_ATTACHMENT0, Resources::name(registry, shown), 0);
    context.presentation = Resources::import_target(registry, "debug_target", frame);
    context.offscreen_active = true;
    context.offscreen_w = wide;
    context.offscreen_h = high;
    context.sun.direction = glm::normalize(glm::vec3(-3, -8, -4));
    context.sun.color = {3, 2.8f, 2.4f};
    context.sky_ambient_color = {.2f, .3f, .5f};
    const auto depth = context.fullscreen.sampled_depth;

    auto& controls = DebugViewPass::controls();
    controls = {};
    {
        DebugViewPass opengl_view, vulkan_view;
        const auto open = [](DebugViewPass& view) {
            view.init_shader(LUMINUMBRA_SOURCE_ROOT);
            view.init_buffers();
        };
        open(opengl_view);
        {
            const Rhi::DeviceScope scope(*draws);
            open(vulkan_view);
        }
        std::set<std::vector<float>> pictures;
        const auto compare = [&](int mode) {
            SCOPED_TRACE("view " + std::to_string(mode));
            opengl_view.set_mode(mode);
            vulkan_view.set_mode(mode);
            // Copied before OpenGL draws, so Vulkan cannot show a picture it did not draw.
            begin_command();
            const auto drawn = mirror_target(context.presentation);
            for (const auto image :
                 {context.gbuffer_position, context.gbuffer_normal, context.gbuffer_albedo, depth})
                mirror_image(image, "Debug view input");
            glBindFramebuffer(GL_FRAMEBUFFER, frame);
            glViewport(0, 0, wide, high);
            opengl_view.execute(context);
            on_vulkan([&] { vulkan_view.execute(context); });
            compare_image(drawn, 1.5f / 255, "debug view");
            pictures.insert(gl_values(shown));
        };
        for (int mode = DebugViewPass::Albedo; mode <= DebugViewPass::Position; ++mode)
            compare(mode);

        controls.enabled = true;
        for (int mode = DebugViewPass::DirectSun; mode <= DebugViewPass::ShadowFootprint; ++mode) {
            if (!DebugViewPass::supported_contribution(mode))
                continue;
            controls.view = mode;
            (void)light(false);
            ASSERT_EQ(controls.contribution_view, mode);
            // The mirror gave Vulkan its own copy of the lighting term.
            ASSERT_TRUE(draws->texture(controls.contribution_image));
            glBindFramebuffer(GL_FRAMEBUFFER, frame);
            glViewport(0, 0, wide, high);
            compare(mode);
        }
        // Some terms are flat in this scene, such as the moon by day.
        EXPECT_GE(pictures.size(), 10u) << "the views must not all show the same picture";

        const Rhi::DeviceScope scope(*draws);
        // No scene was drawn for this view: the hatch must be drawn and the status explains it.
        controls.view = DebugViewPass::ActualMip;
        vulkan_view.execute(context);
        EXPECT_EQ(draws->last_refusal(), "");
        EXPECT_NE(controls.status.find("hatch=unavailable"), std::string::npos) << controls.status;
        vulkan_view.destroy_buffers();
        vulkan_view.reset_shader();
    }
    controls = {};
    glDeleteFramebuffers(1, &frame);
    EXPECT_EQ(glGetError(), GLenum{GL_NO_ERROR});
}
} // namespace
} // namespace VulkanTest
