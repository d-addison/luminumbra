// Gamepad seam contracts, headless through a fake backend:
//  (1) dead zones are radial, rescaled, and reject non-finite input;
//  (2) hot-plug: disconnect, reconnect and device swaps between polls;
//  (3) gamepad actions obey the keyboard ownership router: a capturing surface blocks
//      them, and nothing held or pressed through a capture ever replays when it closes;
//  (4) the GLFW backend's axis conversion matches the backend contract.
#include "app/UiInputRouter.h"
#include "input/GamepadGate.h"
#include "input/GamepadInput.h"
#include "input/GlfwGamepadBackend.h"

#include <gtest/gtest.h>

#include <cmath>
#include <limits>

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
    EXPECT_FALSE(Pressed(frame, InputAction::Shutter));
    EXPECT_GT(frame.right_trigger, 0.0f);
    rig.backend.Axis(GamepadAxis::RightTrigger, 0.9f);
    frame = rig.Poll();
    EXPECT_TRUE(Pressed(frame, InputAction::Shutter));
    EXPECT_TRUE(Held(frame, InputAction::Shutter));
    // Inside the hysteresis band the trigger stays down without a second press.
    rig.backend.Axis(GamepadAxis::RightTrigger, 0.5f);
    frame = rig.Poll();
    EXPECT_TRUE(Held(frame, InputAction::Shutter));
    EXPECT_FALSE(Pressed(frame, InputAction::Shutter));
    rig.backend.Axis(GamepadAxis::RightTrigger, 0.1f);
    frame = rig.Poll();
    EXPECT_FALSE(Held(frame, InputAction::Shutter));
    rig.backend.Axis(GamepadAxis::RightTrigger, 0.9f);
    EXPECT_TRUE(Pressed(rig.Poll(), InputAction::Shutter));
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

TEST(GamepadBindingsTest, DefaultsRebindUnbindAndShare) {
    const GamepadBindings defaults = GamepadBindings::Defaults();
    EXPECT_EQ(defaults.Get(InputAction::Jump), GamepadButton::A);
    EXPECT_FALSE(defaults.Get(InputAction::FarmPlant).has_value());

    Rig rig;
    rig.pad.Bindings().Bind(InputAction::Jump, GamepadButton::X);
    rig.pad.Bindings().Bind(InputAction::FarmPlant, GamepadButton::X);
    rig.pad.Bindings().Unbind(InputAction::Crouch);
    rig.backend.Press(GamepadButton::A);
    rig.backend.Press(GamepadButton::B);
    GamepadFrame frame = rig.Poll();
    EXPECT_FALSE(Pressed(frame, InputAction::Jump));
    EXPECT_FALSE(Pressed(frame, InputAction::Crouch));
    rig.backend.Press(GamepadButton::X);
    frame = rig.Poll();
    EXPECT_TRUE(Pressed(frame, InputAction::Jump));
    EXPECT_TRUE(Pressed(frame, InputAction::FarmPlant));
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
} // namespace
} // namespace Luminumbra::Client::Input
