#include "../ReadPixels.h"
#include "Resources.h"

#include <glad/glad.h>
#include <limits>

namespace Luminumbra::Rendering::Rhi {
namespace {
class ScopedPack {
public:
    ScopedPack(GLuint framebuffer, GLenum buffer) {
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous_);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
        // Read selection belongs to the source FBO, not to the binding point.
        glGetIntegerv(GL_READ_BUFFER, &selector_);
        glReadBuffer(buffer);
        glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pack_);
        glGetIntegerv(GL_PACK_ALIGNMENT, &alignment_);
        glGetIntegerv(GL_PACK_ROW_LENGTH, &length_);
        glGetIntegerv(GL_PACK_SKIP_ROWS, &rows_);
        glGetIntegerv(GL_PACK_SKIP_PIXELS, &pixels_);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glPixelStorei(GL_PACK_ROW_LENGTH, 0);
        glPixelStorei(GL_PACK_SKIP_ROWS, 0);
        glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
    }
    ScopedPack(const ScopedPack&) = delete;
    ScopedPack& operator=(const ScopedPack&) = delete;
    ~ScopedPack() {
        glPixelStorei(GL_PACK_ALIGNMENT, alignment_);
        glPixelStorei(GL_PACK_ROW_LENGTH, length_);
        glPixelStorei(GL_PACK_SKIP_ROWS, rows_);
        glPixelStorei(GL_PACK_SKIP_PIXELS, pixels_);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(pack_));
        glReadBuffer(static_cast<GLenum>(selector_));
        glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(previous_));
    }

private:
    GLint previous_ = 0, selector_ = 0, pack_ = 0;
    GLint alignment_ = 0, length_ = 0, rows_ = 0, pixels_ = 0;
};

} // namespace

bool Gl::color_attachment(u32 fbo, u32 index, Extent& extent, u32& texture) {
    const GLenum point = GL_COLOR_ATTACHMENT0 + index;
    if (!fbo || !glIsFramebuffer(fbo) ||
        glCheckNamedFramebufferStatus(fbo, GL_READ_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return false;
    const auto property = [&](GLenum key) {
        GLint value = 0;
        glGetNamedFramebufferAttachmentParameteriv(fbo, point, key, &value);
        return value;
    };
    const auto kind = property(GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE);
    if (kind != GL_TEXTURE && kind != GL_RENDERBUFFER)
        return false;
    const auto component = property(GL_FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE);
    if (component == GL_INT || component == GL_UNSIGNED_INT)
        return false;
    const auto name = static_cast<GLuint>(property(GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME));
    texture = kind == GL_TEXTURE ? name : 0;
    GLint width = 0, height = 0;
    if (kind == GL_TEXTURE) {
        GLint target = 0;
        glGetTextureParameteriv(name, GL_TEXTURE_TARGET, &target);
        if (target != GL_TEXTURE_2D)
            return false;
        const auto level = property(GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL);
        glGetTextureLevelParameteriv(name, level, GL_TEXTURE_WIDTH, &width);
        glGetTextureLevelParameteriv(name, level, GL_TEXTURE_HEIGHT, &height);
    } else {
        GLint samples = 0;
        glGetNamedRenderbufferParameteriv(name, GL_RENDERBUFFER_SAMPLES, &samples);
        if (samples)
            return false;
        glGetNamedRenderbufferParameteriv(name, GL_RENDERBUFFER_WIDTH, &width);
        glGetNamedRenderbufferParameteriv(name, GL_RENDERBUFFER_HEIGHT, &height);
    }
    if (width <= 0 || height <= 0)
        return false;
    extent = {static_cast<u32>(width), static_cast<u32>(height)};
    return true;
}
bool Gl::read_attachment(u32 fbo,
                         u32 index,
                         u32 width,
                         u32 height,
                         AttachmentFormat format,
                         void* destination,
                         std::size_t bytes) {
    const bool wide = format == AttachmentFormat::RGBA32F;
    const auto need = std::size_t{width} * height * 4 * (wide ? sizeof(float) : 1);
    constexpr auto maximum = static_cast<u32>(std::numeric_limits<GLsizei>::max());
    if (!fbo || !destination || !width || !height || width > maximum || height > maximum ||
        bytes < need)
        return false;
    const ScopedPack pack(fbo, GL_COLOR_ATTACHMENT0 + index);
    glReadPixels(0,
                 0,
                 static_cast<GLsizei>(width),
                 static_cast<GLsizei>(height),
                 GL_RGBA,
                 wide ? GL_FLOAT : GL_UNSIGNED_BYTE,
                 destination);
    return glGetError() == GL_NO_ERROR;
}
bool Gl::read_texture_rgba32f(u32 texture, std::span<float> destination) {
    constexpr auto maximum = static_cast<std::size_t>(std::numeric_limits<GLsizei>::max());
    if (!texture || destination.empty() || destination.size_bytes() > maximum)
        return false;
    glGetTextureImage(texture,
                      0,
                      GL_RGBA,
                      GL_FLOAT,
                      static_cast<GLsizei>(destination.size_bytes()),
                      destination.data());
    return glGetError() == GL_NO_ERROR;
}
bool read_pixels(PixelSource source,
                 PixelRegion region,
                 PixelFormat format,
                 std::span<unsigned char> destination) {
    const auto [w, h] = region.extent;
    const auto channels = format == PixelFormat::RGBA8 ? 4u : 3u;
    if ((format != PixelFormat::RGBA8 && format != PixelFormat::RGB8) || !w || !h ||
        destination.size() / channels / w < h)
        return false;

    GLuint framebuffer = 0;
    GLenum buffer = GL_BACK;
    Extent extent{};
    if (const auto* window = std::get_if<WindowBackBuffer>(&source)) {
        extent = window->extent;
    } else {
        const auto& attachment = std::get<ColorAttachment>(source);
        GLint limit = 0;
        glGetIntegerv(GL_MAX_COLOR_ATTACHMENTS, &limit);
        if (attachment.index >= static_cast<u32>(limit))
            return false;
        framebuffer = Gl::Resources::name(attachment.resources, attachment.target);
        buffer = GL_COLOR_ATTACHMENT0 + attachment.index;
        u32 texture = 0;
        if (!Gl::color_attachment(framebuffer, attachment.index, extent, texture))
            return false;
    }
    constexpr auto maximum = static_cast<u32>(std::numeric_limits<GLsizei>::max());
    if (extent.width > maximum || extent.height > maximum || w > extent.width ||
        h > extent.height || region.x > extent.width - w || region.y > extent.height - h)
        return false;

    const ScopedPack pack(framebuffer, buffer);
    glReadPixels(static_cast<GLint>(region.x),
                 static_cast<GLint>(region.y),
                 static_cast<GLsizei>(w),
                 static_cast<GLsizei>(h),
                 format == PixelFormat::RGBA8 ? GL_RGBA : GL_RGB,
                 GL_UNSIGNED_BYTE,
                 destination.data());
    return glGetError() == GL_NO_ERROR;
}
} // namespace Luminumbra::Rendering::Rhi
