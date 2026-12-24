#include "app/EffectFrame.h"

#include "luminumbra_common/core/SimulationClock.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/GameSession.h"
#include "rendering/RenderPipeline.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace Luminumbra::Client::App {

namespace {

struct GroundAndWater {
    float ground; // NaN while the column has saved edits that are not loaded
    float water;
};

// Terrain with edits plus the live water level, from memory only.
GroundAndWater
LoadedGround(const Luminumbra::Systems::SHIELD_WorldSystem& world, float x, float z) {
    const auto ground = world.LoadedSurfaceHeightAt(static_cast<int>(std::lround(x)),
                                                    static_cast<int>(std::lround(z)));
    const auto live = world.ResidentWaterAt(x, z);
    float water = -std::numeric_limits<float>::infinity();
    if (!live) {
        water = world.WaterLevelAt(x, z);
    } else if (live->wet()) {
        water = static_cast<float>(live->level_mm) * 0.001f;
    }
    return {ground.value_or(std::numeric_limits<float>::quiet_NaN()), water};
}

} // namespace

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
                       const std::filesystem::path& root_dir,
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
        const GroundAndWater here = LoadedGround(*world, x, z);
        return here.ground > here.water ? here.ground : std::numeric_limits<float>::quiet_NaN();
    });
    particles->follow_rain_ground(camera, [world](int x, int z) {
        const GroundAndWater here =
            LoadedGround(*world, static_cast<float>(x), static_cast<float>(z));
        return here.ground < here.water ? here.water : here.ground;
    });

    const auto particle_root = root_dir / "data" / "common" / "particles";
    if (app.capture.place_motes) {
        PlaceMotes::OfferLandmarks(app.effectAnchors, pipeline.prepared_landmarks());
        app.placeMotes.offer_biomes(
            app.effectAnchors,
            particle_root,
            camera,
            frame.world_seed,
            [world](float x, float z) { return world->SurfaceBiomeIdAt(x, z); },
            [world](std::uint8_t biome) { return world->biome_table().name_for(biome); });
    }
    // Also while nothing is offered: that retires the anchors of the last frame.
    particles->bind_effect_anchors(particle_root, app.effectAnchors.select(camera));
}

} // namespace Luminumbra::Client::App
