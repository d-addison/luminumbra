#include "ThrownItems.h"

#include "../body/BodySweep.h"
#include "../world/GameSession.h"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <optional>
#include <span>
#include <utility>

namespace Luminumbra::world {
namespace {
using luminumbra::body::ISqrt;
using luminumbra::body::RoundDiv;

constexpr std::int64_t kTicksPerSecond = 30;
constexpr std::int32_t kFallPerTick = 327;   // mm/s, gravity of 9.81 m/s2
constexpr std::int64_t kThrowPerTick = 400;  // mm, 12 m/s
constexpr std::int32_t kFastest = 50'000;    // mm/s
constexpr std::int32_t kFloorSlope = 16'384; // a face within 60 degrees of level
constexpr std::int64_t kMinTicks = 4;

// Room for the item at `at`. False when the world has none now.
bool PutDown(GameSession& session, ThrownItem& thrown, bool on_solid) {
    auto item = thrown.item;
    if (!on_solid)
        return session.ReturnGroundObject(item);
    item.y_mm -= ThrownItems::kRadiusMm;
    return session.RestGroundObject(item);
}

// True when it has come down.
bool Fly(GameSession& session, ThrownItem& thrown, std::uint64_t tick, bool& on_solid) {
    on_solid = false;
    if (thrown.ticks >= ThrownItems::kMaxTicks)
        return true;
    ++thrown.ticks;
    auto& velocity = thrown.velocity_mm_s;
    std::array<std::int32_t, 3> delta{};
    for (std::size_t axis = 0; axis < 3; ++axis)
        delta[axis] = static_cast<std::int32_t>(RoundDiv(velocity[axis], kTicksPerSecond));
    const auto swept = session.SweepBall(
        {thrown.item.x_mm, thrown.item.y_mm, thrown.item.z_mm}, delta, ThrownItems::kRadiusMm);
    // Every world reads the same scene, so all of them put the item down here.
    if (!swept)
        return true;
    auto at = swept->position_mm;
    const bool struck = session.ThrowAtCreatures(thrown, at, ThrownItems::kRadiusMm, tick);
    auto moved = thrown.item;
    moved.x_mm = at[0];
    moved.y_mm = at[1];
    moved.z_mm = at[2];
    if (!GroundObjectStore::valid(moved))
        return true;
    thrown.item = moved;
    // It hurts the animal once and then only falls down beside it.
    if (struck) {
        velocity = {0, std::min(velocity[1], 0), 0};
        return false;
    }
    const bool dropping = velocity[0] == 0 && velocity[2] == 0 && velocity[1] <= 0;
    if (swept->touched && velocity[1] <= 0 && (swept->up_q15 >= kFloorSlope || dropping)) {
        on_solid = !swept->terrain;
        return true;
    }
    // A wall or a ceiling stops it, and it drops.
    if (swept->touched)
        velocity = {0, std::min(velocity[1], 0), 0};
    velocity[1] = std::max(velocity[1] - kFallPerTick, -kFastest);
    return false;
}

std::uint64_t ItemId(const ThrownItem& thrown) {
    return thrown.item.id;
}

std::string Encode(const ThrownItem& thrown) {
    using namespace SessionBytes;
    std::string bytes;
    PutItem(bytes, thrown.item);
    Put(bytes, thrown.player);
    for (const auto speed : thrown.velocity_mm_s)
        Put(bytes, std::bit_cast<std::uint32_t>(speed));
    Put(bytes, thrown.ticks);
    return bytes;
}

// Version 2 records have no serial and no cell. Each is read whole and checked as before, then
// written again in the current layout.
bool UpgradeRecords(std::vector<ComponentRecord>& records, std::string& reason) {
    ThrownItem thrown;
    for (auto& record : records) {
        if (!ThrownItems::Decode(record, thrown, SessionBytes::StateLayout::Previous)) {
            reason = "impossible thrown item";
            return false;
        }
        record.bytes = Encode(thrown);
    }
    return true;
}

} // namespace

// False for every record that no throw makes.
bool ThrownItems::Decode(const ComponentRecord& record,
                         ThrownItem& thrown,
                         SessionBytes::StateLayout layout) {
    using namespace SessionBytes;
    if (record.bytes.size() != (layout == StateLayout::Current ? ThrownItems::kRecordBytes
                                                               : ThrownItems::kPreviousRecordBytes))
        return false;
    std::size_t at = 0;
    thrown.item = GetItem(record.bytes, at, layout);
    thrown.player = Get<std::uint64_t>(record.bytes, at);
    for (auto& speed : thrown.velocity_mm_s)
        speed = std::bit_cast<std::int32_t>(Get<std::uint32_t>(record.bytes, at));
    thrown.ticks = Get<std::uint16_t>(record.bytes, at);
    return thrown.item.id == record.entity && GroundObjectStore::valid(thrown.item) &&
           thrown.item.flags == 0 && thrown.player != 0 && thrown.ticks <= ThrownItems::kMaxTicks &&
           std::ranges::all_of(thrown.velocity_mm_s,
                               [](auto speed) { return speed >= -kFastest && speed <= kFastest; });
}

bool ThrownItems::Register(SessionModuleHost& session, std::string& error) {
    SessionModule module;
    module.state = this;
    module.start = [](void* state, GameSession& world, ModuleRegistry&) noexcept {
        static_cast<ThrownItems*>(state)->m_session = &world;
        return true;
    };
    module.stop = [](void* state, GameSession&) noexcept {
        static_cast<ThrownItems*>(state)->m_session = nullptr;
    };
    module.reports_plant_edits = true;
    module.components = {Codec()};
    // A sweep takes the collision view of the bodies, so everything that reads that view comes
    // first: this follows the last core task, and ready tasks run in the order of their ids.
    module.tasks = {{.id = "thrown.fly",
                     .phase = "Completion",
                     .after = {"terrain.destruction"},
                     .state = this,
                     .run = [](void* state, const SessionTaskContext& context) {
                         static_cast<ThrownItems*>(state)->Step(context.session, context.tick);
                     }}};
    // The component holds all state, and a checkpoint already carries that.
    module.checkpoint = SessionModuleState{.version = 1,
                                           .max_bytes = 1,
                                           .state = this,
                                           .capture =
                                               [](const void*, std::string& bytes) {
                                                   bytes.clear();
                                                   return true;
                                               },
                                           .restore =
                                               [](void*, std::string_view bytes) {
                                                   return bytes.empty();
                                               }};
    const auto result = session.RegisterModule(kModule, std::move(module));
    if (result != SessionModuleResult::Ok)
        error = "Thrown items could not join the session (" +
                std::to_string(static_cast<int>(result)) + ")";
    return result == SessionModuleResult::Ok;
}

bool ThrownItems::Flies(std::uint64_t item) const {
    return std::ranges::binary_search(m_items, item, {}, &ItemId);
}

bool ThrownItems::Throw(std::uint64_t player,
                        const GroundObject& item,
                        const std::array<std::int32_t, 3>& aim_mm) {
    const std::array<std::int64_t, 3> way{
        aim_mm[0] - item.x_mm, aim_mm[1] - item.y_mm, aim_mm[2] - item.z_mm};
    // The reach of a throw keeps this small, and so does a caller without one.
    if (std::ranges::any_of(way, [](auto part) { return std::abs(part) > 100'000; }))
        return false;
    const auto distance = static_cast<std::int64_t>(
        ISqrt(static_cast<std::uint64_t>(way[0] * way[0] + way[1] * way[1] + way[2] * way[2])));
    const auto ticks = std::max(kMinTicks, (distance + kThrowPerTick - 1) / kThrowPerTick);
    std::array<std::int32_t, 3> velocity{};
    for (std::size_t axis = 0; axis < 3; ++axis)
        velocity[axis] = static_cast<std::int32_t>(RoundDiv(way[axis] * kTicksPerSecond, ticks));
    // What gravity takes away until then.
    velocity[1] += static_cast<std::int32_t>(RoundDiv(kFallPerTick * (ticks - 1), 2));
    return Launch(player, item, velocity);
}

bool ThrownItems::Launch(std::uint64_t player,
                         const GroundObject& item,
                         const std::array<std::int32_t, 3>& velocity_mm_s) {
    ThrownItem thrown{.item = item, .player = player};
    thrown.item.flags = 0;
    // What the codec refuses must not start to fly.
    const auto* catalogue = m_session ? m_session->Items() : nullptr;
    const auto tick = m_session ? m_session->GetSimulationTickCount() : WorldClock::kTickLimit;
    if (m_items.size() >= kMaxItems || player == 0 || Flies(item.id) ||
        !GameSession::ValidItemAt(thrown.item, catalogue, tick)) {
        return false;
    }
    for (std::size_t axis = 0; axis < 3; ++axis)
        thrown.velocity_mm_s[axis] = std::clamp(velocity_mm_s[axis], -kFastest, kFastest);
    // Restored items come back in this order, and the order decides who finds room first.
    m_items.insert(std::ranges::lower_bound(m_items, item.id, {}, &ItemId), thrown);
    return true;
}

void ThrownItems::Step(GameSession& session, std::uint64_t tick) {
    std::erase_if(m_items, [&](ThrownItem& thrown) {
        bool on_solid = false;
        if (!Fly(session, thrown, tick, on_solid))
            return false;
        // One that found no room yet waits where it is.
        if (!PutDown(session, thrown, on_solid)) {
            thrown.velocity_mm_s = {};
            return false;
        }
        SessionDeed deed;
        deed.tick = tick;
        deed.player = thrown.player;
        deed.kind = SessionActionKind::Throw;
        deed.landed = true;
        deed.at_mm = {static_cast<std::int32_t>(thrown.item.x_mm),
                      static_cast<std::int32_t>(thrown.item.y_mm),
                      static_cast<std::int32_t>(thrown.item.z_mm)};
        deed.item = thrown.item.id;
        deed.item_type = thrown.item.type;
        m_landed.push_back(deed);
        return true;
    });
    if (m_landed.size() > kMaxItems)
        m_landed.erase(m_landed.begin(), m_landed.end() - static_cast<std::ptrdiff_t>(kMaxItems));
}

ComponentCodec ThrownItems::Codec() {
    ComponentCodec codec;
    codec.id = kComponent;
    codec.version = kComponentVersion;
    codec.previous_version = kPreviousComponentVersion;
    codec.upgrade = &UpgradeRecords;
    codec.state = this;
    codec.max_record_bytes = kMaxItems * (kRecordBytes + ComponentCodec::kRecordOverheadBytes);
    codec.encode = [](const void* state, const entt::registry&, std::vector<ComponentRecord>& out) {
        for (const auto& thrown : static_cast<const ThrownItems*>(state)->m_items)
            out.push_back({thrown.item.id, Encode(thrown)});
        return true;
    };
    static constexpr auto ordered = [](std::span<const ComponentRecord> records) {
        return std::ranges::adjacent_find(
                   records, std::greater_equal<>{}, &ComponentRecord::entity) == records.end();
    };
    codec.validate = [](std::span<const ComponentRecord> records, std::string& reason) {
        if (!ordered(records)) {
            reason = "component identities must be strictly increasing";
            return false;
        }
        ThrownItem thrown;
        Containers::ItemStore serials;
        if (records.size() <= kMaxItems && std::ranges::all_of(records, [&](const auto& record) {
                if (!Decode(record, thrown))
                    return false;
                // One serial, one place: two flights may not carry the same cell or tool.
                if (Containers::SharesSerial(serials, thrown.item.state))
                    return false;
                serials.slots.push_back({"thrown", 1, thrown.item.state});
                return true;
            }))
            return true;
        reason = "impossible thrown item";
        return false;
    };
    codec.decode =
        [](void* state, entt::registry&, std::span<const ComponentRecord> records) noexcept {
            // Preserve existing state untouched when given invalid/unordered records
            // (verified by BodyHealthEdges.HealthAndFlightRecordsMustIncreaseStrictly).
            if (!ordered(records))
                return;
            auto& own = *static_cast<ThrownItems*>(state);
            own.m_items.clear();
            own.m_landed.clear();
            ThrownItem thrown;
            for (const auto& record : records)
                if (Decode(record, thrown))
                    own.m_items.push_back(thrown);
        };
    return codec;
}

} // namespace Luminumbra::world
