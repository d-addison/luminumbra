#pragma once

#include "DrawHistory.h"
#include "luminumbra_common/world/FarHorizon.h"
#include "luminumbra_common/world/FarWantedSet.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <utility>

namespace Luminumbra::Rendering {

// Shared with the far renderer's bounded wanted/draw scratch (512 slots).
inline constexpr std::size_t kFarDrawRecordCapacity = 512;

enum class FarWorldMode {
    Legacy,
    Ladder
};
enum class FarWorldPurpose {
    World,
    Preview,
    OffscreenPreview
};
enum class FarWorldRefusal {
    None,
    ImmutableAuthorityUnavailable,
    MissingLimits,
    BackendUnavailable,
    AdmissionFailed,
    InvalidRequests,
    SpanRejected,
    PreviewOverride,
    OffscreenSuppressed,
    SpanHistoryExhausted,
    ShaderProgramUnavailable,
    InvalidCavePolicy,
    CavePolicyMismatch,
    WaterUnavailable,
    WaterSpanRefused,
    HostAttachFailed
};

constexpr FarWorldMode RequestedFarWorldMode(bool enabled) noexcept {
    return enabled ? FarWorldMode::Ladder : FarWorldMode::Legacy;
}
constexpr float FarWorldPlane(FarWorldMode mode) noexcept {
    return mode == FarWorldMode::Ladder ? World::kFarPlaneMeters : World::kLegacyFarPlaneMeters;
}
struct FarWorldSelection {
    FarWorldMode requested = FarWorldMode::Legacy;
    FarWorldMode effective = FarWorldMode::Legacy;
    FarWorldRefusal refusal = FarWorldRefusal::None;
    bool advance = true, submit = true;
};
// Retained default/preview compatibility. Requested Ladder may still select
// Legacy after refusal; effective Ladder never receives a Legacy runtime owner.
template<class LegacyOwner>
constexpr LegacyOwner* LegacyFarWorldCompatibility(const FarWorldSelection& selection,
                                                   LegacyOwner* owner) noexcept {
    return selection.effective == FarWorldMode::Legacy ? owner : nullptr;
}

// The preview's historical enable hook belongs only to compatibility. Selected
// Ladder suppression uses the submission override, preserving its frame/policy.
constexpr FarWorldSelection ApplyLegacyFarWorldEnable(FarWorldSelection selection,
                                                      bool enabled) noexcept {
    if (selection.effective == FarWorldMode::Legacy && !enabled) {
        selection.advance = false;
        selection.submit = false;
    }
    return selection;
}
FarWorldSelection SelectFarWorld(FarWorldMode requested,
                                 FarWorldPurpose purpose,
                                 FarWorldRefusal prerequisite,
                                 bool enabled = true) noexcept;

// The Ladder callback republishes selection after preparation. A refusal must
// advance effective Legacy in this frame, while a successful Ladder frame never
// advances Legacy. Callbacks run at most once each, without owned storage or GL.
template<class LegacyAdvance, class LadderAdvance>
void AdvanceSelectedFarWorld(const FarWorldSelection& selection,
                             LegacyAdvance&& legacy,
                             LadderAdvance&& ladder) {
    if (!selection.advance)
        return;
    if (selection.effective == FarWorldMode::Legacy) {
        legacy();
        return;
    }
    ladder();
    if (selection.advance && selection.effective == FarWorldMode::Legacy)
        legacy();
}

// Values only. The backend consumes the allocation synchronously; a pass never
// receives or retains a borrowed resource pointer. Origin subtraction happens
// in double before narrowing.
struct FarWorldDrawCommand {
    // The combined tile keeps water at the tail of its index buffer. Classify
    // each surface even when one indirect command submits both ranges.
    HistoryClass history_class(std::uint32_t index_offset) const {
        const auto count = static_cast<std::uint64_t>(index_count);
        return index_offset < count && count - index_offset <= diagnostic_water_indices
                   ? HistoryClass::Water
                   : HistoryClass::Rigid;
    }

    World::FarBuildIdentity diagnostic_identity{};
    std::array<std::int64_t, 2> diagnostic_span{};
    std::uint64_t diagnostic_water_indices = 0;
    std::array<float, 3> relative_origin{}, world_origin{};
    double horizontal_outer_clip_meters = 0, view_ray_bias_meters = 0;
    std::int32_t index_count = 0;
    float tile_edge_meters = 0, finer_outer_radius_meters = 0;
    bool arrival_eligible = false;
    // Child built spans minus this draw's integer Y origin, exactly representable.
    std::array<std::array<float, 2>, 4> child_local_y_spans{};
    std::array<std::int32_t, 3> origin_chunk{};
    std::array<float, 3> origin_remainder{};
    std::int32_t live_cell_count = 0;
    bool use_draw_record = false;
};
// Both uniform and record routes derive the finer clip radius from the tier,
// including ineligible tiles whose command arrival radius may be zero.
inline float FarWorldFinerOuterRadius(float tile_edge_meters) noexcept {
    for (std::size_t tier = 2; tier <= World::kFarTierCount; ++tier) {
        if (tile_edge_meters ==
            static_cast<float>(World::kFarTierTable[tier - 1].tile_edge_meters)) {
            return static_cast<float>(World::FarWantedRadiusMeters(tier - 1));
        }
    }
    return 0;
}
// Producer metadata lives only for this synchronous submission scope. The GL
// backend consumes each prepared command once; scope exit removes stale metadata.
// The capture, when present, outlives this scope.
class GBufferDiagnosticCapture;
class Shader;
class FarWorldDiagnosticDraw {
public:
    // An owned pass supplies its bound variant. Standalone draws still validate
    // the caller's current program before assigning an identity.
    explicit FarWorldDiagnosticDraw(GBufferDiagnosticCapture* capture,
                                    const Shader* variant = nullptr) noexcept;
    ~FarWorldDiagnosticDraw();
    FarWorldDiagnosticDraw(const FarWorldDiagnosticDraw&) = delete;
    FarWorldDiagnosticDraw& operator=(const FarWorldDiagnosticDraw&) = delete;
    void prepare(const FarWorldDrawCommand& command) noexcept;
    static bool Write(std::int32_t index_count) noexcept;

private:
    GBufferDiagnosticCapture* capture_;
    const Shader* variant_;
    FarWorldDiagnosticDraw* previous_;
    FarWorldDrawCommand command_{};
    bool prepared_ = false;
};

// Arbitrary callbacks can change GL state per tile. Only a pass that explicitly
// supports draw records may defer those draws and submit them together.
class FarWorldPrepareDraw {
public:
    FarWorldPrepareDraw() = default;
    template<class Callback>
    FarWorldPrepareDraw(Callback callback)
        : prepare_(std::move(callback)) {}
    explicit operator bool() const noexcept {
        return static_cast<bool>(prepare_);
    }
    bool operator()(const FarWorldDrawCommand& command) const {
        return prepare_(command);
    }
    bool allow_records = false;
    const struct FarTileVisibility* visibility = nullptr;

private:
    std::function<bool(const FarWorldDrawCommand&)> prepare_;
};
struct FarWorldSubmitStats {
    std::size_t draws = 0, indices = 0, refused = 0;
    std::uint64_t water_indices = 0;
    std::size_t mdi_commands = 0, mdi_indices = 0;
};
using FarWorldSubmitFn = std::function<FarWorldSubmitStats(const FarWorldPrepareDraw&)>;
using FarWorldLegacySubmitFn = std::function<FarWorldSubmitStats()>;
// Exactly one branch runs. Preview overrides never change the stored request.
FarWorldSubmitStats SubmitSelectedFarWorld(const FarWorldSelection& selection,
                                           const FarWorldLegacySubmitFn& legacy,
                                           const FarWorldSubmitFn& ladder,
                                           const FarWorldPrepareDraw& prepare);

} // namespace Luminumbra::Rendering
