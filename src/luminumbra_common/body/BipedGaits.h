#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace luminumbra::body {

// Walk, sprint, crouch walk and crawl. The default race inherits the balanced preset.
inline constexpr std::array<std::int32_t, 4> kBalancedSpeedsMmS{3600, 6000, 1400, 600};
inline constexpr std::int32_t kDefaultStrideMm = 3600;

// The movement rules of a biped body: gait speeds, stride, step and contact rules. Every
// saved or replayed body is bound to it through its module digest, so a body carried by
// other rules is refused instead of advancing under rules it was not made for. Change
// this whenever those rules change.
//   biped/1  first controller rules
//   biped/2  slower crouch and crawl; a resident's body is never a floor
inline constexpr std::string_view kBipedMovementPolicy = "biped/2";

} // namespace luminumbra::body
