#pragma once

#include "DistantPolicy.h"
#include "components/CoreComponents.h"
#include "components/CreatureComponents.h"

#include <cmath>
#include <entt/entt.hpp>

namespace luminumbra::ai {

[[nodiscard]] inline SquareKey SquareOfPosition(float x, float z) {
    const auto millimetres = [](float metres) {
        return static_cast<std::int64_t>(std::floor(static_cast<double>(metres) * 1000.0));
    };
    return DistantPolicy::SquareAt(millimetres(x), millimetres(z));
}

// The wildlife square an animal stands in, whichever tier holds its position.
[[nodiscard]] inline SquareKey CreatureSquare(const entt::registry& registry, entt::entity entity) {
    namespace C = ::Luminumbra::Components;
    const auto* coarse = registry.try_get<C::CreatureCoarseComponent>(entity);
    if (coarse && coarse->tier == C::CreatureTier::Coarse)
        return DistantPolicy::SquareAt(coarse->x_mm, coarse->z_mm);
    const auto& position = registry.get<C::TransformComponent>(entity).position;
    return SquareOfPosition(position.x, position.z);
}

} // namespace luminumbra::ai
