#pragma once

#include "../ai/DistantPolicy.h"
#include "../world/ActiveRegionLedger.h"

#include <cstdint>
#include <vector>

namespace luminumbra::ai {
class CreatureSpeciesRegistry;
}

namespace Luminumbra::Systems {
class SHIELD_WorldSystem;
}

namespace luminumbra::game {

// A game-owned plan, evaluated against the session's captured content and the
// remaining capacity of this tick's roster. No registry, allocator or worker RNG.
class RegionPopulator {
public:
    struct Founder {
        Luminumbra::Vec3 position;
        std::uint16_t species;
        bool predator;
        bool female;
    };

    [[nodiscard]] static std::vector<Founder>
    Plan(std::uint64_t seed,
         Luminumbra::world::RegionKey key,
         const luminumbra::ai::DistantPolicy& policy,
         const luminumbra::ai::CreatureSpeciesRegistry& species,
         const Luminumbra::Systems::SHIELD_WorldSystem& terrain,
         luminumbra::ai::DistantPopulation& counts);
};

} // namespace luminumbra::game
