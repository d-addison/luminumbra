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
    return action != InputAction::ToggleNoclip && action != InputAction::Count;
}

// Menu and camera shortcuts are read from the keyboard and controller only.
[[nodiscard]] constexpr bool AcceptsMouseButton(InputAction action) {
    return ListedInSettings(action) && action != InputAction::Pause &&
           action != InputAction::ToggleFreeCamera && action != InputAction::Screenshot;
}

[[nodiscard]] constexpr bool MayShareKey(InputAction a, InputAction b) {
    const auto pair = [a, b](InputAction x, InputAction y) {
        return (a == x && b == y) || (a == y && b == x);
    };
    // Ascent and descent apply only in noclip, jump and crouch only while walking.
    return pair(InputAction::Jump, InputAction::NoclipUp) ||
           pair(InputAction::Jump, InputAction::NoclipDown) ||
           pair(InputAction::Crouch, InputAction::NoclipUp) ||
           pair(InputAction::Crouch, InputAction::NoclipDown);
}

// Mouse and controller buttons are fewer than keys. An action that works only in noclip or
// the free camera may also share a button with a body action, which works in neither.
[[nodiscard]] constexpr bool WorksDetachedOnly(InputAction action) {
    return action == InputAction::NoclipUp || action == InputAction::NoclipDown ||
           action == InputAction::Screenshot;
}
[[nodiscard]] inline bool MayShareButton(InputAction a, InputAction b) {
    return MayShareKey(a, b) ||
           (WorksDetachedOnly(a) && !WorksDetachedOnly(b) && HasBodyMeaning(b)) ||
           (WorksDetachedOnly(b) && !WorksDetachedOnly(a) && HasBodyMeaning(a));
}

[[nodiscard]] constexpr bool PadCameraOnly(InputAction action) {
    return action == InputAction::ToggleFreeCamera || action == InputAction::Screenshot;
}

[[nodiscard]] inline bool MaySharePadButton(InputAction a, InputAction b) {
    const auto pair = [&](InputAction x, InputAction y) {
        return (a == x && b == y) || (a == y && b == x);
    };
    if (PadCameraOnly(a) || PadCameraOnly(b)) {
        return PadCameraOnly(a) != PadCameraOnly(b);
    }
    return MayShareButton(a, b) || pair(InputAction::Pack, InputAction::PutAway) ||
           pair(InputAction::NextTool, InputAction::NoclipUp) ||
           (Input::ToolMayReplace(a) && Input::ToolMayReplace(b) &&
            Input::ToolOf(a) != Input::ToolOf(b));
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
