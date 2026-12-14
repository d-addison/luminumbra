#pragma once

#include "RenderResourceHandles.h"
#include "rhi/gl/LegacyResources.h"
#include "rhi/gl/ResourceTable.h"

#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// The registry owns storage and typed handles on the context thread. GL-only
// descriptors, allocation accounting and per-frame aliases remain for the
// unconverted passes. Only checked handles cross the RHI command boundary.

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
    u32 depth = 0;           // Nonzero selects GL_TEXTURE_3D; layers must then be 1.
    u32 layers = 1;          // > 1 => GL_TEXTURE_2D_ARRAY (e.g. the shadow atlas)
    u32 internal_format = 0; // raw GL internal format (e.g. GL_RGBA16F)
    u32 format = 0;          // raw GL pixel format for the (null) upload
    u32 type = 0;            // raw GL pixel type
    u32 min_filter = 0;      // raw GL enums; 0 = leave default
    u32 mag_filter = 0;
    u32 wrap_s = 0;
    u32 wrap_t = 0;
    u32 wrap_r = 0;
    bool depth_compare = false; // GL_COMPARE_REF_TO_TEXTURE (shadow atlas)
    bool has_border_color = false;
    float border_color[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    ResourceLifetime lifetime = ResourceLifetime::Persistent;
    // Descriptive metadata shared with the RHI-backed path.
    // load/store: what a frame does with the contents ("clear", "load", "dont_care").
    const char* load_op = "dont_care";
    const char* store_op = "store";
    const char* expected_layout = "color_attachment"; // or "depth_attachment", "sampled"
    const char* debug_label = nullptr;
};

// A registry-owned renderbuffer descriptor (e.g. the lighting
// FBO's GL_DEPTH_COMPONENT24 depth attachment). Renderbuffers are non-samplable
// GPU storage attached via glFramebufferRenderbuffer.
struct RenderbufferDesc {
    u32 width = 0;
    u32 height = 0;
    u32 internal_format = 0; // raw GL internal format (e.g. GL_DEPTH_COMPONENT24)
    const char* expected_layout = "depth_attachment";
    const char* debug_label = nullptr;
};

struct FboAttachment {
    u32 attachment_point = 0; // raw GL enum (GL_COLOR_ATTACHMENT0 + i / GL_DEPTH_ATTACHMENT /...)
    std::string texture_name; // an OWNED texture OR renderbuffer name in this registry
                              // (attach_fbo resolves textures first, then renderbuffers)
};

struct FboDesc {
    std::vector<FboAttachment> attachments;
    std::vector<u32>
        draw_buffers;      // explicit glDrawBuffers order; empty + !no_color = single COLOR0
    bool no_color = false; // depth-only FBO (glDrawBuffer(GL_NONE)), e.g. the shadow atlas
    const char* debug_label = nullptr;
};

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

    template<Rhi::ResourceKind K>
    struct LegacyBinding : Rhi::Handle<K> {
        u32 id;
    };

    template<Rhi::ResourceKind K>
    LegacyBinding<K> legacy_binding(Rhi::Handle<K> handle) const {
        const auto* slot = m_table->find(handle);
        if (slot == nullptr)
            slot = m_imports->find(handle);
        return {handle, slot == nullptr ? 0u : slot->object};
    }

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
    };
    // Logical storage estimates exclude driver overhead. Unknown formats and
    // arithmetic overflow saturate to SIZE_MAX instead of undercounting.
    static std::size_t texture_allocation_bytes(const TextureDesc& desc, u32 mip_levels = 1);
    // External owners retain GL lifetime. Tracked handles/counters must remain
    // alive at stable addresses during ledger queries. Zero means released.
    void track_texture_allocation(std::string_view name,
                                  const u32& gl_id,
                                  const TextureDesc& desc,
                                  u32 mip_levels = 1);
    void track_buffer_allocation(std::string_view name, const u32& gl_id, std::size_t bytes);
    void track_backing_allocation(std::string_view name, const std::size_t& bytes);
    void record_buffer_allocation(u32 gl_id, std::size_t bytes);
    void forget_buffer_allocation(u32 gl_id);
    std::size_t allocated_bytes() const;
    // Render-thread diagnostic snapshot; adopted aliases never add storage.
    // Owned targets follow successful storage allocation, including History and replay.
    std::vector<AllocationRecord> allocation_ledger() const;
    struct TargetExtent {
        std::string_view name;
        u32 width;
        u32 height;
    };
    // Render-thread transaction, bounded to 32 attachments. All referencing FBOs
    // must be wholly contained in this group. Failure retains every old object;
    // success publishes complete replacements before retiring the old storage.
    // Callers refresh cached handles immediately, before issuing any draw.
    bool replace_targets(std::span<const TargetExtent> extents);
    // --- Owned path ----------------------------------------------------------
    // Allocate a registry-OWNED texture / FBO from a full-fidelity descriptor.
    // Returns an invalid handle on GL failure or name collision with an
    // existing owned entry. Requires a current GL context.
    Rhi::TextureHandle create_texture(std::string_view name, const TextureDesc& desc);
    Rhi::DepthHandle create_renderbuffer(std::string_view name, const RenderbufferDesc& desc);
    Rhi::TargetHandle create_fbo(std::string_view name, const FboDesc& desc);
    // Keep native bindings available while the GL callers move to Resources.
    auto create_texture(const char* name, const TextureDesc& desc) {
        return legacy_binding(create_texture(std::string_view(name), desc));
    }
    auto create_renderbuffer(const char* name, const RenderbufferDesc& desc) {
        return legacy_binding(create_renderbuffer(std::string_view(name), desc));
    }
    auto create_fbo(const char* name, const FboDesc& desc) {
        return legacy_binding(create_fbo(std::string_view(name), desc));
    }
    auto texture(const char* name) const {
        return legacy_binding(texture(std::string_view(name)));
    }
    auto fbo(const char* name) const {
        return legacy_binding(fbo(std::string_view(name)));
    }
    auto renderbuffer(const char* name) const {
        return legacy_binding(renderbuffer(std::string_view(name)));
    }
    TextureHandle adopt_texture(std::string_view name, u32 object) {
        m_imports->borrow<Rhi::ResourceKind::Texture>(name, object);
        return Rendering::adopt_texture(object);
    }
    FboHandle adopt_fbo(std::string_view name, u32 object) {
        m_imports->borrow<Rhi::ResourceKind::Target>(name, object);
        return Rendering::adopt_fbo(object);
    }

    // Delete + recreate the named owned texture's storage at the new size
    // (same desc otherwise) and re-attach every owned FBO that references it.
    // Contents are NOT preserved (matches the pre-registry resize behavior).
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

    bool attach_fbo(OwnedFbo& fbo_entry); // (re)binds attachments per desc

    struct TrackedAllocation {
        AllocationKind kind;
        const u32* gl_id;
        const std::size_t* backing_bytes;
        std::size_t bytes;
        std::size_t current_bytes() const {
            return backing_bytes ? *backing_bytes : (gl_id && *gl_id ? bytes : 0);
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
};

} // namespace Luminumbra::Rendering
