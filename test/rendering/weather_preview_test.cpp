#include <gtest/gtest.h>

#include "luminumbra_client/app/WeatherPreview.h"
#include "luminumbra_client/rendering/WeatherOverlayModel.h"

#include <algorithm>
#include <limits>

namespace {
using Luminumbra::Client::App::WeatherPresetAt;
using Luminumbra::Client::App::WeatherPreviewOverride;
using Luminumbra::Rendering::WeatherRenderState;
using Luminumbra::Rendering::WeatherType;

// CPU-only renderer interface with the same driven/debug setter distinction.
struct WeatherPipeline {
    WeatherType weather = WeatherType::None;
    float intensity = 0.0f;
    WeatherRenderState state;
    int writes = 0;

    WeatherType get_weather_type() const {
        return weather;
    }
    float get_weather_intensity() const {
        return intensity;
    }
    const WeatherRenderState& get_weather_state() const {
        return state;
    }
    void set_weather(WeatherType type, float amount) {
        weather = type;
        intensity = std::clamp(amount, 0.0f, 1.0f);
        state.driven = false;
        ++writes;
    }
    void set_weather_state(const WeatherRenderState& next) {
        state = next;
        state.driven = true;
        const auto classification = Luminumbra::Rendering::ClassifyWeatherState(state);
        weather = classification.type;
        intensity = classification.intensity;
        ++writes;
    }
};
} // namespace

TEST(WeatherPreview, SixChoicesRunFromLiveThroughStorm) {
    EXPECT_FALSE(WeatherPresetAt(0).active);
    // Clear is an active choice: it replaces the world's weather with none.
    EXPECT_TRUE(WeatherPresetAt(1).active);
    EXPECT_EQ(WeatherPresetAt(1).weather, WeatherType::None);
    EXPECT_FLOAT_EQ(WeatherPresetAt(1).intensity, 0.0f);
    int index = 2;
    for (const auto weather :
         {WeatherType::Fog, WeatherType::Rain, WeatherType::Snow, WeatherType::Storm}) {
        const auto preset = WeatherPresetAt(index++);
        EXPECT_TRUE(preset.active);
        EXPECT_EQ(preset.weather, weather);
        EXPECT_FLOAT_EQ(preset.intensity, 0.7f);
    }
}

TEST(WeatherPreview, AnyIndexWrapsToOneOfTheSixChoices) {
    for (const int index :
         {-7, -1, 0, 3, 6, std::numeric_limits<int>::max(), std::numeric_limits<int>::min()}) {
        const auto expected = (static_cast<long long>(index) % 6 + 6) % 6;
        EXPECT_EQ(WeatherPresetAt(index).index, expected);
    }
    EXPECT_EQ(WeatherPresetAt(-1).weather, WeatherType::Storm);
}

TEST(WeatherPreview, StepsBackToLiveRestoreTheOriginalWeather) {
    for (const auto underlying : {WeatherType::None, WeatherType::Fog, WeatherType::Snow}) {
        for (const float intensity : {0.0f, 1.0f}) {
            WeatherPipeline pipeline;
            pipeline.set_weather(underlying, intensity);
            WeatherPreviewOverride weather_override;
            // Clear, fog, rain, snow, storm, live, clear. No live writer runs.
            for (int index = 1; index <= 7; ++index) {
                weather_override.Restore(pipeline);
                const auto preset = WeatherPresetAt(index);
                if (preset.active) {
                    weather_override.Apply(pipeline, preset.weather, preset.intensity);
                    EXPECT_EQ(pipeline.weather, preset.weather);
                    EXPECT_FLOAT_EQ(pipeline.intensity, preset.intensity);
                } else {
                    EXPECT_EQ(pipeline.weather, underlying);
                    EXPECT_FLOAT_EQ(pipeline.intensity, intensity);
                    EXPECT_FALSE(pipeline.state.driven);
                }
            }
        }
    }
}

TEST(WeatherPreview, RestorePreservesFullDrivenWeatherAndRepeatedApplyKeepsOriginal) {
    WeatherPipeline pipeline;
    WeatherRenderState original;
    original.driven = true;
    original.rain_intensity = 0.2f;
    original.snow_intensity = 0.3f;
    original.fog_density = 0.4f;
    original.storm_intensity = 0.5f;
    original.wetness = 0.6f;
    original.wind_direction = glm::vec3(0.0f, 0.0f, -1.0f);
    original.wind_strength = 0.8f;
    pipeline.set_weather_state(original);
    const auto original_type = pipeline.weather;
    const float original_intensity = pipeline.intensity;
    WeatherPreviewOverride weather_override;
    weather_override.Apply(pipeline, WeatherType::Rain, 0.7f);
    weather_override.Apply(pipeline, WeatherType::None, 0.0f);
    weather_override.Restore(pipeline);
    EXPECT_EQ(pipeline.weather, original_type);
    EXPECT_FLOAT_EQ(pipeline.intensity, original_intensity);
    EXPECT_TRUE(pipeline.state.driven);
    EXPECT_FLOAT_EQ(pipeline.state.rain_intensity, original.rain_intensity);
    EXPECT_FLOAT_EQ(pipeline.state.snow_intensity, original.snow_intensity);
    EXPECT_FLOAT_EQ(pipeline.state.fog_density, original.fog_density);
    EXPECT_FLOAT_EQ(pipeline.state.storm_intensity, original.storm_intensity);
    EXPECT_FLOAT_EQ(pipeline.state.wetness, original.wetness);
    EXPECT_EQ(pipeline.state.wind_direction, original.wind_direction);
    EXPECT_FLOAT_EQ(pipeline.state.wind_strength, original.wind_strength);
    const int writes = pipeline.writes;
    weather_override.Restore(pipeline);
    EXPECT_EQ(pipeline.writes, writes);
}

TEST(WeatherPreview, FreshLiveWeatherReplacesRestoredSnapshotBeforeNextOverride) {
    for (const bool driven : {false, true}) {
        WeatherPipeline pipeline;
        WeatherPreviewOverride weather_override;
        // Each frame supplies a different live sample after restoring the last one.
        for (int frame = 1; frame <= 4; ++frame) {
            weather_override.Restore(pipeline);
            const float intensity = static_cast<float>(frame) * 0.2f;
            if (driven) {
                WeatherRenderState state;
                state.snow_intensity = intensity;
                state.wetness = intensity;
                pipeline.set_weather_state(state);
            } else {
                pipeline.set_weather(WeatherType::Snow, intensity);
            }
            weather_override.Apply(pipeline, WeatherType::Rain, 0.7f);
        }
        weather_override.Restore(pipeline);
        EXPECT_EQ(pipeline.weather, WeatherType::Snow);
        EXPECT_FLOAT_EQ(pipeline.intensity, 0.8f);
        EXPECT_EQ(pipeline.state.driven, driven);
        if (driven) {
            EXPECT_FLOAT_EQ(pipeline.state.wetness, 0.8f);
        }
    }
}

TEST(WeatherPreview, DrivenClearAndFullIntensityWeatherRemainDrivenAfterRelease) {
    for (const float intensity : {0.0f, 1.0f}) {
        WeatherPipeline pipeline;
        WeatherRenderState state;
        state.snow_intensity = intensity;
        pipeline.set_weather_state(state);
        WeatherPreviewOverride weather_override;
        weather_override.Apply(pipeline, WeatherType::Storm, 0.7f);
        weather_override.Restore(pipeline);
        EXPECT_TRUE(pipeline.state.driven);
        EXPECT_EQ(pipeline.weather, intensity == 0.0f ? WeatherType::None : WeatherType::Snow);
        EXPECT_FLOAT_EQ(pipeline.intensity, intensity);
        EXPECT_FLOAT_EQ(pipeline.state.snow_intensity, intensity);
    }
}

TEST(WeatherPreview, FrameWithoutPreviewUpdateReleasesBeforeMenuPreviewWeather) {
    WeatherPipeline pipeline;
    WeatherPreviewOverride weather_override;
    pipeline.set_weather(WeatherType::Snow, 0.25f);
    weather_override.Apply(pipeline, WeatherType::Rain, 0.7f);
    // The menu frame restores weather without running the in-game preview.
    weather_override.Restore(pipeline);
    EXPECT_EQ(pipeline.weather, WeatherType::Snow);
    EXPECT_FLOAT_EQ(pipeline.intensity, 0.25f);
    pipeline.set_weather(WeatherType::Fog, 0.4f);
    // A later gameplay frame must retain the preview's newer weather.
    const int writes = pipeline.writes;
    weather_override.Restore(pipeline);
    EXPECT_EQ(pipeline.weather, WeatherType::Fog);
    EXPECT_FLOAT_EQ(pipeline.intensity, 0.4f);
    EXPECT_EQ(pipeline.writes, writes);
}
