#pragma once

#include "DiscoveryOptions.h"
#include "RegionalCadenceWorkload.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "luminumbra_common/simulation/SimBudgetProfile.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>

namespace Luminumbra::Systems {
struct WeatherSchedule;
}

struct ServerCliOptions {
    std::string root;
    // A folder of script packages. Empty means none.
    std::string packages_path;
    std::string systems_config_path;
    std::string preset_json_path;
    std::optional<luminumbra::core::SystemConfig> systems_config_override;
    std::optional<std::string> preset_json_override;
    // Programmatic recording workload; playback always uses the recorded header.
    std::shared_ptr<const Luminumbra::Systems::WeatherSchedule> weather_schedule;
    std::string preset = "default";
    std::string seed = "424242";
    std::string world_id;
    std::uint64_t ticks = 90;
    int surface_radius = 4;
    int collision_radius = 2;
    int test_streaming_radius_cap = 0;
    // Five minutes at the canonical 30 Hz clock; 0 disables autosave.
    std::uint64_t autosave_ticks = 9000;
    bool autosave_ticks_explicit = false;
    std::uint64_t parked_bytes_limit = 256ull * 1024ull * 1024ull;
    //  spawn N deterministic player avatars (phyllotaxis ring
    // around spawn). 0 = none (byte-identical to the zero-avatar lane). With --smoke the
    // double-run already asserts the entities sub-hash matches, so --smoke --avatars N
    // validates avatar determinism through the existing gate path.
    int avatars = 0;
    // gate-populated-world-replay: --ecology-roster spawns the fixed deterministic
    // KINEMATIC creature roster (2 predators + 6 prey, gtest Populate fixture) into
    // the headless world so the hardened ecology stack runs LIVE. With --smoke the
    // double-run asserts run==replay across ALL sub-hashes incl. the new ecology
    // term (the PopulatedWorldReplay gate). DEFAULT off (empty roster -> neutral
    // ecology sub-hash -> additive `|ecology:` suffix only).
    bool ecology_roster = false;
    bool populated_continuation = false;
    std::string residency_route;
    //  --planted-roster spawns a deterministic 6-plant roster so the smoke
    // exercises the plant sub-hash + growth + persistence end-to-end (default off ->
    // empty/neutral).
    bool planted_roster = false;
    // B' determinism harness: --smoke-moving drifts the streaming anchor deterministically each
    // tick so chunks stream IN/OUT during the run (the static smoke never does). It reproduces the
    // moving-case water determinism the boot warm-up (boot warm-up) does NOT cover. Implies
    // --smoke.
    bool moving = false;
    //  gate (runtime audit): --avail-trace captures the per-tick availability-set
    // digest in BOTH determinism runs and asserts they match per tick — the baseline a future
    // activation-queue must reproduce when it replaces the wait_for_streaming_jobs barrier.
    // Observability only (the digest mutates nothing); implies --smoke.
    bool availability_trace = false;
    bool water_hash_trace = false; //
    // water-smoke measurement workload: wet-anchor walk + water sub-phase timing
    // percentiles and sim-load counters in the smoke artifact (see
    // ServerWorldRunnerConfig::water_smoke). Observability only; implies --smoke.
    bool water_smoke = false;
    // Keep workload refusal before world/artifact creation or replay dispatch.
    [[nodiscard]] bool SupportsRegionalCadenceWorkload() const {
        return !lockstep_loopback && !heavy && !weather_bench && !aether_bench && !wind_bench &&
               !net_soak && !net_soak_client && !net_host && !net_join && !replicate &&
               mutate_replay_fixture.empty() && replay_path.empty() && record_path.empty() &&
               world_id.empty() && avatars == 0 && !ecology_roster && !planted_roster && !moving &&
               !water_smoke;
    }
    Luminumbra::Server::RegionalCadenceSelection
        regional_cadence_workload{}; // --regional-cadence-workload implies smoke.
    // Diagnostic only: 1 or 2 runs exactly one fresh smoke pass of the regional cadence workload
    // in this process and writes a pass artifact. 0 (default) is the ordinary paired smoke.
    int regional_cadence_pass = 0;
    // Empty when the pass selection is acceptable. Checked before any world or artifact exists, so
    // a single pass can never be mistaken for, or silently degrade into, a normal smoke.
    [[nodiscard]] const char* RegionalCadencePassRefusal() const {
        if (regional_cadence_pass == 0)
            return "";
        if (regional_cadence_pass != 1 && regional_cadence_pass != 2)
            return "--regional-cadence-pass requires 1 or 2";
        if (!regional_cadence_workload || !smoke || !sim_budget)
            return "--regional-cadence-pass requires --regional-cadence-workload";
        if (artifact_path.empty())
            return "--regional-cadence-pass requires --artifact";
        if (!SupportsRegionalCadenceWorkload())
            return "--regional-cadence-pass requires fresh fixed inputs without other rosters";
        if (!sim_budget_profile_path.empty() || sim_budget_profile)
            return "--regional-cadence-pass cannot enforce a budget profile";
        if (availability_trace || water_hash_trace)
            return "--regional-cadence-pass cannot carry smoke traces";
        return "";
    }
    bool sim_budget = false; // Opt-in simulation stage observation; default artifact unchanged.
    // --sim-budget-profile <path>: operator-supplied budget profile (implies --sim-budget and
    // --smoke). Parsed and validated before any world creation; never affects simulation output.
    std::string sim_budget_profile_path;
    std::optional<luminumbra::simulation::SimBudgetProfile> sim_budget_profile;
    std::uint64_t sim_budget_profile_bytes = 0;

    //  --replicate runs the authoritative server + an in-process loopback
    // ReplicationClient, broadcasts the avatar states each tick, and asserts the client
    // mirrors the server avatars (end-to-end live replication in the harness).
    bool replicate = false;
    //  spawn N server-side replicated NPC entities in --replicate (tagged
    // ReplicatedComponent, deterministic wander) to prove heterogeneous entities
    // (animals/NPCs) replicate alongside player avatars.
    int npcs = 0;
    //  fire one server-authoritative ballistic ARROW (type_id 2) in
    // --replicate -> replicates typed while in flight, reliable despawn on hit/expire.
    bool arrow = false;
    bool smoke = false;
    // REAL networked multiplayer over TCP sockets (two processes). --net-host
    // listens; --net-join connects. Same replication stack as --replicate, off-loopback.
    bool net_host = false;
    bool net_join = false;
    // The IPv4 address to listen on or join. A host accepts only this computer until
    // --host names one of its network addresses, or 0.0.0.0 for every interface.
    std::string host = "127.0.0.1";
    std::uint16_t port = 27015;
    // Multi-client accept: host accepts client ids 1..clients. Each joiner passes
    // --player-id K in Hello. TCP shares one port. GNS UDP uses base_port + K - 1.
    int clients = 1;
    std::uint32_t player_id = 1;
    // Dedicated server runtime mode: --net-host --server-mode starts ticking
    // immediately, accepts late TCP clients, and keeps running after clients leave.
    bool server_mode = false;
    DiscoveryOptions discovery;
    // --session: --net-host runs a world that players join and leave at any time, and
    // --net-join simulates that world itself from the host's checkpoint and tick records.
    bool session = false;
    // --session-drops N: a joining process closes its link N times and returns.
    int session_drops = 0;
    // --session-until-empty: the host stops when --clients players have been in the world at
    // once and all have left. --ticks still ends it earlier.
    bool session_until_empty = false;
    // --allow-public-plaintext: without it a session refuses TCP peers outside the local
    // network, because TCP shows the world and a new player's credential to everybody between.
    bool allow_public_plaintext = false;
    [[nodiscard]] const char* SessionRefusal() const {
        if (!session)
            return session_drops != 0 || session_until_empty || allow_public_plaintext
                       ? "--session-drops, --session-until-empty and --allow-public-plaintext "
                         "require --session"
                       : "";
        if (net_host == net_join)
            return "--session requires either --net-host or --net-join";
        if (server_mode || udp || steam)
            return "--session runs over TCP only and has no --server-mode";
        if (!preset_json_path.empty())
            return "--session cannot use --preset-json";
        if (net_join && !world_id.empty())
            return "--session --net-join takes its world from the host";
        if (session_drops != 0 && !net_join)
            return "--session-drops requires --net-join";
        if (session_until_empty && !net_host)
            return "--session-until-empty requires --net-host";
        return "";
    }
    //   (-C1): MULTIPROCESS soak harness over real TCP.
    //   --net-soak          authoritative server: accepts up to --clients TCP peers
    //                       (one shared port), ticks at 30 Hz for --ticks, RE-ARMS the
    //                       accept on a clean leave (disconnect/reconnect under load),
    //                       and ASSERTS the sustained tick-rate + per-connection
    //                       queue-depth/snapshot-age p95 + per-client bandwidth stay
    //                       within budget over the run (non-zero exit on a breach).
    //   --net-soak-client   a driving avatar client: connects to the shared port,
    //                       streams usercmds, then disconnects + RECONNECTS --soak-cycles
    //                       times to exercise the server's reconnect-under-load path.
    bool net_soak = false;
    bool net_soak_client = false;
    int soak_cycles = 2; // reconnect cycles the soak client performs
    // use the Steamworks ISteamNetworkingSockets transport (real UDP via the
    // Steam SDK) for --net-host/--net-join instead of raw TCP. Requires the build to
    // be configured with -DLUMINUMBRA_ENABLE_STEAM=ON and the Steam client running.
    bool steam = false;
    // use the standalone GameNetworkingSockets transport (real UDP, no Steam --
    // two processes can connect on ONE machine). Requires -DLUMINUMBRA_ENABLE_GNS=ON.
    bool udp = false;
    // WindFieldDeterminism gate. Boots a world, runs N ticks
    // twice, asserts the wind sub-hash is equal across runs + stable, and times
    // the per-tick wind update (budget <= 0.15 ms at the streamed extent).
    bool wind_bench = false;
    // WeatherVisual determinism. Boots the weather core (advected by
    // the wind field), runs N ticks twice, asserts the weather sub-hash is equal
    // across runs + stable + evolves + bounded storm cells, and times the per-tick
    // weather update (budget <= 0.20 ms at the streamed extent).
    bool weather_bench = false;
    // AetherFieldDeterminism. Boots the aether field (advected by the
    // wind field), runs N ticks twice, asserts the aether sub-hash is equal
    // across runs + stable + evolves, and times the per-tick update.
    bool aether_bench = false;
    //  heavy-mode oracle: tick N, save, load into a fresh session,
    // resimulate heavy_resim ticks on BOTH, compare full + sub hashes.
    bool heavy = false;
    // --edited-terrain runs the heavy oracle with a fixed cross-chunk edit roster.
    bool edited_terrain = false;
    std::uint64_t heavy_resim = 30;
    //  session replay (LREC1):
    //   --record <path>  record every tick (inputs + 30-tick hash checkpoints).
    //   --replay <path>  boot from the stream header, feed recorded inputs, and
    //                    verify live hashes against the recorded checkpoints.
    //   --mutate-replay-fixture <path>  read an LREC1 stream and rewrite it with
    //                    ONE checkpoint hash corrupted (gate fixture for the
    //                    ReplayDivergence oracle; least-hacky in-process mutation).
    std::string record_path;
    std::string replay_path;
    std::string mutate_replay_fixture;
    std::string artifact_path;
    //  lockstep transport. --lockstep-loopback drives BOTH peers in-process over
    // LoopbackTransport (the gate path: no sockets/ports), each peer backed by its own
    // ServerWorldRunner stepping the same world; the host is the sim authority and both
    // exchange hashes at the 30-tick cadence. Fault-injection knobs (for
    // LockstepFaultInjection) prove the horizon absorbs jitter and the oracle isn't vacuous:
    //   --lockstep-delay-input N  peer 1 withholds its inputs for the first N agreed ticks
    //                             (a DELAYED + DROPPED-then-released input within horizon
    //                             tolerance); the adaptive horizon must absorb it, no desync.
    //   --lockstep-corrupt-tick T peer 1's captured hashes corrupt from tick T (a deliberate
    //                             STATE divergence like the ReplayDivergence fixture); the
    //                             oracle must HALT and dump the LREC1 at exactly T.
    bool lockstep_loopback = false;
    std::uint64_t lockstep_delay_input = 0;
    // --lockstep-drops N: both peers lose the link N times and resume the same session.
    std::uint64_t lockstep_drops = 0;
    std::uint64_t lockstep_corrupt_tick = 0;
    std::string lockstep_dump_path;
    // --crash-dir: where the crash report is written. Empty uses nonempty
    // LUMINUMBRA_CRASH_DIR, then logs/crash under the working directory.
    std::string crash_dir;
    bool parse_error = false;
};

inline std::filesystem::path ResolveServerCrashDirectory(const std::string& explicit_directory,
                                                         const char* environment_directory) {
    if (!explicit_directory.empty()) {
        return std::filesystem::path(explicit_directory);
    }
    if (environment_directory != nullptr && environment_directory[0] != '\0') {
        return std::filesystem::path(environment_directory);
    }
    return std::filesystem::path("logs") / "crash";
}

bool HasWorldPresets(const std::filesystem::path& candidate);
std::filesystem::path ResolveServerRoot(const char* argv0);
std::string RootString(const std::filesystem::path& root);
ServerCliOptions ParseOptions(int argc, char* argv[]);
