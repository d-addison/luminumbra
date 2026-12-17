// Exercise the live adapter and keep the old frame projection offline.
#include "LegacyBodyFrame.h"
#include "app/ClientAppContext.h"
#include "app/InputCallbacks.h"
#include "app/UiInputRouter.h"
#include "input/GamepadGate.h"
#include "input/GamepadInput.h"
#include "luminumbra_common/body/BodyCodec.h"
#include "luminumbra_common/core/Log.h"
#include "player/LocalBodyHost.h"
#include "rendering/Camera.h"
#include "systems/PhysicsSystem.h"
#include "world/Chunk.h"

#include <GLFW/glfw3.h>
#include <gtest/gtest.h>

#include <glm/glm.hpp>

#include <cmath>
#include <memory>
#include <vector>

namespace Luminumbra::Client {
namespace {
using Input::GamepadAxis;
using Input::GamepadButton;
using Input::GamepadFrame;
using Input::GamepadInput;
using Input::GamepadRawState;
using Input::IGamepadBackend;
using Testing::MovementMode;
using Testing::PlayerReplayInputFrame;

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

class GamepadLocalBody : public testing::Test {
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
        luminumbra::body::BodyState state;
        state.key = {luminumbra::body::BodyKind::Avatar, 1, 1};
        state.control_epoch = state.session_epoch = 1;
        NoclipAccess access;
        access.permitted = [] {
            return true;
        };
        player = std::make_unique<LocalBodyHost>(*camera, state, access);
    }
    void TearDown() override {
        player.reset();
        camera.reset();
        if (window)
            glfwDestroyWindow(window);
    }
    void EnterNoclip() {
        player->ApplyGamepadFrame(Pressed(InputAction::ToggleNoclip), 0.016f);
        ASSERT_TRUE(player->Detached());
        LoseFocus();
    }
    glm::vec3 Forward() const {
        glm::vec3 forward(camera->Front.x, 0.0f, camera->Front.z);
        return glm::normalize(forward);
    }
    GLFWwindow* window = nullptr;
    std::unique_ptr<Rendering::Camera> camera;
    std::unique_ptr<LocalBodyHost> player;
    std::uint64_t tick = 0;
    luminumbra::body::BodyIntentV1 Dispatch() {
        luminumbra::body::BodyIntentV1 intent;
        EXPECT_TRUE(player->Dispatch(++tick, [&](const auto& value) {
            intent = value;
            return true;
        }));
        return intent;
    }
    void LoseFocus() {
        player->OnFocus(false);
        player->OnFocus(true);
    }
    bool PressedVerb(std::uint8_t verb) {
        const auto intent = Dispatch();
        return std::ranges::any_of(intent.edges, [&](const auto& edge) {
            return edge.verb == verb && edge.direction == luminumbra::body::EdgeDirection::Down;
        });
    }
};

TEST_F(GamepadLocalBody, PressedActionsUseTheKeyboardPressHandlers) {
    player->ApplyGamepadFrame(Pressed(InputAction::Jump), 0.016f);
    EXPECT_TRUE(PressedVerb(luminumbra::body::verbs::kJump));
    player->ApplyGamepadFrame(Pressed(InputAction::Crouch), 0.016f);
    EXPECT_TRUE(PressedVerb(luminumbra::body::verbs::kStanceStep));

    EXPECT_FALSE(player->Commands().PhotoActive());
    player->ApplyGamepadFrame(Pressed(InputAction::TogglePhotoMode), 0.016f);
    EXPECT_TRUE(player->Commands().PhotoActive());
    player->ApplyGamepadFrame(Pressed(InputAction::Shutter), 0.016f);
    EXPECT_TRUE(player->Commands().TakeHud().shutter);
    EXPECT_FALSE(player->Commands().TakeHud().shutter);
    player->ApplyGamepadFrame(Pressed(InputAction::ToggleCodex), 0.016f);
    EXPECT_TRUE(player->Commands().TakeHud().codex);
    EXPECT_FALSE(player->Commands().TakeHud().codex);
}

TEST_F(GamepadLocalBody, AFrameWithoutPressesQueuesNoOneShots) {
    GamepadFrame held_only;
    held_only.connected = true;
    held_only.held.set(Idx(InputAction::Jump));
    player->ApplyGamepadFrame(held_only, 0.016f);
    EXPECT_FALSE(PressedVerb(luminumbra::body::verbs::kJump));
}

TEST_F(GamepadLocalBody, LeftStickScalesNoclipSpeedByDeflection) {
    EnterNoclip();
    const glm::vec3 start = player->GetPosition();
    GamepadFrame half;
    half.connected = true;
    half.move_y = 0.5f;
    player->ApplyGamepadFrame(half, 0.016f);
    player->UpdateNoclip(0.1f);
    EXPECT_NEAR(glm::dot(player->GetPosition() - start, Forward()), 0.5f * 15.0f * 0.1f, 1e-4f);

    const glm::vec3 mid = player->GetPosition();
    GamepadFrame full;
    full.connected = true;
    full.move_y = 1.0f;
    player->ApplyGamepadFrame(full, 0.016f);
    player->UpdateNoclip(0.1f);
    EXPECT_NEAR(glm::dot(player->GetPosition() - mid, Forward()), 15.0f * 0.1f, 1e-4f);
}

TEST_F(GamepadLocalBody, StrafeAndHeldSprintUseTheExistingMovementPath) {
    EnterNoclip();
    const glm::vec3 start = player->GetPosition();
    GamepadFrame frame;
    frame.connected = true;
    frame.move_x = 1.0f;
    frame.held.set(Idx(InputAction::Sprint));
    player->ApplyGamepadFrame(frame, 0.016f);
    player->UpdateNoclip(0.1f);
    EXPECT_NEAR(glm::dot(player->GetPosition() - start, camera->Right), 30.0f * 0.1f, 1e-4f);
}

TEST_F(GamepadLocalBody, DefaultReplayFrameKeepsFullSpeed) {
    EnterNoclip();
    const glm::vec3 start = player->GetPosition();
    PlayerReplayInputFrame frame;
    frame.wishDirection = Forward() * 3.0f;
    Testing::LegacyBodyFrame historical;
    historical.frame = frame;
    historical.forward = Forward();
    historical.right = camera->Right;
    EXPECT_EQ(Testing::ProjectFrame(historical).intent.pace, 65535u);
    player->ProfileDriveNoclip(0.1f, glm::normalize(frame.wishDirection) * frame.moveScale);
    EXPECT_NEAR(glm::length(player->GetPosition() - start), 15.0f * 0.1f, 1e-4f);
}

TEST_F(GamepadLocalBody, RightStickTurnsTheCamera) {
    EnterNoclip();
    const float yaw = camera->Yaw;
    const float pitch = camera->Pitch;
    GamepadFrame frame;
    frame.connected = true;
    frame.look_x = 1.0f;
    frame.look_y = 1.0f;
    player->ApplyGamepadFrame(frame, 0.1f);
    player->UpdateNoclip(0.1f);
    EXPECT_GT(camera->Yaw, yaw);
    EXPECT_GT(camera->Pitch, pitch);
    const float yaw_after = camera->Yaw;
    player->ApplyGamepadFrame(frame, 0.0f);
    player->UpdateNoclip(0.0f);
    EXPECT_EQ(camera->Yaw, yaw_after);
}

TEST_F(GamepadLocalBody, ClearQueuedLiveInputDropsGamepadState) {
    EnterNoclip();
    const glm::vec3 start = player->GetPosition();
    GamepadFrame frame;
    frame.connected = true;
    frame.move_y = 1.0f;
    player->ApplyGamepadFrame(frame, 0.016f);
    LoseFocus();
    player->UpdateNoclip(0.1f);
    EXPECT_EQ(player->GetPosition(), start);
}

// The same chain main_client runs each frame: poll through the router gate, apply, update.
TEST_F(GamepadLocalBody, CapturedInputNeverReachesThePlayerOrReplaysAfterClose) {
    ScriptedBackend backend;
    backend.state.connected = true;
    backend.state.device_id = 0;
    GamepadInput pad(backend);
    App::UiInputRouter router;
    App::UiInputOwnership world;
    world.in_world = true;
    router.SetOwnership(world);
    const auto step = [&](float dt) {
        player->OnGate(Input::MakeGamepadGate(router));
        player->ApplyGamepadFrame(pad.Poll(Input::MakeGamepadGate(router)), dt);
        player->UpdateNoclip(dt);
    };
    step(0.016f);
    EnterNoclip();
    ASSERT_TRUE(player->Detached());
    const glm::vec3 start = player->GetPosition();

    App::UiInputOwnership capture = world;
    capture.binding_capture = true;
    router.SetOwnership(capture);
    LoseFocus();
    backend.state.axes[static_cast<std::size_t>(GamepadAxis::LeftY)] = 1.0f;
    backend.state.buttons.set(static_cast<std::size_t>(GamepadButton::DpadUp));
    step(0.1f);
    EXPECT_EQ(player->GetPosition(), start);
    EXPECT_FALSE(player->Commands().PhotoActive());

    router.SetOwnership(world);
    LoseFocus();
    step(0.1f);
    step(0.1f);
    EXPECT_EQ(player->GetPosition(), start);
    EXPECT_FALSE(player->Commands().PhotoActive());

    backend.state.axes[static_cast<std::size_t>(GamepadAxis::LeftY)] = 0.0f;
    backend.state.buttons.reset(static_cast<std::size_t>(GamepadButton::DpadUp));
    step(0.1f);
    backend.state.buttons.set(static_cast<std::size_t>(GamepadButton::DpadUp));
    step(0.1f);
    EXPECT_TRUE(player->Commands().PhotoActive());
}

// The frame loop main_client runs around the Codex: the router reflects the Codex at the top
// of each frame, the pad is polled through that gate with the Codex flag, a dismissal closes
// it through the shared close path, and a toggle press is consumed as the Codex overlay does.
TEST_F(GamepadLocalBody, ControllerClosesTheCodexItOpenedWhileOtherActionsStaySuppressed) {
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
        player->OnGate(Input::MakeGamepadGate(router, app.hud.codexOpen));
        const GamepadFrame frame = pad.Poll(Input::MakeGamepadGate(router, app.hud.codexOpen));
        if (frame.dismiss_screen && app.hud.codexOpen)
            App::CloseCodexScreen(app, nullptr);
        player->ApplyGamepadFrame(frame, 0.016f);
        if (player->Commands().TakeHud().codex)
            app.hud.codexOpen = !app.hud.codexOpen;
        player->UpdateNoclip(0.016f);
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
    EXPECT_FALSE(PressedVerb(luminumbra::body::verbs::kJump));
    EXPECT_FALSE(player->Commands().PhotoActive());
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
using BodyIntentLedger = GamepadLocalBody;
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
    player->UpdateNoclip(0.1f);
    const float half_distance = glm::dot(player->GetPosition() - start, forward);
    const glm::vec3 mid = player->GetPosition();
    GamepadFrame full;
    full.connected = true;
    full.move_y = 1.0f;
    player->ApplyGamepadFrame(full, 0.016f);
    player->UpdateNoclip(0.1f);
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
    EnterNoclip();
    const float yaw = camera->Yaw;
    GamepadFrame turn;
    turn.connected = true;
    turn.look_x = 1.0f;
    player->ApplyGamepadFrame(turn, legacy::kLegacyTickSeconds);
    player->UpdateNoclip(legacy::kLegacyTickSeconds);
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
    ASSERT_FALSE(player->Detached());
    const auto before = player->GetPosition();
    player->ApplyGamepadFrame(Pressed(InputAction::Jump), 0.016f);
    player->ApplyGamepadFrame(Pressed(InputAction::Crouch), 0.016f);
    const auto snapshot = Dispatch();
    EXPECT_EQ(snapshot.tick, 1u);
    EXPECT_EQ(snapshot.command_sequence, 1u);
    ASSERT_GE(snapshot.edges.size(), 2u);
    EXPECT_EQ(snapshot.edges.front().verb, body::verbs::kJump);
    EXPECT_EQ(snapshot.edges.back().verb, body::verbs::kStanceStep);
    EXPECT_EQ(player->GetPosition(), before);
    EXPECT_TRUE(Dispatch().edges.empty());
    player->ApplyGamepadFrame(Pressed(InputAction::Jump), 0.016f);
    LoseFocus();
    EXPECT_TRUE(Dispatch().edges.empty());
    EnterNoclip();
    EXPECT_FLOAT_EQ(player->SpeedMultiplier(), 3.0f);
    const auto start = player->GetPosition();
    auto sprint = Pressed(InputAction::Sprint);
    sprint.move_y = 1.0f;
    player->ApplyGamepadFrame(sprint, 0.1f);
    player->UpdateNoclip(0.1f);
    EXPECT_NEAR(glm::length(player->GetPosition() - start), 3.0f, 1e-4f);
    player->ApplyGamepadFrame(Pressed(InputAction::Jump), 0.016f);
    EXPECT_TRUE(Dispatch().edges.empty());
}

// Walking needs the real physics system. A flat collision floor at y = 8 inside the chunk at
// the origin, built through the production add_chunk_collision path.
class BodyIntentLedgerWalking : public GamepadLocalBody {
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
        ASSERT_TRUE(physics.create_player_controller({8.0f, kFloorY + 1.0f, 8.0f}));
    }
    void TearDown() override {
        player.reset();
        camera.reset();
        physics.shutdown();
        if (window)
            glfwDestroyWindow(window);
    }
    void Step(const PlayerReplayInputFrame& frame) {
        // Replay the historical Jolt fixture directly. It has no live host.
        if (frame.crouchPressed && (!crouched || physics.player_has_space_to_stand()) &&
            physics.set_player_crouched(!crouched))
            crouched = !crouched;
        const float speed = crouched ? 4.0f : frame.sprintHeld ? 15.0f : 8.0f;
        const auto start = physics.get_player_position();
        physics.update_player(
            frame.wishDirection * speed * frame.moveScale, frame.jumpPressed, 9.0f, kStep);
        velocity = (physics.get_player_position() - start) / kStep;
        physics.update(kStep);
    }
    // Lets the body fall onto the floor and settle before a measurement.
    void Settle() {
        for (int i = 0; i < 90; ++i)
            Step(PlayerReplayInputFrame{});
    }
    float HorizontalSpeed() const {
        const auto v = velocity;
        return std::sqrt(v.x * v.x + v.z * v.z);
    }
    static constexpr float kFloorY = 8.0f;
    static constexpr float kStep = 1.0f / 60.0f;
    glm::vec3 velocity{};
    bool crouched = false;
    Systems::PhysicsSystem physics;
    std::shared_ptr<Chunk> floor_chunk;
};

TEST_F(BodyIntentLedgerWalking, LegacyProjectionPinsWalkSprintCrouchAndJumpSpeeds) {
    ASSERT_TRUE(physics.has_player_controller());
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
    ASSERT_TRUE(crouched);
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
    EXPECT_FALSE(crouched);

    // A jump launches at the legacy jump speed.
    Settle();
    PlayerReplayInputFrame jump;
    jump.jumpPressed = true;
    Step(jump);
    EXPECT_NEAR(velocity.y, legacy::kLegacyJumpSpeed, 0.8f);
}
} // namespace
} // namespace Luminumbra::Client
