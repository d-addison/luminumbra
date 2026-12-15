#pragma once

// Storm quit/reload evidence capture.
//
// Two client processes share one session directory: the save phase enters an
// active storm, saves, and keeps simulating for kResumeTicks; the load phase
// restores that save, captures the restored ambience state, and simulates the
// same number of ticks. Each phase writes one artifact whose schema, snapshot
// keys and tolerances are validated by tools/perf/storm_reload_evidence.py.
//
// This module depends only on the common library (no window, no GL, no
// RuntimeScenarioConfig), so the headless storm continuity test drives the
// same capture code that the native scenario runs.

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <utility>

namespace Luminumbra::world {
class GameSession;
}

namespace Luminumbra::Client::ScenarioHarness::StormReload {

inline constexpr const char* kSchema = "luminumbra.storm_reload_phase.v1";
inline constexpr const char* kSaveArtifactName = "storm-reload-phase-save.json";
inline constexpr const char* kLoadArtifactName = "storm-reload-phase-load.json";

// Simulation ticks between the first capture and the second capture of a phase.
inline constexpr std::uint32_t kResumeTicks = 90;
// The save phase waits until every storm has been alive at least this many ticks.
inline constexpr std::uint32_t kSaveActiveAge = 120;
// Spawn epochs tried in order when seeking a successful deterministic storm draw.
inline constexpr std::uint64_t kFirstStormEpoch = 17;
inline constexpr std::uint64_t kLastStormEpoch = 48;
// Hard bound on the ticks the save phase may spend reaching an active storm.
inline constexpr std::uint32_t kMaxSaveTicks = 1024;
// Fixed sample height for every probe; the ambient fields are planar.
inline constexpr float kProbeHeight = 5.0f;
// Spacing of the fixed probes around the ambient anchor, in metres (one field cell).
inline constexpr float kProbeSpacing = 24.0f;

// Advances the session by exactly one simulation tick. Returns false on refusal.
using TickFn = std::function<bool()>;

struct PhaseResult {
    bool passed = false;
    std::string failure_reason;
    // The complete artifact, populated whether or not the phase passed.
    nlohmann::json artifact;
};

// Documented validator tolerances, written into every artifact.
[[nodiscard]] nlohmann::json Tolerances();

// Captures the wind, weather and aether ambience state that must survive a reload.
[[nodiscard]] nlohmann::json CaptureSnapshot(const Luminumbra::world::GameSession& session);

// Places the anchor owner's weather clock one tick before the given spawn epoch so
// that the next simulation tick performs that epoch's deterministic storm draw.
// Scenario and test use only: the production session exposes no such mutator.
[[nodiscard]] bool PrimeStormEpoch(Luminumbra::world::GameSession& session,
                                   std::int32_t owner_x,
                                   std::int32_t owner_z,
                                   std::uint64_t epoch);

// Region that owns the session's ambient anchor.
[[nodiscard]] std::pair<std::int32_t, std::int32_t>
AnchorOwner(const Luminumbra::world::GameSession& session);

// Enters a storm, captures, saves into session_dir, continues, and captures again.
[[nodiscard]] PhaseResult RunSavePhase(Luminumbra::world::GameSession& session,
                                       const std::filesystem::path& session_dir,
                                       const TickFn& tick,
                                       const std::string& timestamp_utc);

// Captures the restored state, then continues for kResumeTicks and captures again.
// The session must already have restored session_dir.
[[nodiscard]] PhaseResult RunLoadPhase(Luminumbra::world::GameSession& session,
                                       const std::filesystem::path& session_dir,
                                       const TickFn& tick,
                                       const std::string& timestamp_utc);

[[nodiscard]] bool WriteArtifact(const std::filesystem::path& artifact_dir,
                                 const char* file_name,
                                 const nlohmann::json& artifact);

} // namespace Luminumbra::Client::ScenarioHarness::StormReload
