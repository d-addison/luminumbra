// The seed and LMSH are generated from the same GLB used for admission tests.
#include "rendering/static_scene/MaterialLibrary.h"
#include <glad/glad.h>
#include <glm/ext/matrix_clip_space.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <gtest/gtest.h>
#include <luminumbra/rendering/StaticRenderer.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace {
using namespace Luminumbra::Rendering;
const std::filesystem::path fixture(MATLIB_FIXTURE);
MaterialLibrary Load() {
    std::string pin;
    std::ifstream(fixture / "pin") >> pin;
    return MaterialLibrary::Load(fixture / "seed", pin, MATLIB_REGISTRY);
}

RenderView View() {
    RenderViewDescription desc;
    desc.width = desc.height = 64;
    desc.revision = 1;
    desc.near_plane = .1;
    desc.far_plane = 100;
    const auto projection = glm::orthoRH_ZO(0., 1., 0., 1., desc.far_plane, desc.near_plane);
    std::copy_n(glm::value_ptr(projection), 16, desc.projection.begin());
    return RenderView::Validate(desc);
}

// Count actual driver calls. A cache hit must not hide a per-draw rebind.
struct Counts {
    static inline PFNGLBINDTEXTUREPROC bind;
    static inline PFNGLTEXTURESUBIMAGE3DPROC upload;
    static inline unsigned binds{}, uploads{};
    static inline GLuint base{}, data_array{};
    static void APIENTRY Bind(GLenum target, GLuint name) {
        if (target == GL_TEXTURE_2D_ARRAY && name) {
            GLint unit = 0;
            glGetIntegerv(GL_ACTIVE_TEXTURE, &unit);
            if (unit == GL_TEXTURE5)
                base = name;
            if (unit == GL_TEXTURE6)
                data_array = name;
            ++binds;
        }
        bind(target, name);
    }
    static void APIENTRY Upload(GLuint name,
                                GLint level,
                                GLint x,
                                GLint y,
                                GLint z,
                                GLsizei w,
                                GLsizei h,
                                GLsizei d,
                                GLenum format,
                                GLenum type,
                                const void* data) {
        ++uploads;
        upload(name, level, x, y, z, w, h, d, format, type, data);
    }
    Counts() {
        binds = uploads = 0;
        base = data_array = 0;
        bind = glad_glBindTexture;
        upload = glad_glTextureSubImage3D;
        glad_glBindTexture = Bind;
        glad_glTextureSubImage3D = Upload;
    }
    ~Counts() {
        glad_glBindTexture = bind;
        glad_glTextureSubImage3D = upload;
    }
};

TEST(MaterialLibrary, CompiledBaseColorSpace) {
    const auto library = Load();
    const auto legacy = library.LoadPart(fixture / "legacy.lmesh", "legacy");
    ASSERT_EQ(legacy.size(), 1u);
    EXPECT_EQ(legacy.front().material, library.Resolve("wood_raw", "").material);
    for (const auto* name : {"linear.lmesh", "missing.lmesh"}) {
        SCOPED_TRACE(name);
        ASSERT_TRUE(std::filesystem::is_regular_file(fixture / name));
        ASSERT_TRUE(
            std::filesystem::is_regular_file(fixture / (std::string(name) + ".matlib.json")));
        EXPECT_THROW(library.LoadPart(fixture / name, "invalid"), std::invalid_argument);
    }
}

TEST(MaterialLibraryGL, DarkGradientRoundTrip) {
    const auto library = Load();
    const auto scene = std::make_shared<StaticDrawSnapshot>();
    scene->draws = library.LoadPart(fixture / "part.lmesh", "gradient");
    ASSERT_EQ(scene->draws.size(), 1u);
    auto& draw = scene->draws.front();
    draw.material = library.Resolve("dark_ramp", "").material;
    draw.model[14] = -3;
    StaticRenderer renderer(MATLIB_ROOT, true);
    Counts counts;
    ASSERT_EQ(renderer.Render(View(), scene).draw_count, 1u);
    ASSERT_NE(counts.base, 0u);

    // Sample the actual bound array before the RGBA8 G-buffer quantizes it again.
    // The ramp sorts first in the compiled fixture, at layer zero.
    const char* source = R"(#version 450 core
        layout(local_size_x = 8, local_size_y = 8) in;
        layout(binding = 0) uniform sampler2DArray tiles;
        layout(std430, binding = 0) buffer Result { float blue[64]; };
        void main() {
            blue[gl_LocalInvocationIndex] = texelFetch(tiles, ivec3(gl_LocalInvocationID), 0).b;
        })";
    const GLuint program = glCreateShaderProgramv(GL_COMPUTE_SHADER, 1, &source);
    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    ASSERT_EQ(linked, GL_TRUE);
    std::array<float, 64> samples{};
    GLuint buffer = 0;
    glCreateBuffers(1, &buffer);
    glNamedBufferStorage(buffer, sizeof(samples), nullptr, 0);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, buffer);
    glBindTextureUnit(0, counts.base);
    glUseProgram(program);
    glDispatchCompute(1, 1, 1);
    glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
    glGetNamedBufferSubData(buffer, 0, sizeof(samples), samples.data());
    glUseProgram(0);
    glDeleteProgram(program);
    glDeleteBuffers(1, &buffer);
    ASSERT_EQ(glGetError(), GL_NO_ERROR);

    double error = 0, linear_error = 0;
    for (size_t i = 0; i < samples.size(); ++i) {
        const double target = static_cast<double>(i) / 8192;
        ASSERT_TRUE(std::isfinite(samples[i]));
        error = std::max(error, std::abs(samples[i] - target));
        linear_error = std::max(linear_error, std::abs(std::round(255 * target) / 255 - target));
    }
    constexpr double bound = .00035;
    RecordProperty("max_linear_error", std::to_string(error));
    RecordProperty("rgba8_control_error", std::to_string(linear_error));
    EXPECT_GT(linear_error, bound);
    EXPECT_LE(error, bound);
    GLint format = 0;
    glGetTextureLevelParameteriv(counts.base, 0, GL_TEXTURE_INTERNAL_FORMAT, &format);
    EXPECT_EQ(format, GL_SRGB8_ALPHA8);
}

TEST(MaterialLibraryGL, SharedPartsAndLinearTile) {
    const auto library = Load();
    const auto scene = std::make_shared<StaticDrawSnapshot>();
    for (int i = 0; i < 16; ++i) {
        auto draws = library.LoadPart(fixture / "part.lmesh", std::to_string(i));
        ASSERT_EQ(draws.size(), 1u);
        auto& draw = draws.front();
        draw.model[14] = -3;
        scene->draws.push_back(draw);
        EXPECT_EQ(scene->draws.front().material, draw.material);
    }
    StaticRenderer renderer(MATLIB_ROOT, true);
    Counts counts;
    const auto frame = renderer.Render(View(), scene);
    EXPECT_EQ(frame.draw_count, 16u);
    EXPECT_EQ(frame.uploaded_textures, 2u);
    // One whole colour array and one upload per layer and mip of the data array.
    const auto& tiles = scene->draws.front().material->library;
    ASSERT_TRUE(tiles);
    const auto levels = static_cast<unsigned>(std::bit_width(tiles->edge));
    const auto uploads = 1u + 2u * tiles->entries * levels;
    EXPECT_EQ(counts.uploads, uploads);
    EXPECT_EQ(counts.binds, 2u);
    ASSERT_NE(counts.data_array, 0u);
    GLint format = 0;
    for (unsigned level = 0; level < levels; ++level) {
        glGetTextureLevelParameteriv(
            counts.data_array, static_cast<GLint>(level), GL_TEXTURE_INTERNAL_FORMAT, &format);
        EXPECT_EQ(format, GL_RGBA8);
    }
    // The second checker texel carries height 16 in the normal's alpha channel.
    const auto entry = scene->draws.front().material->library_entry;
    std::array<std::uint8_t, 4> normal{};
    glGetTextureSubImage(counts.data_array,
                         0,
                         1,
                         0,
                         static_cast<GLint>(2 * entry),
                         1,
                         1,
                         1,
                         GL_RGBA,
                         GL_UNSIGNED_BYTE,
                         sizeof(normal),
                         normal.data());
    EXPECT_EQ(normal, (std::array<std::uint8_t, 4>{128, 128, 255, 16}));
    // StaticRenderer leaves the actual G-buffer selected for depth readback.
    std::vector<float> pixels(64 * 64 * 4);
    glReadBuffer(GL_COLOR_ATTACHMENT2);
    glReadPixels(0, 0, 64, 64, GL_RGBA, GL_FLOAT, pixels.data());
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    std::array<double, 4> sums{};
    unsigned covered = 0;
    for (size_t i = 0; i < frame.coverage8.size(); ++i) {
        if (!frame.coverage8[i])
            continue;
        ++covered;
        for (size_t c = 0; c < sums.size(); ++c)
            sums[c] += pixels[4 * i + c];
    }
    ASSERT_GT(covered, 1900u);
    // Alternating sRGB (120,96,72) and (136,112,88), ORM G = 192/208.
    EXPECT_NEAR(sums[0] / covered, .217, .006);
    EXPECT_NEAR(sums[1] / covered, .140, .006);
    EXPECT_NEAR(sums[2] / covered, .081, .006);
    EXPECT_NEAR(sums[3] / covered, 200. / 255., .006);
    EXPECT_EQ(renderer.Render(View(), scene).uploaded_textures, 0u);
    EXPECT_EQ(counts.uploads, uploads);
    EXPECT_EQ(counts.binds, 4u);

    // A strip changes the layer and V transform without replacing either array.
    for (const auto* strip : {"rail", "bead"}) {
        auto trimmed = std::make_shared<StaticDrawSnapshot>();
        auto& draw = trimmed->draws.emplace_back(scene->draws.front());
        draw.material = library.Resolve("wood_trim", strip).material;
        EXPECT_EQ(renderer.Render(View(), trimmed).uploaded_textures, 0u);
        glReadBuffer(GL_COLOR_ATTACHMENT2);
        std::array<float, 4> sample{};
        glReadPixels(8, 8, 1, 1, GL_RGBA, GL_FLOAT, sample.data());
        ASSERT_EQ(glGetError(), GL_NO_ERROR);
        const double roughness = std::string_view(strip) == "rail" ? 192. : 208.;
        const double red = std::string_view(strip) == "rail" ? .188 : .246;
        EXPECT_NEAR(sample[0], red, .005);
        EXPECT_NEAR(sample[3], roughness / 255., .005);
    }
    EXPECT_EQ(counts.uploads, uploads);
    EXPECT_EQ(counts.binds, 8u);

    // The world-space tint must affect a shared tile even without baked vertex wear.
    auto tinted = std::make_shared<StaticDrawSnapshot>();
    auto& tile = tinted->draws.emplace_back(scene->draws.front());
    ASSERT_TRUE(tile.mesh->wear.empty());
    auto material = std::make_shared<StaticMaterial>(*tile.material);
    material->wear.enabled = true;
    material->wear.macro_amplitude = 0.5;
    tile.material = material;
    ASSERT_EQ(renderer.Render(View(), tinted).uploaded_textures, 0u);
    std::vector<float> result(pixels.size());
    glReadBuffer(GL_COLOR_ATTACHMENT2);
    glReadPixels(0, 0, 64, 64, GL_RGBA, GL_FLOAT, result.data());
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    double difference = 0;
    for (size_t i = 0; i < frame.coverage8.size(); ++i) {
        if (!frame.coverage8[i])
            continue;
        difference += std::abs(result[4 * i] - pixels[4 * i]);
        EXPECT_EQ(result[4 * i + 3], pixels[4 * i + 3]);
    }
    EXPECT_GT(difference / covered, .001);
}
} // namespace
