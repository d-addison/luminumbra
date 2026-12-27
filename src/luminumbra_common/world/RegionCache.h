#pragma once

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <unordered_map>
#include <utility>

namespace Luminumbra::World {

// Values that a pure function gives for one region of the world. A full cache only costs time:
// an evicted region is built again, bit for bit the same. Safe from any thread.
template<typename Value>
class RegionCache {
public:
    using Key = std::pair<std::int64_t, std::int64_t>;
    using Entry = std::shared_ptr<const Value>;
    struct Stats {
        std::size_t entries = 0;
        std::size_t peak_entries = 0;
        std::uint64_t built = 0;
        std::uint64_t waits = 0; // callers that had to wait for another thread's build
        std::uint64_t looks = 0; // entries examined to make room for new ones
    };

    explicit RegionCache(std::size_t capacity)
        : m_capacity(std::max<std::size_t>(1, capacity)) {}

    // Shows the region to visit without taking ownership of it. False when it is missing.
    template<typename Visit>
    bool read(const Key& key, Visit&& visit) const {
        const std::shared_lock lock(m_mutex);
        const auto found = m_index.find(key);
        if (found == m_index.end())
            return false;
        // Readers share this flag: write it only when it changes.
        if (!found->second->used.load(std::memory_order_relaxed))
            found->second->used.store(true, std::memory_order_relaxed);
        std::forward<Visit>(visit)(found->second->value);
        return true;
    }

    bool contains(const Key& key) const {
        const std::shared_lock lock(m_mutex);
        return m_index.contains(key);
    }

    // One thread builds a missing region; the others that need it wait for that build, which must
    // not ask this cache for anything. If it throws, the next one in line builds.
    template<typename Build>
    Entry get(const Key& key, Build&& build) {
        return find_or_build(
            key,
            [&] { return std::make_shared<const Value>(std::forward<Build>(build)()); },
            true);
    }

    // A builder can supply its own immutable entry. A null entry is a cached negative result.
    template<typename Build>
    Entry get_shared(const Key& key, Build&& build) {
        return find_or_build(key, std::forward<Build>(build), true);
    }

    // Like get, but null instead of waiting while another thread builds the region.
    template<typename Build>
    Entry try_get(const Key& key, Build&& build) {
        return find_or_build(
            key,
            [&] { return std::make_shared<const Value>(std::forward<Build>(build)()); },
            false);
    }

    // Keeps a value built elsewhere, or returns the one that got here first.
    Entry insert(const Key& key, const Entry& value) {
        const std::unique_lock lock(m_mutex);
        if (const auto found = m_index.find(key); found != m_index.end())
            return found->second->value;
        store(key, value);
        return value;
    }

    template<typename Visit>
    void for_each(Visit&& visit) const {
        const std::shared_lock lock(m_mutex);
        for (const auto& slot : m_slots)
            visit(*slot.value);
    }

    std::size_t capacity() const {
        const std::shared_lock lock(m_mutex);
        return m_capacity;
    }

    Stats stats() const {
        const std::shared_lock lock(m_mutex);
        return {m_slots.size(), m_peak, m_built, m_waits.load(std::memory_order_relaxed), m_looks};
    }

    // Diagnostics only. Visiting does not refresh entries or move the eviction hand.
    template<typename Visit>
    void visit_entries(Visit&& visit) const {
        const std::shared_lock lock(m_mutex);
        for (const auto& slot : m_slots)
            visit(slot.value);
    }

private:
    struct Slot {
        Slot(const Key& slot_key, Entry slot_value)
            : key(slot_key)
            , value(std::move(slot_value)) {}
        Key key;
        Entry value;
        mutable std::atomic<bool> used{true};
    };
    struct Hash {
        std::size_t operator()(const Key& key) const {
            auto mixed = static_cast<std::uint64_t>(key.first) * 0x9E3779B97F4A7C15ull;
            mixed = (mixed ^ (mixed >> 32)) + static_cast<std::uint64_t>(key.second);
            mixed *= 0xD6E8FEB86659FD93ull;
            return static_cast<std::size_t>(mixed ^ (mixed >> 32));
        }
    };
    // Eviction looks at no more slots than this, however large the cache is.
    static constexpr int kMaxLooks = 16;

    // build gives the entry itself.
    template<typename Build>
    Entry find_or_build(const Key& key, Build&& build, bool wait) {
        Entry entry;
        const auto keep = [&](const Entry& value) {
            entry = value;
        };
        if (read(key, keep))
            return entry;
        {
            std::unique_lock lock(m_build_mutex);
            for (bool waited = false;; waited = true) {
                if (read(key, keep))
                    return entry;
                if (m_building.insert(key).second)
                    break;
                if (!wait)
                    return nullptr;
                m_waits.fetch_add(waited ? 0 : 1, std::memory_order_relaxed);
                m_build_done.wait(lock);
            }
        }
        struct Claim {
            RegionCache& cache;
            const Key& key;
            ~Claim() {
                const std::lock_guard lock(cache.m_build_mutex);
                cache.m_building.erase(key);
                cache.m_build_done.notify_all();
            }
        } const claim{*this, key};
        entry = std::forward<Build>(build)();
        {
            const std::unique_lock lock(m_mutex);
            store(key, entry);
        }
        return entry;
    }

    // Needs m_mutex; the key is not in the cache.
    void store(const Key& key, const Entry& value) {
        ++m_built;
        if (m_slots.size() < m_capacity) {
            m_slots.emplace_back(key, value);
            m_index.emplace(key, &m_slots.back());
            m_peak = std::max(m_peak, m_slots.size());
            return;
        }
        // The hand passes over regions read since its last visit, oldest first.
        Slot* slot = nullptr;
        for (int look = 0; look < kMaxLooks; ++look) {
            ++m_looks;
            slot = &m_slots[m_hand];
            m_hand = (m_hand + 1) % m_slots.size();
            if (!slot->used.exchange(false, std::memory_order_relaxed))
                break;
        }
        m_index.erase(slot->key);
        slot->key = key;
        slot->value = value;
        slot->used.store(true, std::memory_order_relaxed);
        m_index.emplace(key, slot);
    }

    mutable std::shared_mutex m_mutex;
    std::unordered_map<Key, Slot*, Hash> m_index;
    std::deque<Slot> m_slots;
    std::size_t m_capacity;
    std::size_t m_hand = 0;
    std::size_t m_peak = 0;
    std::uint64_t m_built = 0;
    std::uint64_t m_looks = 0;
    std::atomic<std::uint64_t> m_waits{0};

    std::mutex m_build_mutex;
    std::condition_variable m_build_done;
    std::set<Key> m_building;
};

} // namespace Luminumbra::World
