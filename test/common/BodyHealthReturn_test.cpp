// Where a body may stand up again, asked of the ground, the water and the rocks of a real world.

#include "../support/BodyHealthWorld.h"

#include "luminumbra_common/body/BodyStep.h"
#include "luminumbra_common/components/CreatureComponents.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/SceneSolids.h"
#include "luminumbra_common/world/TerrainSpawn.h"

#include <optional>

namespace {
using namespace Luminumbra::TestSupport::Health;

class BodyHealthReturn : public BodyHealthWorld {
protected:
    using Feet = std::array<std::int32_t, 3>;

    static Feet Millimetres(const Vec3& at) {
        return {static_cast<std::int32_t>(std::lround(at.x * 1000.0f)),
                static_cast<std::int32_t>(std::lround(at.y * 1000.0f)),
                static_cast<std::int32_t>(std::lround(at.z * 1000.0f))};
    }
    bool Return(const Vec3& feet, const auto& fits) {
        const std::array<Feet, 1> places{Millimetres(feet)};
        return session->ReturnBody(SessionBodyKey(2), places, fits);
    }
    // All candidates lie on the same 40 m circle about the first player.
    Vec3 DistantEye() const {
        const auto& world = *session->GetWorldSystem();
        for (const auto dx : {40, -40, 32, -32, 24, -24, 0}) {
            for (const auto sign : {-1, 1}) {
                const float x = 100.0f + static_cast<float>(dx);
                const float z = 100.0f + static_cast<float>(sign) *
                                             std::sqrt(static_cast<float>(1600 - dx * dx));
                const auto eye = Support::StandingEye(*session, x, z);
                const auto at = Vec3{x, world.GetTerrainHeightAt(x, z), z};
                if (at.y > world.WaterLevelAt(x, z) && world.LakesReadyAt(x, z) &&
                    Luminumbra::World::GroundClearOfRocks(world, at).value_or(at) == at)
                    return eye;
            }
        }
        throw std::runtime_error("No dry point on the circle");
    }
    void Prepare(GameSession& game) override {
        BodyHealthWorld::Prepare(game);
        game.SetSceneSolidSource(Luminumbra::World::WorldSceneSolids({}));
    }
    // The first place of the world near the players that `wanted` accepts, on the ground.
    std::optional<Vec3> Search(const auto& wanted) const {
        const auto& world = *session->GetWorldSystem();
        for (float z = 20.0f; z < 490.0f; z += 1.5f)
            for (float x = 20.0f; x < 490.0f; x += 1.5f)
                if (const Vec3 at{x, world.GetTerrainHeightAt(x, z), z}; wanted(world, at))
                    return at;
        return std::nullopt;
    }
};

TEST_F(BodyHealthReturn, ReturnRetiresQueuedPressesAndClearsHeldMovement) {
    auto* entry = session->BodyRoster().Find(SessionBodyKey(2));
    auto waiting = State(2);
    auto edge = Verb(body::verbs::kMelee, 1);
    edge.sequence = waiting.ledger.receipt_cursor + 1;
    waiting.ledger.queue.push_back({edge, waiting.tick, 5});
    waiting.ledger.carry.axes[1] = 32767;
    waiting.ledger.carry.pace = 65535;
    waiting.ledger.carry.active_holds = 1;
    entry->ledger = body::IntentLedger(waiting, entry->ledger.verb_support());
    const auto at = Support::StandingEye(*session, 104, 104) - Vec3(0, 1.71f, 0);
    ASSERT_TRUE(Return(at, [](const auto&) { return true; }));
    const auto& back = State(2);
    EXPECT_TRUE(back.ledger.queue.empty());
    EXPECT_EQ(back.ledger.carry, body::IntentCarry{});
    EXPECT_EQ(back.ledger.receipt_cursor, edge.sequence);
    EXPECT_EQ(back.session_epoch, waiting.session_epoch);
    EXPECT_EQ(back.control_epoch, waiting.control_epoch);
}

TEST_F(BodyHealthReturn, JoinFortyMetresAway) {
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 2, 1, {}}}));
    ASSERT_TRUE(Tick({Support::Arrival(3, DistantEye())}));
    EXPECT_NEAR(Away(3, 100, 100), 40, 0.5);
}

TEST_F(BodyHealthReturn, RestoreFortyMetresApart) {
    // An active-region save needs a durable world.
    session = std::make_unique<GameSession>(OwnerContinuationOptions{
        .owner_continuation = true, .body_plan = Support::SessionBodyPlan()});
    players = SessionPlayers{};
    session->SetRootPath(root.root_string());
    session->SetJobSystem(&jobs);
    session->SetActiveRegionsEnabled(true);
    session->SetAetherStateEnabled(true);
    Prepare(*session);
    ASSERT_TRUE(session->CreateWorld("Apart", "1337", "default")) << session->GetWorldOpenError();
    avatars.clear();
    ASSERT_TRUE(players.Register(*session, Support::SessionPolicy(), MakeSessionSeeds({})));
    session->ConfigureOwnerContinuation(avatars, 0, false, false);
    ASSERT_TRUE(Tick({Support::Arrival(1, Support::StandingEye(*session, 100, 100)),
                      Support::Arrival(2, Support::StandingEye(*session, 100, 101))}));
    const auto far = DistantEye();
    ASSERT_NO_FATAL_FAILURE(Move(2, far.x, far.z));
    const auto save = root.path() / "apart";
    ASSERT_TRUE(session->SaveWorldStateTo(save, nullptr, true));
    ASSERT_TRUE(session->LoadWorldStateFrom(save)) << session->GetWorldOpenError();
    ASSERT_EQ(session->BodyRoster().size(), 2u);
    std::string error;
    ASSERT_TRUE(session->CheckRestoredBodies(error)) << error;
    EXPECT_NEAR(Away(2, 100, 100), 40, 0.5);
}

TEST_F(BodyHealthReturn, ReturnFortyMetresAway) {
    const auto far = DistantEye();
    ASSERT_TRUE(Person(1).started);
    ASSERT_NO_FATAL_FAILURE(Kill(1));
    ASSERT_NO_FATAL_FAILURE(Move(2, far.x, far.z));
    ASSERT_TRUE(Health(1).down());
    ASSERT_NEAR(Away(2, 100, 100), 40, 0.5);
    ASSERT_TRUE(Until([&] { return !Health(1).down(); }));
    EXPECT_NEAR(Away(1, far.x, far.z), 40, 0.5);
}

TEST_F(BodyHealthReturn, OnlyNearbyPeersSpendTheClearanceBudget) {
    body::BodyRegistry group;
    auto state = State(1);
    state.support = {};
    const auto shapes = session->BodyRoster().Find(state.key)->shapes;
    ASSERT_GE(shapes.count, 3u);
    ASSERT_TRUE(group.Add({state, shapes}));
    for (std::size_t i = 1; i < body::kViewOwnerBudget; ++i) {
        auto far = state;
        far.key = SessionBodyKey(i + 1);
        far.position_mm[0] += static_cast<std::int64_t>(i) * 1000;
        ASSERT_TRUE(group.Add({far, shapes}));
    }
    std::string error;
    const auto check = [&](std::span<const body::SweepCandidate> scene) {
        return body::CheckBodyScene(*session->BodyPlan(), group, state.key, scene, error);
    };
    ASSERT_TRUE(check({})) << error;
    body::SweepCandidate invalid;
    invalid.origin_mm = state.position_mm;
    invalid.origin_mm[0] += 100000;
    EXPECT_FALSE(check({&invalid, 1}));
    EXPECT_NE(error.find("out_of_range"), std::string::npos) << error;
    auto same = state;
    same.key = SessionBodyKey(2);
    auto bad = same;
    bad.position_mm[0] = INT64_MAX;
    *group.Find(same.key) = body::BodyEntry(bad, shapes);
    EXPECT_FALSE(check({}));
    EXPECT_NE(error.find("out_of_range"), std::string::npos) << error;
    *group.Find(same.key) = body::BodyEntry(same, shapes);
    EXPECT_FALSE(check({}));
    EXPECT_EQ(error, body::kBlockedClearance);
}

TEST_F(BodyHealthReturn, ClearanceIncludesTheUpperBodyWhileLow) {
    body::BodyRegistry group;
    auto state = State(1);
    state.support = {};
    state.posture = 1;
    auto shapes = Support::SessionPolicy()->stances.sets[1];
    auto head = Support::SessionPolicy()->stances.upper.shapes[1];
    head.a = head.b = {800, 900, 0};
    head.index = static_cast<std::uint8_t>(shapes.count);
    shapes.shapes[shapes.count++] = head;
    ASSERT_TRUE(group.Add({state, shapes}));
    auto other = state;
    other.key = SessionBodyKey(2);
    other.position_mm[0] += 800;
    ASSERT_TRUE(group.Add({other, Support::SessionPolicy()->stances.sets[0]}));
    std::string error;
    EXPECT_FALSE(body::CheckBodyScene(*session->BodyPlan(), group, state.key, {}, error));
    EXPECT_EQ(error, body::kBlockedClearance);
}

TEST_F(BodyHealthReturn, NobodyStandsUpInDeepWater) {
    const auto everywhere = [](const auto&) {
        return true;
    };
    const auto lake = Search([](const auto& world, const Vec3& at) {
        if (world.ResidentWaterAt(at.x, at.z) || !world.LakesReadyAt(at.x, at.z))
            return false;
        const auto depth = world.WaterLevelAt(at.x, at.z) - at.y;
        if (depth <= 1.0f || depth >= 1.8f)
            return false;
        for (const float delta : {-0.5f, 0.5f})
            if (std::abs(world.GetTerrainHeightAt(at.x + delta, at.z) - at.y) > 0.15f ||
                std::abs(world.GetTerrainHeightAt(at.x, at.z + delta) - at.y) > 0.15f)
                return false;
        return Luminumbra::World::GroundClearOfRocks(world, at).value_or(at) == at;
    });
    if (!lake)
        FAIL() << "this world has water";
    ASSERT_FALSE(session->GetWorldSystem()->ResidentWaterAt(lake->x, lake->z))
        << "nobody has been there, so its water is not loaded";
    const auto before = State(2).position_mm;
    bool admitted = false;
    EXPECT_FALSE(Return(*lake, [&](const auto& feet) {
        admitted = true;
        EXPECT_LE(static_cast<double>(feet[1]) / 1000.0, lake->y + 0.45);
        return true;
    }));
    EXPECT_TRUE(admitted);
    EXPECT_EQ(State(2).position_mm, before);

    const auto& world = *session->GetWorldSystem();
    const float level = world.WaterLevelAt(lake->x, lake->z);
    ASSERT_TRUE(Return({lake->x, level - 0.4f, lake->z}, everywhere));
    EXPECT_LT(Away(2, lake->x, lake->z), 0.1);
    EXPECT_FALSE(Return({lake->x, level - 0.6f, lake->z}, everywhere));
}

TEST_F(BodyHealthReturn, ThePlaceIsJudgedWhereTheBodyReallyStands) {
    const auto shift = [](const auto& world, const Vec3& at) {
        const auto clear = Luminumbra::World::GroundClearOfRocks(world, at).value_or(at);
        return std::hypot(clear.x - at.x, clear.z - at.z);
    };
    const auto rock = Search([&](const auto& world, const Vec3& at) {
        return at.y > world.WaterLevelAt(at.x, at.z) && shift(world, at) > 0.5f;
    });
    if (!rock)
        FAIL() << "this world has rocks";
    std::array<std::int64_t, 3> asked{};
    const auto before = State(2).position_mm;
    EXPECT_FALSE(Return(*rock, [&](const std::array<std::int64_t, 3>& feet) {
        asked = feet;
        return false;
    }));
    EXPECT_GT(std::hypot(static_cast<double>(asked[0]) / 1000.0 - rock->x,
                         static_cast<double>(asked[2]) / 1000.0 - rock->z),
              0.4)
        << "beside the rock and not in it";
    EXPECT_EQ(State(2).position_mm, before);
}

TEST_F(BodyHealthReturn, ASecondFireBesideTheLastOneIsKeptClearToo) {
    ASSERT_NO_FATAL_FAILURE(Fire(1, 98.5f, 101.5f));
    ASSERT_TRUE(Until([&] { return Person(2).fire == 1; }, 300));
    ASSERT_NO_FATAL_FAILURE(Fire(2, 98.5f, 104.0f));
    ASSERT_NO_FATAL_FAILURE(Kill(2));
    ASSERT_TRUE(Until([&] { return !Health(2).down(); }));
    EXPECT_GE(Away(2, 98.5f, 101.5f), 1.49);
    EXPECT_GE(Away(2, 98.5f, 104.0f), 1.49);
    EXPECT_LE(Away(2, 98.5f, 101.5f), 3.5);
}

TEST_F(BodyHealthReturn, AThrownHitEndsTheProtectionOfTheThrower) {
    auto& registry = session->GetRegistry();
    const auto deer = registry.create();
    const float ground = session->GetWorldSystem()->GetTerrainHeightAt(100.0f, 110.0f);
    registry.emplace<Luminumbra::Components::TransformComponent>(deer).position =
        Vec3{100.0f, ground, 110.0f};
    auto& creature = registry.emplace<Luminumbra::Components::CreatureComponent>(deer);
    creature.species_id = Luminumbra::Components::CreatureSpeciesId16("deer");
    creature.move_speed = 0;
    ASSERT_NO_FATAL_FAILURE(Kill(1));
    ASSERT_TRUE(Until([&] { return !Health(1).down(); }));
    ASSERT_TRUE(Wait(30));
    ASSERT_GT(Health(1).safe_ticks, 100u);
    const Vec3 at{100.0f, ground + 0.6f, 108.5f};
    const auto stone = Shipped()->FindByContainerId("stone")->type;
    const auto item = session->TakeGroundObject(session->SpawnGroundObject(stone, at, 0, 0));
    if (!item)
        FAIL() << "the item is not there";
    ASSERT_TRUE(session->Thrown()->Launch(1, *item, {0, 500, 12'000}));
    const auto hurt = [&] {
        return registry.all_of<Luminumbra::Components::CreatureWoundComponent>(deer);
    };
    ASSERT_TRUE(Until(hurt, 40));
    ASSERT_TRUE(Wait(2));
    EXPECT_EQ(Health(1).safe_ticks, 0u);
}

// This landing, at about 15 m/s onto rough ground, once stopped the whole session.
TEST_F(BodyHealthReturn, ADeadBodyFallsOntoRoughGroundAndTheWorldGoesOn) {
    auto high = Support::StandingEye(*session, 110.0f, 100.0f);
    high.y += 12.0f;
    ASSERT_TRUE(Tick({Support::Arrival(3, high)}));
    ASSERT_TRUE(Tick());
    ASSERT_NO_FATAL_FAILURE(Equip(3));
    const auto before = Everything(*session);
    ASSERT_NO_FATAL_FAILURE(Kill(3));
    std::int32_t fastest = 0;
    for (int i = 0; i < 90; ++i) {
        ASSERT_TRUE(Tick()) << i;
        fastest = std::min(fastest, State(3).velocity_mm_s[1]);
    }
    EXPECT_LT(fastest, -14'000);
    EXPECT_EQ(Health(3).gear, DeathGear::Settled);
    EXPECT_EQ(Carried(3), 0u);
    EXPECT_EQ(Everything(*session), before);
}

// Tells the health of a body how the step kept it back, in every tick.
class BodyHealthHeld : public BodyHealthWorld {
protected:
    body::Isolation told = body::Isolation::None;

    // All candidates lie on the same 40 m circle about the first player.
    Vec3 DistantEye() const {
        const auto& world = *session->GetWorldSystem();
        for (const auto dx : {40, -40, 32, -32, 24, -24, 0}) {
            for (const auto sign : {-1, 1}) {
                const float x = 100.0f + static_cast<float>(dx);
                const float z = 100.0f + static_cast<float>(sign) *
                                             std::sqrt(static_cast<float>(1600 - dx * dx));
                const auto eye = Support::StandingEye(*session, x, z);
                const auto at = Vec3{x, world.GetTerrainHeightAt(x, z), z};
                if (at.y > world.WaterLevelAt(x, z) && world.LakesReadyAt(x, z) &&
                    Luminumbra::World::GroundClearOfRocks(world, at).value_or(at) == at)
                    return eye;
            }
        }
        throw std::runtime_error("No dry point on the circle");
    }
    void Prepare(GameSession& game) override {
        BodyHealthWorld::Prepare(game);
        SessionModule module;
        module.tasks.push_back(
            {.id = "test.hold",
             .phase = "Completion",
             .before = {"health.advance"},
             .state = this,
             .run = [](void* state, const SessionTaskContext& context) {
                 auto& step = const_cast<body::BodyStepResult&>(context.session.LastBodyStep());
                 for (auto& outcome : step.outcomes)
                     if (const auto told = static_cast<BodyHealthHeld*>(state)->told;
                         told != body::Isolation::None)
                         outcome.isolation = told;
             }});
        ASSERT_EQ(game.RegisterModule("test_hold", std::move(module)), SessionModuleResult::Ok);
    }
    std::uint32_t AfterAFall(std::uint64_t player) {
        auto high = Support::StandingEye(*session, 100.0f, 104.0f);
        high.y += 6.0f;
        EXPECT_TRUE(Tick({Support::Arrival(player, high)}));
        EXPECT_TRUE(Wait(60));
        const auto health = Health(player).health;
        EXPECT_TRUE(Tick({{SessionEventKind::Depart, player, 1, {}}}));
        return health;
    }
};

TEST_F(BodyHealthHeld, TheSpeedThatAHeldBodyLostIsNoLanding) {
    EXPECT_LT(AfterAFall(3), kFullHealth);
    told = body::Isolation::Held;
    EXPECT_EQ(AfterAFall(4), kFullHealth);
}

TEST_F(BodyHealthHeld, ABodyStoppedOnTheGroundStillSettlesItsGear) {
    told = body::Isolation::Stopped;
    ASSERT_NO_FATAL_FAILURE(Equip(1));
    const auto before = Everything(*session);
    ASSERT_NO_FATAL_FAILURE(Kill(1));
    ASSERT_TRUE(Until([&] { return Health(1).gear == DeathGear::Settled; }, 60));
    EXPECT_EQ(Carried(1), 0u);
    EXPECT_EQ(Everything(*session), before);
}
} // namespace
