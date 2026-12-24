#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <glad/glad.h>

#include "app/DeveloperKeyDispatch.h"
#include "app/GameplayBindingCapture.h"
#include "app/InputCallbacks.h"
#include "player/BindingRules.h"

#include "core/Log.h"
#include "core/RuntimeScenarioConfig.h" // window-mode helpers
#include "input/GamepadGate.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "player/BodyCapture.h"
#include "player/LocalBodyHost.h"
#include "player/PlayerController.h"
#include "rendering/Camera.h"
#include "rendering/passes/DebugViewPass.h"
#include "ui/Rml_UIManager.h"

#include <algorithm>
#include <backends/imgui_impl_glfw.h>
#include <cstddef>
#include <imgui.h>

namespace Luminumbra::Client::App {

// The window-mode helpers the callbacks use live in the
// scenario-harness namespace, exactly as main_client.cpp consumed them.
using namespace Luminumbra::Client::ScenarioHarness;

namespace {

// The bindings main_client.cpp installed on the window at setup.
InputCallbackBindings& CallbackBindings(GLFWwindow* window) {
    return *static_cast<InputCallbackBindings*>(glfwGetWindowUserPointer(window));
}

// Temporary adapter for the owner that main re-seats on world transitions.
PlayerController* LegacyPlayer(const InputCallbackBindings& b) {
    return !b.localBody && b.playerController ? b.playerController->get() : nullptr;
}

bool PhotoActive(const InputCallbackBindings& b) {
    const auto* player = LegacyPlayer(b);
    return b.localBody ? b.localBody->Commands().PhotoActive()
                       : player && player->photo_mode_active();
}

void PhotoControl(InputCallbackBindings& b, InputAction control, int event) {
    if (b.localBody)
        b.localBody->Commands().ApplyInputEvent(control, event, false);
    else if (auto* player = LegacyPlayer(b))
        player->ProcessPhotoInput(control, event);
}

void PhotoKey(InputCallbackBindings& b, int key, int event) {
    auto* player = LegacyPlayer(b);
    if (!player && !b.localBody)
        return;
    for (const auto& def : kInputActionDefs) {
        if (def.action < InputAction::TogglePhotoMode ||
            def.action > InputAction::PhotoWeatherCycle)
            continue;
        const int binding = b.localBody ? b.localBody->key(def.action) : player->key(def.action);
        if (key == binding) {
            PhotoControl(b, def.action, event);
            return;
        }
    }
}

void HandleUiBack(GLFWwindow* window) {
    auto& b = CallbackBindings(window);
    if (b.router->BackFromRegisteredLayer())
        return;
    auto* ui = b.uiManager->get();
    const auto owner = b.router->NavigationOwner();
    if (owner == InputOwner::Developer || (ui && ui->DeveloperDebuggerVisible())) {
        if (DeveloperUiAllowed(*b.app) && b.developerConsole)
            b.developerConsole->CloseTopInteraction();
    } else if (owner == InputOwner::PhotoTools) {
        PhotoControl(b, InputAction::TogglePhotoMode, GLFW_PRESS);
    } else if (owner == InputOwner::RmlUi) {
        if (b.app->hud.codexOpen && b.router->LegacyScreenFocused())
            CloseCodexScreen(*b.app, ui);
        else if ((!ui || !ui->Back()) && b.app->hud.paused)
            SetGamePaused(window, false);
    }
}

void ResetLiveInput(GLFWwindow* window) {
    auto& b = CallbackBindings(window);
    if (b.router) {
        b.router->Contexts().ReleaseHeldInput();
        RefreshInputOwnership(window);
    }
}

void RebindPlayer(InputCallbackBindings& b, const luminumbra::core::SystemConfig& config) {
    if (b.localBody) {
        b.localBody->ApplyKeyBindings(config);
        return;
    }
    if (auto* player = LegacyPlayer(b))
        player->ApplyKeyBindings(config);
    if (b.bodyCapture)
        b.bodyCapture->Rebind(ResolvePlayerKeys(config));
}

// Arming yields the world cursor, but must not steal a menu or debugger interaction.
bool ViewportPickingAllowed(const InputCallbackBindings& bindings) {
    const auto& app = *bindings.app;
    const auto& diagnostics = Rendering::DebugViewPass::controls();
    const auto* ui = bindings.uiManager->get();
    return DeveloperUiAllowed(app) && bindings.in_world && bindings.window_focused &&
           !app.hud.paused && !app.hud.codexOpen && diagnostics.enabled &&
           diagnostics.inspector_open && diagnostics.armed &&
           (!ui || (!ui->HasInputInteraction() && !ui->DeveloperDebuggerVisible()));
}

} // namespace

void InstallInputCallbacks(GLFWwindow* window) {
    glfwSetKeyCallback(window, key_callback);
    glfwSetCharCallback(window, char_callback);
    glfwSetMouseButtonCallback(window, mouse_button_callback);
    glfwSetCursorPosCallback(window, mouse_callback);
    glfwSetScrollCallback(window, scroll_callback);
    glfwSetWindowFocusCallback(window, window_focus_callback);
    glfwSetWindowContentScaleCallback(window, content_scale_callback);
    glfwSetCursorEnterCallback(window, cursor_enter_callback);
}

void RefreshInputSettings(GLFWwindow* window) {
    auto& b = CallbackBindings(window);
    if (!b.router || !b.systemConfig)
        return;
    const auto& user = b.systemConfig->user();
    auto& service = b.router->Contexts();
    auto settings = service.Settings();
    settings.sensitivity = user.mouse_sensitivity;
    settings.ui_scale = user.ui_scale;
    settings.text_scale = user.text_scale;
    glfwGetWindowContentScale(window, &settings.dpi_x, &settings.dpi_y);
    service.SetSettings(settings);
    if (b.camera && *b.camera)
        (*b.camera)->MouseSensitivity = service.Settings().sensitivity;
}

void content_scale_callback(GLFWwindow* window, float xscale, float yscale) {
    auto& b = CallbackBindings(window);
    if (!b.router)
        return;
    auto& service = b.router->Contexts();
    auto settings = service.Settings();
    settings.dpi_x = xscale;
    settings.dpi_y = yscale;
    service.SetSettings(settings);
    ResetLiveInput(window);
}

void CloseCodexScreen(ClientAppContext& app, Luminumbra::Client::RmlUiManager* uiManager) {
    app.hud.codexOpen = false;
    app.hud.photoModeUiShown = false;
    if (uiManager)
        uiManager->RequestLoadDocument("hud.rml");
}

void RefreshInputOwnership(GLFWwindow* window) {
    auto& b = CallbackBindings(window);
    auto& app = *b.app;
    if (!b.router)
        return;
    const bool ui_enabled = DeveloperUiAllowed(app);
    const bool imgui = ui_enabled && ImGui::GetCurrentContext();
    const auto* ui = b.uiManager->get();
    UiInputOwnership ownership;
    ownership.in_world = b.in_world;
    ownership.window_focused = b.window_focused;
    ownership.binding_capture =
        app.hud.rebindCaptureAction >= 0 ||
        (ui_enabled && b.developerConsole && b.developerConsole->IsCapturing());
    ownership.console_open = ui_enabled && b.developerConsole && b.developerConsole->IsOpen();
    ownership.interactive_panel = ui_enabled && b.developerConsole &&
                                  b.developerConsole->Widgets().HasInteractivePanel("ui.debugger");
    ownership.interactive_panel = ownership.interactive_panel || ViewportPickingAllowed(b);
    ownership.rml_debugger = ui_enabled && ui && ui->DeveloperDebuggerVisible();
    ownership.modal_menu = app.hud.paused;
    ownership.photo_tools = b.in_world && PhotoActive(b);
    ownership.rml_interaction =
        ownership.rml_debugger || app.hud.codexOpen || (ui && ui->HasInputInteraction());
    ownership.rml_text_input = ui && ui->HasTextInputFocus();
    ownership.imgui_text_input = imgui && ImGui::GetIO().WantTextInput;
    ownership.imgui_keyboard = imgui && ImGui::GetIO().WantCaptureKeyboard;
    ownership.imgui_mouse = imgui && ImGui::GetIO().WantCaptureMouse;
    if (b.router->SetOwnership(ownership)) {
        app.interactions = {};
        app.input.firstMouse = true;
        if (auto* player = LegacyPlayer(b))
            player->ClearQueuedLiveInput();
    }
    // Same gate as the pad: a revision change or a closed gate releases body controls once.
    const auto gate = Input::MakeGamepadGate(*b.router, app.hud.codexOpen);
    if (b.localBody)
        b.localBody->OnGate(gate);
    else if (b.bodyCapture)
        b.bodyCapture->OnGate(gate);
    const int cursor = b.router->CursorCaptured() ? GLFW_CURSOR_DISABLED : GLFW_CURSOR_NORMAL;
    if (glfwGetInputMode(window, GLFW_CURSOR) != cursor) {
        glfwSetInputMode(window, GLFW_CURSOR, cursor);
        app.input.firstMouse = true;
    }
}

void char_callback(GLFWwindow* window, unsigned int codepoint) {
    auto& b = CallbackBindings(window);
    RefreshInputOwnership(window);
    if (codepoint > 0x10ffff || (codepoint >= 0xd800 && codepoint <= 0xdfff))
        return;
    const auto owner = b.router ? b.router->Character(codepoint) : InputOwner::Developer;
    if (owner == InputOwner::Unfocused)
        return;
    if (owner == InputOwner::Developer && b.app->overlay.imgui_enabled &&
        ImGui::GetCurrentContext())
        ImGui_ImplGlfw_CharCallback(window, codepoint);
    if (owner == InputOwner::RmlUi)
        Luminumbra::Client::Rml_UIManager::CharCallback(window, codepoint);
}
void mouse_button_callback(GLFWwindow* window, int button, int action, int mods) {
    auto& b = CallbackBindings(window);
    RefreshInputOwnership(window);
    const auto owner =
        b.router ? b.router->MouseButton(button, action == GLFW_PRESS) : InputOwner::Gameplay;
    if ((owner == InputOwner::Developer || action == GLFW_RELEASE) &&
        b.app->overlay.imgui_enabled && ImGui::GetCurrentContext())
        ImGui_ImplGlfw_MouseButtonCallback(window, button, action, mods);
    auto& diagnostics = Rendering::DebugViewPass::controls();
    if (owner == InputOwner::Developer && ViewportPickingAllowed(b) &&
        button == GLFW_MOUSE_BUTTON_LEFT && action == GLFW_PRESS &&
        (!ImGui::GetCurrentContext() || !ImGui::GetIO().WantCaptureMouse)) {
        double cursor_x = 0;
        double cursor_y = 0;
        int window_width = 0;
        int window_height = 0;
        int framebuffer_width = 0;
        int framebuffer_height = 0;
        glfwGetCursorPos(window, &cursor_x, &cursor_y);
        glfwGetWindowSize(window, &window_width, &window_height);
        glfwGetFramebufferSize(window, &framebuffer_width, &framebuffer_height);
        if (framebuffer_width > 0 && framebuffer_height > 0 &&
            Rendering::DebugViewPass::select_pixel(
                diagnostics,
                cursor_x,
                cursor_y,
                {.window_width = static_cast<double>(window_width),
                 .window_height = static_cast<double>(window_height),
                 .framebuffer = {static_cast<std::uint32_t>(framebuffer_width),
                                 static_cast<std::uint32_t>(framebuffer_height)},
                 .left = 0,
                 .top = 0,
                 .width = static_cast<double>(diagnostics.output.width),
                 .height = static_cast<double>(diagnostics.output.height)})) {
            return;
        }
    }
    const bool deliver = action == GLFW_RELEASE || owner == InputOwner::Gameplay;
    if (b.localBody && deliver)
        b.localBody->OnMouseButton(button, action);
    else if (b.bodyCapture && deliver) {
        const auto* player = LegacyPlayer(b);
        b.bodyCapture->SetPhotoMode(player && player->photo_mode_active());
        b.bodyCapture->OnMouseButton(button, action);
    }
    if (owner == InputOwner::RmlUi || action == GLFW_RELEASE)
        Luminumbra::Client::Rml_UIManager::MouseButtonCallback(window, button, action, mods);
    RefreshInputOwnership(window);
}
void window_focus_callback(GLFWwindow* window, int focused) {
    auto& b = CallbackBindings(window);
    if (b.app->overlay.imgui_enabled && ImGui::GetCurrentContext())
        ImGui_ImplGlfw_WindowFocusCallback(window, focused);
    b.window_focused = focused != 0;
    if (b.localBody)
        b.localBody->OnFocus(b.window_focused);
    else if (b.bodyCapture)
        b.bodyCapture->OnFocus(b.window_focused);
    RefreshInputOwnership(window);
}
void cursor_enter_callback(GLFWwindow* window, int entered) {
    auto& b = CallbackBindings(window);
    if (b.app->overlay.imgui_enabled && ImGui::GetCurrentContext())
        ImGui_ImplGlfw_CursorEnterCallback(window, entered);
}

void DispatchUiNavigation(GLFWwindow* window, const Input::GamepadInput& pad) {
    auto& b = CallbackBindings(window);
    if (!b.router)
        return;
    const auto owner = b.router->NavigationOwner();
    const auto pressed = pad.NavigationPresses();
    if (pressed.none() || owner == InputOwner::Unfocused || owner == InputOwner::Gameplay)
        return;

    using Button = Input::GamepadButton;
    const auto edge = [&](Button button) {
        return pressed.test(static_cast<std::size_t>(button));
    };
    // Back wins a simultaneous confirm. Never replay the other edges into the
    // newly exposed screen, or pass UI events through gameplay key bindings.
    if (edge(Button::B)) {
        HandleUiBack(window);
    } else if (owner == InputOwner::PhotoTools) {
        for (const auto control : {InputAction::TogglePhotoMode, InputAction::Shutter}) {
            if (pad.NavigationPressed(control)) {
                PhotoControl(b, control, GLFW_PRESS);
                break;
            }
        }
    } else if (!(b.app->hud.codexOpen && b.router->LegacyScreenFocused())) {
        struct NavigationKey {
            Button button;
            int glfw;
            ImGuiKey imgui;
        };
        constexpr NavigationKey keys[] = {{Button::DpadUp, GLFW_KEY_UP, ImGuiKey_UpArrow},
                                          {Button::DpadDown, GLFW_KEY_DOWN, ImGuiKey_DownArrow},
                                          {Button::DpadLeft, GLFW_KEY_LEFT, ImGuiKey_LeftArrow},
                                          {Button::DpadRight, GLFW_KEY_RIGHT, ImGuiKey_RightArrow},
                                          {Button::A, GLFW_KEY_ENTER, ImGuiKey_Enter},
                                          {Button::RightBumper, GLFW_KEY_TAB, ImGuiKey_Tab}};
        for (const auto& [button, glfw, imgui] : keys) {
            if (!edge(button))
                continue;
            if (owner == InputOwner::Developer && ImGui::GetCurrentContext()) {
                ImGui::GetIO().AddKeyEvent(imgui, true);
                ImGui::GetIO().AddKeyEvent(imgui, false);
            } else if (owner == InputOwner::RmlUi && *b.uiManager) {
                Rml_UIManager::KeyCallback(window, glfw, 0, GLFW_PRESS, 0);
                Rml_UIManager::KeyCallback(window, glfw, 0, GLFW_RELEASE, 0);
            }
            break;
        }
    }
    RefreshInputOwnership(window);
}

void key_callback(GLFWwindow* window, int key, int scancode, int action, int mods) {
    InputCallbackBindings& bindings = CallbackBindings(window);
    ClientAppContext& app = *bindings.app;
    luminumbra::core::SystemConfig& systemConfig = *bindings.systemConfig;
    WindowState& windowState = *bindings.windowState;
    auto* playerController = LegacyPlayer(bindings);
    Luminumbra::Client::Rml_UIManager* uiManager = bindings.uiManager->get();
    RefreshInputOwnership(window);
    auto* console = DeveloperUiAllowed(app) ? bindings.developerConsole : nullptr;
    auto* local = bindings.localBody;
    const bool photo = PhotoActive(bindings);
    const bool worldShortcuts =
        bindings.router ? bindings.router->WorldShortcutsAllowed() : bindings.in_world;
    const unsigned scope =
        worldShortcuts ? (photo ? Debug::Photo : Debug::Gameplay) : Debug::Global;
    const bool window_shortcut =
        key == GLFW_KEY_F11 || (key == GLFW_KEY_ENTER && (mods & GLFW_MOD_ALT));
    const auto route =
        DispatchDeveloperKey(console, bindings.router, key, action, mods, scope, window_shortcut);
    if ((route == KeyRoute::Developer || action == GLFW_RELEASE) && app.overlay.imgui_enabled &&
        ImGui::GetCurrentContext())
        ImGui_ImplGlfw_KeyCallback(window, key, scancode, action, mods);
    if (action == GLFW_RELEASE) {
        // Releases always reach the body sink; it ignores keys it never saw go down.
        if (local)
            local->ProcessKeyInput(key, action);
        else if (bindings.bodyCapture)
            bindings.bodyCapture->OnKey(key, action);
        if (uiManager)
            uiManager->KeyCallback(window, key, scancode, action, mods);
        return;
    }
    if (route == KeyRoute::Capture && console && console->IsCapturing()) {
        if (action == GLFW_PRESS)
            console->CaptureKey(key, mods);
        RefreshInputOwnership(window);
        return;
    }
    if (route == KeyRoute::ConsoleToggle) {
        if (console)
            console->InvokeAction("console.toggle");
        RefreshInputOwnership(window);
        return;
    }
    if (route == KeyRoute::DeveloperEscape ||
        ((route == KeyRoute::RmlUi || route == KeyRoute::PhotoTools) && key == GLFW_KEY_ESCAPE &&
         action == GLFW_PRESS)) {
        HandleUiBack(window);
        RefreshInputOwnership(window);
        return;
    }
    if (route == KeyRoute::DeveloperShortcut) {
        RefreshInputOwnership(window);
        return;
    }
    if (route == KeyRoute::WindowShortcut) {
        if (key == GLFW_KEY_ENTER)
            ToggleWindowedBorderless(window, windowState);
        else
            ToggleFullscreen(window, windowState);
        RefreshInputOwnership(window);
        return;
    }
    if (route == KeyRoute::PhotoTools) {
        PhotoKey(bindings, key, action);
        RefreshInputOwnership(window);
        return;
    }
    if (route == KeyRoute::RmlUi) {
        if (app.hud.codexOpen && bindings.router->LegacyScreenFocused() &&
            (local || playerController) && action == GLFW_PRESS &&
            key == (local ? local->key(InputAction::ToggleCodex)
                          : playerController->key(InputAction::ToggleCodex))) {
            // Closing a gameplay screen belongs to that UI, without releasing gameplay actions.
            CloseCodexScreen(app, uiManager);
        } else if (uiManager)
            uiManager->KeyCallback(window, key, scancode, action, mods);
        RefreshInputOwnership(window);
        return;
    }
    if (route == KeyRoute::Ignore || route == KeyRoute::Developer)
        return;
    // Rebind capture: while waiting for a key for some action, the next key press becomes
    // its binding (Escape cancels). Intercept first so any key — even F-keys — can be bound.
    if (app.hud.rebindCaptureAction >= 0) {
        const auto captured = CaptureGameplayBinding(app.hud.rebindCaptureAction, key, action);
        if (captured &&
            captured->actionIndex < static_cast<int>(Luminumbra::Client::kInputActionCount)) {
            const auto actionIndex = static_cast<std::size_t>(captured->actionIndex);
            const char* name = Luminumbra::Client::kInputActionDefs[actionIndex].name;
            bool conflict = false;
            if (console) {
                const auto actionDef = Luminumbra::Client::kInputActionDefs[actionIndex].action;
                const bool photoOnly =
                    actionDef >= Luminumbra::Client::InputAction::Shutter &&
                    actionDef <= Luminumbra::Client::InputAction::PhotoWeatherCycle;
                const unsigned scopes = photoOnly ? Debug::Photo : Debug::Gameplay | Debug::Photo;
                for (const auto& def : console->Bindings().List()) {
                    const auto chord = console->Bindings().Get(def.id);
                    if (chord && chord->key == captured->key && (def.scopes & scopes)) {
                        conflict = true;
                        break;
                    }
                }
            }
            const auto* other = Luminumbra::Client::FindBindingConflict(
                Luminumbra::Client::kInputActionDefs[actionIndex].action,
                captured->key,
                [&](const auto& def) { return systemConfig.keybind(def.name, def.default_key); });
            if (conflict) {
                app.hud.rebindStatus = "Not changed: a developer shortcut uses that key.";
                LUMINUMBRA_CORE_WARN("Gameplay binding conflicts with a developer action");
            } else if (other) {
                app.hud.rebindStatus = "Not changed: that key is already used by " +
                                       Luminumbra::Client::ActionLabel(other->action) + ".";
                LUMINUMBRA_CORE_WARN("{}", app.hud.rebindStatus);
            } else {
                systemConfig.user().keybinds[name] = captured->key;
                RebindPlayer(bindings, systemConfig);
                if (console)
                    console->RefreshAvailability();
            }
        }
        if (uiManager && app.hud.rebindCaptureAction < 0)
            uiManager->RefreshDeveloperSettings();
        RefreshInputOwnership(window);
        return;
    }
    // Developer Escape was routed above; gameplay Escape toggles the pause overlay.
    if (key == GLFW_KEY_ESCAPE && action == GLFW_PRESS && (local || playerController)) {
        SetGamePaused(window, !app.hud.paused);
        return;
    }
    if (local) {
        local->ProcessKeyInput(key, action);
    } else {
        if (bindings.bodyCapture) {
            bindings.bodyCapture->SetPhotoMode(photo);
            bindings.bodyCapture->OnKey(key, action);
        }
        if (playerController)
            playerController->ProcessKeyInput(key, action);
    }
    if (photo != PhotoActive(bindings))
        RefreshInputOwnership(window);
}

void SetGameState(GLFWwindow* window, GameStateManager& gameStateManager, GameState newState) {
    InputCallbackBindings& bindings = CallbackBindings(window);
    gameStateManager.SetState(newState);
    bindings.in_world = newState == GameState::IN_GAME;
    if (bindings.developerConsole)
        bindings.developerConsole->RefreshAvailability();
    RefreshInputOwnership(window);
}

void SetGamePaused(GLFWwindow* window, bool paused) {
    InputCallbackBindings& bindings = CallbackBindings(window);
    ClientAppContext& app = *bindings.app;
    Luminumbra::Client::Rml_UIManager* uiManager = bindings.uiManager->get();
    app.hud.paused = paused;
    app.hud.photoModeUiShown = false;
    if (uiManager)
        uiManager->RequestLoadDocument(paused ? "pause.rml" : "hud.rml");
    RefreshInputOwnership(window);
}

void mouse_callback(GLFWwindow* window, double xpos, double ypos) {
    InputCallbackBindings& bindings = CallbackBindings(window);
    ClientAppContext& app = *bindings.app;
    Luminumbra::Rendering::Camera* camera = bindings.camera->get();
    RefreshInputOwnership(window);
    const auto owner = bindings.router ? bindings.router->PointerOwner() : InputOwner::Gameplay;
    if (owner == InputOwner::Developer && app.overlay.imgui_enabled && ImGui::GetCurrentContext())
        ImGui_ImplGlfw_CursorPosCallback(window, xpos, ypos);
    if (owner == InputOwner::RmlUi) {
        Luminumbra::Client::Rml_UIManager::CursorPosCallback(window, xpos, ypos);
        return;
    }
    if (owner != InputOwner::Gameplay && owner != InputOwner::PhotoTools)
        return;
    if (app.input.firstMouse) {
        app.input.lastX = (float)xpos;
        app.input.lastY = (float)ypos;
        app.input.firstMouse = false;
    }
    float xoffset = (float)xpos - app.input.lastX;
    float yoffset = app.input.lastY - (float)ypos;
    app.input.lastX = (float)xpos;
    app.input.lastY = (float)ypos;
    if (bindings.router && bindings.router->Contexts().Settings().invert_y)
        yoffset = -yoffset;
    if (owner == InputOwner::PhotoTools) {
        if (camera)
            camera->ProcessMouseMovement(xoffset, yoffset);
        return;
    }
    if (bindings.localBody) {
        bindings.localBody->OnLook(xoffset, yoffset);
        return;
    }
    if (bindings.bodyCapture)
        bindings.bodyCapture->OnLook(xoffset, yoffset);
    if (camera)
        camera->ProcessMouseMovement(xoffset, yoffset);
}

void scroll_callback(GLFWwindow* window, double xoffset, double yoffset) {
    InputCallbackBindings& bindings = CallbackBindings(window);
    ClientAppContext& app = *bindings.app;
    Luminumbra::Rendering::Camera* camera = bindings.camera->get();
    auto* playerController = LegacyPlayer(bindings);
    Luminumbra::Client::Rml_UIManager* uiManager = bindings.uiManager->get();
    RefreshInputOwnership(window);
    const auto owner = bindings.router ? bindings.router->PointerOwner() : InputOwner::Gameplay;
    if (owner == InputOwner::Developer && app.overlay.imgui_enabled && ImGui::GetCurrentContext())
        ImGui_ImplGlfw_ScrollCallback(window, xoffset, yoffset);
    if (owner == InputOwner::RmlUi) {
        if (bindings.in_world)
            Luminumbra::Client::Rml_UIManager::ScrollCallback(window, xoffset, yoffset);
        else
            menu_scroll_callback(window, xoffset, yoffset);
        return;
    }
    if (owner != InputOwner::Gameplay && owner != InputOwner::PhotoTools)
        return;
    if (uiManager && uiManager->GetContext() && uiManager->GetContext()->GetHoverElement())
        return;
    if (camera)
        camera->ProcessMouseScroll((float)yoffset);
    if (owner == InputOwner::PhotoTools)
        return;
    if (bindings.localBody)
        bindings.localBody->ProcessMouseScroll(yoffset);
    else if (playerController)
        playerController->ProcessMouseScroll(yoffset);
}

void menu_scroll_callback(GLFWwindow* window, double xoffset, double yoffset) {
    InputCallbackBindings& bindings = CallbackBindings(window);
    ClientAppContext& app = *bindings.app;
    // Keep RmlUi's scroll behaviour for menu lists/galleries...
    Luminumbra::Client::Rml_UIManager::ScrollCallback(window, xoffset, yoffset);
    //...and accrue the vertical wheel delta for the create-world preview zoom.
    // The preview block consumes + resets this each frame (only when over the pane).
    app.menu.menu_scroll_accum += yoffset;
}

void framebuffer_size_callback(GLFWwindow* window, int width, int height) {
    InputCallbackBindings& bindings = CallbackBindings(window);
    WindowState& windowState = *bindings.windowState;
    ResetLiveInput(window);
    if (width <= 0 || height <= 0)
        return; // minimized window: ignore
    // Capture-pinned (scenario) runs must never resize their targets; the gate
    // depends on a fixed 1280x720 framebuffer.
    if (windowState.capture_pinned)
        return;
    if (Rendering::DebugViewPass::controls().enabled) {
        Rendering::DebugViewPass::invalidate_selection(Rendering::DebugViewPass::controls());
    }
    // Debounce: record the pending size and let the main loop coalesce a burst
    // of drag events into one RenderPipeline::on_resize after the size settles.
    windowState.pending_width = width;
    windowState.pending_height = height;
    windowState.pending_since_seconds = glfwGetTime();
    windowState.resize_pending = true;
}

void GLFWErrorCallback(int error, const char* description) {
    LUMINUMBRA_CORE_ERROR("GLFW Error ({0}): {1}", error, description);
}

} // namespace Luminumbra::Client::App
