#pragma once

#include "HistoryStorage.h"
#include "RenderResourceHandles.h"

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// The registry owns storage and typed handles on the context thread.
// Backend allocation and attachment calls stay in the device implementation.

namespace Luminumbra::Rendering {

// Resource lifetime classes. History resources (TAAU history,
// froxel reproject) persist across frames BY DESIGN and must never be treated
// as transient; resize recreates storage without promising content
// preservation (matching today's behavior).
enum class ResourceLifetime : u8 {
    Persistent,
    History,
};

struct TextureDesc {
    u32 width = 0;
    u32 height = 0;
    u32 depth = 0; // A nonzero volume depth requires a single layer.
    u32 layers = 1;
    Rhi::StorageFormat format = Rhi::StorageFormat::Unknown;
    Rhi::SamplerFilter min_filter = Rhi::SamplerFilter::Default;
    Rhi::SamplerFilter mag_filter = Rhi::SamplerFilter::Default;
    Rhi::SamplerWrap wrap_s = Rhi::SamplerWrap::Default;
    Rhi::SamplerWrap wrap_t = Rhi::SamplerWrap::Default;
    Rhi::SamplerWrap wrap_r = Rhi::SamplerWrap::Default;
    Rhi::SamplerCompare compare = Rhi::SamplerCompare::Disabled;
    bool has_border_color = false;
    std::array<float, 4> border_color{};
    ResourceLifetime lifetime = ResourceLifetime::Persistent;
    // Descriptive metadata shared with the RHI-backed path.
    // load/store: what a frame does with the contents ("clear", "load", "dont_care").
    const char* load_op = "dont_care";
    const char* store_op = "store";
    const char* expected_layout = "color_attachment"; // or "depth_attachment", "sampled"
    const char* debug_label = nullptr;
};

// Attachment-only depth storage cannot be sampled.
struct RenderbufferDesc {
    u32 width = 0;
    u32 height = 0;
    Rhi::StorageFormat format = Rhi::StorageFormat::Unknown;
    const char* expected_layout = "depth_attachment";
    const char* debug_label = nullptr;
};

struct FboAttachment {
    Rhi::AttachmentAspect aspect = Rhi::AttachmentAspect::Color0;
    std::string name;
    Rhi::ResourceKind kind = Rhi::ResourceKind::Texture;
};

struct FboDesc {
    std::vector<FboAttachment> attachments;
    // Empty selects Color0 unless this is a depth-only target.
    std::vector<Rhi::AttachmentAspect> draw_buffers;
    bool no_color = false;
    const char* debug_label = nullptr;
};

namespace Rhi {
class PassResources;
struct LayeredImage;
enum class MeshShape;
} // namespace Rhi
namespace Rhi::Gl {
class Resources;
}

class RenderResourceRegistry {
    struct ResourceNameHash {
        using is_transparent = void;
        std::size_t operator()(std::string_view name) const noexcept {
            return std::hash<std::string_view>{}(name);
        }
    };
    template<typename T>
    using ResourceMap = std::unordered_map<std::string, T, ResourceNameHash, std::equal_to<>>;

public:
    RenderResourceRegistry();
    ~RenderResourceRegistry();
    RenderResourceRegistry(const RenderResourceRegistry&) = delete;
    RenderResourceRegistry& operator=(const RenderResourceRegistry&) = delete;

    [[nodiscard]] Rhi::LitScene lit_scene() const;
    [[nodiscard]] Rhi::TextureHandle texture(std::string_view name) const;
    [[nodiscard]] Rhi::TargetHandle fbo(std::string_view name) const;
    [[nodiscard]] Rhi::DepthHandle renderbuffer(std::string_view name) const;
    template<Rhi::ResourceKind K>
    [[nodiscard]] bool valid(Rhi::Handle<K> handle) const;
    template<Rhi::ResourceKind K>
    [[nodiscard]] bool release(Rhi::Handle<K> handle);
    // A small mesh that stays the same, on a device other than OpenGL. Release it by its handle.
    [[nodiscard]] Rhi::GeometryHandle
    create_mesh(Rhi::PassResources& device, Rhi::MeshShape shape, std::span<const float> corners);
    // The same for a mesh of the ground or the water. Fill it through the device.
    [[nodiscard]] Rhi::GeometryHandle
    create_ground(Rhi::PassResources& device, u32 vertices, u32 indices);
    // Counted and released like any texture of the registry.
    Rhi::TextureHandle create_layers(Rhi::PassResources& device,
                                     std::string_view name,
                                     const Rhi::LayeredImage& image,
                                     const char* label);
    // Takes over a square image that a device other than OpenGL already has, and empties the
    // handle of the caller. Packed means BC7 with all levels, otherwise it is one of RGBA8.
    // Throws if the name is in use or the image has no device.
    Rhi::TextureHandle
    adopt_square(const std::string& name, Rhi::TextureHandle& image, u32 side, bool packed);
    // Call before relinquishing the context. Imports remain the caller's
    // property. No token from the old context can address the next one.
    void reset();

    enum class AllocationKind : u8 {
        Texture,
        Renderbuffer,
        Buffer,
        BackingStorage
    };
    struct AllocationRecord {
        std::string name;
        AllocationKind kind;
        u32 gl_id;
        std::size_t bytes;
        Rhi::StorageFormat format = Rhi::StorageFormat::Unknown;
    };
    // Logical storage estimates exclude driver overhead. Unknown formats and
    // arithmetic overflow saturate to SIZE_MAX instead of undercounting.
    // Bytes per texel, or per compressed block for block formats.
    static std::size_t format_bytes(Rhi::StorageFormat format);
    static std::size_t texture_allocation_bytes(const TextureDesc& desc, u32 mip_levels = 1);
    // External owners retain GL lifetime. Tracked handles/counters must remain
    // alive at stable addresses during ledger queries. Zero means released.
    void track_texture_allocation(std::string_view name,
                                  const u32& gl_id,
                                  const TextureDesc& desc,
                                  u32 mip_levels = 1);
    void track_buffer_allocation(std::string_view name, const u32& gl_id, std::size_t bytes);
    // A typed buffer generation may be retired before the next ledger snapshot.
    void
    track_buffer_allocation(std::string_view name, Rhi::BufferHandle buffer, std::size_t bytes);
    void track_backing_allocation(std::string_view name, const std::size_t& bytes);
    void record_buffer_allocation(u32 gl_id, std::size_t bytes);
    void forget_buffer_allocation(u32 gl_id);
    std::size_t allocated_bytes() const;
    // No ledger snapshot or allocation is needed to sample the history counters.
    HistoryStorage history_storage() const;
    bool reserve_palette_history(u32 instance_cap);
    void clear_palette_history(HistoryReset reason = HistoryReset::DeviceReset) {
        m_palette_slots.clear(reason);
    }
    void begin_motion() {
        m_palette_slots.begin();
    }
    bool publish_motion() {
        return m_palette_slots.publish();
    }
    const PaletteHistorySlots& motion_history() const {
        return m_palette_slots;
    }
    bool store_palette(u32 entity, std::span<const float> matrices, const PalettePose& pose = {});
    std::span<const PaletteHistorySlots::Slot> palette_slots() const {
        return m_palette_slots.slots();
    }
    std::size_t tracked_texture_bytes() const;
    // Render-thread diagnostic snapshot; adopted aliases never add storage.
    // Owned targets follow successful storage allocation, including History and replay.
    std::vector<AllocationRecord> allocation_ledger() const;
    struct TargetExtent {
        std::string_view name;
        u32 width;
        u32 height;
        Rhi::ResourceKind kind = Rhi::ResourceKind::Texture;
    };
    // Render-thread transaction, bounded to 32 attachments. All referencing FBOs
    // must be wholly contained in this group. Failure retains every old object;
    // success publishes fresh generations. The motion image reuses its GL name.
    // Callers refresh cached handles immediately, before issuing any draw.
    bool replace_targets(std::span<const TargetExtent> extents);
    // --- Owned path ----------------------------------------------------------
    // Allocate a registry-OWNED texture / FBO from a full-fidelity descriptor.
    // Returns an invalid handle on GL failure or name collision with an
    // existing owned entry. Requires a current GL context.
    Rhi::TextureHandle create_texture(std::string_view name, const TextureDesc& desc);
    Rhi::DepthHandle create_renderbuffer(std::string_view name, const RenderbufferDesc& desc);
    Rhi::TargetHandle create_fbo(std::string_view name, const FboDesc& desc);
    // Redefine a standalone texture in place and refresh its target handles.
    // Contents are discarded. Resize multi-attachment targets through replace_targets.
    bool resize_texture(std::string_view name, u32 new_width, u32 new_height);
    // Destroy one owned entry (texture or fbo) / all owned entries. Owned GL
    // objects are deleted HERE and nowhere else — the ownership contract.
    void destroy_owned(std::string_view name);
    void destroy_all_owned();
    bool owns_texture(std::string_view name) const {
        return m_owned_textures.count(name) != 0;
    }
    bool owns_fbo(std::string_view name) const {
        return m_owned_fbos.count(name) != 0;
    }
    bool owns_renderbuffer(std::string_view name) const {
        return m_owned_renderbuffers.count(name) != 0;
    }
    const TextureDesc* owned_texture_desc(std::string_view name) const {
        auto it = m_owned_textures.find(name);
        return it == m_owned_textures.end() ? nullptr : &it->second.desc;
    }
    // Replay snapshots only borrowed slots. The backing objects stay with
    // their external owners. Restoring must not allocate or revive stale IDs.
    struct AdoptedState {
    private:
        friend class RenderResourceRegistry;
        std::shared_ptr<Rhi::ResourceTable> imports;
    };
    AdoptedState adopted_state() const;
    void restore_adopted_state(AdoptedState& state) noexcept;
    bool has_fbo(std::string_view name) const {
        return static_cast<bool>(fbo(name));
    }
    void clear_adopted();

private:
    friend class Rhi::Gl::Resources;
    void destroy_owned(std::string_view name, std::optional<Rhi::ResourceKind> kind);
    std::unique_ptr<Rhi::ResourceTable> m_table;
    struct OwnedTexture {
        u32 gl_id = 0;
        TextureDesc desc;
        std::size_t allocation_bytes = 0;
        Rhi::TextureHandle handle;
    };
    // A staging registry may attach the live motion image while checking candidate
    // FBOs. It never owns or publishes that image.
    const OwnedTexture* m_borrowed_motion = nullptr;
    u64 m_history_allocations = 0;
    u32 m_palette_buffer = 0;
    std::size_t m_palette_bytes = 0;
    PaletteHistorySlots m_palette_slots;
    struct OwnedFbo {
        u32 gl_id = 0;
        FboDesc desc;
        Rhi::TargetHandle handle;
    };
    struct OwnedRenderbuffer {
        u32 gl_id = 0;
        RenderbufferDesc desc;
        Rhi::DepthHandle handle;
    };

    bool redefine_texture(OwnedTexture& owned, u32 width, u32 height);
    bool replace_target(Rhi::PassResources& device, OwnedFbo& target);
    void retire(const auto& entry, auto delete_name);
    bool valid_fbo(const FboDesc& desc) const;
    bool attach_fbo(OwnedFbo& fbo_entry); // (re)binds attachments per desc

    struct TrackedAllocation {
        AllocationKind kind;
        const u32* gl_id;
        const std::size_t* backing_bytes;
        std::size_t bytes;
        Rhi::BufferHandle buffer{};
        Rhi::StorageFormat format = Rhi::StorageFormat::Unknown;
        u32 current_id() const;
        std::size_t current_bytes() const {
            return backing_bytes ? *backing_bytes : (current_id() ? bytes : 0);
        }
    };
    std::unordered_map<std::string, TrackedAllocation> m_tracked_allocations;
    std::unordered_map<u32, std::size_t> m_buffer_allocations;
    // Exact two-word sum, bounded by the u32 object-name space. Removal can
    // recover from saturation without scanning buffers during frame diagnostics.
    std::size_t m_buffer_bytes_low = 0;
    std::size_t m_buffer_bytes_high = 0;
    std::unique_ptr<Rhi::ResourceTable> m_imports;
    ResourceMap<OwnedTexture> m_owned_textures;
    ResourceMap<OwnedFbo> m_owned_fbos;
    ResourceMap<OwnedRenderbuffer> m_owned_renderbuffers;
    std::vector<Rhi::GeometryHandle> m_device_meshes;
};

} // namespace Luminumbra::Rendering
