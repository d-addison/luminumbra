#pragma once

#include <cstdint>

namespace Luminumbra::Systems {
class SHIELD_WorldSystem;
}

namespace luminumbra::ai {
class CreatureSpeciesRegistry;
class DistantPolicy;
} // namespace luminumbra::ai

namespace Luminumbra::world {

// Where a species may live and walk in a generated world. Only the generated terrain, its
// resting water and the captured content decide it, never what has streamed in.
class WildlifeGround {
public:
    WildlifeGround(const Systems::SHIELD_WorldSystem& terrain,
                   const luminumbra::ai::CreatureSpeciesRegistry& species,
                   const luminumbra::ai::DistantPolicy& policy)
        : m_terrain(terrain)
        , m_species(species)
        , m_policy(policy) {}

    // A species that names no biome lives everywhere, but under wildlife bounds only if the
    // policy lists it as a generalist. Throws for a species that the world does not know.
    [[nodiscard]] bool LivesAt(std::uint16_t species, float x, float z) const;
    [[nodiscard]] bool Dry(float x, float z) const;
    // Dry ground of a walkable slope leads through the place along at least one axis.
    [[nodiscard]] bool HasPassingLane(float x, float z) const;
    // Whether an animal may wander from one place to another. It keeps to its biomes, though
    // one that is outside them already may walk anywhere to get back.
    [[nodiscard]] bool
    MayWander(std::uint16_t species, float from_x, float from_z, float to_x, float to_z) const;

private:
    const Systems::SHIELD_WorldSystem& m_terrain;
    const luminumbra::ai::CreatureSpeciesRegistry& m_species;
    const luminumbra::ai::DistantPolicy& m_policy;
};

} // namespace Luminumbra::world
