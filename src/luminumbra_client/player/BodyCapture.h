#pragma once

// Ordered capture of keyboard, mouse and gamepad body intent (body-controller plan, input
// parity).
//
// The GLFW callbacks and the gamepad poll feed device events here in the order they are
// delivered, before any simulation tick exists. Each event updates the held and latched
// actions at once, so an edge is created (and its Pending feedback reported) the moment
// its press arrives, and a press and release that both land inside one tick still produce
// a Down and an Up. Seal() then hands the next tick the current axes, pace, held bits, the
// look summed since the previous seal (consumed once) and the oldest unsealed edges.
//
// Ownership follows the gameplay gate of the UI input router (Input::MakeGamepadGate):
//
//  * Presses arrive only while gameplay owns input; anything pressed while the gate is
//    closed or the window is unfocused is dropped, never buffered, so it cannot replay.
//  * When the gate revision changes, the gate closes or focus is lost, every control is
//    released exactly once: held and latched actions clear, hold verbs whose Down already
//    left in a sealed intent get one Up, and unsealed edges are withdrawn (the legacy
//    one-shot queue is cleared on the same ownership change). Keys and buttons that are
//    still physically down stay quarantined until a fresh press; their repeats and
//    releases are ignored.
//  * A rebind releases the keyboard; a pad disconnect releases the pad. Neither withdraws
//    edges that were already captured.
//
// What a cancellation or a lost device may act on (tap_hands). It acts on the grab or charge
// its own press made, never on a later one:
//
//  * Grab (BodyCapture::ReconcileGrab): losing the pad closes only a grab the pad took, with
//    one Up, and only while the hands still hold the item that Down took. That is the same
//    host grab number and the same item, or, before the hands show it, the pending Down.
//    This holds for a solo body and for a remote host (numbers tied back through
//    BodyHandsView::local_grab), for a pack transfer (oldest number, other item), for a
//    pending Down (an unsealed one is withdrawn with its owner entry) and for a sealed Down
//    whose item has left. A keyboard or mouse grab is never closed by a pad. Putting down is
//    always an edge addressed to the host's grab number.
//  * Throw: a lost device, a closed gate or a menu cancels the charge its own Throw Down began
//    (matched by capture-local or host number), never a later charge; the cancel is an edge
//    addressed to the host's charge number.
//
// Capacity excess is refused visibly (Refused feedback, EdgeReason::Overflow); nothing is
// evicted. Free camera and farming stay with their local owners: those
// actions have no body meaning.
//
// Live dispatch of the sealed intent is not wired here.

#include "input/GamepadInput.h"
#include "luminumbra_common/body/BodyHands.h"
#include "luminumbra_common/body/BodyIntent.h"
#include "player/BodyBindings.h"
#include "player/InputActions.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <vector>

namespace Luminumbra::Client {

enum class BodyCaptureFeedbackKind : std::uint8_t {
    Pending = 1,   // an edge was captured and waits for a tick
    Released = 2,  // a hold ended; its Up edge was captured
    Refused = 3,   // a press could not become an edge (reason says why)
    Withdrawn = 4, // an unsealed edge was dropped by an ownership change
};

struct BodyCaptureFeedback {
    BodyCaptureFeedbackKind kind = BodyCaptureFeedbackKind::Pending;
    InputAction action = InputAction::Count;
    std::uint32_t sequence = 0; // edge sequence, 0 when refused
    luminumbra::body::EdgeReason reason = luminumbra::body::EdgeReason::None;

    friend bool operator==(const BodyCaptureFeedback&, const BodyCaptureFeedback&) = default;
};

// Identity fields a sealed intent is stamped with. Supplied by the host at seal time.
struct BodyIntentHeader {
    std::uint32_t session_epoch = 0;
    luminumbra::body::BodyKey key;
    std::uint32_t control_epoch = 0;
    std::uint64_t tick = 0;
    std::uint32_t command_sequence = 0;
};

// The committed hands of the body, which edges about a held item must name.
struct BodyHandsView {
    std::uint16_t module = 0; // the hands feature of the profile
    bool holding = false;
    std::uint32_t grab = 0;   // the edge that took the item
    std::uint32_t charge = 0; // the edge that began the throw, or 0
    // Capture-local edge numbers when a remote host renumbered them.
    // Empty means host and capture share the same numbering; 0 means an unmapped remote edge.
    std::optional<std::uint32_t> local_grab = std::nullopt;
    std::optional<std::uint32_t> local_charge = std::nullopt;
    // The held item (invalid when the hands are empty). A grab is told apart from a later one
    // by its edge number and by this item, because a pack transfer reuses the oldest number.
    luminumbra::body::BodyKey object;
};

class BodyCapture {
public:
    using KeyMap = std::array<int, kInputActionCount>;

    explicit BodyCapture(BodyBindingConfig config = {});

    // The compiled default keyboard keys (InputActionDef::default_key).
    [[nodiscard]] static KeyMap DefaultKeys();

    // New keyboard bindings. Releases every keyboard-held action once.
    void Rebind(const KeyMap& keys);
    // The same for the mouse buttons and the hold-or-toggle choices.
    void Rebind(const KeyMap& keys, const BodyMouseMap& mouse, const BodyActionSet& toggle);

    // Payload the host supplies for targeted verbs.
    void SetTarget(std::optional<luminumbra::body::BodyKey> target,
                   std::optional<std::uint32_t> seat);

    // Only for tap_hands. Lets a charged throw go when its key is up, or calls it off when the
    // player lost control meanwhile. Call it once per tick, before Seal.
    void SetHands(const BodyHandsView& hands);
    [[nodiscard]] const BodyHandsView& Hands() const {
        return m_hands;
    }

    // GLFW key and mouse button events (GLFW_PRESS, GLFW_RELEASE, GLFW_REPEAT).
    void OnKey(int key, int action);
    void OnMouseButton(int button, int action);
    // Mouse motion in pixels: +dx right, +dy up.
    void OnLook(double dx, double dy);
    void OnFocus(bool focused);
    void OnGate(const Input::GamepadGate& gate);
    // One gamepad poll and the seconds it covers (for right-stick look).
    void OnGamepadFrame(const Input::GamepadFrame& frame, double seconds);

    // The intent for the next tick. Edges beyond kMaxNewEdgesPerCommand stay queued for the
    // following seal, in order.
    [[nodiscard]] luminumbra::body::BodyIntentV1 Seal(const BodyIntentHeader& header);

    // Feedback accumulated since the last call, in capture order.
    [[nodiscard]] std::vector<BodyCaptureFeedback> TakeFeedback();

    [[nodiscard]] const BodyActionSet& Active() const {
        return m_active;
    }
    [[nodiscard]] std::size_t QueuedEdges() const {
        return m_queue.size();
    }
    [[nodiscard]] bool Open() const {
        return m_focused && m_gate.gameplay_allowed;
    }
    // Look that the next seal will carry. Presentation adds it to the committed view.
    [[nodiscard]] BodyLookAccumulator::Delta PendingLook() const {
        return m_look.Peek();
    }
    [[nodiscard]] std::size_t PaceLevel() const {
        return m_paceLevel;
    }

private:
    enum class Scope : std::uint8_t {
        All,
        Keyboard,
        KeyboardAndMouse,
        Pad
    };

    struct Queued {
        luminumbra::body::BodyEdge edge;
        InputAction action = InputAction::Count;
    };

    // A hold whose Down left and whose Up has not. For a tap grab it stays open while the item
    // is carried. `device` is what may close it when that device is lost; it is retired
    // (ReconcileGrab) as soon as the hands stop holding the item this Down took.
    struct OpenHold {
        std::optional<InputDevice> device = std::nullopt;
        std::uint32_t sequence = 0; // capture-local Down sequence
        std::optional<luminumbra::body::BodyKey> object = std::nullopt; // what the Down asked for
        std::uint32_t host_grab = 0; // the host's number for it once the hands show it
    };

    struct HeldThrow {
        InputDevice device = InputDevice::Keyboard;
        std::uint32_t sequence = 0;    // capture-local Throw Down sequence
        std::uint32_t host_charge = 0; // host charge sequence once confirmed
    };

    [[nodiscard]] BodyActionSet KeyboardHeld() const;
    [[nodiscard]] BodyActionSet MouseHeld() const;
    [[nodiscard]] BodyMotion Motion(const BodyActionSet& active) const;
    void Update(InputDevice source, const BodyActionSet& pressed);
    [[nodiscard]] bool PressQueueFull(InputAction action);
    void EmitDown(InputAction action, const BodyMotion& motion, InputDevice source);
    void EmitUp(InputAction action, const BodyMotion& motion);
    void PressGrab(const BodyMotion& motion, InputDevice source);
    void EmitHand(InputAction action, luminumbra::body::HandVerb verb, std::uint32_t addressed);
    void CancelThrow(std::uint32_t sequence, std::uint32_t host_charge = 0);
    void ReconcileGrab();
    void Neutralize(Scope scope, bool withdraw);
    void Feedback(BodyCaptureFeedbackKind kind,
                  InputAction action,
                  std::uint32_t sequence,
                  luminumbra::body::EdgeReason reason = luminumbra::body::EdgeReason::None);

    BodyBindingConfig m_config;
    KeyMap m_keys{};
    std::optional<luminumbra::body::BodyKey> m_target;
    std::optional<std::uint32_t> m_seat;
    BodyHandsView m_hands;
    std::optional<HeldThrow> m_heldThrow;
    std::uint32_t m_cancelThrowsThrough = 0;      // withdraw cancels capture-local throws <= this
    std::vector<std::uint32_t> m_cancelledThrows; // capture-local Throw Down sequences
    std::vector<std::uint32_t> m_cancelledHostCharges; // host charges cancelled before resolution
    std::uint32_t m_endedCharge = 0;      // host charge that a release or cancel already named
    std::uint32_t m_endedLocalCharge = 0; // capture-local sequence of m_endedCharge
    int m_endedTicks = 0;                 // ticks since then

    std::vector<int> m_downKeys; // keys pressed while open and not yet released
    BodyMouseMap m_mouse = DefaultMouseButtons();
    std::vector<int> m_downButtons; // mouse buttons, likewise
    bool m_padConnected = false;
    BodyActionSet m_padHeld;
    float m_stickX = 0.0f;
    float m_stickY = 0.0f;
    float m_lean = 0.0f;

    BodyToggleLatch m_latch;
    BodyActionSet m_active;
    // A tap-to-grab Down can stay open after its physical button is up.
    std::array<std::optional<OpenHold>, kInputActionCount> m_open{};
    std::size_t m_paceLevel = kBodyDefaultPaceLevel;
    BodyLookAccumulator m_look;

    std::deque<Queued> m_queue;
    std::uint32_t m_nextSequence = 1;
    std::optional<std::uint32_t> m_lastDown; // newest non-control Down, for cancel

    bool m_focused = true;
    Input::GamepadGate m_gate;
    bool m_haveGate = false;

    std::vector<BodyCaptureFeedback> m_feedback;
};

} // namespace Luminumbra::Client
