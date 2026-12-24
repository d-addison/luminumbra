// GL storage for the registry. Descriptors preserve the original allocation,
// filtering, attachment and labeling sequence on the context thread.
#include "../../RenderResourceRegistry.h"
#include "FrameBuffers.h"
#include "LegacyLabels.h"
#include "Resources.h"
#include "core/Log.h"

#include <algorithm>
#include <glad/glad.h>
#include <limits>

namespace Luminumbra::Rendering {

namespace Rhi::Gl {

NativeTextureFormat native_format(StorageFormat format) {
    switch (format) {
        case StorageFormat::R8Unorm:
            return {GL_R8, GL_RED, GL_UNSIGNED_BYTE};
        case StorageFormat::RG8Unorm:
            return {GL_RG8, GL_RG, GL_UNSIGNED_BYTE};
        case StorageFormat::RGB8Unorm:
            return {GL_RGB8, GL_RGB, GL_UNSIGNED_BYTE};
        case StorageFormat::RGBA8Unorm:
            return {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE};
        case StorageFormat::RGB8Srgb:
            return {GL_SRGB8, GL_RGB, GL_UNSIGNED_BYTE};
        case StorageFormat::RGBA8Srgb:
            return {GL_SRGB8_ALPHA8, GL_RGBA, GL_UNSIGNED_BYTE};
        case StorageFormat::RGB10A2Unorm:
            return {GL_RGB10_A2, GL_RGBA, GL_UNSIGNED_INT_2_10_10_10_REV};
        case StorageFormat::R16F:
            return {GL_R16F, GL_RED, GL_FLOAT};
        case StorageFormat::RG16F:
            return {GL_RG16F, GL_RG, GL_HALF_FLOAT};
        case StorageFormat::RGB16F:
            return {GL_RGB16F, GL_RGB, GL_FLOAT};
        case StorageFormat::RGBA16F:
            return {GL_RGBA16F, GL_RGBA, GL_FLOAT};
        case StorageFormat::R32F:
            return {GL_R32F, GL_RED, GL_FLOAT};
        case StorageFormat::RG32F:
            return {GL_RG32F, GL_RG, GL_FLOAT};
        case StorageFormat::RGB32F:
            return {GL_RGB32F, GL_RGB, GL_FLOAT};
        case StorageFormat::RGBA32F:
            return {GL_RGBA32F, GL_RGBA, GL_FLOAT};
        case StorageFormat::Depth24:
            return {GL_DEPTH_COMPONENT24, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT};
        case StorageFormat::Depth32F:
            return {GL_DEPTH_COMPONENT32F, GL_DEPTH_COMPONENT, GL_FLOAT};
        case StorageFormat::Depth24Stencil8:
            return {GL_DEPTH24_STENCIL8, GL_DEPTH_STENCIL, GL_UNSIGNED_INT_24_8};
        case StorageFormat::BC7Unorm:
            return {GL_COMPRESSED_RGBA_BPTC_UNORM, 0, 0}; // Adopted atlas only.
        case StorageFormat::Unknown:
            break;
    }
    return {};
}

u32 attachment_point(AttachmentAspect aspect) {
    if (aspect == AttachmentAspect::Depth)
        return GL_DEPTH_ATTACHMENT;
    if (aspect == AttachmentAspect::DepthStencil)
        return GL_DEPTH_STENCIL_ATTACHMENT;
    return aspect <= AttachmentAspect::Color7 ? GL_COLOR_ATTACHMENT0 + static_cast<u32>(aspect)
                                              : GL_NONE;
}

} // namespace Rhi::Gl

namespace {
GLint native_filter(Rhi::SamplerFilter filter) {
    using enum Rhi::SamplerFilter;
    switch (filter) {
        case Nearest:
            return GL_NEAREST;
        case Linear:
            return GL_LINEAR;
        case LinearMipmapLinear:
            return GL_LINEAR_MIPMAP_LINEAR;
        case Default:
            break;
    }
    return 0;
}

GLint native_wrap(Rhi::SamplerWrap wrap) {
    using enum Rhi::SamplerWrap;
    switch (wrap) {
        case Repeat:
            return GL_REPEAT;
        case MirroredRepeat:
            return GL_MIRRORED_REPEAT;
        case ClampToEdge:
            return GL_CLAMP_TO_EDGE;
        case ClampToBorder:
            return GL_CLAMP_TO_BORDER;
        case Default:
            break;
    }
    return 0;
}

bool valid_texture_desc(const TextureDesc& desc) {
    const auto format = Rhi::Gl::native_format(desc.format);
    const bool depth = format.pixels == GL_DEPTH_COMPONENT || format.pixels == GL_DEPTH_STENCIL;
    if (!format.pixels || (depth && desc.depth) ||
        (desc.compare != Rhi::SamplerCompare::Disabled &&
         (!depth || desc.compare != Rhi::SamplerCompare::LessEqual)) ||
        desc.min_filter > Rhi::SamplerFilter::LinearMipmapLinear ||
        desc.mag_filter > Rhi::SamplerFilter::Linear ||
        desc.wrap_s > Rhi::SamplerWrap::ClampToBorder ||
        desc.wrap_t > Rhi::SamplerWrap::ClampToBorder ||
        desc.wrap_r > Rhi::SamplerWrap::ClampToBorder ||
        (!desc.depth && desc.wrap_r != Rhi::SamplerWrap::Default))
        return false;
    const auto maximum = static_cast<u32>(std::numeric_limits<GLsizei>::max());
    return desc.width != 0 && desc.height != 0 && desc.layers != 0 && desc.width <= maximum &&
           desc.height <= maximum && desc.layers <= maximum && desc.depth <= maximum &&
           (desc.depth == 0 || desc.layers == 1) &&
           RenderResourceRegistry::texture_allocation_bytes(desc) !=
               std::numeric_limits<std::size_t>::max();
}

bool allocate_texture_storage(u32 gl_id, const TextureDesc& desc) {
    if (!valid_texture_desc(desc))
        return false;
    // GL error state is global and sticky: drain any pre-existing flag so the
    // post-allocation check reflects THIS allocation only (init runs right
    // after other GL setup that may have left a flag set — otherwise the first
    // create_texture would false-fail on a stale error).
    while (glGetError() != GL_NO_ERROR) {}
    const auto format = Rhi::Gl::native_format(desc.format);
    const GLenum target =
        desc.depth != 0 ? GL_TEXTURE_3D : (desc.layers > 1 ? GL_TEXTURE_2D_ARRAY : GL_TEXTURE_2D);
    glBindTexture(target, gl_id);
    if (desc.depth != 0 || desc.layers > 1) {
        glTexImage3D(target,
                     0,
                     static_cast<GLint>(format.storage),
                     static_cast<GLsizei>(desc.width),
                     static_cast<GLsizei>(desc.height),
                     static_cast<GLsizei>(desc.depth != 0 ? desc.depth : desc.layers),
                     0,
                     format.pixels,
                     format.type,
                     nullptr);
    } else {
        glTexImage2D(target,
                     0,
                     static_cast<GLint>(format.storage),
                     static_cast<GLsizei>(desc.width),
                     static_cast<GLsizei>(desc.height),
                     0,
                     format.pixels,
                     format.type,
                     nullptr);
    }
    if (desc.min_filter != Rhi::SamplerFilter::Default)
        glTexParameteri(target, GL_TEXTURE_MIN_FILTER, native_filter(desc.min_filter));
    if (desc.mag_filter != Rhi::SamplerFilter::Default)
        glTexParameteri(target, GL_TEXTURE_MAG_FILTER, native_filter(desc.mag_filter));
    if (desc.wrap_s != Rhi::SamplerWrap::Default)
        glTexParameteri(target, GL_TEXTURE_WRAP_S, native_wrap(desc.wrap_s));
    if (desc.wrap_t != Rhi::SamplerWrap::Default)
        glTexParameteri(target, GL_TEXTURE_WRAP_T, native_wrap(desc.wrap_t));
    if (desc.wrap_r != Rhi::SamplerWrap::Default && desc.depth != 0)
        glTexParameteri(target, GL_TEXTURE_WRAP_R, native_wrap(desc.wrap_r));
    if (desc.compare == Rhi::SamplerCompare::LessEqual) {
        glTexParameteri(target, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        glTexParameteri(target, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
    }
    if (desc.has_border_color) {
        glTexParameterfv(target, GL_TEXTURE_BORDER_COLOR, desc.border_color.data());
    }
    glBindTexture(target, 0);
    return glGetError() == GL_NO_ERROR;
}

} // namespace

u32 RenderResourceRegistry::TrackedAllocation::current_id() const {
    return buffer ? Rhi::Gl::buffer_name(buffer) : (gl_id ? *gl_id : 0);
}

Rhi::TextureHandle RenderResourceRegistry::create_texture(std::string_view name,
                                                          const TextureDesc& desc) {
    const std::string key(name);
    if (owns_texture(key) || owns_renderbuffer(key)) {
        LUMINUMBRA_CORE_ERROR("RenderResourceRegistry: owned storage '{}' already exists", key);
        return Rhi::TextureHandle{};
    }
    if (!valid_texture_desc(desc)) {
        LUMINUMBRA_CORE_ERROR("RenderResourceRegistry: invalid desc for owned texture '{}'", key);
        return Rhi::TextureHandle{};
    }
    OwnedTexture owned;
    owned.desc = desc;
    glGenTextures(1, &owned.gl_id);
    if (!owned.gl_id || !allocate_texture_storage(owned.gl_id, owned.desc)) {
        LUMINUMBRA_CORE_ERROR("RenderResourceRegistry: GL storage allocation failed for '{}'", key);
        glDeleteTextures(1, &owned.gl_id);
        return Rhi::TextureHandle{};
    }
    Rhi::Gl::label_gl_object(
        GL_TEXTURE, owned.gl_id, desc.debug_label ? desc.debug_label : ("resource." + key));
    owned.allocation_bytes = texture_allocation_bytes(owned.desc);
    owned.handle = m_table->insert<Rhi::ResourceKind::Texture>(
        owned.gl_id,
        desc.depth        ? Rhi::ViewDimension::Volume3D
        : desc.layers > 1 ? Rhi::ViewDimension::Array2D
                          : Rhi::ViewDimension::Image2D);
    m_owned_textures.emplace(key, owned);
    if (desc.lifetime == ResourceLifetime::History)
        ++m_history_allocations;
    return owned.handle;
}

Rhi::DepthHandle RenderResourceRegistry::create_renderbuffer(std::string_view name,
                                                             const RenderbufferDesc& desc) {
    const std::string key(name);
    if (owns_texture(key) || owns_renderbuffer(key)) {
        LUMINUMBRA_CORE_ERROR("RenderResourceRegistry: owned storage '{}' already exists", key);
        return Rhi::DepthHandle{};
    }
    const auto format = Rhi::Gl::native_format(desc.format);
    const auto maximum = static_cast<u32>(std::numeric_limits<GLsizei>::max());
    if (desc.width == 0 || desc.height == 0 || desc.width > maximum || desc.height > maximum ||
        (format.pixels != GL_DEPTH_COMPONENT && format.pixels != GL_DEPTH_STENCIL)) {
        LUMINUMBRA_CORE_ERROR("RenderResourceRegistry: invalid desc for owned renderbuffer '{}'",
                              key);
        return Rhi::DepthHandle{};
    }
    // Drain the sticky global GL error flag so the post-allocation check reflects
    // THIS allocation only (see allocate_texture_storage).
    while (glGetError() != GL_NO_ERROR) {}
    OwnedRenderbuffer owned;
    owned.desc = desc;
    glGenRenderbuffers(1, &owned.gl_id);
    if (!owned.gl_id)
        return {};
    glBindRenderbuffer(GL_RENDERBUFFER, owned.gl_id);
    glRenderbufferStorage(GL_RENDERBUFFER,
                          format.storage,
                          static_cast<GLsizei>(desc.width),
                          static_cast<GLsizei>(desc.height));
    glBindRenderbuffer(GL_RENDERBUFFER, 0);
    if (glGetError() != GL_NO_ERROR) {
        LUMINUMBRA_CORE_ERROR(
            "RenderResourceRegistry: GL storage allocation failed for renderbuffer '{}'", key);
        glDeleteRenderbuffers(1, &owned.gl_id);
        return Rhi::DepthHandle{};
    }
    Rhi::Gl::label_gl_object(
        GL_RENDERBUFFER, owned.gl_id, desc.debug_label ? desc.debug_label : ("resource." + key));
    owned.handle = m_table->insert<Rhi::ResourceKind::DepthAttachment>(owned.gl_id);
    m_owned_renderbuffers.emplace(key, owned);
    return owned.handle;
}

bool RenderResourceRegistry::attach_fbo(OwnedFbo& fbo_entry) {
    glBindFramebuffer(GL_FRAMEBUFFER, fbo_entry.gl_id);
    for (const FboAttachment& attachment : fbo_entry.desc.attachments) {
        const GLenum point = Rhi::Gl::attachment_point(attachment.aspect);
        if (attachment.kind == Rhi::ResourceKind::DepthAttachment) {
            const auto& buffer = m_owned_renderbuffers.at(attachment.name);
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, point, GL_RENDERBUFFER, buffer.gl_id);
            continue;
        }
        const auto& image = m_borrowed_motion && attachment.name == "gbuffer_motion"
                                ? *m_borrowed_motion
                                : m_owned_textures.at(attachment.name);
        if (image.desc.depth || image.desc.layers > 1)
            glFramebufferTexture(GL_FRAMEBUFFER, point, image.gl_id, 0);
        else
            glFramebufferTexture2D(GL_FRAMEBUFFER, point, GL_TEXTURE_2D, image.gl_id, 0);
    }
    if (fbo_entry.desc.no_color) {
        glDrawBuffer(GL_NONE);
        glReadBuffer(GL_NONE);
    } else if (!fbo_entry.desc.draw_buffers.empty()) {
        std::array<GLenum, 8> outputs{};
        std::ranges::transform(
            fbo_entry.desc.draw_buffers, outputs.begin(), Rhi::Gl::attachment_point);
        glDrawBuffers(static_cast<GLsizei>(fbo_entry.desc.draw_buffers.size()), outputs.data());
    }
    const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        LUMINUMBRA_CORE_ERROR("RenderResourceRegistry: owned FBO incomplete (status 0x{:x})",
                              static_cast<unsigned>(status));
        return false;
    }
    return true;
}

Rhi::TargetHandle RenderResourceRegistry::create_fbo(std::string_view name, const FboDesc& desc) {
    const std::string key(name);
    if (m_owned_fbos.count(key) != 0) {
        LUMINUMBRA_CORE_ERROR("RenderResourceRegistry: owned FBO '{}' already exists", key);
        return Rhi::TargetHandle{};
    }
    if (!valid_fbo(desc))
        return {};
    OwnedFbo owned;
    owned.desc = desc;
    glGenFramebuffers(1, &owned.gl_id);
    if (!owned.gl_id || !attach_fbo(owned)) {
        glDeleteFramebuffers(1, &owned.gl_id);
        return Rhi::TargetHandle{};
    }
    Rhi::Gl::label_gl_object(
        GL_FRAMEBUFFER, owned.gl_id, desc.debug_label ? desc.debug_label : ("resource." + key));
    owned.handle = m_table->insert<Rhi::ResourceKind::Target>(owned.gl_id);
    return m_owned_fbos.emplace(key, std::move(owned)).first->second.handle;
}

bool RenderResourceRegistry::redefine_texture(OwnedTexture& owned, u32 width, u32 height) {
    auto replacement_desc = owned.desc;
    replacement_desc.width = width;
    replacement_desc.height = height;
    // Keep the GL name attached. The caller handles FBO publication.
    if (!allocate_texture_storage(owned.gl_id, replacement_desc))
        return false;
    m_imports->retire_aliases(owned.handle, owned.gl_id);
    m_table->replace(owned.handle, owned.gl_id);
    owned.desc = replacement_desc;
    if (owned.desc.lifetime == ResourceLifetime::History)
        ++m_history_allocations;
    owned.allocation_bytes = texture_allocation_bytes(owned.desc);
    return true;
}

bool RenderResourceRegistry::resize_texture(std::string_view name, u32 new_width, u32 new_height) {
    const auto it = m_owned_textures.find(name);
    if (it == m_owned_textures.end()) {
        return false;
    }
    if (new_width != it->second.desc.width || new_height != it->second.desc.height) {
        for (const auto& [key, target] : m_owned_fbos) {
            const auto& attachments = target.desc.attachments;
            if (attachments.size() > 1 &&
                std::ranges::find(attachments, name, &FboAttachment::name) != attachments.end())
                return false; // Related images must resize together through replace_targets.
        }
    }
    if (!redefine_texture(it->second, new_width, new_height)) {
        LUMINUMBRA_CORE_ERROR("RenderResourceRegistry: resize storage failed for '{}'", it->first);
        return false;
    }
    bool ok = true;
    for (auto& [fbo_name, fbo_entry] : m_owned_fbos) {
        for (const FboAttachment& attachment : fbo_entry.desc.attachments) {
            if (attachment.name == it->first) {
                m_imports->retire_aliases(fbo_entry.handle, fbo_entry.gl_id);
                m_table->replace(fbo_entry.handle, fbo_entry.gl_id);
                ok = attach_fbo(fbo_entry) && ok;
                break;
            }
        }
    }
    return ok;
}

void RenderResourceRegistry::destroy_owned(std::string_view name) {
    destroy_owned(name, std::nullopt);
}

void RenderResourceRegistry::destroy_owned(std::string_view name,
                                           std::optional<Rhi::ResourceKind> kind) {
    using enum Rhi::ResourceKind;
    const bool texture = (!kind || *kind == Texture) && owns_texture(name);
    const bool depth = (!kind || *kind == DepthAttachment) && owns_renderbuffer(name);
    const bool target = !kind || *kind == Target;
    // Retire dependent targets before storage, including a direct release
    // through an attachment handle.
    for (auto it = m_owned_fbos.begin(); it != m_owned_fbos.end();) {
        const auto& attachments = it->second.desc.attachments;
        if ((target && it->first == name) ||
            ((texture || depth) && std::any_of(attachments.begin(),
                                               attachments.end(),
                                               [&](const FboAttachment& attachment) {
                                                   return attachment.name == name;
                                               }))) {
            m_imports->retire_aliases(it->second.handle, it->second.gl_id);
            m_table->retire(it->second.handle);
            glDeleteFramebuffers(1, &it->second.gl_id);
            it = m_owned_fbos.erase(it);
            if (kind == Target)
                return; // The handle release used this target's own map key.
        } else {
            ++it;
        }
    }
    if (texture) {
        const auto tex_it = m_owned_textures.find(name);
        m_imports->retire_aliases(tex_it->second.handle, tex_it->second.gl_id);
        m_table->retire(tex_it->second.handle);
        glDeleteTextures(1, &tex_it->second.gl_id);
        m_owned_textures.erase(tex_it);
    }
    if (depth) {
        const auto rb_it = m_owned_renderbuffers.find(name);
        m_imports->retire_aliases(rb_it->second.handle, rb_it->second.gl_id);
        m_table->retire(rb_it->second.handle);
        glDeleteRenderbuffers(1, &rb_it->second.gl_id);
        m_owned_renderbuffers.erase(rb_it);
    }
}

bool RenderResourceRegistry::reserve_palette_history(u32 instance_cap) {
    const auto bytes = 2 * kHistoryPaletteBytes * instance_cap;
    if (bytes == m_palette_bytes)
        return true;
    // Configure once per device lifetime. A frame can only overwrite existing slots.
    if (m_palette_buffer || bytes > static_cast<u64>(std::numeric_limits<GLsizeiptr>::max()))
        return false;
    GLint64 limit = 0;
    glGetInteger64v(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &limit);
    if (limit <= 0 || bytes > static_cast<u64>(limit))
        return false;
    m_palette_slots.reserve(instance_cap);
    GLuint buffer = 0;
    glCreateBuffers(1, &buffer);
    if (!buffer)
        return false;
    glNamedBufferStorage(buffer, static_cast<GLsizeiptr>(bytes), nullptr, GL_DYNAMIC_STORAGE_BIT);
    GLint64 allocated = 0;
    glGetNamedBufferParameteri64v(buffer, GL_BUFFER_SIZE, &allocated);
    if (allocated != static_cast<GLint64>(bytes)) {
        glDeleteBuffers(1, &buffer);
        return false;
    }
    Rhi::Gl::label_gl_object(GL_BUFFER, buffer, "skinned_mesh.palette_history");
    m_palette_buffer = buffer;
    m_palette_bytes = static_cast<std::size_t>(allocated);
    ++m_history_allocations;
    return true;
}

bool RenderResourceRegistry::store_palette(u32 entity,
                                           std::span<const float> matrices,
                                           const PalettePose& pose) {
    if (!m_palette_buffer)
        return false;
    const auto offset = m_palette_slots.append(entity, matrices, pose);
    if (!offset)
        return false;
    glNamedBufferSubData(m_palette_buffer,
                         static_cast<GLintptr>(*offset),
                         static_cast<GLsizeiptr>(matrices.size_bytes()),
                         matrices.data());
    return true;
}

void RenderResourceRegistry::destroy_all_owned() {
    if (m_palette_buffer) {
        glDeleteBuffers(1, &m_palette_buffer);
        m_palette_buffer = 0;
        m_palette_bytes = 0;
    }
    clear_palette_history();
    for (auto& [name, fbo_entry] : m_owned_fbos) {
        (void)name;
        m_imports->retire_aliases(fbo_entry.handle, fbo_entry.gl_id);
        m_table->retire(fbo_entry.handle);
        glDeleteFramebuffers(1, &fbo_entry.gl_id);
    }
    m_owned_fbos.clear();
    for (auto& [name, tex_entry] : m_owned_textures) {
        (void)name;
        m_imports->retire_aliases(tex_entry.handle, tex_entry.gl_id);
        m_table->retire(tex_entry.handle);
        glDeleteTextures(1, &tex_entry.gl_id);
    }
    m_owned_textures.clear();
    for (auto& [name, rb_entry] : m_owned_renderbuffers) {
        (void)name;
        m_imports->retire_aliases(rb_entry.handle, rb_entry.gl_id);
        m_table->retire(rb_entry.handle);
        glDeleteRenderbuffers(1, &rb_entry.gl_id);
    }
    m_owned_renderbuffers.clear();
}

namespace Rhi::Gl {
u32 available_video_memory_kib() {
    // GL_GPU_MEMORY_INFO_CURRENT_AVAILABLE_VIDMEM_NVX, queried once at startup.
    GLint kib = 0;
    glGetIntegerv(0x9049, &kib);
    return glGetError() == GL_NO_ERROR && kib > 0 ? static_cast<u32>(kib) : 0;
}

void clear_array_level(int level, u32 format) {
    // Redefining a mutable base does not retire levels above the new 1x1 tail.
    glTexImage3D(GL_TEXTURE_2D_ARRAY,
                 level,
                 static_cast<GLint>(format),
                 0,
                 0,
                 0,
                 0,
                 GL_RGBA,
                 GL_UNSIGNED_BYTE,
                 nullptr);
}

float query_max_texture_anisotropy(float cap) {
    GLfloat anisotropy = 1.0f;
    glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY, &anisotropy);
    return std::clamp(anisotropy, 1.0f, cap);
}

void set_bound_texture_array_anisotropy(float anisotropy) {
    if (anisotropy > 1.0f)
        glTexParameterf(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_ANISOTROPY, anisotropy);
}
} // namespace Rhi::Gl

} // namespace Luminumbra::Rendering
