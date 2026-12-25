#include "ThrownItems.h"

#include "../body/BodySweep.h"
#include "../world/GameSession.h"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <optional>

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
bool Fly(GameSession& session, ThrownItem& thrown, bool& on_solid) {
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
    auto moved = thrown.item;
    moved.x_mm = swept->position_mm[0];
    moved.y_mm = swept->position_mm[1];
    moved.z_mm = swept->position_mm[2];
    if (!GroundObjectStore::valid(moved))
        return true;
    thrown.item = moved;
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
} // namespace

bool ThrownItems::Throw(std::uint64_t player,
                        const GroundObject& item,
                        const std::array<std::int32_t, 3>& aim_mm) {
    if (m_items.size() >= kMaxItems)
        return false;
    const std::array<std::int64_t, 3> way{
        aim_mm[0] - item.x_mm, aim_mm[1] - item.y_mm, aim_mm[2] - item.z_mm};
    // The reach of a throw keeps this small, and so does a caller without one.
    if (std::ranges::any_of(way, [](auto part) { return std::abs(part) > 100'000; }))
        return false;
    const auto distance = static_cast<std::int64_t>(
        ISqrt(static_cast<std::uint64_t>(way[0] * way[0] + way[1] * way[1] + way[2] * way[2])));
    const auto ticks = std::max(kMinTicks, (distance + kThrowPerTick - 1) / kThrowPerTick);
    ThrownItem thrown{.item = item, .player = player};
    thrown.item.flags = 0;
    for (std::size_t axis = 0; axis < 3; ++axis)
        thrown.velocity_mm_s[axis] =
            static_cast<std::int32_t>(RoundDiv(way[axis] * kTicksPerSecond, ticks));
    // What gravity takes away until then.
    thrown.velocity_mm_s[1] += static_cast<std::int32_t>(RoundDiv(kFallPerTick * (ticks - 1), 2));
    for (auto& speed : thrown.velocity_mm_s)
        speed = std::clamp(speed, -kFastest, kFastest);
    m_items.push_back(thrown);
    return true;
}

void ThrownItems::Step(GameSession& session, std::uint64_t tick, std::vector<SessionDeed>& landed) {
    std::erase_if(m_items, [&](ThrownItem& thrown) {
        bool on_solid = false;
        if (!Fly(session, thrown, on_solid))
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
        landed.push_back(deed);
        return true;
    });
}

void ThrownItems::Capture(std::string& bytes) const {
    using namespace SessionBytes;
    Put(bytes, static_cast<std::uint32_t>(m_items.size()));
    for (const auto& thrown : m_items) {
        PutItem(bytes, thrown.item);
        Put(bytes, thrown.player);
        for (const auto speed : thrown.velocity_mm_s)
            Put(bytes, std::bit_cast<std::uint32_t>(speed));
        Put(bytes, thrown.ticks);
    }
}

bool ThrownItems::Restore(std::string_view bytes) {
    using namespace SessionBytes;
    if (bytes.size() < 4)
        return false;
    std::size_t at = 0;
    const auto count = Get<std::uint32_t>(bytes, at);
    if (count > kMaxItems || bytes.size() != 4 + count * kEntryBytes)
        return false;
    std::vector<ThrownItem> items(count);
    for (auto& thrown : items) {
        thrown.item = GetItem(bytes, at);
        thrown.player = Get<std::uint64_t>(bytes, at);
        for (auto& speed : thrown.velocity_mm_s)
            speed = std::bit_cast<std::int32_t>(Get<std::uint32_t>(bytes, at));
        thrown.ticks = Get<std::uint16_t>(bytes, at);
        if (!GroundObjectStore::valid(thrown.item) || thrown.item.flags != 0 ||
            thrown.player == 0 || thrown.ticks > kMaxTicks ||
            std::ranges::any_of(thrown.velocity_mm_s,
                                [](auto speed) { return speed < -kFastest || speed > kFastest; }))
            return false;
    }
    m_items = std::move(items);
    return true;
}

} // namespace Luminumbra::world
