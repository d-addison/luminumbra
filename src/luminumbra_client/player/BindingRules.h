#pragma once

// Which actions the settings screen offers, and which of them may share a key.

#include "InputActions.h"

#include <string>

namespace Luminumbra::Client {

// The body actions have no connected controller, and noclip is a developer console command.
[[nodiscard]] constexpr bool ListedInSettings(InputAction action) {
    return action < InputAction::LeanLeft && action != InputAction::ToggleNoclip;
}

[[nodiscard]] constexpr bool MayShareKey(InputAction a, InputAction b) {
    const auto pair = [a, b](InputAction x, InputAction y) {
        return (a == x && b == y) || (a == y && b == x);
    };
    // Ascent and descent apply only in noclip, jump and crouch only while walking. Weather
    // cycling (photo mode) and terrain fill have always shipped together on T.
    return pair(InputAction::Jump, InputAction::NoclipUp) ||
           pair(InputAction::Jump, InputAction::NoclipDown) ||
           pair(InputAction::Crouch, InputAction::NoclipUp) ||
           pair(InputAction::Crouch, InputAction::NoclipDown) ||
           pair(InputAction::PhotoWeatherCycle, InputAction::TerrainFill);
}

// "FarmCycleSpecies" -> "farm cycle species".
[[nodiscard]] inline std::string ActionLabel(InputAction action) {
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
    if (!ListedInSettings(action))
        return nullptr;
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
