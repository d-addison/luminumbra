#pragma once

#include "luminumbra/core/Types.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace Luminumbra::World {

// Multipliers on the local presentation of the replicated weather. Weather
// weights follow WeatherCategory order (clear, overcast, rain, snow, fog).
struct BiomeAtmosphere {
    float wetness_bias = 0;
    float wind_strength = 1;
    float gust_scale = 1;
    std::array<float, 5> weather_weights{1, 1, 1, 1, 1};
    Vec3 day_tint{1};
    Vec3 night_tint{1};

    bool operator==(const BiomeAtmosphere&) const = default;

    Vec3 tint(float daylight) const {
        const float t = std::clamp(daylight, 0.f, 1.f);
        return {std::lerp(night_tint.r, day_tint.r, t),
                std::lerp(night_tint.g, day_tint.g, t),
                std::lerp(night_tint.b, day_tint.b, t)};
    }

    Vec2 wind(Vec2 velocity, float storm) const {
        const float scale = wind_strength * std::lerp(1.f, gust_scale, storm);
        return scale == 1.f ? velocity : velocity * scale;
    }
};

} // namespace Luminumbra::World
