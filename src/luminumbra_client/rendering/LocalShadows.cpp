#include "rendering/LocalShadows.h"

#include <algorithm>
#include <glm/ext/matrix_clip_space.hpp>
#include <glm/ext/matrix_transform.hpp>
#include <glm/geometric.hpp>
#include <glm/trigonometric.hpp>
#include <vector>

namespace Luminumbra::Rendering {

std::array<glm::mat4, 6> LocalShadowFaces(const glm::vec3& light, float radius) {
    struct Face {
        glm::vec3 forward, up;
    };
    constexpr std::array<Face, 6> faces{{{{1, 0, 0}, {0, 1, 0}},
                                         {{-1, 0, 0}, {0, 1, 0}},
                                         {{0, 1, 0}, {0, 0, 1}},
                                         {{0, -1, 0}, {0, 0, 1}},
                                         {{0, 0, 1}, {0, 1, 0}},
                                         {{0, 0, -1}, {0, 1, 0}}}};
    const auto lens = glm::perspectiveRH_NO(
        glm::radians(90.0f), 1.0f, kLocalShadowNearM, std::max(radius, 2 * kLocalShadowNearM));
    std::array<glm::mat4, 6> views;
    std::ranges::transform(faces, views.begin(), [&](const Face& face) {
        return lens * glm::lookAtRH(light, light + face.forward, face.up);
    });
    return views;
}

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
