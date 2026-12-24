#pragma once

// Where the ambient wildlife stands when a world is entered. The world and species
// queries are injected, which makes the computation pure, unit-testable, and safe
// to run on a JobSystem worker.
//
// The placements are client decoration around the spawn anchor and never feed
// world_hash. No GL and no entt here: the main thread turns the result into
// entities. Trees, rocks and bushes come from WorldScatter.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <glm/glm.hpp>

namespace Luminumbra::Client {

// Every callback must be a pure, thread-safe read, because a background job
// invokes it.
struct WorldDressingCallbacks {
    // ws->GetTerrainHeightAt(x, z): the analytic heightmap surface (pure, valid
    // before streaming).
    std::function<float(float, float)> terrain_height;
    // ws->WaterLevelAt(x, z): sea + perched-lake water level at a column.
    std::function<float(float, float)> water_level;
    // biome_table.name_for(BiomeIdAt(x, z)): the wildlife species-selection key.
    std::function<std::string(float, float)> biome_name;
    // Resolved index into the species roster for (biome, pick): the client binds
    // SelectForBiome plus the legacy pick-modulo-roster fallback; the placement
    // stores only the index (the consume side re-derives colors/flags from it).
    // Pure — SelectForBiome draws no RNG.
    std::function<int(const std::string&, std::size_t)> species_for_biome;
};

// Inputs resolved on the main thread at dispatch time.
struct WorldDressingParams {
    float anchor_x = 0.0f; // spawn anchor: the centre of the herd
    float anchor_z = 0.0f;
    // Ambient wildlife: computed only when interactive play + a species roster +
    // a successfully loaded rig were all present at dispatch time.
    bool compute_wildlife = false;
    int herd_count = 12; // render.creature_spawn SpawnHerdCount (config-resolved)
};

// One wildlife spawn-loop emission, in loop order. A water-cell candidate emits
// a (capped) drinking-spot WaterHole instead of a creature; both kinds live in
// the SAME vector so the main-thread consume replays the legacy entity-creation
// order exactly. Creature fields carry every RNG draw the legacy loop made.
struct CreaturePlacement {
    enum class Kind : std::uint8_t {
        Creature,
        WaterHole
    };
    Kind kind = Kind::Creature;
    // Both kinds. Creature: (wx, ground + 1.2, wz) — the settle-onto-ground spawn
    // point (also the physics avatar spawn). WaterHole: (wx, waterLevel, wz).
    glm::vec3 position{0.0f};
    // Creature-only fields (defaulted/ignored for WaterHole):
    float yaw = 0.0f;               // spawn heading (angleAxis about +Y)
    std::int32_t species_index = 0; // resolved roster index (species_for_biome)
    float size = 1.0f;              // overall genome size multiplier
    glm::vec3 build_scale{1.0f};    // ComputeCreatureBuild proportions (x/y/z)
    float thirst = 0.0f;            // seeded initial thirst
    float anim_phase = 0.0f;        // unit draw; consume sets player.time = phase * 2.0
    bool female = false;            // alternate M/F (loop index parity)
};

// The full computation output — what the background job fills in.
struct WorldDressingResult {
    std::vector<CreaturePlacement> wildlife; // empty when compute_wildlife is false
};

// The ambient-wildlife candidate loop, with its own DeterministicRng stream. NOT
// the EnTT/physics/skeleton work — that stays on the main thread at consume time.
std::vector<CreaturePlacement> ComputeWildlifePlacements(const WorldDressingParams& params,
                                                         const WorldDressingCallbacks& cbs);

// The body of the background job.
WorldDressingResult ComputeWorldDressing(const WorldDressingParams& params,
                                         const WorldDressingCallbacks& cbs);

} // namespace Luminumbra::Client
