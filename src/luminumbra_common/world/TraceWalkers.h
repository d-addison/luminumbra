#pragma once

#include "fields/SimulatedTraceField.h"

#include <cstdint>
#include <entt/entity/registry.hpp>

namespace luminumbra::body {
class BodyRegistry;
}

namespace Luminumbra::world {

// Footprints of everyone who walks in a world: the players' bodies and the animals. Every copy of
// a shared world calls this in the same tick with the same bodies, so all of them hold the same
// tracks. It keeps no state of its own: a joining or reloaded copy continues where it is.
struct TraceWalkers {
    // Someone still inside the same cell within this time has not taken a new step there.
    static constexpr std::uint64_t kRestepTicks = 120;
    // Slower than this counts as standing (metres per second).
    static constexpr float kMinimumSpeed = 0.1f;

    static void Record(SimulatedTraceField& field,
                       const luminumbra::body::BodyRegistry& bodies,
                       const entt::registry& registry,
                       std::uint64_t tick);
};

} // namespace Luminumbra::world
