#pragma once

// Per-frame adapter from the running game to the generic effect host. It reads
// session and render state and writes only to the particle pass.

#include "app/ClientAppContext.h"

#include <glm/glm.hpp>

namespace Luminumbra::Rendering {
class RenderPipeline;
struct CloudRenderState;
struct WeatherRenderState;
} // namespace Luminumbra::Rendering
namespace Luminumbra::world {
class GameSession;
}

namespace Luminumbra::Client::App {

// Sunlight reaching dry, level ground in [0, 1]. Night, cloud, precipitation,
// fog, wet ground and lying snow all cool it.
float GroundWarmth(float sun_elevation_rad,
                   const Luminumbra::Rendering::WeatherRenderState& weather,
                   const Luminumbra::Rendering::CloudRenderState& clouds,
                   float snow_cover);

// Runs once per in-world frame, before the renderer advances its particles.
void UpdateEffectFrame(ClientAppContext& app,
                       const std::filesystem::path& root_dir,
                       Luminumbra::world::GameSession* session,
                       const glm::vec3& camera,
                       Luminumbra::Rendering::RenderPipeline& pipeline);

} // namespace Luminumbra::Client::App
