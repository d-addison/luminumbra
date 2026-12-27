#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <glad/glad.h>
#include <gtest/gtest.h>

#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/ExposureModel.h"
#include "luminumbra_client/rendering/GroundPatch.h"
#include "luminumbra_client/rendering/LocalPrecipitation.h"
#include "luminumbra_client/rendering/SunLightModel.h"
#include "luminumbra_client/rendering/TimeOfDayModel.h"
#include "luminumbra_client/rendering/kit/CreatureCoat.h"
#include "luminumbra_common/systems/SurfaceWeather.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <ios>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// A standalone syntax check needs no configured binary identity.
#ifndef LUMINUMBRA_SHADER_SCENE_INPUT_HASH
#define LUMINUMBRA_SHADER_SCENE_INPUT_HASH ""
#endif
#ifndef LUMINUMBRA_SHADER_SCENE_CAMERA_HASH
#define LUMINUMBRA_SHADER_SCENE_CAMERA_HASH ""
#endif

namespace {
constexpr int Size = 128;
// Fixed fixture: six RGBA float attachments and one RGB readback, below 2 MiB.
constexpr std::size_t PixelCount = static_cast<std::size_t>(Size) * static_cast<std::size_t>(Size);

class ShaderScene : public testing::Test {
protected:
    GLFWwindow* window = nullptr;
    bool initialized = false;
    GLuint program = 0;
    GLuint framebuffer = 0;
    GLuint vao = 0;
    GLuint vbo = 0;
    std::array<GLuint, 6> attachments{};
    std::array<GLuint, 5> textures{};
    std::array<GLuint, 9> storage{};

    void NormalDecode();
    void LeafLight();
    void DepthConventions();
    void PostEdge();
    void SharpenChroma();
    void ComputeReadback();
    void CreatureCoatHighlight();
    void MetalFilmReflectance();
    void PrefixScan(const std::vector<std::uint32_t>& counts,
                    GLuint cap,
                    std::vector<std::uint32_t>& actual,
                    std::vector<std::uint32_t>& expected);
    void GrassPrefixParity();
    void TerrainDetail();

    // The pixel scenes are references from software GL. A scene that only measures time may
    // run on any renderer and say which one it ran on.
    virtual bool RequiresSoftwareRenderer() const {
        return true;
    }

    void SetUp() override {
        initialized = glfwInit() == GLFW_TRUE;
        ASSERT_TRUE(initialized);
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
        glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
        window = glfwCreateWindow(Size, Size, "shader scenes", nullptr, nullptr);
        ASSERT_NE(window, nullptr);
        glfwMakeContextCurrent(window);
        ASSERT_NE(gladLoadGLLoader(reinterpret_cast<GLADloadproc>(glfwGetProcAddress)), 0);
        ASSERT_NE(glGetString(GL_RENDERER), nullptr);
        const std::string renderer(reinterpret_cast<const char*>(glGetString(GL_RENDERER)));
        if (RequiresSoftwareRenderer()) {
            ASSERT_NE(renderer.find("llvmpipe"), std::string::npos) << renderer;
        }
        RecordProperty("renderer", renderer);
        glDisable(GL_DITHER);
        glDisable(GL_BLEND);
        glDisable(GL_FRAMEBUFFER_SRGB);
        glDisable(GL_DEPTH_TEST);
    }
    void ReleaseDraw() {
        glDeleteProgram(program);
        glDeleteFramebuffers(1, &framebuffer);
        glDeleteVertexArrays(1, &vao);
        glDeleteBuffers(1, &vbo);
        glDeleteBuffers(static_cast<GLsizei>(storage.size()), storage.data());
        glDeleteTextures(static_cast<GLsizei>(attachments.size()), attachments.data());
        glDeleteTextures(static_cast<GLsizei>(textures.size()), textures.data());
        program = framebuffer = vao = vbo = 0;
        attachments.fill(0);
        textures.fill(0);
        storage.fill(0);
    }
    void ShrubLeafReflectanceCutoutAndScaledNormals();
    void ResetTargets() {
        if (glad_glDeleteProgram != nullptr && window != nullptr) {
            ReleaseDraw();
        }
        program = framebuffer = vao = vbo = 0;
        attachments.fill(0);
        textures.fill(0);
        storage.fill(0);
    }
    void TearDown() override {
        ResetTargets();
        if (window != nullptr) {
            glfwDestroyWindow(window);
        }
        if (initialized) {
            glfwTerminate();
        }
    }
    static std::string RawSource(const std::string& filename) {
        std::ifstream file(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / filename,
                           std::ios::binary);
        if (!file) {
            ADD_FAILURE() << filename;
            return {};
        }
        // Shader inputs are fixed repository files, capped before compilation.
        constexpr std::streamsize MaxShaderBytes = 262144;
        std::array<char, static_cast<std::size_t>(MaxShaderBytes) + 1> sourceBytes{};
        file.read(sourceBytes.data(), static_cast<std::streamsize>(sourceBytes.size()));
        if (file.bad() || file.gcount() > MaxShaderBytes) {
            ADD_FAILURE() << filename << ": unreadable or oversized shader";
            return {};
        }
        return std::string(sourceBytes.data(), static_cast<std::size_t>(file.gcount()));
    }
    // Mirrors the engine shader loader: a whole-line #include "name" is replaced by
    // the named file from the including file's directory.
    static std::string ExpandIncludesText(const std::string& raw,
                                          const std::string& directory,
                                          const std::string& label,
                                          int depth = 0) {
        if (depth > 8) {
            ADD_FAILURE() << label << ": shader includes nest too deeply";
            return {};
        }
        constexpr std::string_view prefix = "#include \"";
        std::string expanded;
        std::size_t begin = 0;
        while (begin < raw.size()) {
            std::size_t end = raw.find('\n', begin);
            const bool hasNewline = end != std::string::npos;
            if (!hasNewline) {
                end = raw.size();
            }
            std::string_view line(raw.data() + begin, end - begin);
            if (line.ends_with('\r')) {
                line.remove_suffix(1);
            }
            if (line.starts_with(prefix) && line.size() > prefix.size() + 1 &&
                line.ends_with('"')) {
                const std::string name(line.substr(prefix.size(), line.size() - prefix.size() - 1));
                expanded += ExpandIncludes(directory + "/" + name, depth + 1);
                if (hasNewline && !expanded.ends_with('\n')) {
                    expanded.push_back('\n');
                }
            } else {
                expanded.append(raw, begin, end - begin);
                if (hasNewline) {
                    expanded.push_back('\n');
                }
            }
            begin = end + 1;
        }
        return expanded;
    }
    static std::string ExpandIncludes(const std::string& filename, int depth = 0) {
        const std::string raw = Source(filename);
        const std::string directory =
            std::filesystem::path(filename).parent_path().generic_string();
        return ExpandIncludesText(raw, directory, filename, depth);
    }
    static std::string Source(const std::string& filename) {
        const std::string source = RawSource(filename);
        if (source.empty()) {
            return {};
        }
        const char* output = std::getenv("LUMINUMBRA_SHADER_SCENE_OUTPUT");
        if (output == nullptr) {
            ADD_FAILURE() << "Missing scene output directory";
            return {};
        }
        std::ofstream snapshot(std::filesystem::path(output) /
                                   std::filesystem::path(filename).filename(),
                               std::ios::binary);
        snapshot.write(source.data(), static_cast<std::streamsize>(source.size()));
        snapshot.close();
        if (!snapshot) {
            ADD_FAILURE() << "Cannot record consumed shader source";
            return {};
        }
        return source;
    }
    static GLuint CompileSource(GLenum stage, const std::string& source, const std::string& label) {
        if (source.empty()) {
            ADD_FAILURE() << label << ": empty shader source";
            return 0;
        }
        const char* data = source.c_str();
        const GLuint shader = glCreateShader(stage);
        glShaderSource(shader, 1, &data, nullptr);
        glCompileShader(shader);
        GLint compiled = GL_FALSE;
        glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
        std::array<char, 8192> log{};
        glGetShaderInfoLog(shader, static_cast<GLsizei>(log.size()), nullptr, log.data());
        if (compiled != GL_TRUE) {
            ADD_FAILURE() << label << ": " << log.data();
            glDeleteShader(shader);
            return 0;
        }
        return shader;
    }
    // Inlines each shared include recursively and snapshots every raw include file.
    static std::string Expand(const std::string& source) {
        return ExpandIncludesText(source, "res/shaders", "shader");
    }
    static GLuint Compile(GLenum stage, const std::string& filename) {
        return CompileSource(stage, Expand(Source("res/shaders/" + filename)), filename);
    }
    static GLuint Link(GLuint vertex, GLuint fragment = 0) {
        const GLuint linkedProgram = glCreateProgram();
        glAttachShader(linkedProgram, vertex);
        if (fragment != 0) {
            glAttachShader(linkedProgram, fragment);
        }
        glLinkProgram(linkedProgram);
        glDeleteShader(vertex);
        glDeleteShader(fragment);
        GLint linked = GL_FALSE;
        glGetProgramiv(linkedProgram, GL_LINK_STATUS, &linked);
        if (linked != GL_TRUE) {
            std::array<char, 8192> log{};
            glGetProgramInfoLog(
                linkedProgram, static_cast<GLsizei>(log.size()), nullptr, log.data());
            ADD_FAILURE() << "Scene program did not link: " << log.data();
            glDeleteProgram(linkedProgram);
            return 0;
        }
        return linkedProgram;
    }
    /// Draws one surface tile and reads its colour and roughness.
    std::array<float, 4>
    Tile(float up, float retention, float film, float pores, float dust = 0, float moss = 0) const {
        glVertexAttrib3f(1, 0, up, up == 0 ? 1.0f : 0.0f);
        glUniform4f(glGetUniformLocation(program, "u_surfaceHistory"), film, pores, dust, moss);
        glUniform4f(
            glGetUniformLocation(program, "u_surfaceResponse"), retention, .4f, -.2f, .004f);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        std::array<float, 4> result{};
        glReadPixels(64, 64, 1, 1, GL_RGBA, GL_FLOAT, result.data());
        return result;
    }

    static std::array<float, 4> ReadTarget(GLenum buffer) {
        glReadBuffer(buffer);
        std::array<float, 4> result{};
        glReadPixels(64, 64, 1, 1, GL_RGBA, GL_FLOAT, result.data());
        glReadBuffer(GL_COLOR_ATTACHMENT2);
        return result;
    }

    void SnowFireAndFrost(const std::array<float, 4>& dry) const {
        // #2750: snow settles on open, level props only, and hides bare metal and finish.
        const auto bareSide = Tile(0, 1, 0, 0);
        glUniform1f(Uniform("u_snowCover"), 1);
        EXPECT_EQ(Tile(1, 1, 0, 0), dry) << "a roof keeps props bare";
        glUniform4f(Uniform("u_surfaceRoof"), 0, 0, 0, 0);
        EXPECT_EQ(Tile(0, 1, 0, 0), bareSide) << "walls stay bare";
        const auto metal = ReadTarget(GL_COLOR_ATTACHMENT3)[0];
        EXPECT_GT(metal, 0.0f);
        const auto snowy = Tile(1, 1, 0, 0);
        EXPECT_NEAR(snowy[0], .88f, 1e-3f);
        EXPECT_NEAR(snowy[2], .96f, 1e-3f);
        EXPECT_NEAR(snowy[3], .95f, 1e-3f);
        EXPECT_NEAR(ReadTarget(GL_COLOR_ATTACHMENT3)[0], 0.0f, 1e-3f);
        glUniform1f(Uniform("u_snowCover"), .25f);
        const auto dusting = Tile(1, 1, 0, 0);
        EXPECT_GT(dusting[0], dry[0]);
        EXPECT_LT(dusting[0], snowy[0]);
        glUniform1f(Uniform("u_snowCover"), 0);
        EXPECT_EQ(Tile(1, 1, 0, 0), dry);
        // Fire: char alone darkens and mattes, embers emit, and zero is untouched.
        const auto unlit = ReadTarget(GL_COLOR_ATTACHMENT5);
        glUniform4f(Uniform("u_propState"), 1, 0, 0, 0);
        const auto charred = Tile(1, 1, 0, 0);
        EXPECT_LT(charred[0], .17f);
        EXPECT_NEAR(charred[3], .95f, 1e-3f);
        EXPECT_EQ(ReadTarget(GL_COLOR_ATTACHMENT5), unlit) << "cold char must not glow";
        glUniform4f(Uniform("u_propState"), 1, 1, 0, 0);
        Tile(1, 1, 0, 0);
        const auto glowing = ReadTarget(GL_COLOR_ATTACHMENT5);
        EXPECT_GT(glowing[0], unlit[0] + .1f);
        EXPECT_GT(glowing[0] - unlit[0], glowing[2] - unlit[2]) << "embers are red to orange";
        glUniform4f(Uniform("u_propState"), 0, 0, .2f, .5f);
        const auto grimy = Tile(1, 1, 0, 0);
        EXPECT_NEAR(grimy[0], dry[0] * .8f, 1e-3f);
        EXPECT_NEAR(grimy[3], dry[3] + (1 - dry[3]) * .5f, 1e-3f);
        glUniform4f(Uniform("u_propState"), 0, 0, 0, 0);
        EXPECT_EQ(Tile(1, 1, 0, 0), dry);
        // Frozen water: ice is smooth, frost is pale; both need cold and open sky.
        glUniform1f(Uniform("u_surfaceCold"), 1);
        EXPECT_EQ(Tile(1, 1, 0, 0), dry) << "a dry prop has nothing to freeze";
        const auto ice = Tile(1, 0, 1, 0);
        EXPECT_LT(ice[3], .2f);
        const auto frost = Tile(1, 0, 0, 1);
        EXPECT_GT(frost[2], dry[2] + .1f);
        EXPECT_GT(frost[3], ice[3]);
        glUniform4f(Uniform("u_surfaceRoof"), -1, -1, 2, 1);
        glUniform1f(Uniform("u_surfaceCold"), 0);
        const auto sheltered = Tile(1, 0, 0, 1);
        glUniform1f(Uniform("u_surfaceCold"), 1);
        EXPECT_EQ(Tile(1, 0, 0, 1), sheltered) << "no frost forms under a roof";
        glUniform1f(Uniform("u_surfaceCold"), 0);
        glUniform4f(Uniform("u_surfaceRoof"), 0, 0, 0, 0);
    }

    void GroundContact(const std::array<float, 4>& dry) const {
        // Ground contact: soil climbs a wall at the terrain line and nowhere else.
        GLuint soil = 0;
        glGenTextures(1, &soil);
        const auto ground = [&](float height) {
            std::array<float, 64> texels{};
            for (std::size_t at = 0; at < texels.size(); at += 4) {
                texels[at] = .30f;
                texels[at + 1] = .02f;
                texels[at + 2] = .01f;
                texels[at + 3] = height;
            }
            glActiveTexture(GL_TEXTURE14);
            glBindTexture(GL_TEXTURE_2D, soil);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, 4, 4, 0, GL_RGBA, GL_FLOAT, texels.data());
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glActiveTexture(GL_TEXTURE0);
        };
        ground(.5f);
        const auto wall = Tile(0, 1, 0, 0);
        glUniform4f(Uniform("u_groundContact"), 0, 0, 28, .2f);
        const auto footed = Tile(0, 1, 0, 0);
        EXPECT_NEAR(footed[3], .92f, 1e-3f);
        EXPECT_GT(footed[0], .2f);
        EXPECT_LT(footed[0], .34f);
        EXPECT_LT(footed[1], .03f);
        const auto floor = Tile(1, 1, 0, 0);
        EXPECT_NEAR(floor[1], dry[1] + (footed[1] - dry[1]) * .15f, .01f)
            << "floors are walked clean";
        // Each spot takes the soil and the terrain line under it, one metre apart.
        // The patch repeats every four metres here, so x = 0.5 reads column 0 and
        // x = -0.5 reads column 3.
        const auto spots = [&](const std::array<float, 4>& west, const std::array<float, 4>& east) {
            std::array<float, 64> texels{};
            for (std::size_t at = 0; at < 16; ++at)
                std::ranges::copy(at % 4 < 2 ? east : west, texels.begin() + at * 4);
            glActiveTexture(GL_TEXTURE14);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 4, 4, GL_RGBA, GL_FLOAT, texels.data());
            glActiveTexture(GL_TEXTURE0);
            Tile(0, 1, 0, 0);
            std::array<std::array<float, 4>, 2> seen{};
            glReadPixels(32, 64, 1, 1, GL_RGBA, GL_FLOAT, seen[0].data());
            glReadPixels(96, 64, 1, 1, GL_RGBA, GL_FLOAT, seen[1].data());
            return seen;
        };
        const auto soils = spots({.02f, .30f, .01f, .5f}, {.30f, .02f, .01f, .5f});
        EXPECT_GT(soils[0][1], soils[0][0] * 5) << "the green soil under the west side";
        EXPECT_GT(soils[1][0], soils[1][1] * 5) << "the red soil under the east side";
        const auto step = spots({.30f, .02f, .01f, -3}, {.30f, .02f, .01f, .5f});
        EXPECT_EQ(step[0], wall) << "the ground falls away under the west side";
        EXPECT_GT(step[1][0], wall[0] + .02f);
        ground(-3);
        EXPECT_EQ(Tile(0, 1, 0, 0), wall) << "no soil above the skirt";
        ground(6);
        EXPECT_EQ(Tile(0, 1, 0, 0), wall) << "no soil in a cellar";
        ground(.5f);
        glUniform4f(Uniform("u_groundContact"), 100, 0, 28, .2f);
        EXPECT_EQ(Tile(0, 1, 0, 0), wall) << "the patch fades out with distance";
        glUniform4f(Uniform("u_groundContact"), 0, 0, 28, 0);
        EXPECT_EQ(Tile(0, 1, 0, 0), wall);
        glDeleteTextures(1, &soil);
    }

    void SurfaceGrain() const {
        constexpr auto identity3 = std::to_array<float>({1, 0, 0, 0, 1, 0, 0, 0, 1});
        const auto wall = Tile(0, 1, 0, 0);
        // Close-up grain: tilts the normal, varies roughness, and shifts with the
        // view only where it has depth. A negative layer leaves every output alone.
        const auto smooth = ReadTarget(GL_COLOR_ATTACHMENT1);
        GLuint grain = 0;
        glGenTextures(1, &grain);
        std::array<float, 64> relief{};
        for (std::size_t at = 0; at < relief.size(); at += 4) {
            relief[at] = 1; // leans along U
            relief[at + 1] = .5f;
            relief[at + 2] = static_cast<float>(at / 4 % 4) / 3; // roughness ramp along U
            relief[at + 3] = 0;                                  // the deepest level
        }
        glActiveTexture(GL_TEXTURE15);
        glBindTexture(GL_TEXTURE_2D_ARRAY, grain);
        glTexImage3D(
            GL_TEXTURE_2D_ARRAY, 0, GL_RGBA32F, 4, 4, 1, 0, GL_RGBA, GL_FLOAT, relief.data());
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glActiveTexture(GL_TEXTURE0);
        glUniform4f(Uniform("u_grainDetail"), 0, .5f, .5f, .2f);
        glUniform4f(Uniform("u_grainRelief"), 0, 0, 0, 0);
        EXPECT_EQ(Tile(0, 1, 0, 0), wall) << "faded grain is off";
        glUniform4f(Uniform("u_grainRelief"), 0, 0, 0, 1);
        const auto grained = Tile(0, 1, 0, 0);
        EXPECT_GT(std::abs(grained[3] - wall[3]), .005f);
        EXPECT_EQ(grained[0], wall[0]) << "grain must not repaint the material";
        EXPECT_GT(ReadTarget(GL_COLOR_ATTACHMENT1)[0], smooth[0] + .05f);
        // Turn the view so the eye is in front of the wall, at a slant. The other
        // way round it is behind the wall, where there is no parallax to see.
        constexpr float c = .70710678f;
        constexpr auto slant = std::to_array<float>({c, 0, c, 0, 1, 0, -c, 0, c});
        glUniformMatrix3fv(Uniform("u_normalView"), 1, GL_FALSE, slant.data());
        const auto flat = Tile(0, 1, 0, 0);
        glUniform4f(Uniform("u_grainRelief"), 0, .1f, 8, 1);
        EXPECT_NE(Tile(0, 1, 0, 0)[3], flat[3]) << "deep grain shifts with the view";
        glUniformMatrix3fv(Uniform("u_normalView"), 1, GL_FALSE, identity3.data());
        glUniform4f(Uniform("u_grainDetail"), -1, 0, 0, 0);
        EXPECT_EQ(Tile(0, 1, 0, 0), wall);
        EXPECT_EQ(ReadTarget(GL_COLOR_ATTACHMENT1), smooth);
        glDeleteTextures(1, &grain);
    }

    GLint Uniform(const char* name) const {
        const GLint location = glGetUniformLocation(program, name);
        EXPECT_GE(location, 0) << name;
        return location;
    }
    // Extract complete production helpers verbatim, never a mirrored GLSL body.
    static std::string Helper(const std::string& source, const std::string& signature) {
        const auto begin = source.find(signature);
        if (begin == std::string::npos) {
            ADD_FAILURE() << "Missing production helper: " << signature;
            return {};
        }
        const auto body = source.find('{', begin);
        if (body == std::string::npos) {
            ADD_FAILURE() << "Missing helper body";
            return {};
        }
        int nesting = 0;
        // Source() already caps this traversal at 256 KiB.
        for (auto index = body; index < source.size(); ++index) {
            if (source[index] == '{') {
                ++nesting;
            } else if (source[index] == '}' && --nesting == 0) {
                return source.substr(begin, index - begin + 1) + '\n';
            }
        }
        ADD_FAILURE() << "Incomplete production helper";
        return {};
    }
    void Kernel(const std::string& vertex,
                const std::string& fragment,
                std::size_t target,
                GLint format) {
        glDeleteProgram(program);
        program = Link(CompileSource(GL_VERTEX_SHADER, vertex, "analytic geometry"),
                       CompileSource(GL_FRAGMENT_SHADER, fragment, "production helpers"));
        ASSERT_NE(program, 0u);
        glUseProgram(program);
        if (vao == 0) {
            glGenVertexArrays(1, &vao);
            glGenFramebuffers(1, &framebuffer);
            glGenTextures(static_cast<GLsizei>(attachments.size()), attachments.data());
        }
        glBindVertexArray(vao);
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glActiveTexture(GL_TEXTURE4);
        glBindTexture(GL_TEXTURE_2D, attachments[target]);
        glTexImage2D(GL_TEXTURE_2D, 0, format, Size, Size, 0, GL_RGB, GL_FLOAT, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glFramebufferTexture2D(
            GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, attachments[target], 0);
        ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
        glViewport(0, 0, Size, Size);
    }
    static constexpr int SkyWidth = 192;
    static constexpr int SkyHeight = 108;
    // Three fixed production compute kernels, at most 192*108*3 floats of
    // scratch. Their march bounds are 40, 16*20 and 30 samples per texel.
    void SkyLuts(const glm::vec3& towardSun) {
        const std::string source = Source("src/luminumbra_client/rendering/SkyAtmosphereLut.ipp");
        ASSERT_FALSE(source.empty());
        constexpr std::array<const char*, 3> kernels{
            "kTransmittanceComputeSrc", "kMultiscatterComputeSrc", "kSkyViewComputeSrc"};
        constexpr std::array<int, 3> widths{256, 32, SkyWidth};
        constexpr std::array<int, 3> heights{64, 32, SkyHeight};
        glGenTextures(static_cast<GLsizei>(textures.size()), textures.data());
        glGenBuffers(1, &vbo);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, vbo);
        glBufferData(GL_SHADER_STORAGE_BUFFER,
                     SkyWidth * SkyHeight * 3 * sizeof(float),
                     nullptr,
                     GL_STATIC_COPY);
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, vbo);
        for (std::size_t index = 0; index < kernels.size(); ++index) {
            const auto declaration = source.find(std::string("const char* ") + kernels[index]);
            ASSERT_NE(declaration, std::string::npos);
            const auto begin = source.find("R\"GLSL(", declaration);
            ASSERT_NE(begin, std::string::npos);
            const auto end = source.find(")GLSL\"", begin + 7);
            ASSERT_NE(end, std::string::npos);
            const GLuint shader = CompileSource(
                GL_COMPUTE_SHADER, source.substr(begin + 7, end - begin - 7), kernels[index]);
            ASSERT_NE(shader, 0u);
            const GLuint compute = Link(shader);
            ASSERT_NE(compute, 0u);
            glUseProgram(compute);
            if (index > 0) {
                const GLint transmittance = glGetUniformLocation(compute, "u_transmittance");
                ASSERT_GE(transmittance, 0);
                glUniform1i(transmittance, 0);
            }
            if (index == 2) {
                const GLint multiscatter = glGetUniformLocation(compute, "u_multiscatter");
                const GLint sun = glGetUniformLocation(compute, "u_sunDir");
                ASSERT_GE(multiscatter, 0);
                ASSERT_GE(sun, 0);
                glUniform1i(multiscatter, 1);
                glUniform3f(sun, towardSun.x, towardSun.y, towardSun.z);
            }
            glDispatchCompute(static_cast<GLuint>((widths[index] + 7) / 8),
                              static_cast<GLuint>((heights[index] + 7) / 8),
                              1);
            glMemoryBarrier(GL_ALL_BARRIER_BITS);
            glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(index));
            glBindTexture(GL_TEXTURE_2D, textures[index]);
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, vbo);
            glTexImage2D(GL_TEXTURE_2D,
                         0,
                         GL_RGB16F,
                         widths[index],
                         heights[index],
                         0,
                         GL_RGB,
                         GL_FLOAT,
                         nullptr);
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glMemoryBarrier(GL_ALL_BARRIER_BITS);
            glDeleteProgram(compute);
        }
    }
    void Sky(bool dusk) {
        // Point rasterization supplies one exact direction per pixel to the real
        // fragment shader; no dome interpolation or projection seam is added.
        const std::string vertexSource = R"GLSL(#version 450 core
out vec3 WorldPos;
uniform int dusk;
void main() {
    int x = gl_VertexID % 128, y = gl_VertexID / 128;
    gl_Position = vec4((vec2(x, y) + 0.5) / 64.0 - 1.0, 0.0, 1.0);
    gl_PointSize = 1.0;
    float az = (float(x) + 0.5) * 6.28318530718 / 128.0;
    float elevation = dusk != 0 ? 0.001 + float(y) * 0.018 / 127.0
                               : float(y - 63) * 0.5 / 63.0;
    WorldPos = vec3(cos(elevation) * sin(az), sin(elevation), cos(elevation) * cos(az));
    if (dusk == 0 && y >= 64) {
        // Four independently seeded stars close to the radius-320 view sphere.
        const vec3 centres[4] = vec3[4](
            vec3(-197.36940163, 101.71339470, 230.46139854),
            vec3(-196.43707782, 101.36761558, 231.39882773),
            vec3(-49.56314933, 106.34229138, 297.72593805),
            vec3(-118.53462833, 111.27755010, 275.63571492));
        vec3 ray = normalize(centres[x / 32]);
        vec3 right = normalize(cross(ray, vec3(0, 1, 0)));
        vec3 up = cross(right, ray);
        vec2 offset = vec2(float(x % 32) - 16.3, float(y) - 96.2);
        WorldPos = normalize(ray + (right * offset.x + up * offset.y) * (0.02 / 320.0));
    }
}
)GLSL";
        if (dusk) {
            SkyLuts({0, -.08f, .9967949f});
            ASSERT_FALSE(HasFatalFailure());
        } else {
            glGenTextures(static_cast<GLsizei>(textures.size()), textures.data());
            glBindTexture(GL_TEXTURE_2D, textures[0]);
            constexpr std::array<float, 3> black{};
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB32F, 1, 1, 0, GL_RGB, GL_FLOAT, black.data());
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        }
        const GLuint vertex = CompileSource(GL_VERTEX_SHADER, vertexSource, "sky directions");
        const GLuint fragment = Compile(GL_FRAGMENT_SHADER, "skybox.frag");
        ASSERT_NE(vertex, 0u);
        ASSERT_NE(fragment, 0u);
        program = Link(vertex, fragment);
        ASSERT_NE(program, 0u);
        glUseProgram(program);
        glUniform1i(Uniform("dusk"), dusk ? 1 : 0);
        glUniform3f(Uniform("u_sunDirection"), 0, dusk ? -.08f : -1.f, dusk ? .9967949f : 0.f);
        glUniform3f(Uniform("u_moonDirection"), 0, 0, 0);
        glUniform1f(Uniform("u_sunCosZenith"), dusk ? -.08f : -1.f);
        glUniform1f(Uniform("u_skyDayFactor"), dusk ? .43f : 0.f);
        glUniform1f(Uniform("u_time"), 0);
        glUniform1f(Uniform("u_atmosDensity"), dusk ? 1.f : 0.f);
        glUniform1f(Uniform("u_cloudCoverageAmount"), 0);
        glUniform1f(Uniform("u_cloudBiomeVariation"), 0);
        glUniform1f(Uniform("u_cloudPlaneHeight"), 900);
        glUniform2f(Uniform("u_cloudScrollOffset"), 0, 0);
        glUniform1f(Uniform("u_auroraStrength"), 0);
        glUniform1f(Uniform("u_stormSkyFloor"), 0);
        glUniform1i(Uniform("u_backdropMode"), 0);
        glUniform1i(Uniform("u_useSkyLut"), dusk ? 1 : 0);
        glUniform1f(Uniform("u_skyExposure"), 38);
        glUniform1i(Uniform("u_transmittanceLut"), 0);
        glUniform1i(Uniform("u_skyViewLut"), dusk ? 2 : 0);
        glGenVertexArrays(1, &vao);
        glBindVertexArray(vao);
        glGenFramebuffers(1, &framebuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glGenTextures(1, attachments.data());
        // Keep sampler units intact while allocating the bounded float target.
        glActiveTexture(GL_TEXTURE4);
        glBindTexture(GL_TEXTURE_2D, attachments[0]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB32F, Size, Size, 0, GL_RGB, GL_FLOAT, nullptr);
        glFramebufferTexture2D(
            GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, attachments[0], 0);
        ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
        glViewport(0, 0, Size, Size);
        glDrawArrays(GL_POINTS, 0, static_cast<GLsizei>(PixelCount));
        std::array<float, PixelCount * 3> pixels{};
        glReadPixels(0, 0, Size, Size, GL_RGB, GL_FLOAT, pixels.data());
        for (float& value : pixels) {
            ASSERT_TRUE(std::isfinite(value));
            ASSERT_GE(value, 0);
            // The dome writes HDR radiance. post.frag's fitted curve maps it to
            // the linear display value the dome authored.
            value = std::min(
                value * (2.51f * value + .03f) / (value * (2.43f * value + .59f) + .14f), 1.f);
        }
        ASSERT_EQ(glGetError(), GL_NO_ERROR);
        ASSERT_FALSE(HasFailure());
        Save(dusk ? "dusk-sky" : "night-sky", pixels);
    }
    static void Save(const char* name, const std::array<float, PixelCount * 3>& pixels) {
        const char* output = std::getenv("LUMINUMBRA_SHADER_SCENE_OUTPUT");
        ASSERT_NE(output, nullptr);
        ASSERT_NE(glGetString(GL_VERSION), nullptr);
        const std::filesystem::path directory(output);
        const std::string fixtureHash = LUMINUMBRA_SHADER_SCENE_INPUT_HASH;
        ASSERT_EQ(fixtureHash.size(), 64u) << "Build the registered scene target";
        const std::string cameraHash = LUMINUMBRA_SHADER_SCENE_CAMERA_HASH;
        ASSERT_EQ(cameraHash.size(), 64u);
        std::ofstream image(directory / (std::string(name) + ".pfm"), std::ios::binary);
        image << "PF\n128 128\n-1.0\n";
        for (const float value : pixels) {
            const auto bits = std::bit_cast<std::uint32_t>(value);
            const std::array<char, 4> bytes{static_cast<char>(bits),
                                            static_cast<char>(bits >> 8),
                                            static_cast<char>(bits >> 16),
                                            static_cast<char>(bits >> 24)};
            image.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        }
        image.close();
        ASSERT_TRUE(image);
        std::ofstream identity(directory / "fixture-sha256.txt", std::ios::binary);
        identity << fixtureHash << '\n';
        identity.close();
        ASSERT_TRUE(identity);
        std::ofstream projectionIdentity(directory / "projection-sha256.txt", std::ios::binary);
        projectionIdentity << cameraHash << '\n';
        projectionIdentity.close();
        ASSERT_TRUE(projectionIdentity);
        constexpr std::array<std::pair<const char*, GLenum>, 2> metadataFiles{
            std::pair<const char*, GLenum>{"renderer.txt", GL_RENDERER},
            std::pair<const char*, GLenum>{"version.txt", GL_VERSION}};
        for (const auto& [filename, glName] : metadataFiles) {
            std::ofstream metadata(directory / filename, std::ios::binary);
            metadata << reinterpret_cast<const char*>(glGetString(glName)) << '\n';
            metadata.close();
            ASSERT_TRUE(metadata);
        }
    }
};

// The full static G-buffer and deferred shaders, rendered at 32 and 128 square.
// The same triangle covers both extents. No texture mips in the reference.
class HdrScene : public ShaderScene {
protected:
    static constexpr auto vertex = R"(#version 450 core
out vec2 TexCoords, rawUv;
out vec3 worldPosition, previousWorldPosition, worldNormal, viewPosition;
out vec4 wearData;
void main() {
    TexCoords = rawUv = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
    worldPosition = previousWorldPosition = viewPosition = vec3(rawUv, -1.0);
    worldNormal = vec3(0,0,1);
    // Flat, unworn bake data; u_wearActive stays 0 so static_wear.glsl skips it.
    wearData = vec4(0.0, 0.0, 1.0, 128.0 / 255.0);
    gl_Position = vec4(rawUv * 2.0 - 1.0, 0, 1);
})";
    std::vector<GLuint> images;

    void TearDown() override {
        if (!images.empty())
            glDeleteTextures(static_cast<GLsizei>(images.size()), images.data());
        ShaderScene::TearDown();
    }

    // A mipmapped image gets the full chain and trilinear minification.
    GLuint Image(int size,
                 const float* data = nullptr,
                 GLenum format = GL_RGBA16F,
                 bool mipmapped = false) {
        GLuint image = 0;
        glCreateTextures(GL_TEXTURE_2D, 1, &image);
        images.push_back(image);
        const auto levels =
            mipmapped ? static_cast<GLsizei>(std::bit_width(static_cast<unsigned>(size))) : 1;
        glTextureStorage2D(image, levels, format, size, size);
        glTextureParameteri(
            image, GL_TEXTURE_MIN_FILTER, mipmapped ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
        glTextureParameteri(image, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTextureParameteri(image, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTextureParameteri(image, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        if (data)
            glTextureSubImage2D(image, 0, 0, 0, size, size, GL_RGBA, GL_FLOAT, data);
        if (data && mipmapped)
            glGenerateTextureMipmap(image);
        return image;
    }

    // Without specular AA the G-buffer writes the authored roughness unchanged.
    void Begin(const char* shader, bool specularAa = true) {
        glDeleteProgram(program);
        const std::string path = std::string("res/shaders/") + shader;
        auto source = Source(path);
        const std::string directive = "#include \"specular_aa.glsl\"";
        if (const auto pos = source.find(directive); !specularAa && pos != std::string::npos)
            source.replace(
                pos,
                directive.size(),
                "float filteredRoughness(float roughness, vec3 n, float length, bool mapped) "
                "{ return roughness; }");
        program = Link(CompileSource(GL_VERTEX_SHADER, vertex, "HDR triangle"),
                       CompileSource(GL_FRAGMENT_SHADER, Expand(source), shader));
        ASSERT_NE(program, 0u);
        glUseProgram(program);
        if (!vao) {
            glGenVertexArrays(1, &vao);
            glBindVertexArray(vao);
            glGenFramebuffers(1, &framebuffer);
            glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        }
    }

    void Bind(const char* name, GLuint unit, GLuint image) const {
        glBindTextureUnit(unit, image);
        glUniform1i(Uniform(name), static_cast<GLint>(unit));
    }

    void Draw(GLuint target, int size) {
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
        ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
        glViewport(0, 0, size, size);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        ASSERT_EQ(glGetError(), GL_NO_ERROR);
    }

    static std::vector<float> Red(GLuint image, int size) {
        std::vector<float> result(static_cast<std::size_t>(size * size));
        glGetTextureImage(image,
                          0,
                          GL_RED,
                          GL_FLOAT,
                          static_cast<GLsizei>(result.size() * sizeof(float)),
                          result.data());
        return result;
    }

    void Light(int size,
               GLuint normal,
               GLuint emissive,
               GLuint target,
               float ao = 1.f,
               bool indirect = false,
               bool specularAa = true) {
        Begin("static_asset.frag", specularAa);
        const std::array<float, 4> white{1, 1, 1, 1};
        const auto solid = Image(1, white.data());
        Bind("u_baseColor", 0, solid);
        Bind("u_metallicRoughness", 1, solid);
        Bind("u_occlusion", 2, solid);
        Bind("u_normalMap", 3, normal ? normal : solid);
        Bind("u_emissive", 4, emissive ? emissive : solid);
        constexpr auto identity = std::to_array<float>({1, 0, 0, 0, 1, 0, 0, 0, 1});
        for (int i = 0; i < 5; ++i)
            glUniformMatrix3fv(
                Uniform(("u_uv[" + std::to_string(i) + "]").c_str()), 1, GL_FALSE, identity.data());
        glUniformMatrix3fv(Uniform("u_normalView"), 1, GL_FALSE, identity.data());
        glUniform4f(Uniform("u_baseFactor"), 1, 1, 1, 1);
        glUniform1f(Uniform("u_metallicFactor"), 1);
        glUniform1f(Uniform("u_roughnessFactor"), .28f);
        glUniform1f(Uniform("u_normalScale"), 1);
        glUniform1i(Uniform("u_hasNormal"), normal ? 1 : 0);
        if (emissive)
            glUniform3f(Uniform("u_emissiveFactor"), 1, 1, 1);
        std::array<GLenum, 6> buffers{};
        std::array<GLuint, 6> surfaces{};
        for (GLuint i = 0; i < buffers.size(); ++i) {
            surfaces[i] = Image(size, nullptr, i == 1 || i == 2 ? GL_RGBA8 : GL_RGBA16F);
            buffers[i] = GL_COLOR_ATTACHMENT0 + i;
            glFramebufferTexture2D(GL_FRAMEBUFFER, buffers[i], GL_TEXTURE_2D, surfaces[i], 0);
        }
        glDrawBuffers(static_cast<GLsizei>(buffers.size()), buffers.data());
        Draw(surfaces.front(), size);
        glDrawBuffer(GL_COLOR_ATTACHMENT0);
        for (GLuint i = 1; i < buffers.size(); ++i)
            glFramebufferTexture2D(GL_FRAMEBUFFER, buffers[i], GL_TEXTURE_2D, 0, 0);

        Begin("lighting_pass.frag");
        Bind("gPosition", 0, surfaces[0]);
        Bind("gNormalMaterial", 1, surfaces[1]);
        Bind("gAlbedoRoughness", 2, surfaces[2]);
        Bind("gMetallicAO", 3, surfaces[3]);
        Bind("u_authoredSurface", 4, surfaces[5]);
        Bind("u_sceneDepth", 5, solid);
        Bind("u_environmentBrdf", 6, solid);
        glUniform1i(Uniform("u_shadowCascades"), 7);
        glUniform1i(Uniform("u_shadowTintCascades"), 7);
        glUniform1i(Uniform("u_staticStudio"), 1);
        glUniform1i(Uniform("u_authoredEnabled"), 1);
        glUniform1i(Uniform("u_orthographic"), 1);
        constexpr auto view =
            std::to_array<float>({1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1});
        glUniformMatrix4fv(Uniform("u_inverseView"), 1, GL_FALSE, view.data());
        glUniform3f(Uniform("u_sun.direction"), 0, 0, -1);
        if (indirect) {
            const std::array<float, 4> material{1, ao, 0, 0};
            Bind("gMetallicAO", 3, Image(1, material.data()));
            glUniform3f(Uniform("u_skyAmbientColor"), 1, 1, 1);
        } else if (normal) {
            glUniform3f(Uniform("u_sun.color"), 1, 1, 1);
        }
        Draw(target, size);
    }
};

TEST_F(HdrScene, GlossyMetalVarianceAgainstSixteenSamples) {
    std::vector<float> normals(PixelCount * 4);
    // Isotropic bumps about 2.7 pixels wide at the 32-square render, with
    // drifting phases. The trilinear mip shortens the filtered normal and
    // neighbouring pixels differ, so both variance sources see the slopes.
    for (int y = 0; y < Size; ++y) {
        for (int x = 0; x < Size; ++x) {
            const auto i = 4u * static_cast<std::size_t>(y * Size + x);
            const auto u = static_cast<float>(x), v = static_cast<float>(y);
            const float sx = .3f * std::sin(.59f * u + .07f * v);
            const float sy = .3f * std::sin(.53f * v + .09f * u);
            normals[i] = .5f + .5f * sx;
            normals[i + 1] = .5f + .5f * sy;
            normals[i + 2] = .5f + .5f * std::sqrt(1.f - sx * sx - sy * sy);
        }
    }
    constexpr int small = Size / 4;
    const auto map = Image(Size, normals.data(), GL_RGBA16F, true);
    // The reference averages 16 unfiltered samples per pixel of the 32-square
    // single-sample render, which runs with and without specular AA.
    const auto hi = Image(Size);
    Light(Size, map, 0, hi, 1.f, false, false);
    ASSERT_FALSE(HasFatalFailure());
    const auto supersampled = Red(hi, Size);
    struct Error {
        double variance = 0, energy = 0, ratio = 0;
    };
    const auto measure = [&](bool specularAa) {
        const auto lo = Image(small);
        Light(small, map, 0, lo, 1.f, false, specularAa);
        const auto single = Red(lo, small);
        double reference = 0, squared = 0, bias = 0;
        Error result;
        for (std::size_t i = 0; i < single.size(); ++i) {
            double mean = 0;
            for (std::size_t y = 0; y < 4; ++y)
                for (std::size_t x = 0; x < 4; ++x)
                    mean += supersampled[(4 * (i / small) + y) * Size + 4 * (i % small) + x] / 16.;
            const double error = single[i] - mean;
            bias += error;
            squared += error * error;
            reference += mean * mean;
            result.energy += mean;
        }
        result.variance = (squared - bias * bias / static_cast<double>(single.size())) / reference;
        result.ratio = 1 + bias / result.energy;
        return result;
    };
    const auto filtered = measure(true);
    const auto raw = measure(false);
    ASSERT_FALSE(HasFatalFailure());
    RecordProperty("normalized_error_variance", std::to_string(filtered.variance));
    RecordProperty("unfiltered_error_variance", std::to_string(raw.variance));
    RecordProperty("mean_energy_ratio", std::to_string(filtered.ratio));
    RecordProperty("unfiltered_energy_ratio", std::to_string(raw.ratio));
    EXPECT_GT(filtered.energy, 1);
    EXPECT_NEAR(filtered.ratio, 1, .45);
    // Single-sample shading of the mip-averaged normal keeps a residual error
    // that widening cannot remove (about 0.23 here). Without specular AA the
    // narrow lobe aliases to about 40 times that, so both bounds fail.
    EXPECT_LT(filtered.variance, .3);
    EXPECT_LT(filtered.variance, .1 * raw.variance);
}

TEST_F(HdrScene, IndirectSpecularUsesViewDependentOcclusion) {
    const auto lit = Image(1);
    Light(1, 0, 0, lit, 1, true);
    const float open = Red(lit, 1).front();
    Light(1, 0, 0, lit, .5f, true);
    const float occluded = Red(lit, 1).front();
    EXPECT_GT(open, .1f);
    EXPECT_NEAR(occluded / open, std::pow(1.5f, std::exp2(-16.f * .28f - 1.f)) - .5f, .002f);
}

// A neutral look must not move a pixel, and each knob must do its own job.
TEST_F(HdrScene, AuthoredLookShapesThePresentedPicture) {
    std::vector<float> ramp(PixelCount * 4, 1.f);
    for (std::size_t y = 0; y < Size; ++y)
        for (std::size_t x = 0; x < Size; ++x)
            for (std::size_t c = 0; c < 3; ++c)
                ramp[4 * (Size * y + x) + c] = static_cast<float>(x) / (Size - 1);
    const auto scene = Image(Size, ramp.data());
    struct Knobs {
        int enabled = 1;
        float curve = 1.f;
        float low = 1.f;
        float high = 1.f;
        float quantization = 0.f;
        float banding = 0.f;
    };
    const auto row = [&](const Knobs& look) {
        Begin("post.frag");
        Bind("u_scene", 0, scene);
        Bind("u_bloom", 1, scene);
        glUniform1i(Uniform("u_lookLut"), 2);
        glUniform1i(Uniform("u_lookEnabled"), look.enabled);
        glUniform1f(Uniform("u_lookToneCurve"), look.curve);
        glUniform3f(Uniform("u_lookRampLow"), look.low, 1.f, 1.f);
        glUniform3f(Uniform("u_lookRampHigh"), look.high, 1.f, 1.f);
        glUniform1f(Uniform("u_lookQuantization"), look.quantization);
        glUniform1f(Uniform("u_lookBanding"), look.banding);
        const auto output = Image(Size);
        Draw(output, Size);
        auto red = Red(output, Size);
        red.resize(Size);
        return red;
    };
    const auto plain = row({.enabled = 0});
    const auto neutral = row({});
    if (HasFailure())
        return;
    const auto levels = [](const std::vector<float>& values) {
        // Flat runs, counted on 8-bit steps like the display would show them.
        std::size_t count = 1;
        for (std::size_t i = 1; i < values.size(); ++i)
            count += std::lround(values[i] * 255.f) != std::lround(values[i - 1] * 255.f);
        return count;
    };
    for (std::size_t x = 0; x < Size; ++x)
        ASSERT_NEAR(neutral[x], plain[x], .0005f) << x;

    const auto deeper = row({.curve = 1.15f});
    const auto softer = row({.curve = .85f});
    const auto cool = row({.low = .7f, .high = 1.1f});
    constexpr std::size_t shade = Size / 16;
    constexpr std::size_t middle = Size / 4;
    EXPECT_LT(deeper[middle], plain[middle] - .01f);
    EXPECT_GT(softer[middle], plain[middle] + .01f);
    EXPECT_LT(cool[shade], plain[shade] - .02f);
    EXPECT_GT(cool[Size - 1], plain[Size - 1] + .005f);

    const auto flat = row({.quantization = 1.f});
    const auto bands = row({.banding = 1.f});
    EXPECT_GT(levels(plain), 80u);
    EXPECT_LE(levels(flat), 16u);
    EXPECT_LT(levels(bands), levels(plain));
    for (std::size_t x = 1; x < Size; ++x) {
        ASSERT_GE(bands[x], bands[x - 1] - .0005f) << x;
        ASSERT_NEAR(bands[x], plain[x], .125f) << x;
        // Night detail lives below the first band and stays smooth.
        if (plain[x] < .12f) {
            ASSERT_NEAR(bands[x], plain[x], .0005f) << x;
        }
    }
    EXPECT_GE(*std::min_element(flat.begin(), flat.end()), 4.f / 255.f - .0005f);
}

TEST_F(HdrScene, EmissionBloomThresholdAndTonemapOnly) {
    for (const float strength : {.5f, .75f, 1.f, 1.25f, 1.5f, 2.f, 8.f}) {
        SCOPED_TRACE(strength);
        std::vector<float> source(PixelCount * 4);
        for (std::size_t y = 60; y < 68; ++y)
            for (std::size_t x = 60; x < 68; ++x)
                source[4 * (Size * y + x)] = strength;
        const auto hdr = Image(Size);
        Light(Size, 0, Image(Size, source.data()), hdr);
        EXPECT_FLOAT_EQ(Red(hdr, Size)[64 * Size + 64], strength);
        Begin("post.frag");
        glUniform1i(Uniform("u_lookLut"), 2);
        // Lift the faintest halo above the display floor. Extraction must still
        // use scene units, even when exposure takes a dim source above one.
        const float exposure = strength > 2.f ? .75f : 2.f;
        glUniform1f(Uniform("u_exposure"), exposure);
        const auto render = [&](int stage, GLuint input, GLuint finer, int size, float gain) {
            Bind("u_scene", 0, input);
            Bind("u_bloom", 1, finer);
            glUniform1i(Uniform("u_bloomStage"), stage);
            glUniform1f(Uniform("u_bloomGain"), gain);
            const auto output = Image(size);
            Draw(output, size);
            return output;
        };
        if (HasFailure())
            return;
        const auto off = Red(render(0, hdr, hdr, Size, 0), Size);
        const auto display = [exposure](float radiance) {
            const float x = radiance * exposure;
            const float mapped = x * (2.51f * x + .03f) / (x * (2.43f * x + .59f) + .14f);
            return std::max(4.f / 255.f, std::pow(std::min(mapped, 1.f), 1.f / 2.2f));
        };
        EXPECT_NEAR(off[64 * Size + 64], display(strength), .001f);
        std::array<GLuint, 5> levels{};
        GLuint current = hdr;
        for (std::size_t i = 0; i < levels.size(); ++i)
            levels[i] = current = render(i ? 2 : 1, current, hdr, Size >> (i + 1), 0);
        // Every tap at the centre sees the same red value. The half-unit knee
        // keeps half the squared excess through 2, then joins the linear tail.
        const float excess = std::max(0.f, strength - 1.f);
        const float kept = excess <= 1.f ? .5f * excess * excess : excess - .5f;
        constexpr int half = Size / 2;
        const auto extracted = Red(levels.front(), half);
        EXPECT_FLOAT_EQ(extracted[32 * half + 32], kept);
        for (std::size_t i = levels.size() - 1; i > 0; --i)
            current = render(3, current, levels[i - 1], Size >> i, 0);
        const auto on = Red(render(0, hdr, current, Size, .08f), Size);
        if (strength > 1) {
            // The first dark pixel (68,64) samples the half-size blur at
            // (33.75,31.75) in texel-centre coordinates, with linear filtering.
            const auto blur = Red(current, half);
            const auto row = [&](std::size_t y) {
                return std::lerp(blur[y * half + 33], blur[y * half + 34], .75f);
            };
            const float spill = std::lerp(row(31), row(32), .75f);
            constexpr auto edge = 64 * Size + 68;
            EXPECT_GT(on[edge], off[edge]);
            EXPECT_NEAR(on[edge], display(.08f * spill), .0002f);
            if (strength == 8.f) {
                double halo = 0;
                for (std::size_t i = 0; i < on.size(); ++i)
                    if (source[4 * i] == 0.0f)
                        halo += on[i] - off[i];
                RecordProperty("halo_energy", std::to_string(halo));
                EXPECT_GT(halo, 1);
            }
        } else {
            EXPECT_TRUE(std::ranges::all_of(extracted, [](float value) { return value == 0; }));
            EXPECT_EQ(on, off);
        }
    }
}

TEST_F(ShaderScene, MaterialLinearReferenceAndOcclusionBlend) {
    const GLuint vertex = Compile(GL_VERTEX_SHADER, "static_asset.vert");
    const GLuint fragment = Compile(GL_FRAGMENT_SHADER, "static_asset.frag");
    program = glCreateProgram();
    if (vertex != 0) {
        glAttachShader(program, vertex);
    }
    if (fragment != 0) {
        glAttachShader(program, fragment);
    }
    glLinkProgram(program);
    glDeleteShader(vertex);
    glDeleteShader(fragment);
    ASSERT_NE(vertex, 0u);
    ASSERT_NE(fragment, 0u);
    GLint linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    std::array<char, 8192> log{};
    glGetProgramInfoLog(program, static_cast<GLsizei>(log.size()), nullptr, log.data());
    ASSERT_EQ(linked, GL_TRUE) << log.data();
    glUseProgram(program);
    constexpr std::array<float, 16> identity4{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    constexpr auto identity3 = std::to_array<float>({1, 0, 0, 0, 1, 0, 0, 0, 1});
    for (const auto* name : {"u_model", "u_view", "u_projection"}) {
        glUniformMatrix4fv(Uniform(name), 1, GL_FALSE, identity4.data());
    }
    for (const auto* name : {"u_normal", "u_normalView"}) {
        glUniformMatrix3fv(Uniform(name), 1, GL_FALSE, identity3.data());
    }
    for (int index = 0; index < 5; ++index) {
        const std::string name = "u_uv[" + std::to_string(index) + "]";
        glUniformMatrix3fv(Uniform(name.c_str()), 1, GL_FALSE, identity3.data());
    }
    glUniform4f(Uniform("u_baseFactor"), .5f, .5f, .5f, 1);
    glUniform3f(Uniform("u_emissiveFactor"), 0, 0, 0);
    glUniform1f(Uniform("u_metallicFactor"), .5f);
    glUniform1f(Uniform("u_roughnessFactor"), .5f);
    glUniform1f(Uniform("u_normalScale"), 1);
    glUniform1f(Uniform("u_occlusionStrength"), .5f);
    glUniform1f(Uniform("u_alphaCutoff"), .5f);
    glUniform1i(Uniform("u_mask"), 0);
    glUniform1i(Uniform("u_doubleSided"), 0);
    glUniform1i(Uniform("u_hasNormal"), 0);
    constexpr std::array<const char*, 5> samplers{
        "u_baseColor", "u_metallicRoughness", "u_normalMap", "u_occlusion", "u_emissive"};
    constexpr std::array<float, 4> texel{.25f, .5f, .75f, 1};
    glGenTextures(static_cast<GLsizei>(textures.size()), textures.data());
    for (std::size_t index = 0; index < textures.size(); ++index) {
        glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(index));
        glBindTexture(GL_TEXTURE_2D, textures[index]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, 1, 1, 0, GL_RGBA, GL_FLOAT, texel.data());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glUniform1i(Uniform(samplers[index]), static_cast<GLint>(index));
    }
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glGenTextures(static_cast<GLsizei>(attachments.size()), attachments.data());
    std::array<GLenum, 6> buffers{};
    for (std::size_t index = 0; index < attachments.size(); ++index) {
        glBindTexture(GL_TEXTURE_2D, attachments[index]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, Size, Size, 0, GL_RGBA, GL_FLOAT, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        buffers[index] = GL_COLOR_ATTACHMENT0 + static_cast<GLenum>(index);
        glFramebufferTexture2D(
            GL_FRAMEBUFFER, buffers[index], GL_TEXTURE_2D, attachments[index], 0);
    }
    // The framebuffer setup used the last sampler unit; restore its fixed input.
    glBindTexture(GL_TEXTURE_2D, textures.back());
    glDrawBuffers(static_cast<GLsizei>(buffers.size()), buffers.data());
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
    constexpr std::array<float, 24> vertices{-1, -1, 0, 0, 0,  1, 0, 0, 3, -1, 0, 0,
                                             0,  1,  2, 0, -1, 3, 0, 0, 0, 1,  0, 2};
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices.data(), GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 8 * sizeof(float), nullptr);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1,
                          3,
                          GL_FLOAT,
                          GL_FALSE,
                          8 * sizeof(float),
                          reinterpret_cast<const void*>(3 * sizeof(float)));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2,
                          2,
                          GL_FLOAT,
                          GL_FALSE,
                          8 * sizeof(float),
                          reinterpret_cast<const void*>(6 * sizeof(float)));
    glViewport(0, 0, Size, Size);
    constexpr std::array<float, 4> clear{-1, -1, -1, -1};
    for (int index = 0; index < 6; ++index) {
        glClearBufferfv(GL_COLOR, index, clear.data());
    }
    glDrawArrays(GL_TRIANGLES, 0, 3);
    std::array<float, PixelCount * 3> pixels{};
    glReadBuffer(GL_COLOR_ATTACHMENT2);
    glReadPixels(0, 0, Size, Size, GL_RGB, GL_FLOAT, pixels.data());
    for (std::size_t index = 0; index < pixels.size(); ++index) {
        ASSERT_TRUE(std::isfinite(pixels[index]));
        EXPECT_FLOAT_EQ(pixels[index], texel[index % 3] * .5f);
    }
    std::array<float, PixelCount * 2> material{};
    glReadBuffer(GL_COLOR_ATTACHMENT3);
    glReadPixels(0, 0, Size, Size, GL_RG, GL_FLOAT, material.data());
    for (std::size_t index = 0; index < PixelCount; ++index) {
        EXPECT_FLOAT_EQ(material[index * 2], .375f);
        EXPECT_FLOAT_EQ(material[index * 2 + 1], .625f);
    }
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    ASSERT_FALSE(HasFailure());
    Save("material", pixels);
    // Keep the original reference dry. The same framebuffer and texel are now
    // measured before lighting, including roughness which the RGB image omits.
    glReadBuffer(GL_COLOR_ATTACHMENT2);
    glDisableVertexAttribArray(1);
    const auto tile =
        [&](float up, float retention, float film, float pores, float dust = 0, float moss = 0) {
            return Tile(up, retention, film, pores, dust, moss);
        };
    glUniform1f(Uniform("u_occlusionStrength"), 0);
    glUniform1f(Uniform("u_roughnessFactor"), 1);
    // Capture one tile through the actual fixed-tick weather model. Each
    // phase keeps the same lighting, texture and geometric normal.
    Luminumbra::Systems::SurfaceHistory history;
    const auto capture = [&](const char* label) {
        const auto sample = tile(1, 1, history.film, history.pores, history.dust, history.moss);
        glReadPixels(0, 0, Size, Size, GL_RGB, GL_FLOAT, pixels.data());
        Save(label, pixels);
        return sample;
    };
    const auto dry = capture("surface-dry");
    for (int tick = 0; tick < 360; ++tick)
        history.Step({.rain = 1});
    const auto wet = capture("surface-rain");
    for (int tick = 0; tick < 600; ++tick)
        history.Step({.temperature = 1, .wind = 1, .sun = 1});
    const auto drying = capture("surface-drying");
    const auto sealed = tile(1, 0, 1, 1);
    const float darkening = 1 - wet[0] / dry[0];
    const float gloss = dry[3] - wet[3];
    RecordProperty("darkening", std::to_string(darkening));
    RecordProperty("roughness_drop", std::to_string(gloss));
    EXPECT_GT(darkening, .25f);
    EXPECT_LE(darkening, .45f);
    EXPECT_GT(gloss, .12f);
    EXPECT_LE(gloss, .30f);
    RecordProperty("porous_sealed_albedo_difference", std::to_string(sealed[0] - wet[0]));
    RecordProperty("porous_sealed_roughness_difference", std::to_string(sealed[3] - wet[3]));
    EXPECT_GT(sealed[0] - wet[0], .015f);
    EXPECT_GT(sealed[3] - wet[3], .04f);
    EXPECT_GT(drying[0], wet[0]);
    EXPECT_LT(drying[0], dry[0]);
    EXPECT_GT(drying[3], wet[3]);
    EXPECT_LT(drying[3], dry[3]);
    EXPECT_EQ(tile(-1, 1, 1, 1), dry);
    EXPECT_EQ(tile(1, 1, 0, 0), dry);
    // The regional sample overrides a dry global history inside its
    // window and falls back to global away from the anchor.
    std::array<float, 16> rain{};
    rain.fill(1);
    glUniformMatrix4fv(Uniform("u_surfaceFilm"), 1, GL_FALSE, rain.data());
    glUniform3f(Uniform("u_surfaceGrid"), -1, -1, 1);
    EXPECT_EQ(tile(1, 1, 0, 0), wet);
    glUniform3f(Uniform("u_surfaceGrid"), 10, 10, 1);
    EXPECT_EQ(tile(1, 1, 0, 0), dry);
    glUniform3f(Uniform("u_surfaceGrid"), 0, 0, 0);
    const auto dusty = tile(1, 1, 0, 0, 1);
    RecordProperty("dust_red_gain", std::to_string(dusty[0] - dry[0]));
    EXPECT_GT(dusty[0], dry[0] + .01f);
    EXPECT_LT(dusty[0], dry[0] + .06f);
    EXPECT_EQ(tile(0, 1, 0, 0, 1), dry);
    EXPECT_EQ(tile(1, 1, 1, 1, 1), wet);
    EXPECT_EQ(tile(0, 1, 1, 1, 0, 1), tile(0, 1, 1, 1));
    glUniform1f(Uniform("u_occlusionStrength"), 1);
    const auto shaded = tile(0, 1, 1, 1);
    const auto mossy = tile(0, 1, 1, 1, 0, 1);
    RecordProperty("moss_blue_drop", std::to_string(shaded[2] - mossy[2]));
    EXPECT_LT(mossy[2], shaded[2] - .01f);
    EXPECT_GT(mossy[2], shaded[2] * .81f);
    EXPECT_EQ(tile(-1, 1, 1, 1, 0, 1), dry);
    EXPECT_EQ(tile(0, 1, 0, 0, 0, 1), dry);
    glUniform4f(glGetUniformLocation(program, "u_surfaceRoof"), -1, -1, 2, 1);
    constexpr auto roof = std::to_array<float>({5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5});
    glUniformMatrix4fv(glGetUniformLocation(program, "u_surfaceHeights"), 1, GL_FALSE, roof.data());
    EXPECT_EQ(tile(1, 1, 1, 1), dry);
    SnowFireAndFrost(dry);
    GroundContact(dry);
    SurfaceGrain();
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    ASSERT_FALSE(HasFatalFailure());
    ResetTargets();
    NormalDecode();
    ASSERT_FALSE(HasFatalFailure());
    LeafLight();
}

TEST_F(ShaderScene, TreeImpostorAtlasCutout) {
    const GLuint vertex = Compile(GL_VERTEX_SHADER, "tree_impostor.vert");
    const GLuint fragment = Compile(GL_FRAGMENT_SHADER, "tree_impostor.frag");
    ASSERT_NE(vertex, 0u);
    ASSERT_NE(fragment, 0u);
    program = glCreateProgram();
    glAttachShader(program, vertex);
    glAttachShader(program, fragment);
    glLinkProgram(program);
    glDeleteShader(vertex);
    glDeleteShader(fragment);
    GLint linked = GL_FALSE;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    ASSERT_EQ(linked, GL_TRUE);
    glUseProgram(program);
    constexpr std::array<float, 16> identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    glUniformMatrix4fv(Uniform("u_view"), 1, GL_FALSE, identity.data());
    glUniformMatrix4fv(Uniform("u_proj"), 1, GL_FALSE, identity.data());
    glUniform3f(Uniform("u_cameraPos"), 0, 0, 2);
    glUniform3f(Uniform("u_center"), 0, 0, 0);
    glUniform1f(Uniform("u_radius"), 1);
    glUniform1f(Uniform("u_grid"), 2);
    glUniform1f(Uniform("u_materialId"), 4.f / 255.f);
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    // Disabled matrix attributes supply the one fixed instance without buffers.
    for (GLuint column = 0; column < 4; ++column) {
        glVertexAttrib4fv(column, identity.data() + static_cast<std::size_t>(column) * 4);
    }
    glVertexAttrib4f(4, 1, 1, 1, 1);
    glGenTextures(static_cast<GLsizei>(textures.size()), textures.data());
    // 2x2 tiles, each 4x4 texels. Only the selected (+Z) tile (1,1) has
    // transparent, just-below-cutoff, exact-cutoff and opaque texels. Other
    // tiles are opaque red, making a wrong octahedral tile selection visible.
    std::array<float, 256> atlas{};
    std::array<float, 256> normals{};
    constexpr std::array<float, 4> alpha{0, .499f, .5f, 1};
    for (int y = 0; y < 8; ++y) {
        for (int x = 0; x < 8; ++x) {
            const auto offset = (static_cast<std::size_t>(y) * 8 + static_cast<std::size_t>(x)) * 4;
            const bool selected = x >= 4 && y >= 4;
            const float coverage = selected ? alpha[static_cast<std::size_t>((x + y) % 4)] : 1;
            atlas[offset] = (selected ? .25f : 1.f) * coverage;
            atlas[offset + 1] = selected ? .5f * coverage : 0;
            atlas[offset + 2] = selected ? .75f * coverage : 0;
            atlas[offset + 3] = coverage;
            normals[offset] = .5f * coverage;
            normals[offset + 1] = .5f * coverage;
            normals[offset + 2] = .75f * coverage;
            normals[offset + 3] = coverage;
        }
    }
    for (int unit = 0; unit < 2; ++unit) {
        glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(unit));
        glBindTexture(GL_TEXTURE_2D, textures[static_cast<std::size_t>(unit)]);
        glTexImage2D(GL_TEXTURE_2D,
                     0,
                     GL_RGBA32F,
                     8,
                     8,
                     0,
                     GL_RGBA,
                     GL_FLOAT,
                     unit == 0 ? atlas.data() : normals.data());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glUniform1i(Uniform(unit == 0 ? "u_albedo" : "u_normal"), unit);
    }
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glGenTextures(static_cast<GLsizei>(attachments.size()), attachments.data());
    std::array<GLenum, 6> buffers{};
    for (std::size_t index = 0; index < attachments.size(); ++index) {
        glBindTexture(GL_TEXTURE_2D, attachments[index]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, Size, Size, 0, GL_RGBA, GL_FLOAT, nullptr);
        buffers[index] = GL_COLOR_ATTACHMENT0 + static_cast<GLenum>(index);
        glFramebufferTexture2D(
            GL_FRAMEBUFFER, buffers[index], GL_TEXTURE_2D, attachments[index], 0);
    }
    glBindTexture(GL_TEXTURE_2D, textures[1]);
    glDrawBuffers(static_cast<GLsizei>(buffers.size()), buffers.data());
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
    constexpr std::array<float, 4> background{.0625f, .125f, .1875f, .25f};
    for (int index = 0; index < 6; ++index) {
        glClearBufferfv(GL_COLOR, index, background.data());
    }
    glViewport(0, 0, Size, Size);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    // Check all six attachments: discard must preserve even outputs assigned
    // before the discard, including gAuthoredSurface. Coverage is exactly 50%.
    std::array<float, PixelCount * 4> values{};
    std::array<float, PixelCount * 3> pixels{};
    constexpr std::array<std::size_t, 6> outputComponents{3, 4, 4, 2, 2, 4};
    for (int attachment = 0; attachment < 6; ++attachment) {
        glReadBuffer(GL_COLOR_ATTACHMENT0 + static_cast<GLenum>(attachment));
        glReadPixels(0, 0, Size, Size, GL_RGBA, GL_FLOAT, values.data());
        for (int y = 0; y < Size; ++y) {
            for (int x = 0; x < Size; ++x) {
                const auto pixel = static_cast<std::size_t>(y) * static_cast<std::size_t>(Size) +
                                   static_cast<std::size_t>(x);
                const bool discarded = (x / 32 + y / 32) % 4 < 2;
                for (std::size_t channel = 0; channel < 4; ++channel) {
                    const float value = values[pixel * 4 + channel];
                    // Surviving vec2/vec3 outputs do not define the unused
                    // RGBA components. Discard preserves all cleared channels.
                    if (discarded ||
                        channel < outputComponents[static_cast<std::size_t>(attachment)]) {
                        ASSERT_TRUE(std::isfinite(value));
                    }
                    if (discarded) {
                        EXPECT_FLOAT_EQ(value, background[channel]);
                    } else if (attachment == 2) {
                        constexpr std::array<float, 4> expected{.25f, .5f, .75f, .75f};
                        EXPECT_FLOAT_EQ(value, expected[channel]);
                    }
                    if (attachment == 2 && channel < 3) {
                        pixels[pixel * 3 + channel] = value;
                    }
                }
            }
        }
    }
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    ASSERT_FALSE(HasFailure());
    Save("tree-cutout", pixels);
}

// Continue the Soil/Grass draw with a known water surface and synthetic mip
// levels. The saved reference stays independent of contact and texture detail.
void ShaderScene::TerrainDetail() {
    using Luminumbra::Rendering::GroundPatch;
    const auto read = [](int x, int y) {
        glm::vec4 sample;
        glReadPixels(x, y, 1, 1, GL_RGBA, GL_FLOAT, &sample);
        return sample;
    };
    const auto dry = read(64, 64);
    constexpr float grass = 64.5f / Size;
    EXPECT_NEAR(dry.a, .9f - .1f * grass, 1e-5f);
    constexpr int side = GroundPatch::side;
    const float packed = GroundPatch::BankHeight(.25f, .25f);
    std::vector<glm::vec4> ground(side * side, glm::vec4(0, 0, 0, packed));
    glActiveTexture(GL_TEXTURE14);
    glBindTexture(GL_TEXTURE_2D, textures[2]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, side, side, 0, GL_RGBA, GL_FLOAT, ground.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    for (int y : {16, 64, 80, 104, 127}) {
        SCOPED_TRACE(y);
        const float height = (static_cast<float>(y) + .5f) * 2 / Size - 1;
        const float wet = std::clamp(.25f - height + .65f, 0.f, 1.f);
        const auto bank = read(64, y);
        const glm::vec3 expected = glm::vec3(dry) * (1.f - .42f * wet);
        EXPECT_LT(glm::distance(glm::vec3(bank), expected), 1e-5f);
        EXPECT_NEAR(bank.a, dry.a * (1.f - .48f * wet), 1e-5f);
    }
    // Only the positive-X half of the footprint stays wet across the wrap.
    const glm::vec4 absent(0, 0, 0, GroundPatch::unknown);
    std::fill(ground.begin(), ground.end(), absent);
    ground[0].a = packed;
    ground[(side - 1) * side].a = packed;
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, side, side, GL_RGBA, GL_FLOAT, ground.data());
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    EXPECT_NEAR(read(64, 16).a, dry.a * (1.f - .48f * (.5f + 1.f / Size)), 1e-5f);
    // A wet riverbed four metres overhead must leave this cave dry.
    const glm::vec4 overhead(0, 0, 0, GroundPatch::BankHeight(4, 4.5f));
    std::fill(ground.begin(), ground.end(), overhead);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, side, side, GL_RGBA, GL_FLOAT, ground.data());
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    EXPECT_LT(glm::distance(read(64, 64), dry), 1e-5f);
    glBindTexture(GL_TEXTURE_2D, 0);

    // The sharp Soil sample lies in a hollow, while Grass matches its local
    // mean. Test normalization via roughness, independent of the albedo tint.
    glActiveTexture(GL_TEXTURE1);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
    for (int mip = 0, width = 8; width > 0; ++mip, width /= 2) {
        const auto count = static_cast<std::size_t>(width * width);
        std::vector<glm::vec4> image(3 * count, glm::vec4(.25f));
        std::fill_n(image.begin(), count, glm::vec4(.5f, .5f, 1, 1));
        if (mip == 0)
            std::fill_n(image.data() + count, count, glm::vec4(.125f));
        glTexImage3D(GL_TEXTURE_2D_ARRAY,
                     mip,
                     GL_RGBA32F,
                     width,
                     width,
                     3,
                     0,
                     GL_RGBA,
                     GL_FLOAT,
                     image.data());
    }
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    EXPECT_NEAR(read(64, 64).a, .9f - .1f * grass / (1.f - .175f), 1e-5f);
    glUniform1f(Uniform("u_lodBias"), -.5f);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    EXPECT_NEAR(read(64, 64).a, dry.a, 1e-5f);
    glUniform1f(Uniform("u_lodBias"), 0);

    // One-metre stripes repeat at the two pixels below. Only the rotated
    // projection crosses the stripe edge. Sand's existing finer layer samples
    // the same half at both positions.
    std::array<glm::vec4, 64> stripes{};
    for (std::size_t i = 0; i < stripes.size(); ++i)
        stripes[i] = glm::vec4(i % 8 < 4 ? .125f : .375f);
    glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, 1, 8, 8, 1, GL_RGBA, GL_FLOAT, stripes.data());
    glActiveTexture(GL_TEXTURE0);
    constexpr auto column = std::to_array<glm::vec4>(
        {{0, .8f, 1, 0}, {1 / 255.f, 0, 1 / 64.f, 1}, {0, 1, 0, 0}, {1, 1, 1, 1}});
    glDisableVertexAttribArray(2);
    glm::mat4 projection(1);
    projection[2][2] = .001f;
    glUniformMatrix4fv(Uniform("projection"), 1, GL_FALSE, &projection[0][0]);
    const auto difference = [&](float distance, bool flat) {
        glm::mat4 model(1);
        if (flat) {
            // Lay the quad in XZ and look straight down at it.
            model[1] = glm::vec4(0, 0, -1, 0);
            model[2] = glm::vec4(0, 1, 0, 0);
            glVertexAttrib3f(1, 0, 0, 1);
        } else {
            // Keep the bank's up normal to isolate XY detail from slope substitution.
            glVertexAttrib3f(1, 0, 1, 0);
        }
        glm::mat4 view = glm::transpose(model);
        view[3][2] = -distance;
        const glm::mat3 normalView(view);
        glUniformMatrix4fv(Uniform("model"), 1, GL_FALSE, &model[0][0]);
        glUniformMatrix4fv(Uniform("view"), 1, GL_FALSE, &view[0][0]);
        glUniformMatrix3fv(Uniform("u_normalViewMatrix"), 1, GL_FALSE, &normalView[0][0]);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        return std::abs(read(86, 64).r - read(22, 64).r);
    };
    for (int id = 1; id <= 5; ++id) {
        SCOPED_TRACE(id);
        glTexSubImage2D(GL_TEXTURE_2D, 0, id, 0, 1, 4, GL_RGBA, GL_FLOAT, column.data());
        glVertexAttribI1ui(2, static_cast<GLuint>(id));
        for (const bool flat : {false, true}) {
            SCOPED_TRACE(flat);
            EXPECT_LT(difference(90, flat), 1e-5f);
            EXPECT_GT(difference(2, flat), .01f);
        }
    }
    glUniform1i(Uniform("u_macroRockOverlay"), 0);
    EXPECT_LT(difference(2, true), 1e-5f);
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(ShaderScene, TerrainMaterialTransition) {
    const GLuint vertex = Compile(GL_VERTEX_SHADER, "g_buffer.vert");
    const GLuint fragment = Compile(GL_FRAGMENT_SHADER, "g_buffer.frag");
    ASSERT_NE(vertex, 0u);
    ASSERT_NE(fragment, 0u);
    program = Link(vertex, fragment);
    ASSERT_NE(program, 0u);
    glUseProgram(program);
    constexpr std::array<float, 16> identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    constexpr std::array<float, 9> rotation{1, 0, 0, 0, 1, 0, 0, 0, 1};
    for (const char* name : {"model", "view", "projection", "u_prev_view_proj"}) {
        glUniformMatrix4fv(Uniform(name), 1, GL_FALSE, identity.data());
    }
    for (const char* name : {"normalMatrix", "u_normalViewMatrix"}) {
        glUniformMatrix3fv(Uniform(name), 1, GL_FALSE, rotation.data());
    }
    glUniform1i(Uniform("u_materialLUT"), 0);
    for (const char* name : {"u_terrainTextures",
                             "u_terrainNormals",
                             "u_terrainRoughness",
                             "u_skinnedTextures",
                             "u_staticSurface"}) {
        glUniform1i(Uniform(name), 1);
    }
    glUniform1i(Uniform("u_skinnedAlbedoLayer"), -1);
    glUniform1i(Uniform("u_skinnedNormalLayer"), -1);
    glUniform1i(Uniform("u_macroRockOverlay"), 0);
    // Suppress the later macro mottle; isolate interpolated terrain coverage.
    glUniform1i(Uniform("u_staticSurfaceLayer"), 0);
    glUniform1i(Uniform("u_forceFlat"), 0);
    glGenTextures(static_cast<GLsizei>(textures.size()), textures.data());
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, textures[0]);
    // Zero has_texture selects the shader's constant Stone/Sand reflectances.
    // Four rows, 256 entries; no external assets or filtering dependencies.
    std::array<float, 256 * 4 * 4> lut{};
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, 256, 4, 0, GL_RGBA, GL_FLOAT, lut.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D_ARRAY, textures[1]);
    constexpr std::array<float, 4> unused{};
    glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA32F, 1, 1, 1, 0, GL_RGBA, GL_FLOAT, unused.data());
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    struct Vertex {
        std::array<float, 3> position;
        std::uint32_t material;
    };
    constexpr std::array<Vertex, 4> vertices{
        Vertex{{-1, -1, 0}, 1}, Vertex{{1, -1, 0}, 4}, Vertex{{-1, 1, 0}, 1}, Vertex{{1, 1, 0}, 4}};
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices.data(), GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex), nullptr);
    glVertexAttrib3f(1, 0, 0, 1);
    glEnableVertexAttribArray(2);
    glVertexAttribIPointer(2,
                           1,
                           GL_UNSIGNED_INT,
                           sizeof(Vertex),
                           reinterpret_cast<const void*>(offsetof(Vertex, material)));
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glGenTextures(static_cast<GLsizei>(attachments.size()), attachments.data());
    std::array<GLenum, 6> buffers{};
    glActiveTexture(GL_TEXTURE2);
    for (std::size_t index = 0; index < attachments.size(); ++index) {
        glBindTexture(GL_TEXTURE_2D, attachments[index]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, Size, Size, 0, GL_RGBA, GL_FLOAT, nullptr);
        buffers[index] = GL_COLOR_ATTACHMENT0 + static_cast<GLenum>(index);
        glFramebufferTexture2D(
            GL_FRAMEBUFFER, buffers[index], GL_TEXTURE_2D, attachments[index], 0);
    }
    glDrawBuffers(static_cast<GLsizei>(buffers.size()), buffers.data());
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
    glViewport(0, 0, Size, Size);
    constexpr std::array<float, 4> clear{-1, -1, -1, -1};
    glClearBufferfv(GL_COLOR, 2, clear.data());
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    std::array<float, PixelCount * 3> pixels{};
    glReadBuffer(GL_COLOR_ATTACHMENT2);
    glReadPixels(0, 0, Size, Size, GL_RGB, GL_FLOAT, pixels.data());
    for (const float value : pixels) {
        ASSERT_TRUE(std::isfinite(value));
    }
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    ASSERT_FALSE(HasFailure());
    Save("terrain-blend", pixels);
    // Creature coat: the hair direction and strength reach the finish lane, and
    // bare skin writes exactly what it did before.
    const auto lane = [](GLenum attachment) {
        std::array<float, 4> value{};
        glReadBuffer(attachment);
        glReadPixels(Size / 2, Size / 2, 1, 1, GL_RGBA, GL_FLOAT, value.data());
        return value;
    };
    const auto bareNormal = lane(GL_COLOR_ATTACHMENT1);
    const auto bareSurface = lane(GL_COLOR_ATTACHMENT5);
    EXPECT_EQ(bareSurface[3], 0);
    glUniform4f(Uniform("u_coat"), 0, -.6f, -.8f, .8f);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    const auto coatNormal = lane(GL_COLOR_ATTACHMENT1);
    EXPECT_EQ(lane(GL_COLOR_ATTACHMENT5)[3], 2560 + 2 * 204);
    EXPECT_EQ(coatNormal[0], bareNormal[0]);
    EXPECT_EQ(coatNormal[1], bareNormal[1]);
    // The axis across the hairs is world X here, which encodes to an edge centre.
    EXPECT_NEAR(std::abs(coatNormal[2] - .5f), .5f, 1e-5f);
    EXPECT_NEAR(coatNormal[3], .5f, 1e-5f);
    glUniform4f(Uniform("u_coat"), 0, 0, -1, .8f);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    EXPECT_EQ(lane(GL_COLOR_ATTACHMENT5), bareSurface) << "hair end-on has no direction";
    glUniform4f(Uniform("u_coat"), 0, 0, 0, 0);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    EXPECT_EQ(lane(GL_COLOR_ATTACHMENT1), bareNormal);
    EXPECT_EQ(lane(GL_COLOR_ATTACHMENT5), bareSurface);
    glReadBuffer(GL_COLOR_ATTACHMENT2);
    // Use the production terrain blend with the same dry reflectance on
    // adjacent faces. Only the orientation and water history change.
    glActiveTexture(GL_TEXTURE0);
    for (std::size_t id = 1; id <= 5; ++id) {
        lut[4 * id + 1] = .8f;
        lut[4 * id + 2] = 1;
    }
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 4, GL_RGBA, GL_FLOAT, lut.data());
    const auto roughness = [&](float y, float z, float water) {
        glVertexAttrib3f(1, 0, y, z);
        glUniform4f(glGetUniformLocation(program, "u_surfaceHistory"), water, water, 0, 0);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        std::array<float, 4> result{};
        glReadPixels(64, 64, 1, 1, GL_RGBA, GL_FLOAT, result.data());
        return result[3];
    };
    const float pool = roughness(1, 0, 1);
    const float steep = roughness(.6f, .8f, 1);
    RecordProperty("flat_roughness", std::to_string(pool));
    RecordProperty("steep_roughness", std::to_string(steep));
    EXPECT_GE(pool, .05f);
    EXPECT_LE(pool, .12f);
    EXPECT_GT(steep, .5f);
    EXPECT_LT(steep, .8f);
    EXPECT_GT(roughness(1, 0, .4f), .5f);
    EXPECT_FLOAT_EQ(roughness(1, 0, 0), .8f);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    ASSERT_FALSE(HasFatalFailure());

    // Across the pond bank, Soil gives way to Grass along X. World Y spans
    // -1 to +1 m. Use the linear means, layers and tints from materials.json.
    constexpr std::array<Vertex, 4> bank{
        Vertex{{-1, -1, 0}, 2}, Vertex{{1, -1, 0}, 3}, Vertex{{-1, 1, 0}, 2}, Vertex{{1, 1, 0}, 3}};
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(bank), bank.data());
    glVertexAttrib3f(1, 0, 1, 0);
    glUniform1i(Uniform("u_macroRockOverlay"), 1);
    constexpr auto columns = std::to_array<glm::vec4>({
        {0, .9f, 1, 0},
        {0, .8f, 1, 0}, // surface properties
        {1 / 255.f, 0, 3 / 64.f, 1},
        {2 / 255.f, 0, 3 / 64.f, 1}, // texture layers
        {0, 1, 0, 0},
        {0, 1, 0, 0}, // scale
        {.92f, .88f, .82f, 1},
        {.86f, 1, .82f, 1}, // tint
    });
    glActiveTexture(GL_TEXTURE0);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 2, 0, 2, 4, GL_RGBA, GL_FLOAT, columns.data());
    constexpr auto layers = std::to_array<glm::vec4>({
        {.5f, .5f, 1, 1}, // flat normal
        {.110f, .063f, .039f, 1},
        {.062f, .086f, .024f, 1},
    });
    glActiveTexture(GL_TEXTURE1);
    glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA32F, 1, 1, 3, 0, GL_RGBA, GL_FLOAT, layers.data());
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glReadPixels(0, 0, Size, Size, GL_RGB, GL_FLOAT, pixels.data());
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    const auto albedo = [&](std::size_t x, std::size_t y) {
        const auto i = 3 * (y * Size + x);
        return glm::vec3(pixels[i], pixels[i + 1], pixels[i + 2]);
    };
    TerrainDetail();
    ASSERT_FALSE(HasFatalFailure());
    ReleaseDraw();

    // The high ecology camera starts at TOD .05 in midwinter. Read the full
    // precision sky-view SSBO from the production kernels before RGB16F upload.
    namespace R = Luminumbra::Rendering;
    const auto sun = R::ComputeSunGeometry(.05f, -R::kSeasonalTiltAmplitude);
    const auto tint = R::SeasonPaletteTint(-1);
    SkyLuts(-sun.direction);
    ASSERT_FALSE(HasFatalFailure());
    std::vector<glm::vec3> sky(SkyWidth * SkyHeight);
    static_assert(sizeof(glm::vec3) == 3 * sizeof(float));
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, vbo);
    glGetBufferSubData(
        GL_SHADER_STORAGE_BUFFER, 0, SkyWidth * SkyHeight * 3 * sizeof(float), sky.data());
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    glm::vec3 integral(0);
    float weight = 0;
    for (std::size_t row = 0; row < SkyHeight / 2; ++row) {
        const float theta = (static_cast<float>(row) + .5f) / SkyHeight * glm::pi<float>();
        const float w = std::cos(theta) * std::sin(theta);
        for (std::size_t col = 0; col < SkyWidth; ++col) {
            integral += sky[row * SkyWidth + col] * w;
            weight += w;
        }
    }
    const auto ambient = R::ComputeSkyAmbient(integral / weight * glm::pi<float>(),
                                              R::NightAmbientColor(1, -sun.upFactor),
                                              tint,
                                              sun.sunIntensity,
                                              sun.upFactor);
    // Reject a missing LUT or a different daylight stimulus. The dome and
    // atmosphere still carry the original blue-rich integral.
    ASSERT_GT(ambient.r, 0);
    EXPECT_NEAR(ambient.b / ambient.r, 4.05f, .05f);
    // Flat ground receives the full hemisphere and 20% of the daytime key.
    // Check linear diffuse light before the filmic grade.
    // GPU initialization uses identity CPU transmittance for the direct sun.
    const auto key =
        R::SunBaseHue() * R::SunIrradiance(glm::vec3(1), glm::vec3(1), sun.upFactor) * tint;
    const auto light = R::SurfaceSkyAmbient(ambient, sun.elevationRad) + .2f * key;
    const glm::vec3 drySoil(.110f * .92f, .063f * .88f, .039f * .82f);
    const glm::vec3 grass(.062f * .86f, .086f, .024f * .82f);
    for (const auto y : {16u, 56u, 64u, 72u, 127u}) {
        SCOPED_TRACE(y); // submerged, waterline and dry control
        const glm::vec3 soil = albedo(0, y);
        EXPECT_LT(glm::length(soil - glm::mix(drySoil, grass, .5f / Size)), 1e-5f);
        EXPECT_LT(glm::length(albedo(64, y) - glm::mix(drySoil, grass, 64.5f / Size)), 1e-5f);
        const auto lit = soil * light;
        EXPECT_GE(lit.r, lit.g);
        EXPECT_GE(lit.g, lit.b);
    }
    ASSERT_FALSE(HasFailure());
    ReleaseDraw();
    ShrubLeafReflectanceCutoutAndScaledNormals();
    ASSERT_FALSE(HasFatalFailure());
    ResetTargets();
    DepthConventions();
    ASSERT_FALSE(HasFatalFailure());
    ResetTargets();
    PostEdge();
    ASSERT_FALSE(HasFatalFailure());
    ResetTargets();
    SharpenChroma();
    ASSERT_FALSE(HasFatalFailure());
    ResetTargets();
    ComputeReadback();
    ASSERT_FALSE(HasFatalFailure());
    ResetTargets();
    CreatureCoatHighlight();
    ASSERT_FALSE(HasFatalFailure());
    ResetTargets();
    MetalFilmReflectance();
}

// Filmed metal follows the reference conductor interface, and a dielectric film
// keeps the pearl response it has always had.
void ShaderScene::MetalFilmReflectance() {
    const auto lighting = Expand(Source("res/shaders/lighting_pass.frag"));
    const auto declarations = lighting.find("const int COAT =");
    const auto reader = lighting.find("void readFinish(");
    ASSERT_NE(declarations, std::string::npos);
    ASSERT_NE(reader, std::string::npos);
    Kernel("#version 450 core\nvoid main() { gl_Position = vec4(gl_VertexID == 1 ? 3 : -1, "
           "gl_VertexID == 2 ? 3 : -1, 0, 1); }",
           "#version 450 core\nout vec3 color;\nconst float PI = 3.14159265359;\n"
           "uniform float metal;\nuniform float cosine;\n" +
               lighting.substr(declarations, reader - declarations) +
               Helper(lighting, "vec3 filmReflectance(") +
               "void main() { finish.layer = vec4(.8, 1.4, 420, 0);\n"
               "color = filmReflectance(vec3(.5), cosine, metal); }",
           1,
           GL_RGB32F);
    ASSERT_FALSE(HasFatalFailure());
    using namespace Luminumbra::Rendering::SurfaceStateModel;
    for (const float cosine : {1.f, .7f, .3f}) {
        std::array<float, 3> color{};
        glUniform1f(Uniform("cosine"), cosine);
        glUniform1f(Uniform("metal"), 1);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glReadPixels(Size / 2, Size / 2, 1, 1, GL_RGB, GL_FLOAT, color.data());
        MetalFilm film;
        film.metallic = 1;
        film.strength = .8f;
        film.ior = 1.4f;
        film.thickness_nm = 420;
        const auto tint = Iridescence({}, film, cosine);
        for (std::size_t i = 0; i < 3; ++i) {
            EXPECT_NEAR(color[i], .5f * tint[i], 2e-3f);
            EXPECT_LE(color[i], .5f) << "a metal film must not add light";
        }
        glUniform1f(Uniform("metal"), 0);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glReadPixels(Size / 2, Size / 2, 1, 1, GL_RGB, GL_FLOAT, color.data());
        const float path = 840 * std::sqrt(1.4f * 1.4f - 1 + cosine * cosine);
        constexpr std::array<float, 3> wavelengths{650, 530, 460};
        for (std::size_t i = 0; i < 3; ++i)
            EXPECT_NEAR(
                color[i], .5f * (1 + .68f * std::cos(6.2831853f * path / wavelengths[i])), 2e-3f);
    }
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
}

// The lighting pass must read the lane the G-buffer writes, then stretch the
// highlight across the hairs exactly as the reference distribution does.
void ShaderScene::CreatureCoatHighlight() {
    const auto lighting = Expand(Source("res/shaders/lighting_pass.frag"));
    const auto declarations = lighting.find("const int COAT =");
    const auto reader = lighting.find("void readFinish(");
    ASSERT_NE(declarations, std::string::npos);
    ASSERT_NE(reader, std::string::npos);
    Kernel("#version 450 core\nvoid main() { gl_Position = vec4(gl_VertexID == 1 ? 3 : -1, "
           "gl_VertexID == 2 ? 3 : -1, 0, 1); }",
           "#version 450 core\nout vec3 color;\nconst float PI = 3.14159265359;\n"
           "const mat4 u_inverseView = mat4(1);\n" +
               Helper(lighting, "vec2 octWrap(") + Helper(lighting, "vec3 decode_octahedral(") +
               lighting.substr(declarations, reader - declarations) +
               Helper(lighting, "void readFinish(") + Helper(lighting, "float coatGGX(") + R"GLSL(
void main() {
    vec3 N = vec3(0, 0, 1);
    readFinish(2968.0, vec2(1, .5), N);
    vec3 across = vec3(.6, 0, .8), along = vec3(0, .6, .8);
    color = vec3(coatGGX(N, across, .8, .25), coatGGX(N, along, .8, .25),
                 float(finish.kind) + finish.layer.w * .5);
}
)GLSL",
           1,
           GL_RGB32F);
    ASSERT_FALSE(HasFatalFailure());
    glDrawArrays(GL_TRIANGLES, 0, 3);
    std::array<float, 3> color{};
    glReadPixels(Size / 2, Size / 2, 1, 1, GL_RGB, GL_FLOAT, color.data());
    using namespace Luminumbra::Rendering::SurfaceStateModel;
    const auto axes = Anisotropy({}, .5f, .8f);
    EXPECT_NEAR(color[0], Distribution(axes, .6f, 0, .8f), .01f);
    EXPECT_NEAR(color[1], Distribution(axes, 0, .6f, .8f), .01f);
    EXPECT_GT(color[0], 4 * color[1]);
    EXPECT_NEAR(color[2], 9.4f, 1e-4f);
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
}

void ShaderScene::ShrubLeafReflectanceCutoutAndScaledNormals() {
    const GLuint vertex = Compile(GL_VERTEX_SHADER, "instanced_mesh.vert");
    const GLuint fragment = Compile(GL_FRAGMENT_SHADER, "g_buffer.frag");
    ASSERT_NE(vertex, 0u);
    ASSERT_NE(fragment, 0u);
    program = Link(vertex, fragment);
    ASSERT_NE(program, 0u);
    glUseProgram(program);
    constexpr std::array<float, 16> identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    constexpr std::array<float, 9> rotation{1, 0, 0, 0, 1, 0, 0, 0, 1};
    for (const char* name : {"view", "u_prev_view_proj"}) {
        glUniformMatrix4fv(Uniform(name), 1, GL_FALSE, identity.data());
    }
    glUniformMatrix3fv(Uniform("u_normalViewMatrix"), 1, GL_FALSE, rotation.data());
    glUniform1i(Uniform("u_materialId"), 3);
    glUniform1i(Uniform("u_forceFlat"), 1);
    glUniform1i(Uniform("u_skinnedAlbedoLayer"), -1);
    glUniform1i(Uniform("u_skinnedNormalLayer"), -1);
    // Isolate the authored reflectance from world-position macro mottling.
    glUniform1i(Uniform("u_staticSurfaceLayer"), 0);
    glUniform1i(Uniform("u_materialLUT"), 0);
    for (const char* name : {"u_terrainTextures",
                             "u_terrainNormals",
                             "u_terrainRoughness",
                             "u_skinnedTextures",
                             "u_staticNormals",
                             "u_staticSurface"}) {
        glUniform1i(Uniform(name), 1);
    }
    glGenTextures(static_cast<GLsizei>(textures.size()), textures.data());
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, textures[0]);
    std::array<float, 256 * 4 * 4> lut{};
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, 256, 4, 0, GL_RGBA, GL_FLOAT, lut.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D_ARRAY, textures[1]);
    constexpr std::array<float, 4> unused{};
    glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA32F, 1, 1, 1, 0, GL_RGBA, GL_FLOAT, unused.data());
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    constexpr std::array<float, 20> vertices{-1, -1, 0, 0, 0, 1, -1, 0, 1, 0,
                                             -1, 1,  0, 0, 1, 1, 1,  0, 1, 1};
    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices.data(), GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), nullptr);
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2,
                          2,
                          GL_FLOAT,
                          GL_FALSE,
                          5 * sizeof(float),
                          reinterpret_cast<const void*>(3 * sizeof(float)));
    glVertexAttrib3f(1, 1, 1, 1);
    glVertexAttrib3f(7, 1, 1, 1);
    glVertexAttrib4f(10, 0, 0, 0, 0); // an unbound vec4 would read one in w
    glVertexAttrib4f(11, 0, 0, 0, 0);
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glGenTextures(static_cast<GLsizei>(attachments.size()), attachments.data());
    std::array<GLenum, 6> buffers{};
    glActiveTexture(GL_TEXTURE2);
    for (std::size_t index = 0; index < attachments.size(); ++index) {
        glBindTexture(GL_TEXTURE_2D, attachments[index]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, Size, Size, 0, GL_RGBA, GL_FLOAT, nullptr);
        buffers[index] = GL_COLOR_ATTACHMENT0 + static_cast<GLenum>(index);
        glFramebufferTexture2D(
            GL_FRAMEBUFFER, buffers[index], GL_TEXTURE_2D, attachments[index], 0);
    }
    glDrawBuffers(static_cast<GLsizei>(buffers.size()), buffers.data());
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
    constexpr std::array<float, 4> background{.0625f, .125f, .1875f, .25f};
    for (int index = 0; index < 6; ++index) {
        glClearBufferfv(GL_COLOR, index, background.data());
    }
    // Two scale rows, four panels: default grass, closed hull, front/back cards.
    // Compensating projection keeps the same pixel-centre UVs at either scale.
    for (int row = 0; row < 2; ++row) {
        auto instance = identity;
        instance[5] = row == 0 ? 2.f : 1.f;
        auto projection = identity;
        projection[5] = 1.f / instance[5];
        glUniformMatrix4fv(Uniform("projection"), 1, GL_FALSE, projection.data());
        for (GLuint column = 0; column < 4; ++column) {
            glVertexAttrib4fv(3 + column, instance.data() + static_cast<std::size_t>(column) * 4);
        }
        for (int panel = 0; panel < 4; ++panel) {
            glUniform1i(Uniform("u_leafSurface"), panel == 0 ? 0 : 1);
            glUniform1i(Uniform("u_alphaTest"), panel >= 2 ? 2 : 0);
            glFrontFace(panel == 3 ? GL_CW : GL_CCW);
            glViewport(panel * 32, row * 64, 32, 64);
            glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, 1);
        }
    }
    glFrontFace(GL_CCW);
    std::array<float, PixelCount * 3> albedo{};
    std::array<float, PixelCount * 3> normals{};
    glReadBuffer(GL_COLOR_ATTACHMENT2);
    glReadPixels(0, 0, Size, Size, GL_RGB, GL_FLOAT, albedo.data());
    glReadBuffer(GL_COLOR_ATTACHMENT1);
    glReadPixels(0, 0, Size, Size, GL_RGB, GL_FLOAT, normals.data());
    // Check every pixel independently of the image comparator, including the
    // preserved background in both attachments when a card fragment discards.
    for (int y = 0; y < Size; ++y) {
        for (int x = 0; x < Size; ++x) {
            const int panel = x / 32;
            const double u = (static_cast<double>(x % 32) + .5) / 32;
            const double v = (static_cast<double>(y % 64) + .5) / 64;
            const double leafX = (2 * u - 1) * (1 + .10 * std::sin(v * 22));
            const double leafY = 2 * v - 1;
            const bool discarded = panel >= 2 && leafX * leafX + leafY * leafY > 1;
            const std::array<float, 3> reflectance = panel == 0
                                                         ? std::array<float, 3>{.2f, .6f, .15f}
                                                         : std::array<float, 3>{.10f, .24f, .045f};
            // Oct encoding cancels normalization: (1, 1/scaleY, 1) / L1.
            const float divisor = y < 64 ? 2.5f : 3.f;
            const float nx = .5f + .5f / divisor;
            const float ny = .5f + .5f * (y < 64 ? .5f : 1.f) / divisor;
            const std::array<float, 3> normal = panel == 3
                                                    ? std::array<float, 3>{ny - .5f, nx - .5f, 0}
                                                    : std::array<float, 3>{nx, ny, 0};
            const auto offset =
                (static_cast<std::size_t>(y) * Size + static_cast<std::size_t>(x)) * 3;
            for (std::size_t channel = 0; channel < 3; ++channel) {
                EXPECT_NEAR(albedo[offset + channel],
                            discarded ? background[channel] : reflectance[channel],
                            1e-6f);
                EXPECT_NEAR(normals[offset + channel],
                            discarded ? background[channel] : normal[channel],
                            1e-6f);
            }
        }
    }
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    ASSERT_FALSE(HasFailure());
    Save("shrub-leaf", albedo);
    Save("shrub-normal", normals);

    // Reuse the instanced UV path. With only pore water remaining, an
    // opted-in black mask seals the tile. Unused alpha must have no effect.
    glViewport(0, 0, Size, Size);
    glReadBuffer(GL_COLOR_ATTACHMENT2);
    glVertexAttrib3f(1, 0, 1, 0);
    glUniform1i(Uniform("u_leafSurface"), 0);
    glUniform1i(Uniform("u_alphaTest"), 0);
    glUniform1i(Uniform("u_skinnedAlbedoLayer"), 0);
    glUniform4f(Uniform("u_surfaceResponse"), 1, .4f, -.2f, .004f);
    glActiveTexture(GL_TEXTURE1);
    const auto masked = [&](float mask, bool enabled) {
        const std::array<float, 4> texel{1, .75f, 0, mask};
        glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, 0, 1, 1, 1, GL_RGBA, GL_FLOAT, texel.data());
        glUniform1i(Uniform("u_retentionMask"), enabled ? 1 : 0);
        glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, 1);
        std::array<float, 4> result{};
        glReadPixels(64, 64, 1, 1, GL_RGBA, GL_FLOAT, result.data());
        return result;
    };
    const auto dry = masked(0, false);
    glUniform4f(Uniform("u_surfaceHistory"), 0, 1, 0, 0);
    const auto porous = masked(1, true);
    EXPECT_EQ(masked(0, true), dry);
    EXPECT_EQ(masked(0, false), porous);
    EXPECT_GT(dry[0] - porous[0], .25f);
    EXPECT_GT(dry[3] - porous[3], .1f);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST_F(ShaderScene, NightSkyHorizonAndRadialStars) {
    Sky(false);
}

void ShaderScene::NormalDecode() {
    const auto encoder = Expand(Source("res/shaders/g_buffer.frag"));
    const auto decoder = Expand(Source("res/shaders/lighting_pass.frag"));
    const std::string vertex = R"GLSL(#version 450 core
layout(location=0) in vec3 analytic;
flat out vec3 normal;
void main() {
    gl_Position = vec4((vec2(gl_VertexID % 128, gl_VertexID / 128) + 0.5) / 64.0 - 1.0, 0, 1);
    gl_PointSize = 1.0;
    normal = analytic;
}
)GLSL";
    Kernel(vertex,
           "#version 450 core\nflat in vec3 normal;\nout vec4 color;\n" +
               Helper(encoder, "vec2 octWrap(") + Helper(encoder, "vec2 encode_octahedral(") +
               "void main() { color = vec4(encode_octahedral(normal) * .5 + .5, 0, 0); }",
           0,
           GL_RGBA8);
    ASSERT_FALSE(HasFatalFailure());
    std::array<glm::vec3, PixelCount> normals{};
    constexpr std::array<glm::vec3, 6> axes{
        glm::vec3{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
    for (int y = 0; y < Size; ++y) {
        for (int x = 0; x < Size; ++x) {
            glm::vec3 normal{2 * (x % 16) - 15, 2 * (y % 16) - 15, 2 * (x / 16 + y / 16) - 14};
            if (y == 0) {
                if (x < 6) {
                    normal = axes[static_cast<std::size_t>(x)];
                } else if (x < 14) {
                    for (int channel = 0; channel < 3; ++channel) {
                        normal[channel] = ((x - 6) & (1 << channel)) != 0 ? 1.f : -1.f;
                    }
                } else {
                    normal = {x & 1 ? 1.f : -1.f, x & 2 ? 1.f : -1.f, x & 4 ? .01f : -.01f};
                }
            }
            normals[static_cast<std::size_t>(y * Size + x)] = glm::normalize(normal);
        }
    }
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(normals), normals.data(), GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(glm::vec3), nullptr);
    glDrawArrays(GL_POINTS, 0, static_cast<GLsizei>(PixelCount));
    // Reattach a different output: the encoded RGBA8 texture is sampled only
    // after detachment, so this exercises production storage without feedback.
    Kernel(vertex,
           "#version 450 core\nuniform sampler2D encoded;\nout vec3 color;\n" +
               Helper(decoder, "vec2 octWrap(") + Helper(decoder, "vec3 decode_octahedral(") +
               "void main() { color = .5 + .5 * decode_octahedral("
               "texelFetch(encoded, ivec2(gl_FragCoord.xy), 0).xy); }",
           1,
           GL_RGB32F);
    ASSERT_FALSE(HasFatalFailure());
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, attachments[0]);
    glUniform1i(Uniform("encoded"), 0);
    glDrawArrays(GL_POINTS, 0, static_cast<GLsizei>(PixelCount));
    std::array<float, PixelCount * 3> pixels{};
    glReadPixels(0, 0, Size, Size, GL_RGB, GL_FLOAT, pixels.data());
    for (std::size_t pixel = 0; pixel < PixelCount; ++pixel) {
        const glm::vec3 decoded =
            glm::vec3(pixels[pixel * 3], pixels[pixel * 3 + 1], pixels[pixel * 3 + 2]) * 2.f - 1.f;
        ASSERT_TRUE(std::isfinite(glm::length(decoded)));
        EXPECT_NEAR(glm::length(decoded), 1.f, .000002f);
        EXPECT_LE(
            std::acos(std::clamp(glm::dot(glm::normalize(decoded), normals[pixel]), -1.f, 1.f)),
            .02f);
        for (int channel = 0; channel < 3; ++channel) {
            if (std::abs(normals[pixel][channel]) > .006f) {
                EXPECT_GT(decoded[channel] * normals[pixel][channel], 0);
            }
        }
    }
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    ASSERT_FALSE(HasFailure());
    Save("normal-decode", pixels);
}

// A leaf's share travels through the G-buffer to the diffuse light of the lighting pass.
void ShaderScene::LeafLight() {
    const auto decoder = Expand(Source("res/shaders/lighting_pass.frag"));
    const auto declarations = decoder.find("const int COAT =");
    const auto reader = decoder.find("void readFinish(");
    ASSERT_NE(declarations, std::string::npos);
    ASSERT_NE(reader, std::string::npos);
    Kernel(R"GLSL(#version 450 core
void main() {
    gl_Position = vec4((vec2(gl_VertexID % 128, gl_VertexID / 128) + 0.5) / 64.0 - 1.0, 0, 1);
    gl_PointSize = 1.0;
}
)GLSL",
           "#version 450 core\nout vec3 color;\nuniform mat4 u_inverseView;\n"
           "uniform vec4 leaf;\nuniform float side;\nuniform float prop;\n"
           "uniform float u_snowCover;\nconst float PI = 3.14159265359;\n"
           "float localSnowCover(float cover, vec3 position, float up) { return cover * up; }\n" +
               decoder.substr(declarations, reader - declarations) +
               Helper(Source("res/shaders/leaf_light.glsl"), "void writeLeafLight(") +
               Helper(decoder, "vec2 octWrap(") + Helper(decoder, "vec3 decode_octahedral(") +
               Helper(decoder, "void readFinish(") + Helper(decoder, "void settleSnow(") +
               Helper(decoder, "vec3 fresnelSchlick(") + Helper(decoder, "float scatterCosine(") +
               Helper(decoder, "vec3 subsurfaceDiffuse(") + R"GLSL(
void main() {
    vec4 normalMaterial = vec4(0.5), authored = vec4(0.0);
    writeLeafLight(leaf.rgb, leaf.a, normalMaterial, authored);
    if (prop > 0.0) authored.a = prop;
    if (authored.a >= 2048.0) readFinish(authored.a, normalMaterial.ba, vec3(0, 0, 1));
    if (u_snowCover > 0.0) {
        vec3 albedo = vec3(0.1);
        float roughness = 0.5;
        settleSnow(authored.a, vec3(0.0), 1.0, albedo, roughness);
        color = vec3(albedo.r, roughness, finish.layer.a);
        return;
    }
    color = finish.kind == SUBSURFACE
        ? subsurfaceDiffuse(side, 1.0, vec3(finish.f0), vec3(1.0))
        : vec3(max(side, 0.0) / PI); // Any other surface.
}
)GLSL",
           0,
           GL_RGB32F);
    ASSERT_FALSE(HasFatalFailure());
    const auto light = [this](glm::vec4 leaf, float side) {
        glUniform4fv(Uniform("leaf"), 1, &leaf[0]);
        glUniform1f(Uniform("side"), side);
        glDrawArrays(GL_POINTS, 0, static_cast<GLsizei>(PixelCount));
        glm::vec3 pixel(-1);
        glReadPixels(Size / 2, Size / 2, 1, 1, GL_RGB, GL_FLOAT, &pixel[0]);
        return pixel;
    };
    const auto dark = light({1, 1, 1, 0}, -1);
    const auto some = light({1, 1, 1, .3f}, -1);
    const auto more = light({1, 1, 1, .8f}, -1);
    EXPECT_EQ(dark, glm::vec3(0));
    EXPECT_GT(some.g, .05f);
    EXPECT_GT(more.g, some.g * 2);
    EXPECT_LT(light({1, 1, 1, .8f}, 1).g, light({1, 1, 1, .3f}, 1).g);
    const auto tinted = light({1, .5f, 0, .8f}, -1);
    EXPECT_NEAR(tinted.r, more.r, 1e-5f);
    EXPECT_NEAR(tinted.g, more.g * .5f, .01f);
    EXPECT_EQ(tinted.b, 0.f);
    // Snow whitens a leaf that passes light like any other, and stops that light. A kit prop
    // with the same finish took its snow in its own shader.
    const auto snow = [&](float cover, float share, float prop) {
        glUniform1f(Uniform("u_snowCover"), cover);
        glUniform1f(Uniform("prop"), prop);
        return light({1, 1, 1, share}, 1);
    };
    for (const float cover : {.25f, 1.f}) {
        const auto plain = snow(cover, 0, 0);
        const auto passing = snow(cover, .8f, 0);
        EXPECT_NEAR(plain.r, .1f + .78f * cover, 1e-5f);
        EXPECT_EQ(passing.r, plain.r);
        EXPECT_EQ(passing.g, plain.g);
        EXPECT_NEAR(passing.b, 25.f / 31.f * (1 - cover), 1e-5f);
        EXPECT_NEAR(snow(cover, .8f, 2048).r, .1f, 1e-6f);
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

void ShaderScene::DepthConventions() {
    // Record the consumed production projection header alongside shader inputs.
    ASSERT_FALSE(Source("src/luminumbra_client/rendering/Camera.h").empty());
    const auto source = Source("res/shaders/magical_particles.frag");
    const std::string vertex = R"GLSL(#version 450 core
uniform mat4 projection;
void main() {
    int x = gl_VertexID % 128, y = gl_VertexID / 128;
    float distance = 0.1 * pow(1000.0, float(x) / 127.0);
    vec2 ndc = (vec2(x, y) + 0.5) / vec2(64, 32) - 1.0;
    gl_Position = projection * vec4(ndc.x * distance / projection[0][0],
                                    ndc.y * distance / projection[1][1], -distance, 1);
    gl_PointSize = 1.0;
}
)GLSL";
    Kernel(vertex,
           "#version 450 core\nuniform float u_nearPlane, u_farPlane;\n"
           "uniform int reversed_z;\nuniform mat4 projection;\nout vec3 color;\n" +
               Helper(source, "float linearize_depth(") + R"GLSL(
void main() {
    float raw = gl_FragCoord.z;
    float distance = linearize_depth(reversed_z != 0 ? raw : 1.0 - raw);
    vec4 projected = projection * vec4(0, 0, -distance, 1);
    float roundtrip = projected.z / projected.w;
    if (reversed_z == 0) roundtrip = roundtrip * 0.5 + 0.5;
    color = vec3(raw, distance / u_farPlane, clamp(roundtrip, 0.0, 1.0));
}
)GLSL",
           0,
           GL_RGB32F);
    ASSERT_FALSE(HasFatalFailure());
    glUniform1f(Uniform("u_nearPlane"), .1f);
    glUniform1f(Uniform("u_farPlane"), 100.f);
    glEnable(GL_DEPTH_CLAMP); // Include exact near/far planes despite float rounding.
    for (int convention = 0; convention < 2; ++convention) {
        const bool reversed = convention != 0;
        const glm::mat4 projection =
            reversed
                ? Luminumbra::Rendering::ReversedZPerspective(glm::radians(45.f), 1.f, .1f, 100.f)
                : glm::perspectiveRH_NO(glm::radians(45.f), 1.f, .1f, 100.f);
        glClipControl(GL_LOWER_LEFT, reversed ? GL_ZERO_TO_ONE : GL_NEGATIVE_ONE_TO_ONE);
        glUniformMatrix4fv(Uniform("projection"), 1, GL_FALSE, &projection[0][0]);
        glUniform1i(Uniform("reversed_z"), reversed ? 1 : 0);
        glViewport(0, convention * 64, Size, 64);
        glDrawArrays(GL_POINTS, 0, static_cast<GLsizei>(PixelCount / 2));
    }
    glDisable(GL_DEPTH_CLAMP);
    glClipControl(GL_LOWER_LEFT, GL_NEGATIVE_ONE_TO_ONE);
    std::array<float, PixelCount * 3> pixels{};
    glReadPixels(0, 0, Size, Size, GL_RGB, GL_FLOAT, pixels.data());
    for (int y = 0; y < Size; ++y) {
        float previous = y >= 64 ? 2.f : -1.f;
        for (int x = 0; x < Size; ++x) {
            const auto offset = static_cast<std::size_t>(y * Size + x) * 3;
            const float raw = pixels[offset];
            const float expected = .1f * std::pow(1000.f, static_cast<float>(x) / 127.f);
            ASSERT_TRUE(std::isfinite(raw));
            EXPECT_NEAR(pixels[offset + 1] * 100.f, expected, .0002f * expected);
            EXPECT_NEAR(pixels[offset + 2], raw, .000002f);
            if (y >= 64) {
                EXPECT_LT(raw, previous);
            } else {
                EXPECT_GT(raw, previous);
            }
            if (x == 0 || x == 127) {
                EXPECT_NEAR(raw, (x == 0) == (y >= 64) ? 1.f : 0.f, .000002f);
            }
            previous = raw;
        }
    }
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    ASSERT_FALSE(HasFailure());
    Save("reversed-z", pixels);
    ASSERT_FALSE(HasFatalFailure());
    const char* output = std::getenv("LUMINUMBRA_SHADER_SCENE_OUTPUT");
    ASSERT_NE(output, nullptr);
    std::ofstream metadata(std::filesystem::path(output) / "depth-conventions.json",
                           std::ios::binary);
    metadata << R"JSON([{"reversed_z":false,"near":0.1,"far":100.0,"rows":[0,64]},
{"reversed_z":true,"near":0.1,"far":100.0,"rows":[64,128]}])JSON";
    metadata.close();
    ASSERT_TRUE(metadata);
}

void ShaderScene::PostEdge() {
    // The complete production post fragment path, including its 3x3 scan.
    // Fixed valid white history and zero motion exercise neighbours without
    // temporal state or jitter. REPEAT inputs make the shader's clamp essential.
    Kernel(Source("res/shaders/ssao.vert"), Source("res/shaders/taau_resolve.frag"), 0, GL_RGBA16F);
    ASSERT_FALSE(HasFatalFailure());
    constexpr std::array<std::array<float, 5>, 4> vertices{
        {{-1, -1, 0, 0, 0}, {1, -1, 0, 1, 0}, {-1, 1, 0, 0, 1}, {1, 1, 0, 1, 1}}};
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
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
    // Four bounded 128-square RGBA16F inputs, one upload scratch and RGB mask.
    std::vector<float> input(PixelCount * 4);
    std::array<float, PixelCount * 3> mask{};
    glGenTextures(static_cast<GLsizei>(textures.size()), textures.data());
    constexpr std::array<const char*, 4> uniforms{
        "u_current", "u_history", "u_motion", "u_sceneDepth"};
    for (std::size_t unit = 0; unit < uniforms.size(); ++unit) {
        for (int y = 0; y < Size; ++y) {
            for (int x = 0; x < Size; ++x) {
                const auto pixel = static_cast<std::size_t>(y * Size + x);
                const bool foreground = x < 16 && y >= 48 && y < 80;
                const float value = foreground ? .875f
                                               : .125f + static_cast<float>(x) / 256.f +
                                                     static_cast<float>(y) / 1024.f;
                const float depth = foreground ? .75f : .25f;
                mask[pixel * 3] = depth;
                mask[pixel * 3 + 1] = foreground ? .5f : .25f;
                for (std::size_t channel = 0; channel < 4; ++channel) {
                    input[pixel * 4 + channel] = unit == 0
                                                     ? value / static_cast<float>(1u << channel)
                                                 : unit == 1 ? 1.f
                                                 : unit == 2 ? 0.f
                                                             : depth;
                }
            }
        }
        glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(unit));
        glBindTexture(GL_TEXTURE_2D, textures[unit]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, Size, Size, 0, GL_RGBA, GL_FLOAT, input.data());
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
        glUniform1i(Uniform(uniforms[unit]), static_cast<GLint>(unit));
    }
    glUniform2f(Uniform("u_texel"), 1.f / Size, 1.f / Size);
    glUniform1f(Uniform("u_blend"), .9f);
    glUniform1f(Uniform("u_sharpness"), .4f);
    // Static depth and zero velocity give exact correspondence.
    glUniform1i(Uniform("u_historyDepth"), 3);
    glUniform1i(Uniform("u_history_valid"), 1);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    std::array<float, PixelCount * 3> pixels{};
    glReadPixels(0, 0, Size, Size, GL_RGB, GL_FLOAT, pixels.data());
    for (const float value : pixels) {
        ASSERT_TRUE(std::isfinite(value));
        ASSERT_GE(value, 0.f);
        ASSERT_LE(value, 1.f);
    }
    const auto offset = [](int x, int y) {
        return static_cast<std::size_t>(std::clamp(y, 0, Size - 1) * Size +
                                        std::clamp(x, 0, Size - 1)) *
               3;
    };
    std::array<float, Size * 4 * 3> errors{};
    std::size_t count = 0;
    for (int y = 0; y < Size; ++y) {
        for (int x = 0; x < Size; ++x) {
            if (x != 0 && x != Size - 1 && y != 0 && y != Size - 1) {
                continue;
            }
            const int dx = x == 0 ? 1 : x == Size - 1 ? -1 : 0;
            const int dy = dx != 0 ? 0 : y == 0 ? 1 : -1;
            const auto center = offset(x, y);
            bool silhouette = false;
            for (int step = 0; step < 3; ++step) {
                for (int oy = -1; oy <= 1; ++oy) {
                    for (int ox = -1; ox <= 1; ++ox) {
                        const auto neighbour = offset(x + step * dx + ox, y + step * dy + oy);
                        silhouette |= mask[neighbour] != mask[center] ||
                                      mask[neighbour + 1] != mask[center + 1];
                    }
                }
            }
            if (silhouette) {
                continue;
            }
            for (std::size_t channel = 0; channel < 3; ++channel) {
                errors[count++] = std::abs(pixels[center + channel] -
                                           (2 * pixels[offset(x + dx, y + dy) + channel] -
                                            pixels[offset(x + 2 * dx, y + 2 * dy) + channel]));
            }
        }
    }
    // 508 border pixels minus 4. The silhouette covers left-border rows 48..79;
    // rows 49..78 have a uniform foreground footprint and stay eligible. Only
    // rows 47, 48, 79 and 80 see both identities in their 3x3 footprint.
    ASSERT_EQ(count, 504u * 3);
    std::sort(errors.begin(), errors.begin() + static_cast<std::ptrdiff_t>(count));
    const float residual = errors[(count * 99 + 99) / 100 - 1];
    EXPECT_LE(residual, 8.f / 255.f);
    RecordProperty("post_edge_border_residual_p99", std::to_string(residual));
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    ASSERT_FALSE(HasFailure());
    Save("post-edge", pixels);
    ASSERT_FALSE(HasFatalFailure());
    Save("post-edge-mask", mask);
}

void ShaderScene::SharpenChroma() {
    const std::string source = Source("res/shaders/taau_resolve.frag");
    Kernel(R"GLSL(#version 450 core
void main() {
    vec2 corners[3] = vec2[](vec2(-1, -1), vec2(3, -1), vec2(-1, 3));
    gl_Position = vec4(corners[gl_VertexID], 0, 1);
}
)GLSL",
           "#version 450 core\nuniform float u_sharpness;\n"
           "uniform vec3 inputColor, inputMean, inputLower, inputUpper;\nout vec3 result;\n" +
               Helper(source, "vec3 sharpenLuma(") + R"GLSL(
void main() { result = sharpenLuma(inputColor, inputMean, inputLower, inputUpper); }
)GLSL",
           0,
           GL_RGB32F);
    ASSERT_FALSE(HasFatalFailure());
    struct Sample {
        glm::vec3 color, mean, lower, upper;
        float expected_gain;
    };
    // Seven fixed inputs and two sharpness values; one RGB pixel read per draw.
    // Unequal bounds expose independent channel clipping.
    const std::array<Sample, 7> samples{{
        {{.2f, .5f, .1f}, {.12f, .42f, .3f}, {.1f, .4f, .05f}, {.21f, .8f, .4f}, 1.05f},
        {{.2f, .5f, .1f}, {.2f, .7f, .3f}, {.1f, .49f, .05f}, {.3f, .8f, .4f}, .98f},
        {{0, .5f, .1f}, {0, .42f, .06f}, {0, .4f, .05f}, {0, .51f, .2f}, 1.02f},
        {{0, 0, 0}, {1, 1, 1}, {0, 0, 0}, {1, 1, 1}, 1},
        {{.2f, .5f, .1f}, {.2f, .5f, .1f}, {.2f, .5f, .1f}, {.2f, .5f, .1f}, 1},
        {{-.2f, .5f, .1f}, {-.12f, .42f, .06f}, {-.21f, .4f, .05f}, {-.1f, .8f, .4f}, 1.05f},
        {{4, 8, 2}, {2, 4, 1}, {0, 0, 0}, {16, 16, 16}, 1.2f},
    }};
    for (const auto& sample : samples) {
        for (const float sharpness : {0.f, .4f}) {
            glUniform1f(Uniform("u_sharpness"), sharpness);
            glUniform3fv(Uniform("inputColor"), 1, &sample.color[0]);
            glUniform3fv(Uniform("inputMean"), 1, &sample.mean[0]);
            glUniform3fv(Uniform("inputLower"), 1, &sample.lower[0]);
            glUniform3fv(Uniform("inputUpper"), 1, &sample.upper[0]);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            std::array<float, 3> actual{};
            glReadPixels(0, 0, 1, 1, GL_RGB, GL_FLOAT, actual.data());
            for (int channel = 0; channel < 3; ++channel) {
                const auto index = static_cast<std::size_t>(channel);
                ASSERT_TRUE(std::isfinite(actual[index]));
                const float expected =
                    sample.color[channel] * (sharpness == 0.f ? 1.f : sample.expected_gain);
                EXPECT_NEAR(actual[index], expected, 2e-6f);
                EXPECT_GE(actual[index], sample.lower[channel] - 2e-6f);
                EXPECT_LE(actual[index], sample.upper[channel] + 2e-6f);
            }
        }
    }
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
}

void ShaderScene::PrefixScan(const std::vector<std::uint32_t>& counts,
                             GLuint cap,
                             std::vector<std::uint32_t>& actual,
                             std::vector<std::uint32_t>& expected) {
    // The public scatter limit bounds all host and shader arithmetic to 65,536 groups.
    ASSERT_LE(counts.size(), 65536u);
    expected.resize(counts.size());
    std::uint32_t total = 0;
    for (std::size_t index = 0; index < counts.size(); ++index) {
        ASSERT_LE(counts[index], 64u);
        expected[index] = total;
        total += counts[index];
    }
    actual.assign(std::max(counts.size(), std::size_t{5}), 0xFFFFFFFFu);
    const std::array<std::uint32_t, 3> zero{};
    glUseProgram(program);
    constexpr std::array<GLuint, 5> bindings{3, 5, 6, 7, 4};
    for (std::size_t index = 0; index < bindings.size(); ++index) {
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, bindings[index], storage[index]);
    }
    for (std::size_t index = 0; index < 3; ++index) {
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, storage[index]);
        glBufferData(GL_SHADER_STORAGE_BUFFER,
                     static_cast<GLsizeiptr>(actual.size() * sizeof(std::uint32_t)),
                     actual.data(),
                     GL_STATIC_COPY);
    }
    if (!counts.empty()) {
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, storage[1]);
        glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                        0,
                        static_cast<GLsizeiptr>(counts.size() * sizeof(std::uint32_t)),
                        counts.data());
    }
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, storage[4]);
    glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(zero), zero.data(), GL_STATIC_COPY);
    glUniform1ui(Uniform("u_group_count"), static_cast<GLuint>(counts.size()));
    glUniform1ui(Uniform("u_max_instances"), cap);
    const GLuint blocks = static_cast<GLuint>((counts.size() + 255) / 256);
    for (GLuint pass = 0; pass < 3; ++pass) {
        glUniform1ui(Uniform("u_pass"), pass);
        glDispatchCompute(pass == 1 ? 1u : blocks, 1u, 1u);
        glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
    }
    std::array<std::uint32_t, 5> command{};
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, storage[0]);
    glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(command), command.data());
    const std::array<std::uint32_t, 5> expectedCommand{total, 12u, std::min(total, cap), 0u, 0u};
    EXPECT_EQ(command, expectedCommand);
    actual.resize(counts.size());
    if (!actual.empty()) {
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, storage[2]);
        glGetBufferSubData(GL_SHADER_STORAGE_BUFFER,
                           0,
                           static_cast<GLsizeiptr>(actual.size() * sizeof(std::uint32_t)),
                           actual.data());
    }
    EXPECT_EQ(actual, expected);
    std::array<std::uint32_t, 3> work{};
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, storage[4]);
    glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(work), work.data());
    const std::array<std::uint32_t, 3> expectedWork{
        counts.empty() ? 0u : 8u, 8u, counts.empty() ? 0u : 1u};
    EXPECT_EQ(work, expectedWork);
    // Instrumented shader additions on the longest lane, summed over ordered
    // dispatches: 17 versus 65,536 dependent additions in the serial reference.
    if (counts.size() == 65536) {
        EXPECT_LT(work[0] + work[1] + work[2], counts.size() / 100);
    }
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
}

void ShaderScene::ComputeReadback() {
    std::string prefix = Source("res/shaders/grass_compact_prefix.comp");
    prefix.insert(prefix.find('\n') + 1, "#define PREFIX_MEASURE_WORK\n");
    program = Link(CompileSource(GL_COMPUTE_SHADER, prefix, "grass prefix"));
    ASSERT_NE(program, 0u);
    glGenBuffers(static_cast<GLsizei>(storage.size()), storage.data());
    // Fixed scratch: 256 sums plus 256 bases; stale tail values must be ignored.
    std::array<std::uint32_t, 512> scratch{};
    scratch.fill(0xFFFFFFFFu);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, storage[3]);
    glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(scratch), scratch.data(), GL_STATIC_COPY);
    std::vector<std::uint32_t> offsets;
    std::vector<std::uint32_t> serial;
    PrefixScan({0, 3, 1, 0, 7, 2, 5, 1}, 13u, offsets, serial);
    ASSERT_FALSE(HasFailure());
    std::array<std::uint32_t, 13> actual{};
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, storage[0]);
    glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, 5 * sizeof(std::uint32_t), actual.data());
    std::copy(offsets.begin(), offsets.end(), actual.begin() + 5);
    const char* output = std::getenv("LUMINUMBRA_SHADER_SCENE_OUTPUT");
    ASSERT_NE(output, nullptr);
    std::ofstream readback(std::filesystem::path(output) / "compute-ssbo.bin", std::ios::binary);
    for (const auto word : actual) {
        const std::array<char, 4> bytes{static_cast<char>(word),
                                        static_cast<char>(word >> 8),
                                        static_cast<char>(word >> 16),
                                        static_cast<char>(word >> 24)};
        readback.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }
    readback.close();
    ASSERT_TRUE(readback);
    for (const std::size_t count : {0u, 1u, 255u, 256u, 257u, 65535u, 65536u, 257u, 1u}) {
        std::vector<std::uint32_t> counts(count);
        for (std::size_t index = 0; index < count; ++index) {
            counts[index] = static_cast<std::uint32_t>(index % 65);
        }
        for (const GLuint cap : {0u, 13u, 262144u}) {
            PrefixScan(counts, cap, offsets, serial);
            ASSERT_FALSE(HasFailure());
        }
    }
    GrassPrefixParity();
}

void ShaderScene::GrassPrefixParity() {
    const GLuint scatter = Link(Compile(GL_COMPUTE_SHADER, "grass_scatter.comp"));
    ASSERT_NE(scatter, 0u);
    // All 512 columns share one immutable 8192-sample surface slot. Fixed bounds:
    // 65,536 groups, 128 KiB surfaces, 18 KiB metadata, and a 10 MiB blade pool.
    constexpr std::size_t GroupCount = 65536;
    constexpr GLuint Cap = 262144;
    constexpr std::size_t BladeWords = static_cast<std::size_t>(Cap) * 10;
    std::array<std::uint32_t, 512 * 9> metadata{};
    for (std::size_t chunk = 0; chunk < 512; ++chunk) {
        metadata[chunk * 8] = static_cast<std::uint32_t>(chunk); // hash basis, low word
        metadata[chunk * 8 + 2] = 8192;                          // candidate count
        metadata[chunk * 8 + 3] = 8192;                          // local quota
        metadata[chunk * 8 + 4] = std::bit_cast<std::uint32_t>(static_cast<float>(chunk));
        metadata[chunk * 8 + 7] = std::bit_cast<std::uint32_t>(1.f);
    }
    constexpr std::array<float, 8> palette{.2f, .6f, .15f, 1.f, .1f, 1.f, 1.f, 0.f};
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, storage[6]);
    glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(metadata), metadata.data(), GL_STATIC_COPY);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, storage[8]);
    glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(palette), palette.data(), GL_STATIC_COPY);
    glUseProgram(scatter);
    glUniform1i(glGetUniformLocation(scatter, "u_chunk_count"), 512);
    glUniform1i(glGetUniformLocation(scatter, "u_archetype_count"), 1);
    glUniform1f(glGetUniformLocation(scatter, "u_total_weight"), 1.f);
    glUniform1i(glGetUniformLocation(scatter, "u_max_candidates"), 8192);
    glUniform1f(glGetUniformLocation(scatter, "u_density_scale"), 1.f);
    glUniform2f(glGetUniformLocation(scatter, "u_camera_xz"), 0.f, 0.f);
    glUniform1f(glGetUniformLocation(scatter, "u_fade_end_m"), 100.f);
    glUniform2f(glGetUniformLocation(scatter, "u_wind_xz"), .25f, -.5f);
    const auto bindScatter = [&]() {
        constexpr std::array<std::size_t, 8> slots{6, 7, 5, 0, 8, 1, 2, 6};
        glUseProgram(scatter);
        for (std::size_t binding = 0; binding < slots.size(); ++binding) {
            glBindBufferBase(
                GL_SHADER_STORAGE_BUFFER, static_cast<GLuint>(binding), storage[slots[binding]]);
        }
    };
    const auto bladeHash = [](const std::vector<std::uint32_t>& words) {
        std::uint64_t hash = 14695981039346656037ull;
        for (const auto word : words) {
            for (unsigned shift = 0; shift < 32; shift += 8) {
                hash = (hash ^ ((word >> shift) & 255u)) * 1099511628211ull;
            }
        }
        return hash;
    };
    std::vector<std::uint32_t> counts(GroupCount);
    std::vector<std::uint32_t> offsets;
    std::vector<std::uint32_t> serial;
    std::vector<std::uint32_t> reference(BladeWords);
    std::vector<std::uint32_t> blades(BladeWords);
    for (unsigned pattern = 0; pattern < 3; ++pattern) {
        SCOPED_TRACE(pattern);
        std::array<float, 8192 * 4> surface{};
        unsigned ordinal = 0;
        for (std::size_t candidate = 0; candidate < 8192; ++candidate) {
            surface[candidate * 4] = 1.f;
            surface[candidate * 4 + 1] = 1.f;
            if (pattern == 1 || (pattern == 2 && candidate % 64 < (candidate / 64) % 65)) {
                // One-based code for card zero, in accepted candidate order.
                surface[candidate * 4 + 3] = static_cast<float>(1u + 256u * ordinal++);
            }
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, storage[7]);
        glBufferData(GL_SHADER_STORAGE_BUFFER, sizeof(surface), surface.data(), GL_STATIC_COPY);
        // Allocate/reset the count storage before the production count dispatch.
        PrefixScan(counts, Cap, offsets, serial);
        ASSERT_FALSE(HasFailure());
        bindScatter();
        glUniform1i(glGetUniformLocation(scatter, "u_emit"), GL_FALSE);
        glDispatchCompute(128u, 512u, 1u);
        glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, storage[1]);
        glGetBufferSubData(GL_SHADER_STORAGE_BUFFER,
                           0,
                           static_cast<GLsizeiptr>(counts.size() * sizeof(std::uint32_t)),
                           counts.data());
        for (std::size_t group = 0; group < GroupCount; ++group) {
            const auto expectedCount = pattern == 0 ? 0u
                                       : pattern == 1
                                           ? 64u
                                           : static_cast<std::uint32_t>((group % 128) % 65);
            ASSERT_EQ(counts[group], expectedCount) << group;
        }
        for (const GLuint cap : {0u, 13u, Cap}) {
            SCOPED_TRACE(cap);
            PrefixScan(counts, cap, offsets, serial);
            ASSERT_FALSE(HasFailure());
            for (unsigned variant = 0; variant < 2; ++variant) {
                // Identical production emit inputs; only the offsets differ.
                glBindBuffer(GL_SHADER_STORAGE_BUFFER, storage[2]);
                const auto& input = variant == 0 ? serial : offsets;
                glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                                0,
                                static_cast<GLsizeiptr>(input.size() * sizeof(std::uint32_t)),
                                input.data());
                std::fill(blades.begin(), blades.end(), 0xFFFFFFFFu);
                glBindBuffer(GL_SHADER_STORAGE_BUFFER, storage[5]);
                glBufferData(GL_SHADER_STORAGE_BUFFER,
                             static_cast<GLsizeiptr>(blades.size() * sizeof(std::uint32_t)),
                             blades.data(),
                             GL_STATIC_COPY);
                bindScatter();
                glUniform1ui(glGetUniformLocation(scatter, "u_max_instances"), cap);
                glUniform1i(glGetUniformLocation(scatter, "u_emit"), GL_TRUE);
                glDispatchCompute(128u, 512u, 1u);
                glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_BUFFER_UPDATE_BARRIER_BIT);
                glBindBuffer(GL_SHADER_STORAGE_BUFFER, storage[5]);
                glGetBufferSubData(GL_SHADER_STORAGE_BUFFER,
                                   0,
                                   static_cast<GLsizeiptr>(blades.size() * sizeof(std::uint32_t)),
                                   blades.data());
                const auto written = std::min(offsets.back() + counts.back(), cap);
                for (std::size_t blade = 0; blade < written; ++blade) {
                    ASSERT_EQ(blades[blade * 10 + 1], std::bit_cast<std::uint32_t>(1.f));
                }
                ASSERT_TRUE(std::all_of(blades.begin() + static_cast<std::ptrdiff_t>(written * 10),
                                        blades.end(),
                                        [](std::uint32_t word) { return word == 0xFFFFFFFFu; }));
                if (variant == 0) {
                    reference = blades;
                } else {
                    EXPECT_EQ(bladeHash(blades), bladeHash(reference));
                    EXPECT_EQ(blades, reference);
                }
            }
            ASSERT_EQ(glGetError(), GL_NO_ERROR);
        }
    }
    glDeleteProgram(scatter);
}

TEST_F(ShaderScene, GrassHasSeparatedBladesAndClutterHasCutoutCorners) {
    const auto plants = Link(Compile(GL_VERTEX_SHADER, "plant_procgen.vert"),
                             Compile(GL_FRAGMENT_SHADER, "plant_procgen.frag"));
    ASSERT_NE(plants, 0u);
    glDeleteProgram(plants);
    program = Link(Compile(GL_VERTEX_SHADER, "foliage.vert"),
                   Compile(GL_FRAGMENT_SHADER, "foliage.frag"));
    ASSERT_NE(program, 0u);
    glUseProgram(program);
    constexpr std::array<float, 16> identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    for (const auto* name : {"u_view", "u_projection"}) {
        glUniformMatrix4fv(Uniform(name), 1, GL_FALSE, identity.data());
    }
    glUniform3f(Uniform("u_cameraPos"), 0, 0, 3);
    glUniform1f(Uniform("u_fadeStart"), 10);
    glUniform1f(Uniform("u_fadeEnd"), 20);
    glUniform3f(Uniform("u_sunDirection"), 0, -1, 0);
    glUniform3f(Uniform("u_moonDir"), 0, 1, 0);
    glUniform3f(Uniform("u_ambientColor"), .1f, .15f, .2f);

    glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    // A real crossed-card instance; the second card is edge-on to the view.
    // The visible card spans NDC [-.8,.8] in both axes with the root on its lower edge.
    glVertexAttrib3f(0, 0, -.8f, 0);
    glVertexAttrib2f(1, .8f, 1.6f);
    glVertexAttrib2f(3, 0, 0);
    glVertexAttrib1f(4, 0);
    glVertexAttrib1f(5, 0);
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glGenTextures(1, attachments.data());
    glBindTexture(GL_TEXTURE_2D, attachments[0]);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, Size, Size, 0, GL_RGBA, GL_FLOAT, nullptr);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, attachments[0], 0);
    glDrawBuffer(GL_COLOR_ATTACHMENT0);
    ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
    glDisable(GL_CULL_FACE);
    glViewport(0, 0, Size, Size);
    // Five fixed draws, each with 12 vertices and a 128-square RGBA readback.
    std::array<float, PixelCount * 4> pixels{};
    const auto alpha = [&pixels](int x, int y) {
        return pixels[(static_cast<std::size_t>(y) * Size + static_cast<std::size_t>(x)) * 4 + 3];
    };
    const auto draw = [&](float sway_flag) {
        glVertexAttrib4f(2, .19f, .34f, .11f, sway_flag);
        constexpr std::array<float, 4> clear{};
        glClearBufferfv(GL_COLOR, 0, clear.data());
        glDrawArraysInstanced(GL_TRIANGLES, 0, 12, 1);
        glReadPixels(0, 0, Size, Size, GL_RGBA, GL_FLOAT, pixels.data());
        ASSERT_EQ(glGetError(), GL_NO_ERROR);
        for (const float channel : pixels) {
            ASSERT_TRUE(std::isfinite(channel));
        }
    };
    draw(1);
    ASSERT_FALSE(HasFailure());
    // Count opaque runs, not just total coverage: one conical taper can pass a
    // tip-width test but cannot produce the three separated blades at this row.
    int runs = 0;
    bool previous = false;
    for (int x = 0; x < Size; ++x) {
        const bool covered = alpha(x, 40) > .5f;
        runs += covered && !previous;
        previous = covered;
    }
    EXPECT_EQ(runs, 3);
    EXPECT_GT(alpha(64, 40), .9f);
    EXPECT_EQ(alpha(50, 40), 0);
    EXPECT_EQ(alpha(78, 40), 0);
    EXPECT_GT(alpha(70, 108), .2f);
    const auto blade = (40 * Size + 64) * 4;
    const float nearGreen = pixels[blade + 1];

    // Halfway through the fade the lower blade still has half coverage.
    // The high tip has settled and the green approaches the darker turf.
    glUniform3f(Uniform("u_cameraPos"), 0, -.8f, 15);
    draw(1);
    ASSERT_FALSE(HasFailure());
    EXPECT_NEAR(alpha(64, 40), .5f, .01f);
    EXPECT_EQ(alpha(70, 108), 0);
    EXPECT_LT(pixels[blade + 1], nearGreen * .9f);
    glUniform3f(Uniform("u_cameraPos"), 0, 0, 3);

    draw(0);
    ASSERT_FALSE(HasFailure());
    EXPECT_GT(alpha(64, 64), .9f);
    EXPECT_GT(alpha(64, 24), .9f);
    for (const int x : {18, 109}) {
        for (const int y : {18, 109}) {
            EXPECT_EQ(alpha(x, y), 0) << "clutter must not expose rectangular card corners";
        }
    }

    const auto centre = (64 * Size + 64) * 4;
    const float dryGreen = pixels[centre + 1];
    glUniform4f(Uniform("u_surfaceResponse"), 1, .4f, -.2f, .004f);
    glUniform4f(Uniform("u_surfaceHistory"), 1, 1, 0, 0);
    draw(0);
    EXPECT_LT(pixels[centre + 1], dryGreen * .95f);
    EXPECT_GT(alpha(64, 64), .9f);
    EXPECT_EQ(alpha(18, 18), 0);
    glUniform3f(Uniform("u_cameraPos"), 0, 0, 30);
    draw(1);
    ASSERT_FALSE(HasFailure());
    for (std::size_t pixel = 0; pixel < PixelCount; ++pixel) {
        EXPECT_EQ(pixels[pixel * 4 + 3], 0) << "fully faded cards must leave no silhouette";
    }
}

// The foliage program over one cover card, with a kit's surface page bound as three layered
// images. Page one is bound by the page vectors; page zero is the drawn blade.
class CoverScene : public ShaderScene {
protected:
    std::array<GLuint, 3> maps{};
    std::array<float, PixelCount * 4> pixels{};

    // Only a measuring run (tools/perf/cover_patch_cost.py) leaves software GL. The pixel scene
    // of this fixture never runs with the variable set.
    bool RequiresSoftwareRenderer() const override {
        return std::getenv("LUMINUMBRA_MEASURE_COVER_PATCH") == nullptr;
    }

    void TearDown() override {
        glDeleteTextures(static_cast<GLsizei>(maps.size()), maps.data());
        ShaderScene::TearDown();
    }

    void Prepare() {
        program = Link(Compile(GL_VERTEX_SHADER, "foliage.vert"),
                       Compile(GL_FRAGMENT_SHADER, "foliage.frag"));
        ASSERT_NE(program, 0u);
        glUseProgram(program);
        constexpr auto identity =
            std::to_array<float>({1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1});
        for (const auto* name : {"u_view", "u_projection"})
            glUniformMatrix4fv(Uniform(name), 1, GL_FALSE, identity.data());
        glUniform3f(Uniform("u_cameraPos"), 0, 0, 3);
        glUniform1f(Uniform("u_fadeStart"), 10);
        glUniform1f(Uniform("u_fadeEnd"), 20);
        glUniform3f(Uniform("u_sunColor"), 1, 1, 1);
        glUniform1f(Uniform("u_sunIntensity"), 2);
        glUniform3f(Uniform("u_moonDir"), 0, 1, 0);
        glUniform3f(Uniform("u_ambientColor"), .05f, .05f, .05f);

        glGenVertexArrays(1, &vao);
        glBindVertexArray(vao);
        glVertexAttrib3f(0, 0, -.8f, 0);
        glVertexAttrib2f(1, .8f, 1.6f);
        glVertexAttrib4f(2, .5f, .5f, .5f, 0);
        glVertexAttrib2f(3, 0, 0);
        glVertexAttrib1f(4, 0);
        glVertexAttrib1f(5, 0);
        glGenFramebuffers(1, &framebuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glGenTextures(1, attachments.data());
        glBindTexture(GL_TEXTURE_2D, attachments[0]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA32F, Size, Size, 0, GL_RGBA, GL_FLOAT, nullptr);
        glFramebufferTexture2D(
            GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, attachments[0], 0);
        glDrawBuffer(GL_COLOR_ATTACHMENT0);
        ASSERT_EQ(glCheckFramebufferStatus(GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
        glDisable(GL_CULL_FACE);
        glViewport(0, 0, Size, Size);

        // One layer each of green with full cut-out, a flat normal, and a surface image whose
        // alpha holds the leaf thickness.
        glGenTextures(static_cast<GLsizei>(maps.size()), maps.data());
        const std::array<std::array<std::uint8_t, 4>, 3> texels{
            {{70, 190, 60, 255}, {128, 128, 255, 255}, {255, 160, 0, 255}}};
        for (std::size_t map = 0; map < maps.size(); ++map) {
            std::vector<std::uint8_t> data;
            for (int i = 0; i < 16; ++i)
                data.insert(data.end(), texels[map].begin(), texels[map].end());
            glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(map));
            glBindTexture(GL_TEXTURE_2D_ARRAY, maps[map]);
            glTexImage3D(GL_TEXTURE_2D_ARRAY,
                         0,
                         GL_RGBA8,
                         4,
                         4,
                         1,
                         0,
                         GL_RGBA,
                         GL_UNSIGNED_BYTE,
                         data.data());
            glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        }
        glUniform1i(Uniform("u_coverColor"), 0);
        glUniform1i(Uniform("u_coverNormal"), 1);
        glUniform1i(Uniform("u_coverOrm"), 2);
    }

    // The page's vectors are the transmitted tint and light, the back tint and cut-off, then
    // thickness in alpha, a drawn back, and the page marked as bound.
    void Draw(float page,
              float sun_travel_z,
              float transmitted,
              float bound,
              GLsizei count = 1,
              bool read = true) {
        std::array<float, 48 * 4> vectors{};
        const auto first = std::to_array<float>(
            {.3f, .9f, .3f, transmitted, .8f, .9f, .8f, .5f, 1.f, 1.f, bound, 0.f});
        std::copy(first.begin(), first.end(), vectors.begin());
        glUniform4fv(Uniform("u_coverPage[0]"), 48, vectors.data());
        glUniform3f(Uniform("u_sunDirection"), 0, 0, sun_travel_z);
        glVertexAttrib1f(6, 1024.f * page);
        constexpr std::array<float, 4> clear{};
        glClearBufferfv(GL_COLOR, 0, clear.data());
        glDrawArraysInstanced(GL_TRIANGLES, 0, 12, count);
        if (read)
            glReadPixels(0, 0, Size, Size, GL_RGBA, GL_FLOAT, pixels.data());
        ASSERT_EQ(glGetError(), GL_NO_ERROR);
    }
};

// A cover card whose surface page comes from a kit: the page's colour reaches the screen, light
// from behind crosses the leaf where its thickness allows, and a draw with no bound page is the
// plain blade as before.
TEST_F(CoverScene, ALeafIsLitFromBehindAndAPageNeverBoundKeepsTheBlade) {
    Prepare();
    ASSERT_FALSE(HasFailure());
    const auto centre = (64 * Size + 64) * 4;
    // The sun travels away from the eye (front lit), and toward it (the leaf is backlit).
    Draw(1, -1, 0, 1);
    ASSERT_FALSE(HasFailure());
    const float front_green = pixels[centre + 1], front_red = pixels[centre];
    EXPECT_GT(pixels[centre + 3], .9f);
    EXPECT_GT(front_green, front_red) << "the page's green colour reaches the screen";

    Draw(1, 1, 0, 1);
    ASSERT_FALSE(HasFailure());
    const float behind_dark = pixels[centre + 1];
    EXPECT_LT(behind_dark, front_green * .5f) << "without leaf light the far side stays dark";

    Draw(1, 1, .8f, 1);
    ASSERT_FALSE(HasFailure());
    const float behind_lit = pixels[centre + 1];
    EXPECT_GT(behind_lit, behind_dark * 2.f) << "light crosses a leaf that passes light";
    EXPECT_GT(pixels[centre + 1], pixels[centre]) << "and takes the leaf's tint";

    // The same card with the page unbound is the drawn blade, so it takes no page colour.
    Draw(1, -1, 0, 0);
    ASSERT_FALSE(HasFailure());
    const float blade_green = pixels[centre + 1];
    Draw(0, -1, 0, 1);
    ASSERT_FALSE(HasFailure());
    EXPECT_EQ(pixels[centre + 1], blade_green) << "no page and no flag draw the same blade";
}

// The cost of a dense patch of cover cards, drawn as blades and from a surface page. It stacks
// every card on one spot, which is the worst case for overdraw. By default it draws a few cards
// for a few frames, so that the measurement itself stays working. For the real figure:
//   LUMINUMBRA_MEASURE_COVER_PATCH=1 [LUMINUMBRA_COVER_PATCH_CARDS=65536] shader_scene_render_test
//     --gtest_filter=CoverScene.TheCostOfADensePatch
// It prints one COVER_PATCH_DEVICE line (vendor, renderer and version, separated by '|') and one
// COVER_PATCH_COST line with the mean milliseconds of each frame. Only a measuring run may leave
// software GL; tools/perf/cover_patch_cost.py runs it and refuses software figures.
TEST_F(CoverScene, TheCostOfADensePatch) {
    Prepare();
    ASSERT_FALSE(HasFailure());
    const bool measuring = std::getenv("LUMINUMBRA_MEASURE_COVER_PATCH") != nullptr;
    GLsizei cards = measuring ? 16384 : 16;
    if (const char* text = measuring ? std::getenv("LUMINUMBRA_COVER_PATCH_CARDS") : nullptr)
        cards = std::clamp(std::atoi(text), 1, 1 << 20);
    const int warmup = measuring ? 5 : 1, frames = measuring ? 30 : 2;
    // Mean milliseconds per frame of one kind of card: blade, surface page, or backlit page.
    const auto measure = [&](float page, float travel, float transmitted, float bound) {
        double total = 0;
        for (int frame = 0; frame < warmup + frames; ++frame) {
            glFinish();
            const auto start = std::chrono::steady_clock::now();
            Draw(page, travel, transmitted, bound, cards, false);
            glFinish();
            const std::chrono::duration<double, std::milli> taken =
                std::chrono::steady_clock::now() - start;
            if (frame >= warmup)
                total += taken.count();
        }
        return total / frames;
    };
    const double blade = measure(0, -1, 0, 0);
    const double page = measure(1, -1, 0, 1);
    const double backlit = measure(1, 1, .8f, 1);
    ASSERT_FALSE(HasFailure());
    // The device identity travels with the figure so that a script can refuse software timings.
    const auto text = [](GLenum name) {
        const auto* value = glGetString(name);
        return std::string(value ? reinterpret_cast<const char*>(value) : "");
    };
    std::printf("COVER_PATCH_DEVICE vendor=%s|renderer=%s|version=%s\n",
                text(GL_VENDOR).c_str(),
                text(GL_RENDERER).c_str(),
                text(GL_VERSION).c_str());
    std::printf("COVER_PATCH_COST cards=%d blade_ms=%.4f page_ms=%.4f backlit_ms=%.4f "
                "page_over_blade=%.3f backlit_over_blade=%.3f\n",
                static_cast<int>(cards),
                blade,
                page,
                backlit,
                page / blade,
                backlit / blade);
    EXPECT_GT(blade, 0.0);
    EXPECT_GT(page, 0.0);
    EXPECT_GT(backlit, 0.0);
}

TEST_F(ShaderScene, BirchAndPineTurnByStandAndKeepUnrampedCardsUnchanged) {
    Kernel(Expand(Source("res/shaders/foliage.vert")),
           Expand(Source("res/shaders/foliage.frag")),
           0,
           GL_RGBA32F);
    ASSERT_FALSE(HasFailure());
    glm::mat4 view(1);
    glUniformMatrix4fv(Uniform("u_projection"), 1, GL_FALSE, &view[0][0]);
    glUniform1f(Uniform("u_fadeStart"), 10);
    glUniform1f(Uniform("u_fadeEnd"), 20);
    glUniform3f(Uniform("u_sunDirection"), 0, -1, 0);
    glUniform3f(Uniform("u_moonDir"), 0, 1, 0);
    glUniform3f(Uniform("u_ambientColor"), 1, 1, 1);
    glVertexAttrib2f(1, .8f, 1.6f);
    glVertexAttrib4f(2, .2f, .35f, .15f, 0);
    // Identical summer albedo. Birch triples red and reduces green and blue
    // in autumn, pine has four neutral keys.
    constexpr auto ramps = std::to_array<GLuint>(
        {0x40c04040u, 0x40304040u, 0x40104040u, 0x40404040u, 0x40404040u, 0x40404040u});
    glUniform3uiv(Uniform("u_seasonRamps[0]"), 2, ramps.data());
    const auto sample = [&](float ramp, float phase, float x) {
        view[3].x = -x;
        glUniformMatrix4fv(Uniform("u_view"), 1, GL_FALSE, &view[0][0]);
        glUniform3f(Uniform("u_cameraPos"), x, 0, 3);
        glUniform1f(Uniform("u_seasonPhase"), phase);
        glVertexAttrib3f(0, x, -.8f, 0);
        glVertexAttrib1f(6, ramp);
        glClear(GL_COLOR_BUFFER_BIT);
        glDrawArraysInstanced(GL_TRIANGLES, 0, 12, 1);
        std::array<float, 4> rgba{};
        glReadPixels(Size / 2, Size / 2, 1, 1, GL_RGBA, GL_FLOAT, rgba.data());
        EXPECT_GT(rgba.back(), .9f);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        return rgba;
    };
    const auto birch = sample(1, .25f, 0);
    const auto pine = sample(2, .25f, 0);
    EXPECT_GT(birch[0], birch[1]);
    EXPECT_LT(pine[0], pine[1]);
    EXPECT_GT(birch[0], 2.f * pine[0]);
    EXPECT_EQ(pine, sample(2, 0, 0));
    // Compare neighbouring stands at the same instant on the rising edge.
    const auto late = sample(1, .125f, 0);
    const auto early = sample(1, .125f, 8);
    EXPECT_LT(late[0], late[1]);
    EXPECT_GT(early[0], early[1]);
    EXPECT_NEAR(late[0], sample(1, .125f, 4)[0], .00001f);
    EXPECT_NEAR(late[0], sample(1, 1.125f, 0)[0], .00001f);
    const auto untinted = sample(0, .25f, 0);
    EXPECT_EQ(untinted, sample(0, .5f, 0));
    EXPECT_NEAR(untinted[1], pine[1], .00001f);
    // The stand at the origin runs one sixteenth of a cycle late. Give
    // each red key a distinct value to check the order and wrap to spring.
    glUniform3ui(Uniform("u_seasonRamps[0]"), 0x80402010u, 0x40404040u, 0x40404040u);
    EXPECT_NEAR(sample(1, .0625f, 0)[0], untinted[0] * .5f, .00001f);
    EXPECT_NEAR(sample(1, .3125f, 0)[0], untinted[0], .00001f);
    EXPECT_NEAR(sample(1, .5625f, 0)[0], untinted[0] * 2.f, .00001f);
    EXPECT_NEAR(sample(1, .8125f, 0)[0], untinted[0] * .25f, .00001f);
}

TEST_F(ShaderScene, CanopyReducesCoveredSnowTexelsAndHollowsCollectWater) {
    using Luminumbra::Rendering::LocalPrecipitation;
    Kernel(R"GLSL(#version 450 core
out vec2 uv;
void main() {
    uv = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
    gl_Position = vec4(uv * 2.0 - 1.0, 0, 1);
}
)GLSL",
           "#version 450 core\n" + Source("res/shaders/surface_weather.glsl") + R"GLSL(
in vec2 uv;
out vec4 result;
void main() {
    vec3 p = vec3((uv.x - 0.5) * 9.0, 0.0, (uv.y - 0.5) * 9.0);
    vec4 material = vec4(1.0);
    applySurfaceWeather(material, p, 1.0, 1.0, vec4(1.0, 0.4, -0.2, 0.004), 1.0, true);
    result = vec4(localSnowCover(0.6, p, 1.0), material.r, material.a, 1.0);
}
)GLSL",
           0,
           GL_RGBA32F);
    ASSERT_FALSE(HasFailure());
    glUniform4f(Uniform("u_surfaceHistory"), .5f, .5f, 0, 0);
    LocalPrecipitation local;
    const auto render = [&] {
        glUniform4fv(Uniform("u_surfaceRoof"), 1, &local.roof.x);
        glUniformMatrix4fv(Uniform("u_surfaceHeights"), 1, GL_FALSE, &local.heights[0][0]);
        glUniformMatrix4fv(Uniform("u_surfaceCatchment"), 1, GL_FALSE, &local.catchment[0][0]);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        std::vector<std::array<float, 4>> pixels(PixelCount);
        glReadPixels(0, 0, Size, Size, GL_RGBA, GL_FLOAT, pixels.data());
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        return pixels;
    };
    const auto covered = [](const auto& pixels) {
        return std::count_if(
            pixels.begin(), pixels.end(), [](const auto& p) { return p[0] > .5f; });
    };
    local.Terrain(glm::vec2(0), [](float, float) { return 0.f; });
    const auto open = render();
    local.Shelter({0, 3, 0}, 3.f);
    const auto under = render();
    EXPECT_EQ(covered(open), PixelCount);
    EXPECT_LT(covered(under), covered(open) * 3 / 4);
    EXPECT_GT(covered(under), 0);
    constexpr auto center = (Size / 2) * Size + Size / 2;
    EXPECT_GT(under[center][1], open[center][1]);
    EXPECT_GT(under[center][2], open[center][2]);
    local.Terrain(glm::vec2(0), [](float x, float z) {
        return std::max(std::abs(x), std::abs(z)) > 2.f ? 1.f : 0.f;
    });
    const auto hollow = render();
    EXPECT_GT(hollow[center][0], open[center][0]);
    EXPECT_LT(hollow[center][1], open[center][1]);
    EXPECT_LT(hollow[center][2], open[center][2]);
}

TEST_F(ShaderScene, DuskSkyAzimuthContinuity) {
    Sky(true);
}
} // namespace
