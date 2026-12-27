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
// Gamepad input reaches the simulation only through LocalBodyHost, which
// turns frames into the same body commands the keyboard and mouse produce.
//
// No window, renderer or simulation dependencies.

#include "player/InputActions.h"

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <functional>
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

// What the controller has out. Some actions work only while their tool is out, so that one
// button can swing in one and plant or dig in another.
enum class PadTool : std::uint8_t {
    Hands,
    Seeds,
    Spade
};

[[nodiscard]] constexpr PadTool ToolOf(InputAction action) {
    switch (action) {
        case InputAction::FarmPlant:
        case InputAction::FarmCycleSpecies:
            return PadTool::Seeds;
        case InputAction::TerrainDig:
        case InputAction::TerrainFill:
            return PadTool::Spade;
        default:
            return PadTool::Hands;
    }
}

// Only these actions can yield their button to a tool. In particular, cycling, vertical
// motion and the uses promised by a world prompt must work in every tool.
[[nodiscard]] constexpr bool ToolMayReplace(InputAction action) {
    return ToolOf(action) != PadTool::Hands || action == InputAction::Use ||
           action == InputAction::Aim || action == InputAction::Reload ||
           action == InputAction::Jump || action == InputAction::Pack ||
           action == InputAction::PutAway;
}

[[nodiscard]] constexpr bool CameraOnly(InputAction action) {
    return action == InputAction::ToggleFreeCamera || action == InputAction::Screenshot;
}

[[nodiscard]] constexpr bool CameraMotion(InputAction action) {
    return action == InputAction::NoclipUp || action == InputAction::NoclipDown ||
           action == InputAction::Sprint;
}

// How long View is held to put the held thing away.
inline constexpr double kPadHoldSeconds = 0.5;

// What the game tells the controller about this frame.
struct PadModeContext {
    double seconds = 0.0;           // a clock that only increases
    bool put_away_possible = false; // a held thing and a container in reach
    bool noclip = false;
    bool swimming = false; // ascent takes precedence over a shared tool button
};

struct PadBinding {
    GamepadButton button{};
    std::optional<GamepadButton> modifier;
    bool operator==(const PadBinding&) const = default;
};

// Rebindable action to button map. Several actions may share a button.
//
// An action may also be bound as a chord: a modifier button held while the action button
// goes down. The most recently pressed matching modifier wins. Releasing it ends the
// chord, but the primary cannot start another action until it too is released.
class GamepadBindings {
public:
    GamepadBindings();
    static GamepadBindings Defaults();
    bool operator==(const GamepadBindings&) const = default;
    // Binds a plain button, clearing any chord modifier.
    void Bind(InputAction action, GamepadButton button);
    // Binds a chord. A modifier equal to the button binds a plain button.
    void Bind(InputAction action, GamepadButton button, GamepadButton modifier);
    void Unbind(InputAction action);
    std::optional<GamepadButton> Get(InputAction action) const;
    std::optional<GamepadButton> Modifier(InputAction action) const;
    [[nodiscard]] bool Same(InputAction a, InputAction b) const {
        return Get(a) == Get(b) && Modifier(a) == Modifier(b);
    }

private:
    static constexpr std::uint8_t kUnbound = 0xff;
    std::array<std::uint8_t, kInputActionCount> m_buttons;
    std::array<std::uint8_t, kInputActionCount> m_modifiers;
};

// Whether gameplay input is currently allowed, as decided by the keyboard ownership
// router. `revision` changes whenever ownership changes, including a surface that opens
// and closes between two polls.
struct GamepadGate {
    bool gameplay_allowed = true;
    std::uint64_t revision = 0;
    bool free_camera = false;
};

struct CameraSticks {
    StickValue move;
    StickValue look;
    bool up = false;
    bool down = false;
    bool fast = false;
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
    // Actions whose bound button is held, and the subset that went down in this poll.
    GamepadActionSet held;
    GamepadActionSet pressed;

    // Discard stale controls on a gate change without fabricating a disconnect.
    [[nodiscard]] GamepadFrame ConnectionOnly() const {
        GamepadFrame frame;
        frame.connected = connected;
        frame.connected_event = connected_event;
        frame.disconnected_event = disconnected_event;
        return frame;
    }
};

class GamepadInput {
public:
    explicit GamepadInput(IGamepadBackend& backend,
                          GamepadConfig config = {},
                          GamepadBindings bindings = GamepadBindings::Defaults());

    // Query live reach only at the start of a shared Pack gesture. Without a
    // query, use the availability supplied in the mode context.
    GamepadFrame Poll(const GamepadGate& gate, const std::function<bool()>& can_put_away = {});

    // UI-only edges from the same sample as Poll. Never part of the player
    // frame. Buttons held across an ownership or device change are not edges.
    GamepadButtonSet NavigationPresses() const {
        return m_navigationPressed;
    }
    // Physical buttons (including digital triggers) down at the last poll.
    GamepadButtonSet NavigationHeld() const {
        return m_navigationHeld;
    }
    bool NavigationPressed(InputAction action) const;
    void SetBindings(const GamepadBindings& bindings);
    void SetModeContext(const PadModeContext& context);
    [[nodiscard]] PadTool Tool() const {
        return m_tool;
    }
    // A separate sample for the detached camera. Never sent to the body.
    [[nodiscard]] CameraSticks CameraInput(std::uint64_t revision) const {
        return revision == m_seenRevision ? m_camera : CameraSticks{};
    }
    void CycleTool();
    void ResetTool() {
        m_tool = PadTool::Hands;
        m_nextTap.reset();
        m_holdSince.reset();
    }
    // The pause binding went down in the last poll, in play or on a screen.
    [[nodiscard]] bool MenuPressed() const {
        return m_menuPressed;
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
    GamepadButtonSet m_pressure; // includes partial squeezes that can already lean

    struct ButtonClaim {
        std::uint64_t since = 0; // poll when the press began, zero while up
        std::optional<GamepadButton> modifier;
        bool consumed = false; // the plain action is suppressed until release

        [[nodiscard]] bool Owns(std::optional<GamepadButton> required) const {
            return since != 0 && (required ? modifier == required : !consumed);
        }
    };
    std::array<ButtonClaim, kGamepadButtonCount> m_claims{};
    std::uint64_t m_poll = 0;
    // Physical buttons (including digital triggers) down at the previous poll, kept across
    // blocked polls so UI navigation reacts to a fresh press only.
    GamepadButtonSet m_navigationHeld;
    GamepadButtonSet m_navigationPressed;
    GamepadButtonSet m_quarantined;
    GamepadButtonSet m_navigationBlocked;
    CameraSticks m_camera;
    std::optional<GamepadButton> m_nextTap;
    void ApplyHold(GamepadFrame& frame,
                   const GamepadButtonSet& down,
                   const std::function<bool()>& can_put_away);
    [[nodiscard]] bool InScope(InputAction action, const GamepadGate& gate) const;
    void ClaimButtons(const GamepadGate& gate,
                      const GamepadButtonSet& down,
                      const GamepadButtonSet& pressure);
    void ResolveButtons(GamepadFrame& frame,
                        const GamepadButtonSet& down,
                        const GamepadButtonSet& pressed,
                        const GamepadGate& gate) const;
    void ChangeTool(PadTool tool, const GamepadButtonSet& already_down);
    [[nodiscard]] bool CanCycleTool() const;
    void RestoreHandsIfStranded();
    void ApplyTool(GamepadFrame& frame);

    PadModeContext m_context;
    PadTool m_tool = PadTool::Hands;
    std::optional<double> m_holdSince; // a press on the pack button that may become a hold
    bool m_menuPressed = false;
    bool m_leftStickQuarantined = false;
    bool m_rightStickQuarantined = false;
};

} // namespace Luminumbra::Client::Input
