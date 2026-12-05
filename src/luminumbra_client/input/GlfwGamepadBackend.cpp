#include "input/GlfwGamepadBackend.h"

#include <algorithm>

namespace Luminumbra::Client::Input {
namespace {
constexpr std::array<int, kGamepadPhysicalButtonCount> kGlfwButtons = {
    GLFW_GAMEPAD_BUTTON_A,
    GLFW_GAMEPAD_BUTTON_B,
    GLFW_GAMEPAD_BUTTON_X,
    GLFW_GAMEPAD_BUTTON_Y,
    GLFW_GAMEPAD_BUTTON_LEFT_BUMPER,
    GLFW_GAMEPAD_BUTTON_RIGHT_BUMPER,
    GLFW_GAMEPAD_BUTTON_BACK,
    GLFW_GAMEPAD_BUTTON_START,
    GLFW_GAMEPAD_BUTTON_GUIDE,
    GLFW_GAMEPAD_BUTTON_LEFT_THUMB,
    GLFW_GAMEPAD_BUTTON_RIGHT_THUMB,
    GLFW_GAMEPAD_BUTTON_DPAD_UP,
    GLFW_GAMEPAD_BUTTON_DPAD_RIGHT,
    GLFW_GAMEPAD_BUTTON_DPAD_DOWN,
    GLFW_GAMEPAD_BUTTON_DPAD_LEFT,
};

float TriggerFromGlfw(float value) {
    return std::clamp((value + 1.0f) * 0.5f, 0.0f, 1.0f);
}

bool ReadGamepad(int jid, GLFWgamepadstate& state) {
    return glfwJoystickPresent(jid) == GLFW_TRUE && glfwJoystickIsGamepad(jid) == GLFW_TRUE &&
           glfwGetGamepadState(jid, &state) == GLFW_TRUE;
}
} // namespace

GamepadRawState ConvertGlfwGamepadState(int device_id, const GLFWgamepadstate& state) {
    GamepadRawState raw;
    raw.connected = true;
    raw.device_id = device_id;
    for (std::size_t i = 0; i < kGlfwButtons.size(); ++i)
        raw.buttons.set(i, state.buttons[kGlfwButtons[i]] == GLFW_PRESS);
    const auto axis = [&](int glfw_axis) {
        return state.axes[glfw_axis];
    };
    raw.axes[static_cast<std::size_t>(GamepadAxis::LeftX)] = axis(GLFW_GAMEPAD_AXIS_LEFT_X);
    raw.axes[static_cast<std::size_t>(GamepadAxis::LeftY)] = -axis(GLFW_GAMEPAD_AXIS_LEFT_Y);
    raw.axes[static_cast<std::size_t>(GamepadAxis::RightX)] = axis(GLFW_GAMEPAD_AXIS_RIGHT_X);
    raw.axes[static_cast<std::size_t>(GamepadAxis::RightY)] = -axis(GLFW_GAMEPAD_AXIS_RIGHT_Y);
    raw.axes[static_cast<std::size_t>(GamepadAxis::LeftTrigger)] =
        TriggerFromGlfw(axis(GLFW_GAMEPAD_AXIS_LEFT_TRIGGER));
    raw.axes[static_cast<std::size_t>(GamepadAxis::RightTrigger)] =
        TriggerFromGlfw(axis(GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER));
    return raw;
}

const char* GlfwGamepadBackend::Name() const {
    return "glfw";
}

GamepadRawState GlfwGamepadBackend::Poll() {
    GLFWgamepadstate state{};
    if (m_device >= 0 && !ReadGamepad(m_device, state))
        m_device = -1;
    if (m_device < 0) {
        for (int jid = GLFW_JOYSTICK_1; jid <= GLFW_JOYSTICK_LAST; ++jid) {
            if (ReadGamepad(jid, state)) {
                m_device = jid;
                break;
            }
        }
    }
    if (m_device < 0)
        return {};
    return ConvertGlfwGamepadState(m_device, state);
}

} // namespace Luminumbra::Client::Input
