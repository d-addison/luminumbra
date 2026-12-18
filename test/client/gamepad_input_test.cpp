// Gamepad seam contracts, headless through a fake backend:
//  (1) dead zones are radial, rescaled, and reject non-finite input;
//  (2) hot-plug: disconnect, reconnect and device swaps between polls;
//  (3) gamepad actions obey the keyboard ownership router: a capturing surface blocks
//      them, and nothing held or pressed through a capture ever replays when it closes;
//  (4) the GLFW backend's axis conversion matches the backend contract;
//  (5) a controller can close the Codex while it owns input, by a fresh press only, and
//      nothing else passes while gameplay is blocked;
//  (6) a GLFW slot re-assigned to another pad between two polls is a new connection;
//  (7) GameInput v4 button masks, axes and connection changes obey the same contract.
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

UiInputOwnership CodexOwnsInput() {
    UiInputOwnership ownership = InWorld();
    ownership.rml_interaction = true;
    return ownership;
}

GamepadFrame PollWithCodexOpen(Rig& rig) {
    return rig.pad.Poll(MakeGamepadGate(rig.router, true));
}

TEST(GamepadDismiss, FreshTogglePressClosesTheCodexWhileItOwnsInput) {
    Rig rig;
    // The press that opens the Codex arrives through the normal gameplay path.
    rig.backend.Press(GamepadButton::DpadDown);
    ASSERT_TRUE(Pressed(rig.Poll(), InputAction::ToggleCodex));

    rig.Own(CodexOwnsInput());
    ASSERT_FALSE(rig.router.GameplayAllowed());
    // Still held from opening it: not a fresh press, so it must not close it again.
    GamepadFrame frame = PollWithCodexOpen(rig);
    EXPECT_FALSE(frame.dismiss_screen);
    EXPECT_TRUE(Quiet(frame));

    rig.backend.Release(GamepadButton::DpadDown);
    EXPECT_FALSE(PollWithCodexOpen(rig).dismiss_screen);

    rig.backend.Press(GamepadButton::DpadDown);
    frame = PollWithCodexOpen(rig);
    EXPECT_TRUE(frame.dismiss_screen);
    // Dismissal never lets an action through.
    EXPECT_TRUE(Quiet(frame));
    // Holding it is one dismissal, not one per poll.
    EXPECT_FALSE(PollWithCodexOpen(rig).dismiss_screen);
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

TEST(GamepadDismiss, BackCannotDismissACoveredOrUnfocusedScreen) {
    for (const auto flag : {&UiInputOwnership::console_open,
                            &UiInputOwnership::binding_capture,
                            &UiInputOwnership::interactive_panel,
                            &UiInputOwnership::window_focused}) {
        Rig rig;
        auto covered = CodexOwnsInput();
        covered.*flag = !(covered.*flag);
        rig.Own(covered);
        rig.backend.Press(GamepadButton::B);
        EXPECT_FALSE(PollWithCodexOpen(rig).dismiss_screen);
        rig.Own(CodexOwnsInput());
        EXPECT_FALSE(PollWithCodexOpen(rig).dismiss_screen);
        rig.backend.Release(GamepadButton::B);
        PollWithCodexOpen(rig);
        rig.backend.Press(GamepadButton::B);
        EXPECT_TRUE(PollWithCodexOpen(rig).dismiss_screen);
    }
}

TEST(GamepadDismiss, BackButtonAlsoClosesTheCodex) {
    Rig rig;
    rig.Own(CodexOwnsInput());
    rig.backend.Press(GamepadButton::B);
    const GamepadFrame frame = PollWithCodexOpen(rig);
    EXPECT_TRUE(frame.dismiss_screen);
    EXPECT_TRUE(Quiet(frame));
}

TEST(GamepadDismiss, EveryOtherButtonStaysSuppressedWhileTheCodexOwnsInput) {
    const std::set<GamepadButton> dismiss = {GamepadButton::B, GamepadButton::DpadDown};
    for (std::size_t i = 0; i < kGamepadButtonCount; ++i) {
        const auto button = static_cast<GamepadButton>(i);
        if (dismiss.count(button))
            continue;
        Rig rig;
        rig.Own(CodexOwnsInput());
        rig.backend.Press(button);
        const GamepadFrame frame = PollWithCodexOpen(rig);
        EXPECT_FALSE(frame.dismiss_screen) << "button " << i;
        EXPECT_TRUE(Quiet(frame)) << "button " << i;
    }
    Rig rig;
    rig.Own(CodexOwnsInput());
    rig.backend.Axis(GamepadAxis::LeftY, 1.0f);
    rig.backend.Axis(GamepadAxis::RightX, 1.0f);
    rig.backend.Axis(GamepadAxis::RightTrigger, 1.0f);
    const GamepadFrame frame = PollWithCodexOpen(rig);
    EXPECT_FALSE(frame.dismiss_screen);
    EXPECT_TRUE(Quiet(frame));
}

TEST(GamepadDismiss, FollowsTheCodexToggleBinding) {
    Rig rig;
    rig.pad.Bindings().Bind(InputAction::ToggleCodex, GamepadButton::Y);
    rig.Own(CodexOwnsInput());
    rig.backend.Press(GamepadButton::DpadDown);
    EXPECT_FALSE(PollWithCodexOpen(rig).dismiss_screen);
    rig.backend.Release(GamepadButton::DpadDown);
    PollWithCodexOpen(rig);
    rig.backend.Press(GamepadButton::Y);
    EXPECT_TRUE(PollWithCodexOpen(rig).dismiss_screen);
}

TEST(GamepadDismiss, ReboundChordRequiresItsModifierAndAFreshButton) {
    Rig rig;
    rig.pad.Bindings().Bind(InputAction::ToggleCodex, GamepadButton::Y, GamepadButton::LeftBumper);
    rig.Own(CodexOwnsInput());
    rig.backend.Press(GamepadButton::Y);
    EXPECT_FALSE(PollWithCodexOpen(rig).dismiss_screen);
    rig.backend.Press(GamepadButton::LeftBumper);
    EXPECT_FALSE(PollWithCodexOpen(rig).dismiss_screen);
    rig.backend.Release(GamepadButton::Y);
    PollWithCodexOpen(rig);
    rig.backend.Press(GamepadButton::Y);
    EXPECT_TRUE(PollWithCodexOpen(rig).dismiss_screen);
}

TEST(GamepadDismiss, OnlyWhenTheHostReportsADismissibleScreenAndGameplayIsBlocked) {
    Rig rig;
    // Gameplay blocked by something else (a capture): no dismissal even on a fresh press.
    UiInputOwnership capture = InWorld();
    capture.binding_capture = true;
    rig.Own(capture);
    rig.backend.Press(GamepadButton::DpadDown);
    GamepadFrame frame = rig.Poll();
    EXPECT_FALSE(frame.dismiss_screen);
    EXPECT_TRUE(Quiet(frame));

    // Gameplay allowed: the press is the ordinary toggle, never a dismissal.
    Rig open_rig;
    open_rig.backend.Press(GamepadButton::DpadDown);
    frame = open_rig.pad.Poll(MakeGamepadGate(open_rig.router, true));
    EXPECT_FALSE(frame.dismiss_screen);
    EXPECT_TRUE(Pressed(frame, InputAction::ToggleCodex));
}

TEST(GamepadDismiss, AButtonHeldWhenThePadAppearsNeverDismisses) {
    FakeBackend backend;
    GamepadInput pad(backend);
    UiInputRouter router;
    router.SetOwnership(CodexOwnsInput());
    backend.Connect();
    backend.Press(GamepadButton::B);
    const GamepadFrame frame = pad.Poll(MakeGamepadGate(router, true));
    EXPECT_TRUE(frame.connected_event);
    EXPECT_FALSE(frame.dismiss_screen);
}

TEST(GamepadDismiss, TheClosingPressDoesNotReopenTheCodex) {
    Rig rig;
    rig.Own(CodexOwnsInput());
    rig.backend.Press(GamepadButton::DpadDown);
    ASSERT_TRUE(PollWithCodexOpen(rig).dismiss_screen);
    // The host closes the Codex; ownership returns to gameplay with the button still down.
    rig.Own(InWorld());
    GamepadFrame frame = rig.Poll();
    EXPECT_FALSE(Pressed(frame, InputAction::ToggleCodex));
    EXPECT_TRUE(Quiet(frame));
    rig.backend.Release(GamepadButton::DpadDown);
    rig.Poll();
    rig.backend.Press(GamepadButton::DpadDown);
    EXPECT_TRUE(Pressed(rig.Poll(), InputAction::ToggleCodex));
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
} // namespace
} // namespace Luminumbra::Client::Input
