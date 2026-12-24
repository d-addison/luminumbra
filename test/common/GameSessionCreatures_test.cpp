#include "../support/GameSessionTestWorld.h"
#include "../support/SystemConfigVariants.h"
#include "ai/CreaturePersistence.h"
#include "ai/ThirstSystem.h"
#include "components/AlarmComponents.h"
#include "components/CircadianComponents.h"
#include "components/InstinctComponents.h"
#include "components/MigratoryComponents.h"
#include "components/PackHunterComponents.h"
#include "components/ScavengerComponent.h"
#include "components/TerritoryComponents.h"
#include "core/JobSystem.h"
#include "foliage/SpeciesRegistry.h"
#include "simulation/RegionObservation.h"
#include "systems/PhysicsSystem.h"
#include "systems/RegionalFoliage.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <limits>

namespace {
using namespace Luminumbra;
namespace C = Components;
namespace A = luminumbra::ai;
namespace F = luminumbra::foliage;
using C::CreatureTier;
using world::ActiveRegionLedger;
using world::GameSession;
using world::RegionKey;
using world::RegionState;
using Json = nlohmann::json;
constexpr RegionKey origin{0, 0};

struct CreatureWorld {
    TestSupport::SpeciesIdentityFixture fixture;
    JobSystem jobs;
    GameSession game;
    world::RegionSchedulerConfig schedule{.hold_ticks = 100, .reduced_shift = 4};
    Json founders;
    unsigned travel = 0;
    unsigned limit = 8;

    void Configure(GameSession& session) {
        session.SetRootPath(fixture.Root().string());
        session.SetJobSystem(&jobs);
        session.SetActiveRegionsEnabled(true);
        session.SetAetherStateEnabled(false);
        session.SetWeatherRainEnabled(false);
        session.SetRegionSchedulerConfig(schedule);
    }
    void Start(unsigned radius = 512, unsigned workers = 1, std::optional<unsigned> cap = {}) {
        jobs.startup(workers);
        Json policy = Json::parse(R"({
            "schema":"luminumbra.distant_policy.v1",
            "population":{"max_creatures":8,"max_per_species":8,"max_per_region":8},
            "creature_species":{"deer":{"coarse_need_rate_ppm":1000,"coarse_travel_m_per_cadence":0,
                "promote_distance_m":512,"lifespan_cadences":0,"reproduce_cadences":0}}
        })");
        policy["creature_species"]["deer"]["promote_distance_m"] = radius;
        if (!founders.is_null()) {
            policy["population"] = {{"max_creatures", limit},
                                    {"max_per_species", limit},
                                    {"max_per_region", limit},
                                    {"founders", founders}};
            policy["creature_species"]["deer"]["coarse_travel_m_per_cadence"] = travel;
        }
        if (cap)
            policy["plant_species"]["wheat"] = {{"max_cadence_shift", 1},
                                                {"resume_cap_ticks", *cap}};
        const auto path = fixture.Root() / "data/common/sim/distant_policy.json";
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path) << policy;
        Configure(game);
        ASSERT_TRUE(game.CreateWorld("Creature tiers", "777", "default"))
            << game.GetWorldOpenError();
        game.SetReplicatedSimulationAnchors({});
    }
    entt::entity Add(Vec3 position, bool physics = false) {
        auto& r = game.GetRegistry();
        const auto e = r.create();
        r.emplace<C::TransformComponent>(e).position = position;
        auto& creature = r.emplace<C::CreatureComponent>(e);
        creature.species_id = C::CreatureSpeciesId16("deer");
        creature.move_speed = 0;
        if (physics) {
            r.emplace<C::CreatureControllerComponent>(e, true);
            r.emplace<C::CreatureLocomotionStateComponent>(e, 1.f, 3.f, -1.f, true);
        }
        EXPECT_TRUE(game.AdmitCreature(e));
        return e;
    }
    void State(RegionKey key, RegionState state) {
        auto& record =
            const_cast<world::ActiveRegionRecord&>(game.GetActiveRegionLedger().records().at(key));
        record.state = state;
        record.wake_pending = false;
        record.under_hold = 0;
        record.cadence_shift = state == RegionState::Active ? 0 : 4;
        record.cadence_phase = ActiveRegionLedger::phase(key, record.cadence_shift);
        record.frozen_at = state == RegionState::Frozen ? game.GetWorldClock().tick() + 1 : 0;
    }
};
void Tick(GameSession& game) {
    ASSERT_EQ(game.TickSimulation(game.GetSimulationClock().fixed_dt()), 1u);
    if (const auto& fault = game.GetRegionSchedulerFault())
        FAIL() << fault->message;
}

TEST(GameSessionCreatures, RegionStateSelectsTierBeforeAdmission) {
    struct Case {
        RegionState state;
        unsigned distance;
        bool due;
        CreatureTier tier;
        bool full;
        bool coarse;
    };
    for (const auto& row :
         std::array{Case{RegionState::Active, 1024, true, CreatureTier::Full, true, false},
                    Case{RegionState::Active, 0, true, CreatureTier::Coarse, false, true},
                    Case{RegionState::Reduced, 1024, true, CreatureTier::Coarse, false, true},
                    Case{RegionState::Reduced, 1024, false, CreatureTier::Coarse, false, false},
                    Case{RegionState::Frozen, 1024, false, CreatureTier::Full, false, false}}) {
        SCOPED_TRACE(testing::Message()
                     << static_cast<int>(row.state) << " " << row.distance << " " << row.due);
        CreatureWorld world;
        ASSERT_NO_FATAL_FAILURE(world.Start(row.distance));
        auto& game = world.game;
        // The owner is outside the visit disc but within the authored Full radius.
        game.SetReplicatedSimulationAnchors({{-600, 100, 10}});
        const auto tick = row.state == RegionState::Reduced && row.due
                              ? 16u + ActiveRegionLedger::phase(origin, 4)
                              : 1u;
        while (game.GetWorldClock().tick() + 1 < tick)
            ASSERT_NO_FATAL_FAILURE(Tick(game));
        const auto e = world.Add({10, 100, 10});
        auto& r = game.GetRegistry();
        auto& genome = r.emplace<C::CreatureGenomeComponent>(e);
        r.get<C::CreatureRegionComponent>(e).region_stamp = 0;
        world.State(origin, row.state);
        ASSERT_NO_FATAL_FAILURE(Tick(game));
        ASSERT_EQ(game.GetActiveRegionLedger().records().at(origin).state, row.state);
        const auto& admission = r.ctx().get<A::CreatureTickAdmission>();
        EXPECT_EQ(admission.Allows(e), row.full);
        EXPECT_EQ(admission.AllowsCoarse(e), row.coarse);
        EXPECT_EQ(genome.age_ticks, row.full ? 1u : 0u);
        const auto& coarse = r.get<C::CreatureCoarseComponent>(e);
        EXPECT_EQ(coarse.tier, row.tier);
        EXPECT_EQ(coarse.age_cadences, row.coarse ? 1u : 0u);
    }
}

void CheckCorner(bool physics, RegionKey sealed, bool frozen, bool blocked, bool tie = false) {
    SCOPED_TRACE(testing::Message()
                 << physics << " " << sealed.x << "," << sealed.z << " " << frozen << " " << tie);
    CreatureWorld world;
    ASSERT_NO_FATAL_FAILURE(world.Start(1024));
    auto& game = world.game;
    game.SetReplicatedSimulationAnchors({{-39, 100, -39}});
    const Vec3 start{511.99951171875f, 100, tie ? 511.99951171875f : 511.9999084472656f};
    const Vec3 end{512.001708984375f, 100, tie ? 512.001708984375f : 512.00103759765625f};
    const auto e = world.Add(start, physics);
    const auto delta = end - start;
    const auto predator = world.Add(start - 1024.f * delta);
    auto& r = game.GetRegistry();
    r.get<C::CreatureComponent>(predator).is_predator = true;
    const auto dt = static_cast<float>(game.GetSimulationClock().fixed_dt());
    auto& creature = r.get<C::CreatureComponent>(e);
    creature.move_speed = std::sqrt(delta.x * delta.x + delta.z * delta.z) / (1.5f * dt);
    A::EcologyTuning tuning;
    tuning.catch_radius = 0;
    game.SetEcologyTuning(tuning);
    for (const auto key : {RegionKey{0, 1}, RegionKey{1, 0}, RegionKey{1, 1}}) {
        if (key != sealed)
            game.PinActiveRegion(key, true);
        else if (frozen) {
            game.NotifyGroundObjectEdit(
                {static_cast<float>(key.x) * 512 + 8, 100, static_cast<float>(key.z) * 512 + 8});
            world.State(key, RegionState::Frozen);
        }
    }
    ASSERT_NO_FATAL_FAILURE(Tick(game));
    ASSERT_EQ(start.x + creature.wish_x * dt, end.x);
    ASSERT_EQ(start.z + creature.wish_z * dt, end.z);
    const auto& records = game.GetActiveRegionLedger().records();
    if (frozen) {
        ASSERT_EQ(records.at(sealed).state, RegionState::Frozen);
    } else {
        ASSERT_FALSE(records.contains(sealed));
    }
    const auto actual = r.get<C::TransformComponent>(e).position;
    EXPECT_EQ(actual.x, blocked ? start.x : end.x);
    EXPECT_EQ(actual.z, blocked ? start.z : end.z);
    const auto& owner = r.get<C::CreatureRegionComponent>(e);
    EXPECT_EQ(owner.owner_x, blocked ? 0 : 1);
    EXPECT_EQ(owner.owner_z, blocked ? 0 : 1);
    if (physics) {
        ASSERT_TRUE(r.all_of<C::CreaturePhysicsComponent>(e));
        const auto handle = r.get<C::CreaturePhysicsComponent>(e).avatar_index;
        EXPECT_EQ(game.GetPhysicsSystem()->get_avatar_position(handle), actual);
    }
}
TEST(GameSessionCreatures, KinematicCornerChecksActualFloatSegment) {
    for (bool frozen : {false, true}) {
        ASSERT_NO_FATAL_FAILURE(CheckCorner(false, {0, 1}, frozen, true));
        ASSERT_NO_FATAL_FAILURE(CheckCorner(false, {1, 0}, frozen, false));
    }
}
TEST(GameSessionCreatures, ControllerCornerChecksActualFloatSegment) {
    for (bool frozen : {false, true}) {
        ASSERT_NO_FATAL_FAILURE(CheckCorner(true, {0, 1}, frozen, true));
        ASSERT_NO_FATAL_FAILURE(CheckCorner(true, {1, 0}, frozen, false));
    }
}
TEST(GameSessionCreatures, ExactTieRequiresBothSidesAndEndpoint) {
    for (bool physics : {false, true})
        for (const auto key : {RegionKey{0, 1}, RegionKey{1, 0}, RegionKey{1, 1}})
            ASSERT_NO_FATAL_FAILURE(CheckCorner(physics, key, false, true, true));
}

TEST(GameSessionCreatures, ControllerNeedsValidStateBeforeAllocatingIdentity) {
    CreatureWorld world;
    ASSERT_NO_FATAL_FAILURE(world.Start());
    auto& game = world.game;
    auto& r = game.GetRegistry();
    const auto e = r.create();
    r.emplace<C::TransformComponent>(e).position = {10, 100, 10};
    r.emplace<C::CreatureComponent>(e).species_id = C::CreatureSpeciesId16("deer");
    r.emplace<C::CreatureControllerComponent>(e, true);
    const auto next = game.GetActiveRegionLedger().next_persistent_id();
    EXPECT_FALSE(game.AdmitCreature(e));
    auto& state = r.emplace<C::CreatureLocomotionStateComponent>(e);
    state.velocity_z = std::numeric_limits<float>::infinity();
    EXPECT_FALSE(game.AdmitCreature(e));
    EXPECT_EQ(game.GetActiveRegionLedger().next_persistent_id(), next);
    state.velocity_z = 0;
    EXPECT_TRUE(game.AdmitCreature(e));
}

TEST(GameSessionCreatures, CreatureStepsAndHandleRemovalAreIsolatedFromHostAvatars) {
    Systems::PhysicsSystem physics;
    physics.startup();
    const Vec3 at{4, 150, 8}, velocity{1, -3, 2};
    const auto host = physics.create_avatar_character(at);
    const auto creature = physics.create_creature_avatar(at, velocity, false);
    const auto held = physics.create_creature_avatar(at, velocity, true);
    ASSERT_NE(host, creature);
    EXPECT_EQ(physics.get_avatar_velocity(creature), velocity);
    EXPECT_TRUE(physics.is_avatar_grounded(held));
    constexpr auto dt = 1.f / 30.f;
    physics.step_creature_avatar(creature, {2, 1}, dt);
    const auto moved = physics.get_avatar_position(creature);
    EXPECT_LT(moved.y, at.y);
    EXPECT_EQ(physics.get_avatar_position(host), at);
    EXPECT_EQ(physics.get_avatar_position(held), at);
    physics.update_avatars(dt);
    EXPECT_LT(physics.get_avatar_position(host).y, at.y);
    EXPECT_EQ(physics.get_avatar_position(creature), moved);
    physics.remove_avatar_character(creature);
    const auto fresh = physics.create_creature_avatar(at, velocity, false);
    ASSERT_NE(fresh, creature);
    physics.remove_avatar_character(creature);
    EXPECT_EQ(physics.get_avatar_position(fresh), at);
    EXPECT_EQ(physics.get_avatar_position(held), at);
    EXPECT_EQ(physics.avatar_character_slot_count(), 1u);
}

// Moves both sessions' anchor to x and ticks each once.
void TickBothAt(GameSession& game, GameSession& restored, float x) {
    for (auto* session : {&game, &restored}) {
        session->SetReplicatedSimulationAnchors({{x, 150, 100}});
        ASSERT_NO_FATAL_FAILURE(Tick(*session));
    }
}
void ControllerJourney(unsigned workers, std::vector<std::string>& hashes) {
    CreatureWorld world;
    ASSERT_NO_FATAL_FAILURE(world.Start(32, workers));
    auto& game = world.game;
    const Vec3 start{100, 150, 100};
    const auto e = world.Add(start, true);
    world.Add({110, 150, 100}, true);
    auto& r = game.GetRegistry();
    ASSERT_TRUE(r.all_of<C::CreatureRegionComponent>(e));
    const auto id = r.get<C::CreatureRegionComponent>(e).persistent_id;
    auto& needs = r.emplace<C::NeedsComponent>(e).needs;
    needs.push_back({"rest", .25f, 0.f});
    r.get<C::CreatureComponent>(e).hunger = .125f;
    r.emplace<C::ThirstComponent>(e).thirst = .25f;
    game.SetReplicatedSimulationAnchors({start});
    ASSERT_NO_FATAL_FAILURE(Tick(game));
    ASSERT_TRUE(r.all_of<C::CreaturePhysicsComponent>(e));
    const auto first = r.get<C::CreaturePhysicsComponent>(e).avatar_index;
    const auto& locomotion = r.get<C::CreatureLocomotionStateComponent>(e);
    EXPECT_EQ(locomotion.velocity_y, 0.f);
    EXPECT_FALSE(locomotion.grounded);
    const auto after = r.get<C::TransformComponent>(e).position;
    EXPECT_EQ(after.y, start.y);
    EXPECT_EQ(game.GetPhysicsSystem()->get_avatar_position(first), after);
    const auto hunger = A::coarse_detail::Pressure(r.get<C::CreatureComponent>(e).hunger);
    const auto thirst = A::coarse_detail::Pressure(r.get<C::ThirstComponent>(e).thirst);
    hashes.push_back(A::ComputeEcologySubHash(r));

    // Full is retained through the 64 m hysteresis band, then hands off.
    game.SetReplicatedSimulationAnchors({{4, 150, 100}});
    ASSERT_NO_FATAL_FAILURE(Tick(game));
    ASSERT_TRUE(r.all_of<C::CreaturePhysicsComponent>(e));
    EXPECT_EQ(r.get<C::CreaturePhysicsComponent>(e).avatar_index, first);
    const auto vertical = locomotion.velocity_y;
    EXPECT_LT(vertical, 0.f);
    EXPECT_LT(r.get<C::TransformComponent>(e).position.y, start.y);
    game.SetReplicatedSimulationAnchors({{3, 150, 100}});
    ASSERT_NO_FATAL_FAILURE(Tick(game));
    EXPECT_FALSE(r.all_of<C::CreaturePhysicsComponent>(e));
    EXPECT_EQ(game.GetPhysicsSystem()->get_avatar_position(first), Vec3(0));
    EXPECT_EQ(locomotion.velocity_y, vertical);
    const auto& coarse = r.get<C::CreatureCoarseComponent>(e);
    ASSERT_EQ(coarse.tier, CreatureTier::Coarse);
    EXPECT_EQ(coarse.age_cadences, 1u);
    EXPECT_GE(coarse.hunger_ppm, hunger + 1000);
    EXPECT_GE(coarse.thirst_ppm, thirst + 1000);
    ASSERT_EQ(coarse.needs.size(), 1u);
    EXPECT_EQ(coarse.needs.front().pressure_ppm, 251000u);
    hashes.push_back(A::ComputeEcologySubHash(r));
    ASSERT_TRUE(game.SaveWorldState());
    GameSession restored;
    world.Configure(restored);
    ASSERT_TRUE(restored.LoadWorld(game.GetMetadata().worldId)) << restored.GetWorldOpenError();
    EXPECT_EQ(A::ComputeEcologySubHash(restored.GetRegistry()), hashes.back());
    for (float x : {60.f, 68.f, 100.f}) {
        ASSERT_NO_FATAL_FAILURE(TickBothAt(game, restored, x));
        hashes.push_back(A::ComputeEcologySubHash(r));
        EXPECT_EQ(A::ComputeEcologySubHash(restored.GetRegistry()), hashes.back());
        EXPECT_EQ(coarse.tier, x == 60.f ? CreatureTier::Coarse : CreatureTier::Full);
    }
    EXPECT_EQ(r.get<C::CreatureRegionComponent>(e).persistent_id, id);
    EXPECT_EQ(coarse.age_cadences, 2u);
    EXPECT_FLOAT_EQ(needs.front().pressure, .252f);
    EXPECT_LT(locomotion.velocity_y, vertical);
    ASSERT_TRUE(r.all_of<C::CreaturePhysicsComponent>(e));
    EXPECT_NE(r.get<C::CreaturePhysicsComponent>(e).avatar_index, first);
    ASSERT_TRUE(game.SaveWorldState());
    ASSERT_TRUE(restored.LoadWorldState()) << restored.GetWorldOpenError();
    EXPECT_EQ(A::ComputeEcologySubHash(restored.GetRegistry()), hashes.back());
    restored.SetReplicatedSimulationAnchors({start});
    ASSERT_NO_FATAL_FAILURE(Tick(restored));
    ASSERT_NO_FATAL_FAILURE(Tick(game));
    hashes.push_back(A::ComputeEcologySubHash(r));
    EXPECT_EQ(A::ComputeEcologySubHash(restored.GetRegistry()), hashes.back());
    const auto before = A::ComputeEcologySubHash(r);
    game.SetReplicatedSimulationAnchors({});
    world.State(origin, RegionState::Frozen);
    ASSERT_NO_FATAL_FAILURE(Tick(game));
    EXPECT_EQ(A::ComputeEcologySubHash(r), before);
    EXPECT_TRUE(r.view<C::CreaturePhysicsComponent>().empty());
}
TEST(GameSessionCreatures, ControllerContinuationAcrossTiersWorkersAndReload) {
    std::vector<std::string> one, two;
    ASSERT_NO_FATAL_FAILURE(ControllerJourney(1, one));
    ASSERT_NO_FATAL_FAILURE(ControllerJourney(2, two));
    EXPECT_EQ(one, two);
}

TEST(GameSessionCreatures, OverlappingVisitsUseHabitatAndDeferFirstControllerTick) {
    for (const bool suitable : {false, true}) {
        SCOPED_TRACE(suitable);
        CreatureWorld world;
        if (!suitable)
            world.fixture.Write("deer.json", R"({"id":"deer","biomes":["absent-habitat"]})");
        world.founders = Json::array({"deer"});
        world.limit = 1;
        ASSERT_NO_FATAL_FAILURE(world.Start(2048));
        auto& game = world.game;
        auto& registry = game.GetRegistry();
        const Vec3 centre{256, 0, 256};
        game.SetReplicatedSimulationAnchors({centre, centre});
        const auto cursor = game.GetActiveRegionLedger().next_persistent_id();
        ASSERT_NO_FATAL_FAILURE(Tick(game));
        const RegionKey first{-1, -1};
        const auto& batch = game.GetRegionSchedule().activations;
        ASSERT_EQ(batch.size(), ActiveRegionLedger::kActivationBudget);
        EXPECT_EQ(batch.front(), first);
        EXPECT_TRUE(game.GetActiveRegionLedger().population_decided(first));
        EXPECT_EQ(game.GetActiveRegionLedger().records().at(first).populated, suitable);
        EXPECT_EQ(game.GetActiveRegionLedger().next_persistent_id(), cursor + (suitable ? 1 : 0));
        auto owners = registry.view<C::CreatureRegionComponent>();
        if (!suitable) {
            EXPECT_TRUE(owners.empty());
            continue;
        }
        ASSERT_EQ(owners.size(), 1u);
        const auto entity = *owners.begin();
        EXPECT_EQ(registry.get<C::CreatureCoarseComponent>(entity).tier, CreatureTier::Full);
        EXPECT_FALSE(registry.all_of<C::CreaturePhysicsComponent>(entity));
        ASSERT_NO_FATAL_FAILURE(Tick(game));
        EXPECT_TRUE(registry.all_of<C::CreaturePhysicsComponent>(entity));
        EXPECT_EQ(registry.get<C::CreatureRegionComponent>(entity).persistent_id, cursor);
        EXPECT_EQ(owners.size(), 1u);
    }
}

TEST(GameSessionCreatures, FounderTravelsAcrossCheckpointAndReturnsToCoarseWithSameId) {
    CreatureWorld world;
    world.founders = Json::array({"deer"});
    world.limit = 1;
    world.travel = 512;
    ASSERT_NO_FATAL_FAILURE(world.Start(32));
    auto& game = world.game;
    auto& registry = game.GetRegistry();
    game.PinActiveRegion(origin, true);
    ASSERT_NO_FATAL_FAILURE(Tick(game));
    auto owners = registry.view<C::CreatureRegionComponent>();
    ASSERT_EQ(owners.size(), 1u);
    const auto entity = *owners.begin();
    const auto id = registry.get<C::CreatureRegionComponent>(entity).persistent_id;
    auto& state = registry.get<C::CreatureCoarseComponent>(entity);
    ASSERT_EQ(state.tier, CreatureTier::Coarse);
    EXPECT_EQ(state.age_cadences, 0u);
    EXPECT_FALSE(registry.all_of<C::CreaturePhysicsComponent>(entity));
    state.travel_pending = true;
    state.destination_x = 1;
    state.destination_z = 0;
    const RegionKey destination{1, 0};
    game.PinActiveRegion(destination, true);
    const auto cursor = game.GetActiveRegionLedger().next_persistent_id();
    ASSERT_TRUE(game.SaveWorldState());
    GameSession restored;
    world.Configure(restored);
    ASSERT_TRUE(restored.LoadWorld(game.GetMetadata().worldId)) << restored.GetWorldOpenError();
    auto& copy = restored.GetRegistry();
    ASSERT_EQ(copy.view<C::CreatureRegionComponent>().size(), 1u);
    const auto other = *copy.view<C::CreatureRegionComponent>().begin();
    ASSERT_EQ(A::ComputeEcologySubHash(registry), A::ComputeEcologySubHash(copy));
    const auto step = [&](const std::vector<Vec3>& anchors) {
        for (auto* branch : {&game, &restored}) {
            branch->SetReplicatedSimulationAnchors(anchors);
            ASSERT_NO_FATAL_FAILURE(Tick(*branch));
            EXPECT_EQ(branch->GetActiveRegionLedger().next_persistent_id(), cursor);
        }
        // Only the restored branch is watched, so the comparisons below also show that
        // the region panel leaves a populated world untouched.
        const auto panel = Luminumbra::simulation::ObserveRegions(restored.GetActiveRegionLedger(),
                                                                  restored.GetRegionSchedule(),
                                                                  restored.GetFieldPages());
        EXPECT_EQ(panel.tick, restored.GetActiveRegionLedger().tick());
        EXPECT_FALSE(panel.rows.empty());
        EXPECT_EQ(A::ComputeEcologySubHash(registry), A::ComputeEcologySubHash(copy));
        EXPECT_EQ(game.GetActiveRegionLedger().canonical_bytes(),
                  restored.GetActiveRegionLedger().canonical_bytes());
        EXPECT_EQ(copy.get<C::CreatureRegionComponent>(other).persistent_id, id);
        EXPECT_EQ(registry.get<C::CreatureRegionComponent>(entity).persistent_id, id);
    };
    ASSERT_NO_FATAL_FAILURE(step({}));
    ASSERT_EQ(registry.get<C::CreatureRegionComponent>(entity).owner_x, 1);
    EXPECT_FALSE(game.GetActiveRegionLedger().records().at(origin).populated);
    EXPECT_TRUE(game.GetActiveRegionLedger().population_decided(origin));
    EXPECT_TRUE(game.GetActiveRegionLedger().population_decided(destination));
    EXPECT_EQ(state.age_cadences, 1u);
    EXPECT_EQ(state.hunger_ppm, 1000u);
    const auto arrival = registry.get<C::TransformComponent>(entity).position;
    ASSERT_NO_FATAL_FAILURE(step({arrival}));
    EXPECT_EQ(state.tier, CreatureTier::Full);
    ASSERT_TRUE(registry.all_of<C::CreaturePhysicsComponent>(entity));
    EXPECT_TRUE(copy.all_of<C::CreaturePhysicsComponent>(other));
    ASSERT_NO_FATAL_FAILURE(step({}));
    EXPECT_EQ(state.tier, CreatureTier::Coarse);
    EXPECT_EQ(state.age_cadences, 2u);
    EXPECT_FALSE(registry.all_of<C::CreaturePhysicsComponent>(entity));
    EXPECT_FALSE(copy.all_of<C::CreaturePhysicsComponent>(other));
}

void PopulateInOrder(unsigned workers, bool reverse, std::vector<std::string>& observations) {
    CreatureWorld world;
    world.founders = Json::array({"deer"});
    ASSERT_NO_FATAL_FAILURE(world.Start(0, workers));
    auto& game = world.game;
    auto& registry = game.GetRegistry();
    std::vector<RegionKey> keys;
    for (int x = -4; x <= 4; ++x)
        keys.push_back({x, -1});
    if (reverse)
        std::reverse(keys.begin(), keys.end());
    for (const auto key : keys)
        game.PinActiveRegion(key, true);
    const auto subscribe = [&](GameSession& branch) {
        branch.GetSimulationEventBus().subscribe([&observations](const auto& event) {
            if (event.topic == "region.activated")
                observations.push_back(std::to_string(event.tick) + "/" + event.payload);
        });
    };
    subscribe(game);
    ASSERT_NO_FATAL_FAILURE(Tick(game));
    ASSERT_EQ(observations.size(), ActiveRegionLedger::kActivationBudget);
    EXPECT_EQ(observations.front(), "1/-4,-1,first");
    EXPECT_EQ(observations.back(), "1/3,-1,first");
    ASSERT_EQ(registry.view<C::CreatureRegionComponent>().size(), 8u);
    EXPECT_FALSE(game.GetActiveRegionLedger().population_decided({4, -1}));
    observations.push_back(A::ComputeEcologySubHash(registry));
    ASSERT_TRUE(game.SaveWorldState());

    GameSession resumed;
    world.Configure(resumed);
    ASSERT_TRUE(resumed.LoadWorld(game.GetMetadata().worldId)) << resumed.GetWorldOpenError();
    resumed.SetReplicatedSimulationAnchors({});
    subscribe(resumed);
    ASSERT_NO_FATAL_FAILURE(Tick(game));
    ASSERT_NO_FATAL_FAILURE(Tick(resumed));
    ASSERT_EQ(observations.size(), 11u);
    EXPECT_EQ(observations.at(9), "2/4,-1,first");
    EXPECT_EQ(observations.back(), "2/4,-1,first");
    EXPECT_TRUE(game.GetActiveRegionLedger().population_decided({4, -1}));
    EXPECT_EQ(game.GetActiveRegionLedger().canonical_bytes(),
              resumed.GetActiveRegionLedger().canonical_bytes());
    observations.push_back(A::ComputeEcologySubHash(registry));
    EXPECT_EQ(A::ComputeEcologySubHash(resumed.GetRegistry()), observations.back());

    // A capped decision stays empty and an extinct population stays extinct.
    const auto cursor = game.GetActiveRegionLedger().next_persistent_id();
    while (!registry.view<C::CreatureComponent>().empty())
        registry.destroy(*registry.view<C::CreatureComponent>().begin());
    ASSERT_TRUE(game.SaveWorldState());
    ASSERT_TRUE(resumed.LoadWorldState()) << resumed.GetWorldOpenError();
    resumed.SetReplicatedSimulationAnchors({});
    ASSERT_NO_FATAL_FAILURE(Tick(resumed));
    EXPECT_TRUE(resumed.GetRegistry().view<C::CreatureComponent>().empty());
    EXPECT_EQ(resumed.GetActiveRegionLedger().next_persistent_id(), cursor);
    EXPECT_TRUE(resumed.GetRegionSchedule().activations.empty());
}

TEST(GameSessionCreatures, ActivationBudgetSurvivesReloadAndIgnoresPinOrderAndWorkers) {
    std::vector<std::string> one, two;
    ASSERT_NO_FATAL_FAILURE(PopulateInOrder(1, false, one));
    ASSERT_NO_FATAL_FAILURE(PopulateInOrder(2, true, two));
    EXPECT_EQ(one, two);
}

TEST(GameSessionCreatures, FoundersGetTheBehavioursOfTheirSpecies) {
    CreatureWorld world;
    world.founders = Json::array({"deer"});
    world.limit = 1;
    ASSERT_NO_FATAL_FAILURE(world.Start(32));
    auto& registry = world.game.GetRegistry();
    world.game.PinActiveRegion(origin, true);
    ASSERT_NO_FATAL_FAILURE(Tick(world.game));
    const auto owners = registry.view<C::CreatureRegionComponent>();
    ASSERT_EQ(owners.size(), 1u);
    const auto entity = *owners.begin();
    const bool has_prey_behaviours = registry.all_of<C::AlarmComponent,
                                                     C::CircadianComponent,
                                                     C::MigratoryComponent,
                                                     C::TerritoryComponent>(entity);
    ASSERT_TRUE(has_prey_behaviours);
    const bool has_predator_behaviours =
        registry.any_of<C::PackHunterComponent, C::ScavengerComponent>(entity);
    EXPECT_FALSE(has_predator_behaviours);
    const auto& home = registry.get<C::TerritoryComponent>(entity);
    const auto& position = registry.get<C::TransformComponent>(entity).position;
    EXPECT_EQ(home.established, 1u);
    EXPECT_EQ(home.home_x, position.x);
    EXPECT_EQ(home.home_z, position.z);
}

TEST(GameSessionCreatures, RefusedActivationDoesNotConsumeIdsOrLeaveFounders) {
    CreatureWorld world;
    world.founders = Json::array({"deer", "deer"});
    ASSERT_NO_FATAL_FAILURE(world.Start());
    auto& game = world.game;
    auto& bus = game.GetSimulationEventBus();
    const auto exhausted = std::numeric_limits<std::uint64_t>::max();
    bus.install_pending(luminumbra::simulation::OrderedEventBus::prepare_pending({}, exhausted));
    game.PinActiveRegion(origin, true);
    const auto cursor = game.GetActiveRegionLedger().next_persistent_id();
    EXPECT_EQ(game.TickSimulation(game.GetSimulationClock().fixed_dt()), 1u);
    ASSERT_TRUE(game.GetRegionSchedulerFault());
    EXPECT_FALSE(game.GetActiveRegionLedger().population_decided(origin));
    EXPECT_EQ(game.GetActiveRegionLedger().next_persistent_id(), cursor);
    EXPECT_TRUE(game.GetRegistry().view<C::CreatureComponent>().empty());
    EXPECT_EQ(bus.next_sequence(), exhausted);
    EXPECT_EQ(bus.pending_count(), 0u);
}

constexpr Vec3 plantPosition{8, 0, 8};
void Plant(CreatureWorld& world, unsigned cap, entt::entity& e) {
    ASSERT_NO_FATAL_FAILURE(world.Start(512, 1, cap));
    auto& game = world.game;
    auto& r = game.GetRegistry();
    game.NotifyGroundObjectEdit(plantPosition);
    auto& ledger = const_cast<ActiveRegionLedger&>(game.GetActiveRegionLedger());
    std::uint64_t id = 0;
    ASSERT_TRUE(ledger.allocate_persistent_id(id));
    e = TestSupport::ClockTestPlant(r, plantPosition, id);
    r.emplace<C::PlantRegionComponent>(e, id, 0, 0, 0u);
    r.get<C::PlantGrowthComponent>(e).species_id = F::SpeciesId16("wheat");
    r.emplace<C::MortalComponent>(e).age_ticks = 10;
}
TEST(GameSessionCreatures, PlantCadenceUsesSpeciesPhaseWithoutAdvancingPages) {
    CreatureWorld world;
    entt::entity e = entt::null;
    ASSERT_NO_FATAL_FAILURE(Plant(world, 2, e));
    auto& game = world.game;
    auto& r = game.GetRegistry();
    world.State(origin, RegionState::Reduced);
    const auto tick = 2u + ActiveRegionLedger::phase(origin, 1);
    ASSERT_NE(tick, ActiveRegionLedger::phase(origin, 4));
    const auto& age = r.get<C::MortalComponent>(e).age_ticks;
    const auto& stamp = r.get<C::PlantRegionComponent>(e).region_stamp;
    while (game.GetWorldClock().tick() < tick)
        ASSERT_NO_FATAL_FAILURE(Tick(game));
    ASSERT_TRUE(game.GetRegionSchedule().due.empty());
    EXPECT_EQ(age, 10u + tick);
    EXPECT_EQ(stamp, tick);
    EXPECT_TRUE(game.GetFieldPages().soil().pages().empty());
    ASSERT_NO_FATAL_FAILURE(Tick(game));
    EXPECT_EQ(age, 10u + tick);
    EXPECT_EQ(stamp, tick);
}
void Thaw(CreatureWorld& world) {
    auto& game = world.game;
    ASSERT_NO_FATAL_FAILURE(Tick(game));
    // Over budget for four ticks. The owner first becomes Reduced on an
    // off-phase tick, then freezes with a real history token.
    ASSERT_EQ(ActiveRegionLedger::phase(origin, 1), 1u);
    for (int i = 0; i < 4; ++i) {
        game.RecordActiveRegionWork({.key = origin, .entity_updates = 1});
        ASSERT_NO_FATAL_FAILURE(Tick(game));
        ASSERT_EQ(game.GetActiveRegionLedger().records().at(origin).state,
                  i == 0 ? RegionState::Reduced : RegionState::Frozen);
    }
    ASSERT_EQ(game.GetActiveRegionLedger().records().at(origin).frozen_at, 3u);
    game.SetReplicatedSimulationAnchors({plantPosition});
    ASSERT_NO_FATAL_FAILURE(Tick(game));
    ASSERT_EQ(game.GetActiveRegionLedger().records().at(origin).state, RegionState::Active);
}
TEST(GameSessionCreatures, PlantResumeIsClippedAndAcknowledgedOnce) {
    CreatureWorld world;
    world.schedule = {.work_limit = 0, .hold_ticks = 1, .reduced_shift = 4};
    entt::entity e = entt::null;
    ASSERT_NO_FATAL_FAILURE(Plant(world, 2, e));
    auto& game = world.game;
    auto& r = game.GetRegistry();
    const auto& age = r.get<C::MortalComponent>(e).age_ticks;
    auto& feeder = r.emplace<C::SoilFeederComponent>(e);
    feeder.uptake = 4096;
    const auto draw = 4096u * static_cast<unsigned>(F::SoilStageWeight(0)) / 16u;
    ASSERT_NO_FATAL_FAILURE(Thaw(world));
    EXPECT_EQ(age, 13u);
    EXPECT_EQ(feeder.absorbed, 3 * draw);
    EXPECT_EQ(game.GetActiveRegionLedger().records().at(origin).frozen_at, 0u);
    ASSERT_NO_FATAL_FAILURE(Tick(game));
    EXPECT_EQ(age, 14u);
}
TEST(GameSessionCreatures, PlantZeroResumePreventsUptakeAcrossRestart) {
    CreatureWorld world;
    world.schedule = {.work_limit = 0, .hold_ticks = 1, .reduced_shift = 4};
    entt::entity e = entt::null;
    ASSERT_NO_FATAL_FAILURE(Plant(world, 0, e));
    auto& game = world.game;
    auto& r = game.GetRegistry();
    auto& feeder = r.emplace<C::SoilFeederComponent>(e);
    feeder.uptake = 4096;
    ASSERT_NO_FATAL_FAILURE(Thaw(world));
    const auto draw = 4096u * static_cast<unsigned>(F::SoilStageWeight(0)) / 16u;
    EXPECT_EQ(feeder.absorbed, draw);
    EXPECT_EQ(r.get<C::MortalComponent>(e).age_ticks, 11u);
    EXPECT_EQ(r.get<C::PlantRegionComponent>(e).region_stamp, game.GetWorldClock().tick());
    EXPECT_EQ(r.get<C::PlantGrowthComponent>(e).last_tick, game.GetWorldClock().tick());
    EXPECT_EQ(game.GetActiveRegionLedger().records().at(origin).frozen_at, 0u);
    const auto soil = game.GetFieldPages().soil().sample({8, 8}, -1);
    EXPECT_GT(soil, F::kSoilBaseline - static_cast<int>(draw));
    ASSERT_TRUE(game.SaveWorldState());
    GameSession reopened;
    world.Configure(reopened);
    ASSERT_TRUE(reopened.LoadWorld(game.GetMetadata().worldId)) << reopened.GetWorldOpenError();
    reopened.SetReplicatedSimulationAnchors({plantPosition});
    EXPECT_EQ(reopened.GetFieldPages().soil().sample({8, 8}, -1), soil);
    ASSERT_NO_FATAL_FAILURE(Tick(reopened));
    ASSERT_NO_FATAL_FAILURE(Tick(game));
    EXPECT_EQ(reopened.GetFieldPages().soil().sample({8, 8}, -1),
              game.GetFieldPages().soil().sample({8, 8}, -1));
    auto& other = reopened.GetRegistry();
    ASSERT_EQ(other.view<C::SoilFeederComponent>().size(), 1u);
    const auto restored = *other.view<C::SoilFeederComponent>().begin();
    EXPECT_EQ(other.get<C::SoilFeederComponent>(restored).absorbed, 2 * draw);
    EXPECT_EQ(other.get<C::MortalComponent>(restored).age_ticks, 12u);
}

TEST(GameSessionCreatures, AShippedNewWorldHasPersistentAnimals) {
    const TestSupport::HeadlessRoot root;
    const auto source = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "data/common";
    for (const auto* folder : {"creatures/species", "sim"}) {
        std::filesystem::create_directories(root.path() / "data/common" / folder);
        std::filesystem::copy(source / folder, root.path() / "data/common" / folder);
    }
    JobSystem jobs;
    jobs.startup(1);
    const auto configure = [&](GameSession& game) {
        game.SetRootPath(root.root_string());
        game.SetJobSystem(&jobs);
        game.SetActiveRegionsEnabled(true);
    };
    GameSession game;
    configure(game);
    ASSERT_TRUE(game.CreateWorld("Wildlife", "1337", "default")) << game.GetWorldOpenError();
    game.SetReplicatedSimulationAnchors({});
    for (int x = -2; x < 2; ++x)
        for (int z = -2; z < 2; ++z)
            game.PinActiveRegion({x, z}, true);
    // Eight regions are populated on each tick.
    for (int tick = 0; tick < 3; ++tick)
        ASSERT_NO_FATAL_FAILURE(Tick(game));
    const auto animals = game.GetRegistry().view<C::CreatureRegionComponent>().size();
    EXPECT_GT(animals, 16u);

    ASSERT_TRUE(game.SaveWorldState());
    GameSession restored;
    configure(restored);
    ASSERT_TRUE(restored.LoadWorld(game.GetMetadata().worldId)) << restored.GetWorldOpenError();
    EXPECT_EQ(restored.GetRegistry().view<C::CreatureRegionComponent>().size(), animals);
}
} // namespace
