#pragma once

#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/CreatureComponents.h"
#include "luminumbra_common/components/DecayComponents.h"
#include "luminumbra_common/components/MortalComponents.h"
#include "luminumbra_common/components/ThirstComponents.h"

#include <entt/entity/registry.hpp>
#include <type_traits>

namespace Luminumbra::Client {

// Keep the simulation inputs for poses and calls in one list. Reading another optional
// component through Read requires adding it to the visited scene as well.
template<typename... ComponentsToCopy>
struct WildlifeInputs {
    template<typename T>
    static const T* Read(const entt::registry& registry, entt::entity animal) {
        static_assert((std::is_same_v<T, ComponentsToCopy> || ...));
        return registry.try_get<T>(animal);
    }

    static void Copy(entt::registry& scene,
                     entt::entity copy,
                     const entt::registry& world,
                     entt::entity animal) {
        const auto follow = [&]<typename T>() {
            if (const auto* value = Read<T>(world, animal))
                scene.emplace_or_replace<T>(copy, *value);
            else
                scene.remove<T>(copy);
        };
        (follow.template operator()<ComponentsToCopy>(), ...);
    }
};

using WildlifeState = WildlifeInputs<Components::TransformComponent,
                                     Components::CreatureComponent,
                                     Components::CreatureCoarseComponent,
                                     Components::MortalComponent,
                                     Components::DecayComponent,
                                     Components::ThirstComponent,
                                     Components::CreatureFlightComponent,
                                     Components::CreatureThreatComponent>;

} // namespace Luminumbra::Client
