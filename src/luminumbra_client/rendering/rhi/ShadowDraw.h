#pragma once

#include "../DrawHistory.h"
#include "../ShadowMap.h"
#include "RasterState.h"

#include <array>
#include <memory>
#include <span>

namespace Luminumbra::Rendering {
class RenderResourceRegistry;
struct GlassPaneItem;
struct ShadowPassInput;

namespace Rhi {

bool init_shadow_map(RenderResourceRegistry&, ShadowMap&);
bool set_shadow_resolution(RenderResourceRegistry&, ShadowMap&, u32 resolution);
void destroy_shadow_map(RenderResourceRegistry&, ShadowMap&);
TextureHandle create_shadow_background(RenderResourceRegistry&, u32 resolution, u32 layers);
// Use the captured pane generation or import a direct host's six-vertex quad.
GeometryHandle shadow_quad(RenderResourceRegistry&, const ShadowPassInput&);

struct ShadowDraw;
struct LocalShadowDraw;
namespace Gl {
bool draw_shadow(const ShadowDraw&);
bool draw_local_shadow(const LocalShadowDraw&);
} // namespace Gl

// Locations stay private to the adapter and retire with the pass.
class ShadowParameters {
public:
    ShadowParameters();
    ~ShadowParameters();

private:
    friend bool Gl::draw_shadow(const ShadowDraw&);
    friend bool Gl::draw_local_shadow(const LocalShadowDraw&);
    struct Storage;
    std::unique_ptr<Storage> storage_;
};

// Synchronous, non-owning callbacks. Terrain still owns culling and counts.
// The caster callback continues to borrow the pass's Shader until 7G3.
class ShadowSubmit {
public:
    template<class F>
    explicit ShadowSubmit(const F& draw)
        : data_(&draw)
        , submit_([](const void* data, int i) { (*static_cast<const F*>(data))(i); }) {}
    void operator()(int i) const {
        submit_(data_, i);
    }

private:
    const void* data_;
    void (*submit_)(const void*, int);
};

// Clear starts a scheduled terrain draw. An overlay instead keeps the depth,
// saves it before the first overlay, or restores it to erase the last overlay.
enum class ShadowLoad {
    Clear,
    Keep,
    Save,
    Restore
};

struct ShadowLayer {
    bool depth = false;
    bool caster = false;
    bool tint = false;
    ShadowLoad load = ShadowLoad::Clear;
};

// What the depth of every kind of shadow needs. Layer i uses matrix i, whose depth lies
// between -1 and 1.
struct ShadowLayers {
    u32 resolution;
    RasterState caller;
    ProgramHandle terrain{}, caster{};
    std::span<const glm::mat4> matrices;
    std::span<const ShadowLayer> layers;
    ShadowSubmit submit_terrain, submit_caster;
    TextureHandle background{};

    bool valid_loads(const RenderResourceRegistry& registry) const;
};

struct ShadowDraw {
    // Only the tint panes draw directly. Terrain and caster callbacks carry their own tags.
    static constexpr HistoryClass history_class = HistoryClass::Transparent;

    const RenderResourceRegistry& resources;
    ShadowTargets targets;
    u32 resolution;
    RasterState caller;
    ProgramHandle terrain{}, caster{}, tint{};
    ShadowParameters& parameters;
    std::span<const glm::mat4> matrices;
    std::array<ShadowLayer, ShadowMap::CASCADE_COUNT> layers;
    ShadowSubmit submit_terrain, submit_caster;
    GeometryHandle quad{};
    std::span<const GlassPaneItem> panes{};
    TextureHandle background{};

    ShadowLayers depth_layers() const {
        return {resolution,
                caller,
                terrain,
                caster,
                matrices,
                layers,
                submit_terrain,
                submit_caster,
                background};
    }
};

// The six views of a light that shines in every direction.
inline constexpr std::size_t kLocalShadowFaces = 6;
struct LocalShadowTargets {
    TextureHandle depth;
    TargetHandle target;
};
// Null if either image cannot be made. The caller owns both until it destroys them.
LocalShadowTargets create_local_shadow(RenderResourceRegistry&, u32 resolution);
void destroy_local_shadow(RenderResourceRegistry&, LocalShadowTargets&);

struct LocalShadowDraw {
    // Like ShadowDraw, its callbacks carry their own tags.
    static constexpr HistoryClass history_class = HistoryClass::Transparent;

    const RenderResourceRegistry& resources;
    LocalShadowTargets targets;
    ShadowParameters& parameters;
    ShadowLayers faces;
};

} // namespace Rhi
} // namespace Luminumbra::Rendering
