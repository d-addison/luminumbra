#pragma once

// The player's saved choices for mouse buttons, controller buttons, hold or toggle, look
// direction, colours and language: how they are captured, named, saved and applied. Every
// table is built from kInputActionDefs, so a new action needs nothing here.

#include "input/GamepadInput.h"
#include "player/InputActions.h"

#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace luminumbra::core {
class SystemConfig;
}
namespace Luminumbra::Client {
class LocalBodyHost;
struct SettingsBridge;
} // namespace Luminumbra::Client

namespace Luminumbra::Client::App {
struct ClientAppContext;
struct HudState;

[[nodiscard]] std::string KeyDisplayLabel(int key);
[[nodiscard]] bool PadPrompts(const HudState& hud);
[[nodiscard]] std::string
ActionPrompt(const HudState& hud, const LocalBodyHost& player, InputAction action);
[[nodiscard]] std::string FarmHint(const HudState& hud, const LocalBodyHost& player);

using Input::PadBinding;

// "LeftBumper+A" in the settings file. Empty text means no button.
[[nodiscard]] std::string PadBindingText(const std::optional<PadBinding>& binding);
[[nodiscard]] std::optional<PadBinding> ParsePadBinding(std::string_view text);
// "LB + A" on screen.
[[nodiscard]] std::string PadBindingLabel(const std::optional<PadBinding>& binding);
[[nodiscard]] std::string MouseButtonLabel(int button);

// The prompt line that names the controller's tool and what its buttons do. `button` gives
// the name of an action's button; `species` is what seeds would plant.
[[nodiscard]] std::string PadToolLine(Input::PadTool tool,
                                      const std::function<std::string(InputAction)>& button,
                                      std::string_view species);

[[nodiscard]] std::optional<PadBinding> PadBindingOf(const Input::GamepadBindings& bindings,
                                                     InputAction action);
// Preview the saved layout without changing the settings.
[[nodiscard]] Input::GamepadBindings
ResolvePadBindings(const luminumbra::core::SystemConfig& config);
// Apply migration to the loaded settings before edits or a controls checkpoint.
[[nodiscard]] Input::GamepadBindings LoadPadBindings(luminumbra::core::SystemConfig& config,
                                                     std::string* report = nullptr);

// Changes one binding and saves it in `config`. Returns why it was refused, or nothing.
// kNoMouseButton and nullopt clear the binding.
[[nodiscard]] std::string
BindMouseButton(luminumbra::core::SystemConfig& config, InputAction action, int button);
[[nodiscard]] std::string BindPadButton(luminumbra::core::SystemConfig& config,
                                        InputAction action,
                                        const std::optional<PadBinding>& binding);
// Mouse and controller buttons that saved settings already use twice; empty when none.
[[nodiscard]] std::string DescribeButtonConflicts(const luminumbra::core::SystemConfig& config);

void CancelBindingCapture(ClientAppContext& app);
// While a binding is being captured. Each returns true when it consumed the event and the
// capture ended; app.hud.rebindStatus then says whether the change was refused.
[[nodiscard]] bool
CaptureMouseBinding(ClientAppContext& app, luminumbra::core::SystemConfig& config, int button);
// A bumper held first makes a two-button binding; a bumper pressed and released alone binds
// itself. Back alone binds on release, Back+B cancels and Back+X clears.
[[nodiscard]] bool CapturePadBinding(ClientAppContext& app,
                                     luminumbra::core::SystemConfig& config,
                                     Input::GamepadInput& pad);
// Delete removes the mouse button, or the controller button, of the captured action.
[[nodiscard]] bool CaptureDeviceClear(ClientAppContext& app,
                                      luminumbra::core::SystemConfig& config,
                                      int key,
                                      int event);

// The settings field that switches one action between hold and toggle.
[[nodiscard]] std::string ToggleFieldId(const char* action);

struct PlayerChoicesHost {
    ClientAppContext& app;
    luminumbra::core::SystemConfig& config;
    Input::GamepadInput& pad;
    // Gives the changed bindings to the live player and the look direction to the input
    // service. Called after every change.
    std::function<void()> apply;
    std::function<void(const std::string&)> set_color_vision;
    std::function<void(const std::string&)> set_language;
};
// Adds these choices to a bridge whose keyboard callbacks are already set, and applies the
// saved controller bindings. What `host` refers to must outlive the bridge.
void WirePlayerChoices(SettingsBridge& bridge, PlayerChoicesHost host);

} // namespace Luminumbra::Client::App
