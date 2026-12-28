#pragma once

// Per-frame audio region extracted from main_client.cpp's frame
// loop: the 3D listener follow, material-keyed player footsteps, and the
// living-world ambience (weather-reactive rain/streams/waterfall roar,
// creature calls/sleep/feeding/colony/locomotion, and the dawn/dusk cues).
// Render/audio-only — it reads sim state and never mutates it, so determinism
// and the visual gates are untouched.

#include "app/ClientAppContext.h"
#include "core/GameState.h"
#include "core/RuntimeScenarioConfig.h"

namespace Luminumbra::Client {
class IAudioManager;
class EnvironmentalAudioSystem;
struct BodySoundUpdate;
} // namespace Luminumbra::Client
namespace luminumbra::body {
struct BodyState;
}
namespace Luminumbra::Rendering {
class Camera;
class RenderPipeline;
} // namespace Luminumbra::Rendering
namespace Luminumbra::world {
class GameSession;
}
namespace luminumbra::core {
class SystemConfig;
}

namespace Luminumbra::Client::App {

// Sample the support at a real contact, with the material of any intact surface over it.
[[nodiscard]] Audio::GroundSurface ContactGround(const Systems::SHIELD_WorldSystem& world,
                                                 const WorldKits& kits,
                                                 const glm::vec3& point,
                                                 const Audio::WeatherHeard& weather,
                                                 float openness);

// Runs the whole frame-audio region at the exact point the inline code ran:
// after the UI update, before the game-state switch. All parameters are the
// same objects the inline code reached for (the audio manager and session are
// main()-locals; the camera is the core singleton). `scene` holds the animals and ants that
// are drawn: the session's own, or the client's copies of a visited world. `player` holds the local
// body's sounds since the last frame: take them every frame, so a muted or paused step never plays
// later. `body` is that body's current state, or null without one.
void UpdateFrameAudio(ClientAppContext& app,
                      FrameAudioState& audio,
                      GameState currentState,
                      float deltaTime,
                      Luminumbra::Client::IAudioManager* audioManager,
                      Luminumbra::Client::EnvironmentalAudioSystem* envAudio,
                      Luminumbra::Rendering::Camera* camera,
                      luminumbra::core::SystemConfig& systemConfig,
                      Luminumbra::world::GameSession* gameSession,
                      const entt::registry* scene,
                      Luminumbra::Rendering::RenderPipeline& renderPipeline,
                      const ScenarioHarness::RuntimeScenarioConfig& scenario_config,
                      const BodySoundUpdate& player,
                      const luminumbra::body::BodyState* body);

} // namespace Luminumbra::Client::App
