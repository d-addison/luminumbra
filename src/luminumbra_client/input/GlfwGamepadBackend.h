#pragma once

// GLFW gamepad backend: glfwGetGamepadState with GLFW's built-in SDL mapping database.
// This is the cross-platform baseline. A Windows GameInput backend would implement
// IGamepadBackend alongside this one and be selected at startup behind a CMake option;
// it is intentionally not part of this change.

#define GLFW_INCLUDE_NONE
#include "input/GamepadInput.h"

#include <GLFW/glfw3.h>

#include <functional>

namespace Luminumbra::Client::Input {

// Converts GLFW's axis conventions (stick +Y down, triggers -1 at rest) to the
// IGamepadBackend contract. Exposed so the mapping is testable without a controller.
GamepadRawState ConvertGlfwGamepadState(int device_id, const GLFWgamepadstate& state);

// Records a GLFW joystick connect or disconnect for a slot (GLFW_CONNECTED or
// GLFW_DISCONNECTED). The backend's GLFW joystick callback calls it from glfwPollEvents;
// it is public so the slot-reuse path is testable without hardware.
void NoteGlfwJoystickEvent(int jid, int event);

// Reads one gamepad slot. The default reads GLFW; tests inject a scripted reader.
using GlfwGamepadReader = std::function<bool(int jid, GLFWgamepadstate& state)>;

class GlfwGamepadBackend final : public IGamepadBackend {
public:
    GlfwGamepadBackend() = default;
    // With a reader the backend never touches GLFW (no glfwInit, no joystick callback).
    explicit GlfwGamepadBackend(GlfwGamepadReader reader);
    const char* Name() const override;
    // Keeps the current device while it stays the same connection of a connected gamepad;
    // otherwise adopts the lowest-numbered connected gamepad. A slot that was vacated and
    // re-assigned between two polls counts as a new connection, so the reported device_id
    // is a per-connection serial, not the GLFW slot number. Requires glfwInit.
    GamepadRawState Poll() override;

private:
    GlfwGamepadReader m_reader;
    bool m_callbackInstalled = false;
    int m_device = -1;
    std::uint32_t m_deviceGeneration = 0;
    int m_connectionSerial = 0;
};

} // namespace Luminumbra::Client::Input
