#pragma once

// What fire and sickness have done to a plant, read from its components.
// The implementation is game/LivingDanger.cpp.

#include <cstdint>
#include <entt/entity/fwd.hpp>

namespace Luminumbra::world {

// What a plant shows of the dangers.
enum class PlantCondition : std::uint8_t {
    Living = 0,
    Sick,
    Burning,
    Withered, // killed by sickness
    Burnt,
};

[[nodiscard]] PlantCondition PlantConditionOf(const entt::registry& registry, entt::entity plant);

} // namespace Luminumbra::world
