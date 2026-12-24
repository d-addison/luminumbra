#include "../ReadPixels.h"
#include "../../GBuffer.h"
#include "../../PixelIo.h"
#include "../ClientBackend.h"
#include "../DiagnosticTargets.h"
#include "../PassResources.h"
#include "../WindowHost.h"
#include "ReadPixels.h"
#include "Resources.h"

#include <algorithm>
#include <limits>
#include <tuple>

namespace Luminumbra::Rendering::Rhi {
Gl::ScopedPack::ScopedPack(GLint row_length) {
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &pack_);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    for (std::size_t i = 0; i < names.size(); ++i) {
        glGetIntegerv(names[i], &values_[i]);
        GLint value = names[i] == GL_PACK_ALIGNMENT ? 1 : 0;
        if (names[i] == GL_PACK_ROW_LENGTH)
            value = row_length;
        glPixelStorei(names[i], value);
    }
}

Gl::ScopedPack::~ScopedPack() {
    for (std::size_t i = 0; i < names.size(); ++i)
        glPixelStorei(names[i], values_[i]);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(pack_));
}

Gl::ScopedReadBuffer::ScopedReadBuffer(GLuint framebuffer, GLenum buffer) {
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous_);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
    // Read selection belongs to the source FBO, not to the binding point.
    glGetIntegerv(GL_READ_BUFFER, &selector_);
    glReadBuffer(buffer);
}

Gl::ScopedReadBuffer::~ScopedReadBuffer() {
    glReadBuffer(static_cast<GLenum>(selector_));
    glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(previous_));
}

// All bundle members are single-level 2D images. Reject stale generations,
// replaced attachments and mismatched extents before touching a destination.
bool Gl::matches_attachment(GLuint target,
                            GLenum attachment,
                            GLuint image,
                            DiagnosticExtent extent) {
    if (!target || !image || !glIsFramebuffer(target) || !glIsTexture(image) ||
        glCheckNamedFramebufferStatus(target, GL_READ_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        return false;
    const auto property = [&](GLenum key) {
        GLint value = 0;
        glGetNamedFramebufferAttachmentParameteriv(target, attachment, key, &value);
        return value;
    };
    if (property(GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE) != GL_TEXTURE ||
        static_cast<GLuint>(property(GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME)) != image ||
        property(GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL) != 0)
        return false;
    GLint width = 0, height = 0;
    glGetTextureLevelParameteriv(image, 0, GL_TEXTURE_WIDTH, &width);
    glGetTextureLevelParameteriv(image, 0, GL_TEXTURE_HEIGHT, &height);
    return width == static_cast<GLint>(extent.width) && height == static_cast<GLint>(extent.height);
}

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
    const ScopedReadBuffer read(fbo, GL_COLOR_ATTACHMENT0 + index);
    const ScopedPack pack;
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

namespace {
struct Transfer {
    GLenum format, type;
    u32 bytes;
};

Transfer transfer(PixelFormat format) {
    switch (format) {
        case PixelFormat::RGB8:
            return {GL_RGB, GL_UNSIGNED_BYTE, 3};
        case PixelFormat::RGBA8:
            return {GL_RGBA, GL_UNSIGNED_BYTE, 4};
        case PixelFormat::R32F:
            return {GL_RED, GL_FLOAT, 4};
        case PixelFormat::RGB32F:
            return {GL_RGB, GL_FLOAT, 12};
        case PixelFormat::RGBA32F:
            return {GL_RGBA, GL_FLOAT, 16};
        case PixelFormat::Depth32F:
            return {GL_DEPTH_COMPONENT, GL_FLOAT, 4};
        case PixelFormat::RGBA32UI:
            return {GL_RGBA_INTEGER, GL_UNSIGNED_INT, 16};
    }
    return {};
}

bool texture_extent(const TextureSlice& slice, GLuint image, PixelFormat format, Extent& extent) {
    if (!image || !glIsTexture(image) || !glGetTextureSubImage)
        return false;
    GLint target = 0;
    glGetTextureParameteriv(image, GL_TEXTURE_TARGET, &target);
    if (target != GL_TEXTURE_2D && target != GL_TEXTURE_2D_ARRAY && target != GL_TEXTURE_3D)
        return false;
    const auto dimension = target == GL_TEXTURE_3D         ? ViewDimension::Volume3D
                           : target == GL_TEXTURE_2D_ARRAY ? ViewDimension::Array2D
                                                           : ViewDimension::Image2D;
    if (Gl::Resources::sampled_name(slice.resources, slice.texture, dimension) != image)
        return false;
    GLint limit = 0;
    glGetIntegerv(target == GL_TEXTURE_3D ? GL_MAX_3D_TEXTURE_SIZE : GL_MAX_TEXTURE_SIZE, &limit);
    if (limit <= 0 || slice.mip >= 31 || (static_cast<u32>(limit) >> slice.mip) == 0)
        return false;
    const auto property = [&](GLenum key) {
        GLint value = 0;
        glGetTextureLevelParameteriv(image, static_cast<GLint>(slice.mip), key, &value);
        return value;
    };
    const auto w = property(GL_TEXTURE_WIDTH), h = property(GL_TEXTURE_HEIGHT);
    const auto layers = property(GL_TEXTURE_DEPTH);
    if (w <= 0 || h <= 0 || layers <= 0 || slice.layer >= static_cast<u32>(layers))
        return false;
    const bool depth = property(GL_TEXTURE_DEPTH_SIZE) > 0;
    const auto red = property(GL_TEXTURE_RED_TYPE);
    if (depth != (format == PixelFormat::Depth32F) || red == GL_INT ||
        (red == GL_UNSIGNED_INT) != (format == PixelFormat::RGBA32UI) || (!depth && red == GL_NONE))
        return false;
    extent = {static_cast<u32>(w), static_cast<u32>(h)};
    return true;
}

void read_slice(GLuint image,
                const TextureSlice& slice,
                PixelRegion region,
                Transfer layout,
                std::span<std::byte> destination) {
    glGetTextureSubImage(image,
                         static_cast<GLint>(slice.mip),
                         static_cast<GLint>(region.x),
                         static_cast<GLint>(region.y),
                         static_cast<GLint>(slice.layer),
                         static_cast<GLsizei>(region.extent.width),
                         static_cast<GLsizei>(region.extent.height),
                         1,
                         layout.format,
                         layout.type,
                         static_cast<GLsizei>(destination.size()),
                         destination.data());
}
} // namespace

bool read_pixels(PixelSource source,
                 PixelRegion region,
                 PixelFormat format,
                 std::span<std::byte> destination) {
    const auto [w, h] = region.extent;
    const auto layout = transfer(format);
    const auto stride = region.row_length ? region.row_length : w;
    constexpr auto maximum = static_cast<u32>(std::numeric_limits<GLsizei>::max());
    // The final row needs no trailing padding. Divide before multiplying to
    // reject overflowing extents even on a 32-bit host.
    if (!layout.bytes || !w || !h || stride < w || stride > maximum)
        return false;
    const auto capacity = std::min<std::size_t>(maximum, destination.size()) / layout.bytes;
    if (capacity < w || (capacity - w) / stride < h - 1u)
        return false;
    const auto size = ((h - 1u) * stride + w) * layout.bytes;
    if (auto* elsewhere = PassResources::current())
        return elsewhere->read(PixelRead{source, region, format, destination.first(size)});
    GLuint framebuffer = 0, image = 0;
    GLenum buffer = GL_BACK;
    Extent extent{};
    const auto* slice = std::get_if<TextureSlice>(&source);
    if (slice) {
        image = Gl::Resources::name(slice->resources, slice->texture);
        if (!texture_extent(*slice, image, format, extent))
            return false;
    } else if (format == PixelFormat::Depth32F || format == PixelFormat::RGBA32UI) {
        return false;
    } else if (const auto* window = std::get_if<WindowBackBuffer>(&source)) {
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
    if (extent.width > maximum || extent.height > maximum || w > extent.width ||
        h > extent.height || region.x > extent.width - w || region.y > extent.height - h)
        return false;

    const Gl::ScopedPack pack(static_cast<GLint>(region.row_length));
    if (slice) {
        read_slice(image, *slice, region, layout, destination.first(size));
    } else {
        const Gl::ScopedReadBuffer read(framebuffer, buffer);
        glReadPixels(static_cast<GLint>(region.x),
                     static_cast<GLint>(region.y),
                     static_cast<GLsizei>(w),
                     static_cast<GLsizei>(h),
                     layout.format,
                     layout.type,
                     destination.data());
    }
    return glGetError() == GL_NO_ERROR;
}

bool read_backbuffer_rgb8(int width, int height, std::vector<unsigned char>& destination) {
    std::size_t bytes = 0;
    if (!CapturePixelBytes(width, height, 3, bytes) || bytes > destination.max_size())
        return false;
    const Extent extent{static_cast<u32>(width), static_cast<u32>(height)};
    destination.resize(bytes);
    return read_pixels(WindowBackBuffer{extent}, {0, 0, extent}, PixelFormat::RGB8, destination);
}

bool read_backbuffer_rgb8(const WindowHost& host,
                          int width,
                          int height,
                          std::vector<unsigned char>& destination) {
    return host.frame_matches(width, height) && read_backbuffer_rgb8(width, height, destination);
}

bool read_texture_rgba8(TextureSlice source, std::vector<unsigned char>& destination) {
    const auto* elsewhere = PassResources::current();
    const auto image = elsewhere ? 0 : Gl::Resources::name(source.resources, source.texture);
    Extent extent{};
    if (elsewhere)
        std::tie(extent.width, extent.height) = elsewhere->size(source.texture, source.mip);
    else if (!texture_extent(source, image, PixelFormat::RGBA8, extent))
        return false;
    std::size_t bytes = 0;
    if (!CapturePixelBytes(
            static_cast<int>(extent.width), static_cast<int>(extent.height), 4, bytes))
        return false;
    destination.resize(bytes);
    if (elsewhere)
        return read_pixels(source, {0, 0, extent}, PixelFormat::RGBA8, destination);
    const Gl::ScopedPack pack;
    read_slice(image,
               source,
               {0, 0, extent},
               transfer(PixelFormat::RGBA8),
               std::as_writable_bytes(std::span(destination)));
    return glGetError() == GL_NO_ERROR;
}

bool read_capture_depth(const GBuffer& gbuffer, Extent extent, std::span<float> destination) {
    if (without_opengl()) {
        return gbuffer.owner && destination.size() == std::size_t{extent.width} * extent.height &&
               read_pixels(TextureSlice{*gbuffer.owner, gbuffer.images[5]},
                           {0, 0, extent},
                           PixelFormat::Depth32F,
                           std::as_writable_bytes(destination));
    }
    const DiagnosticTargets unused_ids;
    DiagnosticSource source(gbuffer, unused_ids, {extent.width, extent.height});
    return source.read_aov(DiagnosticAov::Depth, destination);
}

namespace {
bool attached(const GBuffer& gbuffer, Extent extent, std::size_t index, GLenum attachment) {
    // Elsewhere a target never changes its images, so both live or neither does.
    if (const auto* elsewhere = PassResources::current()) {
        return gbuffer.owner && PassResources::owner(gbuffer.target) == elsewhere &&
               elsewhere->size(gbuffer.images[index], 0) == std::pair(extent.width, extent.height);
    }
    return gbuffer.owner &&
           Gl::matches_attachment(Gl::Resources::name(*gbuffer.owner, gbuffer.target),
                                  attachment,
                                  Gl::Resources::name(*gbuffer.owner, gbuffer.images[index]),
                                  {extent.width, extent.height});
}

template<typename T>
bool read_plane(
    const GBuffer& gbuffer, Extent extent, u32 index, PixelFormat format, std::vector<T>& pixels) {
    const auto layout = transfer(format);
    std::size_t bytes = 0;
    if (!CapturePixelBytes(
            static_cast<int>(extent.width), static_cast<int>(extent.height), layout.bytes, bytes) ||
        !attached(gbuffer, extent, index, GL_COLOR_ATTACHMENT0 + index))
        return false;
    pixels.resize(bytes / sizeof(T));
    return read_pixels(TextureSlice{*gbuffer.owner, gbuffer.images[index]},
                       {0, 0, extent},
                       format,
                       std::as_writable_bytes(std::span(pixels)));
}
} // namespace

bool read_capture_normals(const GBuffer& gbuffer, Extent extent, std::vector<unsigned char>& rgba) {
    return read_plane(gbuffer, extent, 1, PixelFormat::RGBA8, rgba);
}

bool read_capture_surface(const GBuffer& gbuffer,
                          Extent extent,
                          std::vector<float>& positions,
                          std::vector<unsigned char>& albedo) {
    return read_plane(gbuffer, extent, 0, PixelFormat::RGB32F, positions) &&
           read_plane(gbuffer, extent, 2, PixelFormat::RGB8, albedo);
}

std::optional<GBufferProbe>
read_gbuffer_probe(const GBuffer& gbuffer, Extent extent, u32 x, u32 y) {
    if (x >= extent.width || y >= extent.height ||
        !attached(gbuffer, extent, 5, GL_DEPTH_ATTACHMENT) ||
        !attached(gbuffer, extent, 0, GL_COLOR_ATTACHMENT0) ||
        !attached(gbuffer, extent, 1, GL_COLOR_ATTACHMENT1) ||
        !attached(gbuffer, extent, 2, GL_COLOR_ATTACHMENT2))
        return std::nullopt;

    if (without_opengl()) {
        GBufferProbe probe;
        const auto read = [&](std::size_t index, PixelFormat format, std::span<float> values) {
            return read_pixels(TextureSlice{*gbuffer.owner, gbuffer.images[index]},
                               {x, y, {1, 1}},
                               format,
                               std::as_writable_bytes(values));
        };
        if (!read(5, PixelFormat::Depth32F, {&probe.depth, 1}) ||
            !read(0, PixelFormat::RGB32F, probe.position) ||
            !read(1, PixelFormat::RGBA32F, probe.normal) ||
            !read(2, PixelFormat::RGB32F, probe.albedo))
            return std::nullopt;
        return probe;
    }

    const auto target = Gl::Resources::name(*gbuffer.owner, gbuffer.target);
    const Gl::ScopedReadBuffer read(target, GL_COLOR_ATTACHMENT0);
    const Gl::ScopedPack pack;
    const auto column = static_cast<GLint>(x);
    const auto row = static_cast<GLint>(y);
    GBufferProbe probe;
    glReadPixels(column, row, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &probe.depth);
    glReadPixels(column, row, 1, 1, GL_RGB, GL_FLOAT, probe.position.data());
    glReadBuffer(GL_COLOR_ATTACHMENT1);
    glReadPixels(column, row, 1, 1, GL_RGBA, GL_FLOAT, probe.normal.data());
    glReadBuffer(GL_COLOR_ATTACHMENT2);
    glReadPixels(column, row, 1, 1, GL_RGB, GL_FLOAT, probe.albedo.data());
    if (glGetError() != GL_NO_ERROR)
        return std::nullopt;
    return probe;
}

void clear_capture_frame() {
    if (auto* client = ClientBackend::current())
        return client->clear({});
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
}

bool capture_error() {
    if (without_opengl())
        return !current_device().loss().empty();
    return glGetError() != GL_NO_ERROR;
}
} // namespace Luminumbra::Rendering::Rhi
