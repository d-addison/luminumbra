#pragma once

#include "FarFrozenObservation.h"
#include "FarVolumeMemory.h"
#include "FarWorldAuthorityChanges.h"
#include "StreamingBounds.h"
#include "persistence/WorldSaveService.h"
#include <array>
#include <bitset>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra {
class IoExecutor;
}
namespace Luminumbra::World {

// Inactive owner-thread source service. Copies require the world's publication
// boundary. Only the admitted, read-only saved reader can cross to I/O.
class FarWorldAuthorityProducer final {
public:
    static constexpr std::size_t kSlots = 512;
    // One outstanding batch, one parser at a time. All result storage shares
    // the source pool and the capture's remaining compressed/decoded budgets.
    static constexpr std::size_t kReadBatchWindows = 4;
    // Chunk membership is independent of the tile/window envelope.
    // Residents obey the streaming budget; parked chunks obey kMaxParkedChunks,
    // which the world enforces at every parking site.
    static constexpr std::size_t kMaxIndexRecords = kMaxResidentAndParkedChunks;
    struct Limits {
        std::size_t index_records = 0;
        std::uint64_t copy_bytes = 0;
        std::uint64_t query_columns = 0;
        // Required shared admission domain; may alias a handoff tier pool.
        std::shared_ptr<FarVolumeMemoryPool> memory;
    };
    enum class Error {
        None,
        InvalidLimits,
        InvalidWindow,
        IndexCapacity,
        CopyLimit,
        AuthorityUnavailable,
        WaterUnavailable,
        AllocationFailure,
        DeadlineExceeded,
        CommittedReadRefused,
        SourceReadExpired
    };
    struct Image {
        IVec3 coords{};
        bool parked = false, terrain_authority = false, water_authority = false;
        int water_resolution = 0;
        std::vector<float, FarVolumePoolAllocator<float>> sdf;
        std::vector<std::uint8_t, FarVolumePoolAllocator<std::uint8_t>> material;
        std::vector<std::int32_t, FarVolumePoolAllocator<std::int32_t>> bed, depth;
    };
    using Images = std::vector<Image, FarVolumePoolAllocator<Image>>;
    enum class CaptureReason {
        None,
        Request,
        SavedSource,
        Terrain,
        Water,
        Membership,
        AllDirty,
        Overflow
    };
    struct DirtyTiles {
        std::bitset<kSlots> tiles;
        std::uint64_t visited = 0, terrain = 0, water = 0;
        bool overflow = false;
        CaptureReason reason = CaptureReason::None;
    };
    struct Counters {
        std::uint64_t tick_items = 0, query_items = 0;
        std::uint64_t copied_records = 0, copied_bytes = 0, dirty_overflows = 0;
        // Records touched, including skip landings. For each query, index_visited
        // delta <= matched records + sum over windows of (max_x - min_x + 1).
        std::uint64_t index_visited = 0;
    };
    struct CaptureClock {
        std::uint64_t (*now)(const void*) noexcept = nullptr;
        const void* context = nullptr;
        std::uint64_t max_ticks = 0;
    };
    struct CaptureLimits {
        Persistence::WorldSaveService::AuthorityReadLimits read;
        std::uint32_t deadline_frames = 0;
        // Required monotone clock and finite allowance for each transaction,
        // spanning source assembly and all sampling. Its context remains valid
        // until retirement or destruction.
        CaptureClock clock{};
    };
    // Source assembly only. These owned inputs have no frozen-use eligibility.
    // The pointer returned by capture() lasts until replacement, retirement or destruction.
    struct SourceCapture {
        std::uint64_t serial = 0;
        // Bounding rectangle is diagnostic only. Coverage is the union of these
        // at most kSlots requested windows; gaps never become captured authority.
        Persistence::WorldSaveService::AuthorityWindow window;
        std::array<Persistence::WorldSaveService::AuthorityWindow, kSlots> windows{};
        std::size_t window_count = 0;
        Images published;
        Persistence::WorldSaveService::AuthorityWindowResult committed;
        FarFrozenCaptureDeadline deadline{};
    };
    struct CaptureStatus {
        Error error = Error::None;
        std::uint64_t serving_serial = 0, target_serial = 0;
        bool active = false, queued = false, paused = false, latest_ready = false;
    };
    struct CaptureProgress {
        std::uint64_t operations = 0, reads = 0, columns = 0, members = 0;
        std::uint64_t io_batches = 0;
        std::uint64_t compressed_bytes = 0, decoded_bytes = 0;
        Persistence::WorldSaveService::AuthorityWindow last_window{};
        std::uint64_t last_columns = 0, last_members = 0;
    };
    struct FrozenPolicy {
        std::uint64_t pristine_identity = 0;
        FarCaveMode caves = FarCaveMode::BandLimited;
        FarVolumeNumericProfile numeric = FarVolumeNumericProfile::RawFloat;
        int water_resolution = 0;
    };
    struct FrozenResult {
        Error source = Error::None;
        FarFrozenCaptureError capture = FarFrozenCaptureError::None;
        bool ok() const {
            return source == Error::None && capture == FarFrozenCaptureError::None;
        }
    };
    struct FrozenPump {
        FrozenResult result{};
        std::uint64_t work = 0;
        bool complete = false;
        bool baking = false;       // coverage only: the next row waits for workers
        std::uint64_t records = 0; // the part of `work` that only copied or hashed
    };
    // Complete closed lattice contributors, including the rectangular normal
    // halo. Invalid/excessive coordinates preserve output.
    static bool source_window(const FarVolumeTileKey& key,
                              Persistence::WorldSaveService::AuthorityWindow& output);
    // Optional, owner-held scratch for one plan/admit pair. Only completed
    // columns for the same world generation and immutable source can be reused.
    // Dropping the handle releases all unused tiles, including on refusal.
    struct CoverageColumns;
    std::shared_ptr<CoverageColumns>
    retain_coverage_columns(const std::shared_ptr<const Systems::SHIELD_WorldSystem>& world);
    // Shares the frozen cursor: callers serialize discovery and capture. Reads
    // only the accepted immutable source, retaining the world until completion.
    // Discovery visits record/scalar validation, authoritative extents, every
    // selected water cell, 131x131 water columns and 129x129 surface columns.
    // Retained columns also sample the surface halo for the next frozen image.
    FrozenResult start_coverage(const std::shared_ptr<const Systems::SHIELD_WorldSystem>& world,
                                const FarVolumeCoverageIntent& intent,
                                const FrozenPolicy& policy,
                                const FarFrozenCaptureLimits& limits);
    FrozenPump pump_coverage(std::uint64_t budget, FarVolumeRequest& output);
    // Retains the immutable accepted source and world. Owner-thread calls only;
    // the host fences publication during each pump, never across frames.
    // A unit validates one record header, scalar, water cell or shared node,
    // performs one bounded heap operation, or advances observation by one unit.
    // No unit reads more than two shared nodes or invokes more than six samplers.
    // Optional transaction counters and clock contexts must outlive the cursor.
    // Both composition paths can return a held image after comparing it during capture.
    FrozenResult start_frozen(const std::shared_ptr<const Systems::SHIELD_WorldSystem>& world,
                              const FarVolumeRequest& request,
                              const FrozenPolicy& policy,
                              const FarFrozenCaptureLimits& limits,
                              const std::shared_ptr<FarVolumeMemoryPool>& pool,
                              std::shared_ptr<const FarFrozenObservation> held = {});
    // Has workers sample the tiles that will be captured next, in capture order,
    // from their retained coverage columns. Optional: a capture samples whatever
    // was not prepared, with the same result. Replaces the earlier preparation.
    void prepare_frozen(const std::shared_ptr<const Systems::SHIELD_WorldSystem>& world,
                        std::span<const FarVolumeRequest> next,
                        const FrozenPolicy& policy,
                        const FarFrozenCaptureLimits& limits);
    void cancel_prepared();
    FrozenPump pump_frozen(std::uint64_t budget,
                           std::shared_ptr<const FarFrozenObservation>& output);
    void cancel_frozen();
    bool frozen_active() const;
    explicit FarWorldAuthorityProducer(const Limits& limits);
    // Heap owners admit the object before allocation and transfer this same-pool
    // token. Stack construction admits its control storage in the convenience form.
    FarWorldAuthorityProducer(const Limits& limits, FarVolumeMemoryLease&& control);
    ~FarWorldAuthorityProducer();
    FarWorldAuthorityProducer(const FarWorldAuthorityProducer&) = delete;
    FarWorldAuthorityProducer& operator=(const FarWorldAuthorityProducer&) = delete;
    std::shared_ptr<FarWorldAuthorityChanges> changes() const;
    // Windows include the complete sampling/normal halo. Replacement is
    // transactional; at most 512 descriptors and dirty bits are retained.
    bool set_wanted(std::span<const Persistence::WorldSaveService::AuthorityWindow> wanted);
    DirtyTiles tick();
    Counters counters() const;
    // Owner-thread value diagnostic for integration-domain/limit admission.
    Limits source_limits() const;
    // Refusal preserves output. Only published owned terrain and integer water
    // are copied; resident generation and staged arrays never become authority.
    Error copy_published(const Persistence::WorldSaveService::AuthorityWindow& window,
                         Images& output);
    bool admit_saved_source(const std::filesystem::path& root,
                            const Persistence::WorldSaveService::AuthorityReadLimits& limits,
                            std::string& error);
    Persistence::WorldSaveService::AuthorityWindowResult
    read_committed(const Persistence::WorldSaveService::AuthorityWindow& window,
                   const Persistence::WorldSaveService::AuthorityReadLimits& limits) const;

    // All calls run on the owner thread. Pump once per prepared frame; pause
    // stops admissions, while an already started capture still ages to refusal.
    bool configure_capture(const CaptureLimits& limits);
    bool request_capture(std::span<const Persistence::WorldSaveService::AuthorityWindow> windows);
    // First pending publication, without draining notifications or advancing a cursor.
    CaptureReason capture_boundary_reason() const;
    bool needs_capture_boundary() const {
        return capture_boundary_reason() != CaptureReason::None;
    }
    void pump_capture();
    // One frame, at most budget assembly units. A unit copies the bounded
    // published snapshot, performs one bounded read, inserts one
    // evidence/record, or publishes one entry. Zero performs no work or aging.
    // In play, poll one ordered I/O batch. Each window spends one read unit
    // on consumption. A frame slice yields without expiring capture.
    // before_copy runs only right before the published-image copy and is not
    // kept across assembly slices.
    using BeforeCopy = std::function<void()>;
    std::uint64_t pump_capture(std::uint64_t budget,
                               IoExecutor* io = nullptr,
                               const FarFrozenCaptureDeadline& frame_slice = {},
                               const BeforeCopy& before_copy = {});
    // Loading screens and benchmark warmup can wait for accepted batches.
    // Call on the owner outside snapshot locks. Backpressure still yields.
    std::uint64_t
    pump_loading_capture(std::uint64_t budget, IoExecutor& io, const BeforeCopy& before_copy = {});
    // Cancel partial assembly, preserving the accepted source and successor.
    void cancel_capture();
    // Constant-size receipt for the current/last transaction; no source aliases.
    CaptureProgress capture_progress() const;
    void fence_source_reads(bool paused);
    void invalidate_source();
    // Permanent owner-thread retirement. Cancels sampling before borrowed world
    // services or clock contexts disappear; source refresh cannot revive it.
    void retire();
    bool retired() const;
    bool refresh_saved_source(const std::filesystem::path& root, std::string& error);
    const SourceCapture* capture() const;
    CaptureStatus capture_status() const;
    // Bounded to 255 bytes, independent of hostile member/path diagnostics.
    std::string_view capture_read_error() const;
    // Synchronous composition from the accepted owned source capture. The world
    // is used only for pristine terrain/base water under its sampling scope.
    // The complete rectangular halo must lie in one requested source window.
    // Refusal preserves output and its pool charge; no mutable source is reread.
    FrozenResult compose_frozen(const Systems::SHIELD_WorldSystem& world,
                                const FarVolumeRequest& request,
                                const FrozenPolicy& policy,
                                const FarFrozenCaptureLimits& limits,
                                const std::shared_ptr<FarVolumeMemoryPool>& pool,
                                std::shared_ptr<const FarFrozenObservation>& output,
                                std::shared_ptr<const FarFrozenObservation> held = {}) const;

private:
    enum class PumpMode {
        DeferReads,
        Poll,
        Loading
    };
    std::uint64_t pump_capture(std::uint64_t budget,
                               PumpMode mode,
                               IoExecutor* io,
                               const FarFrozenCaptureDeadline& frame_slice,
                               const BeforeCopy& before_copy);
    Error copy_published(std::span<const Persistence::WorldSaveService::AuthorityWindow> windows,
                         Images& output);
    struct Impl;
    struct FrozenContext;
    struct FrozenComposition;
    std::shared_ptr<FarVolumeMemoryPool> memory_;
    FarVolumeMemoryLease control_;
    std::shared_ptr<Impl> impl_;
};
struct FarWorldAuthorityConfig {
    FarWorldAuthorityProducer::Limits source;
    FarWorldAuthorityProducer::CaptureLimits capture;
};
} // namespace Luminumbra::World
