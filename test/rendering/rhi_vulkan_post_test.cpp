#include "rhi_vulkan_lockstep.h"

#include "luminumbra_client/core/IsolationConfig.h"
#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/GBufferTargets.h"
#include "luminumbra_client/rendering/PassShaderLayouts.h"
#include "luminumbra_client/rendering/RenderContext.h"
#include "luminumbra_client/rendering/passes/PostPass.h"
#include "luminumbra_client/rendering/passes/SkyboxPass.h"
#include "luminumbra_client/rendering/rhi/FrameStages.h"
#include "pass_resource_probe.h"

#include <GLFW/glfw3.h>

namespace VulkanTest {
namespace {
using namespace Luminumbra::Rendering;

// The last pass of a frame: bloom, then the graded picture in the window or a target.
class RhiVulkanPost : public VulkanLockstep {
protected:
    static constexpr unsigned wide = 48, high = 32;
    glm::ivec2 window{};
    GBuffer gbuffer;
    Rhi::LitScene lit;
    RenderContext context;
    PostPass pass;

    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(VulkanLockstep::SetUp());
        image_tolerance = 1.5f / 255; // Eight bits in the end, half precision before.
        glViewport(0, 0, wide, high);
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        glfwGetFramebufferSize(glfwGetCurrentContext(), &window.x, &window.y);
        open_window(unsigned(window.x), unsigned(window.y));
        pass.init(LUMINUMBRA_SOURCE_ROOT, registry);

        CreateGBufferTargets(gbuffer, registry, wide, high);
        lit.color = Rhi::create_color(registry,
                                      "post_test_scene",
                                      {wide, high},
                                      Rhi::ColorFormat::RGBA16,
                                      Rhi::Sampling::LinearClamp,
                                      "post_test_scene");
        lit.target = Rhi::create_color_target(
            registry, "post_test_scene", "post_test_scene", "post_test_scene");
        ASSERT_TRUE(gbuffer.target && lit.color && lit.target);

        // A gradient, one lamp far brighter than white, and sky (no depth) at the top.
        std::vector<float> colors, depths;
        for (unsigned y = 0; y < high; ++y)
            for (unsigned x = 0; x < wide; ++x) {
                const bool lamp = x > 19 && x < 25 && y > 9 && y < 15;
                const float level = lamp ? 12.f : 0.f;
                colors.insert(
                    colors.end(),
                    {level + float(x) / wide, level * .6f + float(y) / high, level * .3f + .2f, 1});
                depths.push_back(y > 23 ? 0.f : .1f + .01f * float(x % 7));
            }
        ASSERT_TRUE(Rhi::upload_color(registry, "post_test_scene", lit.color, colors));
        glTextureSubImage2D(RenderProbe::Name(gbuffer, gbuffer.depth()),
                            0,
                            0,
                            0,
                            wide,
                            high,
                            GL_DEPTH_COMPONENT,
                            GL_FLOAT,
                            depths.data());
        context.registry = &registry;
        context.fullscreen.scene = lit;
        context.fullscreen.quad = quad;
        context.fullscreen.sampled_depth = gbuffer.depth();
        context.internal_width = wide;
        context.internal_height = high;
        context.screen_width = static_cast<Luminumbra::u32>(window.x);
        context.screen_height = static_cast<Luminumbra::u32>(window.y);
    }
    void TearDown() override {
        pass.destroy(registry);
        VulkanLockstep::TearDown();
    }

    std::vector<std::byte> show(bool look_table, int quality) {
        bool shown = false;
        lockstep([&] { shown = pass.execute(context, context.presentation, look_table, quality); });
        EXPECT_TRUE(shown);
        std::vector<std::byte> picture(std::size_t(window.x * window.y) * 4);
        if (!context.presentation) {
            glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
            glReadPixels(0, 0, window.x, window.y, GL_RGBA, GL_UNSIGNED_BYTE, picture.data());
        }
        EXPECT_EQ(glGetError(), GLenum{GL_NO_ERROR});
        return picture;
    }
};

TEST_F(RhiVulkanPost, MatchesInTheWindowAtEveryBloomQuality) {
    const auto plain = show(false, 0);
    EXPECT_EQ(compared(), 1u);
    const auto soft = show(false, 1);
    EXPECT_NE(soft, plain) << "the lamp does not glow";
    EXPECT_NE(show(false, 2), soft) << "the wider filter was not used";
    EXPECT_NE(show(true, 0), plain) << "the look table was not used";
}

TEST_F(RhiVulkanPost, MatchesWithoutDepthAndInTheStudio) {
    const auto plain = show(false, 0);
    context.fullscreen.sampled_depth = {};
    EXPECT_NE(show(false, 0), plain) << "the sky was graded either way";
    context.static_studio = true;
    EXPECT_NE(show(false, 2), plain);
}

// Three destination pixels for each five of the source, so no sample lands on an edge.
TEST_F(RhiVulkanPost, MatchesInATargetOfAnotherSize) {
    constexpr Rhi::Extent small{30, 20};
    const auto color = Rhi::create_color(registry,
                                         "post_test_output",
                                         small,
                                         Rhi::ColorFormat::RGBA16,
                                         Rhi::Sampling::LinearClamp,
                                         "post_test_output");
    context.presentation = Rhi::create_color_target(
        registry, "post_test_output", "post_test_output", "post_test_output");
    ASSERT_TRUE(color && context.presentation);
    context.offscreen_active = true;
    context.offscreen_w = small.width;
    context.offscreen_h = small.height;
    (void)show(true, 2);
}

// Rain, snow and fog go over the finished scene and into the transparency masks.
TEST_F(RhiVulkanPost, MatchesWeatherOverTheScene) {
    SkyboxPass sky;
    sky.init_shader(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(sky.weather_shader() && sky.weather_shader()->IsValid());
    const auto plain = gl_values(lit.color);
    lit.opaque = Rhi::create_color(registry,
                                   "post_test_opaque",
                                   {wide, high},
                                   Rhi::ColorFormat::RGBA16,
                                   Rhi::Sampling::LinearClamp,
                                   "post_test_opaque");
    ASSERT_TRUE(lit.opaque);
    ASSERT_TRUE(Rhi::upload_color(registry, "post_test_opaque", lit.opaque, plain));
    glClearTexImage(RenderProbe::Name(gbuffer, gbuffer.normal()),
                    0,
                    GL_RGBA,
                    GL_FLOAT,
                    std::array{0.f, 1.f, 0.f, 1.f}.data());

    Camera camera;
    camera.Position = {1, 3, 6};
    context.camera = &camera;
    context.fullscreen.scene = lit;
    context.gbuffer_normal = gbuffer.normal();
    context.set_gbuffer_depth_contract(
        false, camera.GetProjectionMatrix(float(wide), float(high)), glm::vec2(0));
    context.transparency = Rhi::prepare_transparency_masks(registry, {wide, high}, false);
    ASSERT_TRUE(context.transparency);
    context.sun.direction = glm::normalize(glm::vec3(-1, -2, -.5f));
    context.time_seconds = 1.5f;
    WeatherRenderState weather;
    weather.driven = true;
    weather.wind_strength = .4f;
    context.weather_state = &weather;

    struct Sky {
        const char* name;
        WeatherType type;
        float rain, snow, fog, storm;
    };
    for (const auto& [name, type, rain, snow, fog, storm] :
         {Sky{"rain", WeatherType::Rain, .8f, 0, 0, .5f},
          Sky{"snow", WeatherType::Snow, 0, .9f, 0, 0},
          Sky{"fog", WeatherType::Fog, 0, 0, .7f, 0}}) {
        SCOPED_TRACE(name);
        context.weather_type = type;
        context.weather_intensity = 1;
        weather.rain_intensity = rain;
        weather.snow_intensity = snow;
        weather.fog_density = fog;
        weather.storm_intensity = storm;
        weather.wetness = rain;
        lockstep([&] { sky.execute_weather_overlay(context, camera); });
        EXPECT_NE(gl_values(lit.color), plain) << "the weather left no trace";
        EXPECT_EQ(glGetError(), GLenum{GL_NO_ERROR});
    }
}

// The dome drawn at a smaller size only fills the pixels that nothing covers.
TEST_F(RhiVulkanPost, MatchesTheSmallSkyBehindTheScene) {
    constexpr Rhi::Extent small{16, 32}; // One to three: samples stay off the texel edges.
    const auto clouds = Rhi::create_color(registry,
                                          "post_test_clouds",
                                          small,
                                          Rhi::ColorFormat::RGBA16,
                                          Rhi::Sampling::LinearClamp,
                                          "post_test_clouds");
    ASSERT_TRUE(clouds);
    std::vector<float> texels;
    for (unsigned i = 0; i < small.width * small.height; ++i)
        texels.insert(texels.end(), {.2f + .04f * float(i % small.width), .5f, .9f, 1});
    ASSERT_TRUE(Rhi::upload_color(registry, "post_test_clouds", clouds, texels));
    const std::filesystem::path root = LUMINUMBRA_SOURCE_ROOT;
    Shader shader((root / "res/shaders/ssao.vert").string().c_str(),
                  (root / "res/shaders/cloud_composite.frag").string().c_str());
    ASSERT_TRUE(shader.IsValid());
    ASSERT_TRUE(shader.ValidateLayout(*FindPassExpectedLayout("cloud_composite")));
    const auto before = gl_values(lit.color);
    lockstep([&] { SkyboxPass::composite(context, shader, clouds); });
    const auto after = gl_values(lit.color);
    const auto row = std::size_t{wide} * 4;
    ASSERT_EQ(after.size(), row * high);
    EXPECT_TRUE(std::equal(after.begin(), after.begin() + 24 * row, before.begin()))
        << "the sky covers the ground";
    EXPECT_FALSE(std::equal(after.begin() + 24 * row, after.end(), before.begin() + 24 * row));
}

// What a frame does: draw the dome small, stretch it over the scene, then reuse it.
TEST_F(RhiVulkanPost, MatchesASmallNightSkyThatIsKept) {
    const std::filesystem::path root = LUMINUMBRA_SOURCE_ROOT;
    SkyboxPass sky;
    sky.init_shader(root);
    sky.init_geometry(&registry);
    ASSERT_TRUE(sky.shader() && sky.shader()->IsValid());
    Shader shader((root / "res/shaders/ssao.vert").string().c_str(),
                  (root / "res/shaders/cloud_composite.frag").string().c_str());
    ASSERT_TRUE(shader.IsValid() &&
                shader.ValidateLayout(*FindPassExpectedLayout("cloud_composite")));
    auto clouds = Rhi::FrameStages::create_cloud(registry, {wide / 3, high}, 3);
    ASSERT_TRUE(clouds.target && clouds.color);

    Camera camera;
    camera.Pitch = 20;
    camera.updateCameraVectors();
    Luminumbra::Client::ScenarioHarness::IsolationConfig isolation;
    WeatherRenderState weather;
    std::size_t domes = 0;
    context.camera = &camera;
    context.weather_state = &weather;
    context.isolation = &isolation;
    context.skybox_draw_counter = &domes;
    context.time_seconds = 12;
    context.moon_illumination = 1;
    context.sky_day_factor = 0;
    context.sun.direction = glm::normalize(glm::vec3(-1, .6f, -.2f));
    context.moon_direction = -context.sun.direction;
    const auto before = gl_values(lit.color);
    for (const bool kept : {false, true}) {
        SCOPED_TRACE(kept ? "kept" : "drawn");
        bool reused = false;
        lockstep([&] {
            reused = sky.execute_dome(context,
                                      camera,
                                      {.cull_enabled = true,
                                       .target = clouds.target,
                                       .extent = clouds.extent,
                                       .reduced = true},
                                      clouds.color);
            SkyboxPass::composite(context, shader, clouds.color);
        });
        EXPECT_EQ(reused, kept);
        EXPECT_NE(gl_values(lit.color), before);
    }
    EXPECT_EQ(domes, 1u);
    Rhi::FrameStages::destroy_cloud(registry, clouds);
    sky.destroy_geometry();
}
} // namespace
} // namespace VulkanTest
