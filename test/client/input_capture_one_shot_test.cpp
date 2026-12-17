// Drives the production GLFW key callback, ownership refresh, UI input router,
// developer console and LocalBodyHost together. A Jump or Crouch pressed in the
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
#include "player/LocalBodyHost.h"
#include "rendering/Camera.h"
#include "ui/Rml_UIManager.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <vector>

namespace {

using Luminumbra::Client::InputAction;
using Luminumbra::Client::LocalBodyHost;
namespace body = luminumbra::body;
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
        initial.key = {body::BodyKind::Avatar, 1, 1};
        initial.session_epoch = initial.control_epoch = 1;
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
    body::BodyIntentV1 Read(LocalBodyHost& host) const {
        body::BodyIntentV1 command;
        EXPECT_TRUE(host.Dispatch(tick_, [&](const auto& intent) {
            command = intent;
            return true;
        }));
        EXPECT_EQ(command.tick, tick_);
        return command;
    }
    body::BodyIntentV1 Snapshot() const {
        // Inspect the unsealed queue without spending the live grant's tick.
        auto probe = *player_;
        return Read(probe);
    }
    static bool Queued(const body::BodyIntentV1& snapshot, InputAction action) {
        const auto verb =
            action == InputAction::Jump ? body::verbs::kJump : body::verbs::kStanceStep;
        return std::ranges::any_of(snapshot.edges, [&](const auto& edge) {
            return edge.verb == verb && edge.direction == body::EdgeDirection::Down;
        });
    }
    static bool OtherQueued(const body::BodyIntentV1& snapshot, InputAction action) {
        return Queued(snapshot,
                      action == InputAction::Jump ? InputAction::Crouch : InputAction::Jump);
    }
    void ExpectNeutralFrame(InputAction action) {
        const auto before = Snapshot();
        EXPECT_FALSE(Queued(before, action));
        EXPECT_FALSE(OtherQueued(before, action));
        const auto frame = Read(*player_);
        EXPECT_TRUE(frame.edges.empty());
        EXPECT_EQ(frame.held, 0u);
        ++tick_;
        EXPECT_EQ(Snapshot().tick, before.tick + 1);
    }
    std::uint64_t tick_ = 1;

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
    std::unique_ptr<LocalBodyHost> player_;
    std::unique_ptr<Luminumbra::Client::Rml_UIManager> uiManager_;
    InputCallbackBindings bindings_;
};

TEST_F(InputCaptureOneShotTest, UncapturedActionStaysQueuedUntilTheNextUpdate) {
    for (const InputAction action : {InputAction::Jump, InputAction::Crouch}) {
        Key(player_->key(action), GLFW_PRESS);
        EndOfBatch();
        const auto queued = Snapshot();
        EXPECT_TRUE(Queued(queued, action));
        EXPECT_FALSE(OtherQueued(queued, action));
        EXPECT_TRUE(Queued(Read(*player_), action));
        ++tick_;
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
