// Drives the production GLFW key callback, ownership refresh, UI input router,
// developer console and PlayerController together. A Jump or Crouch pressed in the
// same event batch that opens a capturing surface must never replay after the
// surface closes, while the player keeps integrating with neutral input.

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>

#include "app/ClientAppContext.h"
#include "app/InputCallbacks.h"
#include "app/UiInputRouter.h"
#include "app/WindowModeControls.h"
#include "debug/DeveloperConsole.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "player/PlayerController.h"
#include "rendering/Camera.h"
#include "ui/Rml_UIManager.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

namespace {

using Luminumbra::Client::InputAction;
using Luminumbra::Client::PlayerController;
using Luminumbra::Client::PlayerReplaySnapshot;
using namespace Luminumbra::Client::App;

constexpr int kConsoleToggleKey = GLFW_KEY_F1;
constexpr float kFrameSeconds = 1.0f / 60.0f;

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
        player_ = std::make_unique<PlayerController>(window_, camera_.get(), nullptr);
        player_->SetLiveInputGate([this](int key) { return router_.GameplayKeyAllowed(key); });

        bindings_.app = &app_;
        bindings_.router = &router_;
        bindings_.developerConsole = &console_;
        bindings_.in_world = true;
        bindings_.window_focused = true;
        bindings_.systemConfig = &config_;
        bindings_.windowState = &windowState_;
        bindings_.camera = &camera_;
        bindings_.playerController = &player_;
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
    PlayerReplaySnapshot Snapshot() const {
        return player_->CaptureReplaySnapshot();
    }
    static bool Queued(const PlayerReplaySnapshot& snapshot, InputAction action) {
        return action == InputAction::Jump ? snapshot.wantsToJump : snapshot.wantsToCrouch;
    }
    static bool OtherQueued(const PlayerReplaySnapshot& snapshot, InputAction action) {
        return action == InputAction::Jump ? snapshot.wantsToCrouch : snapshot.wantsToJump;
    }
    // One player update: the state read here is what the frame's input would carry.
    void ExpectNeutralFrame(InputAction action) {
        const PlayerReplaySnapshot before = Snapshot();
        EXPECT_FALSE(Queued(before, action));
        EXPECT_FALSE(OtherQueued(before, action));
        player_->Update(kFrameSeconds);
        const PlayerReplaySnapshot after = Snapshot();
        EXPECT_EQ(after.frame, before.frame + 1) << "player must keep integrating";
        EXPECT_FALSE(Queued(after, action));
        EXPECT_FALSE(OtherQueued(after, action));
    }

    void PressOpenReleaseClose(InputAction action) {
        const int key = player_->key(action);

        // One event batch: the action key, then the key that opens the console.
        Key(key, GLFW_PRESS);
        ASSERT_TRUE(Queued(Snapshot(), action)) << "the press must queue a one-shot action";
        Key(kConsoleToggleKey, GLFW_PRESS);
        Key(kConsoleToggleKey, GLFW_RELEASE);
        EndOfBatch();
        ASSERT_TRUE(console_.IsOpen());
        EXPECT_NE(router_.Owner(), InputOwner::Gameplay);
        EXPECT_FALSE(Queued(Snapshot(), action)) << "opening capture must clear the queue";

        // Capture is open: physics still steps, with neutral input.
        ExpectNeutralFrame(action);

        // Released while open, then another frame in the same capture.
        Key(key, GLFW_RELEASE);
        EndOfBatch();
        ExpectNeutralFrame(action);

        // Close the console in a later batch; nothing may replay.
        Key(kConsoleToggleKey, GLFW_PRESS);
        Key(kConsoleToggleKey, GLFW_RELEASE);
        EndOfBatch();
        ASSERT_FALSE(console_.IsOpen());
        EXPECT_EQ(router_.Owner(), InputOwner::Gameplay);
        ExpectNeutralFrame(action);
    }

    void PressedWhileOpenIsNeverQueued(InputAction action) {
        const int key = player_->key(action);
        Key(kConsoleToggleKey, GLFW_PRESS);
        Key(kConsoleToggleKey, GLFW_RELEASE);
        EndOfBatch();
        ASSERT_TRUE(console_.IsOpen());

        Key(key, GLFW_PRESS);
        EndOfBatch();
        EXPECT_FALSE(Queued(Snapshot(), action));
        Key(key, GLFW_RELEASE);
        EndOfBatch();

        Key(kConsoleToggleKey, GLFW_PRESS);
        Key(kConsoleToggleKey, GLFW_RELEASE);
        EndOfBatch();
        ASSERT_FALSE(console_.IsOpen());
        ExpectNeutralFrame(action);
    }

    // Capture opened by a command or UI action rather than a key callback: only the
    // refresh after event polling observes the transition before the player update.
    void CaptureOpenedWithoutKeyEvent(InputAction action) {
        const int key = player_->key(action);
        Key(key, GLFW_PRESS);
        ASSERT_TRUE(Queued(Snapshot(), action));
        console_.SetOpen(true);
        EndOfBatch();
        ASSERT_TRUE(console_.IsOpen());
        EXPECT_FALSE(Queued(Snapshot(), action));
        ExpectNeutralFrame(action);

        Key(key, GLFW_RELEASE);
        console_.SetOpen(false);
        EndOfBatch();
        ASSERT_FALSE(console_.IsOpen());
        ExpectNeutralFrame(action);
    }

    bool glfw_ready_ = false;
    GLFWwindow* window_ = nullptr;
    ClientAppContext app_;
    UiInputRouter router_;
    Luminumbra::Client::Debug::DeveloperConsole console_;
    luminumbra::core::SystemConfig config_;
    WindowState windowState_;
    std::unique_ptr<Luminumbra::Rendering::Camera> camera_;
    std::unique_ptr<PlayerController> player_;
    std::unique_ptr<Luminumbra::Client::Rml_UIManager> uiManager_;
    InputCallbackBindings bindings_;
};

TEST_F(InputCaptureOneShotTest, UncapturedActionStaysQueuedUntilTheNextUpdate) {
    for (const InputAction action : {InputAction::Jump, InputAction::Crouch}) {
        Key(player_->key(action), GLFW_PRESS);
        EndOfBatch();
        const PlayerReplaySnapshot queued = Snapshot();
        EXPECT_TRUE(Queued(queued, action));
        EXPECT_FALSE(OtherQueued(queued, action));
        player_->Update(kFrameSeconds);
        EXPECT_FALSE(Queued(Snapshot(), action));
        Key(player_->key(action), GLFW_RELEASE);
    }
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

} // namespace
