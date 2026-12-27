#pragma once

// Creature evolution: CREATURE EVOLUTION via SEXUAL reproduction. Makes the ecology generational
// AND requires a MALE + a FEMALE to find each other and COURT before a baby is born:
//   * a "ready" creature (mature, well-fed, healthy, off cooldown) SEEKS the nearest ready
//     opposite-sex mate (RunMateSeekingOnTick — runs BEFORE the physics bridge so the steer
//     becomes real movement),
//   * once a ready pair is adjacent for the courtship duration, ONE offspring is born from a
//     deterministic blend-crossover of BOTH parents' genomes (RunMatingResolveOnTick — runs
//     AFTER the bridge, on the settled positions),
//   * caught prey (CreatureComponent.eaten) die and never breed -> natural selection.
//
// DETERMINISM (sim path -> world_hash once wired): id-ordered traversal; the per-birth RNG is
// seeded ONLY from integers (offset + parent ids + tick) -> no wall-clock/std::random, the
// Gaussian mutation is the libm-free Irwin-Hall one. Mate search uses a PRE snapshot so the
// result is order-independent; births are collected then created after the read pass so the
// view is never invalidated. run==replay holds.
//
// GATING: a creature only mates if it carries a CreatureGenomeComponent (the opt-in). A world
// whose creatures carry NO genome — and any world with NO creatures — does nothing, so the
// canonical NetworkStateHash baseline stays byte-identical.
//
// SEED OFFSET REGISTRY: wind+11, weather+12/13, aether+14, plant+15 taken; CREATURE
// REPRODUCTION CLAIMS +16. Recorded here and at the GameSession wire site.

#include "CreatureBehaviours.h"
#include "CreatureSquare.h"
#include "CreatureTickAdmission.h"
#include "DecompositionSystem.h"
#include "DistantPolicy.h"
#include "LifeStage.h"
#include "MateSpatialIndex.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <utility>
#include <vector>

#include <entt/entity/registry.hpp>

#include "CreatureBrainSystem.h" // shared participant ordering and CreatureAction
#include "CreatureGenome.h"
#include "CreatureSpeciesRegistry.h"
#include "UtilityAI.h" // utility_clamp01

#include "../components/CoreComponents.h"
#include "../components/CreatureComponents.h"
#include "../components/DecayComponents.h"
#include "../components/InstinctComponents.h" // PerceptionComponent ( sensory phenotype)
#include "../components/MortalComponents.h"
#include "../core/DeterministicMath.h"
#include "../core/DeterministicRng.h"
#include "../simulation/SimulationIdentity.h"

namespace luminumbra::ai {

namespace Comp = ::Luminumbra::Components;
namespace dm = ::Luminumbra::DeterministicMath;

inline constexpr std::uint64_t kReproSeedOffset = 16ull;

// Only offspring participate in newborn carcass cleanup. Regional snapshots
// preserve this marker so reopening cannot change a carcass's lifetime.
// Legacy replay recreates it by re-simulating births.
struct ReproductionBorn {};

// Marks a birth made under the durable regional roster. Only these newborns join it;
// a session-only newborn keeps its shared-cursor identity and never gains an owner.
struct RegionalBirth {};

struct NewbornCarcassCleanupStats {
    std::size_t visited = 0;
    std::size_t reference_visits = 0;
    std::size_t genome_visits = 0;
    std::size_t removed = 0;
};

// Call once at the tick publication boundary, after consumers and staged foliage
// commit. No consumer may retain a registry view/reference across that boundary.
inline NewbornCarcassCleanupStats CleanupNewbornCarcasses(entt::registry& reg) {
    NewbornCarcassCleanupStats stats;
    const auto born = reg.view<ReproductionBorn, Comp::DecayComponent>();
    if (born.begin() == born.end()) {
        return stats;
    }
    struct Scratch {
        struct Retiring {};
        // At most one handle per reproduction-born entity (EnTT entity-mask bound).
        // Capacity is reused; unrelated world entities are never staged or visited.
        std::vector<entt::entity> finished;
        entt::storage<Retiring> membership;
    };
    auto* scratch = reg.ctx().find<Scratch>();
    if (!scratch) {
        scratch = &reg.ctx().emplace<Scratch>();
    }
    auto& finished = scratch->finished;
    finished.clear();
    scratch->membership.clear();
    for (const auto entity : born) {
        ++stats.visited;
        const auto& decay = born.get<Comp::DecayComponent>(entity);
        if (decay.fully_decomposed != 0 &&
            decay.nutrient_released_milli == kNutrientPerCorpseMilli && DecompIsDead(reg, entity)) {
            finished.push_back(entity);
            scratch->membership.emplace(entity);
        }
    }
    if (finished.empty()) {
        return stats;
    }
    std::sort(finished.begin(), finished.end(), [](entt::entity left, entt::entity right) {
        return entt::to_integral(left) < entt::to_integral(right);
    });
    const auto retiring = [&](entt::entity entity) {
        return scratch->membership.contains(entity);
    };
    // Sweep only reference-bearing component pools, once per nonempty retirement
    // batch. Nested work is bounded by their stored actions/children, with no copies.
    for (const auto entity : reg.view<Comp::CreatureGenomeComponent>()) {
        ++stats.genome_visits;
        auto& genome = reg.get<Comp::CreatureGenomeComponent>(entity);
        if (genome.parent != entt::null && retiring(genome.parent))
            genome.parent = entt::null;
    }
    for (const auto entity : reg.view<Comp::SensesComponent>()) {
        ++stats.reference_visits;
        auto& senses = reg.get<Comp::SensesComponent>(entity);
        for (auto* target :
             {&senses.nearest_food_source, &senses.nearest_water_source, &senses.nearest_threat}) {
            if (retiring(*target)) {
                *target = entt::null;
            }
        }
    }
    for (const auto entity : reg.view<Comp::ActionPlanComponent>()) {
        ++stats.reference_visits;
        for (auto& action : reg.get<Comp::ActionPlanComponent>(entity).plan) {
            ++stats.reference_visits;
            if (retiring(action.target)) {
                action.target = entt::null;
            }
        }
    }
    for (const auto entity : reg.view<Comp::HierarchyComponent>()) {
        ++stats.reference_visits;
        auto& hierarchy = reg.get<Comp::HierarchyComponent>(entity);
        if (retiring(hierarchy.parent)) {
            hierarchy.parent = entt::null;
        }
        std::erase_if(hierarchy.children, [&](entt::entity child) {
            ++stats.reference_visits;
            return retiring(child);
        });
    }
    auto* admission = reg.ctx().find<CreatureTickAdmission>();
    for (const auto entity : finished) {
        if (admission) {
            admission->Forget(entity);
        }
        // The session's on_destroy hook releases the avatar and frozen collision
        // body while the entity and all other components still exist. Render and
        // mate indexes are rebuilt from live views.
        reg.remove<Comp::CreaturePhysicsComponent>(entity);
        reg.destroy(entity);
        ++stats.removed;
    }
    finished.clear();
    scratch->membership.clear();
    return stats;
}

// Eligibility: mature, healthy, well-fed, off cooldown, alive (and prey — predators don't
// breed in this slice; the heritable population being selected on is the prey).
inline constexpr std::uint32_t kReproMaturityTicks = 90;  // ~3s @ 30Hz
inline constexpr std::uint32_t kReproCooldownTicks = 300; // ~10s @ 30Hz after a birth
inline constexpr float kReproHealthyStamina = 0.5f;
// Mate search + courtship geometry.
inline constexpr float kMateSeekRadius = 45.0f;      // can sense a mate this far
inline constexpr float kCourtshipRadius = 2.6f;      // must be this close to court
inline constexpr std::uint32_t kCourtshipTicks = 90; // time together before a baby (~3s)
inline constexpr float kReproSpawnRadius = 1.2f;     // newborn appears beside the pair

struct CreatureReproductionStats {
    int born = 0;     // offspring created this tick
    int courting = 0; // ready females currently adjacent to a ready male
    // Const result diagnostic: identity lookups in the admitted ordering pass.
    std::size_t identity_visits = 0;
    // Const diagnostic: spatial candidates examined (both sexes in seeking, males in resolve).
    std::size_t mate_candidate_visits = 0;
    // Const diagnostic: creature entries visited by the capacity census (zero without ready
    // females).
    std::size_t population_visits = 0;
};

// Full-control tuning. Existing scalar fields resolve from SystemConfig
// sim.reproduction. Tick fields are integer; the float-valued config params are cast on resolve.
struct ReproductionTuning {
    std::uint32_t maturity_ticks = kReproMaturityTicks;
    std::uint32_t cooldown_ticks = kReproCooldownTicks;
    std::uint32_t courtship_ticks = kCourtshipTicks;
    float healthy_stamina = kReproHealthyStamina;
    float mate_seek_radius = kMateSeekRadius;
    float courtship_radius = kCourtshipRadius;
    float spawn_radius = kReproSpawnRadius;
    // Fixed shipping defaults, also available to synthetic herds through this tuning API.
    // No additional config/hash slots: 48 is four times the default initial herd of 12.
    std::uint32_t species_capacity = 48;
    std::uint32_t lifespan_ticks = 108000; // of every newborn without natural lifetimes
    // Natural lifetimes, on when the minimum is not zero: each animal gets its own lifespan in
    // this range, founders start at mixed ages, and distant animals age, breed and die by the
    // same rules as near ones.
    std::uint32_t lifespan_min_ticks = 0;
    std::uint32_t lifespan_max_ticks = 0;
    std::uint32_t old_age_percent = 75; // of its own lifespan
    [[nodiscard]] bool NaturalLifetimes() const {
        return lifespan_min_ticks != 0;
    }
};

[[nodiscard]] inline ReproductionTuning LivesOf(ReproductionTuning tuning,
                                                const CreatureSpecies* species,
                                                const Comp::MortalComponent* life = nullptr) {
    if (species && species->growth && tuning.NaturalLifetimes()) {
        const auto& profile = *species->growth;
        tuning.lifespan_min_ticks = profile.Lifetime(tuning.lifespan_min_ticks);
        tuning.lifespan_max_ticks = profile.Lifetime(tuning.lifespan_max_ticks);
        if (life && life->lifespan_ticks != kEndlessLifespan) {
            tuning.maturity_ticks = profile.Maturity(life->lifespan_ticks);
            tuning.old_age_percent = profile.old_percent;
        }
    }
    return tuning;
}

// The life of an animal that a new world starts with.
[[nodiscard]] inline StartingLife DrawStartingLife(const ReproductionTuning& t,
                                                   std::uint64_t seed) {
    if (!t.NaturalLifetimes())
        return {.lifespan_ticks = t.lifespan_ticks};
    return DrawStartingLife(t.lifespan_min_ticks, t.lifespan_max_ticks, t.cooldown_ticks, seed);
}

// The life stage of any creature, near or distant.
[[nodiscard]] inline LifeStage
LifeStageOf(const entt::registry& registry, entt::entity entity, const ReproductionTuning& t) {
    const auto* genome = registry.try_get<Comp::CreatureGenomeComponent>(entity);
    const auto* mortal = registry.try_get<Comp::MortalComponent>(entity);
    if (!genome && !mortal)
        return LifeStage::Adult;
    return LifeStageOf(mortal ? mortal->age_ticks : genome->age_ticks,
                       t.maturity_ticks,
                       mortal ? mortal->lifespan_ticks : kEndlessLifespan,
                       t.old_age_percent);
}

// Ready to mate? (prey, alive, mature, off cooldown, well-fed, healthy)
[[nodiscard]] inline bool IsReadyToMate(const Comp::CreatureComponent& cr,
                                        const Comp::CreatureGenomeComponent& gn,
                                        const ReproductionTuning& t = {}) {
    return !cr.eaten && !cr.is_predator &&
           LifeStageOf(gn.age_ticks, t.maturity_ticks) != LifeStage::Young &&
           gn.reproduce_cooldown == 0 && cr.hunger <= gn.hunger_threshold &&
           cr.stamina >= t.healthy_stamina;
}

inline bool ReadyInWorld(const entt::registry& registry,
                         entt::entity entity,
                         const Comp::CreatureGenomeComponent& genome,
                         const ReproductionTuning& tuning,
                         const CreatureSpeciesRegistry* species) {
    const auto& creature = registry.get<Comp::CreatureComponent>(entity);
    const auto* life = registry.try_get<Comp::MortalComponent>(entity);
    const auto* kind = species ? species->Find(creature.species_id) : nullptr;
    return IsReadyToMate(creature, genome, LivesOf(tuning, kind, life));
}

// PHASE A (run BEFORE the physics bridge): ready creatures steer toward the nearest ready
// opposite-sex mate by OVERRIDING the brain's wish velocity — unless they are fleeing a
// threat (survival beats courtship). When already within courtship range they hold still
// (wish 0) so they stay together and court. id-ordered; reads a pre snapshot (order-stable).
// `stable_identity` selects the dormant candidate contract, independently of region admission.
inline CreatureReproductionStats
RunMateSeekingOnTick(entt::registry& reg,
                     const ReproductionTuning& tuning = {},
                     const CreatureTickAdmission* admission = nullptr,
                     bool stable_identity = false,
                     const CreatureSpeciesRegistry* species = nullptr) {
    CreatureReproductionStats stats;
    auto view = reg.view<Comp::CreatureComponent,
                         Comp::CreatureGenomeComponent,
                         Comp::TransformComponent>();
    struct M {
        entt::entity e;
        float x, z;
        bool female;
        bool ready;
        std::uint16_t species_id;
    };
    std::vector<entt::entity> ents;
    for (const auto entity : view) {
        if (!admission || admission->Allows(entity)) {
            ents.push_back(entity);
        }
    }
    stats.identity_visits = OrderCreatureParticipants(reg, ents, stable_identity);
    std::vector<M> snap;
    snap.reserve(ents.size());
    for (auto e : ents) {
        const auto& tf = view.get<Comp::TransformComponent>(e);
        const auto& cr = view.get<Comp::CreatureComponent>(e);
        const auto& gn = view.get<Comp::CreatureGenomeComponent>(e);
        snap.push_back({e,
                        tf.position.x,
                        tf.position.z,
                        gn.female,
                        ReadyInWorld(reg, e, gn, tuning, species),
                        cr.species_id});
    }
    MateSpatialIndex mates(tuning.mate_seek_radius);
    for (std::size_t i = 0; i < snap.size(); ++i) {
        if (snap[i].ready) {
            mates.Insert(i, snap[i].x, snap[i].z);
        }
    }
    for (std::size_t i = 0; i < ents.size(); ++i) {
        const M& self = snap[i];
        if (!self.ready)
            continue;
        auto& cr = view.get<Comp::CreatureComponent>(self.e);
        if (cr.last_action == static_cast<int>(CreatureAction::Flee))
            continue; // survival first
        if (const auto* threat = reg.try_get<Comp::CreatureThreatComponent>(self.e);
            threat && threat->steers)
            continue;
        float best = tuning.mate_seek_radius, mx = 0.0f, mz = 0.0f;
        std::size_t best_index = snap.size();
        mates.Visit(self.x, self.z, [&](std::size_t candidate) {
            ++stats.mate_candidate_visits;
            const M& o = snap[candidate];
            if (o.e == self.e || o.female == self.female || o.species_id != self.species_id) {
                return;
            }
            const float dx = o.x - self.x, dz = o.z - self.z;
            const float d = dm::Sqrt(dx * dx + dz * dz);
            if (d < best || (best_index != snap.size() && d == best && candidate < best_index)) {
                best = d;
                best_index = candidate;
                mx = o.x;
                mz = o.z;
            }
        });
        if (best_index == snap.size())
            continue;
        const float dx = mx - self.x, dz = mz - self.z;
        const float d = dm::Sqrt(dx * dx + dz * dz);
        if (d > tuning.courtship_radius && d > 1.0e-5f) {
            // Adult velocity: the motion host applies the stage speed once, like every other wish.
            const float inv = cr.move_speed / d;
            cr.wish_x = dx * inv; // steer toward the mate (overrides the brain's wander)
            cr.wish_z = dz * inv;
        } else {
            cr.wish_x = 0.0f; // close enough — hold still and court
            cr.wish_z = 0.0f;
        }
    }
    return stats;
}

// Both tiers express the same inherited genes and create the same durable components.
inline CreatureGenome InheritedTraits(const Comp::CreatureGenomeComponent& parent) {
    return {parent.move_speed,
            parent.vigilance,
            parent.hunger_threshold,
            parent.size_scale,
            parent.vision_cos_half_fov,
            parent.vision_range,
            parent.hearing_range};
}

struct CreatureBirth {
    CreatureGenome genome;
    float x, y, z;
    std::uint32_t generation;
    bool female;
    std::uint16_t species_id;
    std::uint64_t identity = 0;
    bool regional = false; // born under the durable regional roster
    bool dressing = false; // a parent is client-only decoration: no identity, not hashed
    entt::entity parent = entt::null;
    bool herd = false; // the mother has the herd behaviours
    bool nocturnal = false;
    bool predator = false;
    bool body = false;                // walks with collision and drinks, like its mother
    std::uint32_t lifespan_ticks = 0; // zero takes the tuning's fixed lifespan
};

// What a newborn gets only under natural lifetimes, where it lives long enough to need it.
inline void InheritLife(const entt::registry& reg,
                        entt::entity mother,
                        const ReproductionTuning& t,
                        std::uint64_t random,
                        CreatureBirth& birth) {
    birth.predator = reg.get<Comp::CreatureComponent>(mother).is_predator;
    birth.body = reg.all_of<Comp::CreatureControllerComponent>(mother);
    birth.lifespan_ticks = DrawLifespan(t.lifespan_min_ticks, t.lifespan_max_ticks, random);
}

inline entt::entity CreateCreatureOffspring(entt::registry& reg,
                                            const CreatureBirth& b,
                                            const ReproductionTuning& tuning) {
    const auto child = reg.create();
    reg.emplace<ReproductionBorn>(child);
    if (b.regional)
        reg.emplace<RegionalBirth>(child);
    if (b.dressing)
        reg.emplace<Comp::ClientDressingTag>(child);
    if (b.identity)
        reg.emplace<Comp::SimulationIdentityComponent>(child, b.identity);
    auto& tf = reg.emplace<Comp::TransformComponent>(child);
    tf.position.x = b.x;
    tf.position.y = b.y;
    tf.position.z = b.z;
    tf.scale = ::Luminumbra::Vec3(b.genome.size_scale);

    auto& cr = reg.emplace<Comp::CreatureComponent>(child);
    cr.is_predator = b.predator;
    cr.species_id = b.species_id; // inherit the species from the mother
    cr.hunger = 0.5f;
    cr.stamina = 1.0f;
    cr.move_speed = b.genome.move_speed;
    if (b.herd)
        InstallCreatureBehaviours(reg, child, cr.is_predator, b.nocturnal);
    if (b.body) {
        reg.emplace<Comp::ThirstComponent>(child);
        reg.emplace<Comp::CreatureControllerComponent>(child, true);
        reg.emplace<Comp::CreatureLocomotionStateComponent>(child);
    }

    reg.emplace<Comp::MortalComponent>(child).lifespan_ticks =
        b.lifespan_ticks ? b.lifespan_ticks : tuning.lifespan_ticks;
    // Reuse the ambient carcass/scavenger/decomposition flow for every newborn.
    reg.emplace<Comp::DecayComponent>(child).decay_duration = 900u;

    auto& gn = reg.emplace<Comp::CreatureGenomeComponent>(child);
    gn.move_speed = b.genome.move_speed;
    gn.vigilance = b.genome.vigilance;
    gn.hunger_threshold = b.genome.hunger_threshold;
    gn.size_scale = b.genome.size_scale;
    gn.vision_cos_half_fov = b.genome.vision_cos_half_fov;
    gn.vision_range = b.genome.vision_range;
    gn.hearing_range = b.genome.hearing_range;
    gn.age_ticks = 0;
    gn.reproduce_cooldown = tuning.cooldown_ticks; // newborn can't immediately breed
    gn.generation = b.generation;
    gn.parent = b.parent;
    gn.female = b.female;
    gn.courting_ticks = 0;

    // express the sensory genes into a PerceptionComponent so the offspring's senses are
    // genetically determined (vision cone + range, hearing range). PerceptionComponent is pure
    // data. Sensing also requires AwarenessComponent. The complete persistent
    // ecology projection includes these traits even while the child is coarse.
    auto& pc = reg.emplace<Comp::PerceptionComponent>(child);
    pc.vision_cos_half_fov = b.genome.vision_cos_half_fov;
    pc.vision_range = b.genome.vision_range;
    pc.ear.range = b.genome.hearing_range;

    return child;
}

// A new animal must be able to stand at the actual place reserved for it.
using BirthGround = std::function<bool(std::uint16_t, float x, float z, float& y)>;

// PHASE B (run AFTER the physics bridge): advance age/cooldown, accumulate courtship for ready
// adjacent opposite-sex pairs, and birth one offspring per completed courtship (female-driven
// so each completion makes exactly one baby; the chosen male is consumed for the tick).
// A non-null identity_ledger selects the dormant candidate contract and must be the
// shared allocator that issued the parents' immutable session identities. Exhaustion
// refuses the whole batch before parent bookkeeping changes. No creature records are saved.
// A birth that `birth_blocked` refuses for its place waits like one that has no room:
// nothing is reserved, no cooldown starts and the courtship carries on.
inline CreatureReproductionStats
RunMatingResolveOnTick(entt::registry& reg,
                       std::uint64_t tick,
                       std::uint64_t world_seed = 0,
                       const ReproductionTuning& tuning = {},
                       const CreatureSpeciesRegistry* species = nullptr,
                       const CreatureTickAdmission* admission = nullptr,
                       ::Luminumbra::world::ActiveRegionLedger* identity_ledger = nullptr,
                       const DistantPolicy* policy = nullptr,
                       const std::function<bool(const glm::vec3&)>& birth_blocked = {},
                       const BirthGround& ground = {}) {
    CreatureReproductionStats stats;
    auto view = reg.view<Comp::CreatureComponent,
                         Comp::CreatureGenomeComponent,
                         Comp::TransformComponent>();
    std::vector<entt::entity> ents;
    for (const auto entity : view) {
        if (!admission || admission->Allows(entity)) {
            ents.push_back(entity);
        }
    }
    const bool stable_identity = identity_ledger != nullptr;
    stats.identity_visits = OrderCreatureParticipants(reg, ents, stable_identity);
    if (ents.empty()) {
        return stats; // no genomes: no counting, indexing or allocation
    }
    struct PopulationCensus {
        // At most one pair per admitted species; built only on ticks with a ready female.
        std::vector<std::pair<std::uint16_t, std::size_t>> counts;

        auto Find(std::uint16_t species_id) {
            return std::lower_bound(
                counts.begin(), counts.end(), species_id, [](const auto& entry, std::uint16_t key) {
                    return entry.first < key;
                });
        }

        std::size_t Count(std::uint16_t species_id) {
            const auto entry = Find(species_id);
            return entry != counts.end() && entry->first == species_id ? entry->second : 0;
        }

        // One sort groups the whole census: O(n log n) however many species IDs appear.
        void Build(std::vector<std::uint16_t>& species) {
            std::sort(species.begin(), species.end());
            for (const auto species_id : species) {
                if (!counts.empty() && counts.back().first == species_id) {
                    ++counts.back().second;
                } else {
                    counts.emplace_back(species_id, 1);
                }
            }
        }

        void Increment(std::uint16_t species_id) {
            const auto entry = Find(species_id);
            if (entry != counts.end() && entry->first == species_id) {
                ++entry->second;
            } else {
                counts.insert(entry, {species_id, 1});
            }
        }
    };
    PopulationCensus live_counts;
    DistantPopulation durable_counts;
    RegionHerds herds;
    bool census_taken = false;
    // Session-only births use the same cursor without changing how parents are paired.
    // Stage parent updates whenever the allocator could refuse the birth batch.
    if (!identity_ledger) {
        using Source = ::Luminumbra::simulation::SimulationIdentitySource;
        if (const auto* source = reg.ctx().find<Source>())
            identity_ledger = source->ledger;
    }
    std::vector<Comp::CreatureGenomeComponent> staged_genomes;
    if (identity_ledger) {
        staged_genomes.reserve(ents.size());
        for (const auto entity : ents) {
            // Session-only parents are checked too when they already carry an identity.
            const auto* held = reg.try_get<Comp::SimulationIdentityComponent>(entity);
            const auto parent_id = stable_identity ? CreatureSeedIdentity(reg, entity, true)
                                                   : (held ? held->id : std::uint64_t{0});
            if (parent_id >= identity_ledger->next_persistent_id())
                throw std::logic_error(
                    "Creature identity must precede the shared allocator cursor");
            staged_genomes.push_back(view.get<Comp::CreatureGenomeComponent>(entity));
        }
    }
    auto genome_at = [&](std::size_t index) -> Comp::CreatureGenomeComponent& {
        return identity_ledger ? staged_genomes[index]
                               : view.get<Comp::CreatureGenomeComponent>(ents[index]);
    };

    // Bookkeeping: age everyone, tick down cooldowns (id-ordered, deterministic).
    for (std::size_t index = 0; index < ents.size(); ++index) {
        auto& gn = genome_at(index);
        if (gn.age_ticks < 0xFFFFFFFFu)
            ++gn.age_ticks;
        if (gn.reproduce_cooldown > 0)
            --gn.reproduce_cooldown;
    }

    // Snapshot ready males (by position) for the courtship search.
    struct Male {
        std::size_t parent_index;
        float x, z;
        std::uint16_t species_id;
    };
    std::vector<Male> males;
    for (std::size_t index = 0; index < ents.size(); ++index) {
        const auto e = ents[index];
        const auto& cr = view.get<Comp::CreatureComponent>(e);
        const auto& gn = genome_at(index);
        if (!gn.female && ReadyInWorld(reg, e, gn, tuning, species)) {
            const auto& tf = view.get<Comp::TransformComponent>(e);
            males.push_back({index, tf.position.x, tf.position.z, cr.species_id});
        }
    }

    MateSpatialIndex mates(tuning.courtship_radius);
    for (std::size_t index = 0; index < males.size(); ++index) {
        mates.Insert(index, males[index].x, males[index].z);
    }

    std::vector<CreatureBirth> births;
    std::vector<bool> male_used(males.size(), false);

    // Female-driven courtship: each ready female courts her nearest unused ready male in range.
    for (std::size_t index = 0; index < ents.size(); ++index) {
        const auto e = ents[index];
        auto& cr = view.get<Comp::CreatureComponent>(e);
        auto& gn = genome_at(index);
        if (!gn.female || !ReadyInWorld(reg, e, gn, tuning, species)) {
            continue;
        }
        if (!census_taken) {
            census_taken = true;
            // Only genome age/cooldown changed since entry; census eligibility and
            // admission are unchanged. Include creatures without genomes/transforms.
            const auto creatures = reg.view<Comp::CreatureComponent>();
            std::vector<std::uint16_t> live_species;
            live_species.reserve(creatures.size());
            for (const auto entity : creatures) {
                ++stats.population_visits;
                const auto& creature = reg.get<Comp::CreatureComponent>(entity);
                // Durable caps also count suspended creatures, retained carcasses
                // and the coarse offspring already admitted this tick.
                if (policy && reg.all_of<Comp::CreatureRegionComponent>(entity)) {
                    const auto key = ::Luminumbra::world::ActiveRegionLedger::region_at(
                        reg.get<Comp::TransformComponent>(entity).position);
                    if (!policy->TryAdd(durable_counts, creature.species_id, key.x, key.z))
                        throw std::invalid_argument("Invalid durable creature census");
                    if (!DecompIsDead(reg, entity))
                        ++herds[{key.x, key.z, creature.species_id}];
                    if (policy->Bounds() && !DecompIsDead(reg, entity))
                        policy->Arrive(
                            durable_counts, CreatureSquare(reg, entity), creature.is_predator);
                }
                const auto* mortal = reg.try_get<Comp::MortalComponent>(entity);
                if ((!admission || admission->Allows(entity)) && !creature.eaten &&
                    (!mortal || mortal->dead == 0)) {
                    live_species.push_back(creature.species_id);
                }
            }
            live_counts.Build(live_species);
        }
        if (live_counts.Count(cr.species_id) >= tuning.species_capacity) {
            continue; // refuse before courtship/male bookkeeping; earlier IDs reserve first
        }
        const auto& tf = view.get<Comp::TransformComponent>(e);
        std::size_t best = males.size();
        float bestDist = tuning.courtship_radius;
        mates.Visit(tf.position.x, tf.position.z, [&](std::size_t m) {
            ++stats.mate_candidate_visits;
            if (male_used[m] || males[m].species_id != cr.species_id) {
                return;
            }
            const float dx = males[m].x - tf.position.x, dz = males[m].z - tf.position.z;
            const float d = dm::Sqrt(dx * dx + dz * dz);
            if (d < bestDist || (best != males.size() && d == bestDist && m < best)) {
                bestDist = d;
                best = m;
            }
        });
        if (best == males.size()) {
            gn.courting_ticks = 0;
            continue;
        } // no mate adjacent -> reset
        ++stats.courting;
        ++gn.courting_ticks;
        if (gn.courting_ticks < tuning.courtship_ticks)
            continue; // still courting

        // Courtship complete -> a baby. Consume this male for the tick.
        const auto male_index = males[best].parent_index;
        const entt::entity maleE = ents[male_index];
        auto& mgn = genome_at(male_index);
        const auto& mtf = view.get<Comp::TransformComponent>(maleE);
        CreatureBirth b;
        b.x = (tf.position.x + mtf.position.x) * 0.5f;
        b.y = (tf.position.y + mtf.position.y) * 0.5f;
        b.z = (tf.position.z + mtf.position.z) * 0.5f + tuning.spawn_radius;
        if (birth_blocked && birth_blocked({b.x, b.y, b.z})) {
            --gn.courting_ticks;
            continue;
        }
        b.generation = (gn.generation > mgn.generation ? gn.generation : mgn.generation) + 1u;
        b.species_id = cr.species_id; // offspring inherit the mother's species identity
        b.dressing =
            reg.all_of<Comp::ClientDressingTag>(e) || reg.all_of<Comp::ClientDressingTag>(maleE);
        b.regional = stable_identity && !b.dressing;
        b.herd = reg.all_of<Comp::AlarmComponent>(e);
        if (const auto* clock = reg.try_get<Comp::CircadianComponent>(e))
            b.nocturnal = clock->nocturnal != 0;
        if (policy) {
            const auto key = ::Luminumbra::world::ActiveRegionLedger::region_at({b.x, b.y, b.z});
            const bool predator = tuning.NaturalLifetimes() && cr.is_predator;
            const auto square = SquareOfPosition(b.x, b.z);
            if ((tuning.NaturalLifetimes() &&
                 !policy->RoomToBreed(durable_counts, herds, b.species_id, key.x, key.z)) ||
                !policy->SquareOpen(durable_counts, square, predator) ||
                (ground && !ground(b.species_id, b.x, b.z, b.y)) ||
                !policy->TryAdd(durable_counts, b.species_id, key.x, key.z)) {
                --gn.courting_ticks;
                continue;
            }
            policy->Arrive(durable_counts, square, predator);
            ++herds[{key.x, key.z, b.species_id}];
        }
        male_used[best] = true;

        const auto fG = InheritedTraits(gn);
        const auto mG = InheritedTraits(mgn);
        luminumbra::core::DeterministicRng rng = luminumbra::core::DeterministicRng::seeded(
            kReproSeedOffset ^ world_seed,
            (CreatureSeedIdentity(reg, e, stable_identity) * 0x9E3779B97F4A7C15ull) ^
                CreatureSeedIdentity(reg, maleE, stable_identity),
            tick);
        const CreatureSpecies* species_definition =
            species ? species->Find(cr.species_id) : nullptr;
        const SpeciesGenomeRanges ranges =
            species_definition ? species_definition->genome_ranges : SpeciesGenomeRanges{};
        CreatureGenome childG = BreedOffspring(fG, mG, rng, ranges);
        const bool childFemale = (rng.next_u64() & 1ull) == 0ull;
        // inherit the SENSORY genes from draws taken AFTER the core breed + sex draw, so the
        // 4-gene core genome and the sex bit keep their original random draws.
        childG = BreedSensoryInto(childG, fG, mG, rng, ranges);

        b.genome = childG;
        b.female = childFemale;
        if (tuning.NaturalLifetimes())
            InheritLife(reg, e, LivesOf(tuning, species_definition), rng.next_u64(), b);
        if (stable_identity && species_definition && species_definition->growth &&
            species_definition->growth->follow_m && tuning.NaturalLifetimes())
            b.parent = e;
        births.push_back(b);
        live_counts.Increment(cr.species_id);

        gn.courting_ticks = 0;
        gn.reproduce_cooldown = tuning.cooldown_ticks;
        mgn.reproduce_cooldown = tuning.cooldown_ticks;
    }

    if (identity_ledger && !births.empty()) {
        const auto first_id = identity_ledger->next_persistent_id();
        // Decoration offspring take no identity from the shared cursor.
        const auto identified = static_cast<std::size_t>(std::count_if(
            births.begin(), births.end(), [](const auto& birth) { return !birth.dressing; }));
        // Subtract before adding: even a batch at the exhausted cursor cannot wrap.
        if (identified > ::Luminumbra::world::ActiveRegionLedger::kPersistentIdLimit - first_id)
            throw std::length_error("Creature offspring simulation identity allocation refused");
        // Capacity can refuse only the first allocation: the allocator extension has
        // constant size thereafter, and the complete batch fits the admitted ID range.
        for (auto& birth : births) {
            if (birth.dressing)
                continue;
            if (!identity_ledger->allocate_persistent_id(birth.identity))
                throw std::logic_error("Preflighted creature identity allocation failed");
        }
    }
    if (identity_ledger) {
        for (std::size_t index = 0; index < ents.size(); ++index)
            view.get<Comp::CreatureGenomeComponent>(ents[index]) = staged_genomes[index];
    }

    // Create offspring AFTER the read pass (no view invalidation mid-iteration).
    // One child per completed female courtship: ascending mother ID, child ordinal zero.
    for (const CreatureBirth& b : births) {
        CreateCreatureOffspring(reg, b, tuning);
        ++stats.born;
    }
    return stats;
}

} // namespace luminumbra::ai
