#pragma once

#include <cstddef>
#include <unordered_map>

#include <entt/entity/entity.hpp>

namespace Luminumbra::Client {

// What UpdateVisitedWildlife (game/WildlifePresentation.h) remembers between frames.
struct VisitedAnimals {
    std::unordered_map<entt::entity, entt::entity> copies; // by the animal in the visited world
    std::size_t cursor = 0;
};

} // namespace Luminumbra::Client
