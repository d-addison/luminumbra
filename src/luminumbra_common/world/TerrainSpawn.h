#pragma once

#include "../body/RockSolids.h"
#include "../systems/SHIELD_WorldSystem.h"
#include "LandmarkStart.h"
#include "TerrainCollision.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <functional>
#include <optional>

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

// Whether a standing body with these feet and this half width overlaps a rock or a trunk. It tests
// the boxes that stop the body controller, and the round shapes that they stand for.
inline bool
RockBlocks(const Systems::SHIELD_WorldSystem& world, const Vec3& feet, float half_width) {
    constexpr float kHeight = 1.8f;
    constexpr float kSkin = 0.05f; // A body may stand on a rock.
    const int column_x = static_cast<int>(std::floor(feet.x / static_cast<float>(CHUNK_SIZE_X)));
    const int column_z = static_cast<int>(std::floor(feet.z / static_cast<float>(CHUNK_SIZE_Z)));
    const auto overlaps = [&](const ::luminumbra::body::ColumnRocks& rocks, float x, float z) {
        return std::ranges::any_of(rocks.poses, [&](const ::luminumbra::body::RockPose& pose) {
            const float dx = x - pose.origin.x;
            const float dz = z - pose.origin.z;
            const float c = std::cos(pose.yaw);
            const float s = std::sin(pose.yaw);
            const float part_x = c * dx - s * dz;
            const float part_z = s * dx + c * dz;
            return std::ranges::any_of((*rocks.shapes)[pose.shape].solids, [&](const auto& solid) {
                using Kind = ::luminumbra::body::RockSolid::Kind;
                const auto box = ::luminumbra::body::BoxOf(solid, pose);
                const Vec3 center = box.center;
                const Vec3 extent = box.half_extents;
                const float middle = pose.origin.y + center.y;
                if (feet.y + kSkin >= middle + extent.y || feet.y + kHeight <= middle - extent.y)
                    return false;
                const float away_x = std::abs(part_x - center.x);
                const float away_z = std::abs(part_z - center.z);
                const bool round = solid.kind == Kind::Sphere || solid.kind == Kind::Capsule;
                return (away_x < extent.x + half_width && away_z < extent.z + half_width) ||
                       (round &&
                        std::hypot(away_x, away_z) < solid.radius * pose.scale + half_width);
            });
        });
    };
    for (int z = column_z - 1; z <= column_z + 1; ++z) {
        for (int x = column_x - 1; x <= column_x + 1; ++x) {
            const auto rocks = world.collision_rocks(x, z);
            if (rocks && overlaps(*rocks,
                                  feet.x - static_cast<float>(x * CHUNK_SIZE_X),
                                  feet.z - static_cast<float>(z * CHUNK_SIZE_Z)))
                return true;
        }
    }
    return false;
}

// Where a player whose feet would be inside a rock or a trunk stands instead: the first free, dry
// and walkable ground around it, in a fixed order. Empty when nothing is in the way, and always in
// a world without solids. Host and clients hold the same rocks, so they agree on the place.
inline std::optional<Vec3> GroundClearOfRocks(const Systems::SHIELD_WorldSystem& world,
                                              const Vec3& feet) {
    constexpr int kReach = 32;
    if (!world.has_collision_rocks() || !std::isfinite(feet.y) ||
        !Systems::SHIELD_WorldSystem::ValidWaterPosition(feet.x, feet.z) ||
        !RockBlocks(world, feet, 0.3f))
        return std::nullopt;
    std::optional<Vec3> dry_or_not;
    for (int r = 1; r <= kReach; ++r) {
        for (int j = -r; j <= r; ++j) {
            for (int i = -r; i <= r; ++i) {
                if (std::max(std::abs(i), std::abs(j)) != r)
                    continue;
                Vec3 ground{feet.x + static_cast<float>(i), 0, feet.z + static_cast<float>(j)};
                ground.y = world.GetTerrainHeightAt(ground.x, ground.z);
                // Spawns drop a player from a little above the ground.
                if (RockBlocks(world, ground, 0.6f) ||
                    RockBlocks(world, ground + Vec3(0, 0.3f, 0), 0.6f))
                    continue;
                if (ViableSpawn(world, ground.x, ground.z))
                    return ground;
                if (!dry_or_not)
                    dry_or_not = ground;
            }
        }
    }
    return dry_or_not;
}

// The nearest place for an animal that does not start inside a rock or a trunk, and that
// `occupied` (when given) does not call taken, such as by a resident. Whole metres are tried
// in a fixed order, so that every peer picks the same one. Null when nothing is near.
inline std::optional<Vec3>
AnimalGroundClearOfSolids(const Systems::SHIELD_WorldSystem& world,
                          const Vec3& feet,
                          const std::function<bool(const Vec3&)>& occupied = {}) {
    constexpr int kReach = 6;
    constexpr float kHalfWidth = 0.9f; // of the creature capsule
    const bool in_rock = world.has_collision_rocks() && RockBlocks(world, feet, kHalfWidth);
    if (!in_rock && !(occupied && occupied(feet)))
        return feet;
    for (int r = 1; r <= kReach; ++r) {
        for (int j = -r; j <= r; ++j) {
            for (int i = -r; i <= r; ++i) {
                if (std::max(std::abs(i), std::abs(j)) != r)
                    continue;
                Vec3 place{feet.x + static_cast<float>(i), 0, feet.z + static_cast<float>(j)};
                // A flying animal keeps its height.
                place.y = std::max(feet.y, world.GetTerrainHeightAt(place.x, place.z));
                if (ViableSpawn(world, place.x, place.z) &&
                    !(world.has_collision_rocks() && RockBlocks(world, place, kHalfWidth)) &&
                    !(occupied && occupied(place)))
                    return place;
            }
        }
    }
    return std::nullopt;
}

// Where a distant animal becomes a full one. A place a resident holds is never given. An
// animal boxed in by rock with nothing free near keeps its place, as before residents existed,
// so it still promotes. Null only when `occupied` holds its place and nothing free is near,
// so that it asks again later.
inline std::optional<Vec3>
AnimalPlaceOnPromotion(const Systems::SHIELD_WorldSystem& world,
                       const Vec3& feet,
                       const std::function<bool(const Vec3&)>& occupied = {}) {
    if (const auto clear = AnimalGroundClearOfSolids(world, feet, occupied))
        return clear;
    if (occupied && occupied(feet))
        return std::nullopt;
    return feet;
}

// The ring search every preset without a start rule uses. Keep old world coordinates, including the
// legacy missing-spawn fallback.
inline Vec3 LegacyTerrainSpawn(const Systems::SHIELD_WorldSystem& world) {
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

// Where the player begins. A preset that opts in (generation_params.start) gets the landmark-aware
// start of LandmarkStart.h, computed once per world; every other preset gets LegacyTerrainSpawn,
// bit for bit. A saved world keeps the start it recorded; this is read only at creation and by the
// site rules that keep ground around the start clear.
inline Vec3 TerrainSpawn(const Systems::SHIELD_WorldSystem& world) {
    if (world.get_params().start.enabled &&
        world.get_params().surface_sampling_revision >= Systems::kClimateTerrainRevision)
        return ChooseStart(world).position;
    return LegacyTerrainSpawn(world);
}

} // namespace Luminumbra::World
