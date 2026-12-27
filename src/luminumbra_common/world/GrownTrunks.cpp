#include "GrownTrunks.h"

#include "../components/GrazeableComponent.h"
#include "../components/PlantComponents.h"
#include "../components/SimulationIdentityComponent.h"
#include "../foliage/SpeciesRegistry.h"
#include "../simulation/SimulationIdentity.h"
#include "../systems/PlantProcgen.h"

#include <entt/entt.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <new>
#include <tuple>

namespace Luminumbra::World {
namespace {
namespace C = Components;
namespace F = ::luminumbra::foliage;

constexpr float kHealthyBiomass = 0.75f;

using Foods = entt::storage_for_t<const C::GrazeableComponent>;

// Both components admit [1, 2^63). Keep regional IDs unchanged, including when a restored
// plant carries both components. Tag the simulation-only range with the unused high bit.
struct TrunkIds {
    explicit TrunkIds(const entt::registry& registry)
        : regions(registry.storage<C::PlantRegionComponent>())
        , identities(registry.storage<C::SimulationIdentityComponent>()) {}

    std::uint64_t operator()(entt::entity entity) const {
        if (regions && regions->contains(entity)) {
            const auto id = regions->get(entity).persistent_id;
            if (simulation::IsValidSimulationId(id))
                return id;
        }
        if (identities && identities->contains(entity)) {
            const auto id = identities->get(entity).id;
            if (simulation::IsValidSimulationId(id))
                return world::ActiveRegionLedger::kPersistentIdLimit | id;
        }
        // GameSession assigns an ID on PlantTag construction. Standalone registries can
        // leave it unset. Their trunks sort by position and dimensions within ID zero.
        return 0;
    }

    const entt::storage_for_t<const C::PlantRegionComponent>* regions;
    const entt::storage_for_t<const C::SimulationIdentityComponent>* identities;
};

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

std::optional<GrownTrunk> MakeTrunk(std::uint64_t id,
                                    const glm::vec3& position,
                                    const C::PlantGenomeComponent& genome,
                                    std::uint8_t stage) {
    if (!std::ranges::all_of(genome.genes, [](float gene) { return std::isfinite(gene); }))
        return std::nullopt;
    const auto shape = F::DeriveParams(genome, stage, {});
    const float scale = F::PlantGenomeScale(genome) * F::PlantGrowthScale(stage);
    const GrownTrunk trunk{
        id, position, F::PlantTrunkRadius(shape) * scale, shape.trunk_len * scale};
    if (trunk.radius < kSolidStemRadius || !trunk.valid())
        return std::nullopt;
    return trunk;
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
    const TrunkIds ids(registry);
    const auto* foods = registry.storage<C::GrazeableComponent>();
    for (const auto entity : plants) {
        const auto stage =
            TrunkStage(foods, entity, plants.get<const C::PlantGrowthComponent>(entity));
        if (!stage)
            continue;
        if (const auto trunk = MakeTrunk(ids(entity),
                                         plants.get<const C::TransformComponent>(entity).position,
                                         plants.get<const C::PlantGenomeComponent>(entity),
                                         *stage))
            trunks.push_back(*trunk);
    }
    std::ranges::sort(trunks, {}, [](const GrownTrunk& t) {
        return std::tie(t.id, t.base.x, t.base.y, t.base.z, t.radius, t.height);
    });
    return trunks;
}

std::size_t GrownTrunkTracker::retained_bytes() const {
    return m_plants.capacity() * sizeof(Plant) + m_places.capacity() * sizeof(std::uint32_t) +
           (m_gone.capacity() + m_come.capacity()) * sizeof(GrownTrunk) +
           m_edits.capacity() * sizeof(entt::entity);
}

void GrownTrunkTracker::Reset() {
    m_revision = 0;
    m_scanPending = false;
    std::vector<Plant>().swap(m_plants);
    std::vector<std::uint32_t>().swap(m_places);
    std::vector<GrownTrunk>().swap(m_gone);
    std::vector<GrownTrunk>().swap(m_come);
    std::vector<entt::entity>().swap(m_edits);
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

void GrownTrunkTracker::Observe(entt::registry& registry) {
    const auto watch = [this, &registry]<typename Component>() {
        registry.on_construct<Component>().template connect<&GrownTrunkTracker::Changed>(*this);
        registry.on_update<Component>().template connect<&GrownTrunkTracker::Changed>(*this);
        registry.on_destroy<Component>().template connect<&GrownTrunkTracker::Changed>(*this);
    };
    watch.operator()<C::PlantTag>();
    watch.operator()<C::PlantGenomeComponent>();
    watch.operator()<C::PlantGrowthComponent>();
    watch.operator()<C::TransformComponent>();
    watch.operator()<C::GrazeableComponent>();
    watch.operator()<C::PlantRegionComponent>();
    watch.operator()<C::SimulationIdentityComponent>();
}

void GrownTrunkTracker::Changed(entt::registry& registry, entt::entity entity) noexcept {
    if (m_scanPending || !m_revision || !registry.all_of<C::PlantTag>(entity) ||
        (!m_edits.empty() && m_edits.back() == entity))
        return;
    try {
        m_edits.push_back(entity);
    } catch (const std::bad_alloc&) {
        // A missed notification must also be recoverable on a refused preflight.
        m_scanPending = true;
    }
}

void GrownTrunkTracker::Remove(std::size_t index) {
    if (const auto& trunk = m_plants[index].trunk)
        m_gone.push_back(*trunk);
    if (index + 1 != m_plants.size()) {
        auto& moved = m_plants[index];
        moved = m_plants.back();
        // A dead generation can share its index with a replacement already seen this pass.
        if (moved.seen == m_pass)
            m_places[static_cast<std::size_t>(entt::to_entity(moved.entity))] =
                static_cast<std::uint32_t>(index);
    }
    m_plants.pop_back();
}

void GrownTrunkTracker::Refresh(const entt::registry& registry, SceneSolids& solids) {
    Update(registry, solids, true);
}

void GrownTrunkTracker::Flush(const entt::registry& registry, SceneSolids& solids) {
    if (m_scanPending || m_revision != solids.grown_revision())
        Refresh(registry, solids);
    else if (!m_edits.empty())
        Update(registry, solids, false);
}

bool GrownTrunkTracker::Matches(const entt::registry& registry, const SceneSolids& solids) const {
    if (m_revision != solids.grown_revision())
        return false;
    const auto plants = Plants(registry);
    const TrunkIds ids(registry);
    const auto* foods = registry.storage<C::GrazeableComponent>();
    std::size_t matched = 0;
    for (const auto entity : plants) {
        const auto stage =
            TrunkStage(foods, entity, plants.get<const C::PlantGrowthComponent>(entity));
        if (!stage)
            continue;
        const auto index = static_cast<std::size_t>(entt::to_entity(entity));
        const auto place = index < m_places.size() ? m_places[index] : m_plants.size();
        const auto* old = place < m_plants.size() && m_plants[place].entity == entity
                              ? &m_plants[place]
                              : nullptr;
        const auto& position = plants.get<const C::TransformComponent>(entity).position;
        const auto& genome = plants.get<const C::PlantGenomeComponent>(entity);
        const auto id = ids(entity);
        if (!old || old->inputs != Read(id, position, genome, *stage)) {
            const auto trunk = MakeTrunk(id, position, genome, *stage);
            if (old ? trunk != old->trunk : trunk.has_value())
                return false;
        }
        if (old && old->trunk)
            ++matched;
    }
    // Also detect destruction, lost components and stems that stopped standing.
    return matched == static_cast<std::size_t>(std::ranges::count_if(
                          m_plants, [](const Plant& plant) { return plant.trunk.has_value(); }));
}

void GrownTrunkTracker::Update(const entt::registry& registry, SceneSolids& solids, bool scan) {
    const bool full = m_revision != solids.grown_revision();
    if (full)
        Reset();
    // A refresh that throws leaves this, so the next one builds everything.
    m_revision = 0;
    m_gone.clear();
    m_come.clear();
    const auto plants = Plants(registry);
    const TrunkIds ids(registry);
    const auto* foods = registry.storage<C::GrazeableComponent>();
    const auto visit = [&](entt::entity entity) {
        auto& plant = Find(entity);
        plant.seen = m_pass;
        const auto stage =
            TrunkStage(foods, entity, plants.get<const C::PlantGrowthComponent>(entity));
        if (!stage && !plant.inputs.stands)
            return;
        std::optional<GrownTrunk> trunk;
        if (stage) {
            const auto& position = plants.get<const C::TransformComponent>(entity).position;
            const auto& genome = plants.get<const C::PlantGenomeComponent>(entity);
            const auto inputs = Read(ids(entity), position, genome, *stage);
            if (inputs == plant.inputs)
                return;
            plant.inputs = inputs;
            trunk = MakeTrunk(inputs.id, position, genome, *stage);
            ++m_work.trunks;
        } else {
            plant.inputs = {};
        }
        if (trunk == plant.trunk)
            return;
        if (plant.trunk)
            m_gone.push_back(*plant.trunk);
        if (trunk)
            m_come.push_back(*trunk);
        plant.trunk = trunk;
    };
    if (scan) {
        ++m_work.scans;
        ++m_pass;
        std::size_t seen = 0;
        for (const auto entity : plants) {
            visit(entity);
            ++seen;
        }
        if (seen != m_plants.size()) {
            for (std::size_t i = 0; i < m_plants.size();) {
                if (m_plants[i].seen == m_pass)
                    ++i;
                else
                    Remove(i);
            }
        }
    } else {
        for (const auto entity : m_edits) {
            if (plants.contains(entity)) {
                visit(entity);
                continue;
            }
            const auto index = static_cast<std::size_t>(entt::to_entity(entity));
            if (index >= m_places.size())
                continue;
            const auto place = m_places[index];
            if (place < m_plants.size() && m_plants[place].entity == entity)
                Remove(place);
        }
    }
    if (full) {
        solids.SetGrown(m_come);
        ++m_work.full;
    } else if (!m_gone.empty() || !m_come.empty()) {
        m_work.columns += solids.ChangeGrown(m_gone, m_come);
    }
    m_edits.clear();
    m_scanPending = false;
    m_revision = solids.grown_revision();
}

} // namespace Luminumbra::World
