#include "../ParityTargets.h"
#include "../DrawResources.h"
#include "../ReadPixels.h"
#include "Resources.h"

#include <glad/glad.h>

namespace Luminumbra::Rendering::Rhi {
namespace {
// A parity plane must cover the entire expected attachment. A subregion of a
// larger target is a valid read_pixels request but an invalid scale comparison.
bool matches(const RenderResourceRegistry& resources,
             TargetHandle target,
             TextureHandle texture,
             Extent expected) {
    const auto framebuffer = Gl::Resources::name(resources, target);
    const auto image = Gl::Resources::name(resources, texture);
    Extent actual{};
    u32 attached = 0;
    return image && Gl::color_attachment(framebuffer, 0, actual, attached) && image == attached &&
           actual.width == expected.width && actual.height == expected.height;
}
} // namespace

ParityTargets::ParityTargets(RenderResourceRegistry& resources)
    : resources_(resources) {
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active_);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture_);
    glGetIntegerv(GL_VIEWPORT, viewport_.data());
    glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &unpack_);
    // Registry texture allocation uses a null client pointer.
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
}

ParityTargets::~ParityTargets() {
    for (const auto& plane : planes_) {
        if (plane.texture)
            (void)resources_.release(plane.texture);
    }
    // Scale changes can retire scene attachments that were bound on entry.
    if (!draw_ || glIsFramebuffer(static_cast<GLuint>(draw_)))
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(draw_));
    if (!read_ || glIsFramebuffer(static_cast<GLuint>(read_)))
        glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(read_));
    glActiveTexture(static_cast<GLenum>(active_));
    if (!texture_ || glIsTexture(static_cast<GLuint>(texture_)))
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(texture_));
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, static_cast<GLuint>(unpack_));
    glViewport(viewport_[0], viewport_[1], viewport_[2], viewport_[3]);
}

bool ParityTargets::clean() {
    return glGetError() == GL_NO_ERROR;
}

TargetHandle ParityTargets::create_rgba(Extent extent) {
    GLint limit = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &limit);
    if (!clean() || limit <= 0 || !extent.width || !extent.height ||
        extent.width > static_cast<u32>(limit) || extent.height > static_cast<u32>(limit))
        return {};

    constexpr std::array names{"parity_a", "parity_b", "parity_c"};
    for (std::size_t i = 0; i < planes_.size(); ++i) {
        auto& plane = planes_[i];
        if (plane.texture)
            continue;
        const auto* key = names[i];
        if (resources_.texture(key) || resources_.fbo(key))
            return {};
        TextureDesc desc;
        desc.width = extent.width;
        desc.height = extent.height;
        desc.internal_format = GL_RGBA8;
        desc.format = GL_RGBA;
        desc.type = GL_UNSIGNED_BYTE;
        desc.min_filter = desc.mag_filter = GL_LINEAR;
        desc.debug_label = "render_pipeline.tex";
        plane.texture = resources_.create_texture(key, desc);
        if (!plane.texture)
            return {};
        plane.target = create_color_target(resources_, key, key, "render_pipeline.fbo");
        if (!clean() || !matches(resources_, plane.target, plane.texture, extent))
            return {};
        return plane.target;
    }
    return {};
}

u32 ParityTargets::framebuffer(TargetHandle target) const {
    for (const auto& plane : planes_) {
        if (target && plane.target == target)
            return Gl::Resources::name(resources_, target);
    }
    return 0;
}

bool ParityTargets::read_rgba(TargetHandle target,
                              Extent extent,
                              std::span<std::uint8_t> pixels) const {
    for (const auto& plane : planes_) {
        if (target && plane.target == target)
            return matches(resources_, target, plane.texture, extent) &&
                   read_pixels(ColorAttachment{resources_, target},
                               {0, 0, extent},
                               PixelFormat::RGBA8,
                               pixels);
    }
    return false;
}

bool ParityTargets::read_ao(TargetHandle target, Extent extent, std::span<float> pixels) const {
    return matches(resources_, target, resources_.texture("ssao_blur"), extent) &&
           read_pixels(ColorAttachment{resources_, target},
                       {0, 0, extent},
                       PixelFormat::R32F,
                       std::as_writable_bytes(pixels));
}
} // namespace Luminumbra::Rendering::Rhi
