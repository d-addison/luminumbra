#include "../support/UniqueTempPath.h"
#include "DisplayProbe.h"
#include "luminumbra_client/core/IsolationConfig.h"
#include "luminumbra_client/core/TimelapseVista.h"
#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/ExposureModel.h"
#include "luminumbra_client/rendering/FarWorldDepthPosition.h"
#include "luminumbra_client/rendering/FarWorldFog.h"
#include "luminumbra_client/rendering/FrameHealth.h"
#include "luminumbra_client/rendering/RenderResourceRegistry.h"
#include "luminumbra_client/rendering/SkyAtmosphereLut.h"
#include "luminumbra_client/rendering/SkyBandMetrics.h"
#include "luminumbra_client/rendering/SunLightModel.h"
#include "luminumbra_client/rendering/TimeOfDayModel.h"
#include "luminumbra_client/rendering/passes/LightingPass.h"
#include "luminumbra_client/rendering/passes/ParticlePass.h"
#include "luminumbra_client/rendering/passes/PlantProcgenPass.h"
#include "luminumbra_client/rendering/passes/SkyboxPass.h"
#include "luminumbra_common/core/IntegerPrimitives.h"
#include "pass_resource_probe.h"
#include "rendering/Shader.h"
#include "rhi_program_probe.h"

#include <gtest/gtest.h>

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <glad/glad.h>
#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace {
using namespace Luminumbra::Rendering;
using namespace Luminumbra::World;
using Luminumbra::Test::DisplayProbe;

class FarWorldFogGl : public ::testing::Test {
protected:
    static constexpr int extent = 9;
    static constexpr int center = extent * extent / 2;

    void SetUp() override {
        initialized = glfwInit() == GLFW_TRUE;
        ASSERT_TRUE(initialized);
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
        glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
        window = glfwCreateWindow(extent, extent, "far_world_fog", nullptr, nullptr);
        ASSERT_NE(window, nullptr);
        glfwMakeContextCurrent(window);
        loaded = gladLoadGLLoader(reinterpret_cast<GLADloadproc>(glfwGetProcAddress)) != 0;
        ASSERT_TRUE(loaded);
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_BLEND);
        glGenVertexArrays(1, &vao);
        glBindVertexArray(vao);
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        const auto output = Texture(GL_TEXTURE_2D, GL_RGBA32F, GL_RGBA, nullptr);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, output, 0);
        glDrawBuffer(GL_COLOR_ATTACHMENT0);
        ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER),
                  static_cast<GLenum>(GL_FRAMEBUFFER_COMPLETE));
        glViewport(0, 0, extent, extent);
    }

    void TearDown() override {
        if (loaded) {
            glUseProgram(0);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glBindVertexArray(0);
            for (const auto texture : allocated)
                glDeleteTextures(1, &texture);
            glDeleteFramebuffers(1, &fbo);
            glDeleteVertexArrays(1, &vao);
            EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
        }
        if (window)
            glfwDestroyWindow(window);
        if (initialized)
            glfwTerminate();
    }

    GLuint Texture(GLenum target, GLint internal, GLenum channels, const void* pixels) {
        const GLenum binding = target == GL_TEXTURE_3D         ? GL_TEXTURE_BINDING_3D
                               : target == GL_TEXTURE_2D_ARRAY ? GL_TEXTURE_BINDING_2D_ARRAY
                                                               : GL_TEXTURE_BINDING_2D;
        GLint previous = 0;
        glGetIntegerv(binding, &previous);
        GLuint texture = 0;
        glGenTextures(1, &texture);
        allocated.push_back(texture);
        glBindTexture(target, texture);
        if (target == GL_TEXTURE_2D)
            glTexImage2D(target, 0, internal, extent, extent, 0, channels, GL_FLOAT, pixels);
        else
            glTexImage3D(target, 0, internal, extent, extent, 4, 0, channels, GL_FLOAT, pixels);
        glTexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        if (target != GL_TEXTURE_2D)
            glTexParameteri(target, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
        glBindTexture(target, static_cast<GLuint>(previous));
        return texture;
    }

    std::unique_ptr<Shader> Production(const char* fragment, int first_unit = 0) {
        const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "res/shaders";
        auto shader = std::make_unique<Shader>((root / "fullscreen_tri.vert").string().c_str(),
                                               (root / fragment).string().c_str());
        EXPECT_TRUE(shader->IsValid()) << shader->Diagnostic();
        if (!shader->IsValid())
            return shader;
        shader->use();
        units.clear();
        // Every active sampler gets a complete texture on its own unit. This
        // also prevents cross-type sampler aliasing on branches the test disables.
        std::vector<glm::vec4> defaults(extent * extent * 4, glm::vec4(0, 0, 0, 1));
        int unit = first_unit;
        for (const auto& sampler : shader->Reflected().samplers) {
            const GLenum target = sampler.type == GL_SAMPLER_3D         ? GL_TEXTURE_3D
                                  : sampler.type == GL_SAMPLER_2D_ARRAY ? GL_TEXTURE_2D_ARRAY
                                                                        : GL_TEXTURE_2D;
            glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(unit));
            glBindTexture(target, Texture(target, GL_RGBA32F, GL_RGBA, defaults.data()));
            shader->setInt(sampler.name, unit);
            units.emplace(sampler.name, unit++);
        }
        shader->setMat4("u_inverseView", glm::mat4(1));
        shader->setVec3("u_viewPos", glm::vec3(0));
        if (std::string(fragment) == "volumetric_lighting.frag") {
            // Composition fixtures use fully lit analytic media by default.
            Input(*shader,
                  "u_skyViewLut",
                  GL_RGBA32F,
                  GL_RGBA,
                  std::vector<glm::vec4>(extent * extent, glm::vec4(.1f, .1f, .1f, 1)));
        }
        return shader;
    }

    void Bind(Shader& shader, const char* name, GLuint texture, GLenum target = GL_TEXTURE_2D) {
        const auto found = units.find(name);
        ASSERT_NE(found, units.end()) << name;
        glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(found->second));
        glBindTexture(target, texture);
        shader.setInt(name, found->second);
    }

    template<typename T>
    GLuint Input(Shader& shader,
                 const char* name,
                 GLint format,
                 GLenum channels,
                 const std::vector<T>& pixels) {
        const auto texture = Texture(GL_TEXTURE_2D, format, channels, pixels.data());
        Bind(shader, name, texture);
        return texture;
    }

    void Depth(Shader& shader, const char* name, const std::vector<float>& pixels) {
        const auto texture = Input(shader, name, GL_DEPTH_COMPONENT32F, GL_DEPTH_COMPONENT, pixels);
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER);
        const std::array<float, 4> border{};
        glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, border.data());
    }

    glm::vec4 Draw() {
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glm::vec4 pixel;
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glReadPixels(extent / 2, extent / 2, 1, 1, GL_RGBA, GL_FLOAT, glm::value_ptr(pixel));
        EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
        return pixel;
    }

    void Near(glm::vec4 actual, glm::vec4 expected, float tolerance = .003f) {
        for (int i = 0; i < 4; ++i) {
            EXPECT_TRUE(std::isfinite(actual[i]));
            EXPECT_NEAR(actual[i], expected[i], tolerance);
        }
    }

    // Independent double scalar projection expectation, including jitter.
    static float DepthAt(double axial, double plane) {
        return static_cast<float>(.1 * (plane / axial - 1) / (plane - .1));
    }

    void BindDaylight(Shader& shader, const SkyAtmosphereLut& sky, const SunGeometry& sun) {
        Bind(shader, "u_transmittanceLut", sky.transmittance_texture());
        Bind(shader, "u_skyViewLut", sky.sky_view_texture());
        shader.setVec3("u_sunDirection", -sun.direction);
        shader.setFloat("u_sunCosZenith", sun.upFactor);
        shader.setFloat("u_skyDayFactor", sun.skyDomeDayFactor);
        shader.setFloat("u_aerialMaxDistance", 3000);
        shader.setFloat("u_displayExposure", PostPass::cinematic_defaults().exposure);
        const auto projection = ReversedZPerspective(glm::radians(45.f), 1, .1f, 3200);
        shader.setMat4("u_inverseProjection", glm::inverse(projection));
    }

    // Aim the centre ray at a given elevation without changing range or azimuth.
    glm::vec4 HazeAt(Shader& shader, Camera& camera, float distance, float height) {
        camera.Pitch = glm::degrees(std::asin((height - camera.Position.y) / distance));
        camera.updateCameraVectors();
        shader.setVec3("u_viewPos", camera.Position);
        shader.setMat4("u_inverseView", glm::inverse(camera.GetViewMatrix()));
        Depth(shader, "gDepth", std::vector<float>(extent * extent, DepthAt(distance, 3200)));
        return Draw();
    }

    static glm::vec3 PositionAt(int x, int y, double axial, double fov, glm::vec2 jitter) {
        constexpr double pi = 3.14159265358979323846;
        const double scale = std::tan(fov * pi / 360);
        return {static_cast<float>(((x + .5) / extent * 2 - 1 + jitter.x) * axial * scale),
                static_cast<float>(((y + .5) / extent * 2 - 1 + jitter.y) * axial * scale),
                static_cast<float>(-axial)};
    }

    void DiffuseGround(Shader& shader) {
        Input(shader,
              "gPosition",
              GL_RGB32F,
              GL_RGB,
              std::vector<glm::vec3>(extent * extent, {0, 0, -10}));
        Input(shader,
              "gNormalMaterial",
              GL_RGBA32F,
              GL_RGBA,
              std::vector<glm::vec4>(extent * extent, {.5f, 1, 0, 0}));
        Input(shader, "u_ssao", GL_R32F, GL_RED, std::vector<float>(extent * extent, 1));
    }

    void CheckTwilightGround(bool vista);

    GLFWwindow* window = nullptr;
    bool initialized = false, loaded = false;
    GLuint vao = 0, fbo = 0;
    std::vector<GLuint> allocated;
    std::map<std::string, int> units;
};

// Links a full-screen display stage (post.frag unless named) for full-frame
// probes. A failed link fails the test.
std::unique_ptr<Shader> DisplayShader(const char* fragment = "post.frag") {
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "res/shaders";
    auto post = std::make_unique<Shader>((root / "fullscreen_tri.vert").string().c_str(),
                                         (root / fragment).string().c_str());
    EXPECT_TRUE(post->IsValid()) << post->Diagnostic();
    return post;
}

TEST_F(FarWorldFogGl, ValleyMistIntegratesOnlyTheVisiblePartOfTheLayer) {
    auto program = Production("volumetric_lighting.frag");
    ASSERT_TRUE(program->IsValid());
    program->setMat4("u_inverseProjection",
                     glm::inverse(ReversedZPerspective(glm::radians(45.f), 1, .1f, 3200)));
    program->setVec3("u_sunDirection", 1, 0, 0);
    program->setFloat("u_sunCosZenith", 0);
    program->setFloat("u_skyDayFactor", 1);
    program->setFloat("u_aerialDensity", 0); // Isolate the shipping mist defaults.
    Camera camera;
    struct Ray {
        float eye, end, distance, limit;
    };
    // Independently integrate the local profile by midpoint sampling. Cover
    // level, barely sloped, reversed, clipped and saturated sightlines.
    for (const Ray ray : {Ray{4, 4, 45, 1600},
                          Ray{4, 4, 1000, 1600},
                          Ray{17, 17, 100, 1600},
                          Ray{17, 17.001f, 100, 1600},
                          Ray{4, 64, 200, 1600},
                          Ray{64, 4, 200, 1600},
                          Ray{64, 4, 200, 100},
                          Ray{4, 64, 200, 100},
                          Ray{28, 36, 100, 1600}}) {
        SCOPED_TRACE(::testing::Message() << ray.eye << " to " << ray.end << " at " << ray.distance
                                          << " clipped to " << ray.limit);
        const double distance = std::min(ray.distance, ray.limit);
        constexpr int steps = 1024;
        double column = 0;
        for (int i = 0; i < steps; ++i) {
            const double t = (i + .5) * distance / (steps * ray.distance);
            const double y = ray.eye + t * (ray.end - ray.eye);
            const double h = std::clamp((y - 8) / 18, 0., 1.);
            column += (std::exp(-h) - std::exp(-1.)) / (1 - std::exp(-1.));
        }
        const double expected = std::min(.55, 1 - std::exp(-.0022 * distance * column / steps));
        camera.Position.y = ray.eye;
        program->setFloat("u_aerialMaxDistance", ray.limit);
        for (const bool ladder : {false, true}) {
            program->setInt("u_farWorldLadder", ladder ? 1 : 0);
            const auto veil = HazeAt(*program, camera, ray.distance, ray.end);
            EXPECT_NEAR(veil.a, expected, .0002);
        }
    }
}

TEST_F(FarWorldFogGl, DuskMistTurnsPeachTowardTheSunAndVioletAway) {
    auto program = Production("volumetric_lighting.frag");
    ASSERT_TRUE(program->IsValid());
    auto& shader = *program;
    shader.setMat4("u_inverseProjection",
                   glm::inverse(ReversedZPerspective(glm::radians(45.f), 1, .1f, 3200)));
    shader.setVec3("u_sunDirection", 1, 0, 0);
    shader.setFloat("u_sunCosZenith", 0);
    shader.setFloat("u_skyDayFactor", .34f);
    shader.setFloat("u_aerialMaxDistance", 3000);
    Input(shader,
          "u_transmittanceLut",
          GL_RGBA32F,
          GL_RGBA,
          std::vector<glm::vec4>(extent * extent, {1, .3f, .02f, 1}));
    // A uniform grey sky isolates the directional grade from the LUT's own hue.
    Camera camera;
    camera.Position = {0, 4, 0};
    camera.Yaw = 0;
    const auto toward = HazeAt(shader, camera, 200, 4);
    camera.Yaw = 180;
    const auto away = HazeAt(shader, camera, 200, 4);
    EXPECT_GT(toward.a, .1f);
    EXPECT_NEAR(away.a, toward.a, .0001f);
    EXPECT_GT(toward.r, toward.g);
    EXPECT_GT(toward.g, toward.b);
    EXPECT_GT(away.b, away.r);
    EXPECT_GT(away.r, away.g);
    EXPECT_GT(away.b, .35f);
    EXPECT_LE(std::max(toward.r, away.b), .5501f);

    // Above the layer the thin veil keeps more of the sky hue at long range.
    camera.Position.y = 40;
    const auto near_air = HazeAt(shader, camera, 200, 40);
    const auto far_air = HazeAt(shader, camera, 2400, 40);
    EXPECT_GT(far_air.a, near_air.a);
    EXPECT_GT(far_air.b, far_air.g);
    EXPECT_LT(far_air.b - far_air.g, near_air.b - near_air.g);
}

TEST_F(FarWorldFogGl, LowSunHazeKeepsTheSameGroundColourAcrossTheMistTop) {
    const auto sun = ComputeSunGeometry(.2f, -kSeasonalTiltAmplitude);
    SkyAtmosphereLut sky;
    ASSERT_TRUE(sky.initialize(-sun.direction));
    auto program = Production("volumetric_lighting.frag");
    ASSERT_TRUE(program->IsValid());
    BindDaylight(*program, sky, sun);
    Camera camera;
    camera.Position = {0, 170, 0};
    camera.Yaw = 45;
    auto grade = PostPass::cinematic_defaults();
    grade.exposure = AutoExposureForElevation(sun.upFactor);
    DisplayProbe display;
    const auto presented = [&](glm::vec4 veil, float ground) {
        const auto hdr = glm::mix(glm::vec3(ground), glm::vec3(veil), veil.a);
        return glm::vec3(display.pixel(glm::vec4(hdr, 1), grade));
    };
    for (const float distance : std::to_array({225.f, 350.f, 1000.f, 2000.f})) {
        SCOPED_TRACE(distance);
        const auto below = HazeAt(*program, camera, distance, 15);
        const auto above = HazeAt(*program, camera, distance, 27);
        EXPECT_GT(below.a, above.a);
        EXPECT_GT(above.a, 0.f);
        const auto soil = presented(below, .08f);
        const auto summit = presented(above, .08f);
        const auto lighter = presented(below, .12f);
        // Changing elevation should matter less than changing the ground reflectance.
        for (int channel = 0; channel < 3; ++channel) {
            EXPECT_LT(std::abs(summit[channel] - soil[channel]), lighter[channel] - soil[channel]);
        }
    }
}

TEST_F(FarWorldFogGl, DaylightHazeRetainsTerrainContrastAtKilometreRanges) {
    const auto sun = ComputeSunGeometry(0, -kSeasonalTiltAmplitude);
    SkyAtmosphereLut sky;
    ASSERT_TRUE(sky.initialize(-sun.direction));
    auto program = Production("volumetric_lighting.frag");
    ASSERT_TRUE(program->IsValid());
    BindDaylight(*program, sky, sun);
    Camera camera;
    camera.Position = {60, 120, 60};
    camera.Yaw = 200;
    const auto grade = PostPass::cinematic_defaults();
    DisplayProbe display;
    const float mean_density = (1.f - std::exp(-120.f / 250.f)) / (120.f / 250.f);
    for (const float distance : std::to_array({1000.f, 2000.f, 3000.f})) {
        SCOPED_TRACE(distance);
        const auto veil = HazeAt(*program, camera, distance, 0);
        EXPECT_NEAR(veil.a, 1.f - std::exp(-distance * .00045f * mean_density), .0001f);
        const auto contrast = [&](glm::vec3 air) {
            const auto show = [&](float level) {
                const auto hdr = glm::mix(glm::vec3(level), air, veil.a);
                const auto rgb = glm::vec3(display.pixel(glm::vec4(hdr, 1), grade));
                return glm::dot(rgb, glm::vec3(.2126f, .7152f, .0722f));
            };
            return show(.30f) - show(.08f);
        };
        // The same opacity of the brightest diffuse mist is a reference for
        // how much material contrast should survive the filmic shoulder.
        EXPECT_GT(veil.g, 0.f);
        EXPECT_GE(contrast(glm::vec3(veil)), contrast(glm::vec3(kMistRadiance / grade.exposure)));

        // Above the extinction gate the artist's scatter scale is a linear gain.
        program->setFloat("u_inscatterStrength", 60.f / 16.f);
        const auto dimmed = Draw();
        Near(dimmed, glm::vec4(glm::vec3(veil) / 16.f, veil.a), .0001f);
        program->setFloat("u_inscatterStrength", 60);
    }
}

TEST_F(FarWorldFogGl, StormDuskMistLosesTheClearSunTintWithoutChangingOpacityOrLuma) {
    const auto sun = ComputeSunGeometry(.24f, -kSeasonalTiltAmplitude);
    SkyAtmosphereLut sky;
    ASSERT_TRUE(sky.initialize(-sun.direction));
    auto program = Production("volumetric_lighting.frag");
    ASSERT_TRUE(program->IsValid());
    auto& shader = *program;
    Bind(shader, "u_transmittanceLut", sky.transmittance_texture());
    Bind(shader, "u_skyViewLut", sky.sky_view_texture());
    shader.setVec3("u_sunDirection", -sun.direction);
    shader.setFloat("u_sunCosZenith", sun.upFactor);
    shader.setFloat("u_skyDayFactor", sun.skyDomeDayFactor);
    shader.setFloat("u_aerialMaxDistance", 3000);
    shader.setMat4("u_inverseProjection",
                   glm::inverse(ReversedZPerspective(glm::radians(45.f), 1, .1f, 3000)));
    Depth(shader, "gDepth", std::vector<float>(extent * extent, DepthAt(2000, 3000)));
    constexpr glm::vec3 weights(.2126f, .7152f, .0722f);
    float worst = 0;
    for (const float yaw : {35.f, 120.f, 240.f}) {
        Camera camera;
        camera.Yaw = yaw;
        camera.Pitch = -2;
        camera.Position = {8, 19.1f, 8};
        camera.updateCameraVectors();
        shader.setMat4("u_inverseView", glm::inverse(camera.GetViewMatrix()));
        shader.setVec3("u_viewPos", camera.Position);
        shader.setFloat("u_stormIntensity", 0);
        const auto clear = Draw();
        shader.setFloat("u_stormIntensity", 1);
        const auto storm = Draw();
        EXPECT_GT(storm.a, .5f);
        EXPECT_FLOAT_EQ(storm.a, clear.a);
        EXPECT_NEAR(glm::dot(glm::vec3(storm - clear), weights), 0, .001f);
        const auto chroma = [](glm::vec4 c) {
            return (std::max({c.r, c.g, c.b}) - std::min({c.r, c.g, c.b})) * 255;
        };
        EXPECT_GT(chroma(clear), 18);
        worst = std::max(worst, chroma(storm));
        EXPECT_LE(chroma(storm), 8)
            << "storm fog RGB " << storm.r << " " << storm.g << " " << storm.b;
    }
    RecordProperty("storm_chroma", std::to_string(worst));
}

TEST_F(FarWorldFogGl, ProductionMistUsesSkyLightAndNightExtinctionIsNeutral) {
    DisplayProbe display;
    auto program = Production("volumetric_lighting.frag");
    ASSERT_TRUE(program->IsValid());
    auto& shader = *program;
    Input(shader,
          "u_transmittanceLut",
          GL_RGBA32F,
          GL_RGBA,
          std::vector<glm::vec4>(extent * extent, glm::vec4(1)));
    const auto projection = ReversedZPerspective(glm::radians(45.0f), 1, .1f, 2000);
    shader.setMat4("u_inverseProjection", glm::inverse(projection));
    Depth(shader, "gDepth", std::vector<float>(extent * extent, DepthAt(500, 2000)));
    shader.setFloat("u_aerialDensity", .00045f);
    shader.setFloat("u_inscatterStrength", 60);
    shader.setVec3("u_sunDirection", 0, 1, 0);
    float sunset = 0;
    float twilight = 0;
    // Eight fixed solar states, two mist densities, both depth/composition paths.
    for (const float degrees : {24.4f, 20.0f, 8.0f, 2.0f, -2.0f, -5.0f, -16.3f, -30.9f}) {
        const float elevation = std::sin(glm::radians(degrees));
        const float day = glm::smoothstep(-.22f, .34f, elevation);
        shader.setFloat("u_sunCosZenith", elevation);
        shader.setFloat("u_skyDayFactor", day);
        const float sky = degrees == -5.0f ? .001f : .004f;
        Input(shader,
              "u_skyViewLut",
              GL_RGBA32F,
              GL_RGBA,
              std::vector<glm::vec4>(extent * extent, glm::vec4(sky, sky, sky, 1)));
        const float radiance = sky * 60 * day;
        for (const float density : {0.0f, .022f}) {
            shader.setFloat("u_groundFogDensity", density);
            for (const bool ladder : {false, true}) {
                shader.setInt("u_farWorldLadder", ladder ? 1 : 0);
                for (const bool froxel_on : {false, true}) {
                    shader.setInt("u_volumetricMode", froxel_on ? 1 : 0);
                    const auto actual = Draw();
                    const float luma =
                        glm::dot(glm::vec3(actual), glm::vec3(.2126f, .7152f, .0722f));
                    EXPECT_LE(luma, radiance + 2e-5f);
                    const float ground_fog =
                        std::min(ValleyMistDensity(500, density, 1, elevation, day), .55f);
                    const float fog = std::max(1 - std::exp(-500 * .00045f), ground_fog);
                    const float expected_alpha = fog * AerialLitOpacity(radiance);
                    EXPECT_NEAR(actual.a, expected_alpha, 2e-5f);
                    // Independent devel envelope: colour bounds alone cannot
                    // prevent a bright, opaque twilight veil. Red without the gate.
                    if (degrees >= -5 && degrees <= 8) {
                        const float devel_mist = (1 - std::exp(-500 * density)) *
                                                 (1 - glm::smoothstep(.08f, .42f, elevation)) * day;
                        const float devel_alpha =
                            std::max(1 - std::exp(-500 * .00045f), std::min(devel_mist, .9f));
                        EXPECT_LE(actual.a, devel_alpha + 2e-5f);
                    }
                    const auto mist = LitValleyMist(glm::vec3(radiance), glm::vec3(1));
                    // Mist supplies the colour in proportion to the opacity it supplies.
                    const auto expected_color = glm::mix(
                        glm::vec3(radiance), mist, std::clamp(ground_fog / fog, 0.0f, 1.0f));
                    for (int channel = 0; channel < 3; ++channel) {
                        EXPECT_NEAR(actual[channel], expected_color[channel], 2e-5f);
                    }
                    if (degrees >= 20) {
                        // The legacy veil was a display colour. Compare it with
                        // the presented mist at neutral exposure.
                        const auto mapped = glm::vec3(display.pixel(glm::vec4(radiance)));
                        const auto legacy_color =
                            glm::mix(mapped,
                                     glm::mix(glm::vec3(.82f, .84f, .90f), glm::vec3(1), .35f),
                                     std::clamp(ground_fog / .9f, 0.0f, 1.0f) * .7f);
                        const auto shown = glm::vec3(display.pixel(actual));
                        const float change = glm::dot(glm::abs(shown - legacy_color),
                                                      glm::vec3(.2126f, .7152f, .0722f)) *
                                             actual.a;
                        EXPECT_LE(change, 3.0f / 255.0f);
                    }
                    const float ground = degrees == -5.0f ? 48.9f / 255.0f : 100.0f / 255.0f;
                    const float composed = ground * (1 - actual.a) + luma * actual.a;
                    if (day == 0) {
                        EXPECT_EQ(actual.a, 0);
                        EXPECT_EQ(composed, ground);
                    }
                    if (density > 0 && !ladder && !froxel_on && degrees == 2) {
                        sunset = composed;
                    }
                    if (density > 0 && !ladder && !froxel_on && degrees == -5) {
                        twilight = composed;
                    }
                }
            }
        }
    }
    ASSERT_GT(sunset, 0);
    EXPECT_GE(twilight / sunset, .40f);
    // Emitting media retain their own opacity even with very weak night light.
    shader.setFloat("u_skyDayFactor", 0);
    shader.setInt("u_farWorldLadder", 1);
    shader.setInt("u_volumetricMode", 1);
    Bind(shader,
         "u_froxelIntegrated",
         Texture(GL_TEXTURE_3D,
                 GL_RGBA32F,
                 GL_RGBA,
                 std::vector<glm::vec4>(extent * extent * 4, glm::vec4(.001f, .001f, .001f, .5f))
                     .data()),
         GL_TEXTURE_3D);
    const auto emitting = Draw();
    EXPECT_NEAR(emitting.a, .5f, 2e-5f);
    EXPECT_GT(emitting.r, 0);
}

TEST_F(FarWorldFogGl, ProductionNightRetainsOuterFadeAndFroxelOpacity) {
    auto program = Production("volumetric_lighting.frag");
    ASSERT_TRUE(program->IsValid());
    auto& shader = *program;
    shader.setFloat("u_skyDayFactor", 0);
    shader.setFloat("u_aerialDensity", .002f);
    shader.setMat4("u_inverseProjection",
                   glm::inverse(ReversedZPerspective(glm::radians(45.0f), 1, .1f, 32768)));
    // Bounded product: two volumes, both composition/depth paths, four ranges.
    for (const float transmittance : {1.0f, .5f}) {
        const glm::vec4 volume(.001f, .001f, .001f, transmittance);
        Bind(shader,
             "u_froxelIntegrated",
             Texture(GL_TEXTURE_3D,
                     GL_RGBA32F,
                     GL_RGBA,
                     std::vector<glm::vec4>(extent * extent * 4, volume).data()),
             GL_TEXTURE_3D);
        for (const bool froxel_on : {false, true}) {
            shader.setInt("u_volumetricMode", froxel_on ? 1 : 0);
            for (const bool ladder : {false, true}) {
                shader.setInt("u_farWorldLadder", ladder ? 1 : 0);
                for (const float distance : {500.0f, .95f * 16384, 16384.0f, 17000.0f}) {
                    SCOPED_TRACE(::testing::Message() << transmittance << ' ' << froxel_on << ' '
                                                      << ladder << ' ' << distance);
                    Depth(shader,
                          "gDepth",
                          std::vector<float>(extent * extent, DepthAt(distance, 32768)));
                    const auto actual = Draw();
                    const auto expected = ComposeFinalFog(
                        1, glm::vec3(0), froxel_on, volume, distance, ladder, .94f, 0);
                    Near(actual, expected, 2e-4f);
                    if (ladder && distance >= 16384) {
                        EXPECT_GE(actual.a, .95f);
                    }
                    if (distance == 500 && !froxel_on) {
                        EXPECT_EQ(actual.a, 0);
                    }
                    if (distance == 500 && froxel_on) {
                        EXPECT_NEAR(actual.a, 1 - transmittance, 2e-5f);
                    }
                }
            }
        }
    }
}

TEST_F(FarWorldFogGl, LunarRimTracksPhaseAndOnlyLightsGrazingSilhouettes) {
    auto shader = Production("lighting_pass.frag");
    ASSERT_TRUE(shader->IsValid());
    DiffuseGround(*shader);
    // A completely rough receiver under an unobstructed moon. Isolate the
    // extra radiance by subtracting the low-detail draw of the same surface.
    Input(
        *shader, "gMetallicAO", GL_RG32F, GL_RG, std::vector<glm::vec2>(extent * extent, {0, -2}));
    shader->setVec3("u_sun.direction", 0, 1, 0);
    shader->setVec3("u_sun.color", glm::vec3(0));
    shader->setVec3("u_moonRadiance", MoonKeyRadiance({.40f, .52f, .92f}, .8f));
    const auto rim = [&](glm::vec2 normal, float phase, float toward) {
        Input(*shader,
              "gNormalMaterial",
              GL_RGBA32F,
              GL_RGBA,
              std::vector<glm::vec4>(extent * extent, glm::vec4(normal, 0, 0)));
        shader->setVec3("u_moonDir", -toward, -.8f, 0);
        shader->setFloat("u_moonIllum", phase);
        shader->setInt("u_nightDetail", 0);
        const auto base = Draw();
        shader->setInt("u_nightDetail", 1);
        return Draw() - base;
    };
    // Octahedral +X grazes the view along +Z. +Y is flat, +Z faces the eye.
    const auto edge = rim({1, .5f}, 1, .6f);
    EXPECT_GT(edge.r, .02f);
    EXPECT_GT(edge.b, edge.g);
    EXPECT_GT(edge.g, edge.r);
    Near(rim({1, .5f}, .5f, .6f), .5f * edge, 1e-5f);
    Near(rim({1, .5f}, 0, .6f), glm::vec4(0), 1e-6f);
    Near(rim({1, .5f}, 1, -.6f), glm::vec4(0), 1e-6f);
    Near(rim({.5f, 1}, 1, .6f), glm::vec4(0), 1e-6f);
    Near(rim({.5f, .5f}, 1, .6f), glm::vec4(0), 1e-6f);
}

TEST_F(FarWorldFogGl, LivingMaskFadesWithDuskAndLeavesOrdinaryEmissionAlone) {
    auto shader = Production("lighting_pass.frag");
    ASSERT_TRUE(shader->IsValid());
    DiffuseGround(*shader);
    shader->setInt("u_authoredEnabled", 1);
    shader->setVec3("u_sun.color", glm::vec3(0));
    shader->setVec3("u_moonDir", 0, -1, 0);
    shader->setFloat("u_moonIllum", 0);
    Input(
        *shader, "gMetallicAO", GL_RG32F, GL_RG, std::vector<glm::vec2>(extent * extent, {0, -2}));
    const glm::vec3 teal(.36f, 1.53f, 1.44f);
    const auto emission = [&](float tag, float down) {
        shader->setVec3("u_sun.direction", std::sqrt(1 - down * down), down, 0);
        const auto draw = [&](glm::vec3 mask) {
            Input(*shader,
                  "u_authoredSurface",
                  GL_RGBA32F,
                  GL_RGBA,
                  std::vector<glm::vec4>(extent * extent, glm::vec4(mask, tag)));
            return Draw();
        };
        const auto dark = draw(glm::vec3(0));
        return draw(teal) - dark;
    };
    Near(emission(17, -.8f), glm::vec4(0));
    Near(emission(17, .175f), glm::vec4(.5f * teal, 0));
    Near(emission(17, .8f), glm::vec4(teal, 0));
    Near(emission(1, -.8f), glm::vec4(teal, 0));
}

TEST_F(FarWorldFogGl, ProductionMoonlitGroundIsDimAndKeepsMaterialChroma) {
    auto program = Production("lighting_pass.frag");
    ASSERT_TRUE(program->IsValid());
    auto& shader = *program;
    // The filmic curve compresses daylight more on bright ground. Include
    // the flat stone, grass and sand from g_buffer.frag alongside the two
    // TwilightScene cards and the textured soil and grass samples.
    const std::array<glm::vec3, 7> albedos{{{.18f, .10f, .025f},
                                            {.025f, .18f, .015f},
                                            glm::vec3(.12f),
                                            glm::vec3(.30f),
                                            glm::vec3(.5f),
                                            {.2f, .6f, .15f},
                                            {.9f, .8f, .5f}}};
    const glm::vec3 weights(.2126f, .7152f, .0722f);
    DisplayProbe post;
    auto grade = PostPass::cinematic_defaults();
    const auto display = [&] {
        return post.pixel(Draw(), grade);
    };
    DiffuseGround(shader);
    for (int index = 0; index < 4; ++index) {
        shader.setMat4("u_lightSpaceMatrices[" + std::to_string(index) + "]", glm::mat4(1));
    }
    const auto projection = ReversedZPerspective(glm::radians(45.0f), 1, .1f, 2000);
    shader.setMat4("u_gbufferInverseProjection", glm::inverse(projection));
    Depth(shader, "u_sceneDepth", std::vector<float>(extent * extent, DepthAt(10, 2000)));
    // Exercise the release timelapse's midnight elevation as well as the
    // overhead extreme on both position backends and near/distant receivers.
    const float midnight = -ComputeSunGeometry(.5f, -kSeasonalTiltAmplitude).upFactor;
    for (const auto& albedo : albedos) {
        Input(shader,
              "gAlbedoRoughness",
              GL_RGBA32F,
              GL_RGBA,
              std::vector<glm::vec4>(extent * extent, glm::vec4(albedo, 1)));
        for (const bool ladder : {false, true}) {
            shader.setInt("u_farWorldLadder", ladder ? 1 : 0);
            for (const bool distant : {false, true}) {
                Input(shader,
                      "gMetallicAO",
                      GL_RG32F,
                      GL_RG,
                      std::vector<glm::vec2>(extent * extent, {0, distant ? -2.0f : 1.0f}));
                // Compare the same material, receiver and grade at +24 degrees,
                // using the production daylight hue, ambient and automatic exposure.
                const float day_up = std::sin(glm::radians(24.0f));
                shader.setVec3("u_sun.direction", std::sqrt(1 - day_up * day_up), -day_up, 0);
                shader.setVec3("u_sun.color",
                               SunBaseHue() * SunIrradiance(glm::vec3(1), glm::vec3(1), day_up));
                shader.setVec3("u_skyAmbientColor", glm::vec3(.1f, .15f, .2f) * glm::pi<float>());
                grade.exposure = AutoExposureForElevation(day_up);
                const float day_luma = 255 * glm::dot(glm::vec3(display()), weights);
                ASSERT_GT(day_luma, 0);
                shader.setVec3("u_sun.color", glm::vec3(0));
                glm::vec4 moonless(0);
                for (const float phase : {0.0f, .5f, 1.0f}) {
                    for (const float moon_up : {-1.0f, .35f, midnight, 1.0f}) {
                        SCOPED_TRACE(::testing::Message()
                                     << albedo.r << ' ' << albedo.g << ' ' << ladder << ' '
                                     << distant << ' ' << phase << ' ' << moon_up);
                        const glm::vec3 moon(std::sqrt(1 - moon_up * moon_up), -moon_up, 0);
                        shader.setVec3("u_sun.direction", -moon);
                        shader.setVec3("u_moonDir", moon);
                        shader.setVec3("u_moonRadiance",
                                       MoonKeyRadiance({.40f, .52f, .92f}, moon_up));
                        shader.setFloat("u_moonIllum", phase);
                        shader.setVec3("u_skyAmbientColor", NightAmbientColor(phase, moon_up));
                        grade.exposure = MoonScaledAutoExposure(
                            AutoExposureForElevation(-1), -1, phase, moon_up);
                        const auto actual = display();
                        const float luma = 255 * glm::dot(glm::vec3(actual), weights);
                        if (phase == 0 && moon_up == -1) {
                            moonless = actual;
                        }
                        if (phase == 0 || moon_up < 0) {
                            Near(actual, moonless, 1e-6f);
                            // Independent pre-change floor, from the same production
                            // draw with the lunar radiance explicitly absent.
                            shader.setVec3("u_moonRadiance", glm::vec3(0));
                            Near(actual, display(), 1e-6f);
                            EXPECT_GE(luma, 4);
                            EXPECT_LT(luma, 20);
                        }
                        if (phase == 1 && moon_up > 0) {
                            // Limit reflected moonlight independently of the frame-mean
                            // gate. Brightening the sky cannot hide overlit ground here.
                            if (!ladder && !distant) {
                                const auto sample = std::to_string(albedo.r) + "_" +
                                                    std::to_string(albedo.g) + "_" +
                                                    std::to_string(moon_up);
                                RecordProperty("ratio_" + sample, std::to_string(luma / day_luma));
                            }
                            EXPECT_LE(luma / day_luma, .49f)
                                << "night " << luma << " day " << day_luma;
                            if (moon_up == 1) {
                                EXPECT_GE(luma, 28);
                                if (albedo.g > albedo.r) {
                                    // At least six display bytes of green chroma:
                                    // a grey/blue grass response fails this spread.
                                    EXPECT_GE(255 * (actual.g - std::max(actual.r, actual.b)), 6);
                                }
                            }
                            // Key direction must still affect the result: face the
                            // same surface away from an equally elevated moon.
                            shader.setVec3("u_moonDir", 0, 1, 0);
                            EXPECT_GT(luma, 255 * glm::dot(glm::vec3(display()), weights));
                        }
                        // Daylight removes every new lunar adjustment exactly.
                        shader.setVec3("u_sun.color", glm::vec3(1));
                        const auto daylight = display();
                        shader.setVec3("u_moonRadiance", glm::vec3(0));
                        Near(display(), daylight, 1e-6f);
                        shader.setVec3("u_sun.color", glm::vec3(0));
                    }
                }
            }
        }
    }
}

TEST_F(FarWorldFogGl, MoonlitVegetationAndTerrainRetainDetail) {
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "res/shaders";
    Shader blades((root / "foliage.vert").string().c_str(),
                  (root / "foliage.frag").string().c_str());
    ASSERT_TRUE(blades.IsValid()) << blades.Diagnostic();
    blades.use();
    blades.setMat4("u_projection", glm::mat4(1));
    blades.setMat4("u_view", glm::mat4(1));
    blades.setVec3("u_cameraPos", 0, 0, 3);
    blades.setFloat("u_fadeStart", 10);
    blades.setFloat("u_fadeEnd", 20);
    // The visual sweep's fair-weather deck still casts cloud shadows.
    blades.setInt("u_cloudShadowEnabled", 1);
    blades.setFloat("u_cloudCoverageAmount", .50f);
    blades.setFloat("u_cloudShadowStrength", .75f);
    blades.setFloat("u_cloudPlaneHeight", 1100);
    glVertexAttrib3f(0, 0, -1, 0);
    glVertexAttrib2f(1, 1, 2);
    glVertexAttrib4f(2, .19f, .34f, .11f, 1);
    glVertexAttrib2f(3, 0, 0);
    glVertexAttrib1f(4, 0);
    glVertexAttrib1f(5, 0);

    auto ground = Production("lighting_pass.frag");
    ASSERT_TRUE(ground->IsValid());
    DiffuseGround(*ground);
    for (int i = 0; i < 4; ++i) {
        ground->setMat4("u_lightSpaceMatrices[" + std::to_string(i) + "]", glm::mat4(1));
    }
    // Three equal strips of matte soil, grass and the underside of a thin leaf.
    // The two terrain patches have nearly equal reflectance luminance.
    constexpr std::size_t count = extent * extent;
    constexpr std::size_t patch = count / 3;
    std::vector<glm::vec4> normals(count), albedos(count);
    std::vector<float> occlusion(count, 1);
    for (std::size_t i = 0; i < patch; ++i) {
        normals[i] = {.5f, 1, 0, 2.f / 255};
        normals[i + patch] = {.5f, 1, 0, 3.f / 255};
        normals[i + 2 * patch] = {.5f, 0, 0, 201.f / 255};
        albedos[i] = {.14f, .10f, .06f, 1};
        albedos[i + patch] = {.08f, .12f, .06f, 1};
        albedos[i + 2 * patch] = {.11f, .24f, .09f, .85f};
        occlusion[i + 2 * patch] = .5f;
    }
    Input(*ground, "gNormalMaterial", GL_RGBA32F, GL_RGBA, normals);
    Input(*ground, "gAlbedoRoughness", GL_RGBA32F, GL_RGBA, albedos);
    Input(*ground, "u_ssao", GL_R32F, GL_RED, occlusion);

    const glm::vec3 weights(.2126f, .7152f, .0722f);
    DisplayProbe post;
    std::vector<glm::vec4> pixels(count);
    for (const float time : {.28f, .5f}) {
        SCOPED_TRACE(time);
        const auto sun = ComputeSunGeometry(time, 0);
        const auto moon = ComputeMoonGeometry(sun.angleRad, sun.tiltZ, sun.direction);
        const auto key = MoonKeyRadiance({.40f, .52f, .92f}, moon.upFactor);
        const auto night = NightAmbientColor(1, moon.upFactor);
        ASSERT_EQ(sun.sunIntensity, 0);
        const auto ambient = glm::max(night, TwilightAmbientFloor(sun.upFactor, night));
        auto grade = PostPass::cinematic_defaults();
        grade.exposure = MoonScaledAutoExposure(
            AutoExposureForElevation(sun.upFactor), sun.upFactor, 1, moon.upFactor);
        const auto display = [&](std::size_t i) {
            return 255.f * glm::vec3(post.pixel(pixels[i], grade));
        };

        blades.use();
        blades.setVec3("u_sunDirection", sun.direction);
        blades.setVec3("u_cloudSunDir", sun.direction);
        blades.setVec3("u_ambientColor", ambient);
        blades.setVec3("u_moonDir", moon.lightDir);
        blades.setVec3("u_moonRadiance", key);
        blades.setFloat("u_moonIllum", 1);
        const std::array<float, 4> clear{};
        glClearBufferfv(GL_COLOR, 0, clear.data());
        glDrawArraysInstanced(GL_TRIANGLES, 0, 12, 1);
        glReadPixels(0, 0, extent, extent, GL_RGBA, GL_FLOAT, pixels.data());
        // Coverage alone defines the mask, so even black blades count.
        std::size_t covered = 0;
        float blade_luma = 0;
        for (std::size_t i = 0; i < count; ++i) {
            if (pixels[i].a >= .5f) {
                ++covered;
                blade_luma += glm::dot(display(i), weights);
            }
        }
        ASSERT_GE(covered, count / 10);
        ASSERT_LT(covered, count / 2);
        EXPECT_GE(blade_luma / static_cast<float>(covered), 46);

        ground->use();
        ground->setVec3("u_sun.direction", sun.direction);
        ground->setVec3("u_skyAmbientColor", ambient);
        ground->setVec3("u_moonDir", moon.lightDir);
        ground->setVec3("u_moonRadiance", key);
        ground->setFloat("u_moonIllum", 1);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glReadPixels(0, 0, extent, extent, GL_RGBA, GL_FLOAT, pixels.data());
        ASSERT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
        float leaf_luma = 0, soil = 0, grass = 0;
        for (std::size_t i = 0; i < patch; ++i) {
            leaf_luma += glm::dot(display(i + 2 * patch), weights);
            const auto earth = display(i);
            const auto turf = display(i + patch);
            soil += earth.r - earth.g;
            grass += turf.r - turf.g;
        }
        EXPECT_GE(leaf_luma / patch, 24);
        if (time == .5f) {
            // Variance of the two mean red-green opponent signals in display bytes.
            // Averaging within each material first rejects high-frequency noise.
            const float difference = (soil - grass) / patch;
            EXPECT_GT(soil, 0);
            EXPECT_LT(grass, 0);
            EXPECT_GE(difference * difference / 4, 110);
        }
    }
}

TEST_F(FarWorldFogGl, GrassDoesNotBrightenOrFlashGreenWhenTheSunSets) {
    // One swaying grass_tuft from scatter_set.json. The centre of the first
    // card faces the camera, the second card is edge-on. No wind or clouds.
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "res/shaders";
    Shader shader((root / "foliage.vert").string().c_str(),
                  (root / "foliage.frag").string().c_str());
    ASSERT_TRUE(shader.IsValid()) << shader.Diagnostic();
    SkyAtmosphereLut lut;
    ASSERT_TRUE(lut.initialize({0, 1, 0}));
    shader.use();
    shader.setMat4("u_projection", glm::mat4(1));
    shader.setMat4("u_view", glm::mat4(1));
    shader.setVec3("u_cameraPos", 0, 3, 0);
    shader.setFloat("u_fadeStart", 10);
    shader.setFloat("u_fadeEnd", 20);
    glVertexAttrib3f(0, 0, -.5f, 0);
    glVertexAttrib2f(1, 1, 1);
    glVertexAttrib4f(2, .19f, .34f, .11f, 1);
    glVertexAttrib2f(3, 0, 0);
    glVertexAttrib1f(4, 0);
    glVertexAttrib1f(5, 0);
    // Isolate the shared twilight fill. With the direct light fading to zero
    // the same blade must not get brighter or greener than before sunset.
    DisplayProbe display;
    glm::vec4 previous{};
    for (int frame = 23; frame <= 26; ++frame) {
        SCOPED_TRACE(frame);
        const auto sun = ComputeSunGeometry(static_cast<float>(frame) / 96, 0);
        const auto moon = ComputeMoonGeometry(sun.angleRad, sun.tiltZ, sun.direction);
        const auto key = SunIrradiance(
            lut.sun_transmittance(sun.upFactor), lut.sun_transmittance(1), sun.upFactor);
        shader.setVec3("u_sunDirection", sun.direction);
        shader.setVec3("u_sunColor", SunBaseHue() * key);
        shader.setFloat("u_sunIntensity", sun.sunIntensity);
        shader.setVec3(
            "u_ambientColor",
            TwilightAmbientFloor(sun.upFactor, NightAmbientColor(kNewMoonFloor, moon.upFactor)));
        shader.setVec3("u_moonDir", moon.lightDir);
        shader.setFloat("u_moonIllum", kNewMoonFloor);
        shader.setVec3("u_moonRadiance", MoonKeyRadiance({.40f, .52f, .92f}, moon.upFactor));
        const float exposure = MoonScaledAutoExposure(
            AutoExposureForElevation(sun.upFactor), sun.upFactor, kNewMoonFloor, moon.upFactor);
        const std::array<float, 4> clear{};
        glClearBufferfv(GL_COLOR, 0, clear.data());
        glDrawArraysInstanced(GL_TRIANGLES, 0, 12, 1);
        glm::vec4 pixel;
        glReadPixels(extent / 2, extent / 2, 1, 1, GL_RGBA, GL_FLOAT, glm::value_ptr(pixel));
        pixel = display.pixel(pixel, {.exposure = exposure});
        ASSERT_GT(pixel.a, .25f);
        ASSERT_GT(pixel.g, .05f);
        RecordProperty("green_" + std::to_string(frame), std::to_string(pixel.g));
        RecordProperty("green_excess_" + std::to_string(frame), std::to_string(pixel.g - pixel.r));
        if (frame > 23) {
            constexpr float tolerance = 2.0f / 255;
            EXPECT_LE(pixel.g, previous.g + tolerance);
            EXPECT_LE(pixel.g - pixel.r, previous.g - previous.r + tolerance);
        }
        previous = pixel;
    }
}

TEST_F(FarWorldFogGl, PostSkipsTheCinematicGradeOnlyForClearedSkyDepth) {
    // Left columns are cleared sky (reversed-Z depth zero), right columns hold geometry.
    const glm::vec4 hdr(.03f, .035f, .07f, 1);
    const auto grade = PostPass::cinematic_defaults();
    std::vector<float> depths(extent * extent, .5f);
    for (int y = 0; y < extent; ++y)
        for (int x = 0; x < extent / 2; ++x)
            depths[static_cast<std::size_t>(y * extent + x)] = 0;
    const auto scene = Texture(
        GL_TEXTURE_2D, GL_RGBA32F, GL_RGBA, std::vector<glm::vec4>(extent * extent, hdr).data());
    const auto depth = Texture(GL_TEXTURE_2D, GL_R32F, GL_RED, depths.data());
    const auto post = DisplayShader();
    ASSERT_TRUE(post->IsValid());
    post->use();
    glBindTextureUnit(0, scene);
    glBindTextureUnit(2, depth);
    post->setInt("u_scene", 0);
    post->setInt("u_bloom", 0);
    post->setInt("u_lookLut", 1);
    post->setInt("u_sceneDepth", 2);
    DisplayProbe::setGrade(RenderProbe::Program(post->handle()), grade);

    // Fixed display samples for this HDR swatch at the shipped defaults. The
    // expected values stay independent of the shader under test.
    const glm::vec4 tonemapped(.182254f, .203633f, .331935f, 1);
    const glm::vec4 graded(.147380f, .171206f, .307553f, 1);
    ASSERT_GT(glm::length(glm::vec3(graded - tonemapped)), .02f) << "the probe must separate";

    for (const int ungraded : {0, 1}) {
        SCOPED_TRACE(ungraded);
        post->setInt("u_skyDomeUngraded", ungraded);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glm::vec4 sky, ground;
        glReadPixels(1, extent / 2, 1, 1, GL_RGBA, GL_FLOAT, glm::value_ptr(sky));
        glReadPixels(extent - 2, extent / 2, 1, 1, GL_RGBA, GL_FLOAT, glm::value_ptr(ground));
        ASSERT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
        Near(sky, ungraded ? tonemapped : graded, .002f);
        Near(ground, graded, .002f);
    }
}

TEST_F(FarWorldFogGl, PostGradesRainAndAdditiveParticlesButLeavesAdjacentSkyAlone) {
    RenderResourceRegistry registry;
    LightingPass lighting;
    lighting.init_lighting_fbo(registry, extent, extent);
    const auto& scene = lighting.lighting_fbo();
    const auto depth = Texture(GL_TEXTURE_2D, GL_DEPTH_COMPONENT32F, GL_DEPTH_COMPONENT, nullptr);
    glClearTexImage(depth, 0, GL_DEPTH_COMPONENT, GL_FLOAT, nullptr);
    constexpr float clearDepth = 0;
    glClearNamedFramebufferfv(RenderProbe::Framebuffer(scene), GL_DEPTH, 0, &clearDepth);
    const std::vector<PointLight> lights;
    RenderContext ctx;
    ctx.registry = &registry;
    ctx.screen_width = ctx.screen_height = extent;
    ctx.fullscreen.scene = scene.scene;
    ctx.fullscreen.sampled_depth = RenderProbe::Texture(ctx, "gbuffer_depth", depth);
    ctx.point_lights = &lights;
    ctx.sun.direction = {0, -1, 0};
    ctx.sun.intensity = 0;
    ctx.sky_ambient_color = glm::vec3(.3f);

    const auto post = DisplayShader();
    ASSERT_TRUE(post->IsValid());
    post->use();
    post->setInt("u_scene", 0);
    post->setInt("u_bloom", 0);
    post->setInt("u_lookLut", 1);
    post->setInt("u_sceneDepth", 2);
    post->setInt("u_skyDomeUngraded", 1);
    DisplayProbe probe;
    auto grade = PostPass::cinematic_defaults();
    grade.exposure = 1.12f;
    PostPass::Grade neutral{};
    neutral.exposure = grade.exposure;
    DisplayProbe::setGrade(RenderProbe::Program(post->handle()), grade);

    // The odd extent puts the billboard centre on a texel. Its narrow footprint
    // leaves the next column untouched in both blend modes.
    const glm::vec4 sky(.03f, .035f, .07f, 1);
    for (bool rain : {true, false}) {
        SCOPED_TRACE(rain ? "rain" : "additive");
        glClearTexImage(
            RenderProbe::Name(scene, scene.scene.color), 0, GL_RGBA, GL_FLOAT, glm::value_ptr(sky));
        Luminumbra::TestSupport::ScopedTempFile emitter("sky-particle-", ".json");
        std::ofstream(emitter.Path())
            << R"({"spawn_rate":4,"lifetime":2,"size_curve":[0.35],"color_a_curve":[0.5],)"
               R"("color_r_curve":[0.35],"color_g_curve":[0.1],"color_b_curve":[0.05],)"
            << (rain ? R"("atlas_layer":1,"streak_aspect":3,"blend":"alpha"})"
                     : R"("atlas_layer":0,"blend":"additive"})");
        ParticlePass particles;
        particles.init_shader(LUMINUMBRA_SOURCE_ROOT);
        particles.init_buffers();
        ASSERT_NE(particles.add_emitter(emitter.Path(), {0, 0, -4}), ParticlePass::kInvalidEmitter);
        particles.rebuild_emitter_descriptors(1337, 120);
        particles.update(.25f);
        ASSERT_EQ(particles.execute(ctx, Camera{}), 1u);
        particles.destroy_buffers();
        glm::vec4 hdr;
        glReadPixels(extent / 2, extent / 2, 1, 1, GL_RGBA, GL_FLOAT, glm::value_ptr(hdr));
        ASSERT_GT(glm::length(glm::vec3(hdr - sky)), .05f);
        const auto graded = probe.pixel(hdr, grade);
        ASSERT_GT(glm::length(glm::vec3(graded - probe.pixel(hdr, neutral))), .02f);

        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glBindVertexArray(vao);
        glDisable(GL_DEPTH_TEST);
        post->use();
        glBindTextureUnit(0, RenderProbe::Name(scene, scene.scene.color));
        glBindTextureUnit(2, depth);
        const auto covered = Draw();
        glm::vec4 adjacent;
        glReadPixels(extent / 2 + 1, extent / 2, 1, 1, GL_RGBA, GL_FLOAT, glm::value_ptr(adjacent));
        Near(covered, glm::vec4(glm::vec3(graded), 1), .002f);
        Near(adjacent, probe.pixel(sky, neutral), .002f);
    }
    lighting.destroy_lighting_fbo(registry);
}

TEST_F(FarWorldFogGl, FullMoonGroveKeepsGroundDimAndFrameReadable) {
    CheckTwilightGround(false);
}

TEST_F(FarWorldFogGl, FullMoonGroveAndVistaShareCivilTwilightGroundFloor) {
    CheckTwilightGround(true);
}

// Replace the land below the geometric horizon with a diffuse card. Keep
// the full-resolution clear grove calibration and also exercise the sunset
// vista's sky-view LUT, solar transmittance and diffuse fill at 0 to -6 degrees.
void FarWorldFogGl::CheckTwilightGround(bool vista) {
    const int width = vista ? 480 : 3840, height = vista ? 200 : 1600;
    const auto framing = vista ? Luminumbra::TimelapseVista::VistaFraming(glm::vec3(0))
                               : Luminumbra::TimelapseVista::GroveFraming(glm::vec3(0));
    const auto forward = glm::normalize(framing.target - framing.position);
    SkyAtmosphereLut lut;
    if (vista) {
        ASSERT_TRUE(lut.initialize({0, 1, 0}));
    }
    Camera camera;
    camera.Yaw = glm::degrees(std::atan2(forward.z, forward.x));
    camera.Pitch = glm::degrees(std::asin(forward.y));
    camera.Zoom = 45;
    camera.updateCameraVectors();
    const double horizon =
        HorizonRowFromTop(height, glm::radians(camera.Zoom), std::asin(forward.y));
    ASSERT_GT(horizon, 0);
    ASSERT_LT(horizon, height);

    SkyboxPass sky;
    sky.init_shader(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_NE(sky.shader(), nullptr);
    ASSERT_TRUE(sky.shader()->IsValid());
    Luminumbra::Rendering::RenderResourceRegistry fixture_resources;
    sky.init_geometry(&fixture_resources);
    Luminumbra::Client::ScenarioHarness::IsolationConfig isolation;
    WeatherRenderState weather;
    std::size_t draws = 0;
    RenderContext ctx;
    ctx.registry = &fixture_resources;
    ctx.screen_width = static_cast<unsigned>(width);
    ctx.screen_height = static_cast<unsigned>(height);
    ctx.moon_illumination = 1;
    ctx.cloud_state.coverage_amount = 0;
    ctx.weather_state = &weather;
    ctx.isolation = &isolation;
    ctx.skybox_draw_counter = &draws;
    glDisable(GL_DITHER);
    const auto post = DisplayShader();
    const auto display = Texture(GL_TEXTURE_2D, GL_RGBA8, GL_RGBA, nullptr);
    glBindTexture(GL_TEXTURE_2D, display);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    const auto output = Texture(GL_TEXTURE_2D, GL_RGBA16F, GL_RGBA, nullptr);
    glBindTexture(GL_TEXTURE_2D, output);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, width, height, 0, GL_RGBA, GL_FLOAT, nullptr);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, output, 0);
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER),
              static_cast<GLenum>(GL_FRAMEBUFFER_COMPLETE));
    // Match the half-resolution sky and its bilinear composite. A
    // low-resolution, unfiltered dome aliases single stars into specks.
    GLuint dome = 0;
    glGenFramebuffers(1, &dome);
    glBindFramebuffer(GL_FRAMEBUFFER, dome);
    const auto sky_color = Texture(GL_TEXTURE_2D, GL_RGBA16F, GL_RGBA, nullptr);
    glBindTexture(GL_TEXTURE_2D, sky_color);
    glTexImage2D(
        GL_TEXTURE_2D, 0, GL_RGBA16F, width / 2, height / 2, 0, GL_RGBA, GL_FLOAT, nullptr);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, sky_color, 0);
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER),
              static_cast<GLenum>(GL_FRAMEBUFFER_COMPLETE));
    RenderResourceRegistry registry;
    LightingPass lighting;
    lighting.init_environment_brdf(registry);
    // Keep the lighting inputs clear of the two dome sampler units.
    auto shader = Production("lighting_pass.frag", 2);
    ASSERT_TRUE(shader->IsValid());
    // Reversed-Z scene depth for post.frag: the lit ground rows hold geometry,
    // the rows above the horizon stay at the cleared sky value zero.
    const int ground_rows = height - static_cast<int>(horizon);
    std::vector<float> scene_depth(
        static_cast<std::size_t>(width) * static_cast<std::size_t>(height), 0.f);
    std::fill_n(scene_depth.begin(),
                static_cast<std::size_t>(width) * static_cast<std::size_t>(ground_rows),
                .5f);
    const auto depth = Texture(GL_TEXTURE_2D, GL_R32F, GL_RED, nullptr);
    glBindTexture(GL_TEXTURE_2D, depth);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R32F, width, height, 0, GL_RED, GL_FLOAT, scene_depth.data());
    // The first unit after the lighting inputs, so the ground draw keeps its bindings.
    const int depth_unit = 2 + static_cast<int>(units.size());
    glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(depth_unit));
    glBindTexture(GL_TEXTURE_2D, depth);
    glActiveTexture(GL_TEXTURE0);
    // The production upsample: bilinear display colour, radiance on sky depth only.
    glBindTexture(GL_TEXTURE_2D, sky_color);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    const auto composite = DisplayShader("cloud_composite.frag");
    DiffuseGround(*shader);
    Bind(*shader, "u_environmentBrdf", lighting.environment_brdf_texture());
    Input(
        *shader, "gMetallicAO", GL_RG32F, GL_RG, std::vector<glm::vec2>(extent * extent, {0, -2}));
    std::vector<unsigned char> pixels(ctx.screen_width * ctx.screen_height * 3);
    const auto timeAt = [](float degrees) {
        const float peak = ComputeSunGeometry(0, -kSeasonalTiltAmplitude).upFactor;
        return std::acos(std::sin(glm::radians(degrees)) / peak) / glm::two_pi<float>();
    };
    const std::array<glm::vec3, 2> materials{glm::vec3(.07f), glm::vec3(.9f, .8f, .5f)};
    std::array<double, materials.size()> day_ground{}, sunset_mean{};
    const float day = timeAt(24), sunset = timeAt(2), dusk = timeAt(-5);
    const std::array<float, 3> civil{timeAt(0), timeAt(-3), timeAt(-6)};
    const auto grove = std::to_array<float>(
        {day, sunset, dusk, timeAt(-12), timeAt(-18), 30.f / 96, .5f, 66.f / 96});
    const auto times = vista ? std::span<const float>(civil) : std::span<const float>(grove);
    for (const float time : times) {
        const auto sun = ComputeSunGeometry(time, -kSeasonalTiltAmplitude);
        const auto moon = ComputeMoonGeometry(sun.angleRad, sun.tiltZ, sun.direction);
        ctx.sun.direction = sun.direction;
        ctx.sun.intensity = sun.sunIntensity;
        ctx.sky_day_factor = sun.skyDomeDayFactor;
        ctx.moon_direction = moon.direction;
        // The pipeline publishes one exposure. The dome divides it out.
        ctx.exposure = MoonScaledAutoExposure(
            AutoExposureForElevation(sun.upFactor), sun.upFactor, 1, moon.upFactor);
        if (vista) {
            glActiveTexture(GL_TEXTURE0);
            ASSERT_TRUE(lut.refresh_sky_view(-sun.direction));
            ctx.sky_lut_ready = true;
            ctx.sky_view = RenderProbe::Texture(ctx, "sky_view_lut", lut.sky_view_texture());
            ctx.transmittance =
                RenderProbe::Texture(ctx, "transmittance_lut", lut.transmittance_texture());
        }
        glBindFramebuffer(GL_FRAMEBUFFER, dome);
        glViewport(0, 0, width / 2, height / 2);
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, (height - static_cast<int>(horizon)) / 2 - 1, width / 2, height / 2);
        auto reduced = SkyboxPass::CallerState::QueryExternal();
        reduced.reduced = true;
        sky.execute(ctx, camera, false, reduced);
        glDisable(GL_SCISSOR_TEST);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glViewport(0, 0, width, height);
        composite->use();
        composite->setInt("u_cloudColor", 0);
        composite->setInt("u_sceneDepth", depth_unit);
        composite->setFloat("u_displayExposure", ctx.exposure);
        glBindTextureUnit(0, sky_color);
        glBindVertexArray(vao);
        glDrawArrays(GL_TRIANGLES, 0, 3);

        // Preserve the grove's identity transmittance and fallback daylight ambient.
        const auto transmittance = [&](float up) {
            return vista ? lut.sun_transmittance(up) : glm::vec3(1);
        };
        glBindVertexArray(vao);
        glViewport(0, 0, width, height - static_cast<int>(horizon));
        shader->use();
        shader->setVec3("u_sun.direction", sun.direction);
        shader->setVec3("u_sun.color",
                        SunBaseHue() * SunIrradiance(transmittance(sun.upFactor),
                                                     transmittance(1),
                                                     sun.upFactor));
        shader->setVec3("u_moonDir", moon.lightDir);
        shader->setVec3("u_moonRadiance", MoonKeyRadiance({.40f, .52f, .92f}, moon.upFactor));
        shader->setFloat("u_moonIllum", ctx.moon_illumination);
        const auto dayAmbient =
            vista ? 8.49f * lut.sky_ambient() : glm::vec3(.1f, .15f, .2f) * glm::pi<float>();
        const auto night = NightAmbientColor(1, moon.upFactor);
        const auto ambient = glm::mix(night, dayAmbient, sun.sunIntensity);
        shader->setVec3("u_skyAmbientColor",
                        glm::max(ambient, TwilightAmbientFloor(sun.upFactor, night)));
        auto grade = PostPass::cinematic_defaults();
        grade.exposure = ctx.exposure;
        for (std::size_t i = 0; i < materials.size(); ++i) {
            const std::string sample = (i == 0 ? "dark_" : "sand_") + std::to_string(time);
            SCOPED_TRACE(sample);
            Input(*shader,
                  "gAlbedoRoughness",
                  GL_RGBA8,
                  GL_RGBA,
                  std::vector<glm::vec4>(extent * extent, glm::vec4(materials[i], 1)));
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, display, 0);
            glViewport(0, 0, width, height);
            post->use();
            post->setInt("u_lookLut", 1);
            DisplayProbe::setGrade(RenderProbe::Program(post->handle()), grade);
            post->setInt("u_sceneDepth", depth_unit);
            post->setInt("u_skyDomeUngraded", 1);
            glBindTextureUnit(0, output);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glReadPixels(0, 0, width, height, GL_RGB, GL_UNSIGNED_BYTE, pixels.data());
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, output, 0);
            glViewport(0, 0, width, height - static_cast<int>(horizon));
            shader->use();
            ASSERT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
            const auto health = AnalyzeFrameHealth(width, height, pixels);
            ASSERT_TRUE(health.ok);
            const double ground = 255 * health.ground_band_mean_luminance;
            const double mean = 255 * health.mean_luminance;
            RecordProperty(sample + "_ground", std::to_string(ground));
            RecordProperty(sample + "_mean", std::to_string(mean));
            if (time == day) {
                ASSERT_GT(ground, 0);
                day_ground[i] = ground;
            }
            if (time == sunset) {
                ASSERT_GT(mean, 0);
                sunset_mean[i] = mean;
            }
            if (time == dusk) {
                EXPECT_GE(mean / sunset_mean[i], .40);
            }
            if (vista || time == dusk) {
                const double sky_luma = 255 * health.sky_band_mean_luminance;
                ASSERT_GT(sky_luma, 0);
                EXPECT_GE(ground / sky_luma, .20);
                RecordProperty(sample + "_ground_sky", std::to_string(ground / sky_luma));
            }
            if (time < 30.f / 96) {
                // Compare complete RGB8 readbacks across builds on the same driver.
                const auto hash = Luminumbra::Core::Fnv1a64(
                    pixels.data(), pixels.size(), Luminumbra::Core::kFnv1a64StandardBasis);
                RecordProperty(sample + "_rgb", std::to_string(hash));
                continue;
            }
            ASSERT_LT(glm::degrees(sun.elevationRad), kSkyBandNightSunElevationDegrees);
            const auto band = MeasureHorizonRowStep(pixels, width, height, horizon);
            const auto glow = MeasureHorizonGlow(pixels, width, height, horizon);
            ASSERT_TRUE(band.judged && glow.judged);
            RecordProperty(sample + "_ratio", std::to_string(ground / day_ground[i]));
            RecordProperty(sample + "_step", std::to_string(band.worst_step_excess));
            RecordProperty(sample + "_band", std::to_string(band.bright_band_excess));
            RecordProperty(sample + "_glow", std::to_string(glow.excess_luma));
            RecordProperty(sample + "_specks", std::to_string(health.defects.bright_speck_count));
            // Sample one of the four bilinear peaks per half-resolution texel.
            // At least one resolved star per 25k sky pixels must retain 48
            // display levels of contrast against the full-moon atmosphere.
            if (time == .5f && i == 0) {
                const auto luma = [&](int x, int y) {
                    const auto j = static_cast<std::size_t>(y * width + x) * 3;
                    return .2126 * pixels[j] + .7152 * pixels[j + 1] + .0722 * pixels[j + 2];
                };
                int stars = 0;
                for (int y = height - static_cast<int>(horizon) + 8; y < height - 6; y += 2) {
                    for (int x = 6; x < width - 6; x += 2) {
                        const double surround = std::max(
                            {luma(x - 6, y), luma(x + 6, y), luma(x, y - 6), luma(x, y + 6)});
                        if (luma(x, y) - surround >= 48)
                            ++stars;
                    }
                }
                RecordProperty("resolved_stars", stars);
                EXPECT_GE(stars, width * static_cast<int>(horizon) / 25000);
            }
            EXPECT_FALSE(health.verdict.anomalous);
            EXPECT_LE(ground / day_ground[i], .50);
            EXPECT_GE(mean, 35);
            EXPECT_LE(band.worst_step_excess, kHorizonRowStepMaxExcess);
            EXPECT_LE(band.bright_band_excess, kHorizonBrightBandMaxExcess);
            EXPECT_LE(glow.excess_luma, kHorizonGlowMaxExcessLuma);
            EXPECT_LT(health.defects.bright_speck_per_megapixel,
                      FrameHealthThresholds::speck_flag_per_megapixel);
        }
    }
    EXPECT_EQ(draws, times.size());
    glDeleteFramebuffers(1, &dome);
    lighting.destroy_environment_brdf(registry);
    sky.destroy_geometry();
}

TEST_F(FarWorldFogGl, ProductionAerialMatchesCompleteCppCompositionAndRawRadialFade) {
    auto program = Production("volumetric_lighting.frag");
    ASSERT_TRUE(program->IsValid());
    auto& shader = *program;
    const glm::vec4 froxel(.2f, .1f, .05f, .25f);
    std::vector<glm::vec4> volume(extent * extent * 4, froxel);
    Bind(shader,
         "u_froxelIntegrated",
         Texture(GL_TEXTURE_3D, GL_RGBA32F, GL_RGBA, volume.data()),
         GL_TEXTURE_3D);
    shader.setFloat("u_skyDayFactor", 1);
    shader.setFloat("u_sunCosZenith", 0);
    shader.setFloat("u_fogHeight", 100);
    shader.setFloat("u_fogThickness", 40);
    // Deliberately clamp evaluation short: the final fade must still use raw distance.
    shader.setFloat("u_aerialMaxDistance", 1000);
    for (const float plane : {kLegacyFarPlaneMeters, kFarPlaneMeters}) {
        for (const float altitude : {0.0f, 6000.0f}) {
            glm::mat4 inverse_view(1);
            inverse_view[3][1] = altitude;
            shader.setMat4("u_inverseView", inverse_view);
            shader.setVec3("u_viewPos", 0, altitude, 0);
            for (const float density : {0.0f, .002f, .02f}) {
                for (const float ground_density : {0.0f, .01f}) {
                    shader.setFloat("u_aerialDensity", density);
                    shader.setFloat("u_groundFogDensity", ground_density);
                    for (const glm::vec2 jitter : {glm::vec2(0), glm::vec2(.1f, -.08f)}) {
                        auto projection = ReversedZPerspective(glm::radians(45.0f), 1, .1f, plane);
                        projection[2][0] += jitter.x;
                        projection[2][1] += jitter.y;
                        shader.setMat4("u_inverseProjection", glm::inverse(projection));
                        for (const float axial : {1000.0f,
                                                  std::min(15000.0f, plane - 10),
                                                  std::min(16384.0f, plane - 1)}) {
                            Depth(shader,
                                  "gDepth",
                                  std::vector<float>(extent * extent, DepthAt(axial, plane)));
                            const auto position =
                                PositionAt(extent / 2, extent / 2, axial, 45, jitter);
                            const float raw = glm::length(position);
                            const double eval = std::min(static_cast<double>(raw), 1000.0);
                            const double mean = std::exp(-altitude / 250.0);
                            const double h = altitude == 0 ? 1 : 0;
                            const float analytic = static_cast<float>(
                                std::max(1 - std::exp(-eval * density * mean),
                                         std::min(1 - std::exp(-eval * ground_density * h), .55)));
                            shader.setInt("u_volumetricMode", 0);
                            shader.setInt("u_farWorldLadder", 0);
                            const auto legacy_analytic = Draw();
                            EXPECT_NEAR(legacy_analytic.a, std::min(analytic, .94f), 2e-5);
                            for (const bool froxel_on : {false, true}) {
                                shader.setInt("u_volumetricMode", froxel_on ? 1 : 0);
                                for (const bool ladder : {false, true}) {
                                    shader.setInt("u_farWorldLadder", ladder ? 1 : 0);
                                    const auto expected =
                                        ComposeFinalFog(analytic,
                                                        glm::vec3(legacy_analytic),
                                                        froxel_on,
                                                        froxel,
                                                        raw,
                                                        ladder,
                                                        .94f,
                                                        6.0f);
                                    const auto actual = Draw();
                                    Near(actual, expected, 2e-4f);
                                    if (ladder && raw >= 16384) {
                                        EXPECT_LE(1 - actual.a, .05f);
                                    }
                                    if (ladder && raw >= 16384) {
                                        // Measure the composited terrain contribution, not
                                        // only shader alpha: white-minus-black = transmittance.
                                        glEnable(GL_BLEND);
                                        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                                        glClearColor(0, 0, 0, 1);
                                        glClear(GL_COLOR_BUFFER_BIT);
                                        const auto black = Draw();
                                        glClearColor(1, 1, 1, 1);
                                        glClear(GL_COLOR_BUFFER_BIT);
                                        const auto white = Draw();
                                        for (int i = 0; i < 3; ++i)
                                            EXPECT_LE(white[i] - black[i], .05f);
                                        glDisable(GL_BLEND);
                                    }
                                    if (!ladder) {
                                        EXPECT_LE(actual.a, .94f);
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

// Isolates analytic aerial perspective from geometry coverage and cast shadows.
// Native fixed-pose capture must attribute those separate producers if this stays smooth.
TEST_F(FarWorldFogGl, DuskAuditFogIsContinuousAcrossDistanceAndHeightBoundaries) {
    auto program = Production("volumetric_lighting.frag");
    ASSERT_TRUE(program->IsValid());
    auto& shader = *program;
    const auto sun = ComputeSunGeometry(.25f, kSeasonalTiltAmplitude);
    shader.setVec3("u_sunDirection", -sun.direction);
    shader.setFloat("u_sunCosZenith", sun.upFactor);
    shader.setFloat("u_skyDayFactor", sun.skyDomeDayFactor);
    std::vector<glm::vec3> sky(extent * extent);
    for (int y = 0; y < extent; ++y) {
        for (int x = 0; x < extent; ++x) {
            sky[static_cast<std::size_t>(y * extent + x)] =
                glm::vec3(.003f, .002f, .001f) * (1.0f + static_cast<float>(x + y) / extent);
        }
    }
    const auto lut = Input(shader, "u_skyViewLut", GL_RGB32F, GL_RGB, sky);
    glTextureParameteri(lut, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTextureParameteri(lut, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    Input(shader,
          "u_transmittanceLut",
          GL_RGB32F,
          GL_RGB,
          std::vector<glm::vec3>(extent * extent, {.8f, .3f, .1f}));
    shader.setInt("u_volumetricMode", 0);
    for (const float yaw : {0.0f, 240.0f}) {
        SCOPED_TRACE(yaw);
        Camera camera;
        camera.Position = {168.0f, 10.0505952835083f, -40.0f};
        camera.Yaw = yaw;
        camera.Pitch = 0;
        camera.Zoom = 75;
        camera.updateCameraVectors();
        shader.setVec3("u_viewPos", camera.Position);
        const auto inverse_view = glm::inverse(camera.GetViewMatrix());
        for (const bool ladder : {false, true}) {
            SCOPED_TRACE(ladder);
            const float plane = ladder ? kFarPlaneMeters : kLegacyFarPlaneMeters;
            shader.setInt("u_farWorldLadder", ladder ? 1 : 0);
            shader.setMat4(
                "u_inverseProjection",
                glm::inverse(ReversedZPerspective(glm::radians(camera.Zoom), 2.4f, .1f, plane)));
            shader.setFloat("u_aerialMaxDistance", ladder ? kFarPlaneMeters : 1600.0f);
            for (const float density : {.00045f, .002f}) {
                SCOPED_TRACE(density); // Clear and denser weather aerosol.
                shader.setFloat("u_aerialDensity", density);
                for (const float boundary : {176.0f, 1600.0f, 2000.0f, 14745.6f, 16384.0f}) {
                    if (boundary + .02f >= plane) {
                        continue;
                    }
                    SCOPED_TRACE(boundary);
                    std::array<glm::vec4, 2> samples{};
                    for (std::size_t side = 0; side < samples.size(); ++side) {
                        const float distance = boundary + (side == 0 ? -.02f : .02f);
                        Depth(shader,
                              "gDepth",
                              std::vector<float>(extent * extent, DepthAt(distance, plane)));
                        shader.setMat4("u_inverseView", inverse_view);
                        samples[side] = Draw();
                    }
                    Near(samples[0], samples[1], .002f);
                    EXPECT_GT(samples[0].a, .01f); // A disabled/empty fog cannot pass.
                }
                // Cross both horizontal limits and the bottom and top of the valley layer.
                for (const float height : {10.300595f, 10.068595f, 8.f, 26.f}) {
                    SCOPED_TRACE(height);
                    std::array<glm::vec4, 2> samples{};
                    for (std::size_t side = 0; side < samples.size(); ++side) {
                        auto inverse = inverse_view;
                        const float target_height = height + (side == 0 ? -.002f : .002f);
                        // Centre ray at 1600 m: a small slope places terrain at
                        // either side of the height boundary without moving the eye.
                        inverse[2] = glm::vec4(
                            glm::vec3(inverse_view[2]) -
                                glm::vec3(0, (target_height - camera.Position.y) / 1600.0f, 0),
                            0);
                        shader.setMat4("u_inverseView", inverse);
                        Depth(shader,
                              "gDepth",
                              std::vector<float>(extent * extent, DepthAt(1600, plane)));
                        samples[side] = Draw();
                    }
                    Near(samples[0], samples[1], .002f);
                    EXPECT_GT(samples[0].a, .01f);
                }
            }
        }
    }
}

TEST_F(FarWorldFogGl, ProductionMarkerDepthRoundTripsWithSharedAerialInverseAndJitter) {
    // Execute the real writer (including its uniform upload), rather than
    // injecting synthetic depth. Registered in the existing software-GL lane.
    auto cleanup = [](PlantProcgenPass* pass) {
        pass->destroy_buffers();
        delete pass;
    };
    std::unique_ptr<PlantProcgenPass, decltype(cleanup)> pass(new PlantProcgenPass, cleanup);
    pass->init_shader(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT));
    pass->init_buffers();
    pass->set_enabled(true);

    GLint output = 0;
    glGetFramebufferAttachmentParameteriv(
        GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &output);
    const auto position = Texture(GL_TEXTURE_2D, GL_RGB16F, GL_RGB, nullptr);
    const auto normal = Texture(GL_TEXTURE_2D, GL_RGBA8, GL_RGBA, nullptr);
    const auto albedo = Texture(GL_TEXTURE_2D, GL_RGBA8, GL_RGBA, nullptr);
    const auto material = Texture(GL_TEXTURE_2D, GL_RG16F, GL_RG, nullptr);
    const auto depth = Texture(GL_TEXTURE_2D, GL_DEPTH_COMPONENT32F, GL_DEPTH_COMPONENT, nullptr);
    const std::array<GLuint, 4> colors{position, normal, albedo, material};
    for (std::size_t i = 1; i < colors.size(); ++i)
        glFramebufferTexture2D(GL_FRAMEBUFFER,
                               GL_COLOR_ATTACHMENT0 + static_cast<GLenum>(i),
                               GL_TEXTURE_2D,
                               colors[i],
                               0);

    Camera camera;
    const auto selection =
        SelectFarWorld(FarWorldMode::Ladder, FarWorldPurpose::World, FarWorldRefusal::None);
    camera.SelectFarWorldPlane(selection.effective);
    camera.Zoom = 90;
    ASSERT_EQ(camera.GetFarPlane(), kFarPlaneMeters);
    std::uint64_t signature = 0;
    for (const auto jitter : {glm::vec2(.001f, -.002f), glm::vec2(-.0015f, .0007f)}) {
        RenderContext ctx;
        ctx.screen_width = ctx.screen_height = extent;
        ctx.set_gbuffer_depth_contract(selection.effective == FarWorldMode::Ladder,
                                       camera.GetProjectionMatrix(extent, extent),
                                       jitter);
        for (const float axial : {8192.0f, 16000.0f}) {
            SCOPED_TRACE(axial);
            SCOPED_TRACE(signature);
            // A broad, rigid marker triangle at a known view-space plane. UV.x
            // is zero so the real marker wind code leaves these vertices alone.
            const glm::vec3 n(0, 0, 1), color(1, .5f, .25f);
            glBindVertexArray(vao); // Element-buffer uploads require a VAO in core GL.
            pass->set_plants({{{-axial, -axial, -axial}, n, {0, 0}, color},
                              {{axial, -axial, -axial}, n, {0, 0}, color},
                              {{0, axial, -axial}, n, {0, 0}, color}},
                             {0, 1, 2},
                             ++signature);
            glFramebufferTexture2D(
                GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, position, 0);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depth, 0);
            const GLenum buffers[]{GL_COLOR_ATTACHMENT0,
                                   GL_COLOR_ATTACHMENT1,
                                   GL_COLOR_ATTACHMENT2,
                                   GL_COLOR_ATTACHMENT3};
            glDrawBuffers(4, buffers);
            ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER),
                      static_cast<GLenum>(GL_FRAMEBUFFER_COMPLETE));
            glEnable(GL_DEPTH_TEST);
            glDepthFunc(GL_GREATER);
            glDepthMask(GL_TRUE);
            glDisable(GL_CULL_FACE);
            glClearDepth(0);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            glUseProgram(0); // A refused/no-op writer must not reuse the preceding reader.
            pass->execute(ctx, camera);

            GLint writer = 0;
            glGetIntegerv(GL_CURRENT_PROGRAM, &writer);
            ASSERT_NE(writer, 0);
            const GLint location = glGetUniformLocation(static_cast<GLuint>(writer), "projection");
            ASSERT_GE(location, 0);
            glm::mat4 uploaded;
            glGetUniformfv(static_cast<GLuint>(writer), location, glm::value_ptr(uploaded));
            for (int c = 0; c < 4; ++c)
                for (int r = 0; r < 4; ++r)
                    EXPECT_EQ(uploaded[c][r], ctx.gbuffer_projection[c][r]);
            float written_depth = 0;
            glm::vec3 stored;
            glReadPixels(
                extent / 2, extent / 2, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &written_depth);
            glReadBuffer(GL_COLOR_ATTACHMENT0);
            glReadPixels(extent / 2, extent / 2, 1, 1, GL_RGB, GL_FLOAT, glm::value_ptr(stored));
            ASSERT_GT(written_depth, 0);
            glm::vec3 reconstructed;
            // This is the exact shared inverse uploaded by production AerialPass.
            ASSERT_TRUE(ReconstructFarWorldDepthPosition(
                {.5f, .5f}, written_depth, ctx.gbuffer_inverse_projection, reconstructed));
            const auto expected = PositionAt(extent / 2, extent / 2, axial, camera.Zoom, jitter);
            for (int i = 0; i < 3; ++i) {
                EXPECT_NEAR(reconstructed[i], expected[i], .02f);
                EXPECT_NEAR(reconstructed[i], stored[i], .02f);
            }

            // Feed the rasterized writer textures into a production Q54 reader.
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
            glFramebufferTexture2D(GL_FRAMEBUFFER,
                                   GL_COLOR_ATTACHMENT0,
                                   GL_TEXTURE_2D,
                                   static_cast<GLuint>(output),
                                   0);
            glDrawBuffer(GL_COLOR_ATTACHMENT0);
            glDisable(GL_DEPTH_TEST);
            auto reader = Production("debug_view.frag");
            ASSERT_TRUE(reader->IsValid());
            Bind(*reader, "gPosition", position);
            Bind(*reader, "gDepth", depth);
            reader->setInt("u_farWorldLadder", 1);
            reader->setInt("u_mode", 5);
            reader->setFloat("u_posScale", .00002f);
            reader->setMat4("u_gbufferInverseProjection", ctx.gbuffer_inverse_projection);
            glBindVertexArray(vao);
            Near(Draw(), glm::vec4(expected * .00002f + .5f, 1), 2e-6f);
        }
    }
}

TEST_F(FarWorldFogGl, ProductionConsumersUseDepthForFarCentersAndAllNeighbors) {
    const char* fragments[]{"lighting_pass.frag",
                            "ssao.frag",
                            "ssao_gtao.frag",
                            "ssao_bilateral_upsample.frag",
                            "scent_decal.frag",
                            "debug_view.frag"};
    for (const auto fragment : fragments) {
        SCOPED_TRACE(fragment);
        auto program = Production(fragment);
        ASSERT_TRUE(program->IsValid());
        auto& shader = *program;
        const std::string name(fragment);
        const bool lighting = name == "lighting_pass.frag";
        const bool decal = name == "scent_decal.frag";
        const bool debug = name == "debug_view.frag";
        const bool ssao = name == "ssao.frag";
        const bool upsample = name == "ssao_bilateral_upsample.frag";
        if (units.count("gNormalMaterial"))
            Input(shader,
                  "gNormalMaterial",
                  GL_RGBA8,
                  GL_RGBA,
                  std::vector<glm::vec4>(extent * extent, {.5f, .5f, 0, 1.0f / 255}));
        if (lighting) {
            Input(shader,
                  "gAlbedoRoughness",
                  GL_RGBA8,
                  GL_RGBA,
                  std::vector<glm::vec4>(extent * extent, {.3f, .2f, .1f, .7f}));
            Input(shader,
                  "gMetallicAO",
                  GL_RG16F,
                  GL_RG,
                  std::vector<glm::vec2>(extent * extent, {0, -2})); // S12 negative tag.
            Input(shader, "u_ssao", GL_R16F, GL_RED, std::vector<float>(extent * extent, 1));
            shader.setVec3("u_skyAmbientColor", glm::vec3(.3f));
            shader.setVec3("u_moonRadiance", glm::vec3(0));
            shader.setVec3("u_sun.direction", 0, 0, -1);
            shader.setVec3("u_moonDir", 0, 0, -1);
            shader.setInt("u_pointLightCount", 1);
            shader.setVec3("u_pointLights[0].position", 0, 0, -15990);
            shader.setVec3("u_pointLights[0].color", glm::vec3(1));
            shader.setFloat("u_pointLights[0].intensity", 1);
            shader.setFloat("u_pointLights[0].radius", 50);
            // Keep poisoned neighbors inside both the thickness band and the
            // distance falloff; a rejected occluder cannot validate depth reads.
            shader.setFloat("u_caveSkyMaxDist", 2);
            shader.setFloat("u_caveThickness", 1.5f);
            shader.setInt("u_caveSkySteps", 8);
            shader.setFloat("u_caveAmbientFloor", .1f);
        }
        if (ssao) {
            Input(shader,
                  "u_noiseTexture",
                  GL_RGB16F,
                  GL_RGB,
                  std::vector<glm::vec3>(extent * extent, {1, 0, 0}));
            for (int i = 0; i < 64; ++i)
                shader.setVec3("u_samples[" + std::to_string(i) + "]", .2f, .2f, .4f);
        }
        shader.setFloat("u_radius", 8);
        shader.setVec2("u_screenSize", extent, extent);
        if (upsample) {
            std::vector<float> ao(extent * extent, .2f);
            ao[center] = .9f;
            Input(shader, "u_aoHalf", GL_R16F, GL_RED, ao);
            shader.setVec2("u_halfTexel", 1.0f / extent, 1.0f / extent);
        }
        if (decal) {
            Input(shader,
                  "u_scentField",
                  GL_RG16F,
                  GL_RG,
                  std::vector<glm::vec2>(extent * extent, {.5f, .25f}));
            shader.setVec2("u_scentWorldOrigin", -10, -16010);
            shader.setFloat("u_scentInvWorldSpan", .05f);
            shader.setFloat("u_scentScale", 1);
        }
        if (debug) {
            shader.setInt("u_mode", 5);
            shader.setFloat("u_posScale", .00001f);
        }
        for (const bool mixed : {false, true}) {
            if (mixed && (decal || debug))
                continue; // These shaders have only a center position read.
            // Narrow view puts horizon/AO taps within a metre at the 2 km seam.
            const float fov = mixed ? .02f : 45;
            const glm::vec2 jitter = mixed ? glm::vec2(0) : glm::vec2(.001f, -.002f);
            auto projection = ReversedZPerspective(glm::radians(fov), 1, .1f, kFarPlaneMeters);
            projection[2][0] += jitter.x;
            projection[2][1] += jitter.y;
            shader.setMat4("u_projection", projection);
            shader.setMat4("u_gbufferInverseProjection", glm::inverse(projection));
            std::vector<float> depths(extent * extent);
            std::vector<glm::vec3> reference(extent * extent),
                poison(extent * extent, {0, 0, -1999});
            for (int y = 0; y < extent; ++y) {
                for (int x = 0; x < extent; ++x) {
                    const int index = y * extent + x;
                    const float axial = mixed ? (index == center ? 1999.75f : 2000.125f) : 16000;
                    depths[static_cast<std::size_t>(index)] = DepthAt(axial, kFarPlaneMeters);
                    reference[static_cast<std::size_t>(index)] =
                        PositionAt(x, y, axial, fov, jitter);
                }
            }
            if (mixed) {
                reference[center] = {0, 0, -2000}; // actual near RGB16F value
                poison[center] = reference[center];
            }
            Depth(shader, lighting ? "u_sceneDepth" : "gDepth", depths);
            const auto good = Texture(GL_TEXTURE_2D, GL_RGB32F, GL_RGB, reference.data());
            const auto bad = Texture(GL_TEXTURE_2D, GL_RGB16F, GL_RGB, poison.data());
            for (const bool cave : {false, true}) {
                if (!lighting && cave)
                    continue;
                shader.setFloat("u_caveAmbientOcclusion", cave ? 1.0f : 0.0f);
                Bind(shader, "gPosition", good);
                shader.setInt("u_farWorldLadder", 0);
                const auto expected = Draw();
                Bind(shader, "gPosition", bad);
                shader.setInt("u_farWorldLadder", 1);
                const auto actual = Draw();
                Near(actual, expected);
                shader.setInt("u_farWorldLadder", 0);
                const auto negative_control = Draw();
                // Demonstrate the poisoned reads matter, rather than accepting
                // a fixture whose position samples have no observable effect.
                if (mixed && (ssao || upsample || name == "ssao_gtao.frag" || (lighting && cave))) {
                    EXPECT_GT(std::abs(negative_control.r - expected.r), .005f);
                }
                if (!mixed && (decal || debug || lighting)) {
                    EXPECT_GT(glm::length(glm::vec3(negative_control - expected)), .005f);
                }
                shader.setMat4("u_gbufferInverseProjection", glm::mat4(0));
                EXPECT_EQ(Draw(), negative_control) << "Legacy ignores the reconstruction matrix";
                shader.setMat4("u_gbufferInverseProjection", glm::inverse(projection));
            }
            if (mixed) {
                // Sky neighbors must stay open even when their stored position
                // contains a plausible occluder. The near center remains valid.
                std::vector<float> sky_depths(extent * extent, 0);
                sky_depths[center] = depths[center];
                Depth(shader, lighting ? "u_sceneDepth" : "gDepth", sky_depths);
                std::vector<glm::vec3> sky_positions(extent * extent, glm::vec3(0));
                sky_positions[center] = reference[center];
                Input(shader, "gPosition", GL_RGB32F, GL_RGB, sky_positions);
                shader.setInt("u_farWorldLadder", 0);
                const auto open = Draw();
                Bind(shader, "gPosition", bad);
                shader.setInt("u_farWorldLadder", 1);
                Near(Draw(), open);
                shader.setInt("u_farWorldLadder", 0);
                const auto legacy = Draw();
                Depth(shader,
                      lighting ? "u_sceneDepth" : "gDepth",
                      std::vector<float>(extent * extent, 0));
                EXPECT_EQ(Draw(), legacy)
                    << "Legacy position reads ignore depth, including neighbors";
            }
        }
    }
}

TEST_F(FarWorldFogGl, ProductionSkyInvalidSamplesAndUnderwaterPreserveBackgrounds) {
    const char* fragments[]{"lighting_pass.frag",
                            "ssao.frag",
                            "ssao_gtao.frag",
                            "ssao_bilateral_upsample.frag",
                            "scent_decal.frag",
                            "debug_view.frag",
                            "volumetric_lighting.frag"};
    for (const auto fragment : fragments) {
        SCOPED_TRACE(fragment);
        auto program = Production(fragment);
        ASSERT_TRUE(program->IsValid());
        auto& shader = *program;
        const bool aerial = std::string(fragment) == "volumetric_lighting.frag";
        const bool ao = std::string(fragment).find("ssao") == 0;
        if (!aerial)
            Input(shader,
                  "gPosition",
                  GL_RGB16F,
                  GL_RGB,
                  std::vector<glm::vec3>(extent * extent, {0, 0, -16000}));
        shader.setInt("u_farWorldLadder", 1);
        shader.setInt("u_mode", 5);
        const char* depth_name =
            std::string(fragment) == "lighting_pass.frag" ? "u_sceneDepth" : "gDepth";
        for (const float depth : {0.0f, .5f}) {
            Depth(shader, depth_name, std::vector<float>(extent * extent, depth));
            for (const auto inverse :
                 {glm::mat4(0), glm::mat4(std::numeric_limits<float>::quiet_NaN())}) {
                shader.setMat4("u_gbufferInverseProjection", inverse);
                shader.setMat4("u_inverseProjection", inverse);
                const auto actual = Draw();
                EXPECT_EQ(actual.r, ao ? 1.0f : 0.0f);
                EXPECT_EQ(actual.g, 0);
                EXPECT_EQ(actual.b, 0);
                if (std::string(fragment) == "debug_view.frag" && depth == 0) {
                    // Depth diagnostics retain the hardware-depth sky fallback;
                    // sky still has no position in Position/Normal/Material views.
                    shader.setInt("u_mode", 3);
                    EXPECT_EQ(Draw().r, 1);
                    shader.setInt("u_mode", 5);
                }
                if (aerial) {
                    shader.setFloat("u_underwater", 1);
                    const auto murk = Draw();
                    EXPECT_GT(murk.a, .9f);
                    EXPECT_LE(murk.a, .92f);
                    Near(glm::vec4(glm::vec3(murk), 0), {.04f, .18f, .26f, 0}, 1e-6f);
                    shader.setFloat("u_underwater", 0);
                }
            }
        }
    }
}
} // namespace
