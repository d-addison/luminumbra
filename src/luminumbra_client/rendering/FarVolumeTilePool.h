#pragma once

#include "FarVolumeGpuBackend.h"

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
        ReleaseAt(static_cast<std::size_t>(record - live_.begin()));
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
    friend class FarTilePoolAllocator;

    // A live record already passed rounding and capacity checks at allocation.
    void ReleaseAt(std::size_t index) noexcept {
        const auto range = live_[index];
        const auto rounded = Rounded(range.bytes);
        auto next = std::lower_bound(
            free_.begin(), free_.end(), range.offset, [](const auto& entry, std::uint64_t offset) {
                return entry.offset < offset;
            });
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
        live_[index] = live_.back();
        live_.pop_back();
        used_ -= rounded;
    }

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

// Both stores append and swap-remove in lockstep. A failed second allocation
// rolls back the last vertex range before either offset escapes to the caller.
class FarTilePoolAllocator {
public:
    FarTilePoolAllocator(std::uint64_t vertex_bytes,
                         std::uint64_t index_bytes,
                         std::uint64_t alignment,
                         std::size_t max_tiles)
        : vertices_(vertex_bytes, FarTilePoolGranule(sizeof(FarTileVertex), alignment), max_tiles)
        , indices_(index_bytes, FarTilePoolGranule(sizeof(std::uint32_t), alignment), max_tiles) {}

    bool Allocate(std::uint64_t vertex_bytes,
                  std::uint64_t index_bytes,
                  FarVolumePoolSlot& slot) noexcept {
        FarTileRange vertices, indices;
        if (!index_bytes || index_bytes % sizeof(std::uint32_t) != 0 ||
            vertex_bytes % sizeof(FarTileVertex) != 0 ||
            !vertices_.Allocate(vertex_bytes, vertices))
            return false;
        const auto base = vertices.offset / sizeof(FarTileVertex);
        if (base > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max()) ||
            !indices_.Allocate(index_bytes, indices)) {
            vertices_.ReleaseAt(vertices_.live_count() - 1);
            return false;
        }
        slot = {.vertex_offset = vertices.offset,
                .vertex_bytes = vertex_bytes,
                .index_offset = indices.offset,
                .index_bytes = index_bytes,
                .base_vertex = static_cast<std::int32_t>(base)};
        return true;
    }

    bool Release(const FarVolumePoolSlot& slot) noexcept {
        if (std::this_thread::get_id() != vertices_.owner_ || !Valid(slot, 1))
            return false;
        // Reject a partial release, including two valid ranges from different tiles.
        for (std::size_t i = 0; i < vertices_.live_count(); ++i) {
            const auto vertex = vertices_.live_[i];
            if (vertex.offset != slot.vertex_offset || vertex.bytes != slot.vertex_bytes)
                continue;
            const auto index = indices_.live_[i];
            if (index.offset != slot.index_offset || index.bytes != slot.index_bytes)
                return false;
            vertices_.ReleaseAt(i);
            indices_.ReleaseAt(i);
            return true;
        }
        return false;
    }

    // The allocation owns its ranges throughout submission. Check bounds in
    // constant time here and reserve the live-list search for retirement.
    bool Valid(const FarVolumePoolSlot& slot, std::int32_t count) const noexcept {
        return slot.valid() && count > 0 && slot.base_vertex >= 0 &&
               static_cast<std::uint64_t>(count) <= slot.index_bytes / sizeof(std::uint32_t) &&
               slot.vertex_bytes % sizeof(FarTileVertex) == 0 &&
               slot.index_bytes % sizeof(std::uint32_t) == 0 &&
               Fits(vertices_, slot.vertex_offset, slot.vertex_bytes) &&
               Fits(indices_, slot.index_offset, slot.index_bytes) &&
               static_cast<std::uint64_t>(slot.base_vertex) ==
                   slot.vertex_offset / sizeof(FarTileVertex);
    }

    const FarTileRangeAllocator& vertices() const noexcept {
        return vertices_;
    }
    const FarTileRangeAllocator& indices() const noexcept {
        return indices_;
    }

    // OpenGL DrawElementsIndirectCommand uses element offsets, while the
    // fragment shader's vertex SSBO uses 32-bit words.
    struct DrawElementsIndirectCommand {
        std::uint32_t count = 0, instance_count = 1, first_index = 0;
        std::int32_t base_vertex = 0;
        std::uint32_t base_instance = 0;
        bool operator==(const DrawElementsIndirectCommand&) const = default;
    };
    static_assert(sizeof(DrawElementsIndirectCommand) == 20);

    bool BuildCommand(const FarVolumePoolSlot& slot,
                      std::int32_t count,
                      std::uint32_t record,
                      DrawElementsIndirectCommand& out) const noexcept {
        constexpr auto limit = std::numeric_limits<std::uint32_t>::max();
        const auto first = slot.index_offset / sizeof(std::uint32_t);
        if (!Valid(slot, count) || record >= kFarDrawRecordCapacity || first > limit ||
            slot.vertex_offset / sizeof(std::uint32_t) > limit)
            return false;
        out = {.count = static_cast<std::uint32_t>(count),
               .instance_count = 1,
               .first_index = static_cast<std::uint32_t>(first),
               .base_vertex = slot.base_vertex,
               .base_instance = record};
        return true;
    }

private:
    static bool
    Fits(const FarTileRangeAllocator& store, std::uint64_t offset, std::uint64_t bytes) noexcept {
        return offset <= store.capacity_ && bytes <= store.capacity_ - offset && store.granule_ &&
               offset % store.granule_ == 0;
    }
    FarTileRangeAllocator vertices_, indices_;
};

} // namespace Luminumbra::Rendering
