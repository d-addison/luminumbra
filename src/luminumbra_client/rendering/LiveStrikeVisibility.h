#pragma once

#include <algorithm>
#include <cmath>

#include "luminumbra_common/systems/WeatherSystem.h"

namespace Luminumbra::Rendering {

inline constexpr float kLiveStrikeClearRangeM = 3000.0f;
inline constexpr float kLiveStrikeFogRangeM = 1200.0f;
inline constexpr float kLiveStrikeGroundFlashRangeM = 1500.0f;
inline constexpr float kLiveStrikeStormFootprintM = 220.0f;
inline constexpr float kLiveStrikeBasePulse = 0.22f;
inline constexpr float kLiveStrikeGroundFlashPeak = 0.55f;

struct LiveStrikeCameraWeather {
    Systems::WeatherCategory category = Systems::WeatherCategory::Clear;
    float precip_intensity = 0.0f;
    float storm_intensity = 0.0f;
};

struct LiveStrikeView {
    bool visible = false;
    float pulse = 0.0f;
    float ground_flash = 0.0f;
};

[[nodiscard]] inline float LiveStrikeVisibleRangeM(const LiveStrikeCameraWeather& weather) {
    if (weather.category == Systems::WeatherCategory::Fog) {
        return kLiveStrikeFogRangeM;
    }
    // Treat unknown precipitation as dry air; infinities saturate at the endpoints.
    const float precip =
        weather.precip_intensity > 0.0f ? std::min(weather.precip_intensity, 1.0f) : 0.0f;
    return kLiveStrikeClearRangeM * (1.0f - 0.4f * precip);
}

[[nodiscard]] inline LiveStrikeView
EvaluateLiveStrike(float distance_m, float magnitude, const LiveStrikeCameraWeather& weather) {
    const float range = LiveStrikeVisibleRangeM(weather);
    if (!std::isfinite(distance_m) || distance_m < 0.0f || std::isnan(magnitude) ||
        distance_m >= range ||
        (distance_m < kLiveStrikeStormFootprintM && !(weather.storm_intensity > 0.0f))) {
        return {};
    }
    const float strength = std::clamp(magnitude, 0.2f, 1.0f);
    const float fade_start = 0.6f * range;
    const float fade_t = std::clamp((distance_m - fade_start) / (range - fade_start), 0.0f, 1.0f);
    const float fade = fade_t * fade_t * (3.0f - 2.0f * fade_t);
    return {.visible = true,
            .pulse = kLiveStrikeBasePulse * strength / (1.0f + distance_m / 400.0f) * (1.0f - fade),
            .ground_flash =
                kLiveStrikeGroundFlashPeak * strength *
                (1.0f - std::clamp(distance_m / kLiveStrikeGroundFlashRangeM, 0.0f, 1.0f))};
}

} // namespace Luminumbra::Rendering
