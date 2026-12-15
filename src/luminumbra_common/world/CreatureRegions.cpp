#include "GameSession.h"

#include "ai/CreaturePersistence.h"
#include "ai/DistantPolicy.h"
#include "components/SimulationIdentityComponent.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace Luminumbra::world {
namespace {
namespace C = Components;

std::int64_t Millimetres(float metres) {
    return static_cast<std::int64_t>(std::floor(static_cast<double>(metres) * 1000.0));
}

void Demote(C::CreatureCoarseComponent& coarse, const Vec3& position) {
    coarse.tier = C::CreatureTier::Coarse;
    coarse.x_mm = Millimetres(position.x);
    coarse.y_mm = Millimetres(position.y);
    coarse.z_mm = Millimetres(position.z);
}

// A travel request targets a region, not a point within it. Follow one axis
// at a time and stop on entry. A frozen neighbor cannot acquire a new resident.
void StepTravel(C::CreatureCoarseComponent& coarse,
                Vec3& position,
                float speed,
                RegionKey owner,
                const ActiveRegionLedger& ledger) {
    const RegionKey target{coarse.destination_x, coarse.destination_z};
    if (owner == target) {
        coarse.travel_pending = false;
        return;
    }
    const bool along_x = owner.x != target.x;
    const auto coordinate = along_x ? owner.x : owner.z;
    const auto destination = along_x ? target.x : target.z;
    const auto direction = destination > coordinate ? 1 : -1;
    RegionKey next = owner;
    (along_x ? next.x : next.z) += direction;
    auto& mm = along_x ? coarse.x_mm : coarse.z_mm;
    if (!std::isfinite(speed) || speed < 0)
        throw std::invalid_argument("Invalid creature speed");
    const auto step = Millimetres(std::min(
        speed / static_cast<float>(luminumbra::core::SimulationClock::kCanonicalTickRateHz),
        512.0f));
    mm += direction * step;
    const auto neighbor = ledger.records().find(next);
    if (neighbor != ledger.records().end() && neighbor->second.state == RegionState::Frozen) {
        const std::int64_t lower = static_cast<std::int64_t>(coordinate) * 512000;
        mm = std::clamp(mm, lower, lower + 511999);
    }
    (along_x ? position.x : position.z) = static_cast<float>(static_cast<double>(mm) / 1000.0);
    coarse.travel_pending = ActiveRegionLedger::region_at(position) != target;
}
} // namespace

bool GameSession::AdmitCreature(entt::entity entity) {
    if (!m_activeRegionsEnabled || !IsSimulationTickBoundary() || !m_registry.valid(entity) ||
        !m_registry.all_of<C::CreatureComponent, C::TransformComponent>(entity) ||
        m_registry.any_of<C::CreatureRegionComponent,
                          C::SimulationIdentityComponent,
                          C::CreaturePhysicsComponent>(entity) ||
        !m_distantPolicy)
        return false;
    const auto& position = m_registry.get<C::TransformComponent>(entity).position;
    const auto* controller = m_registry.try_get<C::CreatureControllerComponent>(entity);
    if (controller && controller->physics_controlled)
        return false;
    const auto species = m_registry.get<C::CreatureComponent>(entity).species_id;
    if (!ActiveRegionLedger::valid_anchor(position) || position.y < -1048576 ||
        position.y >= 1048576)
        return false;
    const auto key = ActiveRegionLedger::region_at(position);
    luminumbra::ai::DistantPopulation counts;
    for (const auto current : m_registry.view<C::CreatureRegionComponent>()) {
        if (!m_registry.all_of<C::TransformComponent, C::CreatureComponent>(current))
            return false;
        const auto& at = m_registry.get<C::TransformComponent>(current).position;
        if (!ActiveRegionLedger::valid_anchor(at))
            return false;
        const auto owner = ActiveRegionLedger::region_at(at);
        if (!m_distantPolicy->TryAdd(
                counts, m_registry.get<C::CreatureComponent>(current).species_id, owner.x, owner.z))
            return false;
    }
    if (!m_distantPolicy->TryAdd(counts, species, key.x, key.z))
        return false;
    std::uint64_t id = 0;
    if (!m_activeRegionLedger.allocate_creature_id(key, m_distantPolicy->Identity(), id))
        return false;
    m_activeRegionLedger.activate_owned(key, m_worldClock);
    m_registry.emplace<C::SimulationIdentityComponent>(entity, id);
    m_registry.emplace<C::CreatureRegionComponent>(entity, id, key.x, key.z, m_worldClock.tick());
    (void)m_registry.get_or_emplace<C::CreatureCoarseComponent>(entity);
    SyncCreatureRegions();
    return true;
}

void GameSession::SyncCreatureRegions() {
    // Rebuild from live membership, never from proximity or a saved spawn list.
    // Multiple occupants collapse to one key; departure of the last clears it.
    m_nextCreatureOwners.clear();
    luminumbra::ai::DistantPopulation counts;
    // Mating assigns IDs in mother order. Attach owners only after the birth pass
    // has finished so newborns never consume a pre-birth region window.
    if (!m_creatureOwners.empty()) {
        for (const auto entity :
             m_registry.view<luminumbra::ai::ReproductionBorn, C::SimulationIdentityComponent>(
                 entt::exclude<C::CreatureRegionComponent>)) {
            const auto id = m_registry.get<C::SimulationIdentityComponent>(entity).id;
            const auto key = ActiveRegionLedger::region_at(
                m_registry.get<C::TransformComponent>(entity).position);
            m_registry.emplace<C::CreatureRegionComponent>(
                entity, id, key.x, key.z, m_worldClock.tick());
            m_registry.emplace<C::CreatureCoarseComponent>(entity);
        }
    }
    for (const auto entity : m_registry.view<C::CreatureComponent, C::CreatureRegionComponent>()) {
        auto& owner = m_registry.get<C::CreatureRegionComponent>(entity);
        if (!m_registry.all_of<C::TransformComponent, C::CreatureCoarseComponent>(entity))
            throw std::invalid_argument("Incomplete creature ownership");
        const auto& position = m_registry.get<C::TransformComponent>(entity).position;
        if (!ActiveRegionLedger::valid_anchor(position) || position.y < -1048576 ||
            position.y >= 1048576)
            throw std::invalid_argument("Invalid creature position");
        const auto key = ActiveRegionLedger::region_at(position);
        if (!m_distantPolicy ||
            !m_distantPolicy->TryAdd(
                counts, m_registry.get<C::CreatureComponent>(entity).species_id, key.x, key.z))
            throw std::invalid_argument(
                "Distant policy refused creature species or population limit");
        const auto id = owner.persistent_id;
        if (!id || id >= m_activeRegionLedger.next_persistent_id() ||
            m_registry.get_or_emplace<C::SimulationIdentityComponent>(entity, id).id != id)
            throw std::invalid_argument("Unallocated or conflicting creature identity");
        if (RegionKey{owner.owner_x, owner.owner_z} != key) {
            // External moves also transfer the integer continuation coordinates.
            auto& coarse = m_registry.get<C::CreatureCoarseComponent>(entity);
            if (coarse.tier == C::CreatureTier::Coarse &&
                (static_cast<float>(static_cast<double>(coarse.x_mm) / 1000.0) != position.x ||
                 static_cast<float>(static_cast<double>(coarse.z_mm) / 1000.0) != position.z))
                Demote(coarse, position);
            owner = {id, key.x, key.z, m_worldClock.tick()};
        }
        m_nextCreatureOwners.push_back(key);
    }
    if (counts.total && !m_activeRegionLedger.bind_creature_content(m_distantPolicy->Identity()))
        throw std::invalid_argument("Cannot bind distant creature policy");
    std::sort(m_nextCreatureOwners.begin(), m_nextCreatureOwners.end());
    m_nextCreatureOwners.erase(
        std::unique(m_nextCreatureOwners.begin(), m_nextCreatureOwners.end()),
        m_nextCreatureOwners.end());
    if (m_nextCreatureOwners != m_creatureOwners) {
        m_activeRegionLedger.replace_population(m_creatureOwners, m_nextCreatureOwners);
        m_creatureOwners.swap(m_nextCreatureOwners);
    }
}

void GameSession::AdvanceCreatureRegions() {
    for (const auto entity : m_registry.view<C::CreatureComponent, C::CreatureRegionComponent>()) {
        const auto& owner = m_registry.get<C::CreatureRegionComponent>(entity);
        const RegionKey key{owner.owner_x, owner.owner_z};
        const auto& record = m_activeRegionLedger.records().at(key);
        if (record.state == RegionState::Frozen || record.last_ticked != m_worldClock.tick())
            continue;
        auto& coarse = m_registry.get<C::CreatureCoarseComponent>(entity);
        auto& position = m_registry.get<C::TransformComponent>(entity).position;
        const bool in_proximity = record.visited && record.last_proximity == m_worldClock.tick();
        if (in_proximity) {
            coarse.tier = C::CreatureTier::Full;
        } else {
            if (coarse.tier == C::CreatureTier::Full)
                Demote(coarse, position);
            ++coarse.age_cadences;
            const auto& creature = m_registry.get<C::CreatureComponent>(entity);
            if (coarse.travel_pending && !creature.eaten)
                StepTravel(coarse, position, creature.move_speed, key, m_activeRegionLedger);
        }
        coarse.transition = C::CreatureTransition::None;
    }
}
} // namespace Luminumbra::world
