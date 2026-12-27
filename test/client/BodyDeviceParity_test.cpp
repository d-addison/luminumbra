// Device parity for the body intent contract.
//
// Reach: every manual verb, direction, chord, toggle, trim, bank and vertical input has a
// keyboard key and a gamepad binding, and matched keyboard and gamepad input (axes, signed
// trigger lean, mouse and integrated stick look, one pace modifier) produce the same intent
// bytes.
//
// Ownership: the production GLFW callbacks feed BodyCapture in poll order. A rapid press and
// release inside one tick keeps both edges, feedback is immediate, and focus loss, capture,
// rebind and pad disconnect release every control exactly once without replaying anything
// pressed or dismissed while gameplay did not own input. The free camera, farming and
// screen dismissal keep their local owners.

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include "app/ClientAppContext.h"
#include "app/InputCallbacks.h"
#include "app/UiInputRouter.h"
#include "app/WindowModeControls.h"
#include "debug/DeveloperConsole.h"
#include "input/GamepadGate.h"
#include "input/GamepadInput.h"
#include "luminumbra_common/body/BodyCodec.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "player/BodyBindings.h"
#include "player/BodyCapture.h"
#include "player/InputActions.h"
#include "player/LocalBodyHost.h"
#include "rendering/Camera.h"
#include "ui/Rml_UIManager.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace body = luminumbra::body;
using Luminumbra::Client::BodyActionSet;
using Luminumbra::Client::BodyCapture;
using Luminumbra::Client::BodyCaptureFeedback;
using Luminumbra::Client::BodyCaptureFeedbackKind;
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
BodyActionSet KeyboardActive(const std::vector<int>& keys) {
    BodyActionSet active;
    for (const auto& def : kInputActionDefs) {
        if (std::find(keys.begin(), keys.end(), def.default_key) != keys.end())
            active.set(Idx(def.action));
    }
    return active;
}

BodyControlSample KeyboardSample(const std::vector<int>& keys) {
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

// The feedback record a capture event is expected to report.
BodyCaptureFeedback Fb(BodyCaptureFeedbackKind kind,
                       InputAction action,
                       std::uint32_t sequence,
                       body::EdgeReason reason = body::EdgeReason::None) {
    return {kind, action, sequence, reason};
}

// The verb, direction and sequence of an edge, for readable comparisons.
struct EdgeId {
    InputAction action;
    body::EdgeDirection direction;
    std::uint32_t sequence;
};

void ExpectEdges(const std::vector<body::BodyEdge>& edges,
                 std::initializer_list<EdgeId> expected,
                 const char* where) {
    ASSERT_EQ(edges.size(), expected.size()) << where;
    std::size_t i = 0;
    for (const EdgeId& id : expected) {
        const body::VerbSpec* spec = Luminumbra::Client::BodyVerbSpec(id.action);
        if (spec == nullptr) {
            FAIL() << where << ": " << Name(id.action) << " is not a verb";
        }
        const body::BodyEdge& edge = edges[i++];
        EXPECT_EQ(edge.verb_namespace, spec->verb_namespace) << where << " edge " << i;
        EXPECT_EQ(edge.verb, spec->verb) << where << " edge " << i << " " << Name(id.action);
        EXPECT_EQ(edge.direction, id.direction) << where << " edge " << i;
        EXPECT_EQ(edge.sequence, id.sequence) << where << " edge " << i;
        EXPECT_TRUE(body::ValidateEdge(edge).ok()) << where << " edge " << i;
    }
}

class BodyDeviceParity : public testing::Test {
protected:
    void TearDown() override {
        player_.reset();
        if (window_)
            glfwDestroyWindow(window_);
        if (glfw_ready_)
            glfwTerminate();
    }

    // The production callbacks on a hidden window, with the body sink installed. Mirrors
    // the one-shot capture fixture in this executable.
    void OpenCallbacks() {
        glfw_ready_ = glfwInit() == GLFW_TRUE;
        ASSERT_TRUE(glfw_ready_) << "glfwInit failed";
        glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        window_ = glfwCreateWindow(64, 64, "body_device_parity_test", nullptr, nullptr);
        ASSERT_NE(window_, nullptr);

        Luminumbra::Client::Debug::DeveloperHost host;
        host.renderer_available = [] {
            return Luminumbra::Client::Debug::Availability{};
        };
        host.execute = [](const std::string&, const Luminumbra::Client::Debug::CommandArguments&) {
            return Luminumbra::Client::Debug::CommandResult{};
        };
        host.shader_names = [] {
            return std::vector<std::string>{"all"};
        };
        host.save = [] {
            return true;
        };
        console_.Initialize(std::move(host));

        camera_ = std::make_unique<Luminumbra::Rendering::Camera>();
        body::BodyState initial;
        initial.key = {body::BodyKind::Avatar, 7, 1};
        initial.session_epoch = 1;
        initial.control_epoch = 1;
        player_ = std::make_unique<Luminumbra::Client::LocalBodyHost>(*camera_, initial);

        bindings_.app = &app_;
        bindings_.router = &router_;
        bindings_.developerConsole = &console_;
        bindings_.in_world = true;
        bindings_.window_focused = true;
        bindings_.systemConfig = &config_;
        bindings_.windowState = &windowState_;
        bindings_.camera = &camera_;
        bindings_.uiManager = &uiManager_;
        bindings_.bodyCapture = &capture_;
        glfwSetWindowUserPointer(window_, &bindings_);

        Luminumbra::Client::App::RefreshInputOwnership(window_);
        ASSERT_EQ(router_.Owner(), Luminumbra::Client::App::InputOwner::Gameplay);
        ASSERT_TRUE(capture_.Open());
    }

    // Hands the callbacks to the live player. The bare capture then receives nothing.
    void UsePlayer() {
        bindings_.localBody = player_.get();
        Luminumbra::Client::App::RefreshInputOwnership(window_);
        ASSERT_TRUE(player_->GameplayAllowed());
    }

    void Key(int key, int action) {
        Luminumbra::Client::App::key_callback(window_, key, 0, action, 0);
    }
    void Tap(int key) {
        Key(key, GLFW_PRESS);
        Key(key, GLFW_RELEASE);
    }
    void Mouse(int button, int action) {
        Luminumbra::Client::App::mouse_button_callback(window_, button, action, 0);
    }
    void Cursor(double x, double y) {
        Luminumbra::Client::App::mouse_callback(window_, x, y);
    }
    void Focus(bool focused) {
        Luminumbra::Client::App::window_focus_callback(window_, focused ? 1 : 0);
    }
    // The main loop refreshes ownership once after glfwPollEvents returns.
    void EndOfBatch() {
        Luminumbra::Client::App::RefreshInputOwnership(window_);
    }
    Luminumbra::Client::Input::GamepadGate Gate() const {
        return Luminumbra::Client::Input::MakeGamepadGate(router_);
    }
    body::BodyIntentV1 Seal() {
        ++tick_;
        const Luminumbra::Client::BodyIntentHeader header{
            1,
            body::BodyKey{body::BodyKind::Avatar, 7, 1},
            1,
            tick_,
            static_cast<std::uint32_t>(tick_)};
        body::BodyIntentV1 intent = capture_.Seal(header);
        std::vector<std::uint8_t> bytes;
        const body::CodecResult result = body::EncodeIntent(intent, bytes);
        EXPECT_TRUE(result.ok()) << "sealed intent refused field " << result.field;
        return intent;
    }
    static int KeyOf(InputAction action) {
        return kInputActionDefs[Idx(action)].default_key;
    }

    bool glfw_ready_ = false;
    GLFWwindow* window_ = nullptr;
    Luminumbra::Client::App::ClientAppContext app_;
    Luminumbra::Client::App::UiInputRouter router_;
    Luminumbra::Client::Debug::DeveloperConsole console_;
    luminumbra::core::SystemConfig config_;
    Luminumbra::Client::App::WindowState windowState_;
    std::unique_ptr<Luminumbra::Rendering::Camera> camera_;
    std::unique_ptr<Luminumbra::Client::LocalBodyHost> player_;
    std::unique_ptr<Luminumbra::Client::Rml_UIManager> uiManager_;
    Luminumbra::Client::App::InputCallbackBindings bindings_;
    BodyCapture capture_;
    std::uint64_t tick_ = 0;
};

TEST_F(BodyDeviceParity, EveryBodyActionIsReachable) {
    const GamepadBindings defaults = GamepadBindings::Defaults();
    // The body vocabulary is complete: every pinned verb, held bit, axis sign and pace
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
            // Several actions have no key until the player picks one.
            if (j != i && kInputActionDefs[i].default_key != GLFW_KEY_UNKNOWN) {
                EXPECT_NE(kInputActionDefs[i].default_key, kInputActionDefs[j].default_key)
                    << "shares a key with " << kInputActionDefs[j].name;
            }
        }
    }
}

TEST_F(BodyDeviceParity, PadBindingsMatchKeyboardKeys) {
    // Each body action fires from its pad binding (chords included) with the same body
    //    contribution as its keyboard key, and never fires another verb on the way.
    for (std::size_t i = 0; i < kInputActionCount; ++i) {
        const auto action = static_cast<InputAction>(i);
        if (!IsBodyAction(action) || PadMovesByStick(action))
            continue;
        SCOPED_TRACE(Name(action));
        PadRig rig;
        rig.pad.SetModeContext({.swimming = action == InputAction::NoclipUp});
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
            const int sign =
                axis == Axis(body::BodyAxis::Lean) ? -meaning.axis_sign : meaning.axis_sign;
            EXPECT_EQ(pad_motion.axes[axis], sign * body::kAxisMax);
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
}

TEST_F(BodyDeviceParity, MovementSectorsMatch) {
    // Movement: matched keyboard keys and stick positions give the same bytes, all eight
    //    sectors are distinct on both devices, and a melee press carries that sector.
    constexpr float kDiagonal = 0.70710677f;
    const auto key_dirs = std::to_array<std::vector<int>>({{GLFW_KEY_W},
                                                           {GLFW_KEY_W, GLFW_KEY_D},
                                                           {GLFW_KEY_D},
                                                           {GLFW_KEY_S, GLFW_KEY_D},
                                                           {GLFW_KEY_S},
                                                           {GLFW_KEY_S, GLFW_KEY_A},
                                                           {GLFW_KEY_A},
                                                           {GLFW_KEY_W, GLFW_KEY_A}});
    const auto stick_dirs = std::to_array<std::array<float, 2>>({{0.0f, 1.0f},
                                                                 {kDiagonal, kDiagonal},
                                                                 {1.0f, 0.0f},
                                                                 {kDiagonal, -kDiagonal},
                                                                 {0.0f, -1.0f},
                                                                 {-kDiagonal, -kDiagonal},
                                                                 {-1.0f, 0.0f},
                                                                 {-kDiagonal, kDiagonal}});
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
}

TEST_F(BodyDeviceParity, PaceMatches) {
    // Pace: a lone stick keeps its radius as pace and the walk level applies once. A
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
}

TEST_F(BodyDeviceParity, LeanMatches) {
    // Lean: keyboard E equals the left bumper plus a full right trigger, the analog lean is
    //    the signed trigger difference, and the lean chord never fires Use (or the legacy
    //    screenshot and descent bindings that share those buttons).
    {
        PadRig rig;
        rig.HoldBinding(InputAction::LeanRight);
        const GamepadFrame frame = rig.Poll();
        EXPECT_FLOAT_EQ(frame.lean, 1.0f);
        EXPECT_FALSE(frame.pressed.test(Idx(InputAction::Use)));
        EXPECT_FALSE(frame.held.test(Idx(InputAction::Use)));
        EXPECT_FALSE(frame.pressed.test(Idx(InputAction::Screenshot)));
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
        EXPECT_FALSE(after.held.test(Idx(InputAction::Use)));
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
                  Luminumbra::Client::QuantizeBodyAxis(-frame.lean));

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
}

TEST_F(BodyDeviceParity, LookMatches) {
    // Look: thirty mouse pixels at the default sensitivity equal a full right stick held for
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
        EXPECT_EQ(mouse_look.yaw, -768);
        EXPECT_EQ(mouse_look.pitch, -768);
        EXPECT_EQ(IntentBytes(BodyMotion{}, 0, mouse_look),
                  IntentBytes(BodyMotion{}, 0, stick_look));
        const BodyLookAccumulator::Delta again = mouse.Take();
        EXPECT_EQ(again.yaw, 0);
        EXPECT_EQ(again.pitch, 0);
        // A huge flick clamps to the per-tick limit and the excess is not replayed.
        mouse.AddMouse(10000.0, 0.0, config.mouse_degrees_per_pixel);
        EXPECT_EQ(mouse.Take().yaw, -body::kLookDeltaMax);
        EXPECT_EQ(mouse.Take().yaw, 0);
    }
}

TEST_F(BodyDeviceParity, ToggledHoldsLatch) {
    // Hold or toggle: a toggled action latches on its press and ignores its release.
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

TEST_F(BodyDeviceParity, PadDisconnectPreservesKeyboardAndMouseToggles) {
    Luminumbra::Client::BodyBindingConfig config;
    config.toggle.set(Idx(InputAction::Sprint));
    config.toggle.set(Idx(InputAction::Aim));
    BodyCapture capture(config);
    capture.OnKey(GLFW_KEY_LEFT_SHIFT, GLFW_PRESS);
    capture.OnKey(GLFW_KEY_LEFT_SHIFT, GLFW_RELEASE);
    capture.OnMouseButton(GLFW_MOUSE_BUTTON_RIGHT, GLFW_PRESS);
    capture.OnMouseButton(GLFW_MOUSE_BUTTON_RIGHT, GLFW_RELEASE);
    PadRig rig;
    rig.backend.Hold(GamepadButton::RightTrigger);
    capture.OnGamepadFrame(rig.Poll(), 0.016);
    ASSERT_TRUE(capture.Active().test(Idx(InputAction::Use)));
    rig.backend.Disconnect();
    capture.OnGamepadFrame(rig.Poll(), 0.016);
    EXPECT_FALSE(capture.Active().test(Idx(InputAction::Use)));
    EXPECT_TRUE(capture.Active().test(Idx(InputAction::Sprint)));
    EXPECT_TRUE(capture.Active().test(Idx(InputAction::Aim)));
    capture.OnFocus(false);
    EXPECT_TRUE(capture.Active().none());
}

TEST_F(BodyDeviceParity, PadLossReleasesEveryToggleOnceEvenAfterButtonRelease) {
    for (const auto& def : kInputActionDefs) {
        const auto action = def.action;
        if (!Luminumbra::Client::BodyToggleable(action))
            continue;
        SCOPED_TRACE(def.name);
        for (const bool released : {false, true}) {
            SCOPED_TRACE(released);
            Luminumbra::Client::BodyBindingConfig config;
            config.toggle.set(Idx(action));
            BodyCapture capture(config);
            capture.SetTarget(body::BodyKey{body::BodyKind::Avatar, 2, 1}, std::nullopt);
            PadRig rig;
            rig.HoldBinding(action);
            capture.OnGamepadFrame(rig.Poll(), 0.016);
            const auto down = capture.Seal({});
            ASSERT_TRUE(capture.Active().test(Idx(action)));
            const auto bit = Luminumbra::Client::BodyMeaning(action).held_bit;
            EXPECT_EQ(down.held, bit);
            if (Luminumbra::Client::BodyVerbSpec(action))
                ExpectEdges(down.edges, {{action, body::EdgeDirection::Down, 1}}, "latched");
            if (released) {
                rig.backend.state.buttons.reset();
                rig.backend.state.axes = {};
                capture.OnGamepadFrame(rig.Poll(), 0.016);
                ASSERT_TRUE(capture.Active().test(Idx(action)));
                EXPECT_TRUE(capture.Seal({}).edges.empty());
                rig.backend.Connect(2); // a replacement between polls also loses the old pad
            } else {
                rig.backend.Disconnect();
            }
            const auto lost = rig.Poll();
            ASSERT_TRUE(lost.disconnected_event);
            capture.OnGamepadFrame(lost, 0.016);
            const auto up = capture.Seal({});
            EXPECT_FALSE(capture.Active().test(Idx(action)));
            EXPECT_EQ(up.held, 0u);
            if (Luminumbra::Client::BodyVerbSpec(action))
                ExpectEdges(up.edges, {{action, body::EdgeDirection::Up, 2}}, "device lost");
            capture.OnGamepadFrame(rig.Poll(), 0.016);
            EXPECT_TRUE(capture.Seal({}).edges.empty());
        }
    }
}

TEST_F(BodyDeviceParity, RebindingKeysKeepsMouseAndPadTogglesWithTheirOwners) {
    Luminumbra::Client::BodyBindingConfig config;
    for (auto action : {InputAction::Guard, InputAction::Aim, InputAction::Sprint})
        config.toggle.set(Idx(action));
    BodyCapture capture(config);
    capture.OnMouseButton(GLFW_MOUSE_BUTTON_RIGHT, GLFW_PRESS);
    capture.OnMouseButton(GLFW_MOUSE_BUTTON_RIGHT, GLFW_RELEASE);
    capture.OnKey(GLFW_KEY_LEFT_SHIFT, GLFW_PRESS);
    capture.OnKey(GLFW_KEY_LEFT_SHIFT, GLFW_RELEASE);
    PadRig rig;
    rig.HoldBinding(InputAction::Guard);
    capture.OnGamepadFrame(rig.Poll(), 0.016);
    rig.backend.state.buttons.reset();
    capture.OnGamepadFrame(rig.Poll(), 0.016);
    ASSERT_EQ(capture.Seal({}).held, body::kHeldGuard | body::kHeldAim | body::kHeldSprint);
    capture.Rebind(BodyCapture::DefaultKeys());
    EXPECT_EQ(capture.Seal({}).held, body::kHeldGuard | body::kHeldAim);
    rig.backend.Disconnect();
    capture.OnGamepadFrame(rig.Poll(), 0.016);
    EXPECT_EQ(capture.Seal({}).held, body::kHeldAim);
}

TEST_F(BodyDeviceParity, OverlappingHoldsEndWithTheirStartingDevice) {
    const int key_guard = KeyOf(InputAction::Guard);
    for (const bool pad_first : {false, true}) {
        BodyCapture capture;
        PadRig rig;
        rig.HoldBinding(InputAction::Guard);
        if (!pad_first)
            capture.OnKey(key_guard, GLFW_PRESS);
        capture.OnGamepadFrame(rig.Poll(), 0.016);
        if (pad_first)
            capture.OnKey(key_guard, GLFW_PRESS);
        ExpectEdges(capture.Seal({}).edges,
                    {{InputAction::Guard, body::EdgeDirection::Down, 1}},
                    "first press");
        rig.backend.Disconnect();
        capture.OnGamepadFrame(rig.Poll(), 0.016);
        const auto lost = capture.Seal({});
        EXPECT_EQ(lost.held, pad_first ? 0u : body::kHeldGuard);
        if (pad_first)
            ExpectEdges(lost.edges, {{InputAction::Guard, body::EdgeDirection::Up, 2}}, "pad");
        else
            EXPECT_TRUE(lost.edges.empty());
        capture.OnKey(key_guard, GLFW_RELEASE);
        const auto released = capture.Seal({});
        if (pad_first)
            EXPECT_TRUE(released.edges.empty());
        else
            ExpectEdges(
                released.edges, {{InputAction::Guard, body::EdgeDirection::Up, 2}}, "keyboard");
        capture.OnKey(key_guard, GLFW_PRESS);
        EXPECT_EQ(capture.Seal({}).held, body::kHeldGuard);
    }
}

TEST_F(BodyDeviceParity, ControllerBackLeavesDeveloperCaptureBeforeClosingConsole) {
    namespace App = Luminumbra::Client::App;
    OpenCallbacks();
    if (HasFatalFailure())
        return;
    App::SetGamePaused(window_, true);
    Tap(GLFW_KEY_F1);
    ASSERT_TRUE(console_.IsOpen());
    const auto original = console_.Bindings().Get("console.toggle");
    console_.BeginRebind("console.toggle");
    ASSERT_TRUE(console_.IsCapturing());
    EndOfBatch();
    ASSERT_EQ(router_.NavigationOwner(), App::InputOwner::Unfocused);
    PadRig rig;
    const auto poll = [&] {
        rig.pad.Poll(Gate());
        App::DispatchUiNavigation(window_, rig.pad);
    };
    rig.backend.Hold(GamepadButton::B);
    poll();
    ASSERT_FALSE(console_.IsCapturing());
    EXPECT_EQ(console_.Bindings().Get("console.toggle"), original);
    EXPECT_EQ(router_.NavigationOwner(), App::InputOwner::Developer);
    poll();
    EXPECT_TRUE(console_.IsOpen());
    rig.backend.Release(GamepadButton::B);
    poll();
    rig.backend.Hold(GamepadButton::B);
    poll();
    EXPECT_FALSE(console_.IsOpen());
    EXPECT_TRUE(app_.hud.paused);
    EXPECT_EQ(router_.NavigationOwner(), App::InputOwner::RmlUi);
}

TEST_F(BodyDeviceParity, ControllerBackRestoresPauseBeforeReturningToPlay) {
    OpenCallbacks();
    if (HasFatalFailure())
        return;
    UsePlayer();
    if (HasFatalFailure())
        return;
    PadRig rig;
    const auto poll = [&] {
        const auto frame = rig.pad.Poll(Gate());
        EXPECT_TRUE(frame.pressed.none());
        EXPECT_TRUE(frame.held.none());
        Luminumbra::Client::App::DispatchUiNavigation(window_, rig.pad);
    };
    Tap(GLFW_KEY_ESCAPE);
    const auto pause = router_.Contexts().Focused();
    Tap(GLFW_KEY_F1);
    ASSERT_TRUE(console_.IsOpen());
    rig.backend.Hold(GamepadButton::B);
    poll();
    EXPECT_FALSE(console_.IsOpen());
    EXPECT_TRUE(app_.hud.paused);
    EXPECT_EQ(router_.Contexts().Focused(), pause);
    poll();
    EXPECT_TRUE(app_.hud.paused);
    rig.backend.Release(GamepadButton::B);
    poll();
    rig.backend.Hold(GamepadButton::B);
    poll();
    EXPECT_FALSE(app_.hud.paused);
    EXPECT_TRUE(router_.GameplayAllowed());
    poll();
    EXPECT_TRUE(player_->TakeFeedback().empty());
    EXPECT_TRUE(player_->Dispatch(1, [](const auto& intent) { return intent.edges.empty(); }));
}

// Farming and the free camera keep their local owners; the free camera takes every key.
TEST_F(BodyDeviceParity, LocalOwnersKeepTheirCommands) {
    OpenCallbacks();
    if (HasFatalFailure())
        return;
    UsePlayer();
    if (HasFatalFailure())
        return;
    auto& commands = player_->Commands();
    const int key_jump = KeyOf(InputAction::Jump);
    Tap(KeyOf(InputAction::FarmPlant));
    Tap(KeyOf(InputAction::FarmHarvest));
    EXPECT_EQ(commands.TakeFarming().count(), 2u);
    EXPECT_TRUE(player_->TakeFeedback().empty()) << "farm keys emit no body edges";
    auto& view = app_.hud.freeCamera;
    Tap(KeyOf(InputAction::ToggleFreeCamera));
    ASSERT_TRUE(view.active());
    Mouse(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS);
    Mouse(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE);
    Tap(KeyOf(InputAction::Screenshot));
    EXPECT_TRUE(view.TakeScreenshotRequest());
    Tap(key_jump);
    EXPECT_TRUE(player_->TakeFeedback().empty()) << "the free camera owns both hands and motion";
    Tap(KeyOf(InputAction::ToggleFreeCamera));
    ASSERT_FALSE(view.active());
    Tap(key_jump);
    EXPECT_EQ(player_->TakeFeedback(),
              (std::vector<BodyCaptureFeedback>{
                  Fb(BodyCaptureFeedbackKind::Pending, InputAction::Jump, 1)}))
        << "a fresh jump works after leaving the free camera";
}

TEST_F(BodyDeviceParity, DpiAndResizeReleaseASealedMouseHoldOnce) {
    OpenCallbacks();
    if (HasFatalFailure())
        return;
    Mouse(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS);
    ExpectEdges(Seal().edges, {{InputAction::Use, body::EdgeDirection::Down, 1}}, "held");
    Luminumbra::Client::App::content_scale_callback(window_, 1.5f, 2.0f);
    EXPECT_FLOAT_EQ(router_.Contexts().Settings().dpi_x, 1.5f);
    EXPECT_TRUE(router_.Contexts().TakeReleasedButtons().test(GLFW_MOUSE_BUTTON_LEFT));
    Luminumbra::Client::App::framebuffer_size_callback(window_, 1920, 1080);
    ExpectEdges(Seal().edges, {{InputAction::Use, body::EdgeDirection::Up, 2}}, "DPI release");
    Mouse(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS);
    EXPECT_TRUE(Seal().edges.empty());
    Mouse(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE);
    Mouse(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS);
    ExpectEdges(Seal().edges, {{InputAction::Use, body::EdgeDirection::Down, 3}}, "fresh press");
    Luminumbra::Client::App::framebuffer_size_callback(window_, 800, 600);
    ExpectEdges(Seal().edges, {{InputAction::Use, body::EdgeDirection::Up, 4}}, "resize release");
}

TEST_F(BodyDeviceParity, Ownership) {
    OpenCallbacks();
    if (HasFatalFailure())
        return;
    using Kind = BodyCaptureFeedbackKind;
    constexpr auto kDown = body::EdgeDirection::Down;
    constexpr auto kUp = body::EdgeDirection::Up;
    const int key_use = KeyOf(InputAction::Use);
    const int key_jump = KeyOf(InputAction::Jump);
    const int key_forward = KeyOf(InputAction::MoveForward);
    const int key_guard = KeyOf(InputAction::Guard);
    constexpr int kConsoleToggleKey = GLFW_KEY_F1;
    constexpr std::size_t kForward = Axis(body::BodyAxis::Forward);

    // 1. A rapid press and release inside one tick keeps both edges, in poll order, and
    //    reports Pending the moment the press arrives.
    Key(key_use, GLFW_PRESS);
    EXPECT_EQ(capture_.TakeFeedback(),
              (std::vector<BodyCaptureFeedback>{Fb(Kind::Pending, InputAction::Use, 1)}))
        << "pending feedback must be immediate";
    Key(key_use, GLFW_RELEASE);
    Key(key_use, GLFW_REPEAT); // a stray repeat never becomes a press
    Tap(key_jump);
    EndOfBatch();
    EXPECT_EQ(capture_.TakeFeedback(),
              (std::vector<BodyCaptureFeedback>{Fb(Kind::Released, InputAction::Use, 2),
                                                Fb(Kind::Pending, InputAction::Jump, 3)}));
    {
        const body::BodyIntentV1 intent = Seal();
        ExpectEdges(intent.edges,
                    {{InputAction::Use, kDown, 1},
                     {InputAction::Use, kUp, 2},
                     {InputAction::Jump, kDown, 3}},
                    "rapid tap");
        EXPECT_EQ(intent.held, 0u);
        EXPECT_TRUE(Seal().edges.empty()) << "a sealed edge is never sent twice";
    }

    // 2. Mouse look is summed in poll order and consumed once.
    Cursor(100.0, 100.0); // the first event after an ownership change only sets the origin
    Cursor(110.0, 95.0);
    Cursor(120.0, 70.0);
    {
        const body::BodyIntentV1 intent = Seal();
        EXPECT_EQ(intent.look_yaw, -512) << "20 px right at 0.1 degree per pixel";
        EXPECT_EQ(intent.look_pitch, 768) << "30 px up at 0.1 degree per pixel";
        const body::BodyIntentV1 next = Seal();
        EXPECT_EQ(next.look_yaw, 0);
        EXPECT_EQ(next.look_pitch, 0);
    }

    // 3. Capture opening in the same batch as a press: the unsealed press is withdrawn (it
    //    never fires, as with the legacy one-shot queue), the sealed hold is released once,
    //    and nothing pressed while the console owns input replays after it closes.
    Key(key_forward, GLFW_PRESS);
    Mouse(GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS);
    {
        const body::BodyIntentV1 intent = Seal();
        ExpectEdges(intent.edges, {{InputAction::Use, kDown, 4}}, "held use");
        EXPECT_EQ(intent.axes[kForward], body::kAxisMax);
    }
    (void)capture_.TakeFeedback();
    Key(key_jump, GLFW_PRESS);
    Key(kConsoleToggleKey, GLFW_PRESS);
    Key(kConsoleToggleKey, GLFW_RELEASE);
    EndOfBatch();
    ASSERT_TRUE(console_.IsOpen());
    EXPECT_FALSE(capture_.Open());
    EXPECT_EQ(capture_.TakeFeedback(),
              (std::vector<BodyCaptureFeedback>{Fb(Kind::Pending, InputAction::Jump, 5),
                                                Fb(Kind::Withdrawn, InputAction::Jump, 5),
                                                Fb(Kind::Released, InputAction::Use, 6)}));
    // While the console owns input: presses are blocked, releases of released keys are inert.
    Key(key_jump, GLFW_RELEASE);
    Tap(key_use);
    Key(key_guard, GLFW_PRESS);
    Mouse(GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE);
    Key(key_forward, GLFW_RELEASE);
    Cursor(400.0, 400.0);
    EndOfBatch();
    {
        const body::BodyIntentV1 intent = Seal();
        ExpectEdges(intent.edges, {{InputAction::Use, kUp, 6}}, "capture release");
        EXPECT_EQ(intent.axes[kForward], 0);
        EXPECT_EQ(intent.held, 0u);
        EXPECT_EQ(intent.look_yaw, 0);
    }
    Key(kConsoleToggleKey, GLFW_PRESS);
    Key(kConsoleToggleKey, GLFW_RELEASE);
    EndOfBatch();
    ASSERT_FALSE(console_.IsOpen());
    EXPECT_TRUE(capture_.Open());
    Key(key_guard, GLFW_RELEASE); // pressed during capture: its release stays inert
    EndOfBatch();
    {
        const body::BodyIntentV1 intent = Seal();
        EXPECT_TRUE(intent.edges.empty()) << "a blocked or withdrawn press must not replay";
        EXPECT_EQ(intent.held, 0u);
    }
    EXPECT_TRUE(capture_.TakeFeedback().empty());

    // 4. Focus loss releases once and quarantines until a fresh press.
    Key(key_forward, GLFW_PRESS);
    Key(key_guard, GLFW_PRESS);
    {
        const body::BodyIntentV1 intent = Seal();
        ExpectEdges(intent.edges, {{InputAction::Guard, kDown, 7}}, "guard");
        EXPECT_EQ(intent.held, body::kHeldGuard);
    }
    (void)capture_.TakeFeedback();
    Focus(false);
    EndOfBatch();
    EXPECT_EQ(capture_.TakeFeedback(),
              (std::vector<BodyCaptureFeedback>{Fb(Kind::Released, InputAction::Guard, 8)}))
        << "focus loss and the ownership change it causes release exactly once";
    Focus(true);
    EndOfBatch();
    Key(key_forward, GLFW_REPEAT);
    Key(key_guard, GLFW_REPEAT);
    {
        const body::BodyIntentV1 intent = Seal();
        ExpectEdges(intent.edges, {{InputAction::Guard, kUp, 8}}, "focus release");
        EXPECT_EQ(intent.axes[kForward], 0) << "a key held across focus loss stays quarantined";
        EXPECT_EQ(intent.held, 0u);
    }
    Key(key_forward, GLFW_RELEASE);
    Key(key_guard, GLFW_RELEASE);
    Key(key_forward, GLFW_PRESS);
    EXPECT_EQ(Seal().axes[kForward], body::kAxisMax) << "a fresh press ends the quarantine";

    // 5. Rebind releases the keyboard once; the old key is inert, the new key works.
    Key(key_guard, GLFW_PRESS);
    (void)Seal();
    (void)capture_.TakeFeedback();
    app_.hud.rebindCaptureAction = static_cast<int>(Idx(InputAction::Use));
    EndOfBatch();
    Key(GLFW_KEY_9, GLFW_PRESS);
    Key(GLFW_KEY_9, GLFW_RELEASE);
    EndOfBatch();
    ASSERT_EQ(app_.hud.rebindCaptureAction, -1);
    ASSERT_EQ(config_.keybind("Use", key_use), GLFW_KEY_9);
    EXPECT_EQ(capture_.TakeFeedback(),
              (std::vector<BodyCaptureFeedback>{Fb(Kind::Released, InputAction::Guard, 10)}));
    Key(key_forward, GLFW_RELEASE);
    Key(key_guard, GLFW_RELEASE);
    Tap(key_use);
    Tap(GLFW_KEY_9);
    {
        const body::BodyIntentV1 intent = Seal();
        ExpectEdges(intent.edges,
                    {{InputAction::Guard, kUp, 10},
                     {InputAction::Use, kDown, 11},
                     {InputAction::Use, kUp, 12}},
                    "rebind");
        EXPECT_EQ(intent.axes[kForward], 0);
    }
    // A direct rebind while a key is held releases it without withdrawing captured edges.
    Key(key_guard, GLFW_PRESS);
    capture_.Rebind(BodyCapture::DefaultKeys());
    ExpectEdges(Seal().edges,
                {{InputAction::Guard, kDown, 13}, {InputAction::Guard, kUp, 14}},
                "direct rebind");
    Key(key_guard, GLFW_RELEASE);
    (void)capture_.TakeFeedback();

    // 6. Pad disconnect releases pad-held controls once and keeps captured edges.
    PadRig rig;
    capture_.OnGamepadFrame(rig.pad.Poll(Gate()), 1.0 / 60.0); // adopt the router revision
    rig.backend.Hold(GamepadButton::RightTrigger);
    rig.backend.Stick(0.0f, 1.0f);
    capture_.OnGamepadFrame(rig.pad.Poll(Gate()), 1.0 / 60.0);
    EXPECT_EQ(capture_.TakeFeedback(),
              (std::vector<BodyCaptureFeedback>{Fb(Kind::Pending, InputAction::Use, 15)}));
    rig.backend.Disconnect();
    capture_.OnGamepadFrame(rig.pad.Poll(Gate()), 1.0 / 60.0);
    capture_.OnGamepadFrame(rig.pad.Poll(Gate()), 1.0 / 60.0);
    EXPECT_EQ(capture_.TakeFeedback(),
              (std::vector<BodyCaptureFeedback>{Fb(Kind::Released, InputAction::Use, 16)}));
    {
        const body::BodyIntentV1 intent = Seal();
        ExpectEdges(intent.edges,
                    {{InputAction::Use, kDown, 15}, {InputAction::Use, kUp, 16}},
                    "disconnect");
        EXPECT_EQ(intent.axes[kForward], 0);
    }

    // 7. Screen dismissal stays with the screen: the pad press that closes the pause menu never
    //    becomes a body press, even while it is still held after gameplay resumes.
    rig.backend.Connect();
    capture_.OnGamepadFrame(rig.pad.Poll(Gate()), 1.0 / 60.0);
    app_.hud.paused = true;
    EndOfBatch();
    EXPECT_FALSE(capture_.Open());
    rig.backend.Hold(GamepadButton::B);
    capture_.OnGamepadFrame(rig.pad.Poll(Gate()), 1.0 / 60.0);
    EXPECT_TRUE(rig.pad.NavigationPresses().test(static_cast<std::size_t>(GamepadButton::B)));
    app_.hud.paused = false;
    EndOfBatch();
    EXPECT_TRUE(capture_.Open());
    capture_.OnGamepadFrame(rig.pad.Poll(Gate()), 1.0 / 60.0);
    capture_.OnGamepadFrame(rig.pad.Poll(Gate()), 1.0 / 60.0);
    EXPECT_TRUE(Seal().edges.empty()) << "the dismissal press must not replay as a stance step";
    EXPECT_TRUE(capture_.TakeFeedback().empty());
    rig.backend.Release(GamepadButton::B);
    capture_.OnGamepadFrame(rig.pad.Poll(Gate()), 1.0 / 60.0);
    rig.backend.Hold(GamepadButton::B);
    capture_.OnGamepadFrame(rig.pad.Poll(Gate()), 1.0 / 60.0);
    ExpectEdges(Seal().edges, {{InputAction::Crouch, kDown, 17}}, "fresh pad press");
    rig.backend.Release(GamepadButton::B);
    capture_.OnGamepadFrame(rig.pad.Poll(Gate()), 1.0 / 60.0);
    (void)capture_.TakeFeedback();

    // 8. A fresh jump works after the pause menu closed.
    Tap(key_jump);
    EXPECT_EQ(capture_.TakeFeedback(),
              (std::vector<BodyCaptureFeedback>{Fb(Kind::Pending, InputAction::Jump, 18)}));
    (void)Seal();

    // 9. Capacity excess is refused visibly; nothing queued is evicted.
    for (int i = 0; i < 17; ++i)
        Tap(key_jump);
    const std::vector<BodyCaptureFeedback> burst = capture_.TakeFeedback();
    ASSERT_EQ(burst.size(), 17u);
    EXPECT_EQ(burst.back(), Fb(Kind::Refused, InputAction::Jump, 0, body::EdgeReason::Overflow));
    const body::BodyIntentV1 first = Seal();
    const body::BodyIntentV1 second = Seal();
    ASSERT_EQ(first.edges.size(), body::kMaxNewEdgesPerCommand);
    ASSERT_EQ(second.edges.size(), body::kMaxNewEdgesPerCommand);
    EXPECT_EQ(first.edges.front().sequence, 19u);
    EXPECT_EQ(second.edges.back().sequence, 34u);
    EXPECT_TRUE(Seal().edges.empty());
}

} // namespace
