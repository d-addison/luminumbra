#include "../support/UniqueTempPath.h"
#include "TerrainCullingTestPeer.h"
#include "pass_resource_probe.h"
#include "rendering/AttributedGl.h"
#include "rendering/Camera.h"
#include "rendering/DiagnosticDrawTable.h"
#include "rendering/FarWorldRenderer.h"
#include "rendering/GBufferTargets.h"
#include "rendering/PerfLeverProbe.h"
#include "rendering/RenderContext.h"
#include "rendering/RenderResourceRegistry.h"
#include "rendering/Shader.h"
#include "rendering/TimeOfDayModel.h"
#include "rendering/passes/DebugViewPass.h"
#include "rendering/passes/LightingPass.h"
#include "rendering/passes/PassGlHelpers.h"
#include "rendering/rhi/gl/FarVolumeGlBackend.h"
#include "rhi_8_fixture.h"
#include "rhi_program_probe.h"
#include <glad/glad.h>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/packing.hpp>
#include <glm/vec2.hpp>

#include <GLFW/glfw3.h>
#include <gtest/gtest.h>
#include <luminumbra/rendering/RenderView.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using namespace Luminumbra::Rendering;
using Pass = DebugViewPass;

std::string Source(std::string_view path) {
    // Match the existing source contracts: native text mode normalizes Windows checkout CRLF.
    std::ifstream input(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / path);
    EXPECT_TRUE(input.good()) << path;
    std::ostringstream output;
    output << input.rdbuf();
    return output.str();
}

std::uint64_t Hash(std::string_view text) {
    std::uint64_t hash = 14695981039346656037ULL;
    for (const char character : text) {
        hash = (hash ^ static_cast<unsigned char>(character)) * 1099511628211ULL;
    }
    return hash;
}

std::string CaptureOff(std::string_view text,
                       std::string_view guard = "#ifdef LUMIN_DIAG_CONTRIBUTIONS\n") {
    // Preserve every byte outside additive, unnested contribution guards, including blank lines.
    std::string result;
    std::size_t position = 0;
    while (position < text.size()) {
        const auto begin = text.find(guard, position);
        if (begin == std::string_view::npos) {
            result += text.substr(position);
            break;
        }
        result += text.substr(position, begin - position);
        const auto end = text.find("#endif\n", begin);
        EXPECT_NE(end, std::string_view::npos);
        if (end == std::string_view::npos) {
            return {};
        }
        const auto body = text.substr(begin + guard.size(), end - begin - guard.size());
        EXPECT_EQ(body.find("#if"), std::string_view::npos);
        EXPECT_EQ(body.find("#else"), std::string_view::npos);
        position = end + std::string_view("#endif\n").size();
    }
    return result;
}

class DiagnosticContributionsGl : public ::testing::Test {
protected:
    void SetUp() override {
        initialized_ = glfwInit() == GLFW_TRUE;
        ASSERT_TRUE(initialized_);
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
        glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
        window_ = glfwCreateWindow(8, 8, "contributions", nullptr, nullptr);
        ASSERT_NE(window_, nullptr);
        glfwMakeContextCurrent(window_);
        ASSERT_NE(gladLoadGLLoader(reinterpret_cast<GLADloadproc>(glfwGetProcAddress)), 0);
    }
    void TearDown() override {
        Pass::controls() = {};
        if (window_) {
            glfwDestroyWindow(window_);
        }
        if (initialized_) {
            glfwTerminate();
        }
    }

private:
    bool initialized_ = false;
    GLFWwindow* window_ = nullptr;
};
void CheckShadowFootprintPositionValidity(Shader& shader,
                                          bool ladder,
                                          const std::array<GLuint, 9>& textures) {
    const auto draw = [&](int mode) {
        shader.setVec4("u_cascadeSplits", glm::vec4(1, 2, 3, 4));
        shader.setInt("u_contributionMode", mode);
        AttributedGl::Submit(glDrawArrays, static_cast<GLenum>(GL_TRIANGLE_STRIP), 0, 4);
        glReadBuffer(GL_COLOR_ATTACHMENT1);
        std::array<float, 16> result{};
        glReadPixels(0, 0, 2, 2, GL_RGBA, GL_FLOAT, result.data());
        return result;
    };
    constexpr std::array<float, 4> regular = {0.5f, 1, 0, 0};
    glClearTexImage(textures[3], 0, GL_RGBA, GL_FLOAT, regular.data());
    glm::mat4 footprint_light(1);
    footprint_light[2][2] = 0;
    shader.setMat4("u_lightSpaceMatrices[0]", footprint_light);
    // All 16 validity masks cover single invalid lanes (including diagonals),
    // rows, columns, mixed lanes, an empty quad and the fully valid control.
    // Both position backends reject cleared/nonfinite storage; Ladder also
    // rejects cleared depth even when the stored position still looks valid.
    const int invalid_kinds = ladder ? 4 : 3;
    for (int invalid_kind = 0; invalid_kind < invalid_kinds; ++invalid_kind) {
        for (unsigned int valid_mask = 0; valid_mask < 16; ++valid_mask) {
            SCOPED_TRACE(::testing::Message() << (ladder) << invalid_kind << valid_mask);
            std::array<float, 16> positions{};
            std::array<float, 16> depths{};
            for (std::size_t pixel = 0; pixel < 4; ++pixel) {
                positions[4 * pixel] = 0.02f * static_cast<float>(pixel % 2);
                positions[4 * pixel + 1] = 0.02f * static_cast<float>(pixel / 2);
                positions[4 * pixel + 2] = -1;
                positions[4 * pixel + 3] = 1;
                depths[4 * pixel] = 0.5f;
                if ((valid_mask & (1U << pixel)) == 0) {
                    if (invalid_kind == 3) {
                        depths[4 * pixel] = 0;
                    } else {
                        const float invalid =
                            invalid_kind == 0
                                ? 0.0f
                                : (invalid_kind == 1 ? std::numeric_limits<float>::quiet_NaN()
                                                     : std::numeric_limits<float>::infinity());
                        positions[4 * pixel] = invalid;
                        positions[4 * pixel + 1] = invalid;
                        positions[4 * pixel + 2] = invalid;
                    }
                }
            }
            glTextureSubImage2D(textures[0], 0, 0, 0, 2, 2, GL_RGBA, GL_FLOAT, positions.data());
            glTextureSubImage2D(textures[4], 0, 0, 0, 2, 2, GL_RGBA, GL_FLOAT, depths.data());
            const auto footprint = draw(Pass::ShadowFootprint);
            const auto cascades = draw(Pass::ShadowCascade);
            // Frustum status must not overwrite an invalid-quad sentinel.
            footprint_light[3][0] = 10;
            shader.setMat4("u_lightSpaceMatrices[0]", footprint_light);
            const auto outside = draw(Pass::ShadowFootprint);
            footprint_light[3][0] = 0;
            shader.setMat4("u_lightSpaceMatrices[0]", footprint_light);
            for (std::size_t pixel = 0; pixel < 4; ++pixel) {
                if ((valid_mask & (1U << pixel)) != 0) {
                    const float outside_sentinel = valid_mask == 15 ? -1.0f : -2.0f;
                    EXPECT_EQ((std::array<float, 4>{outside[4 * pixel],
                                                    outside[4 * pixel + 1],
                                                    outside[4 * pixel + 2],
                                                    outside[4 * pixel + 3]}),
                              (std::array<float, 4>{
                                  outside_sentinel, outside_sentinel, outside_sentinel, 1}));
                    EXPECT_FLOAT_EQ(footprint[4 * pixel + 3], 1);
                    EXPECT_FLOAT_EQ(cascades[4 * pixel], 0);
                    if (valid_mask == 15) {
                        EXPECT_TRUE(std::isfinite(footprint[4 * pixel + 2]));
                        EXPECT_GE(footprint[4 * pixel], 0);
                        EXPECT_GE(footprint[4 * pixel + 1], 0);
                    } else {
                        EXPECT_EQ((std::array<float, 3>{footprint[4 * pixel],
                                                        footprint[4 * pixel + 1],
                                                        footprint[4 * pixel + 2]}),
                                  (std::array<float, 3>{-2, -2, -2}));
                    }
                }
            }
            if (valid_mask == 0 && (invalid_kind == 0 || invalid_kind == 3)) {
                for (std::size_t pixel = 0; pixel < 4; ++pixel) {
                    EXPECT_FLOAT_EQ(footprint[4 * pixel + 3], 0);
                }
            }
        }
    }
}

} // namespace

TEST(DiagnosticContributions, CatalogueLegendsAndCycleCoverEveryNamedTermAndUnsupportedPlane) {
    auto& control = Pass::controls();
    control = {};
    control.enabled = true;
    int legacy = Pass::Position;
    for (int mode = Pass::DrawId; mode <= Pass::Overdraw; ++mode) {
        Pass::cycle_mode(legacy);
        EXPECT_EQ(control.view, mode);
        EXPECT_EQ(legacy, Pass::None);
        EXPECT_EQ(
            Pass::identity_mode(Pass::identity_mode_names[static_cast<std::size_t>(mode - 5)]),
            mode);
        if (Pass::contribution_mode(mode)) {
            EXPECT_FALSE(Pass::contribution_legend(mode).empty());
            EXPECT_EQ(Pass::contribution_legend(mode).find("unsupported") != std::string_view::npos,
                      !Pass::supported_contribution(mode));
        }
    }
    Pass::cycle_mode(legacy);
    EXPECT_EQ(control.view, Pass::None);
    for (const int invalid : {-1, 0, 11, 30, std::numeric_limits<int>::max()}) {
        EXPECT_FALSE(Pass::supported_contribution(invalid));
    }
    EXPECT_EQ(Pass::identity_mode("direct-sun"), Pass::DirectSun);
    EXPECT_EQ(Pass::identity_mode("fog-atmosphere"), Pass::Fog);
    EXPECT_EQ(Pass::identity_mode("normal-world"), Pass::NormalWorld);
    EXPECT_EQ(Pass::identity_mode("unknown-term"), Pass::None);
    control = {};
}

TEST(DiagnosticContributions, ExtentsAreValidatedBeforeAllocationWithoutOverflow) {
    EXPECT_TRUE(Pass::contribution_extent(4096, 4096));
    EXPECT_TRUE(Pass::contribution_extent(16384, 1024));
    for (const auto& extent :
         std::array<std::array<unsigned int, 2>, 7>{{{0, 1},
                                                     {1, 0},
                                                     {16385, 1},
                                                     {1, 16385},
                                                     {4096, 4097},
                                                     {16384, 16384},
                                                     {std::numeric_limits<unsigned int>::max(),
                                                      std::numeric_limits<unsigned int>::max()}}}) {
        EXPECT_FALSE(Pass::contribution_extent(extent[0], extent[1]));
    }
}

TEST(DiagnosticContributions, LiveTermsNeverRequestIdentityReplayOrInspectorReadback) {
    auto& control = Pass::controls();
    control = {};
    Pass pass;
    for (int mode = Pass::DirectSun; mode <= Pass::ShadowPlane; ++mode) {
        control.enabled = true;
        control.refresh = true;
        control.inspector_open = true;
        control.view = mode;
        EXPECT_EQ(pass.mode(), mode);
        EXPECT_FALSE(pass.begin_frame(RenderContext{}));
        EXPECT_FALSE(control.refresh);
        EXPECT_TRUE(control.result.empty());
    }
    control.enabled = false;
    EXPECT_EQ(pass.mode(), Pass::None);
    control = {};
}

std::string ReferenceLightingSource() {
    auto source = Source("res/shaders/lighting_pass.frag");
    for (const std::string name : {"far_world_position.glsl",
                                   "config_constants.gen.glsl",
                                   "gbuffer_finish.glsl",
                                   "surface_weather.glsl",
                                   "cloud_shadow.glsl"}) {
        const std::string directive = "#include \"" + name + "\"";
        const auto include = source.find(directive);
        if (include == std::string::npos) {
            throw std::runtime_error("Missing lighting include");
        }
        source.replace(include, directive.size(), Source("res/shaders/" + name));
    }
    return source;
}

class ShadowFilterProbe {
public:
    ShadowFilterProbe() {
        glGenTextures(1, &output);
        glBindTexture(GL_TEXTURE_2D, output);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, 1, 1, 0, GL_RGBA, GL_FLOAT, nullptr);
        glGenFramebuffers(1, &framebuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, output, 0);
        glDrawBuffer(GL_COLOR_ATTACHMENT0);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glViewport(0, 0, 1, 1);
        glGenVertexArrays(1, &vao);
        glBindVertexArray(vao);
        glGenTextures(1, &shadows);
    }
    ~ShadowFilterProbe() {
        glUseProgram(0);
        glDeleteProgram(program);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &framebuffer);
        glDeleteTextures(1, &output);
        glDeleteTextures(1, &shadows);
        glBindVertexArray(0);
        glDeleteVertexArrays(1, &vao);
    }
    ShadowFilterProbe(const ShadowFilterProbe&) = delete;
    ShadowFilterProbe& operator=(const ShadowFilterProbe&) = delete;
    void shadow_probe(const char* filename) {
        const auto source = Source(std::string("res/shaders/") + filename);
        const auto begin = source.find("float filteredShadow(");
        ASSERT_NE(begin, std::string::npos);
        const auto end = source.find("\n}\n", begin);
        ASSERT_NE(end, std::string::npos);
        // The extracted function must also be called by the shipping consumer.
        ASSERT_NE(source.find("filteredShadow(", end), std::string::npos);
        const auto tint_begin = source.find("vec3 SampleShadowTint(");
        ASSERT_NE(tint_begin, std::string::npos);
        const auto tint_end = source.find("\n}\n", tint_begin);
        ASSERT_NE(tint_end, std::string::npos);
        const std::string fragment = R"(#version 450 core
uniform sampler2DArray u_shadowCascades;
uniform sampler2DArray u_shadowTintCascades;
uniform int u_shadowTintEnabled;
uniform mat4 u_lightSpaceMatrices[4];
uniform vec4 u_cascadeSplits;
uniform vec3 projected;
uniform int layer;
uniform bool probeTint;
uniform float bias;
out vec4 result;
)" + source.substr(begin, end + 3 - begin) +
                                     source.substr(tint_begin, tint_end + 3 - tint_begin) +
                                     R"(
void main() {
    vec3 value = probeTint ? SampleShadowTint(projected * 2 - 1, float(layer) + 0.5)
                          : vec3(filteredShadow(projected, layer, bias));
    result = vec4(value, 1);
}
)";
        const char* vertex = R"(#version 450 core
void main() {
    vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
    gl_Position = vec4(p * 2 - 1, 0, 1);
})";
        glUseProgram(0);
        glDeleteProgram(program);
        program = glCreateProgram();
        for (const auto& stage :
             {std::pair<GLenum, const char*>{GL_VERTEX_SHADER, vertex},
              std::pair<GLenum, const char*>{GL_FRAGMENT_SHADER, fragment.c_str()}}) {
            const GLuint shader = glCreateShader(stage.first);
            glShaderSource(shader, 1, &stage.second, nullptr);
            glCompileShader(shader);
            GLint compiled = GL_FALSE;
            glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
            ASSERT_EQ(compiled, GL_TRUE) << filename;
            glAttachShader(program, shader);
            glDeleteShader(shader);
        }
        glLinkProgram(program);
        GLint linked = GL_FALSE;
        glGetProgramiv(program, GL_LINK_STATUS, &linked);
        ASSERT_EQ(linked, GL_TRUE);
        glUseProgram(program);
        glDisable(GL_DEPTH_TEST);
        glUniform1i(glGetUniformLocation(program, "u_shadowCascades"), 0);
        glUniform1i(glGetUniformLocation(program, "u_shadowTintCascades"), 0);
        glUniform1i(glGetUniformLocation(program, "u_shadowTintEnabled"), 1);
        glUniform4f(glGetUniformLocation(program, "u_cascadeSplits"), 1, 2, 3, 4);
        const glm::mat4 identity(1);
        for (int index = 0; index < 4; ++index) {
            const auto name = "u_lightSpaceMatrices[" + std::to_string(index) + "]";
            glUniformMatrix4fv(
                glGetUniformLocation(program, name.c_str()), 1, GL_FALSE, &identity[0][0]);
        }
        glUniform1f(glGetUniformLocation(program, "bias"), 0.002f);
    }

    float shadow_sample(const glm::vec3& projected, int layer, bool tint = false) {
        glUniform3fv(glGetUniformLocation(program, "projected"), 1, &projected[0]);
        glUniform1i(glGetUniformLocation(program, "layer"), layer);
        glUniform1i(glGetUniformLocation(program, "probeTint"), tint ? 1 : 0);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        std::array<float, 4> pixel{};
        glReadPixels(0, 0, 1, 1, GL_RGBA, GL_FLOAT, pixel.data());
        return pixel[0];
    }

    GLuint shadows = 0;

private:
    GLuint program = 0, framebuffer = 0, output = 0, vao = 0;
};

TEST_F(DiagnosticContributionsGl, PresetApplicationSchedulesOnlyTheLowerCascadeTiers) {
    using namespace luminumbra::core;
    using Intervals = ShadowCascadeSchedule::Intervals;
    for (auto preset : {GraphicsPreset::Low,
                        GraphicsPreset::Medium,
                        GraphicsPreset::High,
                        GraphicsPreset::Ultra}) {
        GraphicsSettings settings;
        ASSERT_TRUE(SelectGraphicsPreset(settings, preset));
        ResolvedGraphics resolved;
        std::string error;
        ASSERT_TRUE(ResolveGraphics(settings, {}, resolved, error)) << error;
        RenderPipeline pipeline;
        ASSERT_TRUE(pipeline.apply_graphics(resolved));
        auto schedule = TerrainCullingTestPeer::InitShadow(pipeline, LUMINUMBRA_SOURCE_ROOT, 8)
                            .cascade_schedule();
        const auto expected = preset == GraphicsPreset::Low ? Intervals{1, 2, 4, 4}
                              : preset == GraphicsPreset::Medium
                                  ? Intervals{1, 1, 2, 2}
                                  : ShadowCascadeSchedule::kEveryFrame;
        ASSERT_EQ(schedule.intervals(), expected);
        for (std::uint64_t frame = 0; frame < 9; ++frame) {
            const auto mask = schedule.plan({.frame_index = frame});
            for (std::size_t i = 0; i < mask.size(); ++i) {
                const auto period = static_cast<std::uint64_t>(expected[i]);
                EXPECT_EQ(mask[i], frame == 0 || frame % period == i % period);
            }
        }
    }
}

FarVolumeRenderMesh FarSunRidge(bool ceiling) {
    FarVolumeRenderMesh mesh;
    mesh.request = {{1, 0, 0}, {0, 96}, 1};
    mesh.content = mesh.terrain_content = Luminumbra::World::FarVolumeContent::Mixed;
    const auto triangle = [&](int x, int y, int z, bool down) {
        const auto first = static_cast<std::uint32_t>(mesh.vertices.size());
        for (const auto offset : {glm::ivec2(-2, -2), glm::ivec2(-2, 2), glm::ivec2(2, 0)}) {
            FarTileVertex vertex;
            EXPECT_TRUE(EncodeFarTileVertex({double(x + offset.x), double(y), double(z + offset.y)},
                                            {0, down ? -1.0 : 1.0, 0},
                                            1,
                                            512,
                                            vertex));
            mesh.vertices.push_back(vertex);
        }
        mesh.indices.insert(mesh.indices.end(),
                            {first, first + (down ? 2u : 1u), first + (down ? 1u : 2u)});
    };
    // Identical upward-facing floors. Only the second has a downward-facing roof.
    triangle(80, 0, 208, false);
    triangle(80, 0, 304, false);
    if (ceiling)
        triangle(80, 4, 304, true);
    for (int z = 16; z < 512; z += 32)
        triangle(144, 80, z, false);
    mesh.terrain_indices = mesh.indices.size();
    return mesh;
}

TEST_F(DiagnosticContributionsGl, FarSunWorldClockHashAndCaveFloorUseSubmittedLadderGeometry) {
    using Luminumbra::world::WorldCalendar;
    using Luminumbra::world::WorldClock;
    const auto calendar = WorldCalendar::Legacy();
    const std::uint64_t day = calendar.dayLengthTicks;
    const auto travel = [&](std::uint64_t tick) {
        const WorldClock clock(tick, calendar);
        return ComputeSunGeometry(TimeOfDayFromWorldClock(clock),
                                  ComputeSeason(clock).sunDeclination)
            .direction;
    };
    FarVolumeGlDriver driver({.vertex_pool_bytes = 0, .index_pool_bytes = 0});
    FarWorldTerrainCoverage terrain;
    const auto submit = [&](bool ceiling) {
        const auto mesh = FarSunRidge(ceiling);
        const auto allocation = UploadFarVolumeGpu(mesh, driver);
        ASSERT_NE(allocation, nullptr);
        FarVolumeDrawRecord record;
        record.identity.key = {1, 0, 0};
        record.request = mesh.request;
        record.resource = allocation.get();
        record.horizontal_outer_clip_meters = 1024;
        record.terrain_indices = mesh.terrain_indices;
        terrain.Begin({0, 0, 608});
        terrain.RecordSubmitted(record);
    };
    submit(true);
    LightingPass pass;
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "res/shaders";
    Shader shader((root / "lighting_pass.vert").string().c_str(),
                  (root / "lighting_pass.frag").string().c_str(),
                  {},
                  {"LUMIN_DIAG_CONTRIBUTIONS 1"});
    ASSERT_TRUE(shader.IsValid()) << shader.Diagnostic();
    ShadowFilterProbe target;
    constexpr std::array<GLenum, 2> outputs{GL_NONE, GL_COLOR_ATTACHMENT0};
    glDrawBuffers(2, outputs.data());
    glVertexAttrib2f(1, 0.5f, 0.5f);
    std::array<GLuint, 4> textures{};
    glCreateTextures(GL_TEXTURE_2D, static_cast<GLsizei>(textures.size()), textures.data());
    for (GLuint i = 0; i < textures.size(); ++i) {
        glTextureStorage2D(textures[i], 1, GL_RGBA32F, 1, 1);
        glTextureParameteri(textures[i], GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTextureParameteri(textures[i], GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glBindTextureUnit(i, textures[i]);
    }
    const auto fill = [&](std::size_t i, const std::array<float, 4>& value) {
        glClearTexImage(textures[i], 0, GL_RGBA, GL_FLOAT, value.data());
    };
    fill(1, {0.5f, 1, 0, 1.0f / 255});
    fill(2, {0, -2, 0, 0});
    fill(3, {0.5f, 0.5f, 0.5f, 1});
    shader.use();
    shader.setInt("gNormalMaterial", 1);
    shader.setInt("gMetallicAO", 2);
    shader.setInt("gAlbedoRoughness", 3);
    shader.setInt("u_sceneDepth", 3);
    shader.setInt("u_shadowCascades", 4);
    shader.setInt("u_shadowTintCascades", 4);
    shader.setInt("u_farWorldLadder", 1);
    shader.setInt("u_contributionMode", Pass::ShadowFactor);
    shader.setVec3("u_sun.color", glm::vec3(1));
    shader.setVec3("u_viewPos", glm::vec3(0, 0, 608));
    shader.setMat4("u_inverseView", glm::translate(glm::mat4(1), glm::vec3(0, 0, 608)));
    glm::mat4 inverse(1);
    inverse[2][2] = -1;
    shader.setMat4("u_gbufferInverseProjection", inverse);
    const auto capture = [&](std::uint64_t tick, float split = 250.0f) {
        const auto direction = travel(tick);
        const bool ready = pass.prepare_far_sun(terrain, direction);
        EXPECT_EQ(ready, direction.y < 0);
        shader.use();
        shader.setVec3("u_sun.direction", direction);
        shader.setInt("u_farSunEnabled", ready ? 1 : 0);
        shader.setVec4("u_cascadeSplits", glm::vec4(15, 40, 100, split));
        std::array<float, 2> result{};
        for (std::size_t i = 0; i < result.size(); ++i) {
            // Stored ladder position includes the half-sample view-ray bias.
            const glm::vec3 p(80, 0, i == 0 ? -400 : -304);
            const auto biased = p + 2.0f * glm::normalize(p);
            fill(0, {biased.x, biased.y, biased.z, 1});
            AttributedGl::Submit(glDrawArrays, static_cast<GLenum>(GL_POINTS), 0, 1);
            std::array<float, 4> pixel{};
            glReadPixels(0, 0, 1, 1, GL_RGBA, GL_FLOAT, pixel.data());
            EXPECT_EQ(pixel[3], 1);
            result[i] = pixel[0];
        }
        return result;
    };
    // Include every compute output, including empty slots. A prior frame must
    // never contribute stale visibility to a fixed clock capture.
    const auto field_hash = [] {
        GLint buffer = 0;
        glGetIntegeri_v(GL_SHADER_STORAGE_BUFFER_BINDING, 6, &buffer);
        EXPECT_NE(buffer, 0);
        std::string bytes(320 * 256 * sizeof(float), '\0');
        if (buffer != 0)
            glGetNamedBufferSubData(static_cast<GLuint>(buffer),
                                    sizeof(FarWorldTerrainCoverage::SunTiles),
                                    static_cast<GLsizeiptr>(bytes.size()),
                                    bytes.data());
        return Hash(bytes);
    };
    const auto morning = 2 * day + 5 * day / 16;
    const auto first = capture(morning);
    const auto morning_hash = field_hash();
    EXPECT_LT(first[0], 0.5f);
    EXPECT_EQ(first[1], 1);
    EXPECT_EQ(pass.far_sun_stats().dispatches, 1u);
    EXPECT_EQ(pass.far_sun_stats().max_probes, 320u * 256 * 16);
    EXPECT_EQ(pass.far_sun_stats().uploaded_bytes, sizeof(FarWorldTerrainCoverage::SunTiles));
    constexpr std::array<float, 2> lit{1, 1};
    EXPECT_EQ(capture(morning, 500), lit);
    EXPECT_EQ(pass.far_sun_stats().columns, 0u);
    EXPECT_EQ(capture(2 * day + day / 2), lit);
    EXPECT_NE(field_hash(), morning_hash);
    EXPECT_EQ(pass.far_sun_stats().uploaded_bytes, 0u);
    EXPECT_EQ(capture(3 * day), lit);
    EXPECT_EQ(pass.far_sun_stats().dispatches, 0u);
    EXPECT_EQ(capture(morning), first);
    EXPECT_EQ(field_hash(), morning_hash);
    EXPECT_EQ(capture(morning + calendar.daysPerYear * day), first);
    EXPECT_EQ(field_hash(), morning_hash);
    fill(1, {0.5f, 1, 0, 200.0f / 255});
    EXPECT_EQ(capture(morning), lit);
    fill(1, {0.5f, 1, 0, 1.0f / 255});
    submit(false);
    const auto exposed = capture(morning);
    EXPECT_LT(exposed[1], 0.5f);
    EXPECT_NE(field_hash(), morning_hash);
    terrain.Clear();
    EXPECT_FALSE(pass.prepare_far_sun(terrain, travel(morning)));
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    glDeleteTextures(static_cast<GLsizei>(textures.size()), textures.data());
}

TEST(DiagnosticContributions, LightBoundsContainEveryCornerAndOrderDepthTowardTheLight) {
    EXPECT_NE(Source("src/luminumbra_client/rendering/RenderPipeline.cpp")
                  .find("PassGl::shadow_projection_from_bounds("),
              std::string::npos);
    for (const auto range : {glm::vec2(-90, 10), glm::vec2(-90, -30), glm::vec2(10, 90)}) {
        const glm::vec3 minimum(-12, -8, range.x);
        const glm::vec3 maximum(9, 15, range.y);
        const auto projection = PassGl::shadow_projection_from_bounds(minimum, maximum);
        glm::vec4 planes[6];
        PassGl::ExtractFrustumPlanes(projection, planes, PassGl::ClipDepth::NegativeOneToOne);
        for (int x = 0; x < 2; ++x)
            for (int y = 0; y < 2; ++y)
                for (int z = 0; z < 2; ++z) {
                    const glm::vec4 point(x ? maximum.x : minimum.x,
                                          y ? maximum.y : minimum.y,
                                          z ? maximum.z : minimum.z,
                                          1);
                    const auto clip = projection * point;
                    EXPECT_NEAR(clip.x, x ? 1 : -1, 1e-5);
                    EXPECT_NEAR(clip.y, y ? 1 : -1, 1e-5);
                    EXPECT_NEAR(clip.z, z ? -1 : 1, 1e-5);
                    for (const auto& plane : planes)
                        EXPECT_GE(glm::dot(plane, point), -1e-4);
                }
        const auto closest = projection * glm::vec4(0, 0, maximum.z, 1);
        const auto farthest = projection * glm::vec4(0, 0, minimum.z, 1);
        EXPECT_LT(closest.z, farthest.z); // GL_LESS shadow depth, independent of scene reversed-Z.
    }
}

TEST_F(DiagnosticContributionsGl,
       ProductionShadowFiltersInterpolateComparisonsAtEveryResolutionAndCascade) {
    for (const auto& consumer : {std::pair{"lighting_pass.frag", 4}}) {
        ShadowFilterProbe probe;
        ASSERT_NO_FATAL_FAILURE(probe.shadow_probe(consumer.first));
        const GLuint shadows = probe.shadows;
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D_ARRAY, shadows);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER);
        const std::array<float, 4> border = {1, 1, 1, 1};
        glTexParameterfv(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_BORDER_COLOR, border.data());
        for (const int size : {8, 32, 1024, 1536, 2048}) {
            SCOPED_TRACE(size);
            // One layer at a time, bounded to 2048^2 floats (16 MiB) of CPU staging.
            const auto extent = static_cast<std::size_t>(size);
            std::vector<float> depths(extent * extent);
            glTexImage3D(
                GL_TEXTURE_2D_ARRAY, 0, GL_R32F, size, size, 4, 0, GL_RED, GL_FLOAT, nullptr);
            for (int layer = 0; layer < 4; ++layer) {
                for (int y = 0; y < size; ++y)
                    for (int x = 0; x < size; ++x)
                        depths[static_cast<std::size_t>(y) * extent + static_cast<std::size_t>(x)] =
                            (layer % 2 == 0 ? x : y) < size / 2 ? 0.25f : 0.75f;
                glTexSubImage3D(GL_TEXTURE_2D_ARRAY,
                                0,
                                0,
                                0,
                                layer,
                                size,
                                size,
                                1,
                                GL_RED,
                                GL_FLOAT,
                                depths.data());
                for (int step = -48; step <= 48; ++step) {
                    const float offset = static_cast<float>(step) / 16;
                    glm::vec3 projected(0.5f, 0.5f, 0.5f);
                    projected[layer % 2] += offset / static_cast<float>(size);
                    // Independent continuous box-area oracle, including the white border.
                    const float position = 0.5f * static_cast<float>(size) + offset;
                    const float width = static_cast<float>(consumer.second);
                    const float left = position - 0.5f * width;
                    const float right = position + 0.5f * width;
                    const float lit =
                        std::max(0.0f, right - std::max(left, 0.5f * static_cast<float>(size)));
                    const float border_lit = std::max(0.0f, std::min(right, 0.0f) - left);
                    const float expected = (lit + border_lit) / width;
                    EXPECT_NEAR(probe.shadow_sample(projected, layer), expected, 1e-6f);
                }
                EXPECT_FLOAT_EQ(probe.shadow_sample(glm::vec3(0.5f, 0.5f, 0), layer), 1);
                EXPECT_FLOAT_EQ(probe.shadow_sample(glm::vec3(0.5f, 0.5f, 1), layer), 0);
                EXPECT_FLOAT_EQ(probe.shadow_sample(glm::vec3(0.5f), layer, true), 0.75f);
                for (int axis = 0; axis < 3; ++axis)
                    for (const float outside : {-0.001f, 1.001f}) {
                        glm::vec3 projected(0.5f);
                        projected[axis] = outside;
                        EXPECT_FLOAT_EQ(probe.shadow_sample(projected, layer), 1);
                        EXPECT_FLOAT_EQ(probe.shadow_sample(projected, layer, true), 1);
                    }
                // Border taps carry white visibility, rather than clamping an occluder.
                EXPECT_NEAR(probe.shadow_sample(glm::vec3(0, 0, 0.5f), layer), 0.75f, 1e-6f);
            }
        }
    }
}

TEST_F(DiagnosticContributionsGl, FroxelTintIsIdentityOutsideEveryLightPlane) {
    const auto source = Source("res/shaders/froxel_inject.comp");
    const char* text = source.c_str();
    const GLuint shader = glCreateShader(GL_COMPUTE_SHADER);
    glShaderSource(shader, 1, &text, nullptr);
    glCompileShader(shader);
    GLint compiled = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    ASSERT_EQ(compiled, GL_TRUE);
    const GLuint program = glCreateProgram();
    glAttachShader(program, shader);
    glDeleteShader(shader);
    glLinkProgram(program);
    GLint linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    ASSERT_EQ(linked, GL_TRUE);
    glUseProgram(program);

    std::array<GLuint, 3> textures{};
    glGenTextures(static_cast<GLsizei>(textures.size()), textures.data());
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D_ARRAY, textures[0]);
    const std::array<float, 4> depth = {1, 1, 1, 1};
    glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_R32F, 1, 1, 4, 0, GL_RED, GL_FLOAT, depth.data());
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D_ARRAY, textures[1]);
    const std::array<float, 12> tint = {
        .25f, .5f, .75f, .25f, .5f, .75f, .25f, .5f, .75f, .25f, .5f, .75f};
    glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGB32F, 1, 1, 4, 0, GL_RGB, GL_FLOAT, tint.data());
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_3D, textures[2]);
    // One 8x8 workgroup writes slice zero; readback is bounded to 256 floats.
    glTexStorage3D(GL_TEXTURE_3D, 1, GL_RGBA16F, 8, 8, 1);
    glBindImageTexture(0, textures[2], 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA16F);
    glUniform1i(glGetUniformLocation(program, "u_shadowCascades"), 0);
    glUniform1i(glGetUniformLocation(program, "u_shadowTintCascades"), 1);
    const glm::mat4 identity(1);
    glUniformMatrix4fv(
        glGetUniformLocation(program, "u_inverseView"), 1, GL_FALSE, &identity[0][0]);
    glUniform3f(glGetUniformLocation(program, "u_cameraPos"), 0, 0, 0);
    glUniform3f(glGetUniformLocation(program, "u_sunDirection"), 0, 0, -1);
    glUniform3f(glGetUniformLocation(program, "u_sunColor"), 1, 1, 1);
    glUniform3f(glGetUniformLocation(program, "u_ambientColor"), 0, 0, 0);
    glUniform1f(glGetUniformLocation(program, "u_tanHalfFovY"), 1);
    glUniform1f(glGetUniformLocation(program, "u_aspect"), 1);
    glUniform1f(glGetUniformLocation(program, "u_baseDensity"), 1);
    glUniform1f(glGetUniformLocation(program, "u_densityFalloff"), 0);
    glUniform1f(glGetUniformLocation(program, "u_baseHeight"), 0);
    glUniform4f(glGetUniformLocation(program, "u_cascadeSplits"), 1, 2, 3, 4);

    // Interior tint remains active; each of the six outside planes is identity.
    for (int axis = -1; axis < 3; ++axis) {
        for (const float coordinate : {-1.01f, -1.0f, 1.0f, 1.01f}) {
            SCOPED_TRACE(axis);
            SCOPED_TRACE(coordinate);
            glm::vec4 projected(0, 0, 0, 1);
            if (axis >= 0)
                projected[axis] = coordinate;
            glm::mat4 projection(0);
            projection[3] = projected;
            for (int index = 0; index < 4; ++index) {
                const auto name = "u_lightSpaceMatrices[" + std::to_string(index) + "]";
                glUniformMatrix4fv(
                    glGetUniformLocation(program, name.c_str()), 1, GL_FALSE, &projection[0][0]);
            }
            std::array<std::array<float, 256>, 2> samples{};
            for (int enabled = 0; enabled < 2; ++enabled) {
                glUniform1i(glGetUniformLocation(program, "u_shadowTintEnabled"), enabled);
                glDispatchCompute(1, 1, 1);
                glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT);
                glGetTexImage(GL_TEXTURE_3D,
                              0,
                              GL_RGBA,
                              GL_FLOAT,
                              samples[static_cast<std::size_t>(enabled)].data());
            }
            for (std::size_t pixel = 0; pixel < 64; ++pixel) {
                ASSERT_GT(samples[0][pixel * 4], 0);
                for (std::size_t channel = 0; channel < 3; ++channel) {
                    const bool inside = axis < 0 || std::abs(coordinate) <= 1;
                    const float transmission = inside ? .25f * static_cast<float>(channel + 1) : 1;
                    EXPECT_NEAR(samples[1][pixel * 4 + channel],
                                samples[0][pixel * 4 + channel] * transmission,
                                .0001f);
                }
                EXPECT_EQ(samples[1][pixel * 4 + 3], samples[0][pixel * 4 + 3]);
            }
        }
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    glUseProgram(0);
    glDeleteProgram(program);
    glDeleteTextures(static_cast<GLsizei>(textures.size()), textures.data());
}

TEST_F(DiagnosticContributionsGl, FroxelSunVisibilityIsFilteredAndFlooredAcrossAShadowEdge) {
    const auto source = Source("res/shaders/froxel_inject.comp");
    EXPECT_NE(source.find("const float kSunVisibilityFloor = 0.25;"), std::string::npos);
    const char* text = source.c_str();
    const GLuint shader = glCreateShader(GL_COMPUTE_SHADER);
    glShaderSource(shader, 1, &text, nullptr);
    glCompileShader(shader);
    GLint compiled = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    ASSERT_EQ(compiled, GL_TRUE);
    const GLuint program = glCreateProgram();
    glAttachShader(program, shader);
    glDeleteShader(shader);
    glLinkProgram(program);
    GLint linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    ASSERT_EQ(linked, GL_TRUE);
    glUseProgram(program);

    std::array<GLuint, 3> textures{};
    glGenTextures(static_cast<GLsizei>(textures.size()), textures.data());
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D_ARRAY, textures[0]);
    glTexStorage3D(GL_TEXTURE_2D_ARRAY, 1, GL_R32F, 256, 256, 4);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D_ARRAY, textures[1]);
    const std::array<float, 12> tint = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
    glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGB32F, 1, 1, 4, 0, GL_RGB, GL_FLOAT, tint.data());
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_3D, textures[2]);
    glTexStorage3D(GL_TEXTURE_3D, 1, GL_RGBA16F, 160, 90, 64);
    glBindImageTexture(0, textures[2], 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA16F);
    glUniform1i(glGetUniformLocation(program, "u_shadowCascades"), 0);
    glUniform1i(glGetUniformLocation(program, "u_shadowTintCascades"), 1);
    glUniform1i(glGetUniformLocation(program, "u_shadowTintEnabled"), 0);
    glm::mat4 inverse_view(1);
    inverse_view[3][0] = 0.25f;
    glUniformMatrix4fv(
        glGetUniformLocation(program, "u_inverseView"), 1, GL_FALSE, &inverse_view[0][0]);
    glUniform3f(glGetUniformLocation(program, "u_cameraPos"), 0.25f, 0, 0);
    glUniform3f(glGetUniformLocation(program, "u_sunDirection"), 0, 0, 1);
    glUniform3f(glGetUniformLocation(program, "u_sunColor"), 1, 1, 1);
    glUniform3f(glGetUniformLocation(program, "u_ambientColor"), 0, 0, 0);
    glUniform1f(glGetUniformLocation(program, "u_tanHalfFovY"), 0.5f);
    glUniform1f(glGetUniformLocation(program, "u_aspect"), 1.6f);
    glUniform1f(glGetUniformLocation(program, "u_baseDensity"), 1);
    glUniform1f(glGetUniformLocation(program, "u_densityFalloff"), 0);
    glUniform1f(glGetUniformLocation(program, "u_baseHeight"), 0);
    glUniform4f(glGetUniformLocation(program, "u_cascadeSplits"), 1e6f, 1e6f, 1e6f, 1e6f);
    const glm::mat4 light = glm::ortho(-100.f, 100.f, -100.f, 100.f, -1000.f, 1000.f);
    for (int index = 0; index < 4; ++index) {
        const auto name = "u_lightSpaceMatrices[" + std::to_string(index) + "]";
        glUniformMatrix4fv(glGetUniformLocation(program, name.c_str()), 1, GL_FALSE, &light[0][0]);
    }

    // Fixed bounds: 1 MiB of depths and three 160*90*64 RGBA readbacks (42.2 MiB).
    constexpr std::size_t depth_count = std::size_t{256} * 256 * 4;
    constexpr std::size_t sample_count = std::size_t{160} * 90 * 64 * 4;
    std::vector<float> depths(depth_count);
    std::array<std::vector<float>, 3> samples{};
    for (std::size_t run = 0; run < samples.size(); ++run) {
        SCOPED_TRACE(run);
        for (std::size_t texel = 0; texel < depths.size(); ++texel) {
            depths[texel] = (run == 0 || (run == 2 && texel % 256 >= 128)) ? 1.0f : 0.0f;
        }
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D_ARRAY, textures[0]);
        glTexSubImage3D(
            GL_TEXTURE_2D_ARRAY, 0, 0, 0, 0, 256, 256, 4, GL_RED, GL_FLOAT, depths.data());
        glDispatchCompute(20, 12, 64);
        glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT);
        samples[run].resize(sample_count);
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_3D, textures[2]);
        glGetTexImage(GL_TEXTURE_3D, 0, GL_RGBA, GL_FLOAT, samples[run].data());
    }

    constexpr std::size_t slice = 52;
    constexpr std::size_t row = 45;
    constexpr float visibility_floor = 0.25f;
    constexpr float tolerance = 0.004f;
    const float distance = 0.5f * std::pow(160.0f / 0.5f, (52.0f + 0.5f) / 64.0f);
    float previous_ratio = visibility_floor;
    int examined = 0;
    int intermediate = 0;
    for (std::size_t x = 0; x < 160; ++x) {
        SCOPED_TRACE(x);
        const float ndc_x = (static_cast<float>(x) + 0.5f) / 160.0f * 2.0f - 1.0f;
        const float ndc_y = (static_cast<float>(row) + 0.5f) / 90.0f * 2.0f - 1.0f;
        const glm::vec3 ray = glm::normalize(glm::vec3(ndc_x * 0.5f * 1.6f, ndc_y * 0.5f, -1));
        const glm::vec4 world = inverse_view * glm::vec4(ray * distance, 1);
        const glm::vec4 light_position = light * world;
        const glm::vec3 projected = glm::vec3(light_position) / light_position.w * 0.5f + 0.5f;
        if (std::abs(world.x) > 90.0f || projected.x < 0 || projected.x > 1 || projected.y < 0 ||
            projected.y > 1 || projected.z < 0 || projected.z > 1) {
            continue;
        }
        const std::size_t texel = ((slice * 90 + row) * 160 + x) * 4;
        for (const auto& sample : samples) {
            for (std::size_t channel = 0; channel < 4; ++channel) {
                EXPECT_TRUE(std::isfinite(sample[texel + channel])) << channel;
            }
        }
        const float lit = samples[0][texel];
        EXPECT_TRUE(std::isfinite(lit));
        EXPECT_GT(lit, 0);
        if (!std::isfinite(lit) || lit <= 0) {
            continue;
        }
        const float blocked_ratio = samples[1][texel] / lit;
        const float edge_ratio = samples[2][texel] / lit;
        EXPECT_GE(blocked_ratio, visibility_floor - tolerance);
        EXPECT_LE(blocked_ratio, visibility_floor + tolerance);
        EXPECT_GE(edge_ratio, visibility_floor - tolerance);
        EXPECT_LE(edge_ratio, 1.0f + tolerance);
        EXPECT_GE(edge_ratio, previous_ratio - tolerance);
        if (examined == 0) {
            EXPECT_NEAR(edge_ratio, visibility_floor, tolerance);
        }
        if (edge_ratio > visibility_floor + 0.05f && edge_ratio < 1.0f - 0.05f) {
            ++intermediate;
        }
        previous_ratio = edge_ratio;
        ++examined;
    }
    EXPECT_GT(examined, 0);
    EXPECT_NEAR(previous_ratio, 1.0f, tolerance);
    EXPECT_GE(intermediate, 2);
    glUseProgram(0);
    glDeleteProgram(program);
    glDeleteTextures(static_cast<GLsizei>(textures.size()), textures.data());
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(DiagnosticContributionsGl, FroxelShadowSkipPreservesBoundedInscatterAcrossAShadowEdge) {
    const auto source = Source("res/shaders/froxel_inject.comp");
    const char* text = source.c_str();
    const GLuint shader = glCreateShader(GL_COMPUTE_SHADER);
    glShaderSource(shader, 1, &text, nullptr);
    glCompileShader(shader);
    GLint compiled = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
    EXPECT_EQ(compiled, GL_TRUE);
    if (compiled != GL_TRUE) {
        glDeleteShader(shader);
        return;
    }
    const GLuint program = glCreateProgram();
    glAttachShader(program, shader);
    glDeleteShader(shader);
    glLinkProgram(program);
    GLint linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    EXPECT_EQ(linked, GL_TRUE);
    if (linked != GL_TRUE) {
        glDeleteProgram(program);
        return;
    }

    GLint saved_program = 0;
    GLint saved_active_texture = 0;
    std::array<GLint, 2> saved_arrays{};
    glGetIntegerv(GL_CURRENT_PROGRAM, &saved_program);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &saved_active_texture);
    for (GLuint unit = 0; unit < saved_arrays.size(); ++unit) {
        glActiveTexture(GL_TEXTURE0 + unit);
        glGetIntegerv(GL_TEXTURE_BINDING_2D_ARRAY, &saved_arrays[unit]);
    }
    constexpr std::array<GLenum, 6> image_queries = {GL_IMAGE_BINDING_NAME,
                                                     GL_IMAGE_BINDING_LEVEL,
                                                     GL_IMAGE_BINDING_LAYERED,
                                                     GL_IMAGE_BINDING_LAYER,
                                                     GL_IMAGE_BINDING_ACCESS,
                                                     GL_IMAGE_BINDING_FORMAT};
    std::array<GLint, image_queries.size()> saved_image{};
    for (std::size_t index = 0; index < image_queries.size(); ++index) {
        glGetIntegeri_v(image_queries[index], 0, &saved_image[index]);
    }
    glUseProgram(program);

    std::array<GLuint, 3> textures{};
    glCreateTextures(GL_TEXTURE_2D_ARRAY, 2, textures.data());
    glCreateTextures(GL_TEXTURE_3D, 1, &textures[2]);
    glTextureStorage3D(textures[0], 1, GL_R32F, 256, 256, 4);
    glTextureParameteri(textures[0], GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTextureParameteri(textures[0], GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    const std::array<float, 12> tint = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
    glTextureStorage3D(textures[1], 1, GL_RGB32F, 1, 1, 4);
    glTextureSubImage3D(textures[1], 0, 0, 0, 0, 1, 1, 4, GL_RGB, GL_FLOAT, tint.data());
    glTextureParameteri(textures[1], GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTextureParameteri(textures[1], GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    // Fixed GPU bounds: 1 MiB depth array and the shipping 160*90*64 RGBA16F grid.
    glTextureStorage3D(textures[2], 1, GL_RGBA16F, 160, 90, 64);
    for (GLuint unit = 0; unit < saved_arrays.size(); ++unit) {
        glActiveTexture(GL_TEXTURE0 + unit);
        glBindTexture(GL_TEXTURE_2D_ARRAY, textures[unit]);
    }
    glBindImageTexture(0, textures[2], 0, GL_TRUE, 0, GL_WRITE_ONLY, GL_RGBA16F);
    glUniform1i(glGetUniformLocation(program, "u_shadowCascades"), 0);
    glUniform1i(glGetUniformLocation(program, "u_shadowTintCascades"), 1);
    glUniform1i(glGetUniformLocation(program, "u_shadowTintEnabled"), 1);
    glm::mat4 inverse_view(1);
    inverse_view[3][0] = 0.25f;
    glUniformMatrix4fv(
        glGetUniformLocation(program, "u_inverseView"), 1, GL_FALSE, &inverse_view[0][0]);
    glUniform3f(glGetUniformLocation(program, "u_cameraPos"), 0.25f, 0, 0);
    // Looking sunward keeps boundary-regime ratios well resolved in RGBA16F.
    glUniform3f(glGetUniformLocation(program, "u_sunDirection"), 0, 0, -1);
    glUniform1f(glGetUniformLocation(program, "u_tanHalfFovY"), 0.5f);
    glUniform1f(glGetUniformLocation(program, "u_aspect"), 1.6f);
    glUniform1f(glGetUniformLocation(program, "u_densityFalloff"), 0);
    glUniform1f(glGetUniformLocation(program, "u_baseHeight"), 0);
    glUniform4f(glGetUniformLocation(program, "u_cascadeSplits"), 1e6f, 1e6f, 1e6f, 1e6f);
    const glm::mat4 light = glm::ortho(-100.f, 100.f, -100.f, 100.f, -1000.f, 1000.f);
    for (int index = 0; index < 4; ++index) {
        const auto name = "u_lightSpaceMatrices[" + std::to_string(index) + "]";
        glUniformMatrix4fv(glGetUniformLocation(program, name.c_str()), 1, GL_FALSE, &light[0][0]);
    }

    constexpr GLint slice = 52;
    constexpr GLint row = 45;
    constexpr std::array<float, 4> densities = {1e-3f, 4e-5f, 6e-5f, 1.0f};
    constexpr std::array<float, 3> ambient = {0.2f, 0.4f, 0.8f};
    // Fixed CPU bounds: 1 MiB of depths and twelve 160-pixel RGBA rows (30 KiB).
    std::vector<float> depths(std::size_t{256} * 256 * 4);
    using SampleRow = std::array<float, 160 * 4>;
    std::array<std::array<SampleRow, 3>, densities.size()> samples{};
    for (std::size_t regime = 0; regime < densities.size(); ++regime) {
        SCOPED_TRACE(regime);
        glUniform1f(glGetUniformLocation(program, "u_baseDensity"), densities[regime]);
        const bool night = regime == 3;
        const float sun = night ? 0.0f : 1.0f;
        glUniform3f(glGetUniformLocation(program, "u_sunColor"), sun, sun, sun);
        glUniform3f(glGetUniformLocation(program, "u_ambientColor"),
                    night ? ambient[0] : 0,
                    night ? ambient[1] : 0,
                    night ? ambient[2] : 0);
        for (std::size_t run = 0; run < samples[regime].size(); ++run) {
            for (std::size_t texel = 0; texel < depths.size(); ++texel) {
                depths[texel] = (run == 0 || (run == 2 && texel % 256 >= 128)) ? 1.0f : 0.0f;
            }
            glTextureSubImage3D(
                textures[0], 0, 0, 0, 0, 256, 256, 4, GL_RED, GL_FLOAT, depths.data());
            glDispatchCompute(20, 12, 64);
            glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT);
            glGetTextureSubImage(textures[2],
                                 0,
                                 0,
                                 row,
                                 slice,
                                 160,
                                 1,
                                 1,
                                 GL_RGBA,
                                 GL_FLOAT,
                                 static_cast<GLsizei>(sizeof(SampleRow)),
                                 samples[regime][run].data());
        }
    }

    constexpr float pi = 3.14159265f;
    constexpr float visibility_floor = 0.25f;
    constexpr float ratio_tolerance = 0.004f;
    constexpr float skip_error = 1e-5f;
    constexpr float g = 0.3f;
    // RGBA16F stores 11 significant bits; drivers may round to nearest or truncate,
    // so compare within one half-float unit in the last place (subnormal floor 2^-24).
    const auto half_ulp = [](float value) {
        return std::max(std::abs(value) * 0x1p-10f, 0x1p-24f);
    };
    const float distance = 0.5f * std::pow(160.0f / 0.5f, (52.0f + 0.5f) / 64.0f);
    float previous_ratio = visibility_floor;
    int examined = 0;
    int boundary_examined = 0;
    int intermediate = 0;
    for (std::size_t x = 0; x < 160; ++x) {
        SCOPED_TRACE(x);
        const float ndc_x = (static_cast<float>(x) + 0.5f) / 160.0f * 2.0f - 1.0f;
        const float ndc_y = (static_cast<float>(row) + 0.5f) / 90.0f * 2.0f - 1.0f;
        const glm::vec3 ray = glm::normalize(glm::vec3(ndc_x * 0.5f * 1.6f, ndc_y * 0.5f, -1));
        const glm::vec4 world = inverse_view * glm::vec4(ray * distance, 1);
        const glm::vec4 light_position = light * world;
        const glm::vec3 projected = glm::vec3(light_position) / light_position.w * 0.5f + 0.5f;
        if (std::abs(world.x) > 90.0f || projected.x < 0 || projected.x > 1 || projected.y < 0 ||
            projected.y > 1 || projected.z < 0 || projected.z > 1) {
            continue;
        }
        const std::size_t texel = x * 4;
        for (std::size_t regime = 0; regime < samples.size(); ++regime) {
            for (const auto& sample : samples[regime]) {
                for (std::size_t channel = 0; channel < 4; ++channel) {
                    EXPECT_TRUE(std::isfinite(sample[texel + channel]));
                }
                EXPECT_NEAR(sample[texel + 3], densities[regime], half_ulp(densities[regime]));
            }
        }

        // A: preserve the full five-tap floor, monotone edge and intermediate visibility.
        const float lit = samples[0][0][texel];
        EXPECT_GT(lit, 0);
        if (!std::isfinite(lit) || lit <= 0) {
            continue;
        }
        const float edge_ratio = samples[0][2][texel] / lit;
        EXPECT_NEAR(samples[0][1][texel] / lit, visibility_floor, ratio_tolerance);
        EXPECT_GE(edge_ratio, visibility_floor - ratio_tolerance);
        EXPECT_LE(edge_ratio, 1.0f + ratio_tolerance);
        EXPECT_GE(edge_ratio, previous_ratio - ratio_tolerance);
        if (examined == 0) {
            EXPECT_NEAR(edge_ratio, visibility_floor, ratio_tolerance);
        }
        if (edge_ratio > visibility_floor + 0.05f && edge_ratio < 1.0f - 0.05f) {
            ++intermediate;
        }
        previous_ratio = edge_ratio;
        ++examined;

        // B: below the gate, all shadow fixtures are identical, with < 1e-5/m error
        // against the analytic full evaluation, including its measured edge visibility.
        const float cos_theta = -ray.z;
        const float denominator = 1 + g * g - 2 * g * cos_theta;
        const float phase = (1 - g * g) / (4 * pi * std::pow(std::max(denominator, 1e-4f), 1.5f));
        const std::array<float, 3> visibility = {1.0f, visibility_floor, edge_ratio};
        for (std::size_t run = 0; run < visibility.size(); ++run) {
            for (std::size_t channel = 0; channel < 3; ++channel) {
                EXPECT_EQ(samples[1][run][texel + channel], samples[1][0][texel + channel]);
                EXPECT_NEAR(samples[1][run][texel + channel],
                            densities[1] * visibility[run] * phase,
                            skip_error);
                // D: black sunlight leaves only ambient, stored once as RGBA16F.
                const float night_ambient = densities[3] * ambient[channel] * (1.0f / (4 * pi));
                EXPECT_NEAR(
                    samples[3][run][texel + channel], night_ambient, half_ulp(night_ambient));
            }
        }
        // C: use the central half-row; the ratio tolerance also admits one subnormal
        // half-float step on each of the two just-above-gate values.
        if (std::abs(ndc_x) < 0.5f) {
            const float boundary_lit = samples[2][0][texel];
            EXPECT_GT(boundary_lit, 0);
            if (std::isfinite(boundary_lit) && boundary_lit > 0) {
                EXPECT_NE(samples[2][1][texel], boundary_lit);
                EXPECT_NEAR(samples[2][1][texel] / boundary_lit,
                            visibility_floor,
                            ratio_tolerance + 2 * half_ulp(0.0f) / boundary_lit);
                ++boundary_examined;
            }
        }
    }
    EXPECT_GT(examined, 0);
    EXPECT_GT(boundary_examined, 0);
    EXPECT_NEAR(previous_ratio, 1.0f, ratio_tolerance);
    EXPECT_GE(intermediate, 2);

    glUseProgram(static_cast<GLuint>(saved_program));
    glBindImageTexture(0,
                       static_cast<GLuint>(saved_image[0]),
                       saved_image[1],
                       static_cast<GLboolean>(saved_image[2]),
                       saved_image[3],
                       static_cast<GLenum>(saved_image[4]),
                       static_cast<GLenum>(saved_image[5]));
    for (GLuint unit = 0; unit < saved_arrays.size(); ++unit) {
        glActiveTexture(GL_TEXTURE0 + unit);
        glBindTexture(GL_TEXTURE_2D_ARRAY, static_cast<GLuint>(saved_arrays[unit]));
    }
    glActiveTexture(static_cast<GLenum>(saved_active_texture));
    glDeleteProgram(program);
    glDeleteTextures(static_cast<GLsizei>(textures.size()), textures.data());
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(DiagnosticContributions, CaptureOffLightingAndGBufferKeepEveryOriginalByte) {
    const auto lighting = Source("res/shaders/lighting_pass.frag");
    EXPECT_NE(lighting.find("#ifdef LUMIN_DIAG_CONTRIBUTIONS\n"), std::string::npos);
    // Includes studio reflections, smooth subsurface lobes, local snow coverage, storm lighting,
    // far terrain sun and distant water.
    EXPECT_EQ(Hash(CaptureOff(lighting)), 0xf38524ce78dc9237ULL);
    // Pin the production source outside additive diagnostic instrumentation. Re-pinned for
    // the matte grass and dry soil roughness floor in terrainSurface, then for the four-lane
    // ground material blend cap, specular AA, per-instance variation, story finishes, distant
    // leaf cards, transmitted leaf light, terrain relief and wet banks.
    EXPECT_EQ(Hash(CaptureOff(Source("res/shaders/g_buffer.frag"), "#ifdef LUMIN_DIAG_SURFACE\n")),
              0xde49c39dd79be05cULL);
}

TEST(DiagnosticContributions, UnsupportedAndStaleInputsAreHatchedWithoutSamplingGuessedPlanes) {
    const auto shader = Source("res/shaders/debug_view.frag");
    EXPECT_NE(shader.find("u_contributionReady != 0"), std::string::npos);
    EXPECT_NE(shader.find("contribution.a == 1.0"), std::string::npos);
    EXPECT_NE(shader.find("texelFetch(gContribution, pixel, 0)"), std::string::npos);
    const auto pass = Source("src/luminumbra_client/rendering/rhi/gl/DebugView.cpp");
    for (const auto* check : {"control.contribution_view == view",
                              "!ctx.frozen_replay",
                              "control.contribution_size.width == ctx.internal_w()",
                              "control.contribution_size.height == ctx.internal_h()"}) {
        EXPECT_NE(pass.find(check), std::string::npos) << check;
    }
    EXPECT_NE(pass.find("overlay shader unavailable: solid magenta error sentinel"),
              std::string::npos);
    const auto lighting = Source("src/luminumbra_client/rendering/passes/LightingPass.cpp");
    const auto encoder = Source("src/luminumbra_client/rendering/rhi/gl/GraphicsDevice.cpp");
    const auto allocation = Source("src/luminumbra_client/rendering/rhi/gl/DrawResources.cpp");
    EXPECT_LT(allocation.find("GL_MAX_TEXTURE_SIZE"), allocation.find("glTexStorage2D"));
    for (const auto* check : {"texture == 0 || framebuffer_ == 0",
                              "occupied != GL_NONE",
                              "GL_MAX_DRAW_BUFFERS",
                              "glCheckFramebufferStatus",
                              "glDrawBuffers(count_, buffers_.data())",
                              "glColorMaski(1, mask_[0]",
                              "contribution.detach()"}) {
        EXPECT_NE(encoder.find(check), std::string::npos) << check;
    }
    EXPECT_NE(lighting.find("m_contribution_source_program != m_lighting_shader->handle()"),
              std::string::npos);
    EXPECT_LT(lighting.find("contribution_extent(ctx.internal_w()"),
              lighting.find("Rhi::create_attachment("));
}

template<typename Draw>
void CheckStormContributions(Shader& shader, bool& point_case, const Draw& draw) {
    // The fixture has a fixed lunar key and a receiver facing the point source.
    // Isolate the local contribution by subtracting the identical unlit control.
    shader.use();
    shader.setInt("u_strikeLightCount", 1);
    const auto glint = [&](bool matte) {
        point_case = false;
        const auto base = draw(shader, Pass::Specular, GL_COLOR_ATTACHMENT1, matte);
        point_case = true;
        const auto flash = draw(shader, Pass::Specular, GL_COLOR_ATTACHMENT1, matte);
        return flash[0] - base[0];
    };
    const float smooth = glint(false);
    const float matte = glint(true);
    EXPECT_GT(matte, 0.0f);
    EXPECT_GT(smooth, matte);

    const auto open = draw(shader, Pass::Lighting, GL_COLOR_ATTACHMENT1);
    shader.setInt("u_cloudShadowEnabled", 1);
    shader.setVec3("u_cloudSunDir", glm::vec3(0, 1, 0));
    shader.setFloat("u_cloudShadowStrength", 1.0f);
    GLuint field = 0;
    glCreateTextures(GL_TEXTURE_2D, 1, &field);
    glTextureStorage2D(field, 1, GL_R32F, 1, 1);
    const float coverage = 0.8f;
    glClearTexImage(field, 0, GL_RED, GL_FLOAT, &coverage);
    glBindTextureUnit(15, field);
    shader.setVec3("u_cloudFieldMap", glm::vec3(-18000, -18000, 1.0f / 36000));
    const float darkest = draw(shader, Pass::Lighting, GL_COLOR_ATTACHMENT1)[0];
    shader.setInt("u_strikeLightCount", 0);
    EXPECT_EQ(draw(shader, Pass::Lighting, GL_COLOR_ATTACHMENT1), open);
    glDeleteTextures(1, &field);
    EXPECT_LT(darkest, open[0] - 0.01f);
    EXPECT_GT(darkest, 0.65f * open[0]);
    shader.setInt("u_strikeLightCount", 0);
    shader.setInt("u_cloudShadowEnabled", 0);
    shader.setVec3("u_cloudSunDir", glm::vec3(0, -1, 0));
    shader.setFloat("u_cloudShadowStrength", 0.0f);
    shader.setVec3("u_cloudFieldMap", glm::vec3(0));
}

template<typename Draw>
void CheckLightingContributionTerms(const std::array<GLuint, 9>& textures,
                                    const std::array<std::array<float, 4>, 7>& data,
                                    Shader& normal,
                                    Shader& diagnostic,
                                    bool& moon_case,
                                    bool& point_case,
                                    bool& rotated_case,
                                    const Draw& draw) {
    const auto reference = draw(normal, 0, GL_COLOR_ATTACHMENT0);
    for (int mode = Pass::DirectSun; mode <= Pass::ShadowPlane; ++mode) {
        SCOPED_TRACE(mode);
        const auto value = draw(diagnostic, mode, GL_COLOR_ATTACHMENT1);
        EXPECT_EQ(value[3], Pass::supported_contribution(mode) ? 1.0f : 0.0f);
        EXPECT_EQ(draw(diagnostic, mode, GL_COLOR_ATTACHMENT0), reference);
    }
    for (const auto& [mode, expected] :
         std::array<std::pair<int, float>, 6>{{{Pass::Roughness, 0.4f},
                                               {Pass::Metallic, 0.25f},
                                               {Pass::Ao, 0.6f},
                                               {Pass::MaterialAo, 0.6f},
                                               {Pass::SkyVisibility, 1.0f},
                                               {Pass::ShadowFactor, 1.0f}}}) {
        const auto value = draw(diagnostic, mode, GL_COLOR_ATTACHMENT1);
        for (std::size_t channel = 0; channel < 3; ++channel) {
            EXPECT_FLOAT_EQ(value[channel], expected);
        }
    }
    EXPECT_EQ(draw(diagnostic, Pass::Emissive, GL_COLOR_ATTACHMENT1), data[6]);
    EXPECT_EQ(draw(diagnostic, Pass::DirectMoon, GL_COLOR_ATTACHMENT1),
              (std::array<float, 4>{0, 0, 0, 1}));
    const std::array<float, 4> incident = {0.5f, 0.5f, 0.5f, 1};
    const auto irradiance = draw(diagnostic, Pass::Lighting, GL_COLOR_ATTACHMENT1);
    for (std::size_t channel = 0; channel < incident.size(); ++channel) {
        EXPECT_NEAR(irradiance[channel], incident[channel], 0.000001f);
    }
    // Incoming light is independent of albedo; the direct BRDF view changes.
    const auto original_sun = draw(diagnostic, Pass::DirectSun, GL_COLOR_ATTACHMENT1);
    // Match the matte control's red channel so only roughness changes its glint.
    const std::array<float, 4> changed_albedo = {data[6][0], 0.1f, 0.7f, 0.4f};
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, textures[2]);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGBA, GL_FLOAT, changed_albedo.data());
    EXPECT_EQ(draw(diagnostic, Pass::Lighting, GL_COLOR_ATTACHMENT1), irradiance);
    EXPECT_NE(draw(diagnostic, Pass::DirectSun, GL_COLOR_ATTACHMENT1), original_sun);
    EXPECT_EQ(draw(diagnostic, Pass::NormalView, GL_COLOR_ATTACHMENT1),
              (std::array<float, 4>{0.5f, 0.5f, 1, 1}));
    EXPECT_EQ(draw(diagnostic, Pass::NormalView, GL_COLOR_ATTACHMENT1),
              draw(diagnostic, Pass::NormalWorld, GL_COLOR_ATTACHMENT1));
    rotated_case = true;
    EXPECT_EQ(draw(diagnostic, Pass::NormalView, GL_COLOR_ATTACHMENT1),
              (std::array<float, 4>{0.5f, 0.5f, 1, 1}));
    EXPECT_EQ(draw(diagnostic, Pass::NormalWorld, GL_COLOR_ATTACHMENT1),
              (std::array<float, 4>{1, 0.5f, 0.5f, 1}));
    rotated_case = false;
    // Tagged far surfaces bypass cascade sampling; moon and point terms stay analytic.
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, textures[3]);
    const std::array<float, 4> far_material = {0.25f, -1.6f, 0, 0};
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGBA, GL_FLOAT, far_material.data());
    moon_case = true;
    const auto moon = draw(diagnostic, Pass::DirectMoon, GL_COLOR_ATTACHMENT1);
    constexpr float pi = 3.14159265358979323846f;
    // Face-on diffuse includes 0.60 cosine and 0.09 wrap. The rim vanishes here.
    const float albedo_luma =
        changed_albedo[0] * 0.2126f + changed_albedo[1] * 0.7152f + changed_albedo[2] * 0.0722f;
    std::array<float, 3> moon_lit{};
    for (std::size_t channel = 0; channel < moon_lit.size(); ++channel) {
        const float moon_albedo =
            changed_albedo[channel] + (albedo_luma - changed_albedo[channel]) * 0.40f;
        moon_lit[channel] = moon_albedo * 0.26f * 0.69f + pi * 0.26f * 0.21f;
    }
    const float moon_luma = moon_lit[0] * 0.2126f + moon_lit[1] * 0.7152f + moon_lit[2] * 0.0722f;
    constexpr std::array<float, 3> lunar_tint = {0.70f, 0.80f, 1.05f};
    const auto lunar_irradiance = draw(diagnostic, Pass::Lighting, GL_COLOR_ATTACHMENT1);
    for (std::size_t channel = 0; channel < moon_lit.size(); ++channel) {
        EXPECT_NEAR(moon[channel],
                    moon_lit[channel] * 0.45f + moon_luma * lunar_tint[channel] * 0.55f,
                    0.000001f);
        EXPECT_NEAR(lunar_irradiance[channel], 0.1794f, 0.000001f);
    }
    const auto lunar_specular = draw(diagnostic, Pass::Specular, GL_COLOR_ATTACHMENT1);
    point_case = true;
    const auto point_irradiance = draw(diagnostic, Pass::Lighting, GL_COLOR_ATTACHMENT1);
    const auto combined_specular = draw(diagnostic, Pass::Specular, GL_COLOR_ATTACHMENT1);
    for (std::size_t channel = 0; channel < moon_lit.size(); ++channel) {
        EXPECT_NEAR(point_irradiance[channel], 0.1794f + 1.0f / pi, 0.000001f);
        EXPECT_GT(combined_specular[channel], lunar_specular[channel]);
    }
    CheckStormContributions(diagnostic, point_case, draw);
}

template<typename Draw>
void CheckShadowFetchEquivalence(const std::array<GLuint, 9>& textures,
                                 GLuint& shadows,
                                 const std::array<std::pair<float, int>, 8>& depths,
                                 Shader& diagnostic,
                                 Shader& scalar_diagnostic,
                                 Shader& normal,
                                 Shader& scalar,
                                 const Draw& draw) {
    for (const int size : {1024, 1536, 2048}) {
        SCOPED_TRACE(size);
        glDeleteTextures(1, &shadows);
        glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &shadows);
        glTextureStorage3D(shadows, 1, GL_DEPTH_COMPONENT32F, size, size, 4);
        glTextureParameteri(shadows, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTextureParameteri(shadows, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTextureParameteri(shadows, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER);
        glTextureParameteri(shadows, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER);
        constexpr std::array<float, 4> border = {1, 1, 1, 1};
        glTextureParameterfv(shadows, GL_TEXTURE_BORDER_COLOR, border.data());
        glBindTextureUnit(7, shadows);
        // At most 2048^2 depth floats (16 MiB) of CPU staging, reused per layer.
        const auto extent = static_cast<std::size_t>(size);
        std::vector<float> depth_samples(extent * extent);
        for (int layer = 0; layer < 4; ++layer) {
            for (int y = 0; y < size; ++y) {
                for (int x = 0; x < size; ++x) {
                    const int pattern = (x * 17 + y * 31 + layer * 7) % 23;
                    depth_samples[static_cast<std::size_t>(y) * extent +
                                  static_cast<std::size_t>(x)] =
                        0.49f + static_cast<float>(pattern) * 0.0005f;
                }
            }
            glTextureSubImage3D(shadows,
                                0,
                                0,
                                0,
                                layer,
                                size,
                                size,
                                1,
                                GL_DEPTH_COMPONENT,
                                GL_FLOAT,
                                depth_samples.data());
        }
        for (int light = 0; light < 3; ++light) {
            SCOPED_TRACE(light);
            for (const auto& [depth, selected] : depths) {
                SCOPED_TRACE(selected);
                for (const float coordinate : {-101.0f,
                                               -100.0f,
                                               -99.97f,
                                               -0.03125f,
                                               0.0f,
                                               0.03125f,
                                               99.97f,
                                               100.0f,
                                               101.0f}) {
                    SCOPED_TRACE(coordinate);
                    const std::array<float, 4> position = {coordinate, coordinate, -depth, 1};
                    glTextureSubImage2D(
                        textures[0], 0, 0, 0, 1, 1, GL_RGBA, GL_FLOAT, position.data());
                    for (const int mode : {Pass::DirectSun,
                                           Pass::DirectMoon,
                                           Pass::ShadowFactor,
                                           Pass::ShadowCascade,
                                           Pass::ShadowFootprint}) {
                        SCOPED_TRACE(mode);
                        const auto actual = draw(diagnostic, mode, GL_COLOR_ATTACHMENT1, light);
                        std::array<float, 4> actual_color{};
                        glReadBuffer(GL_COLOR_ATTACHMENT0);
                        glReadPixels(0, 0, 1, 1, GL_RGBA, GL_FLOAT, actual_color.data());
                        const auto expected =
                            draw(scalar_diagnostic, mode, GL_COLOR_ATTACHMENT1, light);
                        std::array<float, 4> expected_color{};
                        glReadBuffer(GL_COLOR_ATTACHMENT0);
                        glReadPixels(0, 0, 1, 1, GL_RGBA, GL_FLOAT, expected_color.data());
                        EXPECT_EQ((std::bit_cast<std::array<std::uint32_t, 4>>(actual_color)),
                                  (std::bit_cast<std::array<std::uint32_t, 4>>(expected_color)));
                        EXPECT_EQ((std::bit_cast<std::array<std::uint32_t, 4>>(actual)),
                                  (std::bit_cast<std::array<std::uint32_t, 4>>(expected)));
                    }
                    const auto actual = draw(normal, Pass::None, GL_COLOR_ATTACHMENT0, light);
                    const auto expected = draw(scalar, Pass::None, GL_COLOR_ATTACHMENT0, light);
                    // The shipping shader and the scalar reference are separate programs, so
                    // GLSL does not make their float32 results bit-identical (llvmpipe differs by
                    // a few ULPs between compiles). The lighting target stores RGBA16F, so compare
                    // the bits that the shipping pass actually writes.
                    const auto stored = [](const std::array<float, 4>& color) {
                        return std::array<std::uint32_t, 2>{
                            glm::packHalf2x16(glm::vec2(color[0], color[1])),
                            glm::packHalf2x16(glm::vec2(color[2], color[3]))};
                    };
                    EXPECT_EQ(stored(actual), stored(expected));
                }
            }
        }
    }
}

TEST_F(DiagnosticContributionsGl,
       LightingVariantsIsolateMaterialEmissionAndLinearLightWithoutChangingColor) {
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "res/shaders";
    const auto vertex = (root / "lighting_pass.vert").string();
    const auto fragment = (root / "lighting_pass.frag").string();
    Luminumbra::TestSupport::ScopedTempFile reference_file("lighting_reference_", ".frag");
    {
        std::ofstream output(reference_file.Path());
        output << ReferenceLightingSource();
        output.close();
        ASSERT_TRUE(output.good());
    }
    const auto reference_path = reference_file.Path().string();
    Shader scalar(vertex.c_str(), reference_path.c_str());
    Shader scalar_diagnostic(
        vertex.c_str(), reference_path.c_str(), {}, {"LUMIN_DIAG_CONTRIBUTIONS 1"});
    ASSERT_TRUE(scalar.IsValid()) << scalar.Diagnostic();
    ASSERT_TRUE(scalar_diagnostic.IsValid()) << scalar_diagnostic.Diagnostic();
    Shader composite(vertex.c_str(), (root / "cloud_composite.frag").string().c_str());
    ASSERT_TRUE(composite.IsValid());
    Shader normal(vertex.c_str(), fragment.c_str());
    Shader diagnostic(vertex.c_str(), fragment.c_str(), {}, {"LUMIN_DIAG_CONTRIBUTIONS 1"});
    Shader ladder(vertex.c_str(),
                  fragment.c_str(),
                  {},
                  {"LUMIN_DIAG_CONTRIBUTIONS 1", "LUMINUMBRA_FAR_WORLD_LADDER 1"});
    ASSERT_TRUE(normal.IsValid());
    ASSERT_TRUE(diagnostic.IsValid());
    ASSERT_TRUE(ladder.IsValid());
    EXPECT_EQ(glGetUniformLocation(RenderProbe::Program(normal.handle()), "u_contributionMode"),
              -1);
    EXPECT_GE(glGetUniformLocation(RenderProbe::Program(diagnostic.handle()), "u_contributionMode"),
              0);

    // Fixed 1x1 nearest fixtures, no simulation or temporal inputs.
    std::array<GLuint, 9> textures{};
    glGenTextures(static_cast<GLsizei>(textures.size()), textures.data());
    const std::array<std::array<float, 4>, 7> data = {{{0, 0, -2, 1},
                                                       {0.5f, 0.5f, 0, 1.0f / 255},
                                                       {0.2f, 0.3f, 0.4f, 0.4f},
                                                       {0.25f, 0.6f, 0, 0},
                                                       {0.5f, 0, 0, 0},
                                                       {0, 0, 0, 0},
                                                       {0.1f, 0.2f, 0.3f, 1}}};
    for (std::size_t index = 0; index < textures.size(); ++index) {
        glBindTexture(GL_TEXTURE_2D, textures[index]);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA32F, index < 7 ? 1 : 8, index < 7 ? 1 : 8);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        if (index < data.size()) {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGBA, GL_FLOAT, data[index].data());
        }
    }
    GLuint fbo = 0;
    GLuint vao = 0;
    GLuint vbo = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    for (GLuint index = 0; index < 2; ++index) {
        glFramebufferTexture2D(
            GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + index, GL_TEXTURE_2D, textures[7 + index], 0);
    }
    constexpr std::array<GLenum, 2> outputs = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
    glDrawBuffers(2, outputs.data());
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER),
              static_cast<GLenum>(GL_FRAMEBUFFER_COMPLETE));
    // lighting_pass.vert consumes position at location 0 and UV at location 1.
    constexpr std::array<float, 20> quad = {-1, -1, 0, 0, 0, 1, -1, 0, 1, 0,
                                            -1, 1,  0, 0, 1, 1, 1,  0, 1, 1};
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad.data(), GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), nullptr);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(
        1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float), reinterpret_cast<void*>(3 * sizeof(float)));
    for (GLuint unit = 0; unit < 7; ++unit) {
        glActiveTexture(GL_TEXTURE0 + unit);
        glBindTexture(GL_TEXTURE_2D, textures[unit]);
    }
    bool cascade_case = false;
    bool outside_selected = false;
    bool outside_all = false;
    bool before_light_near = false;
    const auto configure = [&](Shader& shader) {
        shader.use();
        shader.setInt("gPosition", 0);
        shader.setInt("gNormalMaterial", 1);
        shader.setInt("gAlbedoRoughness", 2);
        shader.setInt("gMetallicAO", 3);
        shader.setInt("u_sceneDepth", 4);
        shader.setInt("u_environmentBrdf", 5);
        shader.setInt("u_authoredSurface", 6);
        shader.setInt("u_ssao", 4);
        shader.setInt("u_materialLUT", 5);
        shader.setInt("u_shadowCascades", 7);
        shader.setInt("u_shadowTintCascades", 7);
        shader.setInt("u_authoredEnabled", 1);
        shader.setInt("u_staticStudio", cascade_case ? 0 : 1);
        shader.setVec4("u_cascadeSplits", glm::vec4(1, 2, 3, 4));
        for (int index = 0; index < 4; ++index) {
            glm::mat4 light(1);
            light[0][0] = light[1][1] = 0.01f;
            light[2][2] = 0;
            light[3][2] = before_light_near ? -4.0f : 0.0f;
            light[3][0] = (outside_all || (outside_selected && index == 0))
                              ? 4.0f
                              : static_cast<float>(index) * 0.2f;
            shader.setMat4("u_lightSpaceMatrices[" + std::to_string(index) + "]", light);
        }
        shader.setMat4("u_inverseView", glm::mat4(1));
        shader.setVec3("u_viewPos", glm::vec3(0));
        shader.setVec3("u_sun.direction", glm::vec3(0, 0, -1));
        shader.setVec3("u_sun.color", glm::vec3(0.5f));
        shader.setVec3("u_skyAmbientColor", glm::vec3(0.4f));
        shader.setVec3("u_moonRadiance", glm::vec3(0));
        shader.setFloat("u_moonIllum", 0);
    };
    // A two-by-two target gives every lane an in-image paired neighbour; a one-pixel
    // target has none, which the dedicated rejection check below covers.
    glViewport(0, 0, 2, 2);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    bool moon_case = false;
    bool comparison_case = false;
    bool twilight_case = false;
    bool composite_sky = false;
    bool ladder_comparison = false;
    bool point_case = false;
    bool rotated_case = false;
    const auto draw = [&](Shader& shader, int mode, GLenum attachment, bool matte = false) {
        configure(shader);
        // Unit six has roughness 1 in alpha. The regular material has roughness 0.4.
        if (matte)
            shader.setInt("gAlbedoRoughness", 6);
        shader.setInt("u_contributionMode", mode);
        if (rotated_case) {
            glm::mat4 rotation(1);
            rotation[0] = glm::vec4(0, 0, -1, 0);
            rotation[2] = glm::vec4(1, 0, 0, 0);
            shader.setMat4("u_inverseView", rotation);
        }
        if (moon_case) {
            shader.setInt("u_staticStudio", 0);
            shader.setVec3("u_sun.color", glm::vec3(twilight_case ? 0.03f : 0.0f));
            shader.setVec3("u_moonDir",
                           comparison_case ? glm::vec3(0, -0.8f, -0.6f) : glm::vec3(0, 0, -1));
            shader.setVec3("u_moonRadiance", glm::vec3(1));
            shader.setFloat("u_moonIllum", 1);
        }
        shader.setInt("u_farWorldLadder", &shader == &ladder || ladder_comparison ? 1 : 0);
        if (&shader == &ladder || ladder_comparison) {
            glm::mat4 inverse(1);
            inverse[2][2] = -1;
            shader.setMat4("u_gbufferInverseProjection", inverse);
        }
        shader.setInt("u_pointLightCount", point_case ? 1 : 0);
        if (point_case) {
            shader.setVec3("u_pointLights[0].position", glm::vec3(0));
            shader.setVec3("u_pointLights[0].color", glm::vec3(1));
            shader.setFloat("u_pointLights[0].radius", 4);
            shader.setFloat("u_pointLights[0].intensity", 2);
        }
        AttributedGl::Submit(glDrawArrays, static_cast<GLenum>(GL_TRIANGLE_STRIP), 0, 4);
        if (composite_sky) {
            composite.use();
            composite.setInt("u_cloudColor", 6);
            composite.setInt("u_sceneDepth", 4);
            AttributedGl::Submit(glDrawArrays, static_cast<GLenum>(GL_TRIANGLE_STRIP), 0, 4);
        }
        glReadBuffer(attachment);
        std::array<float, 4> result{};
        glReadPixels(0, 0, 1, 1, GL_RGBA, GL_FLOAT, result.data());
        return result;
    };
    CheckLightingContributionTerms(
        textures, data, normal, diagnostic, moon_case, point_case, rotated_case, draw);
    // Production selection and diagnostic payload share the exact index and projection.
    moon_case = point_case = false;
    cascade_case = true;
    glTextureSubImage2D(textures[3], 0, 0, 0, 1, 1, GL_RGBA, GL_FLOAT, data[3].data());
    GLuint shadows = 0;
    glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &shadows);
    glTextureStorage3D(shadows, 1, GL_R32F, 16, 16, 4);
    glTextureParameteri(shadows, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTextureParameteri(shadows, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    for (int layer = 0; layer < 4; ++layer) {
        const float stored = layer % 2 == 0 ? 0.4f : 0.6f;
        glClearTexSubImage(shadows, 0, 0, 0, layer, 16, 16, 1, GL_RED, GL_FLOAT, &stored);
    }
    glBindTextureUnit(7, shadows);
    constexpr std::array<std::pair<float, int>, 8> depths = {
        {{0.5f, 0}, {1, 0}, {1.0001f, 1}, {2, 1}, {2.0001f, 2}, {3, 2}, {3.0001f, 3}, {8, 3}}};
    for (const auto& [depth, selected] : depths) {
        SCOPED_TRACE(depth);
        const std::array<float, 4> position = {0, 0, -depth, 1};
        glTextureSubImage2D(textures[0], 0, 0, 0, 1, 1, GL_RGBA, GL_FLOAT, position.data());
        for (Shader* variant : {&diagnostic, &ladder}) {
            const auto cascade = draw(*variant, Pass::ShadowCascade, GL_COLOR_ATTACHMENT1);
            EXPECT_FLOAT_EQ(cascade[0], static_cast<float>(selected));
            EXPECT_NEAR(cascade[1], 0.5f + static_cast<float>(selected) * 0.1f, 0.00001f);
            EXPECT_FLOAT_EQ(cascade[2], 0.5f);
            EXPECT_FLOAT_EQ(cascade[3], 1);
            const auto footprint = draw(*variant, Pass::ShadowFootprint, GL_COLOR_ATTACHMENT1);
            EXPECT_NEAR(footprint[0], cascade[1], 0.00001f);
            EXPECT_FLOAT_EQ(footprint[1], 0.5f);
            EXPECT_LT(footprint[2], -8); // constant 1x1 source: zero UV derivative
            EXPECT_EQ(draw(*variant, Pass::ShadowCascade, GL_COLOR_ATTACHMENT0),
                      draw(normal, Pass::None, GL_COLOR_ATTACHMENT0));
        }
        EXPECT_FLOAT_EQ(draw(normal, Pass::None, GL_COLOR_ATTACHMENT0)[3], 1);
        EXPECT_FLOAT_EQ(draw(diagnostic, Pass::ShadowFactor, GL_COLOR_ATTACHMENT1)[0],
                        selected % 2 == 0 ? 0.0f : 1.0f);
    }
    {
        // The paired lane of a one-pixel target lies outside it. Clamped sampling would
        // make that lane look valid, so the footprint must stay on the unsupported sentinel.
        const std::array<float, 4> edge_position = {0, 0, -2.0f, 1};
        glTextureSubImage2D(textures[0], 0, 0, 0, 1, 1, GL_RGBA, GL_FLOAT, edge_position.data());
        const auto supported = draw(diagnostic, Pass::ShadowFootprint, GL_COLOR_ATTACHMENT1);
        EXPECT_NEAR(supported[0], 0.6f, 0.00001f);
        glViewport(0, 0, 1, 1);
        for (Shader* variant : {&diagnostic, &ladder}) {
            const auto rejected = draw(*variant, Pass::ShadowFootprint, GL_COLOR_ATTACHMENT1);
            EXPECT_EQ(rejected, (std::array<float, 4>{-2, -2, -2, 1}));
        }
        glViewport(0, 0, 2, 2);
    }
    const std::array<float, 4> near_position = {0, 0, -0.5f, 1};
    glTextureSubImage2D(textures[0], 0, 0, 0, 1, 1, GL_RGBA, GL_FLOAT, near_position.data());
    outside_selected = true;
    EXPECT_EQ(draw(diagnostic, Pass::ShadowCascade, GL_COLOR_ATTACHMENT1),
              (std::array<float, 4>{-1, -1, -1, 1}));
    outside_all = true;
    EXPECT_EQ(draw(diagnostic, Pass::ShadowCascade, GL_COLOR_ATTACHMENT1),
              (std::array<float, 4>{-3, -3, -3, 1}));
    outside_selected = outside_all = false;
    before_light_near = true;
    EXPECT_EQ(draw(diagnostic, Pass::ShadowCascade, GL_COLOR_ATTACHMENT1),
              (std::array<float, 4>{-3, -3, -3, 1}));
    cascade_case = false; // studio bypass must never invent a cascade
    EXPECT_EQ(draw(diagnostic, Pass::ShadowCascade, GL_COLOR_ATTACHMENT1),
              (std::array<float, 4>{-2, -2, -2, 1}));
    // Exact float bit patterns, including signed zero, across all shipping
    // sizes, every layer, fractional footprints, borders and both light biases.
    before_light_near = false;
    cascade_case = comparison_case = true;
    for (const bool ladder_mode : {false, true}) {
        SCOPED_TRACE(ladder_mode);
        ladder_comparison = ladder_mode;
        CheckShadowFetchEquivalence(textures,
                                    shadows,
                                    depths,
                                    diagnostic,
                                    scalar_diagnostic,
                                    normal,
                                    scalar,
                                    [&](Shader& shader, int mode, GLenum attachment, int light) {
                                        moon_case = light != 0;
                                        twilight_case = light == 1;
                                        return draw(shader, mode, attachment);
                                    });
    }
    ladder_comparison = false;
    // A sky-heavy Legacy frame: the production depth-masked sky composite
    // overwrites all 64 cleared pixels before any color consumer can sample them.
    const std::array<float, 4> cleared = {0, 0, 0, 0};
    glTextureSubImage2D(textures[0], 0, 0, 0, 1, 1, GL_RGBA, GL_FLOAT, cleared.data());
    glTextureSubImage2D(textures[4], 0, 0, 0, 1, 1, GL_RGBA, GL_FLOAT, cleared.data());
    glViewport(0, 0, 8, 8);
    EXPECT_EQ(draw(normal, Pass::None, GL_COLOR_ATTACHMENT0),
              draw(scalar, Pass::None, GL_COLOR_ATTACHMENT0));
    EXPECT_EQ(draw(scalar, Pass::None, GL_COLOR_ATTACHMENT0)[3], 1);
    composite_sky = true;
    for (int light = 0; light < 3; ++light) {
        moon_case = light != 0;
        twilight_case = light == 1;
        draw(normal, Pass::None, GL_COLOR_ATTACHMENT0);
        std::array<std::uint32_t, 8 * 8 * 4> actual{};
        glReadPixels(0, 0, 8, 8, GL_RGBA, GL_FLOAT, actual.data());
        draw(scalar, Pass::None, GL_COLOR_ATTACHMENT0);
        std::array<std::uint32_t, 8 * 8 * 4> expected{};
        glReadPixels(0, 0, 8, 8, GL_RGBA, GL_FLOAT, expected.data());
        EXPECT_EQ(actual, expected);
    }
    // Studio uses its existing background return.
    composite_sky = false;
    cascade_case = moon_case = false;
    EXPECT_EQ(draw(normal, Pass::None, GL_COLOR_ATTACHMENT0),
              draw(scalar, Pass::None, GL_COLOR_ATTACHMENT0));
    glDeleteTextures(1, &shadows);
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    glDeleteBuffers(1, &vbo);
    glDeleteVertexArrays(1, &vao);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(static_cast<GLsizei>(textures.size()), textures.data());
}

TEST_F(DiagnosticContributionsGl, ShadowFootprintStaysLocalAcrossSplitQuadsAndBypassedReceivers) {
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "res/shaders";
    const auto vertex = (root / "lighting_pass.vert").string();
    const auto fragment = (root / "lighting_pass.frag").string();
    Shader diagnostic(vertex.c_str(), fragment.c_str(), {}, {"LUMIN_DIAG_CONTRIBUTIONS 1"});
    Shader ladder(vertex.c_str(),
                  fragment.c_str(),
                  {},
                  {"LUMIN_DIAG_CONTRIBUTIONS 1", "LUMINUMBRA_FAR_WORLD_LADDER 1"});
    ASSERT_TRUE(diagnostic.IsValid());
    ASSERT_TRUE(ladder.IsValid());

    // Nine fixed 2x2 RGBA32F textures: seven inputs and two outputs, one derivative quad.
    std::array<GLuint, 9> textures{};
    glCreateTextures(GL_TEXTURE_2D, static_cast<GLsizei>(textures.size()), textures.data());
    for (GLuint texture : textures) {
        glTextureStorage2D(texture, 1, GL_RGBA32F, 2, 2);
        glTextureParameteri(texture, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTextureParameteri(texture, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTextureParameteri(texture, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTextureParameteri(texture, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        constexpr std::array<float, 4> value = {0.5f, 0.5f, 0.5f, 1};
        glClearTexImage(texture, 0, GL_RGBA, GL_FLOAT, value.data());
    }
    for (GLuint unit = 0; unit < 7; ++unit) {
        glBindTextureUnit(unit, textures[unit]);
    }
    GLuint shadows = 0;
    glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &shadows);
    glTextureStorage3D(shadows, 1, GL_R32F, 64, 64, 4);
    glTextureParameteri(shadows, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTextureParameteri(shadows, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    constexpr float stored_depth = 1;
    glClearTexImage(shadows, 0, GL_RED, GL_FLOAT, &stored_depth);
    glBindTextureUnit(7, shadows);
    GLuint fbo = 0;
    glCreateFramebuffers(1, &fbo);
    glNamedFramebufferTexture(fbo, GL_COLOR_ATTACHMENT0, textures[7], 0);
    glNamedFramebufferTexture(fbo, GL_COLOR_ATTACHMENT1, textures[8], 0);
    constexpr std::array<GLenum, 2> outputs = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
    glNamedFramebufferDrawBuffers(fbo, 2, outputs.data());
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER),
              static_cast<GLenum>(GL_FRAMEBUFFER_COMPLETE));
    GLuint vao = 0;
    GLuint vbo = 0;
    constexpr std::array<float, 20> quad = {-1, -1, 0, 0, 0, 1, -1, 0, 1, 0,
                                            -1, 1,  0, 0, 1, 1, 1,  0, 1, 1};
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad.data(), GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), nullptr);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(
        1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float), reinterpret_cast<void*>(3 * sizeof(float)));
    glViewport(0, 0, 2, 2);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    const auto draw = [&](Shader& shader, const glm::vec4& splits, int mode) {
        shader.setVec4("u_cascadeSplits", splits);
        shader.setInt("u_contributionMode", mode);
        AttributedGl::Submit(glDrawArrays, static_cast<GLenum>(GL_TRIANGLE_STRIP), 0, 4);
        glReadBuffer(GL_COLOR_ATTACHMENT1);
        std::array<float, 16> result{};
        glReadPixels(0, 0, 2, 2, GL_RGBA, GL_FLOAT, result.data());
        return result;
    };
    for (Shader* variant : {&diagnostic, &ladder}) {
        variant->use();
        variant->setInt("gPosition", 0);
        variant->setInt("gNormalMaterial", 1);
        variant->setInt("gAlbedoRoughness", 2);
        variant->setInt("gMetallicAO", 3);
        variant->setInt("u_sceneDepth", 4);
        variant->setInt("u_materialLUT", 5);
        variant->setInt("u_environmentBrdf", 5);
        variant->setInt("u_authoredSurface", 6);
        variant->setInt("u_shadowCascades", 7);
        variant->setInt("u_shadowTintCascades", 7);
        variant->setMat4("u_inverseView", glm::mat4(1));
        variant->setInt("u_farWorldLadder", variant == &ladder ? 1 : 0);
        glm::mat4 inverse_projection(1);
        inverse_projection[2][2] = -1;
        variant->setMat4("u_gbufferInverseProjection", inverse_projection);
        variant->setVec3("u_sun.direction", glm::vec3(0, 0, -1));
        variant->setVec3("u_moonDir", glm::vec3(0, 0, -1));
        for (bool perspective : {false, true}) {
            for (int index = 0; index < 4; ++index) {
                glm::mat4 light(1);
                light[0][0] = light[1][1] = 0.25f * static_cast<float>(index + 1);
                light[2][2] = 0;
                light[3][0] = 0.2f * static_cast<float>(index);
                light[0][3] = perspective ? 0.5f : 0.0f;
                light[1][3] = perspective ? 0.25f : 0.0f;
                variant->setMat4("u_lightSpaceMatrices[" + std::to_string(index) + "]", light);
            }
            for (int split = 1; split <= 3; ++split) {
                for (bool vertical : {false, true}) {
                    std::array<float, 16> positions{};
                    for (std::size_t pixel = 0; pixel < 4; ++pixel) {
                        const std::size_t x = pixel % 2;
                        const std::size_t y = pixel / 2;
                        positions[4 * pixel] = 0.02f * static_cast<float>(x);
                        positions[4 * pixel + 1] = 0.02f * static_cast<float>(y);
                        positions[4 * pixel + 2] =
                            -static_cast<float>(split) + ((vertical ? y : x) == 0 ? 0.02f : -0.02f);
                        positions[4 * pixel + 3] = 1;
                    }
                    glTextureSubImage2D(
                        textures[0], 0, 0, 0, 2, 2, GL_RGBA, GL_FLOAT, positions.data());
                    for (bool night : {false, true}) {
                        SCOPED_TRACE(::testing::Message() << (variant == &ladder) << perspective
                                                          << split << vertical << night);
                        variant->setVec3("u_sun.color", glm::vec3(night ? 0.0f : 0.5f));
                        constexpr std::array<float, 4> regular = {0.5f, 1, 0, 0};
                        glClearTexImage(textures[3], 0, GL_RGBA, GL_FLOAT, regular.data());
                        // Force each neighbour's cascade uniformly for a single-cascade oracle.
                        glm::vec4 lower_splits(100);
                        glm::vec4 upper_splits(100);
                        for (int index = 0; index < split; ++index) {
                            upper_splits[index] = -100;
                            if (index < split - 1) {
                                lower_splits[index] = -100;
                            }
                        }
                        const auto lower_reference =
                            draw(*variant, lower_splits, Pass::ShadowFootprint);
                        const auto upper_reference =
                            draw(*variant, upper_splits, Pass::ShadowFootprint);
                        const auto actual =
                            draw(*variant, glm::vec4(1, 2, 3, 4), Pass::ShadowFootprint);
                        const auto cascades =
                            draw(*variant, glm::vec4(1, 2, 3, 4), Pass::ShadowCascade);
                        for (std::size_t pixel = 0; pixel < 4; ++pixel) {
                            const bool upper = (vertical ? pixel / 2 : pixel % 2) != 0;
                            const auto& reference = upper ? upper_reference : lower_reference;
                            EXPECT_FLOAT_EQ(cascades[4 * pixel],
                                            static_cast<float>(split - 1 + upper));
                            EXPECT_FLOAT_EQ(actual[4 * pixel + 3], 1);
                            const float ratio =
                                std::exp2(actual[4 * pixel + 2] - reference[4 * pixel + 2]);
                            EXPECT_GT(ratio, 0.8f);
                            EXPECT_LT(ratio, 1.25f);
                            EXPECT_GT(std::exp2(reference[4 * pixel + 2]), 0.1f);
                        }
                        // One lane of the same quad bypasses both shadow calls.
                        constexpr std::array<float, 4> bypassTexel = {0.5f, -2, 0, 0};
                        glTextureSubImage2D(
                            textures[3], 0, 0, 0, 1, 1, GL_RGBA, GL_FLOAT, bypassTexel.data());
                        const auto mixed =
                            draw(*variant, glm::vec4(1, 2, 3, 4), Pass::ShadowFootprint);
                        EXPECT_EQ((std::array<float, 4>{mixed[0], mixed[1], mixed[2], mixed[3]}),
                                  (std::array<float, 4>{-2, -2, -2, 1}));
                        for (std::size_t pixel = 1; pixel < 4; ++pixel) {
                            EXPECT_NEAR(mixed[4 * pixel + 2], actual[4 * pixel + 2], 0.0001f);
                        }
                    }
                }
            }
        }
        CheckShadowFootprintPositionValidity(*variant, variant == &ladder, textures);
    }
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    glDeleteBuffers(1, &vbo);
    glDeleteVertexArrays(1, &vao);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &shadows);
    glDeleteTextures(static_cast<GLsizei>(textures.size()), textures.data());
}

TEST_F(DiagnosticContributionsGl, OverlayUsesHatchingForUnsupportedMissingResizedAndFrozenPlanes) {
    Pass pass;
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    pass.init_buffers();
    std::array<GLuint, 2> textures{};
    glGenTextures(2, textures.data());
    for (const GLuint texture : textures) {
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA32F, 1, 1);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    }
    const std::array<float, 4> material = {0.25f, 0.25f, 0.25f, 1};
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGBA, GL_FLOAT, material.data());
    GLuint fbo = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, textures[0], 0);
    glDrawBuffer(GL_COLOR_ATTACHMENT0);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glViewport(0, 0, 1, 1);
    RenderContext ctx;
    ctx.screen_width = ctx.screen_height = 1;
    auto& control = Pass::controls();
    control = {};
    control.enabled = true;
    control.view = Pass::Roughness;
    control.contribution_view = control.view;
    control.contribution_texture = textures[1];
    control.contribution_size = {1, 1};
    const auto draw = [&] {
        pass.execute(ctx);
        std::array<float, 4> pixel{};
        glReadPixels(0, 0, 1, 1, GL_RGBA, GL_FLOAT, pixel.data());
        return pixel;
    };
    EXPECT_EQ(draw(), material);
    const std::array<float, 4> hatch = {1, 0, 1, 1};
    for (const int mode : {Pass::Fog, Pass::ForwardPlane, Pass::SkyPlane, Pass::ShadowPlane}) {
        control.view = mode;
        control.contribution_view = mode;
        EXPECT_EQ(draw(), hatch);
        EXPECT_NE(control.status.find("unsupported"), std::string::npos);
    }
    control.view = Pass::Roughness;
    control.contribution_view = Pass::Metallic;
    EXPECT_EQ(draw(), hatch);
    control.contribution_view = control.view;
    control.contribution_size.width = 2;
    EXPECT_EQ(draw(), hatch);
    control.contribution_size = {1, 1};
    ctx.frozen_replay = true;
    EXPECT_EQ(draw(), hatch);
    ctx.frozen_replay = false;
    control.contribution_texture = 0;
    EXPECT_EQ(draw(), hatch);
    GLuint mismatched = 0;
    glCreateTextures(GL_TEXTURE_2D, 1, &mismatched);
    glTextureStorage2D(mismatched, 1, GL_RGBA16F, 2, 2);
    glClearTexImage(mismatched, 0, GL_RGBA, GL_FLOAT, material.data());
    control.contribution_texture = mismatched;
    EXPECT_EQ(draw(), hatch);
    glDeleteTextures(1, &mismatched);
    control.contribution_texture = textures[1];
    auto unsupported = material;
    unsupported[3] = 0;
    glActiveTexture(GL_TEXTURE6);
    glBindTexture(GL_TEXTURE_2D, textures[1]);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGBA, GL_FLOAT, unsupported.data());
    EXPECT_EQ(draw(), hatch);
    auto nonfinite = material;
    nonfinite[0] = std::numeric_limits<float>::infinity();
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGBA, GL_FLOAT, nonfinite.data());
    EXPECT_EQ(draw(), (std::array<float, 4>{0, 1, 1, 1}));
    nonfinite[0] = std::numeric_limits<float>::quiet_NaN();
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGBA, GL_FLOAT, nonfinite.data());
    EXPECT_EQ(draw(), hatch);
    // The existing renderer toggle also needs inspector storage with diagnostics closed.
    control.enabled = false;
    control.wireframe = true;
    EXPECT_EQ(draw(), hatch);
    control.wireframe = false;
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    pass.destroy_buffers();
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(2, textures.data());
}

TEST_F(DiagnosticContributionsGl,
       LightingTargetRestoresStateAndRefusesOccupiedOrUnsupportedRequests) {
    RenderResourceRegistry registry;
    LightingPass lighting;
    lighting.init_shader(LUMINUMBRA_SOURCE_ROOT);
    Camera camera;
    const std::vector<glm::mat4> matrices(4, glm::mat4(1));
    RenderContext ctx;
    ctx.registry = &registry;
    ctx.fullscreen.scene = registry.lit_scene();
    GLuint vao = 0;
    glGenVertexArrays(1, &vao);
    ctx.fullscreen.quad = RenderProbe::Quad(ctx, vao);
    ctx.camera = &camera;
    ctx.screen_width = ctx.screen_height = 8;
    ctx.light_space_matrices = &matrices;
    auto& control = Pass::controls();
    control = {};
    control.enabled = true;
    control.view = Pass::Roughness;
    // No diagnostic attachment can be made to the default / absent lighting FBO.
    lighting.execute(ctx);
    EXPECT_EQ(control.contribution_texture, 0U);
    lighting.init_lighting_fbo(registry, 8, 8);
    ctx.fullscreen.scene = registry.lit_scene();
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, RenderProbe::Framebuffer(lighting.lighting_fbo()));
    glColorMaski(1, GL_FALSE, GL_TRUE, GL_FALSE, GL_TRUE);
    glEnablei(GL_BLEND, 1);
    lighting.execute(ctx, true);
    ASSERT_NE(control.contribution_texture, 0U);
    const GLuint retained = control.contribution_texture;
    EXPECT_EQ(control.contribution_view, Pass::Roughness);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, RenderProbe::Framebuffer(lighting.lighting_fbo()));
    GLint attachment = -1;
    glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,
                                          GL_COLOR_ATTACHMENT1,
                                          GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE,
                                          &attachment);
    EXPECT_EQ(attachment, GL_NONE);
    std::array<GLboolean, 4> mask{};
    glGetBooleani_v(GL_COLOR_WRITEMASK, 1, mask.data());
    EXPECT_EQ(mask, (std::array<GLboolean, 4>{GL_FALSE, GL_TRUE, GL_FALSE, GL_TRUE}));
    EXPECT_EQ(glIsEnabledi(GL_BLEND, 1), GL_TRUE);
    GLint buffer = -1;
    glGetIntegerv(GL_DRAW_BUFFER1, &buffer);
    EXPECT_EQ(buffer, GL_NONE);
    // A competing owner is never overwritten, even when the extent is otherwise valid.
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, retained, 0);
    lighting.execute(ctx);
    EXPECT_EQ(control.contribution_texture, 0U);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, RenderProbe::Framebuffer(lighting.lighting_fbo()));
    GLint occupied = 0;
    glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,
                                          GL_COLOR_ATTACHMENT1,
                                          GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME,
                                          &occupied);
    EXPECT_EQ(static_cast<GLuint>(occupied), retained);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, 0, 0);
    for (const int mode : {Pass::Fog, Pass::ForwardPlane, Pass::SkyPlane, Pass::ShadowPlane}) {
        control.view = mode;
        lighting.execute(ctx);
        EXPECT_EQ(control.contribution_texture, 0U);
    }
    control.view = Pass::Roughness;
    ctx.frozen_replay = true;
    lighting.execute(ctx);
    EXPECT_EQ(control.contribution_texture, 0U);
    ctx.frozen_replay = false;
    control.enabled = false;
    lighting.execute(ctx, true);
    EXPECT_EQ(
        glGetUniformLocation(RenderProbe::Program(lighting.shader()->handle()), "u_skipLegacySky"),
        -1);
    lighting.execute(ctx);
    EXPECT_EQ(control.contribution_texture, 0U);
    control.enabled = true;
    lighting.execute(ctx);
    EXPECT_EQ(control.contribution_texture, retained);
    lighting.reset_shader();
    EXPECT_EQ(control.contribution_texture, 0U);
    EXPECT_EQ(glIsTexture(retained), GL_FALSE);
    lighting.destroy_lighting_fbo(registry);
    glDeleteVertexArrays(1, &vao);
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
}

TEST_F(DiagnosticContributionsGl, ContributionOverlaysFillEveryPixelUnderLinePolygonMode) {
    Pass pass;
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    pass.init_buffers();
    constexpr int size = 8;
    std::array<GLuint, 2> textures{};
    glGenTextures(2, textures.data());
    for (const GLuint texture : textures) {
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA32F, size, size);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    }
    const std::array<float, 4> material = {0.25f, 0.25f, 0.25f, 1};
    glClearTexImage(textures[1], 0, GL_RGBA, GL_FLOAT, material.data());
    GLuint fbo = 0;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, textures[0], 0);
    glDrawBuffer(GL_COLOR_ATTACHMENT0);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glViewport(0, 0, size, size);
    RenderContext ctx;
    ctx.screen_width = ctx.screen_height = size;
    auto& control = Pass::controls();
    control = {};
    control.contribution_texture = textures[1];
    control.contribution_size = {size, size};
    // No overlay colour is this green, so a surviving sentinel pixel was never drawn.
    const std::array<float, 4> sentinel = {0, 0.5f, 0, 1};
    const auto polygon_mode = [] {
        std::array<GLint, 2> mode{};
        glGetIntegerv(GL_POLYGON_MODE, mode.data());
        return static_cast<GLenum>(mode[0]);
    };
    // Draws the overlay under the given prior polygon mode and returns how many pixels it left
    // untouched; the prior mode must be back afterwards.
    const auto untouched_pixels = [&](GLenum prior, std::array<float, 4>* centre) {
        glClearTexImage(textures[0], 0, GL_RGBA, GL_FLOAT, sentinel.data());
        glPolygonMode(GL_FRONT_AND_BACK, prior);
        pass.execute(ctx);
        EXPECT_EQ(polygon_mode(), prior);
        glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
        std::array<float, size * size * 4> pixels{};
        glReadPixels(0, 0, size, size, GL_RGBA, GL_FLOAT, pixels.data());
        int untouched = 0;
        for (std::size_t texel = 0; texel < size * size; ++texel) {
            if (std::equal(sentinel.begin(), sentinel.end(), pixels.begin() + texel * 4)) {
                ++untouched;
            }
        }
        const std::size_t middle = (size / 2 * size + size / 2) * 4;
        std::copy_n(pixels.begin() + middle, 4, centre->begin());
        return untouched;
    };
    for (const GLenum prior : {static_cast<GLenum>(GL_LINE), static_cast<GLenum>(GL_FILL)}) {
        SCOPED_TRACE(prior == GL_LINE ? "prior GL_LINE" : "prior GL_FILL");
        std::array<float, 4> centre{};
        // A supported plane fills every pixel with the contribution value.
        control.enabled = true;
        control.wireframe = false;
        control.view = Pass::Roughness;
        control.contribution_view = control.view;
        EXPECT_EQ(untouched_pixels(prior, &centre), 0);
        EXPECT_EQ(centre, material);
        // A mismatched plane is hatched across the whole frame, never edge-only.
        control.contribution_view = Pass::Metallic;
        EXPECT_EQ(untouched_pixels(prior, &centre), 0);
        // Replay-backed views and the existing wireframe toggle share the same overlay draw.
        control.view = Pass::Overdraw;
        EXPECT_EQ(untouched_pixels(prior, &centre), 0);
        control.enabled = false;
        control.wireframe = true;
        EXPECT_EQ(untouched_pixels(prior, &centre), 0);
        control.wireframe = false;
    }
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    pass.destroy_buffers();
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(2, textures.data());
}

TEST_F(DiagnosticContributionsGl, LightingContributionCaptureFillsTheTargetUnderLinePolygonMode) {
    constexpr int size = 8;
    RenderResourceRegistry registry;
    LightingPass lighting;
    lighting.init_shader(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(lighting.shader()->IsValid());
    lighting.init_lighting_fbo(registry, size, size);
    // One shaded surface texel replicated over the whole frame: every pixel is lit.
    std::array<GLuint, 8> textures{};
    glCreateTextures(GL_TEXTURE_2D, static_cast<GLsizei>(textures.size()), textures.data());
    constexpr std::array<std::array<float, 4>, 6> data = {{{0, 0, -2, 1},
                                                           {0.5f, 0.5f, 0, 1.0f / 255},
                                                           {0.2f, 0.3f, 0.4f, 0.4f},
                                                           {0.25f, 0.6f, 0, 0},
                                                           {1, 1, 1, 1},
                                                           {0, 0, 0, 0}}};
    for (std::size_t index = 0; index < 7; ++index) {
        glTextureStorage2D(
            textures[index], 1, GL_RGBA32F, index == 5 ? 256 : size, index == 5 ? 4 : size);
        glTextureParameteri(textures[index], GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTextureParameteri(textures[index], GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        if (index < data.size()) {
            glClearTexImage(textures[index], 0, GL_RGBA, GL_FLOAT, data[index].data());
        }
    }
    constexpr float depth = 0.5f;
    glTextureStorage2D(textures[7], 1, GL_DEPTH_COMPONENT32F, size, size);
    glTextureParameteri(textures[7], GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTextureParameteri(textures[7], GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glClearTexImage(textures[7], 0, GL_DEPTH_COMPONENT, GL_FLOAT, &depth);
    constexpr std::array<float, 20> quad = {-1, -1, 0, 0, 0, 1, -1, 0, 1, 0,
                                            -1, 1,  0, 0, 1, 1, 1,  0, 1, 1};
    GLuint vao = 0;
    GLuint vbo = 0;
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad.data(), GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), nullptr);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(
        1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float), reinterpret_cast<void*>(3 * sizeof(float)));
    Camera camera;
    const std::vector<glm::mat4> matrices(4, glm::mat4(1));
    RenderContext ctx;
    ctx.registry = &registry;
    ctx.fullscreen.scene = registry.lit_scene();
    ctx.camera = &camera;
    ctx.screen_width = ctx.screen_height = size;
    ctx.internal_width = ctx.internal_height = size;
    ctx.fullscreen.quad = RenderProbe::Quad(ctx, vao);
    ctx.light_space_matrices = &matrices;
    ctx.gbuffer_position = RenderProbe::Texture(ctx, "gbuffer_position", textures[0]);
    ctx.gbuffer_normal = RenderProbe::Texture(ctx, "gbuffer_normal", textures[1]);
    ctx.gbuffer_albedo = RenderProbe::Texture(ctx, "gbuffer_albedo", textures[2]);
    ctx.gbuffer_material = RenderProbe::Texture(ctx, "gbuffer_material", textures[3]);
    ctx.ssao_blur = RenderProbe::Texture(ctx, "ssao_blur", textures[4]);
    ctx.material_lut = RenderProbe::Texture(ctx, "material_lut", textures[5]);
    ctx.fullscreen.sampled_depth = RenderProbe::Texture(ctx, "gbuffer_depth", textures[7]);
    ctx.sky_ambient_color = glm::vec3(0.4f);
    ctx.sun.direction = glm::vec3(0, 0, -1);
    ctx.sun.color = glm::vec3(0.5f);
    auto& control = Pass::controls();
    control = {};
    control.enabled = true;
    control.view = Pass::Roughness;
    // The pass clears the lit target to this colour; no lit texel may keep it.
    glClearColor(0.75f, 0.5f, 0.25f, 1);
    const auto polygon_mode = [] {
        std::array<GLint, 2> mode{};
        glGetIntegerv(GL_POLYGON_MODE, mode.data());
        return static_cast<GLenum>(mode[0]);
    };
    using Image = std::array<float, size * size * 4>;
    // Captures once under the prior polygon mode; returns the contribution plane and lit colour.
    const auto capture = [&](GLenum prior) {
        glPolygonMode(GL_FRONT_AND_BACK, prior);
        lighting.execute(ctx);
        EXPECT_EQ(polygon_mode(), prior);
        glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
        Image plane{};
        Image lit{};
        EXPECT_NE(control.contribution_texture, 0U);
        glGetTextureImage(control.contribution_texture,
                          0,
                          GL_RGBA,
                          GL_FLOAT,
                          static_cast<GLsizei>(sizeof(plane)),
                          plane.data());
        glBindFramebuffer(GL_READ_FRAMEBUFFER, RenderProbe::Framebuffer(lighting.lighting_fbo()));
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glReadPixels(0, 0, size, size, GL_RGBA, GL_FLOAT, lit.data());
        return std::make_pair(plane, lit);
    };
    const auto filled = capture(GL_FILL);
    const auto lined = capture(GL_LINE);
    constexpr std::array<float, 4> cleared = {0.75f, 0.5f, 0.25f, 1};
    int unlit = 0;
    int unplotted = 0;
    for (std::size_t texel = 0; texel < size * size; ++texel) {
        unlit += std::equal(cleared.begin(), cleared.end(), filled.second.begin() + texel * 4);
        unplotted += filled.first[texel * 4 + 3] == 0;
    }
    ASSERT_EQ(unlit, 0) << "control capture must light every pixel";
    ASSERT_EQ(unplotted, 0) << "control capture must plot every pixel";
    EXPECT_EQ(lined.first, filled.first);
    EXPECT_EQ(lined.second, filled.second);
    lighting.destroy_lighting_fbo(registry);
    glDeleteBuffers(1, &vbo);
    glDeleteVertexArrays(1, &vao);
    glDeleteTextures(static_cast<GLsizei>(textures.size()), textures.data());
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
}

TEST_F(DiagnosticContributionsGl, FrameSkyDepthTestPreservesLitBitsAndGlState) {
    RenderResourceRegistry registry;
    LightingPass lighting;
    lighting.init_shader(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(lighting.shader()->IsValid());
    lighting.init_lighting_fbo(registry, 2, 2);
    std::array<GLuint, 8> textures{};
    glCreateTextures(GL_TEXTURE_2D, static_cast<GLsizei>(textures.size()), textures.data());
    constexpr std::array<std::array<float, 4>, 6> data = {{{0, 0, -2, 1},
                                                           {0.5f, 0.5f, 0, 1.0f / 255},
                                                           {0.2f, 0.3f, 0.4f, 0.4f},
                                                           {0.25f, 0.6f, 0, 0},
                                                           {1, 1, 1, 1},
                                                           {0, 0, 0, 0}}};
    for (std::size_t index = 0; index < 7; ++index) {
        glTextureStorage2D(
            textures[index], 1, GL_RGBA32F, index == 5 ? 256 : 2, index == 5 ? 4 : 2);
        glTextureParameteri(textures[index], GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTextureParameteri(textures[index], GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        if (index < data.size()) {
            glClearTexImage(textures[index], 0, GL_RGBA, GL_FLOAT, data[index].data());
        }
    }
    constexpr std::array<float, 4> depths = {0, 0.5f, 0.00001f, 1};
    glTextureStorage2D(textures[7], 1, GL_DEPTH_COMPONENT32F, 2, 2);
    glTextureParameteri(textures[7], GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTextureParameteri(textures[7], GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTextureSubImage2D(textures[7], 0, 0, 0, 2, 2, GL_DEPTH_COMPONENT, GL_FLOAT, depths.data());
    GLuint source_fbo = 0;
    glCreateFramebuffers(1, &source_fbo);
    glNamedFramebufferTexture(source_fbo, GL_DEPTH_ATTACHMENT, textures[7], 0);
    glNamedFramebufferDrawBuffer(source_fbo, GL_NONE);
    glNamedFramebufferReadBuffer(source_fbo, GL_NONE);
    ASSERT_EQ(glCheckNamedFramebufferStatus(source_fbo, GL_FRAMEBUFFER),
              static_cast<GLenum>(GL_FRAMEBUFFER_COMPLETE));
    const auto& target = lighting.lighting_fbo();
    // Float32 preserves differences that the shipping half-float target could hide.
    glNamedFramebufferTexture(
        RenderProbe::Framebuffer(target), GL_COLOR_ATTACHMENT0, textures[6], 0);
    ASSERT_EQ(glCheckNamedFramebufferStatus(RenderProbe::Framebuffer(target), GL_FRAMEBUFFER),
              static_cast<GLenum>(GL_FRAMEBUFFER_COMPLETE));
    constexpr std::array<float, 20> quad = {-1, -1, 0, 0, 0, 1, -1, 0, 1, 0,
                                            -1, 1,  0, 0, 1, 1, 1,  0, 1, 1};
    GLuint vao = 0;
    GLuint vbo = 0;
    GLuint query = 0;
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glGenQueries(1, &query);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad.data(), GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), nullptr);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(
        1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float), reinterpret_cast<void*>(3 * sizeof(float)));
    Camera camera;
    const std::vector<glm::mat4> matrices(4, glm::mat4(1));
    RenderContext ctx;
    ctx.registry = &registry;
    ctx.fullscreen.scene = registry.lit_scene();
    ctx.camera = &camera;
    ctx.screen_width = ctx.screen_height = 8;
    ctx.internal_width = ctx.internal_height = 2;
    ctx.fullscreen.quad = RenderProbe::Quad(ctx, vao);
    ctx.light_space_matrices = &matrices;
    ctx.gbuffer_fbo =
        RenderProbe::Resources::import_target(*ctx.registry, "gbuffer_fbo", source_fbo);
    ctx.gbuffer_position = RenderProbe::Texture(ctx, "gbuffer_position", textures[0]);
    ctx.gbuffer_normal = RenderProbe::Texture(ctx, "gbuffer_normal", textures[1]);
    ctx.gbuffer_albedo = RenderProbe::Texture(ctx, "gbuffer_albedo", textures[2]);
    ctx.gbuffer_material = RenderProbe::Texture(ctx, "gbuffer_material", textures[3]);
    ctx.ssao_blur = RenderProbe::Texture(ctx, "ssao_blur", textures[4]);
    ctx.material_lut = RenderProbe::Texture(ctx, "material_lut", textures[5]);
    ctx.fullscreen.sampled_depth = RenderProbe::Texture(ctx, "gbuffer_depth", textures[7]);
    ctx.sky_ambient_color = glm::vec3(0.4f);
    ctx.sun.direction = glm::vec3(0, 0, -1);
    ctx.sun.color = glm::vec3(0.5f);
    glDisable(GL_BLEND);
    glClearColor(0.75f, 0.5f, 0.25f, 1);
    glEnable(GL_STENCIL_TEST);
    glStencilFuncSeparate(GL_FRONT, GL_ALWAYS, 3, 0x3f);
    glStencilFuncSeparate(GL_BACK, GL_NOTEQUAL, 5, 0x7f);
    glStencilMaskSeparate(GL_FRONT, 0x17);
    glStencilMaskSeparate(GL_BACK, 0x29);
    glStencilOpSeparate(GL_FRONT, GL_REPLACE, GL_INCR, GL_DECR);
    glStencilOpSeparate(GL_BACK, GL_ZERO, GL_INVERT, GL_KEEP);
    const auto stencil_state = [] {
        std::array<GLint, 15> state{};
        constexpr std::array<GLenum, 14> names = {GL_STENCIL_FUNC,
                                                  GL_STENCIL_REF,
                                                  GL_STENCIL_VALUE_MASK,
                                                  GL_STENCIL_WRITEMASK,
                                                  GL_STENCIL_FAIL,
                                                  GL_STENCIL_PASS_DEPTH_FAIL,
                                                  GL_STENCIL_PASS_DEPTH_PASS,
                                                  GL_STENCIL_BACK_FUNC,
                                                  GL_STENCIL_BACK_REF,
                                                  GL_STENCIL_BACK_VALUE_MASK,
                                                  GL_STENCIL_BACK_WRITEMASK,
                                                  GL_STENCIL_BACK_FAIL,
                                                  GL_STENCIL_BACK_PASS_DEPTH_FAIL,
                                                  GL_STENCIL_BACK_PASS_DEPTH_PASS};
        state[0] = glIsEnabled(GL_STENCIL_TEST);
        for (std::size_t index = 0; index < names.size(); ++index) {
            glGetIntegerv(names[index], &state[index + 1]);
        }
        return state;
    };
    const auto stencil_before = stencil_state();
    const auto draw = [&](bool replace_sky, bool depth_enabled, GLuint expected_samples) {
        if (depth_enabled) {
            glEnable(GL_DEPTH_TEST);
        } else {
            glDisable(GL_DEPTH_TEST);
        }
        glDepthFunc(GL_GEQUAL);
        glDepthMask(GL_FALSE);
        glDepthRange(0.25, 0.75);
        glClearDepth(0.625);
        glBeginQuery(GL_SAMPLES_PASSED, query);
        if (replace_sky) {
            lighting.execute(ctx, true);
        } else {
            lighting.execute(ctx);
        }
        glEndQuery(GL_SAMPLES_PASSED);
        GLuint samples = 0;
        glGetQueryObjectuiv(query, GL_QUERY_RESULT, &samples);
        EXPECT_EQ(samples, expected_samples);
        EXPECT_EQ(lighting.depth_copied_from_gbuffer(), expected_samples == 3);
        EXPECT_EQ(glIsEnabled(GL_DEPTH_TEST), depth_enabled ? GL_TRUE : GL_FALSE);
        GLint function = 0;
        GLboolean mask = GL_TRUE;
        std::array<GLdouble, 2> range{};
        GLdouble clear = 0;
        glGetIntegerv(GL_DEPTH_FUNC, &function);
        glGetBooleanv(GL_DEPTH_WRITEMASK, &mask);
        glGetDoublev(GL_DEPTH_RANGE, range.data());
        glGetDoublev(GL_DEPTH_CLEAR_VALUE, &clear);
        EXPECT_EQ(function, GL_GEQUAL);
        EXPECT_EQ(mask, GL_FALSE);
        EXPECT_EQ(range, (std::array<GLdouble, 2>{0.25, 0.75}));
        EXPECT_EQ(clear, 0.625);
        EXPECT_EQ(stencil_state(), stencil_before);
        for (const auto& [slot, type, name] :
             {std::array<GLint, 3>{
                  GL_COLOR_ATTACHMENT0, GL_TEXTURE, static_cast<GLint>(textures[6])},
              std::array<GLint, 3>{GL_DEPTH_ATTACHMENT,
                                   GL_RENDERBUFFER,
                                   static_cast<GLint>(RenderProbe::DepthImage(target))}}) {
            GLint actual_type = 0;
            GLint actual_name = 0;
            glGetNamedFramebufferAttachmentParameteriv(RenderProbe::Framebuffer(target),
                                                       static_cast<GLenum>(slot),
                                                       GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE,
                                                       &actual_type);
            glGetNamedFramebufferAttachmentParameteriv(RenderProbe::Framebuffer(target),
                                                       static_cast<GLenum>(slot),
                                                       GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME,
                                                       &actual_name);
            EXPECT_EQ(actual_type, type);
            EXPECT_EQ(actual_name, name);
        }
        glBindFramebuffer(GL_READ_FRAMEBUFFER, RenderProbe::Framebuffer(target));
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        std::array<std::uint32_t, 16> bits{};
        glReadPixels(0, 0, 2, 2, GL_RGBA, GL_FLOAT, bits.data());
        return bits;
    };
    for (const bool depth_enabled : {false, true}) {
        const auto reference = draw(false, depth_enabled, 4);
        const auto skipped = draw(true, depth_enabled, 3);
        for (std::size_t channel = 0; channel < reference.size(); ++channel) {
            EXPECT_EQ(skipped[channel], channel < 4 ? 0U : reference[channel]);
        }
        EXPECT_EQ(reference[3], std::bit_cast<std::uint32_t>(1.0f));
        glBindFramebuffer(GL_READ_FRAMEBUFFER, RenderProbe::Framebuffer(target));
        std::array<float, 4> copied_depth{};
        glReadPixels(0, 0, 2, 2, GL_DEPTH_COMPONENT, GL_FLOAT, copied_depth.data());
        EXPECT_EQ(copied_depth, depths);
        auto& control = Pass::controls();
        control.enabled = true;
        control.view = Pass::Roughness;
        EXPECT_EQ(draw(true, depth_enabled, 4), reference);
        ASSERT_NE(control.contribution_texture, 0U);
        control.enabled = false;
        ctx.far_world_ladder = true;
        ctx.gbuffer_projection = ReversedZPerspective(glm::radians(60.0f), 1, .1f, 16384);
        ctx.gbuffer_inverse_projection = glm::inverse(ctx.gbuffer_projection);
        const auto ladder_reference = draw(false, depth_enabled, 4);
        EXPECT_EQ(draw(true, depth_enabled, 3), ladder_reference);
        glReadPixels(0, 0, 2, 2, GL_DEPTH_COMPONENT, GL_FLOAT, copied_depth.data());
        EXPECT_EQ(copied_depth, depths);
        {
            const auto off = PerfLeverSwitches::Parse("ladder_sky_skip");
            const PerfLeverProbe::Queries ids{};
            PerfLeverProbe probe(off, ids, [](std::uint32_t) {});
            EXPECT_EQ(draw(true, depth_enabled, 4), ladder_reference);
        }
        ctx.far_world_ladder = false;
        ctx.gbuffer_fbo = {};
        EXPECT_EQ(draw(true, depth_enabled, 4), reference);
        ctx.gbuffer_fbo =
            RenderProbe::Resources::import_target(*ctx.registry, "gbuffer_fbo", source_fbo);
    }
    RenderViewDescription description;
    description.width = description.height = 2;
    description.revision = 1;
    description.near_plane = camera.GetNearPlane();
    description.far_plane = camera.GetFarPlane();
    const auto projection = camera.GetProjectionMatrix(2, 2);
    for (std::size_t index = 0; index < description.projection.size(); ++index) {
        description.projection[index] = projection[static_cast<glm::length_t>(index / 4)]
                                                  [static_cast<glm::length_t>(index % 4)];
    }
    const auto view = RenderView::Validate(description);
    ctx.render_view = &view;
    ctx.static_studio = true;
    ctx.authored_surface = RenderProbe::Texture(ctx, "authored_surface", textures[4]);
    const auto studio_reference = draw(false, false, 4);
    EXPECT_EQ(draw(true, false, 4), studio_reference);
    std::array<float, 4> source_depth{};
    glGetTextureImage(textures[7],
                      0,
                      GL_DEPTH_COMPONENT,
                      GL_FLOAT,
                      static_cast<GLsizei>(sizeof(source_depth)),
                      source_depth.data());
    EXPECT_EQ(source_depth, depths);
    glNamedFramebufferTexture(RenderProbe::Framebuffer(target),
                              GL_COLOR_ATTACHMENT0,
                              RenderProbe::Name(target, target.scene.color),
                              0);
    lighting.reset_shader();
    lighting.destroy_lighting_fbo(registry);
    glDeleteQueries(1, &query);
    glDeleteBuffers(1, &vbo);
    glDeleteVertexArrays(1, &vao);
    glDeleteFramebuffers(1, &source_fbo);
    glDeleteTextures(static_cast<GLsizei>(textures.size()), textures.data());
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
}

TEST(DiagnosticContributions, SurfaceCatalogueLabelsAndWeightBoundariesAreGlFree) {
    auto& control = Pass::controls();
    control = {};
    Pass pass;
    constexpr std::array<const char*, 4> names = {
        "actual-mip", "texel-density", "triplanar-weights", "raw-finite"};
    for (std::size_t index = 0; index < names.size(); ++index) {
        const int mode = Pass::ActualMip + static_cast<int>(index);
        EXPECT_EQ(Pass::identity_mode(names[index]), mode);
        EXPECT_TRUE(DiagnosticContributions::surface_mode(mode));
        EXPECT_FALSE(Pass::contribution_mode(mode));
        EXPECT_FALSE(Pass::supported_contribution(mode));
        EXPECT_FALSE(Pass::contribution_legend(mode).empty());
        control.enabled = true;
        control.view = mode;
        control.refresh = true;
        EXPECT_FALSE(pass.begin_frame(RenderContext{}));
        EXPECT_FALSE(control.refresh);
        EXPECT_EQ(pass.mode(), mode);
        control.enabled = false;
        EXPECT_EQ(pass.mode(), Pass::None);
    }
    EXPECT_NE(Pass::contribution_legend(Pass::ActualMip).find("black=0, white=16"),
              std::string_view::npos);
    EXPECT_NE(Pass::contribution_legend(Pass::TexelDensity).find("texels/pixel"),
              std::string_view::npos);
    EXPECT_NE(Pass::contribution_legend(Pass::RawFinite).find("before"), std::string_view::npos);
    for (const int invalid : {-1, 0, 29, 34, std::numeric_limits<int>::max()}) {
        EXPECT_FALSE(DiagnosticContributions::surface_mode(invalid));
    }
    for (const auto& weights : std::array<std::array<float, 3>, 4>{
             {{1, 0, 0}, {0.25f, 0.5f, 0.25f}, {0.9995f, 0, 0}, {1, 0.0005f, 0}}}) {
        EXPECT_TRUE(DiagnosticContributions::normalized_weights(weights));
    }
    for (const auto& weights :
         std::array<std::array<float, 3>, 7>{{{0, 0, 0},
                                              {1, 1, 1},
                                              {-0.1f, 0.1f, 1},
                                              {1.0001f, 0, 0},
                                              {0.998f, 0, 0},
                                              {std::numeric_limits<float>::quiet_NaN(), 0, 1},
                                              {0, std::numeric_limits<float>::infinity(), 1}}}) {
        EXPECT_FALSE(DiagnosticContributions::normalized_weights(weights));
    }
    control = {};
}

TEST(DiagnosticContributions, SurfaceLodUsesTheProductionSamplerGradientsAndBias) {
    const auto shader = Source("res/shaders/g_buffer.frag");
    for (const auto* contract :
         {"diagnosticFootprint(image, dx * biasScale, dy * biasScale);",
          "textureGrad(image, uvw, dx * biasScale, dy * biasScale)",
          "diagnosticFootprint(s, dFdx(uvw.xy) * exp2(u_lodBias), dFdy(uvw.xy) * exp2(u_lodBias));",
          "vec2 size = vec2(textureSize(image, 0).xy);",
          "float rho = max(length(dx * size), length(dy * size));",
          "float lambda = log2(max(rho, 1e-8));",
          "textureQueryLod(image, projected.zy).x",
          "textureQueryLod(image, projected.xz).x",
          "textureQueryLod(image, projected.xy).x",
          "diagnosticRecordMip(diagnosticTerrainMips[materialId >= 1u && materialId <= 5u ? "
          "int(materialId) : 0]);",
          "diagnosticRecordMip(diagnosticSandMip);",
          "vec3 mips = diagnosticGrainMips[materialId];",
          "if (w.x > 0.0) diagnosticRecordMip(mips.x);",
          "if (w.y > 0.0) diagnosticRecordMip(mips.y);",
          "if (w.z > 0.0) diagnosticRecordMip(mips.z);",
          "diagnosticRecordMip(diagnosticUvMips.x);",
          "diagnosticRecordMip(diagnosticUvMips.z);",
          "diagnosticDensity = max(diagnosticDensity, lambda);"}) {
        EXPECT_NE(shader.find(contract), std::string::npos) << contract;
    }
    EXPECT_LT(shader.find("    diagnosticQueryMips();"), shader.find("            discard;"));
    const auto pass = Source("src/luminumbra_client/rendering/passes/GBufferPass.cpp");
    std::size_t position = 0;
    for (int sibling = 0; sibling < 3; ++sibling) {
        position = pass.find("shader = DebugViewPass::surface_variant(", position);
        ASSERT_NE(position, std::string::npos);
        ++position;
    }
    EXPECT_EQ(pass.find("shader = DebugViewPass::surface_variant(", position), std::string::npos);
}

TEST(DiagnosticContributions, SurfaceWeightsObserveTheProductionResultAndRejectViolations) {
    const auto shader = Source("res/shaders/g_buffer.frag");
    for (const auto* contract :
         {"return w / max(w.x + w.y + w.z, 1e-4);",
          "vec3 weights = triplanar_weights(u_macroRockOverlay == 1 ? surfaceN : worldN);",
          "diagnosticWeights = weights;",
          "any(lessThan(weights, vec3(0.0)))",
          "any(greaterThan(weights, vec3(1.0)))",
          "abs(dot(weights, vec3(1.0)) - 1.0) > 0.001",
          "diagnosticBadWeights && u_surfaceMode == 32"}) {
        EXPECT_NE(shader.find(contract), std::string::npos) << contract;
    }
}

TEST(DiagnosticContributions, SurfaceFiniteChecksPrecedeStorageAndCoverEveryMaterialSampler) {
    const auto shader = Source("res/shaders/g_buffer.frag");
    for (const auto* contract :
         {"diagnosticNonfinite || any(isnan(value)) || any(isinf(value))",
          "diagnosticCheck(textureGrad(image, uvw, dx * biasScale, dy * biasScale));",
          "diagnosticCheck(u_lodBias != 0.0 ? texture(s, uvw, u_lodBias) : texture(s, uvw));",
          "diagnosticCheck(matProps);",
          "diagnosticCheck(texInfo);",
          "diagnosticCheck(rockProps);",
          "diagnosticCheck(rockInfo);",
          "diagnosticCheck(heights);",
          "diagnosticCheck(vec4(albedoScale, albedoTint));",
          "diagnosticCheck(vec4(rockAlbedoScale, rockAlbedoTint));",
          "diagnosticCheck(vec4(bx, 0.0));",
          "diagnosticCheck(vec4(by, 0.0));",
          "diagnosticCheck(vec4(bz, 0.0));",
          "diagnosticCheck(vec4(gPosition, 0.0));",
          "diagnosticCheck(gNormalMaterial);",
          "diagnosticCheck(gAlbedoRoughness);",
          "diagnosticCheck(vec4(gMetallicAO, gMotionVector));",
          "diagnosticCheck(gAuthoredSurface);",
          "if (diagnosticNonfinite) diagnosticValue = vec3(-1.0, 0.0, -1.0);"}) {
        EXPECT_NE(shader.find(contract), std::string::npos) << contract;
    }
    EXPECT_LT(shader.rfind("diagnosticCheck("),
              shader.find("gDiagnosticSurface = vec4(diagnosticValue"));
}

TEST(DiagnosticContributions, EveryFullscreenOverlayDrawIsGuardedByAFillPolygonMode) {
    const auto pass = Source("src/luminumbra_client/rendering/rhi/gl/DebugView.cpp");
    constexpr std::string_view fill = "glPolygonMode(GL_FRONT_AND_BACK, GL_FILL)";
    // Each draw call must follow a fill-mode force inside its own function.
    std::size_t draws = 0;
    for (auto draw = pass.find("glDrawArrays"); draw != std::string::npos;
         draw = pass.find("glDrawArrays", draw + 1)) {
        ++draws;
        const auto function_start = pass.rfind("\n}\n", draw);
        ASSERT_NE(function_start, std::string::npos);
        const auto forced = pass.rfind(fill, draw);
        EXPECT_TRUE(forced != std::string::npos && forced > function_start)
            << "draw at byte " << draw << " is not preceded by a fill-mode force";
    }
    EXPECT_EQ(draws, 2U);
    const auto begin = pass.find("void DebugView::execute(const RenderContext& ctx, int view) {");
    const auto end = pass.find("void DebugView::draw_without_opengl(", begin);
    ASSERT_NE(begin, std::string::npos);
    ASSERT_NE(end, std::string::npos);
    const auto execute = pass.substr(begin, end - begin);
    const auto guard = execute.find("const bool force_fill = identity_view || contribution_view || "
                                    "Pass::replay_mode(view);");
    ASSERT_NE(guard, std::string::npos);
    const auto save = execute.find("glGetIntegerv(GL_POLYGON_MODE", guard);
    const auto force = execute.find(fill, guard);
    const auto submit = execute.find("glDrawArrays", guard);
    const auto restore =
        execute.find("glPolygonMode(GL_FRONT_AND_BACK, static_cast<GLenum>", guard);
    ASSERT_NE(save, std::string::npos);
    ASSERT_NE(restore, std::string::npos);
    EXPECT_LT(save, force);
    EXPECT_LT(force, submit);
    EXPECT_LT(submit, restore);
    // No early return may sit between the force and the restore, and the restore is unconditional
    // over the same predicate as the force.
    EXPECT_EQ(execute.find("return;", force), std::string::npos);
    EXPECT_NE(execute.find("if (force_fill) {\n        glPolygonMode(GL_FRONT_AND_BACK, "
                           "static_cast<GLenum>(polygon_mode[0]));"),
              std::string::npos);
    EXPECT_EQ(execute.find("if (identity_view) {\n        glPolygonMode"), std::string::npos);
    // Inspector storage stays bound for identity and contribution views only.
    EXPECT_NE(execute.find("if (identity_view || contribution_view) {\n        // Both programs"),
              std::string::npos);

    const auto lighting = Source("src/luminumbra_client/rendering/rhi/gl/GraphicsDevice.cpp");
    const auto attachment_begin = lighting.find("class ContributionAttachment {");
    const auto attachment_end = lighting.find("} // namespace", attachment_begin);
    ASSERT_NE(attachment_begin, std::string::npos);
    ASSERT_NE(attachment_end, std::string::npos);
    const auto attachment = lighting.substr(attachment_begin, attachment_end - attachment_begin);
    const auto attach_save = attachment.find("glGetIntegerv(GL_POLYGON_MODE, polygon_.data());");
    const auto attach_force = attachment.find(fill);
    const auto attach_restore =
        attachment.find("glPolygonMode(GL_FRONT_AND_BACK, static_cast<GLenum>(polygon_[0]));");
    ASSERT_NE(attach_save, std::string::npos);
    ASSERT_NE(attach_force, std::string::npos);
    ASSERT_NE(attach_restore, std::string::npos);
    EXPECT_LT(attach_save, attach_force);
    EXPECT_LT(attach_force,
              attachment.find("glFramebufferTexture2D(\n            GL_DRAW_FRAMEBUFFER"));
    EXPECT_LT(attachment.find("void detach() {"), attach_restore);
}

TEST(DiagnosticContributions,
     SurfaceOffGuardPrecedesAllGlWorkAndPreservesSubmissionAndAttachmentContracts) {
    const auto pass = Source("src/luminumbra_client/rendering/rhi/gl/DebugView.cpp");
    const auto begin = pass.find("DebugView::SurfaceFrame::SurfaceFrame(");
    ASSERT_NE(begin, std::string::npos);
    const auto end = pass.find("DebugView::SurfaceFrame::~SurfaceFrame", begin);
    ASSERT_NE(end, std::string::npos);
    const auto body = pass.substr(begin, end - begin);
    EXPECT_LT(body.find("!Pass::geometry_requested()"),
              body.find("std::make_unique<SurfaceState>"));
    EXPECT_LT(body.find("ctx.frozen_replay"), body.find("->attach(ctx, gbuffer)"));
    EXPECT_LT(body.find("GBufferDiagnosticCapture::Current()"),
              body.find("->attach(ctx, gbuffer)"));
    for (const auto* contract : {"std::array<Variant, 6>",
                                 "entry.generation != base->ProgramGeneration()",
                                 "occupied != GL_NONE",
                                 "glDrawBuffers(buffer_count, buffers.data())",
                                 "glColorMaski(6, mask[0]",
                                 "std::uncaught_exceptions() > exceptions_",
                                 "m_surface->view == view",
                                 "m_surface->extent.width == ctx.internal_w()",
                                 "m_surface->extent.height == ctx.internal_h()",
                                 "if (identity_view || contribution_view) {"}) {
        EXPECT_NE(pass.find(contract), std::string::npos) << contract;
    }
    const auto shader = Source("res/shaders/debug_view.frag");
    EXPECT_NE(shader.find("surface.a == texelFetch(gDepth, pixel, 0).r"), std::string::npos);
    EXPECT_NE(shader.find("all(equal(surface.rgb, vec3(-1.0, 0.0, -1.0)))"), std::string::npos);
    EXPECT_NE(shader.find("all(equal(surface.rgb, vec3(-2.0, 0.0, -2.0)))"), std::string::npos);
    for (const auto* texture : {"gPosition",
                                "gNormalMaterial",
                                "gAlbedo",
                                "gDepth",
                                "gRawMaterial",
                                "gRawMotion",
                                "gRawAuthored"}) {
        EXPECT_NE(shader.find(std::string("rawTexelNonfinite(") + texture + ", pixel)"),
                  std::string::npos);
    }
    EXPECT_NE(shader.find("return rawNonfinite(texelFetch(target, pixel, 0));"), std::string::npos);
}

template<typename Draw>
void CheckOverdrawReplay(const Draw& draw,
                         Shader& normal,
                         bool& uv_case,
                         Pass& pass,
                         RenderContext& ctx,
                         const GBuffer& gbuffer,
                         GLuint fbo,
                         GLuint vao,
                         GLuint vbo,
                         GLuint composite,
                         GLuint opaque_depth,
                         const std::array<GLuint, 7>& outputs,
                         const std::array<GLuint, 2>& arrays,
                         const std::array<std::array<float, 4>, 2>& samples,
                         const std::array<float, 9>& triangle,
                         bool wireframe_toggle) {
    auto& control = Pass::controls();
    // The renderer's wireframe toggle must not displace an explicitly selected Overdraw view.
    control.wireframe = wireframe_toggle;
    // N overlapping opaque quads: left half 0, right half N, including both sides
    // of the fixed cap. Every quad lies behind production depth and must still count.
    constexpr std::array<float, 18> quad = {
        0, -1, -0.5f, 1, -1, -0.5f, 1, 1, -0.5f, 0, -1, -0.5f, 1, 1, -0.5f, 0, 1, -0.5f};
    std::array<std::array<std::uint32_t, 256>, 6> production_bytes{};
    for (std::size_t index = 0; index < production_bytes.size(); ++index) {
        glGetTextureImage(outputs[index],
                          0,
                          GL_RGBA,
                          GL_FLOAT,
                          sizeof(production_bytes[index]),
                          production_bytes[index].data());
    }
    control.view = Pass::Overdraw;
    EXPECT_FALSE(pass.begin_frame(ctx)); // Establish the extent before selecting a pixel.
    for (int overlap = 0; overlap <= 17; ++overlap) {
        SCOPED_TRACE(overlap);
        glBindFramebuffer(GL_FRAMEBUFFER, composite);
        glDrawBuffer(GL_COLOR_ATTACHMENT0);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        control.result = "Previous identity result";
        control.inspector_open = false;
        // A request left pending by a flag-only close is dropped by the frame's begin_frame
        // before the replay overlay can consume it.
        control.inspect_requested = true;
        control.x = 4;
        control.y = 0;
        EXPECT_FALSE(pass.begin_frame(ctx));
        EXPECT_FALSE(control.inspect_requested);
        pass.execute(ctx);
        EXPECT_TRUE(control.result.empty());
        EXPECT_FALSE(control.inspect_requested);
        control.inspector_open = true;
        control.x = 4;
        control.y = 0;
        Pass::request_inspection(control);
        ASSERT_TRUE(control.inspect_requested);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glBindVertexArray(vao);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(triangle), triangle.data(), GL_STATIC_DRAW);
        EXPECT_FALSE(pass.begin_frame(ctx));
        EXPECT_TRUE(control.inspect_requested); // Replay must leave the live count for execute.
        GLuint count_texture = 0;
        {
            Pass::SurfaceFrame frame(ctx, gbuffer, true);
            ASSERT_TRUE(frame.ready());
            auto* variant = Pass::surface_variant(&normal, false);
            ASSERT_NE(variant, &normal);
            // Configure the production material path, then discard this setup draw's count.
            draw(*variant, Pass::Overdraw, 0);
            GLint attached = 0;
            glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,
                                                  GL_COLOR_ATTACHMENT6,
                                                  GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME,
                                                  &attached);
            count_texture = static_cast<GLuint>(attached);
            glClearTexImage(count_texture, 0, GL_RGBA, GL_FLOAT, nullptr);
            // Overdraw follows the same production material discard as the wire mask.
            uv_case = true;
            const std::array<float, 4> transparent = {0.4f, 0.5f, 0.6f, 0};
            for (int level = 0; level < 7; ++level) {
                glClearTexImage(arrays[0], level, GL_RGBA, GL_FLOAT, transparent.data());
            }
            variant->setInt("u_alphaTest", 3);
            EXPECT_FLOAT_EQ(draw(*variant, Pass::Overdraw, 0)[6][0], 0);
            variant->setInt("u_alphaTest", 0);
            uv_case = false;
            for (int level = 0; level < 7; ++level) {
                glClearTexImage(arrays[0], level, GL_RGBA, GL_FLOAT, samples[0].data());
            }
            draw(*variant, Pass::Overdraw, 0);
            glClearTexImage(count_texture, 0, GL_RGBA, GL_FLOAT, nullptr);
            glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad.data(), GL_STATIC_DRAW);
            for (int layer = 0; layer < overlap; ++layer) {
                AttributedGl::Submit(glDrawArrays, static_cast<GLenum>(GL_TRIANGLES), 0, 6);
            }
        }
        std::array<std::array<float, 4>, 64> counts{};
        glGetTextureImage(count_texture, 0, GL_RGBA, GL_FLOAT, sizeof(counts), counts.data());
        for (std::size_t index = 0; index < counts.size(); ++index) {
            EXPECT_FLOAT_EQ(counts[index][0], index % 8 < 4 ? 0.0f : static_cast<float>(overlap));
        }
        glBindFramebuffer(GL_FRAMEBUFFER, composite);
        glDrawBuffer(GL_COLOR_ATTACHMENT0);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        pass.execute(ctx);
        EXPECT_EQ(control.result,
                  overlap >= 16 ? "Overdraw count >=16 (saturated); depth test OFF"
                                : "Overdraw count " + std::to_string(overlap) + "; depth test OFF");
        const auto sampled_result = control.result;
        EXPECT_FALSE(control.inspect_requested);
        pass.execute(ctx);
        EXPECT_EQ(control.result, sampled_result); // Remains readable on subsequent UI frames.
        std::array<std::array<float, 4>, 64> display{};
        glReadPixels(0, 0, 8, 8, GL_RGBA, GL_FLOAT, display.data());
        for (std::size_t index = 0; index < display.size(); ++index) {
            if (index % 8 < 4 || overlap == 0) {
                EXPECT_EQ(display[index], (std::array<float, 4>{0, 0, 0, 1}));
            } else if (overlap >= 16) {
                EXPECT_EQ(display[index], (std::array<float, 4>{0, 1, 1, 1}));
            } else {
                EXPECT_NEAR(display[index][0], static_cast<float>(overlap - 1) / 14, 0.00001f);
                EXPECT_NEAR(display[index][1], static_cast<float>(overlap - 1) / 14, 0.00001f);
                EXPECT_NEAR(display[index][2], static_cast<float>(16 - overlap) / 15, 0.00001f);
            }
        }
        for (std::size_t index = 0; index < production_bytes.size(); ++index) {
            std::array<std::uint32_t, 256> retained{};
            glGetTextureImage(
                outputs[index], 0, GL_RGBA, GL_FLOAT, sizeof(retained), retained.data());
            EXPECT_EQ(retained, production_bytes[index]);
        }
        std::array<float, 64> depth_bytes{};
        glGetTextureImage(
            opaque_depth, 0, GL_DEPTH_COMPONENT, GL_FLOAT, sizeof(depth_bytes), depth_bytes.data());
        EXPECT_TRUE(std::all_of(
            depth_bytes.begin(), depth_bytes.end(), [](float value) { return value == 0.5f; }));
    }
    // Refusals never publish a stale selected count, including a completed but unsupported replay.
    for (int refusal = 0; refusal < 4; ++refusal) {
        control.x = refusal == 1 ? -1 : refusal == 2 ? 8 : 4;
        Pass::request_inspection(control);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        EXPECT_FALSE(pass.begin_frame(ctx));
        EXPECT_TRUE(control.inspect_requested);
        if (refusal == 0) {
            Pass::SurfaceFrame frame(ctx, gbuffer, true);
            ASSERT_TRUE(frame.ready());
            Pass::unsupported_surface();
        }
        glBindFramebuffer(GL_FRAMEBUFFER, composite);
        pass.execute(ctx);
        EXPECT_FALSE(control.inspect_requested);
        EXPECT_EQ(control.result,
                  "Overdraw count unavailable (producer, target or selected pixel)");
        for (const auto* producer : {"authored", "impostor", "forward", "sky"}) {
            EXPECT_NE(control.status.find(producer), std::string::npos);
        }
    }
}

template<typename Draw>
void CheckRasterReplays(const Draw& draw,
                        Shader& normal,
                        Shader& instrumented,
                        bool& uv_case,
                        GLuint fbo,
                        GLuint vao,
                        GLuint vbo,
                        const std::array<GLuint, 7>& outputs,
                        const std::array<GLenum, 7>& buffers,
                        const std::array<GLuint, 2>& arrays,
                        const std::array<std::array<float, 4>, 2>& samples,
                        const std::array<float, 9>& triangle) {
    constexpr std::array<std::size_t, 6> channels = {3, 4, 4, 2, 2, 4};
    uv_case = false;
    const auto replay_reference = draw(normal, 0, 0);
    // Exercise the actual surface program through the runtime replay attachment scope.
    // Primary outputs and opaque depth must retain their original bytes.
    Pass pass;
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    pass.init_buffers();
    auto& control = Pass::controls();
    control = {};
    control.enabled = true;
    RenderContext ctx;
    Luminumbra::Rendering::RenderResourceRegistry fixture_resources;
    ctx.registry = &fixture_resources;
    ctx.screen_width = ctx.screen_height = 8;
    GBuffer gbuffer;
    gbuffer.owner = &fixture_resources;
    gbuffer.target = RenderProbe::Resources::import_target(fixture_resources, "debug", fbo);
    glNamedFramebufferTexture(fbo, GL_COLOR_ATTACHMENT6, 0, 0);
    glNamedFramebufferDrawBuffers(fbo, 6, buffers.data());
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    GLuint opaque_depth = 0;
    glCreateTextures(GL_TEXTURE_2D, 1, &opaque_depth);
    glTextureStorage2D(opaque_depth, 1, GL_DEPTH_COMPONENT32F, 8, 8);
    glNamedFramebufferTexture(fbo, GL_DEPTH_ATTACHMENT, opaque_depth, 0);
    glDepthMask(GL_TRUE);
    glClearDepth(0.25);
    glClear(GL_DEPTH_BUFFER_BIT);
    control.view = Pass::Wireframe;
    EXPECT_FALSE(pass.begin_frame(ctx));
    {
        Pass::SurfaceFrame frame(ctx, gbuffer, true);
        ASSERT_TRUE(frame.ready());
        GLint mask_plane = 0;
        glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,
                                              GL_COLOR_ATTACHMENT6,
                                              GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME,
                                              &mask_plane);
        ASSERT_GT(mask_plane, 0);
        GLint format = 0;
        glGetTextureLevelParameteriv(
            static_cast<GLuint>(mask_plane), 0, GL_TEXTURE_INTERNAL_FORMAT, &format);
        EXPECT_EQ(format, GL_RGBA32F);
        // Cutout fragments leave the wire mask empty through the production discard path.
        uv_case = true;
        const std::array<float, 4> transparent = {0.4f, 0.5f, 0.6f, 0};
        for (int level = 0; level < 7; ++level) {
            glClearTexImage(arrays[0], level, GL_RGBA, GL_FLOAT, transparent.data());
        }
        glClearTexImage(static_cast<GLuint>(mask_plane), 0, GL_RGBA, GL_FLOAT, nullptr);
        instrumented.setInt("u_alphaTest", 3);
        EXPECT_FLOAT_EQ(draw(instrumented, Pass::RawFinite, 0)[6][3], 0);
        instrumented.setInt("u_alphaTest", 0);
        uv_case = false;
        for (int level = 0; level < 7; ++level) {
            glClearTexImage(arrays[0], level, GL_RGBA, GL_FLOAT, samples[0].data());
        }
    }
    // A triangle wholly within the viewport has both covered edge pixels and empty interior.
    constexpr std::array<float, 9> outlined = {
        -0.75f, -0.75f, -0.5f, 0.75f, -0.75f, -0.5f, 0, 0.75f, -0.5f};
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(outlined), outlined.data());
    ctx.fullscreen.sampled_depth = RenderProbe::Texture(ctx, "gbuffer_depth", opaque_depth);
    control.view = Pass::Wireframe;
    GLuint composite = 0;
    glCreateFramebuffers(1, &composite);
    glNamedFramebufferTexture(composite, GL_COLOR_ATTACHMENT0, outputs[6], 0);
    for (const double scene_depth : {0.25, 0.5}) {
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glDepthMask(GL_TRUE);
        glClearDepth(scene_depth);
        glClear(GL_DEPTH_BUFFER_BIT);
        EXPECT_FALSE(pass.begin_frame(ctx));
        GLuint mask_texture = 0;
        {
            Pass::SurfaceFrame frame(ctx, gbuffer, true);
            ASSERT_TRUE(frame.ready());
            GLint attached = 0;
            glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,
                                                  GL_COLOR_ATTACHMENT6,
                                                  GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME,
                                                  &attached);
            mask_texture = static_cast<GLuint>(attached);
            draw(instrumented, Pass::RawFinite, 0);
        }
        std::array<std::array<float, 4>, 64> mask{};
        glGetTextureImage(mask_texture, 0, GL_RGBA, GL_FLOAT, sizeof(mask), mask.data());
        int edge_pixels = 0;
        for (const auto& pixel : mask) {
            if (pixel[3] > 0) {
                ++edge_pixels;
                EXPECT_FLOAT_EQ(pixel[3], 0.25f);
            }
        }
        if (scene_depth == 0.25) {
            EXPECT_GT(edge_pixels, 0);
            EXPECT_LT(edge_pixels, 64);
            EXPECT_FLOAT_EQ(mask[3 * 8 + 4][3], 0); // shaded triangle interior stays unoutlined
        } else {
            EXPECT_EQ(edge_pixels, 0);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, composite);
        glDrawBuffer(GL_COLOR_ATTACHMENT0);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        const std::array<float, 4> shaded = {0.2f, 0.3f, 0.4f, 0.7f};
        glClearTexImage(outputs[6], 0, GL_RGBA, GL_FLOAT, shaded.data());
        pass.execute(ctx);
        std::array<std::array<float, 4>, 64> composited{};
        glReadPixels(0, 0, 8, 8, GL_RGBA, GL_FLOAT, composited.data());
        for (std::size_t index = 0; index < mask.size(); ++index) {
            if (mask[index][3] == 0) {
                EXPECT_EQ(composited[index], shaded);
            } else {
                EXPECT_NEAR(composited[index][1], 0.85f + 0.15f * shaded[1], 0.00001f);
                EXPECT_FLOAT_EQ(composited[index][3], shaded[3]);
            }
        }
        std::array<float, 64> retained_depth{};
        glGetTextureImage(opaque_depth,
                          0,
                          GL_DEPTH_COMPONENT,
                          GL_FLOAT,
                          sizeof(retained_depth),
                          retained_depth.data());
        for (const float value : retained_depth) {
            EXPECT_FLOAT_EQ(value, static_cast<float>(scene_depth));
        }
    }
    CheckOverdrawReplay(draw,
                        normal,
                        uv_case,
                        pass,
                        ctx,
                        gbuffer,
                        fbo,
                        vao,
                        vbo,
                        composite,
                        opaque_depth,
                        outputs,
                        arrays,
                        samples,
                        triangle,
                        false);
    CheckOverdrawReplay(draw,
                        normal,
                        uv_case,
                        pass,
                        ctx,
                        gbuffer,
                        fbo,
                        vao,
                        vbo,
                        composite,
                        opaque_depth,
                        outputs,
                        arrays,
                        samples,
                        triangle,
                        true);
    control.wireframe = false;
    // Restore the fixture and verify every production channel survived the wire and count replays.
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    for (std::size_t attachment = 0; attachment < channels.size(); ++attachment) {
        std::array<float, 4> retained{};
        glReadBuffer(buffers[attachment]);
        glReadPixels(4, 4, 1, 1, GL_RGBA, GL_FLOAT, retained.data());
        for (std::size_t channel = 0; channel < channels[attachment]; ++channel) {
            EXPECT_FLOAT_EQ(retained[channel], replay_reference[attachment][channel]);
        }
    }
    pass.destroy_buffers();
    glDeleteFramebuffers(1, &composite);
    glNamedFramebufferTexture(fbo, GL_DEPTH_ATTACHMENT, 0, 0);
    glDeleteTextures(1, &opaque_depth);
    glNamedFramebufferTexture(fbo, GL_COLOR_ATTACHMENT6, outputs[6], 0);
    glNamedFramebufferDrawBuffers(fbo, 7, buffers.data());
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(triangle), triangle.data());
    control = {};
}

TEST_F(DiagnosticContributionsGl,
       SurfaceVariantsUseRealMipWeightsAndRawFiniteInputsWithoutChangingOutputs) {
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "res/shaders";
    const auto fragment = (root / "g_buffer.frag").string();
    for (const auto* stage : {"g_buffer.vert", "instanced_mesh.vert", "skinned_mesh.vert"}) {
        const auto vertex = (root / stage).string();
        Shader legacy(vertex.c_str(), fragment.c_str(), {}, {"LUMIN_DIAG_SURFACE 1"});
        Shader ladder(vertex.c_str(),
                      fragment.c_str(),
                      {},
                      {"LUMIN_DIAG_SURFACE 1", "LUMINUMBRA_FAR_WORLD_LADDER 1"});
        ASSERT_TRUE(legacy.IsValid()) << stage;
        ASSERT_TRUE(ladder.IsValid()) << stage;
    }
    const auto vertex = (root / "g_buffer.vert").string();
    Shader normal(vertex.c_str(), fragment.c_str());
    Shader instrumented(vertex.c_str(), fragment.c_str(), {}, {"LUMIN_DIAG_SURFACE 1"});
    ASSERT_TRUE(normal.IsValid());
    ASSERT_TRUE(instrumented.IsValid());
    const auto normal_program = RenderProbe::Program(normal.handle());
    const auto instrumented_program = RenderProbe::Program(instrumented.handle());
    EXPECT_EQ(glGetUniformLocation(normal_program, "u_surfaceMode"), -1);
    EXPECT_GE(glGetUniformLocation(instrumented_program, "u_surfaceMode"), 0);
    EXPECT_EQ(glGetFragDataLocation(normal_program, "gDiagnosticSurface"), -1);
    EXPECT_EQ(glGetFragDataLocation(instrumented_program, "gDiagnosticSurface"), 6);

    std::array<GLuint, 7> outputs{};
    glCreateTextures(GL_TEXTURE_2D, static_cast<GLsizei>(outputs.size()), outputs.data());
    GLuint fbo = 0;
    glCreateFramebuffers(1, &fbo);
    std::array<GLenum, 7> buffers{};
    for (std::size_t index = 0; index < outputs.size(); ++index) {
        glTextureStorage2D(outputs[index], 1, GL_RGBA32F, 8, 8);
        buffers[index] = GL_COLOR_ATTACHMENT0 + static_cast<GLenum>(index);
        glNamedFramebufferTexture(fbo, buffers[index], outputs[index], 0);
    }
    glNamedFramebufferDrawBuffers(fbo, static_cast<GLsizei>(buffers.size()), buffers.data());
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER),
              static_cast<GLenum>(GL_FRAMEBUFFER_COMPLETE));
    GLuint lut = 0;
    glCreateTextures(GL_TEXTURE_2D, 1, &lut);
    glTextureStorage2D(lut, 1, GL_RGBA32F, 1, 4);
    glTextureParameteri(lut, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTextureParameteri(lut, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    const std::array<std::array<float, 4>, 4> material = {
        {{0.2f, 0.7f, 1, 0}, {0, 0, 1.0f / 64, 1}, {0, 1, 0, 0}, {1, 1, 1, 0}}};
    glTextureSubImage2D(lut, 0, 0, 0, 1, 4, GL_RGBA, GL_FLOAT, material.data());
    std::array<GLuint, 2> arrays{};
    glCreateTextures(GL_TEXTURE_2D_ARRAY, 2, arrays.data());
    constexpr std::array<std::array<float, 4>, 2> samples = {
        {{0.4f, 0.5f, 0.6f, 1}, {0.5f, 0.5f, 1, 1}}};
    for (std::size_t index = 0; index < arrays.size(); ++index) {
        glTextureStorage3D(arrays[index], 7, GL_RGBA32F, 64, 64, 1);
        glTextureParameteri(arrays[index], GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
        glTextureParameteri(arrays[index], GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        for (int level = 0; level < 7; ++level) {
            glClearTexImage(arrays[index], level, GL_RGBA, GL_FLOAT, samples[index].data());
        }
    }
    glBindTextureUnit(0, lut);
    for (GLuint unit = 1; unit <= 6; ++unit) {
        glBindTextureUnit(unit, arrays[unit == 2 || unit == 5 ? 1 : 0]);
    }
    GLuint vao = 0;
    GLuint vbo = 0;
    glGenVertexArrays(1, &vao);
    glGenBuffers(1, &vbo);
    glBindVertexArray(vao);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    constexpr std::array<float, 9> triangle = {-1, -1, -0.5f, 3, -1, -0.5f, -1, 3, -0.5f};
    glBufferData(GL_ARRAY_BUFFER, sizeof(triangle), triangle.data(), GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 0, nullptr);
    glVertexAttrib3f(1, 1, 2, 3);
    glVertexAttribI1ui(2, 1);
    glViewport(0, 0, 8, 8);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glDisable(GL_CULL_FACE);
    bool uv_case = false;
    const auto draw = [&](Shader& shader, int mode, float bias) {
        shader.use();
        shader.setMat4("model", glm::mat4(1));
        shader.setMat4("view", glm::mat4(1));
        shader.setMat4("projection", glm::mat4(1));
        shader.setMat3("normalMatrix", glm::mat3(1));
        shader.setMat3("u_normalViewMatrix", glm::mat3(1));
        shader.setMat4("u_prev_view_proj", glm::mat4(1));
        shader.setVec2("u_inv_screen_size", glm::vec2(1.0f / 8));
        shader.setInt("u_materialLUT", 0);
        shader.setInt("u_terrainTextures", 1);
        shader.setInt("u_terrainNormals", 2);
        shader.setInt("u_skinnedTextures", 3);
        shader.setInt("u_terrainRoughness", 4);
        shader.setInt("u_skinnedAlbedoLayer", uv_case ? 0 : -1);
        shader.setInt("u_skinnedNormalLayer", uv_case ? 0 : -1);
        shader.setInt("u_staticSurfaceLayer", uv_case ? 0 : -1);
        shader.setInt("u_surfaceMode", mode);
        shader.setFloat("u_lodBias", bias);
        AttributedGl::Submit(glDrawArrays, static_cast<GLenum>(GL_TRIANGLES), 0, 3);
        std::array<std::array<float, 4>, 7> values{};
        for (std::size_t index = 0; index < values.size(); ++index) {
            glReadBuffer(buffers[index]);
            glReadPixels(4, 4, 1, 1, GL_RGBA, GL_FLOAT, values[index].data());
        }
        return values;
    };
    const auto reference = draw(normal, 0, 0);
    constexpr std::array<std::size_t, 6> channels = {3, 4, 4, 2, 2, 4};
    for (int mode = Pass::ActualMip; mode <= Pass::RawFinite; ++mode) {
        const auto result = draw(instrumented, mode, 0);
        for (std::size_t attachment = 0; attachment < channels.size(); ++attachment) {
            for (std::size_t channel = 0; channel < channels[attachment]; ++channel) {
                EXPECT_FLOAT_EQ(result[attachment][channel], reference[attachment][channel]);
            }
        }
        EXPECT_FLOAT_EQ(result[6][3], 0.25f);
        if (mode == Pass::ActualMip || mode == Pass::TexelDensity) {
            EXPECT_NEAR(result[6][0], 4.0f, 0.00001f);
            EXPECT_NEAR(draw(instrumented, mode, 1)[6][0], 5.0f, 0.00001f);
            // Clamping changes selected mip, while density retains the true footprint.
            EXPECT_NEAR(draw(instrumented, mode, 8)[6][0],
                        mode == Pass::ActualMip ? 6.0f : 12.0f,
                        0.00001f);
        } else if (mode == Pass::TriplanarWeights) {
            EXPECT_NEAR(result[6][0], 1.0f / 98, 0.00001f);
            EXPECT_NEAR(result[6][1], 16.0f / 98, 0.00001f);
            EXPECT_NEAR(result[6][2], 81.0f / 98, 0.00001f);
            EXPECT_TRUE(DiagnosticContributions::normalized_weights(
                {result[6][0], result[6][1], result[6][2]}));
        } else {
            EXPECT_EQ(result[6], (std::array<float, 4>{0, 0, 0, 0.25f}));
        }
    }
    // The terrain vertex fixture has constant mesh UVs: all UV material arrays magnify at mip 0.
    uv_case = true;
    EXPECT_FLOAT_EQ(draw(instrumented, Pass::ActualMip, 0)[6][0], 0.0f);
    EXPECT_NEAR(draw(instrumented, Pass::TexelDensity, 0)[6][0], std::log2(1e-8f), 0.00001f);
    EXPECT_EQ(draw(instrumented, Pass::RawFinite, 0)[6], (std::array<float, 4>{0, 0, 0, 0.25f}));
    CheckRasterReplays(draw,
                       normal,
                       instrumented,
                       uv_case,
                       fbo,
                       vao,
                       vbo,
                       outputs,
                       buffers,
                       arrays,
                       samples,
                       triangle);
    for (const float invalid :
         {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity()}) {
        auto corrupt = material;
        // This raw LUT channel is otherwise hidden by the material path's clamp/encoding.
        corrupt[3][0] = invalid;
        glTextureSubImage2D(lut, 0, 0, 0, 1, 4, GL_RGBA, GL_FLOAT, corrupt.data());
        EXPECT_EQ(draw(instrumented, Pass::RawFinite, 0)[6],
                  (std::array<float, 4>{-1, 0, -1, 0.25f}));
    }
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    glDeleteBuffers(1, &vbo);
    glDeleteVertexArrays(1, &vao);
    glDeleteTextures(2, arrays.data());
    glDeleteTextures(1, &lut);
    glDeleteTextures(static_cast<GLsizei>(outputs.size()), outputs.data());
    glDeleteFramebuffers(1, &fbo);
}

TEST_F(DiagnosticContributionsGl,
       SurfaceScopeRestoresAttachmentsAndRefusesCollisionsReplayAndIdentityOwnership) {
    Pass pass;
    auto& control = Pass::controls();
    control = {};
    control.enabled = true;
    control.view = Pass::RawFinite;
    RenderContext ctx;
    ctx.screen_width = ctx.screen_height = 8;
    Luminumbra::Rendering::RenderResourceRegistry fixture_resources;
    EXPECT_FALSE(pass.begin_frame(ctx));
    GBuffer gbuffer;
    gbuffer.owner = &fixture_resources;
    GLuint debug_framebuffer = 0;
    glGenFramebuffers(1, &debug_framebuffer);
    gbuffer.target =
        RenderProbe::Resources::import_target(fixture_resources, "debug", debug_framebuffer);
    GLuint color = 0;
    glCreateTextures(GL_TEXTURE_2D, 1, &color);
    glTextureStorage2D(color, 1, GL_RGBA32F, 8, 8);
    glBindFramebuffer(GL_FRAMEBUFFER, RenderProbe::Framebuffer(gbuffer));
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
    glDrawBuffer(GL_COLOR_ATTACHMENT0);
    glColorMaski(6, GL_FALSE, GL_TRUE, GL_FALSE, GL_TRUE);
    glEnablei(GL_BLEND, 6);
    const auto attachment = [&] {
        GLint value = GL_NONE;
        glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,
                                              GL_COLOR_ATTACHMENT6,
                                              GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE,
                                              &value);
        return value;
    };
    {
        Pass::SurfaceFrame frame(ctx, gbuffer);
        EXPECT_EQ(attachment(), GL_TEXTURE);
        EXPECT_EQ(glIsEnabledi(GL_BLEND, 6), GL_FALSE);
        std::array<GLboolean, 4> mask{};
        glGetBooleani_v(GL_COLOR_WRITEMASK, 6, mask.data());
        EXPECT_EQ(mask, (std::array<GLboolean, 4>{GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE}));
        {
            Pass::SurfaceFrame nested(ctx, gbuffer);
            EXPECT_EQ(attachment(), GL_TEXTURE);
        }
        EXPECT_EQ(attachment(), GL_TEXTURE);
        Pass::unsupported_surface();
    }
    EXPECT_EQ(attachment(), GL_NONE);
    EXPECT_EQ(glIsEnabledi(GL_BLEND, 6), GL_TRUE);
    std::array<GLboolean, 4> mask{};
    glGetBooleani_v(GL_COLOR_WRITEMASK, 6, mask.data());
    EXPECT_EQ(mask, (std::array<GLboolean, 4>{GL_FALSE, GL_TRUE, GL_FALSE, GL_TRUE}));
    GLint buffer = -1;
    glGetIntegerv(GL_DRAW_BUFFER6, &buffer);
    EXPECT_EQ(buffer, GL_NONE);
    for (const int refusal : {0, 1, 2, 3, 4}) {
        SCOPED_TRACE(refusal);
        control.enabled = refusal != 0;
        ctx.frozen_replay = refusal == 1;
        ctx.screen_width = refusal == 2 ? 0U : 8U;
        if (refusal == 3) {
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT6, GL_TEXTURE_2D, color, 0);
        }
        DiagnosticDrawTable table;
        std::unique_ptr<GBufferDiagnosticCapture> capture;
        if (refusal == 4) {
            capture = std::make_unique<GBufferDiagnosticCapture>(table);
        }
        {
            Pass::SurfaceFrame frame(ctx, gbuffer);
            EXPECT_EQ(attachment(), refusal == 3 ? GL_TEXTURE : GL_NONE);
        }
        if (refusal == 3) {
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT6, GL_TEXTURE_2D, 0, 0);
        }
    }
    control.enabled = true;
    ctx.screen_width = 8;
    try {
        Pass::SurfaceFrame frame(ctx, gbuffer);
        ASSERT_EQ(attachment(), GL_TEXTURE);
        throw std::runtime_error("surface scope exit");
    } catch (const std::runtime_error&) {
        EXPECT_EQ(attachment(), GL_NONE);
    }
    pass.reset_shader();
    glDeleteFramebuffers(1, &debug_framebuffer);
    glDeleteTextures(1, &color);
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
}

TEST_F(DiagnosticContributionsGl, SurfaceOverlayHasDisjointSentinelsAndRejectsHiddenPixels) {
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "res/shaders";
    const auto vertex = (root / "fullscreen_tri.vert").string();
    const auto fragment = (root / "debug_view.frag").string();
    Shader shader(vertex.c_str(), fragment.c_str(), {}, {"LUMIN_DIAG_VIEWS 1"});
    ASSERT_TRUE(shader.IsValid());
    std::array<GLuint, 4> textures{};
    glCreateTextures(GL_TEXTURE_2D, 4, textures.data());
    for (const GLuint texture : textures) {
        glTextureStorage2D(texture, 1, GL_RGBA32F, 1, 1);
        glClearTexImage(texture, 0, GL_RGBA, GL_FLOAT, nullptr);
        glTextureParameteri(texture, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTextureParameteri(texture, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    }
    const std::array<float, 4> depth = {0.5f, 0, 0, 0};
    glTextureSubImage2D(textures[1], 0, 0, 0, 1, 1, GL_RGBA, GL_FLOAT, depth.data());
    GLuint fbo = 0;
    glCreateFramebuffers(1, &fbo);
    glNamedFramebufferTexture(fbo, GL_COLOR_ATTACHMENT0, textures[0], 0);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glDrawBuffer(GL_COLOR_ATTACHMENT0);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    GLuint vao = 0;
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glViewport(0, 0, 1, 1);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glBindTextureUnit(3, textures[1]);
    glBindTextureUnit(6, textures[2]);
    glBindTextureUnit(7, textures[3]);
    shader.use();
    shader.setInt("gDepth", 3);
    shader.setInt("gIdentity", 4);
    shader.setInt("gDrawMetadata", 5);
    shader.setInt("u_contributionReady", 1);
    shader.setInt("u_rawMaterialReady", 1);
    const auto draw = [&](int mode, const std::array<float, 4>& input) {
        shader.setInt("u_mode", mode);
        glTextureSubImage2D(textures[2], 0, 0, 0, 1, 1, GL_RGBA, GL_FLOAT, input.data());
        AttributedGl::Submit(glDrawArrays, static_cast<GLenum>(GL_TRIANGLES), 0, 3);
        std::array<float, 4> pixel{};
        glReadPixels(0, 0, 1, 1, GL_RGBA, GL_FLOAT, pixel.data());
        return pixel;
    };
    EXPECT_EQ(draw(Pass::ActualMip, {4, 4, 4, 0.5f}),
              (std::array<float, 4>{0.25f, 0.25f, 0.25f, 1}));
    EXPECT_EQ(draw(Pass::TexelDensity, {0, 0, 0, 0.5f}),
              (std::array<float, 4>{0.5f, 0.5f, 0.5f, 1}));
    // Valid magnification footprints at -1/-2 octaves must never collide with sentinels.
    EXPECT_EQ(draw(Pass::TexelDensity, {-1, -1, -1, 0.5f}),
              (std::array<float, 4>{0.4375f, 0.4375f, 0.4375f, 1}));
    EXPECT_EQ(draw(Pass::TexelDensity, {-2, -2, -2, 0.5f}),
              (std::array<float, 4>{0.375f, 0.375f, 0.375f, 1}));
    EXPECT_EQ(draw(Pass::TriplanarWeights, {0.25f, 0.5f, 0.25f, 0.5f}),
              (std::array<float, 4>{0.25f, 0.5f, 0.25f, 1}));
    EXPECT_EQ(draw(Pass::TriplanarWeights, {-2, 0, -2, 0.5f}), (std::array<float, 4>{1, 1, 0, 1}));
    EXPECT_EQ(draw(Pass::RawFinite, {-1, 0, -1, 0.5f}), (std::array<float, 4>{1, 0, 1, 1}));
    EXPECT_EQ(draw(Pass::RawFinite, {0, 0, 0, 0.5f}), (std::array<float, 4>{0, 0, 0, 1}));
    const std::array<float, 4> hatch = {1, 0, 1, 1};
    EXPECT_EQ(draw(Pass::ActualMip, {4, 4, 4, 0.25f}), hatch);
    EXPECT_EQ(draw(Pass::ActualMip, {4, 4, 4, 0}), hatch);
    for (const float invalid :
         {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity()}) {
        const std::array<float, 4> stored = {0, invalid, 0, 0};
        glTextureSubImage2D(textures[3], 0, 0, 0, 1, 1, GL_RGBA, GL_FLOAT, stored.data());
        EXPECT_EQ(draw(Pass::RawFinite, {0, 0, 0, 0.5f}), (std::array<float, 4>{1, 0, 1, 1}));
    }
    EXPECT_EQ(draw(Pass::ShadowCascade, {-3, -3, -3, 1}), (std::array<float, 4>{1, 1, 1, 1}));
    EXPECT_EQ(draw(Pass::ShadowCascade, {-1, -1, -1, 1}), (std::array<float, 4>{1, 0.4f, 0, 1}));
    EXPECT_EQ(draw(Pass::ShadowCascade, {-2, -2, -2, 1}), hatch);
    EXPECT_EQ(draw(Pass::ShadowFootprint, {0.25f, 0.75f, 0, 1}),
              (std::array<float, 4>{0.25f, 0.75f, 0.5f, 1}));
    EXPECT_EQ(draw(Pass::Wireframe, {1, 1, 1, 0.5f}),
              (std::array<float, 4>{0.05f, 1, 0.2f, 0.85f}));
    EXPECT_EQ(draw(Pass::Wireframe, {1, 1, 1, 0.25f}), (std::array<float, 4>{0, 0, 0, 0}));
    EXPECT_EQ(draw(Pass::Wireframe, {0, 0, 0, 0}), (std::array<float, 4>{0, 0, 0, 0}));
    shader.setInt("u_contributionReady", 0);
    EXPECT_EQ(draw(Pass::Wireframe, {0, 0, 0, 0}), hatch);
    EXPECT_EQ(draw(Pass::ActualMip, {4, 4, 4, 0.5f}), hatch);
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    glDeleteVertexArrays(1, &vao);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(4, textures.data());
}

TEST(DiagnosticContributions, CascadeAndReplayContractsUseProductionInputsAndBoundedStorage) {
    const auto lighting = Source("res/shaders/lighting_pass.frag");
    const auto selector = lighting.find("float CalculateShadow(");
    const auto projection = lighting.find("vec4 fragPosLightSpace =", selector);
    const auto observation =
        lighting.find("diagnosticCascade = vec3(float(cascadeIndex), projCoords.xy);", selector);
    ASSERT_NE(selector, std::string::npos);
    EXPECT_LT(projection, observation);
    EXPECT_LT(observation, lighting.find("// 3. PCF", selector));
    EXPECT_NE(
        lighting.find("diagnosticShadowUv = vec3(projCoords.xy, log2(max(footprint, 1e-8)));"),
        std::string::npos);
    EXPECT_NE(lighting.find("diagnosticCascade = vec3(insideAny ? -1.0 : -3.0);"),
              std::string::npos);
    const auto implementation = Source("src/luminumbra_client/rendering/rhi/gl/DebugView.cpp");
    EXPECT_NE(implementation.find("view == Wireframe ? RawFinite : view"), std::string::npos);
    EXPECT_NE(implementation.find("outputs.fill(GL_NONE)"), std::string::npos);
    EXPECT_NE(implementation.find("glDepthMask(GL_FALSE);"), std::string::npos);
    EXPECT_NE(implementation.find("glDepthFunc(GL_GEQUAL);"), std::string::npos);
    EXPECT_NE(implementation.find("replay_guard.reset();"), std::string::npos);
    const auto overlay = Source("res/shaders/debug_view.frag");
    EXPECT_NE(overlay.find("replay.a >= texelFetch(gDepth, pixel, 0).r"), std::string::npos);
    EXPECT_NE(Pass::contribution_legend(Pass::Wireframe).find("GEQUAL"), std::string_view::npos);
    const auto pipeline = Source("src/luminumbra_client/rendering/RenderPipeline.cpp");
    EXPECT_NE(pipeline.find("DebugViewPass::controls().wireframe = m_frame_prepared.wireframe;"),
              std::string::npos);
    EXPECT_EQ(pipeline.find("glPolygonMode(GL_FRONT_AND_BACK, GL_LINE)"), std::string::npos);
}

TEST(DiagnosticContributions, OverdrawCatalogueCountsFragmentsWithAnExplicitDepthPolicy) {
    EXPECT_EQ(Pass::identity_mode("overdraw"), 37);
    EXPECT_TRUE(Pass::replay_mode(Pass::Overdraw));
    EXPECT_FALSE(Pass::replay_mode(38));
    const auto legend = Pass::contribution_legend(Pass::Overdraw);
    for (const auto* label : {"depth test OFF",
                              "0=black",
                              "1..15",
                              ">=16=cyan",
                              "authored",
                              "impostor",
                              "forward",
                              "sky"}) {
        EXPECT_NE(legend.find(label), std::string_view::npos);
    }
    const auto fragment = Source("res/shaders/g_buffer.frag");
    EXPECT_NE(
        fragment.find("if (u_surfaceMode == 37) gDiagnosticSurface = vec4(1.0, 0.0, 0.0, 0.0);"),
        std::string::npos);
}

TEST(DiagnosticContributions, ReplayAndExistingWireframeToggleAreOptInWithoutGlWorkOff) {
    Pass pass;
    auto& control = Pass::controls();
    control = {};
    EXPECT_FALSE(Pass::geometry_requested());
    EXPECT_FALSE(Pass::replaying());
    Pass::replay_depth_policy(); // disabled path needs no loader/context
    for (const int mode :
         {Pass::ShadowCascade, Pass::ShadowFootprint, Pass::Wireframe, Pass::Overdraw}) {
        control.view = mode;
        EXPECT_EQ(pass.mode(), Pass::None);
        pass.execute(RenderContext{});
        control.enabled = control.refresh = true;
        EXPECT_FALSE(pass.begin_frame(RenderContext{}));
        EXPECT_FALSE(control.refresh);
        EXPECT_EQ(pass.mode(), mode);
        control.enabled = false;
    }
    control.wireframe = true;
    EXPECT_EQ(pass.mode(), Pass::Wireframe);
    EXPECT_EQ(Pass::geometry_view(), Pass::Wireframe);
    EXPECT_TRUE(Pass::geometry_requested());
    control = {};
}

TEST(DiagnosticContributions, SelectedOverdrawTakesPrecedenceOverTheWireframeToggle) {
    Pass pass;
    auto& control = Pass::controls();
    control = {};
    control.enabled = true;
    control.wireframe = true;
    control.view = Pass::Overdraw;
    // The explicit Overdraw choice wins, so the replay and the overlay agree on the view.
    EXPECT_EQ(Pass::geometry_view(), Pass::Overdraw);
    EXPECT_EQ(pass.mode(), Pass::Overdraw);
    EXPECT_TRUE(Pass::geometry_requested());
    EXPECT_TRUE(Pass::replay_mode(Pass::geometry_view()));
    // Every other combination keeps the toggle's wireframe replay.
    for (const int view : {Pass::None, Pass::DrawId, Pass::ShadowCascade, Pass::Wireframe}) {
        SCOPED_TRACE(view);
        control.view = view;
        EXPECT_EQ(Pass::geometry_view(), Pass::Wireframe);
        EXPECT_EQ(pass.mode(), Pass::Wireframe);
    }
    // A stale Overdraw selection with diagnostics disabled does not override the toggle.
    control.view = Pass::Overdraw;
    control.enabled = false;
    EXPECT_EQ(Pass::geometry_view(), Pass::Wireframe);
    EXPECT_EQ(pass.mode(), Pass::Wireframe);
    // Without the toggle the selection is unchanged.
    control.enabled = true;
    control.wireframe = false;
    EXPECT_EQ(Pass::geometry_view(), Pass::Overdraw);
    EXPECT_EQ(pass.mode(), Pass::Overdraw);
    control = {};
}

TEST_F(DiagnosticContributionsGl, ReplayRestoresRasterBlendBindingsAndAttachmentsOnEveryExit) {
    Pass pass;
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    pass.init_buffers();
    auto& control = Pass::controls();
    control = {};
    Luminumbra::Rendering::RenderResourceRegistry fixture_resources;
    control.enabled = true;
    GBuffer gbuffer;
    gbuffer.owner = &fixture_resources;
    GLuint debug_framebuffer = 0;
    glCreateFramebuffers(1, &debug_framebuffer);
    gbuffer.target =
        RenderProbe::Resources::import_target(fixture_resources, "debug", debug_framebuffer);
    GLuint color = 0;
    glCreateTextures(GL_TEXTURE_2D, 1, &color);
    glTextureStorage2D(color, 1, GL_RGBA32F, 8, 8);
    glNamedFramebufferTexture(RenderProbe::Framebuffer(gbuffer), GL_COLOR_ATTACHMENT0, color, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, RenderProbe::Framebuffer(gbuffer));
    glDrawBuffer(GL_COLOR_ATTACHMENT0);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    RenderContext ctx;
    ctx.registry = &fixture_resources;
    ctx.screen_width = ctx.screen_height = 8;
    glViewport(0, 0, 8, 8);
    GLuint vao = 0;
    glGenVertexArrays(1, &vao);
    const auto snapshot = [] {
        std::vector<GLint64> values;
        GLint bound_texture = 0;
        GLint active_texture = 0;
        glGetIntegerv(GL_ACTIVE_TEXTURE, &active_texture);
        glActiveTexture(GL_TEXTURE0);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound_texture);
        glActiveTexture(static_cast<GLenum>(active_texture));
        values.push_back(bound_texture);
        for (const GLenum name : std::array<GLenum, 10>{GL_DRAW_FRAMEBUFFER_BINDING,
                                                        GL_READ_FRAMEBUFFER_BINDING,
                                                        GL_CURRENT_PROGRAM,
                                                        GL_VERTEX_ARRAY_BINDING,
                                                        GL_ACTIVE_TEXTURE,
                                                        GL_ARRAY_BUFFER_BINDING,
                                                        GL_DRAW_INDIRECT_BUFFER_BINDING,
                                                        GL_SHADER_STORAGE_BUFFER_BINDING,
                                                        GL_DEPTH_FUNC,
                                                        GL_CULL_FACE_MODE}) {
            GLint value = 0;
            glGetIntegerv(name, &value);
            values.push_back(value);
        }
        std::array<GLint, 2> polygon{};
        glGetIntegerv(GL_POLYGON_MODE, polygon.data());
        values.insert(values.end(), polygon.begin(), polygon.end());
        GLboolean depth_mask = GL_FALSE;
        glGetBooleanv(GL_DEPTH_WRITEMASK, &depth_mask);
        values.push_back(depth_mask);
        GLfloat width = 0;
        glGetFloatv(GL_LINE_WIDTH, &width);
        values.push_back(static_cast<GLint64>(width * 1024));
        for (const GLenum capability : std::array<GLenum, 5>{GL_DEPTH_TEST,
                                                             GL_CULL_FACE,
                                                             GL_DITHER,
                                                             GL_POLYGON_OFFSET_FILL,
                                                             GL_POLYGON_OFFSET_LINE}) {
            values.push_back(glIsEnabled(capability));
        }
        for (GLuint index = 0; index < 7; ++index) {
            GLint buffer = 0;
            glGetIntegerv(GL_DRAW_BUFFER0 + index, &buffer);
            values.push_back(buffer);
            values.push_back(glIsEnabledi(GL_BLEND, index));
            std::array<GLboolean, 4> mask{};
            glGetBooleani_v(GL_COLOR_WRITEMASK, index, mask.data());
            values.insert(values.end(), mask.begin(), mask.end());
            for (const GLenum parameter : std::array<GLenum, 6>{GL_BLEND_SRC_RGB,
                                                                GL_BLEND_DST_RGB,
                                                                GL_BLEND_SRC_ALPHA,
                                                                GL_BLEND_DST_ALPHA,
                                                                GL_BLEND_EQUATION_RGB,
                                                                GL_BLEND_EQUATION_ALPHA}) {
                GLint value = 0;
                glGetIntegeri_v(parameter, index, &value);
                values.push_back(value);
            }
        }
        GLint attachment = 0;
        glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,
                                              GL_COLOR_ATTACHMENT6,
                                              GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME,
                                              &attachment);
        values.push_back(attachment);
        return values;
    };
    GLuint previous_plane = 0;
    for (const int replay_mode : {Pass::Wireframe, Pass::Overdraw}) {
        control.enabled = true;
        ctx.frozen_replay = false;
        ctx.screen_width = 8;
        control.view = replay_mode;
        for (const bool exceptional : {false, true}) {
            EXPECT_FALSE(pass.begin_frame(ctx));
            glPolygonMode(GL_FRONT_AND_BACK, GL_POINT);
            glDisable(GL_DEPTH_TEST);
            glDepthFunc(GL_LESS);
            glDepthMask(GL_TRUE);
            glEnable(GL_DITHER);
            glEnablei(GL_BLEND, 6);
            glBlendFuncSeparatei(6, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA, GL_ONE, GL_ZERO);
            glBlendEquationSeparatei(6, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT);
            glColorMaski(6, GL_FALSE, GL_TRUE, GL_FALSE, GL_TRUE);
            glBindTextureUnit(0, previous_plane);
            const auto before = snapshot();
            try {
                Pass::SurfaceFrame frame(ctx, gbuffer, true);
                ASSERT_TRUE(frame.ready());
                GLint plane = 0;
                glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,
                                                      GL_COLOR_ATTACHMENT6,
                                                      GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME,
                                                      &plane);
                previous_plane = static_cast<GLuint>(plane);
                EXPECT_TRUE(Pass::replaying());
                EXPECT_EQ(glIsEnabled(GL_DEPTH_TEST),
                          replay_mode == Pass::Overdraw ? GL_FALSE : GL_TRUE);
                GLint depth = 0;
                glGetIntegerv(GL_DEPTH_FUNC, &depth);
                EXPECT_EQ(depth, replay_mode == Pass::Overdraw ? GL_LESS : GL_GEQUAL);
                GLboolean mask = GL_TRUE;
                glGetBooleanv(GL_DEPTH_WRITEMASK, &mask);
                EXPECT_EQ(mask, GL_FALSE);
                glBindVertexArray(vao);
                glActiveTexture(GL_TEXTURE9);
                glDisable(GL_CULL_FACE);
                // Simulate the ladder's state installation and exercise its pre-draw repair.
                glEnable(GL_DEPTH_TEST);
                glDepthFunc(GL_GREATER);
                glDepthMask(GL_TRUE);
                Pass::replay_depth_policy();
                glGetBooleanv(GL_DEPTH_WRITEMASK, &mask);
                EXPECT_EQ(mask, GL_FALSE);
                EXPECT_EQ(glIsEnabled(GL_DEPTH_TEST),
                          replay_mode == Pass::Overdraw ? GL_FALSE : GL_TRUE);
                if (exceptional) {
                    throw std::runtime_error("replay exit");
                }
            } catch (const std::runtime_error&) {
                EXPECT_TRUE(exceptional);
            }
            EXPECT_FALSE(Pass::replaying());
            EXPECT_EQ(snapshot(), before);
            const auto overlay_before = snapshot();
            ctx.fullscreen.sampled_depth =
                RenderProbe::Texture(ctx, "gbuffer_depth", previous_plane);
            pass.execute(ctx);
            EXPECT_EQ(snapshot(), overlay_before);
        }
        // Every refusal preserves state: disabled, frozen, invalid extent, collision, identity
        // owner.
        glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
        for (int refusal = 0; refusal < 5; ++refusal) {
            control.view = replay_mode;
            control.enabled = refusal != 0;
            ctx.frozen_replay = refusal == 1;
            ctx.screen_width = refusal == 2 ? 0U : 8U;
            if (refusal == 3) {
                glNamedFramebufferTexture(
                    RenderProbe::Framebuffer(gbuffer), GL_COLOR_ATTACHMENT6, color, 0);
            }
            DiagnosticDrawTable table;
            std::unique_ptr<GBufferDiagnosticCapture> capture;
            if (refusal == 4) {
                capture = std::make_unique<GBufferDiagnosticCapture>(table);
            }
            const auto before = snapshot();
            {
                Pass::SurfaceFrame frame(ctx, gbuffer, true);
                EXPECT_FALSE(frame.ready());
            }
            EXPECT_EQ(snapshot(), before);
            if (refusal == 3) {
                glNamedFramebufferTexture(
                    RenderProbe::Framebuffer(gbuffer), GL_COLOR_ATTACHMENT6, 0, 0);
            }
        }
    }
    control.enabled = control.wireframe = false;
    const auto off_state = snapshot();
    pass.execute(ctx);
    {
        Pass::SurfaceFrame off(ctx, gbuffer, true);
        EXPECT_FALSE(off.ready());
    }
    EXPECT_EQ(snapshot(), off_state);
    EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
    pass.reset_shader();
    pass.destroy_buffers();
    glDeleteVertexArrays(1, &vao);
    glDeleteTextures(1, &color);
    glDeleteFramebuffers(1, &debug_framebuffer);
}

TEST(RhiMigration, DebugSurfaceAndViews) {
    using Luminumbra::TestSupport::DiagnosticScene;
    using Luminumbra::TestSupport::ScopedTempFile;
    luminumbra_shieldrt::HiddenGlContext context("Debug surface replay");
    ASSERT_TRUE(context.ready()) << context.error();
    DiagnosticScene scene;
    ASSERT_TRUE(scene.shader->IsValid());
    RenderResourceRegistry resources;
    GBuffer gb;
    CreateGBufferTargets(gb, resources, 8, 8);
    ASSERT_NE(RenderProbe::Framebuffer(gb), 0u);
    RenderContext ctx;
    ctx.registry = &resources;
    ctx.internal_width = ctx.internal_height = 8;
    ctx.screen_width = ctx.screen_height = 16;
    ctx.gbuffer_position = gb.position();
    ctx.gbuffer_normal = gb.normal();
    ctx.gbuffer_albedo = gb.albedo();
    ctx.fullscreen.sampled_depth = gb.depth();
    ctx.motion_vectors = gb.motion();
    auto& control = Pass::controls();
    control = {};
    Pass pass;
    pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
    pass.init_buffers();
    scene.draw(RenderProbe::Framebuffer(gb), 8, 8, *scene.shader);

    using Color = std::array<float, 4>;
    GLuint target = 0, output = 0, query = 0;
    glCreateFramebuffers(1, &target);
    glCreateTextures(GL_TEXTURE_2D, 1, &output);
    glTextureStorage2D(output, 1, GL_RGBA32F, 8, 8);
    glNamedFramebufferTexture(target, GL_COLOR_ATTACHMENT0, output, 0);
    ASSERT_EQ(glCheckNamedFramebufferStatus(target, GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
    glGenQueries(1, &query);
    const auto display = [&](const std::string& label) {
        glBindFramebuffer(GL_FRAMEBUFFER, target);
        glClearTexImage(output, 0, GL_RGBA, GL_FLOAT, nullptr);
        glBeginQuery(GL_PRIMITIVES_GENERATED, query);
        pass.execute(ctx);
        glEndQuery(GL_PRIMITIVES_GENERATED);
        GLuint primitives = 0;
        glGetQueryObjectuiv(query, GL_QUERY_RESULT, &primitives);
        EXPECT_EQ(primitives, pass.mode() == Pass::None ? 0u : 1u);
        scene.draws += primitives;
        std::array<Color, 64> pixels{};
        glGetTextureImage(output, 0, GL_RGBA, GL_FLOAT, sizeof(pixels), pixels.data());
        scene.capture.plane(
            label, 8, 8, "RGBA32F", 8 * sizeof(Color), std::as_bytes(std::span(pixels)));
        return pixels;
    };
    EXPECT_EQ(display("off"), (std::array<Color, 64>{}));
    pass.set_mode(Pass::Albedo);
    const auto albedo = display("albedo");
    glActiveTexture(GL_TEXTURE2);
    EXPECT_EQ(static_cast<GLuint>(DiagnosticScene::state(GL_TEXTURE_BINDING_2D)),
              RenderProbe::Name(gb, gb.albedo()));
    for (std::size_t i = 0; i < albedo.size(); ++i) {
        EXPECT_NEAR(albedo[i][0], static_cast<float>(i % 8) / 32, 0.002f);
        EXPECT_NEAR(albedo[i][1], static_cast<float>(i / 8) / 16, 0.002f);
        EXPECT_EQ(albedo[i][2], 1.0f);
        EXPECT_EQ(albedo[i][3], 1.0f);
    }
    control.enabled = true;
    control.view = control.contribution_view = Pass::Roughness;
    control.contribution_size = {8, 8};
    const auto hatch = display("missing");
    EXPECT_EQ(hatch.front(), (Color{1, 0, 1, 1}));
    EXPECT_EQ(hatch[6], (Color{0.15f, 0, 0.15f, 1}));
    const Color term{0.25f, 0.5f, 0.75f, 1};
    GLuint contribution = 0;
    glCreateTextures(GL_TEXTURE_2D, 1, &contribution);
    glTextureStorage2D(contribution, 1, GL_RGBA16F, 8, 8);
    glClearTexImage(contribution, 0, GL_RGBA, GL_FLOAT, term.data());
    control.contribution_texture = contribution;
    for (const auto& pixel : display("roughness"))
        EXPECT_EQ(pixel, term);
    EXPECT_TRUE(control.status.starts_with(Pass::contribution_legend(Pass::Roughness)));

    // Seed a matching depth and one nonfinite motion texel in the raw inspection path.
    const float depth = 0.5f;
    glClearTexImage(RenderProbe::DepthImage(gb), 0, GL_DEPTH_COMPONENT, GL_FLOAT, &depth);
    glClearTexImage(RenderProbe::Name(gb, gb.motion()), 0, GL_RG, GL_FLOAT, nullptr);
    const std::array<float, 2> overflow{0, std::numeric_limits<float>::infinity()};
    glTextureSubImage2D(
        RenderProbe::Name(gb, gb.motion()), 0, 2, 3, 1, 1, GL_RG, GL_FLOAT, overflow.data());
    control.view = Pass::RawFinite;
    EXPECT_FALSE(pass.begin_frame(ctx));
    glBindFramebuffer(GL_FRAMEBUFFER, RenderProbe::Framebuffer(gb));
    {
        Pass::SurfaceFrame surface(ctx, gb);
        ASSERT_TRUE(surface.ready());
        const Color finite{0, 0, 0, depth};
        glClearBufferfv(GL_COLOR, 6, finite.data());
    }
    const auto raw = display("raw");
    for (std::size_t i = 0; i < raw.size(); ++i)
        EXPECT_EQ(raw[i], i == 26 ? (Color{1, 0, 1, 1}) : (Color{0, 0, 0, 1}));

    ScopedTempFile vertex("wire-", ".vert"), fragment("wire-", ".frag");
    std::ofstream(vertex.Path()) << R"(#version 450 core
void main() {
    vec2 p = vec2(gl_VertexID == 1 ? 0.75 : -0.75, gl_VertexID == 2 ? 0.75 : -0.75);
    gl_Position = vec4(p, 0.0, 1.0);
})";
    std::ofstream(fragment.Path()) << R"(#version 450 core
layout(location=0) out vec4 production;
#ifdef LUMIN_DIAG_SURFACE
layout(location=6) out vec4 surface;
uniform int u_surfaceMode;
#endif
void main() {
    production = vec4(0);
    gl_FragDepth = 0.5;
#if defined(LUMIN_DIAG_SURFACE) && defined(LUMINUMBRA_FAR_WORLD_LADDER)
    surface = vec4(0, 0, 0, u_surfaceMode == 33 ? 0.5 : 0.0);
#endif
})";
    Shader base(vertex.Path().string().c_str(), fragment.Path().string().c_str());
    ASSERT_TRUE(base.IsValid()) << base.Diagnostic();
    ctx.far_world_ladder = true;
    control.view = Pass::Wireframe;
    glBindFramebuffer(GL_FRAMEBUFFER, RenderProbe::Framebuffer(gb));
    glDepthFunc(GL_GREATER);
    glDepthMask(GL_TRUE);
    EXPECT_FALSE(pass.begin_frame(ctx));
    GLint mask = 0;
    {
        Pass::SurfaceFrame replay(ctx, gb, true);
        ASSERT_TRUE(replay.ready());
        glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER,
                                              GL_COLOR_ATTACHMENT6,
                                              GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME,
                                              &mask);
        ASSERT_GT(mask, 0);
        auto* variant = Pass::surface_variant(&base, true);
        ASSERT_NE(variant, nullptr);
        ASSERT_NE(variant, &base);
        glDepthFunc(GL_GREATER);
        glDepthMask(GL_TRUE);
        Pass::replay_depth_policy();
        EXPECT_EQ(DiagnosticScene::state(GL_DEPTH_FUNC), GL_GEQUAL);
        EXPECT_EQ(DiagnosticScene::state(GL_DEPTH_WRITEMASK), GL_FALSE);
        scene.draw(RenderProbe::Framebuffer(gb), 8, 8, *variant);
    }
    EXPECT_EQ(DiagnosticScene::state(GL_DEPTH_FUNC), GL_GREATER);
    EXPECT_EQ(DiagnosticScene::state(GL_DEPTH_WRITEMASK), GL_TRUE);
    std::array<Color, 64> coverage{};
    glGetTextureImage(
        static_cast<GLuint>(mask), 0, GL_RGBA, GL_FLOAT, sizeof(coverage), coverage.data());
    scene.capture.plane(
        "coverage", 8, 8, "RGBA32F", 8 * sizeof(Color), std::as_bytes(std::span(coverage)));
    const auto lines = display("ladder");
    for (std::size_t i = 0; i < lines.size(); ++i)
        EXPECT_EQ(lines[i][1] > 0.8f, coverage[i][3] == depth);
    const auto edges = std::count_if(
        lines.begin(), lines.end(), [](const Color& pixel) { return pixel[1] > 0.8f; });
    EXPECT_GT(edges, 0);
    EXPECT_LT(edges, 64);
    std::array<float, 64> retained{};
    glGetTextureImage(RenderProbe::DepthImage(gb),
                      0,
                      GL_DEPTH_COMPONENT,
                      GL_FLOAT,
                      sizeof(retained),
                      retained.data());
    for (const float value : retained)
        EXPECT_EQ(value, depth);
    scene.capture.plane(
        "depth", 8, 8, "D32F", 8 * sizeof(float), std::as_bytes(std::span(retained)));
    pass.destroy_buffers();
    control = {};
    glDeleteQueries(1, &query);
    glDeleteFramebuffers(1, &target);
    glDeleteTextures(1, &output);
    glDeleteTextures(1, &contribution);
    DestroyGBufferTargets(gb, resources);
    scene.capture.finish(scene.draws, 0, "depth-restored", glGetError());
}
