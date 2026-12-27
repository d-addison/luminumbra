#pragma once

#include "FarVolumeResidency.h"
#include "FarWorldSelection.h"
#include "world/FarWorldAuthorityProducer.h"
#include <algorithm>
#include <memory>
#include <nlohmann/json_fwd.hpp>
#include <optional>
#include <string>
#include <string_view>

namespace Luminumbra::Rendering {
const char* FarWorldRefusalName(FarWorldRefusal refusal) noexcept;
// One binding attempt per world epoch; independent of per-frame selection refusal.
struct FarLadderBindingReport {
    bool enabled = false, attempted = false, attached = false, refused = false;
    FarWorldRefusal refusal = FarWorldRefusal::None;
    std::string error;
    std::uint64_t epoch = 0;
    // Keep preview and shader overrides intact. After a failed attach the renderer
    // has no target, but the host has a more precise reason for that absence.
    FarWorldSelection Resolve(FarWorldSelection selection) const noexcept {
        if (refused && selection.requested == FarWorldMode::Ladder &&
            selection.refusal == FarWorldRefusal::ImmutableAuthorityUnavailable)
            selection.refusal = refusal;
        return selection;
    }
    // A refused binding always names a real reason. None is not a refusal, so a
    // caller that reaches here without one is reported as a host attach failure
    // instead of the inconsistent `refused: true` with `refusal: None`.
    void Refuse(FarWorldRefusal reason, std::string_view message) {
        if (reason == FarWorldRefusal::None)
            reason = FarWorldRefusal::HostAttachFailed;
        attached = false;
        refused = true;
        refusal = reason;
        // Host errors are retained once, bounded to 255 bytes.
        auto length = std::min(message.size(), std::size_t{255});
        // Preserve a complete UTF-8 code point when truncating host text for JSON.
        while (length < message.size() && length > 0 &&
               (static_cast<unsigned char>(message[length]) & 0xc0u) == 0x80u) {
            --length;
        }
        error.assign(message.substr(0, length));
    }
};

// Configure refusals win; a host that cannot provide the authority source after a
// successful Configure is HostAttachFailed. The host is asked only when Configure
// succeeded.
template<class AttachHost>
FarWorldRefusal FarLadderBindingRefusal(FarWorldRefusal configured, AttachHost&& attach_host) {
    if (configured != FarWorldRefusal::None)
        return configured;
    return attach_host() ? FarWorldRefusal::None : FarWorldRefusal::HostAttachFailed;
}

// Value storage only: no resource pointer, string, callback or growing container.
// Included in the renderer's integration charge. Serialization allocates only
// when a recorder/scenario explicitly requests an artifact, never at capture.
inline constexpr std::size_t kFarWorldDiagnosticTiles = 512;
// Diagnostic threshold only. A slow worker still owns its slot until reaped.
inline constexpr std::uint64_t kFarStuckBuildingFrames = 240;
struct FarWorldTierDiagnostic {
    FarVolumeTierObservation resident;
    std::size_t stuck_building = 0;
    std::uint64_t oldest_building_age_frames = 0;
    std::uint64_t evicted_range = 0, evicted_budget = 0, stale_rebuilds = 0;
    std::size_t draws = 0, indices = 0, draw_refusals = 0;
};
enum class FarWorldAuthorityKind {
    Fixture,
    Session
};
struct FarWorldHandoffDiagnosticSnapshot;
// Per-refresh measurements, absent until the refresh owner supplies them.
// These counters are observations, never admission allowances or defaults.
struct FarWorldRefreshWork {
    std::uint64_t source_read_bytes = 0, source_copied_bytes = 0, source_decode_work = 0;
    std::uint64_t capture_work = 0, admission_work = 0, admission_height_observations = 0;
    double source_ms = 0;
    // Copied samples and hashed records of an admission, not part of admission_work.
    std::uint64_t admission_records = 0;
};
struct FarWorldTileDiagnostic {
    World::FarBuildIdentity desired, built;
    World::FarVolumeCoverageIntent intent;
    World::FarVolumeRequest request;
    World::FarTileStatus coverage;
    FarVolumeEligibility eligibility = FarVolumeEligibility::Wanted;
    std::uint64_t accepted_content_identity = 0;
    World::FarVolumeNumericProfile numeric = World::FarVolumeNumericProfile::LegacySigned16;
    bool has_pair = false;
    bool water_complete = false, water_known_dry = false;
    std::uint64_t terrain_indices = 0, water_indices = 0;
};
enum class FarWorldSubmissionRefusal {
    None,
    LiveOwnershipIncomplete,
    LogicalStoreAdmission,
    BackendUnavailable,
    DrawRejected,
    IsolationSuppressed
};
struct FarWorldDiagnosticSnapshot {
    FarWorldSelection selection;
    FarWorldAuthorityKind authority_kind = FarWorldAuthorityKind::Fixture;
    std::uint64_t serving_serial = 0, target_serial = 0, submitted_water_indices = 0;
    std::uint64_t serving_committed_generation = 0, manifest_fingerprint = 0;
    bool latest_target_ready = false;
    std::optional<FarWorldRefreshWork> refresh_work;
    World::FarWorldAuthorityProducer::FrozenResult source_failure;
    FarWorldSubmissionRefusal submission_refusal = FarWorldSubmissionRefusal::None;
    std::uint64_t world_epoch = 0, frame = 0, content_identity = 0, bake_generation = 0;
    float far_plane = World::kLegacyFarPlaneMeters;
    // Absent means invalid request / no immutable fixture, never a fallback policy.
    std::optional<World::FarCaveMode> requested_cave_policy = std::nullopt;
    std::optional<World::FarCaveMode> bound_cave_policy = std::nullopt;
    World::FarVolumeNumericProfile numeric = World::FarVolumeNumericProfile::LegacySigned16;
    bool captured = false, advanced = false, submission_occurred = false;
    bool complete = true, ladder_water_available = false;
    FarWorldWaterCapability water_capability = FarWorldWaterCapability::Unavailable;
    std::array<double, 3> camera{};
    FarVolumeFrameResult upload;
    std::array<FarWorldTierDiagnostic, World::kFarTierCount> tiers{};
    std::array<FarWorldTileDiagnostic, kFarWorldDiagnosticTiles> tiles{};
    std::size_t tile_count = 0, draws = 0, indices = 0;
    // Reconstruct in place: a whole-snapshot temporary can exhaust debug stacks.
    void Reset() noexcept {
        std::destroy_at(this);
        std::construct_at(this);
    }
};
// Constant-size reporting state; coverage changes do not produce mode-transition logs.
struct FarWorldReportingState {
    FarWorldSelection selection;
    FarWorldSubmissionRefusal submission_refusal = FarWorldSubmissionRefusal::None;
    bool coverage_settled = false;
};
inline bool FarWorldReportSuppressed(const FarWorldReportingState& state) noexcept {
    return !state.selection.submit || state.submission_refusal != FarWorldSubmissionRefusal::None;
}
bool FarWorldReportChanged(const std::optional<FarWorldReportingState>& previous,
                           const FarWorldReportingState& current) noexcept;
// Terrain isolation gates the shared Legacy/Ladder submission path in the G-buffer.
FarWorldReportingState FarWorldReportState(const FarWorldDiagnosticSnapshot& snapshot,
                                           bool terrain_submission = true) noexcept;
// A paired render keeps selection/plane and disables only scheduling/submission.
constexpr FarWorldSelection FarWorldSubmissionOverride(FarWorldSelection selected,
                                                       bool submission) noexcept {
    selected.submit = selected.submit && submission;
    selected.advance = selected.advance && submission;
    return selected;
}
const char* FarWorldModeName(FarWorldMode mode) noexcept;
const char* FarWorldSubmissionRefusalName(FarWorldSubmissionRefusal refusal) noexcept;
// Total projection of typed producer errors; handoff refusals retain their exact enum.
FarWorldRefusal
FarWorldProducerRefusal(const World::FarWorldAuthorityProducer::FrozenResult&) noexcept;
void ProjectFarWorldSessionDiagnostic(const FarWorldHandoffDiagnosticSnapshot&,
                                      World::FarVolumeNumericProfile,
                                      FarWorldDiagnosticSnapshot&) noexcept;
nlohmann::json FarWorldDiagnosticJson(const FarWorldDiagnosticSnapshot& snapshot);
// Pure readiness: the independent gate additionally checks the expected set.
// Timeout is inclusive at 90 seconds; incomplete/stale/spans never qualify.
enum class FarWorldStationRefusal {
    None,
    Timeout,
    IncompleteSnapshot,
    WrongMode,
    RendererRefused,
    SubmissionSuppressed,
    WrongPlane,
    InvalidBinding,
    NoAdvancement,
    SubmissionRefused,
    ExpectedSetMismatch,
    HorizonRefused,
    RejectedTiles,
    MissingPair,
    StaleGeneration,
    StaleBinding,
    SpanRefused,
    TierCounters,
    DrawTotals,
    MissingSubmission,
    WaterIncomplete
};
FarWorldStationRefusal CheckFarWorldStation(const FarWorldDiagnosticSnapshot& snapshot,
                                            std::span<const World::FarTileKey> expected,
                                            double elapsed_seconds) noexcept;
bool FarWorldStationReady(const FarWorldDiagnosticSnapshot& snapshot,
                          std::span<const World::FarTileKey> expected,
                          double elapsed_seconds) noexcept;
} // namespace Luminumbra::Rendering
