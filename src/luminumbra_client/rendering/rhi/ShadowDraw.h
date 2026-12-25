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
// Use the captured pane generation or import a direct host's six-vertex quad.
GeometryHandle shadow_quad(RenderResourceRegistry&, const ShadowPassInput&);

struct ShadowDraw;
namespace Gl {
bool draw_shadow(const ShadowDraw&);
}

// Locations stay private to the adapter and retire with the pass.
class ShadowParameters {
public:
    ShadowParameters();
    ~ShadowParameters();

private:
    friend bool Gl::draw_shadow(const ShadowDraw&);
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

struct ShadowLayer {
    bool depth = false;
    bool caster = false;
    bool tint = false;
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
};

} // namespace Rhi
} // namespace Luminumbra::Rendering
