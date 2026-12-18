#pragma once

// Backend-neutral gamepad seam.
//
// GLFW is the default. Windows builds with LUMINUMBRA_ENABLE_GAMEINPUT try GameInput
// first and fall back to GLFW on startup failure. The MIT loader uses a separately
// installed runtime (see docs/dependency-source.md).
//
// IGamepadBackend reports one raw device snapshot per poll. GamepadInput turns that
// into a GamepadFrame with dead-zoned analog sticks and triggers, plus the held and
// newly pressed InputActions resolved through rebindable button bindings.
//
// Ownership: the host passes the same gameplay gate the keyboard obeys (UiInputRouter).
// While gameplay input is not allowed the frame is empty, and anything held through the
// closed window stays quarantined until it is released. A one-shot action therefore never
// replays when a capturing surface closes, and a stick pushed through a capture must
// return to centre before it moves the player again.
//
// The single exception is dismissal. When the host reports that a closable gameplay screen
// (the Codex) owns input, a fresh press of the screen's toggle button or of B raises
// GamepadFrame::dismiss_screen, which the host routes to the same UI-owner close path the
// keyboard uses. No action, stick or trigger is released by it.
//
// Gamepad input reaches the simulation only through the existing PlayerController
// command path (PlayerReplayInputFrame and the per-action press handlers).
//
// No window, renderer or simulation dependencies.

#include "player/InputActions.h"

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace Luminumbra::Client::Input {

// The first fifteen entries follow the SDL / GLFW gamepad button order. The trigger
// entries are digital views of the analog triggers, derived by GamepadInput.
enum class GamepadButton : std::uint8_t {
    A,
    B,
    X,
    Y,
    LeftBumper,
    RightBumper,
    Back,
    Start,
    Guide,
    LeftStick,
    RightStick,
    DpadUp,
    DpadRight,
    DpadDown,
    DpadLeft,
    LeftTrigger,
    RightTrigger,
    Count
};
inline constexpr std::size_t kGamepadButtonCount = static_cast<std::size_t>(GamepadButton::Count);
inline constexpr std::size_t kGamepadPhysicalButtonCount =
    static_cast<std::size_t>(GamepadButton::LeftTrigger);

enum class GamepadAxis : std::uint8_t {
    LeftX,
    LeftY,
    RightX,
    RightY,
    LeftTrigger,
    RightTrigger,
    Count
};
inline constexpr std::size_t kGamepadAxisCount = static_cast<std::size_t>(GamepadAxis::Count);

using GamepadButtonSet = std::bitset<kGamepadButtonCount>;
using GamepadActionSet = std::bitset<kInputActionCount>;

// One device snapshot as reported by a backend.
// Axis contract: sticks are in [-1, 1] with +X right and +Y UP; triggers are in [0, 1]
// with 0 at rest. Backends convert from their native conventions. Buttons at or beyond
// kGamepadPhysicalButtonCount are ignored (triggers are derived from the axes).
struct GamepadRawState {
    bool connected = false;
    // Identifies one connection of a physical device. A change while connected is treated
    // as a disconnect followed by a connect, so it must also change when a slot is vacated
    // and re-assigned to another pad between two polls.
    int device_id = -1;
    GamepadButtonSet buttons;
    std::array<float, kGamepadAxisCount> axes{};
};

// Backend extension point. Implementations report the primary gamepad, if any, on every
// poll; hot-plug is reported by `connected` and `device_id`, never by callbacks.
class IGamepadBackend {
public:
    virtual ~IGamepadBackend() = default;
    virtual const char* Name() const = 0;
    virtual GamepadRawState Poll() = 0;
};

struct GamepadConfig {
    // Radial dead zone for both sticks; output is rescaled so it rises from 0 at the edge.
    float stick_deadzone = 0.2f;
    float trigger_deadzone = 0.05f;
    // Hysteresis for the digital trigger buttons, on the dead-zoned trigger value.
    float trigger_press = 0.6f;
    float trigger_release = 0.4f;
};

struct StickValue {
    float x = 0.0f;
    float y = 0.0f;
    bool operator==(const StickValue&) const = default;
};
// Non-finite input reads as 0 and finite input is clamped to [-1, 1] before the radial
// dead zone is applied. The result has magnitude in [0, 1] and keeps the input direction.
StickValue ApplyRadialDeadzone(float x, float y, float deadzone);
float ApplyTriggerDeadzone(float value, float deadzone);

// Rebindable action to button map. Several actions may share a button.
//
// An action may also be bound as a chord: a modifier button held while the action button
// goes down. A chord is held while both buttons are held, and pressed only when its action
// button goes down while the modifier is already held. While a modifier is held, a plain
// binding on a button that also completes a chord with that modifier is shadowed, and so is
// the modifier's own plain binding while one of its chords (or the analog lean) is engaged.
// A shadowed binding that becomes visible again reports held without a new press, so
// releasing a modifier never replays a press.
class GamepadBindings {
public:
    GamepadBindings();
    static GamepadBindings Defaults();
    // Binds a plain button, clearing any chord modifier.
    void Bind(InputAction action, GamepadButton button);
    // Binds a chord. A modifier equal to the button binds a plain button.
    void Bind(InputAction action, GamepadButton button, GamepadButton modifier);
    void Unbind(InputAction action);
    std::optional<GamepadButton> Get(InputAction action) const;
    std::optional<GamepadButton> Modifier(InputAction action) const;

private:
    static constexpr std::uint8_t kUnbound = 0xff;
    std::array<std::uint8_t, kInputActionCount> m_buttons;
    std::array<std::uint8_t, kInputActionCount> m_modifiers;
};

// Whether gameplay input is currently allowed, as decided by the keyboard ownership
// router. `revision` changes whenever ownership changes, including a surface that opens
// and closes between two polls. `dismissible_screen_open` is true while a gameplay screen
// that a controller must be able to close (the Codex) is what blocks gameplay.
struct GamepadGate {
    bool gameplay_allowed = true;
    std::uint64_t revision = 0;
    bool dismissible_screen_open = false;
};

struct GamepadFrame {
    bool connected = false;
    // Connection edges observed by this poll. Reported even while input is gated.
    bool connected_event = false;
    bool disconnected_event = false;
    // Left stick, dead-zoned. +x right, +y forward.
    float move_x = 0.0f;
    float move_y = 0.0f;
    // Right stick, dead-zoned. +x right, +y up.
    float look_x = 0.0f;
    float look_y = 0.0f;
    float left_trigger = 0.0f;
    float right_trigger = 0.0f;
    // Signed analog lean in [-1, 1]: the LeanRight binding minus the LeanLeft binding, each
    // read as its trigger value when it is a trigger and as 0 or 1 otherwise, and only while
    // its chord modifier (if any) is held. With the default chords this is the right minus
    // the left trigger while the left bumper is held.
    float lean = 0.0f;
    // A fresh press of the screen toggle button or B while the gate reported an open
    // dismissible screen and gameplay was blocked. Never set while gameplay is allowed.
    bool dismiss_screen = false;
    // Actions whose bound button is held, and the subset that went down in this poll.
    GamepadActionSet held;
    GamepadActionSet pressed;
};

class GamepadInput {
public:
    explicit GamepadInput(IGamepadBackend& backend,
                          GamepadConfig config = {},
                          GamepadBindings bindings = GamepadBindings::Defaults());

    // Polls the backend once. Call once per frame, before the player update.
    GamepadFrame Poll(const GamepadGate& gate);

    // UI-only edges from the same sample as Poll. Never part of the player
    // frame. Buttons held across an ownership or device change are not edges.
    GamepadButtonSet NavigationPresses() const {
        return m_navigationPressed;
    }
    bool NavigationPressed(InputAction action) const;
    GamepadBindings& Bindings() {
        return m_bindings;
    }
    const GamepadBindings& Bindings() const {
        return m_bindings;
    }
    const GamepadConfig& Config() const {
        return m_config;
    }
    bool Connected() const {
        return m_connected;
    }
    const char* BackendName() const {
        return m_backend.Name();
    }

private:
    IGamepadBackend& m_backend;
    GamepadConfig m_config;
    GamepadBindings m_bindings;
    bool m_connected = false;
    int m_device = -1;
    std::uint64_t m_seenRevision = 0;
    bool m_haveRevision = false;
    GamepadButtonSet m_triggerDown;
    GamepadButtonSet m_previous;
    // Physical buttons (including digital triggers) down at the previous poll, kept across
    // blocked polls so a screen can be dismissed on a fresh press only.
    GamepadButtonSet m_navigationHeld;
    GamepadButtonSet m_navigationPressed;
    GamepadButtonSet m_quarantined;
    bool m_leftStickQuarantined = false;
    bool m_rightStickQuarantined = false;
};

} // namespace Luminumbra::Client::Input
