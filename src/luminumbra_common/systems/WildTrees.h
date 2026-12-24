#pragma once

// Tending the trees that grow wild. They are scenery until somebody uses one: then the simulation
// gets a grown plant in the same place, which is tended, harvested, saved and shared like any
// other. The scenery tree stays what is drawn, so nothing is seen to change.

#include "luminumbra/core/Types.h"

#include <cstdint>
#include <entt/entity/registry.hpp>
#include <glm/vec2.hpp>

namespace Luminumbra::Systems {
class SHIELD_WorldSystem;
}

namespace luminumbra::foliage {

inline constexpr float kPlantReachMetres = 3.0f;

// Where the world's trees keep clear of the start. Slow to find in a drowned world, so somebody who
// asks for trees in every frame keeps it.
[[nodiscard]] glm::vec2 WildTreeClearing(const ::Luminumbra::Systems::SHIELD_WorldSystem& world);

// Whether a wild tree stands within reach of `at`. The world's own rules place the trees, so the
// answer is the same on every machine.
[[nodiscard]] bool WildTreeInReach(const ::Luminumbra::Systems::SHIELD_WorldSystem& world,
                                   glm::vec2 clearing,
                                   const ::Luminumbra::Vec3& at);

// The plant to tend at `at`: the nearest one, or else the nearest wild tree, which joins the
// simulation here. Null when nothing is in reach or the session refuses farming for now.
[[nodiscard]] entt::entity TendedPlantAt(entt::registry& registry,
                                         const ::Luminumbra::Systems::SHIELD_WorldSystem& world,
                                         const ::Luminumbra::Vec3& at,
                                         std::uint64_t tick);

} // namespace luminumbra::foliage
