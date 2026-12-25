#include "app/DebugOverlays.h"
#include "app/InputCallbacks.h"
#include "luminumbra_common/body/BodyCodec.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "luminumbra_common/net/NetworkSim.h"
#include "player/LocalBodyHost.h"
#include "player/SaveAnchor.h"
#include "rendering/Camera.h"
#include "ui/Rml_UIManager.h"

#include <gtest/gtest.h>

namespace {
namespace body = luminumbra::body;
namespace client = Luminumbra::Client;
namespace net = Luminumbra::Net;
using namespace Luminumbra::Client::App;
using client::InputAction;
using Luminumbra::Rendering::Camera;

body::BodyState Player() {
    body::BodyState state;
    state.key = {body::BodyKind::Avatar, 73, 2};
    state.session_epoch = 5;
    state.control_epoch = 9;
    state.stamina = 10000;
    return state;
}

body::SweepShapeSet Standing() {
    body::SweepShapeSet shapes;
    shapes.count = 1;
    shapes.shapes[0] = {.a = {0, 300, 0}, .b = {0, 1500, 0}, .radius = 300};
    return shapes;
}

class BodyHostCutover : public testing::Test {
protected:
    void SetUp() override {
        ASSERT_EQ(glfwInit(), GLFW_TRUE);
        glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        window = glfwCreateWindow(64, 64, "local body", nullptr, nullptr);
        ASSERT_NE(window, nullptr);
        // Keep the comparison sink installed as a tripwire.
        bindings.app = &app;
        bindings.router = &router;
        bindings.in_world = true;
        bindings.systemConfig = &config;
        bindings.windowState = &windowState;
        bindings.camera = &camera;
        bindings.uiManager = &ui;
        bindings.bodyCapture = &comparison;
        bindings.localBody = &host;
        glfwSetWindowUserPointer(window, &bindings);
        RefreshInputOwnership(window);
        ASSERT_TRUE(host.GameplayAllowed());
        // An old settings file may still bind noclip. No key may toggle it.
        config.user().keybinds["ToggleNoclip"] = GLFW_KEY_V;
        host.ApplyKeyBindings(config);
    }

    void TearDown() override {
        if (window)
            glfwDestroyWindow(window);
        glfwTerminate();
    }

    void Key(int code, int action) {
        key_callback(window, code, 0, action, 0);
    }
    void Tap(int code) {
        Key(code, GLFW_PRESS);
        Key(code, GLFW_RELEASE);
    }

    body::BodyIntentV1 Dispatch(std::uint64_t tick, std::uint64_t expectedHash = 0) {
        body::BodyIntentV1 command;
        unsigned count = 0;
        const auto submit = [&](const auto& intent) {
            ++count;
            command = intent;
            return true;
        };
        EXPECT_TRUE(host.Dispatch(tick, submit));
        EXPECT_FALSE(host.Dispatch(tick, submit));
        EXPECT_EQ(count, 1u) << "owner 73 tick " << tick;
        std::vector<std::uint8_t> bytes;
        const auto result = body::EncodeIntent(command, bytes);
        EXPECT_TRUE(result.ok()) << result.field;
        EXPECT_LE(bytes.size(), body::kMaxCommandBytes);
        if (expectedHash) {
            EXPECT_EQ(body::HashBytes(bytes), expectedHash) << "owner 73 tick " << tick;
        }
        return command;
    }

    void CheckFreeCamera() {
        auto& view = app.hud.freeCamera;
        Tap(GLFW_KEY_P);
        ASSERT_TRUE(view.active());
        EXPECT_FALSE(host.GameplayAllowed());
        Tap(GLFW_KEY_ENTER);
        EXPECT_TRUE(view.TakeScreenshotRequest());
        EXPECT_FALSE(view.TakeScreenshotRequest());
        Tap(host.key(InputAction::FarmPlant));
        EXPECT_TRUE(host.Commands().TakeFarming().none()) << "the free camera owns the keys";
        Tap(GLFW_KEY_P);
        ASSERT_FALSE(view.active());
        app.hud.rebindCaptureAction = static_cast<int>(InputAction::Screenshot);
        Tap(GLFW_KEY_F8);
        EXPECT_EQ(host.key(InputAction::Screenshot), GLFW_KEY_F8);
        Tap(GLFW_KEY_P);
        Tap(GLFW_KEY_ENTER);
        EXPECT_FALSE(view.TakeScreenshotRequest());
        Tap(GLFW_KEY_F8);
        EXPECT_TRUE(view.TakeScreenshotRequest());
        Tap(GLFW_KEY_P);
        Tap(host.key(InputAction::FarmPlant));
        EXPECT_EQ(host.Commands().TakeFarming().count(), 1u);
        EXPECT_TRUE(host.Commands().TakeFarming().none());
    }

    void CheckRelease() {
        mouse_button_callback(window, GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0);
        const auto yaw = camera->Yaw;
        mouse_callback(window, 0, 0);
        mouse_callback(window, 10, 0);
        EXPECT_EQ(yaw, camera->Yaw);
        // Independent little-endian command vectors for use, release and
        // two neutral ticks. Only the first command carries the mouse delta.
        const auto down = Dispatch(1, 0x97bca54a81d6ce61ULL);
        EXPECT_EQ(down.look_yaw, -256);
        ASSERT_EQ(down.edges.size(), 1u);
        EXPECT_EQ(down.edges.front().direction, body::EdgeDirection::Down);
        EXPECT_EQ(comparison.QueuedEdges(), 0u);
        window_focus_callback(window, GLFW_FALSE);
        window_focus_callback(window, GLFW_TRUE);
        mouse_button_callback(window, GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
        const auto up = Dispatch(2, 0xb7004fe13c74c83cULL);
        ASSERT_EQ(up.edges.size(), 1u);
        EXPECT_EQ(up.edges.front().direction, body::EdgeDirection::Up);
        EXPECT_EQ(up.edges.front().sequence, 2u);
        EXPECT_TRUE(Dispatch(3, 0x4ba2336c1086e0ceULL).edges.empty());
    }

    void CheckNoclip() {
        const auto anchor = host.SavedSpawnAnchor();
        EXPECT_FALSE(host.ToggleNoclip());
        host.ProfileDriveNoclip(1, {0, 1, 0});
        EXPECT_FALSE(host.Detached());
        EXPECT_EQ(host.GetPosition(), glm::vec3(0));
        permitted = true;
        Tap(GLFW_KEY_V);
        ASSERT_FALSE(host.Detached()) << "a key toggled noclip";
        ASSERT_TRUE(host.ToggleNoclip());
        ASSERT_TRUE(host.Detached());
        scroll_callback(window, 0, 4);
        EXPECT_FLOAT_EQ(host.SpeedMultiplier(), 4);
        Key(GLFW_KEY_SPACE, GLFW_PRESS);
        host.UpdateNoclip(0.25f);
        EXPECT_EQ(host.SavedSpawnAnchor(), anchor + glm::vec3(0, 5, 0));
        Key(GLFW_KEY_SPACE, GLFW_RELEASE);
        Key(GLFW_KEY_LEFT_CONTROL, GLFW_PRESS);
        host.UpdateNoclip(0.25f);
        Key(GLFW_KEY_LEFT_CONTROL, GLFW_RELEASE);
        host.ProfileDriveNoclip(0.25f, {1, 0, 0});
        EXPECT_EQ(host.GetPosition().x, 5);
        Tap(host.key(InputAction::FarmPlant));
        Tap(GLFW_KEY_U);
        mouse_button_callback(window, GLFW_MOUSE_BUTTON_LEFT, GLFW_PRESS, 0);
        mouse_button_callback(window, GLFW_MOUSE_BUTTON_LEFT, GLFW_RELEASE, 0);
        EXPECT_TRUE(host.Commands().TakeFarming().none()) << "detached gameplay";
        const auto neutral = Dispatch(4, 0xbc7b8def11a896aeULL);
        EXPECT_TRUE(neutral.edges.empty());
        EXPECT_EQ(neutral.held, 0u);
        EXPECT_EQ(neutral.axes, decltype(neutral.axes){});
        permitted = false;
        host.ProfileDriveNoclip(1, {1, 0, 0});
        EXPECT_EQ(host.GetPosition().x, 5);
        EXPECT_FALSE(host.ToggleNoclip());
        EXPECT_EQ(gathers, 0u);
        permitted = true;
        known = false;
        EXPECT_FALSE(host.ToggleNoclip());
        known = true;
        roof = true;
        EXPECT_FALSE(host.ToggleNoclip()) << "standing under a roof";
        EXPECT_TRUE(host.Detached());
        EXPECT_EQ(relocations, 0u);
        roof = false;
        accept = false;
        EXPECT_FALSE(host.ToggleNoclip());
        EXPECT_TRUE(host.Detached());
        accept = true;
        ASSERT_TRUE(host.ToggleNoclip());
        EXPECT_FALSE(host.Detached());
        EXPECT_EQ(relocations, 1u);
        EXPECT_EQ(host.GetPosition(), glm::vec3(5, 0, 0));
        EXPECT_EQ(host.SavedSpawnAnchor(), client::Player::SavedSpawnAnchorForFeet({5, 0, 0}));
    }

    bool Gather(const body::SweepPose& pose, body::CandidateSet& scene, body::WorkBudget& work) {
        ++gathers;
        EXPECT_EQ(pose.position_mm[0], 5000);
        EXPECT_EQ(pose.position_mm[1], 0);
        body::SweepCandidate box;
        box.target.kind = box.kind = body::CandidateKind::Box;
        box.priority = body::Obstruction::Solid;
        box.origin_mm = {5000, roof ? 1450 : -100, 0};
        box.half_mm = {1000, 100, 1000};
        return known && body::AddCandidate(scene, box, work) == body::SweepFault::None;
    }

    GLFWwindow* window = nullptr;
    ClientAppContext app;
    UiInputRouter router;
    luminumbra::core::SystemConfig config;
    WindowState windowState;
    std::unique_ptr<Camera> camera =
        std::make_unique<Camera>(client::Player::SavedSpawnAnchorForFeet({0, 0, 0}));
    std::unique_ptr<client::RmlUiManager> ui;
    InputCallbackBindings bindings;
    client::BodyCapture comparison;
    bool permitted = false;
    bool known = true;
    bool roof = false;
    bool accept = true;
    unsigned gathers = 0;
    unsigned relocations = 0;
    client::LocalBodyHost host{
        *camera,
        Player(),
        {[this] { return permitted; },
         Standing(),
         [this](const auto& pose, auto& scene, auto& work) { return Gather(pose, scene, work); },
         [this](const auto&) {
             if (accept)
                 ++relocations;
             return accept;
         }}};
};

TEST_F(BodyHostCutover, Local) {
    CheckFreeCamera();
    CheckRelease();
    CheckNoclip();
}

TEST_F(BodyHostCutover, LocalRetry) {
    Tap(GLFW_KEY_SPACE);
    body::BodyIntentV1 first;
    EXPECT_FALSE(host.Dispatch(1, [&](const auto& intent) {
        first = intent;
        return false;
    }));
    Tap(GLFW_KEY_LEFT_CONTROL);
    EXPECT_EQ(first, Dispatch(1));
    const auto next = Dispatch(2);
    ASSERT_EQ(next.edges.size(), 1u);
    EXPECT_EQ(next.edges[0].verb, body::verbs::kStanceStep);
    body::BodyRegistry registry;
    ASSERT_TRUE(registry.Add({Player(), Standing()}));
    for (const auto& command : {first, next}) {
        auto& ledger = registry.entries().front().ledger;
        EXPECT_EQ(ledger.Admit(command).status, body::AdmitStatus::Accepted);
        const auto step = body::StepBodies(registry, command.tick);
        ASSERT_EQ(step.published.size(), 1u);
        EXPECT_EQ(step.published[0].key, Player().key);
        EXPECT_EQ(step.published[0].tick, command.tick);
    }
}

TEST_F(BodyHostCutover, LocalViewAndAnchor) {
    namespace anim = luminumbra::animation;
    body::BodyProfile profile;
    profile.features.emplace_back().id = "motion.balanced";
    profile.capabilities = body::kCapView;
    body::RigGeometry rig;
    rig.roles.resize(2);
    rig.roles[1].parent = 0;
    rig.eyeRoles = {1};
    anim::BodyRoleMap roles;
    roles.roleJoint = {0, 1};
    anim::Skeleton skeleton;
    skeleton.joints.resize(2);
    skeleton.joints[0].parentIndex = -1;
    skeleton.joints[1].parentIndex = 0;
    skeleton.joints[1].bindPose.translation[1] = 1.0f;
    const auto pose = anim::MakeBindPose(skeleton);
    auto state = Player();
    state.position_mm = {2000, 1000, 4000};
    state.posture = 1;
    body::BipedMemory memory;
    body::WorkBudget budget;
    const Luminumbra::Rendering::BodyViewInput input{
        profile, rig, roles, skeleton, pose, state, memory, 1};
    const auto frame = host.Present(input, {}, budget);
    ASSERT_NE(frame, nullptr);
    EXPECT_EQ(camera->Position, glm::vec3(2, 2, 4));
    EXPECT_EQ(host.GetPosition(), glm::vec3(2, 1, 4));
    EXPECT_EQ(host.SavedSpawnAnchor(), client::Player::SavedSpawnAnchorForFeet({2, 1, 4}));
    permitted = true;
    ASSERT_TRUE(host.ToggleNoclip());
    host.ProfileDriveNoclip(1.0f, {0, 1, 0});
    ASSERT_NE(host.Present(input, {}, budget), nullptr);
    EXPECT_EQ(host.SavedSpawnAnchor(), glm::vec3(2, 17, 4));
    state.key.generation++;
    EXPECT_EQ(host.Present(input, {}, budget), nullptr);
}

// Outside a world there is no player. Keys still reach the comparison sink and nothing else.
TEST_F(BodyHostCutover, LocalAbsentPlayerTakesNoCommands) {
    bindings.localBody = nullptr;
    Tap(GLFW_KEY_P);
    Tap(GLFW_KEY_ENTER);
    Tap(GLFW_KEY_ESCAPE);
    EXPECT_FALSE(app.hud.paused);
    EXPECT_FALSE(app.hud.freeCamera.active());
    Tap(GLFW_KEY_SPACE);
    EXPECT_GT(comparison.QueuedEdges(), 0u);
    EXPECT_TRUE(Dispatch(1).edges.empty());
}

// `player noclip` runs while the console owns the input, so a closed gate must not refuse it.
// Flying itself waits for the gate.
TEST_F(BodyHostCutover, LocalConsoleNoclipIgnoresTheClosedGate) {
    permitted = true;
    app.hud.paused = true;
    RefreshInputOwnership(window);
    ASSERT_FALSE(host.GameplayAllowed());
    ASSERT_TRUE(host.ToggleNoclip());
    EXPECT_TRUE(host.Detached());
    const auto anchor = host.SavedSpawnAnchor();
    host.ProfileDriveNoclip(1, {1, 0, 0});
    EXPECT_EQ(host.SavedSpawnAnchor(), anchor);
    app.hud.paused = false;
    RefreshInputOwnership(window);
    host.ProfileDriveNoclip(0.25f, {1, 0, 0});
    // 5 m/s at the unscrolled 3x multiplier, for a quarter second.
    EXPECT_EQ(host.SavedSpawnAnchor(), anchor + glm::vec3(3.75f, 0, 0));
}

// Leaving noclip inside a rock lands on the clear ground the session names.
TEST_F(BodyHostCutover, LocalReturnLandsClearOfARock) {
    body::SweepPose landed;
    client::LocalBodyHost local(*camera,
                                Player(),
                                {[] { return true; },
                                 Standing(),
                                 [](const auto&, auto&, auto&) { return true; },
                                 [&](const auto& pose) {
                                     landed = pose;
                                     return true;
                                 },
                                 [](const glm::vec3& feet) {
                                     return feet + glm::vec3(2, 0, 0);
                                 }});
    ASSERT_TRUE(local.ToggleNoclip());
    ASSERT_TRUE(local.ToggleNoclip());
    EXPECT_EQ(landed.position_mm[0], 2000);
    EXPECT_EQ(local.GetPosition(), glm::vec3(2, 0, 0));
}

// Profile flights run with no input owner and detach on their own.
TEST_F(BodyHostCutover, LocalProfileFlightNeedsNoGate) {
    permitted = true;
    app.hud.paused = true;
    RefreshInputOwnership(window);
    const auto anchor = host.SavedSpawnAnchor();
    host.ProfileFly(0.25f, {1, 0, 0});
    EXPECT_TRUE(host.Detached());
    // 5 m/s at the unscrolled 3x multiplier, for a quarter second.
    EXPECT_EQ(host.SavedSpawnAnchor(), anchor + glm::vec3(3.75f, 0, 0));
}

TEST_F(BodyHostCutover, LocalLookFollowsTheSensitivitySetting) {
    camera->MouseSensitivity *= 2.0f;
    host.OnLook(10, 0);
    EXPECT_EQ(host.PendingLook().yaw, -512);
    // Peeking does not consume the motion.
    EXPECT_EQ(host.PendingLook().yaw, -512);
    EXPECT_EQ(Dispatch(1).look_yaw, -512);
    EXPECT_EQ(host.PendingLook().yaw, 0);
}

TEST_F(BodyHostCutover, LocalResyncContinuesFromTheCommittedTick) {
    auto state = Player();
    state.tick = 9;
    state.ledger.last_command_sequence = 4;
    host.Resync(state);
    const auto command = Dispatch(10);
    EXPECT_EQ(command.command_sequence, 5u);
    ++state.key.generation;
    host.Resync(state);
    EXPECT_EQ(Dispatch(11).key, Player().key);
}

TEST_F(BodyHostCutover, LocalPrediction) {
    net::NetworkSim wire{{}};
    net::ReplicationClient peer(3, &wire.B());
    peer.EnableBody();
    body::BodyRegistry registry;
    ASSERT_TRUE(registry.Add({Player(), Standing()}));
    auto prediction =
        std::make_shared<net::BodyPrediction>(registry, Player().key, 1, [](std::uint64_t) {
            return net::BodyPredictionProxy{{8, 42, 11}, {}};
        });
    client::BodyPredictionHost remote(peer, prediction, {}, {});
    client::LocalBodyHost local(*camera, Player(), {}, &remote);
    local.PumpPrediction();
    client::Input::GamepadFrame pad;
    pad.connected = true;
    pad.move_y = 0.5f;
    pad.pressed.set(static_cast<std::size_t>(InputAction::FarmPlant));
    pad.held = pad.pressed;
    local.ApplyGamepadFrame(pad, 0.1);
    EXPECT_EQ(local.Commands().TakeFarming().count(), 1u);
    ASSERT_TRUE(local.Dispatch(1));
    EXPECT_FALSE(local.Dispatch(1));
    EXPECT_EQ(prediction->owner().ledger.carry.pace, 32768);
    body::BodyImpact impact;
    impact.tick = 1;
    impact.id.action.key = Player().key;
    impact.id.action.sequence = 1;
    EXPECT_TRUE(local.ReceiveImpact(client::BodyFeedback::Provisional, impact).has_value());
    EXPECT_FALSE(local.ReceiveImpact(client::BodyFeedback::Confirm, impact).has_value());
}
} // namespace
