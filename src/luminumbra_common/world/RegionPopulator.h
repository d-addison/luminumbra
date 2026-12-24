#pragma once

#include "../ai/DistantPolicy.h"
#include "ActiveRegionLedger.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace Luminumbra::Systems {
class SHIELD_WorldSystem;
}

namespace Luminumbra::world {

// A pure founder plan, evaluated against the session's captured content and the
// remaining capacity of this tick's roster. No registry, allocator or worker RNG.
class RegionPopulator {
public:
    struct Founder {
        Luminumbra::Vec3 position;
        std::uint16_t species;
        bool female;
    };

    // Whether a species lives in a named biome. The session answers from its species table.
    using Habitat = std::function<bool(std::uint16_t species, const std::string& biome)>;

    [[nodiscard]] static std::vector<Founder>
    Plan(std::uint64_t seed,
         RegionKey key,
         const luminumbra::ai::DistantPolicy& policy,
         const Habitat& lives_in,
         const Luminumbra::Systems::SHIELD_WorldSystem& terrain,
         luminumbra::ai::DistantPopulation& counts);
};

} // namespace Luminumbra::world
