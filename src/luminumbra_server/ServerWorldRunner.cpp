#include "ServerWorldRunner.h"

#include "BalancedBodies.h"

#include "RegionalHashes.h"
#include "ServerStreamingBudget.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <set>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#include "luminumbra_common/ai/BodyWish.h"
#include "luminumbra_common/ai/EcologyHash.h"
#include "luminumbra_common/body/BipedMotion.h"
#include "luminumbra_common/body/BodyOwners.h"
#include "luminumbra_common/components/AlarmComponents.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/CreatureComponents.h"
#include "luminumbra_common/components/DecayComponents.h"
#include "luminumbra_common/components/InstinctComponents.h" // SensableComponent (prey scent)
#include "luminumbra_common/components/MigratoryComponents.h"
#include "luminumbra_common/components/MortalComponents.h"
#include "luminumbra_common/components/PackHunterComponents.h"
#include "luminumbra_common/components/TerritoryComponents.h"
#include "luminumbra_common/core/Environment.h"
#include "luminumbra_common/core/IntegerPrimitives.h"
#include "luminumbra_common/core/Log.h"
#include "luminumbra_common/core/Profiler.h"
#include "luminumbra_common/core/StepMarker.h"
#include "luminumbra_common/core/SystemConfig.h" // sim.water_high_res (host==peer)
#include "luminumbra_common/core/WaterComponents.h"
#include "luminumbra_common/ecs/EntitySnapshot.h"
#include "luminumbra_common/game/BipedRoster.h"
#include "luminumbra_common/net/BodyPrediction.h"
#include "luminumbra_common/net/ReplicationAdmission.h"
#include "luminumbra_common/persistence/WorldPersistenceRoundtrip.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/replay/ReplayStream.h"
#include "luminumbra_common/simulation/SimulationIdentity.h"
#include "luminumbra_common/systems/FarmingSystem.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/systems/WaterSystem.h" // water-smoke telemetry reads
#include "luminumbra_common/systems/WeatherSystem.h"
#include "luminumbra_common/world/Chunk.h"
#include "luminumbra_common/world/RockSites.h"
#include "luminumbra_common/world/SurfaceWorkBudget.h"
#include "luminumbra_common/world/TerrainSpawn.h"

namespace Luminumbra::Server {
namespace body = ::luminumbra::body;

namespace {

// The ecology bridge consumes BodyWishSource components automatically.
// GOAP-only actors seal their own wishes before the session step.
struct InstinctBodyInput {
    luminumbra::ai::BodyWishSource source;
};

// The interest table reserves zero for no parent. Network ids name only
// projections and never route a command.
constexpr std::uint64_t InterestKey(std::uint32_t id) {
    return std::uint64_t{id} + 1;
}

// water-smoke: deterministic wet anchor — the nearest point to spawn where the PURE
// worldgen samplers say standing water exists (WaterLevelAt > terrain): sea or a lake
// basin. Pure functions of seed/preset, independent of chunk residency, so it is
// identical in every run and callable before any chunk streams. Square-ring scan
// outward in 8 m steps to +-192 m, first hit wins; falls back to spawn if everything
// in range is dry (the artifact's non-vacuity fields are the tripwire). Mirrors the
// WaterDeterminism gate's find_wet_anchor so the workload provably starts wet.
Vec3 FindWetAnchor(const Systems::SHIELD_WorldSystem& world, const Vec3& spawn) {
    constexpr float kStep = 8.0f;
    constexpr int kMaxRing = 24; // 24 * 8 m = 192 m
    for (int ring = 0; ring <= kMaxRing; ++ring) {
        for (int dz = -ring; dz <= ring; ++dz) {
            for (int dx = -ring; dx <= ring; ++dx) {
                if (std::max(std::abs(dx), std::abs(dz)) != ring) {
                    continue; // perimeter only — nearest ring first
                }
                const float x = spawn.x + static_cast<float>(dx) * kStep;
                const float z = spawn.z + static_cast<float>(dz) * kStep;
                const float terrain = world.GetTerrainHeightAt(x, z);
                if (world.WaterLevelAt(x, z) > terrain + 0.25f) {
                    return Vec3(x, terrain + 2.0f, z);
                }
            }
        }
    }
    return Vec3(spawn.x, world.GetTerrainHeightAt(spawn.x, spawn.z) + 2.0f, spawn.z);
}

// Spawn the deterministic kinematic creature roster in the session registry.
// This mirrors the gtest ecology_pipeline_test Populate
// fixture (2 predators + 6 prey, with genomes/alarm/mortal/decay/migratory/
// territory) component-for-component and value-for-value, with the ONLY
// difference being positions offset from the spawn anchor's XZ (so they sit in
// the world the headless runner streams). KINEMATIC -- NO CreaturePhysicsComponent
// -- so the brain integrates X/Z directly (terrain-independent) and the roster is
// a pure function of (seed, preset) via the anchor. Y is set to the anchor's Y but
// is sim-irrelevant on the kinematic lane.
bool SpawnEcologyRoster(world::GameSession& session, const Vec3& anchor, bool persistent) {
    namespace Comp = ::Luminumbra::Components;
    auto& r = session.GetRegistry();
    const float ox = anchor.x;
    const float oz = anchor.z;
    const float oy = anchor.y;

    auto pred = [&](float x, float z) {
        const auto e = persistent ? r.create() : simulation::CreateSimulationParticipant(r);
        auto& tf = r.emplace<Comp::TransformComponent>(e);
        tf.position = Vec3(ox + x, oy, oz + z);
        auto& cr = r.emplace<Comp::CreatureComponent>(e);
        cr.is_predator = true;
        cr.hunger = 0.9f;
        cr.move_speed = 4.2f;
        cr.species_id = Comp::CreatureSpeciesId16("ridgeback_stalker");
        r.emplace<Comp::PackHunterComponent>(e);
        r.emplace<Comp::MortalComponent>(e).lifespan_ticks = 5000u;
        return !persistent || session.AdmitCreature(e);
    };
    int idx = 0;
    auto prey = [&](float x, float z) {
        const auto e = persistent ? r.create() : simulation::CreateSimulationParticipant(r);
        auto& tf = r.emplace<Comp::TransformComponent>(e);
        tf.position = Vec3(ox + x, oy, oz + z);
        auto& cr = r.emplace<Comp::CreatureComponent>(e);
        cr.is_predator = false;
        cr.hunger = 0.05f;
        cr.stamina = 1.0f;
        cr.move_speed = 3.0f;
        cr.species_id = Comp::CreatureSpeciesId16("grovestrider");
        auto& gn = r.emplace<Comp::CreatureGenomeComponent>(e);
        gn.female = (idx++ % 2 == 0);
        gn.age_ticks = 100u;
        r.emplace<Comp::AlarmComponent>(e);
        r.emplace<Comp::MortalComponent>(e).lifespan_ticks = 600u;
        r.emplace<Comp::DecayComponent>(e).decay_duration = 90u;
        r.emplace<Comp::MigratoryComponent>(e);
        r.emplace<Comp::TerritoryComponent>(e);
        r.emplace<Comp::TerritoryBiasComponent>(e);
        //  ( scent tracking): prey DEPOSIT scent (channel 0) so predators
        // can track them by smell when out of direct perception. Adding a scent
        // participant activates the deposit tick -> the populated golden re-pins
        // (the defined  refresh); the canonical smoke has no roster and is
        // untouched.
        auto& sn = r.emplace<Comp::SensableComponent>(e);
        sn.scent_channel = 0;
        sn.scent_deposit = 0.5f;
        return !persistent || session.AdmitCreature(e);
    };
    // Keep the two predators in distinct 64 m wildlife squares (predators_per_square = 1)
    // and split the six prey across those two squares (animals_per_square = 6).
    if (!pred(-6.0f, 9.0f) || !pred(66.0f, 9.0f))
        return false;
    for (int i = 0; i < 3; ++i) {
        if (!prey(-7.0f + static_cast<float>(i) * 2.4f, -2.0f))
            return false;
    }
    for (int i = 0; i < 3; ++i) {
        if (!prey(65.0f + static_cast<float>(i) * 2.4f, -2.0f))
            return false;
    }
    return true;
}

//  spawn a deterministic PLANT roster so the headless smoke exercises the plant
// path end-to-end (ComputePlantSubHash non-empty, PlantGrowthSystem ticking, persistence roundtrip)
// rather than only the empty-neutral path. Uses the  MakePlantFromSpecies (sample genome ->
// PlantSeed -> stamp CropLifecycle) from an INLINE species template (no file I/O), seeded from
// ints, so the roster is a pure function of (seed, preset) via the anchor -> run==replay.
void SpawnPlantRoster(world::GameSession& session, const Vec3& anchor) {
    namespace fol = luminumbra::foliage;
    auto& r = session.GetRegistry();
    fol::SpeciesTemplate tmpl;
    tmpl.id = "smoke_crop";
    tmpl.perennial = false;
    tmpl.lifespan_ticks = 900u;
    tmpl.gene_lo.fill(0.30f);
    tmpl.gene_hi.fill(0.70f);
    auto rng = luminumbra::core::DeterministicRng::seeded(fol::kPlantSeedOffset, 9001u, 7u);
    for (int i = 0; i < 6; ++i) {
        const Vec3 pos(anchor.x - 6.0f + static_cast<float>(i) * 2.0f, anchor.y, anchor.z + 4.0f);
        // Admit only the six roster positions' regions, even with no avatar anchors.
        // The consumer gate resolves these legacy plants' owners from their transforms.
        session.PinActiveRegion(world::ActiveRegionLedger::region_at(pos), true);
        fol::MakePlantFromSpecies(r, pos, tmpl, rng, 0u);
    }
}

std::pair<int, int> HorizontalChunkCoords(const Vec3& position) {
    return {static_cast<int>(std::floor(position.x / CHUNK_SIZE_X)),
            static_cast<int>(std::floor(position.z / CHUNK_SIZE_Z))};
}

bool HorizontalChunkHorizonCovers(const Vec3& center, const Vec3& candidate, int radius) {
    const auto [cx, cz] = HorizontalChunkCoords(center);
    const auto [tx, tz] = HorizontalChunkCoords(candidate);
    return std::max(std::abs(tx - cx), std::abs(tz - cz)) <= std::max(0, radius);
}

world::AuthorityBootDescriptor DescribeWorkload(const ServerWorldRunnerConfig& config) {
    if (config.body_plan && !config.body_plan->durable_world) {
        throw std::invalid_argument("Transient body hosts cannot record a replay");
    }
    if (config.regional_cadence_workload) {
        throw std::invalid_argument("Regional smoke workload cannot be recorded in replay");
    }
    if (config.avatar_count < 0 ||
        config.avatar_count > static_cast<int>(world::AuthorityBootDescriptor::kMaxAvatars)) {
        throw std::invalid_argument("Replay avatar roster exceeds descriptor bound");
    }
    world::AuthorityBootDescriptor boot;
    boot.parked_bytes_limit = config.parked_bytes_limit;
    boot.avatar_count = static_cast<std::uint32_t>(config.avatar_count);
    boot.ecology_roster = config.ecology_roster;
    boot.planted_roster = config.planted_roster;
    boot.moving_anchor = config.moving_anchor;
    boot.water_smoke = config.water_smoke;
    return boot;
}

// A body-step participant owns its avatar's motion: read the settled position and
// velocity from the body, never from the frozen character. Empty roster: no-op.
void SyncBodyParticipants(const world::GameSession& session,
                          std::vector<World::PlayerAvatar>& avatars) {
    if (!session.BodyParticipationActive()) {
        return;
    }
    for (const auto& participant : session.BodyParticipants()) {
        if (participant.slot >= avatars.size()) {
            continue;
        }
        if (const auto motion = session.BodyParticipantMotion(participant.key)) {
            avatars[participant.slot].position = motion->position;
            avatars[participant.slot].velocity = motion->velocity;
        }
    }
}

} // namespace

world::AuthorityBootDescriptor
ServerWorldRunner::DescribeReplayBoot(const ServerWorldRunnerConfig& config) {
    if (config.seed.empty()) {
        throw std::invalid_argument("Replay boot description requires a nonempty seed");
    }
    world::GameSession session;
    std::string package_error;
    if (!session.RegisterComposedGame(
            config.root_path,
            config.systems_config_override ? &*config.systems_config_override : nullptr,
            package_error))
        throw std::invalid_argument(package_error);
    session.SetFiniteHydrologyEnabled(config.finite_hydrology);
    if (config.region_scheduler) {
        session.SetRegionSchedulerConfig(*config.region_scheduler);
    }
    return Replay::CaptureReplayBoot(session,
                                     world::ResolveWorldSeed(config.seed, 1),
                                     world::WorldCalendar{},
                                     DescribeWorkload(config));
}

Replay::ReplayHeader ServerWorldRunner::CaptureReplayHeader() const {
    if (!m_booted || !m_session || !m_config.world_id.empty() || TickCount() != 0 ||
        (!m_session->GetWeatherSchedule() && !m_continuationOptions.owner_continuation)) {
        throw std::invalid_argument("Replay requires a fresh boot at tick zero");
    }
    auto header = Replay::CaptureReplayHeader(*m_session,
                                              static_cast<std::uint32_t>(m_config.surface_radius),
                                              static_cast<std::uint32_t>(m_config.collision_radius),
                                              DescribeWorkload(m_config));
    // Keep the requested seed text: an empty request records a random boot.
    header.seed_string = m_config.seed;
    return header;
}

ServerWorldRunner::ServerWorldRunner(ServerWorldRunnerConfig config)
    : ServerWorldRunner(std::move(config), world::OwnerContinuationOptions{}) {}

ServerWorldRunner::ServerWorldRunner(ServerWorldRunnerConfig config,
                                     const world::OwnerContinuationOptions& options)
    : m_config(std::move(config))
    , m_continuationOptions(options) {
    if (m_config.session_host || m_config.joins_session)
        m_continuationOptions.owner_continuation = true;
}

ServerWorldRunner::~ServerWorldRunner() {
    Shutdown();
}

bool ServerWorldRunner::Boot() {
    if (!m_config.regional_cadence_workload.Valid()) {
        m_bootError = "Regional cadence anchors require the workload and one of 1, 8, 32, 64";
        return false;
    }
    if (!World::SurfaceRadiiSupported(m_config.surface_radius, m_config.collision_radius)) {
        m_bootError = "Surface and collision radii must be between 0 and 12 chunks";
        return false;
    }
    if (m_config.regional_cadence_workload &&
        (!m_config.world_id.empty() || m_config.avatar_count != 0 || m_config.moving_anchor ||
         m_config.water_smoke || m_config.ecology_roster || m_config.planted_roster ||
         m_continuationOptions.owner_continuation)) {
        m_bootError = "Regional workload requires a fresh standalone smoke world";
        return false;
    }
    if (m_booted) {
        return true;
    }
    if (RefuseSessionConfig())
        return false;
#if defined(LUMINUMBRA_PACKAGED_RUNTIME)
    const auto save_root = luminumbra::core::SystemConfig::DefaultUserSaveRoot();
    if (save_root.empty() && m_config.save_root.empty()) {
        m_bootError = "No absolute user data directory for server worlds.";
        LUMINUMBRA_CORE_ERROR("{}", m_bootError);
        return false;
    }
#endif

    // optional worker-count override (LUMINUMBRA_JOB_WORKERS). The
    // streamed-chunk world_hash is INVARIANT to worker count (hashes are computed
    // after a full streaming quiesce), so this is a pure scheduling knob: the
    // replay gates set it to 1 to keep their runs serial without touching the
    // hash. Unset => one worker per hardware thread (production).
    if (const auto workers = Core::ReadEnvironment("LUMINUMBRA_JOB_WORKERS")) {
        m_jobSystem.startup(static_cast<std::size_t>(std::strtoul(workers->c_str(), nullptr, 10)));
    } else {
        m_jobSystem.startup();
    }

    if (m_continuationOptions.owner_continuation &&
        (m_config.avatar_count < 0 || static_cast<std::size_t>(m_config.avatar_count) >
                                          Systems::PhysicsSystem::kMaxRestoredAvatars)) {
        m_bootError = "Owner continuation avatar roster exceeds its bound.";
        m_jobSystem.shutdown();
        return false;
    }
    // Every refusal from here on releases the partially built session before the
    // worker pool, so a refused runner never exposes a half-built session or keeps
    // workers alive; only a completed boot disarms it.
    struct BootRollback {
        ServerWorldRunner& runner;
        bool armed = true;
        ~BootRollback() {
            if (armed) {
                if (runner.m_config.body_plan) {
                    runner.m_avatars.clear();
                    runner.m_spawnedAvatarCount = 0;
                }
                runner.StopHostSession();
                runner.m_session.reset();
                runner.m_jobSystem.shutdown();
            }
        }
    } boot_rollback{*this};
    if (m_config.body_plan && m_continuationOptions.owner_continuation && !BindExactBodies()) {
        m_bootError = "Invalid exact body plan";
        return false;
    }
    m_session = std::make_unique<world::GameSession>(m_continuationOptions);
    // A saved host world can hold more avatars than the host has. They leave after the load.
    // A joining world takes whatever avatars its checkpoint holds.
    if (m_continuationOptions.owner_continuation && !m_config.joins_session &&
        (!m_config.session_host || m_config.world_id.empty())) {
        m_session->ConfigureOwnerContinuation(m_avatars,
                                              static_cast<std::uint32_t>(m_config.avatar_count),
                                              m_config.moving_anchor,
                                              m_config.water_smoke);
    }
    m_session->SetSimBudgetTelemetryEnabled(m_config.sim_budget);
    m_session->SetJobSystem(&m_jobSystem);
    m_session->SetRootPath(m_config.root_path);
#if defined(LUMINUMBRA_PACKAGED_RUNTIME)
    m_session->SetSaveRootPath(save_root);
#endif
    if (!m_config.save_root.empty())
        m_session->SetSaveRootPath(m_config.save_root);
    try {
        m_session->SetRockFieldSource(
            World::WorldRockFields(World::InstalledRockShapes(m_config.root_path)));
        m_session->SetSceneSolidSource(
            World::WorldSceneSolids(World::InstalledSolidShapes(m_config.root_path)));
        m_session->SetRockKitRequired(true);
        m_propKinds = World::InstalledPropKinds(m_config.root_path);
    } catch (const std::exception& e) {
        m_bootError = std::string("Content pack refused: ") + e.what();
        LUMINUMBRA_CORE_ERROR("ServerWorldRunner: {}", m_bootError);
        return false;
    }
    if (m_config.region_scheduler)
        m_session->SetRegionSchedulerConfig(*m_config.region_scheduler);
    // host==peer: the headless host must run the SAME water-sim resolution the
    // client derives from the same root — sim.water_high_res is baked into
    // the hashed mm grids, so a mismatched host could never agree with its peers.
    // Missing runtime defaults use compiled defaults, independently of the launch directory.
    if (!m_session->RegisterComposedGame(
            m_config.root_path,
            m_config.systems_config_override ? &*m_config.systems_config_override : nullptr,
            m_bootError)) {
        LUMINUMBRA_CORE_ERROR("ServerWorldRunner: {}", m_bootError);
        return false;
    }
    if (!LoadPackages())
        return false;
    m_session->SetParkedBytesLimit(static_cast<std::size_t>(m_config.parked_bytes_limit));
    m_session->SetFiniteHydrologyEnabled(m_config.finite_hydrology);
    if (m_config.regional_cadence_workload && !m_session->SimulationHostIntegrationEnabled()) {
        m_bootError = "Regional workload requires the runtime regional authority profile";
        m_session.reset();
        m_jobSystem.shutdown();
        return false;
    }
    if (m_session->ActiveRegionsEnabled() &&
        m_config.avatar_count > static_cast<int>(Systems::PhysicsSystem::kSimulationOwnerBudget)) {
        m_bootError = "Avatar collider preparation budget exceeded";
        m_session.reset();
        m_jobSystem.shutdown();
        return false;
    }
    if (m_config.weather_schedule && !m_session->SetWeatherSchedule(*m_config.weather_schedule)) {
        m_bootError = "Invalid weather schedule";
        return false;
    }
    if ((m_config.session_host || m_config.joins_session) && !m_session->ActiveRegionsEnabled()) {
        m_bootError = "A joinable session needs active regions";
        return false;
    }
    // A headless host has no client asset manifest; simulation assets alone are
    // validated and every voxel field uses the authoritative CPU generator.

    bool world_ready = false;
    if (m_config.body_plan && !PrepareBodyPlan()) {
        m_bootError = "Invalid body plan or roster";
        return false;
    }
    const bool transient = m_config.body_plan && !m_config.body_plan->durable_world;
    if (m_config.joins_session) {
        // The checkpoint fills this world, so it stays empty and never opens a save.
        m_config.autosave_interval_ticks = 0;
        world_ready =
            m_session->CreateTransientWorld(m_config.world_name, m_config.seed, m_config.preset);
    } else if (transient) {
        m_config.autosave_interval_ticks = 0;
        world_ready = m_session->CreateTransientWorld(
            m_config.world_name,
            m_config.seed,
            m_config.preset,
            m_config.preset_json_override ? &*m_config.preset_json_override : nullptr);
    } else if (!m_config.world_id.empty()) {
        world_ready = m_session->LoadWorld(m_config.world_id);
    } else {
        world_ready = m_session->CreateWorld(
            m_config.world_name,
            m_config.seed,
            m_config.preset,
            m_config.preset_json_override ? &*m_config.preset_json_override : nullptr,
            m_config.preset_use,
            m_config.required_preset_content_hash);
    }
    if (!world_ready) {
        m_bootError = m_session->GetWorldOpenError();
        LUMINUMBRA_CORE_ERROR("ServerWorldRunner: world boot failed (preset='{}', world_id='{}')",
                              m_config.preset,
                              m_config.world_id);
        m_session.reset();
        m_jobSystem.shutdown();
        return false;
    }

    if (!PrepareSession())
        return false;
    if (m_config.joins_session) {
        m_session->GetWorldSystem()->debug_set_streaming_radius_cap(
            m_config.test_streaming_radius_cap);
        boot_rollback.armed = false;
        return true;
    }

    // Contract: LoadWorldState BEFORE generation. Saved chunks are adopted
    // into the streaming map first, so the spawn-anchor generation below only
    // fills gaps and can never clobber authoritative saved voxel data. A
    // fresh world is a clean miss here.
    if (!transient && m_config.world_id.empty() && !m_session->LoadWorldState()) {
        m_bootError = m_session->GetWorldOpenError();
        LUMINUMBRA_CORE_ERROR("ServerWorldRunner: world open refused: {}", m_bootError);
        m_session.reset();
        m_jobSystem.shutdown();
        return false;
    }

    auto* world_system = m_session->GetWorldSystem();
    auto* physics_system = m_session->GetPhysicsSystem();
    if (!world_system || !physics_system) {
        LUMINUMBRA_CORE_ERROR("ServerWorldRunner: world systems missing after boot");
        m_session.reset();
        m_jobSystem.shutdown();
        return false;
    }

    world_system->debug_set_streaming_radius_cap(m_config.test_streaming_radius_cap);

    // a session booted FROM A SAVE must not advance water anywhere in Boot —
    // the restored mid-flow state (depths, sleep flags, counters, persisted sim-window
    // cursor) is authoritative, and the water network flows perpetually, so any boot
    // stepping advances the loaded session past the original's saved state and the
    // water sub-hash can never round-trip. Pause BEFORE the first streaming call
    // (EnsureSurfaceReadyNear runs the water update too); unpause at the end of Boot.
    // Empty initial snapshots are fresh; nonresident durable records are restored.
    const auto* continuation = m_session->RestoredOwnerContinuation();
    const bool water_loaded_from_save = continuation || m_session->RestoredWorldSnapshot() ||
                                        m_session->GetLastLoadedChunkCount() > 0;
    if (water_loaded_from_save) {
        world_system->SetWaterBootPaused(true);
    }

    // Spawn-anchor streaming: synchronous surface horizon with collision
    // ready so the physics system can query terrain from tick 1. Meshing
    // stays on because the supported server profile keeps meshes resident.
    const Vec3 spawn_anchor = m_session->GetMetadata().spawnPoint;
    m_ownerOrigin = continuation ? continuation->origin : spawn_anchor;
    m_ownerAnchor = continuation ? continuation->anchor : spawn_anchor;
    m_ownerStreamTick = continuation ? continuation->stream_tick : 0;
    // A continuation already restored its terrain and owners at a counted
    // boundary. Boot-time streaming would allocate colliders ahead of the next
    // tick and change both authority flags and the subsequent BodyID sequence.
    const bool horizon_ready =
        continuation ||
        world_system->EnsureSurfaceReadyNear(
            spawn_anchor, physics_system, m_config.surface_radius, m_config.collision_radius);
    if (!horizon_ready) {
        LUMINUMBRA_CORE_ERROR(
            "ServerWorldRunner: spawn-anchor surface horizon failed to become ready");
        m_session.reset();
        m_jobSystem.shutdown();
        return false;
    }

    LUMINUMBRA_CORE_INFO("ServerWorldRunner: booted world '{}' (id {}, preset {}, seed {}) - spawn "
                         "anchor ({}, {}, {}), {} chunks loaded from save",
                         m_session->GetMetadata().name,
                         m_session->GetMetadata().worldId,
                         m_config.preset,
                         m_session->GetMetadata().seed,
                         spawn_anchor.x,
                         spawn_anchor.y,
                         spawn_anchor.z,
                         m_session->GetLastLoadedChunkCount());

    //  spawn the deterministic player avatars. Each avatar's
    // XZ is the world spawn plus a pure phyllotaxis offset (player_id-indexed);
    // Y is terrain-clamped. Avatar positions become the multi-anchor streaming
    // vector in RunFixedTicks and fold into the `entities` sub-hash. avatar_count
    // == 0 leaves m_avatars empty -> the zero-avatar single-anchor / empty-entity lane.
    m_avatars.clear();
    m_spawnedAvatarCount = 0;
    if (continuation) {
        m_avatars.reserve(continuation->avatars.size());
        for (const auto& owner : continuation->avatars) {
            m_avatars.push_back(owner.avatar);
        }
        if (m_config.session_host)
            SyncSessionOwners();
        if (m_config.body_plan && !ResumeBodies()) {
            LUMINUMBRA_CORE_ERROR("ServerWorldRunner: {}", m_bootError);
            return false;
        }
    } else {
        physics_system->clear_avatar_characters();
    }
    if (!continuation && m_config.avatar_count > 0) {
        m_avatars.reserve(std::min(static_cast<std::size_t>(m_config.avatar_count),
                                   Systems::PhysicsSystem::kSimulationOwnerBudget));
        for (int i = 0; i < m_config.avatar_count; ++i) {
            const Vec3 offset =
                World::DeterministicAvatarSpawnOffset(static_cast<std::uint32_t>(i));
            float ax = spawn_anchor.x + offset.x;
            float az = spawn_anchor.z + offset.z;
            if (const auto clear = World::GroundClearOfRocks(
                    *world_system, Vec3(ax, world_system->GetTerrainHeightAt(ax, az), az))) {
                ax = clear->x;
                az = clear->z;
            }
            // Spawn a touch above the terrain so the physics character
            // settles down onto the ground deterministically on the first ticks.
            const float ay = world_system->GetTerrainHeightAt(ax, az) + 1.5f;
            World::PlayerAvatar avatar;
            avatar.player_id = static_cast<std::uint32_t>(i);
            avatar.position = Vec3(ax, ay, az);
            // Deterministic initial facing fanned around the circle (pure id fn).
            avatar.facing = static_cast<float>(i) * 2.39996323f;
            // Publish the roster only after its corresponding controller exists.
            if (m_config.body_plan) {
                if (!SpawnBody(avatar))
                    return false;
            } else {
                const auto character = physics_system->create_avatar_character(avatar.position);
                if (character == Systems::PhysicsSystem::kInvalidAvatar) {
                    m_bootError = "Avatar collider preparation budget exceeded";
                    m_avatars.clear();
                    m_session.reset();
                    m_jobSystem.shutdown();
                    return false;
                }
            }
            m_avatars.push_back(avatar);
            ++m_spawnedAvatarCount;
        }
        LUMINUMBRA_CORE_INFO("ServerWorldRunner: spawned {} deterministic player avatar(s) ({}).",
                             m_avatars.size(),
                             m_config.body_plan ? "body owners" : "+physics characters");

        // The spawn horizon is already fully ready. For avatars outside that
        // collision neighbourhood, synchronously warm only a compact local
        // collision horizon; the regular multi-anchor streamer expands the
        // visual AOI over subsequent fixed ticks.
        const int avatar_collision_radius = std::max(0, m_config.collision_radius);
        const int avatar_surface_radius =
            std::max(avatar_collision_radius,
                     std::min(m_config.surface_radius, std::max(avatar_collision_radius, 1)));
        std::vector<Vec3> warmed_collision_anchors;
        warmed_collision_anchors.reserve(m_avatars.size() + 1u);
        warmed_collision_anchors.push_back(spawn_anchor);
        std::size_t warmed_avatar_horizons = 0;
        for (const World::PlayerAvatar& avatar : m_avatars) {
            bool covered = false;
            for (const Vec3& warmed_anchor : warmed_collision_anchors) {
                if (HorizontalChunkHorizonCovers(
                        warmed_anchor, avatar.position, avatar_collision_radius)) {
                    covered = true;
                    break;
                }
            }
            if (covered) {
                continue;
            }

            const bool avatar_ready = world_system->EnsureSurfaceReadyNear(
                avatar.position, physics_system, avatar_surface_radius, avatar_collision_radius);
            if (!avatar_ready) {
                LUMINUMBRA_CORE_ERROR("ServerWorldRunner: avatar collision horizon failed to "
                                      "become ready for player {}",
                                      avatar.player_id);
                m_session.reset();
                m_jobSystem.shutdown();
                return false;
            }
            warmed_collision_anchors.push_back(avatar.position);
            ++warmed_avatar_horizons;
        }
        if (warmed_avatar_horizons > 0u) {
            LUMINUMBRA_CORE_INFO("ServerWorldRunner: warmed {} additional avatar collision "
                                 "horizon(s) (surface_radius={}, collision_radius={}).",
                                 warmed_avatar_horizons,
                                 avatar_surface_radius,
                                 avatar_collision_radius);
        }
    }

    // gate-populated-world-replay: spawn the deterministic KINEMATIC
    // creature roster into the SAME registry GameSession::TickSimulation ticks, so
    // the hardened ecology stack runs LIVE in the headless binary. Opt-in
    // (ecology_roster); default false leaves the roster empty -> the ecology
    // sub-hash is empty/neutral and the composite world_hash differs from pre-fold
    // only by the appended `|ecology:` suffix (additivity guard). The roster is
    // spawned AFTER the surface horizon is ready (anchor Y resolved), though the
    // kinematic lane never queries terrain.
    // Only region-owned creatures enter the snapshot. Admit them in spawn order before
    // the first tick and leave the restored roster (including any deaths) authoritative.
    const auto* policy = m_session->GetDistantPolicy();
    const bool regional_snapshot = m_session->ActiveRegionsEnabled() && m_config.heavy_snapshot;
    // Founders put region-owned creatures in every world, so the roster beside them
    // needs identities too. They do not change where an unattended host simulates.
    const bool regional_roster =
        m_session->ActiveRegionsEnabled() &&
        (m_config.heavy_snapshot || (policy && policy->Founders().has_value()));
    if (m_config.ecology_roster && (!regional_roster || m_config.world_id.empty())) {
        if (!SpawnEcologyRoster(*m_session, spawn_anchor, regional_roster)) {
            m_bootError = "Regional creature roster admission refused";
            LUMINUMBRA_CORE_ERROR("ServerWorldRunner: {}", m_bootError);
            return false;
        }
        LUMINUMBRA_CORE_INFO(
            "ServerWorldRunner: spawned deterministic ecology roster ({} creatures, kinematic).",
            CreatureCount());
    }

    //  opt-in plant roster so the smoke exercises the plant sub-hash + growth +
    // persistence end-to-end (empty otherwise -> plant_hash neutral). Pure fn of (seed, preset).
    // LoadWorld already restored the plants and their shared identity allocator.
    if (m_config.planted_roster && (!m_config.heavy_snapshot || m_config.world_id.empty())) {
        SpawnPlantRoster(*m_session, spawn_anchor);
        LUMINUMBRA_CORE_INFO("ServerWorldRunner: spawned deterministic plant roster (6 plants).");
    }

    if (m_config.regional_cadence_workload) {
        m_regionalWorkload.emplace(spawn_anchor, m_config.regional_cadence_workload.anchors);
        namespace F = luminumbra::foliage;
        F::SpeciesTemplate species;
        species.id = "regional_smoke_crop";
        species.perennial = true;
        species.lifespan_ticks = 900;
        species.gene_lo.fill(0.3f);
        species.gene_hi.fill(0.7f);
        auto rng = luminumbra::core::DeterministicRng::seeded(F::kPlantSeedOffset, 9001u, 7u);
        m_regionalWorkload->Populate(
            m_session->GetRegistry(), [&](entt::registry& registry, const Vec3& position) {
                const auto entity = F::MakePlantFromSpecies(registry, position, species, rng, 0);
                if (entity != entt::null) {
                    // Keep the explicit roster finite for long captures.
                    registry.remove<Components::CropLifecycleComponent>(entity);
                    registry.emplace<Components::MortalComponent>(entity);
                    registry.emplace<Components::FlowingWaterSourceComponent>(entity);
                }
                return entity;
            });
    }

    // One shared bounded residency/water boot for runner and ordinary clients.
    // Use the admitted avatar roster or the workload's explicit simulation anchors.
    std::vector<Vec3> boot_anchors;
    boot_anchors.reserve(m_avatars.size());
    for (const World::PlayerAvatar& avatar : m_avatars) {
        boot_anchors.push_back(avatar.position);
    }
    world::GameSession::BootSettleStats settle_stats;
    if (m_regionalWorkload) {
        const auto anchors = m_regionalWorkload->Anchors();
        boot_anchors.assign(anchors.begin(), anchors.end());
    }
    // Heavy needs the same nonempty water footprint on both sides of the snapshot.
    // An explicitly empty live list would suppress the loaded spawn projection.
    if (regional_snapshot && boot_anchors.empty()) {
        boot_anchors.push_back(spawn_anchor);
    }
    bool smoke_anchor_resolved = false;
    if (boot_anchors.empty() && m_session->ActiveRegionsEnabled()) {
        // Resolve and publish the smoke anchor (or the explicit empty live list) before
        // settling so the loaded-boot projection observes the first counted tick's participants.
        if (!m_session->SimulationHostIntegrationEnabled()) {
            m_session->SetReplicatedSimulationAnchors({});
        } else if (!m_config.simulation_smoke) {
            // An empty publication is always admitted.
            m_session->SetHostSimulationAnchors({});
        } else {
            m_simulationSmokeAnchor = m_session->DefaultSimulationSmokeAnchor();
            smoke_anchor_resolved = true;
            if (m_simulationSmokeAnchor &&
                !m_session->SetHostSimulationAnchors({&*m_simulationSmokeAnchor, 1})) {
                m_bootError = "Simulation anchors refused";
                return false;
            }
        }
    }
    if (!m_session->SettleInitialSimulation(boot_anchors, settle_stats)) {
        m_bootError = "Initial simulation preparation failed";
        m_session.reset();
        m_jobSystem.shutdown();
        return false;
    }
    m_boot_settle = {.water_chunks = settle_stats.water_chunks,
                     .awake = settle_stats.awake,
                     .uninited = settle_stats.uninited,
                     .iterations = settle_stats.iterations,
                     .water_settle_skipped = settle_stats.water_settle_skipped};

    // live ticks resume the loaded water state exactly where the save left it.
    if (water_loaded_from_save) {
        world_system->SetWaterBootPaused(false);
    }

    // Boot settles water outside the counted ticks. Publish its ownership before any initial
    // checkpoint or save; hash reads themselves only observe this completed boundary.
    world_system->sync_water_authority();
    if (m_continuationOptions.owner_continuation) {
        m_streamingAnchors.reserve(Systems::PhysicsSystem::kMaxRestoredAvatars);
        std::vector<Vec3> simulation_anchors;
        simulation_anchors.reserve(Systems::PhysicsSystem::kMaxRestoredAvatars);
        m_session->SetReplicatedSimulationAnchors(std::move(simulation_anchors));
        m_session->ConfigureOwnerContinuation(
            m_avatars,
            m_config.session_host ? static_cast<std::uint32_t>(m_avatars.size())
                                  : static_cast<std::uint32_t>(m_config.avatar_count),
            m_config.moving_anchor,
            m_config.water_smoke);
        if (!m_avatars.empty()) {
            m_ownerAnchor = m_avatars.front().position;
        }
        if (!continuation && m_config.water_smoke) {
            m_ownerOrigin = FindWetAnchor(*world_system, spawn_anchor);
        }
        m_session->SetOwnerContinuationAnchor(m_ownerOrigin, m_ownerAnchor, m_ownerStreamTick);
    }
    if (m_session->SimulationHostIntegrationEnabled() &&
        (m_regionalWorkload || regional_snapshot)) {
        if (!m_session->SetHostSimulationAnchors(boot_anchors)) {
            m_bootError = "Regional simulation anchors refused";
            return false;
        }
    } else if (m_session->SimulationHostIntegrationEnabled()) {
        std::array<Vec3, Systems::PhysicsSystem::kSimulationOwnerBudget> anchors{};
        std::size_t count = 0;
        for (const auto& avatar : m_avatars) {
            anchors[count++] = avatar.position;
        }
        if (count == 0 && m_config.simulation_smoke) {
            if (!smoke_anchor_resolved) {
                m_simulationSmokeAnchor = m_session->DefaultSimulationSmokeAnchor();
            }
            if (m_simulationSmokeAnchor) {
                anchors[count++] = *m_simulationSmokeAnchor;
            }
            // A dry preset is refused by the counted run, after the smoke cleanup
            // guard owns the new world directory.
        }
        if (!m_session->SetHostSimulationAnchors({anchors.data(), count})) {
            m_bootError = "Simulation anchors refused";
            return false;
        }
    }
    if (m_config.session_host && !OpenHostSession())
        return false;
    boot_rollback.armed = false;
    m_booted = true;
    return true;
}

bool ServerWorldRunner::PrepareBodyPlan() {
    if (!m_config.body_plan)
        return false;
    auto& plan = *m_config.body_plan;
    const auto& spawn = plan.spawn;
    // A session can start, and continue, without anybody in it.
    const int fewest = m_config.session_host || m_config.joins_session ? 0 : 1;
    if (m_config.avatar_count < fewest ||
        plan.owners.size() != static_cast<std::size_t>(m_config.avatar_count) ||
        plan.owners.size() > Systems::PhysicsSystem::kSimulationOwnerBudget ||
        (!plan.durable_world &&
         (!m_config.world_id.empty() || m_continuationOptions.owner_continuation ||
          m_continuationOptions.body_plan)) ||
        !spawn.profile || !spawn.join_epoch.value_or(0) || !spawn.policy_epoch ||
        (plan.biped && plan.biped->profile != spawn.profile)) {
        return false;
    }
    std::ranges::sort(plan.owners, {}, &ServerAvatarOwner::player_id);
    std::set<std::uint32_t> clients;
    std::set<std::uint64_t> avatars;
    for (std::size_t i = 0; i < plan.owners.size(); ++i) {
        const auto& owner = plan.owners[i];
        if (owner.player_id != i || owner.key.kind != body::BodyKind::Avatar ||
            !clients.insert(owner.client_id).second || !avatars.insert(owner.key.id).second)
            return false;
    }

    m_bodyIdentity = BodyIdentityFor(
        plan, m_session->EffectiveIdentityValues().EffectiveAuthorityRulesRevision());
    return !Net::EncodeBodyHello(m_bodyIdentity).empty();
}

// The session needs the saved group before it opens the world. Player K owns the
// body key at index K, whatever order the plan listed its owners in.
bool ServerWorldRunner::BindExactBodies() {
    if (!m_config.body_plan)
        return false;
    auto& plan = *m_config.body_plan;
    if (!plan.durable_world || !plan.biped || m_continuationOptions.body_plan ||
        !plan.spawn.geometry.empty())
        return false;
    std::ranges::sort(plan.owners, {}, &ServerAvatarOwner::player_id);
    auto exact = std::make_shared<body::ContinuationPlan>();
    exact->profile = plan.spawn.profile;
    exact->item_digest = plan.spawn.item_digest;
    exact->module_digest = plan.spawn.module_digest;
    exact->policy_epoch = plan.spawn.policy_epoch;
    exact->motion = plan.spawn.motion;
    exact->standing = plan.spawn.standing;
    exact->host_checks_scene = true;
    exact->takes_saved_avatars = m_config.session_host.has_value();
    for (const auto& owner : plan.owners)
        exact->avatars.push_back(owner.key);
    m_continuationOptions.body_plan = std::move(exact);
    return true;
}

bool ServerWorldRunner::ResumeBodies() {
    if (!m_config.body_plan)
        return false;
    const auto& plan = *m_config.body_plan;
    if (m_avatars.size() != plan.owners.size() ||
        m_session->BodyRoster().size() != plan.owners.size()) {
        m_bootError = "The save holds another body roster";
        return false;
    }
    for (const auto& owner : plan.owners) {
        if (!m_session->ComposeBiped(owner.key, plan.biped)) {
            m_bootError = "Body modules refused their saved state";
            return false;
        }
    }
    std::string error;
    if (!m_session->CheckRestoredBodies(error)) {
        m_bootError = "Saved body refused: " + error;
        return false;
    }
    return true;
}

bool ServerWorldRunner::SpawnBody(const World::PlayerAvatar& avatar) {
    if (!m_config.body_plan)
        return false;
    const auto& plan = *m_config.body_plan;
    auto spawn = plan.spawn;
    const auto key = plan.owners[avatar.player_id].key;
    spawn.player = key;
    // AdmitSpawn takes the saved standing eye. The server starts with feet.
    Vec3 eye = avatar.position;
    eye.y += 1.8f * 0.95f;
    body::RestoredBodies initial;
    std::string error;
    const bool admitted =
        plan.biped
            ? m_session->AdmitBodySpawn(std::move(spawn), eye, initial, error)
            : body::AdmitSpawn(spawn, eye, m_session->GetSimulationTickCount(), initial, error);
    if (!admitted) {
        m_bootError = "Body spawn refused: " + error;
        return false;
    }
    if (!m_session->AddBodyParticipant(std::move(initial.roster.entries().front()))) {
        m_bootError = "Duplicate body owner";
        return false;
    }
    if (plan.biped && !m_session->ComposeBiped(key, plan.biped)) {
        m_bootError = "Body modules refused their spawn state";
        return false;
    }
    return true;
}

const ServerAvatarOwner* ServerWorldRunner::ClientOwner(std::uint32_t client_id) const {
    if (!m_config.body_plan)
        return nullptr;
    const auto& owners = m_config.body_plan->owners;
    const auto it = std::ranges::find(owners, client_id, &ServerAvatarOwner::client_id);
    return it == owners.end() ? nullptr : &*it;
}

bool ServerWorldRunner::AttachClient(std::uint32_t client_id, Net::ILockstepTransport* transport) {
    if (!m_booted || !transport)
        return false;
    if (!m_config.body_plan) {
        m_replication.AddClient(client_id, transport);
        return true;
    }
    const auto* gate = dynamic_cast<Net::AdmittedReplicationTransport*>(transport);
    const auto* owner = ClientOwner(client_id);
    if (!gate || !gate->admission().body_ready() ||
        gate->admission().body_identity() != m_bodyIdentity || !owner ||
        m_replication.BodyInbox(client_id))
        return false;
    const auto* entry = m_session->BodyRoster().Find(owner->key);
    if (!entry)
        return false;
    const auto& state = entry->ledger.state();
    // Setup uses the existing intent codec for the first legal tick and address.
    body::BodyIntentV1 first;
    first.key = state.key;
    first.session_epoch = state.session_epoch;
    first.control_epoch = state.control_epoch;
    first.tick = entry->ledger.next_tick();
    first.command_sequence = state.ledger.last_command_sequence + 1;
    std::vector<std::uint8_t> address;
    if (!body::EncodeIntent(first, address).ok())
        return false;
    m_replication.AddClient(client_id, transport);
    if (!m_replication.AddBodyClient(
            client_id,
            {state, entry->ledger.verb_support(), gate->admission().body_command_lead()}) ||
        m_replication.SendBodyControl(
            client_id, Net::BodyControlKind::Setup, InterestKey(owner->player_id), address) !=
            Net::ReplicationServer::BodySend::Sent) {
        m_replication.RemoveClient(client_id);
        return false;
    }
    return true;
}

bool ServerMovementSender::Setup(Net::ReplicationClient& client) {
    for (const auto& control : client.TakeBodyControls()) {
        if (control.kind != Net::BodyControlKind::Setup)
            continue;
        body::BodyIntentV1 first;
        if (!body::DecodeIntent(control.payload, first).ok() ||
            first.control_epoch != control.control_epoch ||
            first.key.kind != body::BodyKind::Avatar)
            return false;
        m_first = std::move(first);
        m_control = {control.net_id, control.generation};
        m_sent = 0;
    }
    return true;
}

bool ServerMovementSender::SendTick(Net::ReplicationClient& client,
                                    const Net::UsercmdMsg& move,
                                    std::uint64_t tick) {
    if (!m_first)
        return false;
    auto command = *m_first;
    const auto offset = tick - 1;
    if (offset >= UINT32_MAX - command.command_sequence || offset > UINT64_MAX - command.tick)
        return false;
    command.tick += offset;
    command.command_sequence += static_cast<std::uint32_t>(offset);
    command.axes[static_cast<std::size_t>(body::BodyAxis::Strafe)] = move.move_x;
    command.axes[static_cast<std::size_t>(body::BodyAxis::Forward)] = move.move_z;
    command.pace = UINT16_MAX;
    if (!client.SendBodyCommand(command, client.body_replication().state_seq()))
        return false;
    m_sent = tick;
    return true;
}

bool ServerMovementSender::Send(Net::ReplicationClient& client,
                                const Net::UsercmdMsg& move,
                                std::uint8_t lead) {
    if (!client.body_enabled()) {
        client.SendUsercmd(move);
        return true;
    }
    if (!Setup(client))
        return false;
    if (!m_first)
        return true; // Wait for reliable setup without sending legacy input.
    if (!move.tick)
        return false;
    // A tick that was already sent is sealed. A refused host tick asks for it again.
    const auto last = move.tick + std::max<std::uint64_t>(lead, 1) - 1;
    for (auto tick = std::max<std::uint64_t>(move.tick, m_sent + 1); tick <= last; ++tick) {
        if (!SendTick(client, move, tick))
            return false;
    }
    return true;
}

std::optional<float> ServerMovementSender::ControlledX(const Net::ReplicationClient& client) const {
    if (client.body_enabled()) {
        for (const auto& record : client.body_replication().records()) {
            if (record.net_id == m_control.net_id && record.generation == m_control.generation)
                return Net::ReplDequantPos(record.px_mm);
        }
    } else if (client.has_snapshot()) {
        for (const auto& entity : client.snapshot().entities) {
            if (entity.entity_id == client.player_id())
                return Net::ReplDequantPos(entity.px_mm);
        }
    }
    return std::nullopt;
}

bool ServerWorldRunner::SetAvatarMove(std::uint32_t client_id) {
    if (!m_booted)
        return false;
    if (!m_config.body_plan) {
        if (const auto* got = m_replication.LatestUsercmd(client_id)) {
            SetAvatarMove(got->player_id,
                          static_cast<float>(got->move_x) / 32767.0f,
                          static_cast<float>(got->move_z) / 32767.0f);
        }
        return true;
    }
    const auto* owner = ClientOwner(client_id);
    const auto* inbox = m_replication.BodyInbox(client_id);
    auto* entry = owner ? m_session->BodyRoster().Find(owner->key) : nullptr;
    if (!entry || !inbox)
        return false;
    const auto& incoming = inbox->ledger();
    const auto& current = entry->ledger.state();
    const auto& address = incoming.state();
    if (current.key != address.key || current.tick != address.tick ||
        current.session_epoch != address.session_epoch ||
        current.control_epoch != address.control_epoch)
        return false;
    // Copy the bounded cursor (including late edges) and every due or future
    // command. The inbox retains its diagnostic history. Only StepBodies resolves.
    auto input = current;
    input.ledger = address.ledger;
    body::IntentLedger staged(std::move(input), incoming.verb_support());
    for (const auto& [tick, command] : incoming.pending_commands()) {
        if (staged.Admit(command).status != body::AdmitStatus::Accepted)
            return false;
    }
    const auto links = m_session->BodyCommandLinks();
    staged.RefuseInvalid([&](const body::BodyEdge& edge) { return links.Valid(*entry, edge); },
                         staged.next_tick());
    entry->ledger = std::move(staged);
    return true;
}

void ServerWorldRunner::StopAvatarMove(std::uint32_t client_id) {
    if (!m_config.body_plan) {
        SetAvatarMove(client_id, 0.0f, 0.0f);
        return;
    }
    const auto* owner = ClientOwner(client_id);
    if (!m_booted || !owner || !m_replication.BodyInbox(client_id))
        return;
    m_replication.RemoveClient(client_id);
    if (auto* entry = m_session->BodyRoster().Find(owner->key)) {
        if (const auto& profile = m_config.body_plan->spawn.profile)
            (void)body::ResetBodyInput(*entry, *profile, 0);
    }
}

bool ServerWorldRunner::AttachNpc(entt::entity entity, body::BodyKey key) {
    if (!m_booted || !m_config.body_plan || key.kind != body::BodyKind::Creature ||
        m_session->BodyRoster().size() >= Systems::PhysicsSystem::kSimulationOwnerBudget)
        return false;
    auto& registry = m_session->GetRegistry();
    if (!registry.valid(entity) ||
        !registry.all_of<Components::TransformComponent, Components::ReplicatedComponent>(entity) ||
        registry.any_of<Components::CreatureComponent,
                        luminumbra::ai::BodyWishSource,
                        InstinctBodyInput>(entity))
        return false;
    const auto& spawn = m_config.body_plan->spawn;
    body::BodyState state;
    state.key = key;
    state.tick = m_session->GetSimulationTickCount();
    state.control_epoch = 1;
    state.session_epoch = spawn.join_epoch.value_or(0);
    state.stamina = 10000;
    const auto feet = registry.get<Components::TransformComponent>(entity).position;
    for (int i = 0; i < 3; ++i) {
        if (!body::MetresToMm(feet[i], INT32_MAX, state.position_mm[static_cast<std::size_t>(i)]))
            return false;
    }
    // An idle ground slice is all zero; a later tick must never lack one.
    if (const auto* ground = spawn.profile->find("ground.actions"))
        state.modules.push_back(
            {ground->module, ground->state_schema, std::vector<std::uint8_t>(ground->state_bytes)});
    if (!body::WriteBiped(*spawn.profile, {}, state))
        return false;
    body::BodyEntry entry(state, spawn.standing);
    entry.ledger = body::IntentLedger(state, spawn.profile->verbs);
    entry.profile = spawn.motion;
    if (!m_session->AddBodyParticipant(std::move(entry), entity))
        return false;
    if (m_config.body_plan->biped && !m_session->ComposeBiped(key, m_config.body_plan->biped)) {
        (void)m_session->RemoveBodyParticipant(key);
        return false;
    }
    // Replicate's GOAP actor has no CreatureComponent. Its wish comes from
    // the previous action plan, outside the ecology producer in GameSession.
    auto& source =
        registry.emplace<InstinctBodyInput>(entity, luminumbra::ai::BodyWishSource(key)).source;
    source.profile = spawn.profile;
    source.base = luminumbra::ai::WishBase::Instinct;
    return true;
}

bool ServerWorldRunner::SetNpcMove(entt::entity entity, std::size_t legacy_slot, glm::vec2 wish) {
    if (!m_booted)
        return false;
    if (!m_config.body_plan) {
        m_session->GetPhysicsSystem()->set_avatar_wish_velocity(legacy_slot, wish);
        return true;
    }
    auto& registry = m_session->GetRegistry();
    auto* input = registry.try_get<InstinctBodyInput>(entity);
    auto* source = input ? &input->source : nullptr;
    auto* entry = source ? m_session->BodyRoster().Find(source->key) : nullptr;
    return entry && luminumbra::ai::SubmitBodyWish(*source, wish.x, wish.y, false, nullptr, *entry);
}

namespace {
double ElapsedMs(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
        .count();
}
} // namespace

bool ServerWorldRunner::CommitBodies(std::uint64_t tick, ServerTickTiming& timing) {
    if (!m_config.body_plan)
        return false;
    // A session without players has no body to step.
    if (m_config.body_plan->owners.empty()) {
        m_ownerAnchorVisits = 0;
        return m_session->BodyRoster().size() == 0;
    }
    const auto& step = m_session->LastBodyStep();
    if (step.tick != tick || step.status != body::StepStatus::Published ||
        step.published.size() != m_session->BodyRoster().size())
        return false;
    m_ownerAnchorVisits = 0;
    for (const auto& owner : m_config.body_plan->owners) {
        const auto avatar =
            std::ranges::find(m_avatars, owner.player_id, &World::PlayerAvatar::player_id);
        if (avatar == m_avatars.end())
            return false;
        const auto* entry = m_session->BodyRoster().Find(owner.key);
        if (!entry)
            return false;
        *avatar = World::ProjectBodyAvatar(owner.player_id, entry->ledger.state());
        ++m_ownerAnchorVisits;
        if (!m_replication.BodyInbox(owner.client_id))
            continue;
        const auto replication_start = std::chrono::steady_clock::now();
        const auto& ledger = entry->ledger;
        body::ResolvedTick committed;
        committed.tick = tick;
        committed.next = ledger.state();
        committed.resync_requested = ledger.resync_requested();
        for (const auto& receipt : ledger.history()) {
            if (receipt.tick == tick)
                committed.receipts.push_back(receipt);
        }
        if (!m_replication.CommitBodyTick(owner.client_id, std::move(committed)))
            return false;
        timing.replication_ms += ElapsedMs(replication_start);
    }
    return true;
}

bool ServerWorldRunner::BroadcastBodies() {
    if (!m_booted || !m_config.body_plan)
        return false;
    if (m_config.body_plan->owners.empty())
        return m_session->BodyRoster().size() == 0;
    const auto& step = m_session->LastBodyStep();
    if (step.status != body::StepStatus::Published || step.tick <= m_snapshotTick ||
        step.tick != m_session->GetSimulationTickCount())
        return false;
    const auto& registry = m_session->GetRegistry();
    std::vector<Net::BodyInterestCandidate> candidates;
    std::set<std::uint32_t> owned_entities;
    for (const auto& publication : step.published) {
        const auto& state = publication.state;
        std::uint32_t id = 0;
        if (state.key.kind == body::BodyKind::Avatar) {
            const auto& owners = m_config.body_plan->owners;
            const auto owner = std::ranges::find(owners, state.key, &ServerAvatarOwner::key);
            if (owner == owners.end())
                return false;
            id = owner->player_id;
        } else {
            const auto participants = m_session->BodyParticipants();
            const auto participant = std::ranges::find(
                participants, state.key, &world::GameSession::BodyParticipant::key);
            if (participant == participants.end())
                return false;
            const auto* rep =
                registry.try_get<Components::ReplicatedComponent>(participant->entity);
            if (!rep || !owned_entities.insert(rep->network_id).second)
                return false;
            id = rep->network_id;
        }
        const auto& mm = publication.anchor_mm;
        if (!std::ranges::all_of(mm, [](auto value) { return std::in_range<std::int32_t>(value); }))
            return false;
        Net::BodyRemotePose pose;
        pose.session_epoch = state.session_epoch;
        pose.control_epoch = state.control_epoch;
        pose.profile_epoch = m_bodyIdentity.policy_epoch;
        pose.velocity_mm_s = state.velocity_mm_s;
        pose.yaw = state.yaw;
        pose.pitch = state.pitch;
        pose.posture = state.posture;
        pose.medium = state.medium;
        pose.gait = state.gait;
        pose.gait_phase = state.gait_phase;
        pose.action_id = state.action_id;
        pose.action_start_tick = state.action_start_tick;
        candidates.push_back({InterestKey(id),
                              0,
                              static_cast<std::int32_t>(mm[0]),
                              static_cast<std::int32_t>(mm[1]),
                              static_cast<std::int32_t>(mm[2]),
                              Net::EncodeBodyPose(pose)});
    }
    // Registry-only objects still enter and leave interest with their owner.
    for (const auto& entity : World::BuildEntityReplStates(registry)) {
        if (owned_entities.contains(entity.entity_id))
            continue;
        Net::BodyRemotePose pose;
        pose.item = entity.type_id;
        candidates.push_back({InterestKey(entity.entity_id),
                              0,
                              entity.px_mm,
                              entity.py_mm,
                              entity.pz_mm,
                              Net::EncodeBodyPose(pose)});
    }
    std::ranges::sort(candidates, {}, &Net::BodyInterestCandidate::key);
    std::uint64_t previous = 0;
    for (const auto& candidate : candidates) {
        if (candidate.key == previous || candidate.payload.empty())
            return false;
        previous = candidate.key;
    }
    // Each independently controlled root has a singleton correction group.
    // Terrain, supports and fields are all frozen at the same fixed tick.
    for (const auto& owner : m_config.body_plan->owners) {
        if (!m_replication.BodyInbox(owner.client_id))
            continue;
        const auto* entry = m_session->BodyRoster().Find(owner.key);
        body::BodyRegistry group;
        if (!entry || !group.Add(*entry))
            return false;
        const auto bytes = Net::EncodeBodyCorrection(
            group, m_bodyIdentity.policy_epoch, {step.tick, step.tick, step.tick});
        if (bytes.empty())
            return false;
        // These frames are unreliable. A peer that just left or has a full queue
        // loses this one; it must not stop the host for everyone else.
        using BodySend = Net::ReplicationServer::BodySend;
        const auto sent = m_replication.SendBodyState(owner.client_id, bytes, step.tick);
        if (sent != BodySend::Sent && sent != BodySend::TransportBusy)
            return false;
    }
    m_snapshotTick = step.tick;
    const auto stats = m_replication.BroadcastBodySnapshots(step.tick, candidates, 48000);
    return stats.refused == 0;
}

void ServerWorldRunner::SetAvatarMove(std::uint32_t player_id, float move_x, float move_z) {
    if (!m_session)
        return;
    if (HostsSession()) {
        MoveSessionPlayer(player_id, move_x, move_z);
        return;
    }
    if (m_config.body_plan)
        return;
    auto* physics = m_session->GetPhysicsSystem();
    if (!physics)
        return;
    // Normalized input -> wish velocity. A gentle walk speed (zen game, not a sprinter).
    constexpr float kWalkSpeedMs = 4.0f;
    physics->set_avatar_wish_velocity(static_cast<std::size_t>(player_id),
                                      glm::vec2(move_x, move_z) * kWalkSpeedMs);
}

Commands::Result ServerWorldRunner::SubmitCommand(std::string_view line,
                                                  Commands::Permission permission,
                                                  Commands::EntryPoint entry) {
    if (!m_booted || !m_session) {
        return {Commands::Status::Unavailable, "Server world is not booted"};
    }
    if (m_config.joins_session)
        return {Commands::Status::Denied, "Only the host of a session can run commands"};
    if (HostsSession())
        return SubmitSessionCommand(line, permission, entry);
    return m_session->SubmitCommand(line, {entry, Commands::Authority::Authoritative, permission});
}

// Const reads of counters the tick already produced.
ServerStageWork ServerWorldRunner::MeasureStageWork(std::uint64_t tick) const {
    ServerStageWork work{};
    const auto set = [&work](ServerStage stage, std::uint64_t value) {
        work[static_cast<std::size_t>(stage)] = value;
    };
    const auto physics = m_session->GetPhysicsSystem()->work_items();
    set(ServerStage::Physics, physics.bodies + physics.characters);
    if (m_session->ActiveRegionsEnabled())
        set(ServerStage::Simulation, m_session->GetRegionSchedule().due.size());
    const auto& bodies = m_session->LastBodyStep();
    if (bodies.tick == tick)
        set(ServerStage::BodyStep, bodies.published.size());
    const auto& streaming = m_session->GetWorldSystem()->get_last_streaming_budget_stats();
    set(ServerStage::Terrain, streaming.scheduled_generation + streaming.scheduled_meshing);
    set(ServerStage::Activation, streaming.loading_chunks + streaming.meshing_chunks);
    if (const auto* water = m_session->GetWaterSystem())
        set(ServerStage::Water, water->cells_stepped_last_update());
    if (m_config.body_plan)
        set(ServerStage::Replication, m_config.body_plan->owners.size());
    return work;
}

ServerTickReport ServerWorldRunner::RunFixedTicks(std::uint64_t tick_count,
                                                  std::optional<Vec3> station) {
    ServerTickReport report;
    if (!m_booted || !m_session) {
        report.region_fault = true;
        report.region_fault_message = "Server world is not booted";
        return report;
    }

    auto* world_system = m_session->GetWorldSystem();
    auto* physics_system = m_session->GetPhysicsSystem();
    const Vec3 spawn_anchor = m_session->GetMetadata().spawnPoint;
    const double fixed_dt = m_session->GetSimulationClock().fixed_dt();

    const auto& smoke_anchor = m_simulationSmokeAnchor;
    if (tick_count != 0 && m_session->SimulationHostIntegrationEnabled() &&
        m_config.simulation_smoke && !m_regionalWorkload && m_avatars.empty() && !smoke_anchor) {
        report.region_fault = true;
        report.region_fault_message = "Simulation smoke requires a wet region seam";
        return report;
    }

    // per-tick main-thread blocking-wait samples (ms) at the streaming barrier.
    std::vector<double> wait_samples;
    wait_samples.reserve(static_cast<std::size_t>(tick_count));

    // water-smoke: wet walk start (pure worldgen samplers; see FindWetAnchor) and
    // per-tick water sub-phase samples (ms). Empty vectors when the lane is off.
    Vec3 water_walk_start = spawn_anchor;
    std::vector<double> water_init_samples, water_sim_samples, water_seam_samples,
        water_book_samples, water_total_samples;
    if (m_config.water_smoke) {
        report.water.enabled = true;
        water_walk_start = FindWetAnchor(*world_system, spawn_anchor);
        const auto n = static_cast<std::size_t>(tick_count);
        water_init_samples.reserve(n);
        water_sim_samples.reserve(n);
        water_seam_samples.reserve(n);
        water_book_samples.reserve(n);
        water_total_samples.reserve(n);
    }

    if (m_regionalWorkload && m_config.regional_diagnostics) {
        report.regional_cadence =
            RegionalCadenceDiagnostics::Start<Components::PlantGrowthComponent,
                                              Components::MortalComponent>(
                *m_regionalWorkload,
                m_session->GetRegistry(),
                m_session->GetSimulationTickCount(),
                m_session->GetWaterSystem());
    }
    // Retain the vector across updates, including the single-anchor smoke path.
    m_streamingAnchors.reserve(std::max<std::size_t>(1, m_avatars.size()));
    auto& timing = report.timing;
    ServerStageSampler stage_sampler(static_cast<std::size_t>(tick_count));
    report.stage_telemetry.regions_enabled = m_session->ActiveRegionsEnabled();
    const auto wall_start = std::chrono::steady_clock::now();
    // Keep batch tick indices and telemetry in this invocation. Retries cannot
    // exceed the requested tick budget, even if preparation refuses permanently.
    const std::uint64_t max_preparation_retries = tick_count;
    std::uint64_t preparation_retries = 0;
    while (report.ticks_executed < tick_count) {
        // Off unless LUMINUMBRA_STEP_MARKERS is set; see core/StepMarker.h. Observation only.
        const Luminumbra::Core::StepMarker step_marker("server_tick",
                                                       m_session->GetSimulationTickCount() + 1);
        if (m_continuationOptions.owner_continuation &&
            m_ownerStreamTick == world::WorldClock::kTickLimit) {
            report.region_fault = true;
            report.region_fault_message = "Owner continuation stream clock exhausted.";
            break;
        }

        if (m_continuationOptions.owner_continuation && m_avatars.empty()) {
            Vec3 next = m_ownerOrigin;
            const auto next_tick = m_ownerStreamTick + 1;
            if (m_config.water_smoke) {
                next.x += 2.0f * static_cast<float>(next_tick);
            } else if (m_config.moving_anchor) {
                const float distance = 0.5f * static_cast<float>(next_tick);
                next.x += distance;
                next.z += distance;
            }
            if (!world::ActiveRegionLedger::valid_anchor(next)) {
                report.region_fault = true;
                report.region_fault_message = "Owner continuation stream anchor exhausted.";
                break;
            }
        }

        if (const auto& region_fault = m_session->GetRegionSchedulerFault();
            region_fault.has_value()) {
            report.region_fault = true;
            report.region_fault_message = region_fault.value().message;
            break;
        }
        // The players of a session act before anything reads the avatars for this tick.
        const world::GameSession::PlantCollisionScope admission(*m_session);
        if (!OpenSessionTick()) {
            report.region_fault = true;
            report.region_fault_message = "Session tick refused";
            break;
        }
        LUMIN_PROFILE_ZONE_N("server_tick"); // no-op unless LUMINUMBRA_ENABLE_TRACY
        // One frame == one fixed tick: feeding the clock exactly fixed_dt
        // keeps the frame/tick mapping 1:1 and removes wall-clock timing from
        // the simulation entirely (determinism discipline).
        using BudgetStage = luminumbra::simulation::SimBudgetStage;
        auto& budget = m_session->GetSimBudgetTelemetry();
        const auto snapshots_before = budget.Enabled() ? world_system->snapshot_copies() : 0;
        const std::uint64_t budget_tick = m_session->GetSimulationTickCount() + 1;
        const ServerStageMs stages_before = timing.StageTotals();
        const std::uint64_t autosave_writes_before = report.autosave_writes;
        // A refused preparation consumes no tick, so it records no ServerPhysics
        // sample: completed-tick work traces stay identical across retries.
        const auto physics_start = std::chrono::steady_clock::now();
        // Publish the same simulation inputs for collision preparation and the counted tick.
        const bool use_spawn_anchor = m_config.heavy_snapshot && m_avatars.empty();
        if (m_session->SimulationHostIntegrationEnabled()) {
            // At most the R2 owner budget; fixed storage, retained session capacity.
            std::array<Vec3, Systems::PhysicsSystem::kSimulationOwnerBudget> anchors{};
            if (m_avatars.size() > anchors.size()) {
                break;
            }
            std::size_t count = 0;
            for (const auto& avatar : m_avatars) {
                anchors[count++] = avatar.position;
            }
            if (use_spawn_anchor) {
                anchors[count++] = spawn_anchor;
            }
            if (count == 0 && smoke_anchor) {
                anchors[count++] = *smoke_anchor;
            }
            if (m_regionalWorkload) {
                if (!m_session->SetHostSimulationAnchors(m_regionalWorkload->Anchors())) {
                    break;
                }
            } else if (!m_session->SetHostSimulationAnchors({anchors.data(), count})) {
                break;
            }
        }
        if (!m_session->PrepareSimulationCollisions(budget_tick)) {
            // Zero progress without a region fault is the retry outcome. A durable
            // read failure can latch a terminal fault during preparation itself.
            if (const auto& fault = m_session->GetRegionSchedulerFault()) {
                report.region_fault = true;
                report.region_fault_message = fault->message;
                break;
            }
            if (preparation_retries < max_preparation_retries) {
                ++preparation_retries;
                std::this_thread::sleep_for(std::chrono::milliseconds(33));
                continue; // No physics, input or tick state was consumed.
            }
            break; // Return retryable partial progress when the retry budget is spent.
        }
        if (!m_session->SimulationHostIntegrationEnabled()) {
            physics_system->update(static_cast<float>(fixed_dt));
        }
        //  step the server-authoritative avatar characters (gravity +
        // world collision; deterministic creation order) and read their settled
        // transforms back into m_avatars, so the streaming anchors + the
        // `entities` sub-hash reflect the physics-authoritative positions.
        if (!m_config.body_plan && !m_avatars.empty() &&
            !m_session->SimulationHostIntegrationEnabled()) {
            physics_system->update_avatars(static_cast<float>(fixed_dt));
            for (std::size_t i = 0; i < m_avatars.size(); ++i) {
                m_avatars[i].position = physics_system->get_avatar_position(i);
                m_avatars[i].velocity = physics_system->get_avatar_velocity(i);
            }
            SyncBodyParticipants(*m_session, m_avatars);
        }
        const double physics_ms = ElapsedMs(physics_start);
        timing.physics_ms += physics_ms;
        budget.Record(BudgetStage::ServerPhysics, budget_tick, 1u, physics_ms);
        // Worlds without regions take no simulation anchors, but their players explore too.
        for (const auto& avatar : m_avatars)
            m_session->RecordExploredAreas({&avatar.position, 1});
        if (m_continuationOptions.owner_continuation) {
            m_ownerAnchorVisits = 0;
            m_streamingAnchors.clear();
            for (const auto& avatar : m_avatars) {
                m_streamingAnchors.push_back(avatar.position);
                ++m_ownerAnchorVisits;
            }
        }
        if (m_session->ActiveRegionsEnabled() && m_continuationOptions.owner_continuation) {
            if (!m_session->ReplicatedSimulationAnchorsReserved(
                    Systems::PhysicsSystem::kMaxRestoredAvatars)) {
                // A world reload resets session storage after boot reserved it.
                std::vector<Vec3> simulation_anchors;
                simulation_anchors.reserve(Systems::PhysicsSystem::kMaxRestoredAvatars);
                m_session->SetReplicatedSimulationAnchors(std::move(simulation_anchors));
            }
            // Preserve the host's spawn input when there are no avatar owners.
            if (use_spawn_anchor) {
                m_session->SetOwnerContinuationSimulationAnchors({&spawn_anchor, 1});
            } else {
                m_session->SetOwnerContinuationSimulationAnchors(m_streamingAnchors);
            }
        } else if (m_session->ActiveRegionsEnabled() &&
                   !m_session->SimulationHostIntegrationEnabled()) {
            std::vector<Vec3> anchors;
            for (const auto& avatar : m_avatars)
                anchors.push_back(avatar.position);
            m_session->SetReplicatedSimulationAnchors(std::move(anchors));
        }
        world::SimulationTickTiming nested;
        const auto simulation_start = std::chrono::steady_clock::now();
        const auto advanced =
            m_session->TickSimulation(fixed_dt, /*defer_water_authority=*/true, &nested);
        report.ticks_executed += advanced;
        timing.AddSimulation(ElapsedMs(simulation_start), nested);
        for (auto& entry : m_session->TakeCommandResults()) {
            const auto& outcome = entry.result;
            if (outcome.status != Commands::Status::Ok) {
                LUMINUMBRA_CORE_WARN(
                    "Command {} refused at tick {}: {}", entry.name, outcome.tick, outcome.message);
            }
            report.command_results.push_back(std::move(entry));
        }
        if (m_config.body_plan) {
            if (!CommitBodies(budget_tick, timing)) {
                report.region_fault = true;
                report.region_fault_message = "Incomplete body publication";
                break;
            }
        } else if (m_session->SimulationHostIntegrationEnabled()) {
            for (std::size_t i = 0; i < m_avatars.size(); ++i) {
                m_avatars[i].position = physics_system->get_avatar_position(i);
                m_avatars[i].velocity = physics_system->get_avatar_velocity(i);
            }
        }
        // The dispatch settled inside the tick, so the anchors and the entity hash
        // see the published positions in both host modes.
        if (!m_config.body_plan)
            SyncBodyParticipants(*m_session, m_avatars);
        report.frames_executed += 1;
        if (m_continuationOptions.owner_continuation) {
            ++m_ownerStreamTick;
        }
        if (const auto& fault = m_session->GetRegionSchedulerFault()) {
            report.region_fault = true;
            report.region_fault_message = fault->message;
            break;
        }
        m_replication.BroadcastDestruction(m_session->GetRegistry());
        const std::uint64_t simulation_tick =
            m_continuationOptions.owner_continuation ? m_ownerStreamTick
            : m_session->ActiveRegionsEnabled()      ? m_session->GetSimulationTickCount()
                                                     : report.ticks_executed;
        // Peers that simulate the world themselves get components from their checkpoint. These
        // clients only see what the server sends.
        std::string component_error;
        m_replication.BroadcastComponents(simulation_tick,
                                          m_session->RegisteredComponents(),
                                          m_session->GetRegistry(),
                                          component_error);
        if (!component_error.empty()) {
            report.region_fault = true;
            report.region_fault_message = "Component replication failed: " + component_error;
            break;
        }

        // Supply the simulation tick to the activation queue so dispatched
        // batches receive deterministic due ticks.
        world_system->begin_tick(static_cast<std::int64_t>(simulation_tick),
                                 m_continuationOptions.owner_continuation);
        // Drive activation-latency telemetry from the same tick base used by
        // the availability digest.
        // Observability only — gated on --avail-trace like the digest itself.
        if (m_config.availability_trace) {
            world_system->begin_tick_shadow(static_cast<std::int64_t>(simulation_tick));
        }

        // Spawn-anchor streaming, then quiesce in-flight generation/meshing
        // so every scheduler decision next frame observes the identical
        // settled state in both determinism runs. With avatars, stream
        // around the UNION of avatar positions (multi-anchor); with none, the
        // single spawn anchor uses the same retained vector.
        ServerStreamingBudget streaming_budget(budget, /*measure_tick=*/true);
        streaming_budget.MeasureUpdate([&] {
            if (m_avatars.empty()) {
                Vec3 anchor = station.value_or(spawn_anchor);
                if (m_config.water_smoke) {
                    // water-smoke walk: +X 2 m/tick from the wet anchor, so the run keeps
                    // streaming fresh columns THROUGH/along the wet body — first-time grid
                    // inits, the rotating sim window, and cross-chunk seam flux all engage
                    // every activation. Pure fn of the tick -> run==replay holds.
                    const auto tick = m_continuationOptions.owner_continuation
                                          ? m_ownerStreamTick
                                          : report.ticks_executed;
                    const float d = 2.0f * static_cast<float>(tick);
                    const Vec3 origin =
                        m_continuationOptions.owner_continuation ? m_ownerOrigin : water_walk_start;
                    anchor = Vec3(origin.x + d, origin.y, origin.z);
                } else if (m_config.moving_anchor) {
                    // B' harness: walk the streaming anchor +X/+Z each tick so chunks stream IN
                    // ahead and OUT behind during the run. ~0.5 m/tick -> ~45 m over 90 ticks (~3
                    // chunks). Pure fn of the tick -> both --smoke runs drift identically; any
                    // run!=replay is the moving-case water nondeterminism (boot warm-up only
                    // settles the INITIAL residency).
                    const auto tick = m_continuationOptions.owner_continuation
                                          ? m_ownerStreamTick
                                          : report.ticks_executed;
                    const float d = 0.5f * static_cast<float>(tick);
                    const Vec3 origin =
                        m_continuationOptions.owner_continuation ? m_ownerOrigin : spawn_anchor;
                    anchor = Vec3(origin.x + d, origin.y, origin.z + d);
                }
                if (m_continuationOptions.owner_continuation) {
                    m_ownerAnchor = anchor;
                }
                m_streamingAnchors.assign(1, anchor);
            } else if (m_continuationOptions.owner_continuation) {
                m_ownerAnchor = m_avatars.front().position;
            } else {
                m_streamingAnchors.clear();
                for (const World::PlayerAvatar& a : m_avatars) {
                    m_streamingAnchors.push_back(a.position);
                }
            }
            world_system->update(m_session->GetRegistry(), m_streamingAnchors, physics_system);
        });
        if (m_continuationOptions.owner_continuation) {
            m_session->SetOwnerContinuationAnchor(m_ownerOrigin, m_ownerAnchor, m_ownerStreamTick);
        }
        // water-smoke: sample the water sub-phase timings + sim-load counters the
        // update above just produced. Const reads of never-hashed telemetry (the same
        // read class as the availability digest) — hash-neutral, off by default.
        if (m_config.water_smoke) {
            if (const Systems::WaterSystem* water = m_session->GetWaterSystem()) {
                const auto& wt = water->dbg_water_timings();
                water_init_samples.push_back(wt.init);
                water_sim_samples.push_back(wt.sim);
                water_seam_samples.push_back(wt.seam);
                water_book_samples.push_back(wt.bookkeeping);
                water_total_samples.push_back(wt.init + wt.sim + wt.seam + wt.bookkeeping);
                report.water.cells_simmed_total += water->dbg_cells_simmed();
                report.water.awake_chunks_max =
                    std::max(report.water.awake_chunks_max, water->dbg_awake_water_chunks());
                report.water.mass_ok = report.water.mass_ok && water->dbg_mass_ok();
                report.water.seam_wet_pairs_max =
                    std::max(report.water.seam_wet_pairs_max, water->dbg_seam_wet_pairs());
            }
        }
        // Ordinary runs publish only batches due this tick (dispatch + K).
        // Continuations finish the current admitted work at the counted boundary,
        // since their snapshots cannot retain process-local publication queues.
        // This wall-clock timing never feeds world_hash.
        const auto _wait_t0 = std::chrono::steady_clock::now();
        {
            LUMIN_PROFILE_ZONE_N(
                "streaming_activate_due"); // the p99 latency the queue exists to shrink
            if (m_continuationOptions.owner_continuation) {
                // A resumable tick cannot retain unpublished generation/promotion
                // or mesh work: the save format carries chunks, not job queues.
                // Settle only the admitted/deferred work, without another update,
                // water step or collision pass. Saves remain non-publishing.
                world_system->wait_for_streaming_jobs();
            } else {
                world_system->activate_due(static_cast<std::int64_t>(simulation_tick));
            }
        }
        const double _wait_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - _wait_t0)
                .count();
        wait_samples.push_back(_wait_ms);
        // Water runs in update(), after TickSimulation. Promote once, after activation has
        // settled its writers and before autosave or any checkpoint can observe this tick.
        // sync_water_authority visits only queued changes, never the resident chunk set.
        const auto sync_start = std::chrono::steady_clock::now();
        world_system->sync_water_authority();
        CloseSessionTick();
        timing.AddStreaming(streaming_budget.UpdateMs(),
                            world_system->dbg_stream_timings().water,
                            _wait_ms,
                            ElapsedMs(sync_start));
        // Sample the completed tick only after update, activation and water authority
        // promotion. The final counted tick uses the same boundary as earlier ticks.
        if (report.regional_cadence && m_regionalWorkload) {
            report.regional_cadence
                ->Observe<Components::PlantGrowthComponent, Components::MortalComponent>(
                    *m_session,
                    m_session->GetRegistry(),
                    *m_regionalWorkload,
                    m_session->GetWaterSystem());
        }
        if (budget.Enabled()) {
            // Include the complete update, including its final resident-chunk scan and
            // queue bookkeeping. Water has its own disjoint bracket; activation is separate.
            const auto scheduled =
                world_system->get_last_streaming_budget_stats().scheduled_generation;
            const auto* water = m_session->GetWaterSystem();
            streaming_budget.RecordWorkItems(budget_tick,
                                             world_system->get_last_streaming_budget_stats(),
                                             physics_system->work_items(),
                                             water ? water->cells_stepped_last_update() : 0u,
                                             world_system->snapshot_copies() - snapshots_before);
            if (m_config.sim_residency) {
                using luminumbra::simulation::SimResidency;
                const auto stats = world_system->get_runtime_chunk_stats();
                budget.RecordResidency(
                    SimResidency::StreamedSdf, stats.sdf_payload_bytes, stats.total_chunks);
                budget.RecordResidency(SimResidency::StreamedHeightmap,
                                       stats.heightmap_payload_bytes,
                                       stats.total_chunks);
                budget.RecordResidency(
                    SimResidency::StreamedMesh, stats.terrain_payload_bytes, stats.total_chunks);
            }
            streaming_budget.Record(budget_tick,
                                    world_system->dbg_stream_timings(),
                                    scheduled,
                                    water ? water->cells_stepped_last_update() : 0u,
                                    _wait_ms);
        }
        LUMIN_PROFILE_PLOT("streaming_wait_ms", _wait_ms); // no-op unless LUMINUMBRA_ENABLE_TRACY

        //  gate (runtime audit): record the per-tick availability set right
        // after the barrier settles it. Observability only (off by default); the digest
        // reads the settled snapshot and mutates nothing, so the world_hash is unchanged.
        if (m_config.availability_trace) {
            m_avail_trace.emplace_back(report.ticks_executed, ComputeAvailabilityDigest());
        }

        //  ( water cross-process): per-tick water-state hash for the debug-vs-release
        // WaterCrossBuild gate. Reads the settled water grids only (the same read
        // class as the availability digest); mutates nothing, never feeds world_hash.
        if (m_config.water_hash_trace) {
            m_water_hash_trace.emplace_back(report.ticks_executed,
                                            world_system->debug_water_state_hash().hash);
        }

        const auto save_start = std::chrono::steady_clock::now();
        // The streaming tick can restart with each batch when regions are disabled.
        ServiceAutosave(report, m_session->GetSimulationTickCount());
        timing.autosave_ms += ElapsedMs(save_start);
        timing.ticks += advanced;
        if (advanced != 0) {
            ServerStageWork work = MeasureStageWork(budget_tick);
            work[static_cast<std::size_t>(ServerStage::Autosave)] =
                report.autosave_writes - autosave_writes_before;
            stage_sampler.Record(stages_before, timing.StageTotals(), work);
            if (report.stage_telemetry.regions_enabled) {
                const auto& schedule = m_session->GetRegionSchedule();
                report.stage_telemetry.regions.Add(schedule.due.size(),
                                                   schedule.work,
                                                   schedule.transitions.size(),
                                                   schedule.ledger_records,
                                                   std::uint64_t{schedule.rejected.anchors} +
                                                       schedule.rejected.work +
                                                       schedule.rejected.capacity);
            }
        }

        // One server tick == one frame: delimit it for the profiler timeline.
        LUMIN_PROFILE_FRAME(); // no-op unless LUMINUMBRA_ENABLE_TRACY
    }
    const auto wall_end = std::chrono::steady_clock::now();
    stage_sampler.Summarize(report.stage_telemetry);

    report.simulated_seconds = static_cast<double>(report.ticks_executed) * fixed_dt;
    report.wall_seconds = std::chrono::duration<double>(wall_end - wall_start).count();

    // summarize the per-tick main-thread streaming-wait latency (ms).
    if (!wait_samples.empty()) {
        for (double w : wait_samples)
            report.main_wait_total_ms += w;
        std::sort(wait_samples.begin(), wait_samples.end());
        const auto pct = [&wait_samples](double p) {
            // nearest-rank percentile over the sorted samples
            const std::size_t n = wait_samples.size();
            std::size_t idx = static_cast<std::size_t>(std::ceil(p * static_cast<double>(n)));
            if (idx > 0)
                --idx;
            if (idx >= n)
                idx = n - 1;
            return wait_samples[idx];
        };
        report.main_wait_p50_ms = pct(0.50);
        report.main_wait_p95_ms = pct(0.95);
        report.main_wait_p99_ms = pct(0.99);
        report.main_wait_max_ms = wait_samples.back();
    }

    // water-smoke: summarize the per-tick sub-phase samples (same nearest-rank
    // percentile convention as main_wait above).
    if (m_config.water_smoke) {
        const auto summarize_phase = [](std::vector<double>& samples,
                                        ServerTickReport::WaterPhaseStats& out) {
            if (samples.empty()) {
                return;
            }
            std::sort(samples.begin(), samples.end());
            const auto pct = [&samples](double p) {
                const std::size_t n = samples.size();
                std::size_t idx = static_cast<std::size_t>(std::ceil(p * static_cast<double>(n)));
                if (idx > 0)
                    --idx;
                if (idx >= n)
                    idx = n - 1;
                return samples[idx];
            };
            out.p50_ms = pct(0.50);
            out.p95_ms = pct(0.95);
            out.max_ms = samples.back();
        };
        summarize_phase(water_init_samples, report.water.init);
        summarize_phase(water_sim_samples, report.water.sim);
        summarize_phase(water_seam_samples, report.water.seam);
        summarize_phase(water_book_samples, report.water.bookkeeping);
        summarize_phase(water_total_samples, report.water.total);
        if (report.ticks_executed > 0) {
            report.water.cells_simmed_per_tick =
                static_cast<double>(report.water.cells_simmed_total) /
                static_cast<double>(report.ticks_executed);
        }
    }

    //  shadow (activation queue step 2, ): the activation-latency
    // distribution in SIM TICKS — the empirical basis for the activation
    // queue's fixed pipeline-latency K. Log-only, never hashed.
    if (m_config.availability_trace) {
        if (auto* shadow_world = m_session ? m_session->GetWorldSystem() : nullptr) {
            auto shadow = shadow_world->activation_shadow_report();
            const auto pct_ticks = [](std::vector<std::int64_t>& v, double p) -> std::int64_t {
                if (v.empty()) {
                    return 0;
                }
                std::sort(v.begin(), v.end());
                std::size_t idx =
                    static_cast<std::size_t>(std::ceil(p * static_cast<double>(v.size())));
                if (idx > 0)
                    --idx;
                if (idx >= v.size())
                    idx = v.size() - 1;
                return v[idx];
            };
            auto& gen = shadow.generation_to_ready_ticks;
            auto& promo = shadow.promotion_to_publish_ticks;
            LUMINUMBRA_CORE_INFO("Activation shadow (activation queue K design): gen->Ready n={} "
                                 "p50={} p95={} p99={} max={} ticks; "
                                 "promotion->publish n={} p50={} p99={} max={} ticks; dispatched "
                                 "gen={} promo={} still_pending={}",
                                 gen.size(),
                                 pct_ticks(gen, 0.50),
                                 pct_ticks(gen, 0.95),
                                 pct_ticks(gen, 0.99),
                                 gen.empty() ? 0 : gen.back(),
                                 promo.size(),
                                 pct_ticks(promo, 0.50),
                                 pct_ticks(promo, 0.99),
                                 promo.empty() ? 0 : promo.back(),
                                 shadow.generation_dispatches,
                                 shadow.promotion_dispatches,
                                 shadow.still_pending);
        }
    }
    return report;
}

std::string ServerWorldRunner::ComputeAvailabilityDigest() {
    // The AVAILABILITY SET at this tick = which chunks are settled to Ready right after the
    // wait_for_streaming_jobs barrier. We digest the sorted Ready-chunk IDS with FNV-1a —
    // deliberately NOT the chunk CONTENT (sdf/heightmap/mesh): content is a pure function of
    // coords, so a stable set of resident coords implies stable content. This is the cheap,
    // per-tick-affordable proxy the  activation queue must reproduce when it
    // replaces the barrier. Sorting by id makes the digest independent of snapshot/container
    // order. (An earlier draft digested (id, state, lod, collision) tuples; the code below
    // is ids-only by design — see the in-body comment.)
    auto* world_system = m_session ? m_session->GetWorldSystem() : nullptr;
    if (!world_system) {
        return {};
    }
    // The availability set = the COORDS of chunks the sim can actually read this tick, i.e.
    // those settled to ChunkState::Ready after the barrier. We digest sorted coords ONLY —
    // deliberately NOT the transient state/lod/has_collision timing, which can legitimately
    // jitter run-to-run during streaming while converging to the same final world_hash. The
    // activation-queue contract is about WHICH chunks are available per tick, not
    // the micro-timing of their LOD/collision bring-up.
    std::vector<std::int64_t> ready_ids;
    for (const auto& chunk : world_system->snapshot_streamed_chunks()) {
        if (!chunk)
            continue;
        if (chunk->get_state() != ChunkState::Ready)
            continue;
        ready_ids.push_back(
            static_cast<std::int64_t>(::Luminumbra::Chunk::calculate_id(chunk->get_coords())));
    }
    std::sort(ready_ids.begin(), ready_ids.end());

    std::uint64_t h = Luminumbra::Core::kFnv1a64HistoricalBasis;
    const auto mix = [&h](std::int64_t v) {
        const auto u = static_cast<std::uint64_t>(v);
        for (int b = 0; b < 8; ++b) {
            h ^= (u >> (b * 8)) & 0xffull;
            h *= 1099511628211ull; // FNV-1a 64-bit prime
        }
    };
    mix(static_cast<std::int64_t>(ready_ids.size())); // count first so an empty set is distinct
    for (std::int64_t id : ready_ids)
        mix(id);
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
    return std::string(buf);
}

std::string ServerWorldRunner::ComputeWorldHash() {
    if (!m_booted || !m_session) {
        throw Persistence::AuthorityCaptureRefused(
            Persistence::AuthorityCaptureStatus::MissingCursor);
    }
    const auto result =
        m_session->CaptureAuthorityHashes({}, Persistence::AuthorityCaptureParts::Composite);
    if (!result.capture) {
        throw Persistence::AuthorityCaptureRefused(result.status);
    }
    return result.capture->composite;
}

Persistence::WorldStreamingStateSubHashes ServerWorldRunner::ComputeWorldSubHashes() {
    if (!m_booted || !m_session) {
        throw Persistence::AuthorityCaptureRefused(
            Persistence::AuthorityCaptureStatus::MissingCursor);
    }
    const std::string entities_snapshot =
        World::BuildSessionEntityProjection(m_avatars,
                                            m_session->BodyRoster(),
                                            m_session->LastBodyStep(),
                                            Replay::BodyBootOf(*m_session));
    const auto result = m_session->CaptureAuthorityHashes(
        entities_snapshot, Persistence::AuthorityCaptureParts::SubHashes);
    if (!result.capture) {
        throw Persistence::AuthorityCaptureRefused(result.status);
    }
    return result.capture->sub;
}

std::string ServerWorldRunner::ComputeSavedEntitiesHash() {
    if (!m_booted || !m_session) {
        throw Persistence::AuthorityCaptureRefused(
            Persistence::AuthorityCaptureStatus::MissingCursor);
    }
    const auto result = m_session->CaptureAuthorityHashes(
        World::BuildSessionEntityProjection(
            m_avatars, m_session->BodyRoster(), {}, Replay::BodyBootOf(*m_session)),
        Persistence::AuthorityCaptureParts::SubHashes,
        Persistence::AuthoritySubHashMask::Entities);
    if (!result.capture) {
        throw Persistence::AuthorityCaptureRefused(result.status);
    }
    return result.capture->sub.entities;
}

void ServerWorldRunner::ComputeWorldHashAndSubHashes(
    std::string& out_world_hash,
    Persistence::WorldStreamingStateSubHashes& out_sub,
    ServerTickTiming* timing) {
    using Clock = std::chrono::steady_clock;
    const auto start = timing ? Clock::now() : Clock::time_point{};
    if (!m_booted || !m_session) {
        throw Persistence::AuthorityCaptureRefused(
            Persistence::AuthorityCaptureStatus::MissingCursor);
    }
    const std::string entities_snapshot =
        World::BuildSessionEntityProjection(m_avatars,
                                            m_session->BodyRoster(),
                                            m_session->LastBodyStep(),
                                            Replay::BodyBootOf(*m_session));
    const auto result = m_session->CaptureAuthorityHashes(entities_snapshot);
    if (!result.capture) {
        throw Persistence::AuthorityCaptureRefused(result.status);
    }
    out_world_hash = result.capture->composite;
    out_sub = result.capture->sub;
    if (timing)
        timing->replay_checkpoint_ms += ElapsedMs(start);
}

void ServerWorldRunner::CaptureLockstepHashes(std::uint64_t tick, HashCheckpoint& out) {
    Persistence::WorldStreamingStateSubHashes sub;
    std::string world_hash;
    ComputeWorldHashAndSubHashes(world_hash, sub);
    out.tick = tick;
    out.world_hash = std::move(world_hash);
    out.terrain = std::move(sub.terrain);
    out.water = std::move(sub.water);
    out.entities = std::move(sub.entities);
}

void ServerWorldRunner::CollectAutosave(ServerTickReport& report, bool wait) {
    if (!m_session)
        return;
    world::WorldStateSaveReport saved;
    const auto outcome = m_session->CollectAutosave(saved, wait);
    if (!outcome)
        return;
    m_autosave_retry = m_autosave_scheduled && !*outcome;
    if (*outcome) {
        ++report.autosave_passes;
        if (saved.saved && saved.chunks_dirty > 0)
            ++report.autosave_writes;
    }
}

void ServerWorldRunner::DrainAutosave(ServerTickReport& report) {
    CollectAutosave(report, true);
}

void ServerWorldRunner::ServiceAutosave(ServerTickReport& report, std::uint64_t tick) {
    auto interval = m_config.autosave_interval_ticks;
    if (interval == 0 && m_config.autosave_default_when_unset && m_session->ActiveRegionsEnabled())
        interval = kDefaultActiveRegionsAutosaveTicks;
    const bool scheduled = interval > 0 && tick > 0 && tick % interval == 0;
    if (m_config.sim_budget) {
        // Keep periodic autosaves asynchronous off the tick thread while collecting completions
        // at deterministic scheduled boundaries so replay SimBudget work traces match identically.
        if (m_session->AutosavePending() && (scheduled || m_session->PersistenceSaveRequested()))
            CollectAutosave(report, true);
    } else {
        CollectAutosave(report, false);
    }
    if (m_session->AutosavePending())
        return;

    if (m_autosave_retry) {
        if (tick < m_autosave_tick || tick - m_autosave_tick < kAutosaveRetryTicks)
            return;
    } else if (!scheduled && !m_session->PersistenceSaveRequested()) {
        return;
    }
    // Pressure alone retains the session's own retry policy.
    m_autosave_scheduled = scheduled || m_autosave_retry;
    m_autosave_tick = tick;
    m_autosave_retry = !m_session->StartAutosave() && m_autosave_scheduled;
}

std::size_t ServerWorldRunner::SaveFullSnapshot() {
    // write the FULL in-memory streamed-chunk set (not dirty-gated) so
    // a loaded session can adopt exactly this set. Reuses WorldSaveService.
    if (!m_booted || !m_session || !m_session->GetWorldSystem()) {
        LUMINUMBRA_CORE_ERROR("SaveFullSnapshot failed: world unavailable");
        return 0;
    }
    if (!m_session->IsSimulationTickBoundary()) {
        LUMINUMBRA_CORE_ERROR("SaveFullSnapshot failed: simulation tick in progress");
        return 0;
    }
    const std::filesystem::path save_dir = m_session->GetWorldSaveDir();
    if (save_dir.empty()) {
        LUMINUMBRA_CORE_ERROR("SaveFullSnapshot failed: no persistent world is open");
        return 0;
    }
    ServerTickReport completed;
    DrainAutosave(completed);
    if (!m_session->SavedPresetCompatible(save_dir)) {
        LUMINUMBRA_CORE_ERROR(
            "SaveFullSnapshot failed: destination preset or identity is incompatible");
        return 0;
    }
    world::WorldStateSaveReport report;
    if (!m_session->SaveWorldStateTo(save_dir, &report, /*full_snapshot=*/true))
        return 0;
    return report.chunks_total;
}

std::size_t ServerWorldRunner::StreamedChunkCount() {
    if (!m_session || !m_session->GetWorldSystem()) {
        return 0;
    }
    return m_session->GetWorldSystem()->snapshot_streamed_chunks().size();
}

std::size_t ServerWorldRunner::LoadedChunkCount() const {
    return m_session ? m_session->GetLastLoadedChunkCount() : 0;
}

std::uint64_t ServerWorldRunner::TickCount() const {
    return m_session ? m_session->GetSimulationTickCount() : 0;
}

std::string ServerWorldRunner::ComputeEcologySubHash() const {
    // All ecology participants and their identities are registry-resident.
    // This checkpoint can be read without quiescing chunk streaming.
    if (!m_session) {
        return {};
    }
    return m_session->FoldClockIntoEcologyHash(
        luminumbra::ai::ComputeEcologySubHash(m_session->GetRegistry()));
}

std::size_t ServerWorldRunner::CreatureCount() const {
    if (!m_session) {
        return 0;
    }
    return m_session->GetRegistry()
        .view<const ::Luminumbra::Components::CreatureComponent>()
        .size();
}

ServerShutdownResult
ServerWorldRunner::Shutdown(world::WorldStateSaveReport* shutdown_save_report) {
    if (m_shutdown) {
        return m_shutdownResult;
    }
    m_shutdown = true;

    if (m_booted && m_session) {
        ServerTickReport completed;
        DrainAutosave(completed);
        // Save on shutdown via WorldSaveService (incremental contract: a
        // never-edited world writes no chunk snapshot).
        world::WorldStateSaveReport save_report;
        const bool owes_save = !m_session->GetWorldSaveDir().empty();
        m_shutdownResult.save_failed = owes_save && !m_session->SaveWorldState(&save_report);
        if (const auto& fault = m_session->GetRegionSchedulerFault()) {
            m_shutdownResult.fault_message = fault->message;
        }
        if (shutdown_save_report) {
            *shutdown_save_report = save_report;
        }
        LUMINUMBRA_CORE_INFO(
            "ServerWorldRunner: shutdown save - {} chunks total, {} dirty, saved={}{}",
            save_report.chunks_total,
            save_report.chunks_dirty,
            save_report.saved,
            m_shutdownResult.save_failed ? ", shutdown save failed" : "");
    }

    m_replication = {};
    m_snapshotTick = 0;
    const bool has_jobs = m_booted || (m_config.joins_session && m_session);
    StopHostSession();
    m_session.reset();
    m_parts.reset();
    if (has_jobs) {
        m_jobSystem.shutdown();
    }
    m_booted = false;
    return m_shutdownResult;
}

} // namespace Luminumbra::Server

namespace Luminumbra::Server {
RegionalHashes RegionalHashes::Capture(const world::GameSession& session,
                                       const std::string& ledger_bytes,
                                       const std::string& page_bytes) {
    const auto digest = [](const std::string& bytes) {
        return bytes.empty() ? std::string{} : Persistence::StableChecksum(bytes);
    };
    return {digest(ledger_bytes),
            luminumbra::ai::ComputeEcologySubHash(session.GetRegistry()),
            digest(session.GetGroundObjects().canonical_bytes()),
            digest(page_bytes)};
}
} // namespace Luminumbra::Server
