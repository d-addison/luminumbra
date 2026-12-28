#pragma once

//  creature state for the Utility-AI brain (ai/CreatureBrainSystem.h). The presence
// of this component is the per-entity opt-in (like PlantTag): a world with no creatures runs
// the brain system as a no-op, so the canonical headless world_hash stays byte-identical.
// All fields are sim state (integer-ish floats, deterministic); geometry/rendering is separate.

#include "../core/IntegerPrimitives.h"

#include <cstddef>
#include <cstdint>
#include <entt/entity/entity.hpp>
#include <string>
#include <vector>

namespace Luminumbra::Components {

// Durable identity and ownership. Runtime avatar slots are deliberately separate.
struct CreatureRegionComponent {
    std::uint64_t persistent_id = 0;
    std::int32_t owner_x = 0;
    std::int32_t owner_z = 0;
    std::uint64_t region_stamp = 0;
};

enum class CreatureTier : std::uint8_t {
    Full = 0,
    Coarse = 1
};
enum class CreatureTransition : std::uint8_t {
    None = 0,
    Promote = 1,
    Demote = 2
};

struct CreatureCoarseNeed {
    std::string name;
    std::uint32_t pressure_ppm = 0;
};

// Integer continuation state; cadence counters are distinct from full-AI tick counters.
struct CreatureCoarseComponent {
    CreatureTier tier = CreatureTier::Full;
    CreatureTransition transition = CreatureTransition::None;
    std::int64_t x_mm = 0;
    std::int64_t y_mm = 0;
    std::int64_t z_mm = 0;
    std::uint32_t hunger_ppm = 0;
    std::uint32_t thirst_ppm = 0;
    std::vector<CreatureCoarseNeed> needs;
    std::uint64_t age_cadences = 0;
    std::uint64_t reproduce_cadences = 0;
    std::uint64_t reproduce_cooldown_cadences = 0;
    std::uint64_t courting_cadences = 0;
    bool travel_pending = false;
    std::int32_t destination_x = 0;
    std::int32_t destination_z = 0;
};

// Persistent controller participation, independent of the runtime avatar slot.
// Restore retains this intent; controller construction is a separate session step.
struct CreatureControllerComponent {
    bool physics_controlled = false;
};

// Controller continuation data survives reconstruction; avatar_index never goes on disk.
struct CreatureLocomotionStateComponent {
    float velocity_x = 0.0f;
    float velocity_y = 0.0f;
    float velocity_z = 0.0f;
    bool grounded = false;
};

enum class CreatureFlightMode : std::uint8_t {
    Grounded = 0,
    TakingOff = 1,
    Flying = 2,
    Circling = 3,
    Landing = 4
};
inline constexpr std::uint8_t kCreatureFlightModeCount = 5;

// Flight state of a creature whose species has flight data (ai/CreatureFlight.h adds it,
// grounded). A creature without it never flies. Height is saved in the transform; `agl`
// repeats it as the height above the surface (terrain or water) so a creature that was
// carried off the map by the coarse tier is put back at the same height above the ground.
struct CreatureFlightComponent {
    CreatureFlightMode mode = CreatureFlightMode::Grounded;
    float agl = 0.0f;       // m above max(terrain, water)
    float heading_x = 1.0f; // unit horizontal heading
    float heading_z = 0.0f;
    float vertical_speed = 0.0f;  // m/s, up positive
    float energy = 1.0f;          // [0,1] flight fuel: drains aloft, refills on the ground
    std::uint32_t mode_ticks = 0; // ticks in the current mode (saturating)
    float anchor_x = 0.0f;        // orbit centre while Circling; landing site while Landing
    float anchor_z = 0.0f;
    std::int8_t circle_dir = 1; // +1 or -1
    bool site_valid = false;    // Landing: anchor is a checked site
};

// True while a flyer is off the ground; null (no flight state) means grounded.
[[nodiscard]] inline bool CreatureIsAirborne(const CreatureFlightComponent* flight) {
    return flight != nullptr && flight->mode != CreatureFlightMode::Grounded;
}

// Only on an animal that was hit and has not healed yet (ai/CreatureWounds.h).
struct CreatureWoundComponent {
    std::uint32_t health = 1'000'000; // millionths of its own full health, at hit_tick
    float from_x = 0.0f;              // where the last hit came from, in metres
    float from_z = 0.0f;
    std::uint64_t hit_tick = 0;
    bool flees = false; // follows from hit_tick; set again before each brain step
};

enum class CreatureThreatStage : std::uint8_t {
    Warn = 0,   // stands and faces the player
    Close = 1,  // runs at the player
    WindUp = 2, // stands, the direction of the strike is fixed
    Recover = 3,
    Leave = 4, // walks off, then ignores players until `until`
};
inline constexpr std::uint8_t kCreatureThreatStageCount = 5;

// Only on a hunting animal that deals with a player, or recently did (world/HunterAttacks.h).
struct CreatureThreatComponent {
    CreatureThreatStage stage = CreatureThreatStage::Warn;
    std::uint64_t since = 0;     // tick in which the stage began
    std::uint64_t until = 0;     // end of Recover and of Leave
    std::uint64_t seen_tick = 0; // last tick it was simulated, so a gap ends the attack
    std::uint64_t target = 0;
    std::uint32_t target_generation = 0;
    std::int32_t aim_x_mm = 0; // WindUp: towards the player. Leave: the way it walks.
    std::int32_t aim_z_mm = 0;
    std::uint64_t chase_tick = 0; // when it first closed in, 0 before that
    std::int32_t start_x_mm = 0;  // where it stood then
    std::int32_t start_z_mm = 0;
    std::uint64_t mark_tick = 0; // when it last got nearer to the player by a real step
    std::int32_t mark_x_mm = 0;
    std::int32_t mark_z_mm = 0;
    std::uint64_t strike_tick = 0; // the last strike, 0: none yet

    // Not saved. World::HunterAttacks sets them again before each brain step.
    bool steers = false;
    float go_x = 0.0f; // unit heading, or zero to stand still
    float go_z = 0.0f;
};

// Stable 16-bit creature SPECIES id derived from a species name string (FNV-1a folded
// to 16 bits) — the same scheme foliage uses (foliage::SpeciesId16), kept here as a
// dependency-light free function so the spawn sites and the species registry agree on the key.
// 0 is reserved for "unspecified" (a creature with no resolved species), so a named
// species never collides with the unset default. This is IDENTITY metadata: it is set
// once at spawn and never mutated, and is deliberately NOT folded into the ecology
// sub-hash (ai/EcologyHash.h) — adding a constant, never-changing identity tag would
// not alter sim behaviour, and leaving it out keeps every existing determinism baseline
// byte-identical.
[[nodiscard]] inline std::uint16_t CreatureSpeciesId16(const char* id) {
    std::uint64_t h = Core::kFnv1a64HistoricalBasis;
    for (const char* p = id; p && *p; ++p) {
        h ^= static_cast<unsigned char>(*p);
        h *= 1099511628211ull; // FNV prime
    }
    const std::uint16_t v = static_cast<std::uint16_t>((h ^ (h >> 32)) & 0xFFFFu);
    return v == 0 ? 1 : v;
}

struct CreatureComponent {
    bool is_predator = false; // role: predators hunt prey; prey flee predators + graze
    // Species identity (CreatureSpeciesId16 of the archetype/species name). 0 ==
    // unspecified. Set at
    // spawn, inherited by offspring, never mutated; not in the ecology sub-hash.
    std::uint16_t species_id = 0;
    float hunger = 0.0f;  // 0 sated.. 1 starving (grows each tick)
    float stamina = 1.0f; // 0 exhausted.. 1 fresh (short-term exertion; recovers on Rest)
    // long-term sleep/fatigue need. 0 exhausted.. 1 rested. Drains slowly every tick
    // (being awake costs energy), recovers on Rest and fastest on Sleep. Distinct from `stamina`
    // (sprint fuel), energy gates the daily sleep cycle. The brain reads it through
    // CreatureSenses and EcologyHash includes it in authoritative state.
    float energy = 1.0f;
    float move_speed = 3.0f; // m/s cruise
    int last_action = 0;     // last CreatureAction chosen (telemetry / sub-hash)
    // The brain's desired HORIZONTAL velocity (m/s) this tick. When the creature has a
    // CreaturePhysicsComponent the brain writes this and the Jolt character controller owns
    // the resulting position (gravity / terrain collision / slopes); otherwise the brain
    // integrates position directly (the pure, unit-tested path).
    float wish_x = 0.0f;
    float wish_z = 0.0f;
    // Set true when a predator catches this (prey) creature: it becomes an inert carcass
    // (stops deciding/moving) and predators ignore it when seeking live prey.
    bool eaten = false;
};

//  + physics: opt-in TRUE-PHYSICS locomotion. When present, the creature is driven by
// a deterministic Jolt CharacterVirtual (the same controller the player/networked avatars
// use): the brain produces a wish velocity, the avatar resolves it against the terrain
// heightfield (gravity, ground-stick, 50deg max slope), and the resolved position is read
// back into the TransformComponent. avatar_index is the slot in PhysicsSystem's avatar pool.
struct CreaturePhysicsComponent {
    std::size_t avatar_index = 0;
    int radius_mm = 400;
    int height_mm = 2600;
};

// Creature evolution: CREATURE EVOLUTION: the heritable genome carried by a creature plus the
// per-creature reproduction bookkeeping (age + cooldown). Presence of this component is the
// per-entity opt-in for the CreatureReproductionSystem (luminumbra::ai): a world whose
// creatures carry NO genome never reproduces, so the canonical roster stays byte-identical
// (NetworkStateHash baseline green) and existing brain behaviour is unchanged.
//
// The trait fields mirror luminumbra::ai::CreatureGenome (kept here as plain floats so the
// component header has no dependency on the ai/ layer). The reproduction system applies these
// to CreatureComponent (e.g. move_speed) so selection is visible in behaviour. DEFAULTS
// reproduce today's brain constants exactly (move_speed 3.0), so a default-stamped creature
// behaves identically to one with no genome.
struct CreatureGenomeComponent {
    // --- heritable traits (mirror ai::CreatureGenome field order) ---
    float move_speed = 3.0f;       // m/s cruise
    float vigilance = 0.5f;        // flee bias (reserved behaviour hook)
    float hunger_threshold = 0.3f; // reproduce only when hunger <= this
    float size_scale = 1.0f;       // visual/sim size cue
    // ---  SENSORY genes (mirror ai::CreatureGenome; defaults == PerceptionComponent defaults
    // so a default-stamped creature perceives identically to before). Heritable + mutable -> the
    // perceptual phenotype that diverges under selection. ---
    float vision_cos_half_fov = 0.5f; // cos(half FOV); lower = wider cone
    float vision_range = 20.0f;       // m
    float hearing_range = 24.0f;      // m

    // --- reproduction bookkeeping (integer ticks; deterministic) ---
    // Ticks since this creature was born/spawned. A creature must reach maturity before it
    // can reproduce.
    std::uint32_t age_ticks = 0;
    // Ticks remaining before this creature may reproduce again (set after each birth so
    // populations grow at a bounded rate rather than exploding).
    std::uint32_t reproduce_cooldown = 0;
    // Generation index (0 = founder); offspring = max(parents)+1. Telemetry / marker tint.
    std::uint32_t generation = 0;
    // --- SEXUAL reproduction: a creature has a sex and must COURT an opposite-sex mate ---
    // Sex (sexual reproduction needs a male + a female). Assigned at birth by a seeded coin
    // flip; founders are seeded by the spawner.
    bool female = false;
    // Ticks the creature has spent adjacent to a ready opposite-sex mate. When it reaches the
    // courtship duration a single offspring is born. Resets to 0 when no mate is in reach.
    std::uint32_t courting_ticks = 0;
    // Local handle only. The snapshot archive translates this to a persistent identity.
    entt::entity parent = entt::null;
};

} // namespace Luminumbra::Components
