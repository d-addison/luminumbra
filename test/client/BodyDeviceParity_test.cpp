// Device parity for the body intent contract.
//
// Reach: every manual verb, direction, chord, toggle, trim, bank and vertical input has a
// keyboard key and a gamepad binding, and matched keyboard and gamepad input (axes, signed
// trigger lean, mouse and integrated stick look, one pace modifier) produce the same intent
// bytes.

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include "input/GamepadInput.h"
#include "luminumbra_common/body/BodyCodec.h"
#include "player/BodyBindings.h"
#include "player/InputActions.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace body = luminumbra::body;
using Luminumbra::Client::BodyActionSet;
using Luminumbra::Client::BodyControlSample;
using Luminumbra::Client::BodyLookAccumulator;
using Luminumbra::Client::BodyMotion;
using Luminumbra::Client::InputAction;
using Luminumbra::Client::kInputActionCount;
using Luminumbra::Client::kInputActionDefs;
using Luminumbra::Client::Input::GamepadAxis;
using Luminumbra::Client::Input::GamepadBindings;
using Luminumbra::Client::Input::GamepadButton;
using Luminumbra::Client::Input::GamepadFrame;
using Luminumbra::Client::Input::GamepadInput;
using Luminumbra::Client::Input::GamepadRawState;
using Luminumbra::Client::Input::IGamepadBackend;

constexpr std::size_t Idx(InputAction action) {
    return static_cast<std::size_t>(action);
}
constexpr std::size_t Idx(GamepadButton button) {
    return static_cast<std::size_t>(button);
}
constexpr std::size_t Idx(GamepadAxis axis) {
    return static_cast<std::size_t>(axis);
}
constexpr std::size_t Axis(body::BodyAxis axis) {
    return static_cast<std::size_t>(axis);
}

const char* Name(InputAction action) {
    return kInputActionDefs[Idx(action)].name;
}

class FakePad final : public IGamepadBackend {
public:
    const char* Name() const override {
        return "fake";
    }
    GamepadRawState Poll() override {
        return state;
    }
    void Connect(int device = 1) {
        state.connected = true;
        state.device_id = device;
    }
    void Disconnect() {
        state = {};
    }
    // Triggers are analog axes; every other button is a physical bit.
    void Hold(GamepadButton button, float value = 1.0f) {
        if (button == GamepadButton::LeftTrigger)
            state.axes[Idx(GamepadAxis::LeftTrigger)] = value;
        else if (button == GamepadButton::RightTrigger)
            state.axes[Idx(GamepadAxis::RightTrigger)] = value;
        else
            state.buttons.set(Idx(button));
    }
    void Release(GamepadButton button) {
        if (button == GamepadButton::LeftTrigger)
            state.axes[Idx(GamepadAxis::LeftTrigger)] = 0.0f;
        else if (button == GamepadButton::RightTrigger)
            state.axes[Idx(GamepadAxis::RightTrigger)] = 0.0f;
        else
            state.buttons.reset(Idx(button));
    }
    void Stick(float x, float y) {
        state.axes[Idx(GamepadAxis::LeftX)] = x;
        state.axes[Idx(GamepadAxis::LeftY)] = y;
    }
    void Look(float x, float y) {
        state.axes[Idx(GamepadAxis::RightX)] = x;
        state.axes[Idx(GamepadAxis::RightY)] = y;
    }
    GamepadRawState state;
};

// A connected pad that has already been polled once at rest, so nothing is quarantined.
struct PadRig {
    PadRig() {
        backend.Connect();
        pad.Poll({});
    }
    GamepadFrame Poll() {
        return pad.Poll({});
    }
    void HoldBinding(InputAction action) {
        if (const auto modifier = pad.Bindings().Modifier(action))
            backend.Hold(*modifier);
        const auto button = pad.Bindings().Get(action);
        if (!button.has_value()) {
            FAIL() << "no gamepad binding for " << Name(action);
        }
        backend.Hold(*button);
    }
    FakePad backend;
    GamepadInput pad{backend};
};

// The actions bound to any of the given keys with the default keyboard layout.
BodyActionSet KeyboardActive(std::initializer_list<int> keys) {
    BodyActionSet active;
    for (const auto& def : kInputActionDefs) {
        if (std::find(keys.begin(), keys.end(), def.default_key) != keys.end())
            active.set(Idx(def.action));
    }
    return active;
}

BodyControlSample KeyboardSample(std::initializer_list<int> keys) {
    BodyControlSample sample;
    sample.active = KeyboardActive(keys);
    return sample;
}

// Edges for every pressed verb action, in action order.
std::vector<body::BodyEdge> PressedEdges(const BodyActionSet& pressed, const BodyMotion& motion) {
    std::vector<body::BodyEdge> edges;
    Luminumbra::Client::BodyEdgeContext context;
    context.target = body::BodyKey{body::BodyKind::Other, 9, 1};
    context.seat = 2;
    context.cancel_target = 1;
    for (std::size_t i = 0; i < kInputActionCount; ++i) {
        if (!pressed.test(i))
            continue;
        if (auto edge = Luminumbra::Client::MakeBodyEdge(
                static_cast<InputAction>(i), body::EdgeDirection::Down, motion, context)) {
            edges.push_back(*edge);
        }
    }
    return edges;
}

std::vector<std::uint8_t> IntentBytes(const BodyMotion& motion,
                                      std::uint64_t held,
                                      BodyLookAccumulator::Delta look = {},
                                      std::vector<body::BodyEdge> edges = {}) {
    body::BodyIntentV1 intent;
    intent.session_epoch = 1;
    intent.key = body::BodyKey{body::BodyKind::Avatar, 7, 1};
    intent.control_epoch = 1;
    intent.tick = 1;
    intent.command_sequence = 1;
    intent.axes = motion.axes;
    intent.pace = motion.pace;
    intent.look_yaw = look.yaw;
    intent.look_pitch = look.pitch;
    intent.held = held;
    std::uint32_t sequence = 10;
    for (auto& edge : edges)
        edge.sequence = ++sequence;
    intent.edges = std::move(edges);
    std::vector<std::uint8_t> bytes;
    const body::CodecResult result = body::EncodeIntent(intent, bytes);
    EXPECT_TRUE(result.ok()) << "encode refused field " << result.field;
    return bytes;
}

std::vector<std::uint8_t>
SampleBytes(const BodyControlSample& sample,
            std::size_t pace_level = Luminumbra::Client::kBodyDefaultPaceLevel) {
    const BodyMotion motion = Luminumbra::Client::ComposeBodyMotion(sample, pace_level);
    return IntentBytes(motion, Luminumbra::Client::ComposeBodyHeld(sample.active));
}

bool IsBodyAction(InputAction action) {
    return Luminumbra::Client::HasBodyMeaning(action);
}

// The pad walks with the left stick, not a button; section 3 matches stick and keys.
bool PadMovesByStick(InputAction action) {
    return action == InputAction::MoveForward || action == InputAction::MoveBack ||
           action == InputAction::MoveLeft || action == InputAction::MoveRight;
}

BodyActionSet VerbActions(const BodyActionSet& set) {
    BodyActionSet verbs;
    for (std::size_t i = 0; i < kInputActionCount; ++i) {
        if (set.test(i) && Luminumbra::Client::BodyVerbSpec(static_cast<InputAction>(i)))
            verbs.set(i);
    }
    return verbs;
}

class BodyDeviceParity : public testing::Test {};

TEST_F(BodyDeviceParity, Reach) {
    const GamepadBindings defaults = GamepadBindings::Defaults();

    // 1. The body vocabulary is complete: every pinned verb, held bit, axis sign and pace
    //    step has exactly one action, and each has a keyboard key and a pad binding.
    std::set<int> verbs_seen;
    std::uint64_t held_seen = 0;
    std::set<std::pair<std::size_t, int>> axis_signs;
    std::set<int> pace_steps;
    for (std::size_t i = 0; i < kInputActionCount; ++i) {
        const auto action = static_cast<InputAction>(i);
        if (!IsBodyAction(action))
            continue;
        SCOPED_TRACE(Name(action));
        const auto meaning = Luminumbra::Client::BodyMeaning(action);
        if (const auto* spec = Luminumbra::Client::BodyVerbSpec(action)) {
            EXPECT_TRUE(verbs_seen.insert(body::VerbIndex(spec->verb_namespace, spec->verb)).second)
                << "verb bound twice";
        }
        held_seen |= meaning.held_bit;
        if (meaning.axis >= 0)
            axis_signs.insert({static_cast<std::size_t>(meaning.axis), meaning.axis_sign});
        if (meaning.pace_step != 0)
            pace_steps.insert(meaning.pace_step);
        EXPECT_GT(kInputActionDefs[i].default_key, GLFW_KEY_UNKNOWN) << "no keyboard key";
        if (!PadMovesByStick(action)) {
            EXPECT_TRUE(defaults.Get(action).has_value()) << "no gamepad binding";
        }
    }
    EXPECT_EQ(verbs_seen.size(), body::kVerbTable.size());
    EXPECT_EQ(held_seen,
              body::kHeldSprint | body::kHeldFreeLook | body::kHeldGuard | body::kHeldAim |
                  body::kHeldGrab);
    EXPECT_EQ(axis_signs.size(), 2 * body::kAxisCount);
    EXPECT_EQ(pace_steps, (std::set<int>{-1, 1}));

    // The new keyboard defaults are unique and avoid the world interaction keys and the
    // reserved window/navigation keys.
    const std::set<int> reserved = {GLFW_KEY_R,
                                    GLFW_KEY_T,
                                    GLFW_KEY_V,
                                    GLFW_KEY_ESCAPE,
                                    GLFW_KEY_TAB,
                                    GLFW_KEY_ENTER,
                                    GLFW_KEY_BACKSPACE,
                                    GLFW_KEY_DELETE,
                                    GLFW_KEY_RIGHT,
                                    GLFW_KEY_LEFT,
                                    GLFW_KEY_DOWN,
                                    GLFW_KEY_UP,
                                    GLFW_KEY_HOME,
                                    GLFW_KEY_END,
                                    GLFW_KEY_PAGE_UP,
                                    GLFW_KEY_PAGE_DOWN,
                                    GLFW_KEY_F11};
    for (std::size_t i = Idx(InputAction::LeanLeft); i < kInputActionCount; ++i) {
        SCOPED_TRACE(kInputActionDefs[i].name);
        EXPECT_EQ(reserved.count(kInputActionDefs[i].default_key), 0u);
        for (std::size_t j = 0; j < kInputActionCount; ++j) {
            if (j != i) {
                EXPECT_NE(kInputActionDefs[i].default_key, kInputActionDefs[j].default_key)
                    << "shares a key with " << kInputActionDefs[j].name;
            }
        }
    }

    // 2. Each body action fires from its pad binding (chords included) with the same body
    //    contribution as its keyboard key, and never fires another verb on the way.
    for (std::size_t i = 0; i < kInputActionCount; ++i) {
        const auto action = static_cast<InputAction>(i);
        if (!IsBodyAction(action) || PadMovesByStick(action))
            continue;
        SCOPED_TRACE(Name(action));
        PadRig rig;
        rig.HoldBinding(action);
        const GamepadFrame frame = rig.Poll();
        EXPECT_TRUE(frame.pressed.test(i)) << "pad press";
        EXPECT_TRUE(frame.held.test(i)) << "pad hold";
        BodyActionSet expected_verbs;
        if (Luminumbra::Client::BodyVerbSpec(action))
            expected_verbs.set(i);
        EXPECT_EQ(VerbActions(frame.pressed), expected_verbs) << "pad verbs";

        const BodyActionSet keyboard = KeyboardActive({kInputActionDefs[i].default_key});
        EXPECT_TRUE(keyboard.test(i));
        // The legacy layout shares Space and Left Ctrl between jump/crouch and ascent/descent,
        // so only a verb action's key is required to fire exactly that verb.
        if (expected_verbs.any()) {
            EXPECT_EQ(VerbActions(keyboard), expected_verbs) << "keyboard verbs";
        }

        const auto meaning = Luminumbra::Client::BodyMeaning(action);
        const BodyControlSample pad_sample = Luminumbra::Client::BodySampleFromGamepad(frame);
        BodyControlSample key_sample;
        key_sample.active = keyboard;
        const BodyMotion pad_motion = Luminumbra::Client::ComposeBodyMotion(pad_sample);
        const BodyMotion key_motion = Luminumbra::Client::ComposeBodyMotion(key_sample);
        if (meaning.axis >= 0) {
            const auto axis = static_cast<std::size_t>(meaning.axis);
            EXPECT_EQ(pad_motion.axes[axis], key_motion.axes[axis]) << "axis " << axis;
            EXPECT_EQ(pad_motion.axes[axis], meaning.axis_sign * body::kAxisMax);
        }
        if (meaning.held_bit != 0) {
            EXPECT_NE(Luminumbra::Client::ComposeBodyHeld(pad_sample.active) & meaning.held_bit,
                      0u);
            EXPECT_NE(Luminumbra::Client::ComposeBodyHeld(key_sample.active) & meaning.held_bit,
                      0u);
        }
        if (expected_verbs.any()) {
            EXPECT_EQ(PressedEdges(frame.pressed, pad_motion), PressedEdges(keyboard, key_motion));
        }
    }

    // 3. Movement: matched keyboard keys and stick positions give the same bytes, all eight
    //    sectors are distinct on both devices, and a melee press carries that sector.
    constexpr float kDiagonal = 0.70710677f;
    const std::array<std::initializer_list<int>, 8> key_dirs = {{{GLFW_KEY_W},
                                                                 {GLFW_KEY_W, GLFW_KEY_D},
                                                                 {GLFW_KEY_D},
                                                                 {GLFW_KEY_S, GLFW_KEY_D},
                                                                 {GLFW_KEY_S},
                                                                 {GLFW_KEY_S, GLFW_KEY_A},
                                                                 {GLFW_KEY_A},
                                                                 {GLFW_KEY_W, GLFW_KEY_A}}};
    const std::array<std::array<float, 2>, 8> stick_dirs = {{{0.0f, 1.0f},
                                                             {kDiagonal, kDiagonal},
                                                             {1.0f, 0.0f},
                                                             {kDiagonal, -kDiagonal},
                                                             {0.0f, -1.0f},
                                                             {-kDiagonal, -kDiagonal},
                                                             {-1.0f, 0.0f},
                                                             {-kDiagonal, kDiagonal}}};
    std::set<int> key_sectors;
    std::set<int> pad_sectors;
    for (std::size_t d = 0; d < key_dirs.size(); ++d) {
        SCOPED_TRACE("direction " + std::to_string(d));
        const BodyControlSample key_sample = KeyboardSample(key_dirs[d]);
        PadRig rig;
        rig.backend.Stick(stick_dirs[d][0], stick_dirs[d][1]);
        rig.HoldBinding(InputAction::Melee);
        const GamepadFrame frame = rig.Poll();
        const BodyControlSample pad_sample = Luminumbra::Client::BodySampleFromGamepad(frame);
        EXPECT_EQ(SampleBytes(pad_sample), SampleBytes(key_sample));

        const BodyMotion key_motion = Luminumbra::Client::ComposeBodyMotion(key_sample);
        const BodyMotion pad_motion = Luminumbra::Client::ComposeBodyMotion(pad_sample);
        const auto key_sector = Luminumbra::Client::BodySectorFromMotion(
            key_motion.axes[Axis(body::BodyAxis::Strafe)],
            key_motion.axes[Axis(body::BodyAxis::Forward)]);
        const auto pad_sector = Luminumbra::Client::BodySectorFromMotion(
            pad_motion.axes[Axis(body::BodyAxis::Strafe)],
            pad_motion.axes[Axis(body::BodyAxis::Forward)]);
        EXPECT_EQ(key_sector, d + 1);
        EXPECT_EQ(pad_sector, key_sector);
        key_sectors.insert(key_sector);
        pad_sectors.insert(pad_sector);

        const auto edges = PressedEdges(frame.pressed, pad_motion);
        ASSERT_EQ(edges.size(), 1u);
        EXPECT_EQ(edges[0].verb, body::verbs::kMelee);
        EXPECT_EQ(edges[0].sector, key_sector);
        body::BodyEdge sealed = edges[0];
        sealed.sequence = 1; // the capture assigns sequences; the payload is what is checked
        EXPECT_TRUE(body::ValidateEdge(sealed).ok());
    }
    EXPECT_EQ(key_sectors.size(), 8u);
    EXPECT_EQ(pad_sectors.size(), 8u);
    {
        const auto edge = Luminumbra::Client::MakeBodyEdge(
            InputAction::Melee, body::EdgeDirection::Down, BodyMotion{});
        if (!edge.has_value()) {
            FAIL() << "melee has no edge";
        }
        EXPECT_EQ(edge->sector, 1) << "a standing melee strikes forward";
    }

    // 4. Pace: a lone stick keeps its radius as pace and the walk level applies once. A
    //    three-quarter stick at full level equals a key at the three-quarter level, and a
    //    full stick plus a key never exceeds full pace.
    {
        PadRig rig;
        rig.backend.Stick(0.0f, 0.8f); // 0.75 after the 0.2 radial dead zone
        const BodyControlSample pad_sample = Luminumbra::Client::BodySampleFromGamepad(rig.Poll());
        const BodyControlSample key_sample = KeyboardSample({GLFW_KEY_W});
        EXPECT_EQ(SampleBytes(pad_sample, 3), SampleBytes(key_sample, 2));
        EXPECT_EQ(Luminumbra::Client::ComposeBodyMotion(pad_sample, 3).pace, 49151);
        EXPECT_EQ(Luminumbra::Client::ComposeBodyMotion(key_sample, 1).pace, 32768);

        PadRig full;
        full.backend.Stick(0.0f, 1.0f);
        const BodyControlSample full_sample =
            Luminumbra::Client::BodySampleFromGamepad(full.Poll());
        EXPECT_EQ(SampleBytes(full_sample, 1), SampleBytes(key_sample, 1));
        BodyControlSample both = key_sample;
        both.stick_y = full_sample.stick_y;
        EXPECT_EQ(Luminumbra::Client::ComposeBodyMotion(both).pace, 65535);
        EXPECT_EQ(Luminumbra::Client::ComposeBodyMotion(both, 1).pace, 32768);
        // Sprint is a held bit, not a second pace modifier.
        const BodyControlSample sprint = KeyboardSample({GLFW_KEY_W, GLFW_KEY_LEFT_SHIFT});
        EXPECT_EQ(Luminumbra::Client::ComposeBodyMotion(sprint, 1).pace, 32768);
        EXPECT_EQ(Luminumbra::Client::ComposeBodyHeld(sprint.active), body::kHeldSprint);
    }

    // 5. Lean: keyboard E equals the left bumper plus a full right trigger, the analog lean is
    //    the signed trigger difference, and the lean chord never fires Use (or the legacy
    //    shutter and descent bindings that share those buttons).
    {
        PadRig rig;
        rig.HoldBinding(InputAction::LeanRight);
        const GamepadFrame frame = rig.Poll();
        EXPECT_FLOAT_EQ(frame.lean, 1.0f);
        EXPECT_FALSE(frame.pressed.test(Idx(InputAction::Use)));
        EXPECT_FALSE(frame.held.test(Idx(InputAction::Use)));
        EXPECT_FALSE(frame.pressed.test(Idx(InputAction::Shutter)));
        EXPECT_FALSE(frame.held.test(Idx(InputAction::NoclipDown)));
        const BodyControlSample pad_sample = Luminumbra::Client::BodySampleFromGamepad(frame);
        const BodyMotion pad_motion = Luminumbra::Client::ComposeBodyMotion(pad_sample);
        EXPECT_EQ(IntentBytes(pad_motion,
                              Luminumbra::Client::ComposeBodyHeld(pad_sample.active),
                              {},
                              PressedEdges(frame.pressed, pad_motion)),
                  SampleBytes(KeyboardSample({GLFW_KEY_E})));

        // Releasing the bumper with the trigger still held never replays a press.
        rig.backend.Release(GamepadButton::LeftBumper);
        const GamepadFrame after = rig.Poll();
        EXPECT_FALSE(after.pressed.test(Idx(InputAction::Use)));
        EXPECT_TRUE(after.held.test(Idx(InputAction::Use)));
        EXPECT_FLOAT_EQ(after.lean, 0.0f);
    }
    {
        PadRig rig;
        rig.backend.Hold(GamepadButton::LeftBumper);
        rig.backend.Hold(GamepadButton::RightTrigger, 0.5f);
        rig.backend.Hold(GamepadButton::LeftTrigger, 0.2f);
        const GamepadFrame frame = rig.Poll();
        EXPECT_FLOAT_EQ(frame.lean, frame.right_trigger - frame.left_trigger);
        EXPECT_GT(frame.lean, 0.0f);
        EXPECT_LT(frame.lean, 1.0f);
        EXPECT_FALSE(frame.held.test(Idx(InputAction::NoclipDown))) << "lean engages the chord";
        EXPECT_TRUE(frame.pressed.none());
        const BodyMotion motion =
            Luminumbra::Client::ComposeBodyMotion(Luminumbra::Client::BodySampleFromGamepad(frame));
        EXPECT_EQ(motion.axes[Axis(body::BodyAxis::Lean)],
                  Luminumbra::Client::QuantizeBodyAxis(frame.lean));

        rig.backend.Hold(GamepadButton::LeftTrigger, 1.0f);
        rig.backend.Hold(GamepadButton::RightTrigger, 0.0f);
        const GamepadFrame left = rig.Poll();
        EXPECT_FLOAT_EQ(left.lean, -1.0f);
        EXPECT_FALSE(left.pressed.test(Idx(InputAction::Aim)));
    }
    {
        // Without the bumper the triggers are the plain Use and Aim bindings and lean is 0.
        PadRig rig;
        rig.backend.Hold(GamepadButton::RightTrigger);
        const GamepadFrame frame = rig.Poll();
        EXPECT_FLOAT_EQ(frame.lean, 0.0f);
        EXPECT_TRUE(frame.pressed.test(Idx(InputAction::Use)));
        EXPECT_FALSE(frame.pressed.test(Idx(InputAction::LeanRight)));
    }

    // 6. Look: thirty mouse pixels at the default sensitivity equal a full right stick held for
    //    one 1/30 s tick at the legacy pad rate (3 degrees, 768 units), deltas sum, and each is
    //    consumed once.
    {
        const Luminumbra::Client::BodyBindingConfig config;
        BodyLookAccumulator mouse;
        mouse.AddMouse(10.0, -5.0, config.mouse_degrees_per_pixel);
        mouse.AddMouse(20.0, -25.0, config.mouse_degrees_per_pixel);
        // One full stick axis at a time: a diagonal is clipped to the unit circle.
        BodyLookAccumulator stick;
        PadRig rig;
        for (const auto& [x, y] : {std::pair{1.0f, 0.0f}, std::pair{0.0f, -1.0f}}) {
            rig.backend.Look(x, y);
            const GamepadFrame frame = rig.Poll();
            stick.AddStick(frame.look_x, frame.look_y, config.stick_degrees_per_second, 1.0 / 60.0);
            stick.AddStick(frame.look_x, frame.look_y, config.stick_degrees_per_second, 1.0 / 60.0);
        }
        const BodyLookAccumulator::Delta mouse_look = mouse.Take();
        const BodyLookAccumulator::Delta stick_look = stick.Take();
        EXPECT_EQ(mouse_look.yaw, 768);
        EXPECT_EQ(mouse_look.pitch, -768);
        EXPECT_EQ(IntentBytes(BodyMotion{}, 0, mouse_look),
                  IntentBytes(BodyMotion{}, 0, stick_look));
        const BodyLookAccumulator::Delta again = mouse.Take();
        EXPECT_EQ(again.yaw, 0);
        EXPECT_EQ(again.pitch, 0);
        // A huge flick clamps to the per-tick limit and the excess is not replayed.
        mouse.AddMouse(10000.0, 0.0, config.mouse_degrees_per_pixel);
        EXPECT_EQ(mouse.Take().yaw, body::kLookDeltaMax);
        EXPECT_EQ(mouse.Take().yaw, 0);
    }

    // 7. Hold or toggle: a toggled action latches on its press and ignores its release.
    {
        Luminumbra::Client::BodyToggleLatch latch;
        BodyActionSet toggle;
        toggle.set(Idx(InputAction::Aim));
        toggle.set(Idx(InputAction::Jump)); // not toggleable: stays a press
        BodyActionSet held;
        BodyActionSet pressed;
        held.set(Idx(InputAction::Aim));
        pressed.set(Idx(InputAction::Aim));
        EXPECT_TRUE(latch.Apply(held, pressed, toggle).test(Idx(InputAction::Aim)));
        EXPECT_TRUE(latch.Apply({}, {}, toggle).test(Idx(InputAction::Aim)));
        EXPECT_FALSE(latch.Apply(held, pressed, toggle).test(Idx(InputAction::Aim)));
        BodyActionSet jump;
        jump.set(Idx(InputAction::Jump));
        EXPECT_TRUE(latch.Apply(jump, jump, toggle).test(Idx(InputAction::Jump)));
        EXPECT_FALSE(latch.Apply({}, {}, toggle).test(Idx(InputAction::Jump)));
        EXPECT_TRUE(latch.Apply(held, pressed, {}).test(Idx(InputAction::Aim)));
        EXPECT_FALSE(latch.Apply({}, {}, {}).test(Idx(InputAction::Aim)));
    }
}

} // namespace
