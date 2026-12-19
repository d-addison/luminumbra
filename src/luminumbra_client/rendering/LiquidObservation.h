#pragma once

#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/Chunk.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <optional>
#include <stdexcept>

namespace Luminumbra::Rendering::Liquid {

enum class Source {
    Sea,
    Lake,
    River,
    Resident
};
struct Cell {
    int x, z;
    auto operator<=>(const Cell&) const = default;
};
struct Column {
    Source source;
    std::uint64_t identity;
    std::int64_t bed, level;
    glm::vec2 flow{};
    bool operator==(const Column&) const = default;
    std::int64_t depth() const {
        return std::max<std::int64_t>(0, level - bed);
    }
    bool immersed(std::int64_t y) const {
        return y >= bed && y < level - 50;
    }
};
using Grid = std::map<Cell, Column>;
using WorldSampler = Systems::SHIELD_WorldSystem;

inline std::int64_t Millimetres(float m) {
    if (!std::isfinite(m) || std::abs(m) > 1e7f)
        throw std::invalid_argument("invalid liquid elevation");
    return std::llround(1000. * m);
}

// Owner-thread copy. Never generate a simulation column to answer a render
// query, and never fall back to sea level when the resident depth is zero.
inline Column Observe(const WorldSampler& world, float x, float z, std::uint64_t identity) {
    const auto coords = WorldSampler::world_to_chunk_coords({x, 0, z});
    auto owner = world.find_streamed_chunk(coords);
    // A deep bed may have no resident slab at Y zero. The terrain slab
    // gives us access to the same resident column selector as the mesh.
    std::optional<float> sampledBed;
    if (!owner) {
        sampledBed.emplace(world.GetTerrainHeightAt(x, z));
        const auto slab = WorldSampler::world_to_chunk_coords({x, *sampledBed, z});
        if (slab.y != 0)
            owner = world.find_streamed_chunk(slab);
    }
    if (owner && owner->get_state() != ChunkState::Loading) {
        const auto& grid = world.column_water_mesh_source(*owner);
        const int side = grid.current_water_resolution.load();
        if (grid.has_water_sim.load() && side > 1 && side <= 32 && 32 % side == 0 &&
            grid.water_bed_mm.size() == static_cast<std::size_t>(side * side) &&
            grid.water_depth_mm.size() == grid.water_bed_mm.size()) {
            const auto local = [&](float p, int c) {
                const auto offset = p - static_cast<float>(c * CHUNK_SIZE_X);
                return std::clamp(
                    static_cast<int>(offset * static_cast<float>(side) / CHUNK_SIZE_X),
                    0,
                    side - 1);
            };
            const auto id =
                static_cast<std::size_t>(local(z, coords.z) * side + local(x, coords.x));
            const std::int64_t bed = grid.water_bed_mm[id];
            return {Source::Resident,
                    identity,
                    bed,
                    bed + grid.water_depth_mm[id],
                    grid.water_flow_data.size() > id ? grid.water_flow_data[id] : glm::vec2(0)};
        }
    }
    const float bed = sampledBed.has_value() ? *sampledBed : world.GetTerrainHeightAt(x, z);
    const float level = world.WaterLevelAt(x, z);
    // WaterLevelAt gives a deeper lake precedence over a channel. A river
    // cannot contribute more than either its scaled depth or its carve cap.
    const auto& params = world.get_params();
    const float influence = level > SEA_LEVEL ? world.RiverInfluenceAt(x, z) : 0;
    const float riverLimit = std::min(params.river_depth, params.river_max_carve) * influence;
    const bool course = influence > 0 && level <= bed + riverLimit;
    const auto source = level <= SEA_LEVEL ? Source::Sea : course ? Source::River : Source::Lake;
    // Generated channels have no simulated velocity. Give the visual current
    // the local downhill azimuth at a reference speed of one metre per second.
    glm::vec2 flow{};
    if (course && level > bed) {
        flow = {world.GetTerrainHeightAt(x - 1, z) - world.GetTerrainHeightAt(x + 1, z),
                world.GetTerrainHeightAt(x, z - 1) - world.GetTerrainHeightAt(x, z + 1)};
        if (glm::length(flow) > 0)
            flow = glm::normalize(flow);
    }
    return {source, identity, Millimetres(bed), Millimetres(level), flow};
}
} // namespace Luminumbra::Rendering::Liquid
