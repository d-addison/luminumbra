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
            kind <= static_cast<std::uint8_t>(Kind::Watch)) ||
           kind == static_cast<std::uint8_t>(Kind::MakeItem) ||
           kind == static_cast<std::uint8_t>(Kind::RepairItem);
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

bool DecodeSessionAction(std::span<const std::uint8_t> bytes, SessionAction& action) {
    action = {};
    if (bytes.size() != kSessionActionBytes)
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

} // namespace Luminumbra::world
