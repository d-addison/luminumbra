#include "game/WildlifePresentation.h"

#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/CreatureComponents.h"
#include "luminumbra_common/components/DecayComponents.h"
#include "luminumbra_common/components/MortalComponents.h"
#include "luminumbra_common/components/ThirstComponents.h"

namespace Luminumbra::Client {
namespace {
namespace C = Luminumbra::Components;

template<typename Component>
void Follow(entt::registry& scene,
            entt::entity copy,
            const entt::registry& world,
            entt::entity animal) {
    if (const auto* value = world.try_get<Component>(animal))
        scene.emplace_or_replace<Component>(copy, *value);
    else
        scene.remove<Component>(copy);
}

void CopyAnimals(VisitedAnimals& shown, entt::registry& scene, const entt::registry& world) {
    std::erase_if(shown.copies, [&](const auto& pair) {
        const auto [animal, copy] = pair;
        if (world.valid(animal) &&
            world.all_of<C::CreatureComponent, C::TransformComponent>(animal))
            return false;
        scene.destroy(copy);
        return true;
    });
    for (const auto animal :
         world.view<const C::CreatureComponent, const C::TransformComponent>()) {
        auto [found, added] = shown.copies.try_emplace(animal, entt::null);
        if (added) {
            found->second = scene.create();
            // Nonregional animals also need a dressing slot, but keep a zero identity.
            scene.emplace<C::CreatureRegionComponent>(found->second);
        }
        const auto copy = found->second;
        if (const auto* owner = world.try_get<C::CreatureRegionComponent>(animal))
            scene.get<C::CreatureRegionComponent>(copy) = *owner;
        Follow<C::TransformComponent>(scene, copy, world, animal);
        Follow<C::CreatureComponent>(scene, copy, world, animal);
        Follow<C::CreatureCoarseComponent>(scene, copy, world, animal);
        Follow<C::MortalComponent>(scene, copy, world, animal);
        Follow<C::DecayComponent>(scene, copy, world, animal);
        Follow<C::ThirstComponent>(scene, copy, world, animal);
        Follow<C::CreatureFlightComponent>(scene, copy, world, animal);
    }
}

} // namespace

void UpdateVisitedWildlife(VisitedAnimals& shown,
                           entt::registry& scene,
                           const entt::registry& world,
                           const luminumbra::ai::CreatureSpeciesRegistry* species,
                           const WildlifeLibrary& library,
                           float seconds,
                           const Vec3& viewer,
                           std::vector<WildlifeContact>* contacts) {
    if (!species || library.empty())
        return;
    CopyAnimals(shown, scene, world);
    DressRegionalWildlife(scene, *species, library, shown.cursor);
    UpdateWildlifePresentation(scene, seconds, viewer, contacts);
}

} // namespace Luminumbra::Client
