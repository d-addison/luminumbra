#pragma once

#include "GraphicsDevice.h"
#include "StaticDraw.h"
#include "luminumbra_common/authoring/StaticMeshFormat.h"

#include <array>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace Luminumbra::Rendering {
struct GlassPaneItem;
struct RenderContext;
class Shader;

namespace Rhi {

// Direct hosts can still lend a native pane. Never replace a captured generation.
struct GlassInputs {
    FullscreenInputs shared;
    GeometryHandle pane;
    TextureHandle motion{};
};
GlassInputs glass_inputs(const RenderContext&,
                         RenderResourceRegistry&,
                         u32 legacy_pane,
                         GeometryHandle pane = {});

// One generation covers both colors and the framebuffer sharing lighting depth.
// A failed private allocation stays disabled until the next target rebuild.
struct GlassStorage;
class GlassTargets {
public:
    GlassTargets();
    ~GlassTargets();
    GlassTargets(const GlassTargets&) = delete;
    GlassTargets& operator=(const GlassTargets&) = delete;

    void offer(u32 donor) {
        offer_ = donor;
    }
    bool create(RenderResourceRegistry&, const LitScene&, Extent);
    void reset();
    bool attempted() const {
        return handle_ || incomplete_;
    }
    bool borrowed() const;
    TargetHandle handle() const {
        return handle_;
    }

private:
    TargetHandle handle_;
    u32 offer_ = 0;
    std::unique_ptr<GlassStorage> incomplete_;
};

// The program handle includes its link generation. Keep this cache across
// target resizes, and use a call-local cache for a capture-owned variant.
struct GlassPaneBindings {
    ProgramHandle program;
    std::array<int, 4> locations{};
};

// The visible instance streams may be restored by replay before accumulation.
// Keep the selected transforms and material together until the next G-buffer pass.
struct RuntimeGlassBatch {
    static constexpr HistoryClass history_class = HistoryClass::Transparent;

    GeometryHandle geometry;
    u32 indices;
    Authoring::LMeshMaterial material;
    Authoring::LMeshGlass optics;
    std::vector<Mat4> models;
    std::string mesh_path;
    std::string generated_mesh;
    u32 lod;
    int fade = 0;
};

struct GlassMeshes {
    StaticGlass authored{};
    std::span<const RuntimeGlassBatch> runtime{};

    explicit operator bool() const {
        return authored || !runtime.empty();
    }
};

struct GlassAccum {
    static constexpr HistoryClass history_class = HistoryClass::Transparent;

    const RenderResourceRegistry& resources;
    TargetHandle targets;
    DepthHandle depth;
    TextureHandle opaque;
    GeometryHandle pane;
    Extent extent;
    ProgramHandle program;
    GlassPaneBindings& bindings;
    std::span<const GlassPaneItem> panes;
    const Mat4& view;
    const Mat4& projection;
    Vec3 camera;
    // Only a diagnostic capture needs the source paths for a variant.
    Shader* diagnostic_source = nullptr;
    GlassMeshes meshes{};
    TransparencyMasks transparency{};
    TextureHandle sampled_depth{};
    TextureHandle motion{};
    Mat4 previous_view_projection{1.0f};
    bool transforms_changed = false;
};

struct GlassResolve {
    static constexpr HistoryClass history_class = HistoryClass::Transparent;

    const RenderResourceRegistry& resources;
    TargetHandle targets;
    TargetHandle destination;
    GeometryHandle quad;
    Extent extent;
    ProgramHandle program;
    bool preserve_alpha = false;
    TransparencyMasks transparency{};
};
} // namespace Rhi
} // namespace Luminumbra::Rendering
