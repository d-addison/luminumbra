#pragma once

#include "../../RenderResourceRegistry.h"
#include "../GraphicsDevice.h"
#include "LegacyResources.h"
#include "ResourceTable.h"

#include <array>
#include <cstddef>
#include <span>

namespace Luminumbra::Rendering::Rhi {
class SceneGeometry;
class TerrainPool;
} // namespace Luminumbra::Rendering::Rhi

namespace Luminumbra::Rendering::Rhi::Gl {

struct NativeTextureFormat {
    u32 storage;
    u32 pixels;
    u32 type;
};

NativeTextureFormat native_format(StorageFormat format);
u32 attachment_point(AttachmentAspect aspect);

// Scoped extra outputs on the lit scene. Keep the diagnostic ID routing intact.
class MaskOutputs {
public:
    static bool valid(const RenderResourceRegistry&, TransparencyMasks, Extent);
    MaskOutputs(const RenderResourceRegistry&, TransparencyMasks);
    ~MaskOutputs();
    MaskOutputs(const MaskOutputs&) = delete;
    MaskOutputs& operator=(const MaskOutputs&) = delete;

private:
    struct BlendState {
        bool enabled;
        int src, dst, src_alpha, dst_alpha;
    };
    std::array<BlendState, 2> blend_{};
    std::array<unsigned, 7> buffers_{};
    bool active_;
};

struct TextureBinding {
    u32 image = 0;
    u32 target = 0;
    unsigned unit = 0;
};
bool validate_stage(const SceneDraw&);
bool draw_scene(const SceneDraw&, std::span<const TextureBinding>);
bool draw_waterfalls(const WaterfallDraw&);
bool draw_particles(const ParticleDraw&, std::span<const TextureBinding>);
WaterResult
draw_water(const WaterDraw&, std::span<const TextureBinding>, std::span<const TextureBinding> = {});
bool color_attachment(u32 fbo, u32 index, Extent& extent, u32& texture);
enum class AttachmentFormat {
    RGBA8,
    RGBA32F
};
// Synchronous full-attachment readback for offline inspection tools. Restores
// the read framebuffer, read buffer and pack state.
bool read_attachment(u32 fbo,
                     u32 index,
                     u32 width,
                     u32 height,
                     AttachmentFormat format,
                     void* destination,
                     std::size_t bytes);
bool read_texture_rgba32f(u32 texture, std::span<float> destination);
FoliageResult draw_foliage(const FoliageDraw&);
bool draw_glass(const GlassAccum&);
bool resolve_glass(const GlassResolve&);

struct MeshNames {
    u32 vao, vbo, ebo;
    u32 wind = 0;
    u32 base = 0, emission = 0;
    u32 vertices = 0, indices = 0; // How many the geometry may use.
};
bool valid_static_mesh(MeshNames mesh, u32 indices);

// Native interop for context construction and remaining direct GL users.
// Imports are borrowed. Release them before the external owner recycles a name.
class Resources {
public:
    static TargetHandle inherited_target(RenderResourceRegistry&,
                                         const RenderResourceRegistry* pipeline);
    // Resolve at the point of use. Neither a mesh nor a pool block publishes native names.
    static u32 palette_history(const RenderResourceRegistry& registry) {
        return registry.m_palette_buffer;
    }
    static MeshNames mesh_names(GeometryHandle handle);
    static MeshNames terrain_names(const TerrainPool& pool, GeometryHandle handle);
    // Takes one validated color from a completed bake without reallocating it.
    static TextureHandle
    adopt_atlas_image(RenderResourceRegistry& registry, const char* key, u32& name, u32 side);
    static void destroy_tracked_texture(RenderResourceRegistry& registry, u32& id);
    // Complete an owned 2D image and account for the generated levels.
    static bool generate_mips(RenderResourceRegistry&, std::string_view key, TextureHandle);
    // Borrow an already validated upload until its owner replaces the contents.
    static SceneGeometry borrow_indexed(u32 vao, u32 vertices, u32 indices);
    // Takes over a mesh that another device made.
    static SceneGeometry adopt(GeometryHandle mesh);

    // A UI owner can retain many simultaneous, unnamed instances of the
    // same resource. Each borrow has its own lifetime, including on resize.
    template<ResourceKind K>
    static Handle<K> track(RenderResourceRegistry& registry, u32 object) {
        return registry.m_imports->insert<K>(object);
    }

    static TextureHandle import_texture(RenderResourceRegistry& registry,
                                        std::string_view name,
                                        u32 object,
                                        ViewDimension dimension = ViewDimension::Image2D) {
        return registry.m_imports->borrow<ResourceKind::Texture>(name, object, dimension);
    }
    static TargetHandle
    import_target(RenderResourceRegistry& registry, std::string_view name, u32 object) {
        return registry.m_imports->borrow<ResourceKind::Target>(name, object);
    }
    static DepthHandle
    import_depth(RenderResourceRegistry& registry, std::string_view name, u32 object) {
        return registry.m_imports->borrow<ResourceKind::DepthAttachment>(name, object);
    }
    static GeometryHandle
    import_geometry(RenderResourceRegistry& registry, std::string_view name, u32 object) {
        return registry.m_imports->borrow<ResourceKind::Geometry>(name, object);
    }

    // Reuse the same slot and native storage without keeping prior draws live.
    static void renew_geometry(RenderResourceRegistry& registry, GeometryHandle& handle) {
        if (const auto* slot = registry.m_imports->find(handle))
            registry.m_imports->replace(handle, slot->object);
    }

    static GeometryHandle imported_geometry(const RenderResourceRegistry& registry,
                                            std::string_view name) {
        return registry.m_imports->imported<ResourceKind::Geometry>(name);
    }

    static FullscreenInputs fullscreen_inputs(RenderResourceRegistry& registry, u32 quad) {
        return {registry.lit_scene(),
                registry.texture("gbuffer_depth"),
                import_geometry(registry, "screen_quad", quad)};
    }

    static u32 texture_name(const RenderResourceRegistry& registry, std::string_view key) {
        return name(registry, registry.texture(key));
    }
    static u32 target_name(const RenderResourceRegistry& registry, std::string_view key) {
        return name(registry, registry.fbo(key));
    }
    static u32 depth_name(const RenderResourceRegistry& registry, std::string_view key) {
        return name(registry, registry.renderbuffer(key));
    }

    template<ResourceKind K>
    static u32 name(const RenderResourceRegistry* registry, Handle<K> handle) {
        return registry ? name(*registry, handle) : 0;
    }

    static u32 sampled_name(const RenderResourceRegistry& registry,
                            TextureHandle handle,
                            ViewDimension dimension) {
        auto* slot = registry.m_table->find(handle);
        if (!slot)
            slot = registry.m_imports->find(handle);
        return slot && slot->dimension == dimension ? slot->object : 0;
    }
    template<ResourceKind K>
    static u32 name(const RenderResourceRegistry& registry, Handle<K> handle) {
        auto* slot = registry.m_table->find(handle);
        if (!slot)
            slot = registry.m_imports->find(handle);
        return slot ? slot->object : 0;
    }
};

} // namespace Luminumbra::Rendering::Rhi::Gl
