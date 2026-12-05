#include "input/GamepadInput.h"

#include <algorithm>
#include <cmath>

namespace Luminumbra::Client::Input {
namespace {
constexpr std::size_t Index(GamepadButton button) {
    return static_cast<std::size_t>(button);
}
constexpr std::size_t Index(GamepadAxis axis) {
    return static_cast<std::size_t>(axis);
}
constexpr std::size_t Index(InputAction action) {
    return static_cast<std::size_t>(action);
}

float Sanitize(float value) {
    return std::isfinite(value) ? std::clamp(value, -1.0f, 1.0f) : 0.0f;
}

bool Centered(const StickValue& stick) {
    return stick.x == 0.0f && stick.y == 0.0f;
}
} // namespace

StickValue ApplyRadialDeadzone(float x, float y, float deadzone) {
    x = Sanitize(x);
    y = Sanitize(y);
    deadzone = std::clamp(std::isfinite(deadzone) ? deadzone : 0.0f, 0.0f, 0.95f);
    const float magnitude = std::sqrt(x * x + y * y);
    if (magnitude <= deadzone || magnitude <= 0.0f)
        return {};
    const float scaled = (std::min(magnitude, 1.0f) - deadzone) / (1.0f - deadzone);
    return {x / magnitude * scaled, y / magnitude * scaled};
}

float ApplyTriggerDeadzone(float value, float deadzone) {
    value = std::isfinite(value) ? std::clamp(value, 0.0f, 1.0f) : 0.0f;
    deadzone = std::clamp(std::isfinite(deadzone) ? deadzone : 0.0f, 0.0f, 0.95f);
    if (value <= deadzone)
        return 0.0f;
    return (value - deadzone) / (1.0f - deadzone);
}

GamepadBindings::GamepadBindings() {
    m_buttons.fill(kUnbound);
}

GamepadBindings GamepadBindings::Defaults() {
    GamepadBindings bindings;
    bindings.Bind(InputAction::Jump, GamepadButton::A);
    bindings.Bind(InputAction::Crouch, GamepadButton::B);
    bindings.Bind(InputAction::Sprint, GamepadButton::LeftStick);
    bindings.Bind(InputAction::NoclipUp, GamepadButton::RightBumper);
    bindings.Bind(InputAction::NoclipDown, GamepadButton::LeftBumper);
    bindings.Bind(InputAction::ToggleNoclip, GamepadButton::Back);
    bindings.Bind(InputAction::TogglePhotoMode, GamepadButton::DpadUp);
    bindings.Bind(InputAction::Shutter, GamepadButton::RightTrigger);
    bindings.Bind(InputAction::ToggleCodex, GamepadButton::DpadDown);
    return bindings;
}

void GamepadBindings::Bind(InputAction action, GamepadButton button) {
    if (Index(action) < kInputActionCount && Index(button) < kGamepadButtonCount)
        m_buttons[Index(action)] = static_cast<std::uint8_t>(button);
}

void GamepadBindings::Unbind(InputAction action) {
    if (Index(action) < kInputActionCount)
        m_buttons[Index(action)] = kUnbound;
}

std::optional<GamepadButton> GamepadBindings::Get(InputAction action) const {
    if (Index(action) >= kInputActionCount || m_buttons[Index(action)] == kUnbound)
        return std::nullopt;
    return static_cast<GamepadButton>(m_buttons[Index(action)]);
}

GamepadInput::GamepadInput(IGamepadBackend& backend, GamepadConfig config, GamepadBindings bindings)
    : m_backend(backend)
    , m_config(config)
    , m_bindings(bindings) {}

GamepadButtonSet GamepadInput::DismissButtons() const {
    GamepadButtonSet buttons;
    buttons.set(Index(GamepadButton::B));
    if (const auto toggle = m_bindings.Get(InputAction::ToggleCodex))
        buttons.set(Index(*toggle));
    return buttons;
}

GamepadFrame GamepadInput::Poll(const GamepadGate& gate) {
    GamepadFrame frame;
    const GamepadRawState raw = m_backend.Poll();
    const bool connected = raw.connected && raw.device_id >= 0;
    const bool swapped = m_connected && connected && raw.device_id != m_device;
    const bool revision_changed = m_haveRevision && gate.revision != m_seenRevision;
    m_seenRevision = gate.revision;
    m_haveRevision = true;

    if (m_connected && (!connected || swapped)) {
        frame.disconnected_event = true;
        m_previous.reset();
        m_dismissHeld.reset();
        m_quarantined.reset();
        m_triggerDown.reset();
        m_leftStickQuarantined = false;
        m_rightStickQuarantined = false;
    }
    const bool fresh = connected && (!m_connected || swapped);
    frame.connected_event = fresh;
    m_connected = connected;
    m_device = connected ? raw.device_id : -1;
    if (!connected)
        return frame;
    frame.connected = true;

    const StickValue left = ApplyRadialDeadzone(raw.axes[Index(GamepadAxis::LeftX)],
                                                raw.axes[Index(GamepadAxis::LeftY)],
                                                m_config.stick_deadzone);
    const StickValue right = ApplyRadialDeadzone(raw.axes[Index(GamepadAxis::RightX)],
                                                 raw.axes[Index(GamepadAxis::RightY)],
                                                 m_config.stick_deadzone);
    const std::array<float, 2> triggers = {
        ApplyTriggerDeadzone(raw.axes[Index(GamepadAxis::LeftTrigger)], m_config.trigger_deadzone),
        ApplyTriggerDeadzone(raw.axes[Index(GamepadAxis::RightTrigger)],
                             m_config.trigger_deadzone)};

    GamepadButtonSet down = raw.buttons;
    for (std::size_t i = kGamepadPhysicalButtonCount; i < kGamepadButtonCount; ++i)
        down.reset(i);
    const std::array<GamepadButton, 2> trigger_buttons = {GamepadButton::LeftTrigger,
                                                          GamepadButton::RightTrigger};
    for (std::size_t i = 0; i < trigger_buttons.size(); ++i) {
        const std::size_t bit = Index(trigger_buttons[i]);
        const bool now = m_triggerDown.test(bit) ? triggers[i] > m_config.trigger_release
                                                 : triggers[i] >= m_config.trigger_press;
        m_triggerDown.set(bit, now);
        down.set(bit, now);
    }

    // Dismissal is the one thing a blocked gate still lets through, and only as a fresh press:
    // buttons already held when the screen opened (or the pad appeared) never count.
    const GamepadButtonSet dismiss_edges = down & DismissButtons() & ~m_dismissHeld;
    m_dismissHeld = down;
    if (!fresh && gate.dismissible_screen_open && !gate.gameplay_allowed && dismiss_edges.any())
        frame.dismiss_screen = true;

    // A fresh device starts with everything it already holds quarantined, and so does any
    // ownership change (or capture) since the previous poll.
    if (fresh || revision_changed || !gate.gameplay_allowed) {
        m_quarantined |= down;
        m_leftStickQuarantined = m_leftStickQuarantined || !Centered(left);
        m_rightStickQuarantined = m_rightStickQuarantined || !Centered(right);
    }
    if (!gate.gameplay_allowed) {
        m_previous.reset();
        return frame;
    }

    m_quarantined &= down;
    if (Centered(left))
        m_leftStickQuarantined = false;
    if (Centered(right))
        m_rightStickQuarantined = false;

    const GamepadButtonSet effective = down & ~m_quarantined;
    const GamepadButtonSet newly_down = effective & ~m_previous;
    m_previous = effective;

    if (!m_leftStickQuarantined) {
        frame.move_x = left.x;
        frame.move_y = left.y;
    }
    if (!m_rightStickQuarantined) {
        frame.look_x = right.x;
        frame.look_y = right.y;
    }
    if (!m_quarantined.test(Index(GamepadButton::LeftTrigger)))
        frame.left_trigger = triggers[0];
    if (!m_quarantined.test(Index(GamepadButton::RightTrigger)))
        frame.right_trigger = triggers[1];

    for (std::size_t i = 0; i < kInputActionCount; ++i) {
        const auto button = m_bindings.Get(static_cast<InputAction>(i));
        if (!button)
            continue;
        frame.held.set(i, effective.test(Index(*button)));
        frame.pressed.set(i, newly_down.test(Index(*button)));
    }
    return frame;
}

} // namespace Luminumbra::Client::Input
