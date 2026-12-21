#pragma once

#include "../../kit/KitTexture.h"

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

// The static pass owns binding and pixel-unpack state.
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
