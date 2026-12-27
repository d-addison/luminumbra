#include "player/BodyCapture.h"

#include "luminumbra_common/body/BodyCodec.h"
#include "luminumbra_common/body/IntentLedger.h"

#include <algorithm>
#include <utility>

namespace Luminumbra::Client {

namespace body = luminumbra::body;

namespace {

bool Contains(const std::vector<int>& values, int value) {
    return std::find(values.begin(), values.end(), value) != values.end();
}

bool Erase(std::vector<int>& values, int value) {
    const auto it = std::find(values.begin(), values.end(), value);
    if (it == values.end())
        return false;
    values.erase(it);
    return true;
}

} // namespace

BodyCapture::BodyCapture(BodyBindingConfig config)
    : m_config(config)
    , m_keys(DefaultKeys()) {}

BodyCapture::KeyMap BodyCapture::DefaultKeys() {
    KeyMap keys{};
    for (const auto& def : kInputActionDefs)
        keys[static_cast<std::size_t>(def.action)] = def.default_key;
    return keys;
}

void BodyCapture::Rebind(const KeyMap& keys) {
    m_keys = keys;
    Neutralize(Scope::Keyboard, false);
}

void BodyCapture::Rebind(const KeyMap& keys,
                         const BodyMouseMap& mouse,
                         const BodyActionSet& toggle) {
    // A button still down belongs to the old binding, so it needs a fresh press.
    m_downButtons.clear();
    m_mouse = mouse;
    m_config.toggle = toggle;
    Rebind(keys);
}

void BodyCapture::SetTarget(std::optional<body::BodyKey> target,
                            std::optional<std::uint32_t> seat) {
    m_target = target;
    m_seat = seat;
}

void BodyCapture::SetHands(const BodyHandsView& hands) {
    // A visited host answers later. Ask again only when the answer is long overdue.
    constexpr int kRetryTicks = 30;
    m_hands = hands;
    if (!m_config.tap_hands || !hands.holding || !hands.charge)
        return;
    if (m_endedCharge == hands.charge && ++m_endedTicks < kRetryTicks)
        return;
    if (m_active.test(static_cast<std::size_t>(InputAction::Throw)) && !m_dropThrow)
        return;
    m_endedCharge = hands.charge;
    m_endedTicks = 0;
    EmitHand(InputAction::Throw,
             m_dropThrow ? body::HandVerb::CancelCharge : body::HandVerb::Release,
             hands.charge);
}

void BodyCapture::EmitHand(InputAction action, body::HandVerb verb, std::uint32_t addressed) {
    if (PressQueueFull(action)) {
        if (action == InputAction::Throw)
            m_endedCharge = 0; // retry the release after the next seal
        return;
    }
    body::BodyEdge edge;
    edge.verb_namespace = body::verbs::kModule;
    edge.verb = static_cast<std::uint8_t>(verb);
    edge.module = m_hands.module;
    edge.direction = body::EdgeDirection::Down;
    edge.addressed = addressed;
    // A restored item was taken under a number that this capture never gave out.
    m_nextSequence = std::max(m_nextSequence, addressed + 1);
    edge.sequence = m_nextSequence;
    if (!body::ValidateEdge(edge).ok()) {
        Feedback(BodyCaptureFeedbackKind::Refused, action, 0, body::EdgeReason::InvalidPayload);
        return;
    }
    ++m_nextSequence;
    m_queue.push_back({edge, action});
    Feedback(BodyCaptureFeedbackKind::Pending, action, edge.sequence);
}

void BodyCapture::PressGrab(const BodyMotion& motion) {
    if (m_hands.holding) {
        EmitHand(InputAction::Grab, body::HandVerb::Drop, m_hands.grab);
        return;
    }
    // The last grab stayed open while the item was in the hand. End it before the next one.
    EmitUp(InputAction::Grab, motion);
    EmitDown(InputAction::Grab, motion);
}

BodyActionSet BodyCapture::KeyboardHeld() const {
    BodyActionSet held;
    for (std::size_t i = 0; i < kInputActionCount; ++i) {
        if (HasBodyMeaning(static_cast<InputAction>(i)) && Contains(m_downKeys, m_keys[i]))
            held.set(i);
    }
    return held;
}

BodyActionSet BodyCapture::MouseHeld() const {
    BodyActionSet held;
    for (std::size_t i = 0; i < kInputActionCount; ++i) {
        if (HasBodyMeaning(static_cast<InputAction>(i)) && Contains(m_downButtons, m_mouse[i]))
            held.set(i);
    }
    return held;
}

BodyMotion BodyCapture::Motion(const BodyActionSet& active) const {
    BodyControlSample sample;
    sample.active = active;
    sample.stick_x = m_stickX;
    sample.stick_y = m_stickY;
    sample.lean = m_lean;
    return ComposeBodyMotion(sample, m_paceLevel);
}

void BodyCapture::OnKey(int key, int action) {
    if (action == GLFW_RELEASE) {
        if (Erase(m_downKeys, key))
            Update({});
        return;
    }
    // Repeats never become presses; a key down across a release stays quarantined.
    if (action != GLFW_PRESS || !Open() || Contains(m_downKeys, key))
        return;
    BodyActionSet pressed;
    for (std::size_t i = 0; i < kInputActionCount; ++i) {
        if (m_keys[i] == key && HasBodyMeaning(static_cast<InputAction>(i)))
            pressed.set(i);
    }
    if (pressed.none())
        return;
    m_downKeys.push_back(key);
    Update(pressed);
}

void BodyCapture::OnMouseButton(int button, int action) {
    if (action == GLFW_RELEASE) {
        if (Erase(m_downButtons, button))
            Update({});
        return;
    }
    if (action != GLFW_PRESS || !Open() || Contains(m_downButtons, button))
        return;
    BodyActionSet pressed;
    for (std::size_t i = 0; i < kInputActionCount; ++i) {
        if (m_mouse[i] == button && HasBodyMeaning(static_cast<InputAction>(i)))
            pressed.set(i);
    }
    if (pressed.none())
        return;
    m_downButtons.push_back(button);
    Update(pressed);
}

void BodyCapture::OnLook(double dx, double dy) {
    if (Open())
        m_look.AddMouse(dx, dy, m_config.mouse_degrees_per_pixel);
}

void BodyCapture::OnFocus(bool focused) {
    if (!focused && m_focused)
        Neutralize(Scope::All, true);
    m_focused = focused;
}

void BodyCapture::OnGate(const Input::GamepadGate& gate) {
    const bool changed = m_haveGate && (gate.revision != m_gate.revision ||
                                        (m_gate.gameplay_allowed && !gate.gameplay_allowed));
    m_gate = gate;
    m_haveGate = true;
    if (changed)
        Neutralize(Scope::All, true);
}

void BodyCapture::OnGamepadFrame(const Input::GamepadFrame& frame, double seconds) {
    if (frame.disconnected_event || !frame.connected) {
        if (m_padHeld.any() || m_stickX != 0.0f || m_stickY != 0.0f || m_lean != 0.0f)
            Neutralize(Scope::Pad, false);
        return;
    }
    // The pad gates and quarantines its own buttons on the same gate.
    if (!Open())
        return;
    const BodyControlSample sample = BodySampleFromGamepad(frame);
    BodyActionSet pressed;
    for (std::size_t i = 0; i < kInputActionCount; ++i) {
        if (frame.pressed.test(i) && sample.active.test(i))
            pressed.set(i);
    }
    m_padHeld = sample.active;
    m_stickX = sample.stick_x;
    m_stickY = sample.stick_y;
    m_lean = sample.lean;
    m_look.AddStick(frame.look_x, frame.look_y, m_config.stick_degrees_per_second, seconds);
    Update(pressed);
}

void BodyCapture::Update(const BodyActionSet& pressed) {
    const BodyActionSet held = KeyboardHeld() | MouseHeld() | m_padHeld;
    const BodyActionSet next = m_latch.Apply(held, pressed, m_config.toggle);
    for (std::size_t i = 0; i < kInputActionCount; ++i) {
        if (!pressed.test(i))
            continue;
        const int step = BodyMeaning(static_cast<InputAction>(i)).pace_step;
        if (step < 0 && m_paceLevel > 0)
            --m_paceLevel;
        else if (step > 0 && m_paceLevel + 1 < kBodyPaceLevels.size())
            ++m_paceLevel;
    }
    const BodyMotion motion = Motion(next);
    for (std::size_t i = 0; i < kInputActionCount; ++i) {
        const auto action = static_cast<InputAction>(i);
        const body::VerbSpec* spec = BodyVerbSpec(action);
        if (!spec)
            continue;
        if (m_config.tap_hands && action == InputAction::Grab) {
            if (pressed.test(i))
                PressGrab(motion);
        } else if (!spec->hold) {
            if (action == InputAction::Throw && pressed.test(i))
                m_dropThrow = false;
            if (pressed.test(i))
                EmitDown(action, motion);
        } else if (next.test(i) && !m_active.test(i)) {
            EmitDown(action, motion);
        } else if (!next.test(i) && m_active.test(i)) {
            EmitUp(action, motion);
        }
    }
    m_active = next;
}

bool BodyCapture::PressQueueFull(InputAction action) {
    std::size_t downs = 0;
    std::size_t presses = 0;
    for (const auto& queued : m_queue) {
        downs += queued.edge.direction == body::EdgeDirection::Down;
        presses += body::UsesQueueSlot(queued.edge);
    }
    const auto* spec = BodyVerbSpec(action);
    const bool control = spec && spec->channel == body::VerbChannel::Control;
    if (downs < body::kMaxQueuedEdges && (control || presses < m_config.queued_edges))
        return false;
    Feedback(BodyCaptureFeedbackKind::Refused, action, 0, body::EdgeReason::Overflow);
    return true;
}

void BodyCapture::EmitDown(InputAction action, const BodyMotion& motion) {
    const body::VerbSpec* spec = BodyVerbSpec(action);
    if (PressQueueFull(action))
        return;
    BodyEdgeContext context;
    context.target = m_target;
    context.seat = m_seat;
    context.cancel_target = m_lastDown;
    std::optional<body::BodyEdge> edge =
        MakeBodyEdge(action, body::EdgeDirection::Down, motion, context);
    if (!edge)
        return;
    // The edge is checked with the sequence it would take, which an addressed cancel needs.
    edge->sequence = m_nextSequence;
    if (!body::ValidateEdge(*edge).ok()) {
        const bool cancel = spec->addressed == body::Payload::Required && !edge->addressed;
        Feedback(BodyCaptureFeedbackKind::Refused,
                 action,
                 0,
                 cancel ? body::EdgeReason::NoCancelTarget : body::EdgeReason::InvalidPayload);
        return;
    }
    ++m_nextSequence;
    m_queue.push_back({*edge, action});
    if (spec->channel != body::VerbChannel::Control)
        m_lastDown = edge->sequence;
    if (spec->hold)
        m_open.set(static_cast<std::size_t>(action));
    Feedback(BodyCaptureFeedbackKind::Pending, action, edge->sequence);
}

void BodyCapture::EmitUp(InputAction action, const BodyMotion& motion) {
    const auto index = static_cast<std::size_t>(action);
    if (!m_open.test(index))
        return;
    m_open.reset(index);
    std::optional<body::BodyEdge> edge = MakeBodyEdge(action, body::EdgeDirection::Up, motion);
    if (!edge)
        return;
    edge->sequence = m_nextSequence++;
    m_queue.push_back({*edge, action});
    Feedback(BodyCaptureFeedbackKind::Released, action, edge->sequence);
}

void BodyCapture::Neutralize(Scope scope, bool withdraw) {
    if (withdraw) {
        m_dropThrow = true;
        BodyActionSet withdrawn;
        std::deque<Queued> kept;
        for (const Queued& queued : m_queue) {
            const auto index = static_cast<std::size_t>(queued.action);
            if (queued.edge.direction == body::EdgeDirection::Down) {
                withdrawn.set(index);
                m_open.reset(index);
                if (m_lastDown == queued.edge.sequence)
                    m_lastDown.reset();
                Feedback(BodyCaptureFeedbackKind::Withdrawn, queued.action, queued.edge.sequence);
            } else if (withdrawn.test(index)) {
                withdrawn.reset(index); // its Down never left; drop the pair
            } else {
                kept.push_back(queued); // the sealed Down still needs its Up
            }
        }
        m_queue = std::move(kept);
    }
    if (scope != Scope::Pad) {
        m_downKeys.clear();
        if (scope == Scope::All)
            m_downButtons.clear();
    }
    if (scope != Scope::Keyboard) {
        m_padHeld.reset();
        m_stickX = 0.0f;
        m_stickY = 0.0f;
        m_lean = 0.0f;
    }
    if (scope == Scope::All)
        m_look.Clear();
    m_latch.Clear();
    Update({});
}

void BodyCapture::Feedback(BodyCaptureFeedbackKind kind,
                           InputAction action,
                           std::uint32_t sequence,
                           body::EdgeReason reason) {
    m_feedback.push_back({kind, action, sequence, reason});
}

body::BodyIntentV1 BodyCapture::Seal(const BodyIntentHeader& header) {
    body::BodyIntentV1 intent;
    intent.session_epoch = header.session_epoch;
    intent.key = header.key;
    intent.control_epoch = header.control_epoch;
    intent.tick = header.tick;
    intent.command_sequence = header.command_sequence;
    const BodyMotion motion = Motion(m_active);
    intent.axes = motion.axes;
    intent.pace = motion.pace;
    intent.held = ComposeBodyHeld(m_active);
    const BodyLookAccumulator::Delta look = m_look.Take();
    intent.look_yaw = look.yaw;
    intent.look_pitch = look.pitch;
    while (!m_queue.empty() && intent.edges.size() < body::kMaxNewEdgesPerCommand) {
        intent.edges.push_back(m_queue.front().edge);
        m_queue.pop_front();
    }
    return intent;
}

std::vector<BodyCaptureFeedback> BodyCapture::TakeFeedback() {
    std::vector<BodyCaptureFeedback> out;
    out.swap(m_feedback);
    return out;
}

} // namespace Luminumbra::Client
