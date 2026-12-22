#pragma once

#include "../../kit/KitTexture.h"

#include <array>
#include <glad/glad.h>
#include <string_view>

namespace Luminumbra::Rendering::Rhi::Gl {
// The core-only loader omits the S3TC extension tokens.
inline constexpr GLenum kBc1Srgb = 0x8C4C; // GL_COMPRESSED_SRGB_S3TC_DXT1_EXT

inline Kit::TextureSupport KitTextureSupport() {
    bool s3tc = false;
    GLint count = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &count);
    for (GLint i = 0; i < count; ++i) {
        const auto* text = glGetStringi(GL_EXTENSIONS, static_cast<GLuint>(i));
        if (text && std::string_view(reinterpret_cast<const char*>(text)) ==
                        "GL_EXT_texture_compression_s3tc")
            s3tc = true;
    }
    const auto sampled = [](GLenum format) {
        GLint supported = 0;
        glGetInternalformativ(GL_TEXTURE_2D, format, GL_INTERNALFORMAT_SUPPORTED, 1, &supported);
        return supported == GL_TRUE;
    };
    return {.bc1 = s3tc && sampled(kBc1Srgb),
            .bc5 = sampled(GL_COMPRESSED_RG_RGTC2),
            .bc7 = sampled(GL_COMPRESSED_RGBA_BPTC_UNORM) &&
                   sampled(GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM),
            .bc4 = sampled(GL_COMPRESSED_RED_RGTC1),
            .bc6h = sampled(GL_COMPRESSED_RGB_BPTC_UNSIGNED_FLOAT)};
}

// Both mesh adoption and the static pass may inherit arbitrary host pixel state.
class TextureUnpack {
    GLint unpack_buffer{};
    static constexpr auto unpack_names = std::to_array<GLenum>({GL_UNPACK_ALIGNMENT,
                                                                GL_UNPACK_ROW_LENGTH,
                                                                GL_UNPACK_SKIP_ROWS,
                                                                GL_UNPACK_SKIP_PIXELS,
                                                                GL_UNPACK_IMAGE_HEIGHT,
                                                                GL_UNPACK_SKIP_IMAGES,
                                                                GL_UNPACK_SWAP_BYTES,
                                                                GL_UNPACK_LSB_FIRST});
    std::array<GLint, unpack_names.size()> unpack_values{};

public:
    TextureUnpack() {
        glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &unpack_buffer);
        for (std::size_t i = 0; i < unpack_names.size(); ++i) {
            glGetIntegerv(unpack_names[i], &unpack_values[i]);
            glPixelStorei(unpack_names[i], i == 0 ? 1 : 0);
        }
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    }
    ~TextureUnpack() {
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, static_cast<GLuint>(unpack_buffer));
        for (std::size_t i = 0; i < unpack_names.size(); ++i)
            glPixelStorei(unpack_names[i], unpack_values[i]);
    }
    TextureUnpack(const TextureUnpack&) = delete;
    TextureUnpack& operator=(const TextureUnpack&) = delete;
};

// The caller owns unpack state. Restores the previous binding.
bool UploadSampledTexture(const StaticTexture& texture,
                          const StaticSampler& sampler,
                          GLuint& name,
                          const char* label,
                          unsigned first = 0);

// The caller owns binding and pixel-unpack state.
inline void UploadStaticTexture(const StaticTexture& texture, unsigned first = 0) {
    const bool srgb = texture.encoding == StaticEncoding::Srgb;
    const GLenum format = texture.storage == StaticStorage::Bc1   ? kBc1Srgb
                          : texture.storage == StaticStorage::Bc5 ? GL_COMPRESSED_RG_RGTC2
                          : texture.storage == StaticStorage::Bc4 ? GL_COMPRESSED_RED_RGTC1
                          : texture.storage == StaticStorage::Bc6h
                              ? GL_COMPRESSED_RGB_BPTC_UNSIGNED_FLOAT
                          : srgb ? GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM
                                 : GL_COMPRESSED_RGBA_BPTC_UNORM;
    for (std::size_t i = first; i < texture.mips.size(); ++i) {
        const auto& mip = texture.mips[i];
        const auto level = static_cast<GLint>(i - first);
        const auto w = static_cast<GLsizei>(mip.width);
        const auto h = static_cast<GLsizei>(mip.height);
        if (texture.storage == StaticStorage::Rgba16f)
            glTexImage2D(GL_TEXTURE_2D,
                         level,
                         GL_RGBA16F,
                         w,
                         h,
                         0,
                         GL_RGBA,
                         GL_HALF_FLOAT,
                         mip.rgba8.data());
        else if (texture.storage == StaticStorage::Rgba8)
            glTexImage2D(GL_TEXTURE_2D,
                         level,
                         srgb ? GL_SRGB8_ALPHA8 : GL_RGBA8,
                         w,
                         h,
                         0,
                         GL_RGBA,
                         GL_UNSIGNED_BYTE,
                         mip.rgba8.data());
        else
            glCompressedTexImage2D(GL_TEXTURE_2D,
                                   level,
                                   format,
                                   w,
                                   h,
                                   0,
                                   static_cast<GLsizei>(mip.rgba8.size()),
                                   mip.rgba8.data());
    }
    glTexParameteri(
        GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, static_cast<GLint>(texture.mips.size() - first - 1));
}
} // namespace Luminumbra::Rendering::Rhi::Gl
