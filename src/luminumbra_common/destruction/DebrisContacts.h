#pragma once

#include <array>
#include <compare>
#include <cstdint>
#include <functional>

namespace Luminumbra::Destruction {

// World x, z -> surface y. All three coordinates are in millimetres.
using TerrainHeightSampler = std::function<std::int32_t(std::int32_t, std::int32_t)>;

struct AvatarProxy {
    std::uint64_t stable_id = 0;
    std::array<std::int32_t, 3> center_mm{};
    std::int32_t radius_mm = 400;
    std::int32_t half_height_mm = 500; // Half the cylinder, excluding the caps.
};

enum class ContactKind : std::uint8_t {
    Terrain,
    Destructible,
    Avatar
};

struct ContactIdentity {
    ContactKind kind = ContactKind::Terrain;
    std::uint64_t stable_id = 0;
    std::uint8_t fragment = 0xFF;
    auto operator<=>(const ContactIdentity&) const = default;
};

inline constexpr std::int32_t kMinImpactMilliNs = 1000;
inline constexpr std::int32_t kAvatarDamageMilliNs = 20000;
inline constexpr std::int32_t kStructureDamageMilliNs = 50000;

struct DebrisImpact {
    std::uint32_t tick = 0;
    ContactIdentity source;
    ContactIdentity target;
    std::array<std::int32_t, 3> position_mm{};
    std::array<std::int32_t, 3> normal_milli{}; // Direction of impulse on target.
    std::int32_t impulse_milli_ns = 0;          // Estimated normal impulse in mN s.
    std::int32_t damage = 0;                    // Queued for structures, suggested for avatars.
    bool operator==(const DebrisImpact&) const = default;
};

} // namespace Luminumbra::Destruction
