// Gamepad frames reach the player only through the existing PlayerController command
// path (press handlers and PlayerReplayInputFrame), and the whole chain obeys the
// keyboard ownership router. Uses a hidden window without a GL context and no physics.
#include "app/ClientAppContext.h"
#include "app/InputCallbacks.h"
#include "app/UiInputRouter.h"
#include "input/GamepadGate.h"
#include "input/GamepadInput.h"
#include "luminumbra_common/core/Log.h"
#include "player/PlayerController.h"
#include "rendering/Camera.h"

#include <GLFW/glfw3.h>
#include <gtest/gtest.h>

#include <glm/glm.hpp>

#include <memory>

namespace Luminumbra::Client {
namespace {
using Input::GamepadAxis;
using Input::GamepadButton;
using Input::GamepadFrame;
using Input::GamepadInput;
using Input::GamepadRawState;
using Input::IGamepadBackend;

constexpr std::size_t Idx(InputAction a) {
    return static_cast<std::size_t>(a);
}

GamepadFrame Pressed(InputAction action) {
    GamepadFrame frame;
    frame.connected = true;
    frame.pressed.set(Idx(action));
    frame.held.set(Idx(action));
    return frame;
}

class ScriptedBackend final : public IGamepadBackend {
public:
    const char* Name() const override {
        return "scripted";
    }
    GamepadRawState Poll() override {
        return state;
    }
    GamepadRawState state;
};

class GamepadPlayerController : public testing::Test {
protected:
    static void SetUpTestSuite() {
        Log::Init();
        ASSERT_EQ(glfwInit(), GLFW_TRUE) << "glfwInit failed";
    }
    static void TearDownTestSuite() {
        glfwTerminate();
    }
    void SetUp() override {
        glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        window = glfwCreateWindow(32, 32, "gamepad", nullptr, nullptr);
        ASSERT_NE(window, nullptr);
        camera = std::make_unique<Rendering::Camera>(glm::vec3(0.0f, 50.0f, 0.0f));
        player = std::make_unique<PlayerController>(window, camera.get(), nullptr);
    }
    void TearDown() override {
        player.reset();
        camera.reset();
        if (window)
            glfwDestroyWindow(window);
    }
    void EnterNoclip() {
        player->ApplyGamepadFrame(Pressed(InputAction::ToggleNoclip), 0.016f);
        ASSERT_EQ(player->GetMovementMode(), MovementMode::Noclip);
        player->ClearQueuedLiveInput();
    }
    glm::vec3 Forward() const {
        glm::vec3 forward(camera->Front.x, 0.0f, camera->Front.z);
        return glm::normalize(forward);
    }
    GLFWwindow* window = nullptr;
    std::unique_ptr<Rendering::Camera> camera;
    std::unique_ptr<PlayerController> player;
};

TEST_F(GamepadPlayerController, PressedActionsUseTheKeyboardPressHandlers) {
    player->ApplyGamepadFrame(Pressed(InputAction::Jump), 0.016f);
    EXPECT_TRUE(player->CaptureReplaySnapshot().wantsToJump);
    player->ApplyGamepadFrame(Pressed(InputAction::Crouch), 0.016f);
    EXPECT_TRUE(player->CaptureReplaySnapshot().wantsToCrouch);

    EXPECT_FALSE(player->photo_mode_active());
    player->ApplyGamepadFrame(Pressed(InputAction::TogglePhotoMode), 0.016f);
    EXPECT_TRUE(player->photo_mode_active());
    player->ApplyGamepadFrame(Pressed(InputAction::Shutter), 0.016f);
    EXPECT_TRUE(player->consume_shutter_request());
    EXPECT_FALSE(player->consume_shutter_request());
    player->ApplyGamepadFrame(Pressed(InputAction::ToggleCodex), 0.016f);
    EXPECT_TRUE(player->consume_codex_toggle());
    EXPECT_FALSE(player->consume_codex_toggle());
}

TEST_F(GamepadPlayerController, AFrameWithoutPressesQueuesNoOneShots) {
    GamepadFrame held_only;
    held_only.connected = true;
    held_only.held.set(Idx(InputAction::Jump));
    player->ApplyGamepadFrame(held_only, 0.016f);
    EXPECT_FALSE(player->CaptureReplaySnapshot().wantsToJump);
}

TEST_F(GamepadPlayerController, LeftStickScalesNoclipSpeedByDeflection) {
    EnterNoclip();
    const glm::vec3 start = player->GetPosition();
    GamepadFrame half;
    half.connected = true;
    half.move_y = 0.5f;
    player->ApplyGamepadFrame(half, 0.016f);
    player->Update(0.1f);
    EXPECT_NEAR(glm::dot(player->GetPosition() - start, Forward()), 0.5f * 15.0f * 0.1f, 1e-4f);

    const glm::vec3 mid = player->GetPosition();
    GamepadFrame full;
    full.connected = true;
    full.move_y = 1.0f;
    player->ApplyGamepadFrame(full, 0.016f);
    player->Update(0.1f);
    EXPECT_NEAR(glm::dot(player->GetPosition() - mid, Forward()), 15.0f * 0.1f, 1e-4f);
}

TEST_F(GamepadPlayerController, StrafeAndHeldSprintUseTheExistingMovementPath) {
    EnterNoclip();
    const glm::vec3 start = player->GetPosition();
    GamepadFrame frame;
    frame.connected = true;
    frame.move_x = 1.0f;
    frame.held.set(Idx(InputAction::Sprint));
    player->ApplyGamepadFrame(frame, 0.016f);
    player->Update(0.1f);
    EXPECT_NEAR(glm::dot(player->GetPosition() - start, camera->Right), 30.0f * 0.1f, 1e-4f);
}

TEST_F(GamepadPlayerController, DefaultReplayFrameKeepsFullSpeed) {
    EnterNoclip();
    const glm::vec3 start = player->GetPosition();
    PlayerReplayInputFrame frame;
    frame.wishDirection = Forward() * 3.0f;
    player->ApplyReplayInput(0.1f, frame);
    EXPECT_NEAR(glm::length(player->GetPosition() - start), 15.0f * 0.1f, 1e-4f);
}

TEST_F(GamepadPlayerController, RightStickTurnsTheCamera) {
    const float yaw = camera->Yaw;
    const float pitch = camera->Pitch;
    GamepadFrame frame;
    frame.connected = true;
    frame.look_x = 1.0f;
    frame.look_y = 1.0f;
    player->ApplyGamepadFrame(frame, 0.1f);
    EXPECT_GT(camera->Yaw, yaw);
    EXPECT_GT(camera->Pitch, pitch);
    const float yaw_after = camera->Yaw;
    player->ApplyGamepadFrame(frame, 0.0f);
    EXPECT_EQ(camera->Yaw, yaw_after);
}

TEST_F(GamepadPlayerController, ClearQueuedLiveInputDropsGamepadState) {
    EnterNoclip();
    const glm::vec3 start = player->GetPosition();
    GamepadFrame frame;
    frame.connected = true;
    frame.move_y = 1.0f;
    player->ApplyGamepadFrame(frame, 0.016f);
    player->ClearQueuedLiveInput();
    player->Update(0.1f);
    EXPECT_EQ(player->GetPosition(), start);
}

// The same chain main_client runs each frame: poll through the router gate, apply, update.
TEST_F(GamepadPlayerController, CapturedInputNeverReachesThePlayerOrReplaysAfterClose) {
    ScriptedBackend backend;
    backend.state.connected = true;
    backend.state.device_id = 0;
    GamepadInput pad(backend);
    App::UiInputRouter router;
    App::UiInputOwnership world;
    world.in_world = true;
    router.SetOwnership(world);
    const auto step = [&](float dt) {
        player->ApplyGamepadFrame(pad.Poll(Input::MakeGamepadGate(router)), dt);
        player->Update(dt);
    };
    step(0.016f);
    EnterNoclip();
    ASSERT_EQ(player->GetMovementMode(), MovementMode::Noclip);
    const glm::vec3 start = player->GetPosition();

    App::UiInputOwnership capture = world;
    capture.binding_capture = true;
    router.SetOwnership(capture);
    player->ClearQueuedLiveInput();
    backend.state.axes[static_cast<std::size_t>(GamepadAxis::LeftY)] = 1.0f;
    backend.state.buttons.set(static_cast<std::size_t>(GamepadButton::DpadUp));
    step(0.1f);
    EXPECT_EQ(player->GetPosition(), start);
    EXPECT_FALSE(player->photo_mode_active());

    router.SetOwnership(world);
    player->ClearQueuedLiveInput();
    step(0.1f);
    step(0.1f);
    EXPECT_EQ(player->GetPosition(), start);
    EXPECT_FALSE(player->photo_mode_active());

    backend.state.axes[static_cast<std::size_t>(GamepadAxis::LeftY)] = 0.0f;
    backend.state.buttons.reset(static_cast<std::size_t>(GamepadButton::DpadUp));
    step(0.1f);
    backend.state.buttons.set(static_cast<std::size_t>(GamepadButton::DpadUp));
    step(0.1f);
    EXPECT_TRUE(player->photo_mode_active());
}

// The frame loop main_client runs around the Codex: the router reflects the Codex at the top
// of each frame, the pad is polled through that gate with the Codex flag, a dismissal closes
// it through the shared close path, and a toggle press is consumed as the Codex overlay does.
TEST_F(GamepadPlayerController, ControllerClosesTheCodexItOpenedWhileOtherActionsStaySuppressed) {
    ScriptedBackend backend;
    backend.state.connected = true;
    backend.state.device_id = 0;
    GamepadInput pad(backend);
    App::UiInputRouter router;
    App::ClientAppContext app;
    const auto frame_step = [&]() {
        App::UiInputOwnership ownership;
        ownership.in_world = true;
        ownership.rml_interaction = app.hud.codexOpen;
        router.SetOwnership(ownership);
        const GamepadFrame frame = pad.Poll(Input::MakeGamepadGate(router, app.hud.codexOpen));
        if (frame.dismiss_screen && app.hud.codexOpen)
            App::CloseCodexScreen(app, nullptr);
        player->ApplyGamepadFrame(frame, 0.016f);
        if (player->consume_codex_toggle())
            app.hud.codexOpen = !app.hud.codexOpen;
        player->Update(0.016f);
    };
    const auto set = [&](GamepadButton button, bool down) {
        backend.state.buttons.set(static_cast<std::size_t>(button), down);
    };
    frame_step();
    ASSERT_FALSE(app.hud.codexOpen);

    set(GamepadButton::DpadDown, true);
    frame_step();
    ASSERT_TRUE(app.hud.codexOpen);

    // Holding the opening press does not close it; nothing else reaches the player.
    frame_step();
    EXPECT_TRUE(app.hud.codexOpen);
    set(GamepadButton::A, true);
    set(GamepadButton::DpadUp, true);
    backend.state.axes[static_cast<std::size_t>(GamepadAxis::LeftY)] = 1.0f;
    frame_step();
    EXPECT_TRUE(app.hud.codexOpen);
    EXPECT_FALSE(player->CaptureReplaySnapshot().wantsToJump);
    EXPECT_FALSE(player->photo_mode_active());
    set(GamepadButton::A, false);
    set(GamepadButton::DpadUp, false);
    backend.state.axes[static_cast<std::size_t>(GamepadAxis::LeftY)] = 0.0f;

    set(GamepadButton::DpadDown, false);
    frame_step();
    EXPECT_TRUE(app.hud.codexOpen);
    set(GamepadButton::DpadDown, true);
    frame_step();
    EXPECT_FALSE(app.hud.codexOpen);
    // Still held after closing: it must not reopen it.
    frame_step();
    EXPECT_FALSE(app.hud.codexOpen);
    set(GamepadButton::DpadDown, false);
    frame_step();
    set(GamepadButton::DpadDown, true);
    frame_step();
    EXPECT_TRUE(app.hud.codexOpen);
}
} // namespace
} // namespace Luminumbra::Client
