#include "input/GlfwGamepadBackend.h"

#if defined(_WIN32) && defined(LUMINUMBRA_ENABLE_GAMEINPUT)
#include "input/GameInputGamepadBackend.h"
#endif

#include <algorithm>
#include <atomic>
#include <utility>

namespace Luminumbra::Client::Input {
namespace {
// Bumped on every connect or disconnect of a GLFW joystick slot. GLFW reuses the lowest free
// slot, so a pad unplugged and another plugged in between two polls still looks "present" in
// the same slot; the generation is what tells the two connections apart.
// Function-local statics, not namespace-scope mutable globals (clang-tidy
// cppcoreguidelines-avoid-non-const-global-variables); GLFW's C callback still needs shared state.
std::array<std::atomic<std::uint32_t>, GLFW_JOYSTICK_LAST + 1>& SlotGenerations() {
    static std::array<std::atomic<std::uint32_t>, GLFW_JOYSTICK_LAST + 1> generations{};
    return generations;
}

std::uint32_t SlotGeneration(int jid) {
    return SlotGenerations()[static_cast<std::size_t>(jid)].load(std::memory_order_relaxed);
}

GLFWjoystickfun& PreviousJoystickCallback() {
    static GLFWjoystickfun previous = nullptr;
    return previous;
}

void OnGlfwJoystick(int jid, int event) {
    NoteGlfwJoystickEvent(jid, event);
    if (const GLFWjoystickfun previous = PreviousJoystickCallback())
        previous(jid, event);
}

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

SelectedGamepadBackend CreateGamepadBackend() {
    SelectedGamepadBackend selected;
#if defined(_WIN32) && defined(LUMINUMBRA_ENABLE_GAMEINPUT)
    selected.backend = TryCreateGameInputGamepadBackend(selected.fallback_reason);
#endif
    if (!selected.backend)
        selected.backend = std::make_unique<GlfwGamepadBackend>();
    return selected;
}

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

void NoteGlfwJoystickEvent(int jid, int event) {
    if (jid < GLFW_JOYSTICK_1 || jid > GLFW_JOYSTICK_LAST)
        return;
    if (event == GLFW_CONNECTED || event == GLFW_DISCONNECTED)
        SlotGenerations()[static_cast<std::size_t>(jid)].fetch_add(1, std::memory_order_relaxed);
}

GlfwGamepadBackend::GlfwGamepadBackend(GlfwGamepadReader reader)
    : m_reader(std::move(reader)) {}

const char* GlfwGamepadBackend::Name() const {
    return "glfw";
}

GamepadRawState GlfwGamepadBackend::Poll() {
    if (!m_reader && !m_callbackInstalled) {
        // Chained, so a host that registers its own joystick callback first keeps receiving it.
        // A second backend instance must not chain the hook to itself (endless recursion).
        const GLFWjoystickfun previous = glfwSetJoystickCallback(OnGlfwJoystick);
        if (previous != OnGlfwJoystick)
            PreviousJoystickCallback() = previous;
        m_callbackInstalled = true;
    }
    const auto read = [&](int jid, GLFWgamepadstate& out) {
        return m_reader ? m_reader(jid, out) : ReadGamepad(jid, out);
    };
    GLFWgamepadstate state{};
    // The pad we hold ends with its slot's connection: unplugged, or replaced in the same
    // slot between polls (the generation moved on even though the slot is present again).
    if (m_device >= 0 && (SlotGeneration(m_device) != m_deviceGeneration || !read(m_device, state)))
        m_device = -1;
    if (m_device < 0) {
        for (int jid = GLFW_JOYSTICK_1; jid <= GLFW_JOYSTICK_LAST; ++jid) {
            if (read(jid, state)) {
                m_device = jid;
                m_deviceGeneration = SlotGeneration(jid);
                m_connectionSerial = (m_connectionSerial + 1) & 0x7fffffff;
                break;
            }
        }
    }
    if (m_device < 0)
        return {};
    return ConvertGlfwGamepadState(m_connectionSerial, state);
}

} // namespace Luminumbra::Client::Input
