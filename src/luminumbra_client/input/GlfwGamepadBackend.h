#pragma once

// GLFW gamepad backend: glfwGetGamepadState with GLFW's built-in SDL mapping database.
// This is the cross-platform baseline. A Windows GameInput backend would implement
// IGamepadBackend alongside this one and be selected at startup behind a CMake option;
// it is intentionally not part of this change.

#define GLFW_INCLUDE_NONE
#include "input/GamepadInput.h"

#include <GLFW/glfw3.h>

namespace Luminumbra::Client::Input {

// Converts GLFW's axis conventions (stick +Y down, triggers -1 at rest) to the
// IGamepadBackend contract. Exposed so the mapping is testable without a controller.
GamepadRawState ConvertGlfwGamepadState(int device_id, const GLFWgamepadstate& state);

class GlfwGamepadBackend final : public IGamepadBackend {
public:
    const char* Name() const override;
    // Keeps the current device while it stays a connected gamepad; otherwise adopts the
    // lowest-numbered connected gamepad. Requires glfwInit.
    GamepadRawState Poll() override;

private:
    int m_device = -1;
};

} // namespace Luminumbra::Client::Input
