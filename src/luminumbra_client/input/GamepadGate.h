#pragma once

#include "app/UiInputRouter.h"
#include "input/GamepadInput.h"

namespace Luminumbra::Client::Input {
// Gamepad actions obey exactly the ownership rules of keyboard gameplay input.
inline GamepadGate MakeGamepadGate(const App::UiInputRouter& router) {
    return {router.GameplayAllowed(), router.Revision()};
}
} // namespace Luminumbra::Client::Input
