#pragma once

#include "debug/DeveloperWidgetRegistry.h"
#include "input/KeyModes.h"

#include <concepts>

namespace Luminumbra::Client::App {

// Both sides of a rebind must reserve the same developer shortcut scopes.
[[nodiscard]] constexpr unsigned PlayerKeyScopes(unsigned key_modes) {
    unsigned scopes = 0u;
    if ((key_modes & KeyMode::Play) != 0u)
        scopes |= static_cast<unsigned>(Debug::Gameplay);
    if ((key_modes & KeyMode::Camera) != 0u)
        scopes |= static_cast<unsigned>(Debug::FreeCamera);
    return scopes;
}

template<typename ActionDef>
    requires requires(const ActionDef& def) {
        { def.key_modes } -> std::convertible_to<unsigned>;
    }
[[nodiscard]] constexpr unsigned PlayerKeyScopes(const ActionDef& def) {
    return PlayerKeyScopes(static_cast<unsigned>(def.key_modes));
}

} // namespace Luminumbra::Client::App
