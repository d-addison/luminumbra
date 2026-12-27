#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <glm/glm.hpp>
#include <iterator>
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

struct StaticCasterScratch {
    std::vector<std::pair<double, std::size_t>> nearest;
    std::vector<std::vector<glm::mat4>> model_pool;
    std::size_t equipment_groups = 0;
    std::size_t candidate_visits = 0;
};

// Reclaims existing per-group model buffers into `scratch` without shrinking capacity.
inline void RecycleStaticCasters(std::vector<StaticCasterGroup>& groups,
                                 StaticCasterScratch& scratch,
                                 std::size_t pool_cap = 256) {
    for (auto& group : groups) {
        group.models.clear();
        if (scratch.model_pool.size() < pool_cap)
            scratch.model_pool.push_back(std::move(group.models));
    }
    groups.clear();
    scratch.nearest.clear();
    scratch.equipment_groups = 0;
    scratch.candidate_visits = 0;
}

inline double StaticCasterDistanceSquared(const StaticDraw& draw, const glm::vec3& camera) {
    if (!draw.cast_shadow || !draw.mesh || !draw.material ||
        draw.material->alpha_mode == StaticAlphaMode::Blend ||
        draw.mesh->indices.size() >
            static_cast<std::size_t>((std::numeric_limits<std::int32_t>::max)()))
        return std::numeric_limits<double>::infinity();
    const auto& bounds = draw.world_bounds;
    const auto gap = [&](std::size_t axis, double eye) {
        return (std::max)({bounds.minimum[axis] - eye, eye - bounds.maximum[axis], 0.0});
    };
    const double x = gap(0, camera.x), z = gap(2, camera.z);
    return x * x + z * z;
}

// Give nearby equipment first claim on the reserved slots, then fill the remaining
// budget with the nearest solid world placements. Glass casts no solid shadow.
inline void SelectStaticCasters(const StaticDrawSnapshot& snapshot,
                                const glm::vec3& camera,
                                const StaticCasterBudget& budget,
                                StaticCasterScratch& scratch,
                                std::vector<StaticCasterGroup>& groups) {
    RecycleStaticCasters(groups, scratch, (std::max)(budget.groups, std::size_t{256}));
    if (budget.instances == 0 || budget.groups == 0)
        return;
    const double reach = static_cast<double>(budget.distance) * budget.distance;
    std::size_t remaining = budget.instances;
    const auto select = [&](std::size_t begin, std::size_t end) {
        scratch.nearest.clear();
        for (auto i = begin; i < end; ++i) {
            ++scratch.candidate_visits;
            const double distance = StaticCasterDistanceSquared(snapshot.draws[i], camera);
            if (distance <= reach)
                scratch.nearest.emplace_back(distance, i);
        }
        const auto count = (std::min)(remaining, scratch.nearest.size());
        std::ranges::partial_sort(scratch.nearest, scratch.nearest.begin() + count);
        for (std::size_t candidate = 0; candidate < count; ++candidate) {
            const auto& draw = snapshot.draws[scratch.nearest[candidate].second];
            auto group = std::ranges::find_if(groups, [&](const StaticCasterGroup& item) {
                return item.mesh == draw.mesh && item.material == draw.material &&
                       item.reversed == draw.reverse_front_face;
            });
            if (group == groups.end()) {
                if (groups.size() == budget.groups)
                    return;
                std::vector<glm::mat4> models;
                if (!scratch.model_pool.empty()) {
                    models = std::move(scratch.model_pool.back());
                    scratch.model_pool.pop_back();
                }
                groups.push_back({draw.mesh,
                                  draw.material,
                                  draw.reverse_front_face,
                                  draw.lod_level,
                                  std::move(models)});
                group = std::prev(groups.end());
            }
            glm::mat4 model;
            for (int i = 0; i < 16; ++i)
                model[i / 4][i % 4] = static_cast<float>(draw.model[static_cast<std::size_t>(i)]);
            group->models.push_back(model);
            --remaining;
        }
    };

    const auto size = snapshot.draws.size();
    const auto first = size - (std::min)(snapshot.equipment_count, size);
    if (first < size) {
        select(first, size);
        scratch.equipment_groups = groups.size();
    }
    if (remaining && groups.size() < budget.groups && first)
        select(0, first);
}

// Convenience wrapper returning a fresh vector of groups.
inline std::vector<StaticCasterGroup> SelectStaticCasters(const StaticDrawSnapshot& snapshot,
                                                          const glm::vec3& camera,
                                                          const StaticCasterBudget& budget) {
    StaticCasterScratch scratch;
    std::vector<StaticCasterGroup> groups;
    SelectStaticCasters(snapshot, camera, budget, scratch, groups);
    return groups;
}

} // namespace Luminumbra::Rendering
