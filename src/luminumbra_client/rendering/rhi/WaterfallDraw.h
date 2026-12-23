#pragma once

#include "GraphicsDevice.h"

#include <array>
#include <memory>

namespace Luminumbra::Rendering {
class Shader;
namespace Rhi {

// A generation is published only when every page is ready. Until then a
// cancellation releases the pending pages without exposing a partial batch.
struct WaterfallStorage;
class WaterfallGeometry {
public:
    static constexpr std::size_t kFloatsPerSite = 12 * 6;
    static constexpr std::size_t kSitesPerPage = (64 * 1024) / (kFloatsPerSite * sizeof(float));

    WaterfallGeometry();
    ~WaterfallGeometry();
    WaterfallGeometry(const WaterfallGeometry&) = delete;
    WaterfallGeometry& operator=(const WaterfallGeometry&) = delete;
    void reset();
    void begin(std::size_t sites);
    void append(std::span<const float> page);
    void update(std::size_t site, std::span<const float, kFloatsPerSite> vertices);
    GeometryHandle handle() const {
        return handle_;
    }

private:
    std::unique_ptr<WaterfallStorage> pending_;
    GeometryHandle handle_;
};

struct WaterfallUniforms {
    float live_factor = 0.0f;
    float crest_y = 0.0f;
    float foot_y = 0.0f;
    Vec4 frame{0.0f};  // crest XZ and flow XZ
    Vec3 extent{0.0f}; // half width, run and pool half size
};

struct WaterfallSheet {
    std::size_t index;
    WaterfallUniforms uniforms;
};

struct WaterfallBindings {
    ProgramHandle program;
    std::array<int, 5> locations{};
};

struct WaterfallDraw {
    static constexpr HistoryClass history_class = HistoryClass::Water;

    const RenderResourceRegistry& resources;
    TargetHandle target;
    bool window;
    Extent extent;
    ProgramHandle program;
    WaterfallBindings& bindings;
    GeometryHandle geometry;
    std::span<const WaterfallSheet> sheets;
    std::span<unsigned char> submitted;
    ParameterWriter write;
    Shader* diagnostic_source;
};
} // namespace Rhi
} // namespace Luminumbra::Rendering
