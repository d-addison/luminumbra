#pragma once

#include <array>
#include <cstdint>

namespace luminumbra::body {

// Walk, sprint, crouch walk and crawl. The default race inherits the balanced preset.
inline constexpr std::array<std::int32_t, 4> kBalancedSpeedsMmS{3600, 6000, 1400, 600};
inline constexpr std::int32_t kDefaultStrideMm = 3600;

} // namespace luminumbra::body
