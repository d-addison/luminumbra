#pragma once

#include "FarVolumeResidency.h"
#include "FarWorldSelection.h"
#include "world/FarWorldAuthorityProducer.h"

namespace Luminumbra::Rendering {

enum class FarHandoffAdmissionStatus {
    NotApplicable,
    Idle,
    Pending,
    Complete,
    Refused
};
struct FarHandoffAdmissionPump {
    FarHandoffAdmissionStatus status = FarHandoffAdmissionStatus::NotApplicable;
    // One preparation step, column observation, header, region or final span check.
    // Atomic publication uses the existing bounded descriptor/index commit.
    std::uint64_t work = 0;
    // The part of `work` that only copied or hashed a finished sample.
    std::uint64_t records = 0;
    // Actual indexed height reads in this pump, excluding source capture.
    std::uint64_t height_observations = 0;
};

struct FarHandoffTileInput {
    FarVolumeWantedRequest wanted;
    std::shared_ptr<const World::FarFrozenObservation> observation;
};
// Constructs the terrain/water pair from one captured image. The water bridge's
// allocation/control block is admitted in the image pool and stays charged
// through its last alias, including cancelled workers. Refusal changes nothing.
std::optional<FarHandoffTileInput>
    MakeFarHandoffTileInput(FarVolumeWantedRequest,
                            std::shared_ptr<const World::FarFrozenObservation>);
struct FarHandoffManifest {
    std::uint64_t world_epoch = 0, publication_serial = 0, committed_generation = 0;
    World::FarCaveMode caves = World::FarCaveMode::BandLimited;
    World::FarVolumeNumericProfile numeric = World::FarVolumeNumericProfile::RawFloat;
    std::span<const FarHandoffTileInput> tiles;
};
struct FarSessionHandoffTile {
    FarVolumeWantedRequest wanted;
    World::FarVolumeRequest capture;
};
enum class FarHandoffCoverageView {
    Serving,
    Target
};
enum class FarHandoffPromotion {
    None,
    InitialFallback,
    ReplacementFallback,
    FinerArrival
};
struct FarHandoffTileObservation {
    std::optional<FarVolumeWantedRequest> serving, target;
    World::FarTileStatus serving_coverage, target_coverage;
    World::FarVolumeRequest serving_built, target_built;
    FarVolumeEligibility target_eligibility = FarVolumeEligibility::Wanted;
    std::uint64_t building_age_frames = 0;
    std::optional<FarVolumeBuildStatus> target_build_failure;
    std::optional<FarVolumeUploadError> target_upload_failure;
    std::uint64_t ready_cpu_bytes = 0, ready_upload_bytes = 0;
    std::uint64_t serving_gpu_bytes = 0, staged_gpu_bytes = 0;
    // Retention views may alias one image. Whole-pool totals count it once.
    std::uint64_t serving_source_payload_bytes = 0, target_source_payload_bytes = 0;
    bool serving_water_complete = false, target_water_complete = false;
    bool serving_water_known_dry = false, target_water_known_dry = false;
    // Observation-aware comparison recorded before stripping water handles.
    bool serving_older_than_target = false;
    std::uint64_t serving_terrain_indices = 0, serving_water_indices = 0;
    std::uint64_t target_terrain_indices = 0, target_water_indices = 0;
};
struct FarHandoffState {
    std::uint64_t world_epoch = 0, committed_generation = 0;
    std::uint64_t serving_committed_generation = 0;
    std::uint64_t serving_serial = 0, target_serial = 0, promotions = 0;
    FarHandoffPromotion last_promotion = FarHandoffPromotion::None;
    bool awaiting_initial_fallback = false, awaiting_replacement_fallback = false;
};
using FarHandoffObservationVisitor = void (*)(void*,
                                              const World::FarTileKey&,
                                              const FarHandoffTileObservation&);

// Owner-thread companion; the fixture residency controller is independent.
// One queue/result allowance and memory domain per tier serves both generations.
// entry_slots bounds the serving/target union, every manifest and key history.
// Idle history survives range removal until explicit retirement or slot reuse;
// descriptor reuse starts a new residency for that safely retired key. Global
// epoch/publication/generation checks survive every descriptor reuse.
// Capture inputs in this domain: use shared pool aliases whose owner outlives
// the controller and all external observation aliases. Water bridges and their
// shared control blocks must also be admitted by the producer before allocation.
// Borrowed draw resources cannot escape a visitor. Unbind GPU state before any
// mutating call that can retire a pair. No callback may mutate/reenter this owner.
class FarVolumeHandoff {
public:
    FarVolumeHandoff(JobSystem&,
                     World::FarVolumeTierMemory&,
                     const FarVolumeResidencyLimits&,
                     std::pmr::memory_resource* = nullptr);
    // Heap owners admit sizeof(FarVolumeHandoff) before allocation, then transfer
    // that exact same-pool token. The convenience constructor admits stack owners.
    FarVolumeHandoff(JobSystem&,
                     World::FarVolumeTierMemory&,
                     const FarVolumeResidencyLimits&,
                     World::FarVolumeMemoryLease&& control,
                     std::pmr::memory_resource* = nullptr);
    ~FarVolumeHandoff();
    FarVolumeHandoff(const FarVolumeHandoff&) = delete;
    FarVolumeHandoff& operator=(const FarVolumeHandoff&) = delete;
    bool StageTarget(const FarHandoffManifest&);
    // Retains inputs privately, bounded by the preallocated descriptor capacity
    // (512 for session capture). Starting replaces any pending attempt.
    // Start only retains capacity-bounded inputs. Pump budgets cover descriptor
    // preparation, sorting, coverage validation and every height observation.
    // A session owns the producer's frozen cursor exclusively until terminal.
    // Optional work/deadline contexts must outlive the pending transaction.
    FarHandoffAdmissionStatus StartTarget(const FarHandoffManifest&);
    FarHandoffAdmissionStatus
    StartSessionTarget(const std::shared_ptr<World::FarWorldAuthorityProducer>&,
                       const std::shared_ptr<const Systems::SHIELD_WorldSystem>&,
                       std::uint64_t world_epoch,
                       std::span<const FarSessionHandoffTile>,
                       const World::FarWorldAuthorityProducer::FrozenPolicy&,
                       const World::FarFrozenCaptureLimits&,
                       const World::FarFrozenCaptureWork::Counts&,
                       const std::shared_ptr<World::FarVolumeTierMemory>&);
    FarHandoffAdmissionPump PumpAdmission(std::uint64_t budget);
    FarHandoffAdmissionStatus CancelAdmission();
    FarHandoffAdmissionStatus AdmissionStatus() const;
    // Inactive synchronous publication seam. Compose every tile from one owned
    // source serial in the handoff's owning pools, then admit the whole manifest.
    // Any failure preserves both cohorts; AdmissionRefusal describes the attempt.
    // Image limits remain per tile. The explicit transaction sample caps include
    // every enabled layer and tile halo; at most 512 inputs are admitted.
    bool StageSessionTarget(const World::FarWorldAuthorityProducer&,
                            const Systems::SHIELD_WorldSystem&,
                            std::uint64_t world_epoch,
                            std::span<const FarSessionHandoffTile>,
                            const World::FarWorldAuthorityProducer::FrozenPolicy&,
                            const World::FarFrozenCaptureLimits&,
                            const World::FarFrozenCaptureWork::Counts& transaction_samples,
                            const std::shared_ptr<World::FarVolumeTierMemory>&);
    // Last staging attempt only; None before an attempt or after success/drain.
    // Uses selection refusal names without changing target/serving ownership.
    FarWorldRefusal AdmissionRefusal() const;
    // Precise source-read or sampling failure from the last session attempt.
    World::FarWorldAuthorityProducer::FrozenResult SessionCaptureFailure() const;
    FarVolumeAdmissionWork AdmissionWork() const;
    FarVolumeFrameResult AdvanceFrame(double camera_x,
                                      double camera_z,
                                      const FarVolumeFrameLimits&,
                                      const FarVolumeUploadBackend&);
    bool TryPromote();
    // Retire every key absent from both serving and target, including its retained
    // identity/span constraints. Owner-thread only; no allocation, waits or GPU
    // changes. One pass over at most sum(entry_slots) indexed descriptors.
    // After this call a complete observation visit contains every retained key:
    // the consumer may erase its history for absent keys before staging again.
    // Returning keys start fresh; global epoch/publication/generation checks stay.
    // Pending admission pins history; complete diagnostics include idle keys
    // until that attempt completes, refuses or is cancelled.
    std::size_t RetireIdleHistory();
    // Canonical admitted target coverage for diagnostics, including before build.
    // Pending candidates remain private and are never returned by this query.
    std::optional<World::FarVolumeRequest> TargetCoverageRequest(const World::FarTileKey&) const;
    std::optional<FarHandoffTileObservation> Observe(const World::FarTileKey&) const;
    bool CoarseMayYield(const World::FarTileKey&, FarHandoffCoverageView) const;
    std::size_t VisitServingDraws(FarVolumeDrawVisitor, void*);
    void VisitObservations(FarHandoffObservationVisitor, void*);
    FarHandoffState State() const;
    std::array<World::FarVolumeTierMemoryStats, World::kFarTierCount> Memory() const;
    void CancelAndDrain();

private:
    struct Entry {
        std::optional<World::FarTileKey> key;
        std::optional<FarHandoffTileInput> target;
        std::optional<FarVolumeWantedRequest> serving;
        std::optional<FarVolumeWantedRequest> history;
        World::FarVolumeRequest resolved, history_span;
        FarVolumeEligibility eligibility = FarVolumeEligibility::Wanted;
        bool retried = false;
        std::uint64_t building_age_frames = 0;
        std::optional<FarVolumeBuildStatus> build_failure;
        std::optional<FarVolumeUploadError> upload_failure;
        std::optional<FarVolumeQueueCompletion> completion;
        FarVolumeUploadedTile serving_pair, staged_pair, retired_pair;
        double distance = 0;
    };
    struct Tier {
        static std::size_t IndexSize(std::size_t, const FarVolumeQueueLimits&);
        void RebuildIndex(FarVolumeAdmissionWork&);
        Tier(JobSystem&,
             World::FarVolumeMemoryPool&,
             std::size_t,
             const FarVolumeQueueLimits&,
             std::pmr::memory_resource*);
        World::FarVolumeMemoryLease charge;
        World::FarVolumeChargedResource resource;
        std::pmr::vector<Entry> entries;
        // First entry_slots indices are sorted live descriptors; the second half
        // holds at most entry_slots incoming positions during admission.
        std::pmr::vector<std::size_t> key_index;
        std::size_t index_count = 0;
        // Also marks incoming entries during transactional manifest validation.
        std::pmr::vector<std::size_t> order;
        std::pmr::vector<World::FarVolumeRequest> validation;
        FarVolumeBuildQueue queue;
        std::size_t completion_slots;
        World::FarVolumeAuthorityLimits authority_limits;
    };
    Tier& GetTier(std::size_t);
    class Guard;
    void CheckOwner() const;
    Entry* Find(const World::FarTileKey&, FarVolumeAdmissionWork* = nullptr);
    const Entry* Find(const World::FarTileKey&, FarVolumeAdmissionWork* = nullptr) const;
    std::shared_ptr<const World::FarFrozenObservation>
    HeldObservation(std::uint64_t world_epoch, const World::FarTileKey& key) const;
    const FarVolumeUploadedTile* Pair(const Entry&, FarHandoffCoverageView) const;
    bool Covers(const Entry&, FarHandoffCoverageView) const;
    struct Admission;
    FarHandoffAdmissionStatus
    StartTarget(const FarHandoffManifest&, World::FarFrozenCaptureWork*, bool capture = false);
    bool ValidateManifest(const FarHandoffManifest&);
    FarWorldRefusal PrepareStep(Admission&);
    bool CommitTarget(const Admission&);
    FarWorldRefusal ValidateInput(const FarHandoffManifest&,
                                  const FarHandoffTileInput&,
                                  bool duplicate,
                                  const Entry* old) const;
    FarWorldRefusal ValidateResolved(const FarHandoffTileInput&,
                                     const World::FarVolumeRequest&,
                                     bool support,
                                     const Entry* old) const;
    FarWorldRefusal AdmissionStep(Admission&);
    void ReleaseAdmission();
    std::unique_ptr<Admission> admission_;
    FarHandoffAdmissionStatus admission_status_ = FarHandoffAdmissionStatus::Idle;
    FarHandoffTileObservation ObserveEntry(const Entry&) const;
    struct Rejection;
    void Reject(Entry&, FarVolumeFrameResult&, const Rejection&);
    World::FarVolumeTierMemory& memory_;
    World::FarVolumeMemoryLease control_;
    const std::thread::id owner_ = std::this_thread::get_id();
    bool active_ = false;
    FarHandoffState state_;
    FarVolumeAdmissionWork admission_work_;
    FarWorldRefusal admission_refusal_ = FarWorldRefusal::None;
    World::FarWorldAuthorityProducer::FrozenResult session_capture_failure_;
    World::FarCaveMode caves_ = World::FarCaveMode::BandLimited;
    World::FarVolumeNumericProfile numeric_ = World::FarVolumeNumericProfile::RawFloat;
    std::array<std::optional<Tier>, World::kFarTierCount> tiers_;
};
} // namespace Luminumbra::Rendering
