#include "GameSession.h"

#include "ai/CreatureBodyMirror.h"
#include "ai/CreatureFlight.h"
#include "ai/CreaturePersistence.h"
#include "ai/CreatureSquare.h"
#include "ai/DecompositionSystem.h"
#include "ai/DistantPolicy.h"
#include "components/InstinctComponents.h"
#include "components/SimulationIdentityComponent.h"
#include "systems/PhysicsSystem.h"
#include "world/DrinkingPlaces.h"
#include "world/RegionPopulator.h"
#include "world/RegionRng.h"
#include "world/Residents.h"
#include "world/TerrainSpawn.h"
#include "world/WildlifeGround.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <tuple>
#include <utility>

namespace Luminumbra::world {
namespace {
namespace C = Components;

luminumbra::ai::GrowthPose BodyPose(const entt::registry& registry,
                                    entt::entity entity,
                                    const luminumbra::ai::CreatureSpeciesRegistry* species,
                                    bool natural_lives) {
    const auto id = registry.get<C::CreatureComponent>(entity).species_id;
    return luminumbra::ai::SimGrowthOf(natural_lives,
                                       species ? species->Find(id) : nullptr,
                                       registry.try_get<C::MortalComponent>(entity));
}

bool NearPlayer(const Vec3& at, const Vec3& player) {
    constexpr double radius = luminumbra::ai::WildlifeBounds::kNearPlayerM;
    const double dx = static_cast<double>(at.x) - player.x;
    const double dz = static_cast<double>(at.z) - player.z;
    return dx * dx + dz * dz <= radius * radius;
}

void Demote(C::CreatureCoarseComponent& coarse, const Vec3& position) {
    luminumbra::ai::DemoteToCoarse(coarse, position);
}
} // namespace

luminumbra::ai::FindWater GameSession::GeneratedWaterFinder() {
    if (!m_activeRegionsEnabled || !m_worldSystem)
        return {};
    if (!m_drinkingPlaces)
        m_drinkingPlaces = std::make_unique<DrinkingPlaces>(*m_worldSystem);
    return [this](float x, float z) {
        return m_drinkingPlaces->Nearest(x, z);
    };
}

luminumbra::ai::BirthGround GameSession::CreatureBirthGround() const {
    if (!m_worldSystem || !m_speciesTable || !m_distantPolicy || !m_distantPolicy->Bounds())
        return {};
    return [this](std::uint16_t species, float x, float z, float& y) {
        const WildlifeGround ground(*m_worldSystem, *m_speciesTable, *m_distantPolicy);
        return ground.SettleBirth(
            species, x, z, y, SimulationAnchors(), m_reproductionTuning.NaturalLifetimes());
    };
}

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
        if (m_distantPolicy->Bounds() && !CreatureIsDead(entity))
            m_distantPolicy->Arrive(counts,
                                    luminumbra::ai::CreatureSquare(m_registry, entity),
                                    m_registry.get<C::CreatureComponent>(entity).is_predator);
    }
    const auto tick = ledger.tick();
    m_regionCompletedWork.reserve(m_regionCompletedWork.size() + activations.size());
    m_creatureOwners.reserve(m_creatureOwners.size() + activations.size());
    const WildlifeGround ground(*m_worldSystem, *m_speciesTable, *m_distantPolicy);
    const RegionPopulator::Surroundings around{
        .players = SimulationAnchors(),
        .hunts =
            [this](std::uint16_t id) {
                const auto* species = m_speciesTable->Find(id);
                return species && species->predator;
            },
        .residents = PlacedResidents(),
    };
    auto payload = payloads.begin();
    for (const auto key : activations) {
        const bool first = !ledger.population_decided(key);
        std::vector<RegionPopulator::Founder> founders;
        if (first) {
            founders = RegionPopulator::Plan(
                m_numericSeed, key, *m_distantPolicy, ground, around, *m_worldSystem, counts);
        }
        auto next = ledger.next_persistent_id();
        if (founders.size() > ActiveRegionLedger::kPersistentIdLimit - next)
            throw std::length_error("Regional founder identities exhausted");
        std::vector<entt::entity> created;
        created.reserve(founders.size());
        try {
            for (const auto& founder : founders) {
                created.push_back(m_registry.create());
                const auto* species = m_speciesTable->Find(founder.species);
                if (!species)
                    throw std::invalid_argument("Missing regional founder species");
                std::optional<luminumbra::ai::StartingLife> life;
                if (m_reproductionTuning.NaturalLifetimes()) {
                    const RegionRng rng(m_numericSeed, key, RegionRngTag::Lifetimes, tick, next);
                    life = luminumbra::ai::DrawStartingLife(
                        luminumbra::ai::LivesOf(m_reproductionTuning, species), rng.draw(0));
                }
                luminumbra::ai::InstallFounderCreature(m_registry,
                                                       created.back(),
                                                       {.persistent_id = next++,
                                                        .region = key,
                                                        .tick = tick,
                                                        .position = founder.position,
                                                        .species = founder.species,
                                                        .predator = species->predator,
                                                        .nocturnal = species->nocturnal,
                                                        .female = founder.female,
                                                        .life = life});
                // Use the promotion radius on first entry. The current owner stamp
                // prevents a founder consuming a cadence before its first full tick.
                EnterCoarseSimulation(created.back());
                luminumbra::ai::MirrorCreatureBody(
                    m_registry,
                    created.back(),
                    true,
                    BodyPose(m_registry,
                             created.back(),
                             m_speciesTable.get(),
                             m_reproductionTuning.NaturalLifetimes()));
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
    if (Residents::Blocks(PlacedResidents(), position, position))
        return false;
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
        const auto& resident = m_registry.get<C::CreatureComponent>(current);
        // The residents were admitted before; only the arriving animal meets the square limit.
        if (!m_distantPolicy->TryAddExisting(counts,
                                             resident.species_id,
                                             owner.x,
                                             owner.z,
                                             luminumbra::ai::CreatureSquare(m_registry, current),
                                             resident.is_predator,
                                             !CreatureIsDead(current)))
            return false;
    }
    // The animal stands where its position says, whichever tier it is admitted into.
    const auto& admitted = m_registry.get<C::CreatureComponent>(entity);
    if (!m_distantPolicy->TryAddAnimal(counts,
                                       species,
                                       key.x,
                                       key.z,
                                       luminumbra::ai::SquareOfPosition(position.x, position.z),
                                       admitted.is_predator,
                                       !CreatureIsDead(entity)))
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
    // has finished so newborns never consume a pre-birth region window. A session-only
    // newborn also holds an identity and ReproductionBorn, but is never promoted.
    if (!m_creatureOwners.empty()) {
        luminumbra::ai::AttachNewbornOwnership(m_registry, m_worldClock.tick(), [&](auto entity) {
            if (m_distantPolicy && m_distantPolicy->Bounds())
                EnterCoarseSimulation(entity);
        });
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
    // Owners, tiers and region states are settled, so saves and hashes see one state.
    const auto& records = m_activeRegionLedger.records();
    for (const auto entity : m_registry.view<C::CreatureComponent, C::CreatureRegionComponent>()) {
        const auto& owner = m_registry.get<C::CreatureRegionComponent>(entity);
        const auto record = records.find({owner.owner_x, owner.owner_z});
        luminumbra::ai::MirrorCreatureBody(
            m_registry,
            entity,
            record != records.end() && record->second.state != RegionState::Frozen,
            BodyPose(
                m_registry, entity, m_speciesTable.get(), m_reproductionTuning.NaturalLifetimes()));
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

Vec3 RestoredPosition(const entt::registry& registry,
                      entt::entity entity,
                      const C::CreatureCoarseComponent& state) {
    const auto& owner = registry.get<C::CreatureRegionComponent>(entity);
    return {coarse::Metres(state.x_mm, owner.owner_x),
            static_cast<float>(static_cast<double>(state.y_mm) / 1000),
            coarse::Metres(state.z_mm, owner.owner_z)};
}

// Where a distant animal stands once it is fully simulated again: its saved millimetre place,
// moved clear of any rock or trunk it walked into, and of any resident (`occupied`). Limits are
// judged at this place, never at the one it leaves. Null when a resident holds its place and
// nothing free is near: the animal stays distant and asks again on a later tick.
std::optional<Vec3> PromotedPosition(const entt::registry& registry,
                                     entt::entity entity,
                                     const C::CreatureCoarseComponent& state,
                                     const Systems::SHIELD_WorldSystem* world,
                                     const std::function<bool(const Vec3&)>& occupied) {
    const auto place = RestoredPosition(registry, entity, state);
    if (!world)
        return place;
    return World::AnimalPlaceOnPromotion(*world, place, occupied);
}

std::function<bool(const Vec3&)> ResidentOccupied(std::span<const Resident> people) {
    if (people.empty())
        return {};
    return [people](const Vec3& at) {
        return Residents::Blocks(people, at, at);
    };
}

void RestoreFull(entt::registry& registry,
                 entt::entity entity,
                 const C::CreatureCoarseComponent& state) {
    registry.patch<C::TransformComponent>(entity, [&](auto& transform) {
        transform.position = RestoredPosition(registry, entity, state);
    });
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

double NearestPlayer(std::span<const Vec3> anchors, const Vec3& position) {
    double nearest = std::numeric_limits<double>::max();
    for (const auto& anchor : anchors) {
        if (!ActiveRegionLedger::valid_anchor(anchor))
            continue;
        const double dx = static_cast<double>(position.x) - anchor.x;
        const double dz = static_cast<double>(position.z) - anchor.z;
        nearest = std::min(nearest, dx * dx + dz * dz);
    }
    return std::sqrt(nearest);
}

// Players take their owners first.
std::size_t FreeOwners(std::span<const Vec3> anchors) {
    constexpr auto kOwners = Systems::PhysicsSystem::kSimulationOwnerBudget;
    return kOwners - std::min(kOwners, anchors.size());
}

Vec3 Velocity(const C::CreatureLocomotionStateComponent& state) {
    return {state.velocity_x, state.velocity_y, state.velocity_z};
}
} // namespace

void GameSession::EnterCoarseSimulation(entt::entity entity) {
    luminumbra::ai::EnterCoarseTier(m_registry, entity);
}

void GameSession::AdvanceCoarseCreatures(luminumbra::ai::CreatureTickAdmission& admission) {
    luminumbra::ai::CoarseGround may_go;
    const auto people = PlacedResidents();
    if ((m_distantPolicy->Bounds() || !people.empty()) && m_worldSystem) {
        may_go = [people,
                  bounded = m_distantPolicy->Bounds().has_value(),
                  ground = WildlifeGround(*m_worldSystem, *m_speciesTable, *m_distantPolicy)](
                     std::uint16_t species,
                     std::int64_t from_x,
                     std::int64_t from_z,
                     std::int64_t to_x,
                     std::int64_t to_z) {
            const auto metres = [](std::int64_t mm) {
                return static_cast<float>(static_cast<double>(mm) / 1000);
            };
            const float fx = metres(from_x), fz = metres(from_z);
            const float tx = metres(to_x), tz = metres(to_z);
            if (Residents::Blocks(people, {fx, 0, fz}, {tx, 0, tz}, true))
                return false;
            if (!bounded)
                return true;
            // Nothing steers a distant animal around water, so it does not walk into it.
            return ground.MayWander(species, fx, fz, tx, tz) &&
                   (ground.Dry(tx, tz) || !ground.Dry(fx, fz));
        };
    }
    luminumbra::ai::StepCoarseCreatures(m_registry,
                                        admission,
                                        *m_distantPolicy,
                                        *m_speciesTable,
                                        m_reproductionTuning,
                                        m_activeRegionLedger,
                                        m_numericSeed,
                                        m_jobSystem,
                                        m_regionCompletedWork,
                                        may_go,
                                        CreatureBirthGround());
}

// The animals that must stay coarse because the players near them already have as many
// active animals around them as the policy allows. Those already active keep their place, then
// the nearest go first. An animal near several players must fit every one of them.
//
// A distant animal is judged where it would stand once promoted (`promoted` keeps that place for
// the promotion that follows), because that is where it would count against the players.
std::set<entt::entity> GameSession::CrowdedOutCreatures(std::span<const Vec3> anchors,
                                                        std::map<entt::entity, Vec3>& promoted) {
    std::set<entt::entity> crowded;
    const auto& bounds = m_distantPolicy->Bounds();
    if (!bounds)
        return crowded;
    const auto occupied = ResidentOccupied(PlacedResidents());
    struct Candidate {
        bool waiting;
        double distance;
        std::uint64_t id;
        entt::entity entity;
        std::vector<std::size_t> players;
    };
    constexpr auto kNear = static_cast<double>(luminumbra::ai::WildlifeBounds::kNearPlayerM);
    std::vector<Candidate> candidates;
    for (const auto entity : m_registry.view<C::CreatureComponent, C::CreatureRegionComponent>()) {
        const auto& owner = m_registry.get<C::CreatureRegionComponent>(entity);
        if (m_activeRegionLedger.records().at({owner.owner_x, owner.owner_z}).state !=
                RegionState::Active ||
            CreatureIsDead(entity))
            continue;
        const auto& coarse_state = m_registry.get<C::CreatureCoarseComponent>(entity);
        const bool waiting = coarse_state.tier == C::CreatureTier::Coarse;
        Vec3 position = m_registry.get<C::TransformComponent>(entity).position;
        if (waiting) {
            // The moved-clear search reaches a few metres, so only an animal within that reach
            // of a player's circle can end up inside it.
            const auto saved = RestoredPosition(m_registry, entity, coarse_state);
            const bool close = std::ranges::any_of(anchors, [&](const Vec3& anchor) {
                if (!ActiveRegionLedger::valid_anchor(anchor))
                    return false;
                const double dx = static_cast<double>(saved.x) - anchor.x;
                const double dz = static_cast<double>(saved.z) - anchor.z;
                constexpr double kReach = kNear + 12.0;
                return dx * dx + dz * dz <= kReach * kReach;
            });
            if (close) {
                ++m_wildlifePromotionPlaces;
                const auto found = promoted.find(entity);
                if (found != promoted.end()) {
                    position = found->second;
                } else if (const auto place = PromotedPosition(
                               m_registry, entity, coarse_state, m_worldSystem.get(), occupied)) {
                    position = promoted.emplace(entity, *place).first->second;
                }
            }
        }
        Candidate candidate{waiting, kNear * kNear, owner.persistent_id, entity, {}};
        for (std::size_t i = 0; i < anchors.size(); ++i) {
            if (!ActiveRegionLedger::valid_anchor(anchors[i]))
                continue;
            ++m_wildlifeDistanceChecks;
            const double dx = static_cast<double>(position.x) - anchors[i].x;
            const double dz = static_cast<double>(position.z) - anchors[i].z;
            const double distance = dx * dx + dz * dz;
            if (distance > kNear * kNear)
                continue;
            candidate.players.push_back(i);
            candidate.distance = std::min(candidate.distance, distance);
        }
        if (!candidate.players.empty())
            candidates.push_back(std::move(candidate));
    }
    std::sort(candidates.begin(), candidates.end(), [](const auto& a, const auto& b) {
        return std::tie(a.waiting, a.distance, a.id) < std::tie(b.waiting, b.distance, b.id);
    });
    std::vector<std::uint32_t> active(anchors.size(), 0);
    for (const auto& candidate : candidates) {
        const bool fits =
            std::all_of(candidate.players.begin(), candidate.players.end(), [&](std::size_t i) {
                return active[i] < bounds->active_near_player;
            });
        if (!fits) {
            crowded.insert(candidate.entity);
            continue;
        }
        for (const auto i : candidate.players)
            ++active[i];
    }
    return crowded;
}

void GameSession::AdvanceCreatureRegions() {
    const auto anchors = SimulationAnchors();
    std::map<entt::entity, Vec3> promoted;
    const auto crowded = CrowdedOutCreatures(anchors, promoted);
    std::vector<luminumbra::ai::CreatureOwnerCandidate> nearby;
    for (const auto entity : m_registry.view<C::CreatureComponent, C::CreatureRegionComponent>()) {
        const auto& owner = m_registry.get<C::CreatureRegionComponent>(entity);
        const auto& position = m_registry.get<C::TransformComponent>(entity).position;
        const auto species = m_registry.get<C::CreatureComponent>(entity).species_id;
        if (m_activeRegionLedger.records().at({owner.owner_x, owner.owner_z}).state ==
                RegionState::Active &&
            !crowded.contains(entity) &&
            InRange(anchors,
                    position,
                    m_registry.get<C::CreatureCoarseComponent>(entity),
                    m_distantPolicy->Find(species)->promote_distance_m))
            nearby.push_back({entity, NearestPlayer(anchors, position)});
    }
    // An animal that finds no free owner stays distant and asks again on the next tick. One whose
    // final square turns out full is refused after the plan, so it must not keep the owner it was
    // given: the plan is made again without it, once, so the next animal takes the place. A
    // second refusal waits for the next tick. The census of the squares is taken once.
    std::set<entt::entity> owners;
    std::optional<luminumbra::ai::DistantPopulation> census;
    for (int round = 0; round < kPromotionRounds; ++round) {
        const auto planned =
            luminumbra::ai::PlanCreatureOwners(m_registry, nearby, FreeOwners(anchors));
        owners = std::set<entt::entity>(planned.begin(), planned.end());
        const auto refused = ReservePromotions(owners, promoted, census);
        if (refused.empty() || nearby.size() <= planned.size())
            break;
        std::erase_if(nearby, [&](const auto& candidate) {
            return std::ranges::find(refused, candidate.entity) != refused.end();
        });
    }
    for (const auto entity : m_registry.view<C::CreatureComponent, C::CreatureRegionComponent>()) {
        const auto& owner = m_registry.get<C::CreatureRegionComponent>(entity);
        const auto& record = m_activeRegionLedger.records().at({owner.owner_x, owner.owner_z});
        // Frozen snapshots are immutable. Off-phase suspension and freshness
        // are determined only by the subsequent CreatureTickAdmission capture.
        if (record.state == RegionState::Frozen)
            continue;
        auto& state = m_registry.get<C::CreatureCoarseComponent>(entity);
        const bool full = owners.contains(entity);
        if (full && state.tier == C::CreatureTier::Coarse) {
            RestoreFull(m_registry, entity, state);
            RestoreFlightAltitude(entity);
            // Distant animals walk without collision, so one can arrive inside a trunk. The
            // place was found, and its square reserved, before any animal was promoted.
            const auto place = promoted.find(entity);
            m_registry.patch<C::TransformComponent>(entity, [&](auto& transform) {
                if (place != promoted.end())
                    transform.position = place->second;
            });
            state.tier = C::CreatureTier::Full;
        } else if (!full && state.tier == C::CreatureTier::Full) {
            EnterCoarseSimulation(entity);
        }
        state.transition = C::CreatureTransition::None;
    }
}

// Promotes only the animals whose final place has room. The squares are counted once, from the
// living animals as they stand now, and the candidates are taken in persistent-ID order so every
// run reserves the same places. An animal that finds its square full stays distant and asks again.
// `promoted` ends holding the final place of every animal that stays in `owners`. Returns the
// animals it refused. `census` is filled on first use and is the count before any reservation.
std::vector<entt::entity>
GameSession::ReservePromotions(std::set<entt::entity>& owners,
                               std::map<entt::entity, Vec3>& promoted,
                               std::optional<luminumbra::ai::DistantPopulation>& census) {
    std::vector<entt::entity> arriving, refused;
    const auto occupied = ResidentOccupied(PlacedResidents());
    for (const auto entity : owners)
        if (m_registry.get<C::CreatureCoarseComponent>(entity).tier == C::CreatureTier::Coarse)
            arriving.push_back(entity);
    if (arriving.empty())
        return refused;
    std::sort(arriving.begin(), arriving.end(), [&](entt::entity a, entt::entity b) {
        return m_registry.get<C::CreatureRegionComponent>(a).persistent_id <
               m_registry.get<C::CreatureRegionComponent>(b).persistent_id;
    });
    for (const auto entity : arriving) {
        auto place = promoted.find(entity);
        if (place == promoted.end()) {
            ++m_wildlifePromotionPlaces;
            const auto found = PromotedPosition(m_registry,
                                                entity,
                                                m_registry.get<C::CreatureCoarseComponent>(entity),
                                                m_worldSystem.get(),
                                                occupied);
            if (!found) {
                // A resident holds its place and nothing free is near: it stays distant.
                owners.erase(entity);
                refused.push_back(entity);
                continue;
            }
            place = promoted.emplace(entity, *found).first;
        }
    }
    if (!m_distantPolicy->Bounds())
        return refused;
    if (!census) {
        census.emplace();
        for (const auto other :
             m_registry.view<C::CreatureComponent, C::CreatureRegionComponent>()) {
            ++m_wildlifeCensusVisits;
            if (!CreatureIsDead(other))
                m_distantPolicy->Arrive(*census,
                                        luminumbra::ai::CreatureSquare(m_registry, other),
                                        m_registry.get<C::CreatureComponent>(other).is_predator);
        }
    }
    // The reservations of this round are made on a copy, so that a later round starts again.
    auto squares = *census;
    for (const auto entity : arriving) {
        const auto held = promoted.find(entity);
        if (held == promoted.end())
            continue; // a resident holds its place: it was refused above
        const auto& place = held->second;
        const auto from = luminumbra::ai::CreatureSquare(m_registry, entity);
        const auto into = luminumbra::ai::SquareOfPosition(place.x, place.z);
        if (CreatureIsDead(entity) || from == into)
            continue;
        const bool hunts = m_registry.get<C::CreatureComponent>(entity).is_predator;
        if (!m_distantPolicy->SquareOpen(squares, into, hunts)) {
            owners.erase(entity);
            refused.push_back(entity);
            continue;
        }
        m_distantPolicy->Leave(squares, from, hunts);
        m_distantPolicy->Arrive(squares, into, hunts);
    }
    return refused;
}

// Terrain preparation precedes scheduling. Reserve collision coverage from
// durable intent, including the first tick after restore, never a runtime slot.
std::vector<Vec3> GameSession::CreatureCollisionCandidates() const {
    std::vector<luminumbra::ai::CreatureOwnerCandidate> nearby;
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
        const auto& position = m_registry.get<C::TransformComponent>(entity).position;
        if (rules && InRange(anchors,
                             position,
                             m_registry.get<C::CreatureCoarseComponent>(entity),
                             rules->promote_distance_m))
            nearby.push_back({entity, NearestPlayer(anchors, position)});
    }
    auto candidates = luminumbra::ai::PlanCreatureOwners(m_registry, nearby, FreeOwners(anchors));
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
        const auto pose = BodyPose(
            m_registry, entity, m_speciesTable.get(), m_reproductionTuning.NaturalLifetimes());
        if (const auto* motor = m_registry.try_get<C::CreaturePhysicsComponent>(entity);
            motor && motor->radius_mm == pose.radius_mm && motor->height_mm == pose.height_mm) {
            m_physicsSystem->reset_creature_avatar(
                motor->avatar_index, position, Velocity(state), state.grounded);
            continue;
        }
        m_registry.remove<C::CreaturePhysicsComponent>(entity);
        const auto handle = m_physicsSystem->create_creature_avatar(
            position, Velocity(state), state.grounded, pose.radius_mm, pose.height_mm);
        try {
            m_registry.emplace<C::CreaturePhysicsComponent>(
                entity, handle, pose.radius_mm, pose.height_mm);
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

// Under wildlife bounds an animal stays in its biomes and out of a full square. Danger and
// thirst may lead it out of its biomes, never into a full square.
bool GameSession::MayRoam(entt::entity entity,
                          const Vec3& from,
                          const Vec3& to,
                          CreatureCounts& counts) {
    if (!m_distantPolicy->Bounds() || CreatureIsDead(entity))
        return true;
    ++m_wildlifeMovementProbes;
    // Admission filled the players' places before movement. Take a census once per
    // player on the first attempted entry and adjust it only on successful moves.
    if (from.x != to.x || from.z != to.z) {
        const auto players = SimulationAnchors();
        for (std::size_t i = 0; i < players.size(); ++i) {
            const auto& player = players[i];
            if (!ActiveRegionLedger::valid_anchor(player) || !NearPlayer(to, player) ||
                NearPlayer(from, player))
                continue;
            counts.near_player.resize(players.size());
            auto& count = counts.near_player[i];
            if (!count) {
                count = 0;
                for (const auto other :
                     m_registry.view<C::CreatureCoarseComponent, C::CreatureRegionComponent>()) {
                    ++m_wildlifeCensusVisits;
                    const auto& owner = m_registry.get<C::CreatureRegionComponent>(other);
                    const auto key = RegionKey{owner.owner_x, owner.owner_z};
                    if (m_registry.get<C::CreatureCoarseComponent>(other).tier ==
                            C::CreatureTier::Full &&
                        m_activeRegionLedger.records().at(key).state == RegionState::Active &&
                        !CreatureIsDead(other) &&
                        NearPlayer(m_registry.get<C::TransformComponent>(other).position, player))
                        ++*count;
                }
            }
            if (*count >= m_distantPolicy->Bounds()->active_near_player)
                return false;
        }
    }
    const auto& creature = m_registry.get<C::CreatureComponent>(entity);
    const auto square = luminumbra::ai::SquareOfPosition(to.x, to.z);
    if (square != luminumbra::ai::SquareOfPosition(from.x, from.z)) {
        // Taken after coarse transfers and births, like the region counts below.
        if (!counts.squares) {
            auto& census = counts.squares.emplace();
            for (const auto other :
                 m_registry.view<C::CreatureComponent, C::CreatureRegionComponent>()) {
                ++m_wildlifeCensusVisits;
                if (!CreatureIsDead(other))
                    m_distantPolicy->Arrive(
                        census,
                        luminumbra::ai::CreatureSquare(m_registry, other),
                        m_registry.get<C::CreatureComponent>(other).is_predator);
            }
        }
        if (!m_distantPolicy->SquareOpen(*counts.squares, square, creature.is_predator))
            return false;
    }
    using Action = luminumbra::ai::CreatureAction;
    const auto action = static_cast<Action>(creature.last_action);
    if (action == Action::Flee || action == Action::Drink)
        return true;
    const WildlifeGround ground(*m_worldSystem, *m_speciesTable, *m_distantPolicy);
    return ground.MayWander(creature.species_id, from.x, from.z, to.x, to.z);
}

bool GameSession::MoveCreature(entt::entity entity, const Vec3& proposed, CreatureCounts& counts) {
    if (!ActiveRegionLedger::valid_anchor(proposed) || proposed.y < -1048576 ||
        proposed.y >= 1048576)
        return false;
    const auto& position = m_registry.get<C::TransformComponent>(entity).position;
    if (Residents::Blocks(PlacedResidents(), position, proposed))
        return false;
    if (!m_registry.all_of<C::CreatureRegionComponent>(entity)) {
        m_registry.patch<C::TransformComponent>(
            entity, [&](auto& transform) { transform.position = proposed; });
        return true;
    }
    auto& owner = m_registry.get<C::CreatureRegionComponent>(entity);
    const RegionKey from{owner.owner_x, owner.owner_z};
    const auto target = ActiveRegionLedger::region_at(proposed);
    if (!MayRoam(entity, position, proposed, counts))
        return false;
    if (from != target) {
        if (!OpenPath(m_activeRegionLedger, from, target, position, proposed))
            return false;
        // Count after coarse transfers and births. Reserve only on arrival,
        // in the stable participant order of each movement lane.
        if (counts.regions.empty()) {
            for (const auto other : m_registry.view<C::CreatureRegionComponent>()) {
                ++m_wildlifeCensusVisits;
                const auto& record = m_registry.get<C::CreatureRegionComponent>(other);
                ++counts.regions[{record.owner_x, record.owner_z}];
            }
        }
        if (counts.regions[target] >= m_distantPolicy->Limits().max_per_region)
            return false;
        --counts.regions.at(from);
        ++counts.regions.at(target);
        owner.owner_x = target.x;
        owner.owner_z = target.z;
    }
    if (counts.squares) {
        const auto left = luminumbra::ai::SquareOfPosition(position.x, position.z);
        const auto entered = luminumbra::ai::SquareOfPosition(proposed.x, proposed.z);
        if (left != entered && !CreatureIsDead(entity)) {
            const bool hunts = m_registry.get<C::CreatureComponent>(entity).is_predator;
            m_distantPolicy->Leave(*counts.squares, left, hunts);
            m_distantPolicy->Arrive(*counts.squares, entered, hunts);
        }
    }
    if (!counts.near_player.empty() && !CreatureIsDead(entity)) {
        const auto players = SimulationAnchors();
        for (std::size_t i = 0; i < counts.near_player.size(); ++i) {
            auto& count = counts.near_player[i];
            if (!count)
                continue;
            const bool inside = NearPlayer(proposed, players[i]);
            if (inside != NearPlayer(position, players[i])) {
                if (inside)
                    ++*count;
                else if (*count)
                    --*count;
            }
        }
    }
    if (position != proposed) {
        m_registry.patch<C::TransformComponent>(
            entity, [&](auto& transform) { transform.position = proposed; });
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
        // A flyer in the air, or one that touched down this tick, is placed by the flight step:
        // the capsule follows the creature instead of the creature following the capsule.
        const auto* flight = m_registry.try_get<C::CreatureFlightComponent>(entity);
        if (flight && (C::CreatureIsAirborne(flight) || flight->mode_ticks == 0)) {
            m_physicsSystem->reset_creature_avatar(
                handle,
                m_registry.get<C::TransformComponent>(entity).position,
                Velocity(state),
                state.grounded);
            continue;
        }
        // The wish is an adult velocity; the stage speed is applied here, once.
        const float stage = luminumbra::ai::GrowthSpeedOf(
            m_registry, entity, m_speciesTable.get(), m_reproductionTuning.NaturalLifetimes());
        m_physicsSystem->step_creature_avatar(handle,
                                              {creature.wish_x * stage, creature.wish_z * stage},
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

void GameSession::StepCreatureFlight(luminumbra::ai::CreatureTickAdmission* admission,
                                     bool persistent,
                                     CreatureCounts& counts) {
    if (!m_speciesTable || !m_worldSystem)
        return;
    luminumbra::ai::FlightTerrain terrain;
    terrain.ground = [this](float x, float z) {
        return m_worldSystem->GetTerrainHeightAt(x, z);
    };
    terrain.water = [this](float x, float z) {
        return m_worldSystem->WaterLevelAt(x, z);
    };
    if (m_weatherSystem) {
        terrain.precipitation = [this](float x, float z) {
            return m_weatherSystem->PrecipitationAt(Vec3{x, 0.0f, z});
        };
    }
    std::function<bool(entt::entity, const Vec3&)> move;
    if (persistent || !PlacedResidents().empty()) {
        move = [this, &counts](entt::entity entity, const Vec3& proposed) {
            return MoveCreature(entity, proposed, counts);
        };
    }
    luminumbra::ai::RunCreatureFlightOnTick(m_registry,
                                            static_cast<float>(m_simulationClock.fixed_dt()),
                                            m_speciesTable.get(),
                                            terrain,
                                            admission,
                                            persistent,
                                            move,
                                            m_reproductionTuning.NaturalLifetimes());
}

void GameSession::RestoreFlightAltitude(entt::entity entity) {
    const auto* flight = m_registry.try_get<C::CreatureFlightComponent>(entity);
    if (!C::CreatureIsAirborne(flight) || !m_speciesTable || !m_worldSystem)
        return;
    const auto* species =
        m_speciesTable->Find(m_registry.get<C::CreatureComponent>(entity).species_id);
    if (!species || !species->flight)
        return;
    luminumbra::ai::FlightTerrain terrain;
    terrain.ground = [this](float x, float z) {
        return m_worldSystem->GetTerrainHeightAt(x, z);
    };
    terrain.water = [this](float x, float z) {
        return m_worldSystem->WaterLevelAt(x, z);
    };
    m_registry.patch<C::TransformComponent>(entity, [&](auto& transform) {
        auto& position = transform.position;
        position.y = luminumbra::ai::FlightHeightAt(
            *species->flight, terrain, flight->agl, position.x, position.z);
    });
}

} // namespace Luminumbra::world
