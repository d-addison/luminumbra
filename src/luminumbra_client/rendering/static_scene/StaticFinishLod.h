#pragma once

#include "../kit/SurfaceDetail.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <luminumbra/rendering/StaticScene.h>

namespace Luminumbra::Rendering {

struct StaticFinishLod {
    StaticFinishKind kind = StaticFinishKind::Legacy;
    float layer_scale = 1;
};

// Evaluate per submission, even for a cached snapshot. Distance to the nearest
// point keeps a large ruin detailed when the camera is close to just one wall.
[[nodiscard]] inline StaticFinishLod SelectStaticFinish(const StaticDraw& draw,
                                                        const std::array<float, 3>& eye) {
    if (!draw.material)
        return {};
    const auto kind = draw.material->finish.kind;
    if (kind != StaticFinishKind::Brushed && kind != StaticFinishKind::Pearl)
        return {kind, 1};
    const auto& bounds = draw.world_bounds;
    double squared = 0;
    for (std::size_t axis = 0; axis < eye.size(); ++axis) {
        const double delta = std::max(
            {0.0, bounds.minimum.at(axis) - eye.at(axis), eye.at(axis) - bounds.maximum.at(axis)});
        squared += delta * delta;
    }
    using namespace SurfaceStateModel;
    const SurfaceView view{
        static_cast<float>(std::sqrt(squared)), draw.lod_level, draw.merged_proxy};
    const float scale = Fade(view, kFinishEnd);
    if (scale > 0)
        return {kind, scale};
    // Both base models keep authored roughness, metalness and F0.
    return {kind == StaticFinishKind::Brushed ? StaticFinishKind::Polished
                                              : StaticFinishKind::Glossy,
            0};
}

} // namespace Luminumbra::Rendering
