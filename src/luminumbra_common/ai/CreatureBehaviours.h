#pragma once

#include "../components/AlarmComponents.h"
#include "../components/CircadianComponents.h"
#include "../components/CoreComponents.h"
#include "../components/MigratoryComponents.h"
#include "../components/PackHunterComponents.h"
#include "../components/ScavengerComponent.h"
#include "../components/TerritoryComponents.h"

#include <cstdint>

#include <entt/entity/registry.hpp>

namespace luminumbra::ai {

inline constexpr float kPredatorHomeRadius = 60.0f;
inline constexpr float kPreyHomeRadius = 35.0f;

// Gives a world animal the behaviours of its role: a sleep cycle, a home range where it
// stands and a seasonal drive, plus pack hunting and scavenging for predators or herd
// alarm for prey. The animal must already have its transform.
inline void InstallCreatureBehaviours(entt::registry& registry,
                                      entt::entity entity,
                                      bool predator,
                                      bool nocturnal) {
    namespace C = ::Luminumbra::Components;
    const auto position = registry.get<C::TransformComponent>(entity).position;
    registry.emplace<C::CircadianComponent>(entity).nocturnal =
        static_cast<std::uint8_t>(nocturnal);
    auto& home = registry.emplace<C::TerritoryComponent>(entity);
    home.home_x = position.x;
    home.home_z = position.z;
    home.radius = predator ? kPredatorHomeRadius : kPreyHomeRadius;
    home.established = 1;
    registry.emplace<C::MigratoryComponent>(entity);
    if (predator) {
        registry.emplace<C::PackHunterComponent>(entity);
        registry.emplace<C::ScavengerComponent>(entity);
    } else {
        registry.emplace<C::AlarmComponent>(entity);
    }
}

} // namespace luminumbra::ai
