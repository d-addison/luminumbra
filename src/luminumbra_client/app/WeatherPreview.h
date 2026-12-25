#pragma once

#include "luminumbra_client/rendering/RenderFrameTypes.h"

#include <array>
#include <cstddef>

namespace Luminumbra::Client::App {

// One of the six weather choices offered by the material preview in the
// authoring tools: live, clear, fog, rain, snow, storm. The live choice is
// inactive and leaves the world's own weather in place.
struct WeatherPreset {
    bool active = false;
    Luminumbra::Rendering::WeatherType weather = Luminumbra::Rendering::WeatherType::None;
    float intensity = 0.0f;
    int index = 0;
};

// Any index is accepted and wraps to one of the six choices.
constexpr WeatherPreset WeatherPresetAt(int index) {
    constexpr std::array presets = {Luminumbra::Rendering::WeatherType::None,
                                    Luminumbra::Rendering::WeatherType::None,
                                    Luminumbra::Rendering::WeatherType::Fog,
                                    Luminumbra::Rendering::WeatherType::Rain,
                                    Luminumbra::Rendering::WeatherType::Snow,
                                    Luminumbra::Rendering::WeatherType::Storm};
    const int choice = (index % 6 + 6) % 6;
    return {.active = choice != 0,
            .weather = presets[static_cast<std::size_t>(choice)],
            .intensity = choice <= 1 ? 0.0f : 0.7f,
            .index = choice};
}

// Restore before the next frame's live writers, even when no weather writer runs.
// Retain the full driven state: type/intensity alone lose wetness and wind.
// One fixed-size snapshot; no allocation or per-frame scan.
class WeatherPreviewOverride {
public:
    template<typename Pipeline>
    void Apply(Pipeline& pipeline, Luminumbra::Rendering::WeatherType weather, float intensity) {
        if (!applied_) {
            weather_ = pipeline.get_weather_type();
            intensity_ = pipeline.get_weather_intensity();
            state_ = pipeline.get_weather_state();
            applied_ = true;
        }
        pipeline.set_weather(weather, intensity);
    }

    template<typename Pipeline>
    void Restore(Pipeline& pipeline) {
        if (!applied_) {
            return;
        }
        if (state_.driven) {
            pipeline.set_weather_state(state_);
        } else {
            pipeline.set_weather(weather_, intensity_);
        }
        applied_ = false;
    }

private:
    bool applied_ = false;
    Luminumbra::Rendering::WeatherType weather_ = Luminumbra::Rendering::WeatherType::None;
    float intensity_ = 0.0f;
    Luminumbra::Rendering::WeatherRenderState state_;
};

} // namespace Luminumbra::Client::App
