#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <glad/glad.h>

#include "app/DeveloperKeyDispatch.h"
#include "app/GameplayBindingCapture.h"
#include "app/InputCallbacks.h"
#include "app/PlayerChoices.h"
#include "player/BindingRules.h"

#include "core/Log.h"
#include "core/RuntimeScenarioConfig.h" // window-mode helpers
#include "input/GamepadGate.h"
#include "input/GamepadInput.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "player/BodyCapture.h"
#include "player/LocalBodyHost.h"
#include "rendering/Camera.h"
#include "rendering/passes/DebugViewPass.h"
#include "ui/Rml_UIManager.h"

#include <algorithm>
#include <backends/imgui_impl_glfw.h>
#include <cstddef>
#include <imgui.h>
#include <utility>

namespace Luminumbra::Client::App {

// The window-mode helpers the callbacks use live in the
// scenario-harness namespace, exactly as main_client.cpp consumed them.
using namespace Luminumbra::Client::ScenarioHarness;

namespace {

// The bindings main_client.cpp installed on the window at setup.
InputCallbackBindings& CallbackBindings(GLFWwindow* window) {
    return *static_cast<InputCallbackBindings*>(glfwGetWindowUserPointer(window));
}

// The key bound to an action on the live player, or -1 without one.
int PlayerKey(const InputCallbackBindings& b, InputAction action) {
    if (b.localBody)
        return b.localBody->key(action);
    return -1;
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
    } else if (owner == InputOwner::FreeCamera) {
        SetFreeCamera(window, false);
    } else if (owner == InputOwner::RmlUi) {
        if (ui && ui->Back())
            return;
        if (b.app->hud.containerOpen != 0)
            SetContainerOpen(window, 0);
        else if (b.app->hud.paused)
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

void CancelCaptures(InputCallbackBindings& b) {
    CancelBindingCapture(*b.app);
    if (b.developerConsole && b.developerConsole->IsCapturing())
        b.developerConsole->CloseTopInteraction();
}

void RebindPlayer(InputCallbackBindings& b, const luminumbra::core::SystemConfig& config) {
    if (b.localBody) {
        b.localBody->ApplyKeyBindings(config);
        return;
    }
    if (b.bodyCapture)
        b.bodyCapture->Rebind(
            ResolvePlayerKeys(config), ResolveMouseButtons(config), ResolveToggles(config));
}

// Arming yields the world cursor, but must not steal a menu or debugger interaction.
bool ViewportPickingAllowed(const InputCallbackBindings& bindings) {
    const auto& app = *bindings.app;
    const auto& diagnostics = Rendering::DebugViewPass::controls();
    const auto* ui = bindings.uiManager->get();
    return DeveloperUiAllowed(app) && bindings.in_world && bindings.window_focused &&
           !app.hud.paused && diagnostics.enabled && diagnostics.inspector_open &&
           diagnostics.armed &&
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
    settings.invert_y = user.invert_look;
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
    ownership.modal_menu = app.hud.paused || app.hud.containerOpen != 0;
    ownership.free_camera = b.in_world && app.hud.freeCamera.active();
    ownership.rml_interaction = ownership.rml_debugger || (ui && ui->HasInputInteraction());
    ownership.rml_text_input = ui && ui->HasTextInputFocus();
    ownership.imgui_text_input = imgui && ImGui::GetIO().WantTextInput;
    ownership.imgui_keyboard = imgui && ImGui::GetIO().WantCaptureKeyboard;
    ownership.imgui_mouse = imgui && ImGui::GetIO().WantCaptureMouse;
    if (b.router->SetOwnership(ownership)) {
        app.interactions = {};
        CancelWorldUse(app.hud);
        app.input.firstMouse = true;
    }
    // Same gate as the pad: a revision change or a closed gate releases body controls once.
    const auto gate = Input::MakeGamepadGate(*b.router);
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
    if (action == GLFW_PRESS)
        b.app->hud.padLast = false;
    RefreshInputOwnership(window);
    const auto owner =
        b.router ? b.router->MouseButton(button, action == GLFW_PRESS) : InputOwner::Gameplay;
    if (action == GLFW_PRESS && owner != InputOwner::Unfocused && b.systemConfig &&
        CaptureMouseBinding(*b.app, *b.systemConfig, button)) {
        RebindPlayer(b, *b.systemConfig);
        if (b.uiManager && *b.uiManager)
            (*b.uiManager)->RefreshDeveloperSettings();
        RefreshInputOwnership(window);
        return;
    }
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
    else if (b.bodyCapture && deliver)
        b.bodyCapture->OnMouseButton(button, action);
    if (owner == InputOwner::RmlUi || action == GLFW_RELEASE)
        Luminumbra::Client::Rml_UIManager::MouseButtonCallback(window, button, action, mods);
    RefreshInputOwnership(window);
}
void window_focus_callback(GLFWwindow* window, int focused) {
    auto& b = CallbackBindings(window);
    if (b.app->overlay.imgui_enabled && ImGui::GetCurrentContext())
        ImGui_ImplGlfw_WindowFocusCallback(window, focused);
    b.window_focused = focused != 0;
    if (!b.window_focused)
        b.app->hud.rebindPadModifier = -1;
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

namespace {

struct NavigationKey {
    Input::GamepadButton button;
    int glfw;
    int imgui;
    bool items_only = false; // means something on the page of a chest or the pack
};
constexpr NavigationKey kUiNavigationKeys[] = {
    {Input::GamepadButton::DpadUp, GLFW_KEY_UP, ImGuiKey_UpArrow},
    {Input::GamepadButton::DpadDown, GLFW_KEY_DOWN, ImGuiKey_DownArrow},
    {Input::GamepadButton::DpadLeft, GLFW_KEY_LEFT, ImGuiKey_LeftArrow},
    {Input::GamepadButton::DpadRight, GLFW_KEY_RIGHT, ImGuiKey_RightArrow},
    {Input::GamepadButton::A, GLFW_KEY_ENTER, ImGuiKey_Enter},
    {Input::GamepadButton::RightBumper, GLFW_KEY_TAB, ImGuiKey_Tab},
    {Input::GamepadButton::LeftBumper, GLFW_KEY_H, ImGuiKey_H, true},
    {Input::GamepadButton::X, GLFW_KEY_X, ImGuiKey_X, true},
    {Input::GamepadButton::Y, GLFW_KEY_E, ImGuiKey_E, true}};

} // namespace

int UiNavigationKey(Input::GamepadButton button, bool items_page) {
    for (const auto& key : kUiNavigationKeys) {
        if (key.button == button && (items_page || !key.items_only))
            return key.glfw;
    }
    return GLFW_KEY_UNKNOWN;
}

Input::GamepadFrame PollGamepad(GLFWwindow* window,
                                Input::GamepadInput& pad,
                                const Input::GamepadGate& gate,
                                double seconds) {
    auto& b = CallbackBindings(window);
    auto& hud = b.app->hud;
    auto* player = b.localBody;
    const bool can_store = gate.gameplay_allowed && player && b.canPutAway && b.canPutAway();
    pad.SetModeContext(
        {seconds, can_store, player && player->Detached(), player && player->Swimming()});

    const int tool_key = PlayerKey(b, InputAction::NextTool);
    const bool down = tool_key != GLFW_KEY_UNKNOWN && b.router &&
                      b.router->GameplayKeyAllowed(tool_key) &&
                      glfwGetKey(window, tool_key) == GLFW_PRESS;
    const bool key_press = down && !b.app->interactions.toolKey;
    b.app->interactions.toolKey = down;
    const bool mouse_press = player && player->TakeMouseToolPress();
    if (gate.gameplay_allowed && pad.Connected() && (key_press || mouse_press)) {
        pad.CycleTool();
    }

    const auto previous = pad.NavigationHeld();
    const auto frame = pad.Poll(gate);
    hud.pad = frame.connected ? &pad : nullptr;
    // Only a physical release can finish a tap. Losing a held binding to a tool
    // change, another chord or a disconnected device cancels the world interaction.
    if (player && player->PadHeld(InputAction::Interact) &&
        !frame.held.test(static_cast<std::size_t>(InputAction::Interact))) {
        const auto use = PadBindingOf(pad.Bindings(), InputAction::Interact);
        const auto releases = previous & ~pad.NavigationHeld();
        const auto lifted = [&](Input::GamepadButton button) {
            return releases.test(static_cast<std::size_t>(button));
        };
        const bool released =
            use && (lifted(use->button) || (use->modifier && lifted(*use->modifier)));
        if ((frame.disconnected_event || !released) &&
            !player->KeyboardOrMouseHeld(InputAction::Interact)) {
            CancelWorldUse(hud, player->KeyboardOrMouseHeld(InputAction::InteractOther));
        }
    }
    if (frame.disconnected_event) {
        hud.padLast = false;
        hud.rebindPadModifier = -1;
        ResetPadToolDisplay(hud);
    }
    if (frame.connected && b.window_focused &&
        (frame.pressed.any() || pad.MenuPressed() || pad.NavigationPresses().any() ||
         frame.move_x != 0.0f || frame.move_y != 0.0f || frame.look_x != 0.0f ||
         frame.look_y != 0.0f)) {
        hud.padLast = true;
    }
    DispatchUiNavigation(window, pad);
    return frame;
}

void WirePauseMenu(GLFWwindow* window, RmlUiManager& ui, std::function<void()> quit) {
    ui.SetPauseActionCallback([window, on_quit = std::move(quit)](const std::string& action) {
        if (action == "resume") {
            SetGamePaused(window, false);
        } else if (action == "freecamera") {
            SetGamePaused(window, false);
            SetFreeCamera(window, true);
        } else if (action == "quit" && on_quit) {
            on_quit();
        }
    });
}

void DispatchUiNavigation(GLFWwindow* window, Input::GamepadInput& pad) {
    auto& b = CallbackBindings(window);
    if (!b.router)
        return;
    if (b.systemConfig && std::exchange(b.app->hud.padBindingsChanged, false)) {
        pad.SetBindings(LoadPadBindings(*b.systemConfig));
    }
    using Button = Input::GamepadButton;
    const auto pressed = pad.NavigationPresses();
    const auto edge = [&](Button button) {
        return pressed.test(static_cast<std::size_t>(button));
    };
    if (DeveloperUiAllowed(*b.app) && b.developerConsole && b.developerConsole->IsCapturing()) {
        if (b.window_focused && edge(Button::B)) {
            b.developerConsole->CloseTopInteraction();
            RefreshInputOwnership(window);
        }
        return;
    }
    if (b.app->hud.rebindCaptureAction >= 0) {
        if (b.window_focused && b.systemConfig && CapturePadBinding(*b.app, *b.systemConfig, pad)) {
            if (b.uiManager && *b.uiManager) {
                (*b.uiManager)->RefreshDeveloperSettings();
            }
            RefreshInputOwnership(window);
        }
        return;
    }
    const auto owner = b.router->NavigationOwner();
    if (pad.MenuPressed() && b.in_world) {
        if (owner == InputOwner::Gameplay) {
            SetGamePaused(window, true);
            return;
        }
        if (owner == InputOwner::RmlUi && b.app->hud.paused) {
            // Back saves Settings and unwinds nested screens before resuming play.
            HandleUiBack(window);
            RefreshInputOwnership(window);
            return;
        }
    }
    if (pressed.none() || owner == InputOwner::Unfocused || owner == InputOwner::Gameplay)
        return;

    // Back wins a simultaneous confirm. Never replay the other edges into the
    // newly exposed screen, or pass UI events through gameplay key bindings.
    const bool items = owner == InputOwner::RmlUi && b.app->hud.containerOpen != 0;
    if (owner == InputOwner::FreeCamera) {
        if (pad.NavigationPressed(InputAction::ToggleFreeCamera)) {
            SetFreeCamera(window, false);
        } else if (pad.NavigationPressed(InputAction::Screenshot)) {
            b.app->hud.freeCamera.RequestScreenshot();
        }
    } else if (edge(Button::B) || (items && edge(Button::Back))) {
        HandleUiBack(window);
    } else {
        for (const auto& [button, glfw, imgui, items_only] : kUiNavigationKeys) {
            if (!edge(button) || (items_only && !items))
                continue;
            if (owner == InputOwner::Developer && ImGui::GetCurrentContext()) {
                ImGui::GetIO().AddKeyEvent(static_cast<ImGuiKey>(imgui), true);
                ImGui::GetIO().AddKeyEvent(static_cast<ImGuiKey>(imgui), false);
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
    if (action == GLFW_PRESS)
        app.hud.padLast = false;
    luminumbra::core::SystemConfig& systemConfig = *bindings.systemConfig;
    WindowState& windowState = *bindings.windowState;
    Luminumbra::Client::Rml_UIManager* uiManager = bindings.uiManager->get();
    RefreshInputOwnership(window);
    auto* console = DeveloperUiAllowed(app) ? bindings.developerConsole : nullptr;
    auto* local = bindings.localBody;
    const bool worldShortcuts =
        bindings.router ? bindings.router->WorldShortcutsAllowed() : bindings.in_world;
    const unsigned scope = worldShortcuts
                               ? (app.hud.freeCamera.active() ? Debug::FreeCamera : Debug::Gameplay)
                               : Debug::Global;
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
        ((route == KeyRoute::RmlUi || route == KeyRoute::FreeCamera) && key == GLFW_KEY_ESCAPE &&
         action == GLFW_PRESS)) {
        HandleUiBack(window);
        RefreshInputOwnership(window);
        return;
    }
    if (route == KeyRoute::DeveloperShortcut) {
        RefreshInputOwnership(window);
        return;
    }
    const bool pause_key =
        key != GLFW_KEY_UNKNOWN && key == PlayerKey(bindings, InputAction::Pause);
    if (route == KeyRoute::RmlUi && app.hud.paused && action == GLFW_PRESS && pause_key &&
        (!uiManager || !uiManager->HasTextInputFocus())) {
        HandleUiBack(window);
        RefreshInputOwnership(window);
        return;
    }
    // The key that shows the pack also puts it away.
    if (route == KeyRoute::RmlUi && app.hud.containerOpen != 0 && action == GLFW_PRESS &&
        key == PlayerKey(bindings, InputAction::Pack)) {
        SetContainerOpen(window, 0);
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
    if (route == KeyRoute::FreeCamera) {
        if (action == GLFW_PRESS && key == PlayerKey(bindings, InputAction::ToggleFreeCamera))
            SetFreeCamera(window, false);
        else if (action == GLFW_PRESS && key == PlayerKey(bindings, InputAction::Screenshot))
            app.hud.freeCamera.RequestScreenshot();
        return;
    }
    if (route == KeyRoute::RmlUi) {
        if (uiManager)
            uiManager->KeyCallback(window, key, scancode, action, mods);
        RefreshInputOwnership(window);
        return;
    }
    if (route == KeyRoute::Ignore || route == KeyRoute::Developer)
        return;
    // Rebind capture also accepts non-printable keys.
    if (app.hud.rebindCaptureAction >= 0) {
        if (key == GLFW_KEY_ESCAPE && action == GLFW_PRESS) {
            CancelBindingCapture(app);
            if (uiManager)
                uiManager->RefreshDeveloperSettings();
            RefreshInputOwnership(window);
            return;
        }
        if (CaptureDeviceClear(app, systemConfig, key, action)) {
            RebindPlayer(bindings, systemConfig);
            if (uiManager)
                uiManager->RefreshDeveloperSettings();
            RefreshInputOwnership(window);
            return;
        }
        if (app.hud.rebindCapturePad)
            return; // waiting for a controller button
        const auto captured = CaptureGameplayBinding(app.hud.rebindCaptureAction, key, action);
        if (captured &&
            captured->actionIndex < static_cast<int>(Luminumbra::Client::kInputActionCount)) {
            const auto actionIndex = static_cast<std::size_t>(captured->actionIndex);
            const char* name = Luminumbra::Client::kInputActionDefs[actionIndex].name;
            bool conflict = false;
            if (console) {
                const auto actionDef = Luminumbra::Client::kInputActionDefs[actionIndex].action;
                const unsigned scopes = actionDef == Luminumbra::Client::InputAction::Screenshot
                                            ? Debug::FreeCamera
                                            : Debug::Gameplay | Debug::FreeCamera;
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
            if (!AcceptsKey(kInputActionDefs[actionIndex].action, captured->key)) {
                app.hud.rebindStatus = "Not changed: unavailable key or menu shortcut.";
            } else if (conflict) {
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
    if (action == GLFW_PRESS && local && (key == GLFW_KEY_ESCAPE || pause_key)) {
        SetGamePaused(window, !app.hud.paused);
        return;
    }
    if (action == GLFW_PRESS && key == PlayerKey(bindings, InputAction::ToggleFreeCamera)) {
        SetFreeCamera(window, true);
        return;
    }
    if (local) {
        local->ProcessKeyInput(key, action);
    } else if (bindings.bodyCapture) {
        bindings.bodyCapture->OnKey(key, action);
    }
}

void ResetPlayerInput(InputCallbackBindings& b, Input::GamepadInput& pad) {
    CancelCaptures(b);
    pad.ResetTool();
    ResetPadToolDisplay(b.app->hud);
}

void SetGameState(GLFWwindow* window, GameStateManager& gameStateManager, GameState newState) {
    InputCallbackBindings& bindings = CallbackBindings(window);
    CancelCaptures(bindings);
    gameStateManager.SetState(newState);
    bindings.in_world = newState == GameState::IN_GAME;
    if (bindings.developerConsole)
        bindings.developerConsole->RefreshAvailability();
    RefreshInputOwnership(window);
}

void SetGamePaused(GLFWwindow* window, bool paused) {
    InputCallbackBindings& bindings = CallbackBindings(window);
    CancelCaptures(bindings);
    ClientAppContext& app = *bindings.app;
    Luminumbra::Client::Rml_UIManager* uiManager = bindings.uiManager->get();
    app.hud.paused = paused;
    app.hud.containerOpen = 0;
    if (uiManager)
        uiManager->RequestLoadDocument(paused ? "pause.rml" : "hud.rml");
    RefreshInputOwnership(window);
}

void SetContainerOpen(GLFWwindow* window, std::uint32_t container) {
    InputCallbackBindings& bindings = CallbackBindings(window);
    CancelCaptures(bindings);
    bindings.app->hud.containerOpen = container;
    if (auto* ui = bindings.uiManager->get())
        ui->RequestLoadDocument(container != 0 ? "container.rml" : "hud.rml");
    RefreshInputOwnership(window);
}

void SetFreeCamera(GLFWwindow* window, bool active) {
    auto& b = CallbackBindings(window);
    auto* camera = b.camera ? b.camera->get() : nullptr;
    if (!camera || (active && (!b.in_world || b.app->hud.paused)))
        return;
    if (active)
        b.app->hud.freeCamera.Enter(*camera);
    else
        b.app->hud.freeCamera.Exit(*camera);
    RefreshInputOwnership(window);
}

void UpdateFreeCamera(GLFWwindow* window, float seconds) {
    auto& b = CallbackBindings(window);
    auto* camera = b.camera ? b.camera->get() : nullptr;
    auto& view = b.app->hud.freeCamera;
    if (!camera || !view.active())
        return;
    Input::CameraSticks sticks;
    if (b.router && b.router->NavigationOwner() == InputOwner::FreeCamera && b.app->hud.pad) {
        sticks = b.app->hud.pad->CameraInput(b.router->Revision());
        if (sticks.look != Input::StickValue{} && seconds > 0.0f) {
            const BodyBindingConfig defaults{};
            const float pixels =
                seconds * defaults.stick_degrees_per_second / defaults.mouse_degrees_per_pixel;
            const float sign = b.router->Contexts().Settings().invert_y ? -1.0f : 1.0f;
            view.Look(*camera, sticks.look.x * pixels, sticks.look.y * sign * pixels);
        }
    }
    const auto held = [&](InputAction action) {
        const int key = PlayerKey(b, action);
        return key >= 0 && (!b.router || b.router->FreeCameraKeyAllowed(key)) &&
               glfwGetKey(window, key) == GLFW_PRESS;
    };
    const auto axis = [](bool positive, bool negative) {
        return (positive ? 1.0f : 0.0f) - (negative ? 1.0f : 0.0f);
    };
    view.Move(*camera,
              {axis(held(InputAction::MoveRight), held(InputAction::MoveLeft)) + sticks.move.x,
               axis(held(InputAction::NoclipUp) || sticks.up,
                    held(InputAction::NoclipDown) || sticks.down),
               axis(held(InputAction::MoveForward), held(InputAction::MoveBack)) + sticks.move.y},
              held(InputAction::Sprint) || sticks.fast,
              seconds);
    view.Apply(*camera);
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
    if (owner != InputOwner::Gameplay && owner != InputOwner::FreeCamera)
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
    if (xoffset != 0.0f || yoffset != 0.0f) {
        app.hud.padLast = false;
    }
    if (bindings.router && bindings.router->Contexts().Settings().invert_y)
        yoffset = -yoffset;
    if (owner == InputOwner::FreeCamera) {
        if (camera)
            app.hud.freeCamera.Look(*camera, xoffset, yoffset);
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
    Luminumbra::Client::Rml_UIManager* uiManager = bindings.uiManager->get();
    RefreshInputOwnership(window);
    const auto owner = bindings.router ? bindings.router->PointerOwner() : InputOwner::Gameplay;
    if (owner != InputOwner::Unfocused && (xoffset != 0.0 || yoffset != 0.0)) {
        app.hud.padLast = false;
    }
    if (owner == InputOwner::Developer && app.overlay.imgui_enabled && ImGui::GetCurrentContext())
        ImGui_ImplGlfw_ScrollCallback(window, xoffset, yoffset);
    if (owner == InputOwner::RmlUi) {
        if (bindings.in_world)
            Luminumbra::Client::Rml_UIManager::ScrollCallback(window, xoffset, yoffset);
        else
            menu_scroll_callback(window, xoffset, yoffset);
        return;
    }
    if (owner != InputOwner::Gameplay && owner != InputOwner::FreeCamera)
        return;
    if (uiManager && uiManager->GetContext() && uiManager->GetContext()->GetHoverElement())
        return;
    if (camera)
        camera->ProcessMouseScroll((float)yoffset);
    if (owner == InputOwner::FreeCamera)
        return;
    if (bindings.localBody)
        bindings.localBody->ProcessMouseScroll(yoffset);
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
