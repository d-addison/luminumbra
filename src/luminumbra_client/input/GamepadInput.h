#pragma once

// Backend-neutral gamepad seam.
//
// A backend (GLFW today; an optional Windows GameInput backend can implement
// IGamepadBackend later) reports one raw device snapshot per poll. GamepadInput turns that
// into a per-frame GamepadFrame: dead-zoned analog sticks and triggers, plus the held and
// newly pressed InputActions resolved through rebindable button bindings.
//
// Ownership: the host passes the same gameplay gate the keyboard obeys (UiInputRouter).
// While gameplay input is not allowed the frame is empty, and anything held through the
// closed window stays quarantined until it is released. A one-shot action therefore never
// replays when a capturing surface closes, and a stick pushed through a capture must
// return to centre before it moves the player again.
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
    // Identifies the physical device. A change while connected is treated as a
    // disconnect followed by a connect.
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
class GamepadBindings {
public:
    GamepadBindings();
    static GamepadBindings Defaults();
    void Bind(InputAction action, GamepadButton button);
    void Unbind(InputAction action);
    std::optional<GamepadButton> Get(InputAction action) const;

private:
    static constexpr std::uint8_t kUnbound = 0xff;
    std::array<std::uint8_t, kInputActionCount> m_buttons;
};

// Whether gameplay input is currently allowed, as decided by the keyboard ownership
// router. `revision` changes whenever ownership changes, including a surface that opens
// and closes between two polls.
struct GamepadGate {
    bool gameplay_allowed = true;
    std::uint64_t revision = 0;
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
    GamepadButtonSet m_quarantined;
    bool m_leftStickQuarantined = false;
    bool m_rightStickQuarantined = false;
};

} // namespace Luminumbra::Client::Input
