#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numeric>
#include <thread>
#include <vector>

namespace Luminumbra::Rendering {

struct FarTileRange {
    std::uint64_t offset = 0, bytes = 0;
};

constexpr std::uint64_t FarTilePoolGranule(std::uint64_t element_bytes,
                                           std::uint64_t alignment) noexcept {
    if (!element_bytes || !alignment)
        return 0;
    const auto factor = element_bytes / std::gcd(element_bytes, alignment);
    if (factor > std::numeric_limits<std::uint64_t>::max() / alignment)
        return 0;
    return std::lcm(element_bytes, alignment);
}

// Owner thread only. Live records are bounded by max_live; free ranges by
// max_live + 1. All storage is reserved at construction. Allocation and release scan
// at most that bound and never allocate. Live records reject partial releases.
class FarTileRangeAllocator {
public:
    FarTileRangeAllocator(std::uint64_t capacity_bytes,
                          std::uint64_t granule_bytes,
                          std::size_t max_live)
        : granule_(granule_bytes)
        , max_live_(max_live)
        , owner_(std::this_thread::get_id()) {
        if (!granule_ || !max_live_)
            return;
        if (max_live_ >= free_.max_size() || max_live_ > live_.max_size())
            return;
        free_.reserve(max_live_ + 1);
        live_.reserve(max_live_);
        capacity_ = capacity_bytes - capacity_bytes % granule_;
        if (capacity_)
            free_.push_back({0, capacity_});
    }
    FarTileRangeAllocator(const FarTileRangeAllocator&) = delete;
    FarTileRangeAllocator& operator=(const FarTileRangeAllocator&) = delete;
    FarTileRangeAllocator(FarTileRangeAllocator&&) = delete;
    FarTileRangeAllocator& operator=(FarTileRangeAllocator&&) = delete;

    bool Allocate(std::uint64_t bytes, FarTileRange& out) noexcept {
        if (std::this_thread::get_id() != owner_ || live_.size() == max_live_)
            return false;
        const auto rounded = Rounded(bytes);
        if (!rounded || rounded > capacity_)
            return false;
        for (auto it = free_.begin(); it != free_.end(); ++it) {
            if (it->bytes < rounded)
                continue;
            out = {it->offset, bytes};
            live_.push_back(out);
            it->offset += rounded;
            it->bytes -= rounded;
            if (!it->bytes)
                free_.erase(it);
            used_ += rounded;
            return true;
        }
        return false;
    }

    bool Release(const FarTileRange& range) noexcept {
        if (std::this_thread::get_id() != owner_ || live_.empty() || !granule_ ||
            range.offset % granule_ != 0 || range.offset > capacity_)
            return false;
        const auto rounded = Rounded(range.bytes);
        if (!rounded || rounded > capacity_ - range.offset)
            return false;
        const auto record = std::find_if(live_.begin(), live_.end(), [&](const auto& entry) {
            return entry.offset == range.offset && entry.bytes == range.bytes;
        });
        if (record == live_.end())
            return false;
        auto next = std::lower_bound(
            free_.begin(), free_.end(), range.offset, [](const auto& entry, std::uint64_t offset) {
                return entry.offset < offset;
            });
        if ((next != free_.end() && range.offset + rounded > next->offset) ||
            (next != free_.begin() && (next - 1)->offset + (next - 1)->bytes > range.offset))
            return false;
        if (next != free_.begin() && (next - 1)->offset + (next - 1)->bytes == range.offset) {
            auto previous = next - 1;
            previous->bytes += rounded;
            if (next != free_.end() && previous->offset + previous->bytes == next->offset) {
                previous->bytes += next->bytes;
                free_.erase(next);
            }
        } else if (next != free_.end() && range.offset + rounded == next->offset) {
            next->offset = range.offset;
            next->bytes += rounded;
        } else {
            free_.insert(next, {range.offset, rounded});
        }
        *record = live_.back();
        live_.pop_back();
        used_ -= rounded;
        return true;
    }

    std::uint64_t capacity_bytes() const noexcept {
        return capacity_;
    }
    std::uint64_t used_bytes() const noexcept {
        return used_;
    }
    std::size_t live_count() const noexcept {
        return live_.size();
    }
    std::size_t free_range_count() const noexcept {
        return free_.size();
    }
    std::uint64_t largest_free_bytes() const noexcept {
        std::uint64_t largest = 0;
        for (const auto& range : free_)
            largest = std::max(largest, range.bytes);
        return largest;
    }

private:
    std::uint64_t Rounded(std::uint64_t bytes) const noexcept {
        if (!bytes || !granule_)
            return 0;
        const auto remainder = bytes % granule_;
        const auto padding = remainder ? granule_ - remainder : 0;
        if (bytes > std::numeric_limits<std::uint64_t>::max() - padding)
            return 0;
        return bytes + padding;
    }
    std::vector<FarTileRange> free_, live_;
    std::uint64_t capacity_ = 0, used_ = 0;
    const std::uint64_t granule_;
    const std::size_t max_live_;
    const std::thread::id owner_;
};

} // namespace Luminumbra::Rendering
