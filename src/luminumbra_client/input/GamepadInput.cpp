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

PadTool NextTool(PadTool tool) {
    return tool == PadTool::Hands   ? PadTool::Seeds
           : tool == PadTool::Seeds ? PadTool::Spade
                                    : PadTool::Hands;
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
    m_modifiers.fill(kUnbound);
}

GamepadBindings GamepadBindings::Defaults() {
    GamepadBindings bindings;
    bindings.Bind(InputAction::Jump, GamepadButton::A);
    bindings.Bind(InputAction::Crouch, GamepadButton::B);
    bindings.Bind(InputAction::Sprint, GamepadButton::LeftStick);
    bindings.Bind(InputAction::NoclipUp, GamepadButton::RightBumper);
    bindings.Bind(InputAction::NoclipDown, GamepadButton::LeftBumper);
    bindings.Bind(InputAction::Pause, GamepadButton::Start);
    bindings.Bind(InputAction::ToggleFreeCamera, GamepadButton::B);
    bindings.Bind(InputAction::Screenshot, GamepadButton::A);
    // Body controls. Plain buttons first, then chords on the left bumper (which keeps its
    // plain NoclipDown binding while no chord is engaged).
    bindings.Bind(InputAction::Use, GamepadButton::RightTrigger);
    bindings.Bind(InputAction::Aim, GamepadButton::LeftTrigger);
    bindings.Bind(InputAction::Reload, GamepadButton::X);
    bindings.Bind(InputAction::Grab, GamepadButton::Y);
    bindings.Bind(InputAction::Melee, GamepadButton::RightStick);
    bindings.Bind(InputAction::PaceDown, GamepadButton::DpadLeft);
    bindings.Bind(InputAction::PaceUp, GamepadButton::DpadRight);
    bindings.Bind(InputAction::Interact, GamepadButton::DpadDown);
    bindings.Bind(InputAction::Pack, GamepadButton::Back);
    bindings.Bind(InputAction::PutAway, GamepadButton::Back); // held, see ApplyHold
    bindings.Bind(InputAction::InteractOther, GamepadButton::DpadUp);
    bindings.Bind(InputAction::NextTool, GamepadButton::RightBumper);
    bindings.Bind(InputAction::FarmPlant, GamepadButton::RightTrigger);
    bindings.Bind(InputAction::FarmCycleSpecies, GamepadButton::LeftTrigger);
    bindings.Bind(InputAction::TerrainDig, GamepadButton::RightTrigger);
    bindings.Bind(InputAction::TerrainFill, GamepadButton::LeftTrigger);
    constexpr GamepadButton kChord = GamepadButton::LeftBumper;
    bindings.Bind(InputAction::LeanLeft, GamepadButton::LeftTrigger, kChord);
    bindings.Bind(InputAction::LeanRight, GamepadButton::RightTrigger, kChord);
    bindings.Bind(InputAction::Traverse, GamepadButton::A, kChord);
    bindings.Bind(InputAction::Dismount, GamepadButton::B, kChord);
    bindings.Bind(InputAction::Throw, GamepadButton::X, kChord);
    bindings.Bind(InputAction::Mount, GamepadButton::Y, kChord);
    bindings.Bind(InputAction::FreeLook, GamepadButton::RightStick, kChord);
    bindings.Bind(InputAction::Guard, GamepadButton::RightBumper, kChord);
    bindings.Bind(InputAction::Cancel, GamepadButton::Back, kChord);
    bindings.Bind(InputAction::StanceTrimUp, GamepadButton::DpadUp, kChord);
    bindings.Bind(InputAction::StanceTrimDown, GamepadButton::DpadDown, kChord);
    bindings.Bind(InputAction::BankLeft, GamepadButton::DpadLeft, kChord);
    bindings.Bind(InputAction::BankRight, GamepadButton::DpadRight, kChord);
    bindings.Bind(InputAction::FarmWater, GamepadButton::DpadLeft, GamepadButton::RightBumper);
    bindings.Bind(InputAction::FarmFertilize, GamepadButton::DpadRight, GamepadButton::RightBumper);
    return bindings;
}

void GamepadBindings::Bind(InputAction action, GamepadButton button) {
    if (Index(action) < kInputActionCount && Index(button) < kGamepadButtonCount) {
        m_buttons[Index(action)] = static_cast<std::uint8_t>(button);
        m_modifiers[Index(action)] = kUnbound;
    }
}

void GamepadBindings::Bind(InputAction action, GamepadButton button, GamepadButton modifier) {
    if (Index(action) >= kInputActionCount || Index(button) >= kGamepadButtonCount ||
        Index(modifier) >= kGamepadButtonCount)
        return;
    m_buttons[Index(action)] = static_cast<std::uint8_t>(button);
    m_modifiers[Index(action)] =
        modifier == button ? kUnbound : static_cast<std::uint8_t>(modifier);
}

void GamepadBindings::Unbind(InputAction action) {
    if (Index(action) < kInputActionCount) {
        m_buttons[Index(action)] = kUnbound;
        m_modifiers[Index(action)] = kUnbound;
    }
}

std::optional<GamepadButton> GamepadBindings::Modifier(InputAction action) const {
    if (Index(action) >= kInputActionCount || m_buttons[Index(action)] == kUnbound ||
        m_modifiers[Index(action)] == kUnbound)
        return std::nullopt;
    return static_cast<GamepadButton>(m_modifiers[Index(action)]);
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

void GamepadInput::SetModeContext(const PadModeContext& context) {
    // Free the triggers on entering water if ascent will take the cycle button.
    // A separate binding (including a keyboard or mouse press) can still change tools.
    if (context.swimming && !m_context.swimming && m_tool != PadTool::Hands &&
        m_bindings.Same(InputAction::NextTool, InputAction::NoclipUp)) {
        ChangeTool(PadTool::Hands, m_navigationHeld);
    }
    m_context = context;
}

bool GamepadInput::NavigationPressed(InputAction action) const {
    const auto button = m_bindings.Get(action);
    const auto modifier = m_bindings.Modifier(action);
    return button.has_value() && m_navigationPressed.test(Index(*button)) &&
           (!modifier || (m_navigationHeld.test(Index(*modifier)) &&
                          !m_navigationBlocked.test(Index(*modifier))));
}

GamepadFrame GamepadInput::Poll(const GamepadGate& gate) {
    GamepadFrame frame;
    m_camera = {};
    m_navigationPressed.reset();
    m_menuPressed = false;
    const GamepadRawState raw = m_backend.Poll();
    const bool connected = raw.connected && raw.device_id >= 0;
    const bool swapped = m_connected && connected && raw.device_id != m_device;
    const bool revision_changed = m_haveRevision && gate.revision != m_seenRevision;
    m_seenRevision = gate.revision;
    m_haveRevision = true;

    if (m_connected && (!connected || swapped)) {
        frame.disconnected_event = true;
        m_navigationHeld.reset();
        m_quarantined.reset();
        m_triggerDown.reset();
        ResetTool();
        m_navigationBlocked.reset();
        m_consumed.reset();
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

    // A held button cannot become a new owner's modifier, even on a device swap.
    if (fresh || revision_changed) {
        m_navigationBlocked |= (fresh ? down : m_navigationHeld);
    }
    m_navigationBlocked &= down;
    const auto previous = m_navigationHeld;
    m_navigationPressed = down & ~previous & ~m_navigationBlocked;
    m_navigationHeld = down;
    m_menuPressed = NavigationPressed(InputAction::Pause);
    if (gate.gameplay_allowed) {
        m_navigationPressed.reset();
    }

    const bool interrupted = fresh || revision_changed || !gate.gameplay_allowed || m_menuPressed;
    if (interrupted) {
        m_quarantined = down;
        m_nextTap.reset();
        m_holdSince.reset();
    }
    const bool block_sticks =
        fresh || revision_changed || (!gate.gameplay_allowed && !gate.free_camera);
    if (block_sticks) {
        m_consumed.reset();
        m_activeChords.reset();
        m_previousPressure.reset();
    }
    m_leftStickQuarantined = !Centered(left) && (block_sticks || m_leftStickQuarantined);
    m_rightStickQuarantined = !Centered(right) && (block_sticks || m_rightStickQuarantined);
    if (!gate.gameplay_allowed || m_menuPressed) {
        if (gate.free_camera) {
            GamepadFrame motion;
            ResolveButtons(motion, down & ~m_navigationBlocked, m_navigationPressed, true);
            m_camera.up = motion.held.test(Index(InputAction::NoclipUp));
            m_camera.down = motion.held.test(Index(InputAction::NoclipDown));
            m_camera.fast = motion.held.test(Index(InputAction::Sprint));
            if (!m_leftStickQuarantined) {
                m_camera.move = left;
            }
            if (!m_rightStickQuarantined) {
                m_camera.look = right;
            }
        }
        return frame;
    }

    // A bumper may start a chord on a later poll. Commit only an unused release,
    // before resolving buttons that might already be down in the new tool.
    const bool ascent = (m_context.noclip || m_context.swimming) &&
                        m_bindings.Same(InputAction::NextTool, InputAction::NoclipUp);
    if (ascent || m_nextTap != m_bindings.Get(InputAction::NextTool)) {
        m_nextTap.reset();
    }
    const bool cycle = m_nextTap && !down.test(Index(*m_nextTap));
    if (cycle) {
        ChangeTool(NextTool(m_tool), previous);
    }
    m_quarantined &= down;
    const GamepadButtonSet effective = down & ~m_quarantined;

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

    ResolveButtons(frame, effective, effective & ~previous, false);
    constexpr auto kNext = Index(InputAction::NextTool);
    if (!ascent && frame.pressed.test(kNext)) {
        m_nextTap = m_bindings.Get(InputAction::NextTool);
    } else if (m_nextTap && !m_bindings.Modifier(InputAction::NextTool) &&
               m_consumed.test(Index(*m_nextTap))) {
        // Releasing a chord's modifier first still completes a rebound tool tap.
        // Using the tap button for another chord consumes it.
        m_nextTap.reset();
    }
    frame.pressed.set(kNext, cycle);
    frame.held.set(kNext, cycle);
    ApplyTool(frame);
    ApplyHold(frame, down, interrupted);
    return frame;
}

void GamepadInput::ResolveButtons(GamepadFrame& frame,
                                  const GamepadButtonSet& down,
                                  const GamepadButtonSet& pressed,
                                  bool camera) {
    const auto in_scope = [&](InputAction action) {
        if (camera) {
            return CameraOnly(action) || CameraMotion(action);
        }
        return !CameraOnly(action) && action != InputAction::Pause &&
               (action != InputAction::NoclipUp || m_context.noclip || m_context.swimming);
    };

    // A partial trigger squeeze can already lean before it counts as a digital press.
    auto pressure = down;
    pressure.set(Index(GamepadButton::LeftTrigger), frame.left_trigger > 0.0f);
    pressure.set(Index(GamepadButton::RightTrigger), frame.right_trigger > 0.0f);
    GamepadActionSet active;
    m_consumed &= down;
    for (const auto& def : kInputActionDefs) {
        const auto action = def.action;
        const auto button = m_bindings.Get(action);
        const auto modifier = m_bindings.Modifier(action);
        if (!in_scope(action) || !button || !modifier || !down.test(Index(*modifier))) {
            continue;
        }
        const auto bit = Index(*button);
        const bool lean = action == InputAction::LeanLeft || action == InputAction::LeanRight;
        if (!(lean ? pressure : down).test(bit)) {
            continue;
        }
        // A late modifier cancels the plain action but cannot start a chord. Neither
        // plain action can resume just because the other half of the chord came up.
        m_consumed.set(bit);
        m_consumed.set(Index(*modifier));
        const bool fresh = lean ? !m_previousPressure.test(bit) : pressed.test(bit);
        active.set(Index(action), fresh || m_activeChords.test(Index(action)));
    }
    m_previousPressure = pressure;
    m_activeChords = active;

    for (const auto& def : kInputActionDefs) {
        const auto action = def.action;
        const auto button = m_bindings.Get(action);
        if (!in_scope(action) || !button) {
            continue;
        }
        const auto bit = Index(*button);
        const auto index = Index(action);
        const bool owns = m_bindings.Modifier(action) ? active.test(index) : !m_consumed.test(bit);
        if (!owns) {
            continue;
        }
        frame.held.set(index, down.test(bit));
        frame.pressed.set(index, pressed.test(bit));
        if (action == InputAction::LeanLeft || action == InputAction::LeanRight) {
            const float amount = *button == GamepadButton::LeftTrigger    ? frame.left_trigger
                                 : *button == GamepadButton::RightTrigger ? frame.right_trigger
                                 : down.test(bit)                         ? 1.0f
                                                                          : 0.0f;
            frame.lean += action == InputAction::LeanRight ? amount : -amount;
        }
    }
}

void GamepadInput::CycleTool() {
    ChangeTool(NextTool(m_tool), m_navigationHeld);
}

void GamepadInput::ChangeTool(PadTool tool, const GamepadButtonSet& already_down) {
    m_nextTap.reset();
    m_tool = tool;
    // A button already down does nothing in the new tool until it is let go.
    for (std::size_t i = 0; i < kInputActionCount; ++i) {
        const auto action = static_cast<InputAction>(i);
        const auto button = m_bindings.Get(action);
        if (button && ToolOf(action) != PadTool::Hands && already_down.test(Index(*button))) {
            m_quarantined.set(Index(*button));
            if (button == m_bindings.Get(InputAction::Pack)) {
                m_holdSince.reset();
            }
        }
    }
}

// Where the pack and put away share a button, a tap opens the pack and a hold puts away.
// The tap acts when the button comes up, and only while a hold is possible.
void GamepadInput::ApplyHold(GamepadFrame& frame, const GamepadButtonSet& down, bool interrupted) {
    constexpr auto kPack = static_cast<std::size_t>(InputAction::Pack);
    constexpr auto kPutAway = static_cast<std::size_t>(InputAction::PutAway);
    const auto button = m_bindings.Get(InputAction::Pack);
    if (!button || !m_bindings.Same(InputAction::Pack, InputAction::PutAway)) {
        m_holdSince.reset();
        return;
    }
    const bool pressed = frame.pressed.test(kPack);
    frame.pressed.reset(kPutAway);
    frame.held.reset(kPutAway);
    const bool still_down = down.test(Index(*button));
    if (interrupted || (still_down && !frame.held.test(kPack))) {
        m_holdSince.reset();
        return;
    }
    if (pressed && m_context.put_away_possible) {
        m_holdSince = m_context.seconds;
    }
    if (!m_holdSince) {
        return;
    }
    frame.pressed.reset(kPack);
    frame.held.reset(kPack);
    const bool held_long_enough = m_context.seconds - *m_holdSince >= kPadHoldSeconds;
    if (held_long_enough || !still_down) {
        const auto action = held_long_enough ? kPutAway : kPack;
        frame.pressed.set(action);
        frame.held.set(action);
        if (still_down) {
            m_quarantined.set(Index(*button));
        }
        m_holdSince.reset();
    }
}

// An action of a tool that shares its button with something else works only while that tool
// is out, and then it alone has the button. One with a button to itself always works.
void GamepadInput::ApplyTool(GamepadFrame& frame) {
    GamepadActionSet off;
    for (std::size_t i = 0; i < kInputActionCount; ++i) {
        const auto action = static_cast<InputAction>(i);
        const auto button = m_bindings.Get(action);
        if (ToolOf(action) == PadTool::Hands || !button) {
            continue;
        }
        GamepadActionSet others;
        bool compatible = true;
        for (std::size_t j = 0; j < kInputActionCount; ++j) {
            const auto other = static_cast<InputAction>(j);
            if (!CameraOnly(other) && ToolOf(other) != ToolOf(action) &&
                m_bindings.Same(action, other)) {
                others.set(j);
                compatible = compatible && ToolMayReplace(other);
            }
        }
        if (others.none()) {
            continue;
        }
        if (!compatible || ToolOf(action) != m_tool) {
            off.set(i);
            continue;
        }
        off |= others;
        if (*button == GamepadButton::LeftTrigger) {
            frame.left_trigger = 0.0f;
        } else if (*button == GamepadButton::RightTrigger) {
            frame.right_trigger = 0.0f;
        }
    }
    frame.held &= ~off;
    frame.pressed &= ~off;
}

} // namespace Luminumbra::Client::Input
