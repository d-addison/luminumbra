#include "WildlifeGround.h"

#include "ai/CreatureSpeciesRegistry.h"
#include "ai/DistantPolicy.h"
#include "systems/SHIELD_WorldSystem.h"

#include <cmath>
#include <stdexcept>

namespace Luminumbra::world {
namespace {
constexpr float kLaneReachM = 4.0f;
constexpr float kSteepest = 1.0f; // rise over run: 45 degrees
constexpr float kCellM = 8.0f;

bool SameCell(float a, float b) {
    return std::floor(a / kCellM) == std::floor(b / kCellM);
}
} // namespace

bool WildlifeGround::LivesAt(std::uint16_t id, float x, float z) const {
    const auto* species = m_species.Find(id);
    if (!species)
        throw std::invalid_argument("Missing regional founder species");
    if (const auto& bounds = m_policy.Bounds(); bounds && species->biomes.empty())
        return bounds->generalists.contains(id);
    return species->lives_in(m_terrain.biome_table().name_for(m_terrain.SurfaceBiomeIdAt(x, z)));
}

bool WildlifeGround::Dry(float x, float z) const {
    return m_terrain.GetTerrainHeightAt(x, z) > m_terrain.WaterLevelAt(x, z);
}

bool WildlifeGround::HasPassingLane(float x, float z) const {
    const float here = m_terrain.GetTerrainHeightAt(x, z);
    const auto walkable = [&](float at_x, float at_z) {
        const float ground = m_terrain.GetTerrainHeightAt(at_x, at_z);
        return std::abs(ground - here) <= kSteepest * kLaneReachM &&
               ground > m_terrain.WaterLevelAt(at_x, at_z);
    };
    return (walkable(x - kLaneReachM, z) && walkable(x + kLaneReachM, z)) ||
           (walkable(x, z - kLaneReachM) && walkable(x, z + kLaneReachM));
}

bool WildlifeGround::MayWander(
    std::uint16_t species, float from_x, float from_z, float to_x, float to_z) const {
    if (SameCell(from_x, to_x) && SameCell(from_z, to_z))
        return true;
    return LivesAt(species, to_x, to_z) || !LivesAt(species, from_x, from_z);
}

} // namespace Luminumbra::world
