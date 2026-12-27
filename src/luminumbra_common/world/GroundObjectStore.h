#pragma once

#include "../containers/ItemState.h"
#include "ActiveRegionLedger.h"
#include "simulation/SimulationEventBus.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Luminumbra::world {

// Delivery state is persisted with objects and hashed independently of their region projection.
struct GroundNotifications {
    // UINT64_MAX is a serializable exhausted cursor; no event may use that sequence.
    std::uint64_t next_sequence = 0;
    std::vector<luminumbra::simulation::SimulationEvent> events;

    // Matches the persisted projection; "!" marks an unexpected serialization failure.
    [[nodiscard]] std::string canonical_bytes() const noexcept;
};

// One persistent ground object (S5). Positions are integer millimetres; no floating point is ever
// persisted or hashed.
struct GroundObject {
    static constexpr std::uint16_t kSettled = 1;
    // Only in a save: the local player held it. The next body of that player takes it back.
    static constexpr std::uint16_t kHeld = 2;
    std::uint64_t id = 0;
    std::uint32_t type = 0;
    std::int64_t x_mm = 0, y_mm = 0, z_mm = 0;
    std::uint64_t spawn_tick = 0;
    // Ticks this object has aged while its region was due. Never advances for a frozen region.
    std::uint32_t active_age = 0;
    // 0 = never despawns; otherwise the object is removed when active_age reaches it.
    std::uint32_t despawn_after = 0;
    std::uint32_t payload = 0;
    std::uint16_t flags = 0;
    Containers::ItemState state{};
    [[nodiscard]] bool settled() const {
        return (flags & kSettled) != 0;
    }
    bool operator==(const GroundObject&) const = default;
};

// Ordered, bounded store of ground objects keyed by id. Pure data: no IO, no engine access.
class GroundObjectStore {
public:
    // Both limits apply independently. Admission reserves enough bytes for future settling and
    // ageing, so a successful spawn cannot later make its store unsaveable.
    static constexpr std::size_t kMaxObjects = 65536;
    static constexpr std::size_t kMaxFileBytes = 4u * 1024u * 1024u;
    // Horizontal coordinates satisfy |v| < 2^24 metres; vertical coordinates satisfy
    // |y| < 2^20 metres. Bounds apply to the quantized integer millimetres.
    static constexpr std::int64_t kMaxCoordinateMm = 16'777'216'000;
    static constexpr std::int64_t kMaxVerticalMm = 1'048'576'000;
    static constexpr std::int64_t kRegionSizeMm = 512'000;
    static constexpr const char* kSchema = "luminumbra.ground_objects.v2";
    static constexpr const char* kRelativePath = "chunks/region/ground-objects.json";

    // id != 0, type != 0, coordinates in range (see above), flags only kSettled and kHeld, and
    // (despawn_after == 0 or active_age < despawn_after). State must be valid and the
    // item cannot have been made after it appeared on the ground.
    [[nodiscard]] static bool valid(const GroundObject& object);
    // floor(x_mm / 512000), floor(z_mm / 512000) with integer arithmetic.
    [[nodiscard]] static RegionKey region_of(const GroundObject& object);

    // Capacity still needed by items temporarily in hands. They may move before saving.
    struct Reservation {
        Reservation()
            : count(0)
            , bytes(0) {}
        void Hold(GroundObject object);
        void Release(GroundObject object);
        void Include(Reservation other) {
            count += other.count;
            bytes += other.bytes;
        }
        [[nodiscard]] std::size_t size() const {
            return count;
        }

    private:
        friend class GroundObjectStore;
        std::size_t count;
        std::size_t bytes;
    };
    [[nodiscard]] bool
    can_insert(const GroundObject& object, std::size_t notification_bytes, Reservation held) const;
    // Refuses (false, store unchanged) on an invalid object, a duplicate id or a full store.
    // notification_bytes includes queued events and the candidate's spawn event, with separators.
    bool
    insert(const GroundObject& object, std::size_t notification_bytes = 0, Reservation held = {});
    // Cheap definitive lower-bound check before terrain sampling or notification construction.
    // False guarantees insert(object, notification_bytes) would fail.
    [[nodiscard]] bool can_fit(const GroundObject& object,
                               std::size_t notification_bytes = 0) const;
    // Cheap definitive check whether any valid object could fit with this notification floor.
    [[nodiscard]] bool can_fit_any(std::size_t notification_bytes = 0) const;
    // Whether this many more objects fit, whatever they are. notification_bytes are the bytes
    // that queued events take already.
    [[nodiscard]] bool has_room(std::size_t count, std::size_t notification_bytes = 0) const;
    // Removes by id. Returns false when absent.
    bool erase(std::uint64_t id);
    [[nodiscard]] const GroundObject* find(std::uint64_t id) const;
    void clear();
    [[nodiscard]] bool empty() const {
        return m_objects.empty();
    }
    [[nodiscard]] std::size_t size() const {
        return m_objects.size();
    }
    [[nodiscard]] const std::map<std::uint64_t, GroundObject>& objects() const {
        return m_objects;
    }
    // O(log n). True when at least one object lies in the region.
    [[nodiscard]] bool owns_region(RegionKey key) const;
    // O(log n). Number of objects in the region without copying them.
    [[nodiscard]] std::size_t region_size(RegionKey key) const;
    // Objects of the region in ascending id order.
    [[nodiscard]] std::vector<GroundObject> in_region(RegionKey key) const;
    // Visits indexed objects by const reference in ascending id order. Do not mutate the store.
    template<typename Visitor>
    void for_each_in_region(RegionKey key, const Visitor& visit) const {
        const auto it = m_byRegion.find(key);
        if (it == m_byRegion.end()) {
            return;
        }
        for (const std::uint64_t id : it->second) {
            visit(m_objects.at(id));
        }
    }
    // The set of regions that currently hold at least one object, ascending.
    [[nodiscard]] std::vector<RegionKey> regions() const;

    // Attempts to settle an unsettled object. May change ONLY y_mm and set kSettled; returns
    // whether the object is settled afterwards. age_region restores the complete pre-call object
    // (and treats it as unsettled, counting nothing) when the callback changed anything else or
    // left an invalid object.
    using SettleFn = std::function<bool(GroundObject&)>;
    struct AgeResult {
        std::uint64_t aged = 0;              // objects whose active_age advanced
        std::uint64_t settled = 0;           // objects that became settled this call
        std::vector<GroundObject> despawned; // ascending id, final state at removal
    };
    // One tick of ageing for one due region, in ascending id order: unsettled objects try
    // `settle` first, then active_age += 1 (saturating at UINT32_MAX), then an object with
    // despawn_after != 0 and active_age >= despawn_after is removed and reported.
    AgeResult age_region(RegionKey key, const SettleFn& settle);

    // Concrete callbacks stay visible to the compiler throughout the indexed traversal.
    // The callback has the same mutation restrictions as SettleFn and must be callable.
    template<typename Settle>
        requires(std::is_class_v<Settle> && !std::is_base_of_v<SettleFn, Settle> &&
                 std::is_invocable_r_v<bool, const Settle&, GroundObject&>)
    AgeResult age_region(RegionKey key, const Settle& settle) {
        return AgeRegion<true>(key, settle);
    }

    // Canonical file bytes. Empty string when objects and notification state are empty.
    // Format, exactly (no whitespace other than the single trailing newline):
    //   {"schema":"luminumbra.ground_objects.v2","objects":[{"id":N,"type":N,"x_mm":N,
    //   "y_mm":N,"z_mm":N,"spawn_tick":N,"active_age":N,"despawn_after":N,"payload":N,
    //   "condition":N,"made_tick":N,"flags":N},...]}\n
    // An individual item (cell or socketed tool) adds, after "flags", "tool_serial",
    // "cell_serial","cell_charge","cell_progress","cell_damaged","cell_last_turn_plus_one"
    // (all six, in that order). Ordinary items never carry them.
    // (the example is wrapped; the real output is one line). Objects ascend by id.
    // Optional notifications add "notifications":{"next_sequence":N,"events":[...]} to
    // the envelope. Events ascend by sequence and contain tick, lane, sequence, topic, payload.
    // Notifications with non-UTF-8 payloads are left out of the bytes and counted in
    // rejected_payloads so the writer can refuse the save; other failures throw.
    [[nodiscard]] std::string serialize(const GroundNotifications& notifications = {},
                                        std::size_t* rejected_payloads = nullptr) const;
    // Includes reserved future object growth and the notification envelope/cursor.
    [[nodiscard]] bool fits_file_budget(const GroundNotifications& notifications = {}) const;
    // Strict transactional parse. Refuses (false, `error` set, `out` untouched) on: size >
    // kMaxFileBytes, excessive nesting, malformed JSON, wrong schema, unknown/missing/duplicate
    // keys, a non-integer number, any invalid object, ids not strictly ascending, more than
    // kMaxObjects, an id >= `next_id`, or bytes that differ from serialize() of the parsed result
    // (rejects alternate encodings), or object growth reservations plus notifications exceed the
    // file budget. An empty `bytes` is not valid input (callers handle absence
    // themselves).
    static bool parse(std::string_view bytes,
                      std::uint64_t next_id,
                      GroundObjectStore& out,
                      std::string& error,
                      GroundNotifications* notifications = nullptr);

    // Hash text. Empty string when the store is empty, otherwise
    // "ground_objects:v2:" + region_bytes of every object, i.e. objects_bytes(all).
    [[nodiscard]] std::string canonical_bytes() const;
    // Empty string when the region has no objects; otherwise the per-object text of the region's
    // objects in id order: for each object
    // "<id>,<type>,<x_mm>,<y_mm>,<z_mm>,<spawn_tick>,<active_age>,<despawn_after>,<payload>,
    // <condition>,<made_tick>,<flags>;" (one line, decimal, no spaces). An individual item adds
    // ",<tool_serial>,<cell_serial>,<charge>,<progress>,<damaged>,<last_turn_plus_one>" before
    // the ';'.
    // Used by the region digest projection.
    [[nodiscard]] std::string region_bytes(RegionKey key) const;

private:
    [[nodiscard]] std::size_t admitted_bytes(const GroundObject& object,
                                             std::size_t notification_bytes,
                                             Reservation held) const;
    template<bool SettleObjects, typename Settle>
    AgeResult AgeRegion(RegionKey key, const Settle& settle) {
        AgeResult result;
        const auto regionIt = m_byRegion.find(key);
        if (regionIt == m_byRegion.end()) {
            return result;
        }
        // Retain the region entry until iteration ends, including when its last object despawns.
        auto& ids = regionIt->second;
        for (auto idIt = ids.begin(); idIt != ids.end();) {
            const auto current = idIt++;
            const std::uint64_t id = *current;
            const auto objectIt = m_objects.find(id);
            if (objectIt == m_objects.end()) {
                continue;
            }
            GroundObject& live = objectIt->second;

            if constexpr (SettleObjects) {
                if (!live.settled()) {
                    const GroundObject before = live;
                    settle(live);
                    if (!OnlySettleChanged(before, live)) {
                        live = before;
                    } else if (live.settled()) {
                        ++result.settled;
                    }
                }
            }

            if (live.active_age != std::numeric_limits<std::uint32_t>::max()) {
                ++live.active_age;
                ++result.aged;
            }

            if (live.despawn_after != 0 && live.active_age >= live.despawn_after) {
                result.despawned.push_back(live);
                ids.erase(current);
                m_reserved_bytes -= ReservedBytes(live);
                m_objects.erase(objectIt);
            }
        }
        if (ids.empty()) {
            m_byRegion.erase(regionIt);
        }
        return result;
    }

    static std::size_t ReservedBytes(GroundObject object);
    static bool OnlySettleChanged(const GroundObject& before, const GroundObject& after);
    std::map<std::uint64_t, GroundObject> m_objects;
    std::map<RegionKey, std::set<std::uint64_t>> m_byRegion;
    std::size_t m_reserved_bytes = 0;
};

} // namespace Luminumbra::world
