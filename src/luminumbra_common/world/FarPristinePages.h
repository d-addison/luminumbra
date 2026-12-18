#pragma once

#include "FarVolumeRuntime.h"

#include <cstddef>
#include <cstdint>
#include <memory>

namespace Luminumbra::World {

// Owner-thread CPU residency for one pristine tile. The caller resolves the span
// and supplies WorldFarVolumeIdentity for the selected policies. Never use this
// pristine path to replace committed or session terrain, edits or water.
class FarPristinePages final {
public:
    struct Limits {
        std::int64_t stride_meters = 0;
        std::uint64_t max_pages = 0;
        FarVolumePageBudget per_page;
    };

    enum class Error {
        None,
        Busy,
        Inactive,
        InvalidRequest,
        WorkLimit,
        IdentityMismatch,
        AllocationFailure,
        CompilationFailed
    };

    struct Result {
        Error error = Error::None;
        bool complete = false;
        std::uint64_t built = 0, reused = 0;
        FarVolumeAuthorityWork samples;
        FarVolumeFacadeFailure failure;
    };

    explicit FarPristinePages(std::shared_ptr<FarVolumeMemoryPool> pool);
    FarPristinePages(const FarPristinePages&) = delete;
    FarPristinePages& operator=(const FarPristinePages&) = delete;

    // Admit the largest page before any sampling or allocation. The tile key
    // stays fixed and accepted spans only grow until Reset. A refused Start
    // preserves both the resident image and any in-progress replacement.
    Error Start(const FarVolumeRequest& request,
                FarCaveMode caves,
                FarVolumeNumericProfile numeric,
                int water_resolution,
                const Limits& limits);

    // Visit at most page_allowance ascending windows, including reuse. Each
    // nonzero pump checks identity and samples under one worldgen scope. Do
    // not already hold that scope. Counters cover this call only. Any failure
    // discards the whole replacement and leaves the previous image available.
    Result Pump(const Systems::SHIELD_WorldSystem& world, std::uint64_t page_allowance);
    void Cancel() noexcept;
    void Reset() noexcept;

    bool active() const noexcept {
        return pending_ != nullptr;
    }
    std::size_t staged_pages() const noexcept;
    std::size_t resident_pages() const noexcept;
    // Borrowed until the next successful publication, Reset or destruction.
    // Null when there is no complete image or the index is outside it.
    const FarVolumeRequest* resident_request() const noexcept;
    const FarVolumeCompilation* resident_page(std::size_t index) const noexcept;

private:
    struct Image;
    std::shared_ptr<FarVolumeMemoryPool> pool_;
    std::shared_ptr<const Image> resident_;
    std::shared_ptr<Image> pending_;
};

} // namespace Luminumbra::World
