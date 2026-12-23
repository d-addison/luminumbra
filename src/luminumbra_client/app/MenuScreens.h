#pragma once

// The frame loop's menu rendering, extracted from
// main_client.cpp: the --ui-thumbs backdrop-thumbnail capture, the scenic
// menu-backdrop world render, the create-world live preview diorama
// (candidate rebuild + orbit/zoom controls), the RmlUi menu render, and the
// --ui-screenshot batch capture. main() calls RenderMenuScreens from the
// frame loop's non-IN_GAME branch, at the exact point the inline code ran.

#include "app/ClientAppContext.h"
#include "app/MenuPreviewInput.h"
#include "app/MenuSceneSchedule.h"
#include "rendering/rhi/PreviewImage.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

struct GLFWwindow;

namespace Luminumbra::Client {
class RmlUiManager;
class WorldgenPreview;
} // namespace Luminumbra::Client
namespace Luminumbra::Rendering {
class Camera;
class RenderPipeline;
} // namespace Luminumbra::Rendering
namespace Luminumbra::world {
class GameSession;
}

namespace Luminumbra::Client::App {

// Capture the menu back buffer before compositing the developer overlay.
bool WritePixelBufferPpm(const std::filesystem::path& shot, int width, int height);

// One full-size RGBA8 backdrop. Release it while the window context is current.
class MenuSceneImage {
public:
    MenuSceneImage() = default;
    ~MenuSceneImage();
    MenuSceneImage(const MenuSceneImage&) = delete;
    MenuSceneImage& operator=(const MenuSceneImage&) = delete;
    void release_scene_image();
    bool ensure_scene_image(int width, int height);
    void copy_scene_image(bool capture) const;

private:
    Rendering::Rhi::PreviewImage m_image{Rendering::Rhi::PreviewUse::MenuBackdrop};
};

// Menu rendering retains the input ownership state alongside the scene cache.
struct MenuSceneState : MenuPreviewState {
    MenuSceneSchedule schedule;
    std::optional<MenuSceneKey> capture_key;
    MenuCameraRevision camera_revision;
    std::uint64_t preview_revision = 0;
    float last_tod = -1;
    std::string last_weather;
    std::chrono::steady_clock::time_point last_menu_frame{};
    MenuCaptureGate capture_gate;
    bool capture_failed = false;
    bool candidate_source_failed = false;
    bool preview_wait_armed = false;
    std::chrono::steady_clock::time_point preview_wait_start{};
    int capture_width = 0, capture_height = 0;
    std::uint64_t capture_document = 0;
    bool capture_document_ready = false;
    MenuSceneImage scene_image;
};

void RenderMenuScreens(ClientAppContext& app,
                       GLFWwindow* window,
                       float deltaTime,
                       const std::string& root_path_str,
                       Luminumbra::Rendering::Camera* camera,
                       Luminumbra::world::GameSession* gameSession,
                       Luminumbra::Rendering::RenderPipeline& renderPipeline,
                       Luminumbra::Client::RmlUiManager* uiManager,
                       Luminumbra::Client::WorldgenPreview* worldgenPreview,
                       MenuSceneState& previewState,
                       const UiInputRouter& inputRouter);

} // namespace Luminumbra::Client::App
