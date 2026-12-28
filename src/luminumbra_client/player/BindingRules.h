#pragma once

// Which actions the settings screen offers, and which of them may share a key.

#include "BodyBindings.h"
#include "InputActions.h"
#include "input/GamepadInput.h"

#include <string>

namespace Luminumbra::Client {

// Every action is listed, so an action added to InputActions.h gets its row without more
// work. Noclip is a developer console command and has no binding of its own.
[[nodiscard]] constexpr bool ListedInSettings(InputAction action) {
    const auto index = static_cast<std::size_t>(action);
    return index < kInputActionCount && kInputActionDefs[index].key_modes != 0;
}

// Menu and camera shortcuts are read from the keyboard and controller only.
[[nodiscard]] constexpr bool AcceptsMouseButton(InputAction action) {
    return ListedInSettings(action) &&
           kInputActionDefs[static_cast<std::size_t>(action)].mouse_modes != 0;
}

// GLFW has gaps between the named key ranges. Escape and F11 belong to the host.
[[nodiscard]] constexpr bool IsPlayerKey(int key) {
    return key != GLFW_KEY_F11 &&
           (key == GLFW_KEY_SPACE || key == GLFW_KEY_APOSTROPHE ||
            (key >= GLFW_KEY_COMMA && key <= GLFW_KEY_9) || key == GLFW_KEY_SEMICOLON ||
            key == GLFW_KEY_EQUAL || (key >= GLFW_KEY_A && key <= GLFW_KEY_RIGHT_BRACKET) ||
            key == GLFW_KEY_GRAVE_ACCENT || key == GLFW_KEY_WORLD_1 || key == GLFW_KEY_WORLD_2 ||
            (key >= GLFW_KEY_ENTER && key <= GLFW_KEY_END) ||
            (key >= GLFW_KEY_CAPS_LOCK && key <= GLFW_KEY_PAUSE) ||
            (key >= GLFW_KEY_F1 && key <= GLFW_KEY_F25) ||
            (key >= GLFW_KEY_KP_0 && key <= GLFW_KEY_KP_EQUAL) ||
            (key >= GLFW_KEY_LEFT_SHIFT && key <= GLFW_KEY_MENU));
}

[[nodiscard]] constexpr bool AcceptsKey(InputAction action, int key) {
    if (!ListedInSettings(action) || !IsPlayerKey(key))
        return false;
    const auto modes = kInputActionDefs[static_cast<std::size_t>(action)].key_modes;
    if (!(modes & (KeyMode::PauseMenu | KeyMode::PackMenu)))
        return true;
    if (key == GLFW_KEY_ENTER || key == GLFW_KEY_KP_ENTER || key == GLFW_KEY_TAB ||
        key == GLFW_KEY_SPACE || (key >= GLFW_KEY_RIGHT && key <= GLFW_KEY_UP))
        return false;
    return !(modes & KeyMode::PackMenu) ||
           (key != GLFW_KEY_H && key != GLFW_KEY_E && key != GLFW_KEY_X);
}

[[nodiscard]] constexpr bool MayShareKey(InputAction a, InputAction b) {
    return (kInputActionDefs[static_cast<std::size_t>(a)].key_modes &
            kInputActionDefs[static_cast<std::size_t>(b)].key_modes) == 0;
}

[[nodiscard]] constexpr bool MayShareButton(InputAction a, InputAction b) {
    return (kInputActionDefs[static_cast<std::size_t>(a)].mouse_modes &
            kInputActionDefs[static_cast<std::size_t>(b)].mouse_modes) == 0;
}

// Both capture and loading check the whole gesture, including buttons held as modifiers.
[[nodiscard]] constexpr bool MaySharePadButton(InputAction a,
                                               const Input::PadBinding& left,
                                               InputAction b,
                                               const Input::PadBinding& right) {
    const auto pair = [&](InputAction x, InputAction y) {
        return (a == x && b == y) || (a == y && b == x);
    };
    if (Input::CameraOnly(a) != Input::CameraOnly(b) &&
        !Input::CameraMotion(Input::CameraOnly(a) ? b : a)) {
        return true;
    }
    if (left == right) {
        // Vertical movement also reaches a swimming body. Only the tool tap yields to ascent.
        return pair(InputAction::NextTool, InputAction::NoclipUp) ||
               pair(InputAction::Pack, InputAction::PutAway) ||
               (Input::ToolMayReplace(a) && Input::ToolMayReplace(b) &&
                Input::ToolOf(a) != Input::ToolOf(b));
    }
    if (left.modifier && right.modifier) {
        return left.modifier != right.button || right.modifier != left.button;
    }
    // A plain verb on the modifier would fire before the chord could claim it. Only
    // continuous vertical motion and the deferred tool tap are safe there.
    const auto compatible =
        [](InputAction action, const Input::PadBinding& plain, const Input::PadBinding& chord) {
            if (!chord.modifier) {
                return true;
            }
            if (chord.modifier == plain.button) {
                return action == InputAction::NextTool || action == InputAction::NoclipUp ||
                       action == InputAction::NoclipDown;
            }
            // Shortcuts run before the plain primary can be shadowed.
            return plain.button != chord.button ||
                   (action != InputAction::Pause && !Input::CameraOnly(action));
        };
    return compatible(a, left, right) && compatible(b, right, left);
}

// "FarmCycleSpecies" -> "farm cycle species". A few names need more than their words.
[[nodiscard]] inline std::string ActionLabel(InputAction action) {
    switch (action) {
        case InputAction::ToggleFreeCamera:
            return "free camera (pad exits)";
        case InputAction::NoclipUp:
            return "swim or fly up";
        case InputAction::NoclipDown:
            return "fly down (noclip)";
        case InputAction::TerrainDig:
            return "dig terrain";
        case InputAction::TerrainFill:
            return "fill terrain";
        case InputAction::Interact:
            return "use (things in reach)";
        case InputAction::InteractOther:
            return "other use (put the fire out)";
        case InputAction::Use:
            return "use held item";
        default:
            break;
    }
    std::string label;
    for (const char* c = kInputActionDefs[static_cast<std::size_t>(action)].name; *c; ++c) {
        const bool upper = *c >= 'A' && *c <= 'Z';
        if (upper && !label.empty())
            label += ' ';
        label += upper ? static_cast<char>(*c - 'A' + 'a') : *c;
    }
    return label;
}

// The first listed action that already holds `key` and may not share it with `action`.
// `key_of` returns the current key of an action. Unlisted actions are never refused.
template<class KeyOf>
[[nodiscard]] const InputActionDef*
FindBindingConflict(InputAction action, int key, const KeyOf& key_of) {
    if (!ListedInSettings(action) || key == GLFW_KEY_UNKNOWN) {
        return nullptr;
    }
    for (const auto& def : kInputActionDefs) {
        if (def.action != action && ListedInSettings(def.action) && key_of(def) == key &&
            !MayShareKey(action, def.action))
            return &def;
    }
    return nullptr;
}

// Warning for duplicates already present in saved settings; empty when there are none.
template<class KeyOf>
[[nodiscard]] std::string DescribeBindingConflicts(const KeyOf& key_of) {
    std::string text;
    for (const auto& def : kInputActionDefs) {
        if (!ListedInSettings(def.action))
            continue;
        const int key = key_of(def);
        if (key == GLFW_KEY_UNKNOWN) {
            continue;
        }
        for (const auto& other : kInputActionDefs) {
            if (other.action <= def.action || !ListedInSettings(other.action) ||
                key_of(other) != key || MayShareKey(def.action, other.action))
                continue;
            text += text.empty() ? "Actions share a key: " : "; ";
            text += ActionLabel(def.action) + " and " + ActionLabel(other.action);
        }
    }
    return text;
}

} // namespace Luminumbra::Client
