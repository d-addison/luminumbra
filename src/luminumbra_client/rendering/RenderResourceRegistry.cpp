#include "RenderResourceRegistry.h"

#include "rhi/PassResources.h"
#include "rhi/gl/ResourceTable.h"

#include <algorithm>
#include <bitset>
#include <cstddef>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>

namespace Luminumbra::Rendering {

namespace {

std::size_t add_allocation_bytes(std::size_t total, std::size_t bytes) {
    return bytes > std::numeric_limits<std::size_t>::max() - total
               ? std::numeric_limits<std::size_t>::max()
               : total + bytes;
}

std::size_t target_bytes(const RenderbufferDesc& desc) {
    return RenderResourceRegistry::texture_allocation_bytes(
        {.width = desc.width, .height = desc.height, .format = desc.format});
}

} // namespace

std::size_t RenderResourceRegistry::format_bytes(Rhi::StorageFormat format) {
    using enum Rhi::StorageFormat;
    switch (format) {
        case R8Unorm:
            return 1;
        case R16F:
        case RG8Unorm:
            return 2;
        case RGB8Unorm:
        case RGB8Srgb:
            return 3;
        case R32F:
        case RG16F:
        case RGBA8Unorm:
        case RGBA8Srgb:
        case RGB10A2Unorm:
        case Depth24: // Estimate the 32-bit depth storage slot.
        case Depth24Stencil8:
        case Depth32F:
            return 4;
        case RGB16F:
            return 6;
        case RG32F:
        case RGBA16F:
            return 8;
        case RGB32F:
            return 12;
        case BC7Unorm: // One 4x4 block.
        case RGBA32F:
        case RGBA32UI:
            return 16;
        case Unknown:
            break;
    }
    return std::numeric_limits<std::size_t>::max();
}

std::size_t RenderResourceRegistry::texture_allocation_bytes(const TextureDesc& desc,
                                                             u32 mip_levels) {
    if (desc.width == 0 || desc.height == 0 || desc.layers == 0 || mip_levels == 0) {
        return 0;
    }
    const auto maximum = std::numeric_limits<std::size_t>::max();
    if (desc.depth != 0 && desc.layers != 1)
        return maximum;
    const auto block_bytes = format_bytes(desc.format);
    if (block_bytes == maximum) {
        return maximum;
    }
    const u32 block = desc.format == Rhi::StorageFormat::BC7Unorm ? 4u : 1u;
    std::size_t total = 0;
    u32 width = desc.width;
    u32 height = desc.height;
    u32 slices = desc.depth != 0 ? desc.depth : desc.layers;
    // A u32 extent has at most 32 mip levels; volume depth shrinks, array layers do not.
    for (u32 mip = 0; mip < std::min(mip_levels, 32u); ++mip) {
        const std::size_t columns = 1u + (width - 1u) / block;
        const auto rows = 1u + (height - 1u) / block;
        if (columns > maximum / rows / slices / block_bytes) {
            return maximum;
        }
        total = add_allocation_bytes(total, columns * rows * slices * block_bytes);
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
        TrackedAllocation{AllocationKind::Texture,
                          &gl_id,
                          nullptr,
                          texture_allocation_bytes(desc, mip_levels),
                          {},
                          desc.format});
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
    if (m_palette_bytes)
        result.push_back(
            {"palette_history", AllocationKind::Buffer, m_palette_buffer, m_palette_bytes});
    for (const auto& [name, texture] : m_owned_textures) {
        result.push_back({name,
                          AllocationKind::Texture,
                          texture.gl_id,
                          texture.allocation_bytes,
                          texture.desc.format});
    }
    for (const auto& [name, buffer] : m_owned_renderbuffers) {
        result.push_back({name,
                          AllocationKind::Renderbuffer,
                          buffer.gl_id,
                          target_bytes(buffer.desc),
                          buffer.desc.format});
    }
    for (const auto& [name, allocation] : m_tracked_allocations) {
        if (const auto bytes = allocation.current_bytes(); bytes != 0) {
            result.push_back(
                {name, allocation.kind, allocation.current_id(), bytes, allocation.format});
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

bool RenderResourceRegistry::valid_fbo(const FboDesc& desc) const {
    using enum Rhi::AttachmentAspect;
    using Rhi::StorageFormat;
    std::bitset<8> colors;
    bool depth = false;
    std::optional<bool> layered;
    u32 width = 0, height = 0;
    for (const auto& attachment : desc.attachments) {
        StorageFormat format{};
        u32 w = 0, h = 0;
        bool image_layered = false;
        if (attachment.kind == Rhi::ResourceKind::Texture) {
            // A staged motion image still has the old extent. The transaction
            // checks its new size against all siblings before staging.
            const bool borrowed = m_borrowed_motion && attachment.name == "gbuffer_motion";
            const auto* image =
                borrowed ? &m_borrowed_motion->desc : owned_texture_desc(attachment.name);
            if (!image || image->format == StorageFormat::BC7Unorm)
                return false;
            format = image->format;
            image_layered = image->depth != 0 || image->layers > 1;
            if (!borrowed) {
                w = image->width;
                h = image->height;
            }
        } else if (attachment.kind == Rhi::ResourceKind::DepthAttachment) {
            const auto buffer = m_owned_renderbuffers.find(attachment.name);
            if (buffer == m_owned_renderbuffers.end())
                return false;
            const auto& storage = buffer->second.desc;
            format = storage.format;
            w = storage.width;
            h = storage.height;
        } else {
            return false;
        }
        if (layered && *layered != image_layered)
            return false;
        layered = image_layered;
        if (w != 0) {
            if (width && (w != width || h != height))
                return false;
            width = w;
            height = h;
        }
        if (attachment.aspect == Depth || attachment.aspect == DepthStencil) {
            if (depth)
                return false;
            const bool compatible =
                attachment.aspect == DepthStencil
                    ? format == StorageFormat::Depth24Stencil8
                    : format == StorageFormat::Depth24 || format == StorageFormat::Depth32F;
            if (!compatible)
                return false;
            depth = true;
        } else {
            const auto slot = static_cast<std::size_t>(attachment.aspect);
            if (slot >= colors.size() || colors.test(slot) || format == StorageFormat::Depth24 ||
                format == StorageFormat::Depth32F || format == StorageFormat::Depth24Stencil8)
                return false;
            colors.set(slot);
        }
    }
    if (desc.no_color)
        return depth && colors.none() && desc.draw_buffers.empty();
    if (desc.draw_buffers.empty())
        return colors.test(0);
    for (const auto aspect : desc.draw_buffers) {
        const auto slot = static_cast<std::size_t>(aspect);
        if (slot >= colors.size() || !colors.test(slot))
            return false;
        colors.reset(slot);
    }
    return true;
}

bool RenderResourceRegistry::replace_targets(std::span<const TargetExtent> extents) {
    if (extents.empty() || extents.size() > 32)
        return false;
    // Validate every dependency before staging storage, including shared attachments.
    constexpr auto maximum = static_cast<u32>(std::numeric_limits<i32>::max());
    for (const auto& e : extents) {
        if (!e.width || !e.height || e.width > maximum || e.height > maximum ||
            std::ranges::count(extents, e.name, &TargetExtent::name) != 1)
            return false;
        if (e.kind == Rhi::ResourceKind::Texture) {
            const auto* image = owned_texture_desc(e.name);
            if (!image || image->format == Rhi::StorageFormat::BC7Unorm)
                return false;
            auto desc = *image;
            desc.width = e.width;
            desc.height = e.height;
            if (texture_allocation_bytes(desc) == std::numeric_limits<std::size_t>::max())
                return false;
        } else if (e.kind != Rhi::ResourceKind::DepthAttachment || !owns_renderbuffer(e.name)) {
            return false;
        }
    }
    for (const auto& [name, fbo] : m_owned_fbos) {
        const TargetExtent* first = nullptr;
        std::size_t found = 0;
        for (const auto& attachment : fbo.desc.attachments) {
            const auto it = std::ranges::find(extents, attachment.name, &TargetExtent::name);
            if (it == extents.end())
                continue;
            if (it->kind != attachment.kind ||
                (first && (it->width != first->width || it->height != first->height)))
                return false;
            first = &*it;
            ++found;
        }
        if (found && found != fbo.desc.attachments.size())
            return false;
    }
    // New storage goes to the device in use, so it cannot stand for that of another.
    const bool elsewhere = Rhi::PassResources::current() != nullptr;
    for (const auto& e : extents) {
        const bool kept_elsewhere = e.kind == Rhi::ResourceKind::Texture
                                        ? !m_owned_textures.find(e.name)->second.gl_id
                                        : !m_owned_renderbuffers.find(e.name)->second.gl_id;
        if (kept_elsewhere != elsewhere)
            return false;
    }
    RenderResourceRegistry replacement;
    const TargetExtent* motion = nullptr;
    // The temporary registry retires partial allocations on every exit.
    for (const auto& e : extents) {
        const auto key = std::string(e.name);
        if (const auto it = m_owned_textures.find(key); it != m_owned_textures.end()) {
            // A Vulkan image has one size for life, so there it is made anew like the rest.
            if (!elsewhere && e.name == "gbuffer_motion" &&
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
        } else {
            auto desc = m_owned_renderbuffers.at(key).desc;
            desc.width = e.width;
            desc.height = e.height;
            if (!replacement.create_renderbuffer(e.name, desc))
                return false;
        }
    }
    for (const auto& [name, fbo] : m_owned_fbos) {
        const auto& attachment = fbo.desc.attachments.front();
        if (std::ranges::find(extents, attachment.name, &TargetExtent::name) != extents.end() &&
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
            // The other device gave each image a handle of its own, so they go along.
            if (elsewhere) {
                std::swap(live, candidate);
                continue;
            }
            m_imports->retire_aliases(live.handle, live.gl_id);
            std::swap(live, candidate);
            std::swap(live.handle, candidate.handle);
            m_table->replace(live.handle, live.gl_id);
            replacement.m_table->replace(candidate.handle, candidate.gl_id);
        }
    };
    m_history_allocations += replacement.m_history_allocations;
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

Rhi::GeometryHandle RenderResourceRegistry::create_mesh(Rhi::PassResources& device,
                                                        Rhi::MeshShape shape,
                                                        std::span<const float> corners) {
    const auto mesh = device.create_mesh(shape, corners);
    if (mesh)
        m_device_meshes.push_back(mesh);
    return mesh;
}

Rhi::GeometryHandle
RenderResourceRegistry::create_ground(Rhi::PassResources& device, u32 vertices, u32 indices) {
    const auto mesh = device.create_ground(vertices, indices);
    if (mesh)
        m_device_meshes.push_back(mesh);
    return mesh;
}

Rhi::TextureHandle RenderResourceRegistry::adopt_square(const std::string& name,
                                                        Rhi::TextureHandle& image,
                                                        u32 side,
                                                        bool packed) {
    if (owns_texture(name) || owns_renderbuffer(name))
        throw std::logic_error("Duplicate image " + name);
    if (!Rhi::PassResources::owner(image))
        throw std::invalid_argument("No device has the image " + name);
    OwnedTexture owned;
    owned.desc.width = owned.desc.height = side;
    owned.desc.format = packed ? Rhi::StorageFormat::BC7Unorm : Rhi::StorageFormat::RGBA8Unorm;
    owned.handle = image;
    owned.allocation_bytes = texture_allocation_bytes(owned.desc, packed ? 32u : 1u);
    m_owned_textures.emplace(name, owned);
    return std::exchange(image, {});
}

Rhi::TextureHandle RenderResourceRegistry::create_layers(Rhi::PassResources& device,
                                                         std::string_view name,
                                                         const Rhi::LayeredImage& image,
                                                         const char* label) {
    const std::string key(name);
    if (owns_texture(key) || owns_renderbuffer(key))
        return {};
    OwnedTexture owned;
    owned.desc.width = owned.desc.height = image.side;
    owned.desc.layers = image.layers;
    owned.desc.format = image.format;
    owned.handle = device.create_layers(image, label);
    if (!owned.handle)
        return {};
    owned.allocation_bytes = texture_allocation_bytes(owned.desc, image.levels);
    return m_owned_textures.emplace(key, owned).first->second.handle;
}

template<Rhi::ResourceKind K>
bool RenderResourceRegistry::valid(Rhi::Handle<K> handle) const {
    if (m_table->find(handle) || m_imports->find(handle))
        return true;
    const auto has = [&](const auto& entries) {
        return Rhi::PassResources::owner(handle) &&
               std::ranges::any_of(
                   entries, [&](const auto& entry) { return entry.second.handle == handle; });
    };
    if constexpr (K == Rhi::ResourceKind::Texture)
        return has(m_owned_textures);
    if constexpr (K == Rhi::ResourceKind::Target)
        return has(m_owned_fbos);
    if constexpr (K == Rhi::ResourceKind::DepthAttachment)
        return has(m_owned_renderbuffers);
    if constexpr (K == Rhi::ResourceKind::Geometry)
        return Rhi::PassResources::owner(handle) &&
               std::ranges::find(m_device_meshes, handle) != m_device_meshes.end();
    return false;
}

template<Rhi::ResourceKind K>
bool RenderResourceRegistry::release(Rhi::Handle<K> handle) {
    if (m_imports->find(handle)) {
        m_imports->retire(handle);
        return true;
    }
    if (!valid(handle))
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
    if constexpr (K == Rhi::ResourceKind::Geometry) {
        Rhi::PassResources::owner(handle)->release(handle);
        return std::erase(m_device_meshes, handle) != 0;
    }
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
