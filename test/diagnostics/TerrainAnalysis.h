#pragma once

#include "world/TerrainPresetLoader.h"

#include <array>
#include <nlohmann/json.hpp>

namespace Luminumbra::World::Analysis {

inline constexpr std::array seeds{424242, 8675309, 1337};
inline constexpr std::size_t side = 97;
inline constexpr int pitch = 8;
struct Column {
    float height, slope, residual, water;
    u8 biome;
    Systems::SHIELD_WorldSystem::WaterSource water_source =
        Systems::SHIELD_WorldSystem::WaterSource::Sea;
    Vec2 downhill{};
};
using Region = std::vector<Column>;
using Generator = Systems::SHIELD_WorldSystem;
Region Sample(const Generator& world);
nlohmann::json Measure(const Region& grid, const Generator& world);
std::string Digest(const Generator& world, unsigned workers = 1, bool reverse = false);
} // namespace Luminumbra::World::Analysis
