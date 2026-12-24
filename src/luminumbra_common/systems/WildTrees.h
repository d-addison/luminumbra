#pragma once

// Tending the trees that grow wild. They are scenery until somebody uses one: then the simulation
// gets a grown plant in the same place, which is tended, harvested, saved and shared like any
// other. The scenery tree stays what is drawn, so nothing is seen to change.

#include "luminumbra/core/Types.h"

#include <cstdint>
#include <entt/entity/registry.hpp>

namespace Luminumbra::Systems {
class SHIELD_WorldSystem;
}

namespace luminumbra::foliage {

inline constexpr float kPlantReachMetres = 3.0f;

// The species id of a plant that stands for a scenery tree.
[[nodiscard]] std::uint16_t WildTreeSpecies();

// Whether a wild tree stands within reach of `at`. The world's own rules place the trees, so the
// answer is the same on every machine.
[[nodiscard]] bool WildTreeInReach(const ::Luminumbra::Systems::SHIELD_WorldSystem& world,
                                   const ::Luminumbra::Vec3& at);

// The plant to tend at `at`: the nearest one, or else the nearest wild tree, which joins the
// simulation here. Null when nothing is in reach or the session refuses farming for now.
[[nodiscard]] entt::entity TendedPlantAt(entt::registry& registry,
                                         const ::Luminumbra::Systems::SHIELD_WorldSystem& world,
                                         const ::Luminumbra::Vec3& at,
                                         std::uint64_t tick);

} // namespace luminumbra::foliage
