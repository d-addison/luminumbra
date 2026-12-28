#pragma once

// headless server world runner. Boots an authoritative simulation
// world (no renderer, no UI, no audio, CPU SDF only) from a preset name or an
// existing save directory, streams chunks around a fixed spawn anchor with
// collision ready, and drives the canonical fixed 30 Hz simulation loop
// (SimulationClock + GameSession::TickSimulation).
//
// Determinism contract: RunFixedTicks advances exactly one fixed tick per
// frame (frame_dt == fixed_dt) and quiesces the streaming jobs after every
// frame, so two boot+tick sequences with the same seed/preset perform the
// identical scheduling sequence and converge to the same world_hash. The
// HeadlessServerTick gate asserts that equality.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>

#include <vector>

#include "RegionalCadenceWorkload.h"
#include "ServerStageTelemetry.h"
#include "TerrainEditRoster.h"
#include "luminumbra_common/HashCheckpoint.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "luminumbra_common/net/ReplicationEndpoint.h"
#include "luminumbra_common/net/ServerDiscovery.h"
#include "luminumbra_common/net/SessionJoin.h"
#include "luminumbra_common/persistence/WorldPersistenceRoundtrip.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/world/ActiveRegionLedger.h"
#include "luminumbra_common/world/AuthorityBootDescriptor.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/PlayerAvatar.h"
#include "luminumbra_common/world/PropKinds.h"
#include "luminumbra_common/world/ScriptPackages.h"

namespace luminumbra::game {
struct BipedPolicy;
} // namespace luminumbra::game

namespace Luminumbra::Replay {
struct ReplayHeader;
}

namespace Luminumbra::world {
struct SessionAction;
struct SessionGuard;
struct SessionDeed;
struct SessionHands;
struct SessionRecord;
struct ThrownItem;
} // namespace Luminumbra::world

namespace Luminumbra::Server {

inline constexpr std::uint64_t kDefaultActiveRegionsAutosaveTicks = 9000;
// A failed scheduled autosave is retried after this many ticks, not at the next interval.
inline constexpr std::uint64_t kAutosaveRetryTicks = 30;

// Only arm with a throwaway world's own save directory after successful Boot().
// Declare before every runner sharing that directory: Shutdown() can recreate it.
class ThrowawaySaveDirGuard {
public:
    ThrowawaySaveDirGuard() = default;
    ThrowawaySaveDirGuard(const ThrowawaySaveDirGuard&) = delete;
    ThrowawaySaveDirGuard& operator=(const ThrowawaySaveDirGuard&) = delete;

    void Arm(const std::filesystem::path& save_dir) {
        m_save_dir = save_dir;
    }

    ~ThrowawaySaveDirGuard() noexcept {
        if (!m_save_dir.empty()) {
            try {
                std::error_code error;
                std::filesystem::remove_all(m_save_dir, error);
            } catch (...) {
                // Even allocation failure during best-effort removal must not escape unwinding.
            }
        }
    }

private:
    std::filesystem::path m_save_dir;
};

// The server grants control. Neither a packet's player_id nor an avatar pool
// index identifies a body. The player id only names its legacy projection.
struct ServerAvatarOwner {
    std::uint32_t player_id;
    std::uint32_t client_id;
    luminumbra::body::BodyKey key;
};

// The modes fill it with UseBalancedBodies.
struct ServerBodyPlan {
    luminumbra::body::ContinuationPlan spawn;
    std::vector<ServerAvatarOwner> owners;
    // Null keeps the default motion used by the isolated transport fixtures.
    std::shared_ptr<const luminumbra::game::BipedPolicy> biped{};
    // A network host keeps no world and no saved body. A durable host creates or
    // loads its world as usual. Without exact owner saves it places its avatars
    // again at each boot. With them it saves and restores every body exactly.
    bool durable_world = false;
};

// Shared by the synthetic joiners. A body setup supplies the sealed command
// address and the first due tick, including after a late join.
class ServerMovementSender {
public:
    // `move.tick` counts from the first snapshot after setup. A body client also
    // sends the same move for the next `lead` - 1 ticks, so a host that does not
    // wait for its peers still has a command when each tick is due.
    bool Send(Net::ReplicationClient& client, const Net::UsercmdMsg& move, std::uint8_t lead = 1);

    [[nodiscard]] std::optional<float> ControlledX(const Net::ReplicationClient& client) const;

private:
    bool Setup(Net::ReplicationClient& client);
    bool SendTick(Net::ReplicationClient& client, const Net::UsercmdMsg& move, std::uint64_t tick);

    Net::BodyIdTable::Ident m_control;
    std::optional<luminumbra::body::BodyIntentV1> m_first;
    std::uint64_t m_sent = 0;
};

struct ServerWorldRunnerConfig {
    // Runtime root with trailing separator (GameSession concatenates paths).
    std::string root_path;
    // Holds worlds/saves. Empty means the default of the build.
    std::filesystem::path save_root;
    // A folder of script packages. Empty means none.
    std::string packages_path;
    std::optional<luminumbra::core::SystemConfig> systems_config_override;
    std::optional<std::string> preset_json_override;
    // Playback preserves historical omission; fresh worlds select current sampling.
    world::TerrainPresetUse preset_use = world::TerrainPresetUse::NewWorld;
    // Playback rechecks dependencies before creating any save directory.
    std::string required_preset_content_hash;
    // Immutable schedule applied before fresh-world creation and boot hashing.
    std::shared_ptr<const Systems::WeatherSchedule> weather_schedule;
    std::string world_name = "Headless Server World";
    std::string seed = "424242";
    // World preset name (worlds/atlas/presets/<preset>.json).
    std::string preset = "default";
    // Non-empty: boot from this existing save directory id
    // (<root>/worlds/saves/<world_id>) instead of creating a fresh world.
    std::string world_id;
    // Spawn-anchor streaming radii (chunks). Mirrors the client's
    // EnsureSurfaceReadyNear horizon/collision split.
    int surface_radius = 4;
    int collision_radius = 2;
    // Test harness only: cap ongoing streaming as well as the initial horizon.
    // Zero preserves normal residency. Record and replay must use the same cap;
    // this diagnostic override is deliberately not part of the LREC1 format.
    int test_streaming_radius_cap = 0;
    // Autosave every N simulation ticks through WorldSaveService
    // (GameSession::SaveWorldState incremental contract). 0 disables.
    // Default: five minutes at the canonical 30 Hz clock.
    std::uint64_t autosave_interval_ticks = 9000;
    // Explicit workload override, applied before world creation or loading.
    bool finite_hydrology = true;
    bool autosave_default_when_unset = false;
    std::uint64_t parked_bytes_limit = 256ull * 1024ull * 1024ull;
    //  number of deterministic player avatars to spawn at
    // boot (phyllotaxis ring around spawn; see World::DeterministicAvatarSpawnOffset).
    // Avatar positions feed the multi-anchor streaming vector and fold into the
    // `entities` sub-hash. DEFAULT 0 -> no avatars -> byte-identical to the zero-avatar
    // headless lane (single spawn anchor, empty avatar snapshot). This boot-time
    // roster is independent of the opt-in creature and plant rosters below.
    int avatar_count = 0;
    // gate-populated-world-replay: spawn a fixed deterministic KINEMATIC
    // creature roster (the gtest ecology_pipeline_test Populate fixture: 2
    // predators + 6 prey, with genomes/alarm/mortal/decay/migratory/territory)
    // into the SAME registry GameSession::TickSimulation ticks, so the hardened
    // ecology stack (brain -> mate-seek -> steering -> reproduce -> lifespan ->
    // decompose -> pack -> migration -> territory) runs LIVE in the headless
    // binary. v1 is KINEMATIC -- NO CreaturePhysicsComponent (the byte-identical
    // default lane; physics-creature physics-creature roster is tracked separately).
    // Positions are offset from the spawn anchor (a pure fn of seed/preset), so
    // the roster + its ecology sub-hash are a pure function of (seed, preset).
    // DEFAULT false -> empty roster -> the ecology sub-hash is empty/neutral and
    // the composite world_hash differs from pre-fold ONLY by the appended
    // `|ecology:` suffix (additivity guard).
    bool ecology_roster = false;
    //  opt-in deterministic PLANT roster (6 plants) so the smoke exercises the
    // plant sub-hash + growth + persistence end-to-end. DEFAULT false -> empty -> plant_hash
    // neutral.
    bool planted_roster = false;
    // B' determinism harness: when true, RunFixedTicks DRIFTS the streaming anchor
    // deterministically each tick (chunks stream in/out during the run) to reproduce moving-case
    // water determinism that the boot warm-up (boot warm-up) does not cover. DEFAULT false -> the
    // static (fixed-anchor) lane.
    bool moving_anchor = false;
    //  GATE (runtime audit): when true, RunFixedTicks records a per-tick
    // AVAILABILITY-SET digest (the sorted Ready-chunk IDS — ids only, deliberately not
    // state/lod/collision micro-timing; see ComputeAvailabilityDigest — captured right
    // after the wait_for_streaming_jobs barrier) into AvailabilityTrace, and drives
    // activation-latency telemetry (begin_tick_shadow).
    // Observability ONLY — it reads the settled snapshot and changes nothing, so it is
    // hash-neutral and stays OFF in the determinism gate. The trace verifies that
    // the activation queue produces the same availability set in replay. DEFAULT
    // false means zero telemetry cost and no behaviour change.
    bool availability_trace = false;
    //  ( water cross-process): record the per-tick water-state hash during
    // RunFixedTicks — the sequence the debug-vs-release WaterCrossBuild gate
    // compares. Observability only; never feeds world_hash.
    bool water_hash_trace = false;
    // water-smoke measurement workload: start the streaming anchor at the nearest wet
    // body (the pure worldgen samplers GetTerrainHeightAt/WaterLevelAt — no residency
    // needed, identical every run) and walk it +X each tick so water chunks stream, init,
    // simulate and exchange seam flux throughout the run; accumulate the per-tick water
    // sub-phase timings and sim-load counters into ServerTickReport::water. The anchor is
    // a pure function of (seed, preset, tick), so run==replay determinism holds exactly as
    // in the other smoke lanes. DEFAULT false -> byte-identical to the existing lanes
    // (no new reads, no anchor change).
    bool water_smoke = false;
    // Workload input only; dormant unless the session host authority profile is enabled.
    bool simulation_smoke = false;
    // Heavy exercises regional persistence with a live spawn anchor when there are no
    // avatars. Its creature roster needs durable identities even on the first tick.
    bool heavy_snapshot = false;
    RegionalCadenceSelection regional_cadence_workload{}; // Explicit distributed smoke inputs.
    bool regional_diagnostics = false; // Independent observation toggle for parity checks.
    bool sim_residency = false;        // Only scan payloads for explicit residency profiles.
    bool sim_budget = false; // Opt-in simulation stage observation; default artifact unchanged.
    // Applied via GameSession::SetRegionSchedulerConfig right after the root path is set, so it
    // takes effect for the fresh world Boot() creates. A loaded ledger must match an explicit
    // override; empty restores persisted settings, or defaults when no ledger exists.
    std::optional<Luminumbra::world::RegionSchedulerConfig> region_scheduler;
    // Sessions that players can join use the Balanced plan when this is empty, and refuse a
    // plan without exact bodies of the common controller.
    std::optional<ServerBodyPlan> body_plan;
    // Hosts a session that players can join while the world runs. The roster of a saved
    // world is cut to avatar_count: guests of an earlier host process have no membership.
    // Needs active regions. Unset, no session class is created.
    std::optional<Net::SessionJoinLimits> session_host;
    // The race of the host's own avatars, a startable id of data/common/game/races.json. Empty
    // or unknown gives the first startable race, or none where there is no table.
    std::string host_character;
    // Boot only prepares an isolated world that RestoreSession replaces with the host's.
    bool joins_session = false;
    // What the players of a session can plant. Empty means the bundled species. The host and
    // every joining process need the same files.
    std::filesystem::path species_directory;
    // Runs before any tick or restore, so that game state travels with a checkpoint. The
    // host and every joining process need the same modules. False refuses the boot.
    std::function<bool(world::GameSession&)> register_modules;
};

// Exclusive host-thread totals. Simulation and streaming contain narrower
// intervals. Subtract these at the point of observation, once per tick.
struct ServerTickTiming {
    std::uint64_t ticks = 0;
    double physics_ms = 0.0;
    double simulation_ms = 0.0;
    double body_step_ms = 0.0;
    double terrain_ms = 0.0;
    double water_ms = 0.0;
    double activation_ms = 0.0;
    double replication_ms = 0.0;
    double autosave_ms = 0.0;
    // Smoke captures one combined checkpoint after the timed loop.
    double replay_checkpoint_ms = 0.0;

    void AddSimulation(double elapsed_ms, const world::SimulationTickTiming& nested) {
        physics_ms += nested.physics_ms;
        body_step_ms += nested.body_step_ms;
        water_ms += nested.water_ms;
        simulation_ms +=
            std::max(0.0, elapsed_ms - nested.physics_ms - nested.body_step_ms - nested.water_ms);
    }

    void AddStreaming(double update_ms, double water_update_ms, double wait_ms, double sync_ms) {
        const double water = std::clamp(water_update_ms, 0.0, update_ms);
        terrain_ms += update_ms - water;
        water_ms += water + sync_ms;
        activation_ms += wait_ms;
    }

    // In ServerStage order. The terminal checkpoint is not a per-tick stage.
    [[nodiscard]] ServerStageMs StageTotals() const {
        return {physics_ms,
                simulation_ms,
                body_step_ms,
                terrain_ms,
                water_ms,
                activation_ms,
                replication_ms,
                autosave_ms};
    }

    [[nodiscard]] double OtherMs(double wall_ms) const {
        return std::max(0.0,
                        wall_ms - physics_ms - simulation_ms - body_step_ms - terrain_ms -
                            water_ms - activation_ms - replication_ms - autosave_ms);
    }
};

struct ServerTickReport {
    ServerTickTiming timing;
    ServerStageTelemetry stage_telemetry;
    std::optional<RegionalCadenceDiagnostics> regional_cadence;
    std::uint64_t ticks_executed = 0;
    std::uint64_t frames_executed = 0;
    bool region_fault = false;
    std::string region_fault_message;
    // Counts completions collected in this batch, including explicit drains into it.
    std::uint64_t autosave_passes = 0;
    std::uint64_t autosave_writes = 0;
    double simulated_seconds = 0.0;
    double wall_seconds = 0.0;
    // main-thread blocking-wait instrumentation. Time the main thread spends
    // BLOCKED in the per-tick streaming barrier — since activation queue this is activate_due
    // (ServerWorldRunner.cpp:613), which replaced the old per-tick wait_for_streaming_jobs
    // drain; it is the latency the activation queue targets. Percentiles over the per-tick
    // samples (ms). Observability only; never feeds world_hash (wall-clock, like wall_seconds).
    double main_wait_p50_ms = 0.0;
    double main_wait_p95_ms = 0.0;
    double main_wait_p99_ms = 0.0;
    double main_wait_max_ms = 0.0;
    double main_wait_total_ms = 0.0;

    // water-smoke telemetry (populated only when config.water_smoke; wall-clock +
    // debug counters, observability only — never feeds world_hash). Percentiles are
    // over the per-tick samples of WaterSystem::dbg_water_timings().
    struct WaterPhaseStats {
        double p50_ms = 0.0;
        double p95_ms = 0.0;
        double max_ms = 0.0;
    };
    struct WaterTelemetry {
        bool enabled = false;
        WaterPhaseStats init;
        WaterPhaseStats sim;
        WaterPhaseStats seam;
        WaterPhaseStats bookkeeping;
        WaterPhaseStats total; // per-tick sum of the four sub-phases
        double cells_simmed_per_tick = 0.0;
        std::uint64_t cells_simmed_total = 0;
        std::size_t awake_chunks_max = 0;
        bool mass_ok = true;        // integer mass invariant held on EVERY tick
        int seam_wet_pairs_max = 0; // cross-chunk continuity non-vacuity (>0 required)
    };
    WaterTelemetry water;
    // Final results of authoritative commands, in execution order.
    std::vector<Commands::HistoryEntry> command_results;
};

// How the shutdown save ended. WorldStateSaveReport::saved cannot say this: it is also
// false when a never-edited world had nothing to write.
struct ServerShutdownResult {
    bool save_failed = false;
    // The session's first fault, including one raised after the last tick report.
    std::optional<std::string> fault_message;
};

class ServerWorldRunner {
public:
    explicit ServerWorldRunner(ServerWorldRunnerConfig config);
    ServerWorldRunner(ServerWorldRunnerConfig config,
                      const world::OwnerContinuationOptions& options);
    ~ServerWorldRunner();

    ServerWorldRunner(const ServerWorldRunner&) = delete;
    ServerWorldRunner& operator=(const ServerWorldRunner&) = delete;

    // Boots the world: JobSystem startup, GameSession create/load (headless,
    // with no client asset manifest),
    // LoadWorldState BEFORE any chunk generation (existing save chunks are
    // authoritative; generation only fills gaps), then synchronous
    // spawn-anchor streaming with collision ready around the spawn point.
    bool Boot();

    // The rest up to the replay header needs session_host or joins_session.
    // Equal for worlds that can share a session.
    [[nodiscard]] std::uint64_t SessionFingerprint() const {
        return m_sessionFingerprint;
    }
    // Host: a connection that wants to join. False when it must be closed.
    [[nodiscard]] bool AddPlayer(std::shared_ptr<Net::ILockstepTransport> link);
    [[nodiscard]] Net::SessionJoinStatus SessionStatus() const;
    // What a server list shows of a hosted session. The host's own avatars count as bots.
    [[nodiscard]] Net::ServerPopulation SessionPopulation() const;
    // Host: sizes and times of the newest checkpoint.
    struct SessionCheckpointTrace {
        std::uint64_t tick = 0;
        std::size_t chunks = 0;
        std::size_t captured_bytes = 0;
        std::size_t transfer_bytes = 0;
        std::chrono::microseconds elapsed{};
        std::string error;
    };
    [[nodiscard]] SessionCheckpointTrace SessionCheckpointReport() const;
    // Host: called with the hash of every tick that joined worlds verify. Set it after Boot.
    std::function<void(std::uint64_t tick, std::uint64_t hash)> on_session_hash;
    // For the joining side: the body of this player, its walk in -1..1, and the input that
    // carries its newest commands. Null or empty when there is none.
    [[nodiscard]] const luminumbra::body::BodyEntry* SessionBody(std::uint64_t player) const;
    [[nodiscard]] static luminumbra::body::PollInput
    SessionWalk(const luminumbra::body::BodyState& state, float x, float z);
    [[nodiscard]] static std::vector<std::uint8_t>
    EncodeSessionInput(std::span<const luminumbra::body::BodyIntentV1> commands);
    // The same with an action in front.
    [[nodiscard]] static std::vector<std::uint8_t>
    EncodeSessionInput(const world::SessionAction& action,
                       std::span<const luminumbra::body::BodyIntentV1> commands);
    // The same for a guarded action, which takes more of the input and leaves less for the
    // body commands next to it. Empty when the kind may not travel with this guard.
    [[nodiscard]] static std::vector<std::uint8_t>
    EncodeSessionInput(const world::SessionAction& action,
                       const world::SessionGuard& guard,
                       std::span<const luminumbra::body::BodyIntentV1> commands);
    // What the player carries and how its last action ended. Null before its first action.
    [[nodiscard]] const world::SessionHands* SessionActionState(std::uint64_t player) const;
    // The race a session player was given, the same in every world of the session. Empty for
    // an unknown player or a world without session players.
    [[nodiscard]] std::string SessionCharacter(std::uint64_t player) const;
    // What all players did in the newest tick.
    [[nodiscard]] std::span<const world::SessionDeed> SessionDeeds() const;
    // Joining side: continues the host's world from its checkpoint. After false the runner
    // is of no more use. scratch_parent must exist.
    [[nodiscard]] bool RestoreSession(std::string_view checkpoint,
                                      const std::filesystem::path& scratch_parent,
                                      const std::stop_token& stop = {});
    // Joining side: one host tick. Fills hash on verify. False when the world cannot follow.
    [[nodiscard]] bool ApplySessionTick(const Net::SessionTickRecord& record,
                                        bool verify,
                                        std::optional<std::uint64_t>& hash);
    // Fresh-boot recordings only. Requires tick zero and owner continuations for
    // unscheduled worlds; throws invalid_argument on a precondition violation.
    [[nodiscard]] Replay::ReplayHeader CaptureReplayHeader() const;
    // Resolves a fresh boot without creating a world or writing output.
    // Requires a nonempty seed and a roster within the descriptor bound.
    [[nodiscard]] static world::AuthorityBootDescriptor
    DescribeReplayBoot(const ServerWorldRunnerConfig& config);
    const std::string& GetBootError() const {
        return m_bootError;
    }

    // Boot water-settle exit stats and contract. Flowing worlds need not reach an all-asleep
    // fixed point (wet/dry boundary cells limit-cycle and
    // wake propagation re-wakes neighbours), so the contract that makes save/load water
    // round-trip is: FRESH boots leave zero uninitialized chunks (contract_ok) and run a
    // bounded deterministic transient budget, with exact continuation once asleep and drained;
    // LOADED boots skip the water settle entirely
    // (water paused through Boot — water_settle_skipped — the restored mid-flow state is
    // authoritative) and resume from the persisted sim-window cursor. awake > 0 at exit
    // is expected and fine. Populated by Boot; asserted by the heavy oracle.
    struct BootSettleStats {
        std::size_t water_chunks = 0;      // chunks with has_water_sim at exit
        std::size_t awake = 0;             // water chunks not asleep at exit (informational)
        std::size_t uninited = 0;          // streamed chunks never water-initialized
        int iterations = 0;                // Water settle passes actually executed.
        bool water_settle_skipped = false; // true = loaded boot (water paused, no settle)
        bool contract_ok() const {
            return uninited == 0;
        }
    };
    const BootSettleStats& GetBootSettleStats() const {
        return m_boot_settle;
    }

    // Runs exactly tick_count fixed 30 Hz simulation ticks (one per frame:
    // physics -> TickSimulation -> spawn-anchor streaming update -> streaming
    // quiesce). Returns the per-run report. Requires Boot to have succeeded.
    // A route station replaces the zero-avatar streaming anchor for this batch
    // only. It never publishes a new simulation owner.
    ServerTickReport RunFixedTicks(std::uint64_t tick_count,
                                   std::optional<Vec3> station = std::nullopt);

    // Fresh heavy workload only. Capture each edit at the same counted boundary.
    [[nodiscard]] TerrainEditRoster ApplyTerrainEdits(MaterialType material = MaterialType::Stone);

    // Deterministic hash over the in-memory streamed-chunk snapshot and water cursor
    // (WorldSaveService::world_hash; format-independent persistence hash).
    // All three hash entry points throw AuthorityCaptureRefused with the capture status
    // on refusal; combined capture leaves both outputs unchanged on refusal.
    std::string ComputeWorldHash();

    // per-system sub-hashes over the SAME streamed-chunk snapshot, for
    // desync localization, including water/cursor when only the cursor differs.
    // Zero cursors preserve legacy hashes. entities hashes the deterministic avatar snapshot
    // (empty only when no avatars are configured). Creature ecology and plants
    // have their own sub-hashes in the composite world hash.
    Persistence::WorldStreamingStateSubHashes ComputeWorldSubHashes();

    // The entities sub-hash of the state that a save carries. It leaves out the contacts of
    // the last body step: they are a result of that tick, the next tick does not read them,
    // and a world that was just loaded has none.
    std::string ComputeSavedEntitiesHash();

    //  replay checkpoint capture: computes the top-level world_hash AND
    // the per-system sub-hashes from a SINGLE quiesce + chunk snapshot (instead
    // of two independent snapshots via ComputeWorldHash + ComputeWorldSubHashes).
    // One settled-state read per checkpoint keeps the recorder's mid-run capture
    // minimal. out_world_hash and out_sub are filled together and are exactly the
    // values the separate calls would produce.
    void ComputeWorldHashAndSubHashes(std::string& out_world_hash,
                                      Persistence::WorldStreamingStateSubHashes& out_sub,
                                      ServerTickTiming* timing = nullptr);

    // What a lockstep peer exchanges at a checkpoint: the composite hash and every section,
    // including the avatars and bodies. The composite from ComputeWorldHash() alone leaves
    // the player state out, so a peer that only compared it could not see that state diverge.
    // Throws as ComputeWorldHashAndSubHashes does.
    void CaptureLockstepHashes(std::uint64_t tick, HashCheckpoint& out);

    //  heavy oracle support: persists the COMPLETE in-memory streamed-
    // chunk snapshot via WorldSaveService::save_world, regardless of the voxel
    // dirty flags used by GameSession::SaveWorldState. Used so a freshly loaded
    // session adopts exactly this chunk set and
    // the save/load round-trip is comparable. Returns the chunk count written,
    // or zero if any required writer fails. Preset/identity refusal preserves disk bytes
    // and pending state; dirty chunks are acknowledged only after metadata, plants and energy.
    std::size_t SaveFullSnapshot();

    // Owner boundary for callers that need a durable checkpoint or final counters.
    void DrainAutosave(ServerTickReport& report);

    std::size_t StreamedChunkCount();
    std::size_t LoadedChunkCount() const;
    [[nodiscard]] std::uint64_t TickCount() const;

    // gate-populated-world-replay: the id-ordered ecology sub-hash over the live
    // creature roster (empty/neutral string when no creature is spawned). Folded
    // into ComposeWorldHash as the 6th canonical term and surfaced to the gate
    // for the run==replay assertion.
    std::string ComputeEcologySubHash() const;
    // gate-populated-world-replay: live count of CreatureComponent-bearing
    // entities (for the gate's non-vacuity check: start != end => births/culls).
    [[nodiscard]] std::size_t CreatureCount() const;

    // The boot-selected smoke input, absent for ordinary server workloads.
    [[nodiscard]] const std::optional<Vec3>& SimulationSmokeAnchor() const {
        return m_simulationSmokeAnchor;
    }

    // Queues an authoritative command for the next fixed tick. The embedding host
    // authenticates the caller and supplies its permission. RunFixedTicks reports results.
    Commands::Result SubmitCommand(std::string_view line,
                                   Commands::Permission permission,
                                   Commands::EntryPoint entry = Commands::EntryPoint::Headless);

    // Modules register their tasks and commands here, between RunFixedTicks calls.
    world::GameSession* Session() {
        return m_session.get();
    }
    //  the deterministic player avatars spawned at boot (empty when
    // avatar_count == 0). Read-only view for tests/telemetry.
    const std::vector<World::PlayerAvatar>& Avatars() const {
        return m_avatars;
    }

    // Boot diagnostic: restored owners never increment the spawn-path counter.
    std::size_t SpawnedAvatarCount() const {
        return m_spawnedAvatarCount;
    }
    // Number of owner anchors gathered at the last fixed tick; excludes world residency.
    std::size_t OwnerAnchorVisitCount() const {
        return m_ownerAnchorVisits;
    }
    // Internal continuation entry points for a caller that restores owners in
    // player-ID order instead of using the existing Boot spawn path. Supply the
    // remaining frozen captures and finish the roster before stepping or spawning.
    bool CaptureAvatarOwner(std::size_t index, World::PlayerAvatarOwnerState& output) const {
        return m_session && index < m_avatars.size() &&
               m_session->CaptureAvatarOwner(m_avatars[index], index, output);
    }

    bool RestoreAvatarOwner(const World::PlayerAvatarOwnerState& state,
                            std::span<const World::PhysicsOwnerState> remaining_frozen = {}) {
        if (!m_session || m_session->GetSimulationTickCount() != 0 ||
            state.avatar.player_id != m_avatars.size()) {
            return false;
        }
        auto* physics = m_session->GetPhysicsSystem();
        if (!physics || physics->avatar_character_slot_count() != m_avatars.size() ||
            m_avatars.size() >= Systems::PhysicsSystem::kMaxRestoredAvatars) {
            return false;
        }
        m_avatars.reserve(m_avatars.size() + 1);
        World::PlayerAvatar avatar;
        std::size_t index = 0;
        if (!m_session->RestoreAvatarOwner(state, avatar, index, remaining_frozen)) {
            return false;
        }
        m_avatars.push_back(avatar);
        return true;
    }

    //  gate: the per-tick availability-set trace captured during the last
    // RunFixedTicks when config.availability_trace was set. Each entry is
    // (tick_index, digest) where digest is a deterministic FNV-1a over the sorted
    // Ready-chunk IDS (ids only — see ComputeAvailabilityDigest). Empty unless tracing was on.
    const std::vector<std::pair<std::uint64_t, std::string>>& AvailabilityTrace() const {
        return m_avail_trace;
    }

    // the per-tick (tick_index, water-state hash) trace captured during the
    // last RunFixedTicks when config.water_hash_trace was set. Empty unless tracing.
    const std::vector<std::pair<std::uint64_t, std::uint64_t>>& WaterHashTrace() const {
        return m_water_hash_trace;
    }

    Net::ReplicationServer& Replication() {
        return m_replication;
    }
    const Net::BodyWireIdentity* BodyIdentity() const {
        return m_booted && m_config.body_plan ? &m_bodyIdentity : nullptr;
    }
    // Attach only after admission. The transport outlives the registered link.
    bool AttachClient(std::uint32_t client_id, Net::ILockstepTransport* transport);
    bool SetAvatarMove(std::uint32_t client_id);
    void StopAvatarMove(std::uint32_t client_id);
    bool AttachNpc(entt::entity entity, luminumbra::body::BodyKey key);
    bool SetNpcMove(entt::entity entity, std::size_t legacy_slot, glm::vec2 wish);
    // Exactly one projection of a published tick. Non-body registry entities
    // such as arrows retain membership alongside the typed owners.
    bool BroadcastBodies();

    //  apply a player's network movement input (normalized world XZ in
    // [-1,1]) to its avatar's physics for the next tick. player_id == avatar index.
    // The caller decodes this from the replicated usercmd; persists until changed.
    void SetAvatarMove(std::uint32_t player_id, float move_x, float move_z);

    // Saves world state through WorldSaveService (incremental contract: a
    // never-edited world writes nothing) and tears the session down.
    // Called by the destructor when not invoked explicitly. Later calls do nothing
    // and return the first call's result.
    ServerShutdownResult Shutdown(world::WorldStateSaveReport* shutdown_save_report = nullptr);

private:
    void CollectAutosave(ServerTickReport& report, bool wait);
    void ServiceAutosave(ServerTickReport& report, std::uint64_t tick);
    [[nodiscard]] ServerStageWork MeasureStageWork(std::uint64_t tick) const;
    bool RefuseSessionConfig();
    bool PrepareSession();
    bool LoadPackages();
    bool OpenHostSession();
    // Reads who played in the saved world. `usable` stays false when there is nobody to take
    // up. False, with the reason in m_bootError, for a damaged record or host secret.
    bool OpenSessionRecord(std::optional<Net::SessionCredential>& secret,
                           world::SessionRecord& record,
                           bool& usable);
    // Names the owner of every body again, after players came or went.
    void SyncSessionOwners();
    // Ends hosting before m_session goes.
    void StopHostSession();
    [[nodiscard]] bool HostsSession() const;
    void MoveSessionPlayer(std::uint32_t player_id, float move_x, float move_z);
    Commands::Result SubmitSessionCommand(std::string_view line,
                                          Commands::Permission permission,
                                          Commands::EntryPoint entry);
    // Applies what players did before the step. Safe to repeat until the tick completes.
    bool OpenSessionTick();
    void CloseSessionTick();
    bool PrepareBodyPlan();
    bool BindExactBodies();
    bool ResumeBodies();
    bool SpawnBody(const World::PlayerAvatar& avatar);
    const ServerAvatarOwner* ClientOwner(std::uint32_t client_id) const;
    bool CommitBodies(std::uint64_t tick, ServerTickTiming& timing);
    Net::ReplicationServer m_replication;
    Net::BodyWireIdentity m_bodyIdentity;
    std::uint64_t m_snapshotTick = 0;
    std::string m_bootError;
    ServerWorldRunnerConfig m_config;
    std::optional<RegionalCadenceWorkload> m_regionalWorkload;
    world::OwnerContinuationOptions m_continuationOptions;
    std::uint64_t m_ownerStreamTick = 0;
    std::size_t m_spawnedAvatarCount = 0;
    std::size_t m_ownerAnchorVisits = 0;
    Vec3 m_ownerOrigin{};
    Vec3 m_ownerAnchor{};
    std::vector<Vec3> m_streamingAnchors;
    Luminumbra::JobSystem m_jobSystem;
    // Set only for session_host and joins_session. It outlives m_session, which writes to the
    // players and reads cold data from the scratch directory of the restored world.
    struct SessionParts;
    std::shared_ptr<SessionParts> m_parts;
    // m_session calls into the packages until it is destroyed.
    world::ScriptPackages m_packages;
    World::PropKinds m_propKinds;
    std::unique_ptr<world::GameSession> m_session;
    const Net::SessionTickRecord* m_sessionRecord = nullptr;
    bool m_sessionRecordApplied = false;
    std::uint64_t m_sessionFingerprint = 0;
    // Selected once at boot from fixed seam candidates; never follows presentation.
    std::optional<Vec3> m_simulationSmokeAnchor;
    std::vector<World::PlayerAvatar> m_avatars; // Deterministic player avatars.
    //  gate: per-tick (tick_index, availability digest), filled by RunFixedTicks
    // only when m_config.availability_trace is set. See AvailabilityTrace.
    std::vector<std::pair<std::uint64_t, std::string>> m_avail_trace;
    // per-tick (tick_index, water-state hash), filled by RunFixedTicks
    // only when m_config.water_hash_trace is set. See WaterHashTrace.
    std::vector<std::pair<std::uint64_t, std::uint64_t>> m_water_hash_trace;
    // Deterministic FNV-1a digest of the CURRENT settled resident-chunk availability set
    // (sorted id/state/lod/collision). Called per tick under the trace flag.
    std::string ComputeAvailabilityDigest();
    bool m_booted = false;
    bool m_shutdown = false;
    ServerShutdownResult m_shutdownResult;
    // Measure retry distance from capture even when collection happens several ticks later.
    std::uint64_t m_autosave_tick = 0;
    bool m_autosave_scheduled = false;
    bool m_autosave_retry = false;
    BootSettleStats m_boot_settle; //  settle-exit stats (see getter)
};

} // namespace Luminumbra::Server
