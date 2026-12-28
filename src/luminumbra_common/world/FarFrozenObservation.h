#pragma once

#include "FarEditedBake.h"
#include "FarVolume.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <utility>

namespace Luminumbra::Systems {
class FarDensityBlock;
class FarDensityJobs;
class FarDensityRow;
} // namespace Luminumbra::Systems

namespace Luminumbra::World {

// Constant-storage coverage accumulator. Start validates coordinates/intent;
// each Observe consumes exactly one column in row-major order. No callbacks or
// allocation occur here. Finish preserves output until all 129x129 columns pass.
class FarVolumeCoverageCursor {
public:
    FarVolumeFacadeError Start(const FarVolumeCoverageIntent&, std::uint64_t identity);
    FarVolumeFacadeError Observe(const std::optional<float>&);
    bool Complete() const noexcept;
    std::pair<std::int64_t, std::int64_t> Column() const;
    FarVolumeFacadeError Finish(FarVolumeRequest&) const;

private:
    FarVolumeCoverageIntent intent_;
    std::uint64_t identity_ = 0;
    std::size_t column_ = 0;
    std::int64_t x_ = 0, z_ = 0;
    std::uint32_t spacing_ = 0, brick_ = 0;
    float low_ = 0, high_ = 0;
};

enum class FarFrozenUse : std::uint8_t {
    Committed,
    Preview,
    // Immutable presentation of a committed baseline plus published session
    // edits. Unsaved edits retain the baseline generation and cannot be baked.
    SessionRender
};
enum class FarFrozenWaterCapability : std::uint8_t {
    Unavailable,
    ExplicitlyDry,
    Wet
};
struct FarFrozenWaterSample {
    bool wet = false;
    float surface_height = 0;
    bool operator==(const FarFrozenWaterSample&) const = default;
};
struct FarFrozenWaterBound {
    bool known_dry = false;
    float min_y = 0, max_y = 0;
    bool operator==(const FarFrozenWaterBound&) const = default;
};

// An absent override is different from unreadable expected authority.
enum class FarFrozenPresence : std::uint8_t {
    Absent,
    Present,
    Unavailable
};
template<class T>
struct FarFrozenOverride {
    FarFrozenPresence presence = FarFrozenPresence::Absent;
    T sample{};
};
using FarFrozenTerrainOverride =
    std::function<FarFrozenOverride<FarVolumeSample>(std::uint8_t, const FarVolumePosition&)>;
using FarFrozenWaterOverride =
    std::function<FarFrozenOverride<FarFrozenWaterSample>(std::int64_t, std::int64_t)>;

// Capture-only callbacks. The host holds its owner-thread publication boundary
// during each pump. Synchronous capture borrows callbacks; resumable capture
// retains their complete input owner. Immutable images retain no callbacks.
// The committed layer must come from eligible immutable producer images, including
// disk-only records (prepared images are bake-only). Each layer uses one coordinate
// resolver for shared boundaries and reports conflicting authority as unavailable.
// Identity integers alone do not establish that eligibility.
struct FarFrozenCaptureSource {
    FarVolumeAuthority pristine;
    FarEditedImageIdentity durable;
    // Base terrain/water token. Capture folds its canonical observations into a
    // separate render fingerprint; it never changes durable.generation.
    std::uint64_t content_identity = 0;
    FarFrozenUse use = FarFrozenUse::Committed;
    // Required only by the world-backed SessionRender seam. The base-water
    // projection grid participates in its checked pristine identity.
    int session_water_resolution = 0;
    // Required committed resolver, including an explicit Absent result for an
    // empty committed layer. A missing resolver cannot prove edits are absent.
    FarFrozenTerrainOverride committed;
    FarFrozenTerrainOverride parked, live;
    // Required explicit committed water truth, even for dry worlds.
    std::function<std::optional<FarFrozenWaterSample>(std::int64_t, std::int64_t)> water;
    FarFrozenWaterOverride parked_water, live_water;
    // Codec-validated tiles pinned to the same snapshot as committed.
    std::shared_ptr<const std::vector<FarOverlayTile>> overlays;
    // Test-only override for verifying collision guards; production leaves unset.
    std::optional<std::uint64_t> force_content_identity_for_testing;
};

// Closed, spacing-aligned finite support. Capture adds one sample on every axis
// for central-difference normals. Full rectangular halos include corner samples.
struct FarFrozenRegion {
    std::uint8_t tier = 0;
    FarEditedFootprint support;
};
// Optional owner-supplied monotone clock and absolute transaction expiry. The
// clock/context must outlive synchronous capture and any retained source or cursor.
// A null clock leaves the existing frame and operation allowances in force.
struct FarFrozenCaptureDeadline {
    // One look at a clock, for deadlines checked together with no work between.
    // Keep it local to such a check: a reading kept across work would be stale.
    class Reading {
        friend struct FarFrozenCaptureDeadline;
        std::uint64_t (*now_)(const void*) noexcept = nullptr;
        const void* context_ = nullptr;
        std::uint64_t value_ = 0;
    };
    std::uint64_t (*now)(const void*) noexcept = nullptr;
    const void* context = nullptr;
    std::uint64_t expires_at = 0;
    bool expired() const {
        return now && now(context) >= expires_at;
    }
    bool expired(Reading& reading) const {
        if (!now)
            return false;
        if (reading.now_ != now || reading.context_ != context) {
            reading.now_ = now;
            reading.context_ = context;
            reading.value_ = now(context);
        }
        return reading.value_ >= expires_at;
    }
};
// Transaction accounting. Charge immediately before each callback,
// including callbacks nested in a source adapter. Never retained by an image.
class FarFrozenCaptureWork {
public:
    struct Counts {
        std::uint64_t height = 0, density = 0, water = 0;
    };
    explicit FarFrozenCaptureWork(const Counts& limits,
                                  FarFrozenCaptureWork* transaction = nullptr,
                                  const FarFrozenCaptureDeadline& deadline = {},
                                  const FarFrozenCaptureDeadline& source_deadline = {},
                                  bool (*current)(const void*) noexcept = nullptr,
                                  const void* source_context = nullptr)
        : limits_(limits)
        , transaction_(transaction)
        , deadline_(deadline)
        , source_deadline_(source_deadline)
        , current_(current)
        , source_context_(source_context) {}
    FarFrozenCaptureWork(const FarFrozenCaptureWork&) = delete;
    FarFrozenCaptureWork& operator=(const FarFrozenCaptureWork&) = delete;
    bool ChargeHeight();
    bool ChargeDensity();
    bool ChargeDensity(std::uint64_t count);
    std::uint64_t RemainingDensity() const;
    bool ChargeWater();
    bool CheckDeadline();
    bool CheckDeadline(FarFrozenCaptureDeadline::Reading& reading);
    bool deadline_exceeded() const {
        return deadline_exceeded_ || (transaction_ && transaction_->deadline_exceeded());
    }
    bool source_changed() const {
        return source_changed_ || (transaction_ && transaction_->source_changed());
    }
    Counts counts() const {
        return counts_;
    }

private:
    bool Charge(std::uint64_t Counts::*kind, std::uint64_t count);
    Counts limits_;
    Counts counts_;
    FarFrozenCaptureWork* transaction_;
    FarFrozenCaptureDeadline deadline_, source_deadline_;
    bool (*current_)(const void*) noexcept = nullptr;
    const void* source_context_ = nullptr;
    bool deadline_exceeded_ = false, source_changed_ = false;
};
// What one frame may still do, counted in operations so that it does not depend
// on any clock. Records are samples copied from a worker and scalars folded into
// a fingerprint. Everything else, such as a density sample taken here, is full.
struct FarFrozenFrameWork {
    static constexpr auto kUnlimited = std::numeric_limits<std::uint64_t>::max();
    std::uint64_t full = kUnlimited, records = kUnlimited;
    bool Spent() const {
        return full == 0 || records == 0;
    }
    void Spend(std::uint64_t work, std::uint64_t cheap) {
        const auto take = [](std::uint64_t& left, std::uint64_t count) {
            if (left != kUnlimited)
                left -= std::min(left, count);
        };
        take(full, work - cheap);
        take(records, cheap);
    }
};
struct FarFrozenCaptureLimits {
    // Required finite caps; zero admits no work. Counts include rectangular halos
    // and worst-case callback invocations through every enabled override layer.
    std::size_t max_regions = 0;
    std::uint64_t max_height_samples = 0, max_density_samples = 0, max_water_samples = 0;
    // Image, shared ownership control block, and exact vector capacities.
    std::uint64_t max_bytes = 0;
    // Optional shared transaction across images, with its own explicit caps.
    // Per-image caps still apply; immutable images retain no callbacks or counters.
    FarFrozenCaptureWork* work = nullptr;
    FarFrozenCaptureDeadline deadline{};
    // Optional owner-held slice for resumable pumps. The controller rearms
    // this between frames. Yielding preserves the cursor and both hard clocks.
    const FarFrozenCaptureDeadline* frame_slice = nullptr;
    // Optional owner-held allowance, rearmed like the slice. A pump yields once
    // either count is spent, and no batch is larger than what is left.
    FarFrozenFrameWork* frame_work = nullptr;
    bool ShouldYield() const {
        return (frame_work && frame_work->Spent()) || (frame_slice && frame_slice->expired());
    }
    bool ShouldYield(FarFrozenCaptureDeadline::Reading& reading) const {
        return (frame_work && frame_work->Spent()) ||
               (frame_slice && frame_slice->expired(reading));
    }
};
enum class FarFrozenCaptureError : std::uint8_t {
    None,
    InvalidSource,
    InvalidRegion,
    CoordinateRange,
    WorkLimit,
    ByteLimit,
    Unavailable,
    NonFiniteSample,
    IdentityMismatch,
    AllocationFailure,
    DeadlineExceeded
};

class FarFrozenObservation final : public std::enable_shared_from_this<FarFrozenObservation> {
    struct CaptureToken {};

public:
    class Capture;
    FarFrozenObservation(CaptureToken,
                         std::shared_ptr<FarVolumeMemoryPool> pool,
                         const FarFrozenCaptureSource& source);
    FarFrozenObservation(const FarFrozenObservation&) = delete;
    FarFrozenObservation& operator=(const FarFrozenObservation&) = delete;
    std::uint64_t content_identity() const noexcept {
        return identity_;
    }
    FarEditedImageIdentity durable_identity() const noexcept {
        return durable_;
    }
    FarFrozenUse use() const noexcept {
        return use_;
    }
    // Allocation lifetime stays with the image, including every worker alias.
    const FarVolumeMemoryPool* memory_pool() const noexcept {
        return pool_.get();
    }
    std::shared_ptr<FarVolumeMemoryPool> memory_pool_handle() const noexcept {
        return pool_;
    }
    // Sample/vector payload only; the shared allocation is also charged in pool.
    std::uint64_t payload_bytes() const noexcept {
        return lease_.bytes();
    }
    FarCaveMode caves() const noexcept {
        return caves_;
    }
    FarVolumeNumericProfile numeric() const noexcept {
        return numeric_;
    }
    std::size_t region_count() const noexcept {
        return grids_.size();
    }
    std::optional<FarFrozenRegion> Region(std::size_t region) const;
    // Constant-time indexed column access for resumable consumers. Coordinates
    // are grid indices including the one-column halo; invalid indices are absent.
    std::optional<float> RegionHeight(std::size_t region, std::size_t x, std::size_t z) const {
        if (region >= grids_.size())
            return {};
        const auto& grid = grids_[region];
        if (x >= grid.side[0] || z >= grid.side[2])
            return {};
        return heights_[grid.column_offset + z * grid.side[0] + x];
    }
    std::optional<float> Height(std::uint8_t tier, std::int64_t x, std::int64_t z) const;
    std::optional<FarVolumeSample>
    Sample(std::uint8_t tier, const FarVolumePosition& p, bool pristine = false) const;
    FarFrozenWaterCapability WaterCapability(std::size_t region) const noexcept;
    std::optional<FarFrozenWaterBound> WaterBound(std::size_t region) const;
    std::optional<FarFrozenWaterSample>
    WaterSample(std::size_t region, std::int64_t x, std::int64_t z) const;
    // These adapters retain this immutable image, never an owner callback.
    FarVolumeAuthority Authority(std::uint8_t tier) const;
    FarEditedPristineSampler PristineSampler() const;

private:
    friend FarFrozenCaptureError
    CaptureFarFrozenObservation(std::span<const FarFrozenRegion>,
                                const FarFrozenCaptureSource&,
                                const FarFrozenCaptureLimits&,
                                const std::shared_ptr<FarVolumeMemoryPool>&,
                                std::shared_ptr<const FarFrozenObservation>&);
    struct Grid {
        FarFrozenRegion region;
        FarVolumePosition origin;
        std::array<std::size_t, 3> side{};
        std::size_t column_offset = 0, sample_offset = 0;
        FarFrozenWaterBound water_bound;
        bool operator==(const Grid& other) const noexcept;
    };
    bool SameReuseHeader(const FarFrozenObservation& other) const noexcept;
    // Pool ownership outlives both the payload and its lease, including workers.
    std::shared_ptr<FarVolumeMemoryPool> pool_;
    FarVolumeMemoryLease lease_;
    std::uint64_t identity_, base_identity_, pristine_identity_;
    FarEditedImageIdentity durable_;
    FarFrozenUse use_;
    FarCaveMode caves_;
    FarVolumeNumericProfile numeric_;
    std::vector<Grid> grids_;
    std::vector<float> heights_;
    std::vector<FarVolumeSample> pristine_, composed_;
    std::vector<FarFrozenWaterSample> water_;
};

// Every pump counts validation records, columns, density nodes and fingerprint
// records. A sampling unit invokes at most six source callbacks (including the
// world base-water adapter); a fingerprint unit folds at most seven scalars.
// A heap unit does at most 2 * numeric_limits<size_t>::digits comparisons.
// Allocation reserves empty buffers once; no pump initializes world-sized arrays.
struct FarFrozenCapturePump {
    FarFrozenCaptureError error = FarFrozenCaptureError::None;
    std::uint64_t work = 0;
    bool complete = false;
    std::uint64_t records = 0; // the part of `work` that only copied or hashed
};
struct FarFrozenCaptureInput {
    FarFrozenCaptureSource source;
    std::span<const FarFrozenRegion> regions;
    // Owns every callback dependency and the regions for the entire capture.
    // Owner-thread callers must fence mutation during Pump. Check current before
    // reading any dependency and after every unit, including final publication.
    std::shared_ptr<const void> owner;
    bool (*current)(const void*) noexcept = nullptr;
};

class FarFrozenObservation::Capture final {
public:
    Capture() = default;
    Capture(const Capture&) = delete;
    Capture& operator=(const Capture&) = delete;
    // Start retains input without traversing it. limits.work and deadline clock
    // contexts, if supplied, must also be owned by input or outlive this cursor.
    // Each fingerprint step also compares the corresponding held record. Only
    // an exact match across the entire image can publish the held pointer.
    // Callbacks must not reenter Start, Pump or Cancel on this cursor.
    void Start(const std::shared_ptr<const FarFrozenCaptureInput>& input,
               const FarFrozenCaptureLimits& limits,
               const std::shared_ptr<FarVolumeMemoryPool>& pool,
               std::shared_ptr<const FarFrozenObservation> held = {});
    FarFrozenCapturePump Pump(std::uint64_t budget,
                              std::shared_ptr<const FarFrozenObservation>& output);
    void Cancel();
    bool active() const noexcept {
        return source_ != nullptr;
    }

private:
    friend FarFrozenCaptureError
    CaptureFarFrozenObservation(std::span<const FarFrozenRegion>,
                                const FarFrozenCaptureSource&,
                                const FarFrozenCaptureLimits&,
                                const std::shared_ptr<FarVolumeMemoryPool>&,
                                std::shared_ptr<const FarFrozenObservation>&);
    void StartBorrowed(std::span<const FarFrozenRegion> regions,
                       const FarFrozenCaptureSource& source,
                       const FarFrozenCaptureLimits& limits,
                       const std::shared_ptr<FarVolumeMemoryPool>& pool);
    // Only the producer can prove that all terrain layers are absent after
    // validating the complete halo. The input owner retains this scratch.
    friend class FarWorldAuthorityProducer;
    Systems::FarDensityRow* pristine_row_ = nullptr;
    // The same tile sampled ahead by workers, if it was. Owned like the row.
    Systems::FarDensityBlock* ahead_ = nullptr;
    const Systems::FarDensityJobs* ahead_jobs_ = nullptr;
    FarFrozenCaptureError Step(std::uint64_t full_limit,
                               std::uint64_t record_limit,
                               std::uint64_t& units,
                               std::uint64_t& records);
    FarFrozenCaptureError Column();
    FarFrozenCaptureError Density(std::uint64_t full_limit,
                                  std::uint64_t record_limit,
                                  std::uint64_t& units,
                                  std::uint64_t& records);
    void HashStep();
    enum class Phase {
        Source,
        Validate,
        Allocate,
        Grids,
        Sort,
        Sample,
        Hash,
        Publish
    };
    std::shared_ptr<const FarFrozenCaptureInput> input_;
    const FarFrozenCaptureSource* source_ = nullptr;
    std::span<const FarFrozenRegion> regions_;
    FarFrozenCaptureLimits limits_{};
    std::shared_ptr<FarVolumeMemoryPool> pool_;
    std::shared_ptr<FarFrozenObservation> image_;
    std::shared_ptr<const FarFrozenObservation> held_;
    std::optional<FarFrozenCaptureWork> work_;
    Phase phase_ = Phase::Source;
    bool session_edits_ = false, density_phase_ = false;
    std::uint64_t columns_ = 0, samples_ = 0, water_samples_ = 0, bytes_ = 0;
    std::uint64_t terrain_calls_ = 0, water_calls_ = 0, fingerprint_ = 0;
    std::size_t cursor_ = 0, grid_ = 0, hash_phase_ = 0;
};

// Owner-thread world adapter used by retained producer composition. The caller
// owns the world and holds acquire_worldgen_sample_scope during Start/Pump/Bind.
// Generator revision checks are O(1); spline points and dependency bytes are
// fingerprinted with cursors (at most eight string bytes per unit).
class FarFrozenWorldSource final {
public:
    void Start(const Systems::SHIELD_WorldSystem& world, const FarFrozenCaptureSource& source);
    FarFrozenCapturePump Pump(std::uint64_t budget);
    bool current() const noexcept;
    void Bind(FarFrozenCaptureSource& source) const;

private:
    const Systems::SHIELD_WorldSystem* world_ = nullptr;
    std::uint64_t generation_ = 0, expected_ = 0, identity_ = 0;
    FarCaveMode caves_ = FarCaveMode::BandLimited;
    FarVolumeNumericProfile numeric_ = FarVolumeNumericProfile::RawFloat;
    int resolution_ = 0;
    std::size_t phase_ = 0, cursor_ = 0, record_ = 0, field_ = 0;
    bool session_ = false;
    FarFrozenCaptureError Step();
};

// Transactional admission and capture. A pool is required and is retained by the
// image. Refusal leaves the previous image and its charge intact. No simulation,
// save, queue, GL or active-region operation is performed.
FarFrozenCaptureError
CaptureFarFrozenObservation(std::span<const FarFrozenRegion> regions,
                            const FarFrozenCaptureSource& source,
                            const FarFrozenCaptureLimits& limits,
                            const std::shared_ptr<FarVolumeMemoryPool>& pool,
                            std::shared_ptr<const FarFrozenObservation>& output);

// Uses the existing edited-image/bake contract unchanged. The source identity
// and LegacySigned16 profile must match capture. SessionRender is refused;
// Preview retains its existing pristine-only bake sampler.
FarEditedBakeError BakeFarEditedTilesFrozen(const FarEditedSourceView& source,
                                            std::span<const FarEditedFootprint> changed,
                                            const FarFrozenObservation& frozen,
                                            const FarEditedBakeLimits& limits,
                                            FarEditedBakeResult& output);

} // namespace Luminumbra::World
