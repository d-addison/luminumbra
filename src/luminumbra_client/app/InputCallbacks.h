#pragma once

// Application-owned GLFW callbacks route presses to the focused backend and
// forward releases for cleanup. The bindings hold addresses of current-service owners so
// callbacks remain valid across world transitions.

#include "app/ClientAppContext.h"
#include "app/UiInputRouter.h"
#include "app/WindowModeControls.h"
#include "core/GameState.h"
#include "debug/DeveloperConsole.h"

#include <cstdint>
#include <functional>
#include <memory>

struct GLFWwindow;

namespace Luminumbra::Client {
namespace Input {
class GamepadInput;
struct GamepadFrame;
struct GamepadGate;
enum class GamepadButton : std::uint8_t;
} // namespace Input
class BodyCapture;
class LocalBodyHost;
class RmlUiManager;
} // namespace Luminumbra::Client
namespace Luminumbra::Rendering {
class Camera;
}
namespace luminumbra::core {
class SystemConfig;
}

namespace Luminumbra::Client::App {

// Everything the GLFW callbacks touch. The unique_ptr owners are addressed
// indirectly because main_client.cpp re-seats them across world transitions
// (menu backdrop -> real world); the callbacks always see the live object.
struct InputCallbackBindings {
    ClientAppContext* app = nullptr;
    UiInputRouter* router = nullptr;
    Debug::DeveloperConsole* developerConsole = nullptr;
    bool in_world = false;
    bool window_focused = true;
    luminumbra::core::SystemConfig* systemConfig = nullptr;
    WindowState* windowState = nullptr;
    std::unique_ptr<Luminumbra::Rendering::Camera>* camera = nullptr;
    std::unique_ptr<Luminumbra::Client::RmlUiManager>* uiManager = nullptr;
    // Optional ordered body-intent sink. Receives gameplay key and mouse button presses,
    // every release, gameplay mouse motion, focus and the gameplay gate in callback order.
    // Fed only while no local body is selected.
    Luminumbra::Client::BodyCapture* bodyCapture = nullptr;
    // The local player's input host, null outside a world. While selected, the standalone
    // sink above does not receive a second copy of an event.
    LocalBodyHost* localBody = nullptr;
    // Query the current world and hand before resolving a shared pack press.
    std::function<bool()> canPutAway;
};

void InstallInputCallbacks(GLFWwindow* window);
// Game-side hooks for a change of input owner or controller.
enum class WorldUseScope {
    Primary,
    All
};
void CancelWorldUse(HudState& hud, WorldUseScope scope);
void ResetPadToolDisplay(HudState& hud);
void ResetPlayerInput(InputCallbackBindings& bindings, Input::GamepadInput& pad);
void RefreshInputOwnership(GLFWwindow* window);
void RefreshInputSettings(GLFWwindow* window);
// Poll the controller once and dispatch the screen-owned input from that same sample.
Input::GamepadFrame PollGamepad(GLFWwindow* window,
                                Input::GamepadInput& pad,
                                const Input::GamepadGate& gate,
                                double seconds);
void DispatchUiNavigation(GLFWwindow* window, Input::GamepadInput& pad);
void WirePauseMenu(GLFWwindow* window, RmlUiManager& ui, std::function<void()> quit);
// The key a controller button stands for on a screen, or GLFW_KEY_UNKNOWN.
// `items_page` adds what only the page of a chest or the pack knows.
int UiNavigationKey(Input::GamepadButton button, bool items_page);
void content_scale_callback(GLFWwindow* window, float xscale, float yscale);
void char_callback(GLFWwindow* window, unsigned int codepoint);
void mouse_button_callback(GLFWwindow* window, int button, int action, int mods);
void window_focus_callback(GLFWwindow* window, int focused);
void cursor_enter_callback(GLFWwindow* window, int entered);
void framebuffer_size_callback(GLFWwindow* window, int width, int height);
void key_callback(GLFWwindow* window, int key, int scancode, int action, int mods);
void mouse_callback(GLFWwindow* window, double xpos, double ypos);
void scroll_callback(GLFWwindow* window, double xoffset, double yoffset);
// Menu-state scroll callback — forwards to RmlUi (so menu lists still scroll)
// AND accrues the wheel delta so the create-world preview block can zoom the
// diorama when the cursor is over the pane.
void menu_scroll_callback(GLFWwindow* window, double xoffset, double yoffset);
void GLFWErrorCallback(int error, const char* description);
void SetGameState(GLFWwindow* window, GameStateManager& gameStateManager, GameState newState);
void SetGamePaused(GLFWwindow* window, bool paused);
// Shows the screen of a container, or the game again for 0. The world does not stop.
void SetContainerOpen(GLFWwindow* window, std::uint32_t container);
// Enters the free camera from the current view, or leaves it and restores that view.
// Entering is refused outside a world and while paused.
void SetFreeCamera(GLFWwindow* window, bool active);
// Flies the free camera from movement keys, sticks and the camera's controller bindings.
// Call once per frame after the player and world updates. No effect while inactive.
void UpdateFreeCamera(GLFWwindow* window, float seconds);

} // namespace Luminumbra::Client::App
