#include "RenderResourceRegistry.h"

#include "rhi/gl/FrameBuffers.h"
#include "rhi/gl/ResourceTable.h"

#include <algorithm>
#include <cstddef>
#include <glad/glad.h>
#include <limits>
#include <span>
#include <string>
#include <utility>

namespace Luminumbra::Rendering {

namespace {

std::size_t add_allocation_bytes(std::size_t total, std::size_t bytes) {
    return bytes > std::numeric_limits<std::size_t>::max() - total
               ? std::numeric_limits<std::size_t>::max()
               : total + bytes;
}

std::size_t format_bytes(u32 format) {
    switch (format) {
        case GL_R8:
            return 1;
        case GL_R16F:
        case GL_RG8:
            return 2;
        case GL_RGB8:
        case GL_SRGB8:
            return 3;
        case GL_R32F:
        case GL_RG16F:
        case GL_RGBA8:
        case GL_SRGB8_ALPHA8:
        case GL_RGB10_A2:
        case GL_DEPTH_COMPONENT24: // Estimate the 32-bit depth storage slot.
        case GL_DEPTH_COMPONENT32F:
            return 4;
        case GL_RGB16F:
            return 6;
        case GL_RG32F:
        case GL_RGBA16F:
            return 8;
        case GL_RGB32F:
            return 12;
        case GL_RGBA32F:
            return 16;
        default:
            return std::numeric_limits<std::size_t>::max();
    }
}

std::size_t target_bytes(const RenderbufferDesc& desc) {
    TextureDesc texture;
    texture.width = desc.width;
    texture.height = desc.height;
    texture.internal_format = desc.internal_format;
    return RenderResourceRegistry::texture_allocation_bytes(texture);
}

} // namespace

std::size_t RenderResourceRegistry::texture_allocation_bytes(const TextureDesc& desc,
                                                             u32 mip_levels) {
    if (desc.width == 0 || desc.height == 0 || desc.layers == 0 || mip_levels == 0) {
        return 0;
    }
    const auto maximum = std::numeric_limits<std::size_t>::max();
    if (desc.depth != 0 && desc.layers != 1)
        return maximum;
    const auto texel_bytes = format_bytes(desc.internal_format);
    if (texel_bytes == maximum) {
        return maximum;
    }
    std::size_t total = 0;
    u32 width = desc.width;
    u32 height = desc.height;
    u32 slices = desc.depth != 0 ? desc.depth : desc.layers;
    // A u32 extent has at most 32 mip levels; volume depth shrinks, array layers do not.
    for (u32 mip = 0; mip < std::min(mip_levels, 32u); ++mip) {
        if (static_cast<std::size_t>(width) > maximum / height / slices / texel_bytes) {
            return maximum;
        }
        total = add_allocation_bytes(
            total, static_cast<std::size_t>(width) * height * slices * texel_bytes);
        if (width == 1 && height == 1 && (desc.depth == 0 || slices == 1)) {
            break;
        }
        width = std::max(1u, width / 2u);
        height = std::max(1u, height / 2u);
        if (desc.depth != 0)
            slices = std::max(1u, slices / 2u);
    }
    return total;
}

void RenderResourceRegistry::track_texture_allocation(std::string_view name,
                                                      const u32& gl_id,
                                                      const TextureDesc& desc,
                                                      u32 mip_levels) {
    m_tracked_allocations.insert_or_assign(
        std::string(name),
        TrackedAllocation{
            AllocationKind::Texture, &gl_id, nullptr, texture_allocation_bytes(desc, mip_levels)});
}

void RenderResourceRegistry::track_buffer_allocation(std::string_view name,
                                                     const u32& gl_id,
                                                     std::size_t bytes) {
    m_tracked_allocations.insert_or_assign(
        std::string(name), TrackedAllocation{AllocationKind::Buffer, &gl_id, nullptr, bytes});
}

void RenderResourceRegistry::track_buffer_allocation(std::string_view name,
                                                     Rhi::BufferHandle buffer,
                                                     std::size_t bytes) {
    m_tracked_allocations.insert_or_assign(
        std::string(name),
        TrackedAllocation{AllocationKind::Buffer, nullptr, nullptr, bytes, buffer});
}

u32 RenderResourceRegistry::TrackedAllocation::current_id() const {
    return buffer ? Rhi::Gl::buffer_name(buffer) : (gl_id ? *gl_id : 0);
}

void RenderResourceRegistry::track_backing_allocation(std::string_view name,
                                                      const std::size_t& bytes) {
    m_tracked_allocations.insert_or_assign(
        std::string(name), TrackedAllocation{AllocationKind::BackingStorage, nullptr, &bytes, 0});
}

void RenderResourceRegistry::record_buffer_allocation(u32 gl_id, std::size_t bytes) {
    if (gl_id == 0) {
        return;
    }
    const auto entry = m_buffer_allocations.try_emplace(gl_id, 0).first;
    if (m_buffer_bytes_low < entry->second) {
        --m_buffer_bytes_high;
    }
    m_buffer_bytes_low -= entry->second;
    if (bytes > std::numeric_limits<std::size_t>::max() - m_buffer_bytes_low) {
        ++m_buffer_bytes_high;
    }
    m_buffer_bytes_low += bytes;
    entry->second = bytes;
}

void RenderResourceRegistry::forget_buffer_allocation(u32 gl_id) {
    const auto entry = m_buffer_allocations.find(gl_id);
    if (entry != m_buffer_allocations.end()) {
        if (m_buffer_bytes_low < entry->second) {
            --m_buffer_bytes_high;
        }
        m_buffer_bytes_low -= entry->second;
        m_buffer_allocations.erase(entry);
    }
}

HistoryStorage RenderResourceRegistry::history_storage() const {
    HistoryStorage result;
    result.allocations = m_history_allocations;
    result.palette_bytes = m_palette_bytes;
    for (const auto& [name, texture] : m_owned_textures) {
        if (texture.desc.lifetime == ResourceLifetime::History)
            result.add_target(texture.allocation_bytes);
    }
    return result;
}

std::size_t RenderResourceRegistry::tracked_texture_bytes() const {
    // External material arrays and the lookup table. Render targets and
    // transient attachments have their own budget.
    std::size_t total = 0;
    for (const auto& [name, allocation] : m_tracked_allocations) {
        if (allocation.kind == AllocationKind::Texture)
            total = add_allocation_bytes(total, allocation.current_bytes());
    }
    return total;
}

std::size_t RenderResourceRegistry::allocated_bytes() const {
    std::size_t total = m_palette_bytes;
    for (const auto& [name, texture] : m_owned_textures) {
        total = add_allocation_bytes(total, texture.allocation_bytes);
    }
    for (const auto& [name, buffer] : m_owned_renderbuffers) {
        total = add_allocation_bytes(total, target_bytes(buffer.desc));
    }
    for (const auto& [name, allocation] : m_tracked_allocations) {
        total = add_allocation_bytes(total, allocation.current_bytes());
    }
    return add_allocation_bytes(total,
                                m_buffer_bytes_high == 0 ? m_buffer_bytes_low
                                                         : std::numeric_limits<std::size_t>::max());
}

std::vector<RenderResourceRegistry::AllocationRecord>
RenderResourceRegistry::allocation_ledger() const {
    std::vector<AllocationRecord> result;
    if (m_palette_buffer)
        result.push_back(
            {"palette_history", AllocationKind::Buffer, m_palette_buffer, m_palette_bytes});
    for (const auto& [name, texture] : m_owned_textures) {
        result.push_back({name, AllocationKind::Texture, texture.gl_id, texture.allocation_bytes});
    }
    for (const auto& [name, buffer] : m_owned_renderbuffers) {
        result.push_back(
            {name, AllocationKind::Renderbuffer, buffer.gl_id, target_bytes(buffer.desc)});
    }
    for (const auto& [name, allocation] : m_tracked_allocations) {
        if (const auto bytes = allocation.current_bytes(); bytes != 0) {
            result.push_back({name, allocation.kind, allocation.current_id(), bytes});
        }
    }
    for (const auto& [id, bytes] : m_buffer_allocations) {
        result.push_back({"buffer." + std::to_string(id), AllocationKind::Buffer, id, bytes});
    }
    std::sort(result.begin(), result.end(), [](const auto& left, const auto& right) {
        return left.name < right.name;
    });
    return result;
}

bool RenderResourceRegistry::replace_targets(std::span<const TargetExtent> extents) {
    if (extents.empty() || extents.size() > 32)
        return false;
    // Validate the complete request before allocating. The maximum scalar
    // extent fits GLsizei; division checks avoid overflow in width*height*layers.
    for (std::size_t i = 0; i < extents.size(); ++i) {
        const auto& e = extents[i];
        if (e.width == 0 || e.height == 0 ||
            e.width > static_cast<u32>(std::numeric_limits<GLsizei>::max()) ||
            e.height > static_cast<u32>(std::numeric_limits<GLsizei>::max()))
            return false;
        const auto key = std::string(e.name);
        const auto texture = m_owned_textures.find(key);
        const auto buffer = m_owned_renderbuffers.find(key);
        if (texture == m_owned_textures.end() && buffer == m_owned_renderbuffers.end())
            return false;
        const auto layers = texture == m_owned_textures.end()
                                ? 1u
                                : (texture->second.desc.depth != 0 ? texture->second.desc.depth
                                                                   : texture->second.desc.layers);
        if (layers == 0 || layers > static_cast<u32>(std::numeric_limits<GLsizei>::max()) ||
            static_cast<std::size_t>(e.width) >
                std::numeric_limits<std::size_t>::max() / e.height / layers / 16u)
            return false; // At most 16 bytes/texel for these render targets.
        for (std::size_t j = 0; j < i; ++j)
            if (e.name == extents[j].name)
                return false;
    }
    RenderResourceRegistry replacement;
    const TargetExtent* motion = nullptr;
    // The temporary registry retires partial allocations on every exit.
    for (const auto& e : extents) {
        const auto key = std::string(e.name);
        if (const auto it = m_owned_textures.find(key); it != m_owned_textures.end()) {
            if (e.name == "gbuffer_motion" &&
                it->second.desc.lifetime == ResourceLifetime::History) {
                motion = &e;
                replacement.m_borrowed_motion = &it->second;
                continue;
            }
            auto desc = it->second.desc;
            desc.width = e.width;
            desc.height = e.height;
            if (!replacement.create_texture(e.name, desc))
                return false;
            if (desc.lifetime == ResourceLifetime::History)
                ++m_history_allocations;
        } else {
            auto desc = m_owned_renderbuffers.at(key).desc;
            desc.width = e.width;
            desc.height = e.height;
            if (!replacement.create_renderbuffer(e.name, desc))
                return false;
        }
    }
    for (const auto& [name, fbo] : m_owned_fbos) {
        const auto contained = [&](const FboAttachment& attachment) {
            return (motion && attachment.texture_name == motion->name) ||
                   replacement.m_owned_textures.contains(attachment.texture_name) ||
                   replacement.m_owned_renderbuffers.contains(attachment.texture_name);
        };
        if (!std::any_of(fbo.desc.attachments.begin(), fbo.desc.attachments.end(), contained))
            continue;
        if (!std::all_of(fbo.desc.attachments.begin(), fbo.desc.attachments.end(), contained) ||
            !replacement.create_fbo(name, fbo.desc))
            return false;
    }
    // Different attachment sizes are legal while staging. Redefine the borrowed
    // image last, once all other allocations and completeness checks have passed.
    if (motion) {
        auto& image = m_owned_textures.at("gbuffer_motion");
        if (image.desc.width == motion->width && image.desc.height == motion->height) {
            // A stale G-buffer snapshot must not release the retained attachment.
            m_imports->retire_aliases(image.handle, image.gl_id);
            m_table->replace(image.handle, image.gl_id);
        } else if (!redefine_texture(image, motion->width, motion->height)) {
            return false;
        }
    }
    // No allocations or draws during publication. The replacement registry now
    // owns the retired objects and deletes FBOs before their attachments.
    const auto publish = [&](auto& current, auto& pending) {
        for (auto& [name, candidate] : pending) {
            auto& live = current.at(name);
            // Never transfer a handle between devices. Each table keeps its
            // slot and publishes a fresh generation for the exchanged storage.
            m_imports->retire_aliases(live.handle, live.gl_id);
            std::swap(live, candidate);
            std::swap(live.handle, candidate.handle);
            m_table->replace(live.handle, live.gl_id);
            replacement.m_table->replace(candidate.handle, candidate.gl_id);
        }
    };
    publish(m_owned_textures, replacement.m_owned_textures);
    publish(m_owned_renderbuffers, replacement.m_owned_renderbuffers);
    publish(m_owned_fbos, replacement.m_owned_fbos);
    return true;
}

RenderResourceRegistry::RenderResourceRegistry()
    : m_table(std::make_unique<Rhi::ResourceTable>())
    , m_imports(std::make_unique<Rhi::ResourceTable>()) {}

RenderResourceRegistry::~RenderResourceRegistry() {
    destroy_all_owned();
}

void RenderResourceRegistry::reset() {
    destroy_all_owned();
    clear_adopted();
    m_table->reset();
    // Stable ledger subscriptions follow the external owners across restarts.
    m_buffer_allocations.clear();
    m_buffer_bytes_low = m_buffer_bytes_high = 0;
}

Rhi::TextureHandle RenderResourceRegistry::texture(std::string_view name) const {
    const auto it = m_owned_textures.find(name);
    return it == m_owned_textures.end() ? m_imports->imported<Rhi::ResourceKind::Texture>(name)
                                        : it->second.handle;
}

Rhi::TargetHandle RenderResourceRegistry::fbo(std::string_view name) const {
    const auto it = m_owned_fbos.find(name);
    return it == m_owned_fbos.end() ? m_imports->imported<Rhi::ResourceKind::Target>(name)
                                    : it->second.handle;
}

Rhi::DepthHandle RenderResourceRegistry::renderbuffer(std::string_view name) const {
    const auto it = m_owned_renderbuffers.find(name);
    return it == m_owned_renderbuffers.end() ? Rhi::DepthHandle{} : it->second.handle;
}

Rhi::LitScene RenderResourceRegistry::lit_scene() const {
    return {fbo("lighting_fbo"),
            texture("lighting_color"),
            texture("lighting_opaque_color"),
            renderbuffer("lighting_depth")};
}

RenderResourceRegistry::AdoptedState RenderResourceRegistry::adopted_state() const {
    AdoptedState state;
    state.imports = std::make_shared<Rhi::ResourceTable>(*m_imports);
    return state;
}

void RenderResourceRegistry::restore_adopted_state(AdoptedState& state) noexcept {
    if (state.imports)
        m_imports->restore(*state.imports);
}

void RenderResourceRegistry::clear_adopted() {
    m_imports->reset();
}

template<Rhi::ResourceKind K>
bool RenderResourceRegistry::valid(Rhi::Handle<K> handle) const {
    return m_table->find(handle) || m_imports->find(handle);
}

template<Rhi::ResourceKind K>
bool RenderResourceRegistry::release(Rhi::Handle<K> handle) {
    if (m_imports->find(handle)) {
        m_imports->retire(handle);
        return true;
    }
    if (!m_table->find(handle))
        return false;
    const auto release_owned = [&](const auto& entries) {
        for (const auto& [key, entry] : entries) {
            if (entry.handle == handle) {
                destroy_owned(key, K);
                return true;
            }
        }
        return false;
    };
    if constexpr (K == Rhi::ResourceKind::Texture)
        return release_owned(m_owned_textures);
    if constexpr (K == Rhi::ResourceKind::Target)
        return release_owned(m_owned_fbos);
    if constexpr (K == Rhi::ResourceKind::DepthAttachment)
        return release_owned(m_owned_renderbuffers);
    return false;
}

template bool RenderResourceRegistry::valid(Rhi::TextureHandle) const;
template bool RenderResourceRegistry::release(Rhi::TextureHandle);
template bool RenderResourceRegistry::valid(Rhi::TargetHandle) const;
template bool RenderResourceRegistry::release(Rhi::TargetHandle);
template bool RenderResourceRegistry::valid(Rhi::DepthHandle) const;
template bool RenderResourceRegistry::release(Rhi::DepthHandle);
template bool RenderResourceRegistry::valid(Rhi::GeometryHandle) const;
template bool RenderResourceRegistry::release(Rhi::GeometryHandle);

} // namespace Luminumbra::Rendering
