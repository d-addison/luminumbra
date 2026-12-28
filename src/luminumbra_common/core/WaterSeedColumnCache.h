#pragma once

#include "core/WaterSeedInputs.h"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>

namespace Luminumbra {

// A bounded memo of the generated terrain and rest levels at the 16 x 16 cell
// centres of one chunk column. The values depend only on the column's (x, z), the
// resolution and the world's terrain generation (seed, parameters, noise nodes), never
// on the chunk's y, so every vertical chunk of a column asks for the same 512 floats.
//
// The cache is derived data. It is never hashed or persisted and it never changes a
// result: a hit returns the exact bits an inline computation produced under the same
// terrain generation, and a different generation is always a miss.
//
// Nothing here blocks. The slots are guarded by kStripes small mutexes (a slot always uses the
// same one). A lookup or store that finds its stripe taken gives up and the caller computes
// inline, so no thread ever waits on another thread's cache access and nothing is held while
// sampling noise: a stripe is held only for the copy of one slot's 2 KiB. Two threads that miss
// on the same column both compute and both store identical bits. Skipped accesses are counted.
//
// Memory is fixed: kSlots direct-mapped slots, allocated once on the first store. A new column
// replaces whatever shares its slot; there is no growth and no eviction scan.
class WaterSeedColumnCache {
public:
    static constexpr std::size_t kSlots = 4096;
    static constexpr std::size_t kStripes = 64;

    struct Slot {
        std::int32_t column_x = 0;
        std::int32_t column_z = 0;
        std::uint64_t terrain_generation = 0;
        bool valid = false;
        std::array<float, HighWaterSeedInputs::kCells> terrain{};
        std::array<float, HighWaterSeedInputs::kCells> rest{};
    };

    // Bytes held once the first column is stored. Payload is the two float arrays.
    static constexpr std::size_t kMaxResidentBytes = kSlots * sizeof(Slot);
    static constexpr std::size_t kMaxPayloadBytes =
        kSlots * 2 * HighWaterSeedInputs::kCells * sizeof(float);

    WaterSeedColumnCache() = default;
    WaterSeedColumnCache(const WaterSeedColumnCache&) = delete;
    WaterSeedColumnCache& operator=(const WaterSeedColumnCache&) = delete;

    // Copies the cached arrays into `out` and returns true on a hit. Does not touch
    // `out` on a miss.
    [[nodiscard]] bool lookup(std::int32_t column_x,
                              std::int32_t column_z,
                              std::uint64_t terrain_generation,
                              HighWaterSeedInputs& out) const {
        if (!usable(terrain_generation) || !m_allocated.load(std::memory_order_acquire))
            return false;
        const std::size_t index = slot_index(column_x, column_z);
        std::unique_lock<std::mutex> lock(m_stripes[index % kStripes], std::try_to_lock);
        if (!lock.owns_lock()) {
            m_busy_lookups.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        // Read the storage pointer only under the stripe: clear() holds every stripe.
        const Slot* slots = m_slots.get();
        if (!slots)
            return false;
        const Slot& slot = slots[index];
        if (!slot.valid || slot.column_x != column_x || slot.column_z != column_z ||
            slot.terrain_generation != terrain_generation) {
            return false;
        }
        out.terrain = slot.terrain;
        out.rest = slot.rest;
        return true;
    }

    // Remembers a column's arrays. Skipped when the stripe is taken or the generation
    // is the saturated sentinel (consumers then keep sampling inline).
    void store(std::int32_t column_x,
               std::int32_t column_z,
               std::uint64_t terrain_generation,
               const HighWaterSeedInputs& computed) {
        if (!usable(terrain_generation) || !ensure_allocated())
            return;
        const std::size_t index = slot_index(column_x, column_z);
        std::unique_lock<std::mutex> lock(m_stripes[index % kStripes], std::try_to_lock);
        if (!lock.owns_lock()) {
            m_busy_stores.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        Slot* slots = m_slots.get();
        if (!slots)
            return;
        Slot& slot = slots[index];
        slot.column_x = column_x;
        slot.column_z = column_z;
        slot.terrain_generation = terrain_generation;
        slot.terrain = computed.terrain;
        slot.rest = computed.rest;
        slot.valid = true;
    }

    // Drops every column and the storage. Call when the terrain generation changes;
    // an old column could never hit again, this only returns the memory.
    void clear() {
        const std::lock_guard<std::mutex> alloc_lock(m_alloc_mutex);
        for (auto& stripe : m_stripes)
            stripe.lock();
        m_allocated.store(false, std::memory_order_release);
        m_slots.reset();
        for (auto& stripe : m_stripes)
            stripe.unlock();
    }

    [[nodiscard]] std::size_t resident_bytes() const {
        return m_allocated.load(std::memory_order_acquire) ? kSlots * sizeof(Slot) : 0;
    }
    // Accesses that gave up because another thread held the stripe (each one cost a miss
    // or a skipped store, never a wrong result).
    [[nodiscard]] std::uint64_t busy_lookups() const {
        return m_busy_lookups.load(std::memory_order_relaxed);
    }
    [[nodiscard]] std::uint64_t busy_stores() const {
        return m_busy_stores.load(std::memory_order_relaxed);
    }

private:
    static bool usable(std::uint64_t terrain_generation) {
        return terrain_generation != std::numeric_limits<std::uint64_t>::max();
    }

    // Allocates the table once, outside every stripe. A thread that finds the allocation under
    // way skips its store rather than waiting.
    bool ensure_allocated() {
        if (m_allocated.load(std::memory_order_acquire))
            return true;
        std::unique_lock<std::mutex> alloc_lock(m_alloc_mutex, std::try_to_lock);
        if (!alloc_lock.owns_lock())
            return false;
        if (!m_allocated.load(std::memory_order_acquire)) {
            auto slots = std::make_unique<Slot[]>(kSlots);
            for (auto& stripe : m_stripes)
                stripe.lock();
            m_slots = std::move(slots);
            for (auto& stripe : m_stripes)
                stripe.unlock();
            m_allocated.store(true, std::memory_order_release);
        }
        return true;
    }

    static std::size_t slot_index(std::int32_t column_x, std::int32_t column_z) {
        // splitmix64 finalizer over the packed column; spreads neighbouring columns.
        std::uint64_t h = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(column_x)) << 32) |
                          static_cast<std::uint32_t>(column_z);
        h ^= h >> 30;
        h *= 0xbf58476d1ce4e5b9ULL;
        h ^= h >> 27;
        h *= 0x94d049bb133111ebULL;
        h ^= h >> 31;
        return static_cast<std::size_t>(h % kSlots);
    }

    mutable std::array<std::mutex, kStripes> m_stripes;
    std::mutex m_alloc_mutex;
    std::atomic<bool> m_allocated{false};
    std::unique_ptr<Slot[]> m_slots;
    mutable std::atomic<std::uint64_t> m_busy_lookups{0};
    mutable std::atomic<std::uint64_t> m_busy_stores{0};
};

} // namespace Luminumbra
