#pragma once

#include "luminumbra_common/systems/SHIELD_WorldSystem.h"

#include <algorithm>
#include <cstdint>
#include <optional>

namespace Luminumbra::Rendering {

// Water is stored at cell centres. On a slope, subtracting the terrain height at
// the requested point from the cell surface can report water in a dry cell.
struct LiveWaterCell {
    std::int32_t depth_mm;
    float surface_y;
};

// Owner-thread observation of the same resident column used by the water mesh.
// Missing grids remain unknown, distinct from a measured depth of zero.
inline std::optional<LiveWaterCell> LiveWaterCellAt(const Systems::SHIELD_WorldSystem& world,
                                                    const glm::vec3& point) {
    if (!world.debug_water_grid_at(point.x, point.z))
        return std::nullopt;
    const auto coords = Systems::SHIELD_WorldSystem::world_to_chunk_coords({point.x, 0, point.z});
    const auto chunk = world.find_streamed_chunk(coords);
    const int res = chunk->current_water_resolution.load();
    const auto cell = [res](float position, int column, int extent) {
        const float local = position - static_cast<float>(column * extent);
        return std::clamp(
            static_cast<int>(local * static_cast<float>(res) / static_cast<float>(extent)),
            0,
            res - 1);
    };
    const int x = cell(point.x, coords.x, CHUNK_SIZE_X);
    const int z = cell(point.z, coords.z, CHUNK_SIZE_Z);
    const auto index = static_cast<std::size_t>(z * res + x);
    return LiveWaterCell{chunk->water_depth_mm[index], chunk->water_level_data[index]};
}

} // namespace Luminumbra::Rendering
