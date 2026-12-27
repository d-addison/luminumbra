// Drives the production GLFW key callback, ownership refresh, UI input router,
// developer console and LocalBodyHost together. A Jump or Crouch pressed in the
// same event batch that opens a capturing surface must never replay after the
// surface closes, while the player keeps sending neutral commands.

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include "app/ClientAppContext.h"
#include "app/InputCallbacks.h"
#include "app/UiInputRouter.h"
#include "app/WindowModeControls.h"
#include "debug/DeveloperConsole.h"
#include "input/GamepadGate.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "player/LocalBodyHost.h"
#include "rendering/Camera.h"
#include "ui/Rml_UIManager.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace body = luminumbra::body;
using Luminumbra::Client::InputAction;
using Luminumbra::Client::LocalBodyHost;
using Kind = Luminumbra::Client::BodyCaptureFeedbackKind;
using namespace Luminumbra::Client::App;

constexpr int kConsoleToggleKey = GLFW_KEY_F1;

class InputCaptureOneShotTest : public testing::Test {
protected:
    void SetUp() override {
        glfw_ready_ = glfwInit() == GLFW_TRUE;
        ASSERT_TRUE(glfw_ready_) << "glfwInit failed";
        glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        window_ = glfwCreateWindow(64, 64, "input_capture_one_shot_test", nullptr, nullptr);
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
        player_ = std::make_unique<LocalBodyHost>(*camera_, initial);

        bindings_.app = &app_;
        bindings_.router = &router_;
        bindings_.developerConsole = &console_;
        bindings_.in_world = true;
        bindings_.window_focused = true;
        bindings_.systemConfig = &config_;
        bindings_.windowState = &windowState_;
        bindings_.camera = &camera_;
        bindings_.localBody = player_.get();
        bindings_.uiManager = &uiManager_;
        glfwSetWindowUserPointer(window_, &bindings_);

        // The main loop refreshes ownership before and after polling events.
        RefreshInputOwnership(window_);
        ASSERT_EQ(router_.Owner(), InputOwner::Gameplay);
        ASSERT_FALSE(console_.IsOpen());
    }

    void TearDown() override {
        player_.reset();
        if (window_)
            glfwDestroyWindow(window_);
        if (glfw_ready_)
            glfwTerminate();
    }

    void Key(int key, int action) {
        key_callback(window_, key, 0, action, 0);
    }
    // The main loop refreshes ownership once after glfwPollEvents returns.
    void EndOfBatch() {
        RefreshInputOwnership(window_);
    }
    // Exactly these changes happened to captured presses since the last call.
    void ExpectFeedback(std::initializer_list<std::pair<Kind, InputAction>> expected,
                        const char* why) {
        const auto feedback = player_->TakeFeedback();
        ASSERT_EQ(feedback.size(), expected.size()) << why;
        std::size_t i = 0;
        for (const auto& [kind, action] : expected) {
            EXPECT_EQ(feedback[i].kind, kind) << why;
            EXPECT_EQ(feedback[i].action, action) << why;
            ++i;
        }
    }
    body::BodyIntentV1 NextCommand() {
        body::BodyIntentV1 command;
        EXPECT_TRUE(player_->Dispatch(++tick_, [&](const auto& intent) {
            command = intent;
            return true;
        })) << "the player must keep sending commands";
        return command;
    }
    // One simulation tick that carries no input at all.
    void ExpectNeutralCommand() {
        const auto command = NextCommand();
        EXPECT_TRUE(command.edges.empty());
        EXPECT_EQ(command.held, 0u);
        EXPECT_EQ(command.axes, decltype(command.axes){});
    }

    void PressOpenReleaseClose(InputAction action) {
        const int key = player_->key(action);

        // One event batch: the action key, then the key that opens the console.
        Key(key, GLFW_PRESS);
        ExpectFeedback({{Kind::Pending, action}}, "the press must queue a one-shot action");
        Key(kConsoleToggleKey, GLFW_PRESS);
        Key(kConsoleToggleKey, GLFW_RELEASE);
        EndOfBatch();
        ASSERT_TRUE(console_.IsOpen());
        EXPECT_NE(router_.Owner(), InputOwner::Gameplay);
        ExpectFeedback({{Kind::Withdrawn, action}}, "opening capture must clear the queue");

        // Capture is open: the simulation still steps, with neutral input.
        ExpectNeutralCommand();

        // Released while open, then another tick in the same capture.
        Key(key, GLFW_RELEASE);
        EndOfBatch();
        ExpectNeutralCommand();

        // Close the console in a later batch; nothing may replay.
        Key(kConsoleToggleKey, GLFW_PRESS);
        Key(kConsoleToggleKey, GLFW_RELEASE);
        EndOfBatch();
        ASSERT_FALSE(console_.IsOpen());
        EXPECT_EQ(router_.Owner(), InputOwner::Gameplay);
        ExpectNeutralCommand();
        ExpectFeedback({}, "nothing replays");
    }

    void PressedWhileOpenIsNeverQueued(InputAction action) {
        const int key = player_->key(action);
        Key(kConsoleToggleKey, GLFW_PRESS);
        Key(kConsoleToggleKey, GLFW_RELEASE);
        EndOfBatch();
        ASSERT_TRUE(console_.IsOpen());

        Key(key, GLFW_PRESS);
        EndOfBatch();
        ExpectFeedback({}, "captured press");
        Key(key, GLFW_RELEASE);
        EndOfBatch();

        Key(kConsoleToggleKey, GLFW_PRESS);
        Key(kConsoleToggleKey, GLFW_RELEASE);
        EndOfBatch();
        ASSERT_FALSE(console_.IsOpen());
        ExpectNeutralCommand();
    }

    // Capture opened by a command or UI action rather than a key callback: only the
    // refresh after event polling observes the transition before the next tick.
    void CaptureOpenedWithoutKeyEvent(InputAction action) {
        const int key = player_->key(action);
        Key(key, GLFW_PRESS);
        ExpectFeedback({{Kind::Pending, action}}, "queued press");
        console_.SetOpen(true);
        EndOfBatch();
        ASSERT_TRUE(console_.IsOpen());
        ExpectFeedback({{Kind::Withdrawn, action}}, "capture after the poll");
        ExpectNeutralCommand();

        Key(key, GLFW_RELEASE);
        console_.SetOpen(false);
        EndOfBatch();
        ASSERT_FALSE(console_.IsOpen());
        ExpectNeutralCommand();
    }

    bool glfw_ready_ = false;
    GLFWwindow* window_ = nullptr;
    ClientAppContext app_;
    UiInputRouter router_;
    Luminumbra::Client::Debug::DeveloperConsole console_;
    luminumbra::core::SystemConfig config_;
    WindowState windowState_;
    std::unique_ptr<Luminumbra::Rendering::Camera> camera_;
    std::unique_ptr<LocalBodyHost> player_;
    std::uint64_t tick_ = 0;
    std::unique_ptr<Luminumbra::Client::Rml_UIManager> uiManager_;
    InputCallbackBindings bindings_;
};

TEST_F(InputCaptureOneShotTest, UncapturedActionStaysQueuedUntilTheNextUpdate) {
    for (const InputAction action : {InputAction::Jump, InputAction::Crouch}) {
        Key(player_->key(action), GLFW_PRESS);
        EndOfBatch();
        ExpectFeedback({{Kind::Pending, action}}, "queued press");
        const auto command = NextCommand();
        const auto* verb = Luminumbra::Client::BodyVerbSpec(action);
        ASSERT_NE(verb, nullptr);
        ASSERT_EQ(command.edges.size(), 1u);
        EXPECT_EQ(command.edges[0].verb, verb->verb);
        EXPECT_EQ(command.edges[0].direction, body::EdgeDirection::Down);
        EXPECT_TRUE(NextCommand().edges.empty()) << "a sent press must not repeat";
        Key(player_->key(action), GLFW_RELEASE);
    }
}

TEST_F(InputCaptureOneShotTest, ReboundSeedDropNeedsANewReleaseAfterConsoleOrFocusChanges) {
    constexpr auto drop = InputAction::FarmDropSeed;
    ASSERT_EQ(player_->key(drop), GLFW_KEY_B);
    EXPECT_EQ(player_->key(InputAction::Guard), GLFW_KEY_0);
    config_.user().keybinds["FarmDropSeed"] = GLFW_KEY_9;
    player_->ApplyKeyBindings(config_);
    const int key = player_->key(drop);
    ASSERT_EQ(key, GLFW_KEY_9);
    const auto sample = [&](int action) {
        Key(key, action);
        EndOfBatch();
        return player_->Commands().TakeSeedDrops() == 1;
    };
    for (const bool console : {true, false}) {
        EXPECT_FALSE(sample(GLFW_RELEASE));
        if (console) {
            console_.SetOpen(true);
            RefreshInputOwnership(window_);
            ASSERT_FALSE(router_.GameplayAllowed());
            console_.SetOpen(false);
        } else {
            window_focus_callback(window_, GLFW_FALSE);
            ASSERT_FALSE(router_.GameplayAllowed());
            window_focus_callback(window_, GLFW_TRUE);
        }
        EndOfBatch();
        ASSERT_TRUE(router_.GameplayAllowed());
        EXPECT_FALSE(sample(GLFW_PRESS));
        EXPECT_FALSE(sample(GLFW_REPEAT));
        EXPECT_FALSE(sample(GLFW_RELEASE));
        EXPECT_TRUE(sample(GLFW_PRESS));
        EXPECT_FALSE(sample(GLFW_REPEAT));
        ExpectNeutralCommand();
    }
}

TEST_F(InputCaptureOneShotTest, SeedDropRejectsConflictingSavedKey) {
    config_.user().keybinds["FarmDropSeed"] = player_->key(InputAction::Jump);
    player_->ApplyKeyBindings(config_);
    const auto key = player_->key(InputAction::Jump);
    Key(key, GLFW_RELEASE);
    Key(key, GLFW_PRESS);
    Key(key, GLFW_RELEASE);
    EndOfBatch();
    EXPECT_EQ(player_->Commands().TakeSeedDrops(), 0u);
    EXPECT_FALSE(NextCommand().edges.empty());
}

TEST_F(InputCaptureOneShotTest, JumpPressedBeforeConsoleOpensInSameBatchNeverFires) {
    PressOpenReleaseClose(InputAction::Jump);
}

TEST_F(InputCaptureOneShotTest, CrouchPressedBeforeConsoleOpensInSameBatchNeverFires) {
    PressOpenReleaseClose(InputAction::Crouch);
}

TEST_F(InputCaptureOneShotTest, JumpPressedWhileConsoleIsOpenIsNeverQueued) {
    PressedWhileOpenIsNeverQueued(InputAction::Jump);
}

TEST_F(InputCaptureOneShotTest, CrouchPressedWhileConsoleIsOpenIsNeverQueued) {
    PressedWhileOpenIsNeverQueued(InputAction::Crouch);
}

TEST_F(InputCaptureOneShotTest, JumpQueuedBeforeCaptureOpensOutsideKeyEventIsClearedAfterPoll) {
    CaptureOpenedWithoutKeyEvent(InputAction::Jump);
}

TEST_F(InputCaptureOneShotTest, CrouchQueuedBeforeCaptureOpensOutsideKeyEventIsClearedAfterPoll) {
    CaptureOpenedWithoutKeyEvent(InputAction::Crouch);
}

TEST_F(InputCaptureOneShotTest, PauseAndConsoleBackRestoreTheirExactOriginOnReopen) {
    const auto play = router_.Contexts().Focused();
    const auto registrations = router_.Contexts().RegisteredCount();
    const auto tap = [this](int key) {
        Key(key, GLFW_PRESS);
        Key(key, GLFW_RELEASE);
    };
    for (int iteration = 0; iteration < 3; ++iteration) {
        tap(GLFW_KEY_ESCAPE);
        ASSERT_TRUE(app_.hud.paused);
        const auto pause = router_.Contexts().Focused();
        EXPECT_NE(pause, play);
        EXPECT_EQ(router_.Owner(), InputOwner::RmlUi);
        EXPECT_EQ(glfwGetInputMode(window_, GLFW_CURSOR), GLFW_CURSOR_NORMAL);
        tap(kConsoleToggleKey);
        EXPECT_TRUE(console_.IsOpen());
        EXPECT_EQ(router_.Owner(), InputOwner::Developer);
        tap(GLFW_KEY_ESCAPE);
        EXPECT_FALSE(console_.IsOpen());
        EXPECT_TRUE(app_.hud.paused);
        EXPECT_EQ(router_.Contexts().Focused(), pause);
        tap(GLFW_KEY_ESCAPE);
        EXPECT_FALSE(app_.hud.paused);
        EXPECT_EQ(router_.Contexts().Focused(), play);
        EXPECT_EQ(router_.Contexts().RegisteredCount(), registrations);
        EXPECT_EQ(glfwGetInputMode(window_, GLFW_CURSOR), GLFW_CURSOR_DISABLED);
    }
}

TEST_F(InputCaptureOneShotTest, BackDoesNotDismissPauseUnderAnotherRegisteredMenu) {
    SetGamePaused(window_, true);
    const auto pause = router_.Contexts().Focused();
    ScopedInputContext menu(router_.Contexts(), {InputOwner::RmlUi, CursorMode::Visible});
    ASSERT_TRUE(router_.Contexts().Focus(menu.Id()));
    Key(GLFW_KEY_ESCAPE, GLFW_PRESS);
    Key(GLFW_KEY_ESCAPE, GLFW_RELEASE);
    EXPECT_TRUE(app_.hud.paused);
    EXPECT_EQ(router_.Contexts().Focused(), pause);
}

TEST(UiNavigationKeys, TheLeftBumperHoldsAnItemAndNoTwoButtonsMeanTheSame) {
    using Luminumbra::Client::Input::GamepadButton;
    EXPECT_EQ(UiNavigationKey(GamepadButton::LeftBumper, true), GLFW_KEY_H);
    EXPECT_EQ(UiNavigationKey(GamepadButton::LeftBumper, false), GLFW_KEY_UNKNOWN);
    EXPECT_EQ(UiNavigationKey(GamepadButton::RightBumper, true), GLFW_KEY_TAB);
    EXPECT_EQ(UiNavigationKey(GamepadButton::DpadUp, true), GLFW_KEY_UP);
    EXPECT_EQ(UiNavigationKey(GamepadButton::DpadDown, true), GLFW_KEY_DOWN);
    EXPECT_EQ(UiNavigationKey(GamepadButton::DpadLeft, true), GLFW_KEY_LEFT);
    EXPECT_EQ(UiNavigationKey(GamepadButton::DpadRight, true), GLFW_KEY_RIGHT);
    std::vector<int> keys;
    for (int button = 0; button < static_cast<int>(GamepadButton::Count); ++button) {
        const int key = UiNavigationKey(static_cast<GamepadButton>(button), true);
        if (key == GLFW_KEY_UNKNOWN)
            continue;
        EXPECT_EQ(std::count(keys.begin(), keys.end(), key), 0) << key;
        keys.push_back(key);
    }
    EXPECT_EQ(keys.size(), 9u);
}

TEST_F(InputCaptureOneShotTest, FreeCameraGamepadChordAndBackNeverReachThePlayer) {
    using namespace Luminumbra::Client::Input;
    struct Pad final : IGamepadBackend {
        GamepadRawState state;
        const char* Name() const override {
            return "test";
        }
        GamepadRawState Poll() override {
            return state;
        }
    } backend;
    backend.state.connected = true;
    backend.state.device_id = 1;
    GamepadInput pad(backend);
    auto layout = pad.Bindings();
    layout.Bind(InputAction::Screenshot, GamepadButton::A, GamepadButton::LeftBumper);
    pad.SetBindings(layout);
    const auto poll = [&] {
        const auto frame = pad.Poll(MakeGamepadGate(router_));
        EXPECT_TRUE(frame.pressed.none());
        EXPECT_TRUE(frame.held.none());
        DispatchUiNavigation(window_, pad);
    };
    poll();
    Key(player_->key(InputAction::ToggleFreeCamera), GLFW_PRESS);
    Key(player_->key(InputAction::ToggleFreeCamera), GLFW_RELEASE);
    ASSERT_TRUE(app_.hud.freeCamera.active());
    auto& buttons = backend.state.buttons;
    buttons.set(static_cast<std::size_t>(GamepadButton::A));
    poll();
    EXPECT_FALSE(app_.hud.freeCamera.TakeScreenshotRequest());
    buttons.reset();
    buttons.set(static_cast<std::size_t>(GamepadButton::LeftBumper));
    poll();
    buttons.set(static_cast<std::size_t>(GamepadButton::A));
    poll();
    EXPECT_TRUE(app_.hud.freeCamera.TakeScreenshotRequest());
    ExpectNeutralCommand();
    buttons.set(static_cast<std::size_t>(GamepadButton::B));
    poll();
    EXPECT_FALSE(app_.hud.freeCamera.active());
    poll();
    ExpectNeutralCommand();
    EXPECT_TRUE(router_.GameplayAllowed());
}

TEST_F(InputCaptureOneShotTest, ResizeAndFocusLossNeutralizeEvenWithinOneEventBatch) {
    const int jump = player_->key(InputAction::Jump);
    for (const int width : {800, 0, -1}) {
        Key(jump, GLFW_PRESS);
        ExpectFeedback({{Kind::Pending, InputAction::Jump}}, "queued press");
        app_.input.firstMouse = false;
        if (width < 0) {
            window_focus_callback(window_, GLFW_FALSE);
            EXPECT_FALSE(router_.CursorCaptured());
            window_focus_callback(window_, GLFW_TRUE);
        } else {
            framebuffer_size_callback(window_, width, 600);
        }
        EXPECT_TRUE(app_.input.firstMouse);
        EXPECT_FALSE(router_.GameplayKeyAllowed(jump));
        EXPECT_TRUE(router_.Contexts().TakeReleasedKeys().test(static_cast<std::size_t>(jump)));
        ExpectFeedback({{Kind::Withdrawn, InputAction::Jump}}, "neutralized once");
        ExpectNeutralCommand();
        Key(jump, GLFW_RELEASE);
        EXPECT_TRUE(router_.GameplayKeyAllowed(jump));
    }
}

TEST_F(InputCaptureOneShotTest, FreeCameraTakesTheViewWithoutMovingOrTurningThePlayer) {
    const auto tap = [this](int key) {
        Key(key, GLFW_PRESS);
        Key(key, GLFW_RELEASE);
    };
    config_.user().mouse_sensitivity = 0.5f;
    config_.user().keybinds["NoclipUp"] = GLFW_KEY_F12;
    config_.user().keybinds["Screenshot"] = player_->key(InputAction::Jump);
    player_->ApplyKeyBindings(config_);
    ASSERT_EQ(player_->key(InputAction::Screenshot), player_->key(InputAction::Jump));
    ASSERT_NE(player_->key(InputAction::Screenshot), player_->key(InputAction::NoclipUp));
    config_.user().invert_look = true;
    RefreshInputSettings(window_);
    content_scale_callback(window_, 2.0f, 1.5f);
    EXPECT_FLOAT_EQ(router_.Contexts().Settings().dpi_x, 2.0f);
    EXPECT_FLOAT_EQ(router_.Contexts().Settings().dpi_y, 1.5f);
    tap(player_->key(InputAction::ToggleFreeCamera));
    ASSERT_TRUE(app_.hud.freeCamera.active());
    EXPECT_FALSE(router_.GameplayAllowed());
    EXPECT_FALSE(router_.GameplayKeyAllowed(GLFW_KEY_W));
    EXPECT_TRUE(router_.FreeCameraKeyAllowed(GLFW_KEY_W));
    const float pitch = camera_->Pitch;
    mouse_callback(window_, 10, 20);
    mouse_callback(window_, 10, 30);
    EXPECT_FLOAT_EQ(camera_->Pitch, pitch + 5.0f);
    app_.hud.freeCamera.ShowPlayer(*camera_);
    EXPECT_FLOAT_EQ(camera_->Pitch, pitch) << "the player update must see the player's own view";
    app_.hud.freeCamera.Apply(*camera_);
    EXPECT_FLOAT_EQ(camera_->Pitch, pitch + 5.0f);
    tap(player_->key(InputAction::Jump));
    ExpectNeutralCommand();
    EXPECT_TRUE(app_.hud.freeCamera.TakeScreenshotRequest());
    tap(GLFW_KEY_ESCAPE);
    EXPECT_FALSE(app_.hud.paused);
    EXPECT_FALSE(app_.hud.freeCamera.active());
    EXPECT_FLOAT_EQ(camera_->Pitch, pitch);
    EXPECT_TRUE(router_.GameplayAllowed());
    EXPECT_FALSE(router_.FreeCameraKeyAllowed(GLFW_KEY_W));
}

TEST_F(InputCaptureOneShotTest, FreeCameraIsRefusedOutsideTheWorldAndWhilePaused) {
    const auto press = [this] {
        Key(player_->key(InputAction::ToggleFreeCamera), GLFW_PRESS);
        Key(player_->key(InputAction::ToggleFreeCamera), GLFW_RELEASE);
    };
    bindings_.in_world = false;
    SetFreeCamera(window_, true);
    EXPECT_FALSE(app_.hud.freeCamera.active());
    bindings_.in_world = true;
    app_.hud.paused = true;
    EndOfBatch();
    SetFreeCamera(window_, true);
    press();
    EXPECT_FALSE(app_.hud.freeCamera.active());
    app_.hud.paused = false;
    EndOfBatch();
    press();
    EXPECT_TRUE(app_.hud.freeCamera.active());
}

} // namespace
