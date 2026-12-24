#pragma once

// Per-frame adapter from the running game to the generic effect host. It reads
// world and render state and writes only to the particle pass.

#include "app/ClientAppContext.h"

#include <cstdint>

#include <glm/glm.hpp>

namespace Luminumbra::Rendering {
class RenderPipeline;
struct CloudRenderState;
struct WeatherRenderState;
} // namespace Luminumbra::Rendering
namespace Luminumbra::Systems {
class SHIELD_WorldSystem;
}

namespace Luminumbra::Client::App {

// Sunlight reaching dry, level ground in [0, 1]. Night, cloud, precipitation,
// fog, wet ground and lying snow all cool it.
float GroundWarmth(float sun_elevation_rad,
                   const Luminumbra::Rendering::WeatherRenderState& weather,
                   const Luminumbra::Rendering::CloudRenderState& clouds,
                   float snow_cover);

// Runs once per in-world frame, before the renderer advances its particles.
// `simulation_tick` drives the effect clock.
void UpdateEffectFrame(ClientAppContext& app,
                       const std::filesystem::path& root_dir,
                       const Luminumbra::Systems::SHIELD_WorldSystem* world,
                       std::uint64_t simulation_tick,
                       const glm::vec3& camera,
                       Luminumbra::Rendering::RenderPipeline& pipeline);

} // namespace Luminumbra::Client::App
