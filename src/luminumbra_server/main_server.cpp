// Headless server entry point. Simulation authority
// only: links luminumbra_common and nothing client-side (no OpenGL/GLFW/
// miniaudio/imgui/RmlUi). See the ServerHeadlessHygiene ctest for the
// include boundary.
//
// Modes:
//   default        boot a world (preset or existing save id), run --ticks
//                  fixed 30 Hz simulation ticks, save on shutdown.
//   --smoke        determinism double-run (HeadlessServerTick gate): boots a
//                  fresh world twice in this one process with the same
//                  seed/preset, runs N ticks each, and emits the
//                  luminumbra.server_tick.v1 artifact asserting
//                  world_hash == world_hash_replay.
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "nlohmann/json.hpp"

#include "ServerWorldRunner.h"
#include "core/EngineVersion.h"
#include "luminumbra_common/ai/InstinctLocomotionSystem.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/InstinctComponents.h"
#include "luminumbra_common/core/CrashReport.h"
#include "luminumbra_common/core/Environment.h"
#include "luminumbra_common/core/FilesystemPath.h"
#include "luminumbra_common/core/Log.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "luminumbra_common/net/GnsTransport.h" // body #ifdef LUMINUMBRA_ENABLE_GNS
#include "luminumbra_common/net/LockstepSession.h"
#include "luminumbra_common/net/ReplicationEndpoint.h"
#include "luminumbra_common/net/ReplicationProtocol.h"
#include "luminumbra_common/net/SteamNetworkingTransport.h" // body #ifdef LUMINUMBRA_ENABLE_STEAM
#include "luminumbra_common/network/NetworkLoopbackAuthority.h"
#include "luminumbra_common/replay/ReplayStream.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/PlayerAvatar.h"
#include "luminumbra_common/world/StreamingBounds.h"
#include "luminumbra_common/world/SurfaceWorkBudget.h"

#include "luminumbra_common/systems/AetherFieldSystem.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/WeatherSystem.h"
#include "luminumbra_common/systems/WindFieldSystem.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/TerrainPresetLoader.h"
#include <cmath>
#include <entt/entt.hpp>

namespace fs = std::filesystem;

#include "ServerCliOptions.h"
#include "modes/Modes.h"
#include "modes/ServerDiscovery.h"

bool HasWorldPresets(const fs::path& candidate) {
    std::error_code ec;
    return fs::is_directory(candidate / "worlds" / "atlas" / "presets", ec);
}

// Mirrors the client's runtime-root discovery: walk the ancestors of the
// working directory and the executable directory until a directory carrying
// the world presets is found.
fs::path ResolveServerRoot(const char* argv0) {
    namespace Filesystem = Luminumbra::Filesystem;
    std::error_code ec;
    const auto executable = Filesystem::ExecutablePath(argv0);
    const fs::path starts[] = {
        fs::current_path(ec),
        executable.empty() ? fs::path() : Filesystem::AbsolutePath(executable.parent_path(), ec),
    };
    for (const fs::path& start : starts) {
        fs::path probe = start;
        while (!probe.empty()) {
            if (HasWorldPresets(probe)) {
                const fs::path canonical = fs::weakly_canonical(probe, ec);
                return ec ? probe : canonical;
            }
            const fs::path parent = probe.parent_path();
            if (parent == probe) {
                break;
            }
            probe = parent;
        }
    }
    return fs::current_path(ec);
}

// GameSession concatenates root + relative paths, so the root string carries
// a trailing separator.
std::string RootString(const fs::path& root) {
    std::string value = root.generic_string();
    if (!value.empty() && value.back() != '/') {
        value.push_back('/');
    }
    return value;
}

ServerCliOptions ParseOptions(int argc, char* argv[]) {
    ServerCliOptions options;
    auto next_value = [&](int& i) -> const char* {
        if (i + 1 >= argc) {
            LUMINUMBRA_CORE_ERROR("Missing value for argument '{}'", argv[i]);
            options.parse_error = true;
            return nullptr;
        }
        return argv[++i];
    };

    bool terrain_inputs = true;
    const auto tick_count = [&](const char* value) {
        const std::string_view digits(value);
        if (digits.empty() || digits.find_first_not_of("0123456789") != std::string_view::npos) {
            terrain_inputs = false;
        }
        return std::strtoull(value, nullptr, 10);
    };
    bool fixed_route_inputs = true;
    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        // Fixed workloads must never silently ignore a conflicting mode or override.
        const std::string_view flag(arg);
        if (flag != "--edited-terrain" && flag != "--heavy" && flag != "--smoke" &&
            flag != "--ticks" && flag != "--heavy-resim" && flag != "--root" &&
            flag != "--artifact" && flag != "--crash-dir" && flag != "--no-audio" &&
            flag != "--preset" && flag != "--seed" && flag != "--systems-config" &&
            flag != "--preset-json" && flag != "--radius" && flag != "--collision-radius" &&
            flag != "--test-streaming-radius-cap" && flag != "--autosave-ticks") {
            terrain_inputs = false;
        }
        if (flag != "--residency-route" && flag != "--root" && flag != "--artifact" &&
            flag != "--crash-dir" && flag != "--no-audio")
            fixed_route_inputs = false;
        if (std::strcmp(arg, "--wind-bench") == 0) {
            options.wind_bench = true;
        } else if (std::strcmp(arg, "--weather-bench") == 0) {
            options.weather_bench = true;
        } else if (std::strcmp(arg, "--aether-bench") == 0) {
            options.aether_bench = true;
        } else if (std::strcmp(arg, "--smoke") == 0) {
            options.smoke = true;
        } else if (std::strcmp(arg, "--populated-continuation") == 0) {
            options.populated_continuation = true;
        } else if (std::strcmp(arg, "--residency-route") == 0) {
            if (const char* v = next_value(i)) {
                if (!options.residency_route.empty() || !*v)
                    options.parse_error = true;
                options.residency_route = v;
            }
        } else if (std::strcmp(arg, "--heavy") == 0) {
            options.heavy = true;
        } else if (std::strcmp(arg, "--edited-terrain") == 0) {
            options.edited_terrain = true;
            options.heavy = true;
        } else if (std::strcmp(arg, "--heavy-resim") == 0) {
            if (const char* v = next_value(i)) {
                options.heavy_resim = tick_count(v);
            }
        } else if (std::strcmp(arg, "--record") == 0) {
            if (const char* v = next_value(i))
                options.record_path = v;
        } else if (std::strcmp(arg, "--replay") == 0) {
            if (const char* v = next_value(i))
                options.replay_path = v;
        } else if (std::strcmp(arg, "--mutate-replay-fixture") == 0) {
            if (const char* v = next_value(i))
                options.mutate_replay_fixture = v;
        } else if (std::strcmp(arg, "--lockstep-loopback") == 0) {
            options.lockstep_loopback = true;
        } else if (std::strcmp(arg, "--lockstep-delay-input") == 0) {
            if (const char* v = next_value(i))
                options.lockstep_delay_input = std::strtoull(v, nullptr, 10);
        } else if (std::strcmp(arg, "--lockstep-drops") == 0) {
            if (const char* v = next_value(i))
                options.lockstep_drops = std::strtoull(v, nullptr, 10);
        } else if (std::strcmp(arg, "--lockstep-corrupt-tick") == 0) {
            if (const char* v = next_value(i))
                options.lockstep_corrupt_tick = std::strtoull(v, nullptr, 10);
        } else if (std::strcmp(arg, "--lockstep-dump") == 0) {
            if (const char* v = next_value(i))
                options.lockstep_dump_path = v;
        } else if (std::strcmp(arg, "--systems-config") == 0) {
            if (const char* v = next_value(i)) {
                options.systems_config_path = v;
                options.parse_error = options.parse_error || options.systems_config_path.empty();
            }
        } else if (std::strcmp(arg, "--preset-json") == 0) {
            if (const char* v = next_value(i)) {
                options.preset_json_path = v;
                options.parse_error = options.parse_error || options.preset_json_path.empty();
            }
        } else if (std::strcmp(arg, "--root") == 0) {
            if (const char* v = next_value(i))
                options.root = v;
        } else if (std::strcmp(arg, "--preset") == 0) {
            if (const char* v = next_value(i))
                options.preset = v;
        } else if (std::strcmp(arg, "--seed") == 0) {
            if (const char* v = next_value(i)) {
#if defined(_WIN32)
                // The narrow value only proves presence; the seed is re-read as UTF-16.
                static_cast<void>(v);
                const auto utf8_seed =
                    Luminumbra::world::WorldSeedFromWindowsCommandLine(GetCommandLineW(), argc, i);
                if (!utf8_seed) {
                    LUMINUMBRA_CORE_ERROR("--seed requires valid Unicode text of at most 4 KiB "
                                          "in UTF-8 and matching native command-line arguments");
                    options.parse_error = true;
                } else {
                    options.seed = *utf8_seed;
                }
#else
                options.seed = v;
#endif
            }
        } else if (std::strcmp(arg, "--world-id") == 0) {
            if (const char* v = next_value(i))
                options.world_id = v;
        } else if (std::strcmp(arg, "--ticks") == 0) {
            if (const char* v = next_value(i)) {
                options.ticks = tick_count(v);
            }
        } else if (std::strcmp(arg, "--radius") == 0) {
            if (const char* v = next_value(i))
                options.parse_error =
                    !Luminumbra::World::TryParseSurfaceRadius(v, options.surface_radius) ||
                    options.parse_error;
        } else if (std::strcmp(arg, "--collision-radius") == 0) {
            if (const char* v = next_value(i))
                options.parse_error =
                    !Luminumbra::World::TryParseSurfaceRadius(v, options.collision_radius) ||
                    options.parse_error;
        } else if (std::strcmp(arg, "--test-streaming-radius-cap") == 0) {
            if (const char* v = next_value(i))
                options.test_streaming_radius_cap = std::atoi(v);
        } else if (std::strcmp(arg, "--autosave-ticks") == 0) {
            if (const char* v = next_value(i)) {
                options.autosave_ticks = tick_count(v);
                options.autosave_ticks_explicit = true;
            }
        } else if (std::strcmp(arg, "--parked-bytes-limit") == 0) {
            if (const char* v = next_value(i))
                options.parked_bytes_limit = std::strtoull(v, nullptr, 10);
        } else if (std::strcmp(arg, "--avatars") == 0) {
            if (const char* v = next_value(i))
                options.avatars = std::atoi(v);
        } else if (std::strcmp(arg, "--ecology-roster") == 0) {
            options.ecology_roster = true;
        } else if (std::strcmp(arg, "--planted-roster") == 0) {
            options.planted_roster = true;
        } else if (std::strcmp(arg, "--smoke-moving") == 0) {
            options.smoke = true;
            options.moving = true;
        } else if (std::strcmp(arg, "--avail-trace") == 0) {
            options.smoke = true;
            options.availability_trace = true;
        } else if (std::strcmp(arg, "--water-hash-trace") == 0) {
            // per-tick water-state hash sequence into the smoke artifact
            // (the WaterCrossBuild gate compares debug vs release sequences).
            options.smoke = true;
            options.water_hash_trace = true;
        } else if (std::strcmp(arg, "--regional-cadence-workload") == 0) {
            options.smoke = true;
            options.sim_budget = true;
            options.regional_cadence_workload = true;
        } else if (std::strcmp(arg, "--regional-cadence-anchors") == 0) {
            const char* value = next_value(i);
            if (!value || !options.regional_cadence_workload.SetAnchors(value)) {
                LUMINUMBRA_CORE_ERROR("--regional-cadence-anchors requires one of 1, 8, 32, 64");
                options.parse_error = true;
            }
        } else if (std::strcmp(arg, "--regional-cadence-pass") == 0) {
            const char* value = next_value(i);
            if (value && std::strcmp(value, "1") == 0) {
                options.regional_cadence_pass = 1;
            } else if (value && std::strcmp(value, "2") == 0) {
                options.regional_cadence_pass = 2;
            } else {
                LUMINUMBRA_CORE_ERROR("--regional-cadence-pass requires 1 or 2");
                options.parse_error = true;
            }
        } else if (std::strcmp(arg, "--sim-budget") == 0) {
            options.smoke = true;
            options.sim_budget = true;
        } else if (std::strcmp(arg, "--sim-budget-profile") == 0) {
            // A profile only constrains the sim_budget artifact, which exists only in smoke.
            options.smoke = true;
            options.sim_budget = true;
            if (const char* v = next_value(i)) {
                options.sim_budget_profile_path = v;
                if (options.sim_budget_profile_path.empty()) {
                    LUMINUMBRA_CORE_ERROR("--sim-budget-profile requires a non-empty path");
                    options.parse_error = true;
                }
            }
        } else if (std::strcmp(arg, "--no-audio") == 0) {
            // The headless executable has no audio subsystem.
        } else if (std::strcmp(arg, "--water-smoke") == 0) {
            // water-heavy measurement workload: wet-anchor walk + water sub-phase
            // timings/counters in the artifact (perf lane; observability only).
            options.smoke = true;
            options.water_smoke = true;
        } else if (std::strcmp(arg, "--replicate") == 0) {
            options.replicate = true;
        } else if (std::strcmp(arg, "--npcs") == 0) {
            if (const char* v = next_value(i))
                options.npcs = std::atoi(v);
        } else if (std::strcmp(arg, "--arrow") == 0) {
            options.arrow = true;
        } else if (std::strcmp(arg, "--net-host") == 0) {
            options.net_host = true;
        } else if (std::strcmp(arg, "--net-join") == 0) {
            options.net_join = true;
        } else if (std::strcmp(arg, "--steam") == 0) {
            options.steam = true;
        } else if (std::strcmp(arg, "--udp") == 0) {
            options.udp = true;
        } else if (std::strcmp(arg, "--host") == 0) {
            if (const char* v = next_value(i))
                options.host = v;
        } else if (std::strcmp(arg, "--port") == 0) {
            if (const char* v = next_value(i))
                options.port = static_cast<std::uint16_t>(std::atoi(v));
        } else if (std::strcmp(arg, "--clients") == 0) {
            if (const char* v = next_value(i))
                options.clients = std::max(1, std::atoi(v));
        } else if (std::strcmp(arg, "--player-id") == 0) {
            if (const char* v = next_value(i)) {
                options.player_id = static_cast<std::uint32_t>(std::max(1, std::atoi(v)));
            }
        } else if (std::strcmp(arg, "--server-mode") == 0) {
            options.server_mode = true;
        } else if (std::strcmp(arg, "--session") == 0) {
            options.session = true;
        } else if (std::strcmp(arg, "--session-until-empty") == 0) {
            options.session_until_empty = true;
        } else if (std::strcmp(arg, "--session-drops") == 0) {
            if (const char* v = next_value(i))
                options.session_drops = std::max(0, std::atoi(v));
        } else if (std::strcmp(arg, "--allow-public-plaintext") == 0) {
            options.allow_public_plaintext = true;
        } else if (std::strcmp(arg, "--net-soak") == 0) {
            options.net_soak = true;
        } else if (std::strcmp(arg, "--net-soak-client") == 0) {
            options.net_soak_client = true;
        } else if (std::strcmp(arg, "--soak-cycles") == 0) {
            if (const char* v = next_value(i))
                options.soak_cycles = std::max(1, std::atoi(v));
        } else if (std::strcmp(arg, "--artifact") == 0) {
            if (const char* v = next_value(i))
                options.artifact_path = v;
        } else if (std::strcmp(arg, "--crash-dir") == 0) {
            if (const char* v = next_value(i))
                options.crash_dir = v;
        } else if (!options.discovery.Parse(
                       arg, [&] { return next_value(i); }, options.parse_error)) {
            LUMINUMBRA_CORE_ERROR("Unknown argument '{}'", arg);
            options.parse_error = true;
        }
    }
    if (options.edited_terrain &&
        (!terrain_inputs || options.artifact_path.empty() || options.seed.empty() ||
         options.ticks == 0 || options.ticks > 54000 || options.heavy_resim == 0 ||
         options.heavy_resim > 54000 ||
         (options.autosave_ticks_explicit && options.autosave_ticks != 0))) {
        LUMINUMBRA_CORE_ERROR(
            "Edited terrain requires a fresh heavy run, 1 to 54000 ticks per leg, "
            "no autosaves and --artifact");
        options.parse_error = true;
    }
    if (!options.residency_route.empty() && !fixed_route_inputs) {
        LUMINUMBRA_CORE_ERROR("The residency route requires standalone fixed inputs");
        options.parse_error = true;
    }
    if (!options.regional_cadence_workload.Valid()) {
        LUMINUMBRA_CORE_ERROR("--regional-cadence-anchors requires --regional-cadence-workload");
        options.parse_error = true;
    }
    if (const std::string refusal = options.discovery.Refusal(options); !refusal.empty()) {
        LUMINUMBRA_CORE_ERROR("{}", refusal);
        options.parse_error = true;
    }
    if (const std::string refusal = options.RegionalCadencePassRefusal(); !refusal.empty()) {
        LUMINUMBRA_CORE_ERROR("{}", refusal);
        options.parse_error = true;
    }
    if (const std::string refusal = options.SessionRefusal(); !refusal.empty()) {
        LUMINUMBRA_CORE_ERROR("{}", refusal);
        options.parse_error = true;
    }
    return options;
}

// Refuses incompatible smoke diagnostics and validates --sim-budget-profile before boot.
// Returns 0 for accepted options, 2 for incompatible flags or an unreadable/refused profile.
int LoadSimBudgetProfileOption(ServerCliOptions& options) {
    if (options.sim_budget_profile_path.empty() && !options.regional_cadence_workload) {
        return 0;
    }
    // Only the smoke lane evaluates a profile; refuse modes that dispatch earlier or elsewhere
    // rather than accepting the flag and silently not enforcing it.
    if (!options.mutate_replay_fixture.empty() || options.lockstep_loopback ||
        !options.replay_path.empty() || !options.record_path.empty() || options.heavy ||
        options.weather_bench || options.aether_bench || options.wind_bench || options.net_soak ||
        options.net_soak_client || options.net_host || options.net_join || options.replicate) {
        LUMINUMBRA_CORE_ERROR("Smoke diagnostic flags require the standalone smoke lane");
        return 2;
    }
    if (options.regional_cadence_workload && !options.SupportsRegionalCadenceWorkload()) {
        LUMINUMBRA_CORE_ERROR(
            "Regional workload requires fresh fixed inputs without other rosters");
        return 2;
    }
    if (options.sim_budget_profile_path.empty())
        return 0;
    const std::string& path = options.sim_budget_profile_path;
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        LUMINUMBRA_CORE_ERROR("sim-budget-profile unreadable: cannot open '{}'", path);
        return 2;
    }
    // One byte past the limit lets the parser report TooLarge for oversized files.
    std::string text(luminumbra::simulation::kMaxProfileBytes + 1, '\0');
    in.read(text.data(), static_cast<std::streamsize>(text.size()));
    if (in.bad() || (in.fail() && !in.eof())) {
        LUMINUMBRA_CORE_ERROR("sim-budget-profile unreadable: read failed for '{}'", path);
        return 2;
    }
    text.resize(static_cast<std::size_t>(in.gcount()));
    luminumbra::simulation::ProfileParse parsed =
        luminumbra::simulation::ParseSimBudgetProfile(text);
    if (parsed.error != luminumbra::simulation::ProfileError::None) {
        LUMINUMBRA_CORE_ERROR("sim-budget-profile refused: {}: {}",
                              luminumbra::simulation::ProfileErrorName(parsed.error),
                              parsed.detail);
        return 2;
    }
    options.sim_budget_profile = std::move(parsed.profile);
    options.sim_budget_profile_bytes = static_cast<std::uint64_t>(text.size());
    return 0;
}

int main(int argc, char* argv[]) {
    if (luminumbra::core::PrintEngineVersionIfRequested(
            argc, argv, luminumbra::core::SimulationIdentityValues::kAuthorityRulesRevision)) {
        return 0;
    }
    Log::Init();
    LUMINUMBRA_CORE_INFO("Luminumbra headless server {}", luminumbra::core::kEngineVersionString);

    ServerCliOptions options = ParseOptions(argc, argv);
    if (options.parse_error) {
        LUMINUMBRA_CORE_ERROR(
            "Usage: luminumbra_server_app [--smoke] [--populated-continuation] [--water-smoke] "
            "[--residency-route <full|slice|full-control|slice-control>] "
            "[--sim-budget] [--no-audio] "
            "[--sim-budget-profile <path>] [--regional-cadence-workload "
            "[--regional-cadence-anchors <1|8|32|64>] [--regional-cadence-pass <1|2> "
            "--artifact <path>]] "
            "[--heavy [--heavy-resim <n>]] [--edited-terrain --artifact <path>] "
            "[--record <path>] [--replay <path>] [--mutate-replay-fixture <path>] "
            "[--lockstep-loopback [--lockstep-delay-input <n>] [--lockstep-drops <n>] "
            "[--lockstep-corrupt-tick <t>] "
            "[--lockstep-dump <path>]] "
            "[--root <path>] [--preset <name>] [--systems-config <path>] [--preset-json <path>] "
            "[--seed <seed>] [--world-id <id>] [--ticks <n>] [--radius <chunks>] "
            "[--collision-radius <chunks>] [--autosave-ticks <n>] [--parked-bytes-limit <bytes>] "
            "[--clients <n>] "
            "[--player-id <id>] [--server-mode] [--session [--session-drops <n>] "
            "[--session-until-empty] [--allow-public-plaintext]] "
            "[--lan-announce] [--lan-discover] "
            "[--server-name <name>] [--world-name <name>] [--discovery-interface <ipv4>] "
            "[--discovery-port <port>] "
            "[--directory <ipv4:port> --directory-token-file <path> [--directory-plaintext]] "
            "[--crash-dir <path>] [--artifact <path>] "
            "(parked chunks also capped at {})",
            Luminumbra::World::kMaxParkedChunks);
        return 2;
    }
    if (const int profile_status = LoadSimBudgetProfileOption(options); profile_status != 0) {
        return profile_status;
    }

    {
        const auto crash_dir_environment =
            Luminumbra::Core::ReadEnvironment("LUMINUMBRA_CRASH_DIR");
        const fs::path crash_dir = ResolveServerCrashDirectory(
            options.crash_dir, crash_dir_environment ? crash_dir_environment->c_str() : nullptr);
        if (luminumbra::crash::InstallCrashCapture(crash_dir, "luminumbra_server_app")) {
            LUMINUMBRA_CORE_INFO("Crash report path: {}",
                                 luminumbra::crash::CrashReportPath().string());
        } else {
            LUMINUMBRA_CORE_ERROR("Could not install crash capture in '{}'", crash_dir.string());
        }
    }

    if (options.root.empty()) {
        options.root = RootString(ResolveServerRoot(argc > 0 ? argv[0] : nullptr));
    } else {
        options.root = RootString(fs::path(options.root));
    }
    LUMINUMBRA_CORE_INFO("Server runtime root: {}", options.root);

    // Resolve explicit overrides once, before dispatch, so every run and peer uses the
    // same snapshot. Relative override paths are relative to the working directory.
    std::string override_error;
    if (!options.systems_config_path.empty()) {
        luminumbra::core::SystemConfig config;
        if (!luminumbra::core::SystemConfig::TryLoadFromFile(
                options.systems_config_path, config, override_error)) {
            LUMINUMBRA_CORE_ERROR("--systems-config: {}", override_error);
            return 2;
        }
        options.systems_config_override = std::move(config);
    }
    if (!options.preset_json_path.empty()) {
        std::string json_text;
        if (!Luminumbra::world::LoadTerrainPresetOverride(options.preset_json_path,
                                                          fs::path(options.root) / "data",
                                                          json_text,
                                                          override_error)) {
            LUMINUMBRA_CORE_ERROR("--preset-json: {}", override_error);
            return 2;
        }
        options.preset_json_override = std::move(json_text);
    }

    if (!options.residency_route.empty()) {
        return RunMovingResidency(options);
    }
    if (options.populated_continuation) {
        if (!options.SupportsRegionalCadenceWorkload() || options.regional_cadence_workload ||
            options.sim_budget || options.smoke)
            return 2;
        return RunPopulatedContinuation(options);
    }
    if (!options.mutate_replay_fixture.empty()) {
        return RunMutateReplayFixture(options);
    }
    if (options.lockstep_loopback) {
        return RunLockstepLoopback(options);
    }
    if (!options.replay_path.empty()) {
        return RunReplay(options);
    }
    if (!options.record_path.empty()) {
        return RunRecord(options);
    }
    if (options.heavy) {
        return RunHeavy(options);
    }
    if (options.weather_bench) {
        return RunWeatherBench(options);
    }
    if (options.aether_bench) {
        return RunAetherBench(options);
    }
    if (options.wind_bench) {
        return RunWindBench(options);
    }
    if (options.net_soak) {
        return RunNetSoak(options);
    }
    if (options.net_soak_client) {
        return RunNetSoakClient(options);
    }
    if (options.session) {
        if (options.discovery.find_lan_server && !FindLanServer(options))
            return 1;
        return options.net_host ? RunSessionHost(options) : RunSessionJoin(options);
    }
    if (options.net_host) {
        if (options.udp) {
#ifdef LUMINUMBRA_ENABLE_GNS
            return RunGnsHost(options);
#else
            LUMINUMBRA_CORE_ERROR(
                "--udp requires a build configured with -DLUMINUMBRA_ENABLE_GNS=ON");
            return 2;
#endif
        }
        if (options.steam) {
#ifdef LUMINUMBRA_ENABLE_STEAM
            return RunSteamHost(options);
#else
            LUMINUMBRA_CORE_ERROR(
                "--steam requires a build configured with -DLUMINUMBRA_ENABLE_STEAM=ON");
            return 2;
#endif
        }
        return RunNetHost(options);
    }
    if (options.net_join) {
        if (options.udp) {
#ifdef LUMINUMBRA_ENABLE_GNS
            return RunGnsJoin(options);
#else
            LUMINUMBRA_CORE_ERROR(
                "--udp requires a build configured with -DLUMINUMBRA_ENABLE_GNS=ON");
            return 2;
#endif
        }
        if (options.steam) {
#ifdef LUMINUMBRA_ENABLE_STEAM
            return RunSteamJoin(options);
#else
            LUMINUMBRA_CORE_ERROR(
                "--steam requires a build configured with -DLUMINUMBRA_ENABLE_STEAM=ON");
            return 2;
#endif
        }
        if (options.discovery.find_lan_server && !FindLanServer(options))
            return 1;
        return RunNetJoin(options);
    }
    if (options.replicate) {
        return RunReplicate(options);
    }
    return options.smoke ? RunSmoke(options) : RunServer(options);
}
