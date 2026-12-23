#pragma once

#include <array>
#include <glad/glad.h>

namespace Luminumbra::Rendering {
struct DiagnosticExtent;
}

namespace Luminumbra::Rendering::Rhi::Gl {

bool matches_attachment(GLuint target, GLenum attachment, GLuint image, DiagnosticExtent extent);

// Client-memory reads must be independent of the caller's PBO and pixel store,
// including image skips for array slices and byte order for multi-byte components.
class ScopedPack {
public:
    explicit ScopedPack(GLint row_length = 0);
    ScopedPack(const ScopedPack&) = delete;
    ScopedPack& operator=(const ScopedPack&) = delete;
    ~ScopedPack();

private:
    static constexpr auto names = std::to_array<GLenum>({GL_PACK_ALIGNMENT,
                                                         GL_PACK_ROW_LENGTH,
                                                         GL_PACK_SKIP_ROWS,
                                                         GL_PACK_SKIP_PIXELS,
                                                         GL_PACK_IMAGE_HEIGHT,
                                                         GL_PACK_SKIP_IMAGES,
                                                         GL_PACK_SWAP_BYTES,
                                                         GL_PACK_LSB_FIRST});
    std::array<GLint, names.size()> values_{};
    GLint pack_ = 0;
};

class ScopedReadBuffer {
public:
    ScopedReadBuffer(GLuint framebuffer, GLenum buffer);
    ScopedReadBuffer(const ScopedReadBuffer&) = delete;
    ScopedReadBuffer& operator=(const ScopedReadBuffer&) = delete;
    ~ScopedReadBuffer();

private:
    GLint previous_ = 0, selector_ = 0;
};
} // namespace Luminumbra::Rendering::Rhi::Gl
