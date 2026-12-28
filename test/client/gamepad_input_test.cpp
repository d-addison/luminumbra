// Gamepad seam contracts, headless through a fake backend:
//  (1) dead zones are radial, rescaled, and reject non-finite input;
//  (2) hot-plug: disconnect, reconnect and device swaps between polls;
//  (3) gamepad actions obey the keyboard ownership router: a capturing surface blocks
//      them, and nothing held or pressed through a capture ever replays when it closes;
//  (4) the GLFW backend's axis conversion matches the backend contract;
//  (5) a GLFW slot re-assigned to another pad between two polls is a new connection;
//  (6) GameInput v4 button masks, axes and connection changes obey the same contract.
#include "app/UiInputRouter.h"
#include "input/GameInputGamepadBackend.h"
#include "input/GamepadGate.h"
#include "input/GamepadInput.h"
#include "input/GlfwGamepadBackend.h"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <limits>
#include <set>
#include <string>

namespace Luminumbra::Client::Input {
namespace {
using App::UiInputOwnership;
using App::UiInputRouter;

constexpr std::size_t Idx(GamepadButton b) {
    return static_cast<std::size_t>(b);
}
constexpr std::size_t Idx(GamepadAxis a) {
    return static_cast<std::size_t>(a);
}
constexpr std::size_t Idx(InputAction a) {
    return static_cast<std::size_t>(a);
}

class FakeBackend final : public IGamepadBackend {
public:
    const char* Name() const override {
        return "fake";
    }
    GamepadRawState Poll() override {
        ++polls;
        return state;
    }
    void Connect(int device = 0) {
        state.connected = true;
        state.device_id = device;
    }
    void Disconnect() {
        state = {};
    }
    void Press(GamepadButton b) {
        state.buttons.set(Idx(b));
    }
    void Release(GamepadButton b) {
        state.buttons.reset(Idx(b));
    }
    void Axis(GamepadAxis a, float v) {
        state.axes[Idx(a)] = v;
    }
    GamepadRawState state;
    int polls = 0;
};

UiInputOwnership InWorld() {
    UiInputOwnership ownership;
    ownership.in_world = true;
    return ownership;
}

struct Rig {
    Rig()
        : pad(backend) {
        router.SetOwnership(InWorld());
        backend.Connect();
        Poll();
    }
    GamepadFrame Poll() {
        return pad.Poll(MakeGamepadGate(router));
    }
    void Own(const UiInputOwnership& ownership) {
        router.SetOwnership(ownership);
    }
    FakeBackend backend;
    UiInputRouter router;
    GamepadInput pad;
};

bool Pressed(const GamepadFrame& frame, InputAction action) {
    return frame.pressed.test(Idx(action));
}
bool Held(const GamepadFrame& frame, InputAction action) {
    return frame.held.test(Idx(action));
}
bool Quiet(const GamepadFrame& frame) {
    return frame.held.none() && frame.pressed.none() && frame.move_x == 0.0f &&
           frame.move_y == 0.0f && frame.look_x == 0.0f && frame.look_y == 0.0f &&
           frame.left_trigger == 0.0f && frame.right_trigger == 0.0f;
}

TEST(GamepadDeadzone, RadialDeadzoneZeroesInsideAndRescalesOutside) {
    EXPECT_EQ(ApplyRadialDeadzone(0.0f, 0.0f, 0.2f), StickValue{});
    EXPECT_EQ(ApplyRadialDeadzone(0.2f, 0.0f, 0.2f), StickValue{});
    EXPECT_EQ(ApplyRadialDeadzone(0.0f, -0.19f, 0.2f), StickValue{});
    const StickValue full = ApplyRadialDeadzone(1.0f, 0.0f, 0.2f);
    EXPECT_FLOAT_EQ(full.x, 1.0f);
    EXPECT_FLOAT_EQ(full.y, 0.0f);
    const StickValue mid = ApplyRadialDeadzone(0.6f, 0.0f, 0.2f);
    EXPECT_NEAR(mid.x, 0.5f, 1e-6f);
    const StickValue just = ApplyRadialDeadzone(0.2001f, 0.0f, 0.2f);
    EXPECT_GT(just.x, 0.0f);
    EXPECT_LT(just.x, 0.01f);
}

TEST(GamepadDeadzone, RadialNotPerAxisAndDirectionPreserved) {
    // Each axis alone is inside the dead zone but the magnitude is not.
    const StickValue diagonal = ApplyRadialDeadzone(0.15f, 0.15f, 0.2f);
    EXPECT_GT(diagonal.x, 0.0f);
    EXPECT_FLOAT_EQ(diagonal.x, diagonal.y);
    const StickValue left_down = ApplyRadialDeadzone(-0.6f, -0.3f, 0.1f);
    EXPECT_FLOAT_EQ(left_down.x / left_down.y, 2.0f);
    // The corner of the square range saturates at the unit circle.
    const StickValue corner = ApplyRadialDeadzone(1.0f, 1.0f, 0.2f);
    EXPECT_NEAR(std::sqrt(corner.x * corner.x + corner.y * corner.y), 1.0f, 1e-6f);
}

TEST(GamepadDeadzone, NonFiniteAndOutOfRangeInputIsContained) {
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    EXPECT_EQ(ApplyRadialDeadzone(nan, 0.9f, 0.2f).x, 0.0f);
    EXPECT_EQ(ApplyRadialDeadzone(inf, 0.0f, 0.2f).x, 0.0f);
    const StickValue huge = ApplyRadialDeadzone(50.0f, 0.0f, 0.2f);
    EXPECT_FLOAT_EQ(huge.x, 1.0f);
    // A degenerate configured dead zone neither divides by zero nor produces NaN.
    const StickValue odd = ApplyRadialDeadzone(0.5f, 0.5f, 2.0f);
    EXPECT_TRUE(std::isfinite(odd.x) && std::isfinite(odd.y));
    EXPECT_EQ(ApplyTriggerDeadzone(nan, 0.1f), 0.0f);
    EXPECT_EQ(ApplyTriggerDeadzone(-0.5f, 0.1f), 0.0f);
    EXPECT_FLOAT_EQ(ApplyTriggerDeadzone(2.0f, 0.1f), 1.0f);
    EXPECT_NEAR(ApplyTriggerDeadzone(0.55f, 0.1f), 0.5f, 1e-6f);
}

TEST(GamepadInputFrame, SticksAreDeadzonedAndForwardIsPositiveY) {
    Rig rig;
    rig.backend.Axis(GamepadAxis::LeftX, 0.1f);
    rig.backend.Axis(GamepadAxis::LeftY, 0.1f);
    rig.backend.Axis(GamepadAxis::RightX, -0.05f);
    GamepadFrame frame = rig.Poll();
    EXPECT_TRUE(Quiet(frame));
    rig.backend.Axis(GamepadAxis::LeftX, 0.0f);
    rig.backend.Axis(GamepadAxis::LeftY, 1.0f);
    rig.backend.Axis(GamepadAxis::RightX, 1.0f);
    frame = rig.Poll();
    EXPECT_FLOAT_EQ(frame.move_y, 1.0f);
    EXPECT_FLOAT_EQ(frame.move_x, 0.0f);
    EXPECT_FLOAT_EQ(frame.look_x, 1.0f);
    EXPECT_FLOAT_EQ(frame.look_y, 0.0f);
    rig.backend.Axis(GamepadAxis::RightX, 0.0f);
    rig.backend.Axis(GamepadAxis::RightY, -1.0f);
    frame = rig.Poll();
    EXPECT_FLOAT_EQ(frame.look_x, 0.0f);
    EXPECT_FLOAT_EQ(frame.look_y, -1.0f);
}

TEST(GamepadInputFrame, TriggersAreDigitalWithHysteresisAndAnalog) {
    Rig rig;
    rig.backend.Axis(GamepadAxis::RightTrigger, 0.5f);
    GamepadFrame frame = rig.Poll();
    EXPECT_FALSE(Pressed(frame, InputAction::Screenshot));
    EXPECT_GT(frame.right_trigger, 0.0f);
    rig.backend.Axis(GamepadAxis::RightTrigger, 0.9f);
    frame = rig.Poll();
    EXPECT_TRUE(Pressed(frame, InputAction::Use));
    EXPECT_TRUE(Held(frame, InputAction::Use));
    // Inside the hysteresis band the trigger stays down without a second press.
    rig.backend.Axis(GamepadAxis::RightTrigger, 0.5f);
    frame = rig.Poll();
    EXPECT_TRUE(Held(frame, InputAction::Use));
    EXPECT_FALSE(Pressed(frame, InputAction::Use));
    rig.backend.Axis(GamepadAxis::RightTrigger, 0.1f);
    frame = rig.Poll();
    EXPECT_FALSE(Held(frame, InputAction::Use));
    rig.backend.Axis(GamepadAxis::RightTrigger, 0.9f);
    EXPECT_TRUE(Pressed(rig.Poll(), InputAction::Use));
}

TEST(GamepadInputFrame, PressedIsEdgeTriggeredAndHeldIsLevel) {
    Rig rig;
    rig.backend.Press(GamepadButton::A);
    GamepadFrame frame = rig.Poll();
    EXPECT_TRUE(Pressed(frame, InputAction::Jump));
    EXPECT_TRUE(Held(frame, InputAction::Jump));
    frame = rig.Poll();
    EXPECT_FALSE(Pressed(frame, InputAction::Jump));
    EXPECT_TRUE(Held(frame, InputAction::Jump));
    rig.backend.Release(GamepadButton::A);
    frame = rig.Poll();
    EXPECT_FALSE(Held(frame, InputAction::Jump));
    rig.backend.Press(GamepadButton::A);
    EXPECT_TRUE(Pressed(rig.Poll(), InputAction::Jump));
}

void TapTool(Rig& rig) {
    const auto before = rig.pad.Tool();
    rig.backend.Press(GamepadButton::RightBumper);
    const auto down = rig.Poll();
    EXPECT_FALSE(Held(down, InputAction::NextTool));
    EXPECT_FALSE(Held(down, InputAction::NoclipUp));
    EXPECT_TRUE(down.pressed.none());
    EXPECT_EQ(rig.pad.Tool(), before);
    rig.backend.Release(GamepadButton::RightBumper);
    const auto release = rig.Poll();
    EXPECT_TRUE(Pressed(release, InputAction::NextTool));
    EXPECT_EQ(release.pressed.count(), 1u);
    EXPECT_NE(rig.pad.Tool(), before);
}

TEST(GamepadBindingsTest, DefaultsRebindUnbindAndShare) {
    const GamepadBindings defaults = GamepadBindings::Defaults();
    EXPECT_EQ(defaults.Get(InputAction::Jump), GamepadButton::A);
    EXPECT_EQ(defaults.Get(InputAction::FarmPlant), GamepadButton::RightTrigger);
    EXPECT_EQ(defaults.Get(InputAction::FarmWater), GamepadButton::DpadLeft);
    EXPECT_EQ(defaults.Get(InputAction::FarmFertilize), GamepadButton::DpadRight);
    EXPECT_EQ(defaults.Get(InputAction::Interact), GamepadButton::DpadDown);
    EXPECT_EQ(defaults.Get(InputAction::Pack), GamepadButton::Back);

    Rig rig;
    auto layout = rig.pad.Bindings();
    layout.Unbind(InputAction::Reload);
    layout.Bind(InputAction::Jump, GamepadButton::X);
    layout.Bind(InputAction::FarmPlant, GamepadButton::X);
    layout.Unbind(InputAction::Crouch);
    rig.pad.SetBindings(layout);
    rig.backend.Press(GamepadButton::A);
    rig.backend.Press(GamepadButton::B);
    GamepadFrame frame = rig.Poll();
    EXPECT_FALSE(Pressed(frame, InputAction::Jump));
    EXPECT_FALSE(Pressed(frame, InputAction::Crouch));
    rig.backend.Press(GamepadButton::X);
    frame = rig.Poll();
    EXPECT_TRUE(Pressed(frame, InputAction::Jump));
    EXPECT_EQ(frame.pressed.count(), 1u);
    EXPECT_FALSE(Held(frame, InputAction::FarmPlant));
    TapTool(rig);
    ASSERT_EQ(rig.pad.Tool(), PadTool::Seeds);
    EXPECT_TRUE(Quiet(rig.Poll()));
    rig.backend.Release(GamepadButton::X);
    EXPECT_TRUE(Quiet(rig.Poll()));
    rig.backend.Press(GamepadButton::X);
    frame = rig.Poll();
    EXPECT_TRUE(Pressed(frame, InputAction::FarmPlant));
    EXPECT_FALSE(Held(frame, InputAction::Jump));
    EXPECT_EQ(frame.pressed.count(), 1u);
}

TEST(GamepadBindingsTest, SeedDropChordDoesNotGrabOrRepeat) {
    Rig rig;
    rig.backend.Press(GamepadButton::RightBumper);
    EXPECT_FALSE(Pressed(rig.Poll(), InputAction::FarmDropSeed));
    rig.backend.Press(GamepadButton::Y);
    const auto frame = rig.Poll();
    EXPECT_TRUE(Pressed(frame, InputAction::FarmDropSeed));
    EXPECT_TRUE(Held(frame, InputAction::FarmDropSeed));
    EXPECT_FALSE(Pressed(frame, InputAction::Grab));
    EXPECT_FALSE(Held(frame, InputAction::Grab));
    EXPECT_FALSE(Pressed(rig.Poll(), InputAction::FarmDropSeed));
}

TEST(GamepadBindingsTest, SeedDropRequiresFreshYAndAnExclusiveChord) {
    Rig rig;
    rig.backend.Press(GamepadButton::Y);
    EXPECT_TRUE(Pressed(rig.Poll(), InputAction::Grab));
    for (int i = 0; i < 3; ++i) {
        rig.backend.Press(GamepadButton::RightBumper);
        EXPECT_FALSE(Pressed(rig.Poll(), InputAction::FarmDropSeed));
        rig.backend.Release(GamepadButton::RightBumper);
        EXPECT_FALSE(Pressed(rig.Poll(), InputAction::FarmDropSeed));
    }
    rig.backend.Release(GamepadButton::Y);
    rig.backend.Press(GamepadButton::RightBumper);
    rig.Poll();
    auto conflict = rig.pad.Bindings();
    conflict.Bind(InputAction::Pack, GamepadButton::Y, GamepadButton::RightBumper);
    rig.pad.SetBindings(conflict);
    // SetBindings quarantines already-held buttons; release and re-press the modifier.
    rig.backend.Release(GamepadButton::RightBumper);
    rig.Poll();
    rig.backend.Press(GamepadButton::RightBumper);
    rig.Poll();
    rig.backend.Press(GamepadButton::Y);
    const auto frame = rig.Poll();
    EXPECT_TRUE(Pressed(frame, InputAction::Pack));
    EXPECT_FALSE(Pressed(frame, InputAction::FarmDropSeed));
    EXPECT_FALSE(Held(frame, InputAction::FarmDropSeed));

    rig.backend.Release(GamepadButton::Y);
    rig.backend.Release(GamepadButton::RightBumper);
    rig.Poll();
    conflict = rig.pad.Bindings();
    conflict.Bind(InputAction::Pack, GamepadButton::RightBumper, GamepadButton::Y);
    rig.pad.SetBindings(conflict);
    rig.backend.Press(GamepadButton::Y);
    rig.Poll();
    rig.backend.Press(GamepadButton::RightBumper);
    const auto reversed = rig.Poll();
    EXPECT_TRUE(Held(reversed, InputAction::Pack));
    EXPECT_FALSE(Pressed(reversed, InputAction::FarmDropSeed));
}

TEST(GamepadHotplug, DisconnectMidFrameClearsEverythingAndReportsOnce) {
    Rig rig;
    rig.backend.Press(GamepadButton::A);
    rig.backend.Axis(GamepadAxis::LeftY, 1.0f);
    GamepadFrame frame = rig.Poll();
    ASSERT_TRUE(Held(frame, InputAction::Jump));
    ASSERT_TRUE(rig.pad.Connected());

    rig.backend.Disconnect();
    frame = rig.Poll();
    EXPECT_FALSE(frame.connected);
    EXPECT_TRUE(frame.disconnected_event);
    EXPECT_FALSE(frame.connected_event);
    EXPECT_TRUE(Quiet(frame));
    EXPECT_FALSE(rig.pad.Connected());

    frame = rig.Poll();
    EXPECT_FALSE(frame.disconnected_event);
    EXPECT_TRUE(Quiet(frame));
}

TEST(GamepadHotplug, ReconnectWithHeldInputDoesNotFireUntilReleased) {
    Rig rig;
    rig.backend.Disconnect();
    rig.Poll();
    rig.backend.Connect();
    rig.backend.Press(GamepadButton::A);
    rig.backend.Axis(GamepadAxis::LeftY, 1.0f);
    GamepadFrame frame = rig.Poll();
    EXPECT_TRUE(frame.connected_event);
    EXPECT_TRUE(frame.connected);
    EXPECT_TRUE(Quiet(frame));
    frame = rig.Poll();
    EXPECT_FALSE(frame.connected_event);
    EXPECT_TRUE(Quiet(frame));
    rig.backend.Release(GamepadButton::A);
    rig.backend.Axis(GamepadAxis::LeftY, 0.0f);
    EXPECT_TRUE(Quiet(rig.Poll()));
    rig.backend.Press(GamepadButton::A);
    EXPECT_TRUE(Pressed(rig.Poll(), InputAction::Jump));
}

TEST(GamepadHotplug, SwappingDevicesBetweenPollsIsDisconnectThenConnect) {
    Rig rig;
    rig.backend.Press(GamepadButton::A);
    ASSERT_TRUE(Pressed(rig.Poll(), InputAction::Jump));
    rig.backend.Connect(3);
    const GamepadFrame frame = rig.Poll();
    EXPECT_TRUE(frame.disconnected_event);
    EXPECT_TRUE(frame.connected_event);
    EXPECT_TRUE(frame.connected);
    EXPECT_TRUE(Quiet(frame));
}

TEST(GamepadHotplug, DisconnectedBackendNeverProducesInput) {
    FakeBackend backend;
    GamepadInput pad(backend);
    backend.state.buttons.set(Idx(GamepadButton::A));
    backend.state.axes[Idx(GamepadAxis::LeftY)] = 1.0f;
    const GamepadFrame frame = pad.Poll({});
    EXPECT_FALSE(frame.connected);
    EXPECT_TRUE(Quiet(frame));
    EXPECT_GE(backend.polls, 1);
}

TEST(GamepadOwnership, EverySurfaceThatBlocksKeyboardGameplayBlocksTheGamepad) {
    const auto binding_capture = [](UiInputOwnership& o) {
        o.binding_capture = true;
    };
    const auto console = [](UiInputOwnership& o) {
        o.console_open = true;
    };
    const auto panel = [](UiInputOwnership& o) {
        o.interactive_panel = true;
    };
    const auto rml = [](UiInputOwnership& o) {
        o.rml_interaction = true;
    };
    const auto rml_text = [](UiInputOwnership& o) {
        o.rml_text_input = true;
    };
    const auto imgui_keyboard = [](UiInputOwnership& o) {
        o.imgui_keyboard = true;
    };
    const auto imgui_mouse = [](UiInputOwnership& o) {
        o.imgui_mouse = true;
    };
    const auto menu = [](UiInputOwnership& o) {
        o.in_world = false;
    };
    const auto unfocused = [](UiInputOwnership& o) {
        o.window_focused = false;
    };
    using Mutator = void (*)(UiInputOwnership&);
    const Mutator surfaces[] = {binding_capture,
                                console,
                                panel,
                                rml,
                                rml_text,
                                imgui_keyboard,
                                imgui_mouse,
                                menu,
                                unfocused};
    for (const Mutator mutate : surfaces) {
        Rig rig;
        UiInputOwnership blocked = InWorld();
        mutate(blocked);
        rig.Own(blocked);
        ASSERT_FALSE(rig.router.GameplayAllowed());
        rig.backend.Press(GamepadButton::A);
        rig.backend.Press(GamepadButton::B);
        rig.backend.Axis(GamepadAxis::LeftY, 1.0f);
        rig.backend.Axis(GamepadAxis::RightX, 1.0f);
        rig.backend.Axis(GamepadAxis::RightTrigger, 1.0f);
        const GamepadFrame frame = rig.Poll();
        EXPECT_TRUE(frame.connected);
        EXPECT_TRUE(Quiet(frame));
    }
}

TEST(GamepadOwnership, GameplayHoldBlocksTheGamepadLikeTheKeyboard) {
    Rig rig;
    {
        const UiInputRouter::GameplayInputHold hold(rig.router, true);
        rig.backend.Press(GamepadButton::A);
        EXPECT_TRUE(Quiet(rig.Poll()));
    }
    // Still held after the hold ends: quarantined, not replayed.
    EXPECT_TRUE(Quiet(rig.Poll()));
}

TEST(GamepadOneShot, PressedDuringCaptureNeverReplaysWhenItCloses) {
    Rig rig;
    UiInputOwnership capture = InWorld();
    capture.binding_capture = true;
    rig.Own(capture);
    rig.backend.Press(GamepadButton::A);
    rig.backend.Press(GamepadButton::Back);
    EXPECT_TRUE(Quiet(rig.Poll()));

    rig.Own(InWorld());
    GamepadFrame frame = rig.Poll();
    EXPECT_FALSE(Pressed(frame, InputAction::Jump));
    EXPECT_FALSE(Pressed(frame, InputAction::ToggleNoclip));
    EXPECT_TRUE(Quiet(frame));
    // Still quarantined while held; one fresh press after the release fires exactly once.
    EXPECT_TRUE(Quiet(rig.Poll()));
    rig.backend.Release(GamepadButton::A);
    EXPECT_TRUE(Quiet(rig.Poll()));
    rig.backend.Press(GamepadButton::A);
    frame = rig.Poll();
    EXPECT_TRUE(Pressed(frame, InputAction::Jump));
    EXPECT_FALSE(Pressed(frame, InputAction::ToggleNoclip));
    EXPECT_FALSE(Pressed(rig.Poll(), InputAction::Jump));
}

TEST(GamepadOneShot, PressedAndReleasedInsideCaptureIsDropped) {
    Rig rig;
    UiInputOwnership capture = InWorld();
    capture.console_open = true;
    rig.Own(capture);
    rig.backend.Press(GamepadButton::A);
    rig.Poll();
    rig.backend.Release(GamepadButton::A);
    rig.Poll();
    rig.Own(InWorld());
    EXPECT_TRUE(Quiet(rig.Poll()));
}

TEST(GamepadOneShot, HeldThroughCaptureOpenAndCloseDoesNotRefire) {
    Rig rig;
    rig.backend.Press(GamepadButton::A);
    ASSERT_TRUE(Pressed(rig.Poll(), InputAction::Jump));
    UiInputOwnership capture = InWorld();
    capture.rml_interaction = true;
    rig.Own(capture);
    EXPECT_TRUE(Quiet(rig.Poll()));
    rig.Own(InWorld());
    const GamepadFrame frame = rig.Poll();
    EXPECT_FALSE(Pressed(frame, InputAction::Jump));
    EXPECT_FALSE(Held(frame, InputAction::Jump));
}

TEST(GamepadOneShot, CaptureOpenedAndClosedBetweenPollsStillQuarantines) {
    Rig rig;
    // The surface opens and closes inside one frame, so no poll ever sees it blocked.
    UiInputOwnership capture = InWorld();
    capture.binding_capture = true;
    rig.Own(capture);
    rig.Own(InWorld());
    ASSERT_TRUE(rig.router.GameplayAllowed());
    rig.backend.Press(GamepadButton::A);
    rig.backend.Axis(GamepadAxis::LeftY, 1.0f);
    const GamepadFrame frame = rig.Poll();
    EXPECT_FALSE(Pressed(frame, InputAction::Jump));
    EXPECT_TRUE(Quiet(frame));
    rig.backend.Release(GamepadButton::A);
    rig.backend.Axis(GamepadAxis::LeftY, 0.0f);
    rig.Poll();
    rig.backend.Press(GamepadButton::A);
    EXPECT_TRUE(Pressed(rig.Poll(), InputAction::Jump));
}

TEST(GamepadOneShot, StickPushedThroughCaptureMustRecentreBeforeMoving) {
    Rig rig;
    UiInputOwnership capture = InWorld();
    capture.interactive_panel = true;
    rig.Own(capture);
    rig.backend.Axis(GamepadAxis::LeftY, 1.0f);
    rig.backend.Axis(GamepadAxis::RightX, 1.0f);
    EXPECT_TRUE(Quiet(rig.Poll()));
    rig.Own(InWorld());
    EXPECT_TRUE(Quiet(rig.Poll()));
    rig.backend.Axis(GamepadAxis::LeftY, 0.0f);
    rig.backend.Axis(GamepadAxis::RightX, 0.0f);
    EXPECT_TRUE(Quiet(rig.Poll()));
    rig.backend.Axis(GamepadAxis::LeftY, 1.0f);
    EXPECT_FLOAT_EQ(rig.Poll().move_y, 1.0f);
}

TEST(GamepadOneShot, ConnectionEventsAreStillReportedWhileGated) {
    Rig rig;
    UiInputOwnership capture = InWorld();
    capture.binding_capture = true;
    rig.Own(capture);
    rig.backend.Disconnect();
    EXPECT_TRUE(rig.Poll().disconnected_event);
    rig.backend.Connect();
    const GamepadFrame frame = rig.Poll();
    EXPECT_TRUE(frame.connected_event);
    EXPECT_TRUE(Quiet(frame));
}

TEST(GamepadNavigation, HeldButtonsDoNotActivateNewMenusOrReopenGameplay) {
    Rig rig;
    rig.backend.Press(GamepadButton::A);
    ASSERT_TRUE(Pressed(rig.Poll(), InputAction::Jump));
    rig.Own({.in_world = true, .modal_menu = true});
    EXPECT_TRUE(Quiet(rig.Poll()));
    EXPECT_TRUE(rig.pad.NavigationPresses().none());
    rig.backend.Release(GamepadButton::A);
    rig.Poll();
    rig.backend.Press(GamepadButton::B);
    EXPECT_TRUE(Quiet(rig.Poll()));
    EXPECT_TRUE(rig.pad.NavigationPresses().test(Idx(GamepadButton::B)));
    rig.Own({.in_world = true, .console_open = true});
    EXPECT_TRUE(Quiet(rig.Poll()));
    EXPECT_TRUE(rig.pad.NavigationPresses().none());
    rig.Own(InWorld());
    EXPECT_TRUE(Quiet(rig.Poll()));
    rig.backend.Release(GamepadButton::B);
    rig.Poll();
    rig.backend.Press(GamepadButton::B);
    EXPECT_TRUE(Pressed(rig.Poll(), InputAction::Crouch));
    EXPECT_TRUE(rig.pad.NavigationPresses().none());
}

// A scripted GLFW slot table: the backend reads it through the injected reader, so no
// glfwInit and no hardware are involved.
class ScriptedSlots {
public:
    ScriptedSlots() {
        // GLFW reports triggers at -1 when released.
        state.axes[GLFW_GAMEPAD_AXIS_LEFT_TRIGGER] = -1.0f;
        state.axes[GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER] = -1.0f;
    }
    GlfwGamepadReader Reader() {
        return [this](int jid, GLFWgamepadstate& out) {
            if (jid != 0 || !present)
                return false;
            out = state;
            return true;
        };
    }
    void Hold(int glfw_button) {
        state.buttons[glfw_button] = GLFW_PRESS;
    }
    void Release(int glfw_button) {
        state.buttons[glfw_button] = GLFW_RELEASE;
    }
    // Unplug one pad and plug another into the same slot before the next poll.
    void ReassignSlotZero() {
        NoteGlfwJoystickEvent(0, GLFW_DISCONNECTED);
        NoteGlfwJoystickEvent(0, GLFW_CONNECTED);
    }
    bool present = true;
    GLFWgamepadstate state{};
};

TEST(GlfwSlotReuse, ReassignedSlotReportsANewDeviceId) {
    ScriptedSlots slots;
    GlfwGamepadBackend backend(slots.Reader());
    const GamepadRawState first = backend.Poll();
    ASSERT_TRUE(first.connected);
    EXPECT_EQ(backend.Poll().device_id, first.device_id);
    slots.ReassignSlotZero();
    const GamepadRawState second = backend.Poll();
    ASSERT_TRUE(second.connected);
    EXPECT_NE(second.device_id, first.device_id);
    EXPECT_EQ(backend.Poll().device_id, second.device_id);
}

TEST(GlfwSlotReuse, ButtonHeldOnTheNewPadIsNotAFreshEdge) {
    ScriptedSlots slots;
    GlfwGamepadBackend backend(slots.Reader());
    GamepadInput pad(backend);
    ASSERT_TRUE(pad.Poll({}).connected);
    EXPECT_TRUE(Quiet(pad.Poll({})));

    slots.ReassignSlotZero();
    slots.Hold(GLFW_GAMEPAD_BUTTON_A);
    GamepadFrame frame = pad.Poll({});
    EXPECT_TRUE(frame.disconnected_event);
    EXPECT_TRUE(frame.connected_event);
    EXPECT_FALSE(Pressed(frame, InputAction::Jump));
    EXPECT_TRUE(Quiet(frame));
    EXPECT_TRUE(Quiet(pad.Poll({})));

    // Released and pressed again, it behaves like any other press.
    slots.Release(GLFW_GAMEPAD_BUTTON_A);
    EXPECT_TRUE(Quiet(pad.Poll({})));
    slots.Hold(GLFW_GAMEPAD_BUTTON_A);
    EXPECT_TRUE(Pressed(pad.Poll({}), InputAction::Jump));
}

TEST(GlfwSlotReuse, EdgeStateOfTheOldPadDoesNotCarryOver) {
    ScriptedSlots slots;
    GlfwGamepadBackend backend(slots.Reader());
    GamepadInput pad(backend);
    ASSERT_TRUE(pad.Poll({}).connected_event);
    slots.Hold(GLFW_GAMEPAD_BUTTON_A);
    ASSERT_TRUE(Pressed(pad.Poll({}), InputAction::Jump));
    ASSERT_TRUE(Held(pad.Poll({}), InputAction::Jump));

    // The replacement pad also holds A: that is a held button on a new device, not a
    // continuation of the old pad's hold.
    slots.ReassignSlotZero();
    const GamepadFrame frame = pad.Poll({});
    EXPECT_TRUE(frame.connected_event);
    EXPECT_FALSE(Held(frame, InputAction::Jump));
    EXPECT_TRUE(Quiet(frame));
}

TEST(GlfwSlotReuse, UnchangedSlotKeepsItsDevice) {
    ScriptedSlots slots;
    GlfwGamepadBackend backend(slots.Reader());
    GamepadInput pad(backend);
    EXPECT_TRUE(pad.Poll({}).connected_event);
    slots.Hold(GLFW_GAMEPAD_BUTTON_A);
    GamepadFrame frame = pad.Poll({});
    EXPECT_FALSE(frame.connected_event);
    EXPECT_FALSE(frame.disconnected_event);
    EXPECT_TRUE(Pressed(frame, InputAction::Jump));
}

TEST(GamepadBackendSelection, StartupChoosesOneBackendWithoutRequiringAPad) {
    const auto selected = CreateGamepadBackend();
    ASSERT_NE(selected.backend, nullptr);
    RecordProperty("backend", selected.backend->Name());
    RecordProperty("fallback_reason", selected.fallback_reason);
#if defined(_WIN32) && defined(LUMINUMBRA_ENABLE_GAMEINPUT)
    if (selected.fallback_reason.empty()) {
        EXPECT_STREQ(selected.backend->Name(), "gameinput");
        return;
    }
    EXPECT_NE(selected.fallback_reason.find("HRESULT"), std::string::npos);
#else
    EXPECT_TRUE(selected.fallback_reason.empty());
#endif
    EXPECT_STREQ(selected.backend->Name(), "glfw");
}

TEST(GlfwGamepadConversion, MapsButtonsAndNormalisesAxes) {
    GLFWgamepadstate state{};
    state.buttons[GLFW_GAMEPAD_BUTTON_A] = GLFW_PRESS;
    state.buttons[GLFW_GAMEPAD_BUTTON_DPAD_LEFT] = GLFW_PRESS;
    state.buttons[GLFW_GAMEPAD_BUTTON_LEFT_THUMB] = GLFW_PRESS;
    state.axes[GLFW_GAMEPAD_AXIS_LEFT_X] = 0.25f;
    state.axes[GLFW_GAMEPAD_AXIS_LEFT_Y] = -1.0f; // GLFW: up is negative
    state.axes[GLFW_GAMEPAD_AXIS_RIGHT_X] = -0.5f;
    state.axes[GLFW_GAMEPAD_AXIS_RIGHT_Y] = 1.0f;
    state.axes[GLFW_GAMEPAD_AXIS_LEFT_TRIGGER] = -1.0f; // GLFW: rest is -1
    state.axes[GLFW_GAMEPAD_AXIS_RIGHT_TRIGGER] = 1.0f;
    const GamepadRawState raw = ConvertGlfwGamepadState(2, state);
    EXPECT_TRUE(raw.connected);
    EXPECT_EQ(raw.device_id, 2);
    EXPECT_EQ(raw.buttons.count(), 3u);
    EXPECT_TRUE(raw.buttons.test(Idx(GamepadButton::A)));
    EXPECT_TRUE(raw.buttons.test(Idx(GamepadButton::DpadLeft)));
    EXPECT_TRUE(raw.buttons.test(Idx(GamepadButton::LeftStick)));
    EXPECT_FLOAT_EQ(raw.axes[Idx(GamepadAxis::LeftX)], 0.25f);
    EXPECT_FLOAT_EQ(raw.axes[Idx(GamepadAxis::LeftY)], 1.0f);
    EXPECT_FLOAT_EQ(raw.axes[Idx(GamepadAxis::RightX)], -0.5f);
    EXPECT_FLOAT_EQ(raw.axes[Idx(GamepadAxis::RightY)], -1.0f);
    EXPECT_FLOAT_EQ(raw.axes[Idx(GamepadAxis::LeftTrigger)], 0.0f);
    EXPECT_FLOAT_EQ(raw.axes[Idx(GamepadAxis::RightTrigger)], 1.0f);
}

TEST(GlfwGamepadConversion, EveryGlfwButtonMapsToItsOwnSeamButton) {
    for (int glfw_button = 0; glfw_button <= GLFW_GAMEPAD_BUTTON_LAST; ++glfw_button) {
        GLFWgamepadstate state{};
        state.buttons[glfw_button] = GLFW_PRESS;
        const GamepadRawState raw = ConvertGlfwGamepadState(0, state);
        EXPECT_EQ(raw.buttons.count(), 1u) << glfw_button;
        EXPECT_TRUE(raw.buttons.test(static_cast<std::size_t>(glfw_button))) << glfw_button;
    }
}

TEST(GameInputGamepadConversion, EachButtonHasItsOwnSlotAndGuideUsesTheSystemReading) {
    // GameInputGamepadButtons bits 0 through 13, in native order.
    constexpr auto buttons = std::to_array<GamepadButton>({
        GamepadButton::Start,
        GamepadButton::Back,
        GamepadButton::A,
        GamepadButton::B,
        GamepadButton::X,
        GamepadButton::Y,
        GamepadButton::DpadUp,
        GamepadButton::DpadDown,
        GamepadButton::DpadLeft,
        GamepadButton::DpadRight,
        GamepadButton::LeftBumper,
        GamepadButton::RightBumper,
        GamepadButton::LeftStick,
        GamepadButton::RightStick,
    });
    static_assert(buttons.size() + 1 == kGamepadPhysicalButtonCount);
    GameInputPadReading reading;
    for (std::size_t bit = 0; bit < buttons.size(); ++bit) {
        reading.buttons = 1u << bit;
        const auto raw = ConvertGameInputGamepadState(17, reading);
        EXPECT_EQ(raw.buttons.count(), 1u) << bit;
        EXPECT_TRUE(raw.buttons.test(Idx(buttons[bit]))) << bit;
    }
    // Extra buttons, digital trigger flags and Share cannot alias Guide or an action.
    reading.buttons = 0xffffc000u;
    reading.system_buttons = 2;
    EXPECT_TRUE(ConvertGameInputGamepadState(17, reading).buttons.none());
    reading.system_buttons = 1;
    const auto raw = ConvertGameInputGamepadState(17, reading);
    EXPECT_EQ(raw.buttons.count(), 1u);
    EXPECT_TRUE(raw.buttons.test(Idx(GamepadButton::Guide)));
}

TEST(GameInputGamepadConversion, NormalizedAxesKeepPositiveUpAndZeroAtRest) {
    GameInputPadReading reading;
    reading.left_x = -1.0f;
    reading.left_y = 0.5f;
    reading.right_x = 0.25f;
    reading.right_y = -0.75f;
    reading.right_trigger = 0.6f;
    const auto raw = ConvertGameInputGamepadState(17, reading);
    EXPECT_TRUE(raw.connected);
    EXPECT_EQ(raw.device_id, 17);
    EXPECT_FLOAT_EQ(raw.axes[Idx(GamepadAxis::LeftX)], -1.0f);
    EXPECT_FLOAT_EQ(raw.axes[Idx(GamepadAxis::LeftY)], 0.5f);
    EXPECT_FLOAT_EQ(raw.axes[Idx(GamepadAxis::RightX)], 0.25f);
    EXPECT_FLOAT_EQ(raw.axes[Idx(GamepadAxis::RightY)], -0.75f);
    EXPECT_FLOAT_EQ(raw.axes[Idx(GamepadAxis::LeftTrigger)], 0.0f);
    EXPECT_FLOAT_EQ(raw.axes[Idx(GamepadAxis::RightTrigger)], 0.6f);
    reading.left_trigger = 1.1f;
    reading.right_trigger = -0.1f;
    reading.left_x = std::numeric_limits<float>::quiet_NaN();
    reading.left_y = 1.2f;
    const auto clamped = ConvertGameInputGamepadState(17, reading);
    EXPECT_FLOAT_EQ(clamped.axes[Idx(GamepadAxis::LeftTrigger)], 1.0f);
    EXPECT_FLOAT_EQ(clamped.axes[Idx(GamepadAxis::RightTrigger)], 0.0f);
    EXPECT_FLOAT_EQ(clamped.axes[Idx(GamepadAxis::LeftX)], 0.0f);
    EXPECT_FLOAT_EQ(clamped.axes[Idx(GamepadAxis::LeftY)], 1.0f);
}

TEST(GameInputGamepadConversion, DisconnectedIgnoresStaleButtonsAndAxes) {
    GameInputPadReading reading;
    reading.buttons = 4;
    reading.left_y = 1.0f;
    const auto raw = ConvertGameInputGamepadState(-1, reading);
    EXPECT_FALSE(raw.connected);
    EXPECT_EQ(raw.device_id, -1);
    EXPECT_TRUE(raw.buttons.none());
    EXPECT_EQ(raw.axes, GamepadRawState{}.axes);
}

TEST(GameInputHotplug, SecondPadWaitsForThePrimaryAndKeepsItsOwnIdentity) {
    GameInputConnections<int> pads;
    EXPECT_EQ(pads.Primary().id, -1);
    pads.Connect(41);
    const int first = pads.Primary().id;
    ASSERT_GE(first, 0);
    pads.Connect(23);
    pads.Connect(41);
    EXPECT_EQ(pads.Primary().device, 41);
    EXPECT_EQ(pads.Primary().id, first);
    pads.Disconnect(41);
    const int second = pads.Primary().id;
    ASSERT_GE(second, 0);
    EXPECT_NE(first, second);
    EXPECT_EQ(pads.Primary().device, 23);
    pads.Connect(41);
    pads.Disconnect(41);
    EXPECT_EQ(pads.Primary().id, second);
    pads.Disconnect(23);
    EXPECT_EQ(pads.Primary().id, -1);
}

TEST(GameInputHotplug, ReusedDeviceBetweenPollsQuarantinesHeldButtonsAndSticks) {
    GameInputConnections<int> pads;
    FakeBackend backend;
    GamepadInput pad(backend);
    GameInputPadReading reading;
    const auto poll = [&]() {
        backend.state = ConvertGameInputGamepadState(pads.Primary().id, reading);
        return pad.Poll({});
    };
    pads.Connect(41);
    ASSERT_TRUE(poll().connected_event);
    pads.Disconnect(41);
    pads.Connect(41);
    reading.buttons = 4;
    reading.left_y = 1.0f;
    const auto frame = poll();
    EXPECT_TRUE(frame.disconnected_event);
    EXPECT_TRUE(frame.connected_event);
    EXPECT_TRUE(Quiet(frame));
    EXPECT_TRUE(Quiet(poll()));
    reading = {};
    EXPECT_TRUE(Quiet(poll()));
    reading.buttons = 4;
    EXPECT_TRUE(Pressed(poll(), InputAction::Jump));
}

void Set(Rig& rig, GamepadButton button, bool down) {
    if (button == GamepadButton::LeftTrigger)
        rig.backend.Axis(GamepadAxis::LeftTrigger, down ? 0.9f : 0.0f);
    else if (button == GamepadButton::RightTrigger)
        rig.backend.Axis(GamepadAxis::RightTrigger, down ? 0.9f : 0.0f);
    else if (down)
        rig.backend.Press(button);
    else
        rig.backend.Release(button);
}

void SelectTool(Rig& rig, PadTool tool) {
    if (tool != PadTool::Hands) {
        TapTool(rig);
    }
    if (tool == PadTool::Spade) {
        TapTool(rig);
    }
    ASSERT_EQ(rig.pad.Tool(), tool);
}

TEST(GamepadTools, EveryPlayActionIsReachedWithTheControllerAlone) {
    const GamepadBindings defaults = GamepadBindings::Defaults();
    for (const auto& def : kInputActionDefs) {
        const InputAction action = def.action;
        SCOPED_TRACE(def.name);
        switch (action) {
            case InputAction::MoveForward: // the left stick
            case InputAction::MoveBack:
            case InputAction::MoveLeft:
            case InputAction::MoveRight:
            case InputAction::FarmHarvest:  // tap Interact on the ripe plant
            case InputAction::ToggleNoclip: // a developer command
                continue;
            default:
                break;
        }
        const auto button = defaults.Get(action);
        if (!button) {
            ADD_FAILURE() << "missing default gamepad binding";
            continue;
        }
        const auto pad_button = *button;
        Rig rig;
        SelectTool(rig, ToolOf(action));
        PadModeContext context;
        context.put_away_possible = true;
        context.swimming = action == InputAction::NoclipUp;
        rig.pad.SetModeContext(context);
        const bool camera =
            action == InputAction::ToggleFreeCamera || action == InputAction::Screenshot;
        if (camera) {
            rig.Own({.in_world = true, .free_camera = true});
            EXPECT_TRUE(Quiet(rig.Poll()));
        }
        if (const auto modifier = defaults.Modifier(action)) {
            Set(rig, *modifier, true);
            rig.Poll();
        }
        Set(rig, pad_button, true);
        const auto down = rig.Poll();
        if (camera) {
            EXPECT_TRUE(Quiet(down));
            EXPECT_TRUE(rig.pad.NavigationPressed(action));
        } else if (action == InputAction::Pause) {
            EXPECT_TRUE(Quiet(down));
            EXPECT_TRUE(rig.pad.MenuPressed());
        } else if (action == InputAction::PutAway) {
            context.seconds = kPadHoldSeconds;
            rig.pad.SetModeContext(context);
            EXPECT_TRUE(Pressed(rig.Poll(), action));
        } else if (action != InputAction::Pack && action != InputAction::NextTool) {
            EXPECT_TRUE(Pressed(down, action));
        }
        Set(rig, pad_button, false);
        const auto release = rig.Poll();
        if (action == InputAction::Pack || action == InputAction::NextTool) {
            EXPECT_TRUE(Pressed(release, action));
        } else {
            EXPECT_TRUE(release.pressed.none());
        }
    }
}

TEST(GamepadTools, OneButtonDoesOneThingInEachTool) {
    for (const PadTool tool : {PadTool::Hands, PadTool::Seeds, PadTool::Spade}) {
        for (std::size_t b = 0; b < kGamepadButtonCount; ++b) {
            SCOPED_TRACE(testing::Message()
                         << "tool " << static_cast<int>(tool) << " button " << b);
            Rig rig;
            SelectTool(rig, tool);
            Set(rig, static_cast<GamepadButton>(b), true);
            const auto down = rig.Poll();
            Set(rig, static_cast<GamepadButton>(b), false);
            const auto release = rig.Poll();
            EXPECT_LE(down.pressed.count() + release.pressed.count(), 1u);
        }
    }
}

TEST(GamepadTools, ATriggerNeverBothUsesTheToolAndTheHand) {
    Rig rig;
    SelectTool(rig, PadTool::Spade);
    Set(rig, GamepadButton::RightTrigger, true);
    GamepadFrame frame = rig.Poll();
    EXPECT_TRUE(Pressed(frame, InputAction::TerrainDig));
    EXPECT_FALSE(Held(frame, InputAction::Use));
    EXPECT_FALSE(Held(frame, InputAction::FarmPlant));
    EXPECT_EQ(frame.right_trigger, 0.0f);

    // The trigger stays down while the tool changes: it does nothing until let go.
    TapTool(rig);
    EXPECT_EQ(rig.pad.Tool(), PadTool::Hands);
    frame = rig.Poll();
    EXPECT_FALSE(Held(frame, InputAction::Use));
    Set(rig, GamepadButton::RightTrigger, false);
    rig.Poll();
    Set(rig, GamepadButton::RightTrigger, true);
    frame = rig.Poll();
    EXPECT_TRUE(Pressed(frame, InputAction::Use));
    EXPECT_FALSE(Held(frame, InputAction::TerrainDig));
}

TEST(GamepadTools, ATriggerPressedOnTheCyclePollBelongsToTheNewTool) {
    Rig rig;
    for (const auto action : {InputAction::FarmPlant, InputAction::TerrainDig, InputAction::Use}) {
        Set(rig, GamepadButton::RightBumper, true);
        EXPECT_TRUE(Quiet(rig.Poll()));
        Set(rig, GamepadButton::RightBumper, false);
        Set(rig, GamepadButton::RightTrigger, true);
        const auto frame = rig.Poll();
        EXPECT_TRUE(Pressed(frame, InputAction::NextTool));
        EXPECT_TRUE(Pressed(frame, action));
        EXPECT_EQ(frame.pressed.count(), 2u);
        EXPECT_FALSE(Pressed(rig.Poll(), action));
        Set(rig, GamepadButton::RightTrigger, false);
        EXPECT_TRUE(Quiet(rig.Poll()));
    }
}

TEST(GamepadTools, TendingChordsWorkWithoutChangingPaceOrCycling) {
    for (const auto tool : {PadTool::Hands, PadTool::Seeds, PadTool::Spade}) {
        Rig rig;
        SelectTool(rig, tool);
        for (const auto action : {InputAction::FarmWater, InputAction::FarmFertilize}) {
            const auto button = action == InputAction::FarmWater ? GamepadButton::DpadLeft
                                                                 : GamepadButton::DpadRight;
            Set(rig, GamepadButton::RightBumper, true);
            EXPECT_TRUE(Quiet(rig.Poll()));
            Set(rig, button, true);
            const auto frame = rig.Poll();
            EXPECT_TRUE(Pressed(frame, action));
            EXPECT_EQ(frame.held.count(), 1u);
            Set(rig, GamepadButton::RightBumper, false);
            EXPECT_TRUE(Quiet(rig.Poll()));
            Set(rig, button, false);
            EXPECT_TRUE(Quiet(rig.Poll()));
            EXPECT_EQ(rig.pad.Tool(), tool);
        }
    }
}

TEST(GamepadTools, LastBumperOwnsTheWholeTriggerSqueeze) {
    using Button = GamepadButton;
    for (const bool dig : {true, false}) {
        Rig rig;
        auto layout = rig.pad.Bindings();
        layout.Bind(InputAction::TerrainDig, Button::RightTrigger, Button::RightBumper);
        rig.pad.SetBindings(layout);
        const auto first = dig ? Button::LeftBumper : Button::RightBumper;
        const auto last = dig ? Button::RightBumper : Button::LeftBumper;
        Set(rig, first, true);
        rig.Poll();
        Set(rig, last, true);
        const auto bumpers = rig.Poll();
        EXPECT_EQ(Pressed(bumpers, InputAction::Guard), dig);

        // The analog lean and digital dig compete even before the digital edge.
        rig.backend.Axis(GamepadAxis::RightTrigger, 0.3f);
        const auto partial = rig.Poll();
        EXPECT_EQ(partial.lean, dig ? 0.0f : partial.right_trigger);
        EXPECT_TRUE(partial.pressed.none());
        Set(rig, Button::RightTrigger, true);
        const auto squeeze = rig.Poll();
        EXPECT_EQ(Pressed(squeeze, InputAction::TerrainDig), dig);
        EXPECT_EQ(Pressed(squeeze, InputAction::LeanRight), !dig);
        EXPECT_EQ(squeeze.pressed.count(), 1u);
        EXPECT_EQ(squeeze.lean, dig ? 0.0f : squeeze.right_trigger);
        EXPECT_EQ(Held(squeeze, InputAction::Guard), dig);

        Set(rig, first, false);
        rig.Poll();
        Set(rig, first, true);
        const auto later = rig.Poll();
        EXPECT_EQ(Held(later, InputAction::TerrainDig), dig);
        EXPECT_EQ(Held(later, InputAction::LeanRight), !dig);
        EXPECT_EQ(later.lean, dig ? 0.0f : later.right_trigger);
        Set(rig, last, false);
        const auto cancelled = rig.Poll();
        EXPECT_FALSE(Held(cancelled, InputAction::Use));
        EXPECT_FALSE(Held(cancelled, InputAction::TerrainDig));
        EXPECT_FALSE(Held(cancelled, InputAction::LeanRight));
        EXPECT_EQ(cancelled.lean, 0.0f);
        Set(rig, Button::RightTrigger, false);
        rig.Poll();
        Set(rig, Button::RightTrigger, true);
        const auto fresh = rig.Poll();
        EXPECT_EQ(Pressed(fresh, InputAction::TerrainDig), !dig);
        EXPECT_EQ(Pressed(fresh, InputAction::LeanRight), dig);
    }
}

TEST(GamepadTools, BothBumpersChooseBetweenBankingAndTending) {
    using Button = GamepadButton;
    for (const bool tend : {true, false}) {
        Rig rig;
        Set(rig, tend ? Button::LeftBumper : Button::RightBumper, true);
        rig.Poll();
        Set(rig, tend ? Button::RightBumper : Button::LeftBumper, true);
        rig.Poll();
        for (const auto button : {Button::DpadLeft, Button::DpadRight}) {
            const bool left = button == Button::DpadLeft;
            const auto bank = left ? InputAction::BankLeft : InputAction::BankRight;
            const auto farm = left ? InputAction::FarmWater : InputAction::FarmFertilize;
            Set(rig, button, true);
            const auto press = rig.Poll();
            EXPECT_TRUE(Pressed(press, tend ? farm : bank));
            EXPECT_EQ(press.pressed.count(), 1u);
            EXPECT_FALSE(Held(press, tend ? bank : farm));
            Set(rig, button, false);
            rig.Poll();
        }
        Set(rig, Button::RightBumper, false);
        Set(rig, Button::LeftBumper, false);
        EXPECT_TRUE(Quiet(rig.Poll()));
        EXPECT_EQ(rig.pad.Tool(), PadTool::Hands);
    }
}

TEST(GamepadTools, PauseRespectsTheSamePrimaryClaimAsPlay) {
    using Button = GamepadButton;
    Rig rig;
    auto layout = rig.pad.Bindings();
    layout.Bind(InputAction::Pause, Button::X, Button::RightBumper);
    rig.pad.SetBindings(layout);
    Set(rig, Button::RightBumper, true);
    rig.Poll();
    Set(rig, Button::LeftBumper, true);
    rig.Poll();
    Set(rig, Button::X, true);
    EXPECT_TRUE(Pressed(rig.Poll(), InputAction::Throw));
    EXPECT_FALSE(rig.pad.MenuPressed());
    Set(rig, Button::LeftBumper, false);
    EXPECT_TRUE(Quiet(rig.Poll()));
    EXPECT_FALSE(rig.pad.MenuPressed());
    Set(rig, Button::X, false);
    rig.Poll();
    Set(rig, Button::X, true);
    EXPECT_TRUE(Quiet(rig.Poll()));
    EXPECT_TRUE(rig.pad.MenuPressed());
}

TEST(GamepadTools, ChangingToolsCancelsAPartialTriggerClaim) {
    Rig rig;
    Set(rig, GamepadButton::LeftBumper, true);
    rig.backend.Axis(GamepadAxis::RightTrigger, 0.3f);
    ASSERT_GT(rig.Poll().lean, 0.0f);
    rig.pad.CycleTool();
    Set(rig, GamepadButton::RightTrigger, true);
    const auto held = rig.Poll();
    EXPECT_TRUE(held.held.none());
    EXPECT_EQ(held.lean, 0.0f);
    Set(rig, GamepadButton::LeftBumper, false);
    Set(rig, GamepadButton::RightTrigger, false);
    rig.Poll();
    Set(rig, GamepadButton::RightTrigger, true);
    EXPECT_TRUE(Pressed(rig.Poll(), InputAction::FarmPlant));
}

TEST(GamepadTools, ViewTappedOpensThePackAndHeldPutsAway) {
    Rig rig;
    PadModeContext context;
    context.put_away_possible = true;
    const auto at = [&](double seconds) {
        context.seconds = seconds;
        rig.pad.SetModeContext(context);
        return rig.Poll();
    };
    Set(rig, GamepadButton::Back, true);
    EXPECT_FALSE(Held(at(1.0), InputAction::Pack)) << "not before it is let go";
    Set(rig, GamepadButton::Back, false);
    GamepadFrame frame = at(1.1);
    EXPECT_TRUE(Pressed(frame, InputAction::Pack));
    EXPECT_FALSE(Held(frame, InputAction::PutAway));

    Set(rig, GamepadButton::Back, true);
    at(2.0);
    frame = at(2.0 + kPadHoldSeconds);
    EXPECT_TRUE(Pressed(frame, InputAction::PutAway));
    EXPECT_FALSE(Held(frame, InputAction::Pack));
    EXPECT_TRUE(Quiet(at(2.8)));
    Set(rig, GamepadButton::Back, false);
    EXPECT_FALSE(Held(at(3.0), InputAction::Pack)) << "a hold is not also a tap";

    // Nothing to put away: the pack opens as the button goes down.
    context.put_away_possible = false;
    Set(rig, GamepadButton::Back, true);
    EXPECT_TRUE(Pressed(at(4.0), InputAction::Pack));
}

TEST(GamepadTools, EitherReleaseEndsThePackChordExactlyOnce) {
    using Button = GamepadButton;
    for (const auto first : {Button::RightBumper, Button::Back}) {
        for (const auto duration : {0.1, kPadHoldSeconds}) {
            Rig rig;
            auto layout = rig.pad.Bindings();
            for (const auto action : {InputAction::Pack, InputAction::PutAway})
                layout.Bind(action, Button::Back, Button::RightBumper);
            rig.pad.SetBindings(layout);
            rig.pad.SetModeContext({.put_away_possible = true});
            Set(rig, Button::RightBumper, true);
            EXPECT_TRUE(Quiet(rig.Poll()));
            Set(rig, Button::Back, true);
            EXPECT_TRUE(Quiet(rig.Poll()));
            rig.pad.SetModeContext({.seconds = duration, .put_away_possible = true});
            Set(rig, first, false);
            const auto frame = rig.Poll();
            EXPECT_EQ(Pressed(frame, InputAction::Pack), duration < kPadHoldSeconds);
            EXPECT_EQ(Pressed(frame, InputAction::PutAway), duration >= kPadHoldSeconds);
            EXPECT_EQ(frame.pressed.count(), 1u);
            EXPECT_TRUE(Quiet(rig.Poll()));
            Set(rig, Button::RightBumper, false);
            Set(rig, Button::Back, false);
            EXPECT_TRUE(Quiet(rig.Poll()));
            EXPECT_EQ(rig.pad.Tool(), PadTool::Hands);
        }
    }
}

TEST(GamepadTools, LateModifierStillCancelsPlainPackTap) {
    Rig rig;
    rig.pad.SetModeContext({.put_away_possible = true});
    Set(rig, GamepadButton::Back, true);
    ASSERT_TRUE(Quiet(rig.Poll()));
    Set(rig, GamepadButton::LeftBumper, true);
    EXPECT_TRUE(Quiet(rig.Poll()));
    Set(rig, GamepadButton::Back, false);
    EXPECT_TRUE(Quiet(rig.Poll()));
}

TEST(GamepadTools, ModifierReleaseCannotBecomeDigOrFireUse) {
    Rig rig;
    SelectTool(rig, PadTool::Spade);
    for (const auto button : {GamepadButton::RightTrigger, GamepadButton::DpadUp}) {
        const bool trigger = button == GamepadButton::RightTrigger;
        const auto plain = trigger ? InputAction::TerrainDig : InputAction::InteractOther;
        const auto chord = trigger ? InputAction::LeanRight : InputAction::StanceTrimUp;
        Set(rig, GamepadButton::LeftBumper, true);
        Set(rig, button, true);
        const auto held = rig.Poll();
        EXPECT_TRUE(Pressed(held, chord));
        EXPECT_FALSE(Held(held, plain));
        Set(rig, GamepadButton::LeftBumper, false);
        EXPECT_FALSE(Held(rig.Poll(), plain));
        EXPECT_FALSE(Held(rig.Poll(), plain));
        Set(rig, button, false);
        EXPECT_TRUE(Quiet(rig.Poll()));
        Set(rig, button, true);
        EXPECT_TRUE(Pressed(rig.Poll(), plain));
        Set(rig, button, false);
        EXPECT_TRUE(Quiet(rig.Poll()));
    }
}

TEST(GamepadTools, AChordNeedsAFreshPrimaryEvenWhenReadingHeldActions) {
    Rig rig;
    // Exercise the sampler independently of the settings conflict check.
    auto layout = rig.pad.Bindings();
    layout.Bind(InputAction::TerrainDig, GamepadButton::LeftBumper, GamepadButton::RightBumper);
    rig.pad.SetBindings(layout);
    Set(rig, GamepadButton::LeftBumper, true);
    rig.Poll();
    Set(rig, GamepadButton::RightBumper, true);
    const auto guard = rig.Poll();
    EXPECT_TRUE(Pressed(guard, InputAction::Guard));
    EXPECT_FALSE(Held(guard, InputAction::TerrainDig));
    EXPECT_FALSE(Held(rig.Poll(), InputAction::TerrainDig));
    Set(rig, GamepadButton::LeftBumper, false);
    rig.Poll();
    Set(rig, GamepadButton::LeftBumper, true);
    const auto dig = rig.Poll();
    EXPECT_TRUE(Pressed(dig, InputAction::TerrainDig));
    EXPECT_FALSE(Held(dig, InputAction::Guard));
    EXPECT_TRUE(Held(rig.Poll(), InputAction::TerrainDig));
}

TEST(GamepadTools, LateBumperDoesNotConvertASqueezeIntoLean) {
    Rig rig;
    Set(rig, GamepadButton::RightTrigger, true);
    EXPECT_TRUE(Pressed(rig.Poll(), InputAction::Use));
    Set(rig, GamepadButton::LeftBumper, true);
    const auto late = rig.Poll();
    EXPECT_FALSE(Held(late, InputAction::LeanRight));
    EXPECT_EQ(late.lean, 0.0f);
    Set(rig, GamepadButton::RightTrigger, false);
    rig.Poll();
    Set(rig, GamepadButton::RightTrigger, true);
    const auto lean = rig.Poll();
    EXPECT_GT(lean.lean, 0.0f);
    EXPECT_EQ(lean.lean, lean.right_trigger);
}

TEST(GamepadTools, AConsumedBumperNeverCyclesOnEitherReleaseOrder) {
    for (const bool bumper_first : {false, true}) {
        Rig rig;
        auto layout = rig.pad.Bindings();
        layout.Bind(InputAction::Interact, GamepadButton::X, GamepadButton::RightBumper);
        rig.pad.SetBindings(layout);
        Set(rig, GamepadButton::RightBumper, true);
        EXPECT_TRUE(Quiet(rig.Poll()));
        Set(rig, GamepadButton::X, true);
        const auto chord = rig.Poll();
        EXPECT_TRUE(Pressed(chord, InputAction::Interact));
        EXPECT_EQ(chord.held.count(), 1u);
        Set(rig, bumper_first ? GamepadButton::RightBumper : GamepadButton::X, false);
        EXPECT_TRUE(Quiet(rig.Poll()));
        Set(rig, bumper_first ? GamepadButton::X : GamepadButton::RightBumper, false);
        EXPECT_TRUE(Quiet(rig.Poll()));
        EXPECT_EQ(rig.pad.Tool(), PadTool::Hands);
        TapTool(rig);
        EXPECT_EQ(rig.pad.Tool(), PadTool::Seeds);
    }
}

TEST(GamepadTools, ConflictingDigCannotTakeOverCyclingOrInteraction) {
    Rig rig;
    SelectTool(rig, PadTool::Spade);
    auto layout = rig.pad.Bindings();
    layout.Bind(InputAction::TerrainDig, GamepadButton::DpadDown);
    rig.pad.SetBindings(layout);
    Set(rig, GamepadButton::DpadDown, true);
    const auto open = rig.Poll();
    EXPECT_TRUE(Pressed(open, InputAction::Interact));
    EXPECT_FALSE(Held(open, InputAction::TerrainDig));
    Set(rig, GamepadButton::DpadDown, false);
    EXPECT_TRUE(Quiet(rig.Poll()));
    layout.Bind(InputAction::TerrainDig, GamepadButton::RightBumper);
    rig.pad.SetBindings(layout);
    TapTool(rig);
    EXPECT_EQ(rig.pad.Tool(), PadTool::Hands);
}

TEST(GamepadTools, ViewCannotChangeOwnersDuringAPress) {
    for (const auto tool : {PadTool::Spade, PadTool::Seeds}) {
        Rig rig;
        auto layout = rig.pad.Bindings();
        layout.Bind(InputAction::TerrainDig, GamepadButton::Back);
        rig.pad.SetBindings(layout);
        SelectTool(rig, tool);
        rig.pad.SetModeContext({.put_away_possible = true});
        Set(rig, GamepadButton::Back, true);
        const auto down = rig.Poll();
        EXPECT_EQ(Pressed(down, InputAction::TerrainDig), tool == PadTool::Spade);
        EXPECT_FALSE(Held(down, InputAction::Pack));
        TapTool(rig);
        rig.pad.SetModeContext({.seconds = 0.6, .put_away_possible = true});
        EXPECT_TRUE(Quiet(rig.Poll()));
        Set(rig, GamepadButton::Back, false);
        EXPECT_TRUE(Quiet(rig.Poll()));
    }
}

TEST(GamepadTools, ViewReleaseIncludesTimeSinceLastPoll) {
    for (const double release : {0.499, 0.5, 0.501}) {
        Rig rig;
        const auto at = [&](double seconds) {
            rig.pad.SetModeContext({.seconds = seconds, .put_away_possible = true});
            return rig.Poll();
        };
        Set(rig, GamepadButton::Back, true);
        EXPECT_TRUE(Quiet(at(0.0)));
        EXPECT_TRUE(Quiet(at(0.49)));
        Set(rig, GamepadButton::Back, false);
        const auto frame = at(release);
        EXPECT_EQ(Pressed(frame, InputAction::Pack), release < kPadHoldSeconds);
        EXPECT_EQ(Pressed(frame, InputAction::PutAway), release >= kPadHoldSeconds);
        EXPECT_EQ(frame.held, frame.pressed);
        EXPECT_TRUE(Quiet(at(0.6)));
    }
}

TEST(GamepadTools, FocusLossAndDeviceChangeCancelPendingReleases) {
    for (const bool disconnect : {false, true}) {
        Rig rig;
        rig.pad.SetModeContext({.put_away_possible = true});
        Set(rig, GamepadButton::Back, true);
        Set(rig, GamepadButton::RightBumper, true);
        EXPECT_TRUE(Quiet(rig.Poll()));
        if (disconnect) {
            rig.backend.Disconnect();
            EXPECT_TRUE(rig.Poll().disconnected_event);
            rig.backend.Connect();
        } else {
            rig.Own({.in_world = true, .window_focused = false});
            rig.Own(InWorld());
        }
        rig.pad.SetModeContext({.seconds = 0.5, .put_away_possible = true});
        Set(rig, GamepadButton::Back, false);
        Set(rig, GamepadButton::RightBumper, false);
        EXPECT_TRUE(Quiet(rig.Poll()));
        EXPECT_EQ(rig.pad.Tool(), PadTool::Hands);
        TapTool(rig);
    }
}

TEST(GamepadTools, SwimmingAndFlightKeepAscentAcrossModeChanges) {
    for (const bool swim : {false, true}) {
        Rig rig;
        const PadModeContext vertical{.noclip = !swim, .swimming = swim};
        rig.pad.SetModeContext(vertical);
        Set(rig, GamepadButton::RightBumper, true);
        const auto up = rig.Poll();
        EXPECT_TRUE(Pressed(up, InputAction::NoclipUp));
        EXPECT_EQ(up.held.count(), 1u);
        EXPECT_TRUE(Held(rig.Poll(), InputAction::NoclipUp));
        rig.pad.SetModeContext({});
        EXPECT_TRUE(Quiet(rig.Poll()));
        Set(rig, GamepadButton::RightBumper, false);
        EXPECT_TRUE(Quiet(rig.Poll()));

        Set(rig, GamepadButton::RightBumper, true);
        EXPECT_TRUE(Quiet(rig.Poll()));
        rig.pad.SetModeContext(vertical);
        EXPECT_TRUE(Held(rig.Poll(), InputAction::NoclipUp));
        Set(rig, GamepadButton::RightBumper, false);
        EXPECT_TRUE(Quiet(rig.Poll()));
        EXPECT_EQ(rig.pad.Tool(), PadTool::Hands);
        rig.pad.SetModeContext({});
        TapTool(rig);
    }
}

TEST(GamepadTools, SharedAscentReturnsToHandsWithoutReplayingTheSpadeTrigger) {
    Rig rig;
    SelectTool(rig, PadTool::Spade);
    Set(rig, GamepadButton::RightTrigger, true);
    ASSERT_TRUE(Pressed(rig.Poll(), InputAction::TerrainDig));
    rig.pad.SetModeContext({.swimming = true});
    EXPECT_TRUE(Quiet(rig.Poll()));
    EXPECT_EQ(rig.pad.Tool(), PadTool::Hands);
    Set(rig, GamepadButton::RightTrigger, false);
    rig.Poll();
    Set(rig, GamepadButton::RightTrigger, true);
    const auto use = rig.Poll();
    EXPECT_TRUE(Pressed(use, InputAction::Use));
    EXPECT_FALSE(Held(use, InputAction::TerrainDig));
    Set(rig, GamepadButton::RightTrigger, false);
    rig.Poll();
    rig.pad.CycleTool(); // an independent keyboard or mouse binding
    rig.pad.SetModeContext({.swimming = true});
    EXPECT_TRUE(Quiet(rig.Poll()));
    EXPECT_EQ(rig.pad.Tool(), PadTool::Seeds);
}

TEST(GamepadTools, EnteringNoclipFreesSharedAscentAndTheToolTrigger) {
    Rig rig;
    SelectTool(rig, PadTool::Spade);
    Set(rig, GamepadButton::RightTrigger, true);
    ASSERT_TRUE(Pressed(rig.Poll(), InputAction::TerrainDig));
    rig.pad.SetModeContext({.noclip = true});
    EXPECT_EQ(rig.pad.Tool(), PadTool::Hands);
    EXPECT_TRUE(Quiet(rig.Poll()));
    Set(rig, GamepadButton::RightTrigger, false);
    rig.Poll();
    Set(rig, GamepadButton::RightBumper, true);
    EXPECT_TRUE(Held(rig.Poll(), InputAction::NoclipUp));
    Set(rig, GamepadButton::RightBumper, false);
    EXPECT_TRUE(Quiet(rig.Poll()));
    EXPECT_EQ(rig.pad.Tool(), PadTool::Hands);
}

TEST(GamepadTools, ASeparateToolChordStillCyclesWhileSwimming) {
    Rig rig;
    SelectTool(rig, PadTool::Spade);
    auto layout = rig.pad.Bindings();
    layout.Bind(InputAction::NextTool, GamepadButton::X, GamepadButton::RightBumper);
    rig.pad.SetBindings(layout);
    rig.pad.SetModeContext({.swimming = true});
    Set(rig, GamepadButton::RightBumper, true);
    EXPECT_TRUE(Pressed(rig.Poll(), InputAction::NoclipUp));
    Set(rig, GamepadButton::RightBumper, false);
    EXPECT_TRUE(Quiet(rig.Poll()));
    ASSERT_EQ(rig.pad.Tool(), PadTool::Spade);
    Set(rig, GamepadButton::RightBumper, true);
    Set(rig, GamepadButton::X, true);
    EXPECT_TRUE(Quiet(rig.Poll()));
    Set(rig, GamepadButton::X, false);
    EXPECT_TRUE(Pressed(rig.Poll(), InputAction::NextTool));
    Set(rig, GamepadButton::RightBumper, false);
    EXPECT_TRUE(Quiet(rig.Poll()));
    EXPECT_EQ(rig.pad.Tool(), PadTool::Hands);
}

TEST(GamepadTools, StartIsSeenInPlayOnce) {
    Rig rig;
    Set(rig, GamepadButton::Start, true);
    rig.Poll();
    EXPECT_TRUE(rig.pad.MenuPressed());
    rig.Poll();
    EXPECT_FALSE(rig.pad.MenuPressed());
}

} // namespace
} // namespace Luminumbra::Client::Input
