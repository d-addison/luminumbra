#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <glm/glm.hpp>
#include <limits>
#include <luminumbra/rendering/StaticScene.h>
#include <memory>
#include <utility>
#include <vector>

namespace Luminumbra::Rendering {

// Authored draws that share one mesh and material, for one instanced sun-shadow draw.
struct StaticCasterGroup {
    std::shared_ptr<const StaticMesh> mesh;
    std::shared_ptr<const StaticMaterial> material;
    bool reversed = false; // A mirrored placement turns its faces around.
    std::uint8_t lod_level = 0;
    std::vector<glm::mat4> models;
};

struct StaticCasterBudget {
    float distance = 0; // Horizontal metres from the camera to the nearest side.
    std::size_t instances = 0, groups = 0;
};

// The nearest opaque and cutout draws, in distance order. Selection stops at the first
// draw over the budget, so a far draw never replaces a nearer one. Glass tints light in
// its own pass and casts no solid shadow.
inline std::vector<StaticCasterGroup> SelectStaticCasters(const StaticDrawSnapshot& snapshot,
                                                          const glm::vec3& camera,
                                                          const StaticCasterBudget& budget) {
    std::vector<std::pair<double, std::size_t>> nearest;
    const double reach = static_cast<double>(budget.distance) * budget.distance;
    for (std::size_t i = 0; i < snapshot.draws.size(); ++i) {
        const auto& draw = snapshot.draws[i];
        if (!draw.mesh || !draw.material || draw.material->alpha_mode == StaticAlphaMode::Blend ||
            draw.mesh->indices.size() >
                static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max()))
            continue;
        const auto& bounds = draw.world_bounds;
        const auto gap = [&](std::size_t axis, double eye) {
            return std::max({bounds.minimum[axis] - eye, eye - bounds.maximum[axis], 0.0});
        };
        const double x = gap(0, camera.x), z = gap(2, camera.z);
        const double distance = x * x + z * z;
        if (distance <= reach)
            nearest.emplace_back(distance, i);
    }
    std::ranges::sort(nearest);
    std::vector<StaticCasterGroup> groups;
    std::size_t selected = 0;
    for (const auto& [distance, index] : nearest) {
        if (selected == budget.instances)
            break;
        const auto& draw = snapshot.draws[index];
        auto group = std::ranges::find_if(groups, [&](const StaticCasterGroup& item) {
            return item.mesh == draw.mesh && item.material == draw.material &&
                   item.reversed == draw.reverse_front_face;
        });
        if (group == groups.end()) {
            if (groups.size() == budget.groups)
                break;
            groups.push_back(
                {draw.mesh, draw.material, draw.reverse_front_face, draw.lod_level, {}});
            group = std::prev(groups.end());
        }
        glm::mat4 model;
        for (int i = 0; i < 16; ++i)
            model[i / 4][i % 4] = static_cast<float>(draw.model[static_cast<std::size_t>(i)]);
        group->models.push_back(model);
        ++selected;
    }
    return groups;
}

} // namespace Luminumbra::Rendering
