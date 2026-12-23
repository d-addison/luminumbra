#pragma once

#include "app/UiInputRouter.h"
#include "input/GamepadInput.h"

namespace Luminumbra::Client::Input {
// Gamepad actions obey exactly the ownership rules of keyboard gameplay input.
// `dismissible_screen_open` lets the pad close the gameplay screen that owns input (the
// Codex) with a fresh press; nothing else passes while the router blocks gameplay.
// The keyboard and mouse body capture (BodyCapture::OnGate, fed from RefreshInputOwnership)
// reads this same gate, so every device releases and quarantines on the same revision.
inline GamepadGate MakeGamepadGate(const App::UiInputRouter& router,
                                   bool dismissible_screen_open = false) {
    return {router.GameplayAllowed(),
            router.Revision(),
            dismissible_screen_open && router.LegacyScreenFocused()};
}
} // namespace Luminumbra::Client::Input
