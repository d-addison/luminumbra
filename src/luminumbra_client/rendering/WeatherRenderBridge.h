#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <tuple>

#include <glm/glm.hpp>

#include "RenderFrameTypes.h"
#include "luminumbra_common/systems/WeatherSystem.h"
#include "luminumbra_common/world/BiomeAtmosphere.h"

// Live weather bridge: the pure mapping from a
// replicated WeatherSystem sample to the render-side weather + cloud state PODs.
// This is the same sample->state shape the WeatherVisual scenario builds inline,
// WITHOUT the scenario's capture floors (max(precip,1), max(storm,0.4) — those
// exist to stabilize gate captures and stay scenario-local). It is one-way:
// reads sim state, writes render PODs, feeds nothing back, and never affects world_hash.
//
// Wired per frame from live play behind `render.live_weather`, enabled in the
// shipped config. Unit-tested as pure functions (WeatherRenderBridge CTests).
namespace Luminumbra::Rendering::WeatherBridge {

// Wind speed (m/s) that maps to full overlay wind strength — the scenario's
// verbatim scaling constant.
inline constexpr float kWindFullStrength = 13.0f;

inline float CategoryWeight(const World::BiomeAtmosphere& biome,
                            Systems::WeatherCategory category) {
    static_assert(std::tuple_size_v<decltype(biome.weather_weights)> ==
                  Systems::kWeatherCategoryCount);
    const auto index = static_cast<std::size_t>(category);
    return index < biome.weather_weights.size() ? biome.weather_weights[index] : 1.f;
}

// The camera and listener hear and see the same storm. Keep the category,
// replicated sample, surface history and strike schedule untouched.
inline Systems::WeatherSample LocalSample(Systems::WeatherSample sample,
                                          const World::BiomeAtmosphere& biome) {
    const float weight = CategoryWeight(biome, sample.category);
    sample.wind = biome.wind(sample.wind, sample.storm_intensity);
    if (weight != 1) {
        sample.precip_intensity = std::clamp(sample.precip_intensity * weight, 0.f, 1.f);
        sample.storm_intensity = std::clamp(sample.storm_intensity * weight, 0.f, 1.f);
    }
    return sample;
}

inline WeatherRenderState BuildWeatherRenderState(const Systems::WeatherSample& s,
                                                  const Systems::SurfaceWeather* surface = nullptr,
                                                  const World::BiomeAtmosphere& biome = {}) {
    using Systems::WeatherCategory;
    WeatherRenderState w;
    w.driven = true;
    const float precip = std::clamp(s.precip_intensity, 0.0f, 1.0f);
    // Rain vs snow split on the category; Overcast/Fog can still drizzle (the
    // precip field says so), which reads as rain.
    w.rain_intensity = (s.category == WeatherCategory::Snow) ? 0.0f : precip;
    w.snow_intensity = (s.category == WeatherCategory::Snow) ? precip : 0.0f;
    // The aerial pass already supplies clear-air haze. Add the lowland weather
    // layer only for actual fog; an unconditional veil whitened dry terrain.
    if (s.category == WeatherCategory::Fog)
        w.fog_density = 0.4f * CategoryWeight(biome, s.category);
    w.storm_intensity = std::clamp(s.storm_intensity, 0.0f, 1.0f);
    w.wetness = precip;
    if (surface) {
        w.surface = *surface;
        w.wetness = std::max(surface->global.film, surface->global.pores);
    }
    if (biome.wetness_bias != 0) {
        const auto biased = [&](float amount) {
            return std::clamp(amount + biome.wetness_bias, 0.f, 1.f);
        };
        const auto adjust = [&](Systems::SurfaceHistory& history) {
            history.film = biased(history.film);
            history.pores = biased(history.pores);
        };
        w.wetness = biased(w.wetness);
        adjust(w.surface.global);
        for (auto& region : w.surface.regions)
            adjust(region);
    }
    const float wlen = std::sqrt(s.wind.x * s.wind.x + s.wind.y * s.wind.y);
    if (wlen > 1e-4f) {
        w.wind_direction = glm::vec3(s.wind.x / wlen, 0.0f, s.wind.y / wlen);
        w.wind_strength = std::clamp(wlen / kWindFullStrength, 0.0f, 1.0f);
    }
    return w;
}

// Sky-cover fraction per category — the large-scale look of each weather state.
inline float CloudCoverageFor(Systems::WeatherCategory category, float storm_intensity) {
    using Systems::WeatherCategory;
    float base = 0.42f; // Scattered fair-weather cover
    switch (category) {
        case WeatherCategory::Clear:
            break;
        case WeatherCategory::Overcast:
            base = 0.70f;
            break;
        case WeatherCategory::Rain:
            base = 0.80f;
            break;
        case WeatherCategory::Snow:
            base = 0.75f;
            break;
        case WeatherCategory::Fog:
            base = 0.60f;
            break;
    }
    // An active storm pushes toward full cover regardless of category.
    return std::clamp(base + 0.25f * std::clamp(storm_intensity, 0.0f, 1.0f), 0.0f, 1.0f);
}

// The pipeline owns live cloud scroll. This sample's nominal drift points
// downwind; its noise sampling offset has the opposite sign because consumers
// sample worldXZ + scroll_offset. Metres of drift per tick at full wind.
inline constexpr float kCloudScrollMetresPerTick = 0.35f;

// sun_travel_dir defaults to overhead — the same POD default the WeatherVisual
// scenario ships (the passes register the live sun themselves where needed).
inline CloudRenderState
BuildCloudRenderState(const Systems::WeatherSample& s,
                      std::uint64_t simTick,
                      const glm::vec3& sun_travel_dir = glm::vec3(0.0f, -1.0f, 0.0f),
                      const World::BiomeAtmosphere& biome = {}) {
    CloudRenderState c;
    c.enabled = true;
    c.shadow_enabled = true;
    c.coverage_amount = CloudCoverageFor(s.category, s.storm_intensity);
    const float delta = c.coverage_amount * (CategoryWeight(biome, s.category) - 1);
    c.biome_variation = std::clamp(biome.wetness_bias + delta, -1.f, 1.f);
    const float wlen = std::sqrt(s.wind.x * s.wind.x + s.wind.y * s.wind.y);
    const glm::vec2 wind_dir =
        (wlen > 1e-4f) ? glm::vec2(s.wind.x / wlen, s.wind.y / wlen) : glm::vec2(1.0f, 0.0f);
    const float wind01 = std::clamp(wlen / kWindFullStrength, 0.0f, 1.0f);
    const float phase = static_cast<float>(simTick % 4320000ull); // wraps ~40 h; float-safe
    c.scroll_offset = -wind_dir * (phase * kCloudScrollMetresPerTick * (0.35f + 0.65f * wind01));
    // Fair-weather clouds still shade the ground. Use the same biome-adjusted
    // cover as the dome and projected field, with a ceiling for storm decks.
    const float coverage = c.coverage_amount + c.biome_variation;
    c.shadow_strength = std::clamp((coverage - 0.15f) * 0.85f, 0.18f, 0.65f);
    c.sun_travel_dir = sun_travel_dir;
    return c;
}

} // namespace Luminumbra::Rendering::WeatherBridge
