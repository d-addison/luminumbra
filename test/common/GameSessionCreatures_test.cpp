#include "../support/GameSessionTestWorld.h"
#include "../support/SystemConfigVariants.h"
#include "ai/CreatureBodyCodec.h"
#include "ai/CreaturePersistence.h"
#include "ai/CreatureReproductionSystem.h"
#include "ai/ThirstSystem.h"
#include "components/AlarmComponents.h"
#include "components/CircadianComponents.h"
#include "components/InstinctComponents.h"
#include "components/MigratoryComponents.h"
#include "components/PackHunterComponents.h"
#include "components/ScavengerComponent.h"
#include "components/TerritoryComponents.h"
#include "components/ThirstComponents.h"
#include "core/JobSystem.h"
#include "foliage/SpeciesRegistry.h"
#include "simulation/RegionObservation.h"
#include "simulation/SimulationIdentity.h"
#include "systems/CropLifecycleSystem.h"
#include "systems/PhysicsSystem.h"
#include "systems/RegionalFoliage.h"
#include "world/DrinkingPlaces.h"
#include "world/SceneSolids.h"
#include "world/TerrainSpawn.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <tuple>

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

// The first level, dry stretch of the terrain that holds a trunk 1.5 m before a square edge and
// room for every place an animal can be moved to around it. Not finite when there is none.
Vec3 TrunkBesideASquareEdge(const Systems::SHIELD_WorldSystem& terrain) {
    constexpr float kEdge = static_cast<float>(A::WildlifeBounds::kSquareMm / 1000);
    constexpr int kReach = 8;
    for (float edge = 2 * kEdge; edge <= 6 * kEdge; edge += kEdge) {
        for (float z = 24; z <= 488; z += 8) {
            bool open = true;
            for (int dz = -kReach; dz <= kReach && open; ++dz)
                for (int dx = -kReach; dx <= kReach && open; ++dx)
                    open = World::ViableSpawn(
                        terrain, edge + static_cast<float>(dx), z + static_cast<float>(dz));
            if (open)
                return {edge - 1.5f, terrain.GetTerrainHeightAt(edge - 1.5f, z), z};
        }
    }
    return {std::numeric_limits<float>::quiet_NaN(), 0, 0};
}

struct CreatureWorld {
    TestSupport::SpeciesIdentityFixture fixture;
    JobSystem jobs;
    GameSession game;
    world::RegionSchedulerConfig schedule{.hold_ticks = 100, .reduced_shift = 4};
    Json founders;
    Json bounds;
    unsigned travel = 0;
    unsigned limit = 8;
    // Stands a trunk on level, dry ground beside a square edge. Where it stands is set when the
    // world is created.
    bool trunk = false;
    Vec3 trunk_at{};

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
        if (!bounds.is_null()) {
            policy["population"]["bounds"] = bounds;
            for (const auto& name : founders)
                policy["creature_species"][name.get<std::string>()] =
                    policy["creature_species"]["deer"];
        }
        if (cap)
            policy["plant_species"]["wheat"] = {{"max_cadence_shift", 1},
                                                {"resume_cap_ticks", *cap}};
        const auto path = fixture.Root() / "data/common/sim/distant_policy.json";
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path) << policy;
        Configure(game);
        if (trunk) {
            game.SetSceneSolidSource([this](const Systems::SHIELD_WorldSystem& terrain) {
                trunk_at = TrunkBesideASquareEdge(terrain);
                return std::make_shared<World::SceneSolids>(World::SolidShapes{}, [this](int, int) {
                    return std::vector<luminumbra::body::RockPose>{
                        {1, World::SceneSolids::TreeShape(0), trunk_at, 0, 1}};
                });
            });
        }
        ASSERT_TRUE(game.CreateWorld("Creature tiers", "777", "default"))
            << game.GetWorldOpenError();
        game.SetReplicatedSimulationAnchors({});
    }
    // Hands an animal to the distant tier at the place it stands now.
    void Wait(entt::entity e) {
        auto& r = game.GetRegistry();
        const auto& at = r.get<C::TransformComponent>(e).position;
        auto& coarse = r.get<C::CreatureCoarseComponent>(e);
        coarse.tier = CreatureTier::Coarse;
        coarse.x_mm = std::llround(at.x * 1000);
        coarse.y_mm = std::llround(at.y * 1000);
        coarse.z_mm = std::llround(at.z * 1000);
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
        record.cadence_shift =
            state == RegionState::Active ? std::uint8_t{0} : schedule.reduced_shift;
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

// A session-only newborn shares the identity cursor, but only a regional birth may become
// a durable creature. Nothing may promote it or throw while it sits next to owned ones.
TEST(GameSessionCreatures, SessionOnlyNewbornsAreNeverPromotedToDurableCreatures) {
    CreatureWorld world;
    ASSERT_NO_FATAL_FAILURE(world.Start());
    auto& game = world.game;
    auto& r = game.GetRegistry();
    world.Add({10, 150, 10});
    auto newborn = [&](bool regional) {
        const auto e = Luminumbra::simulation::CreateSimulationParticipant(r);
        r.emplace<C::TransformComponent>(e).position = {12, 150, 12};
        auto& creature = r.emplace<C::CreatureComponent>(e);
        creature.species_id = C::CreatureSpeciesId16("deer");
        creature.move_speed = 0;
        r.emplace<A::ReproductionBorn>(e);
        if (regional)
            r.emplace<A::RegionalBirth>(e);
        return e;
    };
    const auto session_only = newborn(false);
    const auto regional = newborn(true);
    // Admitting another creature runs the ownership sweep.
    EXPECT_NO_THROW(world.Add({14, 150, 14}));
    EXPECT_TRUE(r.all_of<C::CreatureRegionComponent>(regional));
    EXPECT_FALSE(r.all_of<C::CreatureRegionComponent>(session_only));
    EXPECT_FALSE(r.all_of<C::CreatureCoarseComponent>(session_only));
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
    const auto awake = A::ComputeEcologySubHash(r);
    game.SetReplicatedSimulationAnchors({});
    world.State(origin, RegionState::Frozen);
    ASSERT_NO_FATAL_FAILURE(Tick(game));
    // A frozen region suspends the bodies in it. Nothing else about them changes.
    for (const auto other : r.view<A::CreatureBodyComponent>()) {
        auto& tier = r.get<A::CreatureBodyComponent>(other).tier;
        EXPECT_EQ(tier, A::CreatureBodyTier::Suspended);
        tier = r.get<C::CreatureCoarseComponent>(other).tier == CreatureTier::Full
                   ? A::CreatureBodyTier::Full
                   : A::CreatureBodyTier::Coarse;
    }
    EXPECT_EQ(A::ComputeEcologySubHash(r), awake);
    ASSERT_NO_FATAL_FAILURE(Tick(game));
    const auto before = A::ComputeEcologySubHash(r);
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

TEST(GameSessionCreatures, AFlyerSavedOnTheTickItCrossesARegionBorderHasTheSameFuture) {
    CreatureWorld world;
    std::ifstream shipped(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                          "data/common/creatures/species/ashen_corvid.json");
    auto species = Json::parse(TestSupport::SpeciesIdentityFixture::OriginalBytes());
    species["flight"] = Json::parse(shipped).at("flight");
    world.fixture.Write("deer.json", species.dump());
    ASSERT_NO_FATAL_FAILURE(world.Start());
    auto& game = world.game;
    auto& registry = game.GetRegistry();
    const RegionKey beyond{1, 0};
    game.PinActiveRegion(origin, true);
    game.PinActiveRegion(beyond, true);
    const auto& terrain = *game.GetWorldSystem();
    const float x = 509.0f;
    const float z = 100.0f;
    const float agl = 12.0f;
    const float surface = std::max(terrain.GetTerrainHeightAt(x, z), terrain.WaterLevelAt(x, z));
    const std::vector<Vec3> watchers{{x, surface, z}};
    game.SetReplicatedSimulationAnchors(watchers);
    const auto flyer = world.Add({x, surface + agl, z});
    auto& flight = registry.emplace<C::CreatureFlightComponent>(flyer);
    flight.mode = C::CreatureFlightMode::Circling;
    flight.agl = agl;
    flight.anchor_x = x;
    flight.anchor_z = z + 20.0f;
    ASSERT_EQ(ActiveRegionLedger::region_at(registry.get<C::TransformComponent>(flyer).position),
              origin);

    const auto region_of = [](GameSession& session, entt::entity who) {
        const auto& owner = session.GetRegistry().get<C::CreatureRegionComponent>(who);
        const RegionKey key{owner.owner_x, owner.owner_z};
        EXPECT_EQ(key,
                  ActiveRegionLedger::region_at(
                      session.GetRegistry().get<C::TransformComponent>(who).position));
        return key;
    };
    for (int tick = 0; tick < 120 && region_of(game, flyer) == origin; ++tick)
        ASSERT_NO_FATAL_FAILURE(Tick(game));
    ASSERT_EQ(region_of(game, flyer), beyond) << "it should fly over the border";
    ASSERT_TRUE(C::CreatureIsAirborne(registry.try_get<C::CreatureFlightComponent>(flyer)));

    ASSERT_TRUE(game.SaveWorldState());
    GameSession restored;
    world.Configure(restored);
    ASSERT_TRUE(restored.LoadWorld(game.GetMetadata().worldId)) << restored.GetWorldOpenError();
    restored.SetReplicatedSimulationAnchors(watchers);
    auto& copies = restored.GetRegistry();
    ASSERT_EQ(copies.view<C::CreatureFlightComponent>().size(), 1u);
    const auto copy = *copies.view<C::CreatureFlightComponent>().begin();
    ASSERT_EQ(region_of(restored, copy), beyond);
    ASSERT_EQ(A::ComputeEcologySubHash(copies), A::ComputeEcologySubHash(registry));
    for (int tick = 0; tick < 300; ++tick) {
        ASSERT_NO_FATAL_FAILURE(Tick(game));
        ASSERT_NO_FATAL_FAILURE(Tick(restored));
        ASSERT_EQ(copies.get<C::TransformComponent>(copy).position,
                  registry.get<C::TransformComponent>(flyer).position)
            << tick;
        ASSERT_EQ(region_of(restored, copy), region_of(game, flyer)) << tick;
    }
    EXPECT_EQ(A::ComputeEcologySubHash(copies), A::ComputeEcologySubHash(registry));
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

TEST(GameSessionCreatures, ANewWorldHasAnimalsOfEveryAgeThatAgeWithRealTime) {
    A::ReproductionTuning lives;
    lives.maturity_ticks = 1000;
    lives.lifespan_min_ticks = 3000;
    lives.lifespan_max_ticks = 4000;
    const auto start = [&](CreatureWorld& world) {
        world.founders = Json::array();
        for (int i = 0; i < 24; ++i)
            world.founders.push_back("deer");
        world.limit = 32;
        world.game.SetReproductionTuning(lives);
        ASSERT_NO_FATAL_FAILURE(world.Start(32));
        world.game.PinActiveRegion(origin, true);
        ASSERT_NO_FATAL_FAILURE(Tick(world.game));
    };
    CreatureWorld world, twin;
    ASSERT_NO_FATAL_FAILURE(start(world));
    ASSERT_NO_FATAL_FAILURE(start(twin));
    auto& game = world.game;
    auto& registry = game.GetRegistry();
    EXPECT_EQ(A::ComputeEcologySubHash(registry),
              A::ComputeEcologySubHash(twin.game.GetRegistry()));

    std::map<entt::entity, std::uint32_t> ages;
    std::set<std::uint32_t> lengths;
    std::map<A::LifeStage, unsigned> stages;
    for (const auto e : registry.view<C::CreatureRegionComponent>()) {
        const auto& mortal = registry.get<C::MortalComponent>(e);
        EXPECT_GE(mortal.lifespan_ticks, 3000u);
        EXPECT_LE(mortal.lifespan_ticks, 4000u);
        EXPECT_LT(mortal.age_ticks, mortal.lifespan_ticks);
        EXPECT_EQ(registry.get<C::CreatureGenomeComponent>(e).age_ticks, mortal.age_ticks);
        ages[e] = mortal.age_ticks;
        lengths.insert(mortal.lifespan_ticks);
        ++stages[A::LifeStageOf(registry, e, lives)];
    }
    ASSERT_EQ(ages.size(), 24u);
    EXPECT_EQ(stages.size(), 3u) << "young, adult and old";
    EXPECT_GT(lengths.size(), 12u);

    GameSession restored;
    restored.SetReproductionTuning(lives);
    world.Configure(restored);
    ASSERT_TRUE(game.SaveWorldState());
    ASSERT_TRUE(restored.LoadWorld(game.GetMetadata().worldId)) << restored.GetWorldOpenError();
    // Pins and watchers are not saved.
    restored.PinActiveRegion(origin, true);
    restored.SetReplicatedSimulationAnchors({});
    EXPECT_EQ(A::ComputeEcologySubHash(registry), A::ComputeEcologySubHash(restored.GetRegistry()));

    // Distant animals are stepped in windows, and still age by about one tick per tick.
    for (int i = 0; i < 160; ++i) {
        ASSERT_NO_FATAL_FAILURE(Tick(game));
        ASSERT_NO_FATAL_FAILURE(Tick(restored));
    }
    EXPECT_EQ(A::ComputeEcologySubHash(registry), A::ComputeEcologySubHash(restored.GetRegistry()));
    for (const auto& [e, age] : ages) {
        if (!registry.valid(e) || A::DecompIsDead(registry, e))
            continue;
        EXPECT_GE(registry.get<C::MortalComponent>(e).age_ticks, age + 160 - 16);
        EXPECT_LE(registry.get<C::MortalComponent>(e).age_ticks, age + 160);
    }
}

TEST(GameSessionCreatures, SpeciesGrowthSurvivesDistantTicksAndReopen) {
    CreatureWorld world;
    const auto root = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT);
    std::ifstream source(root / "data/common/creatures/species/grovestrider.json");
    const auto growth = Json::parse(source).at("growth");
    auto row = Json::parse(world.fixture.OriginalBytes());
    row["growth"] = growth;
    world.fixture.Write("deer.json", row.dump());
    world.founders = Json::array();
    world.travel = 2;
    A::ReproductionTuning lives;
    lives.lifespan_min_ticks = lives.lifespan_max_ticks = 10000;
    auto& game = world.game;
    game.SetReproductionTuning(lives);
    ASSERT_NO_FATAL_FAILURE(world.Start(32));
    game.PinActiveRegion(origin, true);
    const auto parent = world.Add({400, 100, 120});
    const auto child = world.Add({120, 100, 120}, true);
    auto& registry = game.GetRegistry();
    auto& older = registry.emplace<C::MortalComponent>(parent);
    older.lifespan_ticks = 10000;
    older.age_ticks = registry.emplace<C::CreatureGenomeComponent>(parent).age_ticks = 4000;
    auto& life = registry.emplace<C::MortalComponent>(child);
    life.lifespan_ticks = 10000;
    auto& genome = registry.emplace<C::CreatureGenomeComponent>(child);
    genome.parent = parent;
    genome.generation = 1;
    life.age_ticks = genome.age_ticks = 2000;
    const auto* species = game.GetSpeciesTable()->FindByName("deer");
    if (!species || !species->growth)
        FAIL() << "Expected a growth profile before saving";
    EXPECT_EQ(species->growth->Stage(life.age_ticks, life.lifespan_ticks), A::LifeStage::Young);
    for (int tick = 0; tick < 32; ++tick)
        ASSERT_NO_FATAL_FAILURE(Tick(game));
    const auto& distant = registry.get<C::CreatureCoarseComponent>(child);
    ASSERT_EQ(distant.tier, C::CreatureTier::Coarse);
    EXPECT_GT(distant.x_mm, 120000);
    EXPECT_EQ(distant.z_mm, 120000);
    life.age_ticks = genome.age_ticks = 2499;
    for (int tick = 0; tick < 32; ++tick)
        ASSERT_NO_FATAL_FAILURE(Tick(game));
    EXPECT_EQ(species->growth->Stage(life.age_ticks, life.lifespan_ticks), A::LifeStage::Adult);
    const auto pose = A::GrowthOf(species, &life);
    ASSERT_TRUE(game.SaveWorldState());
    GameSession reopened;
    world.Configure(reopened);
    reopened.SetReproductionTuning(lives);
    ASSERT_TRUE(reopened.LoadWorld(game.GetMetadata().worldId)) << reopened.GetWorldOpenError();
    const auto& loaded = reopened.GetRegistry();
    ASSERT_EQ(loaded.view<const C::CreatureRegionComponent>().size(), 2u);
    ASSERT_EQ(loaded.view<const A::CreatureBodyComponent>().size(), 1u);
    const auto e = *loaded.view<const A::CreatureBodyComponent>().begin();
    const auto restored_parent = loaded.get<C::CreatureGenomeComponent>(e).parent;
    ASSERT_TRUE(loaded.valid(restored_parent));
    EXPECT_EQ(loaded.get<C::CreatureRegionComponent>(restored_parent).persistent_id,
              registry.get<C::CreatureRegionComponent>(parent).persistent_id);
    const auto& after = loaded.get<C::MortalComponent>(e);
    const auto* kind = reopened.GetSpeciesTable()->FindByName("deer");
    if (!kind || !kind->growth)
        FAIL() << "Expected a growth profile after loading";
    EXPECT_EQ(after.age_ticks, life.age_ticks);
    EXPECT_EQ(kind->growth->Stage(after.age_ticks, after.lifespan_ticks), A::LifeStage::Adult);
    EXPECT_EQ(A::GrowthOf(kind, &after), pose);
    EXPECT_EQ(loaded.get<A::CreatureBodyComponent>(e).shapes.shapes.front().radius, pose.radius_mm);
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

// This owner runs at ticks 34 and 98. Wheat can also run on every even tick.
constexpr RegionKey reducedOwner{7, 0};
constexpr Vec3 reducedPosition{7 * 512 + 256, 100, 256};

TEST(GameSessionCreatures, ReloadedCreatureAloneOwnsNoFoliageHistory) {
    CreatureWorld world;
    world.schedule.reduced_shift = 6;
    ASSERT_EQ(ActiveRegionLedger::phase(reducedOwner, 6), 34u);
    ASSERT_NO_FATAL_FAILURE(world.Start());
    auto& game = world.game;
    while (game.GetWorldClock().tick() < 33) {
        ASSERT_NO_FATAL_FAILURE(Tick(game));
    }
    const auto creature = world.Add(reducedPosition);
    ASSERT_TRUE(game.GetRegistry().all_of<C::CreatureRegionComponent>(creature));
    world.State(reducedOwner, RegionState::Reduced);
    ASSERT_NO_FATAL_FAILURE(Tick(game));
    ASSERT_EQ(game.GetActiveRegionLedger().records().at(reducedOwner).last_ticked, 34u);
    ASSERT_TRUE(game.SaveWorldState());

    GameSession restored;
    world.Configure(restored);
    ASSERT_TRUE(restored.LoadWorld(game.GetMetadata().worldId)) << restored.GetWorldOpenError();
    restored.SetReplicatedSimulationAnchors({});
    const auto& registry = restored.GetRegistry();
    ASSERT_EQ(registry.view<const C::CreatureRegionComponent>().size(), 1u);
    ASSERT_TRUE(registry.view<const C::PlantTag>().empty());
    ASSERT_TRUE(restored.GetFieldPages().soil().empty());
    ASSERT_TRUE(restored.GetFieldPages().irrigation().empty());
    const auto& gate = registry.ctx().get<F::FarmingReplayGate>();
    ASSERT_NE(gate.owner_deadlines, nullptr);
    EXPECT_FALSE(gate.owner_deadlines->contains(reducedOwner));
    ASSERT_NO_FATAL_FAILURE(Tick(restored));
    EXPECT_TRUE(F::FarmingActionsAllowed(registry, reducedPosition));
    while (restored.GetWorldClock().tick() < 66) {
        ASSERT_NO_FATAL_FAILURE(Tick(restored));
    }
    const auto& record = restored.GetActiveRegionLedger().records().at(reducedOwner);
    ASSERT_EQ(record.state, RegionState::Reduced);
    ASSERT_EQ(record.last_ticked, 34u);
    EXPECT_TRUE(F::FarmingActionsAllowed(registry));
    EXPECT_TRUE(restored.SaveWorldState());
}

TEST(GameSessionCreatures, OffPhaseAnnualDeathRetiresDeadlineOnlyForEmptyOwner) {
    for (const bool sibling : {false, true}) {
        SCOPED_TRACE(sibling);
        CreatureWorld world;
        world.schedule.reduced_shift = 6;
        ASSERT_EQ(ActiveRegionLedger::phase(reducedOwner, 6), 34u);
        ASSERT_NO_FATAL_FAILURE(world.Start(512, 1, 2));
        auto& game = world.game;
        auto& registry = game.GetRegistry();
        while (game.GetWorldClock().tick() < 33) {
            ASSERT_NO_FATAL_FAILURE(Tick(game));
        }
        game.NotifyGroundObjectEdit(reducedPosition);
        world.State(reducedOwner, RegionState::Reduced);
        const auto id = game.GetActiveRegionLedger().next_persistent_id();
        auto rng = luminumbra::core::DeterministicRng::seeded(F::kGerminationSeedOffset, id, 36);
        const float angle = rng.next_unit() * 6.2831853f;
        const float radius = 1.0f + rng.next_unit() * 2.0f;
        const float dx = radius * DeterministicMath::Cos(angle);
        const float dz = radius * DeterministicMath::Sin(angle);
        Vec3 position = reducedPosition;
        if (std::abs(dx) > std::abs(dz)) {
            position.x += (dx > 0 ? 256.0f : -256.0f) - dx * 0.5f;
        } else {
            position.z += (dz > 0 ? 256.0f : -256.0f) - dz * 0.5f;
        }
        const auto neighbor = ActiveRegionLedger::region_at(position + Vec3{dx, 0, dz});
        ASSERT_EQ(ActiveRegionLedger::region_at(position), reducedOwner);
        ASSERT_NE(neighbor, reducedOwner);
        game.PinActiveRegion(neighbor, true);
        const auto species = F::SpeciesId16("wheat");
        const auto parent = F::PlantSeed(registry, position, {}, species, 33);
        ASSERT_TRUE(registry.valid(parent));
        ASSERT_EQ(registry.get<C::SimulationIdentityComponent>(parent).id, id);
        registry.emplace<C::PlantRegionComponent>(
            parent, id, reducedOwner.x, reducedOwner.z, std::uint64_t{33});
        if (sibling) {
            ASSERT_TRUE(registry.valid(F::PlantSeed(registry, reducedPosition, {}, 0, 33)));
        }
        ASSERT_NO_FATAL_FAILURE(Tick(game));
        ASSERT_EQ(registry.get<C::PlantRegionComponent>(parent).region_stamp, 34u);
        registry.patch<C::PlantGrowthComponent>(parent, [](auto& growth) {
            growth.stage = static_cast<std::uint8_t>(C::PlantStage::Fruiting);
        });
        auto& crop = registry.emplace<C::CropLifecycleComponent>(parent);
        crop.lifespan_ticks = 2;
        crop.species_id = species;
        ASSERT_NO_FATAL_FAILURE(Tick(game));
        ASSERT_FALSE(F::FarmingActionsAllowed(registry, reducedOwner));
        ASSERT_NO_FATAL_FAILURE(Tick(game));
        ASSERT_EQ(game.GetWorldClock().tick(), 36u);
        ASSERT_EQ(game.GetActiveRegionLedger().records().at(reducedOwner).last_ticked, 34u);
        ASSERT_FALSE(registry.valid(parent));
        ASSERT_TRUE(game.GetFieldPages().soil().empty());
        ASSERT_TRUE(game.GetFieldPages().irrigation().empty());
        const auto children = registry.view<const C::PlantRegionComponent>();
        ASSERT_EQ(children.size(), 1u);
        const auto& child = children.get<const C::PlantRegionComponent>(children.front());
        EXPECT_EQ((RegionKey{child.owner_x, child.owner_z}), neighbor);
        const auto& gate = registry.ctx().get<F::FarmingReplayGate>();
        ASSERT_NE(gate.owner_deadlines, nullptr);
        ASSERT_TRUE(gate.owner_deadlines->contains(neighbor));
        EXPECT_EQ(gate.owner_deadlines->at(neighbor), 36u + F::FoliageWindowReplay::kStepBudget);
        EXPECT_EQ(gate.owner_deadlines->contains(reducedOwner), sibling);
        if (sibling) {
            ASSERT_TRUE(gate.owner_deadlines->contains(reducedOwner));
            EXPECT_EQ(gate.owner_deadlines->at(reducedOwner),
                      34u + F::FoliageWindowReplay::kStepBudget);
        }
        EXPECT_EQ(F::FarmingActionsAllowed(registry, reducedOwner), !sibling);
        const auto next = F::PlantSeed(registry, reducedPosition, {}, 0, 36);
        EXPECT_EQ(registry.valid(next), !sibling);
    }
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
    r.patch<C::PlantGrowthComponent>(
        e, [](auto& growth) { growth.species_id = F::SpeciesId16("wheat"); });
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
    const auto bodies = [](GameSession& session) {
        return session.GetRegistry().view<A::CreatureBodyComponent>().size();
    };
    EXPECT_EQ(bodies(game), animals);

    const auto exported = root.path() / "exported";
    ASSERT_TRUE(game.SaveWorldStateTo(exported));
    std::ifstream file(exported / A::kCreaturePath);
    const std::string saved{std::istreambuf_iterator<char>(file), {}};
    EXPECT_NE(saved.find(A::kCreatureBodySchema), std::string::npos);
    ASSERT_TRUE(game.SaveWorldState());
    GameSession restored;
    configure(restored);
    ASSERT_TRUE(restored.LoadWorld(game.GetMetadata().worldId)) << restored.GetWorldOpenError();
    EXPECT_EQ(restored.GetRegistry().view<C::CreatureRegionComponent>().size(), animals);
    EXPECT_EQ(bodies(restored), animals);
    EXPECT_EQ(A::ComputeEcologySubHash(restored.GetRegistry()),
              A::ComputeEcologySubHash(game.GetRegistry()));
}

TEST(GameSessionCreatures, AThirstyAnimalDrinksFromTheGeneratedWater) {
    CreatureWorld world;
    auto preset = TestSupport::SpeciesIdentityFixture::Preset();
    preset["generation_params"]["terrain"]["height_offset"] = 0.0; // rolling land and pools
    std::ofstream(world.fixture.Root() / "worlds/atlas/presets/default.json",
                  std::ios::binary | std::ios::trunc)
        << preset.dump();
    ASSERT_NO_FATAL_FAILURE(world.Start());
    auto& game = world.game;
    auto& terrain = *game.GetWorldSystem();

    // The answer does not depend on what was asked before.
    world::DrinkingPlaces forward(terrain);
    world::DrinkingPlaces backward(terrain);
    std::vector<std::optional<A::NearWater>> answers;
    for (int x = 0; x < 512; x += 24)
        answers.push_back(forward.Nearest(static_cast<float>(x), 100.0f));
    std::optional<A::NearWater> water;
    for (int x = 504; x >= 0; x -= 24) {
        const auto found = backward.Nearest(static_cast<float>(x), 100.0f);
        const auto& expected = answers[static_cast<std::size_t>(x / 24)];
        ASSERT_EQ(found.has_value(), expected.has_value()) << x;
        if (!found || !expected)
            continue;
        EXPECT_EQ(found->x, expected->x);
        EXPECT_EQ(found->z, expected->z);
        EXPECT_LE(terrain.GetTerrainHeightAt(found->x, found->z),
                  terrain.WaterLevelAt(found->x, found->z));
        if (found->x > 16.0f && found->x < 496.0f)
            water = found;
    }
    if (!water)
        FAIL() << "this terrain should hold water";

    game.PinActiveRegion(origin, true);
    game.SetReplicatedSimulationAnchors({{water->x, 10.0f, water->z}});
    const auto animal = world.Add({water->x + 2.0f, 1.0f, water->z});
    auto& registry = game.GetRegistry();
    ASSERT_TRUE(registry.view<C::WaterHoleComponent>().empty());
    registry.get_or_emplace<C::ThirstComponent>(animal).thirst = 0.9f;
    bool drank = false;
    for (int i = 0; i < 40 && !drank; ++i) {
        ASSERT_NO_FATAL_FAILURE(Tick(game));
        drank = registry.get<C::ThirstComponent>(animal).drinking != 0;
    }
    EXPECT_TRUE(drank);
    EXPECT_LT(registry.get<C::ThirstComponent>(animal).thirst, 0.9f);
}

Json Bounds(unsigned per_square, unsigned near_player) {
    return {{"player_distance_m", 12},
            {"predator_distance_m", 64},
            {"animals_per_square", per_square},
            {"predators_per_square", 1},
            {"active_near_player", near_player},
            {"generalists", {"deer"}}};
}

// Founds two neighbouring regions around a player and returns every animal's place and hash.
void FoundBoundedRegions(bool reverse, unsigned workers, std::vector<std::string>& result) {
    CreatureWorld world;
    world.fixture.Write("wolf.json", R"({"id":"wolf","predator":true})");
    world.founders = Json::array();
    for (int i = 0; i < 32; ++i)
        world.founders.push_back(i % 4 == 0 ? "wolf" : "deer");
    world.bounds = Bounds(6, 24);
    world.bounds["generalists"].push_back("wolf");
    world.limit = 200;
    ASSERT_NO_FATAL_FAILURE(world.Start(256, workers));
    auto& game = world.game;
    std::vector<RegionKey> keys{{0, 0}, {1, 0}};
    if (reverse)
        std::reverse(keys.begin(), keys.end());
    for (const auto key : keys)
        game.PinActiveRegion(key, true);
    const Vec3 player{500, 100, 256};
    game.SetReplicatedSimulationAnchors({player});
    ASSERT_NO_FATAL_FAILURE(Tick(game));

    auto& registry = game.GetRegistry();
    struct Animal {
        Vec3 at;
        bool hunts;
        std::int32_t region;
    };
    std::vector<Animal> animals;
    for (const auto e : registry.view<C::CreatureRegionComponent>())
        animals.push_back({registry.get<C::TransformComponent>(e).position,
                           registry.get<C::CreatureComponent>(e).is_predator,
                           registry.get<C::CreatureRegionComponent>(e).owner_x});
    ASSERT_GT(animals.size(), 20u);
    EXPECT_TRUE(std::ranges::any_of(animals, [](const auto& a) { return a.hunts; }));
    for (const auto& a : animals) {
        const float distance = std::hypot(a.at.x - player.x, a.at.z - player.z);
        // One tick of movement at most separates these places from the founding ones.
        EXPECT_GE(distance, a.hunts ? 63.f : 11.f);
        int near = 0, hunters = 0;
        for (const auto& b : animals) {
            if (std::floor(b.at.x / 64) != std::floor(a.at.x / 64) ||
                std::floor(b.at.z / 64) != std::floor(a.at.z / 64))
                continue;
            ++near;
            hunters += b.hunts ? 1 : 0;
        }
        EXPECT_LE(near, 6);
        EXPECT_LE(hunters, 1);
    }
    result.push_back(A::ComputeEcologySubHash(registry));
    ASSERT_TRUE(game.SaveWorldState());
    GameSession restored;
    world.Configure(restored);
    ASSERT_TRUE(restored.LoadWorld(game.GetMetadata().worldId)) << restored.GetWorldOpenError();
    EXPECT_EQ(A::ComputeEcologySubHash(restored.GetRegistry()), result.back());
    for (int i = 0; i < 40; ++i) {
        for (auto* branch : {&game, &restored}) {
            branch->SetReplicatedSimulationAnchors({player});
            ASSERT_NO_FATAL_FAILURE(Tick(*branch));
        }
        result.push_back(A::ComputeEcologySubHash(registry));
        ASSERT_EQ(A::ComputeEcologySubHash(restored.GetRegistry()), result.back()) << i;
    }
}
TEST(GameSessionCreatures, BoundedFoundersKeepTheirDistanceInAnyOrderAndAfterReload) {
    std::vector<std::string> plain, reversed;
    ASSERT_NO_FATAL_FAILURE(FoundBoundedRegions(false, 1, plain));
    ASSERT_NO_FATAL_FAILURE(FoundBoundedRegions(true, 2, reversed));
    EXPECT_EQ(plain, reversed);
}

TEST(GameSessionCreatures, UnderBoundsOnlyNamedGeneralistsLiveEverywhere) {
    for (const bool named : {false, true}) {
        CreatureWorld world;
        world.founders = Json::array({"deer", "deer", "deer"});
        world.bounds = Bounds(6, 8);
        if (!named)
            world.bounds["generalists"] = Json::array();
        ASSERT_NO_FATAL_FAILURE(world.Start());
        world.game.PinActiveRegion(origin, true);
        ASSERT_NO_FATAL_FAILURE(Tick(world.game));
        EXPECT_EQ(world.game.GetRegistry().view<C::CreatureRegionComponent>().empty(), !named);
    }
}

TEST(GameSessionCreatures, OnlySoManyAnimalsAreActiveNearAPlayerAndTheyKeepTheirPlace) {
    CreatureWorld world;
    world.founders = Json::array();
    world.bounds = Bounds(8, 2);
    ASSERT_NO_FATAL_FAILURE(world.Start(512));
    auto& game = world.game;
    game.PinActiveRegion(origin, true);
    std::array<entt::entity, 4> animals{};
    for (std::size_t i = 0; i < animals.size(); ++i)
        animals.at(i) = world.Add({200 + 10 * static_cast<float>(i), 100, 200});
    auto& registry = game.GetRegistry();
    // Mark all as waiting, so that the first choice is by distance alone.
    // A waiting animal lives at its coarse position, so that is set too.
    for (const auto e : animals) {
        const auto& at = registry.get<C::TransformComponent>(e).position;
        auto& coarse = registry.get<C::CreatureCoarseComponent>(e);
        coarse.tier = CreatureTier::Coarse;
        coarse.x_mm = std::llround(at.x * 1000);
        coarse.y_mm = std::llround(at.y * 1000);
        coarse.z_mm = std::llround(at.z * 1000);
    }
    const auto active = [&] {
        std::string tiers;
        for (const auto e : animals)
            tiers +=
                registry.get<C::CreatureCoarseComponent>(e).tier == CreatureTier::Full ? 'F' : 'c';
        return tiers;
    };
    game.SetReplicatedSimulationAnchors({{195, 100, 200}});
    ASSERT_NO_FATAL_FAILURE(Tick(game));
    EXPECT_EQ(active(), "FFcc");
    game.SetReplicatedSimulationAnchors({{235, 100, 200}});
    ASSERT_NO_FATAL_FAILURE(Tick(game));
    EXPECT_EQ(active(), "FFcc");
    // A second player shares the same two places.
    game.SetReplicatedSimulationAnchors({{195, 100, 200}, {235, 100, 200}});
    ASSERT_NO_FATAL_FAILURE(Tick(game));
    EXPECT_EQ(active(), "FFcc");
    EXPECT_EQ(game.WildlifeDistanceChecks(), animals.size() * 2);
}

// The queue can request paired samples. Keep timing out of the correctness decision.
TEST(GameSessionCreatures, WildlifeWorkIsBoundedByRosterAndPlayers) {
    CreatureWorld baseline, bounded;
    bounded.bounds = Bounds(6, 24);
    for (auto* world : {&baseline, &bounded}) {
        world->founders = Json::array();
        world->limit = 64;
        ASSERT_NO_FATAL_FAILURE(world->Start());
        world->game.PinActiveRegion(origin, true);
        for (int x = 0; x < 8; ++x)
            for (int z = 0; z < 8; ++z)
                world->Add({32.f + 64.f * x, 100, 32.f + 64.f * z});
        world->game.SetReplicatedSimulationAnchors({{140, 100, 140}, {372, 100, 372}});
    }
    const bool sample = std::getenv("LUM_WILDLIFE_SAMPLES") != nullptr;
    using Clock = std::chrono::steady_clock;
    const auto measure = [](GameSession& game) {
        const auto start = Clock::now();
        Tick(game);
        return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
    };
    for (int i = 0; i < (sample ? 1100 : 3); ++i) {
        double before = 0;
        if (i % 2 == 0)
            before = measure(baseline.game);
        const double after = measure(bounded.game);
        if (i % 2 != 0)
            before = measure(baseline.game);
        ASSERT_EQ(baseline.game.WildlifeDistanceChecks(), 0u);
        ASSERT_EQ(bounded.game.WildlifeDistanceChecks(), 64u * 2u);
        if (sample && i >= 100)
            std::printf("wildlife_us %.3f %.3f\n", before, after);
    }
}

TEST(GameSessionCreatures, MovementCannotOverfillAPlayersRadiusAfterAdmission) {
    for (const bool full : {false, true}) {
        SCOPED_TRACE(full);
        CreatureWorld world;
        world.founders = Json::array();
        world.bounds = Bounds(6, 1);
        ASSERT_NO_FATAL_FAILURE(world.Start());
        auto& game = world.game;
        game.PinActiveRegion(origin, true);
        game.SetReplicatedSimulationAnchors({{200, 100, 10}});
        A::EcologyTuning tuning;
        tuning.catch_radius = 0;
        game.SetEcologyTuning(tuning);
        auto& registry = game.GetRegistry();
        const auto prey = world.Add({103.9f, 100, 10});
        registry.get<C::CreatureComponent>(prey).move_speed = 2;
        const auto hunter = world.Add({101, 100, 10});
        registry.get<C::CreatureComponent>(hunter).is_predator = true;
        if (full)
            world.Add({200, 100, 10});
        for (int i = 0; i < 10; ++i)
            ASSERT_NO_FATAL_FAILURE(Tick(game));
        const auto x = registry.get<C::TransformComponent>(prey).position.x;
        if (full)
            EXPECT_LT(x, 104.f);
        else
            EXPECT_GT(x, 104.f);
    }
}

TEST(GameSessionCreatures, AFleeingAnimalDoesNotEnterAFullSquare) {
    for (const bool full : {false, true}) {
        SCOPED_TRACE(full);
        CreatureWorld world;
        world.founders = Json::array();
        world.bounds = Bounds(2, 8);
        ASSERT_NO_FATAL_FAILURE(world.Start(512));
        auto& game = world.game;
        game.PinActiveRegion(origin, true);
        game.SetReplicatedSimulationAnchors({{60, 100, 10}});
        A::EcologyTuning tuning;
        tuning.catch_radius = 0;
        game.SetEcologyTuning(tuning);
        const auto prey = world.Add({63, 100, 10});
        const auto hunter = world.Add({61, 100, 10});
        auto& registry = game.GetRegistry();
        registry.get<C::CreatureComponent>(prey).move_speed = 2;
        registry.get<C::CreatureComponent>(hunter).is_predator = true;
        if (full)
            for (const float z : {40.f, 50.f})
                world.Add({110, 100, z});
        for (int i = 0; i < 30; ++i)
            ASSERT_NO_FATAL_FAILURE(Tick(game));
        const float x = registry.get<C::TransformComponent>(prey).position.x;
        if (full)
            EXPECT_LT(x, 64.f);
        else
            EXPECT_GT(x, 64.f);
    }
}
// Counts what movement does on top of admission: probes of attempted moves and the visits of every
// census it takes. Each is bounded by the roster and the players, not by how often animals move.
TEST(GameSessionCreatures, WildlifeMovementWorkIsBoundedByRosterAndPlayersWhileAnimalsMove) {
    CreatureWorld world;
    world.founders = Json::array();
    world.limit = 64;
    world.bounds = Bounds(6, 24);
    ASSERT_NO_FATAL_FAILURE(world.Start());
    auto& game = world.game;
    game.PinActiveRegion(origin, true);
    auto& registry = game.GetRegistry();
    std::size_t roster = 0;
    // Each animal stands beside the edge of its square, so any step can enter the next one.
    for (int x = 0; x < 8; ++x)
        for (int z = 0; z < 8; ++z) {
            const auto e = world.Add({63.9f + 64.f * x, 100, 63.9f + 64.f * z});
            registry.get<C::CreatureComponent>(e).move_speed = 6;
            ++roster;
        }
    const std::vector<Vec3> players{{140, 100, 140}, {372, 100, 372}};
    game.SetReplicatedSimulationAnchors(players);
    std::size_t probes = 0, visits = 0;
    for (int i = 0; i < 60; ++i) {
        ASSERT_NO_FATAL_FAILURE(Tick(game)) << i;
        // One probe per attempted move, at most one move for each animal.
        EXPECT_LE(game.WildlifeMovementProbes(), roster) << i;
        // One count of the squares, one of the regions, one per player, and one for the
        // squares a promotion is judged against.
        EXPECT_LE(game.WildlifeCensusVisits(), roster * (3 + players.size())) << i;
        // Admission checks stay at one per animal and player.
        EXPECT_LE(game.WildlifeDistanceChecks(), roster * players.size()) << i;
        probes += game.WildlifeMovementProbes();
        visits += game.WildlifeCensusVisits();
    }
    EXPECT_GT(probes, 0u) << "the animals never tried to move";
    EXPECT_GT(visits, 0u) << "no move ever needed a census";
}

TEST(GameSessionCreatures, AWaitingAnimalNearAPlayerIsJudgedForTheCircleBeforeItIsPromoted) {
    CreatureWorld world;
    world.founders = Json::array();
    world.bounds = Bounds(8, 1);
    ASSERT_NO_FATAL_FAILURE(world.Start(512));
    auto& game = world.game;
    game.PinActiveRegion(origin, true);
    // The player's circle holds one active animal. The first animal stands at the player, the
    // second just inside the circle, the third just outside it.
    const std::array<float, 3> at{200.f, 295.9f, 296.5f};
    std::array<entt::entity, 3> animals{};
    auto& registry = game.GetRegistry();
    for (std::size_t i = 0; i < animals.size(); ++i) {
        animals.at(i) = world.Add({at.at(i), 100, 10});
        const auto& position = registry.get<C::TransformComponent>(animals.at(i)).position;
        auto& coarse = registry.get<C::CreatureCoarseComponent>(animals.at(i));
        coarse.tier = CreatureTier::Coarse;
        coarse.x_mm = std::llround(position.x * 1000);
        coarse.y_mm = std::llround(position.y * 1000);
        coarse.z_mm = std::llround(position.z * 1000);
    }
    game.SetReplicatedSimulationAnchors({{200, 100, 10}});
    ASSERT_NO_FATAL_FAILURE(Tick(game));
    std::string tiers;
    for (const auto e : animals)
        tiers += registry.get<C::CreatureCoarseComponent>(e).tier == CreatureTier::Full ? 'F' : 'c';
    EXPECT_EQ(tiers, "FcF");
    // All three are within reach of the circle, and none is searched twice.
    EXPECT_EQ(game.WildlifePromotionPlaces(), animals.size());
}

TEST(GameSessionCreatures, AnAnimalCannotBeAdmittedIntoAFullSquare) {
    CreatureWorld world;
    world.founders = Json::array();
    world.bounds = Bounds(1, 8);
    ASSERT_NO_FATAL_FAILURE(world.Start());
    auto& game = world.game;
    auto& registry = game.GetRegistry();
    world.Add({10, 100, 10});
    const auto crowd = [&](Vec3 position) {
        const auto e = registry.create();
        registry.emplace<C::TransformComponent>(e).position = position;
        registry.emplace<C::CreatureComponent>(e).species_id = C::CreatureSpeciesId16("deer");
        return e;
    };
    const auto same = crowd({20, 100, 20});
    EXPECT_FALSE(game.AdmitCreature(same));
    EXPECT_FALSE(registry.all_of<C::CreatureRegionComponent>(same));
    const auto other = crowd({90, 100, 20});
    EXPECT_TRUE(game.AdmitCreature(other));
}

// The place where an animal that stands inside the trunk is moved to lies across a square edge.
struct Crossing {
    Vec3 saved;
    Vec3 cleared;
};
std::optional<Crossing> FindCrossing(const Systems::SHIELD_WorldSystem& terrain,
                                     const Vec3& trunk) {
    const auto metres = [](std::int64_t mm) {
        return static_cast<float>(static_cast<double>(mm) / 1000);
    };
    const float edge = trunk.x + 1.5f;
    // Whole quarter metres, so that the millimetres of a distant animal give back the same feet.
    for (int dz = -12; dz <= 12; ++dz) {
        for (int dx = -12; dx < 0; ++dx) {
            const Vec3 feet{
                metres(std::llround((edge + 0.25f * static_cast<float>(dx)) * 1000.0)),
                metres(std::llround(terrain.GetTerrainHeightAt(edge, trunk.z) * 1000.0)),
                metres(std::llround((trunk.z + 0.25f * static_cast<float>(dz)) * 1000.0))};
            const auto cleared = World::AnimalGroundClearOfSolids(terrain, feet);
            if (cleared &&
                A::SquareOfPosition(cleared->x, cleared->z) != A::SquareOfPosition(feet.x, feet.z))
                return Crossing{feet, *cleared};
        }
    }
    return std::nullopt;
}

TEST(GameSessionCreatures, AnAnimalWhoseFinalSquareIsFullStaysDistantAndOtherwiseArrivesThere) {
    for (const bool crowded : {false, true}) {
        SCOPED_TRACE(crowded);
        CreatureWorld world;
        world.founders = Json::array();
        world.bounds = Bounds(1, 8);
        world.trunk = true;
        ASSERT_NO_FATAL_FAILURE(world.Start(512));
        ASSERT_TRUE(std::isfinite(world.trunk_at.x)) << "the terrain has no open ground for it";
        auto& game = world.game;
        const auto crossing = FindCrossing(*game.GetWorldSystem(), world.trunk_at);
        if (!crossing)
            FAIL() << "no place inside the trunk is moved across the square edge";
        game.PinActiveRegion(origin, true);
        const auto waiting = world.Add(crossing->saved);
        world.Wait(waiting);
        if (crowded) // the only one in the square it would be moved into
            world.Add({crossing->cleared.x, 100, crossing->cleared.z});
        game.SetReplicatedSimulationAnchors({{crossing->saved.x - 10, 100, crossing->saved.z}});
        ASSERT_NO_FATAL_FAILURE(Tick(game));
        auto& registry = game.GetRegistry();
        const auto& coarse = registry.get<C::CreatureCoarseComponent>(waiting);
        const auto& at = registry.get<C::TransformComponent>(waiting).position;
        // Nothing crowds out an animal here, so only the square of its final place decides.
        if (crowded) {
            EXPECT_EQ(coarse.tier, CreatureTier::Coarse);
            EXPECT_EQ(coarse.x_mm, std::llround(crossing->saved.x * 1000));
        } else {
            EXPECT_EQ(coarse.tier, CreatureTier::Full);
            EXPECT_EQ(at.x, crossing->cleared.x);
            EXPECT_EQ(at.z, crossing->cleared.z);
        }
        EXPECT_EQ(game.WildlifePromotionPlaces(), 1u);
    }
}

TEST(GameSessionCreatures, OnlyAnAnimalWithinReachOfAPlayersCircleIsSearchedForAPlace) {
    CreatureWorld world;
    world.founders = Json::array();
    world.bounds = Bounds(8, 8);
    // Nobody is promoted: the promote distance is shorter than every animal's distance.
    ASSERT_NO_FATAL_FAILURE(world.Start(60));
    auto& game = world.game;
    game.PinActiveRegion(origin, true);
    // The circle is 96 m and the search reaches 12 m beyond it: inside, edge of the reach, outside.
    std::vector<entt::entity> animals;
    for (const float distance : {80.f, 105.f, 140.f}) {
        animals.push_back(world.Add({150 + distance, 100, 10}));
        world.Wait(animals.back());
    }
    game.SetReplicatedSimulationAnchors({{150, 100, 10}});
    ASSERT_NO_FATAL_FAILURE(Tick(game));
    for (const auto e : animals)
        EXPECT_EQ(game.GetRegistry().get<C::CreatureCoarseComponent>(e).tier, CreatureTier::Coarse);
    EXPECT_EQ(game.WildlifePromotionPlaces(), 2u);
}

// What a roster of one Full and one distant animal looks like, by identity.
using Roster = std::map<std::uint64_t, std::tuple<CreatureTier, float, float, float>>;
Roster RosterOf(GameSession& game) {
    Roster roster;
    auto& registry = game.GetRegistry();
    for (const auto e : registry.view<C::CreatureRegionComponent>()) {
        const auto& at = registry.get<C::TransformComponent>(e).position;
        roster[registry.get<C::CreatureRegionComponent>(e).persistent_id] = {
            registry.get<C::CreatureCoarseComponent>(e).tier, at.x, at.y, at.z};
    }
    return roster;
}

TEST(GameSessionCreatures, AReopenedWorldKeepsItsFullyAndItsDistantlySimulatedAnimals) {
    CreatureWorld world;
    world.founders = Json::array();
    world.bounds = Bounds(8, 8);
    ASSERT_NO_FATAL_FAILURE(world.Start(60));
    auto& game = world.game;
    game.PinActiveRegion(origin, true);
    game.SetReplicatedSimulationAnchors({{200, 100, 10}});
    const auto near = world.Add({210, 100, 10});
    const auto far = world.Add({420, 100, 300});
    ASSERT_NO_FATAL_FAILURE(Tick(game));
    auto& registry = game.GetRegistry();
    ASSERT_EQ(registry.get<C::CreatureCoarseComponent>(near).tier, CreatureTier::Full);
    ASSERT_EQ(registry.get<C::CreatureCoarseComponent>(far).tier, CreatureTier::Coarse);
    const auto saved = RosterOf(game);
    ASSERT_EQ(saved.size(), 2u);
    ASSERT_TRUE(game.SaveWorldState());

    GameSession restored;
    world.Configure(restored);
    ASSERT_TRUE(restored.LoadWorld(game.GetMetadata().worldId)) << restored.GetWorldOpenError();
    EXPECT_EQ(RosterOf(restored), saved);
}

TEST(GameSessionCreatures, ASavedRosterOverASquareLimitOpensAndOnlyNewAnimalsAreRefused) {
    CreatureWorld world;
    world.founders = Json::array();
    world.bounds = Bounds(3, 8);
    ASSERT_NO_FATAL_FAILURE(world.Start(60));
    auto& game = world.game;
    game.PinActiveRegion(origin, true);
    std::vector<entt::entity> animals;
    for (const float x : {10.f, 20.f, 30.f})
        animals.push_back(world.Add({x, 100, 10}));
    // The fourth is admitted in another square, then walks into the full one: a roster that no
    // admission could have produced, like one saved before the limit existed.
    animals.push_back(world.Add({100, 100, 10}));
    ASSERT_NO_FATAL_FAILURE(Tick(game));
    auto& registry = game.GetRegistry();
    registry.patch<C::TransformComponent>(
        animals.back(), [](auto& transform) { transform.position = {40, 100, 10}; });
    for (const auto e : animals) {
        world.Wait(e);
        ASSERT_EQ(A::CreatureSquare(registry, e), A::SquareKey(0, 0));
    }
    ASSERT_TRUE(game.SaveWorldState());

    GameSession restored;
    world.Configure(restored);
    ASSERT_TRUE(restored.LoadWorld(game.GetMetadata().worldId)) << restored.GetWorldOpenError();
    ASSERT_NO_FATAL_FAILURE(Tick(restored));
    EXPECT_EQ(restored.GetRegistry().view<C::CreatureRegionComponent>().size(), animals.size());
    const auto arrive = [&](Vec3 position) {
        auto& saved = restored.GetRegistry();
        const auto e = saved.create();
        saved.emplace<C::TransformComponent>(e).position = position;
        saved.emplace<C::CreatureComponent>(e).species_id = C::CreatureSpeciesId16("deer");
        return restored.AdmitCreature(e);
    };
    EXPECT_FALSE(arrive({50, 100, 20})) << "the square is over its limit";
    EXPECT_TRUE(arrive({300, 100, 300})) << "another square has room";
}

} // namespace
