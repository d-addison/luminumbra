// Gamepad frames reach the player only through LocalBodyHost (captured edges, noclip and
// local commands), and the whole chain obeys the keyboard ownership router.
#include "LegacyBodyFrame.h"
#include "app/ClientAppContext.h"
#include "app/InputCallbacks.h"
#include "app/UiInputRouter.h"
#include "input/GamepadGate.h"
#include "input/GamepadInput.h"
#include "luminumbra_common/body/BodyCodec.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "player/BindingRules.h"
#include "player/LocalBodyHost.h"
#include "rendering/Camera.h"

#include <GLFW/glfw3.h>
#include <gtest/gtest.h>

#include <glm/glm.hpp>

#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::Client {
namespace {
using Input::GamepadAxis;
using Input::GamepadButton;
using Input::GamepadFrame;
using Input::GamepadInput;
using Input::GamepadRawState;
using Input::IGamepadBackend;

namespace body = luminumbra::body;
using Kind = BodyCaptureFeedbackKind;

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
    void SetUp() override {
        body::BodyState initial;
        initial.key = {body::BodyKind::Avatar, 7, 1};
        initial.session_epoch = 1;
        initial.control_epoch = 1;
        NoclipAccess access;
        access.permitted = [] {
            return true;
        };
        // Open air under the camera, so a return to the body always fits.
        access.standing.count = 1;
        access.standing.shapes[0] = {.a = {0, 300, 0}, .b = {0, 1500, 0}, .radius = 300};
        access.gather = [](const auto&, auto&, auto&) {
            return true;
        };
        access.relocate = [](const auto&) {
            return true;
        };
        player = std::make_unique<LocalBodyHost>(camera, initial, std::move(access));
    }
    void EnterNoclip() {
        player->ApplyGamepadFrame(Pressed(InputAction::ToggleNoclip), 0.016);
        ASSERT_TRUE(player->Detached());
    }
    glm::vec3 Forward() const {
        return glm::normalize(glm::vec3(camera.Front.x, 0.0f, camera.Front.z));
    }
    // The actions whose presses were captured since the last call.
    std::vector<InputAction> Captured() {
        std::vector<InputAction> actions;
        for (const auto& feedback : player->TakeFeedback())
            if (feedback.kind == Kind::Pending)
                actions.push_back(feedback.action);
        return actions;
    }
    Rendering::Camera camera{glm::vec3(0.0f, 50.0f, 0.0f)};
    std::unique_ptr<LocalBodyHost> player;
};

TEST_F(GamepadPlayerController, PressedActionsUseTheKeyboardPressHandlers) {
    player->ApplyGamepadFrame(Pressed(InputAction::Jump), 0.016);
    EXPECT_EQ(Captured(), std::vector{InputAction::Jump});
    player->ApplyGamepadFrame(Pressed(InputAction::Crouch), 0.016);
    EXPECT_EQ(Captured(), std::vector{InputAction::Crouch});

    auto& commands = player->Commands();
    EXPECT_FALSE(commands.PhotoActive());
    player->ApplyGamepadFrame(Pressed(InputAction::TogglePhotoMode), 0.016);
    EXPECT_TRUE(commands.PhotoActive());
    player->ApplyGamepadFrame(Pressed(InputAction::Shutter), 0.016);
    EXPECT_TRUE(commands.TakeHud().shutter);
    EXPECT_FALSE(commands.TakeHud().shutter);
    player->ApplyGamepadFrame(Pressed(InputAction::ToggleCodex), 0.016);
    EXPECT_TRUE(commands.TakeHud().codex);
    EXPECT_FALSE(commands.TakeHud().codex);
}

TEST_F(GamepadPlayerController, NoKeyTogglesNoclipButTheConsoleCommandPathDoes) {
    // Settings saved by an earlier build may still name V for noclip.
    luminumbra::core::SystemConfig saved;
    saved.user().keybinds["ToggleNoclip"] = GLFW_KEY_V;
    player->ApplyKeyBindings(saved);
    player->ProcessKeyInput(GLFW_KEY_V, GLFW_PRESS);
    EXPECT_FALSE(player->Detached());
    EXPECT_TRUE(player->ToggleNoclip());
    EXPECT_TRUE(player->Detached());
    EXPECT_TRUE(player->ToggleNoclip());
    EXPECT_FALSE(player->Detached());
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
    player->ApplyGamepadFrame(held_only, 0.016);
    EXPECT_TRUE(Captured().empty());
}

TEST_F(GamepadPlayerController, LeftStickScalesNoclipSpeedByDeflection) {
    EnterNoclip();
    const glm::vec3 start = player->GetPosition();
    GamepadFrame half;
    half.connected = true;
    half.move_y = 0.5f;
    player->ApplyGamepadFrame(half, 0.016);
    player->UpdateNoclip(0.1f);
    EXPECT_NEAR(glm::dot(player->GetPosition() - start, Forward()), 0.5f * 15.0f * 0.1f, 1e-3f);

    const glm::vec3 mid = player->GetPosition();
    GamepadFrame full;
    full.connected = true;
    full.move_y = 1.0f;
    player->ApplyGamepadFrame(full, 0.016);
    player->UpdateNoclip(0.1f);
    EXPECT_NEAR(glm::dot(player->GetPosition() - mid, Forward()), 15.0f * 0.1f, 1e-3f);
}

TEST_F(GamepadPlayerController, StrafeAndHeldSprintUseTheExistingMovementPath) {
    EnterNoclip();
    const glm::vec3 start = player->GetPosition();
    GamepadFrame frame;
    frame.connected = true;
    frame.move_x = 1.0f;
    frame.held.set(Idx(InputAction::Sprint));
    player->ApplyGamepadFrame(frame, 0.016);
    player->UpdateNoclip(0.1f);
    EXPECT_NEAR(glm::dot(player->GetPosition() - start, camera.Right), 30.0f * 0.1f, 1e-3f);
}

TEST_F(GamepadPlayerController, RightStickTurnsTheView) {
    GamepadFrame frame;
    frame.connected = true;
    frame.look_x = 1.0f;
    frame.look_y = 1.0f;
    // On foot the turn waits for the next command. Body yaw falls to the right.
    player->ApplyGamepadFrame(frame, 0.1);
    const auto look = player->PendingLook();
    EXPECT_LT(look.yaw, 0);
    EXPECT_GT(look.pitch, 0);
    player->ApplyGamepadFrame(frame, 0.0);
    EXPECT_EQ(player->PendingLook().yaw, look.yaw);

    // Flying turns the camera itself.
    EnterNoclip();
    const float yaw = camera.Yaw;
    const float pitch = camera.Pitch;
    player->ApplyGamepadFrame(frame, 0.1);
    player->UpdateNoclip(0.1f);
    EXPECT_GT(camera.Yaw, yaw);
    EXPECT_GT(camera.Pitch, pitch);
}

TEST_F(GamepadPlayerController, AnOwnershipChangeDropsGamepadState) {
    EnterNoclip();
    const glm::vec3 start = player->GetPosition();
    GamepadFrame frame;
    frame.connected = true;
    frame.move_y = 1.0f;
    player->ApplyGamepadFrame(frame, 0.016);
    player->OnGate({.gameplay_allowed = true, .revision = 1});
    player->UpdateNoclip(0.1f);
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
        const auto gate = Input::MakeGamepadGate(router);
        player->OnGate(gate);
        player->ApplyGamepadFrame(pad.Poll(gate), dt);
        player->UpdateNoclip(dt);
    };
    step(0.016f);
    EnterNoclip();
    const glm::vec3 start = player->GetPosition();

    App::UiInputOwnership capture = world;
    capture.binding_capture = true;
    router.SetOwnership(capture);
    backend.state.axes[static_cast<std::size_t>(GamepadAxis::LeftY)] = 1.0f;
    backend.state.buttons.set(static_cast<std::size_t>(GamepadButton::DpadUp));
    step(0.1f);
    EXPECT_EQ(player->GetPosition(), start);
    EXPECT_FALSE(player->Commands().PhotoActive());

    router.SetOwnership(world);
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
        const auto gate = Input::MakeGamepadGate(router, app.hud.codexOpen);
        player->OnGate(gate);
        const GamepadFrame frame = pad.Poll(gate);
        if (frame.dismiss_screen && app.hud.codexOpen)
            App::CloseCodexScreen(app, nullptr);
        player->ApplyGamepadFrame(frame, 0.016);
        if (player->Commands().TakeHud().codex)
            app.hud.codexOpen = !app.hud.codexOpen;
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
    EXPECT_TRUE(Captured().empty());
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
// Historical vectors. The per-frame controller is gone; its recorded values must still
// project onto the same body intent bytes, an incomplete authoritative import is refused,
// and diagnostic playback keeps the gap instead of inventing a value.
using BodyIntentLedger = GamepadPlayerController;
namespace legacy = Luminumbra::Client::Testing;

// The legacy frame of a half left-stick push straight ahead, as ReadLiveInputFrame builds it.
legacy::LegacyBodyFrame HalfStickAhead(const glm::vec3& forward, const glm::vec3& right) {
    legacy::LegacyBodyFrame source;
    source.frame.wishDirection = forward * 0.5f;
    source.frame.moveScale = 0.5f;
    source.forward = forward;
    source.right = right;
    source.look = glm::vec2(0.0f);
    source.mode = legacy::MovementMode::Walking;
    return source;
}

TEST_F(BodyIntentLedger, LegacyProjection) {
    // A half stick keeps half the pace and leaves the direction at full magnitude.
    const legacy::LegacyProjection projected =
        legacy::ProjectFrame(HalfStickAhead(Forward(), camera.Right));
    EXPECT_EQ(projected.intent.pace, 32768u) << "a half stick must stay a half pace";
    EXPECT_EQ(projected.intent.axes[static_cast<std::size_t>(body::BodyAxis::Forward)], 32767);
    EXPECT_EQ(projected.intent.axes[static_cast<std::size_t>(body::BodyAxis::Strafe)], 0);

    // The live gamepad path sends the same command for the same deflection.
    GamepadFrame half;
    half.connected = true;
    half.move_y = 0.5f;
    player->ApplyGamepadFrame(half, 0.016);
    body::BodyIntentV1 live;
    ASSERT_TRUE(player->Dispatch(1, [&](const auto& intent) {
        live = intent;
        return true;
    }));
    EXPECT_EQ(live.axes, projected.intent.axes);
    EXPECT_EQ(live.pace, projected.intent.pace);
}

TEST_F(BodyIntentLedger, LegacyProjectionCoversStrafeSprintAndLook) {
    legacy::LegacyBodyFrame source;
    source.right = glm::vec3(1.0f, 0.0f, 0.0f);
    source.forward = glm::vec3(0.0f, 0.0f, -1.0f);
    source.frame.wishDirection = glm::vec3(3.0f, 0.0f, 0.0f);
    source.frame.sprintHeld = true;
    source.look = glm::vec2(1.0f, -0.5f);
    source.mode = legacy::MovementMode::Walking;
    const legacy::LegacyProjection projected = legacy::ProjectFrame(source);
    EXPECT_EQ(projected.intent.axes[static_cast<std::size_t>(body::BodyAxis::Strafe)], -32767);
    EXPECT_EQ(projected.intent.axes[static_cast<std::size_t>(body::BodyAxis::Forward)], 0);
    EXPECT_EQ(projected.intent.pace, 65535u);
    EXPECT_NE(projected.intent.held & body::kHeldSprint, 0u);
    // Full deflection for one 1/30 s tick turns the legacy camera 3 degrees (a 900 unit/s stick
    // rate scaled by the camera sensitivity), which is 768 in 1/256 degree units.
    EXPECT_EQ(projected.intent.look_yaw, -768);
    EXPECT_EQ(projected.intent.look_pitch, -384);

    // The live right stick turns by the same units in one tick.
    GamepadFrame turn;
    turn.connected = true;
    turn.look_x = 1.0f;
    player->ApplyGamepadFrame(turn, legacy::kLegacyTickSeconds);
    EXPECT_EQ(player->PendingLook().yaw, projected.intent.look_yaw);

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
    legacy::LegacyBodyFrame source = HalfStickAhead(Forward(), camera.Right);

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
    noclip.mode = legacy::MovementMode::Noclip;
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
} // namespace
} // namespace Luminumbra::Client
