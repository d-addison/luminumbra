#pragma once

// Device bindings for the body intent contract (body-controller plan, input parity).
//
// Keyboard keys, mouse buttons and gamepad buttons all resolve to the same InputActions
// (InputActions.h, GamepadBindings). This header gives each action its body meaning and
// turns one sample of active actions plus the analog stick, lean and look into the axes,
// pace, held bits and edges of a BodyIntentV1, so equal intent from different devices
// produces equal bytes:
//
//  * Movement sums the keyboard keys and the left stick, normalizes the direction onto the
//    strafe/forward axes and keeps the clamped radius as pace, so a lone stick keeps its
//    deflection. The selected walk pace level then scales pace exactly once.
//  * Vertical, lean, stance trim and bank are signed sums of their keys or buttons; lean
//    adds the gamepad's signed trigger difference (GamepadFrame::lean).
//  * Look integrates mouse pixels at the mouse rate and the right stick at the stick rate,
//    in degrees, and is consumed once per tick in 1/256 degree units.
//  * A directional verb takes its sector from the quantized motion axes.
//
// Free camera and farming actions have no body meaning: they stay with their local or
// game owners. No window, renderer or simulation dependencies.

#include "input/GamepadInput.h"
#include "luminumbra_common/body/BodyIntent.h"
#include "player/InputActions.h"

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace Luminumbra::Client {

// What an InputAction contributes to a body intent. Fields combine: guard and grab are
// both hold verbs and held bits.
struct BodyActionMeaning {
    std::int8_t axis = -1;      // luminumbra::body::BodyAxis index, or -1
    std::int8_t axis_sign = 0;  // device direction before composition (+right, +forward, +up)
    std::uint64_t held_bit = 0; // BodyIntentV1::held bit, or 0
    std::uint8_t verb_namespace = 0;
    std::uint8_t verb = 0;     // 0 when the action is not a verb
    std::int8_t pace_step = 0; // -1 or +1 for the stepped pace keys
};

[[nodiscard]] BodyActionMeaning BodyMeaning(InputAction action);
[[nodiscard]] bool HasBodyMeaning(InputAction action);
// The pinned verb spec for a verb action, or null.
[[nodiscard]] const luminumbra::body::VerbSpec* BodyVerbSpec(InputAction action);
// Whether hold-or-toggle applies: held bits and hold verbs.
[[nodiscard]] bool BodyToggleable(InputAction action);

// Compiled mouse button defaults. An action has a keyboard key and, separately, at most one
// mouse button. user.mouse_binds stores the buttons the player changed.
struct BodyMouseBinding {
    int button;
    InputAction action;
};
inline constexpr std::array<BodyMouseBinding, 3> kBodyMouseDefaults = {{
    {GLFW_MOUSE_BUTTON_LEFT, InputAction::Use},
    {GLFW_MOUSE_BUTTON_RIGHT, InputAction::Aim},
    {GLFW_MOUSE_BUTTON_MIDDLE, InputAction::Melee},
}};

// The mouse button of each action, or kNoMouseButton.
using BodyMouseMap = std::array<int, kInputActionCount>;
inline constexpr int kNoMouseButton = -1;
[[nodiscard]] constexpr BodyMouseMap DefaultMouseButtons() {
    BodyMouseMap map{};
    for (auto& button : map)
        button = kNoMouseButton;
    for (const auto& binding : kBodyMouseDefaults)
        map[static_cast<std::size_t>(binding.action)] = binding.button;
    return map;
}

// Stepped walk pace levels. PaceDown/PaceUp move between them; the last is full pace.
inline constexpr std::array<float, 4> kBodyPaceLevels = {0.25f, 0.5f, 0.75f, 1.0f};
inline constexpr std::size_t kBodyDefaultPaceLevel = kBodyPaceLevels.size() - 1;

using BodyActionSet = std::bitset<kInputActionCount>;

struct BodyBindingConfig {
    // Degrees of look per mouse pixel (the camera's default sensitivity).
    float mouse_degrees_per_pixel = 0.1f;
    // Degrees per second at full right-stick deflection (the legacy pad turn rate).
    float stick_degrees_per_second = 90.0f;
    // Toggleable actions bound as toggles instead of holds.
    BodyActionSet toggle;
    // Grab takes on one press and puts down on the next, and a throw charges while its key is
    // down. The host must then report the hands (BodyCapture::SetHands) before every seal.
    // Without this, grab is a plain hold and a throw never releases.
    bool tap_hands = false;
    std::size_t queued_edges = luminumbra::body::kMaxQueuedEdges;
};

// One sample of device state. `active` holds the digital actions currently held or latched.
struct BodyControlSample {
    BodyActionSet active;
    float stick_x = 0.0f; // left stick, +x right
    float stick_y = 0.0f; // left stick, +y forward
    float lean = 0.0f;    // gamepad signed trigger difference, [-1, 1]
};

// BodyIntentV1 uses rig-local axes. Strafe and lean are along local X,
// so right is negative when facing +Z with +Y up.
struct BodyMotion {
    std::array<std::int16_t, luminumbra::body::kAxisCount> axes{};
    std::uint16_t pace = 0;
};

[[nodiscard]] std::int16_t QuantizeBodyAxis(double value);
[[nodiscard]] std::uint16_t QuantizeBodyPace(double scale);

// Axes and pace for one sample at the selected pace level (an index into kBodyPaceLevels).
[[nodiscard]] BodyMotion ComposeBodyMotion(const BodyControlSample& sample,
                                           std::size_t pace_level = kBodyDefaultPaceLevel);
// The held bits of the active actions.
[[nodiscard]] std::uint64_t ComposeBodyHeld(const BodyActionSet& active);
// Direction sector 1..8 clockwise from forward (1 forward, 3 right, 5 back, 7 left), or 0
// when there is no motion. Integer comparisons only.
[[nodiscard]] std::uint8_t BodySectorFromMotion(std::int16_t strafe, std::int16_t forward);

// A gamepad frame as a sample. The digital lean chords are dropped because their analog
// value already arrives in GamepadFrame::lean.
[[nodiscard]] BodyControlSample BodySampleFromGamepad(const Input::GamepadFrame& frame);

// Payload a verb may need from the host.
struct BodyEdgeContext {
    std::optional<luminumbra::body::BodyKey> target;
    std::optional<std::uint32_t> seat;
    std::optional<std::uint32_t> cancel_target; // edge sequence an explicit cancel names
};

// The edge an action emits, without its sequence, or nullopt for a non-verb action. A melee
// press always carries a sector (forward when standing still); a throw carries one only when
// moving. Up edges carry no payload. Required payload missing from the context is left
// empty, so ValidateEdge refuses it.
[[nodiscard]] std::optional<luminumbra::body::BodyEdge>
MakeBodyEdge(InputAction action,
             luminumbra::body::EdgeDirection direction,
             const BodyMotion& motion,
             const BodyEdgeContext& context = {});

// Integrates look input in degrees and hands it out once per tick in 1/256 degree units.
// The sub-unit remainder carries to the next tick; anything beyond the per-tick clamp is
// dropped so a delta is never consumed twice.
class BodyLookAccumulator {
public:
    // Mouse pixels: +dx right, +dy up.
    void AddMouse(double dx, double dy, double degrees_per_pixel);
    // Right stick deflection integrated over `seconds`: +x right, +y up.
    void AddStick(double x, double y, double degrees_per_second, double seconds);
    struct Delta {
        std::int16_t yaw = 0; // right-handed about +Y, negative for a right turn
        std::int16_t pitch = 0;
    };
    Delta Take();
    // What Take would return now, without consuming it.
    [[nodiscard]] Delta Peek() const {
        auto copy = *this;
        return copy.Take();
    }
    void Clear();

private:
    double m_yaw = 0.0;
    double m_pitch = 0.0;
};

enum class InputDevice : std::uint8_t {
    Keyboard,
    Mouse,
    Pad,
    Count
};

struct DeviceHolds {
    BodyActionSet keyboard;
    BodyActionSet mouse;
    BodyActionSet pad;

    [[nodiscard]] BodyActionSet All() const {
        return keyboard | mouse | pad;
    }
    [[nodiscard]] const BodyActionSet& Of(InputDevice device) const {
        return device == InputDevice::Keyboard ? keyboard
               : device == InputDevice::Mouse  ? mouse
                                               : pad;
    }
};

// The first press owns the gesture. A second device held across the loss of
// the owner cannot inherit the gesture until the controls return to neutral.
class ActionOwners {
public:
    BodyActionSet Update(InputDevice source,
                         const DeviceHolds& held,
                         const BodyActionSet& toggle = {},
                         const BodyActionSet& latched = {});
    [[nodiscard]] const BodyActionSet& Of(InputDevice source) const {
        return m_owned[static_cast<std::size_t>(source)];
    }
    void Clear(InputDevice source) {
        m_owned[static_cast<std::size_t>(source)].reset();
    }

private:
    std::array<BodyActionSet, static_cast<std::size_t>(InputDevice::Count)> m_owned{};
    BodyActionSet m_previous;
};

// A toggle can be switched off by any device. Only the press that switched
// it on owns the latch, including after the physical button was released.
class BodyToggleLatch {
public:
    [[nodiscard]] BodyActionSet Apply(InputDevice source,
                                      const DeviceHolds& held,
                                      const BodyActionSet& pressed,
                                      const BodyActionSet& toggle);
    [[nodiscard]] BodyActionSet
    Apply(const BodyActionSet& held, const BodyActionSet& pressed, const BodyActionSet& toggle) {
        return Apply(InputDevice::Keyboard, {held, {}, {}}, pressed, toggle);
    }
    [[nodiscard]] const BodyActionSet& OwnedBy(InputDevice source) const {
        return m_owners.Of(source);
    }
    void Clear(InputDevice source) {
        m_latched &= ~m_owners.Of(source);
        m_owners.Clear(source);
    }
    void Clear() {
        m_latched.reset();
        m_owners = {};
    }
    [[nodiscard]] const BodyActionSet& Latched() const {
        return m_latched;
    }

private:
    ActionOwners m_owners;
    BodyActionSet m_latched;
};

} // namespace Luminumbra::Client
