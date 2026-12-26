#pragma once

#include "app/UiInputRouter.h"
#include "input/GamepadInput.h"

namespace Luminumbra::Client::Input {
// Gamepad actions obey exactly the ownership rules of keyboard gameplay input.
// The keyboard and mouse body capture (BodyCapture::OnGate, fed from RefreshInputOwnership)
// reads this same gate, so every device releases and quarantines on the same revision.
inline GamepadGate MakeGamepadGate(const App::UiInputRouter& router) {
    return {router.GameplayAllowed(),
            router.Revision(),
            router.NavigationOwner() == App::InputOwner::FreeCamera};
}
} // namespace Luminumbra::Client::Input
