#pragma once

#include "FarVolumeGpuBackend.h"
#include "FarVolumeHandoff.h"
#include "FarVolumeResidency.h"
#include "FarWorldCaveSelection.h"
#include "FarWorldDiagnostics.h"
#include "FarWorldSelection.h"

namespace Luminumbra::Rendering {

// Render-thread-only coverage of successful terrain submissions. No GPU pointers
// escape submission. The clipped window is at most eight cells per axis per tier;
// off-window draws cannot overwrite its direct-mapped cells, even with explicit
// manifests. Full key checks prevent absent cells from aliasing resident ones.
// Storage is fixed at five tiers * 64 cells and charged with the renderer owner.
class FarWorldTerrainCoverage {
public:
    // Only immutable CPU summaries survive the draw. A missing slot clears its
    // previous occupant even if a subsequent tile maps to the same bucket.
    // std430 prefix shared by compute and deferred lighting.
    struct alignas(16) SunTiles {
        static constexpr std::size_t kCount = 64 * World::kFarTierCount;
        std::array<decltype(FarSunTile::origin_edge), kCount> origins{};
        std::array<decltype(FarSunTile::columns), kCount> heights{};
    };
    bool UpdateSunTiles(SunTiles& tiles) const noexcept;
    void Clear() noexcept;
    void Begin(const std::array<double, 3>& camera) noexcept;
    // Call only after the current, spanning allocation was successfully drawn.
    void RecordSubmitted(const FarVolumeDrawRecord& record) noexcept;
    // Five direct cell probes, independent of tree count, resident count and
    // world size. The clip/span/arrival tests mirror terrain fragment ownership.
    bool Covers(const std::array<double, 3>& position) const noexcept;

private:
    struct Entry {
        World::FarTileKey key;
        World::FarVolumeSpan span;
        FarWorldArrival arrival;
        double outer_radius = 0;
        bool present = false;
        std::shared_ptr<const FarSunTile> sun_tile;
    };
    static std::size_t Slot(std::int64_t tile_x, std::int64_t tile_z) noexcept;
    std::array<std::array<Entry, 64>, World::kFarTierCount> entries_{};
    std::array<double, 3> camera_{};
};

class FarWorldHandoffRenderer;
struct FarSessionHandoffTile;
struct FarWorldHandoffDiagnosticSnapshot;

// Explicit immutable fixture authority only. Implementations and all reachable
// data must be bounded, pure, immutable and worker safe; never wrap a mutable
// SHIELD_WorldSystem. content_identity includes numeric, cave and water semantics
// (capability, wet flags, levels and bounds). Unavailable water refuses Ladder.
// A saved-world producer requires committed-generation authority + dirty parking.
class FarWorldPristineFixture : public FarWorldWaterObservation {
public:
    virtual ~FarWorldPristineFixture() = default;
    virtual std::uint64_t content_identity() const noexcept = 0;
    virtual std::uint64_t owned_bytes() const noexcept = 0;
    virtual World::FarCaveMode caves() const noexcept {
        return World::FarCaveMode::BandLimited;
    }
    virtual World::FarVolumeNumericProfile numeric() const noexcept {
        return World::FarVolumeNumericProfile::LegacySigned16;
    }
    virtual std::optional<float> Height(std::int64_t x, std::int64_t z) const = 0;
    virtual std::optional<World::FarVolumeSample> Sample(const World::FarVolumePosition&,
                                                         float height,
                                                         std::uint32_t spacing,
                                                         World::FarCaveMode caves) const = 0;
};

struct FarWorldExperimentalLimits {
    World::FarTierBudgets budgets;
    FarVolumeResidencyLimits residency;
    FarVolumeFrameLimits frame;
    World::FarVolumeSpanLedgerLimits spans;
    std::uint64_t max_fixture_bytes = 0, build_headroom_bytes = 0;
    bool Complete() const noexcept;
};
// Uncalibrated development profile, never a qualified/default renderer preset.
// Per tier: 256 MiB including CPU/GPU overlap, 64 entries/descriptors, 2 result
// slots; 16 MiB conversion. Per frame: 2 builds/uploads, 16 MiB attempted upload.
// Fixture: 8 MiB; build headroom: 64 MiB; span [-8192,8192], maximum growth hull
// 2048 m; 512 history slots retained until rebinding, 512 wanted/scratch slots
// and at most 16 extensions per frame. History exhaustion refuses activation.
// Ownership: at most 8192 prepared candidates/3D live cells per publication,
// fixed 128 KiB logical SSBO reservation charged
// to V5 before allocation. CPU cells and metadata are included in owner storage.
// Height/density and generation/mesh work bounds are named in the implementation.
FarWorldExperimentalLimits FarWorldDevelopmentLimits() noexcept;

// Owner-thread integration. Constructing this object does not touch GL. Install
// a driver only AFTER loading GL with the exact client context current. Shutdown
// while that context is current, before JobSystem/world/window destruction.
// Fixture activation exercises unqualified transport. Live ownership and
// clip-aware arrival are integrated; ray depth qualification is a later slice.
class FarWorldRenderer {
public:
    explicit FarWorldRenderer(FarWorldMode requested = FarWorldMode::Ladder);
    ~FarWorldRenderer();
    FarWorldRenderer(const FarWorldRenderer&) = delete;
    FarWorldRenderer& operator=(const FarWorldRenderer&) = delete;
    void SetRequested(FarWorldMode requested);
    // Startup/world-entry selection. For a runtime change, the pipeline caller
    // first uses set_far_world_mode to reset temporal history between frames.
    // Changed Ladder policy drains every old build/resource and requires a new
    // immutable fixture; never relabel an already captured sampler's content.
    void SetRequestedCavePolicy(std::optional<World::FarCaveMode> requested);
    void InstallBackend(std::unique_ptr<FarVolumeGpuDriver> driver);
    FarWorldRefusal BindFixture(JobSystem& jobs,
                                std::shared_ptr<const FarWorldPristineFixture> fixture,
                                std::uint64_t world_epoch,
                                std::uint64_t bake_generation,
                                const FarWorldExperimentalLimits& limits);
    // Explicit inactive session seam. Capture uses the adapter's owning pools;
    // only immutable SessionRender images enter this binding.
    FarWorldRefusal BindSession(JobSystem& jobs,
                                std::uint64_t world_epoch,
                                World::FarCaveMode caves,
                                World::FarVolumeNumericProfile numeric,
                                const FarWorldExperimentalLimits& limits);
    // Owner-thread bounded capture and admission retains producer/world owners.
    // Optional limit callback contexts must outlive the pending attempt.
    FarHandoffAdmissionStatus
    StartSessionTarget(const std::shared_ptr<World::FarWorldAuthorityProducer>&,
                       const std::shared_ptr<const Systems::SHIELD_WorldSystem>&,
                       std::span<const FarSessionHandoffTile>,
                       const World::FarWorldAuthorityProducer::FrozenPolicy&,
                       const World::FarFrozenCaptureLimits&,
                       const World::FarFrozenCaptureWork::Counts&);
    // Owning session aliases; null when unbound or for an invalid tier.
    std::shared_ptr<World::FarVolumeMemoryPool> SessionMemoryPool(std::size_t tier) const;
    World::FarWorldAuthorityProducer::FrozenResult SessionCaptureFailure() const;
    FarWorldRefusal SessionAdmissionRefusal() const;
    // Refresh refusal is independent of handoff admission and survives its pumps.
    void SetSessionRefresh(FarWorldRefusal refusal,
                           const World::FarWorldAuthorityProducer::FrozenResult& failure,
                           const FarWorldRefreshWork& work);
    FarHandoffAdmissionPump PumpAdmission(std::uint64_t budget);
    FarHandoffAdmissionStatus CancelAdmission();
    FarHandoffAdmissionStatus AdmissionStatus() const;
    bool StageSessionTarget(const World::FarWorldAuthorityProducer& producer,
                            const Systems::SHIELD_WorldSystem& world,
                            std::span<const FarSessionHandoffTile> tiles,
                            const World::FarWorldAuthorityProducer::FrozenPolicy& policy,
                            const World::FarFrozenCaptureLimits& limits,
                            const World::FarFrozenCaptureWork::Counts& transaction_samples);
    // Explicit owner-thread retirement of idle session handoff history. Returns
    // the retired count; unbound sessions and requested Legacy are no-ops.
    // Retire first, then prune consumer history only against a captured, complete
    // SessionDiagnostic() snapshot. Never stage between retirement and pruning.
    // Pending admission pins history; complete diagnostics include idle keys
    // until that attempt completes, refuses or is cancelled.
    std::size_t RetireIdleHistory();
    // Value diagnostics only; the pointer lasts until the binding drains.
    const FarWorldHandoffDiagnosticSnapshot* SessionDiagnostic() const;
    FarWorldSelection Selection(FarWorldPurpose purpose, bool enabled = true) const noexcept;
    // Pass the pipeline's final selection so shader refusal/preview overrides
    // are reflected in effective policy. No borrowed authority is exposed.
    FarWorldCavePolicy CavePolicy(const FarWorldSelection& selection) const noexcept;
    FarWorldCavePolicy CavePolicy(FarWorldPurpose purpose, bool enabled = true) const noexcept {
        return CavePolicy(Selection(purpose, enabled));
    }
    void SetCameraHeading(double view_x, double view_z, double delta_seconds);
    // Normal scheduling: checked XZ wanted set + monotone per-key span ledgers.
    // Leaving the wanted set retains charged history until the binding drains;
    // exhaustion reports SpanHistoryExhausted without replacing wanted requests.
    // Explicit extensions are camera/anchor/sightline/durable observations.
    bool PrepareFrame(std::uint64_t frame,
                      const std::array<double, 3>& camera,
                      std::span<const World::FarVolumeCoverageSpan> extensions = {});
    // GL-free transactional manifest seam for injected qualification fixtures.
    // Complete identity must match the binding. Never advances twice for a frame.
    // Shares PrepareFrame's retained history validation and commit; refused
    // manifests change neither accepted history nor residency/charges.
    bool AdvanceFrame(std::uint64_t frame,
                      const std::array<double, 3>& camera,
                      std::span<const FarVolumeWantedRequest> requests);
    FarWorldSubmitStats Submit(const std::array<double, 3>& camera,
                               const FarWorldPrepareDraw& prepare);
    // Borrowed render-thread view; submission refreshes it before prop collection.
    const FarWorldTerrainCoverage& TerrainCoverage() const;
    // Called after the selected G-buffer submission; never for a paired replay.
    void CaptureDiagnostic(FarWorldSelection selection,
                           std::uint64_t frame,
                           const std::array<double, 3>& camera,
                           float actual_plane,
                           bool advanced,
                           std::size_t draws,
                           std::size_t indices,
                           std::uint64_t legacy_epoch = 0);
    const FarWorldDiagnosticSnapshot& Diagnostic() const noexcept {
        return diagnostic_;
    }
    // Wait only for accepted persistent cache writes; retain binding and render state.
    // This backend currently has no persistent cache writer.
    void WaitForAcceptedCacheWrites();
    void PrepareWorldSwap();
    void Shutdown();
    // Publication is independent of the culler. The pipeline feeds every prepared
    // snapshot after live GPU management; only complete masks permit submission.
    void BeginLiveOwnership(std::uint64_t frame, std::size_t limit = kFarWorldLiveCellLimit);
    bool AddLiveUpload(const FarWorldLiveUpload& upload);
    bool FinishLiveOwnership();
    const FarWorldOwnership& LiveOwnership() const noexcept;
    const FarVolumeFrameResult& LastFrame() const noexcept {
        return last_frame_;
    }
    const FarVolumeResidency* Residency() const noexcept {
        return residency_.get();
    }
    std::uint64_t world_epoch() const noexcept {
        return world_epoch_;
    }

private:
    static constexpr std::size_t kScratchSlots = kFarDrawRecordCapacity;
    struct Ledger {
        std::optional<FarVolumeWantedRequest> accepted;
        World::FarVolumeSpanLedger span;
    };
    void CheckOwner() const;
    void Drain();
    FarWorldRefusal ExtendLedger(const World::FarTileKey& key,
                                 float camera_y,
                                 std::span<const World::FarVolumeCoverageSpan> extensions,
                                 FarVolumeWantedRequest& request) const;
    bool ValidRequest(const FarVolumeWantedRequest& request,
                      World::FarVolumeSpanLedger& span) const;
    FarWorldRefusal ValidateAndRecordRequests(std::span<const FarVolumeWantedRequest> requests);
    FarWorldRefusal MakeRequests(const std::array<double, 3>& camera,
                                 std::span<const World::FarVolumeCoverageSpan> extensions,
                                 std::size_t& count);
    FarVolumeAuthorityProducer Producer() const;
    const std::thread::id owner_ = std::this_thread::get_id();
    FarWorldMode requested_;
    std::optional<World::FarCaveMode> requested_caves_ = kDefaultFarWorldCavePolicy;
    FarWorldRefusal refusal_ = FarWorldRefusal::ImmutableAuthorityUnavailable;
    bool submitting_ = false, stopping_ = false;
    std::optional<std::uint64_t> advanced_frame_;
    std::uint64_t world_epoch_ = 0, bake_generation_ = 0;
    FarWorldExperimentalLimits limits_;
    World::FarCameraMotionSmoother motion_smoother_;
    World::FarCameraMotion frame_motion_{};
    double camera_view_x_ = 0.0, camera_view_z_ = 0.0, pending_seconds_ = 0.0;
    FarVolumeFrameResult last_frame_;
    FarWorldDiagnosticSnapshot diagnostic_;
    FarWorldSubmissionRefusal submission_refusal_ = FarWorldSubmissionRefusal::None;
    std::array<FarWorldTierDiagnostic, World::kFarTierCount> diagnostic_tiers_{};
    // Fixed telemetry transition scratch is included in the integration charge.
    std::array<bool, kScratchSlots> diagnostic_old_wanted_{}, diagnostic_old_pair_{},
        diagnostic_budget_before_{};
    // Explicit destruction in Drain, then Shutdown: residency -> authority and
    // integration charges -> memory -> driver. Driver lives through GPU release.
    FarWorldRefusal refresh_refusal_ = FarWorldRefusal::None;
    World::FarWorldAuthorityProducer::FrozenResult refresh_failure_;
    std::optional<FarWorldRefreshWork> refresh_work_;
    std::unique_ptr<FarWorldHandoffRenderer> session_;
    std::optional<World::FarCaveMode> session_caves_;
    World::FarVolumeNumericProfile session_numeric_ = World::FarVolumeNumericProfile::RawFloat;
    std::unique_ptr<FarVolumeGpuDriver> driver_;
    std::unique_ptr<World::FarVolumeTierMemory> memory_;
    std::optional<World::FarVolumeMemoryLease> integration_charge_;
    std::optional<World::FarVolumeGpuLease> ownership_gpu_charge_;
    FarWorldOwnership ownership_;
    FarWorldTerrainCoverage terrain_coverage_;
    std::shared_ptr<const FarWorldPristineFixture> fixture_;
    std::unique_ptr<FarVolumeResidency> residency_;
    // Fixed history and its transactional copy are included in sizeof(*this)'s
    // integration charge. Slots are reclaimed only by Drain, never by eviction.
    std::array<Ledger, kScratchSlots> ledgers_{}, pending_ledgers_{};
    std::array<FarVolumeWantedRequest, kScratchSlots> requests_{};
    // Reserved once on binding; backing storage is included in the integration charge.
    std::vector<World::FarTileKey> wanted_;
};

bool MakeFarWorldDrawCommand(const FarVolumeDrawRecord& record,
                             const std::array<double, 3>& camera,
                             std::int32_t index_count,
                             FarWorldDrawCommand& command) noexcept;

} // namespace Luminumbra::Rendering
