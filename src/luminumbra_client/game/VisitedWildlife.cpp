#include "game/WildlifePresentation.h"

#include "game/WildlifeState.h"

namespace Luminumbra::Client {
namespace {
namespace C = Luminumbra::Components;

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
        if (const auto* owner = world.try_get<C::CreatureRegionComponent>(animal))
            scene.get<C::CreatureRegionComponent>(found->second) = *owner;
        WildlifeState::Copy(scene, found->second, world, animal);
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
