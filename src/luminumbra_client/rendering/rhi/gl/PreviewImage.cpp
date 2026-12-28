#include "../PreviewImage.h"
#include "../../RenderPipeline.h"
#include "../GraphicsDevice.h"
#include "../PassResources.h"
#include "Resources.h"
#include "core/Log.h"

#include <algorithm>
#include <array>
#include <glad/glad.h>
#include <vector>

namespace Luminumbra::Rendering::Rhi {

void PreviewImage::reset() {
    m_resources->reset();
    m_width = m_height = 0;
}

bool PreviewImage::ensure(int width, int height) {
    if (width <= 0 || height <= 0)
        return false;
    if (width == m_width && height == m_height)
        return true;
    // Another device refuses an image that is too large when it is asked for one.
    const bool opengl = !without_opengl();
    if (opengl) {
        GLint maximum = 0;
        glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maximum);
        if (width > maximum || height > maximum)
            return false;
    }

    GLint previous_texture = 0, previous_read = 0, previous_draw = 0;
    const bool backdrop = m_use == PreviewUse::MenuBackdrop;
    if (backdrop && opengl) {
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &previous_texture);
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous_read);
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_draw);
    }

    const auto w = static_cast<u32>(width);
    const auto h = static_cast<u32>(height);
    const bool world = m_use == PreviewUse::World;
    const bool rgb = m_use == PreviewUse::TerrainSlice;
    bool ok = false;
    if (texture()) {
        using TargetExtent = RenderResourceRegistry::TargetExtent;
        const std::array extents{TargetExtent{"color", w, h},
                                 TargetExtent{"depth", w, h, ResourceKind::DepthAttachment}};
        ok = m_resources->replace_targets(std::span(extents).first(world ? 2u : 1u));
    } else {
        TextureDesc desc;
        desc.width = w;
        desc.height = h;
        desc.format = rgb ? StorageFormat::RGB8Unorm : StorageFormat::RGBA8Unorm;
        desc.min_filter = desc.mag_filter =
            backdrop ? SamplerFilter::Nearest : SamplerFilter::Linear;
        desc.wrap_s = desc.wrap_t = world ? SamplerWrap::ClampToEdge : SamplerWrap::Repeat;
        desc.debug_label = "preview.color";
        ok = static_cast<bool>(m_resources->create_texture("color", desc));
        if (ok && !rgb) {
            FboDesc target;
            target.attachments.push_back({AttachmentAspect::Color0, "color"});
            if (world) {
                ok = static_cast<bool>(m_resources->create_renderbuffer(
                    "depth", {w, h, StorageFormat::Depth24Stencil8}));
                target.attachments.push_back(
                    {AttachmentAspect::DepthStencil, "depth", ResourceKind::DepthAttachment});
            }
            ok = ok && m_resources->create_fbo("target", target);
        }
        if (!ok)
            reset();
    }
    if (backdrop && opengl) {
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previous_texture));
        glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(previous_read));
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(previous_draw));
    }
    if (ok) {
        m_width = width;
        m_height = height;
    }
    return ok;
}

bool PreviewImage::upload_rgb(std::span<const unsigned char> pixels) {
    if (auto* other = PassResources::owner(texture())) {
        const auto count = static_cast<std::size_t>(m_width) * static_cast<std::size_t>(m_height);
        if (m_use != PreviewUse::TerrainSlice || pixels.size() != count * 3)
            return false;
        // These devices have no image of three bytes for each pixel, and store four.
        std::vector<unsigned char> texels(count * 4, 255);
        for (std::size_t i = 0; i < count; ++i)
            std::copy_n(pixels.data() + i * 3, 3, texels.data() + i * 4);
        return other->write(texture(), 0, 0, std::as_bytes(std::span(texels)));
    }
    const auto image = Gl::Resources::sampled_name(resources(), texture(), ViewDimension::Image2D);
    if (m_use != PreviewUse::TerrainSlice || !image ||
        pixels.size() !=
            static_cast<std::size_t>(m_width) * static_cast<std::size_t>(m_height) * 3u)
        return false;
    GLint alignment = 0;
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &alignment);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glBindTexture(GL_TEXTURE_2D, image);
    glTexSubImage2D(
        GL_TEXTURE_2D, 0, 0, 0, m_width, m_height, GL_RGB, GL_UNSIGNED_BYTE, pixels.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, alignment);
    return true;
}

bool PreviewImage::redirect(RenderPipeline& pipeline) const {
    const auto target = resources().fbo("target");
    if (m_use != PreviewUse::World || !resources().valid(target))
        return false;
    const auto w = static_cast<u32>(m_width);
    const auto h = static_cast<u32>(m_height);
    pipeline.on_resize(w, h);
    if (pipeline.screen_width() != w || pipeline.screen_height() != h)
        return false;
    pipeline.set_offscreen_target({.extent = {w, h}, .preview = target, .owner = m_resources});
    return true;
}

void PreviewImage::copy_backdrop(bool capture) const {
    if (const auto target = resources().fbo("target");
        m_use == PreviewUse::MenuBackdrop && PassResources::owner(target)) {
        const Extent extent{static_cast<u32>(m_width), static_cast<u32>(m_height)};
        auto& commands = current_device().graphics();
        const bool copied = capture
                                ? commands.copy_color(resources(), {}, texture(), extent)
                                : commands.present({resources(), target, {}, extent, extent, true});
        if (!copied)
            LUMINUMBRA_CORE_ERROR("The menu backdrop could not be copied");
        return;
    }
    const auto framebuffer = Gl::Resources::target_name(resources(), "target");
    if (m_use != PreviewUse::MenuBackdrop || !framebuffer)
        return;
    GLint previous_read = 0, previous_draw = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous_read);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_draw);
    const bool scissor = glIsEnabled(GL_SCISSOR_TEST) == GL_TRUE;
    const bool srgb = glIsEnabled(GL_FRAMEBUFFER_SRGB) == GL_TRUE;
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_FRAMEBUFFER_SRGB); // copy the exact displayed bytes in both directions
    glBindFramebuffer(GL_READ_FRAMEBUFFER, capture ? 0 : framebuffer);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, capture ? framebuffer : 0);
    glBlitFramebuffer(
        0, 0, m_width, m_height, 0, 0, m_width, m_height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(previous_read));
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(previous_draw));
    if (scissor)
        glEnable(GL_SCISSOR_TEST);
    if (srgb)
        glEnable(GL_FRAMEBUFFER_SRGB);
}

} // namespace Luminumbra::Rendering::Rhi
