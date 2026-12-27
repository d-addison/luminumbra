// The local player on the real session: one body in the roster, commands sealed inside the
// tick, and a camera and sounds that only read the committed states.
//
// Red: the player moves outside the session tick, leaves a second writer or a stale hook
// behind, steps in a scenario, or a sound consumer changes a tick. Green: the same input
// gives the same world with and without a listener.

#include "../authoring/GeneratedBodyRigs.h"
#include "../support/GameSessionTestWorld.h"
#include "../support/UniqueTempPath.h"
#include "app/ActiveSession.h"
#include "app/BodyShot.h"
#include "app/HandsPresentation.h"
#include "app/KitGroundDraws.h"
#include "app/LocalBodySession.h"
#include "app/PlayerStandIns.h"
#include "game/BipedRoster.h"
#include "game/CharacterModels.h"
#include "game/OwnBody.h"
#include "game/PlayerRace.h"
#include "luminumbra_common/animation/RigCompanion.h"
#include "luminumbra_common/animation/SkinnedMeshFormat.h"
#include "luminumbra_common/body/BodyContinuation.h"
#include "luminumbra_common/body/BodyHands.h"
#include "luminumbra_common/body/MeleeClock.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/core/FilesystemPath.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "luminumbra_common/game/ThrownItems.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "player/BodyView.h"
#include "player/FreeCamera.h"
#include "player/SaveAnchor.h"
#include "rendering/Camera.h"
#include "rendering/Mesh.h"
#include "rendering/RenderPipeline.h"
#include <utility>

#include <GLFW/glfw3.h>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <numbers>
#include <optional>
#include <string>
#include <vector>

namespace {
namespace body = luminumbra::body;
namespace client = Luminumbra::Client;
using client::InputAction;
using client::App::LocalBodySession;
using Luminumbra::Rendering::Camera;

constexpr body::BodyKey kPlayer{body::BodyKind::Avatar, 1, 1};

// Items need a world with regions, which every normal world has.
struct Regions {
    bool enabled = false;
    std::filesystem::path load{}; // a saved state to continue
};

class PlayedWorld {
public:
    explicit PlayedWorld(
        LocalBodySession::Mode mode = LocalBodySession::Mode::Live,
        float height = 0.5f,
        const Regions& regions = {},
        const luminumbra::game::RaceBody& race = luminumbra::game::DefaultRaceBody()) {
        jobs_.startup(1);
        session_ = std::make_unique<Luminumbra::world::GameSession>();
        session_->SetRootPath(root_.root_string());
        session_->SetJobSystem(&jobs_);
        if (regions.enabled)
            session_->SetActiveRegionsEnabled(true);
        std::string error;
        EXPECT_TRUE(session_->RegisterPlayModules(error)) << error;
        // A world with regions is saved into its own folder, which a transient one lacks.
        EXPECT_TRUE(regions.enabled
                        ? session_->CreateWorld("Local body", "1337", "default")
                        : session_->CreateTransientWorld("Local body", "1337", "default"));
        if (!regions.load.empty()) {
            EXPECT_TRUE(session_->LoadWorldStateFrom(regions.load));
        }
        const auto spawn = session_->GetMetadata().spawnPoint;
        EXPECT_TRUE(session_->GetWorldSystem()->EnsureSurfaceReadyNear(
            spawn, session_->GetPhysicsSystem(), 1, 1));
        const glm::vec3 ground(
            spawn.x, session_->GetWorldSystem()->GetTerrainHeightAt(spawn.x, spawn.z), spawn.z);
        camera_ = std::make_unique<Camera>(
            client::Player::SavedSpawnAnchorForFeet(ground + glm::vec3(0, height, 0)));
        player_ = LocalBodySession::Create(*session_, *camera_, std::nullopt, mode, error, race);
        EXPECT_NE(player_, nullptr) << error;
        if (player_) {
            player_->Host().ApplyKeyBindings(config_);
            player_->Host().OnGate({.gameplay_allowed = true, .revision = 1});
        }
    }
    PlayedWorld(const PlayedWorld&) = delete;
    PlayedWorld& operator=(const PlayedWorld&) = delete;
    ~PlayedWorld() {
        player_.reset();
        session_.reset();
    }

    void Tick(int count = 1) {
        for (int i = 0; i < count; ++i) {
            ASSERT_TRUE(
                session_->PrepareSimulationCollisions(std::numeric_limits<std::uint64_t>::max()));
            ASSERT_EQ(session_->TickSimulation(session_->GetSimulationClock().fixed_dt()), 1u);
        }
    }
    void Key(InputAction action, bool down) {
        player_->Host().ProcessKeyInput(player_->Host().key(action),
                                        down ? GLFW_PRESS : GLFW_RELEASE);
    }
    Luminumbra::world::GameSession& session() {
        return *session_;
    }
    std::unique_ptr<LocalBodySession>& player() {
        return player_;
    }
    // Turns the view up or down until it meets a point ahead.
    void LookAt(const Luminumbra::Vec3& point) {
        for (int i = 0; i < 40; ++i) {
            player_->Present(1.0f / 60.0f);
            const auto to = point - camera_->Position;
            const float wanted = std::atan2(to.y, std::hypot(to.x, to.z));
            const float now = std::asin(std::clamp(camera_->Front.y, -1.0f, 1.0f));
            const float degrees = (wanted - now) * 180.0f / std::numbers::pi_v<float>;
            if (std::abs(degrees) < 0.2f)
                return;
            player_->Host().OnLook(0.0, std::clamp(degrees * 5.0f, -100.0f, 100.0f));
            Tick(2);
        }
        ADD_FAILURE() << "the view did not reach the point";
    }
    // Takes an item off the ground as a player does: look at it, press Grab, look ahead again.
    void PickUp(std::uint64_t id) {
        const auto* item = session_->GetGroundObjects().find(id);
        ASSERT_NE(item, nullptr);
        LookAt(Luminumbra::Vec3(static_cast<float>(item->x_mm),
                                static_cast<float>(item->y_mm),
                                static_cast<float>(item->z_mm)) /
               1000.0f);
        Key(InputAction::Grab, true);
        Tick(3);
        Key(InputAction::Grab, false);
        Tick(3);
        player_->Present(1.0f / 60.0f);
        auto ahead = camera_->Position + camera_->Front;
        ahead.y = camera_->Position.y;
        LookAt(ahead);
    }

    Camera& camera() {
        return *camera_;
    }
    std::filesystem::path root() const {
        return root_.path();
    }
    const body::BodyState& state() {
        return session_->BodyRoster().Find(kPlayer)->ledger.state();
    }

private:
    Luminumbra::TestSupport::HeadlessRoot root_;
    Luminumbra::JobSystem jobs_;
    luminumbra::core::SystemConfig config_;
    std::unique_ptr<Luminumbra::world::GameSession> session_;
    std::unique_ptr<Camera> camera_;
    std::unique_ptr<LocalBodySession> player_;
};

TEST(BodyHostCutover, Production) {
    PlayedWorld world;
    ASSERT_NE(world.player(), nullptr);
    ASSERT_EQ(world.session().BodyRoster().size(), 1u);
    world.Tick(60);
    ASSERT_EQ(world.session().BodyTrace().biped_waits, 0u);
    ASSERT_TRUE(world.player()->Grounded());
    EXPECT_TRUE(world.player()->Walking());

    const auto start = world.state().position_mm;
    world.Key(InputAction::MoveForward, true);
    // Input waits for the tick. Nothing moves between ticks.
    EXPECT_EQ(world.state().position_mm, start);
    world.Tick(30);
    world.Key(InputAction::MoveForward, false);
    const auto& moved = world.state().position_mm;
    const auto dx = moved[0] - start[0];
    const auto dz = moved[2] - start[2];
    // One second of the Balanced walk, less its ramp.
    EXPECT_GT(dx * dx + dz * dz, 2000LL * 2000LL);
    EXPECT_LT(dx * dx + dz * dz, 3700LL * 3700LL);

    world.Tick(30);
    world.player()->Present(1.0f / 60.0f);
    const auto feet = world.player()->Host().GetPosition();
    EXPECT_NEAR(world.camera().Position.y - feet.y, 1.7f, 0.05f);
    EXPECT_NEAR(world.camera().Position.x, feet.x, 0.15f);
    EXPECT_NEAR(world.camera().Position.z, feet.z, 0.15f);
    EXPECT_EQ(world.player()->Host().SavedSpawnAnchor(),
              client::Player::SavedSpawnAnchorForFeet(feet));

    world.player().reset();
    EXPECT_TRUE(world.session().BodyRoster().empty());
    world.Tick();
}

// Each race has its own view height. Where the player is saved does not depend on it.
TEST(BodyHostCutover, EachRaceHasItsOwnViewHeight) {
    luminumbra::game::RaceBody lowhead;
    lowhead.id = "lowhead";
    lowhead.eye_height_mm = 1500;
    lowhead.view_forward_mm = 100;
    PlayedWorld world(LocalBodySession::Mode::Live, 0.5f, {}, lowhead);
    ASSERT_NE(world.player(), nullptr);
    world.Tick(60);
    world.player()->Present(1.0f / 60.0f);
    const auto feet = world.player()->Host().GetPosition();
    EXPECT_NEAR(world.camera().Position.y - feet.y, 1.5f, 0.05f);
    // The saved anchor is a coordinate convention, so the other races meet it unchanged.
    EXPECT_EQ(world.player()->Host().SavedSpawnAnchor(),
              client::Player::SavedSpawnAnchorForFeet(feet));
    EXPECT_FLOAT_EQ(client::Player::SavedSpawnAnchorForFeet(feet).y - feet.y, 1.8f * 0.95f);
}

// The eye sinks to the race's own height for a stance and comes forward when the view tips down,
// clear of the chest. Without a race entry the eye does neither beyond what it always did.
TEST(BodyHostCutover, TheEyeFollowsTheRaceStanceAndComesForwardLookingDown) {
    luminumbra::game::RaceBody lowhead;
    lowhead.id = "lowhead";
    lowhead.eye_height_mm = 1500;
    lowhead.view_forward_mm = 100;
    lowhead.stance_eye_mm = {1500, 958, 337};
    lowhead.stance_forward_mm = {100, 533, 346};
    lowhead.view_forward_by_pitch = {{0, 100}, {-45, 120}, {-90, 370}};
    const auto reach = [](PlayedWorld& world) {
        // The camera goes out slowly (ForwardHold), so give it half a second to arrive.
        for (int frame = 0; frame < 30; ++frame)
            world.player()->Present(1.0f / 60.0f);
        const auto feet = world.player()->Host().GetPosition();
        return glm::length(
            glm::vec2(world.camera().Position.x - feet.x, world.camera().Position.z - feet.z));
    };
    for (const bool own : {true, false}) {
        PlayedWorld world(LocalBodySession::Mode::Live,
                          0.5f,
                          {},
                          own ? lowhead : luminumbra::game::DefaultRaceBody());
        ASSERT_NE(world.player(), nullptr);
        world.Tick(60);
        EXPECT_NEAR(reach(world), own ? 0.100f : 0.090f, 0.02f);
        // One look turns the view 30 degrees at most, and the mouse moving up looks up.
        for (int turn = 0; turn < 4; ++turn) {
            world.player()->Host().OnLook(0.0, -100000.0);
            world.Tick(10);
        }
        ASSERT_LT(world.state().pitch, -80 * 256) << "the mouse did not tip the view down";
        EXPECT_NEAR(reach(world), own ? 0.364f : 0.090f, 0.03f) << (own ? "race" : "default");
        for (int turn = 0; turn < 6; ++turn) {
            world.player()->Host().OnLook(0.0, 100000.0);
            world.Tick(10);
        }
        ASSERT_GT(world.state().pitch, 0);
        world.Key(InputAction::Crouch, true);
        world.Key(InputAction::Crouch, false);
        world.Tick(30);
        world.player()->Present(1.0f);
        const auto feet = world.player()->Host().GetPosition();
        EXPECT_NEAR(world.camera().Position.y - feet.y, own ? 0.958f : 1.100f, 0.05f)
            << (own ? "race" : "default");
        EXPECT_NEAR(reach(world), own ? 0.533f : 0.090f, 0.03f) << (own ? "race" : "default");
    }
}

// The committed body drives the clip of the own model, and the view it is drawn from is kept.
TEST(OwnBodyTest, TheCommittedBodyDrivesTheClipAndTheViewIsKept) {
    PlayedWorld world;
    ASSERT_NE(world.player(), nullptr);
    EXPECT_EQ(world.player()->View(), nullptr) << "nothing was presented yet";
    world.Tick(60);
    world.player()->Present(1.0f / 60.0f);
    ASSERT_NE(world.player()->View(), nullptr);
    const auto feet = world.player()->Host().GetPosition();
    EXPECT_NEAR(world.player()->View()->model[3].x, feet.x, 0.15f);
    EXPECT_NEAR(world.player()->View()->model[3].y, feet.y, 0.15f);
    EXPECT_NEAR(world.player()->View()->model[3].z, feet.z, 0.15f);

    const auto& profile = world.player()->Profile();
    auto still = client::OwnBody::MotionOf(world.state(), profile);
    EXPECT_LT(still.speed, 0.2f);
    EXPECT_FALSE(still.crouched);
    EXPECT_FALSE(still.lying);
    EXPECT_FALSE(still.holding);
    EXPECT_FALSE(still.wall_ahead);
    EXPECT_TRUE(client::OwnBody::MotionOf(world.state(), profile, true).wall_ahead);

    world.Key(InputAction::MoveForward, true);
    world.Tick(40);
    const auto walking = client::OwnBody::MotionOf(world.state(), profile);
    EXPECT_GT(walking.speed, 1.0f);
    EXPECT_LT(walking.speed, 4.0f);

    auto state = world.state();
    state.velocity_mm_s = {3000, 900, 4000};
    state.posture = 1;
    state.pitch = 45 * 256;
    const auto crouched = client::OwnBody::MotionOf(state, profile);
    EXPECT_NEAR(crouched.speed, 5.0f, 1e-3f) << "the ground speed, the climb left out";
    EXPECT_TRUE(crouched.crouched);
    EXPECT_FALSE(crouched.lying);
    EXPECT_NEAR(crouched.pitch, 0.7853982f, 1e-4f);
    state.posture = 2;
    EXPECT_TRUE(client::OwnBody::MotionOf(state, profile).lying);
    state.posture = 0;
    state.medium = 1;
    EXPECT_TRUE(client::OwnBody::MotionOf(state, profile).lying) << "a swimmer lies on the water";
}

// The whole way from the keys to the ground and back, in a world of one's own.
TEST(LocalBodyHands, TheGrabKeyTakesTheItemInSightAndTheSaveKeepsItInTheHand) {
    PlayedWorld world(LocalBodySession::Mode::Live, 0.5f, {.enabled = true});
    ASSERT_NE(world.player(), nullptr);
    world.Tick(30);
    world.player()->Present(1.0f / 60.0f);
    const auto at = world.camera().Position + world.camera().Front * 1.0f;
    const auto id = world.session().SpawnGroundObject(7, at, 0, 0);
    ASSERT_NE(id, 0u);
    const auto press = [](PlayedWorld& in, InputAction action) {
        in.Key(action, true);
        in.Tick(3);
        in.Key(action, false);
        in.Tick(3);
    };
    world.Tick();
    ASSERT_NO_FATAL_FAILURE(world.PickUp(id));
    ASSERT_EQ(world.session().BodyCustody().size(), 1u);
    EXPECT_EQ(world.session().GetGroundObjects().find(id), nullptr);
    EXPECT_TRUE(world.player()->Host().HoldsItem());

    const auto save = world.root() / "held-item";
    ASSERT_TRUE(world.session().SaveWorldStateTo(save));
    EXPECT_EQ(world.session().BodyCustody().size(), 1u) << "saving takes nothing away";
    {
        PlayedWorld again(LocalBodySession::Mode::Live, 0.5f, {.enabled = true, .load = save});
        ASSERT_NE(again.player(), nullptr);
        again.Tick(3);
        ASSERT_EQ(again.session().BodyCustody().size(), 1u);
        EXPECT_EQ(again.session().GetGroundObjects().find(id), nullptr);
        EXPECT_TRUE(again.player()->Host().HoldsItem());
        press(again, InputAction::Grab);
        EXPECT_TRUE(again.session().BodyCustody().empty());
        EXPECT_NE(again.session().GetGroundObjects().find(id), nullptr);
    }

    press(world, InputAction::Grab);
    EXPECT_TRUE(world.session().BodyCustody().empty());
    EXPECT_NE(world.session().GetGroundObjects().find(id), nullptr);
}

// Red: the item in the hand is drawn nowhere, or not after a load. Green: it floats before the
// own eye with the type that names its model, and at the body when the camera is elsewhere.
TEST(LocalBodyHands, TheHeldItemIsShownBeforeTheEyeAlsoAfterALoad) {
    const auto shown = [](PlayedWorld& in) {
        in.player()->Present(1.0f / 60.0f);
        client::App::HandsPresentation hands;
        const client::App::KitGroundDraws parts;
        EXPECT_TRUE(hands.Update(in.session(), in.player()->Profile(), parts).empty())
            << "what was in the hand before is not a new sound";
        const auto own = hands.Held(in.session(), kPlayer, in.camera());
        const auto body = hands.Held(in.session(), std::nullopt, in.camera());
        EXPECT_EQ(own.size(), 1u);
        EXPECT_EQ(body.size(), 1u);
        if (own.size() != 1 || body.size() != 1)
            return;
        EXPECT_EQ(own[0].type, 7u);
        EXPECT_EQ(body[0].id, own[0].id);
        EXPECT_EQ(body[0].type, 7u);
        const auto away = own[0].position - glm::dvec3(in.camera().Position);
        EXPECT_GT(glm::dot(away, glm::dvec3(in.camera().Front)), 0.3) << "nearer than the lens";
        EXPECT_GT(glm::dot(away, glm::dvec3(in.camera().Right)), 0.0) << "in the right hand";
        EXPECT_LT(glm::length(away), 1.0);
        const auto& pose = in.session().BodyCustody().front().object.pose.position_mm;
        const auto carried = glm::dvec3(pose[0], pose[1], pose[2]) / 1000.0;
        EXPECT_LT(glm::distance(body[0].position, carried), 1e-6);
        const auto feet = glm::dvec3(in.state().position_mm[0],
                                     in.state().position_mm[1],
                                     in.state().position_mm[2]) /
                          1000.0;
        EXPECT_LT(glm::distance(body[0].position, feet), 2.5);
        // A body drawn with a model holds it in the hand socket and not before the lens, and
        // nobody else's item moves with it.
        const glm::dvec3 socket{1.0, 2.0, 3.0};
        const auto at_hand = hands.Held(in.session(), kPlayer, in.camera(), socket);
        const auto of_other = hands.Held(in.session(), std::nullopt, in.camera(), socket);
        ASSERT_EQ(at_hand.size(), 1u);
        ASSERT_EQ(of_other.size(), 1u);
        EXPECT_EQ(at_hand[0].position, socket);
        EXPECT_EQ(of_other[0].position, body[0].position);
        EXPECT_EQ(at_hand[0].yaw, own[0].yaw) << "it keeps its way of facing";
    };

    PlayedWorld world(LocalBodySession::Mode::Live, 0.5f, {.enabled = true});
    ASSERT_NE(world.player(), nullptr);
    world.Tick(30);
    world.player()->Present(1.0f / 60.0f);
    const auto at = world.camera().Position + world.camera().Front * 1.0f;
    const auto id = world.session().SpawnGroundObject(7, at, 0, 0);
    ASSERT_NE(id, 0u);
    world.Tick();
    EXPECT_TRUE(
        client::App::HandsPresentation{}.Held(world.session(), kPlayer, world.camera()).empty());
    ASSERT_NO_FATAL_FAILURE(world.PickUp(id));
    ASSERT_EQ(world.session().BodyCustody().size(), 1u);
    shown(world);

    const auto save = world.root() / "shown-item";
    ASSERT_TRUE(world.session().SaveWorldStateTo(save));
    PlayedWorld again(LocalBodySession::Mode::Live, 0.5f, {.enabled = true, .load = save});
    ASSERT_NE(again.player(), nullptr);
    again.Tick(3);
    ASSERT_EQ(again.session().BodyCustody().size(), 1u);
    shown(again);
}

// Red: a throw jumps to its landing place, is drawn nowhere on the way, or sounds twice.
TEST(LocalBodyHands, AThrownItemIsSeenInTheAirAndSoundsOnceAtEachEnd) {
    PlayedWorld world;
    ASSERT_NE(world.player(), nullptr);
    world.Tick(30);
    world.player()->Present(1.0f / 60.0f);
    const auto id = world.session().SpawnGroundObject(
        7, world.camera().Position + world.camera().Front * 1.0f, 0, 0);
    world.Tick();
    ASSERT_NO_FATAL_FAILURE(world.PickUp(id));
    ASSERT_EQ(world.session().BodyCustody().size(), 1u);

    client::App::HandsPresentation hands;
    const client::App::KitGroundDraws parts;
    (void)hands.Update(world.session(), world.player()->Profile(), parts);
    int throws = 0, landings = 0, shown = 0, flying = 0;
    const auto frames = [&](int count) {
        for (int i = 0; i < count; ++i) {
            world.Tick();
            for (int frame = 0; frame < 2; ++frame)
                for (const auto& sound : hands.Update(
                         world.session(), world.player()->Profile(), parts, 1.0f / 60.0f)) {
                    throws += sound.event == "item_throw" ? 1 : 0;
                    landings += sound.event == "item_put_down" ? 1 : 0;
                }
            const auto* thrown = world.session().Thrown();
            ASSERT_NE(thrown, nullptr);
            if (!thrown->Flies(id))
                continue;
            ++flying;
            for (const auto& part : hands.Held(world.session(), kPlayer, world.camera()))
                shown += part.id == id ? 1 : 0;
        }
    };
    world.Key(InputAction::Throw, true);
    ASSERT_NO_FATAL_FAILURE(frames(12));
    world.Key(InputAction::Throw, false);
    ASSERT_NO_FATAL_FAILURE(frames(300));
    EXPECT_GT(flying, 3);
    EXPECT_EQ(shown, flying);
    EXPECT_EQ(throws, 1);
    EXPECT_EQ(landings, 1);
    EXPECT_NE(world.session().GetGroundObjects().find(id), nullptr);
}

TEST(LocalBodyHands, AThrownItemLandsInItsMaterial) {
    PlayedWorld world;
    ASSERT_NE(world.player(), nullptr);
    world.Tick(30);
    world.player()->Present(1.0f / 60.0f);
    const auto at = world.camera().Position + world.camera().Front * 1.0f;
    const auto id = world.session().SpawnGroundObject(7, at, 0, 0);
    client::App::KitGroundDraws parts;
    client::App::KitPlacement cup;
    cup.position = at;
    cup.material = "tin";
    parts.TrackFound(id, cup);
    world.Tick();
    ASSERT_NO_FATAL_FAILURE(world.PickUp(id));
    ASSERT_EQ(world.session().BodyCustody().size(), 1u);

    client::App::HandsPresentation hands;
    (void)hands.Update(world.session(), world.player()->Profile(), parts);
    int landings = 0, others = 0;
    const auto listen = [&](int ticks) {
        for (int i = 0; i < ticks; ++i) {
            world.Tick();
            for (const auto& sound :
                 hands.Update(world.session(), world.player()->Profile(), parts, 1.0f / 60.0f)) {
                landings += sound.material == "tin" ? 1 : 0;
                others += sound.event == "item_put_down" ? 1 : 0;
            }
        }
    };
    world.Key(InputAction::Throw, true);
    listen(12);
    world.Key(InputAction::Throw, false);
    listen(300);
    EXPECT_NE(world.session().GetGroundObjects().find(id), nullptr);
    EXPECT_EQ(landings, 1);
    EXPECT_EQ(others, 0) << "not a second sound for the same landing";
}

TEST(LocalBodyHands, OneSwingSoundsOnce) {
    PlayedWorld world;
    ASSERT_NE(world.player(), nullptr);
    world.Tick(30);
    client::App::HandsPresentation hands;
    const client::App::KitGroundDraws parts;
    int swings = 0;
    const auto frames = [&](int count) {
        for (int i = 0; i < count; ++i) {
            world.Tick();
            // Two frames for each tick, as on a fast screen.
            for (int frame = 0; frame < 2; ++frame)
                for (const auto& sound :
                     hands.Update(world.session(), world.player()->Profile(), parts))
                    swings += sound.event.starts_with("melee_swing") ? 1 : 0;
        }
    };
    frames(3);
    EXPECT_EQ(swings, 0);
    world.Key(InputAction::Melee, true);
    frames(3);
    world.Key(InputAction::Melee, false);
    frames(60);
    EXPECT_EQ(swings, 1);
}

TEST(LocalBodyHands, TheMeleeAndGuardKeysMoveTheArms) {
    PlayedWorld world;
    ASSERT_NE(world.player(), nullptr);
    world.Tick(30);
    const auto melee = [&] {
        body::MeleeState state;
        EXPECT_TRUE(body::ReadMelee(world.player()->Profile(), world.state(), state));
        return state;
    };
    world.Key(InputAction::Melee, true);
    world.Tick(3);
    world.Key(InputAction::Melee, false);
    EXPECT_NE(melee().phase, body::MeleePhase::Ready);
    world.Tick(60);
    EXPECT_EQ(melee().phase, body::MeleePhase::Ready);
    world.Key(InputAction::Guard, true);
    world.Tick(5);
    EXPECT_NE(melee().guard, 0u);
    world.Key(InputAction::Guard, false);
    world.Tick(15);
    EXPECT_EQ(melee().guard, 0u);
}

// Stands for a host: the body moves in the session, the commands only get written down.
class WatchedBody final : public client::App::RemoteBody {
public:
    explicit WatchedBody(Luminumbra::world::GameSession& session)
        : session_(session) {}
    const body::BodyEntry* Body() const override {
        return session_.BodyRoster().Find(kPlayer);
    }
    bool Active() const override {
        return active;
    }
    void Act(const body::PollInput& poll) override {
        polls.push_back(poll);
        next += static_cast<std::uint32_t>(poll.edges.size());
        waiting.yaw += poll.look_yaw;
        waiting.pitch += poll.look_pitch;
    }
    std::uint32_t NextEdge() const override {
        return next;
    }
    Look Unapplied() const override {
        return waiting;
    }

    const body::BodyState* Predicted() const override {
        return predicted ? &*predicted : nullptr;
    }

    bool active = true;
    std::optional<body::BodyState> predicted;
    std::uint32_t next = 41;
    Look waiting;
    std::vector<body::PollInput> polls;

private:
    Luminumbra::world::GameSession& session_;
};

// Red: a joined player writes to the host's world, loses input, or turns only when the host
// answers. Green: the view follows the body and the input leaves once per tick.
TEST(BodyHostCutover, RemoteBody) {
    PlayedWorld world;
    ASSERT_NE(world.player(), nullptr);
    world.Tick(30);
    WatchedBody remote(world.session());
    Camera camera(glm::vec3(0.0f));
    std::string error;
    auto guest = LocalBodySession::CreateRemote(world.session(), camera, remote, error);
    ASSERT_NE(guest, nullptr) << error;
    luminumbra::core::SystemConfig config;
    guest->Host().ApplyKeyBindings(config);
    guest->Host().OnGate({.gameplay_allowed = true, .revision = 1});

    // Nothing leaves without a new tick.
    guest->Host().ProcessKeyInput(guest->Host().key(InputAction::MoveForward), GLFW_PRESS);
    guest->Host().ProcessKeyInput(guest->Host().key(InputAction::Jump), GLFW_PRESS);
    guest->Host().OnLook(40.0, 0.0);
    ASSERT_TRUE(guest->Follow());
    EXPECT_TRUE(remote.polls.empty());
    guest->Present(0.0f);
    const float turned = camera.Yaw;

    world.Tick(2); // Two ticks in one frame still make one command.
    ASSERT_TRUE(guest->Follow());
    ASSERT_GE(remote.polls.size(), 2u);
    EXPECT_NE(remote.polls.front().axes, decltype(body::PollInput::axes){});
    EXPECT_NE(remote.polls.front().look_yaw, 0);
    EXPECT_EQ(remote.polls.back().look_yaw, 0);
    EXPECT_EQ(remote.polls.back().edges.size(), 1u);
    EXPECT_EQ(guest->State().position_mm, world.state().position_mm);
    // The command took the look out of the capture. The view must not jump back.
    guest->Present(0.0f);
    EXPECT_NEAR(camera.Yaw, turned, 0.02f);

    // No command while the host does not listen.
    remote.active = false;
    const auto sent = remote.polls.size();
    world.Tick();
    ASSERT_TRUE(guest->Follow());
    EXPECT_EQ(remote.polls.size(), sent);

    // Flying would leave the body behind.
    EXPECT_FALSE(guest->Host().ToggleNoclip());
    guest.reset();
    EXPECT_EQ(world.session().BodyRoster().size(), 1u);
    world.Tick(3);
    EXPECT_EQ(world.session().BodyTrace().biped_waits, 0u);

    guest = LocalBodySession::CreateRemote(world.session(), camera, remote, error);
    ASSERT_NE(guest, nullptr) << error;
    world.player().reset();
    EXPECT_FALSE(guest->Follow());
    EXPECT_EQ(LocalBodySession::CreateRemote(world.session(), camera, remote, error), nullptr);
}

// Red: a joined player waits a round trip before the view moves, or a prediction changes the
// commands. Green: the view shows the predicted body and still counts from the confirmed one.
TEST(BodyHostCutover, RemoteBodyShowsItsPrediction) {
    PlayedWorld world;
    ASSERT_NE(world.player(), nullptr);
    world.Tick(30);
    WatchedBody remote(world.session());
    Camera camera(glm::vec3(0.0f));
    std::string error;
    auto guest = LocalBodySession::CreateRemote(world.session(), camera, remote, error);
    ASSERT_NE(guest, nullptr) << error;
    guest->Host().OnGate({.gameplay_allowed = true, .revision = 1});

    world.Tick();
    remote.predicted = world.state();
    remote.predicted->position_mm[0] += 300;
    remote.predicted->ledger.last_command_sequence += 4;
    ASSERT_TRUE(guest->Follow());
    EXPECT_EQ(guest->State().position_mm[0], world.state().position_mm[0] + 300);
    EXPECT_FALSE(remote.polls.empty()) << "a command leaves for every tick";
    const auto sent = remote.polls.size();
    guest->Present(0.0f);
    const float before = camera.Position.x;
    guest->Present(1.0f / 60.0f);
    guest->Present(1.0f / 60.0f);
    EXPECT_NEAR(camera.Position.x - before, 0.3f, 0.05f) << "over one tick, not at once";

    // Without a prediction the view goes back to the body itself.
    remote.predicted.reset();
    world.Tick();
    ASSERT_TRUE(guest->Follow());
    EXPECT_EQ(guest->State().position_mm, world.state().position_mm);
    EXPECT_GT(remote.polls.size(), sent);
}

// The spawn reads the live ground. An anchor a little inside it is lifted, open
// air is legal.
TEST(BodyHostCutover, SpawnPlace) {
    for (const float height : {-0.4f, 0.0f, 40.0f}) {
        SCOPED_TRACE(height);
        PlayedWorld world(LocalBodySession::Mode::Live, height);
        ASSERT_NE(world.player(), nullptr);
        const auto& feet = world.state().position_mm;
        const float ground = world.session().GetWorldSystem()->GetTerrainHeightAt(
            static_cast<float>(feet[0]) / 1000.0f, static_cast<float>(feet[2]) / 1000.0f);
        const float above = static_cast<float>(feet[1]) / 1000.0f - ground;
        if (height > 1.0f) {
            EXPECT_NEAR(above, height, 0.1f);
        } else {
            EXPECT_TRUE(above > -0.1f && above < 1.5f) << above;
        }
        world.Tick(3);
        EXPECT_EQ(world.session().BodyTrace().biped_waits, 0u);
        if (height > 1.0f) {
            EXPECT_FALSE(world.player()->Grounded());
        }
    }
}

TEST(BodyHostCutover, SpawnRefusal) {
    PlayedWorld world;
    ASSERT_NE(world.player(), nullptr);
    std::string error;
    auto policy = luminumbra::game::CompileBalancedBiped(error);
    ASSERT_NE(policy, nullptr) << error;
    body::ContinuationPlan plan;
    plan.player = {body::BodyKind::Avatar, 2, 1};
    plan.profile = policy->profile;
    plan.standing = policy->stances.sets[0];
    plan.motion = policy->motion;
    plan.policy_epoch = plan.join_epoch.emplace(1);
    plan.item_digest = body::Sha256Hex("none");
    plan.module_digest = body::Sha256Hex("biped/1");
    const auto eye = world.camera().Position;
    body::RestoredBodies out;
    EXPECT_TRUE(world.session().AdmitBodySpawn(plan, eye, out, error)) << error;
    // A caller without live geometry still fails closed.
    body::RestoredBodies none;
    EXPECT_FALSE(body::AdmitSpawn(plan, eye, 0, none, error));
    EXPECT_EQ(error, "Incomplete body clearance geometry.");
    const glm::vec3 nowhere(std::numeric_limits<float>::quiet_NaN(), eye.y, eye.z);
    EXPECT_FALSE(world.session().AdmitBodySpawn(plan, nowhere, none, error));
    EXPECT_FALSE(error.empty());
}

TEST(BodyHostCutover, Callers) {
    PlayedWorld world;
    ASSERT_NE(world.player(), nullptr);
    world.Tick(60);
    auto& host = world.player()->Host();

    // Crouch lowers the eye and nothing else.
    world.player()->Present(1.0f);
    const float standing = world.camera().Position.y;
    world.Key(InputAction::Crouch, true);
    world.Key(InputAction::Crouch, false);
    world.Tick(15);
    world.player()->Present(1.0f);
    EXPECT_LT(world.camera().Position.y, standing - 0.3f);
    world.Key(InputAction::Crouch, true);
    world.Key(InputAction::Crouch, false);
    world.Tick(15);

    // The free camera keeps its own view across a player update, then gives the aim back.
    client::FreeCamera view;
    world.player()->Present(1.0f / 60.0f);
    const float aimed = world.camera().Yaw;
    view.Enter(world.camera());
    view.Look(world.camera(), 100.0f, 0.0f);
    view.Apply(world.camera());
    const float flown_yaw = world.camera().Yaw;
    ASSERT_GT(std::abs(flown_yaw - aimed), 1.0f);
    view.ShowPlayer(world.camera());
    world.player()->Present(1.0f / 60.0f);
    EXPECT_NEAR(world.camera().Yaw, aimed, 1e-3f);
    view.Apply(world.camera());
    EXPECT_FLOAT_EQ(world.camera().Yaw, flown_yaw);
    view.Exit(world.camera());
    EXPECT_NEAR(world.camera().Yaw, aimed, 1e-3f);

    // A detached camera leaves the body where it stands and keeps it stepping.
    ASSERT_TRUE(host.ToggleNoclip());
    EXPECT_FALSE(world.player()->Walking());
    const auto stood = world.state();
    world.camera().Position += glm::vec3(2.0f, 1.0f, 0.0f);
    const auto flown = world.camera().Position;
    world.Tick(5);
    world.player()->Present(1.0f / 60.0f);
    EXPECT_EQ(world.camera().Position, flown);
    EXPECT_EQ(world.state().tick, stood.tick + 5);
    EXPECT_EQ(world.state().position_mm[0], stood.position_mm[0]);

    // Landing puts the same body under the camera with its command cursor intact.
    ASSERT_TRUE(host.ToggleNoclip());
    EXPECT_TRUE(world.player()->Walking());
    ASSERT_EQ(world.session().BodyRoster().size(), 1u);
    EXPECT_NEAR(static_cast<double>(world.state().position_mm[0]) / 1000.0, flown.x, 0.002);
    const auto landed = world.state().tick;
    (void)world.player()->TakeSounds();
    world.Tick(40);
    EXPECT_EQ(world.state().tick, landed + 40);
    EXPECT_EQ(world.session().BodyTrace().biped_waits, 0u);
    EXPECT_TRUE(world.player()->Grounded());
}

// A scenario drives its own camera. Its player must not add a body to the measured world.
TEST(BodyHostCutover, ParkedPlayerStaysOutOfTheSimulation) {
    PlayedWorld parked(LocalBodySession::Mode::Parked);
    PlayedWorld bare(LocalBodySession::Mode::Parked);
    ASSERT_NE(parked.player(), nullptr);
    bare.player().reset();
    EXPECT_TRUE(parked.session().BodyRoster().empty());
    const auto camera = parked.camera().Position;
    parked.Tick(5);
    bare.Tick(5);
    parked.player()->Present(1.0f);
    EXPECT_EQ(parked.camera().Position, camera);
    EXPECT_EQ(Luminumbra::TestSupport::SessionWorldHash(parked.session()),
              Luminumbra::TestSupport::SessionWorldHash(bare.session()));
}

// Audio only reads. The listener takes every sound, the other player has no audio at all.
TEST(BodySounds, ListeningNeverChangesTheWorld) {
    PlayedWorld heard;
    PlayedWorld silent;
    ASSERT_NE(heard.player(), nullptr);
    ASSERT_NE(silent.player(), nullptr);
    std::vector<body::BodySoundEvent> played;
    for (int tick = 0; tick < 150; ++tick) {
        for (auto* world : {&heard, &silent}) {
            if (tick == 60)
                world->Key(InputAction::MoveForward, true);
            if (tick == 100 || tick == 101)
                world->Key(InputAction::Jump, tick == 100);
            if (tick == 120)
                world->Key(InputAction::MoveForward, false);
            world->Tick();
        }
        const auto sounds = heard.player()->TakeSounds();
        played.insert(played.end(), sounds.play.begin(), sounds.play.end());
        ASSERT_EQ(heard.state(), silent.state()) << "tick " << tick;
    }
    EXPECT_EQ(Luminumbra::TestSupport::SessionWorldHash(heard.session()),
              Luminumbra::TestSupport::SessionWorldHash(silent.session()));
    const auto count = [&](body::BodySoundKind kind) {
        return std::ranges::count_if(played, [&](const auto& e) { return e.id.kind == kind; });
    };
    EXPECT_GE(count(body::BodySoundKind::Footstep), 2);
    EXPECT_EQ(count(body::BodySoundKind::Jump), 1);
    EXPECT_GE(count(body::BodySoundKind::Land), 1);
    for (std::size_t i = 1; i < played.size(); ++i)
        for (std::size_t j = 0; j < i; ++j)
            EXPECT_FALSE(played[i].id == played[j].id);
}

// Red: rocks and bushes drawn in a visited world shift the ids of the entities that its next
// ticks create, or the client's own world is gone after the visit. Green: decoration has its
// own registry, and ending the visit shows the own world again.
TEST(ActiveSessionTest, AVisitDrawsWithoutTouchingTheVisitedWorld) {
    client::ActiveSession active;
    EXPECT_FALSE(active);
    active = std::make_unique<Luminumbra::world::GameSession>();
    auto* const own = active.own();
    ASSERT_NE(own, nullptr);
    EXPECT_EQ(active.get(), own);
    EXPECT_EQ(&active.scene(), &own->GetRegistry());

    Luminumbra::world::GameSession hosted;
    active.Visit(hosted);
    EXPECT_TRUE(active.visiting());
    EXPECT_EQ(active.get(), &hosted);
    EXPECT_EQ(active.own(), own);
    ASSERT_NE(&active.scene(), &hosted.GetRegistry());
    const auto before = hosted.GetRegistry().storage<entt::entity>().size();
    static_cast<void>(active.scene().create());
    EXPECT_EQ(hosted.GetRegistry().storage<entt::entity>().size(), before);

    active.EndVisit();
    EXPECT_FALSE(active.visiting());
    EXPECT_EQ(active.get(), own);
    EXPECT_EQ(&active.scene(), &own->GetRegistry());

    active.Visit(hosted);
    active.reset(); // The visit owns the hosted world, so only the own one ends here.
    EXPECT_FALSE(active);
}

namespace {

// A model that records how it was asked to move.
class RecordingFigure final : public client::App::PlayerFigure {
public:
    explicit RecordingFigure(std::string mesh, std::int32_t set, float scale)
        : m_mesh(std::move(mesh))
        , m_set(set)
        , m_scale(scale) {
        m_skeleton.joints.resize(2);
        m_skeleton.joints[1].parentIndex = 0;
    }
    const std::string& mesh() const override {
        return m_mesh;
    }
    std::int32_t textureSet() const override {
        return m_set;
    }
    const luminumbra::animation::Skeleton& skeleton() const override {
        return m_skeleton;
    }
    float scale() const override {
        return m_scale;
    }
    bool SupportsActions() const override {
        return true;
    }
    void Prepare(client::App::FigurePlay& play,
                 luminumbra::animation::Pose&) const override {
        ++preparations;
        play.actions = std::make_unique<client::App::ActionPlayback>();
    }
    void Pose(const client::App::FigureMotion& motion,
              float,
              client::App::FigurePlay& play,
              luminumbra::animation::Pose& out) const override {
        last = motion;
        ++play.clip;
        if (motion.action) {
            ++posedActions;
        }
        if (play.actions) {
            play.actions->output.count = 0;
            if (!motion.action) {
                play.cursor.currentId.Clear();
                play.cursor.ClearSchedule();
                play.cursor.skippedSequence = 0;
                play.cursor.skippedProgress = 0;
            } else {
                const auto sequence = motion.action->current.sequence;
                const bool skippedOutgoing = play.cursor.sequence != 0 &&
                                             play.cursor.skippedSequence == play.cursor.sequence;
                if (!sequence) {
                    if (!motion.action->historical && !skippedOutgoing &&
                        play.cursor.HasUndeliveredSchedule() &&
                        std::max(play.cursor.closing, motion.action->previousProgress) >= 0.5f) {
                        play.actions->output.count = 1u;
                        play.cursor.SuppressThrough(1.0f);
                        play.actions->output.frame = 0.5f;
                    }
                    play.cursor.currentId.Clear();
                    play.cursor.ClearSchedule();
                    play.cursor.skippedSequence = 0;
                    play.cursor.skippedProgress = 0;
                } else {
                    const bool same = sequence == play.cursor.sequence;
                    const bool skippedThis =
                        play.cursor.skippedSequence != 0 && play.cursor.skippedSequence == sequence;
                    const float skippedAt = play.cursor.skippedProgress;
                    if (!same) {
                        play.cursor.sequence = sequence;
                        play.cursor.furthest = 0;
                        play.cursor.ClearSchedule();
                    }
                    play.cursor.skippedSequence = 0;
                    play.cursor.skippedProgress = 0;
                    play.cursor.currentId.Assign(
                        motion.action->current.item, motion.action->current.action, sequence);
                    if (play.cursor.scheduleCount == 0) {
                        play.cursor.scheduleCount = 2;
                        play.cursor.schedule[0] = {
                            6, luminumbra::animation::ActionEvent::Sound, {}, 0.1f, false, false};
                        play.cursor.schedule[1] = {
                            30, luminumbra::animation::ActionEvent::Hit, {}, 0.5f, false, false};
                    }
                    if (motion.action->historical) {
                        play.cursor.SuppressThrough(
                            std::max(play.cursor.furthest, motion.action->progress));
                    } else if (skippedThis) {
                        play.cursor.SuppressThrough(std::max(play.cursor.furthest, skippedAt));
                    }
                    play.cursor.furthest = std::max(play.cursor.furthest, motion.action->progress);
                    const bool crossed =
                        !play.cursor.schedule[1].delivered && motion.action->progress >= 0.5f;
                    play.actions->output.count = crossed ? 1u : 0u;
                    if (crossed) {
                        play.cursor.schedule[0].delivered = true;
                        play.cursor.schedule[1].delivered = true;
                    }
                    play.actions->output.frame = motion.action->progress;
                }
            }
        }
        out = luminumbra::animation::MakeBindPose(m_skeleton);
        out.joints[0].translation[0] = motion.speed;
    }
    mutable std::size_t preparations = 0;
    mutable std::size_t posedActions = 0;
    mutable client::App::FigureMotion last;

private:
    std::string m_mesh;
    std::int32_t m_set;
    float m_scale;
    luminumbra::animation::Skeleton m_skeleton;
};

class OneFigure final : public client::App::PlayerFigureSource {
public:
    const client::App::PlayerFigure* figure = nullptr;
    const client::App::PlayerFigure* FigureFor(const body::BodyKey&) const override {
        return figure;
    }
};

class MutableRemoteBody final : public client::App::RemoteBody {
public:
    explicit MutableRemoteBody(const body::BodyState& initial)
        : entry(initial, {}) {}
    const body::BodyEntry* Body() const override {
        return present ? &entry : nullptr;
    }
    bool Active() const override {
        return true;
    }
    void Act(const body::PollInput&) override {}
    std::uint32_t NextEdge() const override {
        return 1;
    }
    Look Unapplied() const override {
        return {};
    }
    void Replace(const body::BodyState& state) {
        entry = body::BodyEntry(state, {});
    }

    body::BodyEntry entry;
    bool present = true;
};

void WriteRealActionPack(const std::filesystem::path& dir, const std::string& race = "fixture") {
    namespace anim = luminumbra::animation;
    namespace fs = std::filesystem;
    using Json = nlohmann::json;
    fs::create_directories(dir);
    const auto g = Luminumbra::TestRigs::GenerateBiped();
    const auto nodesDoc = Json::parse(g.nodes);
    std::vector<anim::Lms2Joint> joints(g.expandedNames.size());
    for (std::size_t i = 0; i < g.expandedNames.size(); ++i) {
        auto& joint = joints[i];
        joint.nameHash = anim::HashJointName(g.expandedNames[i]);
        joint.parentIndex = g.expandedParents[i];
        for (const auto& node : nodesDoc) {
            if (node.at("name") != g.expandedNames[i])
                continue;
            if (node.contains("translation")) {
                for (int c = 0; c < 3; ++c)
                    joint.localTranslation[c] = node.at("translation").at(c).get<float>();
            }
            if (node.contains("rotation")) {
                for (int c = 0; c < 4; ++c)
                    joint.localRotation[c] = node.at("rotation").at(c).get<float>();
            }
            break;
        }
    }
    const auto hipsIt = std::ranges::find(g.expandedNames, "hips");
    ASSERT_NE(hipsIt, g.expandedNames.end());
    const auto hipsJoint = static_cast<std::uint8_t>(hipsIt - g.expandedNames.begin());
    std::array<anim::SkinnedVertexData, 3> vertices{};
    vertices[0] = {
        {0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 1.0f}, {0.0f, 0.0f}, {hipsJoint, 0, 0, 0}, {255, 0, 0, 0}};
    vertices[1] = {
        {0.1f, 0.0f, 0.0f}, {0.0f, 0.0f, 1.0f}, {1.0f, 0.0f}, {hipsJoint, 0, 0, 0}, {255, 0, 0, 0}};
    vertices[2] = {
        {0.0f, 0.1f, 0.0f}, {0.0f, 0.0f, 1.0f}, {0.0f, 1.0f}, {hipsJoint, 0, 0, 0}, {255, 0, 0, 0}};
    const std::array<std::uint32_t, 3> indices{0, 1, 2};
    anim::Lms2Header meshHeader{};
    meshHeader.vertexCount = static_cast<std::uint32_t>(vertices.size());
    meshHeader.indexCount = static_cast<std::uint32_t>(indices.size());
    meshHeader.jointCount = static_cast<std::uint32_t>(joints.size());
    meshHeader.boundingSphere[1] = 1.0f;
    meshHeader.boundingSphere[3] = 2.0f;
    {
        std::ofstream out(dir / "rig.lmesh", std::ios::binary);
        out.write(reinterpret_cast<const char*>(&meshHeader), sizeof(meshHeader));
        out.write(reinterpret_cast<const char*>(vertices.data()),
                  static_cast<std::streamsize>(vertices.size() * sizeof(anim::SkinnedVertexData)));
        out.write(reinterpret_cast<const char*>(indices.data()),
                  static_cast<std::streamsize>(indices.size() * sizeof(std::uint32_t)));
        out.write(reinterpret_cast<const char*>(joints.data()),
                  static_cast<std::streamsize>(joints.size() * sizeof(anim::Lms2Joint)));
        ASSERT_TRUE(out.good());
    }
    const auto writeClip = [&](const std::string& name, const std::array<float, 8>& values) {
        anim::LanimHeader h{};
        h.version = anim::kLanimVersion;
        h.trackCount = 1;
        h.duration = 1.0f;
        anim::LanimTrackHeaderV2 th{};
        th.track.jointNameHash = anim::HashJointName("hips");
        th.track.targetType = static_cast<std::uint32_t>(anim::AnimTargetType::Rotation);
        th.track.keyCount = 2;
        th.track.componentCount = 4;
        th.interpolation = static_cast<std::uint32_t>(anim::AnimInterpolation::Linear);
        const std::array<float, 2> times{0.0f, 1.0f};
        std::ofstream out(dir / ("rig." + name + ".lanim"), std::ios::binary);
        out.write(reinterpret_cast<const char*>(&h), sizeof(h));
        out.write(reinterpret_cast<const char*>(&th), sizeof(th));
        out.write(reinterpret_cast<const char*>(times.data()), sizeof(times));
        out.write(reinterpret_cast<const char*>(values.data()), sizeof(values));
        ASSERT_TRUE(out.good());
    };
    const std::array<float, 8> walkValues{0, 0, 0, 1, 0, 0.0871557f, 0, 0.9961947f};
    const std::array<float, 8> swingValues{0, 0, 0, 1, 0, 0.5f, 0, 0.8660254f};
    const std::array<float, 8> returnValues{0, -0.5f, 0, 0.8660254f, 0, 0, 0, 1};
    writeClip("idle", walkValues);
    writeClip("walk", walkValues);
    writeClip("swing", swingValues);
    writeClip("expressive", swingValues);
    writeClip("return", returnValues);

    body::RigCompanion companion;
    body::RigError rigError;
    ASSERT_TRUE(body::CompileRigCompanion(g.authored, g.expandedPaths, joints, companion, rigError))
        << rigError.rule << ": " << rigError.message;
    {
        std::ofstream out(dir / "rig.body_rig.json", std::ios::binary);
        out.write(companion.bytes.data(), static_cast<std::streamsize>(companion.bytes.size()));
        ASSERT_TRUE(out.good());
    }
    const auto fileEntry = [&](const std::string& name) {
        std::ifstream in(dir / name, std::ios::binary);
        const std::string bytes{std::istreambuf_iterator<char>(in), {}};
        return body::RigGenerationFile{name, bytes.size(), body::Sha256Hex(bytes)};
    };
    const auto manifestBytes = body::BuildRigManifest(fileEntry("rig.lmesh"),
                                                      {fileEntry("rig.idle.lanim"),
                                                       fileEntry("rig.walk.lanim"),
                                                       fileEntry("rig.swing.lanim"),
                                                       fileEntry("rig.expressive.lanim"),
                                                       fileEntry("rig.return.lanim")},
                                                      fileEntry("rig.body_rig.json"),
                                                      companion,
                                                      body::Sha256Hex("fixture-source"),
                                                      body::Sha256Hex("fixture-rig-source"));
    {
        std::ofstream out(dir / "rig.body_rig.manifest.json", std::ios::binary);
        out << manifestBytes;
        ASSERT_TRUE(out.good());
    }
    const auto base = Json::parse(R"({
        "item":"tool","action":"chop","clip":"swing","rate":60,"first":0,"last":60,
        "mask":{"spine":0.25,"chest":0.75,"upper_arm_r":1,"forearm_r":1,"hand_r":1},
        "grip":"grip_r","contact":"grip_r","response":[20,4,0.03],
        "markers":[{"frame":6,"kind":"sound"},{"frame":30,"kind":"hit"},
                   {"frame":30,"kind":"flame"},{"frame":51,"kind":"link"}],
        "pivots":[{"id":"hinge","parent":null,"axis":[0,0,1],"point_m":[0,0.1,0],
                   "keys":[[0,0],[60,20]]}],
        "camera":[[0,0,0,0],[30,1,0,0],[60,0,0,0]]
    })");
    Json actionsDoc = {{"schema", "luminumbra.actions.v1"},
                       {"manifest_sha256", body::Sha256Hex(manifestBytes)},
                       {"entries", Json::array()}};
    for (const bool animated : {false, true}) {
        for (const bool full : {false, true}) {
            auto entry = base;
            entry["style"] = animated ? "animated" : "realistic";
            entry["variant"] = full ? "full" : "upper";
            if (full)
                entry["mask"] = "full";
            if (animated)
                entry["clip"] = "expressive";
            actionsDoc["entries"].push_back(entry);
            entry["action"] = "recover";
            entry["clip"] = "return";
            actionsDoc["entries"].push_back(entry);
        }
    }
    const std::string actionsBytes = actionsDoc.dump();
    {
        std::ofstream out(dir / "rig.actions.json", std::ios::binary);
        out << actionsBytes;
        ASSERT_TRUE(out.good());
    }
    const Json packDoc = {
        {"schema", client::kCharacterPackSchema},
        {"race", race},
        {"action_style", "realistic"},
        {"clip_speeds_m_s", {{"walk", 1.25}}},
        {"roles",
         {{"player",
           {{"kit", "rig.body_rig.manifest.json"},
            {"actions",
             {{"file", "rig.actions.json"}, {"sha256", body::Sha256Hex(actionsBytes)}}}}}}}};
    {
        std::ofstream out(dir / client::kCharacterPackFile, std::ios::binary);
        out << packDoc.dump();
        ASSERT_TRUE(out.good());
    }
}

} // namespace

TEST(PlayerStandInsTest, BudgetsVisitorActionsAndKeepsEachBodySeparate) {
    entt::registry scene;
    body::BodyRegistry roster;
    RecordingFigure model("character.lmesh", 7, 1.0f);
    OneFigure source;
    source.figure = &model;
    client::App::PlayerStandIns players;
    players.UseFigures(&source);
    constexpr auto budget = client::App::kActionBodyBudget;
    for (std::uint64_t i = 1; i <= budget + 1; ++i) {
        body::BodyState state;
        state.key = {body::BodyKind::Avatar, i, 1};
        ASSERT_TRUE(roster.Add(body::BodyEntry(state, {})));
    }
    client::App::FigureAction input;
    input.current = {"tool", "chop", 1};
    std::size_t requests = 0;
    players.UseActions([&](const body::BodyKey& key) {
        ++requests;
        input.progress = static_cast<float>(key.id) / 20;
        return &input;
    });
    players.Update(scene, roster, kPlayer, 0.01f, 1.0f / 30);
    // Compact action state is inspected for every visitor to track skipped progress and links,
    // while playback buffer allocation and action posing stay strictly within budget - 1.
    EXPECT_EQ(requests, budget);
    EXPECT_EQ(model.preparations, budget - 1);
    EXPECT_EQ(model.posedActions, budget - 1);
    EXPECT_EQ(players.size(), budget);
    EXPECT_EQ(players.Action(kPlayer), nullptr);
    const body::BodyKey waiting{body::BodyKind::Avatar, budget + 1, 1};
    EXPECT_EQ(players.Action(waiting), nullptr);
    for (std::uint64_t i = 2; i <= budget; ++i) {
        const auto* frame = players.Action({body::BodyKind::Avatar, i, 1});
        ASSERT_NE(frame, nullptr);
        EXPECT_FLOAT_EQ(frame->frame, static_cast<float>(i) / 20);
    }
    ASSERT_TRUE(roster.Remove({body::BodyKind::Avatar, 2, 1}));
    players.Update(scene, roster, kPlayer, 0.01f, 1.0f / 30);
    ASSERT_NE(players.Action(waiting), nullptr);
    EXPECT_FLOAT_EQ(players.Action(waiting)->frame, static_cast<float>(waiting.id) / 20);
}

TEST(PlayerStandInsTest, IdleInputsLeaveSlotsFreeAndRedressingPreservesDelivery) {
    entt::registry scene;
    body::BodyRegistry roster;
    RecordingFigure first("first.lmesh", 7, 1.0f);
    RecordingFigure second("second.lmesh", 8, 1.0f);
    OneFigure source;
    source.figure = &first;
    client::App::PlayerStandIns players;
    players.UseFigures(&source);
    constexpr auto budget = client::App::kActionBodyBudget;
    for (std::uint64_t i = 2; i <= budget + 1; ++i) {
        body::BodyState state;
        state.key = {body::BodyKind::Avatar, i, 1};
        ASSERT_TRUE(roster.Add(body::BodyEntry(state, {})));
    }
    const body::BodyKey active{body::BodyKind::Avatar, budget + 1, 1};
    client::App::FigureAction idle;
    client::App::FigureAction swing;
    swing.current = {"tool", "chop", 5};
    players.UseActions([&](const body::BodyKey& key) { return key == active ? &swing : &idle; });
    players.Update(scene, roster, kPlayer, 0.01f, 1.0f / 30);
    EXPECT_EQ(first.preparations, 1u);
    EXPECT_EQ(players.Action({body::BodyKind::Avatar, 2, 1}), nullptr);
    ASSERT_NE(players.Action(active), nullptr);
    EXPECT_EQ(players.Action(active)->count, 0u);
    swing.progress = 0.6f;
    players.Update(scene, roster, kPlayer, 0.01f, 1.0f / 30);
    EXPECT_EQ(players.Action(active)->count, 1u);
    source.figure = &second;
    swing.progress = 0.61f;
    players.Update(scene, roster, kPlayer, 0.01f, 1.0f / 30);
    EXPECT_EQ(second.preparations, 1u);
    ASSERT_NE(players.Action(active), nullptr);
    EXPECT_EQ(players.Action(active)->count, 0u);
    EXPECT_FLOAT_EQ(players.Action(active)->frame, 0.61f);
    source.figure = &first;
    swing.progress = 0.1f;
    players.Update(scene, roster, kPlayer, 0.01f, 1.0f / 30);
    swing.progress = 0.6f;
    players.Update(scene, roster, kPlayer, 0.01f, 1.0f / 30);
    EXPECT_EQ(players.Action(active)->count, 0u);
}

TEST(PlayerStandInsTest, EvictedVisitorDoesNotReplayHistoricalEventsOnReadmission) {
    entt::registry scene;
    body::BodyRegistry roster;
    RecordingFigure model("character.lmesh", 7, 1.0f);
    OneFigure source;
    source.figure = &model;
    client::App::PlayerStandIns players;
    players.UseFigures(&source);
    constexpr auto budget = client::App::kActionBodyBudget;
    for (std::uint64_t i = 2; i <= budget + 1; ++i) {
        body::BodyState state;
        state.key = {body::BodyKind::Avatar, i, 1};
        ASSERT_TRUE(roster.Add(body::BodyEntry(state, {})));
    }
    const body::BodyKey evicted{body::BodyKind::Avatar, budget + 1, 1};
    const body::BodyKey firstVisitor{body::BodyKind::Avatar, 2, 1};
    client::App::FigureAction idle;
    client::App::FigureAction crowd;
    client::App::FigureAction late;
    late.current = {"tool", "chop", 1};
    late.progress = 0.6f;
    bool crowdActive = false;
    bool firstActive = true;
    players.UseActions([&](const body::BodyKey& key) {
        if (key == evicted)
            return &late;
        if (key == firstVisitor && !firstActive)
            return &idle;
        return crowdActive ? &crowd : &idle;
    });
    players.Update(scene, roster, kPlayer, 0.01f, 1.0f / 30);
    ASSERT_NE(players.Action(evicted), nullptr);
    EXPECT_EQ(players.Action(evicted)->count, 1u);

    // Visitors 2..10 fill every visitor action slot and evict visitor 11.
    crowdActive = true;
    crowd.current = {"tool", "chop", 1};
    crowd.progress = 0.2f;
    late.current = {"tool", "chop", 5};
    late.progress = 0.8f;
    players.Update(scene, roster, kPlayer, 0.01f, 1.0f / 30);
    EXPECT_EQ(players.Action(evicted), nullptr);

    // A slot opens while visitor 11 is already past the hit: no historical replay.
    firstActive = false;
    players.Update(scene, roster, kPlayer, 0.01f, 1.0f / 30);
    ASSERT_NE(players.Action(evicted), nullptr);
    EXPECT_EQ(players.Action(evicted)->count, 0u);
    EXPECT_FLOAT_EQ(players.Action(evicted)->frame, 0.8f);

    // The next fresh sequence fires normally after re-admission.
    late.current = {"tool", "chop", 6};
    late.progress = 0.6f;
    players.Update(scene, roster, kPlayer, 0.01f, 1.0f / 30);
    ASSERT_NE(players.Action(evicted), nullptr);
    EXPECT_EQ(players.Action(evicted)->count, 1u);

    // An idle visitor evicted by budget pressure clears eviction once seen idle with a free slot.
    late = {};
    crowdActive = true;
    firstActive = true;
    players.Update(scene, roster, kPlayer, 0.01f, 1.0f / 30);
    EXPECT_EQ(players.Action(evicted), nullptr);
    firstActive = false;
    players.Update(scene, roster, kPlayer, 0.01f, 1.0f / 30);
    EXPECT_EQ(players.Action(evicted), nullptr);
    late.current = {"tool", "chop", 7};
    late.progress = 0.6f;
    players.Update(scene, roster, kPlayer, 0.01f, 1.0f / 30);
    ASSERT_NE(players.Action(evicted), nullptr);
    EXPECT_EQ(players.Action(evicted)->count, 1u);
}

TEST(PlayerStandInsTest, SimultaneousModelReloadAndClosingActionPreservesClosingContact) {
    entt::registry scene;
    body::BodyRegistry roster;
    RecordingFigure first("first.lmesh", 7, 1.0f);
    RecordingFigure second("second.lmesh", 8, 1.0f);
    OneFigure source;
    source.figure = &first;
    client::App::PlayerStandIns players;
    players.UseFigures(&source);
    const body::BodyKey visitor{body::BodyKind::Avatar, 2, 1};
    body::BodyState state;
    state.key = visitor;
    ASSERT_TRUE(roster.Add(body::BodyEntry(state, {})));
    client::App::FigureAction action;
    action.current = {"tool", "chop", 1};
    action.progress = 0.45f;
    players.UseActions([&](const body::BodyKey&) { return &action; });
    players.Update(scene, roster, kPlayer, 0.01f, 1.0f / 30);
    ASSERT_NE(players.Action(visitor), nullptr);
    EXPECT_EQ(players.Action(visitor)->count, 0u);

    // Reload the model on the exact picture the outgoing sequence finishes.
    source.figure = &second;
    action.current = {};
    action.progress = 0.0f;
    action.previousProgress = 1.0f;
    players.Update(scene, roster, kPlayer, 0.01f, 1.0f / 30);
    EXPECT_EQ(second.preparations, 1u);
    ASSERT_NE(players.Action(visitor), nullptr);
    EXPECT_EQ(players.Action(visitor)->count, 1u);
}

TEST(PlayerStandInsTest, ReusesPlaybackBuffersAcrossSwingsWithinBudget) {
    entt::registry scene;
    body::BodyRegistry roster;
    RecordingFigure model("character.lmesh", 7, 1.0f);
    OneFigure source;
    source.figure = &model;
    client::App::PlayerStandIns players;
    players.UseFigures(&source);
    constexpr auto budget = client::App::kActionBodyBudget;
    for (std::uint64_t i = 2; i <= budget + 1; ++i) {
        body::BodyState state;
        state.key = {body::BodyKind::Avatar, i, 1};
        ASSERT_TRUE(roster.Add(body::BodyEntry(state, {})));
    }
    const body::BodyKey v2{body::BodyKind::Avatar, 2, 1};
    const body::BodyKey v3{body::BodyKind::Avatar, 3, 1};
    client::App::FigureAction idle;
    client::App::FigureAction swing;
    client::App::FigureAction crowd;
    swing.current = {"tool", "chop", 1};
    swing.progress = 0.3f;
    bool v2Active = true;
    bool crowdActive = false;
    bool v3Active = true;
    players.UseActions([&](const body::BodyKey& key) {
        if (key == v2)
            return v2Active ? &swing : &idle;
        if (key == v3 && !v3Active)
            return &idle;
        return crowdActive ? &crowd : &idle;
    });
    players.Update(scene, roster, kPlayer, 0.01f, 1.0f / 30);
    EXPECT_EQ(model.preparations, 1u);

    // Finishing the swing and idling retains the buffer without allocating on the next swing.
    v2Active = false;
    players.Update(scene, roster, kPlayer, 0.01f, 1.0f / 30);
    EXPECT_EQ(players.Action(v2), nullptr);
    v2Active = true;
    swing.current = {"tool", "chop", 2};
    swing.progress = 0.6f;
    players.Update(scene, roster, kPlayer, 0.01f, 1.0f / 30);
    EXPECT_EQ(model.preparations, 1u);
    ASSERT_NE(players.Action(v2), nullptr);
    EXPECT_EQ(players.Action(v2)->count, 1u);

    // Filling all 9 other slots reclaims the idle visitor's buffer so retained count stays bounded.
    v2Active = false;
    crowdActive = true;
    crowd.current = {"tool", "chop", 1};
    crowd.progress = 0.3f;
    players.Update(scene, roster, kPlayer, 0.01f, 1.0f / 30);
    EXPECT_EQ(model.preparations, budget);
    v3Active = false;
    v2Active = true;
    swing.current = {"tool", "chop", 3};
    swing.progress = 0.6f;
    players.Update(scene, roster, kPlayer, 0.01f, 1.0f / 30);
    EXPECT_EQ(model.preparations, budget + 1);
    ASSERT_NE(players.Action(v2), nullptr);
    EXPECT_EQ(players.Action(v2)->count, 1u);
}

TEST(OwnBodyTest, PresentReloadAndResetSessionCleanlyTeardownSceneAndView) {
    namespace anim = luminumbra::animation;
    namespace fs = std::filesystem;
    struct TempDir {
        fs::path path = Luminumbra::TestSupport::CreateUniqueTempDirectory("own_body_scene_");
        ~TempDir() {
            std::error_code ignore;
            fs::remove_all(path, ignore);
        }
    } temp;
    ASSERT_NO_FATAL_FAILURE(WriteRealActionPack(temp.path));
    client::CharacterModels models;
    std::vector<std::string> errors;
    ASSERT_TRUE(models.LoadPack(temp.path, {}, errors)) << (errors.empty() ? "" : errors.front());

    PlayedWorld world;
    ASSERT_NE(world.player(), nullptr);
    world.Tick(30);
    world.player()->Present(1.0f / 60.0f);
    ASSERT_NE(world.player()->View(), nullptr);

    Luminumbra::Rendering::RenderPipeline pipeline;
    entt::registry scene;
    client::OwnBody own;
    client::App::FigureAction action;
    action.current = {"tool", "chop", 25};
    action.progress = 0.60f;
    own.Present(scene,
                pipeline,
                models,
                "fixture",
                *world.player(),
                0.016f,
                false,
                client::CharacterRole::Player,
                &action);
    ASSERT_TRUE(own.Shown());
    ASSERT_NE(pipeline.selected_body_view(), entt::entity{entt::null});
    ASSERT_NE(own.Action(), nullptr);
    EXPECT_EQ(own.Action()->count, 3u);

    std::weak_ptr<const client::CharacterFigure> superseded =
        models.Acquire("fixture", client::CharacterRole::Player);
    ASSERT_FALSE(superseded.expired());
    ASSERT_TRUE(models.ReloadPack(temp.path, errors)) << (errors.empty() ? "" : errors.front());
    // OwnBody is now the sole remaining owner of the superseded figure.
    EXPECT_FALSE(superseded.expired());

    // ResetSession must detach the selected view and destroy the scene entity BEFORE
    // releasing the superseded figure so no live scene component keeps a dangling skeleton.
    own.ResetSession();
    EXPECT_TRUE(superseded.expired());
    EXPECT_FALSE(own.Shown());
    EXPECT_EQ(pipeline.selected_body_view(), entt::entity{entt::null});
    std::size_t livePlayers = 0;
    for (auto entity : scene.view<const anim::AnimationPlayerComponent>()) {
        (void)entity;
        ++livePlayers;
    }
    EXPECT_EQ(livePlayers, 0u);

    // Another renderable frame on the same scene starts fresh at sequence 1 on the reloaded figure.
    const auto reloaded = models.Acquire("fixture", client::CharacterRole::Player);
    ASSERT_NE(reloaded, nullptr);
    action.current = {"tool", "chop", 1};
    action.progress = 0.60f;
    own.Present(scene,
                pipeline,
                models,
                "fixture",
                *world.player(),
                0.016f,
                false,
                client::CharacterRole::Player,
                &action);
    ASSERT_TRUE(own.Shown());
    ASSERT_NE(pipeline.selected_body_view(), entt::entity{entt::null});
    ASSERT_NE(own.Action(), nullptr);
    EXPECT_EQ(own.Action()->count, 3u);
    for (auto entity : scene.view<const anim::AnimationPlayerComponent>()) {
        const auto& player = scene.get<const anim::AnimationPlayerComponent>(entity);
        ASSERT_EQ(player.skeleton, &reloaded->skeleton());
        EXPECT_EQ(player.skeleton->morph.count, reloaded->skeleton().morph.count);
        ++livePlayers;
    }
    EXPECT_EQ(livePlayers, 1u);

    // Hide also tears down entity and view before releasing a superseded figure.
    std::weak_ptr<const client::CharacterFigure> second = reloaded;
    ASSERT_TRUE(models.ReloadPack(temp.path, errors)) << (errors.empty() ? "" : errors.front());
    EXPECT_FALSE(second.expired());
    own.Hide(scene, pipeline);
    EXPECT_TRUE(second.expired());
    EXPECT_FALSE(own.Shown());
    EXPECT_EQ(pipeline.selected_body_view(), entt::entity{entt::null});
    livePlayers = 0;
    for (auto entity : scene.view<const anim::AnimationPlayerComponent>()) {
        (void)entity;
        ++livePlayers;
    }
    EXPECT_EQ(livePlayers, 0u);

    // ResetSession when the originating scene is already gone invalidates handles without UB.
    std::weak_ptr<const client::CharacterFigure> third =
        models.Acquire("fixture", client::CharacterRole::Player);
    {
        entt::registry goneScene;
        own.Present(goneScene,
                    pipeline,
                    models,
                    "fixture",
                    *world.player(),
                    0.016f,
                    false,
                    client::CharacterRole::Player,
                    &action);
        ASSERT_TRUE(own.Shown());
        ASSERT_NE(pipeline.selected_body_view(), entt::entity{entt::null});
    }
    ASSERT_TRUE(models.ReloadPack(temp.path, errors)) << (errors.empty() ? "" : errors.front());
    EXPECT_FALSE(third.expired());
    own.ResetSession();
    EXPECT_TRUE(third.expired());
    EXPECT_FALSE(own.Shown());
    EXPECT_EQ(pipeline.selected_body_view(), entt::entity{entt::null});

    // PlayerStandIns::Forget on a still-live scene destroys visitor entities before releasing
    // figures.
    client::VisitorFigures visitors;
    visitors.Use(&models, "fixture");
    client::App::PlayerStandIns standIns;
    standIns.UseFigures(&visitors);
    body::BodyRegistry roster;
    body::BodyState other;
    other.key = {body::BodyKind::Avatar, 2, 1};
    ASSERT_TRUE(roster.Add(body::BodyEntry(other, {})));
    standIns.Update(scene, roster, kPlayer, 0.016f, 1.0f / 30.0f);
    std::weak_ptr<const client::CharacterFigure> visitorFig =
        models.Acquire("fixture", client::CharacterRole::Visitor);
    ASSERT_TRUE(models.ReloadPack(temp.path, errors)) << (errors.empty() ? "" : errors.front());
    EXPECT_FALSE(visitorFig.expired());
    standIns.Forget();
    EXPECT_TRUE(visitorFig.expired());
    livePlayers = 0;
    for (auto entity : scene.view<const anim::AnimationPlayerComponent>()) {
        (void)entity;
        ++livePlayers;
    }
    EXPECT_EQ(livePlayers, 0u);
}

TEST(BodyHostCutover, SameKeySameTickReconnectResetsOwnerAndVisitorEpochs) {
    namespace fs = std::filesystem;
    struct TempDir {
        fs::path path = Luminumbra::TestSupport::CreateUniqueTempDirectory("epoch_reconnect_");
        ~TempDir() {
            std::error_code ignore;
            fs::remove_all(path, ignore);
        }
    } temp;
    ASSERT_NO_FATAL_FAILURE(WriteRealActionPack(temp.path));
    client::CharacterModels models;
    std::vector<std::string> errors;
    ASSERT_TRUE(models.LoadPack(temp.path, {}, errors)) << (errors.empty() ? "" : errors.front());

    PlayedWorld world;
    ASSERT_NE(world.player(), nullptr);
    world.Tick(30);
    body::BodyState ownerState = world.state();
    ownerState.session_epoch = 1;
    ownerState.control_epoch = 1;
    MutableRemoteBody remote(ownerState);
    Camera camera(glm::vec3(0.0f));
    std::string error;
    auto guest = LocalBodySession::CreateRemote(world.session(), camera, remote, error);
    ASSERT_NE(guest, nullptr) << error;
    guest->Host().OnGate({.gameplay_allowed = true, .revision = 1});

    Luminumbra::Rendering::RenderPipeline pipeline;
    entt::registry scene;
    client::OwnBody own;
    client::VisitorFigures visitors;
    visitors.Use(&models, "fixture");
    client::App::PlayerStandIns standIns;
    standIns.UseFigures(&visitors);

    const body::BodyKey visitorKey{body::BodyKind::Avatar, 2, 1};
    body::BodyState visitorState;
    visitorState.key = visitorKey;
    visitorState.session_epoch = 1;
    visitorState.control_epoch = 1;
    visitorState.tick = 10;
    visitorState.position_mm = {0, 0, 0};

    body::BodyRegistry roster;
    ASSERT_TRUE(roster.Add(body::BodyEntry(visitorState, {})));
    client::App::FigureAction ownerAction;
    ownerAction.current = {"tool", "chop", 25};
    ownerAction.accepted = {"tool", "recover", 26};
    ownerAction.progress = 0.60f;
    client::App::FigureAction visitorAction = ownerAction;
    standIns.UseActions([&](const body::BodyKey&) { return &visitorAction; });

    // Establish sequence 25 and moving visitor motion on epoch (1, 1).
    ASSERT_TRUE(guest->Follow());
    guest->Present(0.016f);
    ASSERT_NE(guest->View(), nullptr);
    own.Present(scene,
                pipeline,
                models,
                "fixture",
                *guest,
                0.016f,
                false,
                client::CharacterRole::Player,
                &ownerAction);
    ASSERT_NE(own.Action(), nullptr);
    EXPECT_EQ(own.Action()->count, 3u);

    standIns.Update(scene, roster, kPlayer, 0.016f, 1.0f / 30.0f);
    ASSERT_NE(standIns.Action(visitorKey), nullptr);
    EXPECT_EQ(standIns.Action(visitorKey)->count, 3u);
    visitorState.tick = 11;
    visitorState.position_mm = {1000, 0, 0};
    ASSERT_TRUE(roster.Remove(visitorKey));
    ASSERT_TRUE(roster.Add(body::BodyEntry(visitorState, {})));
    standIns.Update(scene, roster, kPlayer, 0.0f, 1.0f / 30.0f);

    // Renew session_epoch with the EXACT SAME BodyKey and EXACT SAME tick (no ResetSession call).
    // First confirm the old accepted follow-up {"", "", 26} was cleared on epoch renewal.
    ownerState.session_epoch = 2;
    remote.Replace(ownerState);
    ASSERT_TRUE(guest->Follow());
    guest->Present(0.016f);
    ownerAction.current = {"", "", 26};
    ownerAction.accepted = {};
    ownerAction.progress = 0.10f;
    own.Present(scene,
                pipeline,
                models,
                "fixture",
                *guest,
                0.016f,
                false,
                client::CharacterRole::Player,
                &ownerAction);
    ASSERT_NE(own.Action(), nullptr);
    EXPECT_EQ(own.Action()->clip, nullptr);

    ownerAction.current = {"tool", "chop", 1};
    ownerAction.progress = 0.60f;
    own.Present(scene,
                pipeline,
                models,
                "fixture",
                *guest,
                0.016f,
                false,
                client::CharacterRole::Player,
                &ownerAction);
    ASSERT_NE(own.Action(), nullptr);
    ASSERT_NE(own.Action()->clip, nullptr);
    EXPECT_EQ(own.Action()->count, 3u);

    visitorState.session_epoch = 2;
    visitorState.position_mm = {10000, 0, 0}; // same tick=11, new position on reconnect
    ASSERT_TRUE(roster.Remove(visitorKey));
    ASSERT_TRUE(roster.Add(body::BodyEntry(visitorState, {})));
    visitorAction.current = {"", "", 26};
    visitorAction.accepted = {};
    visitorAction.progress = 0.10f;
    standIns.Update(scene, roster, kPlayer, 0.0f, 1.0f / 30.0f);
    ASSERT_NE(standIns.Action(visitorKey), nullptr);
    EXPECT_EQ(standIns.Action(visitorKey)->clip, nullptr);

    visitorAction.current = {"tool", "chop", 1};
    visitorAction.progress = 0.60f;
    standIns.Update(scene, roster, kPlayer, 0.0f, 1.0f / 30.0f);
    ASSERT_NE(standIns.Action(visitorKey), nullptr);
    ASSERT_NE(standIns.Action(visitorKey)->clip, nullptr);
    EXPECT_EQ(standIns.Action(visitorKey)->count, 3u);
    // Visitor interpolation history reset immediately even though tick stayed at 11.
    bool checkedVisitorPos = false;
    for (auto entity : scene.view<const Luminumbra::Components::TransformComponent,
                                  const Luminumbra::Components::SkinnedMeshComponent>()) {
        if (entity == pipeline.selected_body_view())
            continue;
        EXPECT_NEAR(scene.get<const Luminumbra::Components::TransformComponent>(entity).position.x,
                    10.0f,
                    1e-3f);
        checkedVisitorPos = true;
    }
    EXPECT_TRUE(checkedVisitorPos);

    // Advance back to sequence 25, then renew control_epoch at the exact same key and tick.
    ownerAction.current = {"tool", "chop", 25};
    ownerAction.progress = 0.60f;
    own.Present(scene,
                pipeline,
                models,
                "fixture",
                *guest,
                0.016f,
                false,
                client::CharacterRole::Player,
                &ownerAction);
    ASSERT_EQ(own.Action()->count, 3u);
    visitorAction.current = {"tool", "chop", 25};
    visitorAction.progress = 0.60f;
    standIns.Update(scene, roster, kPlayer, 0.016f, 1.0f / 30.0f);
    ASSERT_EQ(standIns.Action(visitorKey)->count, 3u);

    ownerState.control_epoch = 2;
    remote.Replace(ownerState);
    ASSERT_TRUE(guest->Follow());
    guest->Present(0.016f);
    ownerAction.current = {"tool", "chop", 1};
    ownerAction.progress = 0.60f;
    own.Present(scene,
                pipeline,
                models,
                "fixture",
                *guest,
                0.016f,
                false,
                client::CharacterRole::Player,
                &ownerAction);
    ASSERT_NE(own.Action(), nullptr);
    EXPECT_EQ(own.Action()->count, 3u);

    visitorState.control_epoch = 2;
    ASSERT_TRUE(roster.Remove(visitorKey));
    ASSERT_TRUE(roster.Add(body::BodyEntry(visitorState, {})));
    visitorAction.current = {"tool", "chop", 1};
    visitorAction.progress = 0.60f;
    standIns.Update(scene, roster, kPlayer, 0.016f, 1.0f / 30.0f);
    ASSERT_NE(standIns.Action(visitorKey), nullptr);
    EXPECT_EQ(standIns.Action(visitorKey)->count, 3u);
}

TEST(PlayerStandInsTest, BudgetEvictionPreservesFreshEventsCorrectionsAndAcceptedLinks) {
    namespace fs = std::filesystem;
    struct TempDir {
        fs::path path = Luminumbra::TestSupport::CreateUniqueTempDirectory("standin_budget_");
        ~TempDir() {
            std::error_code ignore;
            fs::remove_all(path, ignore);
        }
    } temp;
    ASSERT_NO_FATAL_FAILURE(WriteRealActionPack(temp.path));
    client::CharacterModels models;
    std::vector<std::string> errors;
    ASSERT_TRUE(models.LoadPack(temp.path, {}, errors)) << (errors.empty() ? "" : errors.front());

    entt::registry scene;
    body::BodyRegistry roster;
    client::VisitorFigures visitors;
    visitors.Use(&models, "fixture");
    client::App::PlayerStandIns players;
    players.UseFigures(&visitors);
    constexpr auto budget = client::App::kActionBodyBudget;
    for (std::uint64_t i = 2; i <= budget + 1; ++i) {
        body::BodyState state;
        state.key = {body::BodyKind::Avatar, i, 1};
        ASSERT_TRUE(roster.Add(body::BodyEntry(state, {})));
    }
    const body::BodyKey slotOne{body::BodyKind::Avatar, 2, 1};
    const body::BodyKey overflow{body::BodyKind::Avatar, budget + 1, 1};

    client::App::FigureAction crowd;
    crowd.current = {"tool", "chop", 1};
    crowd.progress = 0.25f;
    client::App::FigureAction candidate;
    players.UseActions(
        [&](const body::BodyKey& key) { return key == overflow ? &candidate : &crowd; });

    // 1) Idle overflow visitor while all 9 visitor slots are full: when a slot opens on the
    //    exact picture a fresh action first appears at 0.60 (no intervening idle frame), all
    //    three initial markers (Sound, Hit, Flame) must fire.
    candidate = {};
    players.Update(scene, roster, kPlayer, 0.016f, 1.0f / 30.0f);
    EXPECT_EQ(players.Action(overflow), nullptr);

    ASSERT_TRUE(roster.Remove(slotOne));
    candidate.current = {"tool", "chop", 1};
    candidate.progress = 0.60f;
    players.Update(scene, roster, kPlayer, 0.016f, 1.0f / 30.0f);
    ASSERT_NE(players.Action(overflow), nullptr);
    EXPECT_EQ(players.Action(overflow)->count, 3u);

    // 2) Overflow reaches 0.80 while excluded (with accepted follow-up queued), then is
    //    corrected back to 0.20 on readmission: Hit/Flame must NOT replay, Link still fires,
    //    and the accepted sequence-only follow-up {"", "", 6} survives exclusion.
    body::BodyRegistry fullRoster;
    for (std::uint64_t i = 2; i <= budget + 1; ++i) {
        body::BodyState state;
        state.key = {body::BodyKind::Avatar, i, 1};
        ASSERT_TRUE(fullRoster.Add(body::BodyEntry(state, {})));
    }
    candidate.current = {"tool", "chop", 5};
    candidate.accepted = {"tool", "recover", 6};
    candidate.progress = 0.80f;
    players.Update(scene, fullRoster, kPlayer, 0.016f, 1.0f / 30.0f);
    EXPECT_EQ(players.Action(overflow), nullptr);

    ASSERT_TRUE(fullRoster.Remove(slotOne));
    candidate.accepted = {};
    candidate.progress = 0.20f;
    players.Update(scene, fullRoster, kPlayer, 0.016f, 1.0f / 30.0f);
    ASSERT_NE(players.Action(overflow), nullptr);
    EXPECT_EQ(players.Action(overflow)->count, 0u);
    candidate.progress = 0.60f;
    players.Update(scene, fullRoster, kPlayer, 0.016f, 1.0f / 30.0f);
    EXPECT_EQ(players.Action(overflow)->count, 0u);
    candidate.progress = 0.90f;
    players.Update(scene, fullRoster, kPlayer, 0.016f, 1.0f / 30.0f);
    ASSERT_EQ(players.Action(overflow)->count, 1u);
    EXPECT_EQ(players.Action(overflow)->events[0].marker.kind,
              luminumbra::animation::ActionEvent::Link);

    // Accepted sequence-only follow-up {"", "", 6} resolves and delivers its fresh markers.
    candidate.current = {"", "", 6};
    candidate.progress = 0.60f;
    players.Update(scene, fullRoster, kPlayer, 0.016f, 1.0f / 30.0f);
    ASSERT_NE(players.Action(overflow), nullptr);
    ASSERT_NE(players.Action(overflow)->clip, nullptr);
    EXPECT_EQ(players.Action(overflow)->clip->name, "return");
    EXPECT_EQ(players.Action(overflow)->count, 3u);
}

TEST(PlayerStandInsTest, CancellingVisitorHoldsSlotThroughRealFadeAndReleasesAfter) {
    namespace fs = std::filesystem;
    struct TempDir {
        fs::path path = Luminumbra::TestSupport::CreateUniqueTempDirectory("standin_fade_");
        ~TempDir() {
            std::error_code ignore;
            fs::remove_all(path, ignore);
        }
    } temp;
    ASSERT_NO_FATAL_FAILURE(WriteRealActionPack(temp.path));
    client::CharacterModels models;
    std::vector<std::string> errors;
    ASSERT_TRUE(models.LoadPack(temp.path, {}, errors)) << (errors.empty() ? "" : errors.front());

    entt::registry scene;
    body::BodyRegistry roster;
    client::VisitorFigures visitors;
    visitors.Use(&models, "fixture");
    client::App::PlayerStandIns players;
    players.UseFigures(&visitors);
    constexpr auto budget = client::App::kActionBodyBudget;
    for (std::uint64_t i = 2; i <= budget + 1; ++i) {
        body::BodyState state;
        state.key = {body::BodyKind::Avatar, i, 1};
        ASSERT_TRUE(roster.Add(body::BodyEntry(state, {})));
    }
    const body::BodyKey cancelling{body::BodyKind::Avatar, 2, 1};
    const body::BodyKey waiting{body::BodyKind::Avatar, budget + 1, 1};

    client::App::FigureAction crowd;
    crowd.current = {"tool", "chop", 1};
    crowd.progress = 0.25f;
    client::App::FigureAction cancelAction = crowd;
    players.UseActions(
        [&](const body::BodyKey& key) { return key == cancelling ? &cancelAction : &crowd; });

    // All 9 visitor slots are occupied; waiting visitor 11 is excluded.
    players.Update(scene, roster, kPlayer, 0.016f, 1.0f / 30.0f);
    ASSERT_NE(players.Action(cancelling), nullptr);
    EXPECT_EQ(players.Action(waiting), nullptr);

    // Cancel visitor 2: real CharacterActions starts an 80 ms fade, keeping the slot through fade.
    cancelAction.stop = client::App::ActionStop::Cancel;
    players.Update(scene, roster, kPlayer, 0.02f, 1.0f / 30.0f);
    ASSERT_NE(players.Action(cancelling), nullptr);
    EXPECT_EQ(players.Action(waiting), nullptr);
    players.Update(scene, roster, kPlayer, 0.02f, 1.0f / 30.0f);
    ASSERT_NE(players.Action(cancelling), nullptr);
    EXPECT_EQ(players.Action(waiting), nullptr);
    // Advance past 80 ms fade completion: slot releases on the next frame and visitor 11 enters.
    players.Update(scene, roster, kPlayer, 0.05f, 1.0f / 30.0f);
    players.Update(scene, roster, kPlayer, 0.02f, 1.0f / 30.0f);
    EXPECT_EQ(players.Action(cancelling), nullptr);
    EXPECT_NE(players.Action(waiting), nullptr);
}

TEST(MeshLoaderTest, ReadsUtf8AdmittedSkinnedMeshPath) {
    namespace fs = std::filesystem;
    struct TempDir {
        fs::path path = Luminumbra::TestSupport::CreateUniqueTempDirectory("utf8_mesh_");
        ~TempDir() {
            std::error_code ignore;
            fs::remove_all(path, ignore);
        }
    } temp;
    const fs::path utf8Dir = temp.path / Luminumbra::Filesystem::PathFromUtf8("\xC3\xA9_pack");
    ASSERT_NO_FATAL_FAILURE(WriteRealActionPack(utf8Dir));
    client::CharacterModels models;
    std::vector<std::string> errors;
    ASSERT_TRUE(models.LoadPack(utf8Dir, {}, errors)) << (errors.empty() ? "" : errors.front());
    const auto fig = models.Acquire("fixture", client::CharacterRole::Player);
    ASSERT_NE(fig, nullptr);
    EXPECT_NE(fig->mesh().find("\xC3\xA9_pack/"), std::string::npos);

    // Exercise the renderer's exact UTF-8 key decoding and skinned mesh reader.
    const fs::path resolved = Luminumbra::Rendering::ResolveMeshKeyPath(fig->mesh(), temp.path);
    const auto byPath = Luminumbra::Rendering::MeshLoader::ReadSkinned(resolved);
    ASSERT_NE(byPath, nullptr);
    EXPECT_EQ(byPath->jointCount, fig->skeleton().joints.size());
    EXPECT_EQ(byPath->resolvedPath, resolved);

    const auto byKey = Luminumbra::Rendering::MeshLoader::ReadSkinned(fig->mesh());
    ASSERT_NE(byKey, nullptr);
    EXPECT_EQ(byKey->jointCount, fig->skeleton().joints.size());
}

// Red: an installed model never replaces the boxes, replaces them for everybody, or is told
// nothing of how the other player moves. Green: the model is drawn with its mesh, its textures
// and its size, is posed from the body's speed and stance, and a player it has no model for
// keeps the box figure.
TEST(PlayerStandInsTest, DrawsAnInstalledModelInsteadOfTheBoxes) {
    using luminumbra::animation::AnimationPlayerComponent;
    using Luminumbra::Components::SkinnedMeshComponent;
    using Luminumbra::Components::TransformComponent;
    constexpr body::BodyKey other{body::BodyKind::Avatar, 2, 1};
    constexpr float tick_seconds = 1.0f / 30.0f;

    const Luminumbra::TestSupport::HeadlessRoot root;
    entt::registry scene;
    body::BodyRegistry roster;
    const auto put = [&](std::uint64_t tick, std::int64_t x, std::uint8_t posture) {
        static_cast<void>(roster.Remove(other));
        body::BodyState state;
        state.key = other;
        state.tick = tick;
        state.position_mm[0] = x;
        state.posture = posture;
        ASSERT_TRUE(roster.Add(body::BodyEntry(state, {})));
    };
    put(1, 0, 0);

    RecordingFigure model("character.lmesh", 7, 1.2f);
    OneFigure source;
    source.figure = &model;
    client::App::PlayerStandIns players;
    players.UseFigures(&source);
    EXPECT_TRUE(players.ready()) << "a model needs no box figure";
    players.Update(scene, roster, kPlayer, 0.0f, tick_seconds);
    ASSERT_EQ(players.size(), 1u);
    const auto entity = *scene.view<SkinnedMeshComponent>().begin();
    EXPECT_EQ(scene.get<SkinnedMeshComponent>(entity).meshPath, "character.lmesh");
    EXPECT_EQ(scene.get<SkinnedMeshComponent>(entity).textureSet, 7);
    EXPECT_EQ(scene.get<AnimationPlayerComponent>(entity).skeleton, &model.skeleton());
    EXPECT_FLOAT_EQ(scene.get<TransformComponent>(entity).scale.x, 1.2f);
    EXPECT_FLOAT_EQ(scene.get<TransformComponent>(entity).scale.y, 1.2f);
    EXPECT_FLOAT_EQ(model.last.speed, 0.0f);

    put(2, 100, 0); // 0.1 m in a tick: 3 m/s
    players.Update(scene, roster, kPlayer, 0.0f, tick_seconds);
    players.Update(scene, roster, kPlayer, tick_seconds, tick_seconds);
    EXPECT_NEAR(model.last.speed, 3.0f, 0.05f);
    EXPECT_FALSE(model.last.crouched);
    EXPECT_FALSE(model.last.lying);
    EXPECT_NEAR(
        scene.get<AnimationPlayerComponent>(entity).pose.joints[0].translation[0], 3.0f, 0.05f);
    EXPECT_EQ(scene.get<AnimationPlayerComponent>(entity).palette.size(), 32u);
    EXPECT_EQ(scene.get<TransformComponent>(entity).rotation, glm::quat(1.0f, 0.0f, 0.0f, 0.0f))
        << "a model is never laid on its front";

    put(3, 100, 1);
    players.Update(scene, roster, kPlayer, 0.0f, tick_seconds);
    players.Update(scene, roster, kPlayer, tick_seconds, tick_seconds);
    EXPECT_TRUE(model.last.crouched);
    EXPECT_FLOAT_EQ(model.last.speed, 0.0f);
    EXPECT_FLOAT_EQ(scene.get<TransformComponent>(entity).scale.y, 1.2f)
        << "the clip crouches, the figure is not squashed";
    put(4, 100, 2);
    players.Update(scene, roster, kPlayer, 0.0f, tick_seconds);
    players.Update(scene, roster, kPlayer, tick_seconds, tick_seconds);
    EXPECT_TRUE(model.last.lying);

    // No model for this player: the box figure, once it exists.
    source.figure = nullptr;
    players.Update(scene, roster, kPlayer, 0.0f, tick_seconds);
    EXPECT_EQ(players.size(), 0u) << "no model and no boxes: nothing to draw";
    std::string error;
    ASSERT_TRUE(players.Prepare(root.path(), error)) << error;
    players.Update(scene, roster, kPlayer, 0.0f, tick_seconds);
    ASSERT_EQ(players.size(), 1u);
    const auto drawn = *scene.view<SkinnedMeshComponent>().begin();
    EXPECT_NE(scene.get<SkinnedMeshComponent>(drawn).meshPath, "character.lmesh");
    EXPECT_NE(scene.get<AnimationPlayerComponent>(drawn).skeleton, &model.skeleton());
    // The model comes back when it is installed.
    source.figure = &model;
    players.Update(scene, roster, kPlayer, 0.0f, tick_seconds);
    EXPECT_EQ(scene.get<SkinnedMeshComponent>(drawn).meshPath, "character.lmesh");
    EXPECT_EQ(players.size(), 1u);
}

// Red: a joined player sees nobody, sees themself from inside, or keeps seeing a player who has
// left. Green: one figure for each other player, moved between the last two ticks.
TEST(PlayerStandInsTest, ShowsTheOtherPlayersBetweenTheirTicks) {
    using luminumbra::animation::AnimationPlayerComponent;
    using Luminumbra::Components::SkinnedMeshComponent;
    using Luminumbra::Components::TransformComponent;
    constexpr body::BodyKey other{body::BodyKind::Avatar, 2, 1};
    constexpr body::BodyKey animal{body::BodyKind::Creature, 3, 1};
    constexpr float tick_seconds = 1.0f / 30.0f;

    const Luminumbra::TestSupport::HeadlessRoot root;
    entt::registry scene;
    body::BodyRegistry roster;
    const auto put = [&](const body::BodyKey& key, std::uint64_t tick, std::int64_t x) {
        static_cast<void>(roster.Remove(key));
        body::BodyState state;
        state.key = key;
        state.tick = tick;
        state.position_mm[0] = x;
        ASSERT_TRUE(roster.Add(body::BodyEntry(state, {})));
    };
    put(kPlayer, 1, 0);
    put(other, 1, 2000);
    put(animal, 1, 4000);

    client::App::PlayerStandIns players;
    players.Update(scene, roster, kPlayer, 0.0f, tick_seconds);
    EXPECT_EQ(players.size(), 0u) << "nothing is drawn before the figure exists";
    std::string error;
    ASSERT_TRUE(players.Prepare(root.path(), error)) << error;

    players.Update(scene, roster, kPlayer, 0.0f, tick_seconds);
    ASSERT_EQ(players.size(), 1u);
    const auto view = scene.view<TransformComponent, SkinnedMeshComponent>();
    ASSERT_NE(view.begin(), view.end());
    const auto figure = *view.begin();
    EXPECT_FLOAT_EQ(scene.get<TransformComponent>(figure).position.x, 2.0f);
    const auto& animated = scene.get<AnimationPlayerComponent>(figure);
    ASSERT_NE(animated.skeleton, nullptr);
    EXPECT_EQ(animated.palette.size(), animated.skeleton->joints.size() * 16u);

    put(other, 2, 2100);
    players.Update(scene, roster, kPlayer, 0.5f * tick_seconds, tick_seconds);
    players.Update(scene, roster, kPlayer, 0.5f * tick_seconds, tick_seconds);
    EXPECT_NEAR(scene.get<TransformComponent>(figure).position.x, 2.05f, 1e-3f);
    players.Update(scene, roster, kPlayer, tick_seconds, tick_seconds);
    EXPECT_NEAR(scene.get<TransformComponent>(figure).position.x, 2.1f, 1e-3f);

    put(other, 3, 90000); // Too far for one step, so the figure must not slide there.
    players.Update(scene, roster, kPlayer, 0.0f, tick_seconds);
    EXPECT_NEAR(scene.get<TransformComponent>(figure).position.x, 90.0f, 1e-3f);

    // A throw moves the arm for a moment.
    const auto pose = [&] {
        return scene.get<AnimationPlayerComponent>(figure).palette;
    };
    players.Update(scene, roster, kPlayer, 0.0f, tick_seconds);
    const auto still = pose();
    players.Gesture(other, true);
    players.Update(scene, roster, kPlayer, 0.1f, tick_seconds);
    EXPECT_NE(pose(), still);
    players.Update(scene, roster, kPlayer, 1.0f, tick_seconds);
    players.Update(scene, roster, kPlayer, 0.0f, tick_seconds);
    EXPECT_EQ(pose(), still);

    ASSERT_TRUE(roster.Remove(other));
    players.Update(scene, roster, kPlayer, 0.0f, tick_seconds);
    EXPECT_EQ(players.size(), 0u);
    EXPECT_FALSE(scene.valid(figure));
}

// Red: a model of another player never learns that a wall is close ahead, so it never pulls
// against it, or is asked with the standing probe whatever the stance. Green: the probe is asked
// for that player, at its feet and facing, in its stance, and its answer reaches the model.
TEST(PlayerStandInsTest, AWallAheadOfAnotherPlayerIsToldToItsModel) {
    constexpr body::BodyKey other{body::BodyKind::Avatar, 2, 1};
    constexpr float tick_seconds = 1.0f / 30.0f;
    entt::registry scene;
    body::BodyRegistry roster;
    const auto put = [&](std::uint64_t tick, std::uint8_t posture) {
        static_cast<void>(roster.Remove(other));
        body::BodyState state;
        state.key = other;
        state.tick = tick;
        state.position_mm[0] = 3000;
        state.yaw = 90 * 256; // Faces +X.
        state.posture = posture;
        ASSERT_TRUE(roster.Add(body::BodyEntry(state, {})));
    };
    RecordingFigure model("character.lmesh", 7, 1.0f);
    OneFigure source;
    source.figure = &model;
    client::App::PlayerStandIns players;
    players.UseFigures(&source);
    std::vector<std::size_t> asked;
    glm::vec3 where(0.0f), ahead(0.0f);
    bool wall = false;
    players.UseWallProbe([&](const body::BodyKey& key,
                             const glm::vec3& feet,
                             const glm::quat& turn,
                             std::size_t posture) {
        EXPECT_EQ(key, other);
        asked.push_back(posture);
        where = feet;
        ahead = turn * glm::vec3(0.0f, 0.0f, 1.0f);
        return wall;
    });

    put(1, 0);
    players.Update(scene, roster, kPlayer, 0.0f, tick_seconds);
    EXPECT_FALSE(model.last.wall_ahead);
    ASSERT_FALSE(asked.empty());
    EXPECT_EQ(asked.back(), 0u);
    EXPECT_NEAR(where.x, 3.0f, 1e-3f);
    EXPECT_NEAR(ahead.x, 1.0f, 1e-3f);
    EXPECT_NEAR(ahead.z, 0.0f, 1e-3f);

    wall = true;
    players.Update(scene, roster, kPlayer, 0.0f, tick_seconds);
    EXPECT_TRUE(model.last.wall_ahead);

    put(2, 1);
    players.Update(scene, roster, kPlayer, tick_seconds, tick_seconds);
    EXPECT_EQ(asked.back(), 1u) << "a crouching player is asked with the crouching probe";
    put(3, 2);
    players.Update(scene, roster, kPlayer, tick_seconds, tick_seconds);
    EXPECT_EQ(asked.back(), 2u);
}

// Red: another player strikes, guards or holds something with idle arms. Green: the right arm
// shows it, and swings with the walk again afterwards.
TEST(PlayerStandInsTest, TheRightArmShowsWhatTheOtherPlayerDoes) {
    using luminumbra::animation::AnimationPlayerComponent;
    constexpr body::BodyKey other{body::BodyKind::Avatar, 2, 1};
    constexpr float tick_seconds = 1.0f / 30.0f;
    constexpr std::size_t right_arm = 4, left_arm = 3;
    constexpr float kPi = std::numbers::pi_v<float>;

    PlayedWorld world; // For the player rules the game really uses.
    ASSERT_NE(world.player(), nullptr);
    const auto& profile = world.player()->Profile();
    entt::registry scene;
    body::BodyRegistry roster;
    client::App::PlayerStandIns players;
    std::string error;
    ASSERT_TRUE(players.Prepare(world.root(), error)) << error;

    std::uint64_t tick = 100;
    const auto pitch = [&](const body::MeleeState& melee, const body::HandState& hands) {
        static_cast<void>(roster.Remove(other));
        auto state = world.state();
        state.key = other;
        state.tick = ++tick;
        EXPECT_TRUE(body::WriteMelee(profile, melee, state));
        EXPECT_TRUE(body::BodyHands::Write(profile, hands, state));
        EXPECT_TRUE(roster.Add(body::BodyEntry(state, {})));
        players.Update(scene, roster, kPlayer, tick_seconds, tick_seconds, &profile);
        const auto view = scene.view<AnimationPlayerComponent>();
        if (view.begin() == view.end()) {
            ADD_FAILURE() << "no figure";
            return 0.0f;
        }
        const auto& joints = scene.get<AnimationPlayerComponent>(*view.begin()).pose.joints;
        EXPECT_NEAR(joints[left_arm].rotation[0], 0.0f, 1e-5f) << "the left arm stays idle";
        const auto& arm = joints[right_arm].rotation;
        return 2.0f * std::atan2(arm[0], arm[3]);
    };

    EXPECT_NEAR(pitch({}, {}), 0.0f, 1e-4f);

    body::HandState holding;
    holding.object = {body::BodyKind::Other, 9, 1};
    holding.grab = 1;
    EXPECT_NEAR(pitch({}, holding), -0.35f * kPi, 1e-4f);

    body::MeleeState strike;
    strike.action = 1;
    strike.start = 1;
    strike.windup = 9;
    strike.release = 6;
    strike.recovery = 10;
    strike.phase = body::MeleePhase::Windup;
    strike.elapsed = 8;
    EXPECT_NEAR(pitch(strike, {}), -0.8f * kPi, 1e-4f) << "almost drawn back";
    strike.phase = body::MeleePhase::Release;
    strike.elapsed = 3;
    EXPECT_NEAR(pitch(strike, {}), -0.55f * kPi, 1e-4f) << "half way down";
    strike.phase = body::MeleePhase::Recovery;
    strike.elapsed = 9;
    EXPECT_NEAR(pitch(strike, holding), -0.335f * kPi, 1e-4f) << "almost back to the held item";

    body::MeleeState guard;
    guard.guard = 1;
    EXPECT_NEAR(pitch(guard, {}), -0.6f * kPi, 1e-4f);
    EXPECT_NEAR(pitch({}, {}), 0.0f, 1e-4f);
}

TEST(BodyHostCutover, WalkingLeavesTracksInTheWorld) {
    PlayedWorld world;
    ASSERT_NE(world.player(), nullptr);
    world.session().SetSimulatedTracesEnabled(true); // as every played world does
    const auto own = [&] {
        return std::ranges::count_if(world.session().GetTraceField().cells(), [](const auto& it) {
            return it.second.actor == Luminumbra::world::TraceActorKind::Player;
        });
    };
    world.Tick(60);
    const auto standing = own();
    world.Key(InputAction::MoveForward, true);
    world.Tick(60);
    world.Key(InputAction::MoveForward, false);
    EXPECT_GE(own(), standing + 3) << "two seconds of walking";
}

} // namespace

namespace {
// A root with a race table: two races a new player may begin as and one that is locked.
class RaceRoot {
public:
    RaceRoot()
        : m_dir("race-", ".root") {
        const auto table = m_dir.Path() / "data/common/game/races.json";
        std::filesystem::create_directories(table.parent_path());
        std::ofstream(table) << R"({"schema":"luminumbra.race_bodies.v1","races":{
            "lowhead":{"selectable":true,"eye_height_mm":1500},
            "dipsnout":{"selectable":true,"eye_height_mm":1620},
            "guest":{"eye_height_mm":1700}}})";
    }
    const std::filesystem::path& Path() const {
        return m_dir.Path();
    }

private:
    Luminumbra::TestSupport::ScopedTempFile m_dir;
};
} // namespace

TEST(PlayerRaceChoice, TheShippedTableLetsAPlayerBeginAsLowheadOrDipsnoutOnly) {
    Luminumbra::Client::PlayerRace race;
    std::vector<std::string> errors;
    ASSERT_TRUE(race.Load(LUMINUMBRA_SOURCE_ROOT, errors));
    auto startable = race.Startable();
    std::ranges::sort(startable);
    EXPECT_EQ(startable, (std::vector<std::string>{"dipsnout", "lowhead"}));
}

TEST(PlayerRaceChoice, ALockedOrUnknownRaceCannotBeChosen) {
    const RaceRoot root;
    Luminumbra::Client::PlayerRace race;
    std::vector<std::string> errors;
    ASSERT_TRUE(race.Load(root.Path(), errors));
    EXPECT_FALSE(race.TryChoose("guest")) << "it has an entry but is not selectable";
    EXPECT_FALSE(race.TryChoose("nobody"));
    EXPECT_TRUE(race.id().empty());
    EXPECT_TRUE(race.TryChoose("lowhead"));
    EXPECT_EQ(race.id(), "lowhead");
    EXPECT_FALSE(race.TryChoose("guest"));
    EXPECT_EQ(race.id(), "lowhead") << "a refused choice changes nothing";
    EXPECT_EQ(race.Body().eye_height_mm, 1500);
    EXPECT_TRUE(race.TryChoose("dipsnout"));
    EXPECT_EQ(race.Body().eye_height_mm, 1620);
}

// What a character screen calls: one step that chooses and keeps, and that changes nothing when
// either part fails.
TEST(PlayerRaceChoice, PickingChoosesAndKeepsInOneStepOrChangesNothing) {
    const RaceRoot root;
    const auto file = root.Path() / "user/player_character.json";
    Luminumbra::Client::PlayerRace race;
    std::vector<std::string> errors;
    ASSERT_TRUE(race.Load(root.Path(), errors));
    std::string error;
    EXPECT_FALSE(race.Pick("guest", file, error));
    EXPECT_FALSE(error.empty());
    EXPECT_TRUE(race.id().empty());
    EXPECT_FALSE(std::filesystem::exists(file));
    ASSERT_TRUE(race.Pick("dipsnout", file, error)) << error;
    EXPECT_EQ(race.id(), "dipsnout");
    Luminumbra::Client::PlayerRace later;
    ASSERT_TRUE(later.Load(root.Path(), errors));
    ASSERT_TRUE(later.ReadChoice(file, errors));
    EXPECT_EQ(later.id(), "dipsnout");
    // A file that cannot be written leaves the first choice in place.
    std::ofstream(root.Path() / "blocked") << "a file where a folder is needed";
    error.clear();
    EXPECT_FALSE(race.Pick("lowhead", root.Path() / "blocked/player_character.json", error));
    EXPECT_FALSE(error.empty());
    EXPECT_EQ(race.id(), "dipsnout");
}

TEST(PlayerRaceChoice, TheChoiceIsKeptWithThePlayerAndOnlyWhenItIsStillAllowed) {
    const RaceRoot root;
    const auto file = root.Path() / "user/player_character.json";
    Luminumbra::Client::PlayerRace first;
    std::vector<std::string> errors;
    ASSERT_TRUE(first.Load(root.Path(), errors));
    std::string error;
    EXPECT_FALSE(first.WriteChoice(file, error)) << "nothing is chosen yet";
    EXPECT_FALSE(error.empty());
    ASSERT_TRUE(first.TryChoose("dipsnout"));
    ASSERT_TRUE(first.WriteChoice(file, error)) << error;
    EXPECT_FALSE(std::filesystem::exists(std::filesystem::path(file).concat(".tmp")));

    Luminumbra::Client::PlayerRace second;
    ASSERT_TRUE(second.Load(root.Path(), errors));
    ASSERT_TRUE(second.ReadChoice(file, errors)) << (errors.empty() ? "" : errors.front());
    EXPECT_EQ(second.id(), "dipsnout");

    Luminumbra::Client::PlayerRace untouched;
    ASSERT_TRUE(untouched.Load(root.Path(), errors));
    EXPECT_TRUE(untouched.ReadChoice(root.Path() / "none.json", errors)) << "no file is no choice";
    EXPECT_TRUE(untouched.id().empty());

    for (const char* text : {R"({"schema":"luminumbra.player_character.v1","race":"guest"})",
                             R"({"schema":"luminumbra.player_character.v1","race":3})",
                             R"({"schema":"other","race":"lowhead"})",
                             "not json"}) {
        std::ofstream(file, std::ios::trunc) << text;
        errors.clear();
        EXPECT_FALSE(untouched.ReadChoice(file, errors)) << text;
        EXPECT_EQ(errors.size(), 1u) << text;
        EXPECT_TRUE(untouched.id().empty()) << text;
    }
}

// A body that a capture drives through the same input route as a pad. Red: the stance is never
// reached or is pressed back, the stick does not give the speed asked for, or the view does not
// turn to the angle asked for.
namespace {
using client::App::BodyShot;
using client::App::BodyShotDriver;
using client::App::BodyShotOptions;

std::optional<BodyShotOptions>
ParseShot(std::vector<std::string> arguments, std::string& error, int frames = 4) {
    arguments.insert(arguments.begin(), "client");
    std::vector<char*> argv;
    for (auto& argument : arguments)
        argv.push_back(argument.data());
    return client::App::ParseBodyShot(static_cast<int>(argv.size()), argv.data(), frames, error);
}

BodyShotOptions Shot(BodyShotOptions::Stance stance, float speed = 0.0f) {
    BodyShotOptions options;
    options.enabled = true;
    options.race = "default";
    options.stance = stance;
    options.speed = speed;
    return options;
}

// The frames of a capture: the shot drives before the ticks and the view follows after them.
class ShotRun {
public:
    explicit ShotRun(const BodyShotOptions& options) {
        shot_.Configure(options);
        world_.player()->Present(1.0f / 60.0f);
    }
    void Frames(int count) {
        const auto& race = luminumbra::game::DefaultRaceBody();
        for (int i = 0; i < count; ++i) {
            shot_.Drive(
                *world_.player(), world_.session(), world_.camera(), race.speeds_mm_s, 1.0 / 60.0);
            world_.Tick(2);
            world_.player()->Present(1.0f / 60.0f);
            shot_.Frame(*world_.player(), world_.camera(), race);
        }
    }
    bool Until(int limit, bool (*done)(const BodyShot&)) {
        for (int i = 0; i < limit; ++i) {
            if (shot_.driver() && done(shot_))
                return true;
            Frames(1);
        }
        return false;
    }
    float Speed() {
        const auto& v = world_.state().velocity_mm_s;
        return static_cast<float>(
                   std::hypot(static_cast<double>(v[0]), static_cast<double>(v[2]))) *
               0.001f;
    }
    PlayedWorld& world() {
        return world_;
    }
    BodyShot& shot() {
        return shot_;
    }

private:
    PlayedWorld world_;
    BodyShot shot_;
};

bool Settled(const BodyShot& shot) {
    return shot.driver()->Settled();
}
} // namespace

TEST(BodyShotOptions, ReadsTheFlagsAndRefusesWhatItCannotDo) {
    std::string error;
    const auto all =
        ParseShot({"--timelapse-body",          "dipsnout", "--timelapse-body-stance", "crawl",
                   "--timelapse-body-speed",    "1.25",     "--timelapse-body-view",   "outside",
                   "--timelapse-body-pitch",    "-45",      "--timelapse-body-yaw",    "90",
                   "--timelapse-body-distance", "4",        "--timelapse-body-angle",  "-30",
                   "--timelapse-body-place",    "wall",     "--timelapse-body-gap",    "0.5"},
                  error);
    if (!all)
        FAIL() << error;
    EXPECT_TRUE(all->enabled);
    EXPECT_EQ(all->race, "dipsnout");
    EXPECT_EQ(all->stance, BodyShotOptions::Stance::Crawl);
    EXPECT_FLOAT_EQ(all->speed, 1.25f);
    EXPECT_EQ(all->view, BodyShotOptions::View::Outside);
    EXPECT_FLOAT_EQ(all->pitch, -45.0f);
    EXPECT_FLOAT_EQ(all->yaw, 90.0f);
    EXPECT_FLOAT_EQ(all->distance, 4.0f);
    EXPECT_FLOAT_EQ(all->angle, -30.0f);
    EXPECT_EQ(all->place, BodyShotOptions::Place::Wall);
    EXPECT_FLOAT_EQ(all->gap, 0.5f);

    const auto plain = ParseShot({"--timelapse-body=lowhead"}, error);
    if (!plain)
        FAIL() << error;
    EXPECT_EQ(plain->race, "lowhead");
    EXPECT_EQ(plain->stance, BodyShotOptions::Stance::Stand);
    EXPECT_EQ(plain->view, BodyShotOptions::View::First);

    const auto off = ParseShot({}, error);
    if (!off)
        FAIL() << error;
    EXPECT_FALSE(off->enabled);

    const std::vector<std::vector<std::string>> refused = {
        {"--timelapse-body-stance", "crawl"}, // no --timelapse-body
        {"--timelapse-body"},                 // no race
        {"--timelapse-body", "lowhead", "--timelapse-body-stance", "sit"},
        {"--timelapse-body", "lowhead", "--timelapse-body-view", "above"},
        {"--timelapse-body", "lowhead", "--timelapse-body-place", "pit"},
        {"--timelapse-body", "lowhead", "--timelapse-body-speed", "9"},
        {"--timelapse-body", "lowhead", "--timelapse-body-speed", "fast"},
        {"--timelapse-body", "lowhead", "--timelapse-body-pitch", "-90"},
        {"--timelapse-body", "lowhead", "--timelapse-body-yaw", "181"},
        {"--timelapse-body", "lowhead", "--timelapse-body-distance", "0.5"},
        {"--timelapse-body", "lowhead", "--timelapse-body-gap", "1"}, // gap without a place
        {"--timelapse-body", "lowhead", "--timelapse-hearth"},
        {"--timelapse-body", "lowhead", "--cam-pos", "1,2,3"},
    };
    for (const auto& arguments : refused) {
        error.clear();
        EXPECT_FALSE(ParseShot(arguments, error)) << arguments.back();
        EXPECT_FALSE(error.empty()) << arguments.back();
    }
    error.clear();
    EXPECT_FALSE(ParseShot({"--timelapse-body", "lowhead"}, error, 0)); // no frames asked for
    EXPECT_NE(error.find("--timelapse-frames"), std::string::npos);
}

TEST(BodyShotDriver, TheStickGivesTheSpeedAskedForInTheStanceAskedFor) {
    const std::array<std::int32_t, 4> speeds{3600, 6000, 1800, 900};
    const auto pace = [&](BodyShotOptions::Stance stance, float speed) {
        return BodyShotDriver(Shot(stance, speed), speeds).PaceFor();
    };
    using Stance = BodyShotOptions::Stance;
    EXPECT_NEAR(pace(Stance::Stand, 1.25f).stick, 1.25f / 3.6f, 1e-4f);
    EXPECT_FALSE(pace(Stance::Stand, 1.25f).sprint);
    EXPECT_NEAR(pace(Stance::Stand, 3.6f).stick, 1.0f, 1e-4f);
    EXPECT_FALSE(pace(Stance::Stand, 3.6f).sprint);
    EXPECT_NEAR(pace(Stance::Stand, 6.0f).stick, 1.0f, 1e-4f);
    EXPECT_TRUE(pace(Stance::Stand, 6.0f).sprint); // above the walk, sprint is held
    EXPECT_NEAR(pace(Stance::Crouch, 0.9f).stick, 0.5f, 1e-4f);
    EXPECT_NEAR(pace(Stance::Crawl, 0.45f).stick, 0.5f, 1e-4f);
    EXPECT_FLOAT_EQ(pace(Stance::Stand, 0.0f).stick, 0.0f);
}

TEST(BodyShotDriver, PressesOncePerStageAndWaitsForTheBodyToAnswer) {
    const std::array<std::int32_t, 4> speeds{3600, 6000, 1800, 900};
    BodyShotDriver driver(Shot(BodyShotOptions::Stance::Crawl), speeds);
    const auto crouch = static_cast<std::size_t>(client::InputAction::Crouch);
    EXPECT_TRUE(driver.Step({0, 0.0f, 0.0f}, true).frame.pressed.test(crouch));
    // While the change runs another press would turn it round.
    for (int i = 0; i < 20; ++i)
        EXPECT_FALSE(driver.Step({0, 0.0f, 0.0f}, true).frame.pressed.test(crouch));
    // The body is down one stage: the second stage is a new press, and then it holds.
    EXPECT_TRUE(driver.Step({1, 0.0f, 0.0f}, true).frame.pressed.test(crouch));
    EXPECT_FALSE(driver.Step({1, 0.0f, 0.0f}, true).frame.pressed.test(crouch));
    EXPECT_FALSE(driver.StanceReached());
    EXPECT_FALSE(driver.Step({2, 0.0f, 0.0f}, true).frame.pressed.test(crouch));
    EXPECT_TRUE(driver.StanceReached());
}

TEST(BodyShotDriver, AStanceTheBodyNeverTakesIsGivenUpNotPressedBack) {
    const std::array<std::int32_t, 4> speeds{3600, 6000, 1800, 900};
    BodyShotDriver driver(Shot(BodyShotOptions::Stance::Crouch), speeds);
    int presses = 0;
    for (int i = 0; i < 400; ++i)
        presses +=
            driver.Step({0, 0.0f, 0.0f}, true)
                    .frame.pressed.test(static_cast<std::size_t>(client::InputAction::Crouch))
                ? 1
                : 0;
    EXPECT_EQ(presses, 1);
    EXPECT_TRUE(driver.StanceRefused());
}

TEST(BodyShotOutside, TheCameraStandsRoundTheBodyAtTheAngleAsked) {
    BodyShotOptions options = Shot(BodyShotOptions::Stance::Stand);
    options.distance = 3.0f;
    const glm::vec3 feet(10.0f, 5.0f, 20.0f);
    const glm::vec3 ahead(0.0f, 0.0f, -1.0f);
    options.angle = 90.0f; // the right side of a body that faces -z is +x
    auto pose = client::App::OutsidePose(options, feet, ahead, 0.9f);
    EXPECT_NEAR(pose.position.x, 13.0f, 1e-4f);
    EXPECT_NEAR(pose.position.z, 20.0f, 1e-4f);
    EXPECT_NEAR(pose.position.y, 5.9f, 1e-4f);
    EXPECT_NEAR(pose.target.y, 5.9f, 1e-4f);
    options.angle = 0.0f; // in front of the body
    pose = client::App::OutsidePose(options, feet, ahead, 0.9f);
    EXPECT_NEAR(pose.position.z, 17.0f, 1e-4f);
    options.angle = 180.0f; // behind it
    pose = client::App::OutsidePose(options, feet, ahead, 0.9f);
    EXPECT_NEAR(pose.position.z, 23.0f, 1e-4f);
    EXPECT_EQ(BodyShot{}.Role(), Luminumbra::Client::CharacterRole::Player);
    BodyShot outside;
    options.view = BodyShotOptions::View::Outside;
    outside.Configure(options);
    EXPECT_EQ(outside.Role(), Luminumbra::Client::CharacterRole::Visitor);
}

TEST(BodyShotSession, TheBodyReachesTheStanceThePadWayAndKeepsIt) {
    ShotRun run(Shot(BodyShotOptions::Stance::Crawl));
    run.Frames(30); // lands
    ASSERT_TRUE(run.Until(900, [](const BodyShot& shot) { return shot.driver()->StanceReached(); }))
        << "posture " << static_cast<int>(run.world().state().posture);
    EXPECT_EQ(run.world().state().posture, 2);
    run.Frames(60);
    EXPECT_EQ(run.world().state().posture, 2); // not pressed back up
    EXPECT_TRUE(run.world().player()->Grounded());
}

TEST(BodyShotSession, TheBodyWalksAndRunsAtTheSpeedAsked) {
    for (const float speed : {1.25f, 3.6f, 6.0f}) {
        ShotRun run(Shot(BodyShotOptions::Stance::Stand, speed));
        run.Frames(30);
        ASSERT_TRUE(run.Until(900, Settled)) << speed;
        // A run drains the stamina and the body drops to a walk when it is spent, so the speed
        // asked for is the fastest the body reaches while it lasts.
        float fastest = 0.0f;
        for (int frame = 0; frame < 150; ++frame) {
            run.Frames(1);
            fastest = std::max(fastest, run.Speed());
        }
        EXPECT_TRUE(run.shot().driver()->Moving()) << speed;
        EXPECT_NEAR(fastest, speed, speed * 0.12f) << speed;
    }
}

TEST(BodyShotSession, TheViewTurnsToThePitchAndYawAsked) {
    BodyShotOptions options = Shot(BodyShotOptions::Stance::Stand);
    options.pitch = -45.0f;
    options.yaw = 90.0f;
    ShotRun run(options);
    const float start_yaw = run.world().camera().Yaw;
    ASSERT_TRUE(run.Until(900, [](const BodyShot& shot) { return shot.driver()->ViewReached(); }));
    run.Frames(10);
    EXPECT_NEAR(run.world().camera().Pitch, -45.0f, 1.5f);
    float turned = run.world().camera().Yaw - start_yaw;
    turned = std::fmod(turned + 540.0f, 360.0f) - 180.0f;
    EXPECT_NEAR(turned, 90.0f, 2.5f);
}

TEST(BodyShotSession, AWallStopsABodyThatWalksAtIt) {
    const auto walk = [](BodyShotOptions::Place place) {
        BodyShotOptions options = Shot(BodyShotOptions::Stance::Stand, 1.25f);
        options.place = place;
        options.gap = 0.7f;
        ShotRun run(options);
        run.Frames(30);
        const auto before = run.world().state().position_mm;
        run.Frames(400);
        EXPECT_EQ(run.shot().built(), place != BodyShotOptions::Place::Open);
        const auto after = run.world().state().position_mm;
        const double dx = static_cast<double>(after[0] - before[0]);
        const double dz = static_cast<double>(after[2] - before[2]);
        return std::pair{std::hypot(dx, dz) * 0.001, static_cast<double>(run.Speed())};
    };
    const auto open = walk(BodyShotOptions::Place::Open);
    const auto wall = walk(BodyShotOptions::Place::Wall);
    EXPECT_GT(open.first, 6.0);   // walks on
    EXPECT_LT(wall.first, 0.7);   // halts short of the wall, built 0.7 m ahead of the body
    EXPECT_LT(wall.second, 0.05); // and stands there
}

// The owner hands its view to a plain callback, so no render pipeline is needed to see which
// entity the callback names and when it runs.
namespace {
struct ViewCalls {
    std::vector<entt::entity> owners;
};
void RecordView(void* target, entt::entity owner) {
    static_cast<ViewCalls*>(target)->owners.push_back(owner);
}
} // namespace

TEST(SceneSkeletonOwnerViews,
     TheViewIsDetachedForTheEntityThatBoundItWhenTheViewChangesOrIsReleased) {
    using Luminumbra::Client::App::SceneSkeletonOwner;
    entt::registry scene;
    luminumbra::animation::Skeleton skeleton;
    const auto life = std::make_shared<int>(0);
    ViewCalls first;
    ViewCalls second;
    const auto view = [&](ViewCalls& calls) {
        return SceneSkeletonOwner::ViewDetach{life, &calls, &RecordView};
    };
    SceneSkeletonOwner owner;
    const auto entity = owner.Bind(scene, "mesh", 0, &skeleton, nullptr, view(first));
    // The same view again for the kept entity: nothing is detached.
    EXPECT_EQ(owner.Bind(scene, "mesh", 0, &skeleton, nullptr, view(first)), entity);
    EXPECT_TRUE(first.owners.empty());
    // Another view for the kept entity: the old one is detached for that entity, once.
    EXPECT_EQ(owner.Bind(scene, "mesh", 0, &skeleton, nullptr, view(second)), entity);
    EXPECT_EQ(first.owners, std::vector<entt::entity>{entity});
    EXPECT_TRUE(second.owners.empty());
    // Release detaches the current view for the entity before the entity is destroyed.
    owner.Release();
    EXPECT_EQ(second.owners, std::vector<entt::entity>{entity});
    EXPECT_EQ(first.owners.size(), 1u);
    // A second release has nothing left to detach.
    owner.Release();
    EXPECT_EQ(second.owners.size(), 1u);
}
