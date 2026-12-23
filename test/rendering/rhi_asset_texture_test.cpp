#include "../performance/shieldrt_gl_harness.h"
#include "../support/UniqueTempPath.h"
#include "core/AssetManager.h"
#include "rendering/rhi/gl/Resources.h"
#include "rhi_migration_capture.h"

#include <array>
#include <fstream>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::TestSupport {
namespace {

constexpr int width = 5, height = 4;

struct AssetFormat {
    unsigned channels;
    GLenum format;
    GLint storage;
    const char* label;
};

constexpr AssetFormat formats[] = {{1, GL_RED, GL_R8, "R8"},
                                   {2, GL_RG, GL_RG8, "RG8"},
                                   {3, GL_RGB, GL_RGB8, "RGB8"},
                                   {4, GL_RGBA, GL_RGBA8, "RGBA8"}};

// Write a top-origin, uncompressed TGA in gray, gray-alpha, BGR or BGRA order.
// Keep the independent, tightly packed expected bytes in decoder order.
std::vector<unsigned char> write_image(const ScopedTempFile& file, unsigned channels) {
    std::array<unsigned char, 18> header{};
    header[2] = channels < 3 ? 3 : 2;
    header[12] = width;
    header[14] = height;
    header[16] = static_cast<unsigned char>(8 * channels);
    header[17] = channels == 2 || channels == 4 ? 0x28 : 0x20;
    std::ofstream output(file.Path(), std::ios::binary);
    output.write(reinterpret_cast<const char*>(header.data()),
                 static_cast<std::streamsize>(header.size()));
    std::vector<unsigned char> expected;
    for (unsigned i = 0; i < width * height; ++i) {
        std::array<unsigned char, 4> pixel{};
        for (unsigned channel = 0; channel < channels; ++channel) {
            pixel[channel] = static_cast<unsigned char>(9 + 7 * i + 31 * channel);
            expected.push_back(pixel[channel]);
        }
        if (channels >= 3)
            std::swap(pixel[0], pixel[2]);
        output.write(reinterpret_cast<const char*>(pixel.data()), channels);
    }
    output.close();
    EXPECT_TRUE(output);
    return expected;
}

struct AssetCalls {
    static inline PFNGLGENTEXTURESPROC generate = nullptr;
    static inline PFNGLDELETETEXTURESPROC release = nullptr;
    static inline PFNGLGENERATETEXTUREMIPMAPPROC mipmap = nullptr;
    static inline GLuint last_created = 0;
    static inline int created = 0, deleted = 0;
    static inline bool fail_mips = false;

    static void APIENTRY create(GLsizei count, GLuint* names) {
        created += count;
        generate(count, names);
        if (count == 1)
            last_created = *names;
    }
    static void APIENTRY destroy(GLsizei count, const GLuint* names) {
        deleted += count;
        release(count, names);
    }
    static void APIENTRY build(GLuint texture) {
        mipmap(fail_mips ? 0u : texture);
    }
    AssetCalls() {
        created = deleted = 0;
        last_created = 0;
        fail_mips = false;
        generate = std::exchange(glGenTextures, create);
        release = std::exchange(glDeleteTextures, destroy);
        mipmap = std::exchange(glGenerateTextureMipmap, build);
    }
    ~AssetCalls() {
        glGenTextures = generate;
        glDeleteTextures = release;
        glGenerateTextureMipmap = mipmap;
    }
};

GLint state(GLenum parameter) {
    GLint value = 0;
    glGetIntegerv(parameter, &value);
    return value;
}

void check_levels(MigrationCapture& capture,
                  GLuint texture,
                  const AssetFormat& format,
                  const std::vector<unsigned char>& expected,
                  unsigned& dispatches) {
    GLint value = 0;
    for (const auto parameter : {GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T}) {
        glGetTextureParameteriv(texture, static_cast<GLenum>(parameter), &value);
        EXPECT_EQ(value, GL_REPEAT);
    }
    glGetTextureParameteriv(texture, GL_TEXTURE_MIN_FILTER, &value);
    EXPECT_EQ(value, GL_LINEAR_MIPMAP_LINEAR);
    glGetTextureParameteriv(texture, GL_TEXTURE_MAG_FILTER, &value);
    EXPECT_EQ(value, GL_LINEAR);

    // Generate the reference chain from the fixture bytes on the same driver.
    GLuint reference = 0, sampled = 0;
    glCreateTextures(GL_TEXTURE_2D, 1, &reference);
    glBindTexture(GL_TEXTURE_2D, reference);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D,
                 0,
                 format.storage,
                 width,
                 height,
                 0,
                 format.format,
                 GL_UNSIGNED_BYTE,
                 expected.data());
    glGenerateMipmap(GL_TEXTURE_2D);
    glCreateTextures(GL_TEXTURE_2D, 1, &sampled);
    glTextureStorage2D(sampled, 3, GL_RGBA8, width, height);
    glBindTextureUnit(0, texture);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    for (int level = 0; level < 3; ++level) {
        SCOPED_TRACE(level);
        const auto w = static_cast<unsigned>(width >> level);
        const auto h = static_cast<unsigned>(height >> level);
        glGetTextureLevelParameteriv(texture, level, GL_TEXTURE_WIDTH, &value);
        EXPECT_EQ(value, static_cast<GLint>(w));
        glGetTextureLevelParameteriv(texture, level, GL_TEXTURE_HEIGHT, &value);
        EXPECT_EQ(value, static_cast<GLint>(h));
        glGetTextureLevelParameteriv(texture, level, GL_TEXTURE_INTERNAL_FORMAT, &value);
        EXPECT_EQ(value, format.storage);
        const auto read = [=](GLuint name, GLenum layout, unsigned channels) {
            std::vector<unsigned char> pixels(w * h * channels);
            glGetTextureImage(name,
                              level,
                              layout,
                              GL_UNSIGNED_BYTE,
                              static_cast<GLsizei>(pixels.size()),
                              pixels.data());
            return pixels;
        };
        const auto pixels = read(texture, format.format, format.channels);
        EXPECT_EQ(pixels, read(reference, format.format, format.channels));
        if (level == 0) {
            EXPECT_EQ(pixels, expected);
        }
        const auto label = std::string(format.label) + "_" + std::to_string(level);
        capture.plane(label,
                      w,
                      h,
                      format.label,
                      w * format.channels,
                      std::as_bytes(std::span(pixels)),
                      0,
                      static_cast<unsigned>(level));

        glUniform1i(0, level);
        glBindImageTexture(0, sampled, level, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA8);
        glDispatchCompute(w, h, 1);
        ++dispatches;
        glMemoryBarrier(GL_TEXTURE_UPDATE_BARRIER_BIT);
        const auto rgba = read(sampled, GL_RGBA, 4);
        EXPECT_EQ(rgba, read(reference, GL_RGBA, 4));
        capture.plane(label + "_sampled",
                      w,
                      h,
                      "RGBA8",
                      w * 4,
                      std::as_bytes(std::span(rgba)),
                      0,
                      static_cast<unsigned>(level));
    }
    glDeleteTextures(1, &sampled);
    glDeleteTextures(1, &reference);
}

TEST(RhiMigration, AssetChannelsAndFailure) {
    using luminumbra_shieldrt::GlString;
    luminumbra_shieldrt::HiddenGlContext context("Asset texture");
    if (!context.ready())
        GTEST_SKIP() << context.error();
    MigrationCapture capture(GlString(GL_RENDERER), GlString(GL_VERSION));
    std::string error;
    const auto program = luminumbra_shieldrt::CompileComputeProgram(R"(#version 450 core
layout(local_size_x=1) in;
layout(binding=0) uniform sampler2D source;
layout(binding=0, rgba8) writeonly uniform image2D result;
layout(location=0) uniform int level;
void main() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    vec2 uv = (vec2(p) + 0.5) / vec2(imageSize(result));
    imageStore(result, p, textureLod(source, uv + vec2(1, -1), float(level)));
}
)",
                                                                    error);
    ASSERT_NE(program, 0u) << error;
    glUseProgram(program);
    ScopedTempFile file("asset_texture_", ".tga");
    const auto path = file.Path().string();
    std::ofstream(file.Path(), std::ios::binary) << "broken";
    {
        const AssetCalls calls;
        EXPECT_FALSE(AssetManager::LoadTexture(path.c_str()));
        EXPECT_EQ(AssetCalls::created, 0);
        EXPECT_EQ(AssetCalls::deleted, 0);
    }

    unsigned dispatches = 0;
    for (const auto& format : formats) {
        SCOPED_TRACE(format.label);
        const auto expected = write_image(file, format.channels);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 8);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 9);
        const AssetCalls calls;
        AssetCalls::fail_mips = true;
        EXPECT_FALSE(AssetManager::LoadTexture(path.c_str()));
        EXPECT_EQ(AssetCalls::created, 1);
        EXPECT_EQ(AssetCalls::deleted, 1);
        EXPECT_NE(AssetCalls::last_created, 0u);
        EXPECT_FALSE(glIsTexture(AssetCalls::last_created));
        EXPECT_EQ(state(GL_UNPACK_ALIGNMENT), 8);
        EXPECT_EQ(state(GL_UNPACK_ROW_LENGTH), 9);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);

        AssetCalls::fail_mips = false;
        auto asset = AssetManager::LoadTexture(path.c_str());
        ASSERT_TRUE(asset);
        const auto handle = asset->texture();
        ASSERT_TRUE(asset->resources().valid(handle));
        EXPECT_EQ(asset->resources().allocated_bytes(), (5u * 4 + 2u * 2 + 1u) * format.channels);
        const auto name = Rendering::Rhi::Gl::Resources::sampled_name(
            asset->resources(), handle, Rendering::Rhi::ViewDimension::Image2D);
        ASSERT_NE(name, 0u);
        EXPECT_EQ(state(GL_TEXTURE_BINDING_2D), static_cast<GLint>(name));
        EXPECT_EQ(state(GL_UNPACK_ALIGNMENT), 8);
        EXPECT_EQ(state(GL_UNPACK_ROW_LENGTH), 9);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        check_levels(capture, name, format, expected, dispatches);
        const auto before = AssetCalls::deleted;
        asset->destroy();
        EXPECT_FALSE(asset->texture());
        EXPECT_FALSE(asset->resources().valid(handle));
        EXPECT_EQ(asset->resources().allocated_bytes(), 0u);
        EXPECT_FALSE(glIsTexture(name));
        asset->destroy();
        asset.reset();
        EXPECT_EQ(AssetCalls::deleted, before + 1);
        EXPECT_EQ(AssetCalls::created, 2);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
    glUseProgram(0);
    glDeleteProgram(program);
    EXPECT_EQ(dispatches, 12u);
    EXPECT_EQ(state(GL_TEXTURE_BINDING_2D), 0);
    capture.finish(0, dispatches, "texture=0", glGetError());
}

} // namespace
} // namespace Luminumbra::TestSupport
