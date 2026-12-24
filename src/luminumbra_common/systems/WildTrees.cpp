#include "WildTrees.h"

#include "../components/CropLifecycleComponents.h"
#include "../components/PlantComponents.h"
#include "../foliage/SpeciesRegistry.h"
#include "../world/PlantSites.h"
#include "../world/RockSites.h"
#include "../world/TerrainSpawn.h"
#include "FarmingSystem.h"
#include "PlantGrowthSystem.h"
#include "SHIELD_WorldSystem.h"

#include <limits>
#include <optional>

namespace luminumbra::foliage {
namespace {
namespace World = ::Luminumbra::World;

std::optional<World::PlantSite> TreeAt(const ::Luminumbra::Systems::SHIELD_WorldSystem& world,
                                       glm::vec2 clearing,
                                       const ::Luminumbra::Vec3& at) {
    World::PlantSiteRules rules;
    rules.spawn = clearing;
    return World::NearestWildTree(static_cast<std::uint64_t>(world.get_seed()),
                                  World::ScatterBiomeNames(world),
                                  rules,
                                  World::ScatterWorldQueries(world),
                                  at,
                                  kPlantReachMetres);
}

// On a steep slope a tree can be in reach on the ground plane and its plant just out of it.
entt::entity PlantOf(const entt::registry& registry, const World::PlantSite& tree) {
    const auto view = registry.view<const Comp::PlantTag,
                                    const Comp::PlantGrowthComponent,
                                    const Comp::TransformComponent>();
    for (const auto entity : view) {
        if (view.get<const Comp::PlantGrowthComponent>(entity).species_id != WildTreeSpecies())
            continue;
        const auto apart =
            view.get<const Comp::TransformComponent>(entity).position - tree.position;
        if (apart.x * apart.x + apart.z * apart.z < 0.01f)
            return entity;
    }
    return entt::null;
}
} // namespace

glm::vec2 WildTreeClearing(const ::Luminumbra::Systems::SHIELD_WorldSystem& world) {
    const auto spawn = World::TerrainSpawn(world);
    return {spawn.x, spawn.z};
}

bool WildTreeInReach(const ::Luminumbra::Systems::SHIELD_WorldSystem& world,
                     glm::vec2 clearing,
                     const ::Luminumbra::Vec3& at) {
    return TreeAt(world, clearing, at).has_value();
}

entt::entity TendedPlantAt(entt::registry& registry,
                           const ::Luminumbra::Systems::SHIELD_WorldSystem& world,
                           const ::Luminumbra::Vec3& at,
                           std::uint64_t tick) {
    const auto near = FarmingController::NearestPlant(registry, at, kPlantReachMetres);
    if (near != entt::null || !FarmingActionsAllowed(registry))
        return near;
    const auto tree = TreeAt(world, WildTreeClearing(world), at);
    if (!tree)
        return entt::null;
    if (const auto plant = PlantOf(registry, *tree); plant != entt::null)
        return plant;

    // The tree decides its genes, not the moment somebody first touched it.
    auto rng = luminumbra::core::DeterministicRng::seeded(kPlantSeedOffset, tree->rank, 0);
    const auto plant =
        PlantSeed(registry, tree->position, RandomGenome(rng), WildTreeSpecies(), tick);
    if (plant == entt::null)
        return entt::null;
    auto& growth = registry.get<Comp::PlantGrowthComponent>(plant);
    growth.stage = static_cast<std::uint8_t>(Comp::PlantStage::Mature);
    growth.growth_points = StageThreshold(static_cast<std::uint8_t>(Comp::PlantStage::Juvenile));
    // A harvest leaves it standing. It neither dies of age nor sows seedlings nobody would see.
    auto& life = registry.emplace<Comp::CropLifecycleComponent>(plant);
    life.perennial = true;
    life.lifespan_ticks = std::numeric_limits<std::uint32_t>::max();
    life.species_id = WildTreeSpecies();
    return plant;
}

} // namespace luminumbra::foliage
