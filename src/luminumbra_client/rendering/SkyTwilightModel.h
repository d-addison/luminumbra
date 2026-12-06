#pragma once

#include <glm/glm.hpp>

namespace Luminumbra::Rendering {

// Sin of the sun elevation at the twilight limits.
inline constexpr float kSkyTwilightAstronomicalSin = -0.30901699f; // sin(-18 degrees)
inline constexpr float kSkyTwilightRiseEndSin = -0.12f;            // about -6.9 degrees
inline constexpr float kSkyTwilightFadeStartSin = 0.05f;
inline constexpr float kSkyTwilightFadeEndSin = 0.30f;
inline constexpr float kSkyTwilightWarmStartSin = -0.2079f; // about -12 degrees
inline constexpr float kSkyTwilightWarmEndSin = -0.035f;    // about -2 degrees
inline constexpr float kSkyNightFloorBlendStart = -0.35f;
inline constexpr float kSkyNightFloorBlendEnd = 0.6f;

// Twilight glow strength [0,1] from sin(sun elevation). Exactly 0 at or below -18 degrees,
// rises monotonically through nautical and civil twilight, and hands over to the
// scattering dome as the sun climbs past the horizon.
inline float SkyTwilightGlow(float sun_up_factor) {
    const float rise =
        glm::smoothstep(kSkyTwilightAstronomicalSin, kSkyTwilightRiseEndSin, sun_up_factor);
    const float fade =
        1.0f - glm::smoothstep(kSkyTwilightFadeStartSin, kSkyTwilightFadeEndSin, sun_up_factor);
    return rise * fade;
}

// 0 = cool (deep blue) glow, 1 = warm (orange) glow; monotonic in the sun elevation.
inline float SkyTwilightWarmth(float sun_up_factor) {
    return glm::smoothstep(kSkyTwilightWarmStartSin, kSkyTwilightWarmEndSin, sun_up_factor);
}

// Horizon-to-zenith blend of the night floor, a wide smooth ramp with no step at the horizon row.
inline float SkyNightFloorBlend(float view_y) {
    return glm::smoothstep(kSkyNightFloorBlendStart, kSkyNightFloorBlendEnd, view_y);
}

} // namespace Luminumbra::Rendering
