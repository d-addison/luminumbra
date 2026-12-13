#pragma once

#include "app/UiInputRouter.h"
#include "input/GamepadInput.h"

namespace Luminumbra::Client::Input {
// Gamepad actions obey exactly the ownership rules of keyboard gameplay input.
// `dismissible_screen_open` lets the pad close the gameplay screen that owns input (the
// Codex) with a fresh press; nothing else passes while the router blocks gameplay.
inline GamepadGate MakeGamepadGate(const App::UiInputRouter& router,
                                   bool dismissible_screen_open = false) {
    return {router.GameplayAllowed(), router.Revision(), dismissible_screen_open};
}
} // namespace Luminumbra::Client::Input
