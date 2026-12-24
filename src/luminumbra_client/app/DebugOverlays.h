#pragma once

// Gameplay/capture presentation and registered developer widget contents.
// The registry owns widget windows, visibility and focus. Shader watching and
// queued reload servicing remain independent render-thread operations.

#include "app/ClientAppContext.h"
#include "app/WindowModeControls.h"
#include "core/GameState.h"
#include "core/RuntimeScenarioConfig.h"
#include "debug/DeveloperConsole.h"
#include "player/PlayerCommands.h"

struct GLFWwindow;

namespace Luminumbra::Client {
class IAudioManager;
class PlayerController;
class RmlUiManager;
} // namespace Luminumbra::Client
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

namespace Luminumbra::Client::Debug {
struct GpuInspection;
}

namespace Luminumbra::Client::App {

// Borrowed for one overlay call. The pointer conversion keeps the legacy
// caller building until main owns the local host.
class PlayerOverlayInput {
public:
    PlayerOverlayInput(PlayerController* legacy)
        : m_legacy(legacy) {}
    PlayerOverlayInput(PlayerCommands& commands)
        : m_commands(&commands) {}
    [[nodiscard]] const PlayerOverlayInput* get() const {
        return m_commands || m_legacy ? this : nullptr;
    }
    [[nodiscard]] bool photo_mode_active() const;
    [[nodiscard]] PlayerHudCommands TakeHud() const;
    [[nodiscard]] PhotoEnvironmentCommands TakeEnvironment() const;

private:
    PlayerController* m_legacy = nullptr;
    PlayerCommands* m_commands = nullptr;
};

// Consume environment input after live defaults, before scenario pins and rendering.
void UpdatePhotoEnvironment(ClientAppContext& app,
                            PlayerOverlayInput input,
                            Luminumbra::Rendering::RenderPipeline& renderPipeline,
                            bool capture_pinned);

// Photo-mode capture loop + codex/objectives/farming HUD. Runs AFTER
// render_frame against a CONST registry; it never ticks the sim or mutates
// the registry, so determinism cannot regress. Interactive play only.
void UpdatePhotoModeAndHud(ClientAppContext& app,
                           GameState currentState,
                           GLFWwindow* window,
                           const std::string& root_path_str,
                           PlayerOverlayInput input,
                           Luminumbra::Rendering::Camera* camera,
                           Luminumbra::Client::RmlUiManager* uiManager,
                           Luminumbra::Client::IAudioManager* audioManager,
                           Luminumbra::world::GameSession* gameSession,
                           Luminumbra::Rendering::RenderPipeline& renderPipeline,
                           const ScenarioHarness::RuntimeScenarioConfig& scenario_config);

// Release presentation owned by the departing player before reusing the renderer.
void ReleasePhotoModeAndHud(ClientAppContext& app,
                            Luminumbra::Rendering::RenderPipeline& renderPipeline);

// Floating creature ID nameplates for the ecology demo capture (drawn into
// the ImGui foreground list, so they show during the timelapse too).
void DrawCreatureNameplates(ClientAppContext& app,
                            GLFWwindow* window,
                            Luminumbra::Rendering::Camera* camera,
                            Luminumbra::world::GameSession* gameSession);

// Registered widget contents; visibility/window ownership belongs to the registry.
void DrawFarmDiagnosticsContents(ClientAppContext& app);
void DrawGpuProfilerContents(Luminumbra::Rendering::RenderPipeline& renderPipeline,
                             Luminumbra::Client::RmlUiManager* uiManager,
                             const Debug::GpuInspection& inspection);
void DrawGpuProfilerContents(Luminumbra::Rendering::RenderPipeline& renderPipeline,
                             Luminumbra::Client::RmlUiManager* uiManager);

// --debug-glass-pane: stage the three stained-glass panes near spawn once.
void SpawnDebugGlassPanes(ClientAppContext& app,
                          GameState currentState,
                          Luminumbra::world::GameSession* gameSession,
                          Luminumbra::Rendering::RenderPipeline& renderPipeline);

// Render-thread reload requests and the independent opt-in shader watcher.
void UpdateShaderTools(ClientAppContext& app,
                       GameState currentState,
                       Luminumbra::Rendering::RenderPipeline& renderPipeline);

void DrawShaderContents(ClientAppContext& app,
                        Luminumbra::Rendering::RenderPipeline& renderPipeline,
                        Debug::DeveloperConsole& console);

// Settings contents (render-only; user.* is never hashed).
void DrawSettingsContents(ClientAppContext& app,
                          GLFWwindow* window,
                          Luminumbra::Rendering::Camera* camera,
                          Luminumbra::Client::IAudioManager* audioManager,
                          luminumbra::core::SystemConfig& systemConfig,
                          WindowState& windowState,
                          Debug::DeveloperConsole& console);

} // namespace Luminumbra::Client::App
