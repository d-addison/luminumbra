#include "SessionAction.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <concepts>
#include <limits>
#include <vector>

namespace Luminumbra::world {
namespace {
using Kind = SessionActionKind;

constexpr std::int32_t kMaxAimMm = 32'000'000;

template<std::unsigned_integral T>
void Put(std::vector<std::uint8_t>& out, T value) {
    for (std::size_t i = 0; i < sizeof(T); ++i)
        out.push_back(static_cast<std::uint8_t>((value >> (8 * i)) & 255u));
}

template<std::unsigned_integral T>
T Get(std::span<const std::uint8_t> in, std::size_t& at) {
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i)
        value |= std::uint64_t{in[at++]} << (8 * i);
    return static_cast<T>(value);
}
} // namespace

bool KnownSessionAction(std::uint8_t kind) {
    return (kind >= static_cast<std::uint8_t>(Kind::Dig) &&
            kind <= static_cast<std::uint8_t>(kLastSessionActionKind)) ||
           kind == static_cast<std::uint8_t>(Kind::MakeItem) ||
           kind == static_cast<std::uint8_t>(Kind::RepairItem);
}

bool GuardedSessionAction(SessionActionKind kind) {
    return kind >= Kind::InstallCell && kind <= kLastSessionActionKind;
}

bool CanonicalSessionGuard(SessionActionKind kind, const SessionGuard& g) {
    const bool container_set = g.container != 0;
    if (g.place >= kSessionGuardPlaces || (!container_set && g.container_revision != 0))
        return false;
    // Every guarded kind but repair acts through the item in the hand.
    switch (kind) {
        case Kind::InstallCell:
            return g.held && g.tool_serial && !g.socket_cell && g.place_serial && !g.place_cell &&
                   !container_set;
        case Kind::EjectCell:
            return g.held && g.tool_serial && g.socket_cell && !g.place_serial && !g.place_cell &&
                   !container_set;
        case Kind::SwapCell:
            return g.held && g.tool_serial && g.socket_cell && g.place_serial && !g.place_cell &&
                   !container_set && g.socket_cell != g.place_serial;
        case Kind::SwapToolCells:
            return g.held && g.tool_serial && g.place_serial && g.tool_serial != g.place_serial &&
                   (g.socket_cell || g.place_cell) && g.socket_cell != g.place_cell &&
                   !container_set;
        case Kind::RepairCell:
            return !g.held && !g.tool_serial && !g.socket_cell && g.place_serial && !g.place_cell &&
                   !container_set;
        case Kind::CrankCell:
            return g.held && !g.tool_serial && !g.socket_cell && !g.place && g.place_serial &&
                   !g.place_cell && !container_set;
        // The transfers that exist already may also name the exact item, which an item tag cannot
        // do for a serialized item. A slot is the one of the action's own subject, so the guard
        // holds only what the subject cannot: the serial found there, and who holds or owns it.
        case Kind::TakeOut:
        case Kind::TakeToPack:
        case Kind::PutFromPack:
            return container_set && !g.held && !g.place && !g.tool_serial && !g.socket_cell &&
                   !g.place_cell && !g.container_revision;
        case Kind::PutIn:
            return container_set && g.held && !g.place && !g.tool_serial && !g.socket_cell &&
                   !g.place_cell && !g.container_revision;
        case Kind::TakeAll:
            // Whatever lies in the container goes; the revision says what the player saw.
            return container_set && !g.held && !g.place && !g.place_serial && !g.tool_serial &&
                   !g.socket_cell && !g.place_cell;
        case Kind::StowInPack:
            return !container_set && g.held && !g.place && !g.tool_serial && !g.socket_cell &&
                   !g.place_cell;
        case Kind::HoldFromPack:
        case Kind::ArrangePack:
            return !container_set && !g.held && !g.tool_serial && !g.socket_cell && !g.place_cell;
        default:
            return false;
    }
}

float SessionActionReach(SessionActionKind kind) {
    switch (kind) {
        case Kind::Dig:
        case Kind::Fill:
            return kSessionTerrainReach;
        case Kind::Plant:
        case Kind::Water:
        case Kind::Fertilize:
        case Kind::Harvest:
            return kSessionFarmReach;
        case Kind::PickUp:
            return kSessionPickUpReach;
        case Kind::Throw:
            return kSessionThrowReach;
        case Kind::Strike:
            return kSessionStrikeReach;
        case Kind::TendFire:
            return kSessionFireReach;
        case Kind::OpenContainer:
        case Kind::CloseContainer:
        case Kind::TakeOut:
        case Kind::PutIn:
        case Kind::TakeToPack:
        case Kind::PutFromPack:
        case Kind::TakeAll:
            return kSessionContainerReach;
        case Kind::Equip:
        case Kind::Eat:
        case Kind::StowInPack:
        case Kind::HoldFromPack:
        case Kind::ArrangePack:
        case Kind::EatFromPack:
        case Kind::ChooseDeathCost:
        case Kind::Watch:
        case Kind::InstallCell:
        case Kind::EjectCell:
        case Kind::SwapCell:
        case Kind::SwapToolCells:
        case Kind::RepairCell:
        case Kind::CrankCell:
        case Kind::MakeItem:
        case Kind::RepairItem:
            break;
    }
    return std::numeric_limits<float>::max();
}

std::optional<std::array<std::int32_t, 3>> SessionActionAim(const Vec3& position) {
    std::array<std::int32_t, 3> aim{};
    for (int axis = 0; axis < 3; ++axis) {
        const double mm = std::round(static_cast<double>(position[axis]) * 1000.0);
        if (!(std::abs(mm) <= kMaxAimMm))
            return std::nullopt;
        aim[static_cast<std::size_t>(axis)] = static_cast<std::int32_t>(mm);
    }
    return aim;
}

std::array<std::uint8_t, kSessionActionBytes> EncodeSessionAction(const SessionAction& action) {
    std::vector<std::uint8_t> bytes;
    bytes.reserve(kSessionActionBytes);
    Put(bytes, action.sequence);
    Put(bytes, static_cast<std::uint8_t>(action.kind));
    for (const auto value : action.aim_mm)
        Put(bytes, std::bit_cast<std::uint32_t>(value));
    Put(bytes, action.subject);
    std::array<std::uint8_t, kSessionActionBytes> out{};
    std::ranges::copy(bytes, out.begin());
    return out;
}

namespace {
// The fixed fields of an action, in whatever envelope it came.
bool DecodeActionFields(std::span<const std::uint8_t> bytes, SessionAction& action) {
    action = {};
    if (bytes.size() < kSessionActionBytes)
        return false;
    std::size_t at = 0;
    SessionAction out;
    out.sequence = Get<std::uint32_t>(bytes, at);
    const auto kind = Get<std::uint8_t>(bytes, at);
    for (auto& value : out.aim_mm)
        value = std::bit_cast<std::int32_t>(Get<std::uint32_t>(bytes, at));
    out.subject = Get<std::uint32_t>(bytes, at);
    if (out.sequence == 0 || !KnownSessionAction(kind) ||
        std::ranges::any_of(out.aim_mm,
                            [](std::int32_t mm) { return mm < -kMaxAimMm || mm > kMaxAimMm; }))
        return false;
    out.kind = static_cast<Kind>(kind);
    action = out;
    return true;
}
} // namespace

bool DecodeSessionAction(std::span<const std::uint8_t> bytes, SessionAction& action) {
    action = {};
    if (bytes.size() != kSessionActionBytes || !DecodeActionFields(bytes, action))
        return false;
    if (GuardedSessionAction(action.kind)) {
        action = {};
        return false;
    }
    return true;
}

std::optional<std::array<std::uint8_t, kGuardedSessionActionBytes>>
EncodeGuardedSessionAction(const SessionAction& action, const SessionGuard& guard) {
    if (!CanonicalSessionGuard(action.kind, guard))
        return std::nullopt;
    std::vector<std::uint8_t> bytes;
    bytes.reserve(kGuardedSessionActionBytes);
    const auto head = EncodeSessionAction(action);
    bytes.insert(bytes.end(), head.begin(), head.end());
    Put(bytes, guard.held);
    Put(bytes, guard.tool_serial);
    Put(bytes, guard.socket_cell);
    Put(bytes, guard.place);
    Put(bytes, guard.place_serial);
    Put(bytes, guard.place_cell);
    Put(bytes, guard.container);
    Put(bytes, guard.container_revision);
    std::array<std::uint8_t, kGuardedSessionActionBytes> out{};
    std::ranges::copy(bytes, out.begin());
    return out;
}

bool DecodeGuardedSessionAction(std::span<const std::uint8_t> bytes,
                                SessionAction& action,
                                SessionGuard& guard) {
    action = {};
    guard = {};
    if (bytes.size() != kGuardedSessionActionBytes ||
        !DecodeActionFields(bytes.first(kSessionActionBytes), action))
        return false;
    std::size_t at = kSessionActionBytes;
    SessionGuard out;
    out.held = Get<std::uint64_t>(bytes, at);
    out.tool_serial = Get<std::uint64_t>(bytes, at);
    out.socket_cell = Get<std::uint64_t>(bytes, at);
    out.place = Get<std::uint8_t>(bytes, at);
    out.place_serial = Get<std::uint64_t>(bytes, at);
    out.place_cell = Get<std::uint64_t>(bytes, at);
    out.container = Get<std::uint64_t>(bytes, at);
    out.container_revision = Get<std::uint32_t>(bytes, at);
    if (!CanonicalSessionGuard(action.kind, out)) {
        action = {};
        return false;
    }
    guard = out;
    return true;
}

bool ParseSessionIdentity(std::string_view text, std::uint64_t& value) {
    value = 0;
    if (text.empty() || text.size() > 20 || (text.size() > 1 && text.front() == '0'))
        return false;
    std::uint64_t parsed = 0;
    for (const char digit : text) {
        if (digit < '0' || digit > '9')
            return false;
        const std::uint64_t next = static_cast<std::uint64_t>(digit - '0');
        if (parsed > (std::numeric_limits<std::uint64_t>::max() - next) / 10)
            return false;
        parsed = parsed * 10 + next;
    }
    value = parsed;
    return true;
}

bool ParseSessionGuard(const SessionGuardText& text, std::uint8_t place, SessionGuard& guard) {
    guard = {};
    SessionGuard out;
    out.place = place;
    const auto identity = [](std::string_view from, std::uint64_t& into) {
        return from.empty() ? (into = 0, true) : ParseSessionIdentity(from, into);
    };
    std::uint64_t revision = 0;
    if (!identity(text.held, out.held) || !identity(text.tool_serial, out.tool_serial) ||
        !identity(text.socket_cell, out.socket_cell) ||
        !identity(text.place_serial, out.place_serial) ||
        !identity(text.place_cell, out.place_cell) || !identity(text.container, out.container) ||
        !identity(text.container_revision, revision) ||
        revision > std::numeric_limits<std::uint32_t>::max()) {
        return false;
    }
    out.container_revision = static_cast<std::uint32_t>(revision);
    guard = out;
    return true;
}

std::string FormatSessionIdentity(std::uint64_t value) {
    return std::to_string(value);
}

} // namespace Luminumbra::world
