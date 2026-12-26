#include "GrownTrunks.h"

#include "../components/GrazeableComponent.h"
#include "../components/PlantComponents.h"
#include "../foliage/SpeciesRegistry.h"
#include "../systems/PlantProcgen.h"

#include <entt/entt.hpp>

#include <algorithm>
#include <bit>
#include <utility>

namespace Luminumbra::World {
namespace {
namespace C = Components;
namespace F = ::luminumbra::foliage;

constexpr float kHealthyBiomass = 0.75f;

using Foods = entt::storage_for_t<const C::GrazeableComponent>;

// The stage that the trunk is drawn for, or nothing while the plant has none.
std::optional<std::uint8_t>
TrunkStage(const Foods* foods, entt::entity entity, const C::PlantGrowthComponent& growth) {
    if (growth.stage < static_cast<std::uint8_t>(C::PlantStage::Mature) ||
        growth.species_id == F::WildTreeSpecies())
        return std::nullopt;
    if (foods && foods->contains(entity) && foods->get(entity).biomass < kHealthyBiomass)
        return std::nullopt;
    return std::min(growth.stage, static_cast<std::uint8_t>(C::PlantStage::Fruiting));
}

std::optional<GrownTrunk>
MakeTrunk(const entt::registry& registry, entt::entity entity, std::uint8_t stage) {
    const auto& genome = registry.get<const C::PlantGenomeComponent>(entity);
    const auto shape = F::DeriveParams(genome, stage, {});
    const float scale = F::PlantGenomeScale(genome) * F::PlantGrowthScale(stage);
    const float radius = F::PlantTrunkRadius(shape) * scale;
    if (radius < kSolidStemRadius)
        return std::nullopt;
    return GrownTrunk{F::PlantSimulationId(registry, entity),
                      registry.get<const C::TransformComponent>(entity).position,
                      radius,
                      shape.trunk_len * scale};
}

auto Plants(const entt::registry& registry) {
    return registry.view<const C::PlantTag,
                         const C::PlantGenomeComponent,
                         const C::PlantGrowthComponent,
                         const C::TransformComponent>();
}

} // namespace

std::vector<GrownTrunk> GrownTrunks(const entt::registry& registry) {
    std::vector<GrownTrunk> trunks;
    const auto plants = Plants(registry);
    const auto* foods = registry.storage<C::GrazeableComponent>();
    for (const auto entity : plants) {
        const auto stage =
            TrunkStage(foods, entity, plants.get<const C::PlantGrowthComponent>(entity));
        if (!stage)
            continue;
        if (const auto trunk = MakeTrunk(registry, entity, *stage))
            trunks.push_back(*trunk);
    }
    std::ranges::sort(trunks, {}, &GrownTrunk::id);
    return trunks;
}

void GrownTrunkTracker::Reset() {
    m_plants.clear();
    m_places.clear();
    m_revision = 0;
}

GrownTrunkTracker::Inputs GrownTrunkTracker::Read(std::uint64_t id,
                                                  const glm::vec3& position,
                                                  const C::PlantGenomeComponent& genome,
                                                  std::uint8_t stage) {
    Inputs inputs;
    inputs.id = id;
    inputs.position = {std::bit_cast<std::uint32_t>(position.x),
                       std::bit_cast<std::uint32_t>(position.y),
                       std::bit_cast<std::uint32_t>(position.z)};
    inputs.genes = std::bit_cast<decltype(inputs.genes)>(genome.genes);
    inputs.stage = stage;
    inputs.stands = true;
    return inputs;
}

GrownTrunkTracker::Plant& GrownTrunkTracker::Find(entt::entity entity) {
    const auto index = static_cast<std::size_t>(entt::to_entity(entity));
    if (index >= m_places.size())
        m_places.resize(index + 1);
    auto& place = m_places[index];
    // A place may be stale, or belong to an earlier plant with this index.
    if (place >= m_plants.size() || m_plants[place].entity != entity) {
        place = static_cast<std::uint32_t>(m_plants.size());
        m_plants.push_back({entity, 0, {}, std::nullopt});
    }
    return m_plants[place];
}

void GrownTrunkTracker::DropUnseen(std::vector<GrownTrunk>& gone) {
    for (std::size_t i = 0; i < m_plants.size();) {
        if (m_plants[i].seen == m_pass) {
            ++i;
            continue;
        }
        if (m_plants[i].trunk)
            gone.push_back(*m_plants[i].trunk);
        if (i + 1 != m_plants.size()) {
            m_plants[i] = m_plants.back();
            if (m_plants[i].seen == m_pass)
                m_places[static_cast<std::size_t>(entt::to_entity(m_plants[i].entity))] =
                    static_cast<std::uint32_t>(i);
        }
        m_plants.pop_back();
    }
}

void GrownTrunkTracker::Refresh(const entt::registry& registry, SceneSolids& solids) {
    const bool full = m_revision != solids.grown_revision();
    if (full)
        Reset();
    // A refresh that throws leaves this, so the next one builds everything.
    m_revision = 0;
    ++m_pass;
    std::vector<GrownTrunk> gone;
    std::vector<GrownTrunk> come;
    std::size_t seen = 0;
    const auto plants = Plants(registry);
    const auto* foods = registry.storage<C::GrazeableComponent>();
    for (const auto entity : plants) {
        auto& plant = Find(entity);
        plant.seen = m_pass;
        ++seen;
        const auto stage =
            TrunkStage(foods, entity, plants.get<const C::PlantGrowthComponent>(entity));
        const auto inputs = stage ? Read(F::PlantSimulationId(registry, entity),
                                         plants.get<const C::TransformComponent>(entity).position,
                                         plants.get<const C::PlantGenomeComponent>(entity),
                                         *stage)
                                  : Inputs{};
        if (inputs == plant.inputs)
            continue;
        plant.inputs = inputs;
        std::optional<GrownTrunk> trunk;
        if (stage) {
            trunk = MakeTrunk(registry, entity, *stage);
            ++m_work.trunks;
        }
        if (trunk == plant.trunk)
            continue;
        if (plant.trunk)
            gone.push_back(*plant.trunk);
        if (trunk)
            come.push_back(*trunk);
        plant.trunk = trunk;
    }
    if (seen != m_plants.size())
        DropUnseen(gone);
    if (full) {
        solids.SetGrown(std::move(come));
        ++m_work.full;
    } else if (!gone.empty() || !come.empty()) {
        m_work.columns += solids.ChangeGrown(gone, come);
    }
    m_revision = solids.grown_revision();
}

} // namespace Luminumbra::World
