// GL storage for the registry. Descriptors preserve the original allocation,
// filtering, attachment and labeling sequence on the context thread.
#include "../../RenderResourceRegistry.h"
#include "LegacyLabels.h"
#include "LegacyResources.h"
#include "ResourceTable.h"
#include "core/Log.h"

#include <algorithm>
#include <cmath>
#include <glad/glad.h>
#include <limits>

namespace Luminumbra::Rendering {

namespace {
bool valid_texture_extent(const TextureDesc& desc) {
    const auto maximum = static_cast<u32>(std::numeric_limits<GLsizei>::max());
    return desc.width != 0 && desc.height != 0 && desc.layers != 0 && desc.width <= maximum &&
           desc.height <= maximum && desc.layers <= maximum && desc.depth <= maximum &&
           (desc.depth == 0 || desc.layers == 1) &&
           RenderResourceRegistry::texture_allocation_bytes(desc) !=
               std::numeric_limits<std::size_t>::max();
}

bool allocate_texture_storage(u32 gl_id, const TextureDesc& desc) {
    if (!valid_texture_extent(desc))
        return false;
    // GL error state is global and sticky: drain any pre-existing flag so the
    // post-allocation check reflects THIS allocation only (init runs right
    // after other GL setup that may have left a flag set — otherwise the first
    // create_texture would false-fail on a stale error).
    while (glGetError() != GL_NO_ERROR) {}
    const GLenum target =
        desc.depth != 0 ? GL_TEXTURE_3D : (desc.layers > 1 ? GL_TEXTURE_2D_ARRAY : GL_TEXTURE_2D);
    glBindTexture(target, gl_id);
    if (desc.depth != 0 || desc.layers > 1) {
        glTexImage3D(target,
                     0,
                     static_cast<GLint>(desc.internal_format),
                     static_cast<GLsizei>(desc.width),
                     static_cast<GLsizei>(desc.height),
                     static_cast<GLsizei>(desc.depth != 0 ? desc.depth : desc.layers),
                     0,
                     static_cast<GLenum>(desc.format),
                     static_cast<GLenum>(desc.type),
                     nullptr);
    } else {
        glTexImage2D(target,
                     0,
                     static_cast<GLint>(desc.internal_format),
                     static_cast<GLsizei>(desc.width),
                     static_cast<GLsizei>(desc.height),
                     0,
                     static_cast<GLenum>(desc.format),
                     static_cast<GLenum>(desc.type),
                     nullptr);
    }
    if (desc.min_filter != 0)
        glTexParameteri(target, GL_TEXTURE_MIN_FILTER, static_cast<GLint>(desc.min_filter));
    if (desc.mag_filter != 0)
        glTexParameteri(target, GL_TEXTURE_MAG_FILTER, static_cast<GLint>(desc.mag_filter));
    if (desc.wrap_s != 0)
        glTexParameteri(target, GL_TEXTURE_WRAP_S, static_cast<GLint>(desc.wrap_s));
    if (desc.wrap_t != 0)
        glTexParameteri(target, GL_TEXTURE_WRAP_T, static_cast<GLint>(desc.wrap_t));
    if (desc.wrap_r != 0 && desc.depth != 0)
        glTexParameteri(target, GL_TEXTURE_WRAP_R, static_cast<GLint>(desc.wrap_r));
    if (desc.depth_compare) {
        glTexParameteri(target, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        glTexParameteri(target, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
    }
    if (desc.has_border_color) {
        glTexParameterfv(target, GL_TEXTURE_BORDER_COLOR, desc.border_color);
    }
    glBindTexture(target, 0);
    return glGetError() == GL_NO_ERROR;
}

} // namespace

Rhi::TextureHandle RenderResourceRegistry::create_texture(std::string_view name,
                                                          const TextureDesc& desc) {
    const std::string key(name);
    if (m_owned_textures.count(key) != 0) {
        LUMINUMBRA_CORE_ERROR("RenderResourceRegistry: owned texture '{}' already exists", key);
        return Rhi::TextureHandle{};
    }
    if (!valid_texture_extent(desc) || desc.internal_format == 0) {
        LUMINUMBRA_CORE_ERROR("RenderResourceRegistry: invalid desc for owned texture '{}'", key);
        return Rhi::TextureHandle{};
    }
    OwnedTexture owned;
    owned.desc = desc;
    glGenTextures(1, &owned.gl_id);
    if (!allocate_texture_storage(owned.gl_id, owned.desc)) {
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
    if (m_owned_renderbuffers.count(key) != 0) {
        LUMINUMBRA_CORE_ERROR("RenderResourceRegistry: owned renderbuffer '{}' already exists",
                              key);
        return Rhi::DepthHandle{};
    }
    if (desc.width == 0 || desc.height == 0 || desc.internal_format == 0) {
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
    glBindRenderbuffer(GL_RENDERBUFFER, owned.gl_id);
    glRenderbufferStorage(GL_RENDERBUFFER,
                          static_cast<GLenum>(desc.internal_format),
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
        // Resolve owned textures first, then owned renderbuffers.
        if (m_borrowed_motion && attachment.texture_name == "gbuffer_motion") {
            glFramebufferTexture2D(GL_FRAMEBUFFER,
                                   attachment.attachment_point,
                                   GL_TEXTURE_2D,
                                   m_borrowed_motion->gl_id,
                                   0);
            continue;
        }
        const auto tex_it = m_owned_textures.find(attachment.texture_name);
        if (tex_it != m_owned_textures.end()) {
            const OwnedTexture& tex = tex_it->second;
            if (tex.desc.depth != 0 || tex.desc.layers > 1) {
                // Layered attachment (e.g. the cascaded shadow atlas).
                glFramebufferTexture(
                    GL_FRAMEBUFFER, static_cast<GLenum>(attachment.attachment_point), tex.gl_id, 0);
            } else {
                glFramebufferTexture2D(GL_FRAMEBUFFER,
                                       static_cast<GLenum>(attachment.attachment_point),
                                       GL_TEXTURE_2D,
                                       tex.gl_id,
                                       0);
            }
            continue;
        }
        const auto rb_it = m_owned_renderbuffers.find(attachment.texture_name);
        if (rb_it != m_owned_renderbuffers.end()) {
            // Renderbuffer attachment (e.g. the lighting FBO depth buffer).
            glFramebufferRenderbuffer(GL_FRAMEBUFFER,
                                      static_cast<GLenum>(attachment.attachment_point),
                                      GL_RENDERBUFFER,
                                      rb_it->second.gl_id);
            continue;
        }
        LUMINUMBRA_CORE_ERROR(
            "RenderResourceRegistry: FBO attachment references unknown owned resource '{}'",
            attachment.texture_name);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        return false;
    }
    if (fbo_entry.desc.no_color) {
        glDrawBuffer(GL_NONE);
        glReadBuffer(GL_NONE);
    } else if (!fbo_entry.desc.draw_buffers.empty()) {
        glDrawBuffers(static_cast<GLsizei>(fbo_entry.desc.draw_buffers.size()),
                      reinterpret_cast<const GLenum*>(fbo_entry.desc.draw_buffers.data()));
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
    OwnedFbo owned;
    owned.desc = desc;
    glGenFramebuffers(1, &owned.gl_id);
    if (!attach_fbo(owned)) {
        glDeleteFramebuffers(1, &owned.gl_id);
        return Rhi::TargetHandle{};
    }
    Rhi::Gl::label_gl_object(
        GL_FRAMEBUFFER, owned.gl_id, desc.debug_label ? desc.debug_label : ("resource." + key));
    owned.handle = m_table->insert<Rhi::ResourceKind::Target>(owned.gl_id);
    return m_owned_fbos.emplace(key, std::move(owned)).first->second.handle;
}

bool RenderResourceRegistry::redefine_texture(OwnedTexture& owned, u32 new_width, u32 new_height) {
    auto replacement_desc = owned.desc;
    replacement_desc.width = new_width;
    replacement_desc.height = new_height;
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
    if (!redefine_texture(it->second, new_width, new_height)) {
        LUMINUMBRA_CORE_ERROR("RenderResourceRegistry: resize storage failed for '{}'", it->first);
        return false;
    }
    bool ok = true;
    for (auto& [fbo_name, fbo_entry] : m_owned_fbos) {
        for (const FboAttachment& attachment : fbo_entry.desc.attachments) {
            if (attachment.texture_name == it->first) {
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
                                                   return attachment.texture_name == name;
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

std::vector<glm::vec4> bound_array_means(int level, int layers) {
    GLint side = 0, depth = 0;
    glGetTexLevelParameteriv(GL_TEXTURE_2D_ARRAY, level, GL_TEXTURE_WIDTH, &side);
    glGetTexLevelParameteriv(GL_TEXTURE_2D_ARRAY, level, GL_TEXTURE_DEPTH, &depth);
    if (side != 1 || layers <= 0 || depth != layers)
        return {};
    std::vector<unsigned char> bytes(static_cast<std::size_t>(layers) * 4);
    glGetTexImage(GL_TEXTURE_2D_ARRAY, level, GL_RGBA, GL_UNSIGNED_BYTE, bytes.data());
    // The read returns stored sRGB values, while shaders see them decoded.
    const auto linear = [](unsigned char byte) {
        const float value = static_cast<float>(byte) / 255.0f;
        return value <= 0.04045f ? value / 12.92f : std::pow((value + 0.055f) / 1.055f, 2.4f);
    };
    std::vector<glm::vec4> means;
    means.reserve(static_cast<std::size_t>(layers));
    for (std::size_t at = 0; at < bytes.size(); at += 4)
        means.emplace_back(linear(bytes[at]), linear(bytes[at + 1]), linear(bytes[at + 2]), 1.0f);
    return means;
}

GroundPatchTexture::~GroundPatchTexture() {
    reset();
}

void GroundPatchTexture::reset() {
    if (name_ != 0)
        glDeleteTextures(1, &name_);
    name_ = 0;
}

bool GroundPatchTexture::upload(std::span<const glm::vec4> texels, int side) {
    if (side <= 0 || texels.size() != static_cast<std::size_t>(side) * side)
        return false;
    if (name_ == 0) {
        glCreateTextures(GL_TEXTURE_2D, 1, &name_);
        if (name_ == 0)
            return false;
        label_gl_object(GL_TEXTURE, name_, "props.ground_patch");
        glTextureStorage2D(name_, 1, GL_RGBA32F, side, side);
        glTextureParameteri(name_, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTextureParameteri(name_, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTextureParameteri(name_, GL_TEXTURE_WRAP_S, GL_REPEAT);
        glTextureParameteri(name_, GL_TEXTURE_WRAP_T, GL_REPEAT);
    }
    glTextureSubImage2D(name_, 0, 0, 0, side, side, GL_RGBA, GL_FLOAT, texels.data());
    return true;
}

void GroundPatchTexture::bind() const {
    glBindTextureUnit(unit, name_);
    glBindSampler(unit, 0);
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
