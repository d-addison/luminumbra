#include "GameSession.h"

#include "ai/CreaturePersistence.h"
#include "ai/DistantPolicy.h"
#include "components/DecayComponents.h"
#include "components/InstinctComponents.h"
#include "components/MortalComponents.h"
#include "components/SimulationIdentityComponent.h"
#include "components/ThirstComponents.h"
#include "game/RegionPopulator.h"
#include "systems/PhysicsSystem.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>

namespace luminumbra::ai {
std::map<std::string, std::uint16_t>
DistantPolicy::SpeciesIndex(const Luminumbra::World::WorldgenDependencySnapshot& inventory) {
    if (!inventory.species_table || inventory.species_table->size() > kMaxSpecies)
        throw std::invalid_argument("Missing or oversized species inventory");
    std::map<std::string, std::uint16_t> index;
    std::set<std::uint16_t> ids;
    for (const auto& species : inventory.species_table->all()) {
        const auto id = species.species_id();
        if (!ids.insert(id).second || !index.emplace(species.id, id).second)
            throw std::invalid_argument("Duplicate creature species or colliding species ID");
    }
    return index;
}
} // namespace luminumbra::ai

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

void InstallFounder(entt::registry& registry,
                    entt::entity entity,
                    const luminumbra::game::RegionPopulator::Founder& founder,
                    RegionKey key,
                    std::uint64_t id,
                    std::uint64_t tick) {
    registry.emplace<C::SimulationIdentityComponent>(entity, id);
    registry.emplace<C::CreatureRegionComponent>(entity, id, key.x, key.z, tick);
    registry.emplace<C::TransformComponent>(entity).position = founder.position;
    auto& creature = registry.emplace<C::CreatureComponent>(entity);
    creature.species_id = founder.species;
    creature.is_predator = founder.predator;
    registry.emplace<C::CreatureGenomeComponent>(entity).female = founder.female;
    registry.emplace<C::MortalComponent>(entity);
    registry.emplace<C::DecayComponent>(entity);
    registry.emplace<C::ThirstComponent>(entity);
    registry.emplace<C::CreatureControllerComponent>(entity, true);
    registry.emplace<C::CreatureLocomotionStateComponent>(entity);
    registry.emplace<C::CreatureCoarseComponent>(entity);
}
} // namespace

void GameSession::PopulateActiveRegions() {
    if (m_regionSchedule.activations.empty())
        return;
    auto& ledger = m_activeRegionLedger;
    // Refuse an exhausted outbox before creating even the first entity in the batch.
    constexpr auto topic = "region.activated";
    const auto& activations = m_regionSchedule.activations;
    if (activations.size() >
        std::numeric_limits<std::uint64_t>::max() - m_simulationEventBus.next_sequence())
        throw std::overflow_error("Simulation event sequence exhausted");
    auto usage = m_simulationEventBus.pending_usage();
    std::vector<std::string> payloads;
    payloads.reserve(activations.size());
    for (const auto key : activations) {
        payloads.push_back(std::to_string(key.x) + "," + std::to_string(key.z) +
                           (ledger.population_decided(key) ? ",wake" : ",first"));
        usage.add(topic, payloads.back());
    }

    luminumbra::ai::DistantPopulation counts;
    for (const auto entity : m_registry.view<C::CreatureRegionComponent>()) {
        const auto& owner = m_registry.get<C::CreatureRegionComponent>(entity);
        const auto species = m_registry.get<C::CreatureComponent>(entity).species_id;
        if (!m_distantPolicy->TryAdd(counts, species, owner.owner_x, owner.owner_z))
            throw std::invalid_argument("Invalid pre-activation creature roster");
    }
    const auto tick = ledger.tick();
    m_regionCompletedWork.reserve(m_regionCompletedWork.size() + activations.size());
    m_creatureOwners.reserve(m_creatureOwners.size() + activations.size());
    auto payload = payloads.begin();
    for (const auto key : activations) {
        const bool first = !ledger.population_decided(key);
        std::vector<luminumbra::game::RegionPopulator::Founder> founders;
        if (first) {
            founders = luminumbra::game::RegionPopulator::Plan(
                m_numericSeed, key, *m_distantPolicy, *m_speciesTable, *m_worldSystem, counts);
        }
        auto next = ledger.next_persistent_id();
        if (founders.size() > ActiveRegionLedger::kPersistentIdLimit - next)
            throw std::length_error("Regional founder identities exhausted");
        std::vector<entt::entity> created;
        created.reserve(founders.size());
        try {
            for (const auto& founder : founders) {
                created.push_back(m_registry.create());
                InstallFounder(m_registry, created.back(), founder, key, next++, tick);
                // Use the promotion radius on first entry. The current owner stamp
                // prevents a founder consuming a cadence before its first full tick.
                EnterCoarseSimulation(created.back());
            }
            ledger.commit_activation(key, next, [&] {
                m_simulationEventBus.publish(tick, topic, std::move(*payload), -1);
            });
        } catch (...) {
            for (const auto entity : created)
                m_registry.destroy(entity);
            throw;
        }
        ++payload;
        if (!created.empty()) {
            // The scheduler already admitted this owner. Publish occupancy before
            // starting another region, even if the next activation later fails.
            const auto where =
                std::lower_bound(m_creatureOwners.begin(), m_creatureOwners.end(), key);
            if (where == m_creatureOwners.end() || *where != key)
                m_creatureOwners.insert(where, key);
            ledger.set_populated(key, true);
            m_regionCompletedWork.push_back({.key = key, .entity_updates = created.size()});
        }
    }
}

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
    if (controller && controller->physics_controlled) {
        const auto* state = m_registry.try_get<C::CreatureLocomotionStateComponent>(entity);
        if (!state || !std::isfinite(state->velocity_x) || !std::isfinite(state->velocity_y) ||
            !std::isfinite(state->velocity_z))
            return false;
    }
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

namespace {
namespace coarse = luminumbra::ai::coarse_detail;

bool InRange(std::span<const Vec3> anchors,
             const Vec3& position,
             const C::CreatureCoarseComponent& state,
             std::uint16_t distance) {
    if (!distance)
        return false;
    const double radius =
        static_cast<double>(distance) + (state.tier == C::CreatureTier::Full ? 64 : 0);
    for (const auto& anchor : anchors) {
        if (!ActiveRegionLedger::valid_anchor(anchor))
            continue;
        const double dx = static_cast<double>(position.x) - anchor.x;
        const double dz = static_cast<double>(position.z) - anchor.z;
        if (dx * dx + dz * dz <= radius * radius)
            return true;
    }
    return false;
}

void CaptureNeeds(entt::registry& registry,
                  entt::entity entity,
                  C::CreatureCoarseComponent& state) {
    state.hunger_ppm = coarse::Pressure(registry.get<C::CreatureComponent>(entity).hunger);
    if (const auto* thirst = registry.try_get<C::ThirstComponent>(entity))
        state.thirst_ppm = coarse::Pressure(thirst->thirst);
    if (const auto* needs = registry.try_get<C::NeedsComponent>(entity)) {
        state.needs.clear();
        for (const auto& need : needs->needs)
            state.needs.push_back({need.name, coarse::Pressure(need.pressure)});
    }
}

void RestoreFull(entt::registry& registry,
                 entt::entity entity,
                 const C::CreatureCoarseComponent& state) {
    const auto& owner = registry.get<C::CreatureRegionComponent>(entity);
    auto& position = registry.get<C::TransformComponent>(entity).position;
    position = {coarse::Metres(state.x_mm, owner.owner_x),
                static_cast<float>(static_cast<double>(state.y_mm) / 1000),
                coarse::Metres(state.z_mm, owner.owner_z)};
    const auto pressure = [](std::uint32_t value) {
        return static_cast<float>(value) / coarse::kPpm;
    };
    registry.get<C::CreatureComponent>(entity).hunger = pressure(state.hunger_ppm);
    if (auto* thirst = registry.try_get<C::ThirstComponent>(entity))
        thirst->thirst = pressure(state.thirst_ppm);
    if (auto* needs = registry.try_get<C::NeedsComponent>(entity)) {
        for (auto& need : needs->needs)
            for (const auto& saved : state.needs)
                if (saved.name == need.name)
                    need.pressure = pressure(saved.pressure_ppm);
    }
}

Vec3 Velocity(const C::CreatureLocomotionStateComponent& state) {
    return {state.velocity_x, state.velocity_y, state.velocity_z};
}
} // namespace

void GameSession::EnterCoarseSimulation(entt::entity entity) {
    auto& state = m_registry.get<C::CreatureCoarseComponent>(entity);
    CaptureNeeds(m_registry, entity, state);
    Demote(state, m_registry.get<C::TransformComponent>(entity).position);
}

void GameSession::AdvanceCreatureRegions() {
    const auto anchors = SimulationAnchors();
    for (const auto entity : m_registry.view<C::CreatureComponent, C::CreatureRegionComponent>()) {
        const auto& owner = m_registry.get<C::CreatureRegionComponent>(entity);
        const auto& record = m_activeRegionLedger.records().at({owner.owner_x, owner.owner_z});
        // Frozen snapshots are immutable. Off-phase suspension and freshness
        // are determined only by the subsequent CreatureTickAdmission capture.
        if (record.state == RegionState::Frozen)
            continue;
        auto& state = m_registry.get<C::CreatureCoarseComponent>(entity);
        const auto& position = m_registry.get<C::TransformComponent>(entity).position;
        const auto species = m_registry.get<C::CreatureComponent>(entity).species_id;
        const bool full =
            record.state == RegionState::Active &&
            InRange(anchors, position, state, m_distantPolicy->Find(species)->promote_distance_m);
        if (full && state.tier == C::CreatureTier::Coarse) {
            RestoreFull(m_registry, entity, state);
            state.tier = C::CreatureTier::Full;
        } else if (!full && state.tier == C::CreatureTier::Full) {
            EnterCoarseSimulation(entity);
        }
        state.transition = C::CreatureTransition::None;
    }
}

// Terrain preparation precedes scheduling. Reserve collision coverage from
// durable intent, including the first tick after restore, never a runtime slot.
std::vector<Vec3> GameSession::CreatureCollisionCandidates() const {
    std::vector<entt::entity> candidates;
    if (!m_distantPolicy)
        return {};
    const auto anchors = SimulationAnchors();
    for (auto entity : m_registry.view<const C::CreatureRegionComponent,
                                       const C::CreatureControllerComponent,
                                       const C::CreatureComponent,
                                       const C::CreatureCoarseComponent,
                                       const C::TransformComponent>()) {
        if (!m_registry.get<C::CreatureControllerComponent>(entity).physics_controlled)
            continue;
        const auto* rules =
            m_distantPolicy->Find(m_registry.get<C::CreatureComponent>(entity).species_id);
        if (rules && InRange(anchors,
                             m_registry.get<C::TransformComponent>(entity).position,
                             m_registry.get<C::CreatureCoarseComponent>(entity),
                             rules->promote_distance_m))
            candidates.push_back(entity);
    }
    luminumbra::ai::OrderCreatureParticipants(m_registry, candidates, true);
    std::vector<Vec3> positions;
    for (auto entity : candidates) {
        if (positions.size() == Systems::PhysicsSystem::kSimulationOwnerBudget)
            break;
        positions.push_back(m_registry.get<C::TransformComponent>(entity).position);
    }
    return positions;
}

std::vector<entt::entity>
GameSession::PrepareCreatureControllers(const luminumbra::ai::CreatureTickAdmission& admission) {
    std::vector<entt::entity> controllers;
    std::map<RegionKey, std::uint64_t> work;
    for (auto entity : m_registry.view<C::CreatureRegionComponent>()) {
        if (admission.Allows(entity)) {
            auto& owner = m_registry.get<C::CreatureRegionComponent>(entity);
            ++work[{owner.owner_x, owner.owner_z}];
            owner.region_stamp = m_worldClock.tick();
            const auto* controller = m_registry.try_get<C::CreatureControllerComponent>(entity);
            if (controller && controller->physics_controlled && !CreatureIsDead(entity)) {
                controllers.push_back(entity);
                continue;
            }
        }
        // The destruction hook retires just this runtime handle. Locomotion
        // was synchronized after the last accepted step, including on freeze.
        m_registry.remove<C::CreaturePhysicsComponent>(entity);
    }
    for (const auto& [key, count] : work)
        m_regionCompletedWork.push_back({.key = key, .entity_updates = count});
    luminumbra::ai::OrderCreatureParticipants(m_registry, controllers, true);
    for (const auto entity : controllers) {
        const auto& position = m_registry.get<C::TransformComponent>(entity).position;
        const auto& state = m_registry.get<C::CreatureLocomotionStateComponent>(entity);
        if (const auto* motor = m_registry.try_get<C::CreaturePhysicsComponent>(entity)) {
            m_physicsSystem->reset_creature_avatar(
                motor->avatar_index, position, Velocity(state), state.grounded);
            continue;
        }
        const auto handle =
            m_physicsSystem->create_creature_avatar(position, Velocity(state), state.grounded);
        try {
            m_registry.emplace<C::CreaturePhysicsComponent>(entity, handle);
        } catch (...) {
            m_physicsSystem->remove_avatar_character(handle);
            throw;
        }
    }
    return controllers;
}

namespace {
// Compare crossing fractions by cross multiplication. Binary32 endpoints
// are widened before subtraction. A true corner touches both side owners.
bool OpenPath(const ActiveRegionLedger& ledger,
              RegionKey current,
              RegionKey target,
              const Vec3& from,
              const Vec3& to) {
    const auto open = [&ledger](RegionKey key) {
        const auto found = ledger.records().find(key);
        return found != ledger.records().end() && found->second.state != RegionState::Frozen;
    };
    const double x0 = from.x, z0 = from.z;
    const double dx = std::abs(static_cast<double>(to.x) - x0);
    const double dz = std::abs(static_cast<double>(to.z) - z0);
    const int sx = target.x > current.x ? 1 : -1;
    const int sz = target.z > current.z ? 1 : -1;
    while (current != target) {
        const double bx = (current.x + (sx > 0 ? 1 : 0)) * 512.0;
        const double bz = (current.z + (sz > 0 ? 1 : 0)) * 512.0;
        const double tx = std::abs(bx - x0) * dz;
        const double tz = std::abs(bz - z0) * dx;
        const bool cross_x = current.x != target.x && (current.z == target.z || tx <= tz);
        const bool cross_z = current.z != target.z && (current.x == target.x || tz <= tx);
        if (cross_x && cross_z &&
            (!open({current.x + sx, current.z}) || !open({current.x, current.z + sz})))
            return false;
        if (cross_x)
            current.x += sx;
        if (cross_z)
            current.z += sz;
        if (!open(current))
            return false;
    }
    return true;
}
} // namespace

bool GameSession::MoveCreature(entt::entity entity, const Vec3& proposed, CreatureCounts& counts) {
    if (!ActiveRegionLedger::valid_anchor(proposed) || proposed.y < -1048576 ||
        proposed.y >= 1048576)
        return false;
    auto& position = m_registry.get<C::TransformComponent>(entity).position;
    auto& owner = m_registry.get<C::CreatureRegionComponent>(entity);
    const RegionKey from{owner.owner_x, owner.owner_z};
    const auto target = ActiveRegionLedger::region_at(proposed);
    if (from != target) {
        if (!OpenPath(m_activeRegionLedger, from, target, position, proposed))
            return false;
        // Count after coarse transfers and births. Reserve only on arrival,
        // in the stable participant order of each movement lane.
        if (counts.empty()) {
            for (const auto other : m_registry.view<C::CreatureRegionComponent>()) {
                const auto& record = m_registry.get<C::CreatureRegionComponent>(other);
                ++counts[{record.owner_x, record.owner_z}];
            }
        }
        if (counts[target] >= m_distantPolicy->Limits().max_per_region)
            return false;
        --counts.at(from);
        ++counts.at(target);
        owner.owner_x = target.x;
        owner.owner_z = target.z;
    }
    if (position != proposed) {
        position = proposed;
        m_registry.patch<C::TransformComponent>(entity);
    }
    return true;
}

void GameSession::StepCreatureControllers(std::span<const entt::entity> controllers,
                                          CreatureCounts& counts) {
    for (const auto entity : controllers) {
        if (CreatureIsDead(entity)) {
            m_registry.remove<C::CreaturePhysicsComponent>(entity);
            continue;
        }
        const auto handle = m_registry.get<C::CreaturePhysicsComponent>(entity).avatar_index;
        const auto& creature = m_registry.get<C::CreatureComponent>(entity);
        auto& state = m_registry.get<C::CreatureLocomotionStateComponent>(entity);
        m_physicsSystem->step_creature_avatar(handle,
                                              {creature.wish_x, creature.wish_z},
                                              static_cast<float>(m_simulationClock.fixed_dt()));
        const auto position = m_physicsSystem->get_avatar_position(handle);
        const auto velocity = m_physicsSystem->get_avatar_velocity(handle);
        if (!std::isfinite(velocity.x) || !std::isfinite(velocity.y) ||
            !std::isfinite(velocity.z) || !MoveCreature(entity, position, counts)) {
            const auto& before = m_registry.get<C::TransformComponent>(entity).position;
            m_physicsSystem->reset_creature_avatar(handle, before, Velocity(state), state.grounded);
            continue;
        }
        state = {velocity.x, velocity.y, velocity.z, m_physicsSystem->is_avatar_grounded(handle)};
    }
}
} // namespace Luminumbra::world
