#include "rendering/LocalShadows.h"

#include <algorithm>
#include <glm/geometric.hpp>
#include <vector>

namespace Luminumbra::Rendering {

int LocalShadowChooser::Choose(std::span<const PointLight> lights,
                               const glm::vec3& camera,
                               const glm::vec3& forward) {
    std::vector<ShadowCandidateLight> candidates;
    for (const auto& light : lights) {
        if (light.casts_shadow &&
            glm::distance(light.position, camera) + light.radius <= kLocalShadowRangeM)
            candidates.push_back({.id = light.source_id,
                                  .position = light.position,
                                  .radius = light.radius,
                                  .intensity = light.intensity});
    }
    if (candidates.empty()) {
        Reset();
        return -1;
    }
    const auto selection = m_selector.select(camera, forward, candidates);
    if (selection.tiles.empty())
        return -1;
    const auto chosen = std::ranges::find_if(lights, [&](const auto& light) {
        return light.casts_shadow && light.source_id == selection.tiles.front().light_id;
    });
    return static_cast<int>(chosen - lights.begin());
}

} // namespace Luminumbra::Rendering
