#include "HarvestItems.h"

#include "../foliage/SpeciesRegistry.h"
#include "../world/GameSession.h"
#include "ItemCatalogue.h"

namespace luminumbra::game {

foliage::HarvestResult HarvestIntoWorld(::Luminumbra::world::GameSession& session,
                                        foliage::FarmingController& farm,
                                        entt::entity plant) {
    namespace Comp = ::Luminumbra::Components;
    auto& registry = session.GetRegistry();
    if (!registry.valid(plant) ||
        !registry.all_of<Comp::TransformComponent, Comp::PlantGrowthComponent>(plant))
        return {};
    // An annual plant is gone after its harvest.
    auto at = registry.get<Comp::TransformComponent>(plant).position;
    const bool tree =
        registry.get<Comp::PlantGrowthComponent>(plant).species_id == foliage::WildTreeSpecies();
    const auto result = farm.Harvest(registry, plant);
    const auto* items = session.Items();
    const auto* item = items ? items->FindByName(tree ? "berries" : "garden-greens") : nullptr;
    if (!result.harvestable || !item)
        return result;
    at.x += tree ? 1.0f : 0.45f; // beside the stem, where it can be seen and reached
    static_cast<void>(
        session.SpawnGroundObject(item->type, at, item->despawn_after, item->payload));
    return result;
}

} // namespace luminumbra::game
