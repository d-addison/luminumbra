#include "GrownTrunks.h"

#include "../components/GrazeableComponent.h"
#include "../components/PlantComponents.h"
#include "../foliage/SpeciesRegistry.h"
#include "../systems/PlantProcgen.h"

#include <entt/entt.hpp>

#include <algorithm>

namespace Luminumbra::World {
namespace {
namespace C = Components;
namespace F = ::luminumbra::foliage;

constexpr float kHealthyBiomass = 0.75f;

} // namespace

std::vector<GrownTrunk> GrownTrunks(const entt::registry& registry) {
    std::vector<GrownTrunk> trunks;
    const auto plants = registry.view<const C::PlantTag,
                                      const C::PlantGenomeComponent,
                                      const C::PlantGrowthComponent,
                                      const C::TransformComponent>();
    for (const auto entity : plants) {
        const auto& growth = plants.get<const C::PlantGrowthComponent>(entity);
        if (growth.stage < static_cast<std::uint8_t>(C::PlantStage::Mature) ||
            growth.species_id == F::WildTreeSpecies())
            continue;
        const auto* food = registry.try_get<const C::GrazeableComponent>(entity);
        if (food && food->biomass < kHealthyBiomass)
            continue;
        const auto stage =
            std::min(growth.stage, static_cast<std::uint8_t>(C::PlantStage::Fruiting));
        const auto& genome = plants.get<const C::PlantGenomeComponent>(entity);
        const auto shape = F::DeriveParams(genome, stage, {});
        const float scale = F::PlantGenomeScale(genome) * F::PlantGrowthScale(stage);
        const float radius = F::PlantTrunkRadius(shape) * scale;
        if (radius < kSolidStemRadius)
            continue;
        trunks.push_back({F::PlantSimulationId(registry, entity),
                          plants.get<const C::TransformComponent>(entity).position,
                          radius,
                          shape.trunk_len * scale});
    }
    std::ranges::sort(trunks, {}, &GrownTrunk::id);
    return trunks;
}

} // namespace Luminumbra::World
