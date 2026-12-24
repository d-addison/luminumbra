// Live-water determinism coverage. The lockstep and persistence tests use hand-built chunk states
// and do not tick a live WaterSystem, so a
// non-deterministic water-sim change (e.g. an async integration whose completion order depends on
// worker timing) would pass them all yet silently desync host==peer. This test ticks a REAL
// streaming world with active rivers, moving the anchor so new water chunks stream + init +
// simulate, and asserts two independent runs (same seed + same anchor path) produce an identical
// per-tick water-state hash sequence — the run==replay / host==peer property for live water.
//
// Streaming is CAPPED (debug_set_streaming_radius_cap) to a small disc around a
// deterministically chosen wet anchor. Uncapped, every tick pays the full
// RENDER_DISTANCE fill (a ~1,800-column full-detail wanted set that never
// finishes inside the test window) behind wait_for_streaming_jobs — ~7 s/tick on
// slow hosted runners, which is what kept timing these gates out on Windows CI.
// The cap does not weaken any gate: every comparison here is A/B (or A/control)
// within a run over a deterministic bounded region — there are no golden hashes —
// and the non-vacuity guards (water_chunks / max_depth / seam_wet / found_water /
// land_water) still prove real water was exercised.
#include "../fixtures/TerrainFixtureParams.h"
#include "../support/UniqueTempPath.h"
#include "../support/WaterSchedulerFixture.h"
#include "../support/WorldgenTestData.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "luminumbra_common/components/CoreComponents.h" // water-source: TransformComponent
#include "luminumbra_common/core/IntegerPrimitives.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/core/SystemConfig.h"    // sim.water_high_res gate
#include "luminumbra_common/core/WaterComponents.h" // water-source: FlowingWaterSourceComponent
#include "luminumbra_common/persistence/WorldPersistenceRoundtrip.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/systems/WaterSystem.h"
#include "luminumbra_common/systems/WeatherSystem.h"
#include "luminumbra_common/world/Chunk.h"
#include "luminumbra_common/world/GameSession.h"

namespace fs = std::filesystem;

namespace {

using Luminumbra::JobSystem;
using Luminumbra::Vec3;
using Luminumbra::Systems::SHIELD_WorldSystem;
using Luminumbra::world::GameSession;

#ifndef LUMINUMBRA_SOURCE_ROOT
#define LUMINUMBRA_SOURCE_ROOT "."
#endif

// Temp root containing the river-bearing `default` preset + the biome table the rivers need.
// The root is unique per fixture instance so concurrent common_tests processes never share
// (or clobber) a directory; each TEST builds ONE instance and reuses it for its A/B runs, so
// within-run path stability still holds. The destructor removes the tree.
class HeadlessRoot {
public:
    explicit HeadlessRoot(bool historical_physics_scenario = false,
                          bool pre_revision_3_default = false) {
        root_ = Luminumbra::TestSupport::CreateUniqueTempDirectory(
            "luminumbra_water_determinism_test_");
        const fs::path src(LUMINUMBRA_SOURCE_ROOT);
        fs::create_directories(root_ / "worlds" / "atlas" / "presets");
        // The flow-scaling scenario also depends on the original river and climate inputs.
        // Boot-settle goldens and budgets were measured on the pre-revision-3 default terrain.
        const auto preset_path = historical_physics_scenario || pre_revision_3_default
                                     ? src / "test/fixtures/worldgen/default-rev8.json"
                                     : src / "worlds/atlas/presets/default.json";
        fs::copy_file(preset_path, root_ / "worlds/atlas/presets/default.json");
        if (historical_physics_scenario) {
            const auto path = root_ / "worlds" / "atlas" / "presets" / "default.json";
            std::ifstream input(path);
            auto preset = nlohmann::json::parse(input);
            input.close();
            preset["generation_params"]["terrain"]["island_mask_enabled"] = false;
            // Keep the calibrated resident chunk set as well as the unmasked bed.
            // Revision 2 changes activation spans, hence water init and scheduling,
            // even though the terrain sampler and integer flow kernel are unchanged.
            preset["generation_params"]["terrain"]["surface_sampling_revision"] = 1;
            std::ofstream output(path);
            output << preset.dump(2);
        }
        Luminumbra::TestSupport::CopyWorldgenTestData(src, root_);
    }
    ~HeadlessRoot() {
        std::error_code ec;
        fs::remove_all(root_, ec);
    }
    [[nodiscard]] std::string root_string() const {
        return root_.string() + static_cast<char>(fs::path::preferred_separator);
    }

private:
    fs::path root_;
};

// Streaming cap for these gates: big enough to hold a wet body + its seams + the
// surrounding land inside the resident disc, small enough that the disc
// (~13x13 columns, all full-detail) generates in a couple of activation passes
// instead of the ~1,800-column RENDER_DISTANCE fill that dominated every tick.
constexpr int kStreamRadiusCap = 6; // chunks (96 m)

// Deterministic wet anchor: the nearest point to spawn where the PURE worldgen
// samplers say standing water exists at init (WaterLevelAt > terrain) — sea or a
// lake basin; river channels start dry and fill from sources. Pure functions of
// seed/preset: no streaming, no residency, identical in every run. Square-ring
// scan outward in 8 m steps to +-192 m, first hit wins; falls back to spawn if
// everything in range is dry (the non-vacuity asserts are the tripwire).
Vec3 find_wet_anchor(const SHIELD_WorldSystem* world, const Vec3& spawn) {
    constexpr float kStep = 8.0f;
    constexpr int kMaxRing = 24; // 24 * 8 m = 192 m
    for (int ring = 0; ring <= kMaxRing; ++ring) {
        for (int dz = -ring; dz <= ring; ++dz) {
            for (int dx = -ring; dx <= ring; ++dx) {
                if (std::max(std::abs(dx), std::abs(dz)) != ring)
                    continue; // perimeter only — nearest ring first
                const float x = spawn.x + static_cast<float>(dx) * kStep;
                const float z = spawn.z + static_cast<float>(dz) * kStep;
                const float terrain = world->GetTerrainHeightAt(x, z);
                if (world->WaterLevelAt(x, z) > terrain + 0.25f) {
                    return Vec3(x, terrain + 2.0f, z);
                }
            }
        }
    }
    return Vec3(spawn.x, world->GetTerrainHeightAt(spawn.x, spawn.z) + 2.0f, spawn.z);
}

// Tick a real streaming world for `ticks` ticks, moving the anchor +X each tick so it continuously
// streams NEW terrain (and the rivers/water on it). Returns the per-tick water-state hash sequence;
// `water_chunks_out` is the count of chunks carrying a water sim on the final tick.
std::vector<std::uint64_t> run_water_sequence(const std::string& root,
                                              int ticks,
                                              std::size_t& water_chunks_out,
                                              std::int64_t& max_depth_out,
                                              int& max_seam_wet_out,
                                              bool high_res = false) {
    JobSystem jobs;
    jobs.startup();
    std::vector<std::uint64_t> hashes;
    hashes.reserve(static_cast<std::size_t>(ticks));
    {
        GameSession session;
        session.SetActiveRegionsEnabled(false);
        session.SetAetherStateEnabled(false);
        session.SetWaterHighResEnabled(false);
        session.SetFiniteHydrologyEnabled(false);
        session.SetWeatherRainEnabled(false);
        session.SetWeatherEventsEnabled(false);
        session.SetJobSystem(&jobs);
        session.SetRootPath(root);
        // High-resolution water must be REQUESTED pre-world (the session wires it at
        // create, mirroring the sim.water_high_res production path). Default false is
        // a stored no-op — the historical scenarios are untouched.
        session.SetWaterHighResEnabled(high_res);
        EXPECT_TRUE(session.CreateWorld("WaterDet", "777", "default"));
        SHIELD_WorldSystem* world = session.GetWorldSystem();
        EXPECT_NE(world, nullptr);
        world->debug_set_streaming_radius_cap(kStreamRadiusCap);
        auto* physics = session.GetPhysicsSystem();
        const Vec3 spawn = session.GetMetadata().spawnPoint;
        // Start the traverse AT the wet body so the capped disc carries water (and
        // its seams) from the first ticks; the +8 m/tick move still streams, inits
        // and simulates fresh water chunks every activation.
        const Vec3 start = find_wet_anchor(world, spawn);
        for (int t = 0; t < ticks; ++t) {
            const float x = start.x + static_cast<float>(t) * 8.0f; // ~8 m/tick traverse
            const float z = start.z;
            const Vec3 anchor(x, world->GetTerrainHeightAt(x, z) + 2.0f, z);
            world->update(session.GetRegistry(), {anchor}, physics);
            world->wait_for_streaming_jobs();
            // the integer mass invariant (Σdepth change == Σsource − Σsink) must hold
            // every tick — any seam leak or non-deterministic rounding flips it.
            EXPECT_TRUE(world->debug_water_mass_ok())
                << "tick " << t
                << ": fixed-point water mass invariant VIOLATED (leak/rounding bug)";
            const auto wh = world->debug_water_state_hash();
            hashes.push_back(wh.hash);
            water_chunks_out = wh.water_chunks;
            const std::int64_t d = world->debug_max_water_depth_mm();
            if (d > max_depth_out)
                max_depth_out = d;
            //  cross-chunk CONTINUITY — seam cell-pairs wet on both sides of a chunk border.
            const int sw = world->debug_water_seam_wet_pairs();
            if (sw > max_seam_wet_out)
                max_seam_wet_out = sw;
        }
    }
    jobs.shutdown();
    return hashes;
}

constexpr int kReplayTicks = 64;
constexpr int kWeatherRainTicks = 32;
constexpr int kSourceWarmupTicks = 24;
constexpr int kSourceObservationTicks = 8;
constexpr int kFiniteHydrologyTicks = 32;

// Two independent runs with the same seed + same anchor path must produce the identical per-tick
// water-state hash sequence. (Synchronous water sim today → passes. An async integration whose
// timing varies run-to-run would diverge here.)
TEST(WaterDeterminism, LiveWaterSimIsRunReplayDeterministic) {
    const HeadlessRoot root;
    std::size_t water_chunks_a = 0, water_chunks_b = 0;
    std::int64_t max_depth_a = 0, max_depth_b = 0;
    int seam_wet_a = 0, seam_wet_b = 0;
    const auto seq_a = run_water_sequence(
        root.root_string(), kReplayTicks, water_chunks_a, max_depth_a, seam_wet_a);
    const auto seq_b = run_water_sequence(
        root.root_string(), kReplayTicks, water_chunks_b, max_depth_b, seam_wet_b);

    ASSERT_GT(water_chunks_a, 0u)
        << "no water chunks were simulated — the test is vacuous (no live water exercised); "
           "pick a wetter preset or a path that crosses rivers";
    ASSERT_EQ(seq_a.size(), seq_b.size());
    EXPECT_EQ(seq_a, seq_b)
        << "live water-sim state diverged between two identical runs — the water sim is "
           "NON-DETERMINISTIC (run!=replay / would desync host==peer)";
    // the river-bearing world must carry FLOWING water — some cell holds depth > 0
    // (carved river channels filled from deterministic sources).
    EXPECT_GT(max_depth_a, 0)
        << "no cell ever held water depth > 0 — rivers never filled (sources/seeding broken)";
    EXPECT_EQ(max_depth_a, max_depth_b)
        << "max water depth differs run-to-run — fixed-point sim is non-deterministic";
    // CROSS-CHUNK CONTINUITY: at some tick a river/lake spans a chunk seam with water
    // on BOTH sides (cross-chunk owner-edge flux working). Internal-edges-only drains at the
    // seam and this stays 0. Deterministic run-to-run.
    EXPECT_GT(seam_wet_a, 0) << "no chunk-seam ever had water on both sides — cross-chunk flux not "
                                "flowing (rivers pool at seams)";
    EXPECT_EQ(seam_wet_a, seam_wet_b)
        << "cross-chunk seam continuity differs run-to-run — non-deterministic";
}

// TERRAFORM coupling. Tick a world to a water steady-state, then DIG (lower the
// integer water bed by 4 m over a 24 m region) mid-sim and tick again. Returns the pre/post
// water-state hash, whether the mass invariant held throughout, and the pre/post max depth.
struct DigResult {
    std::uint64_t pre_hash = 0, post_hash = 0;
    bool mass_ok = true;
    std::int64_t pre_max = 0, post_max = 0;
};

DigResult run_dig_drain(const std::string& root) {
    JobSystem jobs;
    jobs.startup();
    DigResult r;
    {
        GameSession session;
        session.SetActiveRegionsEnabled(false);
        session.SetAetherStateEnabled(false);
        session.SetWaterHighResEnabled(false);
        session.SetFiniteHydrologyEnabled(false);
        session.SetWeatherRainEnabled(false);
        session.SetWeatherEventsEnabled(false);
        session.SetJobSystem(&jobs);
        session.SetRootPath(root);
        EXPECT_TRUE(session.CreateWorld("WaterDig", "777", "default"));
        SHIELD_WorldSystem* world = session.GetWorldSystem();
        world->debug_set_streaming_radius_cap(kStreamRadiusCap);
        auto* physics = session.GetPhysicsSystem();
        const Vec3 spawn = session.GetMetadata().spawnPoint;
        const Vec3 anchor = find_wet_anchor(world, spawn); // dig at the wet body's edge
        auto tick = [&] {
            world->update(session.GetRegistry(), {anchor}, physics);
            world->wait_for_streaming_jobs();
            if (!world->debug_water_mass_ok())
                r.mass_ok = false;
        };
        for (int t = 0; t < 80; ++t)
            tick(); // settle a water body
        r.pre_hash = world->debug_water_state_hash().hash;
        r.pre_max = world->debug_max_water_depth_mm();
        world->EditTerrainBed(anchor, -4000, 24.0f); // DIG: carve the bed down 4 m
        for (int t = 0; t < 80; ++t)
            tick(); // solver drains/pools into the new bed
        r.post_hash = world->debug_water_state_hash().hash;
        r.post_max = world->debug_max_water_depth_mm();
    }
    jobs.shutdown();
    return r;
}

// The terraform bed edit must be DETERMINISTIC (lockstep-safe), MASS-CONSERVING, and the water must
// RESPOND to it — the core of "terraform land to drain/dam a river".
TEST(WaterDeterminism, TerraformBedEditIsDeterministicAndConserving) {
    const HeadlessRoot root;
    const DigResult a = run_dig_drain(root.root_string());
    const DigResult b = run_dig_drain(root.root_string());
    EXPECT_TRUE(a.mass_ok)
        << "the integer mass invariant was VIOLATED during/after the terraform edit";
    EXPECT_EQ(a.pre_hash, b.pre_hash) << "pre-edit water state is non-deterministic";
    EXPECT_EQ(a.post_hash, b.post_hash)
        << "the terraform edit is NON-DETERMINISTIC (post-edit water diverged "
           "run-to-run — would desync host==peer)";
    EXPECT_NE(a.post_hash, a.pre_hash) << "the bed edit had no effect on the water state";
    // The full state hash proves the field responded. A global maximum can
    // legitimately remain unchanged when an unrelated cell is already the
    // deepest point, so it is diagnostic rather than a correctness oracle.
    EXPECT_EQ(a.post_max, b.post_max) << "post-dig max depth differs run-to-run";
}

// Dam complement of the dig test. Raise the integer water bed
// (+4 m over a 24 m region) under a settled water body: the displaced water must go SOMEWHERE
// (mass invariant), the field must respond (pool against the new dam / spread), and the whole
// interaction must be run==replay deterministic — "terraform land to dam a river", the second
// half of the water-interaction contract.
DigResult run_dam_pool(const std::string& root) {
    JobSystem jobs;
    jobs.startup();
    DigResult r;
    {
        GameSession session;
        session.SetActiveRegionsEnabled(false);
        session.SetAetherStateEnabled(false);
        session.SetWaterHighResEnabled(false);
        session.SetFiniteHydrologyEnabled(false);
        session.SetWeatherRainEnabled(false);
        session.SetWeatherEventsEnabled(false);
        session.SetJobSystem(&jobs);
        session.SetRootPath(root);
        EXPECT_TRUE(session.CreateWorld("WaterDam", "777", "default"));
        SHIELD_WorldSystem* world = session.GetWorldSystem();
        world->debug_set_streaming_radius_cap(kStreamRadiusCap);
        auto* physics = session.GetPhysicsSystem();
        const Vec3 spawn = session.GetMetadata().spawnPoint;
        const Vec3 anchor = find_wet_anchor(world, spawn); // dam at the wet body's edge
        auto tick = [&] {
            world->update(session.GetRegistry(), {anchor}, physics);
            world->wait_for_streaming_jobs();
            if (!world->debug_water_mass_ok())
                r.mass_ok = false;
        };
        for (int t = 0; t < 80; ++t)
            tick(); // settle a water body
        r.pre_hash = world->debug_water_state_hash().hash;
        r.pre_max = world->debug_max_water_depth_mm();
        world->EditTerrainBed(anchor, +4000, 24.0f); // DAM: raise the bed 4 m
        for (int t = 0; t < 80; ++t)
            tick(); // displaced water pools/spreads
        r.post_hash = world->debug_water_state_hash().hash;
        r.post_max = world->debug_max_water_depth_mm();
    }
    jobs.shutdown();
    return r;
}

TEST(WaterDeterminism, DamBedEditPoolsWaterDeterministically) {
    const HeadlessRoot root;
    const DigResult a = run_dam_pool(root.root_string());
    const DigResult b = run_dam_pool(root.root_string());
    EXPECT_TRUE(a.mass_ok) << "the integer mass invariant was VIOLATED during/after the dam edit";
    EXPECT_EQ(a.pre_hash, b.pre_hash) << "pre-edit water state is non-deterministic";
    EXPECT_EQ(a.post_hash, b.post_hash)
        << "the dam edit is NON-DETERMINISTIC (post-edit water diverged "
           "run-to-run — would desync host==peer)";
    EXPECT_EQ(a.post_max, b.post_max) << "post-dam max depth differs run-to-run";
    EXPECT_NE(a.post_hash, a.pre_hash) << "the dam edit had no effect on the water state";
    // The changed full-state hash above is the non-vacuous response proof; the
    // maximum alone may be owned by an unaffected cell elsewhere.
}

// Weather-driven rain determinism. With finite hydrology and
// the weather system wired as the rain source (per-cell PrecipitationAt, integer-
// quantized AT THE BOUNDARY), two identical runs must produce identical per-tick
// water-state hash sequences, and the rain must actually LAND (the rained world's
// final state differs from an unrained control). The weather state here is the boot
// state (this harness ticks the world system directly, not TickSimulation) — constant
// but non-trivial precipitation, which is exactly what the quantization + coupling
// determinism claim needs.
struct RainResult {
    std::vector<std::uint64_t> hashes;
    bool mass_ok = true;
    std::int64_t final_max = 0;
};

RainResult run_weather_rain(const std::string& root, bool wire_weather) {
    JobSystem jobs;
    jobs.startup();
    RainResult r;
    {
        GameSession session;
        session.SetActiveRegionsEnabled(false);
        session.SetAetherStateEnabled(false);
        session.SetWaterHighResEnabled(false);
        session.SetFiniteHydrologyEnabled(false);
        session.SetWeatherRainEnabled(false);
        session.SetWeatherEventsEnabled(false);
        session.SetJobSystem(&jobs);
        session.SetRootPath(root);
        // The wiring must be REQUESTED pre-world (the session wires it at create,
        // mirroring the sim.hydrology_weather production path).
        session.SetWeatherRainEnabled(wire_weather, /*scale_mm=*/40);
        EXPECT_TRUE(session.CreateWorld("WeatherRain", "777", "default"));
        SHIELD_WorldSystem* world = session.GetWorldSystem();
        world->debug_set_streaming_radius_cap(kStreamRadiusCap);
        auto* physics = session.GetPhysicsSystem();
        // Finite hydrology: rain is the water source ( semantics).
        world->SetWaterHydrology(/*finite=*/true, /*rain=*/0, /*evap=*/1);
        const Vec3 spawn = session.GetMetadata().spawnPoint;
        const Vec3 anchor = find_wet_anchor(world, spawn);
        for (int t = 0; t < kWeatherRainTicks; ++t) {
            // Advance the weather deterministically (a pure function of seed + tick +
            // anchor) so storm cells/precip exist — this harness bypasses
            // TickSimulation, which normally does this before water each tick.
            if (auto* weather = session.GetWeatherSystem()) {
                weather->Update(
                    static_cast<std::uint64_t>(t), anchor, session.GetWindFieldSystem());
            }
            world->update(session.GetRegistry(), {anchor}, physics);
            world->wait_for_streaming_jobs();
            if (!world->debug_water_mass_ok())
                r.mass_ok = false;
            r.hashes.push_back(world->debug_water_state_hash().hash);
        }
        r.final_max = world->debug_max_water_depth_mm();
    }
    jobs.shutdown();
    return r;
}

TEST(WaterDeterminism, WeatherDrivenRainIsDeterministic) {
    const HeadlessRoot root;
    const RainResult a = run_weather_rain(root.root_string(), true);
    const RainResult b = run_weather_rain(root.root_string(), true);
    const RainResult control = run_weather_rain(root.root_string(), false);
    EXPECT_TRUE(a.mass_ok) << "mass invariant VIOLATED under weather-driven rain";
    ASSERT_EQ(a.hashes.size(), static_cast<std::size_t>(kWeatherRainTicks));
    ASSERT_EQ(a.hashes.size(), b.hashes.size());
    ASSERT_EQ(a.hashes.size(), control.hashes.size());
    EXPECT_EQ(a.hashes, b.hashes)
        << "weather-driven rain diverged between two identical runs — the coupling is "
           "NON-DETERMINISTIC (float leak past the quantization boundary?)";
    // The rain LANDED: the rained world's final water state differs from the
    // unrained finite-hydrology control (which only evaporates).
    ASSERT_FALSE(a.hashes.empty());
    EXPECT_NE(a.hashes.back(), control.hashes.back())
        << "wiring the weather rain changed NOTHING — the coupling is not landing water";
}

// water-source: SOURCE INJECTION routes through the fixed-point mm domain.
// The proof leans on derived-state reclassification: the water hash covers ONLY the mm truth (the
// float mirrors are Render-classified) — so if the FlowingWaterSourceComponent injection still
// wrote only the float mirror (the pre-water-source bug), the sourced world's hash would EQUAL the
// control's and this test would fail. Deterministic: two sourced runs match.
struct SourceResult {
    std::vector<std::uint64_t> hashes;
    bool mass_ok = true;
    bool found_water = false;
    std::int64_t sources_seen = 0;
    std::int64_t injected_mm = 0;
};

SourceResult run_with_source(const std::string& root, bool add_source) {
    JobSystem jobs;
    jobs.startup();
    SourceResult r;
    {
        GameSession session;
        session.SetActiveRegionsEnabled(false);
        session.SetAetherStateEnabled(false);
        session.SetWaterHighResEnabled(false);
        session.SetFiniteHydrologyEnabled(false);
        session.SetWeatherRainEnabled(false);
        session.SetWeatherEventsEnabled(false);
        session.SetJobSystem(&jobs);
        session.SetRootPath(root);
        EXPECT_TRUE(session.CreateWorld("WaterSrc", "777", "default"));
        SHIELD_WorldSystem* world = session.GetWorldSystem();
        world->debug_set_streaming_radius_cap(kStreamRadiusCap);
        auto* physics = session.GetPhysicsSystem();
        const Vec3 spawn = session.GetMetadata().spawnPoint;
        const Vec3 anchor = find_wet_anchor(world, spawn);
        auto tick = [&] {
            world->update(session.GetRegistry(), {anchor}, physics);
            world->wait_for_streaming_jobs();
            if (!world->debug_water_mass_ok())
                r.mass_ok = false;
        };
        for (int t = 0; t < kSourceWarmupTicks; ++t)
            tick(); // let the spawn area's water grids init
        // Sources inject only into gridded chunks, and a spring dropped in the
        // river's SINK band is clamped back to equilibrium within the same tick
        // (neutral-state boundary conditions — zero post-tick trace, hash-invisible).
        // So: find a GRIDDED position (any wet cell qualifies), DIG A PIT a few
        // metres off the wet cell in BOTH runs (dug pits verifiably hold water —
        // the dig gate), and spring INTO the pit only in the sourced run. The
        // pit is not a sink; the spring's water accumulates there.
        // The anchor sits at the wet body, so scan chunk-granular around IT out
        // to the streaming cap — everything further is not resident.
        float wet_x = anchor.x, wet_z = anchor.z;
        for (int gz = -kStreamRadiusCap; gz <= kStreamRadiusCap && !r.found_water; ++gz) {
            for (int gx = -kStreamRadiusCap; gx <= kStreamRadiusCap && !r.found_water; ++gx) {
                const float px = anchor.x + static_cast<float>(gx) * 16.0f;
                const float pz = anchor.z + static_cast<float>(gz) * 16.0f;
                if (world->debug_water_grid_at(px, pz)) {
                    wet_x = px;
                    wet_z = pz;
                    r.found_water = true;
                }
            }
        }
        const Vec3 pit(wet_x + 6.0f, 0.0f, wet_z + 6.0f);
        world->EditTerrainBed(pit, -4000, 5.0f); // both runs dig the same pit
        if (add_source) {
            auto& reg = session.GetRegistry();
            const auto e = reg.create();
            auto& tf = reg.emplace<Luminumbra::Components::TransformComponent>(e);
            tf.position = Vec3(pit.x, world->GetTerrainHeightAt(pit.x, pit.z), pit.z);
            auto& src = reg.emplace<Luminumbra::Components::FlowingWaterSourceComponent>(e);
            src.flow_rate = 40.0f; // strong spring: >= 1 mm/cell/tick after quantization
        }
        for (int t = 0; t < kSourceObservationTicks; ++t) {
            tick();
            r.hashes.push_back(world->debug_water_state_hash().hash);
        }
        r.sources_seen = world->debug_water_sources_seen();
        r.injected_mm = world->debug_water_source_injected_mm();
    }
    jobs.shutdown();
    return r;
}

TEST(WaterDeterminism, SourceInjectionRoutesThroughFixedPoint) {
    const HeadlessRoot root;
    const SourceResult a = run_with_source(root.root_string(), true);
    const SourceResult b = run_with_source(root.root_string(), true);
    const SourceResult control = run_with_source(root.root_string(), false);
    ASSERT_TRUE(a.found_water)
        << "no GRIDDED chunk within 80 m of spawn (vacuous test; widen the scan)";
    EXPECT_TRUE(a.mass_ok);
    ASSERT_EQ(a.hashes.size(), static_cast<std::size_t>(kSourceObservationTicks));
    ASSERT_EQ(a.hashes.size(), b.hashes.size());
    ASSERT_EQ(a.hashes.size(), control.hashes.size());
    EXPECT_EQ(a.hashes, b.hashes) << "source injection is NON-DETERMINISTIC across identical runs";
    ASSERT_FALSE(a.hashes.empty());
    // Bisect diagnostics: the loop must SEE the springs, and mm must LAND.
    EXPECT_GT(a.sources_seen, 0)
        << "the injection loop never saw the source entities (view/registry wiring)";
    EXPECT_GT(a.injected_mm, 0) << "sources seen (" << a.sources_seen
                                << ") but ZERO mm injected — the chunk "
                                   "lookup / grid guard / quantization is eating the spring";
    // Compare the FULL sequences: even if a sink eventually re-equilibrates the
    // body, SOME post-tick state along the way must differ once mm water landed.
    EXPECT_NE(a.hashes, control.hashes)
        << "the FlowingWaterSourceComponent injection did not reach the HASHED mm truth at "
           "ANY tick — it is writing the float mirror only (the pre-water-source bug)";
}

// PLAYER VOXEL DIG. The headline player action: carve a sphere out of the
// actual VOXEL terrain (not just the water bed) mid-sim, which remeshes the terrain AND drains
// the water into the new pit. EditTerrainVoxel must edit >0 chunks, be run==replay deterministic
// (sdf_data is hashed+persisted; the water couple feeds the water-state hash), conserve mass, and
// the water must respond.
struct VoxelDigResult {
    int chunks_edited = 0;
    std::uint64_t pre_hash = 0, post_hash = 0;
    bool mass_ok = true;
    std::int64_t pre_max = 0, post_max = 0;
};

VoxelDigResult run_voxel_dig(const std::string& root) {
    JobSystem jobs;
    jobs.startup();
    VoxelDigResult r;
    {
        GameSession session;
        session.SetActiveRegionsEnabled(false);
        session.SetAetherStateEnabled(false);
        session.SetWaterHighResEnabled(false);
        session.SetFiniteHydrologyEnabled(false);
        session.SetWeatherRainEnabled(false);
        session.SetWeatherEventsEnabled(false);
        session.SetJobSystem(&jobs);
        session.SetRootPath(root);
        EXPECT_TRUE(session.CreateWorld("VoxelDig", "777", "default"));
        SHIELD_WorldSystem* world = session.GetWorldSystem();
        world->debug_set_streaming_radius_cap(kStreamRadiusCap);
        auto* physics = session.GetPhysicsSystem();
        const Vec3 spawn = session.GetMetadata().spawnPoint;
        const Vec3 anchor = find_wet_anchor(world, spawn);
        auto tick = [&] {
            world->update(session.GetRegistry(), {anchor}, physics);
            world->wait_for_streaming_jobs();
            if (!world->debug_water_mass_ok())
                r.mass_ok = false;
        };
        for (int t = 0; t < 80; ++t)
            tick(); // settle a water body
        r.pre_hash = world->debug_water_state_hash().hash;
        r.pre_max = world->debug_max_water_depth_mm();
        // DIG a 4 m sphere centred just below the surface beside the wet body —
        // carves voxel terrain + verifiably drains real adjacent water.
        const Vec3 dig_center(
            anchor.x, world->GetTerrainHeightAt(anchor.x, anchor.z) - 2.0f, anchor.z);
        r.chunks_edited = world->EditTerrainVoxel(dig_center, 4.0f, /*fill=*/false, physics);
        for (int t = 0; t < 80; ++t)
            tick(); // solver drains/pools into the carved pit
        r.post_hash = world->debug_water_state_hash().hash;
        r.post_max = world->debug_max_water_depth_mm();
    }
    jobs.shutdown();
    return r;
}

TEST(WaterDeterminism, PlayerVoxelDigIsDeterministicCarvesTerrainAndDrains) {
    const HeadlessRoot root;
    const VoxelDigResult a = run_voxel_dig(root.root_string());
    const VoxelDigResult b = run_voxel_dig(root.root_string());
    EXPECT_GT(a.chunks_edited, 0) << "EditTerrainVoxel carved no chunks — the dig sphere never "
                                     "overlapped streamed voxel terrain";
    EXPECT_EQ(a.chunks_edited, b.chunks_edited) << "voxel-dig chunk count is non-deterministic";
    EXPECT_TRUE(a.mass_ok) << "the integer mass invariant was VIOLATED during/after the voxel dig";
    EXPECT_EQ(a.pre_hash, b.pre_hash) << "pre-dig water state is non-deterministic";
    EXPECT_EQ(a.post_hash, b.post_hash)
        << "the voxel dig is NON-DETERMINISTIC (post-edit water diverged "
           "run-to-run — would desync host==peer)";
    EXPECT_NE(a.post_hash, a.pre_hash) << "the voxel dig had no effect on the water state";
}

// Finite hydrology — rain-fed, drainable, conserved water. Tick a world with the perpetual
// river source REMOVED and a deterministic rain input, and confirm the water state is run==replay
// identical, mass-conserving, and that rain actually accumulates (max depth grows).
struct HydroResult {
    std::vector<std::uint64_t> hashes;
    std::int64_t land_water =
        0; // standing water ON LAND (excludes the sea) — the rain ground-truth
    bool mass_ok = true;
};

HydroResult
run_rain_hydrology(const std::string& root, int ticks, std::int32_t rain_mm, std::int32_t evap_mm) {
    JobSystem jobs;
    jobs.startup();
    HydroResult r;
    {
        GameSession session;
        session.SetActiveRegionsEnabled(false);
        session.SetAetherStateEnabled(false);
        session.SetWaterHighResEnabled(false);
        session.SetFiniteHydrologyEnabled(false);
        session.SetWeatherRainEnabled(false);
        session.SetWeatherEventsEnabled(false);
        session.SetJobSystem(&jobs);
        session.SetRootPath(root);
        EXPECT_TRUE(session.CreateWorld("Hydro", "777", "default"));
        SHIELD_WorldSystem* world = session.GetWorldSystem();
        world->debug_set_streaming_radius_cap(kStreamRadiusCap);
        auto* physics = session.GetPhysicsSystem();
        world->SetWaterHydrology(
            /*finite=*/true, rain_mm, evap_mm); // no source, rain on, optional evap
        const Vec3 spawn = session.GetMetadata().spawnPoint;
        // Wet anchor: the nearest shoreline keeps both water AND land in the
        // capped disc (the land-water probe needs land cells to rain on).
        const Vec3 anchor = find_wet_anchor(world, spawn);
        for (int t = 0; t < ticks; ++t) {
            world->update(session.GetRegistry(), {anchor}, physics);
            world->wait_for_streaming_jobs();
            if (!world->debug_water_mass_ok())
                r.mass_ok = false;
            r.hashes.push_back(world->debug_water_state_hash().hash);
        }
        r.land_water = world->debug_land_water_volume_mm();
    }
    jobs.shutdown();
    return r;
}

// Finite hydrology must be deterministic AND rain must genuinely accumulate ON LAND (not just leave
// the pre-existing sea, which a max-depth probe can't distinguish). Compare a rain run to a no-rain
// run on the identical world: the rain run must hold strictly more land water, and be run==replay
// identical.
TEST(WaterDeterminism, FiniteHydrologyRainFillsLandDeterministically) {
    const HeadlessRoot root;
    const HydroResult rain_a =
        run_rain_hydrology(root.root_string(), kFiniteHydrologyTicks, /*rain=*/30, /*evap=*/0);
    const HydroResult rain_b =
        run_rain_hydrology(root.root_string(), kFiniteHydrologyTicks, /*rain=*/30, /*evap=*/0);
    const HydroResult dry =
        run_rain_hydrology(root.root_string(), kFiniteHydrologyTicks, /*rain=*/0, /*evap=*/0);
    EXPECT_TRUE(rain_a.mass_ok)
        << "finite-hydrology mass invariant VIOLATED (rain/evap accounting bug)";
    ASSERT_EQ(rain_a.hashes.size(), static_cast<std::size_t>(kFiniteHydrologyTicks));
    ASSERT_EQ(rain_a.hashes.size(), rain_b.hashes.size());
    ASSERT_EQ(rain_a.hashes.size(), dry.hashes.size());
    EXPECT_EQ(rain_a.hashes, rain_b.hashes)
        << "finite-hydrology water state diverged run-to-run — rain path is NON-DETERMINISTIC";
    EXPECT_EQ(rain_a.land_water, rain_b.land_water)
        << "land water differs run-to-run — non-deterministic";
    EXPECT_GT(rain_a.land_water, dry.land_water)
        << "rain did NOT add water on land (rain=" << rain_a.land_water
        << " vs dry=" << dry.land_water
        << ") — the rainfall input is not accumulating in the terrain";
}

// gated High-resolution water (sim.water_high_res). With the flag ON the session
// runs the 16x16 (1 m cell) grid: A/B determinism, the mass invariant and the
// non-vacuity guards must all hold exactly as at Medium, the hashed state must
// actually differ from a Medium run (the flag is not a no-op), and the config
// sub-hash must move off the all-defaults baseline — the same contract every
// hashed sim flag carries (see sim.hydrology_weather's wiring comment).
constexpr int kHighResTicks = 32;

TEST(WaterDeterminism, HighResWaterFlagIsDeterministicAndMovesConfigSubHash) {
    // Shipping High contributes to the config sub-hash; explicit Medium changes it.
    const auto defaults = luminumbra::core::SystemConfig::Defaults();
    EXPECT_FALSE(defaults.ComputeConfigSubHash().empty());
    const auto cfg = luminumbra::core::SystemConfig::FromJsonString(
        R"({ "sim": { "water_high_res": { "enabled": true } } })");
    ASSERT_TRUE(cfg.enabled(luminumbra::core::SysKey::SimWaterHighRes));
    EXPECT_FALSE(cfg.ComputeConfigSubHash().empty())
        << "sim.water_high_res is enabled but contributes no config sub-hash bytes";
    EXPECT_EQ(cfg.ComputeConfigSubHash(), defaults.ComputeConfigSubHash());
    const auto medium = luminumbra::core::SystemConfig::FromJsonString(
        R"({"sim":{"water_high_res":{"enabled":false}}})");
    EXPECT_NE(cfg.ComputeConfigSubHash(), medium.ComputeConfigSubHash());

    const HeadlessRoot root;
    std::size_t water_chunks_a = 0, water_chunks_b = 0, water_chunks_med = 0;
    std::int64_t max_depth_a = 0, max_depth_b = 0, max_depth_med = 0;
    int seam_wet_a = 0, seam_wet_b = 0, seam_wet_med = 0;
    const auto seq_a = run_water_sequence(root.root_string(),
                                          kHighResTicks,
                                          water_chunks_a,
                                          max_depth_a,
                                          seam_wet_a,
                                          /*high_res=*/true);
    const auto seq_b = run_water_sequence(root.root_string(),
                                          kHighResTicks,
                                          water_chunks_b,
                                          max_depth_b,
                                          seam_wet_b,
                                          /*high_res=*/true);
    const auto seq_med = run_water_sequence(
        root.root_string(), kHighResTicks, water_chunks_med, max_depth_med, seam_wet_med);

    ASSERT_GT(water_chunks_a, 0u) << "no water chunks were simulated at High — vacuous";
    ASSERT_EQ(seq_a.size(), seq_b.size());
    EXPECT_EQ(seq_a, seq_b) << "High-resolution water diverged between two identical runs — "
                               "NON-DETERMINISTIC (would desync host==peer)";
    EXPECT_GT(max_depth_a, 0) << "no cell ever held depth > 0 at High — water never filled";
    EXPECT_EQ(max_depth_a, max_depth_b);
    EXPECT_GT(seam_wet_a, 0) << "no chunk-seam ever had water on both sides at High — "
                                "cross-chunk flux not flowing on the 16x16 grid";
    EXPECT_EQ(seam_wet_a, seam_wet_b);
    // The flag must CHANGE the hashed water state (the 16x16 mm arrays cannot hash
    // like the 8x8 ones once any water chunk exists).
    ASSERT_EQ(seq_a.size(), seq_med.size());
    EXPECT_NE(seq_a.back(), seq_med.back())
        << "High-resolution water hashed identically to Medium — the flag did nothing";
}

// SAVE MIGRATION. current_water_resolution is persisted per chunk; a session whose
// sim.water_high_res flag mismatches the loaded chunks must converge in ONE boot-time
// pass (LoadWorldStateFrom -> MigrateWaterSimResolution) — left to the live path it
// would resize at 1 chunk/tick while the seam pass (which hard-gates on equal
// resolution) walls off water at every mixed seam. Proven both directions:
// Medium save -> High session and High save -> Medium session.
struct MigrationLoadResult {
    std::size_t adopted = 0;
    std::size_t off_res_after_load = 0; // must be 0 BEFORE the first tick
    int session_res = 0;
    std::size_t water_chunks = 0;
    std::int64_t max_depth = 0;
    int seam_wet_max = 0;
    bool mass_ok = true;
};

// Create a world, settle water at the wet anchor, make one voxel edit (arming the
// full-snapshot save path), and persist the streamed state into save_dir.
void save_world_with_water(const std::string& root, const fs::path& save_dir, bool high_res) {
    JobSystem jobs;
    jobs.startup();
    {
        GameSession session;
        session.SetActiveRegionsEnabled(false);
        session.SetAetherStateEnabled(false);
        session.SetWaterHighResEnabled(false);
        session.SetFiniteHydrologyEnabled(false);
        session.SetWeatherRainEnabled(false);
        session.SetWeatherEventsEnabled(false);
        session.SetJobSystem(&jobs);
        session.SetRootPath(root);
        session.SetWaterHighResEnabled(high_res);
        ASSERT_TRUE(session.CreateWorld("MigrationSave", "777", "default"));
        SHIELD_WorldSystem* world = session.GetWorldSystem();
        world->debug_set_streaming_radius_cap(kStreamRadiusCap);
        auto* physics = session.GetPhysicsSystem();
        const Vec3 anchor = find_wet_anchor(world, session.GetMetadata().spawnPoint);
        for (int t = 0; t < 48; ++t) {
            world->update(session.GetRegistry(), {anchor}, physics);
            world->wait_for_streaming_jobs();
        }
        // The incremental save contract writes nothing for a never-edited world; one
        // real voxel edit arms the full snapshot (the PlayerVoxelDig pattern).
        const Vec3 dig_center(
            anchor.x, world->GetTerrainHeightAt(anchor.x, anchor.z) - 2.0f, anchor.z);
        ASSERT_GT(world->EditTerrainVoxel(dig_center, 4.0f, /*fill=*/false, physics), 0);
        for (int t = 0; t < 8; ++t) {
            world->update(session.GetRegistry(), {anchor}, physics);
            world->wait_for_streaming_jobs();
        }
        ASSERT_TRUE(session.SaveWorldStateTo(save_dir));
    }
    jobs.shutdown();
}

// Load save_dir into a fresh session with the given flag, capture the migration
// convergence BEFORE the first tick, then tick and collect the water guards.
MigrationLoadResult
load_world_and_probe(const std::string& root, const fs::path& save_dir, bool high_res) {
    JobSystem jobs;
    jobs.startup();
    MigrationLoadResult r;
    {
        GameSession session;
        session.SetActiveRegionsEnabled(false);
        session.SetAetherStateEnabled(false);
        session.SetWaterHighResEnabled(false);
        session.SetFiniteHydrologyEnabled(false);
        session.SetWeatherRainEnabled(false);
        session.SetWeatherEventsEnabled(false);
        session.SetJobSystem(&jobs);
        session.SetRootPath(root);
        session.SetWaterHighResEnabled(high_res);
        EXPECT_TRUE(session.CreateWorld("MigrationLoad", "777", "default"));
        SHIELD_WorldSystem* world = session.GetWorldSystem();
        world->debug_set_streaming_radius_cap(kStreamRadiusCap);
        EXPECT_TRUE(session.LoadWorldStateFrom(save_dir));
        r.adopted = session.GetLastLoadedChunkCount();
        // The boot migration must have converged BEFORE the first live tick: no
        // loaded water chunk may still carry a mismatched resolution (a mismatch
        // would silence the seam pass — a water wall).
        r.off_res_after_load = world->debug_water_chunks_off_resolution();
        r.session_res = world->debug_water_sim_resolution();
        auto* physics = session.GetPhysicsSystem();
        const Vec3 anchor = find_wet_anchor(world, session.GetMetadata().spawnPoint);
        for (int t = 0; t < 16; ++t) {
            world->update(session.GetRegistry(), {anchor}, physics);
            world->wait_for_streaming_jobs();
            if (!world->debug_water_mass_ok())
                r.mass_ok = false;
            r.seam_wet_max = std::max(r.seam_wet_max, world->debug_water_seam_wet_pairs());
        }
        r.water_chunks = world->debug_water_state_hash().water_chunks;
        r.max_depth = world->debug_max_water_depth_mm();
    }
    jobs.shutdown();
    return r;
}

TEST(WaterDeterminism, WaterResolutionMigrationConvergesAtLoadBothWays) {
    const HeadlessRoot root;
    const fs::path save_med = fs::path(root.root_string()) / "save_medium";
    const fs::path save_high = fs::path(root.root_string()) / "save_high";
    save_world_with_water(root.root_string(), save_med, /*high_res=*/false);
    save_world_with_water(root.root_string(), save_high, /*high_res=*/true);

    const MigrationLoadResult up =
        load_world_and_probe(root.root_string(), save_med, /*high_res=*/true);
    const MigrationLoadResult down =
        load_world_and_probe(root.root_string(), save_high, /*high_res=*/false);

    for (const auto* r : {&up, &down}) {
        const bool is_up = (r == &up);
        SCOPED_TRACE(is_up ? "Medium save -> High session" : "High save -> Medium session");
        ASSERT_GT(r->adopted, 0u) << "no chunks were adopted from the save — vacuous";
        EXPECT_EQ(r->session_res, is_up ? 16 : 8);
        EXPECT_EQ(r->off_res_after_load, 0u)
            << "loaded water chunks still carry the saved resolution after LoadWorldStateFrom "
               "— the boot migration did not converge before the first tick (water walls)";
        EXPECT_TRUE(r->mass_ok) << "mass invariant violated while ticking the migrated world";
        EXPECT_GT(r->water_chunks, 0u);
        EXPECT_GT(r->max_depth, 0) << "the migrated world lost its water";
        EXPECT_GT(r->seam_wet_max, 0)
            << "no wet chunk-seam after migration — cross-chunk flux is walled off "
               "(resolution mismatch would look exactly like this)";
    }
}

// PHYSICAL COMPARABILITY of the gated High resolution. The per-edge flow constants are
// resolution-scaled (WaterSystem.cpp's derivation: K_ACCEL ∝ res^2 for overlapping columns,
// ∝ res at free falls; MIN_FLOW_MM ∝ 1/res, FRICTION per-tick so unchanged), so High must reproduce
// Medium's physics: a pit dug beside a settled water body fills with the same physical volume,
// and a dam raised under it displaces the same physical volume out of the edit disc.
//
// Two resolution-parity probes share one harness. The only difference is who decides how often a
// chunk is simulated:
//   * HighResWaterMatchesMediumPhysicsPerSimPass compares the solver itself. Both resolutions step
//     every awake chunk every tick (the boot-settle mode, which lifts the cell-budget window), so
//     High/Medium differ only by the resolution-scaled constants. Bands [0.85, 1.30] (pit fill) and
//     [0.15, 1.50] (dam displacement).
//   * HighResWaterFrontKeepsPriorityCadenceOverMediumFlatWindow keeps the shipped cell-budget
//     windows. Medium's flat rotating window steps each of the ~375 awake chunks in the capped
//     disc about 15% of ticks, while High's activity-priority window steps the edited front chunks
//     up to every tick (a dam: 192 of 192 ticks) and starves quiet chunks. That deliberate
//     difference, not the physics, produced the settled-probe excess of issue #1583: with the
//     window removed the same probe measures pit 0.95-1.05x and dam 0.72-0.82x at 4..192 ticks,
//     while with the windows in place the pit reads 2.0-2.8x early and 1.44x at 128 ticks, and
//     the dam 0.05x. Cadence remains the scheduler's domain (not folded into the physics
//     constants), so this probe keeps wide bounds around the measured wall-clock behaviour.
// The half-fill bound carries 2x safety for grid-discretization differences.
//
// Bands compare High(T)/Medium(T) area-normalized volumes. Before the settled baseline, the old
// fixed 80-tick bed edit concealed the cadence effect. Unscaled constants measured a positive dam
// fill (the response was slower than river inflow), so the sign still separates sharply.
// All-integer sim, one seed, capped streaming disc -> deterministic and bounded.
// Both discs must stay within these physical-volume spans for 64 consecutive ticks.
// 128 mm*m^2 over the 14 m disc is about 0.21 mm mean depth. A river crosses the 48 m disc and
// keeps churning by 2000-4000 mm*m^2 per 64 ticks at either resolution, so its span is the larger
// of 1024 and 0.2% of the window's peak volume. Use the whole window's range, not just endpoint
// drift (oscillation must fail).
// The 128-tick minimum also covers initial streaming/admission; the hard cap bounds runtime.
constexpr int kCompareSettleWindowTicks = 64;
constexpr int kCompareSettleMinTicks = 128;
constexpr int kCompareSettleMaxTicks = 1024;
constexpr std::int64_t kCompareNearTolerance = 128;
constexpr std::int64_t kCompareWideTolerance = 1024;
constexpr std::int64_t kCompareWideRelativeDivisor = 500; // 0.2% of the peak wide volume
constexpr int kCompareMedTicks = 128;
constexpr int kCompareCadence = 1; // priority keeps the actively changing High front on cadence
constexpr float kCompareEditRadiusM = 12.0f;
constexpr float kCompareProbeRadiusM = 14.0f;
constexpr float kCompareWideRadiusM = 48.0f;

class CompareSettleWindow {
public:
    void Observe(std::int64_t near_volume, std::int64_t wide_volume) {
        volumes_[next_] = {near_volume, wide_volume};
        next_ = (next_ + 1) % volumes_.size();
        count_ = std::min(count_ + 1, volumes_.size());
    }

    [[nodiscard]] std::array<std::int64_t, 2> Drift() const {
        auto low = volumes_.front();
        auto high = low;
        for (std::size_t i = 0; i < count_; ++i) {
            for (std::size_t disc = 0; disc < low.size(); ++disc) {
                low[disc] = std::min(low[disc], volumes_[i][disc]);
                high[disc] = std::max(high[disc], volumes_[i][disc]);
            }
        }
        return {high[0] - low[0], high[1] - low[1]};
    }

    [[nodiscard]] std::int64_t WideTolerance() const {
        std::int64_t peak = 0;
        for (std::size_t i = 0; i < count_; ++i) {
            peak = std::max(peak, volumes_[i][1]);
        }
        return std::max(kCompareWideTolerance, peak / kCompareWideRelativeDivisor);
    }

    [[nodiscard]] bool Steady() const {
        const auto drift = Drift();
        return count_ == volumes_.size() && drift[0] <= kCompareNearTolerance &&
               drift[1] <= WideTolerance();
    }

private:
    // 65 samples span 64 tick intervals; storage and each scan are bounded by this window.
    std::array<std::array<std::int64_t, 2>, kCompareSettleWindowTicks + 1> volumes_{};
    std::size_t next_ = 0;
    std::size_t count_ = 0;
};

TEST(WaterDeterminism, BedEditSettleWindowRejectsDriftInEitherDiscAndOscillation) {
    CompareSettleWindow window;
    EXPECT_FALSE(window.Steady());
    for (int t = 0; t < kCompareSettleWindowTicks; ++t) {
        window.Observe(0, 0);
        EXPECT_FALSE(window.Steady());
    }
    window.Observe(0, 0);
    EXPECT_TRUE(window.Steady()); // an empty, fully observed disc is steady
    window.Observe(kCompareNearTolerance, kCompareWideTolerance);
    EXPECT_TRUE(window.Steady()); // inclusive tolerance
    window.Observe(kCompareNearTolerance + 1, kCompareWideTolerance);
    EXPECT_FALSE(window.Steady()); // local drift alone must reject
    for (int t = 0; t <= kCompareSettleWindowTicks; ++t) {
        window.Observe(0, 0);
    }
    EXPECT_TRUE(window.Steady()); // expired samples no longer influence the window
    window.Observe(0, kCompareWideTolerance + 1);
    EXPECT_FALSE(window.Steady()); // wide drift alone must reject
    // A large river-fed disc scales its span: 0.2% of a 5,000,000 peak is 10,000.
    CompareSettleWindow river;
    for (int t = 0; t <= kCompareSettleWindowTicks; ++t) {
        river.Observe(0, t % 2 == 0 ? 4'990'000 : 5'000'000);
    }
    EXPECT_EQ(river.WideTolerance(), 10'000);
    EXPECT_TRUE(river.Steady());
    river.Observe(0, 4'989'999);
    EXPECT_FALSE(river.Steady()); // 10,001 over the window exceeds the relative span
    window = CompareSettleWindow{};
    for (int t = 0; t < kCompareSettleMaxTicks; ++t) {
        window.Observe(0, t % 2 == 0 ? 0 : kCompareWideTolerance + 1);
        EXPECT_FALSE(window.Steady()); // equal endpoints cannot conceal oscillation
    }
}

struct PhysicsCompareResult {
    std::int64_t fill_at_probe = 0; // area-normalized volume delta at the probe tick (mm*m^2)
    int half_reach_tick = -1;       // first tick |fill| >= |target| (only when target != 0)
    bool mass_ok = true;
};

PhysicsCompareResult run_bed_edit_compare(const std::string& root,
                                          bool high_res,
                                          std::int32_t delta_mm,
                                          int probe_ticks,
                                          int max_ticks,
                                          std::int64_t target_fill,
                                          bool step_every_awake_chunk) {
    JobSystem jobs;
    jobs.startup();
    PhysicsCompareResult r;
    {
        GameSession session;
        session.SetActiveRegionsEnabled(false);
        session.SetAetherStateEnabled(false);
        session.SetWaterHighResEnabled(false);
        session.SetFiniteHydrologyEnabled(false);
        session.SetWeatherRainEnabled(false);
        session.SetWeatherEventsEnabled(false);
        session.SetJobSystem(&jobs);
        session.SetRootPath(root);
        session.SetWaterHighResEnabled(high_res);
        EXPECT_TRUE(session.CreateWorld("PhysCompare", "777", "default"));
        if (step_every_awake_chunk) {
            // The boot-settle mode steps every awake chunk each tick instead of the resolution's
            // cell-budget window, so the comparison no longer depends on scheduler cadence.
            session.GetWaterSystem()->SetBootSettleMode(true);
        }
        SHIELD_WorldSystem* world = session.GetWorldSystem();
        EXPECT_EQ(world->get_params().surface_sampling_revision, 1);
        EXPECT_FALSE(world->get_params().island_mask_enabled);
        world->debug_set_streaming_radius_cap(kStreamRadiusCap);
        auto* physics = session.GetPhysicsSystem();
        const Vec3 anchor = find_wet_anchor(world, session.GetMetadata().spawnPoint);
        auto tick = [&] {
            world->update(session.GetRegistry(), {anchor}, physics);
            world->wait_for_streaming_jobs();
            if (!world->debug_water_mass_ok()) {
                r.mass_ok = false;
            }
        };
        // Σdepth_mm is per CELL, so the same physical volume sums 4x higher on the 4x-denser
        // grid; scale by the cell area (2 m cells -> 4 m^2, 1 m cells -> 1 m^2) to compare
        // both resolutions in one mm*m^2 unit. Integer at every step.
        const int res = world->debug_water_sim_resolution();
        const std::int64_t cell_area = static_cast<std::int64_t>(16 / res) * (16 / res);
        // A fatal settle assertion exits only this lambda, so session/jobs still shut down.
        const auto probe = [&] {
            CompareSettleWindow window;
            bool settled = false;
            int settle_ticks = 0;
            for (; settle_ticks < kCompareSettleMaxTicks;) {
                tick();
                ++settle_ticks;
                window.Observe(
                    world->debug_water_volume_near(anchor, kCompareProbeRadiusM) * cell_area,
                    world->debug_water_volume_near(anchor, kCompareWideRadiusM) * cell_area);
                if (settle_ticks >= kCompareSettleMinTicks && window.Steady()) {
                    settled = true;
                    break;
                }
            }
            const auto drift = window.Drift();
            ASSERT_TRUE(settled) << (high_res ? "High" : "Medium")
                                 << " baseline did not settle before bed edit " << delta_mm
                                 << " after " << settle_ticks
                                 << " ticks; residual volume drift over "
                                 << kCompareSettleWindowTicks << " ticks: near14=" << drift[0]
                                 << " (tolerance " << kCompareNearTolerance
                                 << "), wide48=" << drift[1] << " (tolerance "
                                 << window.WideTolerance() << ") mm*m^2";
            world->EditTerrainBed(anchor, delta_mm, kCompareEditRadiusM);
            const std::int64_t v0 =
                world->debug_water_volume_near(anchor, kCompareProbeRadiusM) * cell_area;
            for (int t = 0; t < max_ticks; ++t) {
                tick();
                const std::int64_t fill =
                    world->debug_water_volume_near(anchor, kCompareProbeRadiusM) * cell_area - v0;
                if (t + 1 == probe_ticks) {
                    r.fill_at_probe = fill;
                }
                if (r.half_reach_tick < 0 && target_fill != 0 &&
                    ((target_fill > 0 && fill >= target_fill) ||
                     (target_fill < 0 && fill <= target_fill))) {
                    r.half_reach_tick = t + 1;
                }
                if (t + 1 >= probe_ticks && (target_fill == 0 || r.half_reach_tick >= 0)) {
                    break; // both samples collected — bounded early exit
                }
            }
        };
        probe();
    }
    jobs.shutdown();
    return r;
}

struct ParityBands {
    int pit_min_permille; // High pit fill / Medium pit fill, lower bound
    int pit_max_permille; // upper bound
    int dam_min_permille; // High dam displacement / Medium dam displacement, lower bound
    int dam_max_permille; // upper bound
};

void expect_high_matches_medium(bool step_every_awake_chunk, const ParityBands& bands) {
    // Keep the bed, shoreline and activation used to calibrate both resolution bands.
    // The island mask moves find_wet_anchor; sampling revision 2 changes the resident
    // chunks feeding the capped water scheduler. Neither belongs in a flow-scaling probe.
    const HeadlessRoot root(/*historical_physics_scenario=*/true);
    const int probe_high = kCompareCadence * kCompareMedTicks; // equal wall-clock horizon
    const int max_high = 2 * probe_high;                       // 2x cadence safety
    const std::string mode =
        step_every_awake_chunk ? "every awake chunk stepped" : "cell-budget windows";

    // PIT: dig the bed 4 m down beside the settled body; water must flow in.
    const PhysicsCompareResult pit_med = run_bed_edit_compare(root.root_string(),
                                                              false,
                                                              -4000,
                                                              kCompareMedTicks,
                                                              kCompareMedTicks,
                                                              0,
                                                              step_every_awake_chunk);
    ASSERT_FALSE(::testing::Test::HasFatalFailure());
    ASSERT_GT(pit_med.fill_at_probe, 0)
        << "the Medium pit never gained water — the comparability probe is vacuous";
    const PhysicsCompareResult pit_high = run_bed_edit_compare(root.root_string(),
                                                               true,
                                                               -4000,
                                                               probe_high,
                                                               max_high,
                                                               pit_med.fill_at_probe / 2,
                                                               step_every_awake_chunk);
    ASSERT_FALSE(::testing::Test::HasFatalFailure());
    EXPECT_TRUE(pit_med.mass_ok && pit_high.mass_ok) << "mass invariant violated while probing";
    EXPECT_GE(pit_high.fill_at_probe * 1000, pit_med.fill_at_probe * bands.pit_min_permille)
        << mode << ": High pit fill at the same wall-clock horizon is under "
        << bands.pit_min_permille / 1000.0 << "x Medium's (" << pit_high.fill_at_probe << " vs "
        << pit_med.fill_at_probe
        << " mm*m^2) — the resolution-scaled constants regressed (unscaled measures ~0.7x)";
    EXPECT_LE(pit_high.fill_at_probe * 1000, pit_med.fill_at_probe * bands.pit_max_permille)
        << mode << ": High pit fill at the same wall-clock horizon exceeds "
        << bands.pit_max_permille / 1000.0 << "x Medium's (" << pit_high.fill_at_probe << " vs "
        << pit_med.fill_at_probe << " mm*m^2) — High moves water too fast";
    EXPECT_GT(pit_high.half_reach_tick, 0)
        << mode
        << ": High never reached half of Medium's pit fill within 2x Medium's tick count "
           "— settle/fill is stalled, "
           "not merely cadence-lagged";

    // DAM: raise the bed 4 m under the settled body; water must be displaced OUT of the disc.
    const PhysicsCompareResult dam_med = run_bed_edit_compare(root.root_string(),
                                                              false,
                                                              +4000,
                                                              kCompareMedTicks,
                                                              kCompareMedTicks,
                                                              0,
                                                              step_every_awake_chunk);
    ASSERT_FALSE(::testing::Test::HasFatalFailure());
    ASSERT_LT(dam_med.fill_at_probe, 0)
        << "the Medium dam displaced no water — the comparability probe is vacuous";
    const PhysicsCompareResult dam_high = run_bed_edit_compare(
        root.root_string(), true, +4000, probe_high, probe_high, 0, step_every_awake_chunk);
    ASSERT_FALSE(::testing::Test::HasFatalFailure());
    EXPECT_TRUE(dam_med.mass_ok && dam_high.mass_ok) << "mass invariant violated while probing";
    EXPECT_LT(dam_high.fill_at_probe, 0)
        << mode
        << ": the High dam did not displace water out of the edit disc at the equal-sim-work "
           "horizon — with unscaled constants the response is slower than the river inflow "
           "and the volume RISES; the scaling is not being applied";
    EXPECT_LE(dam_high.fill_at_probe * 1000, dam_med.fill_at_probe * bands.dam_min_permille)
        << mode << ": High displaced under " << bands.dam_min_permille / 1000.0
        << "x Medium's volume (" << dam_high.fill_at_probe << " vs " << dam_med.fill_at_probe
        << " mm*m^2)";
    EXPECT_GE(dam_high.fill_at_probe * 1000, dam_med.fill_at_probe * bands.dam_max_permille)
        << mode << ": High displaced over " << bands.dam_max_permille / 1000.0
        << "x Medium's volume (" << dam_high.fill_at_probe << " vs " << dam_med.fill_at_probe
        << " mm*m^2)";
}

// Solver parity: both resolutions step every awake chunk each tick. Measured (issue #1583) pit
// 0.95-1.05x and dam 0.72-0.82x of Medium at 4..192 ticks, inside the original bands.
TEST(WaterDeterminism, HighResWaterMatchesMediumPhysicsPerSimPass) {
    expect_high_matches_medium(true,
                               {.pit_min_permille = 850,
                                .pit_max_permille = 1300,
                                .dam_min_permille = 150,
                                .dam_max_permille = 1500});
}

// Wall-clock behaviour with the shipped cell-budget windows. High's priority window keeps the
// edited front on near-every-tick cadence while Medium's flat window steps a chunk about 15% of
// ticks, so High fills the pit 1.45x and displaces the dam 0.05x at 128 ticks. The bounds are the
// measurement plus headroom: a further speed-up or a lost response still fails.
TEST(WaterDeterminism, HighResWaterFrontKeepsPriorityCadenceOverMediumFlatWindow) {
    expect_high_matches_medium(false,
                               {.pit_min_permille = 850,
                                .pit_max_permille = 1600,
                                .dam_min_permille = 25,
                                .dam_max_permille = 1500});
}

void FillActivityWater(Luminumbra::Chunk& chunk, int resolution, std::int32_t depth = 1000) {
    const auto cells = static_cast<std::size_t>(resolution * resolution);
    chunk.has_water_sim.store(true);
    chunk.current_water_resolution.store(resolution);
    chunk.water_depth_mm.assign(cells, depth);
    chunk.water_bed_mm.assign(cells, 100000);
    chunk.water_edge_flux.assign(2 * cells, 0);
    chunk.water_level_data.assign(cells, 101.0f);
    chunk.ticks_below_threshold = 119;
    chunk.is_water_sleeping.store(true);
    chunk.water_mesh_generated.store(true);
    chunk.water_mesh_dirty_ticks = 14;
}

TEST(WaterDeterminism, SourceActivityIncludesRepeatedInjectionAndFinalizesCadenceOnce) {
    namespace Kernels = Luminumbra::Systems::WaterKernels;
    SHIELD_WorldSystem shield(nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
    for (const int resolution : {2, 4, 8, 16, 32}) {
        Luminumbra::Chunk chunk(Luminumbra::IVec3(0));
        FillActivityWater(chunk, resolution);
        Kernels::ActivityBaseline activity;
        std::int64_t injected = 0;
        for (std::size_t cell = 0; cell < chunk.water_depth_mm.size(); ++cell) {
            for (const int amount : {3, 5}) {
                const auto source = activity.Inject(chunk, cell, amount);
                ASSERT_TRUE(source.applied);
                injected += source.source_mm;
            }
        }
        const auto cells = chunk.water_depth_mm.size();
        EXPECT_EQ(activity.cells_captured(), cells);
        const auto kernel = activity.StepInterior(chunk, shield, {});
        ASSERT_TRUE(kernel.applied);
        EXPECT_EQ(kernel.depth_before, static_cast<std::int64_t>(cells) * 1008);
        EXPECT_EQ(kernel.source_mm, 0);
        EXPECT_EQ(kernel.depth_after - static_cast<std::int64_t>(cells) * 1000, injected);
        EXPECT_EQ(chunk.water_mesh_dirty_ticks, 14);
        EXPECT_TRUE(chunk.water_mesh_generated.load());
        const auto final = activity.Finalize(chunk, true);
        ASSERT_TRUE(final.applied);
        EXPECT_EQ(final.cells_visited, cells);
        EXPECT_FLOAT_EQ(chunk.max_water_delta_last_tick, 0.008f);
        EXPECT_EQ(chunk.ticks_below_threshold, 0);
        EXPECT_FALSE(chunk.is_water_sleeping.load());
        EXPECT_TRUE(final.water_mesh_invalidated);
        EXPECT_EQ(chunk.water_mesh_dirty_ticks, 0);
        EXPECT_FALSE(activity.Finalize(chunk, true).applied);
        EXPECT_FALSE(activity.Inject(chunk, 0, 8).applied);
        EXPECT_EQ(chunk.water_mesh_dirty_ticks, 0);
        activity.Reset();
        ASSERT_TRUE(activity.Capture(chunk));
        ASSERT_TRUE(activity.Finalize(chunk, true).applied);
        EXPECT_EQ(chunk.ticks_below_threshold, 1);
    }
}

TEST(WaterDeterminism, InjectionOnlyActivityAndSourceSinkCancellationUseFinalDepth) {
    namespace Kernels = Luminumbra::Systems::WaterKernels;
    SHIELD_WorldSystem shield(nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
    for (const bool run_interior : {false, true}) {
        Luminumbra::Chunk chunk(Luminumbra::IVec3(0));
        FillActivityWater(chunk, 8);
        Kernels::ActivityBaseline activity;
        for (std::size_t cell = 0; cell < 64; ++cell) {
            ASSERT_TRUE(activity.Inject(chunk, cell, 8).applied);
        }
        if (run_interior) {
            const auto kernel = activity.StepInterior(chunk, shield, {.evap_mm = 8});
            ASSERT_TRUE(kernel.applied);
            EXPECT_EQ(kernel.sink_mm, 512);
            EXPECT_EQ(kernel.source_mm, 0);
        }
        const auto final = activity.Finalize(chunk, true);
        ASSERT_TRUE(final.applied);
        EXPECT_FLOAT_EQ(chunk.max_water_delta_last_tick, run_interior ? 0.0f : 0.008f);
        EXPECT_EQ(chunk.ticks_below_threshold, run_interior ? 120 : 0);
        EXPECT_EQ(chunk.is_water_sleeping.load(), run_interior);
        EXPECT_EQ(final.water_mesh_invalidated, !run_interior);
        EXPECT_EQ(chunk.water_mesh_dirty_ticks, run_interior ? 14 : 0);
    }
}

TEST(WaterDeterminism, SourceActivityRefusalsAndSaturationPreserveTheFirstAcceptedOrigin) {
    namespace Kernels = Luminumbra::Systems::WaterKernels;
    Luminumbra::Chunk chunk(Luminumbra::IVec3(0));
    FillActivityWater(chunk, 32, std::numeric_limits<std::int32_t>::max() - 2);
    Kernels::ActivityBaseline activity;
    const auto before = chunk.water_depth_mm;
    EXPECT_FALSE(activity.Inject(chunk, 1024, 1).applied);
    EXPECT_FALSE(activity.Inject(chunk, 0, -1).applied);
    EXPECT_FALSE(activity.Inject(chunk, 0, 8).applied);
    EXPECT_EQ(activity.cells_captured(), 0u);
    EXPECT_EQ(chunk.water_depth_mm, before);
    const auto accepted = activity.Inject(chunk, 0, 8, Kernels::OverflowPolicy::Saturate);
    ASSERT_TRUE(accepted.applied);
    EXPECT_TRUE(accepted.saturated);
    EXPECT_EQ(accepted.source_mm, 2);
    const auto full = activity.Inject(chunk, 0, 8, Kernels::OverflowPolicy::Saturate);
    ASSERT_TRUE(full.applied);
    EXPECT_EQ(full.source_mm, 0);
    EXPECT_EQ(activity.cells_captured(), 1024u);
    ASSERT_TRUE(activity.Capture(chunk));
    Luminumbra::Chunk other(Luminumbra::IVec3(1, 0, 0));
    FillActivityWater(other, 32);
    EXPECT_FALSE(activity.Capture(other));
    EXPECT_FALSE(activity.Inject(other, 0, 1).applied);
    EXPECT_FALSE(activity.Finalize(other, true).applied);
    chunk.current_water_resolution.store(16);
    EXPECT_FALSE(activity.Finalize(chunk, true).applied);
    chunk.current_water_resolution.store(32);
    ASSERT_TRUE(activity.Finalize(chunk, true).applied);
    EXPECT_FLOAT_EQ(chunk.max_water_delta_last_tick, 0.002f);
    EXPECT_EQ(chunk.water_mesh_dirty_ticks, 0);
}

TEST(WaterDeterminism, SourceActivityZeroAndNormalizedInputsAccountOnlyAcceptedDepth) {
    namespace Kernels = Luminumbra::Systems::WaterKernels;
    Luminumbra::Chunk chunk(Luminumbra::IVec3(0));
    FillActivityWater(chunk, 8);
    Kernels::ActivityBaseline activity;
    ASSERT_TRUE(activity.Inject(chunk, 0, 0).applied);
    EXPECT_EQ(activity.cells_captured(), 0u);
    EXPECT_FALSE(activity.Finalize(chunk, true).applied);
    chunk.water_depth_mm.front() = -9;
    EXPECT_FALSE(activity.Inject(chunk, 0, 8).applied);
    EXPECT_EQ(chunk.water_depth_mm.front(), -9);
    const auto normalized = activity.Inject(chunk, 0, 8, Kernels::OverflowPolicy::Saturate);
    ASSERT_TRUE(normalized.applied);
    EXPECT_TRUE(normalized.saturated);
    EXPECT_EQ(normalized.source_mm, 17);
    EXPECT_EQ(normalized.depth_after - normalized.depth_before, normalized.source_mm);
    ASSERT_TRUE(activity.Finalize(chunk, true).applied);
    EXPECT_FLOAT_EQ(chunk.max_water_delta_last_tick, 0.017f);
}

TEST(WaterDeterminism, SourceActivityRejectsMalformedShapesAndNegativeInputsBeforeCapture) {
    namespace Kernels = Luminumbra::Systems::WaterKernels;
    SHIELD_WorldSystem shield(nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
    for (const int malformed : {0, 1, 2, 3, 4, 5, 6}) {
        Luminumbra::Chunk chunk(Luminumbra::IVec3(0));
        FillActivityWater(chunk, 8);
        Kernels::InteriorInputs inputs;
        if (malformed == 0) {
            chunk.water_depth_mm.pop_back();
        } else if (malformed == 1) {
            chunk.water_bed_mm.clear();
        } else if (malformed == 2) {
            chunk.current_water_resolution.store(std::numeric_limits<int>::max());
        } else if (malformed == 3) {
            chunk.has_water_sim.store(false);
        } else if (malformed == 4) {
            inputs.rain_mm = -1;
        } else if (malformed == 5) {
            inputs.evap_mm = -1;
        } else {
            inputs.weather_scale_mm = -1;
        }
        const auto before = chunk.water_depth_mm;
        Kernels::ActivityBaseline activity;
        EXPECT_FALSE(activity.StepInterior(chunk, shield, inputs).applied);
        EXPECT_FALSE(activity.Finalize(chunk, true).applied);
        EXPECT_EQ(activity.cells_captured(), 0u);
        EXPECT_EQ(chunk.water_depth_mm, before);
        EXPECT_EQ(chunk.water_mesh_dirty_ticks, 14);
    }
}

TEST(WaterDeterminism, IsolatedSourceActivitySeesEightMillimetresWithoutSolverTransport) {
    namespace Kernels = Luminumbra::Systems::WaterKernels;
    SHIELD_WorldSystem shield(nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
    Luminumbra::Chunk chunk(Luminumbra::IVec3(0));
    FillActivityWater(chunk, 8);
    Kernels::ActivityBaseline activity;
    ASSERT_TRUE(activity.Inject(chunk, 0, 8).applied);
    const auto result = activity.StepInterior(chunk, shield, {});
    ASSERT_TRUE(result.applied);
    EXPECT_EQ(result.depth_before, 64008);
    EXPECT_EQ(result.depth_after, 64008);
    EXPECT_TRUE(std::all_of(chunk.water_edge_flux.begin(),
                            chunk.water_edge_flux.end(),
                            [](auto flux) { return flux == 0; }));
    ASSERT_TRUE(activity.Finalize(chunk, true).applied);
    EXPECT_FLOAT_EQ(chunk.max_water_delta_last_tick, 0.008f);
    EXPECT_EQ(chunk.ticks_below_threshold, 0);
    EXPECT_EQ(chunk.water_mesh_dirty_ticks, 0);
}

TEST(WaterDeterminism, SourceActivityRetainsSourceFreeIntegerTrajectory) {
    namespace Kernels = Luminumbra::Systems::WaterKernels;
    SHIELD_WorldSystem shield(nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
    for (const int resolution : {8, 16}) {
        Luminumbra::Chunk legacy(Luminumbra::IVec3(0)), prepared(Luminumbra::IVec3(0));
        FillActivityWater(legacy, resolution);
        FillActivityWater(prepared, resolution);
        const auto peak = static_cast<std::size_t>((resolution / 2) * resolution + resolution / 2);
        legacy.water_depth_mm[peak] = 3000;
        prepared.water_depth_mm[peak] = 3000;
        Kernels::ActivityBaseline activity;
        const auto expected = Kernels::StepInterior(legacy, shield, {});
        const auto actual = activity.StepInterior(prepared, shield, {});
        ASSERT_TRUE(expected.applied);
        ASSERT_TRUE(actual.applied);
        ASSERT_TRUE(activity.Finalize(prepared, true).applied);
        EXPECT_EQ(prepared.water_depth_mm, legacy.water_depth_mm);
        EXPECT_EQ(prepared.water_edge_flux, legacy.water_edge_flux);
        EXPECT_EQ(prepared.water_level_data, legacy.water_level_data);
        EXPECT_EQ(actual.depth_before, expected.depth_before);
        EXPECT_EQ(actual.depth_after, expected.depth_after);
        EXPECT_EQ(actual.source_mm, expected.source_mm);
        EXPECT_EQ(actual.sink_mm, expected.sink_mm);
        EXPECT_EQ(prepared.water_mesh_dirty_ticks, legacy.water_mesh_dirty_ticks);
        EXPECT_FLOAT_EQ(prepared.max_water_delta_last_tick, legacy.max_water_delta_last_tick);
        EXPECT_EQ(prepared.water_depth_mm[peak], resolution == 8 ? 2610 : 1438);
    }
}

} // namespace

// The common test target enumerates this translation unit explicitly. Keep the cadence regression
// in its contract-owned source file while compiling it through the existing Water test unit.
#include "water_sim_cadence_test.cpp"

namespace {

class BootSettleReferenceControl {
public:
    explicit BootSettleReferenceControl(const char* value) {
        if (const char* previous = std::getenv(kName))
            previous_ = previous;
        Set(value);
    }
    ~BootSettleReferenceControl() {
        Set(previous_ ? previous_->c_str() : nullptr);
    }
    BootSettleReferenceControl(const BootSettleReferenceControl&) = delete;
    BootSettleReferenceControl& operator=(const BootSettleReferenceControl&) = delete;

private:
    static constexpr const char* kName = "LUMINUMBRA_TEST_FORCE_FULL_BOOT_WATER_SETTLE";
    static void Set(const char* value) {
#ifdef _WIN32
        EXPECT_EQ(_putenv_s(kName, value ? value : ""), 0);
#else
        EXPECT_EQ(value ? setenv(kName, value, 1) : unsetenv(kName), 0);
#endif
    }
    std::optional<std::string> previous_;
};

// All non-timing water/streaming counters touched by boot, including internal ring/phase
// through the const diagnostic. The fixture has no unrelated runtime subsystems.
nlohmann::json BootSettleDiagnostics(const Luminumbra::Systems::SHIELD_WorldSystem& world,
                                     const Luminumbra::Systems::WaterSystem& water) {
    const auto& budget = world.get_last_streaming_budget_stats();
    const auto& telemetry = world.get_streaming_telemetry_stats();
    const auto& index = world.activation_index_counters();
    const auto& columns = world.water_column_mesh_work();
    const auto renderable = world.renderable_view_work();
    const auto& seed = water.dbg_seed_attribution();
    return {{"budget",
             {budget.update_interval_frames,
              budget.requested_render_radius,
              budget.target_render_radius,
              budget.generation_budget,
              budget.meshing_budget,
              budget.max_active_chunks_budget,
              budget.active_chunks_before,
              budget.active_chunks_after,
              budget.ready_chunks,
              budget.renderable_chunks,
              budget.idle_chunks,
              budget.loading_chunks,
              budget.meshing_chunks,
              budget.target_surface_columns,
              budget.generation_candidates,
              budget.surface_generation_candidates,
              budget.vertical_generation_candidates,
              budget.scheduled_generation,
              budget.surface_generation_scheduled,
              budget.vertical_generation_scheduled,
              budget.deferred_generation,
              budget.meshing_candidates,
              budget.scheduled_meshing,
              budget.submitted_meshing,
              budget.deferred_meshing,
              budget.unloaded_chunks,
              budget.generation_job_active,
              budget.meshing_job_active}},
            {"telemetry",
             {telemetry.peak_queue_depth,
              telemetry.peak_meshing_candidates,
              telemetry.cumulative_scheduled_meshing,
              telemetry.cumulative_deferred_meshing,
              telemetry.max_deferred_age_frames,
              telemetry.last_queue_depth,
              telemetry.generation_batches,
              telemetry.meshing_batches,
              telemetry.pending_lod_chunks,
              telemetry.promotion_pending,
              telemetry.settled_queue_depth,
              telemetry.frames_observed}},
            {"index",
             {index.lifecycle_chunk_visits,
              index.lifecycle_snapshots,
              index.span_cache_hits,
              index.span_cache_misses,
              index.columns_scanned,
              index.water_owner_visits,
              index.index_updates}},
            {"work",
             {columns.pending_visits,
              columns.owner_visits,
              renderable.rebuilds,
              renderable.chunk_visits,
              renderable.allocations,
              world.snapshot_copies(),
              world.last_meshing_snapshot_bytes(),
              world.far_lod_capture_input_items(),
              world.region_digest_input_items(),
              world.water_authority_input_items(),
              world.pending_publication_chunks(),
              world.debug_dirty_generation()}},
            {"water",
             {water.debug_sources_seen(),
              water.debug_source_injected_mm(),
              water.dbg_awake_water_chunks(),
              water.dbg_cells_simmed(),
              water.cells_stepped_last_update(),
              water.grid_candidates_visited_last_update(),
              water.dbg_last_source_mm(),
              water.dbg_last_sink_mm(),
              water.dbg_mass_ok(),
              water.dbg_seam_wet_pairs(),
              water.GetSimWindowCursor(),
              water.water_epoch(),
              seed.precomputed_columns,
              seed.fallback_columns,
              seed.stale_columns}},
            {"bookkeeping", world.boot_settle_bookkeeping()}};
}

struct BootSettleWorld {
    explicit BootSettleWorld(int seed, int resolution = 8)
        : world(nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), seed)
        , water(nullptr, &world)
        , chunk(Luminumbra::TestSupport::SchedulerChunk(0, resolution)) {
        world.SetWaterSystem(&water);
        water.SetSimResolution(resolution);
        water.SetHydrology(true, 0, 0);
        water.SetBootSettleMode(true);
        // Radius-zero synthetic world: one already published column, no streaming anchors.
        // Uniform water reaches sleep at pass 120 without meshing or collision work.
        std::fill(chunk->water_depth_mm.begin(), chunk->water_depth_mm.end(), 1000);
        chunk->set_state(Luminumbra::ChunkState::Ready);
        chunk->current_lod.store(0);
        chunk->water_mesh_generated.store(true);
        EXPECT_TRUE(world.adopt_streamed_chunk(chunk));
        EXPECT_TRUE(state.insert_chunk(chunk));
    }
    void Source(float rate, bool resident = true) {
        const auto entity = registry.create();
        auto& transform = registry.emplace<Luminumbra::Components::TransformComponent>(entity);
        transform.position = resident ? Vec3(1.0f) : Vec3(1024.0f);
        registry.emplace<Luminumbra::Components::FlowingWaterSourceComponent>(entity).flow_rate =
            rate;
    }
    void Step() {
        world.update(registry, std::vector<Vec3>{}, nullptr);
        world.wait_for_streaming_jobs();
    }
    bool Continue(std::uint64_t skipped) {
        return world.TryCompleteBootWaterSettle(registry, {}, nullptr, skipped);
    }
    SHIELD_WorldSystem world;
    Luminumbra::Systems::WaterSystem water;
    std::shared_ptr<Luminumbra::Chunk> chunk;
    entt::registry registry;
    Luminumbra::WorldStreamingState state;
};

} // namespace

TEST(WaterDeterminism, BootEarlyStopMatchesForcedFullBytesHashesAndNonTimingDiagnostics) {
    using namespace Luminumbra;
    for (const int seed : {1337, 777}) {
        for (const int resolution : {8, 16}) {
            for (const int source_case : {0, 1, 2, 3, 4}) {
                SCOPED_TRACE(seed);
                SCOPED_TRACE(resolution);
                SCOPED_TRACE(source_case);
                BootSettleWorld early(seed, resolution), full(seed, resolution);
                for (auto* fixture : {&early, &full}) {
                    if (source_case == 1)
                        fixture->Source(0.0f);
                    if (source_case == 2)
                        fixture->Source(40.0f, false);
                    if (source_case == 3)
                        fixture->Source(-1.0f);
                    if (source_case == 4)
                        fixture->Source(0.00001f);
                }
                int early_passes = 0;
                std::array<std::uint64_t, 3> early_columns{}, full_columns{};
                {
                    const BootSettleReferenceControl control("0");
                    const WaterAttribution::FrameScope attribution(true);
                    for (int pass = 1; pass <= 240; ++pass) {
                        early.Step();
                        ++early_passes;
                        const auto visits = early.world.authority_snapshot_resident_visits();
                        if (early.Continue(static_cast<std::uint64_t>(240 - pass))) {
                            EXPECT_EQ(early.world.authority_snapshot_resident_visits(), visits);
                            break;
                        }
                        EXPECT_EQ(early.world.authority_snapshot_resident_visits(), visits);
                    }
                    const auto& observed = attribution.snapshot();
                    early_columns = {observed.precomputed_columns,
                                     observed.fallback_columns,
                                     observed.stale_columns};
                }
                int full_passes = 0;
                {
                    const BootSettleReferenceControl control("1");
                    const WaterAttribution::FrameScope attribution(true);
                    for (int pass = 1; pass <= 240; ++pass) {
                        full.Step();
                        ++full_passes;
                        ASSERT_FALSE(full.Continue(static_cast<std::uint64_t>(240 - pass)));
                    }
                    const auto& observed = attribution.snapshot();
                    full_columns = {observed.precomputed_columns,
                                    observed.fallback_columns,
                                    observed.stale_columns};
                }
                EXPECT_EQ(early_passes, 120); // First stopping pass is one-based.
                EXPECT_EQ(full_passes, 240);
                EXPECT_LT(early_passes, full_passes);
                EXPECT_EQ(early_columns, full_columns);
                EXPECT_EQ(Persistence::SerializeWorldStreamingStateSnapshotJson(early.state, true),
                          Persistence::SerializeWorldStreamingStateSnapshotJson(full.state, true));
                const auto early_hash = Persistence::CaptureAuthorityHashes(early.state, 0);
                const auto full_hash = Persistence::CaptureAuthorityHashes(full.state, 0);
                if (!early_hash.capture) {
                    FAIL() << "Authority hash capture refused";
                }
                if (!full_hash.capture) {
                    FAIL() << "Authority hash capture refused";
                }
                EXPECT_EQ(early_hash.capture->sub.water, full_hash.capture->sub.water);
                EXPECT_EQ(early_hash.capture->chunk, full_hash.capture->chunk);
                EXPECT_EQ(BootSettleDiagnostics(early.world, early.water),
                          BootSettleDiagnostics(full.world, full.water));
                EXPECT_EQ(early.chunk->authority_hash_revision(),
                          full.chunk->authority_hash_revision());
                // Continue through two activation periods and the complete telemetry ring.
                for (int tail = 0; tail < 9; ++tail) {
                    early.Step();
                    full.Step();
                    EXPECT_EQ(BootSettleDiagnostics(early.world, early.water),
                              BootSettleDiagnostics(full.world, full.water));
                }
            }
        }
    }
}

TEST(WaterDeterminism, BootSessionSmallRadiusMatchesForcedFullPreparation) {
    using namespace Luminumbra;
    const HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    for (const int seed : {1337, 777}) {
        SCOPED_TRACE(seed);
        GameSession early, full;
        for (auto* session : {&early, &full}) {
            session->SetActiveRegionsEnabled(false);
            session->SetAetherStateEnabled(false);
            session->SetWaterHighResEnabled(false);
            session->SetFiniteHydrologyEnabled(true);
            session->SetWeatherRainEnabled(false);
            session->SetWeatherEventsEnabled(false);
            session->SetJobSystem(&jobs);
            session->SetRootPath(root.root_string());
            ASSERT_TRUE(session->CreateWorld("BootWaterStop", std::to_string(seed), "default"));
            auto params = Luminumbra::Test::SyntheticTerrainParams();
            params.base_amplitude = 0.0f;
            params.peaks_amplitude = 0.0f;
            params.height_offset = 100.0f;
            params.caves_enabled = false;
            auto* world = session->GetWorldSystem();
            world->set_params(params);
            world->debug_set_streaming_radius_cap(1);
            world->SetWaterHydrology(true, 0, 0);
            session->SetSpawnPoint(Vec3(0.0f, 102.0f, 0.0f));
            ASSERT_TRUE(world->EnsureSurfaceReadyNear(
                session->GetMetadata().spawnPoint, session->GetPhysicsSystem(), 0, 0));
        }
        GameSession::BootSettleStats early_stats, full_stats;
        {
            const BootSettleReferenceControl control("0");
            ASSERT_TRUE(early.SettleInitialSimulation({}, early_stats));
        }
        {
            const BootSettleReferenceControl control("1");
            ASSERT_TRUE(full.SettleInitialSimulation({}, full_stats));
        }
        EXPECT_TRUE(early_stats.contract_ok());
        EXPECT_EQ(early_stats.awake, 0u);
        EXPECT_EQ(full_stats.iterations, 241); // One backlog-init pass plus the full suffix.
        EXPECT_LT(early_stats.iterations, full_stats.iterations);
        EXPECT_GT(early_stats.legacy_water_cells_stepped, 0u);
        EXPECT_LE(early_stats.legacy_water_cells_stepped, full_stats.legacy_water_cells_stepped);
        RecordProperty("seed_" + std::to_string(seed) + "_first_post_init_pass",
                       early_stats.iterations - 1);
        WorldStreamingState early_state, full_state;
        for (const auto& chunk : early.GetWorldSystem()->snapshot_streamed_chunks())
            ASSERT_TRUE(early_state.insert_chunk(chunk));
        for (const auto& chunk : full.GetWorldSystem()->snapshot_streamed_chunks())
            ASSERT_TRUE(full_state.insert_chunk(chunk));
        EXPECT_EQ(Persistence::SerializeWorldStreamingStateSnapshotJson(early_state, true),
                  Persistence::SerializeWorldStreamingStateSnapshotJson(full_state, true));
        const auto early_hash = Persistence::CaptureAuthorityHashes(early_state, 0);
        const auto full_hash = Persistence::CaptureAuthorityHashes(full_state, 0);
        if (!early_hash.capture) {
            FAIL() << "Authority hash capture refused";
        }
        if (!full_hash.capture) {
            FAIL() << "Authority hash capture refused";
        }
        EXPECT_EQ(early_hash.capture->sub.water, full_hash.capture->sub.water);
        EXPECT_EQ(early_hash.capture->chunk, full_hash.capture->chunk);
        EXPECT_EQ(BootSettleDiagnostics(*early.GetWorldSystem(), *early.GetWaterSystem()),
                  BootSettleDiagnostics(*full.GetWorldSystem(), *full.GetWaterSystem()));
    }
    jobs.shutdown();
}

// Boot settle budgets and goldens for issue #1592. The controlled-legacy fixture is the CI
// server-smoke configuration: every optional system off, perpetual river sources, so the settle
// never goes quiet and runs to its pass cap. With the streaming cap of six the original
// 241 passes stepped 4,476,224 cells. The 107-awake ceiling is first met at pass 215.
constexpr int kLegacyStreamingRadiusCap = 6;
constexpr int kLegacyBootSettlePassBudget = 217;
constexpr std::size_t kLegacyBootAwakeChunkBudget = 107;
constexpr std::uint64_t kLegacyBootCellsSteppedBudget = 4135232;
constexpr std::size_t kLegacyBootWaterChunks = 354;
// The snapshot bytes include the derived water render mesh. Re-pinned when river steps up to
// 3 m were welded into one sheet, and again when surveyed waterfalls graded their river
// cascades, and again when the render-only shoreline rounding moved wet-edge corner
// vertices, and again when the mesher began to mark thin water at each corner, and again when
// river sheets gained quads that run out under their banks: each time the mesh moved, while
// the water and chunk authority hashes below (the simulated state) are unchanged.
constexpr std::uint64_t kLegacyBootSnapshotFnv1a64 = 18135149599649046236ULL;
constexpr const char* kLegacyBootWaterHash = "dd29a803c5bb7e55|waterSimCursor:v1:aef6cab640fe21d6";
constexpr const char* kLegacyBootChunkHash = "9a79a5f4741baa35";
constexpr const char* kLegacyBootDiagnosticsJson =
    R"({"bookkeeping":[0,42,16,0,0,0,0,0,1,8,1],"budget":[4,32,0,0,0,8192,354,354,354,202,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,false,false],"index":[8862,466,13882,467,334,738,709],"telemetry":[342,335,3647,445,1,0,0,0,0,false,0,233],"water":[0,0,221,14144,14144,354,55608,48448,true,416,54,0,0,0,0],"work":[5479,8331,0,0,0,6071,0,0,0,0,0,1]})";

TEST(WaterDeterminism, BootDrySlopeRefreshesSurfaceAndRespondsToNewWater) {
    BootSettleWorld fixture(1337);
    fixture.water.SetHydrology(false, 0, 0);
    auto& chunk = *fixture.chunk;
    chunk.water_src_mm.assign(64, 0);
    chunk.water_depth_mm.assign(64, 0);
    chunk.water_bed_mm.front() = 99000;
    chunk.max_water_delta_last_tick = 1.0f;
    fixture.Step();
    EXPECT_EQ(chunk.water_depth_mm, std::vector<std::int32_t>(64, 0));
    EXPECT_EQ(chunk.water_edge_flux, std::vector<std::int32_t>(128, 0));
    EXPECT_EQ(chunk.max_water_delta_last_tick, 0.0f);
    EXPECT_EQ(chunk.ticks_below_threshold, 1);
    ASSERT_EQ(chunk.water_level_data.size(), 64u);
    EXPECT_EQ(chunk.water_level_data.front(), 99.0f);
    EXPECT_EQ(chunk.water_level_data.back(), 100.0f);

    chunk.water_src_mm.front() = 24;
    fixture.Step();
    EXPECT_EQ(chunk.water_depth_mm.front(), 24);
    EXPECT_EQ(chunk.ticks_below_threshold, 0);
    EXPECT_TRUE(fixture.water.dbg_mass_ok());
}

// An isolated lake has to finish redistributing its initial volume even while
// a separate channel receives water every pass. A dry footprint, finite water,
// rain or an explicit source must keep the original budget.
TEST(WaterDeterminism, BootRiverBudgetRequiresSpringsAndLeavesClosedLakeSettled) {
    using namespace Luminumbra;
    BootSettleWorld fixture(1337);
    const auto lake = TestSupport::SchedulerChunk(1, 8);
    ASSERT_TRUE(fixture.world.adopt_streamed_chunk(lake));
    fixture.water.SetHydrology(false, 0, 0);
    fixture.Step();
    EXPECT_FALSE(fixture.water.HasPerpetualBootRiver(fixture.registry));
    ASSERT_EQ(fixture.chunk->water_src_mm.size(), 64u);
    fixture.chunk->water_src_mm.front() = 24;
    for (int pass = 1; pass < kLegacyBootSettlePassBudget; ++pass) {
        fixture.Step();
        ASSERT_TRUE(fixture.water.dbg_mass_ok());
    }
    EXPECT_TRUE(fixture.water.HasPerpetualBootRiver(fixture.registry));
    const auto settled = lake->water_depth_mm;
    std::int64_t total = 0;
    for (const auto depth : settled)
        total += depth;
    EXPECT_EQ(total, 66000); // 64 x 1000 mm plus the fixture's 2000 mm pulse.
    EXPECT_TRUE(lake->is_water_sleeping.load());
    for (int pass = kLegacyBootSettlePassBudget; pass < 241; ++pass)
        fixture.Step();
    EXPECT_EQ(lake->water_depth_mm, settled);
    fixture.water.SetHydrology(true, 0, 0);
    EXPECT_FALSE(fixture.water.HasPerpetualBootRiver(fixture.registry));
    fixture.water.SetHydrology(false, 1, 0);
    EXPECT_FALSE(fixture.water.HasPerpetualBootRiver(fixture.registry));
    fixture.water.SetHydrology(false, 0, 0);
    fixture.Source(40.0f);
    EXPECT_FALSE(fixture.water.HasPerpetualBootRiver(fixture.registry));
}

namespace {

// Configures one boot-river preset session. Callers wrap it in ASSERT_NO_FATAL_FAILURE.
void PrepareBootRiverSession(GameSession& session,
                             const nlohmann::json& systems,
                             bool regional,
                             JobSystem& jobs,
                             const HeadlessRoot& root) {
    session.ApplySystemConfig(luminumbra::core::SystemConfig::FromJsonString(systems.dump()));
    if (!regional) {
        session.SetFiniteHydrologyEnabled(false);
        session.SetEcologyTuning({});
        session.SetWildlifeFoliageTuning({});
        session.SetThirstTuning({});
        session.SetScavengingTuning({});
        session.SetForagingTuning({});
        session.SetReproductionTuning({});
        session.SetCircadianAmplitude(1.0f);
        session.SetPlantMutationRate(0.05f);
    }
    session.SetJobSystem(&jobs);
    session.SetRootPath(root.root_string());
    if (!session.CreateWorld("BootRiverPreset", "1337", "default")) {
        FAIL() << "Cannot create river preset world";
    }
    auto* world = session.GetWorldSystem();
    world->debug_set_streaming_radius_cap(regional ? 1 : kLegacyStreamingRadiusCap);
    if (!regional) {
        world->SetWaterHydrology(false, 0, 0);
    }
    if (!world->EnsureSurfaceReadyNear(
            session.GetMetadata().spawnPoint, session.GetPhysicsSystem(), 1, 1)) {
        FAIL() << "Cannot prepare river preset surface";
    }
}

void CaptureBootRiverState(GameSession& session,
                           Luminumbra::WorldStreamingState& state,
                           const char* label) {
    for (const auto& chunk : session.GetWorldSystem()->snapshot_streamed_chunks()) {
        if (!state.insert_chunk(chunk)) {
            FAIL() << "Cannot capture " << label << " chunk";
        }
    }
}

// Pins the legacy revision goldens, then continues the early copy to the former 241-pass
// cutoff. All previously wet spring cells must already carry water at boot, and each omitted
// step must account for its exact integer discharge and sinks across chunk boundaries.
void ExpectLegacyBootGoldensAndContinuation(
    GameSession& early,
    const GameSession::BootSettleStats& early_stats,
    const GameSession::BootSettleStats& full_stats,
    const Luminumbra::WorldStreamingState& early_state,
    const Luminumbra::WorldStreamingState& full_state,
    const std::string& snapshot,
    const Luminumbra::Persistence::AuthorityCaptureResult& early_hash,
    const Luminumbra::Persistence::AuthorityCaptureResult& full_hash,
    const nlohmann::json& diagnostics) {
    using namespace Luminumbra;
    // Floors: the fixture must keep seeded rivers awake, or the budgets below prove nothing.
    EXPECT_GT(early_stats.awake, 0u);
    EXPECT_GT(early_stats.legacy_water_cells_stepped, 0u);
    EXPECT_TRUE(early.GetWaterSystem()->dbg_mass_ok());
    EXPECT_GT(early.GetWaterSystem()->dbg_seam_wet_pairs(), 0);
    EXPECT_EQ(early_stats.iterations, kLegacyBootSettlePassBudget);
    EXPECT_EQ(full_stats.iterations, kLegacyBootSettlePassBudget);
    EXPECT_LE(early_stats.awake, kLegacyBootAwakeChunkBudget);
    EXPECT_LE(early_stats.legacy_water_cells_stepped, kLegacyBootCellsSteppedBudget);
    // Revision 16 goldens must hold across worker counts.
    const auto full_snapshot =
        Persistence::SerializeWorldStreamingStateSnapshotJson(full_state, true);
    EXPECT_EQ(Core::Fnv1a64(snapshot.data(), snapshot.size(), Core::kFnv1a64StandardBasis),
              kLegacyBootSnapshotFnv1a64);
    EXPECT_EQ(
        Core::Fnv1a64(full_snapshot.data(), full_snapshot.size(), Core::kFnv1a64StandardBasis),
        kLegacyBootSnapshotFnv1a64);
    if (!early_hash.capture.has_value() || !full_hash.capture.has_value()) {
        ADD_FAILURE() << "both boot copies must produce an authority hash capture";
        return;
    }
    EXPECT_EQ(early_hash.capture->sub.water, kLegacyBootWaterHash);
    EXPECT_EQ(full_hash.capture->sub.water, kLegacyBootWaterHash);
    EXPECT_EQ(early_hash.capture->chunk, kLegacyBootChunkHash);
    EXPECT_EQ(full_hash.capture->chunk, kLegacyBootChunkHash);
    EXPECT_EQ(diagnostics.dump(), kLegacyBootDiagnosticsJson);
    EXPECT_EQ(early_stats.water_chunks, kLegacyBootWaterChunks);

    auto* world = early.GetWorldSystem();
    auto* water = early.GetWaterSystem();
    world->SetWaterBootSettleMode(true);
    std::int64_t net_input = 0;
    for (int pass = kLegacyBootSettlePassBudget; pass < 241; ++pass) {
        world->update(
            early.GetRegistry(), early.GetMetadata().spawnPoint, early.GetPhysicsSystem());
        world->wait_for_streaming_jobs();
        EXPECT_TRUE(water->dbg_mass_ok());
        net_input += water->dbg_last_source_mm() - water->dbg_last_sink_mm();
    }
    world->SetWaterBootSettleMode(false);
    std::int64_t volume_change = 0;
    std::size_t wet_sources = 0;
    for (const auto& chunk : early_state.snapshot_chunks()) {
        const auto boot = full_state.find_chunk(chunk->get_id());
        ASSERT_NE(boot, nullptr);
        ASSERT_EQ(chunk->water_depth_mm.size(), boot->water_depth_mm.size());
        ASSERT_EQ(chunk->water_src_mm.size(), chunk->water_depth_mm.size());
        for (std::size_t i = 0; i < chunk->water_depth_mm.size(); ++i) {
            volume_change +=
                static_cast<std::int64_t>(chunk->water_depth_mm[i]) - boot->water_depth_mm[i];
            if (chunk->water_src_mm[i] > 0 && chunk->water_depth_mm[i] > 0) {
                ++wet_sources;
                EXPECT_GT(boot->water_depth_mm[i], 0);
            }
        }
    }
    EXPECT_EQ(wet_sources, 2182u);
    EXPECT_EQ(volume_change, net_input);
    // Includes the derived water mesh too; re-pinned with kLegacyBootSnapshotFnv1a64.
    const auto previous = Persistence::SerializeWorldStreamingStateSnapshotJson(early_state, true);
    EXPECT_EQ(Core::Fnv1a64(previous.data(), previous.size(), Core::kFnv1a64StandardBasis),
              10952531503496787073ULL);
}

} // namespace

// Independent full preparation must produce the same water bytes and authority hashes.
TEST(WaterDeterminism, BootRiverPresetMatchesForcedFullPreparation) {
    using namespace Luminumbra;
    const HeadlessRoot root(/*historical_physics_scenario=*/false,
                            /*pre_revision_3_default=*/true);
    std::ifstream systems_input(fs::path(LUMINUMBRA_SOURCE_ROOT) / "data/common/systems.json");
    if (!systems_input) {
        FAIL() << "Cannot read shipping system configuration";
    }
    const auto shipping_systems = nlohmann::json::parse(systems_input);
    std::ifstream schema_input(fs::path(LUMINUMBRA_SOURCE_ROOT) /
                               "src/luminumbra_common/core/ConfigSchema.json");
    if (!schema_input) {
        FAIL() << "Cannot read system configuration schema";
    }
    const auto schema = nlohmann::json::parse(schema_input);
    // The controlled-legacy settle steps its interior chunks on the job system. Settling with
    // one worker and with several must produce the same bytes, so the two sessions differ here.
    JobSystem jobs_one;
    jobs_one.startup(1);
    JobSystem jobs_many;
    jobs_many.startup(6);
    for (const bool regional : {false, true}) {
        SCOPED_TRACE(regional ? "regional" : "controlled_legacy");
        auto systems = shipping_systems;
        if (!regional) {
            for (const auto& key : schema.at("keys")) {
                systems[key.at("section").get<std::string>()]
                       [key.at("json_name").get<std::string>()]["enabled"] = false;
            }
        }
        GameSession early, full;
        ASSERT_NO_FATAL_FAILURE(PrepareBootRiverSession(early, systems, regional, jobs_one, root));
        ASSERT_NO_FATAL_FAILURE(PrepareBootRiverSession(full, systems, regional, jobs_many, root));
        GameSession::BootSettleStats early_stats, full_stats;
        double early_settle_ms = 0.0;
        {
            const BootSettleReferenceControl control("0");
            const auto started = std::chrono::steady_clock::now();
            if (!early.SettleInitialSimulation({}, early_stats)) {
                FAIL() << "River preset settle refused";
            }
            early_settle_ms = std::chrono::duration<double, std::milli>(
                                  std::chrono::steady_clock::now() - started)
                                  .count();
        }
        {
            const BootSettleReferenceControl control("1");
            if (!full.SettleInitialSimulation({}, full_stats)) {
                FAIL() << "River preset reference settle refused";
            }
        }
        EXPECT_TRUE(early_stats.contract_ok());
        EXPECT_FALSE(early_stats.water_settle_skipped);
        EXPECT_GT(early_stats.water_chunks, 0u);
        EXPECT_LE(early_stats.iterations, full_stats.iterations);
        EXPECT_LE(early_stats.legacy_water_cells_stepped, full_stats.legacy_water_cells_stepped);
        WorldStreamingState early_state, full_state;
        ASSERT_NO_FATAL_FAILURE(CaptureBootRiverState(early, early_state, "river preset"));
        ASSERT_NO_FATAL_FAILURE(CaptureBootRiverState(full, full_state, "river preset reference"));
        const auto snapshot =
            Persistence::SerializeWorldStreamingStateSnapshotJson(early_state, true);
        EXPECT_EQ(snapshot,
                  Persistence::SerializeWorldStreamingStateSnapshotJson(full_state, true));
        const auto early_hash = early.CaptureAuthorityHashes();
        const auto full_hash = full.CaptureAuthorityHashes();
        if (!early_hash.capture) {
            FAIL() << "River preset authority hash capture refused";
        }
        if (!full_hash.capture) {
            FAIL() << "River preset authority hash capture refused";
        }
        EXPECT_EQ(early_hash.capture->sub.water, full_hash.capture->sub.water);
        EXPECT_EQ(early_hash.capture->chunk, full_hash.capture->chunk);
        const auto diagnostics =
            BootSettleDiagnostics(*early.GetWorldSystem(), *early.GetWaterSystem());
        EXPECT_EQ(diagnostics,
                  BootSettleDiagnostics(*full.GetWorldSystem(), *full.GetWaterSystem()));
        if (!regional) {
            ASSERT_NO_FATAL_FAILURE(ExpectLegacyBootGoldensAndContinuation(early,
                                                                           early_stats,
                                                                           full_stats,
                                                                           early_state,
                                                                           full_state,
                                                                           snapshot,
                                                                           early_hash,
                                                                           full_hash,
                                                                           diagnostics));
        } else {
            EXPECT_EQ(early_stats.legacy_water_cells_stepped, 0u);
        }
        const nlohmann::json observation{
            {"iterations", early_stats.iterations},
            {"water_chunks", early_stats.water_chunks},
            {"awake", early_stats.awake},
            {"uninited", early_stats.uninited},
            {"water_settle_skipped", early_stats.water_settle_skipped},
            {"legacy_water_cells_stepped", early_stats.legacy_water_cells_stepped},
            {"snapshot_fnv1a64",
             Core::Fnv1a64(snapshot.data(), snapshot.size(), Core::kFnv1a64StandardBasis)},
            {"water", early_hash.capture->sub.water},
            {"chunk", early_hash.capture->chunk},
            {"diagnostics", diagnostics}};
        RecordProperty(regional ? "regional_boot_observation" : "legacy_boot_observation",
                       observation.dump());
        RecordProperty(regional ? "regional_boot_settle_ms" : "legacy_boot_settle_ms",
                       std::to_string(early_settle_ms));
    }
    jobs_many.shutdown();
    jobs_one.shutdown();
}

TEST(WaterDeterminism, BootPositiveResidentSourceFallsBackEvenWhenSaturated) {
    using namespace Luminumbra;
    const BootSettleReferenceControl control("0");
    for (const int seed : {1337, 777}) {
        BootSettleWorld fixture(seed);
        fixture.Source(40.0f);
        std::fill(fixture.chunk->water_depth_mm.begin(),
                  fixture.chunk->water_depth_mm.end(),
                  std::numeric_limits<std::int32_t>::max());
        fixture.chunk->is_water_sleeping.store(true);
        fixture.chunk->ticks_below_threshold = 120;
        // Saturation accepts zero mm but is still a positive injection attempt and wakes water.
        EXPECT_EQ(fixture.water.debug_sources_seen(), 0);
        fixture.Step();
        EXPECT_EQ(fixture.water.debug_source_injected_mm(), 0);
        EXPECT_FALSE(fixture.Continue(239));
        // The calm kernel can put saturated water straight back to sleep. A sleep-only
        // predicate would incorrectly omit the next source wake and saved counter change.
        EXPECT_TRUE(fixture.chunk->is_water_sleeping.load());
        for (int pass = 1; pass < 240; ++pass) {
            fixture.Step();
            EXPECT_FALSE(fixture.Continue(static_cast<std::uint64_t>(240 - pass - 1)));
        }
        EXPECT_EQ(fixture.world.get_streaming_telemetry_stats().frames_observed, 240u);
        EXPECT_EQ(fixture.water.debug_sources_seen(), 240);
        EXPECT_EQ(fixture.chunk->ticks_below_threshold, 360);
    }
}

TEST(WaterDeterminism, BootContinuationRefusalsLeaveDiagnosticsAndBytesUnchanged) {
    using namespace Luminumbra;
    const BootSettleReferenceControl control("0");
    const Systems::WeatherSystem weather(1337);
    Systems::PhysicsSystem physics;
    // Each case starts from a proven sleeping pass. Failure cannot partially advance bookkeeping.
    for (int refusal = 0; refusal < 20; ++refusal) {
        SCOPED_TRACE(refusal);
        BootSettleWorld fixture(1337);
        fixture.chunk->is_water_sleeping.store(true);
        fixture.chunk->ticks_below_threshold = 120;
        fixture.Step();
        fixture.Step(); // Drain the initial adoption/remeshing diagnostics as well as publication.
        ASSERT_TRUE(fixture.Continue(1));
        if (refusal == 0)
            fixture.chunk->is_water_sleeping.store(false);
        if (refusal == 1)
            fixture.water.SetSimResolution(16);
        if (refusal == 2)
            fixture.chunk->water_depth_mm.pop_back();
        if (refusal == 3)
            fixture.water.SetHydrology(true, 1, 0);
        if (refusal == 4)
            fixture.water.SetBootPaused(true);
        if (refusal == 5)
            fixture.water.SetBootSettleMode(false);
        if (refusal == 6)
            fixture.water.retain_mesh_invalidation(fixture.chunk->get_id());
        if (refusal == 7)
            fixture.Source(std::numeric_limits<float>::quiet_NaN());
        if (refusal == 8) {
            fixture.Source(0.0f);
            auto view = fixture.registry.view<Components::TransformComponent>();
            view.get<Components::TransformComponent>(*view.begin()).position.x =
                std::numeric_limits<float>::infinity();
        }
        if (refusal == 11)
            fixture.chunk->has_water_sim.store(false);
        if (refusal == 12)
            fixture.chunk->water_edge_flux.pop_back();
        if (refusal == 13)
            fixture.water.SetWeatherRain(&weather, 1);
        if (refusal == 14)
            fixture.water.SetRegionalScheduling(true);
        if (refusal == 17)
            fixture.chunk->pending_lod.store(0);
        if (refusal == 18)
            fixture.chunk->set_state(ChunkState::Loading);
        const auto before = BootSettleDiagnostics(fixture.world, fixture.water);
        const auto bytes =
            Persistence::SerializeWorldStreamingStateSnapshotJson(fixture.state, true);
        const auto suffix = refusal == 9 ? 0u : (refusal == 10 ? 241u : 120u);
        if (refusal == 15) {
            EXPECT_FALSE(fixture.world.TryCompleteBootWaterSettle(
                fixture.registry, {Vec3(1.0f)}, nullptr, suffix));
        } else if (refusal == 16) {
            EXPECT_FALSE(
                fixture.world.TryCompleteBootWaterSettle(fixture.registry, {}, &physics, suffix));
        } else if (refusal == 19) {
            const TestSupport::SchedulerChunks other_map{{fixture.chunk->get_id(), fixture.chunk}};
            EXPECT_FALSE(
                fixture.water.TryContinueSleepingBootPasses(fixture.registry, other_map, suffix));
        } else {
            EXPECT_FALSE(fixture.Continue(suffix));
        }
        EXPECT_EQ(BootSettleDiagnostics(fixture.world, fixture.water), before);
        EXPECT_EQ(Persistence::SerializeWorldStreamingStateSnapshotJson(fixture.state, true),
                  bytes);
    }
}

TEST(WaterDeterminism, BootEmptyContinuationMatchesShortAndWrappedHistorySuffixes) {
    using namespace Luminumbra;
    const BootSettleReferenceControl control("0");
    // Every ring origin and suffix length through two complete rings, including an empty world.
    for (int prefix = 1; prefix <= 8; ++prefix) {
        for (std::uint64_t suffix = 1; suffix <= 17; ++suffix) {
            SHIELD_WorldSystem early(
                nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 777);
            SHIELD_WorldSystem full(
                nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 777);
            Systems::WaterSystem early_water(nullptr, &early), full_water(nullptr, &full);
            early.SetWaterSystem(&early_water);
            full.SetWaterSystem(&full_water);
            early_water.SetBootSettleMode(true);
            full_water.SetBootSettleMode(true);
            entt::registry registry;
            for (int pass = 0; pass < prefix; ++pass) {
                early.update(registry, std::vector<Vec3>{}, nullptr);
                full.update(registry, std::vector<Vec3>{}, nullptr);
            }
            EXPECT_TRUE(early.TryCompleteBootWaterSettle(registry, {}, nullptr, suffix));
            for (std::uint64_t pass = 0; pass < suffix; ++pass)
                full.update(registry, std::vector<Vec3>{}, nullptr);
            EXPECT_EQ(BootSettleDiagnostics(early, early_water),
                      BootSettleDiagnostics(full, full_water));
        }
    }
}

TEST(WaterDeterminism, BootQueueHistoryRetainsUnwrittenPendingDepths) {
    const BootSettleReferenceControl control("0");
    // Seed a nonzero queue slot through real future-due publication, then prove
    // short suffixes preserve untouched slots at every cursor phase.
    for (int prefix = 2; prefix <= 9; ++prefix) {
        for (std::uint64_t suffix = 1; suffix <= 8; ++suffix) {
            BootSettleWorld early(777), full(777);
            for (auto* fixture : {&early, &full}) {
                fixture->chunk->is_water_sleeping.store(true);
                fixture->chunk->ticks_below_threshold = 120;
                fixture->world.begin_tick(0);
                fixture->world.update(fixture->registry, std::vector<Vec3>{}, nullptr);
                ASSERT_GT(fixture->world.pending_publication_chunks(), 0u);
                fixture->world.wait_for_streaming_jobs();
                for (int pass = 1; pass < prefix; ++pass)
                    fixture->Step();
            }
            if (prefix <= 8) {
                const auto history = early.world.boot_settle_bookkeeping();
                ASSERT_NE(std::count(history.begin(), history.begin() + 8, std::size_t{0}), 8);
            }
            ASSERT_TRUE(early.Continue(suffix));
            for (std::uint64_t pass = 0; pass < suffix; ++pass)
                full.Step();
            EXPECT_EQ(BootSettleDiagnostics(early.world, early.water),
                      BootSettleDiagnostics(full.world, full.water));
        }
    }
}

TEST(WaterDeterminism, BootEmptyContinuationPreservesLegacyLatestCounters) {
    const BootSettleReferenceControl control("0");
    BootSettleWorld early(1337), full(1337);
    for (auto* fixture : {&early, &full}) {
        fixture->Source(0.0f);
        fixture->Step();
        ASSERT_GT(fixture->water.dbg_cells_simmed(), 0u);
        fixture->world.clear_world(nullptr);
        fixture->Step();
        // Empty-map updates intentionally retain the old legacy simulation counters.
        ASSERT_GT(fixture->water.dbg_cells_simmed(), 0u);
    }
    ASSERT_TRUE(early.Continue(17));
    for (int pass = 0; pass < 17; ++pass)
        full.Step();
    EXPECT_EQ(BootSettleDiagnostics(early.world, early.water),
              BootSettleDiagnostics(full.world, full.water));
    EXPECT_EQ(early.water.debug_sources_seen(), 1);
}

TEST(WaterDeterminism, BootForcedFullControlRequiresExactOne) {
    using namespace Luminumbra;
    for (const char* value : {static_cast<const char*>(nullptr), "", "0", "1", "10"}) {
        const BootSettleReferenceControl control(value);
        SHIELD_WorldSystem world(
            nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
        Systems::WaterSystem water(nullptr, &world);
        world.SetWaterSystem(&water);
        water.SetBootSettleMode(true);
        entt::registry registry;
        world.update(registry, std::vector<Vec3>{}, nullptr);
        world.wait_for_streaming_jobs();
        EXPECT_EQ(world.TryCompleteBootWaterSettle(registry, {}, nullptr, 1),
                  value == nullptr || std::string(value) != "1");
    }
}

TEST(WaterDeterminism, BootPendingPublicationRefusesUntilACompleteSleepingPass) {
    const BootSettleReferenceControl control("0");
    BootSettleWorld fixture(777);
    fixture.chunk->is_water_sleeping.store(true);
    fixture.chunk->ticks_below_threshold = 120;
    fixture.world.begin_tick(0);
    // Future-due publication stays pending even though synchronous workers have finished.
    fixture.world.update(fixture.registry, std::vector<Vec3>{}, nullptr);
    ASSERT_GT(fixture.world.pending_publication_chunks(), 0u);
    const auto before = BootSettleDiagnostics(fixture.world, fixture.water);
    EXPECT_FALSE(fixture.Continue(120));
    EXPECT_EQ(BootSettleDiagnostics(fixture.world, fixture.water), before);
    fixture.world.wait_for_streaming_jobs();
    fixture.Step();
    EXPECT_TRUE(fixture.Continue(120));
}

TEST(WaterDeterminism, BootUnchangedDepthAndMomentumStillAdvanceSavedSleepState) {
    using namespace Luminumbra;
    using namespace Luminumbra::Systems;
    for (const int seed : {1337, 777}) {
        for (const int resolution : {8, 16}) {
            SCOPED_TRACE(seed);
            SCOPED_TRACE(resolution);
            SHIELD_WorldSystem world(nullptr, nullptr, TerrainGenParams{}, seed);
            WaterSystem water(nullptr, &world);
            water.SetSimResolution(resolution);
            water.SetHydrology(true, 0, 0);
            water.SetBootSettleMode(true);
            auto chunk = TestSupport::SchedulerChunk(0, resolution);
            std::fill(chunk->water_depth_mm.begin(), chunk->water_depth_mm.end(), 1000);
            ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
            const std::unordered_map<ChunkID, std::shared_ptr<Chunk>> chunks{
                {chunk->get_id(), chunk}};
            entt::registry registry;
            const auto initial_depth = chunk->water_depth_mm;
            const auto initial_flux = chunk->water_edge_flux;
            water.update(registry, chunks);
            EXPECT_EQ(chunk->water_depth_mm, initial_depth);
            EXPECT_EQ(chunk->water_edge_flux, initial_flux);
            ASSERT_EQ(chunk->ticks_below_threshold, 1);
            ASSERT_FALSE(chunk->is_water_sleeping.load());
            bool strict_water_valid = false;
            const auto first_record =
                Persistence::SerializeChunkRecordPayloadJson(*chunk, &strict_water_valid);
            ASSERT_TRUE(strict_water_valid);

            // One initialized column, at most 256 cells, for the original 240-pass budget.
            // No exchanged water is not an identity while persisted calm counters advance.
            int first_sleep_pass = 0;
            for (int pass = 1; pass < 240; ++pass) {
                water.update(registry, chunks);
                EXPECT_EQ(chunk->water_depth_mm, initial_depth);
                EXPECT_EQ(chunk->water_edge_flux, initial_flux);
                if (first_sleep_pass == 0 && chunk->is_water_sleeping.load()) {
                    first_sleep_pass = pass + 1;
                    // The pass that puts the chunk to sleep still reports its simulation work.
                    EXPECT_EQ(water.dbg_awake_water_chunks(), 1u);
                    EXPECT_EQ(water.dbg_cells_simmed(),
                              static_cast<std::size_t>(resolution * resolution));
                } else if (first_sleep_pass != 0) {
                    EXPECT_EQ(water.dbg_awake_water_chunks(), 0u);
                    EXPECT_EQ(water.dbg_cells_simmed(), 0u);
                }
            }
            EXPECT_EQ(first_sleep_pass, 120);
            EXPECT_EQ(chunk->ticks_below_threshold, 120);
            EXPECT_TRUE(chunk->is_water_sleeping.load());
            const auto full_record =
                Persistence::SerializeChunkRecordPayloadJson(*chunk, &strict_water_valid);
            ASSERT_TRUE(strict_water_valid);
            EXPECT_NE(full_record, first_record);

            // This is an identity only on the chunk payload; update diagnostics are separate.
            WorldStreamingState state;
            ASSERT_TRUE(state.insert_chunk(chunk));
            const auto before = Persistence::CaptureAuthorityHashes(state, 0);
            if (!before.capture) {
                FAIL() << "Authority hash capture refused";
            }
            const auto water_revision = chunk->water_revision();
            const auto invalidation_version = chunk->water_mesh_invalidation_version;
            water.update(registry, chunks);
            EXPECT_EQ(Persistence::SerializeChunkRecordPayloadJson(*chunk), full_record);
            const auto after = Persistence::CaptureAuthorityHashes(state, 0);
            if (!after.capture) {
                FAIL() << "Authority hash capture refused";
            }
            EXPECT_EQ(after.capture->sub.water, before.capture->sub.water);
            EXPECT_EQ(chunk->water_revision(), water_revision);
            EXPECT_EQ(chunk->water_mesh_invalidation_version, invalidation_version);
        }
    }
}

TEST(WaterDeterminism, BootSleepingPassPreservesBytesButAccumulatesSourceDiagnostics) {
    using namespace Luminumbra;
    using namespace Luminumbra::Systems;
    // Three source cases: absent, zero-rate resident, positive-rate nonresident.
    // Each world has one sleeping 8x8 column and executes exactly two passes.
    for (const int seed : {1337, 777}) {
        for (const int source_case : {0, 1, 2}) {
            SCOPED_TRACE(seed);
            SCOPED_TRACE(source_case);
            SHIELD_WorldSystem world(nullptr, nullptr, TerrainGenParams{}, seed);
            WaterSystem water(nullptr, &world);
            world.SetWaterSystem(&water);
            water.SetSimResolution(8);
            water.SetHydrology(true, 0, 0);
            water.SetBootSettleMode(true);
            auto chunk = TestSupport::SchedulerChunk(0, 8);
            std::fill(chunk->water_depth_mm.begin(), chunk->water_depth_mm.end(), 1000);
            chunk->ticks_below_threshold = 120;
            chunk->is_water_sleeping.store(true);
            ASSERT_TRUE(world.adopt_streamed_chunk(chunk));
            const TestSupport::SchedulerChunks chunks{{chunk->get_id(), chunk}};
            entt::registry registry;
            if (source_case != 0) {
                const auto entity = registry.create();
                auto& transform = registry.emplace<Components::TransformComponent>(entity);
                transform.position = source_case == 1 ? Vec3(1.0f) : Vec3(1024.0f);
                auto& source = registry.emplace<Components::FlowingWaterSourceComponent>(entity);
                source.flow_rate = source_case == 1 ? 0.0f : 40.0f;
            }
            const auto payload = Persistence::SerializeChunkRecordPayloadJson(*chunk);
            WorldStreamingState state;
            ASSERT_TRUE(state.insert_chunk(chunk));
            const auto before = Persistence::CaptureAuthorityHashes(state, 0);
            if (!before.capture) {
                FAIL() << "Authority hash capture refused";
            }
            const WaterAttribution::FrameScope attribution(true);
            water.update(registry, chunks);
            const auto first = water.dbg_seed_attribution();
            const std::int64_t observations_per_pass = source_case == 0 ? 0 : 1;
            EXPECT_EQ(world.debug_water_sources_seen(), observations_per_pass);
            water.update(registry, chunks);
            const auto& second = water.dbg_seed_attribution();
            EXPECT_EQ(world.debug_water_sources_seen(), 2 * observations_per_pass);
            EXPECT_EQ(world.debug_water_source_injected_mm(), 0);
            EXPECT_EQ(Persistence::SerializeChunkRecordPayloadJson(*chunk), payload);
            const auto after = Persistence::CaptureAuthorityHashes(state, 0);
            if (!after.capture) {
                FAIL() << "Authority hash capture refused";
            }
            EXPECT_EQ(after.capture->sub.water, before.capture->sub.water);
            EXPECT_EQ(water.dbg_cells_simmed(), 0u);
            // Check the actual measured contributions without asserting elapsed-time bounds.
            // A sleeping pass still records each phase into an enclosing diagnostic scope.
            const auto& accumulated = attribution.snapshot();
            EXPECT_EQ(accumulated.selection_ms, first.selection_ms + second.selection_ms);
            EXPECT_EQ(accumulated.seed_inputs_ms, first.seed_inputs_ms + second.seed_inputs_ms);
            EXPECT_EQ(accumulated.initialization_ms,
                      first.initialization_ms + second.initialization_ms);
            EXPECT_EQ(accumulated.sim_ms, first.sim_ms + second.sim_ms);
            EXPECT_EQ(accumulated.seam_ms, first.seam_ms + second.seam_ms);
            EXPECT_EQ(accumulated.bookkeeping_ms, first.bookkeeping_ms + second.bookkeeping_ms);
        }
    }
}

TEST(WaterDeterminism, BootQuiescentStreamingPassStillObservesFrames) {
    using namespace Luminumbra;
    using namespace Luminumbra::Systems;
    // Empty anchors prevent activation work; an empty resident set prevents mesh work.
    // Cross two four-update activation periods and the eight-entry telemetry ring.
    for (const int seed : {1337, 777}) {
        SCOPED_TRACE(seed);
        SHIELD_WorldSystem world(nullptr, nullptr, TerrainGenParams{}, seed);
        entt::registry registry;
        for (std::uint64_t pass = 1; pass <= 12; ++pass) {
            world.update(registry, std::vector<Vec3>{}, nullptr);
            world.wait_for_streaming_jobs();
            const auto& telemetry = world.get_streaming_telemetry_stats();
            ASSERT_TRUE(telemetry.quiescent());
            EXPECT_EQ(telemetry.frames_observed, pass);
            EXPECT_EQ(telemetry.cumulative_scheduled_meshing, 0u);
            EXPECT_EQ(telemetry.cumulative_deferred_meshing, 0u);
            EXPECT_EQ(world.pending_publication_chunks(), 0u);
            EXPECT_TRUE(world.snapshot_streamed_chunks().empty());
        }
    }
}

TEST(WaterDeterminism, LegacyUpdateAndCheckedInteriorHaveIdenticalDepthFluxAndHashes) {
    using namespace Luminumbra;
    using namespace Luminumbra::Systems;
    // Integer trajectory pins include depth, bed and momentum, using the legacy row order.
    constexpr std::array<std::uint64_t, 8> medium{5313240684441164487ull,
                                                  8344068029492443549ull,
                                                  16218756357042292761ull,
                                                  16284703027751081985ull,
                                                  1968750873879301085ull,
                                                  16957282062017329061ull,
                                                  14600735460811788895ull,
                                                  8329108724429194667ull};
    constexpr std::array<std::uint64_t, 8> high{17232768481185814241ull,
                                                13024647905508527031ull,
                                                9765026122819311211ull,
                                                6991996706295681435ull,
                                                15369775980891977037ull,
                                                3471168795583833503ull,
                                                8477901240444202509ull,
                                                3529320095017949617ull};
    for (const int resolution : {8, 16}) {
        SHIELD_WorldSystem legacy_world(nullptr, nullptr, TerrainGenParams{}, 1337);
        SHIELD_WorldSystem kernel_world(nullptr, nullptr, TerrainGenParams{}, 1337);
        WaterSystem legacy(nullptr, &legacy_world);
        legacy.SetSimResolution(resolution);
        legacy.SetHydrology(true, 3, 2);
        auto a = std::make_shared<Chunk>(IVec3(-1, 0, -1));
        auto b = std::make_shared<Chunk>(IVec3(-1, 0, -1));
        for (const auto& chunk : {a, b}) {
            chunk->set_state(ChunkState::Idle);
            chunk->has_water_sim.store(true);
            chunk->current_water_resolution.store(resolution);
            const auto cells =
                static_cast<std::size_t>(resolution) * static_cast<std::size_t>(resolution);
            chunk->water_depth_mm.assign(cells, 1000);
            chunk->water_bed_mm.assign(cells, 1000);
            chunk->water_bed_mm.back() = 500;
            chunk->water_edge_flux.assign(2 * cells, 0);
            chunk->water_level_data.assign(cells, 2.0f);
            chunk->water_flow_data.assign(cells, Vec2(0.0f));
            chunk->water_sim_terrain_height.assign(cells, 1.0f);
            chunk->mark_water_data_dirty();
        }
        ASSERT_TRUE(legacy_world.adopt_streamed_chunk(a));
        ASSERT_TRUE(kernel_world.adopt_streamed_chunk(b));
        const std::unordered_map<ChunkID, std::shared_ptr<Chunk>> chunks{{a->get_id(), a}};
        entt::registry registry;
        for (int tick = 0; tick < 8; ++tick) {
            legacy.update(registry, chunks);
            const auto result =
                WaterKernels::StepInterior(*b, kernel_world, {.rain_mm = 3, .evap_mm = 2});
            ASSERT_TRUE(result.applied);
            std::uint64_t trajectory = Luminumbra::Core::kFnv1a64HistoricalBasis;
            for (const auto* values : {&b->water_depth_mm, &b->water_bed_mm, &b->water_edge_flux}) {
                for (const auto value : *values) {
                    trajectory ^= static_cast<std::uint64_t>(static_cast<std::uint32_t>(value));
                    trajectory *= 1099511628211ull;
                }
            }
            EXPECT_EQ(trajectory,
                      (resolution == 8 ? medium : high)[static_cast<std::size_t>(tick)]);
            EXPECT_EQ(a->water_depth_mm, b->water_depth_mm);
            EXPECT_EQ(a->water_edge_flux, b->water_edge_flux);
            EXPECT_EQ(a->water_level_data, b->water_level_data);
            EXPECT_EQ(legacy_world.debug_water_state_hash().hash,
                      kernel_world.debug_water_state_hash().hash);
            Persistence::RegionContentHasher legacy_region, kernel_region;
            legacy_region.append(*a);
            kernel_region.append(*b);
            EXPECT_FALSE(legacy_region.empty());
            EXPECT_EQ(legacy_region.value(), kernel_region.value());
            EXPECT_EQ(legacy_region.water_value(), kernel_region.water_value());
            EXPECT_EQ(legacy.dbg_last_source_mm(), result.source_mm);
            EXPECT_EQ(legacy.dbg_last_sink_mm(), result.sink_mm);
        }
    }
}

namespace {

TEST(WaterDeterminism, DisabledRegionsUseCanonicalInitOrderAndHistoricalResizeCursor) {
    SHIELD_WorldSystem world(nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
    Luminumbra::Systems::WaterSystem water_system(nullptr, &world);
    auto* water = &water_system;
    entt::registry registry;
    std::unordered_map<Luminumbra::ChunkID, std::shared_ptr<Luminumbra::Chunk>> chunks;
    chunks.reserve(128);
    std::vector<Luminumbra::ChunkID> resize_ids;
    water->SetSimResolution(8);
    for (int index = 0; index < 4; ++index) {
        auto chunk = std::make_shared<Luminumbra::Chunk>(Luminumbra::IVec3(index, 0, 0));
        water->InitializeGeneratedWater(*chunk);
        resize_ids.push_back(chunk->get_id());
        chunks.emplace(chunk->get_id(), std::move(chunk));
    }
    water->SetSimResolution(16);
    std::vector<Luminumbra::ChunkID> canonical_init_order;
    for (int index = 17; index >= 4; --index) {
        auto chunk = std::make_shared<Luminumbra::Chunk>(Luminumbra::IVec3(index, 0, 0));
        canonical_init_order.push_back(chunk->get_id());
        chunks.emplace(chunk->get_id(), std::move(chunk));
    }
    std::sort(resize_ids.begin(), resize_ids.end());
    std::sort(canonical_init_order.begin(), canonical_init_order.end());
    // Canonical cross-STL selection: six lowest pending ChunkIDs regardless of map
    // insertion or bucket order; one resize from the id-sorted pending list via the
    // rotating cursor.
    for (std::size_t tick = 0; tick < 3; ++tick) {
        water->update(registry, chunks);
        for (std::size_t index = 0; index < canonical_init_order.size(); ++index) {
            EXPECT_EQ(chunks.at(canonical_init_order[index])->has_water_sim.load(),
                      index < (tick + 1) * 6);
        }
        if (tick == 0) {
            EXPECT_EQ(chunks.at(resize_ids[0])->current_water_resolution.load(), 16);
            EXPECT_EQ(chunks.at(resize_ids[1])->current_water_resolution.load(), 8);
        } else if (tick == 1) {
            // Cursor 1 in the remaining [1,2,3] list selects id 2.
            EXPECT_EQ(chunks.at(resize_ids[1])->current_water_resolution.load(), 8);
            EXPECT_EQ(chunks.at(resize_ids[2])->current_water_resolution.load(), 16);
        } else {
            EXPECT_EQ(chunks.at(resize_ids[1])->current_water_resolution.load(), 16);
            EXPECT_EQ(chunks.at(resize_ids[3])->current_water_resolution.load(), 8);
        }
    }
}

using WaterChunks = std::unordered_map<Luminumbra::ChunkID, std::shared_ptr<Luminumbra::Chunk>>;

TEST(WaterDeterminism, AdmittedInitAndResizeOrderIgnoresMapInsertionAndLegacyCursor) {
    SHIELD_WorldSystem world(nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
    Luminumbra::Systems::WaterSystem forward(nullptr, &world), reverse(nullptr, &world);
    entt::registry registry;
    WaterChunks forward_chunks, reverse_chunks;
    forward_chunks.reserve(64);
    reverse_chunks.reserve(128);
    std::vector<Luminumbra::ChunkID> ordered_ids;
    // Advance only one legacy resize cursor; authority admission must ignore it.
    WaterChunks prior_chunks;
    reverse.SetSimResolution(8);
    for (int index = 0; index < 4; ++index) {
        auto chunk = std::make_shared<Luminumbra::Chunk>(Luminumbra::IVec3(index, 0, 0));
        reverse.InitializeGeneratedWater(*chunk);
        prior_chunks.emplace(chunk->get_id(), std::move(chunk));
    }
    reverse.SetSimResolution(16);
    reverse.update(registry, prior_chunks);
    reverse.ResetActivityCache();
    for (auto* water : {&forward, &reverse}) {
        auto& chunks = water == &forward ? forward_chunks : reverse_chunks;
        water->SetSimResolution(8);
        for (int entry = 0; entry < 18; ++entry) {
            const int index = water == &forward ? entry : 17 - entry;
            auto chunk = std::make_shared<Luminumbra::Chunk>(Luminumbra::IVec3(index, 0, 0));
            if (index < 4) {
                water->InitializeGeneratedWater(*chunk);
                chunk->mark_water_data_dirty();
            }
            if (water == &forward) {
                ordered_ids.push_back(chunk->get_id());
            }
            chunks.emplace(chunk->get_id(), std::move(chunk));
        }
        water->SetSimResolution(16);
    }
    std::sort(ordered_ids.begin(), ordered_ids.end());
    for (std::size_t tick = 0; tick < 4; ++tick) {
        forward.update(registry, forward_chunks, true);
        reverse.update(registry, reverse_chunks, true);
        for (std::size_t index = 0; index < ordered_ids.size(); ++index) {
            const auto& chunk = *forward_chunks.at(ordered_ids[index]);
            const auto& other = *reverse_chunks.at(ordered_ids[index]);
            EXPECT_EQ(chunk.has_water_sim.load(), other.has_water_sim.load());
            EXPECT_EQ(chunk.current_water_resolution.load(), other.current_water_resolution.load());
            EXPECT_EQ(chunk.water_bed_mm, other.water_bed_mm);
            EXPECT_EQ(chunk.water_depth_mm, other.water_depth_mm);
            EXPECT_EQ(chunk.water_edge_flux, other.water_edge_flux);
            EXPECT_EQ(chunk.authority_stamp(), other.authority_stamp());
            if (index < 4) {
                EXPECT_EQ(chunk.current_water_resolution.load(), index <= tick ? 16 : 8);
            } else {
                const bool admitted = index - 4 < (tick + 1) * 6;
                EXPECT_EQ(chunk.has_water_sim.load(), admitted);
                EXPECT_EQ(chunk.has_water_authority(), admitted);
            }
            EXPECT_EQ(chunk.voxel_revision(), 0u);
        }
        EXPECT_EQ(forward.GetSimWindowCursor(), reverse.GetSimWindowCursor());
        EXPECT_TRUE(forward.dbg_mass_ok());
        EXPECT_TRUE(reverse.dbg_mass_ok());
    }
}

std::shared_ptr<Luminumbra::Chunk> MakeSelectionPond(int index, bool active) {
    auto chunk = std::make_shared<Luminumbra::Chunk>(Luminumbra::IVec3(index * 2, 0, 0));
    chunk->has_water_sim.store(true);
    chunk->current_water_resolution.store(16);
    chunk->water_bed_mm.assign(256, 100000);
    chunk->water_depth_mm.assign(256, 1000);
    if (active) {
        chunk->water_depth_mm[136] = 3000;
    }
    chunk->water_edge_flux.assign(512, 0);
    chunk->mark_water_data_dirty();
    return chunk;
}

TEST(WaterDeterminism, ResetActivityCacheReselectsRestoredWaterWithoutChangingRawCursor) {
    SHIELD_WorldSystem world(nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
    Luminumbra::Systems::WaterSystem restored(nullptr, &world), fresh(nullptr, &world);
    entt::registry registry;
    WaterChunks restored_chunks, fresh_chunks;
    for (int index = 0; index < 18; ++index) {
        auto chunk = MakeSelectionPond(index, index >= 16);
        restored_chunks.emplace(chunk->get_id(), std::move(chunk));
    }
    restored.update(registry, restored_chunks, true);
    restored_chunks.clear();
    for (int index = 0; index < 18; ++index) {
        for (auto* chunks : {&restored_chunks, &fresh_chunks}) {
            auto chunk = MakeSelectionPond(index, index == 15);
            chunks->emplace(chunk->get_id(), std::move(chunk));
        }
    }
    // This value is deliberately outside the current set's index range. Resetting
    // derived acceleration data must not normalize the persisted scheduler state.
    restored.SetSimWindowCursor(180);
    fresh.SetSimWindowCursor(180);
    restored.ResetActivityCache();
    EXPECT_EQ(restored.GetSimWindowCursor(), 180u);
    restored.update(registry, restored_chunks, true);
    fresh.update(registry, fresh_chunks, true);
    for (const auto& [id, chunk] : restored_chunks) {
        const auto& other = *fresh_chunks.at(id);
        EXPECT_EQ(chunk->water_depth_mm, other.water_depth_mm);
        EXPECT_EQ(chunk->water_edge_flux, other.water_edge_flux);
        EXPECT_EQ(chunk->authority_stamp(), other.authority_stamp());
    }
    const auto active_id = Luminumbra::Chunk::calculate_id(Luminumbra::IVec3(30, 0, 0));
    // High: +/-2000 mm gives +/-500 before friction, then +390/-391.
    // The peak loses 390+390+391+391 = 1562 mm in one internal pass.
    EXPECT_EQ(restored_chunks.at(active_id)->water_depth_mm[136], 1438);
    EXPECT_EQ(restored.GetSimWindowCursor(), 15u);
    EXPECT_EQ(restored.GetSimWindowCursor(), fresh.GetSimWindowCursor());
    EXPECT_EQ(restored.cells_stepped_last_update(), 4096u);
    EXPECT_TRUE(restored.dbg_mass_ok());
}

TEST(WaterDeterminism, RefusedLowestGridCannotStarveAdmittedResizes) {
    for (const int malformed : {0, 1, 2}) {
        SHIELD_WorldSystem world(
            nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
        Luminumbra::Systems::WaterSystem water(nullptr, &world);
        WaterChunks chunks;
        water.SetSimResolution(8);
        for (int index = 0; index < 3; ++index) {
            auto chunk = std::make_shared<Luminumbra::Chunk>(Luminumbra::IVec3(index, 0, 0));
            water.InitializeGeneratedWater(*chunk);
            chunk->is_water_sleeping.store(true);
            chunks.emplace(chunk->get_id(), std::move(chunk));
        }
        auto& refused = *chunks.at(Luminumbra::Chunk::calculate_id(Luminumbra::IVec3(0)));
        if (malformed == 0) {
            refused.water_depth_mm.pop_back();
        } else if (malformed == 1) {
            refused.current_water_resolution.store(3);
        } else {
            refused.water_bed_mm.clear();
            refused.water_depth_mm.clear();
            refused.current_water_resolution.store(std::numeric_limits<int>::max());
        }
        const auto stamp = refused.authority_stamp();
        const auto beds = refused.water_bed_mm;
        const auto depths = refused.water_depth_mm;
        water.SetSimResolution(16);
        entt::registry registry;
        for (int tick = 0; tick < 2; ++tick) {
            water.update(registry, chunks, true);
            EXPECT_EQ(refused.authority_stamp(), stamp);
            EXPECT_EQ(refused.water_bed_mm, beds);
            EXPECT_EQ(refused.water_depth_mm, depths);
            for (int index = 1; index < 3; ++index) {
                const auto& chunk =
                    *chunks.at(Luminumbra::Chunk::calculate_id(Luminumbra::IVec3(index, 0, 0)));
                EXPECT_EQ(chunk.current_water_resolution.load(), index <= tick + 1 ? 16 : 8);
            }
        }
    }
}

TEST(WaterDeterminism, AdmittedAndLegacyInteriorArithmeticKeepGoldenValues) {
    for (const bool admitted : {false, true}) {
        for (const int resolution : {8, 16}) {
            SHIELD_WorldSystem world(
                nullptr, nullptr, Luminumbra::Test::SyntheticTerrainParams(), 1337);
            Luminumbra::Systems::WaterSystem water(nullptr, &world);
            water.SetSimResolution(resolution);
            entt::registry registry;
            auto chunk = std::make_shared<Luminumbra::Chunk>(Luminumbra::IVec3(0));
            const auto cells = static_cast<std::size_t>(resolution * resolution);
            const auto peak =
                static_cast<std::size_t>((resolution / 2) * resolution + resolution / 2);
            chunk->has_water_sim.store(true);
            chunk->is_water_sleeping.store(false);
            chunk->current_water_resolution.store(resolution);
            chunk->water_bed_mm.assign(cells, 100000);
            chunk->water_depth_mm.assign(cells, 1000);
            chunk->water_depth_mm[peak] = 3000;
            chunk->water_edge_flux.assign(2 * cells, 0);
            const WaterChunks owners{{chunk->get_id(), chunk}};
            water.update(registry, owners, admitted);
            const int outgoing = resolution == 8 ? 97 : 390;
            const int incoming = resolution == 8 ? 98 : 391;
            EXPECT_EQ(chunk->water_depth_mm[peak], resolution == 8 ? 2610 : 1438);
            EXPECT_EQ(chunk->water_depth_mm[peak + 1], 1000 + outgoing);
            EXPECT_EQ(chunk->water_depth_mm[peak - 1], 1000 + incoming);
            EXPECT_EQ(chunk->water_depth_mm[peak + static_cast<std::size_t>(resolution)],
                      1000 + outgoing);
            EXPECT_EQ(chunk->water_depth_mm[peak - static_cast<std::size_t>(resolution)],
                      1000 + incoming);
            EXPECT_EQ(chunk->water_edge_flux[2 * peak], outgoing);
            EXPECT_EQ(chunk->water_edge_flux[2 * (peak - 1)], -incoming);
            EXPECT_EQ(water.cells_stepped_last_update(), cells);
            EXPECT_TRUE(water.dbg_mass_ok());
        }
    }
}

} // namespace

#include "../support/WaterSchedulerFixture.h"

TEST(WaterDeterminism, RawSchedulerCursorDistinguishesEqualPresentAndDifferentFuture) {
    using Luminumbra::TestSupport::SchedulerWorld;
    for (const bool regions : {false, true}) {
        for (const auto& [resolution, count] :
             {std::pair{8, std::size_t{65}}, std::pair{16, std::size_t{17}}}) {
            SCOPED_TRACE(::testing::Message() << regions << ':' << resolution);
            SchedulerWorld first(regions, resolution, count), second(regions, resolution, count);
            first.water.SetSimWindowCursor(0);
            second.water.SetSimWindowCursor(count - 1);
            const auto before = first.Capture();
            const auto other = second.Capture();
            EXPECT_EQ(first.Capture(false).world, second.Capture(false).world);
            EXPECT_EQ(first.Capture(false).sub.water, second.Capture(false).sub.water);
            EXPECT_EQ(before.sub.terrain, other.sub.terrain);
            EXPECT_EQ(before.sub.mesh, other.sub.mesh);
            EXPECT_NE(before.sub.water, other.sub.water);
            EXPECT_NE(before.world, other.world);
            EXPECT_EQ(before.water_scheduler_cursor, 0u);
            EXPECT_EQ(other.water_scheduler_cursor, count - 1);
            first.Step();
            second.Step();
            std::size_t changed = 0;
            for (const auto& [id, chunk] : first.chunks) {
                if (chunk->water_depth_mm != second.chunks.at(id)->water_depth_mm)
                    ++changed;
                EXPECT_EQ(chunk->sdf_data, second.chunks.at(id)->sdf_data);
            }
            EXPECT_GT(changed, 0u);
            EXPECT_EQ(first.Capture().sub.terrain, before.sub.terrain);
            EXPECT_EQ(second.Capture().sub.terrain, other.sub.terrain);
        }
    }
}

// The legacy interior pass steps large windows on the job system and replays each chunk's dirty
// marks in chunk-id order afterwards. A serial world and a worker-stepped world must agree on
// every byte, on every chunk's mark counters and on the order of the water-change promotions.
TEST(WaterDeterminism, ParallelInteriorWindowMatchesSerialBytesMarksAndOrder) {
    using Luminumbra::TestSupport::SchedulerWorld;
    JobSystem jobs;
    jobs.startup(4);
    for (const std::size_t count : {std::size_t{20}, std::size_t{40}, std::size_t{65}}) {
        SCOPED_TRACE(count);
        SchedulerWorld serial(false, 8, count, nullptr);
        SchedulerWorld parallel(false, 8, count, &jobs);
        std::vector<Luminumbra::IVec3> serial_order, parallel_order;
        serial.world.SetWaterAuthorityObserver(
            [&](const Luminumbra::IVec3& coords) { serial_order.push_back(coords); });
        parallel.world.SetWaterAuthorityObserver(
            [&](const Luminumbra::IVec3& coords) { parallel_order.push_back(coords); });
        for (int step = 0; step < 6; ++step) {
            SCOPED_TRACE(step);
            serial.Step();
            parallel.Step();
            EXPECT_EQ(serial.water.cells_stepped_last_update(),
                      parallel.water.cells_stepped_last_update());
            EXPECT_EQ(serial.water.mesh_invalidations(), parallel.water.mesh_invalidations());
            std::size_t marked = 0;
            for (const auto& [id, chunk] : serial.chunks) {
                const auto& other = parallel.chunks.at(id);
                EXPECT_EQ(chunk->water_depth_mm, other->water_depth_mm);
                EXPECT_EQ(chunk->water_edge_flux, other->water_edge_flux);
                EXPECT_EQ(chunk->water_revision(), other->water_revision());
                EXPECT_EQ(chunk->authority_hash_revision(), other->authority_hash_revision());
                EXPECT_EQ(chunk->is_water_state_dirty(), other->is_water_state_dirty());
                EXPECT_EQ(chunk->is_water_sleeping.load(), other->is_water_sleeping.load());
                marked += chunk->water_revision() > 0 ? std::size_t{1} : std::size_t{0};
            }
            EXPECT_GT(marked, 0u);
            EXPECT_EQ(serial.Capture().sub.water, parallel.Capture().sub.water);
            serial.world.sync_water_authority();
            parallel.world.sync_water_authority();
            EXPECT_EQ(serial_order, parallel_order);
        }
        EXPECT_FALSE(serial_order.empty());
    }
    jobs.shutdown();
}

TEST(WaterDeterminism, BelowBudgetAndEmptyWorldRetainRawCursorUntilLaterActivation) {
    using Luminumbra::TestSupport::SchedulerWorld;
    for (const bool regions : {false, true}) {
        for (const auto& [resolution, count] :
             {std::pair{8, std::size_t{65}}, std::pair{16, std::size_t{17}}}) {
            SchedulerWorld first(regions, resolution, 0), second(regions, resolution, 0);
            second.water.SetSimWindowCursor(count - 1);
            EXPECT_NE(first.Capture().world, second.Capture().world);
            first.Step();
            second.Step();
            first.AddChunks(0, 1, resolution);
            second.AddChunks(0, 1, resolution);
            first.Step();
            second.Step();
            EXPECT_EQ(first.chunks.begin()->second->water_depth_mm,
                      second.chunks.begin()->second->water_depth_mm);
            EXPECT_EQ(second.water.GetSimWindowCursor(), count - 1);
            EXPECT_NE(first.Capture().sub.water, second.Capture().sub.water);
            first.AddChunks(1, count, resolution);
            second.AddChunks(1, count, resolution);
            first.Step();
            second.Step();
            std::size_t changed = 0;
            for (const auto& [id, chunk] : first.chunks)
                changed += chunk->water_depth_mm != second.chunks.at(id)->water_depth_mm;
            EXPECT_GT(changed, 0u);
        }
    }
}

namespace {
TEST(WaterDeterminism, DurableReadErrorRefusesDirectWaterConsumers) {
    const HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    GameSession session;
    session.SetJobSystem(&jobs);
    session.SetRootPath(root.root_string());
    ASSERT_TRUE(session.CreateWorld("WaterReadError", "777", "default"));
    auto* world = session.GetWorldSystem();
    auto* water = session.GetWaterSystem();
    ASSERT_NE(world, nullptr);
    ASSERT_NE(water, nullptr);
    world->set_durable_residency(true);
    int faults = 0;
    world->set_durable_chunk_loader(
        [](const Luminumbra::IVec3&) -> std::shared_ptr<Luminumbra::Chunk> {
            throw std::runtime_error("injected durable read error");
        },
        [&faults](const std::string&) { ++faults; });
    const Luminumbra::IVec3 expected{4096, 0, 4096};
    world->remember_durable_chunks({expected});
    // True suppresses procedural regeneration even when restoration fails.
    ASSERT_TRUE(world->restore_authoritative_chunk(expected));
    ASSERT_TRUE(world->durable_read_failed());
    ASSERT_EQ(faults, 1);
    const auto before = world->debug_water_state_hash().hash;
    Luminumbra::world::ActiveRegionLedger ledger;
    ledger.mark_edited({128, 128}, Luminumbra::world::WorldClock{});
    ASSERT_TRUE(ledger.set_water_debts({{{128, 128}, 17}}));
    const auto ledger_before = ledger.encode();
    std::vector<Luminumbra::world::RegionWork> completed;
    Luminumbra::world::RegionSchedule schedule;
    water->SetRegionalScheduling(true);
    const auto work_before = water->regional_work();
    EXPECT_THROW(water->UpdateRegional(session.GetRegistry(), {}, ledger, schedule, completed),
                 std::invalid_argument);
    EXPECT_EQ(ledger.encode(), ledger_before);
    EXPECT_EQ(water->regional_work(), work_before);
    EXPECT_TRUE(completed.empty());
    EXPECT_FALSE(world->find_streamed_chunk(expected));
    water->SetRegionalScheduling(false);
    EXPECT_THROW(water->update(session.GetRegistry(), {}), std::runtime_error);
    EXPECT_THROW(water->get_water_level_at(0.0f, 0.0f), std::runtime_error);
    EXPECT_THROW(water->get_water_flow_at(0.0f, 0.0f), std::runtime_error);
    EXPECT_THROW(water->apply_displacement(Vec3(0.0f), 1.0f), std::runtime_error);
    EXPECT_THROW(water->EditTerrainBed(Vec3(0.0f), 1, 1.0f), std::runtime_error);
    EXPECT_THROW(water->MigrateChunksToSimResolution({}), std::runtime_error);
    EXPECT_EQ(world->debug_water_state_hash().hash, before);
    EXPECT_EQ(faults, 1);
}
} // namespace
