#include "app/PlayerChoices.h"

#include "app/ClientAppContext.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "player/BindingRules.h"
#include "player/LocalBodyHost.h"
#include "player/PlayerCommands.h"
#include "ui/Rml_UIManager.h"

#include <GLFW/glfw3.h>
#include <RmlUi/Core/StringUtilities.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <map>
#include <memory>
#include <utility>
#include <vector>

namespace Luminumbra::Client::App {
namespace {
using Button = Input::GamepadButton;
using Config = luminumbra::core::SystemConfig;

struct ButtonNames {
    const char* saved; // stable; stored in the settings file
    const char* shown;
};
// In GamepadButton order.
constexpr std::array<ButtonNames, Input::kGamepadButtonCount> kButtonNames = {{
    {"A", "A"},
    {"B", "B"},
    {"X", "X"},
    {"Y", "Y"},
    {"LeftBumper", "LB"},
    {"RightBumper", "RB"},
    {"Back", "Back"},
    {"Start", "Start"},
    {"Guide", "Guide"},
    {"LeftStick", "left stick press"},
    {"RightStick", "right stick press"},
    {"DpadUp", "D-pad up"},
    {"DpadRight", "D-pad right"},
    {"DpadDown", "D-pad down"},
    {"DpadLeft", "D-pad left"},
    {"LeftTrigger", "LT"},
    {"RightTrigger", "RT"},
}};

constexpr std::size_t Index(Button button) {
    return static_cast<std::size_t>(button);
}
constexpr std::size_t Index(InputAction action) {
    return static_cast<std::size_t>(action);
}

std::optional<Button> ParseButton(std::string_view text) {
    for (std::size_t i = 0; i < kButtonNames.size(); ++i)
        if (text == kButtonNames[i].saved)
            return static_cast<Button>(i);
    return std::nullopt;
}

template<class Name>
std::string Join(const std::optional<PadBinding>& binding, const char* between, Name name) {
    if (!binding)
        return {};
    std::string text;
    if (binding->modifier)
        text = std::string(name(*binding->modifier)) + between;
    return text + name(binding->button);
}

// The first other listed action for which `same` holds and which may not share a button.
template<class Same>
const InputActionDef* FindButtonConflict(InputAction action,
                                         const Same& same,
                                         bool (*may_share)(InputAction, InputAction)) {
    for (const auto& def : kInputActionDefs)
        if (def.action != action && ListedInSettings(def.action) && same(def.action) &&
            !may_share(action, def.action))
            return &def;
    return nullptr;
}

std::string Refusal(const char* what, const InputActionDef& other) {
    return std::string("Not changed: ") + what + " is already used by " +
           ActionLabel(other.action) + ".";
}

void EndCapture(ClientAppContext& app, std::string status) {
    app.hud.rebindCaptureAction = -1;
    app.hud.rebindCapturePad = false;
    app.hud.rebindPadModifier = -1;
    app.hud.rebindStatus = std::move(status);
}

std::optional<InputAction> CapturedAction(const ClientAppContext& app) {
    const int index = app.hud.rebindCaptureAction;
    if (index < 0 || index >= static_cast<int>(kInputActionCount))
        return std::nullopt;
    return static_cast<InputAction>(index);
}

const InputActionDef* FindAction(const std::string& name) {
    for (const auto& def : kInputActionDefs)
        if (name == def.name)
            return &def;
    return nullptr;
}
} // namespace

std::string PadBindingText(const std::optional<PadBinding>& binding) {
    return Join(binding, "+", [](Button b) { return kButtonNames[Index(b)].saved; });
}

std::string PadBindingLabel(const std::optional<PadBinding>& binding) {
    return Join(binding, " + ", [](Button b) { return kButtonNames[Index(b)].shown; });
}

std::optional<PadBinding> ParsePadBinding(std::string_view text) {
    PadBinding binding;
    if (const auto plus = text.find('+'); plus != std::string_view::npos) {
        binding.modifier = ParseButton(text.substr(0, plus));
        if (!binding.modifier)
            return std::nullopt;
        text.remove_prefix(plus + 1);
    }
    const auto button = ParseButton(text);
    if (!button || binding.modifier == button)
        return std::nullopt;
    binding.button = *button;
    return binding;
}

std::string MouseButtonLabel(int button) {
    switch (button) {
        case GLFW_MOUSE_BUTTON_LEFT:
            return "left mouse";
        case GLFW_MOUSE_BUTTON_RIGHT:
            return "right mouse";
        case GLFW_MOUSE_BUTTON_MIDDLE:
            return "middle mouse";
        default:
            return button >= 0 ? "mouse " + std::to_string(button + 1) : std::string();
    }
}

std::string KeyDisplayLabel(int key) {
    switch (key) {
        case GLFW_KEY_UNKNOWN:
            return {};
        case GLFW_KEY_SPACE:
            return "Space";
        case GLFW_KEY_ENTER:
            return "Enter";
        case GLFW_KEY_LEFT_SHIFT:
        case GLFW_KEY_RIGHT_SHIFT:
            return "Shift";
        case GLFW_KEY_LEFT_CONTROL:
        case GLFW_KEY_RIGHT_CONTROL:
            return "Ctrl";
        case GLFW_KEY_LEFT_ALT:
        case GLFW_KEY_RIGHT_ALT:
            return "Alt";
        case GLFW_KEY_ESCAPE:
            return "Esc";
        case GLFW_KEY_TAB:
            return "Tab";
        case GLFW_KEY_LEFT_BRACKET:
            return "[";
        case GLFW_KEY_RIGHT_BRACKET:
            return "]";
        case GLFW_KEY_EQUAL:
            return "=";
        case GLFW_KEY_MINUS:
            return "-";
        default:
            break;
    }
    if (const char* n = glfwGetKeyName(key, 0); n && n[0]) {
        std::string s(n);
        for (char& c : s) {
            c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
        return s;
    }
    return "?";
}

bool PadPrompts(const HudState& hud) {
    return hud.padLast && hud.pad && hud.pad->Connected();
}

std::string ActionPrompt(const HudState& hud, const LocalBodyHost& player, InputAction action) {
    if (PadPrompts(hud)) {
        return PadBindingLabel(PadBindingOf(hud.pad->Bindings(), action));
    }
    auto label = KeyDisplayLabel(player.key(action));
    const auto mouse = MouseButtonLabel(player.MouseButton(action));
    if (!mouse.empty()) {
        label += (label.empty() ? "" : " / ") + mouse;
    }
    return label;
}

std::string FarmHint(const HudState& hud, const LocalBodyHost& player) {
    std::string hint;
    const auto add = [&](InputAction action, const char* verb) {
        const auto label = ActionPrompt(hud, player, action);
        if (!label.empty()) {
            if (!hint.empty()) {
                hint += " &#183; ";
            }
            hint += "<strong>" + Rml::StringUtilities::EncodeRml(label) + "</strong> " + verb;
        }
    };
    const bool pad = PadPrompts(hud);
    if (!pad || hud.pad->Tool() == Input::PadTool::Seeds) {
        add(InputAction::FarmPlant, "plant");
        add(InputAction::FarmCycleSpecies, "species");
    } else {
        add(InputAction::NextTool, "change tool");
    }
    if (pad) {
        add(InputAction::Interact, "tend");
    }
    add(InputAction::FarmWater, "water");
    add(InputAction::FarmFertilize, "fertilize");
    add(InputAction::FarmHarvest, "harvest");
    return hint;
}

std::string PadToolLine(Input::PadTool tool,
                        const std::function<std::string(InputAction)>& button,
                        std::string_view species) {
    const auto verb = [&](InputAction action, const char* what) {
        const std::string name = button(action);
        return name.empty() ? std::string()
                            : " &#183; <strong>" + name + "</strong> " + std::string(what);
    };
    switch (tool) {
        case Input::PadTool::Seeds: {
            std::string line = "<div>Seeds";
            if (!species.empty()) {
                line += ": ";
                for (const char c : species)
                    line += c == '<'   ? std::string("&lt;")
                            : c == '&' ? std::string("&amp;")
                                       : std::string(1, c);
            }
            return line + verb(InputAction::FarmPlant, "plant") +
                   verb(InputAction::FarmCycleSpecies, "change seed") + "</div>";
        }
        case Input::PadTool::Spade:
            return "<div>Spade" + verb(InputAction::TerrainDig, "dig") +
                   verb(InputAction::TerrainFill, "fill") + "</div>";
        case Input::PadTool::Hands:
            break;
    }
    return "<div>Hands</div>";
}

std::optional<PadBinding> PadBindingOf(const Input::GamepadBindings& bindings, InputAction action) {
    const auto button = bindings.Get(action);
    if (!button)
        return std::nullopt;
    return PadBinding{*button, bindings.Modifier(action)};
}

namespace {

bool RequiredButton(InputAction action) {
    return action == InputAction::Pause || action == InputAction::ToggleFreeCamera ||
           action == InputAction::NextTool;
}

// A is the only confirm button on the pause page, including for camera entry.
bool TakesMenuConfirm(InputAction action, const PadBinding& binding) {
    return action == InputAction::Pause && binding.button == Button::A && !binding.modifier;
}

const InputActionDef*
PadConflict(const Input::GamepadBindings& pad, InputAction action, const PadBinding& binding) {
    for (const auto& def : kInputActionDefs) {
        if (def.action == action || PadCameraOnly(action) != PadCameraOnly(def.action)) {
            continue;
        }
        const auto other = PadBindingOf(pad, def.action);
        if (!other) {
            continue;
        }
        if (*other == binding && !MaySharePadButton(action, def.action)) {
            return &def;
        }
        // Pause and camera shortcuts fire before normal chord resolution.
        const auto steals =
            [](InputAction shortcut, const PadBinding& key, const PadBinding& chord) {
                return !key.modifier &&
                       (PadCameraOnly(shortcut) || shortcut == InputAction::Pause) &&
                       (chord.modifier == key.button || chord.button == key.button);
            };
        if (steals(action, binding, *other) || steals(def.action, *other, binding)) {
            return &def;
        }
    }
    return nullptr;
}

void Assign(Input::GamepadBindings& pad, InputAction action, const PadBinding& binding) {
    if (binding.modifier) {
        pad.Bind(action, binding.button, *binding.modifier);
    } else {
        pad.Bind(action, binding.button);
    }
}

std::optional<PadBinding> SpareChord(const Input::GamepadBindings& pad, InputAction action) {
    for (const Button bumper : {Button::LeftBumper, Button::RightBumper}) {
        for (std::size_t i = 0; i < Input::kGamepadButtonCount; ++i) {
            const auto button = static_cast<Button>(i);
            if (button == Button::Guide || button == Button::Start ||
                button == Button::LeftBumper || button == Button::RightBumper) {
                continue;
            }
            const PadBinding chord{button, bumper};
            if (!PadConflict(pad, action, chord)) {
                return chord;
            }
        }
    }
    return std::nullopt;
}

Input::GamepadBindings ResolveButtons(const Config& config, std::string* report) {
    const auto defaults = Input::GamepadBindings::Defaults();
    const auto& saved = config.user().pad_binds;
    Input::GamepadBindings pad;
    std::vector<InputAction> displaced;
    const auto note = [&](InputAction action, const std::optional<PadBinding>& replacement) {
        if (report) {
            if (!report->empty()) {
                *report += "; ";
            }
            *report += "Controller " + ActionLabel(action) +
                       (replacement ? " reassigned to " + PadBindingLabel(replacement)
                                    : " has no available button");
        }
    };

    // Reserve menu and camera exit first. Saved choices precede defaults within each
    // group. A tool binding can never evict the cycle button or a promised interaction.
    for (int pass = 0; pass < 5; ++pass) {
        for (const auto& def : kInputActionDefs) {
            const auto action = def.action;
            if (!ListedInSettings(action)) {
                continue;
            }
            const auto found = saved.find(def.name);
            const bool chosen = found != saved.end();
            const bool tool = Input::ToolOf(action) != Input::PadTool::Hands;
            const bool reserved =
                action == InputAction::Pause || action == InputAction::ToggleFreeCamera;
            const int priority = reserved ? 0 : (tool ? 3 : 1) + (chosen ? 0 : 1);
            if (priority != pass) {
                continue;
            }
            auto binding = PadBindingOf(defaults, action);
            if (chosen) {
                if (found->second.empty() && !RequiredButton(action)) {
                    continue;
                }
                const auto parsed = ParsePadBinding(found->second);
                if (parsed && parsed->button != Button::Guide &&
                    parsed->modifier != Button::Guide) {
                    binding = parsed;
                }
            } else if (action == InputAction::PutAway) {
                continue; // follows the final pack binding below
            }
            if (!binding) {
                continue;
            }
            if (TakesMenuConfirm(action, *binding) || PadConflict(pad, action, *binding)) {
                displaced.push_back(action);
            } else {
                Assign(pad, action, *binding);
            }
        }
    }

    for (const auto action : displaced) {
        auto replacement = PadBindingOf(defaults, action);
        if (!replacement || PadConflict(pad, action, *replacement)) {
            replacement = SpareChord(pad, action);
        }
        if (replacement) {
            Assign(pad, action, *replacement);
        }
        note(action, replacement);
    }
    if (!saved.contains("PutAway")) {
        if (const auto pack = PadBindingOf(pad, InputAction::Pack)) {
            Assign(pad, InputAction::PutAway, *pack);
        }
    }
    return pad;
}

} // namespace

Input::GamepadBindings ResolvePadBindings(const Config& config) {
    return ResolveButtons(config, nullptr);
}

std::string BindMouseButton(Config& config, InputAction action, int button) {
    if (!AcceptsMouseButton(action))
        return button == kNoMouseButton
                   ? std::string()
                   : "Not changed: " + ActionLabel(action) + " takes a key or a controller button.";
    if (button != kNoMouseButton) {
        const auto mouse = ResolveMouseButtons(config);
        if (const auto* other = FindButtonConflict(
                action, [&](InputAction a) { return mouse[Index(a)] == button; }, &MayShareButton))
            return Refusal("that mouse button", *other);
    }
    config.user().mouse_binds[kInputActionDefs[Index(action)].name] = button;
    return {};
}

std::string
BindPadButton(Config& config, InputAction action, const std::optional<PadBinding>& binding) {
    if (!ListedInSettings(action))
        return "Not changed.";
    if (!binding && RequiredButton(action)) {
        return "Choose another controller button for " + ActionLabel(action) + ".";
    }
    if (binding) {
        if (binding->button == Button::Guide || binding->modifier == Button::Guide ||
            binding->button == binding->modifier) {
            return "Not changed: unavailable controller button.";
        }
        if (TakesMenuConfirm(action, *binding)) {
            return "Not changed: A confirms a selection in the pause menu.";
        }
        if (const auto* other = PadConflict(ResolvePadBindings(config), action, *binding)) {
            return Refusal("that controller button", *other);
        }
    }
    config.user().pad_binds[kInputActionDefs[Index(action)].name] = PadBindingText(binding);
    return {};
}

std::string DescribeButtonConflicts(const Config& config) {
    const auto mouse = ResolveMouseButtons(config);
    std::string text;
    const auto pad = ResolveButtons(config, &text);
    const auto note = [&](const char* what, InputAction a, InputAction b) {
        text += text.empty() ? "" : "; ";
        text += std::string(what) + ActionLabel(a) + " and " + ActionLabel(b);
    };
    for (const auto& def : kInputActionDefs) {
        if (!ListedInSettings(def.action))
            continue;
        const auto held = PadBindingOf(pad, def.action);
        for (const auto& other : kInputActionDefs) {
            if (other.action <= def.action || !ListedInSettings(other.action))
                continue;
            if (!MayShareButton(def.action, other.action) &&
                mouse[Index(def.action)] != kNoMouseButton &&
                mouse[Index(def.action)] == mouse[Index(other.action)])
                note("Actions share a mouse button: ", def.action, other.action);
            if (!MaySharePadButton(def.action, other.action) && held &&
                held == PadBindingOf(pad, other.action))
                note("Actions share a controller button: ", def.action, other.action);
        }
    }
    return text;
}

bool CaptureMouseBinding(ClientAppContext& app, Config& config, int button) {
    const auto action = CapturedAction(app);
    if (!action || app.hud.rebindCapturePad)
        return false;
    EndCapture(app, BindMouseButton(config, *action, button));
    return true;
}

bool CapturePadBinding(ClientAppContext& app, Config& config, Input::GamepadInput& pad) {
    const auto action = CapturedAction(app);
    if (!action || !app.hud.rebindCapturePad)
        return false;
    const auto finish = [&](const PadBinding& binding) {
        EndCapture(app, BindPadButton(config, *action, binding));
        pad.Bindings() = ResolvePadBindings(config);
        return true;
    };
    const auto pressed = pad.NavigationPresses();
    const auto held = pad.NavigationHeld();
    int& first = app.hud.rebindPadModifier;
    for (std::size_t i = 0; i < pressed.size(); ++i) {
        const auto button = static_cast<Button>(i);
        if (!pressed.test(i) || button == Button::Guide)
            continue;
        if (first >= 0 && first != static_cast<int>(i))
            return finish({button, static_cast<Button>(first)});
        if (button != Button::LeftBumper && button != Button::RightBumper)
            return finish({button, std::nullopt});
        first = static_cast<int>(i);
    }
    // The bumper went up again with nothing else pressed, so it is the binding.
    if (first >= 0 && !held.test(static_cast<std::size_t>(first)))
        return finish({static_cast<Button>(first), std::nullopt});
    return false;
}

bool CaptureDeviceClear(ClientAppContext& app, Config& config, int key, int event) {
    const auto action = CapturedAction(app);
    if (!action || key != GLFW_KEY_DELETE || event != GLFW_PRESS)
        return false;
    app.hud.padBindingsChanged |= app.hud.rebindCapturePad;
    EndCapture(app,
               app.hud.rebindCapturePad ? BindPadButton(config, *action, std::nullopt)
                                        : BindMouseButton(config, *action, kNoMouseButton));
    return true;
}

std::string ToggleFieldId(const char* action) {
    return std::string("setting_toggle_") + action;
}

void WirePlayerChoices(SettingsBridge& bridge, PlayerChoicesHost host) {
    auto& config = host.config;
    auto& app = host.app;
    auto& pad = host.pad;
    const auto apply = [&config, &pad, live = std::move(host.apply)] {
        pad.Bindings() = ResolvePadBindings(config);
        if (live)
            live();
    };
    pad.Bindings() = ResolvePadBindings(config);

    bridge.GetKeybind = [&config, key = std::move(bridge.GetKeybind)](const std::string& name) {
        std::string label = key ? key(name) : std::string();
        if (const auto* def = FindAction(name)) {
            const auto mouse = MouseButtonLabel(ResolveMouseButtons(config)[Index(def->action)]);
            if (!mouse.empty())
                label += (label.empty() ? "" : " / ") + mouse;
        }
        return label;
    };
    bridge.GetPadBinding = [&config](const std::string& name) {
        const auto* def = FindAction(name);
        const auto label =
            def ? PadBindingLabel(PadBindingOf(ResolvePadBindings(config), def->action))
                : std::string();
        return label.empty() ? std::string("not set") : label;
    };
    bridge.GetKeybindStatus = [&config, keys = std::move(bridge.GetKeybindStatus)] {
        std::string status = keys ? keys() : std::string();
        const auto buttons = DescribeButtonConflicts(config);
        if (!status.empty() && !buttons.empty()) {
            status += "; ";
        }
        return status + buttons;
    };
    // Both captures share the keyboard's start, which finds the action and clears the status.
    const auto begin =
        std::make_shared<std::function<void(const std::string&)>>(std::move(bridge.BeginRebind));
    const auto start = [&app, begin](const std::string& name, bool pad_button) {
        app.hud.rebindCapturePad = pad_button;
        app.hud.rebindPadModifier = -1;
        if (*begin)
            (*begin)(name);
    };
    bridge.BeginRebind = [start](const std::string& name) {
        start(name, false);
    };
    bridge.BeginPadRebind = [start](const std::string& name) {
        start(name, true);
    };

    bridge.ResetControls = [&config, apply, keys = std::move(bridge.ResetControls)] {
        config.user().mouse_binds.clear();
        config.user().pad_binds.clear();
        if (keys)
            keys();
        apply();
    };
    bridge.ControlsCheckpoint = [&config,
                                 apply,
                                 keys = std::move(bridge.ControlsCheckpoint),
                                 mouse = config.user().mouse_binds,
                                 buttons = config.user().pad_binds](bool restore) mutable {
        if (restore) {
            config.user().mouse_binds = mouse;
            config.user().pad_binds = buttons;
        } else {
            mouse = config.user().mouse_binds;
            buttons = config.user().pad_binds;
        }
        if (keys)
            keys(restore);
        if (restore)
            apply();
    };

    using UI::Value;
    const auto available = [](const std::string&) {
        return std::string();
    };
    bridge.fields["setting_invert_look"] = {
        .read = [&config](const std::string&) -> Value { return config.user().invert_look; },
        .write =
            [&config, apply](const std::string&, const Value& next) {
                config.user().invert_look = std::get<bool>(next);
                apply();
            },
        .unavailable = available};
    for (const auto& def : kInputActionDefs) {
        if (!ListedInSettings(def.action) || !BodyToggleable(def.action))
            continue;
        bridge.fields[ToggleFieldId(def.name)] = {
            .read = [&config, def](const std::string&) -> Value {
                return ResolveToggles(config).test(Index(def.action));
            },
            .write =
                [&config, def, apply](const std::string&, const Value& next) {
                    config.user().toggle_actions[def.name] = std::get<bool>(next);
                    apply();
                },
            .unavailable = available};
    }
    bridge.fields["setting_color_vision"] = {
        .read = [&config](const std::string&) -> Value { return config.user().color_vision; },
        .write =
            [&config, set = std::move(host.set_color_vision)](const std::string&,
                                                              const Value& next) {
                config.user().color_vision = std::get<std::string>(next);
                if (set)
                    set(config.user().color_vision);
            },
        .unavailable = available};
    bridge.fields["setting_language"] = {
        .read = [&config](const std::string&) -> Value { return config.user().language; },
        .write =
            [&config, set = std::move(host.set_language)](const std::string&, const Value& next) {
                config.user().language = std::get<std::string>(next);
                if (set)
                    set(config.user().language);
            },
        .unavailable = available};
}

} // namespace Luminumbra::Client::App
