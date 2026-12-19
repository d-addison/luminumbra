#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <span>

namespace Luminumbra::TestSupport {
using RoutePixel = std::array<std::uint8_t, 4>;
struct StepPair {
    RoutePixel step, ground;
};
// Input is lighting_pass output, gamma 2.2, after tone mapping.
// Run individually per view so a bright route cannot compensate for a dark one.
inline bool Readable(std::span<const StepPair> pairs) {
    std::size_t passed = 0, clipped = 0;
    const auto luminance = [&](RoutePixel p) {
        if (std::max({p[0], p[1], p[2]}) == 255 || std::max({p[0], p[1], p[2]}) <= 4 || p[3] != 255)
            ++clipped;
        return .2126 * std::pow(p[0] / 255., 2.2) + .7152 * std::pow(p[1] / 255., 2.2) +
               .0722 * std::pow(p[2] / 255., 2.2);
    };
    for (const auto& pair : pairs) {
        const double a = luminance(pair.step) + .05, b = luminance(pair.ground) + .05;
        if (std::max(a, b) >= 1.5 * std::min(a, b))
            ++passed;
    }
    return !pairs.empty() && 100 * passed >= 95 * pairs.size() && 100 * clipped < 2 * pairs.size();
}
} // namespace Luminumbra::TestSupport
