#pragma once

#include "app/UiInputRouter.h"
#include "debug/DeveloperConsole.h"
#include "player/InputActions.h"

namespace Luminumbra::Client::App {
// Both sides of a rebind must reserve the same developer shortcut scopes.
[[nodiscard]] constexpr unsigned PlayerKeyScopes(const InputActionDef& def) {
    return ((def.key_modes & KeyMode::Play) ? Debug::Gameplay : 0u) |
           ((def.key_modes & KeyMode::Camera) ? Debug::FreeCamera : 0u);
}

// Dispatch resolved developer shortcuts after UI ownership is refreshed. The caller
// handles capture, toggle and escape routes, then refreshes ownership after dispatch.
inline KeyRoute DispatchDeveloperKey(Debug::DeveloperConsole* console,
                                     UiInputRouter* router,
                                     int key,
                                     int action,
                                     int mods,
                                     unsigned scope,
                                     bool window_shortcut = false) {
    const Debug::KeyChord chord{key, mods & 15};
    const auto shortcut = console ? console->Bindings().Match(chord, action, scope) : std::nullopt;
    const bool toggle = console && console->Bindings().Get("console.toggle") == chord;
    const auto route = router
                           ? router->Key(key, action, toggle, shortcut.has_value(), window_shortcut)
                           : KeyRoute::Gameplay;
    if (route == KeyRoute::DeveloperShortcut && shortcut && console)
        console->InvokeAction(*shortcut);
    return route;
}
} // namespace Luminumbra::Client::App
