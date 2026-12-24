// Gamepad frames reach the player only through the existing PlayerController command
// path (press handlers and PlayerReplayInputFrame), and the whole chain obeys the
// keyboard ownership router. Uses a hidden window without a GL context and no physics.
#include "LegacyBodyFrame.h"
#include "app/ClientAppContext.h"
#include "app/InputCallbacks.h"
#include "app/UiInputRouter.h"
#include "input/GamepadGate.h"
#include "input/GamepadInput.h"
#include "luminumbra_common/body/BodyCodec.h"
#include "luminumbra_common/core/Log.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "player/BindingRules.h"
#include "player/PlayerController.h"
#include "rendering/Camera.h"
#include "systems/PhysicsSystem.h"
#include "world/Chunk.h"

#include <GLFW/glfw3.h>
#include <gtest/gtest.h>

#include <glm/glm.hpp>

#include <cmath>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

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

TEST_F(GamepadPlayerController, NoKeyTogglesNoclipButTheConsoleCommandPathDoes) {
    // Settings saved by an earlier build may still name V for noclip.
    luminumbra::core::SystemConfig saved;
    saved.user().keybinds["ToggleNoclip"] = GLFW_KEY_V;
    player->ApplyKeyBindings(saved);
    player->ProcessKeyInput(GLFW_KEY_V, GLFW_PRESS);
    EXPECT_EQ(player->GetMovementMode(), MovementMode::Walking);
    player->ToggleNoclip();
    EXPECT_EQ(player->GetMovementMode(), MovementMode::Noclip);
    player->ToggleNoclip();
    EXPECT_EQ(player->GetMovementMode(), MovementMode::Walking);
}

TEST(SettingsBindings, DefaultsDoNotConflictAndEveryListedActionHasARow) {
    const auto default_key = [](const InputActionDef& def) {
        return def.default_key;
    };
    EXPECT_EQ(DescribeBindingConflicts(default_key), "");

    std::ifstream file(std::string(LUMINUMBRA_UI_DIR) + "/settings.rml");
    ASSERT_TRUE(file.good());
    const std::string page{std::istreambuf_iterator<char>(file), {}};
    for (const auto& def : kInputActionDefs) {
        const bool row = page.find("id=\"kb_" + std::string(def.name) + "\"") != std::string::npos;
        EXPECT_EQ(row, ListedInSettings(def.action)) << def.name;
    }
}

TEST(SettingsBindings, ADuplicateKeyIsReportedForBothActions) {
    const auto key_of = [](const InputActionDef& def) {
        return def.action == InputAction::Jump ? GLFW_KEY_W : def.default_key;
    };
    const auto* other = FindBindingConflict(InputAction::Jump, GLFW_KEY_W, key_of);
    ASSERT_NE(other, nullptr);
    EXPECT_EQ(other->action, InputAction::MoveForward);
    EXPECT_EQ(DescribeBindingConflicts(key_of), "Actions share a key: move forward and jump");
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

// ---- BodyIntentLedger.LegacyProjection ------------------------------------------------
//
// Characterizes the legacy per-frame path against the body intent bytes: the supported
// fields are compared at equal boundaries, an incomplete authoritative import is refused,
// and diagnostic playback keeps the gap instead of inventing a value.
// The detector suite shares the controller fixture; the gtest suite name is the detector name.
using BodyIntentLedger = GamepadPlayerController;
namespace legacy = Luminumbra::Client::Testing;
namespace body = luminumbra::body;

// The legacy frame of a half left-stick push straight ahead, as ReadLiveInputFrame builds it.
legacy::LegacyBodyFrame HalfStickAhead(const glm::vec3& forward, const glm::vec3& right) {
    legacy::LegacyBodyFrame source;
    source.frame.wishDirection = forward * 0.5f;
    source.frame.moveScale = 0.5f;
    source.forward = forward;
    source.right = right;
    source.look = glm::vec2(0.0f);
    source.mode = MovementMode::Walking;
    return source;
}

TEST_F(BodyIntentLedger, LegacyProjection) {
    EnterNoclip();
    const glm::vec3 forward = Forward();

    // The legacy displacement of a half stick is half of a full stick's.
    const glm::vec3 start = player->GetPosition();
    GamepadFrame half;
    half.connected = true;
    half.move_y = 0.5f;
    player->ApplyGamepadFrame(half, 0.016f);
    player->Update(0.1f);
    const float half_distance = glm::dot(player->GetPosition() - start, forward);
    const glm::vec3 mid = player->GetPosition();
    GamepadFrame full;
    full.connected = true;
    full.move_y = 1.0f;
    player->ApplyGamepadFrame(full, 0.016f);
    player->Update(0.1f);
    const float full_distance = glm::dot(player->GetPosition() - mid, forward);
    ASSERT_GT(full_distance, 0.0f);
    EXPECT_NEAR(half_distance / full_distance, 0.5f, 1e-4f);

    // The projection keeps that ratio in pace and leaves the direction at full magnitude.
    const legacy::LegacyProjection projected =
        legacy::ProjectFrame(HalfStickAhead(forward, camera->Right));
    EXPECT_EQ(projected.intent.pace, 32768u) << "a half stick must stay a half pace";
    EXPECT_NE(projected.intent.pace, 65535u) << "a half stick turned into full pace";
    EXPECT_EQ(projected.intent.axes[static_cast<std::size_t>(body::BodyAxis::Forward)], 32767);
    EXPECT_EQ(projected.intent.axes[static_cast<std::size_t>(body::BodyAxis::Strafe)], 0);
    const float ratio = static_cast<float>(projected.intent.pace) / 65535.0f;
    EXPECT_NEAR(ratio, half_distance / full_distance, 1e-4f);
}

TEST_F(BodyIntentLedger, LegacyProjectionCoversStrafeSprintAndLook) {
    legacy::LegacyBodyFrame source;
    source.right = glm::vec3(1.0f, 0.0f, 0.0f);
    source.forward = glm::vec3(0.0f, 0.0f, -1.0f);
    source.frame.wishDirection = glm::vec3(3.0f, 0.0f, 0.0f);
    source.frame.sprintHeld = true;
    source.look = glm::vec2(1.0f, -0.5f);
    source.mode = MovementMode::Walking;
    const legacy::LegacyProjection projected = legacy::ProjectFrame(source);
    EXPECT_EQ(projected.intent.axes[static_cast<std::size_t>(body::BodyAxis::Strafe)], -32767);
    EXPECT_EQ(projected.intent.axes[static_cast<std::size_t>(body::BodyAxis::Forward)], 0);
    EXPECT_EQ(projected.intent.pace, 65535u);
    EXPECT_NE(projected.intent.held & body::kHeldSprint, 0u);
    // Full deflection for one 1/30 s tick turns the legacy camera 3 degrees (a 900 unit/s stick
    // rate scaled by the camera sensitivity), which is 768 in 1/256 degree units.
    EXPECT_EQ(projected.intent.look_yaw, -768);
    EXPECT_EQ(projected.intent.look_pitch, -384);

    // Camera yaw increases to the right while body yaw decreases.
    const float yaw = camera->Yaw;
    GamepadFrame turn;
    turn.connected = true;
    turn.look_x = 1.0f;
    player->ApplyGamepadFrame(turn, legacy::kLegacyTickSeconds);
    EXPECT_NEAR(camera->Yaw - yaw, -static_cast<float>(projected.intent.look_yaw) / 256.0f, 1e-3f);

    // The result is a valid body command on the wire.
    body::BodyIntentV1 wire = projected.intent;
    wire.tick = 1;
    wire.command_sequence = 1;
    wire.key.kind = body::BodyKind::Avatar;
    wire.key.id = 1;
    std::vector<std::uint8_t> bytes;
    EXPECT_EQ(body::EncodeIntent(wire, bytes).status, body::CodecStatus::Ok);
}

TEST_F(BodyIntentLedger, LegacyProjectionRefusesIncompleteAuthoritativeImports) {
    legacy::LegacyBodyFrame source = HalfStickAhead(Forward(), camera->Right);

    const legacy::AuthoritativeImport complete = legacy::ImportAuthoritative(source);
    EXPECT_EQ(complete.status, legacy::ImportStatus::Ok);
    EXPECT_EQ(complete.intent.pace, 32768u);

    legacy::LegacyBodyFrame no_look = source;
    no_look.look.reset();
    const legacy::AuthoritativeImport missing_look = legacy::ImportAuthoritative(no_look);
    EXPECT_EQ(missing_look.status, legacy::ImportStatus::MissingLook);
    EXPECT_EQ(legacy::ImportField(missing_look.status), "look");
    EXPECT_EQ(missing_look.intent, body::BodyIntentV1{}) << "a refused import left bytes behind";

    legacy::LegacyBodyFrame no_mode = source;
    no_mode.mode.reset();
    const legacy::AuthoritativeImport missing_mode = legacy::ImportAuthoritative(no_mode);
    EXPECT_EQ(missing_mode.status, legacy::ImportStatus::MissingMode);
    EXPECT_EQ(legacy::ImportField(missing_mode.status), "mode");
    EXPECT_EQ(missing_mode.intent, body::BodyIntentV1{});

    legacy::LegacyBodyFrame noclip = source;
    noclip.mode = MovementMode::Noclip;
    EXPECT_EQ(legacy::ImportAuthoritative(noclip).status, legacy::ImportStatus::WrongMode);

    // Diagnostic playback of the same incomplete record keeps the gap visible: the frame
    // values it does have are projected, and no look or mode is invented for it.
    const legacy::LegacyProjection diagnostic = legacy::ProjectFrame(no_look);
    EXPECT_FALSE(diagnostic.look_known);
    EXPECT_EQ(diagnostic.intent.look_yaw, 0);
    EXPECT_EQ(diagnostic.intent.look_pitch, 0);
    EXPECT_EQ(diagnostic.intent.pace, 32768u);
    EXPECT_TRUE(diagnostic.mode_known);
    const legacy::LegacyProjection no_mode_playback = legacy::ProjectFrame(no_mode);
    EXPECT_FALSE(no_mode_playback.mode_known);
    EXPECT_TRUE(no_mode_playback.look_known);
}

TEST_F(BodyIntentLedger, LegacyProjectionPinsSnapshotBoundaries) {
    // Initialization and the frame counter: the replay starts at the value the caller resets it
    // to, and one replay frame advances it by exactly one. Without a physics system the walking
    // controller never initializes a physics player.
    ASSERT_EQ(player->GetMovementMode(), MovementMode::Walking);
    player->ResetReplayFrameCounter(7);
    EXPECT_EQ(player->CaptureReplaySnapshot().frame, 7u);
    player->ResetReplayFrameCounter(0);
    PlayerReplaySnapshot snapshot = player->CaptureReplaySnapshot();
    EXPECT_EQ(snapshot.frame, 0u);
    EXPECT_EQ(snapshot.mode, MovementMode::Walking);
    EXPECT_FALSE(snapshot.hasInitializedPhysicsPlayer);
    EXPECT_FALSE(snapshot.isCrouching);
    EXPECT_FALSE(snapshot.wantsToJump);
    EXPECT_FALSE(snapshot.wantsToCrouch);

    // Pending flags are set by the press and survive until an update consumes them.
    player->ApplyGamepadFrame(Pressed(InputAction::Jump), 0.016f);
    player->ApplyGamepadFrame(Pressed(InputAction::Crouch), 0.016f);
    snapshot = player->CaptureReplaySnapshot();
    EXPECT_TRUE(snapshot.wantsToJump);
    EXPECT_TRUE(snapshot.wantsToCrouch);
    player->Update(0.1f);
    snapshot = player->CaptureReplaySnapshot();
    EXPECT_FALSE(snapshot.wantsToJump);
    EXPECT_FALSE(snapshot.wantsToCrouch);
    EXPECT_EQ(snapshot.frame, 1u);
    EXPECT_EQ(snapshot.velocity, glm::vec3(0.0f)) << "no physics system: the body does not move";

    // Capture loss drops the pending one-shots; the snapshot sees them gone.
    player->ApplyGamepadFrame(Pressed(InputAction::Jump), 0.016f);
    ASSERT_TRUE(player->CaptureReplaySnapshot().wantsToJump);
    player->ClearQueuedLiveInput();
    EXPECT_FALSE(player->CaptureReplaySnapshot().wantsToJump);

    // Noclip: position, velocity and multiplier. The scroll multiplier starts at 3, the base speed
    // is 5 m/s and a held sprint doubles it, which is the 30 m/s the replay frame reports.
    EnterNoclip();
    player->ResetReplayFrameCounter(0);
    snapshot = player->CaptureReplaySnapshot();
    EXPECT_EQ(snapshot.mode, MovementMode::Noclip);
    EXPECT_FLOAT_EQ(snapshot.noclipSpeedMultiplier, 3.0f);
    const glm::vec3 start = snapshot.position;
    PlayerReplayInputFrame sprint;
    sprint.wishDirection = Forward();
    sprint.sprintHeld = true;
    player->ApplyReplayInput(0.1f, sprint);
    snapshot = player->CaptureReplaySnapshot();
    EXPECT_EQ(snapshot.frame, 1u);
    EXPECT_NEAR(glm::length(snapshot.velocity), 5.0f * 3.0f * 2.0f, 1e-4f);
    EXPECT_NEAR(glm::length(snapshot.position - start), 3.0f, 1e-4f);
    // Pending one-shots are walking-only: a press in noclip queues nothing.
    player->ApplyGamepadFrame(Pressed(InputAction::Jump), 0.016f);
    EXPECT_FALSE(player->CaptureReplaySnapshot().wantsToJump);
}

// Walking needs the real physics system. A flat collision floor at y = 8 inside the chunk at
// the origin, built through the production add_chunk_collision path.
class BodyIntentLedgerWalking : public GamepadPlayerController {
protected:
    void SetUp() override {
        glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        window = glfwCreateWindow(32, 32, "legacy-walking", nullptr, nullptr);
        ASSERT_NE(window, nullptr);
        physics.startup();
        ASSERT_TRUE(physics.is_started());
        floor_chunk = std::make_shared<Chunk>(IVec3(0, 0, 0));
        const int side = CHUNK_SIZE_X + 1;
        floor_chunk->heightmap_data.assign(
            static_cast<std::size_t>(side) * static_cast<std::size_t>(side), kFloorY);
        physics.add_chunk_collision(*floor_chunk);
        camera = std::make_unique<Rendering::Camera>(glm::vec3(8.0f, kFloorY + 3.0f, 8.0f));
        player = std::make_unique<PlayerController>(window, camera.get(), &physics);
    }
    void TearDown() override {
        player.reset();
        camera.reset();
        physics.shutdown();
        if (window)
            glfwDestroyWindow(window);
    }
    void Step(const PlayerReplayInputFrame& frame) {
        player->ApplyReplayInput(kStep, frame);
        physics.update(kStep);
    }
    // Lets the body fall onto the floor and settle before a measurement.
    void Settle() {
        for (int i = 0; i < 90; ++i)
            Step(PlayerReplayInputFrame{});
    }
    float HorizontalSpeed() const {
        const glm::vec3 v = player->CaptureReplaySnapshot().velocity;
        return std::sqrt(v.x * v.x + v.z * v.z);
    }
    static constexpr float kFloorY = 8.0f;
    static constexpr float kStep = 1.0f / 60.0f;
    Systems::PhysicsSystem physics;
    std::shared_ptr<Chunk> floor_chunk;
};

TEST_F(BodyIntentLedgerWalking, LegacyProjectionPinsWalkSprintCrouchAndJumpSpeeds) {
    ASSERT_EQ(player->GetMovementMode(), MovementMode::Walking);
    ASSERT_TRUE(player->CaptureReplaySnapshot().hasInitializedPhysicsPlayer);
    Settle();

    PlayerReplayInputFrame walk;
    walk.wishDirection = glm::vec3(1.0f, 0.0f, 0.0f);
    for (int i = 0; i < 6; ++i)
        Step(walk);
    EXPECT_NEAR(HorizontalSpeed(), legacy::kLegacyWalkSpeed, 0.4f);

    PlayerReplayInputFrame sprint = walk;
    sprint.sprintHeld = true;
    for (int i = 0; i < 6; ++i)
        Step(sprint);
    EXPECT_NEAR(HorizontalSpeed(), legacy::kLegacySprintSpeed, 0.6f);

    // The half-stick scale applies to the walking speed in the same proportion.
    PlayerReplayInputFrame half = walk;
    half.moveScale = 0.5f;
    for (int i = 0; i < 6; ++i)
        Step(half);
    EXPECT_NEAR(HorizontalSpeed(), 0.5f * legacy::kLegacyWalkSpeed, 0.3f);

    // Crouch is a toggle on the press; sprint is ignored while crouched.
    PlayerReplayInputFrame crouch = sprint;
    crouch.crouchPressed = true;
    Step(crouch);
    ASSERT_TRUE(player->CaptureReplaySnapshot().isCrouching);
    crouch.crouchPressed = false;
    for (int i = 0; i < 6; ++i)
        Step(crouch);
    EXPECT_NEAR(HorizontalSpeed(), legacy::kLegacyCrouchSpeed, 0.3f);

    // Standing again with open space above clears the crouch.
    PlayerReplayInputFrame stand;
    stand.crouchPressed = true;
    for (int i = 0; i < 6; ++i) {
        Step(stand);
        stand.crouchPressed = false;
    }
    EXPECT_FALSE(player->CaptureReplaySnapshot().isCrouching);

    // A jump launches at the legacy jump speed.
    Settle();
    PlayerReplayInputFrame jump;
    jump.jumpPressed = true;
    Step(jump);
    EXPECT_NEAR(player->CaptureReplaySnapshot().velocity.y, legacy::kLegacyJumpSpeed, 0.8f);
}
} // namespace
} // namespace Luminumbra::Client
