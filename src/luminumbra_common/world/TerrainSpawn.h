#pragma once

#include "../systems/SHIELD_WorldSystem.h"
#include "TerrainCollision.h"

#include <cmath>

namespace Luminumbra::World {

// Both creation and headless qualification use the same metre-scale footprint.
// Check the four adjoining faces, including sharp crests a central difference misses.
inline float TerrainSlopeDegrees(float h, float left, float right, float back, float front) {
    const float dx = std::max(std::abs(h - left), std::abs(h - right));
    const float dz = std::max(std::abs(h - back), std::abs(h - front));
    return glm::degrees(std::atan(std::sqrt(dx * dx + dz * dz)));
}

inline bool ViableSpawn(const Systems::SHIELD_WorldSystem& world, float x, float z) {
    for (int dz = -2; dz <= 2; ++dz) {
        for (int dx = -2; dx <= 2; ++dx) {
            const float a = x + static_cast<float>(dx), b = z + static_cast<float>(dz);
            const float h = world.GetTerrainHeightAt(a, b);
            if (!(h > world.WaterLevelAt(a, b) + 0.25f) ||
                !(TerrainSlopeDegrees(h,
                                      world.GetTerrainHeightAt(a - 1, b),
                                      world.GetTerrainHeightAt(a + 1, b),
                                      world.GetTerrainHeightAt(a, b - 1),
                                      world.GetTerrainHeightAt(a, b + 1)) <=
                  kPlayerMaxSlopeDegrees) ||
                !(world.get_density_at({a, h - 0.5f, b}) < 0.0f))
                return false;
        }
    }
    return true;
}

inline Vec3 TerrainSpawn(const Systems::SHIELD_WorldSystem& world) {
    // Keep old world coordinates, including the legacy missing-spawn fallback.
    if (world.get_params().surface_sampling_revision >= Systems::kClimateTerrainRevision) {
        // Walk square rings in fixed order. Even ocean starts have a bounded search.
        for (int r = 0; r <= 64; ++r) {
            for (int j = -r; j <= r; ++j) {
                for (int i = -r; i <= r; ++i) {
                    if (std::max(std::abs(i), std::abs(j)) != r)
                        continue;
                    const float x = 8.0f + 16.0f * static_cast<float>(i);
                    const float z = 8.0f + 16.0f * static_cast<float>(j);
                    if (ViableSpawn(world, x, z))
                        return {x, world.GetTerrainHeightAt(x, z), z};
                }
            }
        }
    }
    return {8.0f, world.GetTerrainHeightAt(8.0f, 8.0f), 8.0f};
}

} // namespace Luminumbra::World
