#pragma once

#include "../ai/DistantPolicy.h"
#include "ActiveRegionLedger.h"

#include <cstdint>
#include <functional>
#include <span>
#include <vector>

namespace Luminumbra::Systems {
class SHIELD_WorldSystem;
}

namespace Luminumbra::world {

class WildlifeGround;
struct Resident;

// A pure founder plan, evaluated against the session's captured content and the
// remaining capacity of this tick's roster. No registry, allocator or worker RNG.
class RegionPopulator {
public:
    struct Founder {
        Luminumbra::Vec3 position;
        std::uint16_t species;
        bool female;
        bool predator = false; // known only under wildlife bounds
    };

    // The players at this tick, and which species hunt. Both matter only to a policy
    // with wildlife bounds.
    struct Surroundings {
        std::span<const Luminumbra::Vec3> players;
        std::function<bool(std::uint16_t species)> hunts;
        std::span<const Resident> residents = {};
    };

    // Under wildlife bounds a founder keeps this far from its region's border. No 64 m
    // window then sees the founders of two regions, so their activation order is free.
    static constexpr std::int32_t kBorderM = 33;

    [[nodiscard]] static std::vector<Founder>
    Plan(std::uint64_t seed,
         RegionKey key,
         const luminumbra::ai::DistantPolicy& policy,
         const WildlifeGround& ground,
         const Surroundings& around,
         const Luminumbra::Systems::SHIELD_WorldSystem& terrain,
         luminumbra::ai::DistantPopulation& counts);
};

} // namespace Luminumbra::world
