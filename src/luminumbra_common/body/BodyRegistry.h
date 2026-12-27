#pragma once

// The set of bodies a session steps itself.
//
// A body participates only while it has an entry here. An empty registry is
// the legacy session: nothing in the host changes, no hash moves. Entries keep
// their insertion order so a host or test can prove the step never depends on
// storage order; every walk that matters uses the typed-key order instead.
//
// The module is pure: no clock, device, renderer or runtime handle.

#include "body/BodyMotion.h"
#include "body/BodySweep.h"
#include "body/IntentLedger.h"

#include <algorithm>
#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <utility>
#include <vector>

namespace luminumbra::body {

inline constexpr std::uint32_t kNoHostSlot = 0xffffffffu;

// Velocity added to a body at the start of the first step after `tick`, never
// at `tick` itself: an impulse produced during tick N (a rigid update or a pair
// contact) waits for tick N + 1 and is applied once.
struct BodyImpulse {
    std::uint64_t tick = 0; // the tick that produced it
    BodyKey source;
    std::array<std::int32_t, 3> delta_mm_s{};
    friend constexpr bool operator==(const BodyImpulse&, const BodyImpulse&) = default;
};

struct BodyEntry {
    IntentLedger ledger;
    SweepShapeSet shapes;
    MotionProfile profile;
    // Defaults to starting every head edge.
    LegalityFn legality;
    // Ordered by the step that produced them (pair order within a step).
    std::vector<BodyImpulse> pending;
    // The legacy character slot this body replaces, or kNoHostSlot.
    std::uint32_t host_slot = kNoHostSlot;
    // Consecutive ticks this body ended Held or Unproven (BodyStep.h). Counted
    // by StepBodies when it publishes; zero after any other tick. A diagnostic
    // only: it is in no hash, no save and no wire layout.
    std::uint32_t held_ticks = 0;
    // Last known total mass in grams (0 keeps the equal split of pair impulses).
    // Preserved when a body is held so touching peers still get the right ratio.
    // It is in no hash, no save and no wire layout.
    std::uint32_t mass_g = 0;

    BodyEntry(BodyState initial, SweepShapeSet shape_set)
        : ledger(std::move(initial))
        , shapes(shape_set) {}
};

class BodyRegistry {
public:
    // Refuses an invalid or duplicate key (identity is the key including its
    // generation).
    bool Add(BodyEntry entry) {
        const BodyKey key = entry.ledger.state().key;
        if (!key.valid() || Find(key) != nullptr) {
            return false;
        }
        entries_.push_back(std::move(entry));
        return true;
    }

    bool Remove(const BodyKey& key) {
        const auto it = std::find_if(entries_.begin(), entries_.end(), [&](const BodyEntry& e) {
            return e.ledger.state().key == key;
        });
        if (it == entries_.end()) {
            return false;
        }
        entries_.erase(it);
        return true;
    }

    [[nodiscard]] BodyEntry* Find(const BodyKey& key) {
        for (BodyEntry& entry : entries_) {
            if (entry.ledger.state().key == key) {
                return &entry;
            }
        }
        return nullptr;
    }
    [[nodiscard]] const BodyEntry* Find(const BodyKey& key) const {
        for (const BodyEntry& entry : entries_) {
            if (entry.ledger.state().key == key) {
                return &entry;
            }
        }
        return nullptr;
    }

    [[nodiscard]] bool empty() const noexcept {
        return entries_.empty();
    }
    [[nodiscard]] std::size_t size() const noexcept {
        return entries_.size();
    }
    // Insertion order; storage order is not a contract.
    [[nodiscard]] std::vector<BodyEntry>& entries() noexcept {
        return entries_;
    }
    [[nodiscard]] const std::vector<BodyEntry>& entries() const noexcept {
        return entries_;
    }

    // Indices into entries() in ascending typed-key order.
    [[nodiscard]] std::vector<std::size_t> SortedIndices() const {
        std::vector<std::size_t> order(entries_.size());
        std::iota(order.begin(), order.end(), std::size_t{0});
        std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
            return CompareKeys(entries_[a].ledger.state().key, entries_[b].ledger.state().key) < 0;
        });
        return order;
    }

private:
    std::vector<BodyEntry> entries_;
};

} // namespace luminumbra::body
