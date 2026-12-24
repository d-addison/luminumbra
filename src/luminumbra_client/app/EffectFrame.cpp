#include "app/EffectFrame.h"

#include "luminumbra_common/core/SimulationClock.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/GameSession.h"
#include "rendering/RenderPipeline.h"

#include <algorithm>
#include <limits>

namespace Luminumbra::Client::App {

float GroundWarmth(float sun_elevation_rad,
                   const Luminumbra::Rendering::WeatherRenderState& weather,
                   const Luminumbra::Rendering::CloudRenderState& clouds,
                   float snow_cover) {
    if (!(sun_elevation_rad > 0.0f)) {
        return 0.0f;
    }
    const auto clear = [](float amount) {
        return 1.0f - std::clamp(amount, 0.0f, 1.0f);
    };
    return clear(clouds.enabled ? 0.8f * clouds.coverage_amount : 0.0f) *
           clear(weather.rain_intensity) * clear(weather.snow_intensity) *
           clear(weather.fog_density) * clear(weather.wetness) * clear(snow_cover);
}

void UpdateEffectFrame(ClientAppContext& app,
                       Luminumbra::world::GameSession* session,
                       const glm::vec3& camera,
                       Luminumbra::Rendering::RenderPipeline& pipeline) {
    auto* particles = pipeline.particles();
    const auto* world = session ? session->GetWorldSystem() : nullptr;
    if (!particles || !world) {
        return;
    }
    const Luminumbra::Rendering::EffectHostFrame frame{
        .heat_shimmer = app.capture.heat_shimmer,
        .world_seed = static_cast<std::uint32_t>(world->get_seed()),
        .time_s = static_cast<double>(session->GetSimulationTickCount()) *
                  luminumbra::core::SimulationClock{}.fixed_dt(),
        .camera = camera,
        .to_sun = -pipeline.sun_direction(),
        .ground_warmth = GroundWarmth(pipeline.get_sun_elevation_rad(),
                                      pipeline.get_weather_state(),
                                      pipeline.get_cloud_state(),
                                      app.weather.snow.cover01),
    };
    app.effects.update(*particles, frame, [world](float x, float z) {
        const float ground = world->GetTerrainHeightAt(x, z);
        return ground > world->WaterLevelAt(x, z) ? ground
                                                  : std::numeric_limits<float>::quiet_NaN();
    });
}

} // namespace Luminumbra::Client::App
