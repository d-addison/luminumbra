#pragma once

#include "luminumbra_common/systems/SHIELD_WorldSystem.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <stdexcept>

namespace Luminumbra::Rendering::Liquid {

using WorldSampler = Systems::SHIELD_WorldSystem;
using Source = WorldSampler::WaterSource;
struct Cell {
    int x, z;
    auto operator<=>(const Cell&) const = default;
};
struct Column {
    Source source;
    std::uint64_t identity;
    std::int64_t bed, level;
    glm::vec2 flow{0};
    std::uint32_t water_revision = 0;
    bool operator==(const Column&) const = default;
    std::int64_t depth() const {
        return std::max<std::int64_t>(0, level - bed);
    }
    bool immersed(std::int64_t y) const {
        return y >= bed && y < level - WorldSampler::kImmersionMarginMm;
    }
};
using Grid = std::map<Cell, Column>;

inline std::int64_t Millimetres(float m) {
    if (!std::isfinite(m) || std::abs(m) > 1e7f)
        throw std::invalid_argument("invalid liquid elevation");
    return std::llround(1000. * m);
}

// Owner-thread copy. Never generate a simulation column to answer a render
// query, and never fall back to sea level when the resident depth is zero.
inline Column Observe(const WorldSampler& world, float x, float z, std::uint64_t identity) {
    if (!WorldSampler::ValidWaterPosition(x, z))
        throw std::invalid_argument("invalid liquid coordinates");
    if (const auto live = world.ResidentWaterAt(x, z)) {
        return {.source = Source::Resident,
                .identity = identity,
                .bed = live->bed_mm,
                .level = live->level_mm,
                .flow = live->flow,
                .water_revision = live->revision};
    }
    const float bed = world.GetTerrainHeightAt(x, z);
    const auto [source, level] = world.GeneratedWaterAt(x, z);
    // Generated channels have no simulated velocity. Give the visual current
    // the local downhill azimuth at a reference speed of one metre per second.
    glm::vec2 flow{0};
    if (source == Source::River && level > bed) {
        flow = {world.GetTerrainHeightAt(x - 1, z) - world.GetTerrainHeightAt(x + 1, z),
                world.GetTerrainHeightAt(x, z - 1) - world.GetTerrainHeightAt(x, z + 1)};
        if (glm::length(flow) > 0)
            flow = glm::normalize(flow);
    }
    return {source, identity, Millimetres(bed), Millimetres(level), flow};
}
} // namespace Luminumbra::Rendering::Liquid
