#pragma once

#include "../../../include/luminumbra/core/Types.h"
#include "core/CaptureScale.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "luminumbra_common/world/WorldClock.h"
#include "nlohmann/json.hpp"
#include "rendering/DiagnosticCapture.h"
#include "rendering/TemporalSweep.h"
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace Luminumbra::Systems {
struct WeatherSchedule;
}

namespace Luminumbra::Client::ScenarioHarness {

namespace ScenarioName {
// Generate both the dispatch constants and the startup admission list from these names.
#define LUMINUMBRA_RUNTIME_SCENARIO_NAMES(X)                                                       \
    X(auto_world_smoke)                                                                            \
    X(lod_ground_smoke)                                                                            \
    X(water_visual_smoke)                                                                          \
    X(material_visual_smoke)                                                                       \
    X(skybox_visual_smoke)                                                                         \
    X(weather_visual_smoke)                                                                        \
    X(particle_emitter_determinism_smoke)                                                          \
    X(cloud_shadow_smoke)                                                                          \
    X(foliage_visual_smoke)                                                                        \
    X(precipitation_smoke)                                                                         \
    X(timeofday_sweep_smoke)                                                                       \
    X(lod_boundary_oscillation_smoke)                                                              \
    X(lod_seam_arrival_smoke)                                                                      \
    X(persistence_roundtrip_smoke)                                                                 \
    X(storm_reload_smoke)                                                                          \
    X(player_view_smoke)                                                                           \
    X(farlod_horizon_smoke)                                                                        \
    X(skinned_mesh_visual_smoke)                                                                   \
    X(creature_slice_smoke)                                                                        \
    X(window_mode_stress_smoke)                                                                    \
    X(networked_session_smoke)                                                                     \
    X(world_visual_sweep)                                                                          \
    X(forced_crash)                                                                                \
    X(perf_lever_timing)                                                                           \
    X(temporal_audit)

#define LUMINUMBRA_DECLARE_SCENARIO_NAME(name) inline constexpr std::string_view name = #name;
LUMINUMBRA_RUNTIME_SCENARIO_NAMES(LUMINUMBRA_DECLARE_SCENARIO_NAME)
#undef LUMINUMBRA_DECLARE_SCENARIO_NAME

inline constexpr std::array kKnownNames = {
#define LUMINUMBRA_SCENARIO_NAME_ENTRY(name) name,
    LUMINUMBRA_RUNTIME_SCENARIO_NAMES(LUMINUMBRA_SCENARIO_NAME_ENTRY)
#undef LUMINUMBRA_SCENARIO_NAME_ENTRY
};

#undef LUMINUMBRA_RUNTIME_SCENARIO_NAMES
} // namespace ScenarioName

// Resolve the CLI name or its environment fallback without creating outputs.
// Throws std::invalid_argument naming an unrecognized nonempty scenario.
std::string ResolveRuntimeScenario(int argc, char* argv[]);

bool HasCommandLineFlag(int argc, char* argv[], const std::string& flag);
// Value-taking options accept both --option value and --option=value, including
// an empty assignment so validation cannot confuse it with an absent option.
bool HasCommandLineOption(int argc, char* argv[], const std::string& flag);
std::string
GetCommandLineOption(int argc, char* argv[], const std::string& flag, const std::string& fallback);
// Absent options produce no value; present operands must be complete, finite
// numbers without whitespace. Only --timelapse-tod also accepts dusk (0.25).
// Invalid operands throw invalid_argument naming flag.
std::optional<float> ParseCommandLineFloatOption(int argc, char* argv[], const std::string& flag);
std::optional<std::array<float, 3>>
ParseCommandLineFloat3Option(int argc, char* argv[], const std::string& flag);
int GetCommandLineIntOption(int argc, char* argv[], const std::string& flag, int fallback);
uint64_t
GetCommandLineUInt64Option(int argc, char* argv[], const std::string& flag, uint64_t fallback);

struct RuntimePathOptions {
    std::filesystem::path runtime_root;
    std::filesystem::path save_root;
    // A folder of script packages. Empty means none.
    std::filesystem::path packages;
    Rendering::DiagnosticCaptureOptions diagnostics;
};

// Parse before asset discovery. Explicit options must be absolute and nonempty;
// the save root is created here. Invalid options throw with the option name.
RuntimePathOptions ParseRuntimePathOptions(int argc, char* argv[]);

// --- Window modes ---
// The client renders into one of these top-level window arrangements. Headless
// is a first-class mode (no GL context window is shown) that gates/servers use.
// borderless is the interactive default (monitor work-area fullscreen window).
enum class WindowMode {
    Windowed = 0, // resizable, decorated window at the requested resolution
    Borderless,   // borderless window covering the monitor work-area (default)
    Fullscreen,   // exclusive fullscreen at the monitor's native video mode
    Headless,     // hidden window / offscreen (gates + server effectively use)
};

// CLI string -> WindowMode. Unknown/empty strings return the supplied fallback.
WindowMode ParseWindowMode(const std::string& value, WindowMode fallback);
const char* WindowModeName(WindowMode mode);

// --- Capture-pin contract (, gate protection) ---
// Every pixel-ROI gate depends on captures running at exactly this size. When a
// scenario/capture run is active the harness PINS the framebuffer to this size
// regardless of --window-mode / --resolution, and records the active window
// mode + framebuffer size into each capture analysis artifact so the offline
// analysis can hard-fail if a capture ever ran at a non-pinned size.
inline constexpr int kCapturePinnedWidth = 3840;
inline constexpr int kCapturePinnedHeight = 1600;

struct RuntimeTemporalAudit {
    Rendering::TemporalAuditPlan plan;
    Rendering::TemporalSequenceBudget budget;
    Rendering::DiagnosticCaptureOptions diagnostics;
    // Runner-owned state, empty during side-effect-free startup admission.
    std::optional<Rendering::TemporalAuditSequence> sequence = std::nullopt;
    std::optional<Rendering::TemporalSequenceStep> step = std::nullopt;
    std::optional<Rendering::TemporalSequenceStep> completed = std::nullopt;
    std::filesystem::path directory{};
    std::uint64_t presentation_frames = 0;
};

// Uses the existing versioned simulation weather input, installed before world
// creation. Refuses requests outside this runtime's admitted weather contract.
Systems::WeatherSchedule BuildTemporalAuditWeatherSchedule(const RuntimeTemporalAudit& audit);

// The runner's only temporal simulation driver. Callbacks are statically bound;
// no frame delta enters this path. At most 1000 ticks can precede a presentation
// (the planner's maximum tick rate); retries and captures execute no ticks.
template<class Clock, class Tick>
Rendering::TemporalSequenceStep DriveTemporalAuditTicks(Rendering::TemporalAuditSequence& sequence,
                                                        const Clock& clock,
                                                        const Tick& tick) {
    for (unsigned remaining = 1000; remaining > 0; --remaining) {
        const auto command = sequence.next(clock());
        if (command.action != Rendering::TemporalSequenceAction::AdvanceTick) {
            return command;
        }
        const bool advanced = tick();
        sequence.acknowledge(clock(), advanced);
    }
    sequence.refuse();
    return sequence.next(clock());
}
// Resolution-relative gate-threshold scaling (kThresholdTuning* + ScalePinned*).
// Dependency-free header so the scaling math is unit-testable without GL.
// (Included here so every gate in RuntimeScenarioHarness.cpp sees the helpers.)

struct RuntimeTimingModes {
    bool render_benchmark = false;
    bool runtime_boot = false;
    bool gpu_pass_timing = false;
    bool profile_fly = false;
    bool frame_csv = false;
    bool frame_attribution = false;
};

struct RuntimeScenarioConfig {
    bool allow_software_renderer = false;
    // The client's --packages folder, for scenarios that start a host of their own.
    std::filesystem::path packages_path;
    // Empty for gameplay, visual-only captures and explicitly opted-in diagnostics.
    [[nodiscard]] std::string_view software_renderer_refusal(RuntimeTimingModes modes) const;

    std::optional<RuntimeTemporalAudit> temporal_audit;
    // Written by the scenario runner before rendering. Simulation uses only the
    // sequence driver above; held readiness renders always supply zero here.
    double temporal_presentation_delta = 0;
    bool temporal_presentation_ready = false;
    std::string scenario;
    // Mirror the admitted plan for scenario metadata; temporal_audit owns execution.
    std::optional<Rendering::TemporalAuditPlan> temporal_audit_plan;
    // Borrowed process-lifetime atomic; completed capture frames must keep
    // the optional watchdog informed without reading wall time or allocating.
    std::atomic<std::uint64_t>* capture_heartbeat = nullptr;
    std::string systems_config_path;
    std::string preset_json_path;
    std::optional<luminumbra::core::SystemConfig> systems_config_override;
    std::optional<std::string> preset_json_override;
    bool auto_create_world = false;
    bool auto_enter_world = false;
    bool no_audio = false;
    // Playback is enabled for ordinary launches; --no-audio takes precedence.
    bool enable_audio = true;
    bool audio_playback_enabled() const {
        return enable_audio && !no_audio;
    }
    bool no_ui = false;
    bool hidden_window = false;
    //  isolation/layer render mode (--isolation-layers <csv>, --isolation-backdrop
    // <void|greenscreen|checker>). Empty/"scene" = no isolation (byte-stable). Parsed
    // to an IsolationConfig (core/IsolationConfig.h) where consumed.
    std::string isolation_layers;
    std::string isolation_backdrop;
    // --no-terrain-culling disables live terrain frustum rejection for diagnostic captures.
    bool terrain_culling = true;
    //  #1b-lush: render-only foliage density multiplier for showcase/photo scenes
    // (--foliage-density-scale, default 1.0 = the biome-tracked default, gates untouched).
    float foliage_density_scale = 1.0f;
    // Number of avatars to spawn in skinned_mesh_visual_smoke as a row of
    // player stand-ins (--avatars; 0/1 = the unchanged single-rig gate behavior,
    // >=2 = a multiplayer SHOWCASE row with a widened camera). Visualization only.
    int avatars = 0;
    //   integration: drive the showcase row's render avatars through the
    // in-process replication pipeline (server->snapshot->client->interpolate) instead
    // of a scripted transform walk, so the on-screen view is literally network-driven.
    bool replicated = false;
    //  cinematic: a scripted wildlife scene -- an animal wanders to water, a human
    // shoots an arrow beside it (Jolt projectile), the splash scares the animal and it
    // flees. Reuses the skinned_mesh_visual_smoke two-creature spawn (animal + human).
    bool wildlife = false;
    // Body A paired eye and observer captures, in place of the test rig.
    bool body_views = false;
    int timed_run_seconds = 0;
    int readiness_timeout_seconds = 120;
    int horizon_radius = 12;
    int collision_radius = 4;
    // Explicit diagnostic residency bound for schema-v4 captures; 0 = uncapped.
    int benchmark_stream_radius = 0;
    int coverage_radius = 3;
    size_t min_renderable_chunks = 64;
    size_t min_collision_chunks = 9;
    uint64_t memory_watermark_mb = 0;
    std::filesystem::path artifact_dir;
    std::filesystem::path audio_telemetry_path;
    std::filesystem::path crash_dir;
    // Opt-in main-loop stall detector (--hang-watchdog-seconds N, 0 = off): when the
    // frame/shutdown heartbeat does not advance for N seconds, write a symbolized
    // main-thread stack and a minidump into crash_dir and mark the runtime state.
    int hang_watchdog_seconds = 0;
    // Persistence runtime roundtrip: which half of the roundtrip
    // this process runs ("save" or "load") and the shared session directory
    // the world snapshot travels through.
    std::string persistence_phase;
    std::filesystem::path persistence_session_dir;
    // player_view_smoke: world preset to create the automated test
    // world from (--world-preset; empty falls back to "mountains", the
    // worst-case preset for surface-span coverage).
    std::string world_preset;
    std::filesystem::path station_manifest;
    // creature_slice_smoke: root-relative path of the game
    // archetype JSON to spawn (--creature-archetype). The engine harness
    // carries no game nouns; the validator supplies the content path.
    std::string creature_archetype;
    // Skinned-mesh UV texture set: root-relative.ltex
    // paths handed to RenderPipeline::load_skinned_texture_set. Data-driven:
    // for the creature slice these are read from the creature archetype JSON;
    // for the noun-free skinned-mesh visual they default to a generic test
    // texture under data/textures/test/. Empty = keep the flat fallback.
    std::string skinned_albedo_texture;
    std::string skinned_normal_texture;

    // --- Window modes ---
    // Requested top-level window arrangement (--window-mode) and windowed-mode
    // resolution (--resolution WxH). These describe the INTERACTIVE window only;
    // when a scenario/capture run is active the framebuffer is pinned to
    // kCapturePinnedWidth x kCapturePinnedHeight regardless of these values.
    WindowMode window_mode = WindowMode::Borderless;
    int windowed_width = kCapturePinnedWidth;
    int windowed_height = kCapturePinnedHeight;

    bool active() const {
        return !scenario.empty();
    }
    bool perf_lever_timing() const {
        return scenario == ScenarioName::perf_lever_timing;
    }
    bool auto_world_smoke() const {
        return scenario == ScenarioName::auto_world_smoke;
    }
    bool lod_ground_smoke() const {
        return scenario == ScenarioName::lod_ground_smoke;
    }
    bool water_visual_smoke() const {
        return scenario == ScenarioName::water_visual_smoke;
    }
    bool material_visual_smoke() const {
        return scenario == ScenarioName::material_visual_smoke;
    }
    bool skybox_visual_smoke() const {
        return scenario == ScenarioName::skybox_visual_smoke;
    }
    bool weather_visual_smoke() const {
        return scenario == ScenarioName::weather_visual_smoke;
    }
    //  spawns the fixture particle emitter, snapshots the
    // sim-deterministic emitter descriptor set, and captures a particle render.
    bool particle_emitter_determinism_smoke() const {
        return scenario == ScenarioName::particle_emitter_determinism_smoke;
    }
    // partly-cloudy fixture; asserts the moving cast-shadow signature
    // on terrain (ROI luminance delta as a cloud-shadow edge drifts) + cloud layer
    // present in the sky.
    bool cloud_shadow_smoke() const {
        return scenario == ScenarioName::cloud_shadow_smoke;
    }
    // instanced foliage scatter. Loads the scatter set, builds the
    // deterministic per-chunk scatter over the visible live ring, samples the
    // wind field at the camera (calm vs windy phases), captures a frame and
    // snapshots the instance set so the FoliageInstancing gate can assert coverage
    // density vs the biome table, distance-fade (no foliage beyond the live ring),
    // wind-sway response (calm vs windy displacement differs), and the FoliagePass
    // GPU-timer budget.  (one-way, never writes world_hash).
    bool foliage_visual_smoke() const {
        return scenario == ScenarioName::foliage_visual_smoke;
    }
    // rain precipitation through the  particle framework, driven
    // by the replicated weather state and wind-advected (slant) from the  wind
    // field. Captures a calm vs a windy rain frame so the gate can assert precip
    // particles present AND that they slant with wind.
    bool precipitation_smoke() const {
        return scenario == ScenarioName::precipitation_smoke;
    }
    bool timeofday_sweep_smoke() const {
        return scenario == ScenarioName::timeofday_sweep_smoke;
    }
    bool lod_boundary_oscillation_smoke() const {
        return scenario == ScenarioName::lod_boundary_oscillation_smoke;
    }
    bool lod_seam_arrival_smoke() const {
        return scenario == ScenarioName::lod_seam_arrival_smoke;
    }
    bool persistence_roundtrip_smoke() const {
        return scenario == ScenarioName::persistence_roundtrip_smoke;
    }
    // Active storm quit/reload: the save phase enters a storm, saves and continues; the
    // load phase restores the same session directory and continues.
    bool storm_reload_smoke() const {
        return scenario == ScenarioName::storm_reload_smoke;
    }
    // The two-process persistence scenarios restore the shared session directory at world
    // entry in their load phase instead of the world's own save directory.
    bool restores_session_directory() const {
        return (persistence_roundtrip_smoke() || storm_reload_smoke()) &&
               persistence_phase == "load" && !persistence_session_dir.empty();
    }
    bool player_view_smoke() const {
        return scenario == ScenarioName::player_view_smoke;
    }
    bool farlod_horizon_smoke() const {
        return scenario == ScenarioName::farlod_horizon_smoke;
    }
    bool skinned_mesh_visual_smoke() const {
        return scenario == ScenarioName::skinned_mesh_visual_smoke;
    }
    bool creature_slice_smoke() const {
        return scenario == ScenarioName::creature_slice_smoke;
    }
    bool window_mode_stress_smoke() const {
        return scenario == ScenarioName::window_mode_stress_smoke;
    }
    // client renders a server-owned world over the lockstep transport.
    bool networked_session_smoke() const {
        return scenario == ScenarioName::networked_session_smoke;
    }
    //  deterministic multi-angle/time/weather/season world
    // capture matrix for orchestrator visual review.  (drives the
    // existing one-way atmospheric/foliage bridges; never writes world_hash). The
    // scenario is selected by --scenario=world_visual_sweep OR the
    // LUMINUMBRA_VISUAL_SWEEP=1 env flag (the latter mapped in
    // ParseRuntimeScenarioConfig so existing auto/server launches can opt in).
    bool world_visual_sweep() const {
        return scenario == ScenarioName::world_visual_sweep;
    }
    bool forced_crash() const {
        return scenario == ScenarioName::forced_crash;
    }

    // True for any scenario that captures pixel-ROI screenshots and therefore
    // requires the framebuffer pinned to kCapturePinnedWidth/Height. The
    // window-mode stress run toggles modes mid-run but still PINS the
    // framebuffer for its capture phase, so it is included here.
    bool requires_pinned_capture() const {
        return active();
    }

    // Capture feature selection only; producer policy is resolved separately.
    enum class FeatureProfile {
        None,
        AllFeatures
    };
    FeatureProfile capture_feature_profile = FeatureProfile::None;
};

RuntimeScenarioConfig
ParseRuntimeScenarioConfig(int argc, char* argv[], const std::filesystem::path& root_dir);

std::string TimestampUtc();
std::string TimestampForFile();

// Capture-pin metadata block embedded in every capture analysis artifact
//. The offline gate asserts pinned == true and that
// {capture_width, capture_height} == {kCapturePinnedWidth, kCapturePinnedHeight}.
nlohmann::json
CapturePinMetadata(WindowMode active_window_mode, int capture_width, int capture_height);

nlohmann::json Vec3ToJson(const Luminumbra::Vec3& value);
nlohmann::json IVec3ToJson(const Luminumbra::IVec3& value);

// --- GL debug-output runtime counters ---
// Cumulative KHR_debug message counters since boot. Incremented by the installed
// router (rendering/GlDebugOutput.cpp), read by the runtime-state
// recorder's health snapshots and by every QA analysis writer. Client-lib
// telemetry (not harness code): the shipping client records these too.
struct GLDebugRuntimeCounters {
    std::atomic<uint64_t> messages{0};
    std::atomic<uint64_t> errors{0};
    std::atomic<uint64_t> warnings{0};
    std::atomic<uint64_t> notifications{0};
};

GLDebugRuntimeCounters& GetGLDebugRuntimeCounters();

struct GLDebugRuntimeStats {
    uint64_t messages = 0;
    uint64_t errors = 0;
    uint64_t warnings = 0;
    uint64_t notifications = 0;
};

GLDebugRuntimeStats CurrentGLDebugRuntimeStats();

// Strict, side-effect-free admission shared by both launch parsers.
RuntimeScenarioConfig::FeatureProfile ParseCaptureFeatureProfile(int argc, char* argv[]);

} // namespace Luminumbra::Client::ScenarioHarness

// Temporal plan admission is independent of runtime execution capability.
namespace Luminumbra::Client::ScenarioHarness {
// Returns absent only when no temporal options were supplied. Invalid plans
// throw invalid_argument with a reason. No world or output is created.
std::optional<Rendering::TemporalAuditPlan> ParseTemporalAuditPlanOptions(int argc, char* argv[]);
// Fixed spawn site/full-frame ROI, canonical fresh-world clock, A4 staging and
// aggregate output admission. Both startup paths call this before any writes.
std::optional<RuntimeTemporalAudit> ParseTemporalAuditRuntimeOptions(int argc, char* argv[]);
// Install before world creation through GameSession's identity-bearing schedule API.
Systems::WeatherSchedule WorldVisualSweepWeatherSchedule(const Rendering::TemporalAuditPlan& plan);
// Public, GL-free runtime transport seam. Backends own physics, normal session
// ticks (which include weather), streaming and completed-frame I/O. No callback
// resets producers between samples. Static dispatch keeps per-step work O(1).
inline constexpr bool TemporalSweepClockMatches(const Rendering::TemporalAuditRequest& request,
                                                std::uint64_t actual_tick,
                                                double tick_rate,
                                                const world::WorldCalendar& calendar) {
    if (calendar.dayLengthTicks == 0 || calendar.dayLengthTicks >= (1ULL << 31) ||
        calendar.daylightDenominator == 0 || calendar.daylightDenominator > 65535 ||
        calendar.daylightNumerator == 0 ||
        calendar.daylightNumerator >= calendar.daylightDenominator) {
        return false;
    }
    const std::uint64_t denominator = 2ULL * calendar.daylightDenominator;
    const std::uint64_t dawn_numerator =
        static_cast<std::uint64_t>(calendar.dayLengthTicks) *
        (calendar.daylightDenominator - calendar.daylightNumerator);
    // First integer tick at/after the resolved crossing. Products fit uint64_t
    // under the calendar bounds above; no float-to-integer conversion.
    const auto dawn = dawn_numerator / denominator + (dawn_numerator % denominator != 0);
    const auto dusk_numerator =
        static_cast<std::uint64_t>(calendar.dayLengthTicks) * calendar.daylightNumerator +
        static_cast<std::uint64_t>(calendar.dayLengthTicks) * calendar.daylightDenominator;
    const auto dusk = dusk_numerator / denominator + (dusk_numerator % denominator != 0);
    return actual_tick == request.start_tick && tick_rate == request.ticks_per_second &&
           calendar.dayLengthTicks == request.ticks_per_day && dawn == request.dawn_tick &&
           dusk == request.dusk_tick;
}

template<typename Backend>
class WorldVisualTemporalTransport {
public:
    constexpr explicit WorldVisualTemporalTransport(Backend& backend)
        : backend_(backend) {}
    std::uint64_t actual_tick() const {
        return backend_.actual_tick();
    }
    constexpr bool advance_tick(const Rendering::TemporalSequenceStep& step) {
        return backend_.advance_simulation(step) && backend_.weather_ready(step.simulation_tick);
    }
    constexpr bool render(const Rendering::TemporalSequenceStep& step,
                          const Rendering::CaptureFeaturePolicy& policy,
                          const Rendering::WorldSweepAngle& camera,
                          bool& ready) {
        return prepare_render(step) && complete_render(step, policy, camera, ready);
    }
    constexpr bool prepare_render(const Rendering::TemporalSequenceStep& step) {
        return backend_.weather_ready(step.simulation_tick) && backend_.apply_weather(step);
    }
    constexpr bool complete_render(const Rendering::TemporalSequenceStep& step,
                                   const Rendering::CaptureFeaturePolicy& policy,
                                   const Rendering::WorldSweepAngle& camera,
                                   bool& ready) {
        return backend_.weather_ready(step.simulation_tick) &&
               backend_.render_completed(step, policy, camera, ready);
    }
    Rendering::TemporalSweepOutput capture(const Rendering::TemporalSequenceStep& step) {
        return backend_.capture(step);
    }
    Rendering::TemporalSweepOutput publish(const Rendering::TemporalSequenceStep& step) {
        return backend_.publish(step);
    }

private:
    Backend& backend_;
};

// Consume one completed app frame from the admitted runtime. Capture and
// publication acknowledge verified files through this runtime's own sequence.
template<typename Backend>
std::string RunWorldVisualTemporalSweep(RuntimeTemporalAudit& audit,
                                        Backend& backend,
                                        const Rendering::CaptureFeaturePolicy& policy) {
    using Action = Rendering::TemporalSequenceAction;
    if (!audit.sequence || !audit.step) {
        return "sweep_runtime_step_unavailable";
    }
    auto& sequence = *audit.sequence;
    if (!sequence.refusal().empty()) {
        return std::string(sequence.refusal());
    }
    const auto& command = *audit.step;
    WorldVisualTemporalTransport transport(backend);
    bool ready = false;
    if (!transport.complete_render(command, policy, Rendering::kWorldSweepAngles[0], ready)) {
        sequence.refuse();
    } else if (command.action == Action::Capture) {
        if (!ready || !transport.capture(command).success) {
            sequence.refuse();
        }
    } else if (command.action == Action::Publish) {
        if (!ready || !transport.publish(command).success) {
            sequence.refuse();
        }
    } else {
        sequence.acknowledge(transport.actual_tick(), true, ready);
    }
    return std::string(sequence.refusal());
}

// GL-free whole-sequence adapter for transports that acknowledge byte output.
template<typename Backend>
std::string RunWorldVisualTemporalSweep(const Rendering::TemporalAuditPlan& plan,
                                        const Rendering::TemporalSequenceBudget& budget,
                                        Backend& backend) {
    Rendering::TemporalAuditSequence admission(plan, budget);
    if (admission.next(plan.request.start_tick).action ==
        Rendering::TemporalSequenceAction::Refused) {
        return std::string(admission.refusal());
    }
    if (!backend.begin(plan, budget)) {
        return "sweep_runtime_admission_failed";
    }
    WorldVisualTemporalTransport transport(backend);
    // This path deliberately retains legacy settings. The all-features still
    // matrix refusal remains in both startup parsers; producer admission is separate.
    return Rendering::RunTemporalSweep(plan, budget, nullptr, 0, transport);
}

} // namespace Luminumbra::Client::ScenarioHarness
