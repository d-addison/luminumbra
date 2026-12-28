#pragma once

#include "CreatureReproductionSystem.h"
#include "CreatureSquare.h"
#include "DistantPolicy.h"
#include "components/InstinctComponents.h"
#include "components/ThirstComponents.h"
#include "core/JobSystem.h"
#include "core/SimulationClock.h"
#include "world/RegionRng.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <tuple>
#include <vector>

namespace luminumbra::ai {

// Whether a species may go from one place to another, in millimetres. Empty allows every step.
using CoarseGround = std::function<bool(std::uint16_t species,
                                        std::int64_t from_x_mm,
                                        std::int64_t from_z_mm,
                                        std::int64_t to_x_mm,
                                        std::int64_t to_z_mm)>;

namespace coarse_detail {
namespace C = Luminumbra::Components;
using Luminumbra::world::ActiveRegionLedger;
using Luminumbra::world::RegionKey;
using Luminumbra::world::RegionRng;
using Luminumbra::world::RegionRngTag;
using Luminumbra::world::RegionState;

inline constexpr std::uint32_t kPpm = 1000000;
inline constexpr std::int64_t kRegionMm = 512000;
inline constexpr std::int64_t kCourtshipMm = 2600;

template<typename T>
T Increment(T value) {
    return value == std::numeric_limits<T>::max() ? value : value + 1;
}

inline std::uint32_t Later(std::uint32_t age, std::uint32_t elapsed) {
    return age + std::min(elapsed, std::numeric_limits<std::uint32_t>::max() - age);
}

inline std::uint32_t Pressure(float value) {
    if (!(value >= 0 && value <= 1))
        throw std::invalid_argument("Invalid coarse creature pressure");
    return static_cast<std::uint32_t>(static_cast<double>(value) * kPpm + 0.5);
}

struct Step {
    entt::entity entity;
    std::uint64_t id;
    RegionKey owner;
    std::uint16_t species;
    const DistantCreatureRules& rules;
    C::CreatureCoarseComponent next;
    std::int64_t distance;
    bool ready;
    bool female;
    bool predator;
    bool dies = false;
    unsigned direction = 0;
    bool evaluated = false;
    // Natural lifetimes: the ticks this step covers. Zero follows the policy's own cadences.
    std::uint32_t elapsed = 0;
    std::uint32_t age = 0;
    std::uint32_t lifespan = kEndlessLifespan;
    bool bred = false;
    bool grown = false;
};

inline Step Project(const entt::registry& registry,
                    entt::entity entity,
                    const DistantPolicy& policy,
                    const ReproductionTuning& tuning,
                    const ActiveRegionLedger& ledger) {
    const auto& region = registry.get<C::CreatureRegionComponent>(entity);
    const auto& creature = registry.get<C::CreatureComponent>(entity);
    const auto& c = registry.get<C::CreatureCoarseComponent>(entity);
    const auto inside = [](std::int64_t mm, std::int32_t coordinate) {
        const auto lower = static_cast<std::int64_t>(coordinate) * kRegionMm;
        return mm >= lower && mm < lower + kRegionMm;
    };
    if (!inside(c.x_mm, region.owner_x) || !inside(c.z_mm, region.owner_z) ||
        c.y_mm < -1048576000 || c.y_mm >= 1048576000 || c.hunger_ppm > kPpm ||
        c.thirst_ppm > kPpm || std::any_of(c.needs.begin(), c.needs.end(), [](const auto& n) {
            return n.pressure_ppm > kPpm;
        }))
        throw std::invalid_argument("Invalid coarse creature projection");
    const auto& rules = *policy.Find(creature.species_id); // roster admitted by TryAdd
    const auto* genome = registry.try_get<C::CreatureGenomeComponent>(entity);
    // Readiness is a previous-state decision. This step's needs and travel cannot change it.
    const bool natural =
        tuning.NaturalLifetimes() && !rules.lifespan_cadences && !rules.reproduce_cadences;
    // Distant animals do not breed on needs that nothing advances or satisfies out there.
    const bool content =
        !rules.coarse_need_rate_ppm ||
        (genome && c.hunger_ppm <= Pressure(genome->hunger_threshold) && c.thirst_ppm <= 300000);
    const bool ready =
        natural ? genome && content && !genome->reproduce_cooldown &&
                      LifeStageOf(genome->age_ticks, tuning.maturity_ticks) != LifeStage::Young &&
                      creature.stamina >= tuning.healthy_stamina
                : genome && !creature.is_predator && rules.reproduce_cadences &&
                      c.age_cadences >= 90 && c.reproduce_cadences >= rules.reproduce_cadences &&
                      !c.reproduce_cooldown_cadences &&
                      c.hunger_ppm <= Pressure(genome->hunger_threshold) &&
                      c.thirst_ppm <= 300000 && Pressure(creature.stamina) >= 500000;

    std::int64_t distance = rules.coarse_travel_m_per_cadence * 1000;
    // The unauthored continuation oracle already sends explicit kinematic requests.
    // Authored zero travel always disables motion, even with a pending destination.
    if (!policy.Authored() && c.travel_pending) {
        if (!std::isfinite(creature.move_speed) || creature.move_speed < 0)
            throw std::invalid_argument("Invalid creature speed");
        const auto metres = std::min(
            creature.move_speed / static_cast<float>(core::SimulationClock::kCanonicalTickRateHz),
            512.0f);
        distance = static_cast<std::int64_t>(static_cast<double>(metres) * 1000);
    }
    Step step{entity,
              region.persistent_id,
              {region.owner_x, region.owner_z},
              creature.species_id,
              rules,
              c,
              distance,
              ready,
              genome && genome->female,
              creature.is_predator};
    if (natural) {
        // A region that was frozen meanwhile does not make up for the time.
        const auto shift = ledger.records().at(step.owner).cadence_shift;
        step.elapsed = static_cast<std::uint32_t>(
            std::min(ledger.tick() - region.region_stamp, std::uint64_t{1} << shift));
        if (const auto* mortal = registry.try_get<C::MortalComponent>(entity)) {
            step.age = mortal->age_ticks;
            step.lifespan = mortal->lifespan_ticks;
            step.grown = LifeStageOf(step.age, tuning.maturity_ticks) != LifeStage::Young;
        }
    }
    return step;
}

inline void Evaluate(Step& step, std::uint64_t seed, std::uint64_t tick) {
    auto& c = step.next;
    const auto grow = [&](std::uint32_t& pressure) {
        pressure += std::min(kPpm - pressure, step.rules.coarse_need_rate_ppm);
    };
    grow(c.hunger_ppm);
    grow(c.thirst_ppm);
    for (auto& need : c.needs)
        grow(need.pressure_ppm);
    c.age_cadences = Increment(c.age_cadences);
    c.reproduce_cadences = Increment(c.reproduce_cadences);
    if (c.reproduce_cooldown_cadences)
        --c.reproduce_cooldown_cadences;
    step.dies = step.elapsed ? step.lifespan != kEndlessLifespan &&
                                   std::uint64_t{step.age} + step.elapsed >= step.lifespan
                             : step.rules.lifespan_cadences &&
                                   c.age_cadences >= step.rules.lifespan_cadences;
    if (step.dies)
        step.ready = false;
    if (!step.ready || !step.female)
        c.courting_cadences = 0;

    if (!step.dies && step.distance) {
        if (!c.travel_pending) {
            const RegionRng rng(seed, step.owner, RegionRngTag::CreatureTravel, tick, step.id);
            step.direction = static_cast<unsigned>(rng.draw(0) & 3);
        } else if (step.owner.x != c.destination_x) {
            step.direction = c.destination_x > step.owner.x ? 0 : 1;
        } else if (step.owner.z != c.destination_z) {
            step.direction = c.destination_z > step.owner.z ? 2 : 3;
        } else {
            c.travel_pending = false;
            step.distance = 0;
        }
    }
    step.evaluated = true;
}

inline void EvaluateAll(std::vector<Step>& steps,
                        std::uint64_t seed,
                        std::uint64_t tick,
                        Luminumbra::JobSystem* pool) {
    // Never wait on our own worker. A rejected batch (pool shutdown) falls back inline.
    if (pool && !pool->is_current_worker() && steps.size() > 1) {
        const auto count = std::min(steps.size(), pool->get_runtime_stats().worker_count);
        std::vector<Luminumbra::Job> tasks;
        for (std::size_t lane = 0; lane < count; ++lane) {
            tasks.emplace_back([&steps, lane, count, seed, tick] {
                for (auto i = lane; i < steps.size(); i += count)
                    Evaluate(steps[i], seed, tick);
            });
        }
        pool->wait(pool->dispatch_batch(tasks));
    }
    for (auto& step : steps)
        if (!step.evaluated)
            Evaluate(step, seed, tick);
}

// Bucket ready males by previous owner, species and integer cell. Search only
// neighboring cells. Distance wins first, then persistent ID across cell ties.
using Cell = std::tuple<RegionKey, std::uint16_t, std::int64_t, std::int64_t>;
using Mates = std::map<Cell, std::vector<Step*>>;

// Distant animals take a few long straight steps, which almost never end beside each other.
// Under natural lifetimes any partner in the region counts as found. One cell holds them all.
inline Cell CellOf(const Step& step) {
    const auto size = step.elapsed ? kRegionMm * 65536 : kCourtshipMm;
    return {step.owner, step.species, step.next.x_mm / size, step.next.z_mm / size};
}

inline Step* Mate(const Step& mother, const Mates& males) {
    Step* best = nullptr;
    auto limit =
        mother.elapsed ? std::numeric_limits<std::int64_t>::max() : kCourtshipMm * kCourtshipMm;
    const auto cell = CellOf(mother);
    const auto& c = mother.next;
    for (int x = -1; x <= 1; ++x) {
        for (int z = -1; z <= 1; ++z) {
            const auto it = males.find(
                {mother.owner, mother.species, std::get<2>(cell) + x, std::get<3>(cell) + z});
            if (it == males.end())
                continue;
            for (auto* male : it->second) {
                if (!male->ready)
                    continue;
                // Both coordinates are in one 512 m region.
                const auto dx = c.x_mm - male->next.x_mm;
                const auto dz = c.z_mm - male->next.z_mm;
                const auto distance = dx * dx + dz * dz;
                if (distance < limit || (distance == limit && (!best || male->id < best->id))) {
                    best = male;
                    limit = distance;
                }
            }
        }
    }
    return best;
}

inline float Metres(std::int64_t mm, std::int32_t coordinate) {
    // At large coordinates boundary - 1 mm may round into the next owner.
    const auto lower = static_cast<float>(coordinate) * 512;
    return std::clamp(static_cast<float>(static_cast<double>(mm) / 1000),
                      lower,
                      std::nextafter(lower + 512, lower));
}

// Settles a step that has already moved its projection. A full square or ground on which the
// species does not live sends it back and ends its journey, so the next step turns elsewhere.
inline bool Enter(Step& step,
                  std::int64_t from_x,
                  std::int64_t from_z,
                  const DistantPolicy& policy,
                  const CoarseGround& ground,
                  DistantPopulation& counts) {
    if (!policy.Bounds() && !ground)
        return true;
    auto& c = step.next;
    const auto from = DistantPolicy::SquareAt(from_x, from_z);
    const auto to = DistantPolicy::SquareAt(c.x_mm, c.z_mm);
    if ((policy.Bounds() && from != to && !policy.SquareOpen(counts, to, step.predator)) ||
        (ground && !ground(step.species, from_x, from_z, c.x_mm, c.z_mm))) {
        c.x_mm = from_x;
        c.z_mm = from_z;
        c.travel_pending = false;
        c.destination_x = step.owner.x;
        c.destination_z = step.owner.z;
        return false;
    }
    if (policy.Bounds() && from != to) {
        policy.Leave(counts, from, step.predator);
        policy.Arrive(counts, to, step.predator);
    }
    return true;
}

inline void Travel(Step& step,
                   const ActiveRegionLedger& ledger,
                   const DistantPolicy& policy,
                   const CoarseGround& ground,
                   DistantPopulation& counts) {
    if (step.dies || !step.distance)
        return;
    auto& c = step.next;
    const auto from_x = c.x_mm;
    const auto from_z = c.z_mm;
    const bool east_west = step.direction < 2;
    const bool positive = (step.direction & 1) == 0;
    auto& position = east_west ? c.x_mm : c.z_mm;
    const auto start = east_west ? step.owner.x : step.owner.z;
    const auto lower = static_cast<std::int64_t>(start) * kRegionMm;
    position += positive ? step.distance : -step.distance;
    // The policy bounds the allowance to one region width. At most one border can be crossed.
    if (position >= lower && position < lower + kRegionMm) {
        Enter(step, from_x, from_z, policy, ground, counts);
        return;
    }
    auto destination = step.owner;
    auto& coordinate = east_west ? destination.x : destination.z;
    coordinate += positive ? 1 : -1;
    const bool valid = coordinate >= -32768 && coordinate < 32768;
    const auto it = ledger.records().find(destination);
    const bool open =
        it == ledger.records().end() ? !policy.Authored() : it->second.state != RegionState::Frozen;
    const auto key = std::pair{destination.x, destination.z};
    if (!valid || !open || counts.regions[key] >= policy.Limits().max_per_region) {
        position = positive ? lower + kRegionMm - 1 : lower;
        if (!Enter(step, from_x, from_z, policy, ground, counts))
            return;
        if (!c.travel_pending && valid) {
            c.travel_pending = true;
            c.destination_x = destination.x;
            c.destination_z = destination.z;
        }
        return;
    }
    if (!Enter(step, from_x, from_z, policy, ground, counts))
        return;
    --counts.regions.at({step.owner.x, step.owner.z});
    ++counts.regions[key];
    step.owner = destination;
    if (step.owner == RegionKey{c.destination_x, c.destination_z})
        c.travel_pending = false;
    if (!c.travel_pending) {
        c.destination_x = destination.x;
        c.destination_z = destination.z;
    }
}

struct Pair {
    Step* mother;
    Step* father;
    std::int64_t x_mm;
    std::int64_t z_mm;
    float y;
};

// A young predator counts from birth. Reserve the nearest free edge of an adjacent
// square in its own region if it cannot share its parent's square.
inline bool PlaceBirth(Pair& pair,
                       const DistantPolicy& policy,
                       const DistantPopulation& counts,
                       const BirthGround& ground) {
    const auto& mother = *pair.mother;
    const auto key = mother.owner;
    const auto x = pair.x_mm;
    const auto z = pair.z_mm;
    const bool hunter = mother.predator && mother.elapsed;
    std::int64_t best = kRegionMm;
    const auto consider = [&](std::int64_t tx, std::int64_t tz) {
        const auto distance = std::abs(tx - x) + std::abs(tz - z);
        const auto inside = [](std::int64_t mm, std::int32_t region) {
            return mm >= region * kRegionMm && mm < (region + 1LL) * kRegionMm;
        };
        if (distance >= best || !inside(tx, key.x) || !inside(tz, key.z) ||
            !policy.SquareOpen(counts, DistantPolicy::SquareAt(tx, tz), hunter))
            return;
        float y = pair.y;
        if (ground && !ground(mother.species, Metres(tx, key.x), Metres(tz, key.z), y))
            return;
        best = distance;
        pair.x_mm = tx;
        pair.z_mm = tz;
        pair.y = y;
    };
    consider(x, z);
    if (best && hunter && policy.Bounds()) {
        constexpr auto side = WildlifeBounds::kSquareMm;
        const auto [sx, sz] = DistantPolicy::SquareAt(x, z);
        consider(sx * side - 1000, z);
        consider((sx + 1) * side + 1000, z);
        consider(x, sz * side - 1000);
        consider(x, (sz + 1) * side + 1000);
    }
    return best != kRegionMm;
}

inline std::vector<Pair> ReserveBirths(std::vector<Step>& steps,
                                       const DistantPolicy& policy,
                                       DistantPopulation& counts,
                                       RegionHerds& herds,
                                       const BirthGround& ground = {}) {
    std::vector<Pair> pairs;
    Mates males;
    for (auto& step : steps)
        if (step.ready && !step.female)
            males[CellOf(step)].push_back(&step);

    // Under natural lifetimes the last grown animal of its sex in a region does not wait in vain:
    // its partner passed through from outside the region. The child then takes after it alone.
    std::set<std::tuple<RegionKey, std::uint16_t, bool>> grown;
    for (const auto& step : steps)
        if (step.grown && !step.dies)
            grown.insert({step.owner, step.species, step.female});

    for (auto& mother : steps) {
        const bool alone = mother.grown && policy.Founds(mother.species) &&
                           !grown.contains({mother.owner, mother.species, !mother.female});
        if (!mother.ready || (!mother.female && !alone))
            continue;
        auto& c = mother.next;
        auto* father = alone ? &mother : Mate(mother, males);
        if (!father) {
            c.courting_cadences = 0;
            continue;
        }
        father->ready = false;
        c.courting_cadences = Increment(c.courting_cadences);
        const auto key = mother.owner;
        Pair pair{&mother, father, c.x_mm, c.z_mm, static_cast<float>(c.y_mm * 0.001)};
        if ((c.courting_cadences < 3 && !alone) ||
            (mother.elapsed && !policy.RoomToBreed(counts, herds, mother.species, key.x, key.z)) ||
            !PlaceBirth(pair, policy, counts, ground) ||
            !policy.TryAdd(counts, mother.species, key.x, key.z))
            continue;
        policy.Arrive(counts,
                      DistantPolicy::SquareAt(pair.x_mm, pair.z_mm),
                      mother.predator && mother.elapsed);
        ++herds[{key.x, key.z, mother.species}];

        pairs.push_back(pair);
        for (auto* parent : {&mother, father}) {
            parent->next.reproduce_cadences = 0;
            parent->next.courting_cadences = 0;
            parent->bred = true;
            parent->next.reproduce_cooldown_cadences = parent->rules.reproduce_cadences;
        }
    }
    return pairs;
}

inline CreatureBirth Inherit(const Pair& pair,
                             const entt::registry& registry,
                             const CreatureSpeciesRegistry& species,
                             std::uint64_t seed,
                             std::uint64_t tick,
                             const ReproductionTuning& tuning) {
    const auto& mother = *pair.mother;
    const auto* father = pair.father;
    const auto key = mother.owner;
    const RegionRng stream(seed, key, RegionRngTag::CreatureReproduction, tick, mother.id);
    const auto child_seed = stream.draw(father->id);
    core::DeterministicRng rng(child_seed);
    const auto& a = registry.get<C::CreatureGenomeComponent>(mother.entity);
    const auto& b = registry.get<C::CreatureGenomeComponent>(father->entity);
    const auto maternal = InheritedTraits(a);
    const auto paternal = InheritedTraits(b);
    const auto* definition = species.Find(mother.species);
    if (!definition)
        throw std::invalid_argument("Missing coarse offspring species");
    const auto& ranges = definition->genome_ranges;
    CreatureBirth birth;
    birth.genome = BreedOffspring(maternal, paternal, rng, ranges);
    birth.genome = BreedSensoryInto(birth.genome, maternal, paternal, rng, ranges);
    birth.female = (core::DeterministicRng::mix(child_seed) & 1) == 0;
    birth.generation = Increment(std::max(a.generation, b.generation));
    birth.species_id = mother.species;
    if (mother.elapsed)
        InheritLife(registry, mother.entity, LivesOf(tuning, definition), rng.next_u64(), birth);
    if (mother.elapsed && definition->growth && definition->growth->follow_m &&
        tuning.NaturalLifetimes())
        birth.parent = mother.entity;
    birth.x = Metres(pair.x_mm, key.x);
    birth.y = pair.y;
    birth.z = Metres(pair.z_mm, key.z);
    return birth;
}
} // namespace coarse_detail

// Hands an animal to the distant tier at the place it stands, in millimetres.
inline void DemoteToCoarse(Luminumbra::Components::CreatureCoarseComponent& coarse,
                           const Luminumbra::Vec3& position) {
    const auto millimetres = [](float metres) {
        return static_cast<std::int64_t>(std::floor(static_cast<double>(metres) * 1000.0));
    };
    coarse.tier = Luminumbra::Components::CreatureTier::Coarse;
    coarse.x_mm = millimetres(position.x);
    coarse.y_mm = millimetres(position.y);
    coarse.z_mm = millimetres(position.z);
}

// Stores the needs of a fully simulated animal in its distant state, as parts per million.
inline void CaptureNeeds(const entt::registry& registry,
                         entt::entity entity,
                         Luminumbra::Components::CreatureCoarseComponent& state) {
    namespace C = Luminumbra::Components;
    state.hunger_ppm = coarse_detail::Pressure(registry.get<C::CreatureComponent>(entity).hunger);
    if (const auto* thirst = registry.try_get<C::ThirstComponent>(entity))
        state.thirst_ppm = coarse_detail::Pressure(thirst->thirst);
    if (const auto* needs = registry.try_get<C::NeedsComponent>(entity)) {
        state.needs.clear();
        for (const auto& need : needs->needs)
            state.needs.push_back({need.name, coarse_detail::Pressure(need.pressure)});
    }
}

// Hands a fully simulated animal to the distant tier: its needs and the place it stands. The
// session and anything that drives births without one use this, so both start a distant animal
// the same way.
inline void EnterCoarseTier(entt::registry& registry, entt::entity entity) {
    namespace C = Luminumbra::Components;
    auto& state = registry.get<C::CreatureCoarseComponent>(entity);
    CaptureNeeds(registry, entity, state);
    DemoteToCoarse(state, registry.get<C::TransformComponent>(entity).position);
}

// Gives every animal born in a fully simulated tick the ownership of the region it was born in,
// the same way for the session and for anything that drives births without one. A newborn takes
// its region only after the birth pass, so it never uses a window from before its birth.
// `settle` runs for each one, after its components exist, and decides its first tier.
template<class Settle>
std::size_t AttachNewbornOwnership(entt::registry& registry, std::uint64_t tick, Settle&& settle) {
    namespace C = Luminumbra::Components;
    std::vector<entt::entity> newborns;
    // The one place that decides who is born into a region: only a newborn marked `RegionalBirth`
    // (a stable identity that is not dressing). A session-only newborn also holds an identity and
    // `ReproductionBorn`, but never gains an owner.
    for (const auto entity : registry.view<RegionalBirth, C::SimulationIdentityComponent>(
             entt::exclude<C::CreatureRegionComponent>))
        newborns.push_back(entity);
    for (const auto entity : newborns) {
        const auto id = registry.get<C::SimulationIdentityComponent>(entity).id;
        const auto key = Luminumbra::world::ActiveRegionLedger::region_at(
            registry.get<C::TransformComponent>(entity).position);
        registry.emplace<C::CreatureRegionComponent>(entity, id, key.x, key.z, tick);
        registry.emplace<C::CreatureCoarseComponent>(entity);
        settle(entity);
    }
    return newborns.size();
}

// Read only the sealed roster. Workers touch disjoint integer projections.
// The session thread owns pairing, capacity reservations, EnTT and the allocator.
inline void StepCoarseCreatures(entt::registry& registry,
                                CreatureTickAdmission& admission,
                                const DistantPolicy& policy,
                                const CreatureSpeciesRegistry& species,
                                const ReproductionTuning& tuning,
                                Luminumbra::world::ActiveRegionLedger& ledger,
                                std::uint64_t world_seed,
                                Luminumbra::JobSystem* jobs,
                                std::vector<Luminumbra::world::RegionWork>& work,
                                const CoarseGround& ground = {},
                                const BirthGround& birth_ground = {}) {
    using namespace coarse_detail;
    // Limits cover the complete durable roster, including full, off-due and
    // retained carcass records. Death releases capacity only on actual removal.
    DistantPopulation counts;
    RegionHerds herds;
    std::vector<entt::entity> entities;
    for (const auto e : registry.view<C::CreatureRegionComponent>()) {
        const auto& owner = registry.get<C::CreatureRegionComponent>(e);
        const auto species_id = registry.get<C::CreatureComponent>(e).species_id;
        if (!policy.TryAdd(counts, species_id, owner.owner_x, owner.owner_z))
            throw std::invalid_argument("Invalid coarse creature population");
        if (!DecompIsDead(registry, e))
            ++herds[{owner.owner_x, owner.owner_z, species_id}];
        if (policy.Bounds() && !DecompIsDead(registry, e))
            policy.Arrive(counts,
                          CreatureSquare(registry, e),
                          registry.get<C::CreatureComponent>(e).is_predator);
        if (admission.AllowsCoarse(e) && owner.region_stamp < ledger.tick())
            entities.push_back(e);
    }
    if (entities.empty())
        return;
    OrderCreatureParticipants(registry, entities, true);
    std::map<RegionKey, std::uint64_t> updates;
    std::set<entt::entity> corpses;
    std::vector<Step> steps;
    steps.reserve(entities.size());
    for (const auto e : entities) {
        const auto& owner = registry.get<C::CreatureRegionComponent>(e);
        if (DecompIsDead(registry, e)) {
            const auto* decay = registry.try_get<C::DecayComponent>(e);
            if (!decay || decay->fully_decomposed)
                continue;
            corpses.insert(e);
        } else {
            const auto* kind = species.Find(registry.get<C::CreatureComponent>(e).species_id);
            const auto* life = registry.try_get<C::MortalComponent>(e);
            auto step = Project(registry, e, policy, LivesOf(tuning, kind, life), ledger);
            if (step.elapsed)
                step.distance =
                    step.distance * SimGrowthOf(tuning.NaturalLifetimes(), kind, life).speed / 1000;
            steps.push_back(std::move(step));
        }
        ++updates[{owner.owner_x, owner.owner_z}];
    }
    EvaluateAll(steps, world_seed, ledger.tick(), jobs);
    // Follow from the pre-travel positions. The ordinary travel pass still owns every
    // habitat, square and region reservation, including attempts to cross a border.
    for (auto& step : steps) {
        const auto* genome = registry.try_get<C::CreatureGenomeComponent>(step.entity);
        if (!step.elapsed || step.grown || step.dies || !genome ||
            !registry.valid(genome->parent) || DecompIsDead(registry, genome->parent))
            continue;
        const auto* kind = species.Find(step.species);
        if (!kind || !kind->growth || !kind->growth->follow_m || !tuning.NaturalLifetimes())
            continue;
        const auto& at = registry.get<C::TransformComponent>(genome->parent).position;
        const auto dx = static_cast<std::int64_t>(at.x * 1000.0) - step.next.x_mm;
        const auto dz = static_cast<std::int64_t>(at.z * 1000.0) - step.next.z_mm;
        const auto gap = std::max(std::abs(dx), std::abs(dz));
        const auto follow_mm = static_cast<std::int64_t>(kind->growth->follow_m) * 1000;
        step.distance = std::min(step.distance, std::max<std::int64_t>(0, gap - follow_mm / 2));
        step.direction = std::abs(dx) >= std::abs(dz) ? (dx >= 0 ? 0u : 1u) : (dz >= 0 ? 2u : 3u);
    }
    // Births reserve their mother's previous location first. Both reservation
    // passes use persistent ID order, independent of worker completion order.
    const auto pairs = ReserveBirths(steps, policy, counts, herds, birth_ground);
    if (pairs.size() > ActiveRegionLedger::kPersistentIdLimit - ledger.next_persistent_id())
        throw std::length_error("Coarse offspring identity allocation refused");
    std::vector<CreatureBirth> births;
    births.reserve(pairs.size());
    for (const auto& pair : pairs)
        births.push_back(Inherit(pair, registry, species, world_seed, ledger.tick(), tuning));
    for (std::size_t i = 0; i < births.size(); ++i) {
        auto& birth = births[i];
        const auto key = pairs[i].mother->owner;
        if (!ledger.allocate_creature_id(key, policy.Identity(), birth.identity))
            throw std::length_error("Coarse offspring identity allocation refused");
        const auto child = CreateCreatureOffspring(registry, birth, tuning);
        registry.emplace<C::CreatureRegionComponent>(
            child, birth.identity, key.x, key.z, ledger.tick());
        auto& state = registry.emplace<C::CreatureCoarseComponent>(child);
        state.tier = C::CreatureTier::Coarse;
        state.x_mm = pairs[i].x_mm;
        state.y_mm =
            birth_ground ? static_cast<std::int64_t>(birth.y * 1000.0) : pairs[i].mother->next.y_mm;
        state.z_mm = pairs[i].z_mm;
        state.hunger_ppm = 500000;
        admission.DeferNewborn(child);
        ++updates[key];
    }
    for (auto& step : steps) {
        Travel(step, ledger, policy, ground, counts);
        const auto e = step.entity;
        auto& owner = registry.get<C::CreatureRegionComponent>(e);
        owner = {step.id, step.owner.x, step.owner.z, ledger.tick()};
        if (step.elapsed) {
            if (auto* mortal = registry.try_get<C::MortalComponent>(e))
                mortal->age_ticks = Later(mortal->age_ticks, step.elapsed);
            if (auto* genome = registry.try_get<C::CreatureGenomeComponent>(e)) {
                genome->age_ticks = Later(genome->age_ticks, step.elapsed);
                genome->reproduce_cooldown =
                    step.bred ? tuning.cooldown_ticks
                              : genome->reproduce_cooldown -
                                    std::min(genome->reproduce_cooldown, step.elapsed);
            }
        }
        if (step.dies) {
            registry.get<C::CreatureComponent>(e).eaten = true;
            if (auto* mortal = registry.try_get<C::MortalComponent>(e))
                mortal->dead = 1;
        } else if (step.distance) {
            registry.patch<C::TransformComponent>(e, [&](auto& transform) {
                transform.position.x = Metres(step.next.x_mm, step.owner.x);
                transform.position.z = Metres(step.next.z_mm, step.owner.z);
            });
        }
        registry.get<C::CreatureCoarseComponent>(e) = std::move(step.next);
    }
    // Only corpses already dead at capture receive one ordinary decay step.
    if (!corpses.empty()) {
        RunDecompositionOnTick(registry, ledger.tick(), nullptr, {}, &corpses);
        for (const auto e : corpses)
            registry.get<C::CreatureRegionComponent>(e).region_stamp = ledger.tick();
    }
    for (const auto& [key, count] : updates)
        work.push_back({.key = key, .entity_updates = count});
}
} // namespace luminumbra::ai
