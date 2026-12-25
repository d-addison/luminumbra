#pragma once

// The planted plants that grew a trunk thick enough to stop a body.

#include "SceneSolids.h"

#include <entt/entity/fwd.hpp>

#include <vector>

namespace Luminumbra::World {

// Thinner stems stay passable, and so does every plant before it is mature.
inline constexpr float kSolidStemRadius = 0.10f;

// Ascending id. A wild tree is left out: its scenery tree has a trunk already. A plant that is
// grazed below the drawn healthy form is passable until it has grown back.
[[nodiscard]] std::vector<GrownTrunk> GrownTrunks(const entt::registry& registry);

} // namespace Luminumbra::World
