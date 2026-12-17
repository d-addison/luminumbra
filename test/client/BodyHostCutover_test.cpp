#include "../support/GameSessionTestWorld.h"
#include "app/CreatureBodyAttachment.h"
#include "app/DebugOverlays.h"
#include "app/InputCallbacks.h"
#include "app/SessionExit.h"
#include "luminumbra_common/body/BodyCodec.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "luminumbra_common/game/BipedRoster.h"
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

    void CheckPhoto() {
        PlayerOverlayInput overlay(host.Commands());
        Tap(GLFW_KEY_P);
        ASSERT_TRUE(overlay.photo_mode_active());
        Tap(GLFW_KEY_ENTER);
        Tap(GLFW_KEY_L);
        app.hud.paused = true;
        RefreshInputOwnership(window);
        Tap(GLFW_KEY_ENTER);
        app.hud.paused = false;
        RefreshInputOwnership(window);
        EXPECT_FALSE(overlay.TakeHud().shutter) << "captured shutter replayed";
        EXPECT_EQ(overlay.TakeEnvironment().day, 0);
        app.hud.rebindCaptureAction = static_cast<int>(InputAction::Shutter);
        Tap(GLFW_KEY_F8);
        EXPECT_EQ(host.key(InputAction::Shutter), GLFW_KEY_F8);
        EXPECT_FALSE(overlay.TakeHud().shutter);
        Tap(GLFW_KEY_ENTER);
        EXPECT_FALSE(overlay.TakeHud().shutter);
        Tap(GLFW_KEY_F8);
        Key(GLFW_KEY_RIGHT_BRACKET, GLFW_PRESS);
        Key(GLFW_KEY_RIGHT_BRACKET, GLFW_REPEAT);
        Key(GLFW_KEY_RIGHT_BRACKET, GLFW_RELEASE);
        Tap(GLFW_KEY_MINUS);
        Tap(GLFW_KEY_PERIOD);
        Tap(GLFW_KEY_SEMICOLON);
        Tap(GLFW_KEY_L);
        Tap(GLFW_KEY_T);
        const auto environment = overlay.TakeEnvironment();
        EXPECT_FLOAT_EQ(environment.day, 0.02f);
        EXPECT_EQ(environment.weather, 1);
        EXPECT_EQ(overlay.TakeEnvironment().weather, 0);
        const auto hud = overlay.TakeHud();
        EXPECT_TRUE(hud.shutter);
        EXPECT_FLOAT_EQ(hud.aperture, 0.6f);
        EXPECT_FLOAT_EQ(hud.focus, -0.25f);
        EXPECT_FLOAT_EQ(hud.shutter_speed, 0.333f);
        EXPECT_FLOAT_EQ(hud.iso, -0.333f);
        EXPECT_FALSE(overlay.TakeHud().shutter);
        Tap(GLFW_KEY_P);
        Tap(GLFW_KEY_C);
        EXPECT_TRUE(overlay.TakeHud().codex);
        EXPECT_FALSE(overlay.TakeHud().codex);
        app.hud.codexOpen = true;
        Tap(GLFW_KEY_C);
        EXPECT_FALSE(app.hud.codexOpen);
        EXPECT_FALSE(overlay.TakeHud().codex);
        Tap(GLFW_KEY_F);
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
        Tap(GLFW_KEY_V);
        host.ProfileDriveNoclip(1, {0, 1, 0});
        EXPECT_FALSE(host.Detached());
        EXPECT_EQ(host.GetPosition(), glm::vec3(0));
        permitted = true;
        Tap(GLFW_KEY_V);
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
        Tap(GLFW_KEY_F);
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
    CheckPhoto();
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

TEST_F(BodyHostCutover, ProductionLocal) {
    Luminumbra::TestSupport::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    auto session = std::make_unique<Luminumbra::world::GameSession>();
    session->SetRootPath(root.root_string());
    session->SetJobSystem(&jobs);
    session->SetAetherStateEnabled(false);
    ASSERT_TRUE(session->CreateTransientWorld("Local biped", "1337", "default"));
    const auto& policy = luminumbra::game::Bipeds();
    const auto key = policy.spawn.player;
    ASSERT_TRUE(session->SelectBipeds());
    const auto feet = client::Player::FeetFromSpawnAnchor(session->GetMetadata().spawnPoint);
    ASSERT_TRUE(session->AdmitBiped(key, feet)) << feet.y;
    auto& roster = session->BodyRoster();
    client::LocalBodyHost local(*camera, roster.Find(key)->ledger.state());
    local.ApplyKeyBindings(config);
    bindings.localBody = &local;
    RefreshInputOwnership(window);
    Key(GLFW_KEY_W, GLFW_PRESS);
    Key(GLFW_KEY_LEFT_SHIFT, GLFW_PRESS);
    unsigned submissions = 0;
    session->SetBodyInput([&](std::uint64_t tick) {
        return local.Dispatch(tick, [&](const auto& command) {
            ++submissions;
            return roster.Find(key)->ledger.Admit(command).status == body::AdmitStatus::Accepted;
        });
    });
    for (unsigned tick = 1; tick <= 3; ++tick) {
        SCOPED_TRACE(tick);
        const auto start = roster.Find(key)->ledger.state().stamina;
        ASSERT_EQ(session->TickSimulation(1.0 / 30.0), 1u);
        const auto& step = session->LastBodyStep();
        ASSERT_EQ(step.published.size(), 1u) << body::SweepFaultName(step.fault);
        const auto& pose = step.published.front();
        EXPECT_EQ(pose.key, key);
        EXPECT_EQ(pose.tick, tick);
        EXPECT_EQ(pose.state.stamina, start - pose.stamina_cost);
        EXPECT_EQ(submissions, tick);
        EXPECT_EQ(session->BodyTrace().rigid_updates, tick);
        EXPECT_EQ(session->BodyTrace().avatar_updates, 0u);
        ASSERT_TRUE(local.PresentBiped(*policy.spawn.profile,
                                       policy.rig,
                                       *roster.Find(key),
                                       session->BodyCollisionView(),
                                       true));
        const auto& p = pose.state.position_mm;
        const auto committed = glm::vec3(p[0], p[1], p[2]) / 1000.0f;
        EXPECT_LT(glm::distance(local.GetPosition(), committed), 0.001f);
        EXPECT_GT(camera->Position.y, committed.y);
        EXPECT_LT(glm::distance(local.SavedSpawnAnchor(),
                                client::Player::SavedSpawnAnchorForFeet(committed)),
                  0.001f);
    }
    EXPECT_GT(glm::distance(feet, local.GetPosition()), 0.001f);
    session->SetBodyInput({});
    bindings.localBody = &host;
}

TEST_F(BodyHostCutover, LocalOverlayOnReentry) {
    client::LocalBodyHost replacement(*camera, Player());
    bindings.localBody = &replacement;
    PlayerOverlayInput overlay(replacement.Commands());
    Tap(GLFW_KEY_P);
    Tap(GLFW_KEY_ENTER);
    Tap(GLFW_KEY_EQUAL);
    Tap(GLFW_KEY_K);
    EXPECT_TRUE(overlay.photo_mode_active());
    EXPECT_FLOAT_EQ(overlay.TakeEnvironment().day, -0.02f);
    const auto commands = overlay.TakeHud();
    EXPECT_TRUE(commands.shutter);
    EXPECT_FLOAT_EQ(commands.focus, 0.25f);
    EXPECT_FALSE(overlay.TakeHud().shutter);
    bindings.localBody = &host;
    EXPECT_FALSE(host.Commands().PhotoActive());
}

TEST_F(BodyHostCutover, Callers) {
    struct Saves {
        bool PersistenceSaveRequested() const {
            return false;
        }
        bool PersistenceAutosaveDue() const {
            return true;
        }
        bool SaveWorldState() {
            autosave = anchor;
            return true;
        }
        bool SaveWorld() {
            exit = anchor;
            return true;
        }
        glm::vec3 anchor{}, autosave{}, exit{};
    } saves;
    unsigned captures = 0;
    const auto update = [&] {
        ++captures;
        saves.anchor = host.SavedSpawnAnchor();
    };
    client::Input::GamepadFrame pad;
    pad.connected = true;
    pad.move_y = 1.0f;
    host.ApplyGamepadFrame(pad, 1.0 / 30.0);
    const auto walking = Dispatch(1);
    EXPECT_EQ(walking.pace, 65535u);
    EXPECT_FALSE(client::SaveSessionWhenDue(&saves, false, update));
    EXPECT_EQ(captures, 0u);
    EXPECT_TRUE(client::SaveSessionWhenDue(&saves, true, update));
    EXPECT_EQ(saves.autosave, client::Player::SavedSpawnAnchorForFeet(host.GetPosition()));
    permitted = true;
    ASSERT_TRUE(host.ToggleNoclip());
    host.ApplyGamepadFrame(pad, 0.1);
    host.UpdateNoclip(0.1f);
    EXPECT_EQ(host.GetPosition(), camera->Position);
    EXPECT_NE(host.GetPosition(), saves.autosave);
    EXPECT_EQ(Dispatch(2).pace, 0u);
    unsigned saved = 0;
    client::SaveSessionOnExit(&saves, true, update, [&] { ++saved; });
    EXPECT_EQ(captures, 2u);
    EXPECT_EQ(saved, 1u);
    EXPECT_EQ(saves.exit, camera->Position);
    bindings.localBody = nullptr;
    auto state = Player();
    ++state.control_epoch;
    state.position_mm = {4000, 2000, 1000};
    client::LocalBodyHost next(*camera, state);
    bindings.localBody = &next;
    RefreshInputOwnership(window);
    EXPECT_EQ(next.GetPosition(), glm::vec3(4, 2, 1));
    EXPECT_EQ(next.SavedSpawnAnchor(), client::Player::SavedSpawnAnchorForFeet({4, 2, 1}));
    Tap(next.key(InputAction::Jump));
    EXPECT_TRUE(next.Dispatch(1, [&](const auto& intent) {
        return intent.control_epoch == state.control_epoch && intent.edges.size() == 1;
    }));
    EXPECT_TRUE(Dispatch(3).edges.empty());
    bindings.localBody = nullptr;
    entt::registry registry;
    const auto actor = registry.create();
    EXPECT_FALSE(client::HasCreatureBody(registry, actor));
    registry.emplace<luminumbra::ai::BodyWishSource>(actor, state.key);
    EXPECT_TRUE(client::HasCreatureBody(registry, actor)) << "duplicate attachment";
    registry.remove<luminumbra::ai::BodyWishSource>(actor);
    registry.emplace<Luminumbra::Components::CreaturePhysicsComponent>(actor, 0u);
    EXPECT_TRUE(client::HasCreatureBody(registry, actor)) << "duplicate attachment";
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
    pad.pressed.set(static_cast<std::size_t>(InputAction::ToggleCodex));
    pad.held = pad.pressed;
    local.ApplyGamepadFrame(pad, 0.1);
    EXPECT_TRUE(local.Commands().TakeHud().codex);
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
