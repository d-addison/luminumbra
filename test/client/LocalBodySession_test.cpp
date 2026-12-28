// The local player on the real session: one body in the roster, commands sealed inside the
// tick, and a camera and sounds that only read the committed states.
//
// Red: the player moves outside the session tick, leaves a second writer or a stale hook
// behind, steps in a scenario, or a sound consumer changes a tick. Green: the same input
// gives the same world with and without a listener.

#include "../authoring/GeneratedBodyRigs.h"
#include "../authoring/GeneratedRigSources.h"
#include "../support/CreatureStrike.h"
#include "../support/GameSessionTestWorld.h"
#include "../support/SessionBodyWorld.h"
#include "../support/UniqueTempPath.h"
#include "app/ActiveSession.h"
#include "app/BodyShot.h"
#include "app/DeveloperMode.h"
#include "app/FrameAudio.h"
#include "app/HandsPresentation.h"
#include "app/HeldDraws.h"
#include "app/KitGroundDraws.h"
#include "app/LocalBodySession.h"
#include "app/PlayerChoices.h"
#include "app/PlayerStandIns.h"
#include "app/PlayerVerbs.h"
#include "app/ProfileFlight.h"
#include "app/SessionExit.h"
#include "app/WorldKits.h"
#include "audio/WorldSounds.h"
#include "game/BipedRoster.h"
#include "game/CharacterModels.h"
#include "game/CharacterPack.h"
#include "game/GearDraws.h"
#include "game/OwnBody.h"
#include "game/PlayerRace.h"
#include "input/GamepadInput.h"
#include "luminumbra_common/animation/RigCompanion.h"
#include "luminumbra_common/animation/SkinnedMeshFormat.h"
#include "luminumbra_common/body/BipedGaits.h"
#include "luminumbra_common/body/BodyContinuation.h"
#include "luminumbra_common/body/BodyHands.h"
#include "luminumbra_common/body/Buoyancy.h"
#include "luminumbra_common/body/MeleeClock.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/core/FilesystemPath.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "luminumbra_common/game/ItemCatalogue.h"
#include "luminumbra_common/game/LiveCombat.h"
#include "luminumbra_common/game/SessionInput.h"
#include "luminumbra_common/game/ThrownItems.h"
#include "luminumbra_common/materials/PhysicalMaterial.h"
#include "luminumbra_common/systems/FarmingSystem.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/world/BodyHealth.h"
#include "luminumbra_common/world/BodyPacks.h"
#include "luminumbra_common/world/Residents.h"
#include "luminumbra_common/world/WorldContainers.h"
#include "player/BodyView.h"
#include "player/FreeCamera.h"
#include "player/SaveAnchor.h"
#include "rendering/Camera.h"
#include "rendering/Mesh.h"
#include "rendering/RenderPipeline.h"
#include "rendering/StaticCasters.h"
#include "rendering/rhi/StaticStore.h"
#include <set>
#include <tuple>
#include <utility>

#include <GLFW/glfw3.h>
#include <glm/gtc/type_ptr.hpp>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <numbers>
#include <optional>
#include <string>
#include <vector>

bool process_gltf_checked(const std::string& input_path, const std::string& output_path);

namespace {
namespace body = luminumbra::body;
namespace client = Luminumbra::Client;
namespace Support = Luminumbra::TestSupport;
using client::InputAction;
using client::App::LocalBodySession;
using Luminumbra::Rendering::Camera;

constexpr body::BodyKey kPlayer{body::BodyKind::Avatar, 1, 1};

// Items need a world with regions, which every normal world has.
struct Regions {
    bool enabled = false;
    std::filesystem::path load{}; // a saved state to continue
    std::shared_ptr<const luminumbra::game::ItemCatalogue> items{};
};

class PlayedWorld {
public:
    explicit PlayedWorld(
        LocalBodySession::Mode mode = LocalBodySession::Mode::Live,
        float height = 0.5f,
        const Regions& regions = {},
        const luminumbra::game::RaceBody& race = luminumbra::game::DefaultRaceBody(),
        bool allow_noclip = false,
        std::shared_ptr<const luminumbra::game::ItemCatalogue> items = {}) {
        jobs_.startup(1);
        session_ = std::make_unique<Luminumbra::world::GameSession>();
        session_->SetRootPath(root_.root_string());
        session_->SetJobSystem(&jobs_);
        if (regions.items)
            session_->SetItems(regions.items);
        if (regions.enabled)
            session_->SetActiveRegionsEnabled(true);
        if (items)
            session_->SetItems(std::move(items));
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
        player_ = LocalBodySession::Create(
            *session_, *camera_, std::nullopt, mode, error, race, allow_noclip);
        EXPECT_NE(player_, nullptr) << error;
        if (player_) {
            player_->Host().ApplyKeyBindings(config_);
            player_->Host().OnGate({.gameplay_allowed = true, .revision = 1});
        }
    }
    PlayedWorld(LocalBodySession::Mode mode,
                float height,
                const Regions& regions,
                const luminumbra::game::RaceBody& race,
                std::shared_ptr<const luminumbra::game::ItemCatalogue> items)
        : PlayedWorld(mode, height, regions, race, false, std::move(items)) {}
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
    state.medium = static_cast<std::uint8_t>(body::SurfaceMode::Wade);
    EXPECT_FALSE(client::OwnBody::MotionOf(state, profile).lying) << "wading stays upright";
    state.medium = static_cast<std::uint8_t>(body::SurfaceMode::Air);
    EXPECT_FALSE(client::OwnBody::MotionOf(state, profile).lying) << "jumping stays upright";
    state.medium = static_cast<std::uint8_t>(body::SurfaceMode::Swim);
    EXPECT_TRUE(client::OwnBody::MotionOf(state, profile).lying) << "a swimmer lies on the water";
}

TEST(WornGearTest, LookingDownShowsThePackUntilTheHandTakesItsContents) {
    using Luminumbra::world::ContainerItemTag;
    using Luminumbra::world::PackAct;
    using Result = Luminumbra::world::SessionActionResult;
    std::string error;
    const auto items = luminumbra::game::ItemCatalogue::Installed(
        Luminumbra::Filesystem::PathFromUtf8(LUMINUMBRA_SOURCE_ROOT), error);
    ASSERT_TRUE(items) << error;
    PlayedWorld world(LocalBodySession::Mode::Live,
                      0.5f,
                      {.enabled = true},
                      luminumbra::game::DefaultRaceBody(),
                      items);
    ASSERT_TRUE(world.player());
    world.Tick(60);
    for (int turn = 0; turn < 4; ++turn) {
        world.player()->Host().OnLook(0.0, -100000.0);
        world.Tick(10);
    }
    world.player()->Present(1.0f);
    ASSERT_TRUE(world.player()->View());
    ASSERT_LT(world.camera().Pitch, -80.0f);

    auto& session = world.session();
    auto* packs = session.Packs();
    ASSERT_NE(packs, nullptr);
    const client::OwnBody own;
    client::App::GearDraws gear;
    client::App::KitGroundDraws ground;
    client::App::HeldDraws held([&](std::uint32_t type) {
        return client::App::ItemModel(std::nullopt, items.get(), type);
    });
    const auto show = [&] {
        const auto& camera = world.camera();
        held.Update(client::App::HandsPresentation{}.Held(session, kPlayer, camera), ground);
        gear.Frame(held, packs, camera, world.player().get(), own, nullptr, session.GetRegistry());
        return held.AddTo(ground.Snapshot(&session.GetGroundObjects()));
    };
    EXPECT_FALSE(show());
    auto pack = packs->Of(kPlayer.id);
    pack.slots[0] = {"berries", 1};
    pack.slots[9] = {"log", 1};
    ASSERT_TRUE(packs->Set(kPlayer.id, pack));
    const auto worn = show();
    ASSERT_TRUE(worn);
    ASSERT_EQ(worn->draws.size(), 4u);
    EXPECT_EQ(packs->Of(kPlayer.id), pack);
    EXPECT_EQ(ground.size(), 0u);
    const auto& draws = worn->draws;
    for (const auto& draw : draws) {
        EXPECT_NO_THROW(Luminumbra::Rendering::Rhi::StaticScenes::validate_mesh(*draw.mesh));
        EXPECT_NO_THROW(Luminumbra::Rendering::Rhi::StaticScenes::validate_draw(draw));
        EXPECT_FALSE(draw.shadow_only);
        EXPECT_FALSE(draw.cast_shadow) << "no disembodied shadow without an installed body model";
    }
    EXPECT_TRUE(
        Luminumbra::Rendering::SelectStaticCasters(*worn, world.camera().Position, {40.0f, 16, 16})
            .empty());
    EXPECT_EQ(draws[0].key.node_id, "pouch");
    EXPECT_EQ(draws[1].key.node_id, "pack");
    EXPECT_EQ(draws[2].key.node_id, "log");
    EXPECT_EQ(draws[3].key.node_id, "straps");
    const auto visible = [&](const Luminumbra::Rendering::StaticDraw& draw) {
        const auto& camera = world.camera();
        const auto clip = glm::dmat4(camera.GetProjectionMatrix(1600, 900)) *
                          glm::dmat4(camera.GetViewMatrix()) * glm::make_mat4(draw.model.data());
        return std::ranges::any_of(draw.mesh->vertices, [&](const auto& vertex) {
            const auto point = clip * glm::dvec4(glm::make_vec3(vertex.position.data()), 1.0);
            return point.w > camera.GetNearPlane() && std::abs(point.x) < point.w &&
                   std::abs(point.y) < point.w;
        });
    };
    EXPECT_TRUE(visible(draws[0]));
    EXPECT_TRUE(visible(draws[2]));
    const auto pouch = draws[0].model;
    const auto log = draws[2].model;
    ASSERT_EQ(packs->Use(kPlayer, {PackAct::Arrange, 0, 1, ContainerItemTag("berries")}),
              Result::Done);
    ASSERT_EQ(packs->Use(kPlayer, {PackAct::Arrange, 9, 10, ContainerItemTag("log")}),
              Result::Done);
    ASSERT_EQ(show(), worn) << "the same parts only moved";
    EXPECT_NE(draws[0].model, pouch);
    EXPECT_NE(draws[2].model, log);
    EXPECT_EQ(draws[2].model[12], draws[3].model[12]);

    ASSERT_EQ(packs->Use(kPlayer, {PackAct::Hold, 10, 0, ContainerItemTag("log")}), Result::Done);
    world.Tick(2);
    ASSERT_NE(session.HeldItemOf(kPlayer), nullptr);
    const auto id = std::to_string(session.HeldItemOf(kPlayer)->id);
    const auto hand = show();
    ASSERT_TRUE(hand);
    ASSERT_EQ(hand->draws.size(), 2u);
    EXPECT_EQ(hand->draws.front().key.instance_id, "held_" + id);
    EXPECT_EQ(hand->draws.back().key.node_id, "pouch");
    world.Key(InputAction::Grab, true);
    world.Tick(3);
    world.Key(InputAction::Grab, false);
    world.Tick(3);
    const auto dropped = show();
    ASSERT_TRUE(dropped);
    ASSERT_EQ(dropped->draws.size(), 2u);
    EXPECT_EQ(dropped->draws.front().key.instance_id, "ground_" + id);
    EXPECT_EQ(dropped->draws.back().key.node_id, "pouch");
    ASSERT_EQ(packs->Use(kPlayer, {PackAct::Hold, 1, 0, ContainerItemTag("berries")}),
              Result::Done);
    world.Tick(2);
    const auto empty = show();
    ASSERT_TRUE(empty);
    ASSERT_EQ(empty->draws.size(), 2u);
    EXPECT_EQ(empty->draws.front().key.instance_id, "ground_" + id);
    EXPECT_TRUE(empty->draws.back().key.instance_id.starts_with("held_"));
}

// The whole way from the keys to the ground and back, in a world of one's own.
TEST(LocalBodyHands, SavingWhileDeadRestoresProneWithTheSameItemAndNoNoclip) {
    PlayedWorld world(LocalBodySession::Mode::Live, 0.5f, {.enabled = true});
    ASSERT_NE(world.player(), nullptr);
    world.Tick(30);
    world.player()->Present(1.0f / 60.0f);
    const auto at = world.camera().Position + world.camera().Front * 1.0f;
    const auto id = world.session().SpawnGroundObject(7, at, 0, 0);
    ASSERT_NE(id, 0u);
    world.Tick();
    ASSERT_NO_FATAL_FAILURE(world.PickUp(id));
    auto& session = world.session();
    auto health = session.Health()->Find(1)->health;
    health.health = 1;
    health.cost = Luminumbra::world::DeathCost::Keep;
    ASSERT_TRUE(session.Health()->Set(1, health));
    const auto feet = session.BodyRoster().Find(kPlayer)->ledger.state().position_mm;
    ASSERT_TRUE(Luminumbra::TestSupport::VisitAndStrike(
        session,
        {.creature = 900,
         .target = kPlayer,
         .from_mm = {feet[0], feet[1] + 800, feet[2] + 1200},
         .at_mm = {feet[0], feet[1] + 1000, feet[2] + 200},
         .mass_g = 2000,
         .closing_mm_s = 5000}));
    world.Tick(3);
    const auto down = session.Health()->Find(1)->health.down_ticks;
    ASSERT_GT(down, 0u);
    EXPECT_FALSE(world.player()->Host().ToggleNoclip());
    const auto save = world.root() / "dead";
    ASSERT_TRUE(session.SaveWorldStateTo(save));
    PlayedWorld again(LocalBodySession::Mode::Live, 0.5f, {.enabled = true, .load = save});
    ASSERT_NE(again.player(), nullptr);
    ASSERT_EQ(again.session().Health()->Find(1)->health.down_ticks, down);
    const auto& state = again.session().BodyRoster().Find(kPlayer)->ledger.state();
    EXPECT_EQ(state.posture, 2u);
    EXPECT_LT(state.stamina, 10000u);
    EXPECT_FALSE(again.player()->Host().ToggleNoclip());
    ASSERT_NE(again.session().HeldItemOf(kPlayer), nullptr);
    EXPECT_EQ(again.session().HeldItemOf(kPlayer)->id, id);
    EXPECT_EQ(again.session().GetGroundObjects().find(id), nullptr);
    again.Tick(2);
    EXPECT_EQ(again.session().BodyRoster().Find(kPlayer)->ledger.state().posture, 2u);
}

TEST(LocalBodyHands, ProneWallAdjacentRestoreChecksActualCameraYaw) {
    PlayedWorld world(LocalBodySession::Mode::Live, 0.5f, {.enabled = true});
    ASSERT_NE(world.player(), nullptr);
    world.Tick(30);
    world.player()->Present(1.0f / 60.0f);
    const auto at = world.camera().Position + world.camera().Front * 1.0f;
    const auto id = world.session().SpawnGroundObject(7, at, 0, 0);
    ASSERT_NE(id, 0u);
    world.Tick();
    ASSERT_NO_FATAL_FAILURE(world.PickUp(id));
    auto& session = world.session();
    auto health = session.Health()->Find(1)->health;
    health.health = 1;
    health.cost = Luminumbra::world::DeathCost::Keep;
    ASSERT_TRUE(session.Health()->Set(1, health));
    const auto feet_mm = session.BodyRoster().Find(kPlayer)->ledger.state().position_mm;
    ASSERT_TRUE(Luminumbra::TestSupport::VisitAndStrike(
        session,
        {.creature = 900,
         .target = kPlayer,
         .from_mm = {feet_mm[0], feet_mm[1] + 800, feet_mm[2] + 1200},
         .at_mm = {feet_mm[0], feet_mm[1] + 1000, feet_mm[2] + 200},
         .mass_g = 2000,
         .closing_mm_s = 5000}));
    world.Tick(3);
    ASSERT_GT(session.Health()->Find(1)->health.down_ticks, 0u);
    const auto saved_mm = session.BodyRoster().Find(kPlayer)->ledger.state().position_mm;
    const glm::vec3 feet(static_cast<float>(saved_mm[0]) / 1000.0f,
                         static_cast<float>(saved_mm[1]) / 1000.0f,
                         static_cast<float>(saved_mm[2]) / 1000.0f);
    const auto save = world.root() / "dead-wall";
    ASSERT_TRUE(session.SaveWorldStateTo(save));

    const auto try_restore = [&](float wall_dz, float camera_yaw, std::int32_t* out_yaw) -> bool {
        Luminumbra::TestSupport::HeadlessRoot scratch;
        Luminumbra::JobSystem jobs;
        jobs.startup(1);
        auto restored = std::make_unique<Luminumbra::world::GameSession>();
        restored->SetRootPath(scratch.root_string());
        restored->SetJobSystem(&jobs);
        restored->SetActiveRegionsEnabled(true);
        std::string error;
        EXPECT_TRUE(restored->RegisterPlayModules(error)) << error;
        EXPECT_TRUE(restored->CreateWorld("Local body", "1337", "default"));
        EXPECT_TRUE(restored->LoadWorldStateFrom(save));
        EXPECT_TRUE(restored->GetWorldSystem()->EnsureSurfaceReadyNear(
            feet, restored->GetPhysicsSystem(), 1, 1));
        body::SolidDescriptor wall;
        wall.key = {42, 1, 0};
        wall.center = {feet.x, feet.y + 2.0f, feet.z + wall_dz};
        wall.half_extents = {1.0f, 2.0f, 0.05f};
        EXPECT_TRUE(restored->GetPhysicsSystem()->register_collision_solid(wall));
        Camera camera(client::Player::SavedSpawnAnchorForFeet(feet));
        camera.Yaw = camera_yaw;
        auto player =
            LocalBodySession::Create(*restored, camera, feet, LocalBodySession::Mode::Live, error);
        const bool ok = player != nullptr;
        if (ok && out_yaw)
            *out_yaw = restored->BodyRoster().Find(kPlayer)->ledger.state().yaw;
        player.reset();
        restored.reset();
        return ok;
    };

    // Wall at +0.25 m in +Z: facing -Z (-90 deg) projects the held item away from the wall
    // and must succeed; facing +Z (+90 deg) projects it into the wall and must be refused.
    std::int32_t yaw = 0;
    EXPECT_TRUE(try_restore(0.30f, -90.0f, &yaw));
    EXPECT_EQ(yaw, 180 * 256);
    EXPECT_FALSE(try_restore(0.30f, 90.0f, nullptr));

    // Wall at -0.25 m in -Z: facing -Z (-90 deg) projects the held item into the wall and
    // must be refused (formerly admitted by checking yaw 0); facing +Z (+90 deg) succeeds.
    EXPECT_FALSE(try_restore(-0.30f, -90.0f, nullptr));
    EXPECT_TRUE(try_restore(-0.30f, 90.0f, &yaw));
    EXPECT_EQ(yaw, 0);
}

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

TEST(LocalBodyHands, OnlyFreshUnconflictedGamepadPressesSpendSeeds) {
    using namespace Luminumbra::Client::Input;
    struct Pad final : IGamepadBackend {
        GamepadRawState state;
        const char* Name() const override {
            return "scripted";
        }
        GamepadRawState Poll() override {
            return state;
        }
    } backend;
    backend.state.connected = true;
    backend.state.device_id = 0;
    GamepadInput pad(backend);
    std::string error;
    auto items = luminumbra::game::ItemCatalogue::ForGame(LUMINUMBRA_SOURCE_ROOT, error);
    ASSERT_NE(items, nullptr) << error;
    PlayedWorld world(LocalBodySession::Mode::Live, 0.5f, {.enabled = true, .items = items});
    ASSERT_NE(world.player(), nullptr);
    auto& session = world.session();
    auto& host = world.player()->Host();
    const auto step = [&](bool rb, bool y) {
        backend.state.buttons.set(static_cast<std::size_t>(GamepadButton::RightBumper), rb);
        backend.state.buttons.set(static_cast<std::size_t>(GamepadButton::Y), y);
        host.ApplyGamepadFrame(pad.Poll({.gameplay_allowed = true, .revision = 1}), 0.016);
        client::App::DispatchSeedDrops(host, session, world.camera().Front);
        return session.GetFarmingController().seeds;
    };
    EXPECT_EQ(step(false, false), 5);
    EXPECT_EQ(step(false, true), 5);
    EXPECT_EQ(step(true, true), 5);
    EXPECT_EQ(step(true, false), 5);
    EXPECT_EQ(step(true, true), 4);
    for (int i = 0; i < 3; ++i) {
        EXPECT_EQ(step(false, true), 4);
        EXPECT_EQ(step(true, true), 4);
    }
    EXPECT_EQ(step(true, false), 4);
    EXPECT_EQ(step(true, true), 3);
    EXPECT_EQ(step(true, false), 3);
    auto conflicting = Luminumbra::Client::Input::GamepadBindings::Defaults();
    conflicting.Bind(InputAction::Pack, GamepadButton::Y, GamepadButton::RightBumper);
    pad.SetBindings(conflicting);
    // SetBindings quarantines buttons already held; release and re-press the modifier.
    EXPECT_EQ(step(false, false), 3);
    EXPECT_EQ(step(true, false), 3);
    EXPECT_EQ(step(true, true), 3);
    EXPECT_TRUE(host.DeviceHeld(InputAction::Pack));
    EXPECT_EQ(session.GetGroundObjects().size(), 2u);
}

TEST(LocalBodyHands, TheLastSeedSpaceSurvivesPickupAndReload) {
    std::string error;
    auto items = luminumbra::game::ItemCatalogue::ForGame(LUMINUMBRA_SOURCE_ROOT, error);
    ASSERT_NE(items, nullptr) << error;
    PlayedWorld world(LocalBodySession::Mode::Live, 0.5f, {.enabled = true, .items = items});
    ASSERT_NE(world.player(), nullptr);
    auto& session = world.session();
    world.Tick(30);
    world.player()->Present(1.0f / 60.0f);
    const auto drop = [&] {
        return session.DropFarmingSeed(world.player()->Host().GetPosition(), world.camera().Front);
    };
    const auto id = drop();
    ASSERT_NE(id, 0u);
    ASSERT_TRUE(session.GiveGroundItem(kPlayer, id));
    world.Tick(3);
    ASSERT_NE(session.HeldItemOf(kPlayer), nullptr);
    ASSERT_EQ(session.HeldItemOf(kPlayer)->id, id);

    // Fill the shared file budget with pending notifications. One seed and a spawn event
    // still fit, but a second seed would take the space needed to save the hand.
    auto& bus = session.GetSimulationEventBus();
    const luminumbra::simulation::SimulationEvent event{
        session.GetSimulationTickCount(), 0, bus.next_sequence(), "ground.spawned", {}};
    constexpr auto target = Luminumbra::world::GroundObjectStore::kMaxFileBytes - 468;
    const auto used = bus.pending_bytes("ground.spawned") + bus.pending_bytes("ground.despawned") +
                      event.canonical_size() + 1;
    ASSERT_LT(used, target);
    bus.publish(event.tick, event.topic, std::string(target - used, 'x'));
    EXPECT_EQ(drop(), 0u);
    EXPECT_EQ(session.GetFarmingController().seeds, 4);
    const auto save = world.root() / "seed-in-hand";
    ASSERT_TRUE(session.SaveWorldStateTo(save));

    // An impossible snapshot must fail before replacing the good one.
    auto& custody = session.BodyCustody();
    const auto duplicate = custody.front();
    custody.push_back(duplicate);
    EXPECT_FALSE(session.SaveWorldStateTo(save));
    custody.pop_back();

    PlayedWorld again(
        LocalBodySession::Mode::Live, 0.5f, {.enabled = true, .load = save, .items = items});
    ASSERT_NE(again.player(), nullptr);
    again.Tick(3);
    ASSERT_NE(again.session().HeldItemOf(kPlayer), nullptr);
    EXPECT_EQ(again.session().HeldItemOf(kPlayer)->id, id);
    EXPECT_EQ(again.session().GetGroundObjects().find(id), nullptr);
    EXPECT_EQ(again.session().GetFarmingController().seeds, 4);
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

TEST(LocalBodyHands, ReceivingAnItemEquipsOnceWithoutASecondPickUp) {
    PlayedWorld world(LocalBodySession::Mode::Live, 0.5f, {.enabled = true});
    ASSERT_NE(world.player(), nullptr);
    world.Tick(30);
    world.player()->Present(1.0f / 60.0f);
    client::App::HandsPresentation hands;
    const client::App::KitGroundDraws parts;
    const auto hear = [&] {
        return hands.Update(world.session(), world.player()->Profile(), parts);
    };
    EXPECT_TRUE(hear().empty());
    const auto id = world.session().SpawnGroundObject(7, world.camera().Position, 0, 0);
    ASSERT_NE(id, 0u);
    ASSERT_TRUE(world.session().GiveGroundItem(kPlayer, id));
    world.Tick();
    const auto received = hear();
    ASSERT_EQ(received.size(), 1u);
    EXPECT_EQ(received.front().event, "item_equip");
    EXPECT_NE(received.front().event_id, 0u);
    EXPECT_TRUE(hear().empty());
    world.Tick();
    EXPECT_TRUE(hear().empty());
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

TEST(LocalBodyHands, GrabTargetsAndTakesAWaitingDropAtCapacity) {
    Support::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    Luminumbra::world::SessionPlayers players;
    std::vector<Luminumbra::World::PlayerAvatar> avatars;
    const auto session = Support::SessionBodyWorld(root.root_string(), jobs, players);
    session->ConfigureOwnerContinuation(avatars, 0, false, false);
    const auto tick = [&](Luminumbra::Net::SessionTickRecord record = {}) {
        record.tick = session->GetSimulationTickCount() + 1;
        return Support::AdvanceSession(*session, avatars, players, record);
    };
    const auto eye = Support::StandingEye(*session, 100.0f, 100.0f);
    ASSERT_TRUE(tick({.tick = 0, .events = {Support::Arrival(kPlayer.id, eye)}, .inputs = {}}));
    for (int i = 0; i < 10; ++i)
        ASSERT_TRUE(tick());

    const float y = session->GetWorldSystem()->GetTerrainHeightAt(100.4f, 100.4f);
    const auto ground = session->SpawnGroundObject(7, {100.4f, y, 100.4f}, 0, 0);
    ASSERT_NE(ground, 0u);
    ASSERT_NO_FATAL_FAILURE(Support::FillGroundAndQueue(*session, players, ground, 0));
    const auto& drops = session->WaitingDrops();
    ASSERT_EQ(drops.size(), Luminumbra::world::SessionActions::kMaxOutstanding);
    const auto first = drops.front();
    ASSERT_LT(ground, first.id);
    Camera camera(eye);
    camera.Front = glm::normalize(glm::vec3(first.x_mm, first.y_mm, first.z_mm) * 0.001f - eye);
    WatchedBody remote(*session);
    std::string error;
    auto guest = LocalBodySession::CreateRemote(*session, camera, remote, error);
    ASSERT_NE(guest, nullptr) << error;
    luminumbra::core::SystemConfig config;
    auto& host = guest->Host();
    host.ApplyKeyBindings(config);
    host.OnGate({.gameplay_allowed = true, .revision = 1});

    // Follow sets the target that the next key press captures. Retries rotate the stack.
    ASSERT_TRUE(tick());
    ASSERT_TRUE(guest->Follow());
    ASSERT_EQ(session->GroundPickupRoom(), 0u);
    ASSERT_FALSE(drops.empty());
    ASSERT_NE(drops.front().id, first.id);
    EXPECT_TRUE(client::App::HandsPresentation{}.Held(*session, kPlayer, camera).empty());
    remote.polls.clear();
    host.ProcessKeyInput(host.key(InputAction::Grab), GLFW_PRESS);
    ASSERT_TRUE(tick());
    ASSERT_TRUE(guest->Follow());
    host.ProcessKeyInput(host.key(InputAction::Grab), GLFW_RELEASE);
    ASSERT_FALSE(remote.polls.empty());
    const auto& poll = remote.polls.back();
    ASSERT_EQ(poll.edges.size(), 1u);
    const auto& edge = poll.edges.front();
    ASSERT_EQ(edge.verb_namespace, body::verbs::kHandling);
    ASSERT_EQ(edge.verb, body::verbs::kGrab);
    ASSERT_EQ(edge.direction, body::EdgeDirection::Down);
    ASSERT_EQ(edge.target, luminumbra::game::GroundItemKey(first.id));

    // Deliver the emitted poll through normal session input without editing its target.
    body::BodyIntentV1 command;
    ASSERT_NE(remote.Body(), nullptr);
    ASSERT_EQ(luminumbra::ai::SealLocalInput(
                  guest->Profile(), remote.Body()->ledger.state(), poll, command),
              luminumbra::ai::WishStatus::Ready);
    const auto bytes = Luminumbra::world::EncodeSessionIntents({&command, 1});
    ASSERT_FALSE(bytes.empty());
    ASSERT_TRUE(tick({.tick = 0, .events = {}, .inputs = {{kPlayer.id, bytes}}}));
    ASSERT_EQ(session->BodyCustody().size(), 1u);
    ASSERT_NE(session->HeldItemOf(kPlayer), nullptr);
    EXPECT_EQ(*session->HeldItemOf(kPlayer), first);
    EXPECT_EQ(drops.size(), Luminumbra::world::SessionActions::kMaxOutstanding - 1);
    EXPECT_EQ(std::ranges::count(drops, first.id, &Luminumbra::world::GroundObject::id), 0);
    EXPECT_NE(session->GetGroundObjects().find(ground), nullptr);
    EXPECT_EQ(session->GroundPickupRoom(), 0u);
    EXPECT_TRUE(players.actions().ItemsFit(*session));
}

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

    // Flying would leave the body behind. The joined game's rule stands even in developer mode.
    const client::App::ScopedDeveloperMode developer;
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

TEST(BodyHostCutover, RemoteThrowCancelSurvivesKeyboardTapWithRenumberedEdges) {
    class RemoteHandsBody final : public client::App::RemoteBody {
    public:
        explicit RemoteHandsBody(const body::BodyState& initial)
            : entry_(std::in_place, initial, body::SweepShapeSet{}) {}

        void Set(const body::BodyState& state) {
            entry_.emplace(state, body::SweepShapeSet{});
        }
        const body::BodyEntry* Body() const override {
            return entry_ ? &*entry_ : nullptr;
        }
        bool Active() const override {
            return true;
        }
        void Act(const body::PollInput& poll) override {
            polls.push_back(poll);
            next += static_cast<std::uint32_t>(poll.edges.size());
        }
        std::uint32_t NextEdge() const override {
            return next;
        }
        Look Unapplied() const override {
            return {};
        }

        std::uint32_t next = 41;
        std::vector<body::PollInput> polls;

    private:
        std::optional<body::BodyEntry> entry_;
    };

    PlayedWorld world;
    ASSERT_NE(world.player(), nullptr);
    world.Tick(2);
    body::BodyState state = world.state();
    body::HandState hands;
    hands.object = {body::BodyKind::Other, 9, 1};
    hands.grab = body::kHeldBeforeFirstPress;
    ASSERT_TRUE(body::BodyHands::Write(world.player()->Profile(), hands, state));

    RemoteHandsBody remote(state);
    Camera camera(glm::vec3(0.0f));
    std::string error;
    auto guest = LocalBodySession::CreateRemote(world.session(), camera, remote, error);
    ASSERT_NE(guest, nullptr) << error;
    luminumbra::core::SystemConfig config;
    guest->Host().ApplyKeyBindings(config);
    guest->Host().OnGate({.gameplay_allowed = true, .revision = 1});

    const auto step = [&] {
        ++state.tick;
        ASSERT_TRUE(body::BodyHands::Write(guest->Profile(), hands, state));
        remote.Set(state);
        ASSERT_TRUE(guest->Follow());
    };

    ASSERT_NO_FATAL_FAILURE(step());
    ASSERT_EQ(remote.next, 41u);

    client::Input::GamepadFrame pad;
    pad.connected = true;
    pad.held.set(static_cast<std::size_t>(InputAction::Throw));
    pad.pressed = pad.held;
    guest->Host().ApplyGamepadFrame(pad, 0.016);
    ASSERT_NO_FATAL_FAILURE(step());
    ASSERT_EQ(remote.next, 42u);

    // Disconnect while charging, then tap keyboard Throw before the remote host confirms edge 41.
    guest->Host().ApplyGamepadFrame({}, 0.016);
    guest->Host().ProcessKeyInput(guest->Host().key(InputAction::Throw), GLFW_PRESS);
    guest->Host().ProcessKeyInput(guest->Host().key(InputAction::Throw), GLFW_RELEASE);
    ASSERT_NO_FATAL_FAILURE(step());
    ASSERT_EQ(remote.next, 43u);

    remote.polls.clear();
    hands.charge = 41;
    hands.ticks = 1; // a charge always has its ticks
    ASSERT_NO_FATAL_FAILURE(step());

    std::vector<body::BodyEdge> module_edges;
    for (const auto& poll : remote.polls) {
        for (const auto& edge : poll.edges) {
            if (edge.verb_namespace == body::verbs::kModule)
                module_edges.push_back(edge);
        }
    }
    ASSERT_EQ(module_edges.size(), 1u);
    EXPECT_EQ(module_edges.front().verb, static_cast<std::uint8_t>(body::HandVerb::CancelCharge));
    EXPECT_EQ(module_edges.front().addressed, 41u);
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
    plan.module_digest = body::Sha256Hex(body::kBipedMovementPolicy);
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

// Fault: an ordinary single-player run (no --developer) can leave its body and fly, through
// the console command or a pad press, because the local session's gate was always open.
TEST(BodyHostCutover, FreeFlightIsForDeveloperModeOnly) {
    PlayedWorld world;
    ASSERT_NE(world.player(), nullptr);
    world.Tick(60);
    auto& host = world.player()->Host();
    EXPECT_FALSE(client::App::DeveloperModeDeclared()); // Off until a run declares it.
    EXPECT_FALSE(host.ToggleNoclip());
    EXPECT_FALSE(host.Detached());
    EXPECT_TRUE(world.player()->Walking());
    {
        const client::App::ScopedDeveloperMode developer;
        EXPECT_TRUE(host.ToggleNoclip());
        EXPECT_TRUE(host.Detached());
        EXPECT_TRUE(host.ToggleNoclip()); // Land again.
    }
    EXPECT_FALSE(client::App::DeveloperModeDeclared());
    EXPECT_FALSE(host.ToggleNoclip());
}

// Fault: the developer gate stops --profile-fly from moving the camera, so the moving-hitch gate
// measures a standing camera and still passes. A profiling flight must move without --developer,
// and an ordinary run (no declaration) must not.
TEST(BodyHostCutover, ProfileFlightMovesWithoutDeveloperMode) {
    PlayedWorld world;
    ASSERT_NE(world.player(), nullptr);
    world.Tick(60);
    auto& host = world.player()->Host();
    ASSERT_FALSE(client::App::DeveloperModeDeclared());

    host.ProfileFly(0.25f, {1, 0, 0});
    EXPECT_FALSE(host.Detached()); // No declaration: nothing moves.

    const client::App::ScopedProfileFlight flight;
    const auto before = world.camera().Position;
    host.ProfileFly(0.25f, {1, 0, 0});
    EXPECT_TRUE(host.Detached());
    EXPECT_GT(world.camera().Position.x, before.x + 1.0f);
    // The profiling run does not hand the player's free flight over.
    EXPECT_FALSE(client::App::DeveloperModeDeclared());
    EXPECT_FALSE(host.ToggleNoclip());
}

TEST(BodyHostCutover, ProfileFlightRequiresQaAndCannotSaveTheCamera) {
    const auto factory = client::ScenarioHarness::GetScenarioRunnerFactory();
    ASSERT_NE(factory, nullptr);
    char name[] = "client";
    char option[] = "--profile-fly";
    char duration[] = "22";
    char* argv[]{name, option, duration};
    for (const bool qa : {false, true}) {
        const auto flight = client::AdmitProfileFlight(qa ? factory : nullptr, 3, argv);
        ASSERT_EQ(flight.refused, !qa);
        ASSERT_EQ(flight.seconds, 22.0);
        PlayedWorld world(LocalBodySession::Mode::Live,
                          0.5f,
                          {.enabled = true},
                          luminumbra::game::DefaultRaceBody(),
                          flight.allow_noclip);
        ASSERT_NE(world.player(), nullptr);
        auto& host = world.player()->Host();
        const auto camera = world.camera().Position;
        const auto spawn = world.session().GetMetadata().spawnPoint;
        host.ProfileFly(0.25f, {1, 0, 0});
        EXPECT_EQ(host.Detached(), qa);
        EXPECT_EQ(world.camera().Position, camera + glm::vec3(qa ? 3.75f : 0.0f, 0, 0));
        const bool allowed = flight.SessionPersistenceAllowed(false, 0, false, false);
        EXPECT_FALSE(allowed);
        const auto play = client::AdmitProfileFlight(factory, 1, argv);
        EXPECT_TRUE(play.SessionPersistenceAllowed(false, 0, false, false));
        client::SaveSessionOnExit(
            &world.session(),
            allowed,
            [&] {
                ADD_FAILURE() << "flight must not change the next spawn";
                world.session().SetSpawnPoint(host.SavedSpawnAnchor());
            },
            [] { ADD_FAILURE() << "flight must not publish a save"; });
        EXPECT_EQ(world.session().GetMetadata().spawnPoint, spawn);
    }
}

TEST(BodyHostCutover, Callers) {
    PlayedWorld world(
        LocalBodySession::Mode::Live, 0.5f, {}, luminumbra::game::DefaultRaceBody(), true);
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
    namespace audio = client::Audio;
    PlayedWorld heard;
    PlayedWorld silent;
    ASSERT_NE(heard.player(), nullptr);
    ASSERT_NE(silent.player(), nullptr);
    const auto materials = Luminumbra::Materials::PhysicalMaterialRegistry::LoadFile(
        LUMINUMBRA_SOURCE_ROOT "/data/common/physical_materials.json");
    std::ifstream events(LUMINUMBRA_SOURCE_ROOT "/data/audio/sound_events.json");
    audio::SoundMixerConfig config;
    config.library =
        audio::SoundLibrary::Parse(std::string(std::istreambuf_iterator<char>(events), {}));
    std::vector<float> tone(2400);
    for (std::size_t i = 0; i < tone.size(); ++i)
        tone[i] = 0.1f * std::sin(static_cast<float>(i) * 0.1f);
    config.decoder = [tone](const std::string&, audio::SoundClip& clip) {
        clip.samples = tone;
        return true;
    };
    audio::SoundMixer mixer(std::move(config));
    mixer.Clips().Wait();
    audio::SoundGaps gaps;
    const client::App::WorldKits kits;
    bool audible = false;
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
        for (const auto& id : sounds.fade)
            audio::RejectBodyEvent(mixer, id);
        for (const auto& event : sounds.play) {
            const auto& [x, y, z] = event.position_mm;
            const glm::vec3 at = glm::vec3(x, y, z) / 1000.0f;
            mixer.SetListener({.position = at + glm::vec3(0, 1.6f, 0)});
            const auto ground =
                client::App::ContactGround(*heard.session().GetWorldSystem(), kits, at, {}, 1.0f);
            for (const auto& sound : audio::BodyEventSounds(event, ground, at)) {
                ASSERT_TRUE(audio::SendWorldSound(&mixer, &materials, sound, gaps));
            }
        }
        mixer.Update(1.0f / 30.0f);
        std::array<float, 3200> stereo{};
        mixer.MixInto(stereo);
        ASSERT_TRUE(
            std::ranges::all_of(stereo, [](float sample) { return std::isfinite(sample); }));
        audible |= std::ranges::any_of(stereo, [](float sample) { return sample != 0.0f; });
        ASSERT_EQ(heard.state(), silent.state()) << "tick " << tick;
    }
    EXPECT_TRUE(audible);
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
        : PlayerFigure(Rig())
        , m_mesh(std::move(mesh))
        , m_set(set)
        , m_scale(scale) {
        m_pelvis.joint = 0;
        m_spine.joint = 1;
    }
    const std::string& mesh() const override {
        return m_mesh;
    }
    std::int32_t textureSet() const override {
        return m_set;
    }
    float scale() const override {
        return m_scale;
    }
    bool SupportsActions() const override {
        return true;
    }
    void Prepare(client::App::FigurePlay& play, luminumbra::animation::Pose&) const override {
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
        out = luminumbra::animation::MakeBindPose(skeleton());
        out.joints[0].translation[0] = motion.speed;
        out.joints[1].rotation[0] = std::sin(0.5f * motion.pitch);
        out.joints[1].rotation[3] = std::cos(0.5f * motion.pitch);
    }
    void RemoveMounts() {
        m_pelvis.joint = m_spine.joint = -1;
    }
    mutable std::size_t preparations = 0;
    mutable std::size_t posedActions = 0;
    mutable client::App::FigureMotion last;

private:
    std::string m_mesh;
    std::int32_t m_set;
    float m_scale;
    static luminumbra::animation::Skeleton Rig() {
        luminumbra::animation::Skeleton rig;
        rig.joints.resize(2);
        rig.joints[1].parentIndex = 0;
        return rig;
    }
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
    const auto walkValues = std::to_array<float>({0, 0, 0, 1, 0, 0.0871557f, 0, 0.9961947f});
    const auto swingValues = std::to_array<float>({0, 0, 0, 1, 0, 0.5f, 0, 0.8660254f});
    const auto returnValues = std::to_array<float>({0, -0.5f, 0, 0.8660254f, 0, 0, 0, 1});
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

TEST(PlayerStandInsTest, ResidentsUseSeparateSkinsAndWalkBetweenCommittedPoses) {
    using luminumbra::animation::AnimationPlayerComponent;
    using Luminumbra::Components::SkinnedMeshComponent;
    using Luminumbra::Components::TransformComponent;
    using Luminumbra::world::Resident;
    std::array people{Resident{.id = 1, .pack = "one", .position_mm = {1000, 2000, 0}},
                      Resident{.id = 2, .pack = "two", .position_mm = {3000, 2000, 0}}};
    RecordingFigure one("one.lmesh", 5, 1.0f), two("two.lmesh", 8, 1.1f);
    const auto resolve = [&](std::string_view pack) {
        return pack == "one" ? &one : &two;
    };
    client::App::PlayerStandIns figures;
    entt::registry scene;
    constexpr float dt = 1.0f / body::kTickDivisor;
    figures.UpdateResidents(scene, people, 1, dt, dt, resolve);
    ASSERT_EQ(figures.size(), 2u);
    EXPECT_FLOAT_EQ(one.last.speed, 0.0f);
    people.front().position_mm[2] += 100;
    figures.UpdateResidents(scene, people, 3, dt, dt, resolve);
    EXPECT_NEAR(one.last.speed, 1.5f, 0.001f);
    EXPECT_FLOAT_EQ(two.last.speed, 0.0f);
    figures.UpdateResidents(scene, people, 3, 0, dt, resolve);
    auto view = scene.view<SkinnedMeshComponent, TransformComponent, AnimationPlayerComponent>();
    int count = 0;
    for (auto entity : view) {
        ++count;
        const auto& tf = view.get<TransformComponent>(entity);
        const auto& model = tf.position.x == 1.0f ? one : two;
        const auto& mesh = view.get<SkinnedMeshComponent>(entity);
        EXPECT_EQ(mesh.meshPath, model.mesh());
        EXPECT_EQ(mesh.textureSet, model.textureSet());
        EXPECT_FLOAT_EQ(tf.position.z, &model == &one ? 0.1f : 0.0f);
        EXPECT_EQ(view.get<AnimationPlayerComponent>(entity).palette.size(), 32u);
        EXPECT_EQ(view.get<AnimationPlayerComponent>(entity).skeleton, &model.skeleton());
    }
    EXPECT_EQ(count, 2);
    figures.UpdateResidents(scene, {}, 4, dt, dt, resolve);
    EXPECT_EQ(figures.size(), 0u);
    EXPECT_TRUE(scene.view<SkinnedMeshComponent>().empty());
}

namespace {
void VerifyWornGearMeshBudget(const Luminumbra::Rendering::StaticDrawSnapshot& drawn) {
    ASSERT_EQ(drawn.draws.size(), 1u + client::App::GearDraws::kMaxDraws);
    EXPECT_EQ(drawn.draws.front().key.instance_id, "ground_2");
    std::size_t triangles = 0;
    for (std::size_t i = 1; i < drawn.draws.size(); ++i) {
        const auto& draw = drawn.draws[i];
        EXPECT_EQ(draw.key.instance_id, "worn_2");
        ASSERT_TRUE(draw.mesh);
        triangles += draw.mesh->indices.size() / 3;
        EXPECT_GT(glm::determinant(glm::make_mat3(draw.normal.data())), 0.0);
        EXPECT_NO_THROW(Luminumbra::Rendering::Rhi::StaticScenes::validate_mesh(*draw.mesh));
        EXPECT_NO_THROW(Luminumbra::Rendering::Rhi::StaticScenes::validate_draw(draw));
        EXPECT_FALSE(draw.shadow_only);
        EXPECT_TRUE(draw.cast_shadow);
    }
    EXPECT_GT(triangles, 0u);
    EXPECT_LE(triangles, client::App::GearDraws::kMaxTriangles);
}

void VerifyWornGearClearanceAndCasters(Camera& camera,
                                       const Luminumbra::Rendering::StaticDrawSnapshot& drawn,
                                       const client::App::HeldDraws::Draws& resting,
                                       const auto& show) {
    camera.Position = glm::vec3(glm::make_vec3(drawn.draws[1].model.data() + 12));
    const auto close = show();
    ASSERT_TRUE(close);
    EXPECT_TRUE(std::ranges::none_of(close->draws, [](const auto& draw) {
        return !draw.shadow_only && draw.key.node_id == "pouch";
    })) << "pouch hides from the near eye";
    const auto closePouch = std::ranges::find_if(
        close->draws, [](const auto& draw) { return draw.key.node_id == "pouch"; });
    ASSERT_NE(closePouch, close->draws.end());
    EXPECT_TRUE(closePouch->shadow_only);
    EXPECT_TRUE(closePouch->cast_shadow) << "near-eye clearance keeps the cast shadow";
    camera.Position = glm::vec3(glm::make_vec3(drawn.draws[3].model.data() + 12));
    const auto beside = show();
    ASSERT_TRUE(beside);
    EXPECT_EQ(beside, close) << "camera clearance flips shadow_only without rebuilding the list";
    const auto visibleCount = static_cast<std::size_t>(
        std::ranges::count_if(beside->draws, [](const auto& draw) { return !draw.shadow_only; }));
    ASSERT_EQ(visibleCount, 2u) << "the log and its straps leave the eye view together";
    const auto besidePouch = std::ranges::find_if(beside->draws, [](const auto& draw) {
        return !draw.shadow_only && draw.key.node_id == "pouch";
    });
    ASSERT_NE(besidePouch, beside->draws.end());
    const auto casters =
        Luminumbra::Rendering::SelectStaticCasters(*beside, camera.Position, {40.0f, 32, 32});
    std::size_t casterInstances = 0;
    for (const auto& group : casters)
        casterInstances += group.models.size();
    EXPECT_EQ(casterInstances, beside->draws.size()) << "all worn parts still cast shadows";
    camera.Position = {2.0f + static_cast<float>(client::App::GearDraws::kRange), 0.0f, 0.0f};
    EXPECT_NE(show(), resting);
    camera.Position.x += 0.01f;
    EXPECT_EQ(show(), resting);
}
} // namespace

TEST(WornGearTest, AFullStandInPackIsBoundedAndLeavesTheGroundAlone) {
    using client::App::GearDraws;
    constexpr body::BodyKey other{body::BodyKind::Avatar, 2, 1};
    constexpr body::BodyKey neighbour{body::BodyKind::Avatar, 3, 1};
    const Luminumbra::TestSupport::HeadlessRoot root;
    entt::registry scene;
    body::BodyRegistry roster;
    body::BodyState state;
    for (const auto key : {kPlayer, other, neighbour}) {
        state.key = key;
        state.position_mm[0] += 1000;
        ASSERT_TRUE(roster.Add(body::BodyEntry(state, {})));
    }
    client::App::PlayerStandIns players;
    std::string error;
    ASSERT_TRUE(players.Prepare(root.path(), error)) << error;
    players.Update(scene, roster, kPlayer, 0.0f, 1.0f / 30.0f);
    ASSERT_EQ(players.size(), 2u);
    const client::OwnBody own;
    Camera camera(glm::vec3(0.0f));
    Luminumbra::world::BodyPacks packs;
    Luminumbra::world::GroundObjectStore lying;
    ASSERT_TRUE(lying.insert({.id = other.id, .type = 1}));
    client::App::KitGroundDraws ground;
    client::App::HeldDraws held(nullptr);
    GearDraws gear;
    held.Lay(lying, camera.Position, ground);
    const auto resting = ground.Snapshot(&lying);
    ASSERT_TRUE(resting);
    const auto show = [&] {
        gear.Frame(held, &packs, camera, nullptr, own, &players, scene);
        return held.AddTo(ground.Snapshot(&lying));
    };
    auto full = packs.Of(other.id);
    for (auto& stack : full.slots)
        stack = {"berries", 20};
    full.slots.back() = {"log", 4};
    ASSERT_TRUE(packs.Set(kPlayer.id, full));
    EXPECT_EQ(show(), resting) << "the local player has no stand-in";
    ASSERT_TRUE(packs.Set(other.id, full));
    const auto drawn = show();
    ASSERT_TRUE(drawn);
    ASSERT_NO_FATAL_FAILURE(VerifyWornGearMeshBudget(*drawn));
    EXPECT_EQ(show(), drawn);
    EXPECT_EQ(ground.Snapshot(&lying), resting);
    EXPECT_EQ(packs.Of(other.id), full);

    const auto pouch = drawn->draws[1].model;
    const auto log = drawn->draws[3].model;
    auto looking = roster.Find(other)->ledger.state();
    looking.pitch = -60 * 256;
    ++looking.tick;
    ASSERT_TRUE(roster.Remove(other));
    ASSERT_TRUE(roster.Add(body::BodyEntry(looking, {})));
    players.Update(scene, roster, kPlayer, 0.0f, 1.0f / 30.0f);
    ASSERT_EQ(show(), drawn);
    EXPECT_EQ(drawn->draws[1].model, pouch) << "only the head turned";
    EXPECT_EQ(drawn->draws[3].model, log);

    --full.slots.front().count;
    --full.slots.back().count;
    ASSERT_TRUE(packs.Set(other.id, full));
    ASSERT_EQ(show(), drawn);
    EXPECT_LT(drawn->draws[1].model[10], pouch[10]);
    EXPECT_GT(drawn->draws[3].model[14], log[14]);
    EXPECT_EQ(drawn->draws[3].model[14], drawn->draws[4].model[14]);

    auto second = packs.Of(neighbour.id);
    second.slots[0] = {"stone", 1};
    ASSERT_TRUE(packs.Set(neighbour.id, second));
    const auto both = show();
    ASSERT_TRUE(both);
    ASSERT_EQ(both->draws.size(), 2u + GearDraws::kMaxDraws);
    EXPECT_EQ(both->draws.back().key.instance_id, "worn_3");
    EXPECT_EQ(both->draws.back().key.node_id, "pouch");
    second.slots[0] = {};
    ASSERT_TRUE(packs.Set(neighbour.id, second));
    ASSERT_NO_FATAL_FAILURE(VerifyWornGearClearanceAndCasters(camera, *drawn, resting, show));
    camera.Position = glm::vec3(0.0f);
    EXPECT_NE(show(), resting);
    ASSERT_TRUE(roster.Remove(other));
    players.Update(scene, roster, kPlayer, 0.0f, 1.0f / 30.0f);
    EXPECT_EQ(show(), resting) << "the body left before its pack";
}

TEST(WornGearTest, VisitorGearFollowsTheCurrentRootAndSpine) {
    constexpr body::BodyKey other{body::BodyKind::Avatar, 2, 1};
    constexpr float step = 1.0f / 30.0f;
    entt::registry scene;
    body::BodyRegistry roster;
    body::BodyState state;
    state.key = other;
    state.position_mm[0] = 2000;
    ASSERT_TRUE(roster.Add(body::BodyEntry(state, {})));
    RecordingFigure model("visitor.lmesh", 0, 1.2f);
    OneFigure source;
    source.figure = &model;
    client::App::PlayerStandIns players;
    players.UseFigures(&source);
    players.Update(scene, roster, kPlayer, 0.0f, step);

    Luminumbra::world::BodyPacks packs;
    auto pack = packs.Of(other.id);
    pack.slots[0] = {"stone", 1};
    pack.slots[1] = {"log", 1};
    ASSERT_TRUE(packs.Set(other.id, pack));
    const Camera camera(glm::vec3(0.0f));
    const client::OwnBody own;
    client::App::HeldDraws held(nullptr);
    client::App::GearDraws gear;
    const auto show = [&] {
        gear.Frame(held, &packs, camera, nullptr, own, &players, scene);
        return held.AddTo({});
    };
    const auto before = show();
    ASSERT_TRUE(before);
    ASSERT_EQ(before->draws.size(), 4u);
    for (const auto& draw : before->draws)
        EXPECT_NO_THROW(Luminumbra::Rendering::Rhi::StaticScenes::validate_draw(draw));
    const auto belt = before->draws[0].model;
    const auto bounds = before->draws[0].world_bounds;
    EXPECT_NEAR(belt[12], 2.0 + 1.2 * 0.11, 1e-5);
    ASSERT_TRUE(roster.Remove(other));
    ++state.tick;
    state.position_mm[0] += 100;
    state.pitch = 30 * 256;
    ASSERT_TRUE(roster.Add(body::BodyEntry(state, {})));
    players.Update(scene, roster, kPlayer, 0.5f * step, step);
    ASSERT_EQ(show(), before);
    EXPECT_NEAR(before->draws[0].model[12] - belt[12], 1.2 * 3.0, 1e-4);
    EXPECT_NEAR(before->draws[1].model[6], 1.2 * 0.5, 1e-5);
    players.Update(scene, roster, kPlayer, 0.5f * step, step);
    ASSERT_EQ(show(), before);
    const auto& pouch = before->draws[0];
    const auto& back = before->draws[1];
    const double shift = 0.05 + 1.2 * 3.0;
    EXPECT_NEAR(pouch.model[12] - belt[12], shift, 1e-4);
    EXPECT_NEAR(pouch.world_bounds.minimum[0] - bounds.minimum[0], shift, 1e-4);
    EXPECT_NEAR(pouch.model[6], 0.0, 1e-5);
    EXPECT_NEAR(back.model[6], 1.2 * 0.5, 1e-5) << "only the spine pitched";
    EXPECT_NEAR(before->draws[2].model[6], 1.2 * std::sin(glm::radians(-12.0)), 1e-5);
    pack.slots[1] = {};
    ASSERT_TRUE(packs.Set(other.id, pack));
    const auto remaining = show();
    ASSERT_TRUE(remaining);
    ASSERT_EQ(remaining->draws.size(), 1u);
    EXPECT_EQ(remaining->draws.front().key.node_id, "pouch");
    pack.slots[0] = {};
    ASSERT_TRUE(packs.Set(other.id, pack));
    EXPECT_FALSE(show());
}

TEST(WornGearTest, StancesAndMediaKeepGearUnshearedAboveGroundAndMatched) {
    using client::App::GearDraws;
    constexpr body::BodyKey other{body::BodyKind::Avatar, 2, 1};
    const Luminumbra::TestSupport::HeadlessRoot root;
    entt::registry scene;
    client::App::PlayerStandIns players;
    std::string error;
    ASSERT_TRUE(players.Prepare(root.path(), error)) << error;
    const client::OwnBody own;
    const Camera camera(glm::vec3(0.0f, 1.5f, -4.0f));
    Luminumbra::world::BodyPacks packs;
    auto pack = packs.Of(other.id);
    pack.slots[0] = {"berries", 20};
    pack.slots[1] = {"log", 1};
    ASSERT_TRUE(packs.Set(other.id, pack));

    const auto checkOrthogonal = [](const Luminumbra::Rendering::StaticDraw& draw,
                                    const char* label) {
        EXPECT_NO_THROW(Luminumbra::Rendering::Rhi::StaticScenes::validate_draw(draw)) << label;
        const glm::dmat3 linear(glm::make_mat4(draw.model.data()));
        const glm::dvec3 a = glm::normalize(linear[0]);
        const glm::dvec3 b = glm::normalize(linear[1]);
        const glm::dvec3 c = glm::normalize(linear[2]);
        EXPECT_NEAR(glm::dot(a, b), 0.0, 1e-5) << label << " " << draw.key.node_id;
        EXPECT_NEAR(glm::dot(a, c), 0.0, 1e-5) << label << " " << draw.key.node_id;
        EXPECT_NEAR(glm::dot(b, c), 0.0, 1e-5) << label << " " << draw.key.node_id;
        if (draw.key.node_id == "log" || draw.key.node_id == "straps") {
            EXPECT_NEAR(glm::length(linear[0]), 1.0, 1e-5) << label << " " << draw.key.node_id;
            EXPECT_NEAR(glm::length(linear[1]), 1.0, 1e-5) << label << " " << draw.key.node_id;
            EXPECT_NEAR(glm::length(linear[2]), 1.0, 1e-5) << label << " " << draw.key.node_id;
        }
    };

    using SnapshotPtr = std::shared_ptr<const Luminumbra::Rendering::StaticDrawSnapshot>;
    const auto evalInto =
        [&](std::uint8_t posture, body::SurfaceMode mode, const char* label, SnapshotPtr& result) {
            body::BodyRegistry roster;
            body::BodyState state;
            state.key = other;
            state.tick = 1;
            state.position_mm = {2000, 0, 0};
            state.yaw = 45 * 256;
            state.posture = posture;
            state.medium = static_cast<std::uint8_t>(mode);
            ASSERT_TRUE(roster.Add(body::BodyEntry(state, {})));
            players.Forget();
            scene.clear();
            players.Update(scene, roster, kPlayer, 0.0f, 1.0f / 30.0f);

            const glm::mat4 rootMat =
                glm::translate(glm::mat4(1.0f), glm::vec3(2.0f, 0.0f, 0.0f)) *
                glm::rotate(glm::mat4(1.0f), glm::radians(45.0f), glm::vec3(0.0f, 1.0f, 0.0f));
            const auto localTorso = own.Torso(rootMat, state);
            std::optional<client::App::FigureTorso> remoteTorso;
            players.ForEachTorso(
                scene,
                [&](const body::BodyKey&, const client::App::FigureTorso& t) { remoteTorso = t; });
            if (!remoteTorso)
                FAIL() << label;
            for (int col = 0; col < 4; ++col)
                for (int row = 0; row < 4; ++row)
                    EXPECT_NEAR(localTorso.model[col][row], remoteTorso->model[col][row], 1e-4f)
                        << label;
            EXPECT_NEAR(localTorso.pelvis.bind.y, remoteTorso->pelvis.bind.y, 1e-5f) << label;
            EXPECT_NEAR(localTorso.spine.bind.y, remoteTorso->spine.bind.y, 1e-5f) << label;

            client::App::HeldDraws held(nullptr);
            GearDraws gear;
            gear.Frame(held, &packs, camera, nullptr, own, &players, scene);
            const auto snap = held.AddTo({});
            ASSERT_TRUE(snap) << label;
            ASSERT_EQ(snap->draws.size(), 4u) << label;
            for (const auto& draw : snap->draws) {
                checkOrthogonal(draw, label);
                EXPECT_GE(draw.world_bounds.minimum[1], 0.0) << label << " " << draw.key.node_id;
            }
            result = snap;
        };
    const auto evalCase = [&](std::uint8_t posture, body::SurfaceMode mode, const char* label) {
        SnapshotPtr result;
        evalInto(posture, mode, label, result);
        return result;
    };

    const auto stand = evalCase(0, body::SurfaceMode::Dry, "stand_dry");
    const auto jump = evalCase(0, body::SurfaceMode::Air, "jump_air");
    const auto wade = evalCase(0, body::SurfaceMode::Wade, "wade");
    if (HasFatalFailure())
        return;
    // Jumping and wading stay upright, identical to dry standing.
    for (std::size_t i = 0; i < 4u; ++i) {
        EXPECT_NEAR(jump->draws[i].model[13], stand->draws[i].model[13], 1e-4);
        EXPECT_NEAR(wade->draws[i].model[13], stand->draws[i].model[13], 1e-4);
    }

    const auto crouch = evalCase(1, body::SurfaceMode::Dry, "crouch_dry");
    const auto crouchJump = evalCase(1, body::SurfaceMode::Air, "crouch_air");
    const auto crouchWade = evalCase(1, body::SurfaceMode::Wade, "crouch_wade");
    if (HasFatalFailure())
        return;
    EXPECT_LT(crouch->draws[0].model[13], stand->draws[0].model[13] - 0.2);
    EXPECT_GT(crouch->draws[0].model[13], 0.5);
    for (std::size_t i = 0; i < 4u; ++i) {
        EXPECT_NEAR(crouchJump->draws[i].model[13], crouch->draws[i].model[13], 1e-4);
        EXPECT_NEAR(crouchWade->draws[i].model[13], crouch->draws[i].model[13], 1e-4);
    }

    const auto prone = evalCase(2, body::SurfaceMode::Dry, "prone");
    const auto swim = evalCase(0, body::SurfaceMode::Swim, "swim");
    const auto crouchSwim = evalCase(1, body::SurfaceMode::Swim, "crouch_swim");
    if (HasFatalFailure())
        return;
    // Prone and swim lay flat identically, and crouch+swim does not squash the flat body.
    for (std::size_t i = 0; i < 4u; ++i) {
        EXPECT_NEAR(swim->draws[i].model[13], prone->draws[i].model[13], 1e-4);
        EXPECT_NEAR(crouchSwim->draws[i].model[13], prone->draws[i].model[13], 1e-4);
    }
}

TEST(WornGearTest, DrawCapPrioritizesWorldHeldAndNearestWearersAndValidatesMatrices) {
    using client::App::GearDraws;
    using client::App::HeldDraws;
    using Luminumbra::Rendering::StaticDraw;
    using Luminumbra::Rendering::StaticDrawSnapshot;

    const std::array boxes{client::App::StandInBox{{}, {0.1f, 0.1f, 0.1f}}};
    const auto baseMesh = client::App::StandInMesh("cap/mesh", boxes);
    const auto baseMat = client::App::StandInMaterial(
        "cap/mat", {0.5, 0.5, 0.5}, 0.8, Luminumbra::Rendering::StaticGrain::Unset);
    StaticDraw proto = client::App::StandInDraw("box", baseMesh, baseMat);
    proto.normal = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    proto.world_bounds = {{-0.1, -0.1, -0.1}, {0.1, 0.1, 0.1}};

    const auto makeWorld = [&](std::size_t count) {
        auto snap = std::make_shared<StaticDrawSnapshot>();
        snap->revision = 1;
        snap->draws.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            auto draw = proto;
            draw.key.instance_id = "world";
            draw.key.primitive_index = static_cast<std::uint32_t>(i);
            snap->draws.push_back(std::move(draw));
        }
        return snap;
    };

    // Far player joins before near player; nearest player must win the limited budget.
    constexpr body::BodyKey farBody{body::BodyKind::Avatar, 10, 1};
    constexpr body::BodyKey nearBody{body::BodyKind::Avatar, 11, 1};
    const Luminumbra::TestSupport::HeadlessRoot root;
    entt::registry scene;
    body::BodyRegistry roster;
    {
        body::BodyState s;
        s.key = farBody;
        s.position_mm = {15000, 0, 0};
        ASSERT_TRUE(roster.Add(body::BodyEntry(s, {})));
        s.key = nearBody;
        s.position_mm = {2000, 0, 0};
        ASSERT_TRUE(roster.Add(body::BodyEntry(s, {})));
    }
    client::App::PlayerStandIns players;
    std::string error;
    ASSERT_TRUE(players.Prepare(root.path(), error)) << error;
    players.Update(scene, roster, kPlayer, 0.0f, 1.0f / 30.0f);

    Luminumbra::world::BodyPacks packs;
    auto full = packs.Of(farBody.id);
    full.slots[0] = {"berries", 2};
    full.slots[1] = {"log", 1};
    ASSERT_TRUE(packs.Set(farBody.id, full));
    ASSERT_TRUE(packs.Set(nearBody.id, full));

    const Camera camera(glm::vec3(0.0f));
    const client::OwnBody own;
    client::App::KitGroundDraws ground;
    HeldDraws held(nullptr);
    GearDraws gear;

    // 5 slots left: 1 held item + 4 draws for the nearest wearer; far wearer is dropped cleanly.
    const auto worldTight = makeWorld(HeldDraws::kDrawLimit - 5);
    held.Update({{.id = 77, .type = 1, .position = {1.0, 1.0, 1.0}}}, ground);
    gear.Frame(held, &packs, camera, nullptr, own, &players, scene);
    const auto tight = held.AddTo(worldTight);
    ASSERT_TRUE(tight);
    ASSERT_EQ(tight->draws.size(), HeldDraws::kDrawLimit);
    EXPECT_EQ(tight->draws[HeldDraws::kDrawLimit - 5].key.instance_id, "held_77");
    for (std::size_t i = HeldDraws::kDrawLimit - 4; i < HeldDraws::kDrawLimit; ++i) {
        EXPECT_EQ(tight->draws[i].key.instance_id, "worn_11") << "nearest wearer wins";
        EXPECT_NO_THROW(Luminumbra::Rendering::Rhi::StaticScenes::validate_draw(tight->draws[i]));
    }
    // Warm frame movement at the cap must reuse the snapshot without overflowing or crashing.
    held.Update({{.id = 77, .type = 1, .position = {1.5, 1.0, 1.0}}}, ground);
    gear.Frame(held, &packs, camera, nullptr, own, &players, scene);
    const auto movedTight = held.AddTo(worldTight);
    ASSERT_EQ(movedTight, tight);
    EXPECT_EQ(movedTight->draws.size(), HeldDraws::kDrawLimit);
    EXPECT_NEAR(movedTight->draws[HeldDraws::kDrawLimit - 5].model[12], 1.5, 1e-6);

    // Full world at kDrawLimit and above kDrawLimit: held and worn never overflow kDrawLimit.
    const auto worldCap = makeWorld(HeldDraws::kDrawLimit);
    const auto atCap = held.AddTo(worldCap);
    ASSERT_TRUE(atCap);
    EXPECT_EQ(atCap->draws.size(), HeldDraws::kDrawLimit);
    held.Update({{.id = 77, .type = 1, .position = {2.0, 1.0, 1.0}}}, ground);
    const auto movedCap = held.AddTo(worldCap);
    ASSERT_EQ(movedCap, atCap);
    EXPECT_EQ(movedCap->draws.size(), HeldDraws::kDrawLimit);
    const auto oversized = makeWorld(HeldDraws::kDrawLimit + 3);
    const auto overCap = held.AddTo(oversized);
    ASSERT_TRUE(overCap);
    EXPECT_TRUE(overCap->draws.empty()) << "one oversized placement cannot be split";
    EXPECT_EQ(held.AddTo(oversized), overCap);

    HeldDraws emptyHands(nullptr);
    const auto partial = makeWorld(HeldDraws::kDrawLimit + 3);
    for (auto it = partial->draws.end() - 5; it != partial->draws.end(); ++it)
        it->key.instance_id = "tail";
    const auto prefix = emptyHands.AddTo(partial);
    ASSERT_TRUE(prefix);
    ASSERT_EQ(prefix->draws.size(), HeldDraws::kDrawLimit - 2);
    EXPECT_EQ(prefix->draws.back().key.instance_id, "world");
    EXPECT_EQ(emptyHands.AddTo(partial), prefix);
    EXPECT_EQ(partial->draws.size(), HeldDraws::kDrawLimit + 3);

    // Only 2 slots left: held item takes 1, 4-draw outfit is not split.
    const auto noSplit = held.AddTo(makeWorld(HeldDraws::kDrawLimit - 2));
    ASSERT_TRUE(noSplit);
    EXPECT_EQ(noSplit->draws.size(), HeldDraws::kDrawLimit - 1);
    EXPECT_EQ(noSplit->draws.back().key.instance_id, "held_77");

    // Hard wearer cap: more than kMaxWearers players yields only the nearest kMaxWearers.
    {
        body::BodyRegistry crowd;
        Luminumbra::world::BodyPacks crowdPacks;
        for (std::uint64_t i = 0; i < GearDraws::kMaxWearers + 6; ++i) {
            body::BodyState s;
            s.key = {body::BodyKind::Avatar, 100 + i, 1};
            // Reverse distance order so later joiners are closer.
            const std::int64_t distMm =
                static_cast<std::int64_t>((GearDraws::kMaxWearers + 6 - i) * 400);
            s.position_mm = {distMm, 0, 0};
            ASSERT_TRUE(crowd.Add(body::BodyEntry(s, {})));
            auto p = crowdPacks.Of(s.key.id);
            p.slots[0] = {"berries", 1};
            ASSERT_TRUE(crowdPacks.Set(s.key.id, p));
        }
        entt::registry crowdScene;
        client::App::PlayerStandIns crowdPlayers;
        ASSERT_TRUE(crowdPlayers.Prepare(root.path(), error)) << error;
        crowdPlayers.Update(crowdScene, crowd, kPlayer, 0.0f, 1.0f / 30.0f);
        HeldDraws crowdHeld(nullptr);
        GearDraws crowdGear;
        crowdGear.Frame(crowdHeld, &crowdPacks, camera, nullptr, own, &crowdPlayers, crowdScene);
        const auto capped = crowdHeld.AddTo({});
        ASSERT_TRUE(capped);
        ASSERT_EQ(capped->draws.size(), GearDraws::kMaxWearers);
        std::set<std::string> expected;
        for (std::size_t i = 0; i < GearDraws::kMaxWearers; ++i)
            expected.insert("worn_" + std::to_string(106 + i));
        for (const auto& draw : capped->draws)
            EXPECT_EQ(expected.erase(draw.key.instance_id), 1u);
        EXPECT_TRUE(expected.empty());
    }

    // HeldDraws::Wear guards null model, singular/NaN matrices, mirrored winding, and duplicate
    // IDs.
    HeldDraws direct(nullptr);
    const auto partA = std::make_shared<const StaticDraw>(proto);
    auto protoB = proto;
    protoB.key.node_id = "extra";
    const auto partB = std::make_shared<const StaticDraw>(protoB);
    direct.BeginWear();
    direct.Wear(5, nullptr, glm::dmat4(1.0));
    direct.Wear(5, partA, glm::scale(glm::dmat4(1.0), glm::dvec3(0.0)));
    glm::dmat4 nanMat(1.0);
    nanMat[3][0] = std::numeric_limits<double>::quiet_NaN();
    direct.Wear(5, partA, nanMat);
    const glm::dmat4 mirrored = glm::scale(glm::dmat4(1.0), glm::dvec3(-1.0, 1.0, 1.0));
    direct.Wear(5, partA, mirrored);
    direct.Wear(6, partA, glm::dmat4(1.0));
    // Non-contiguous duplicate body 5 and duplicate node key on body 6 must not create duplicates.
    direct.Wear(6, partA, glm::dmat4(1.0));
    direct.Wear(5, partB, glm::dmat4(1.0));
    const auto checked = direct.AddTo({});
    ASSERT_TRUE(checked);
    ASSERT_EQ(checked->draws.size(), 2u);
    EXPECT_TRUE(checked->draws[0].reverse_front_face) << "mirrored matrix flips front face";
    EXPECT_FALSE(checked->draws[1].reverse_front_face);
    std::set<std::tuple<std::string, std::string, std::uint32_t>> keys;
    for (const auto& draw : checked->draws) {
        EXPECT_NO_THROW(Luminumbra::Rendering::Rhi::StaticScenes::validate_draw(draw));
        EXPECT_TRUE(
            keys.emplace(draw.key.instance_id, draw.key.node_id, draw.key.primitive_index).second);
    }
}

TEST(WornGearTest, ShownLocalKitDrivesBothMountsAndRetiresOnSwap) {
    using luminumbra::animation::AnimationPlayerComponent;
    PlayedWorld world;
    world.Tick(60);
    auto& player = *world.player();
    player.Present(1.0f);
    ASSERT_TRUE(player.Walking() && player.View());
    const auto pack = world.root() / "tester";
    std::filesystem::create_directories(pack);
    Luminumbra::BodyKitFixture::WriteAnimatedBiped(pack, {"idle"});
    ASSERT_TRUE(process_gltf_checked((pack / "rig.gltf").string(), (pack / "rig.lmesh").string()));
    std::filesystem::remove(pack / "rig.gltf");
    std::filesystem::remove(pack / "rig.body_rig_source.json");
    std::ofstream(pack / client::kCharacterPackFile)
        << R"({"schema":"luminumbra.character_pack.v1","race":"tester","scale":1.25,)"
        << R"("roles":{"player":{"kit":"rig.body_rig.manifest.json"}}})";
    client::CharacterModels models;
    std::vector<std::string> errors;
    ASSERT_TRUE(models.LoadPack(pack, luminumbra::game::RaceBodies{}, errors))
        << (errors.empty() ? "" : errors.front());
    const auto* figure = models.Find("tester", client::CharacterRole::Player);
    ASSERT_NE(figure, nullptr);
    const auto pipeline = std::make_unique<Luminumbra::Rendering::RenderPipeline>();
    entt::registry scene;
    client::OwnBody own;
    own.Present(scene, *pipeline, models, "tester", player, 0.5f);
    const auto key = player.State().key;
    ASSERT_TRUE(own.ShownIn(scene, key));
    EXPECT_FALSE(own.ShownIn(scene, {body::BodyKind::Avatar, key.id, 2}));
    const auto visible = scene.view<AnimationPlayerComponent>();
    ASSERT_EQ(visible.size(), 1u);
    const auto& palette = scene.get<AnimationPlayerComponent>(visible.front()).palette;
    const auto rig = figure->Torso(glm::mat4(1.0f), {});
    ASSERT_GE(rig.pelvis.joint, 0);
    ASSERT_GE(rig.spine.joint, 0);
    ASSERT_LT(static_cast<std::size_t>(rig.pelvis.joint), palette.size() / 16);
    ASSERT_LT(static_cast<std::size_t>(rig.spine.joint), palette.size() / 16);
    const auto hip = glm::make_mat4(palette.data() + rig.pelvis.joint * 16);
    const auto spine = glm::make_mat4(palette.data() + rig.spine.joint * 16);
    ASSERT_NEAR(std::abs(hip[0].z), std::sin(glm::radians(5.0f)), 1e-3f);

    Luminumbra::world::BodyPacks packs;
    auto contents = packs.Of(key.id);
    contents.slots[0] = {"berries", 20};
    contents.slots[1] = {"log", 1};
    ASSERT_TRUE(packs.Set(key.id, contents));
    client::App::GearDraws gear;
    client::App::HeldDraws held(nullptr);
    gear.Frame(held, &packs, world.camera(), &player, own, nullptr, scene, figure);
    const auto drawn = held.AddTo({});
    ASSERT_TRUE(drawn);
    ASSERT_EQ(drawn->draws.size(), 4u);
    for (const auto& draw : drawn->draws)
        EXPECT_TRUE(draw.cast_shadow) << draw.key.node_id;
    const auto model = glm::scale(player.View()->model, glm::vec3(1.25f));
    const auto check = [&](const char* node, const glm::mat4& expected) {
        const auto part = std::ranges::find_if(
            drawn->draws, [&](const auto& draw) { return draw.key.node_id == node; });
        ASSERT_NE(part, drawn->draws.end());
        for (std::size_t i = 0; i < 16; ++i)
            EXPECT_NEAR(part->model[i], glm::value_ptr(expected)[i], 1e-3) << node << i;
    };
    check("pouch",
          glm::scale(glm::translate(model * hip, glm::vec3(0.11f, 0.95f, 0.175f)),
                     glm::vec3(1.0f, 1.0f, 1.3f)));
    check("pack", glm::translate(model * spine, glm::vec3(0, 1.205f, -0.19f)));

    entt::registry next;
    const auto decoy = next.create();
    ASSERT_EQ(decoy, visible.front());
    next.emplace<Luminumbra::Components::TransformComponent>(decoy);
    next.emplace<Luminumbra::Components::SkinnedMeshComponent>(decoy).meshPath = "foreign";
    next.emplace<AnimationPlayerComponent>(decoy).skeleton = &figure->skeleton();
    EXPECT_FALSE(own.ShownIn(next));
    own.Present(next, *pipeline, models, "tester", player, 0.5f);
    EXPECT_TRUE(scene.storage<AnimationPlayerComponent>().empty());
    EXPECT_TRUE(own.ShownIn(next, key));
    ASSERT_EQ(next.storage<AnimationPlayerComponent>().size(), 2u);
    own.Hide(next, *pipeline);
    EXPECT_FALSE(own.Hand());
    EXPECT_FALSE(own.Shown());
    EXPECT_EQ(next.storage<AnimationPlayerComponent>().size(), 1u);
    ASSERT_TRUE(next.valid(decoy));
    EXPECT_EQ(next.get<Luminumbra::Components::SkinnedMeshComponent>(decoy).meshPath, "foreign");
}

TEST(WornGearTest, PronePouchClearsBothArmsAndTimberOnEitherSide) {
    namespace anim = luminumbra::animation;
    const Luminumbra::TestSupport::HeadlessRoot root;
    entt::registry scene;
    client::App::PlayerStandIns players;
    std::string error;
    ASSERT_TRUE(players.Prepare(root.path(), error)) << error;
    body::BodyRegistry roster;
    body::BodyState state;
    state.key = {body::BodyKind::Avatar, 2, 1};
    state.posture = 2;
    ASSERT_TRUE(roster.Add(body::BodyEntry(state, {})));
    players.Update(scene, roster, kPlayer, 0.0f, 0.0f);
    anim::SkinnedMeshAsset boxes;
    const auto path = root.path() / "player_stand_in.lmesh";
    ASSERT_TRUE(anim::LoadSkinnedMeshAsset(path.string(), boxes));
    // Project the actual idle arm vertices through the prone pose.
    std::optional<client::App::FigureTorso> torso;
    players.ForEachTorso(scene, [&](auto, const auto& t) { torso = t; });
    if (!torso)
        FAIL() << "Expected a torso";
    float end = std::numeric_limits<float>::max();
    for (const auto& v : boxes.vertices) {
        const auto joint = v.joints[0];
        ASSERT_LT(joint, boxes.joints.size());
        const auto name = boxes.joints[joint].nameHash;
        if (name != anim::HashJointName("stand_in_arm_a") &&
            name != anim::HashJointName("stand_in_arm_b"))
            continue;
        ASSERT_LT(joint, torso->palette.size() / 16);
        const auto pose = glm::make_mat4(torso->palette.data() + 16 * joint);
        const auto point = torso->model * pose * glm::vec4(glm::make_vec3(v.pos), 1);
        end = (std::min)(end, point.z);
    }
    ASSERT_NEAR(end, -0.07f, 1e-4f);
    const client::OwnBody own;
    const Camera camera(glm::vec3(0, 2, -3));
    for (const auto& [pouch, log] : {std::pair{0, 1}, std::pair{0, 2}, std::pair{1, 5}}) {
        Luminumbra::world::BodyPacks packs;
        auto pack = packs.Of(state.key.id);
        pack.slots[pouch] = {"berries", 20};
        pack.slots[log] = {"log", 1};
        ASSERT_TRUE(packs.Set(state.key.id, pack));
        client::App::GearDraws gear;
        client::App::HeldDraws held(nullptr);
        gear.Frame(held, &packs, camera, nullptr, own, &players, scene);
        const auto snapshot = held.AddTo({});
        ASSERT_TRUE(snapshot);
        ASSERT_EQ(snapshot->draws.size(), 4u);
        const auto bag = std::ranges::find_if(
            snapshot->draws, [](const auto& draw) { return draw.key.node_id == "pouch"; });
        ASSERT_NE(bag, snapshot->draws.end());
        EXPECT_LT(bag->world_bounds.maximum[2], end);
        EXPECT_GE(bag->world_bounds.minimum[1], 0.0);
        for (const auto& draw : snapshot->draws) {
            if (draw.key.node_id == "log" || draw.key.node_id == "straps") {
                EXPECT_LT(bag->world_bounds.maximum[2], draw.world_bounds.minimum[2]);
            }
        }
    }

    RecordingFigure unbound("no_roles.lmesh", 0, 1.0f);
    unbound.RemoveMounts();
    OneFigure source;
    source.figure = &unbound;
    players.UseFigures(&source);
    players.Update(scene, roster, kPlayer, 0.0f, 0.0f);
    torso.reset();
    players.ForEachTorso(scene, [&](auto, const auto& t) { torso = t; });
    if (!torso)
        FAIL() << "Expected a torso";
    EXPECT_NEAR(torso->model[2].y, -1.0f, 1e-5f);
    EXPECT_NEAR(torso->model[3].y, 0.15f, 1e-5f);
    EXPECT_TRUE(torso->palette.empty());
    players.UseFigures(nullptr);
}

TEST(WornGearTest, InvalidHeldPrimitiveRejectsWholeItemAndRecovers) {
    const std::array boxes{client::App::StandInBox{{}, {0.1f, 0.1f, 0.1f}}};
    const auto mesh = client::App::StandInMesh("tool", boxes);
    const auto mat = client::App::StandInMaterial(
        "steel", {0.5, 0.5, 0.5}, 0.8, Luminumbra::Rendering::StaticGrain::Unset);
    auto model = std::make_shared<Luminumbra::Rendering::StaticDrawSnapshot>();
    model->draws.push_back(client::App::StandInDraw("handle", mesh, mat));
    model->draws.push_back(client::App::StandInDraw("head", mesh, mat));
    model->draws.back().model[12] = 2.0;
    client::App::KitPlacement placement;
    placement.draws = model;
    client::App::KitGroundDraws ground;
    ground.Track(7, placement);
    client::App::HeldDraws held(nullptr);
    const auto frame = [&](double x) {
        held.Update({{.id = 7, .type = 1, .position = {x, 1, 1}},
                     {.id = 8, .type = 2, .position = {5, 1, 1}}},
                    ground);
        return held.AddTo({});
    };
    const auto good = frame(1.0);
    ASSERT_TRUE(good);
    ASSERT_EQ(good->draws.size(), 3u);
    for (const double x : {999999.0, std::numeric_limits<double>::quiet_NaN()}) {
        const auto rejected = frame(x);
        ASSERT_TRUE(rejected);
        ASSERT_EQ(rejected->draws.size(), 1u);
        EXPECT_EQ(rejected->draws.front().key.instance_id, "held_8");
    }
    const auto back = frame(3.0);
    ASSERT_TRUE(back);
    ASSERT_EQ(back->draws.size(), 3u);
    EXPECT_DOUBLE_EQ(back->draws[0].model[12], 3.0);
    EXPECT_DOUBLE_EQ(back->draws[1].model[12], 5.0);
}

TEST(WornGearTest, SharedRigSurvivesSceneCollisionAndDistanceCrossing) {
    using luminumbra::animation::AnimationPlayerComponent;
    using Luminumbra::Components::SkinnedMeshComponent;
    using Luminumbra::Components::TransformComponent;
    constexpr body::BodyKey a{body::BodyKind::Avatar, 2, 1};
    constexpr body::BodyKey b{body::BodyKind::Avatar, 3, 1};
    RecordingFigure model("shared.lmesh", 0, 1.0f);
    OneFigure source;
    source.figure = &model;
    client::App::PlayerStandIns players;
    players.UseFigures(&source);
    const auto show = [&](entt::registry& scene, int x, int y, unsigned tick) {
        body::BodyRegistry roster;
        for (const auto key : {a, b}) {
            if (key == a && !x)
                continue;
            body::BodyState state;
            state.key = key;
            state.tick = tick;
            state.position_mm[0] = key == a ? x : y;
            ASSERT_TRUE(roster.Add(body::BodyEntry(state, {})));
        }
        players.Update(scene, roster, kPlayer, 0.0f, 0.0f);
    };
    entt::registry old;
    show(old, 6000, 7000, 1);
    ASSERT_EQ(old.storage<AnimationPlayerComponent>().size(), 2u);
    {
        entt::registry scene;
        const auto decoy = scene.create();
        ASSERT_TRUE(old.valid(decoy));
        scene.emplace<TransformComponent>(decoy).position.x = 90.0f;
        scene.emplace<SkinnedMeshComponent>(decoy).meshPath = "decoy";
        scene.emplace<AnimationPlayerComponent>(decoy).skeleton = &model.skeleton();
        show(scene, 2000, 4000, 1);
        EXPECT_TRUE(old.storage<AnimationPlayerComponent>().empty());
        ASSERT_EQ(scene.storage<AnimationPlayerComponent>().size(), 3u);
        EXPECT_FLOAT_EQ(scene.get<TransformComponent>(decoy).position.x, 90.0f);
        EXPECT_EQ(scene.get<SkinnedMeshComponent>(decoy).meshPath, "decoy");

        Luminumbra::world::BodyPacks packs;
        for (const auto key : {a, b}) {
            auto pack = packs.Of(key.id);
            pack.slots[0] = {"berries", 1};
            ASSERT_TRUE(packs.Set(key.id, pack));
        }
        const Camera camera(glm::vec3(0.0f));
        const client::OwnBody own;
        client::App::GearDraws gear;
        client::App::HeldDraws held(nullptr);
        client::App::KitGroundDraws ground;
        auto world = std::make_shared<Luminumbra::Rendering::StaticDrawSnapshot>();
        world->draws.emplace_back().key.instance_id = "fixed";
        const auto frame = [&] {
            gear.Frame(held, &packs, camera, nullptr, own, &players, scene);
            return held.AddTo(world);
        };
        held.Update({{.id = 7, .type = 1}, {.id = 8, .type = 1}}, ground);
        const auto first = frame();
        ASSERT_TRUE(first);
        ASSERT_EQ(first->draws.size(), 5u);
        EXPECT_EQ(first->equipment_count, 4u);
        const auto check = [&](double ax, double bx) {
            for (const auto& draw : first->draws) {
                if (draw.key.instance_id == "worn_2") {
                    EXPECT_NEAR(draw.model[12], ax + 0.11, 1e-5);
                }
                if (draw.key.instance_id == "worn_3") {
                    EXPECT_NEAR(draw.model[12], bx + 0.11, 1e-5);
                }
            }
        };
        check(2, 4);
        for (const auto& draw : first->draws) {
            if (draw.key.instance_id == "worn_2") {
                EXPECT_EQ(draw.motion_generation, a.generation);
            }
        }
        std::vector<std::string> ids;
        for (const auto& draw : first->draws)
            ids.push_back(draw.key.instance_id);
        ASSERT_EQ(std::ranges::count(ids, "worn_2"), 1);
        ASSERT_EQ(std::ranges::count(ids, "worn_3"), 1);
        show(scene, 4000, 2000, 2);
        ASSERT_EQ(frame(), first);
        check(4, 2);
        held.Update({{.id = 8, .type = 1}, {.id = 7, .type = 1, .position = {9, 0, 0}}}, ground);
        ASSERT_EQ(frame(), first);
        for (std::size_t i = 0; i < ids.size(); ++i) {
            EXPECT_EQ(first->draws[i].key.instance_id, ids[i]);
            if (ids[i] == "held_7") {
                EXPECT_DOUBLE_EQ(first->draws[i].model[12], 9.0);
            }
        }
        show(scene, 0, 2000, 3);
        ASSERT_EQ(scene.storage<AnimationPlayerComponent>().size(), 2u);
        ASSERT_TRUE(scene.valid(decoy));
        EXPECT_FLOAT_EQ(scene.get<TransformComponent>(decoy).position.x, 90.0f);
        EXPECT_EQ(players.size(), 1u);
    }
    // The new registry can die first.
    players.Forget();
    EXPECT_EQ(players.size(), 0u);
}

TEST(WornGearTest, StandInTeardownSceneSwapAndReloadNeverUseStalePointers) {
    using client::App::GearDraws;
    constexpr body::BodyKey other{body::BodyKind::Avatar, 2, 1};
    constexpr float step = 1.0f / 30.0f;
    entt::registry scene;
    body::BodyRegistry roster;
    body::BodyState state;
    state.key = other;
    state.position_mm = {2000, 0, 0};
    ASSERT_TRUE(roster.Add(body::BodyEntry(state, {})));

    Luminumbra::world::BodyPacks packs;
    auto pack = packs.Of(other.id);
    pack.slots[0] = {"berries", 1};
    pack.slots[1] = {"log", 1};
    ASSERT_TRUE(packs.Set(other.id, pack));

    const Camera camera(glm::vec3(0.0f));
    const client::OwnBody own;
    client::App::HeldDraws held(nullptr);
    GearDraws gear;
    client::App::PlayerStandIns players; // no Prepare(): m_mesh is empty

    {
        RecordingFigure model("ephemeral.lmesh", 0, 1.0f);
        OneFigure source;
        source.figure = &model;
        players.UseFigures(&source);
        players.Update(scene, roster, kPlayer, 0.0f, step);
        ASSERT_EQ(players.size(), 1u);
        gear.Frame(held, &packs, camera, nullptr, own, &players, scene);
        const auto active = held.AddTo({});
        ASSERT_TRUE(active);
        ASSERT_EQ(active->draws.size(), 4u);

        // Detach before destroying `source` and `model`.
        players.UseFigures(nullptr);
        EXPECT_TRUE(scene.storage<luminumbra::animation::AnimationPlayerComponent>().empty());
        EXPECT_TRUE(scene.storage<Luminumbra::Components::SkinnedMeshComponent>().empty());
        EXPECT_EQ(players.size(), 0u);
    }
    // Skipped frame before Update(): ForEachTorso must skip detached figures without UAF.
    gear.Frame(held, &packs, camera, nullptr, own, &players, scene);
    EXPECT_FALSE(held.AddTo({}));
    // A subsequent update with no replacement remains empty.
    players.Update(scene, roster, kPlayer, 0.0f, step);
    EXPECT_EQ(players.size(), 0u);
    EXPECT_TRUE(scene.storage<Luminumbra::Components::TransformComponent>().empty());
    gear.Frame(held, &packs, camera, nullptr, own, &players, scene);
    EXPECT_FALSE(held.AddTo({}));

    // Model reload while PlayerFigureSource pointer stays the same, without calling Update() yet.
    using luminumbra::animation::AnimationPlayerComponent;
    std::optional<RecordingFigure> model;
    model.emplace("first.lmesh", 0, 1.0f);
    OneFigure reloadable;
    reloadable.figure = &*model;
    players.UseFigures(&reloadable);
    players.Update(scene, roster, kPlayer, 0.0f, step);
    ASSERT_EQ(players.size(), 1u);
    const auto entity = *scene.view<AnimationPlayerComponent>().begin();
    const auto& animation = scene.get<AnimationPlayerComponent>(entity);
    std::weak_ptr<const luminumbra::animation::Skeleton> old = model->SkeletonOwner();
    // Reuse the exact model address. The bound rig still belongs to the scene.
    model.emplace("second.lmesh", 1, 1.1f);
    reloadable.figure = &*model;
    ASSERT_FALSE(old.expired());
    ASSERT_EQ(animation.skeleton, old.lock().get());
    std::vector<float> palette;
    luminumbra::animation::ComputeJointPalette(*animation.skeleton, animation.pose, palette);
    EXPECT_EQ(palette, animation.palette);
    gear.Frame(held, &packs, camera, nullptr, own, &players, scene);
    EXPECT_FALSE(held.AddTo({})) << "stale cached figure skipped until Update() re-dresses";
    players.Update(scene, roster, kPlayer, 0.0f, step);
    gear.Frame(held, &packs, camera, nullptr, own, &players, scene);
    EXPECT_TRUE(old.expired());
    EXPECT_EQ(animation.skeleton, &model->skeleton());
    EXPECT_EQ(scene.get<Luminumbra::Components::SkinnedMeshComponent>(entity).meshPath,
              "second.lmesh");
    const auto redressed = held.AddTo({});
    ASSERT_TRUE(redressed);
    EXPECT_EQ(redressed->draws.size(), 4u);

    // Scene swap without Forget(): entity handles in an unrelated registry are never read.
    entt::registry swappedScene;
    const auto decoy = swappedScene.create();
    swappedScene.emplace<Luminumbra::Components::TransformComponent>(decoy);
    gear.Frame(held, &packs, camera, nullptr, own, &players, swappedScene);
    EXPECT_FALSE(held.AddTo({}));
    players.Update(swappedScene, roster, kPlayer, 0.0f, step);
    EXPECT_TRUE(swappedScene.valid(decoy)) << "foreign entity in swapped scene is untouched";
    gear.Frame(held, &packs, camera, nullptr, own, &players, swappedScene);
    const auto recovered = held.AddTo({});
    ASSERT_TRUE(recovered);
    EXPECT_EQ(recovered->draws.size(), 4u);
}

TEST(WornGearTest, WideFovClearanceHidesFromEyeKeepsShadowsAndHysteresisStopsThrashing) {
    using client::App::GearDraws;
    constexpr body::BodyKey other{body::BodyKind::Avatar, 2, 1};
    const Luminumbra::TestSupport::HeadlessRoot root;
    entt::registry scene;
    body::BodyRegistry roster;
    body::BodyState state;
    state.key = other;
    state.position_mm = {2000, 0, 0};
    ASSERT_TRUE(roster.Add(body::BodyEntry(state, {})));
    client::App::PlayerStandIns players;
    std::string error;
    ASSERT_TRUE(players.Prepare(root.path(), error)) << error;
    players.Update(scene, roster, kPlayer, 0.0f, 1.0f / 30.0f);

    Luminumbra::world::BodyPacks packs;
    auto pack = packs.Of(other.id);
    pack.slots[0] = {"berries", 1};
    ASSERT_TRUE(packs.Set(other.id, pack));

    Camera camera(glm::vec3(0.0f));
    const client::OwnBody own;
    client::App::HeldDraws held(nullptr);
    GearDraws gear;

    // First read the pouch centre from a safe distance.
    gear.Frame(held, &packs, camera, nullptr, own, &players, scene, nullptr, 16.0 / 9.0);
    const auto farSnap = held.AddTo({});
    ASSERT_TRUE(farSnap);
    ASSERT_EQ(farSnap->draws.size(), 1u);
    EXPECT_FALSE(farSnap->draws[0].shadow_only);
    const glm::vec3 pouchPos(glm::make_vec3(farSnap->draws[0].model.data() + 12));
    const double halfX = 0.5 * (farSnap->draws[0].world_bounds.maximum[0] -
                                farSnap->draws[0].world_bounds.minimum[0]);

    // Place camera at AABB distance = 1.9 * near: safe at default 45 deg 16:9, but clips near
    // plane corners at 90 deg 21:9.
    const float nearPlane = camera.GetNearPlane();
    camera.Position = pouchPos + glm::vec3(static_cast<float>(halfX + 1.9 * nearPlane), 0.0f, 0.0f);
    camera.Zoom = 45.0f;
    gear.Frame(held, &packs, camera, nullptr, own, &players, scene, nullptr, 16.0 / 9.0);
    const auto narrowSnap = held.AddTo({});
    ASSERT_TRUE(narrowSnap);
    ASSERT_EQ(narrowSnap->draws.size(), 1u);
    EXPECT_FALSE(narrowSnap->draws[0].shadow_only) << "45 deg 16:9 clears at 1.9 * near";

    const auto nearEye = camera.Position;
    camera.Position = pouchPos + glm::vec3(static_cast<float>(halfX + 2.5 * nearPlane), 0, 0);
    gear.Frame(held, &packs, camera, nullptr, own, &players, scene, nullptr, 4.0);
    ASSERT_EQ(held.AddTo({}), narrowSnap);
    EXPECT_FALSE(narrowSnap->draws.front().shadow_only);
    gear.Frame(held, &packs, camera, nullptr, own, &players, scene, nullptr, 8.0);
    ASSERT_EQ(held.AddTo({}), narrowSnap);
    EXPECT_TRUE(narrowSnap->draws.front().shadow_only);
    camera.Position = nearEye;
    camera.Zoom = 90.0f;
    gear.Frame(held, &packs, camera, nullptr, own, &players, scene, nullptr, 21.0 / 9.0);
    const auto wideSnap = held.AddTo({});
    ASSERT_TRUE(wideSnap);
    ASSERT_EQ(wideSnap->draws.size(), 1u);
    EXPECT_TRUE(wideSnap->draws[0].shadow_only) << "90 deg 21:9 hides near-plane corner hazard";
    EXPECT_TRUE(wideSnap->draws[0].cast_shadow) << "visitor gear still casts shadows";

    // Reusable scratch overload matches SelectStaticCasters and includes shadow_only casters.
    Luminumbra::Rendering::StaticCasterScratch scratch;
    std::vector<Luminumbra::Rendering::StaticCasterGroup> reused;
    const Luminumbra::Rendering::StaticCasterBudget budget{40.0f, 16, 16};
    Luminumbra::Rendering::SelectStaticCasters(*wideSnap, camera.Position, budget, scratch, reused);
    const auto direct =
        Luminumbra::Rendering::SelectStaticCasters(*wideSnap, camera.Position, budget);
    ASSERT_EQ(reused.size(), 1u);
    ASSERT_EQ(direct.size(), 1u);
    EXPECT_EQ(reused[0].models.size(), direct[0].models.size());

    // Range hysteresis: active wearer stays until > kRange (40 m), and does not pop back in
    // until <= kEnterRange (38 m).
    camera.Zoom = 45.0f;
    camera.Position = {2.0f + 39.5f, 0.0f, 0.0f};
    gear.Frame(held, &packs, camera, nullptr, own, &players, scene);
    EXPECT_TRUE(held.AddTo({})) << "active wearer stays within leave range (40 m)";
    camera.Position = {2.0f + 40.5f, 0.0f, 0.0f};
    gear.Frame(held, &packs, camera, nullptr, own, &players, scene);
    EXPECT_FALSE(held.AddTo({})) << "leaves past 40 m";
    camera.Position = {2.0f + 39.0f, 0.0f, 0.0f};
    gear.Frame(held, &packs, camera, nullptr, own, &players, scene);
    EXPECT_FALSE(held.AddTo({})) << "hysteresis prevents re-entry above 38 m";
    camera.Position = {2.0f + 37.5f, 0.0f, 0.0f};
    gear.Frame(held, &packs, camera, nullptr, own, &players, scene);
    EXPECT_TRUE(held.AddTo({})) << "re-enters at or below 38 m";
}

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
    std::weak_ptr<const client::CharacterFigure> second;
    {
        const auto reloaded = models.Acquire("fixture", client::CharacterRole::Player);
        ASSERT_NE(reloaded, nullptr);
        second = reloaded;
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
    }

    // Hide also tears down entity and view before releasing a superseded figure.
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
    EXPECT_FALSE(race.TryChoose("villager_a"));
    EXPECT_FALSE(race.TryChoose("villager_b"));
    auto startable = race.Startable();
    std::ranges::sort(startable);
    EXPECT_EQ(startable, (std::vector<std::string>{"dipsnout", "lowhead"}));
    for (const std::string villager : {"sen", "ilo"}) {
        EXPECT_FALSE(race.TryChoose(villager)) << villager << " has a body but nobody begins as it";
        EXPECT_TRUE(race.id().empty());
    }
    EXPECT_FALSE(race.TryChoose("nobody"));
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
    const std::array<std::int32_t, 4> speeds{3600, 6000, 1400, 600};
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
    EXPECT_NEAR(pace(Stance::Crouch, 0.7f).stick, 0.5f, 1e-4f);
    EXPECT_NEAR(pace(Stance::Crawl, 0.3f).stick, 0.5f, 1e-4f);
    EXPECT_FLOAT_EQ(pace(Stance::Stand, 0.0f).stick, 0.0f);
}

TEST(BodyShotDriver, PressesOncePerStageAndWaitsForTheBodyToAnswer) {
    const std::array<std::int32_t, 4> speeds{3600, 6000, 1400, 600};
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
    const std::array<std::int32_t, 4> speeds{3600, 6000, 1400, 600};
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
