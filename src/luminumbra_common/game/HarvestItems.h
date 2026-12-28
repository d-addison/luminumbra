#pragma once

#include "../systems/FarmingSystem.h"

#include <entt/entity/registry.hpp>

namespace Luminumbra::world {
class GameSession;
}

namespace luminumbra::game {

// Harvests a plant as `farm` does, and lays what it gives on the ground beside it: greens from a
// bed, berries from a wild tree. A world without items or without a place for one gives the
// seeds alone.
foliage::HarvestResult HarvestIntoWorld(::Luminumbra::world::GameSession& session,
                                        foliage::FarmingController& farm,
                                        entt::entity plant);

} // namespace luminumbra::game
