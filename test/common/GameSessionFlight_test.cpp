// A flying animal in a real game session: it takes off by itself, is handed to the distant tier
// in the air, survives a save there, comes back at its height above the ground, and lands.
#include "../support/GameSessionTestWorld.h"
#include "../support/SystemConfigVariants.h"
#include "ai/CreatureFlight.h"
#include "ai/CreaturePersistence.h"
#include "ai/CreatureSpeciesRegistry.h"
#include "ai/CreatureWounds.h"
#include "core/JobSystem.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <optional>

namespace {
using namespace Luminumbra;
namespace C = Components;
namespace A = luminumbra::ai;
using C::CreatureFlightMode;
using C::CreatureTier;
using world::GameSession;

constexpr const char* kSpecies = "test_flyer";

struct FlightWorld {
    TestSupport::SpeciesIdentityFixture fixture;
    JobSystem jobs;
    GameSession game;

    void Configure(GameSession& session) {
        session.SetRootPath(fixture.Root().string());
        session.SetJobSystem(&jobs);
        session.SetActiveRegionsEnabled(true);
        session.SetAetherStateEnabled(false);
        session.SetWeatherRainEnabled(false);
    }

    void Start() {
        jobs.startup(1);
        // Eager to leave, short of breath: one flight fits in a few hundred ticks. A full
        // max_precipitation keeps the weather out of the decision.
        fixture.Write("test_flyer.json", R"({"id":"test_flyer","brain":{"wander_weight":1.0},
            "flight":{"ground_urge_seconds":1,"flight_seconds":20,"recover_seconds":600,
                      "max_precipitation":1.0}})");
        const auto path = fixture.Root() / "data/common/sim/distant_policy.json";
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path) << R"({
            "schema":"luminumbra.distant_policy.v1",
            "population":{"max_creatures":8,"max_per_species":8,"max_per_region":8},
            "creature_species":{"test_flyer":{"coarse_need_rate_ppm":0,
                "coarse_travel_m_per_cadence":0,"promote_distance_m":512,
                "lifespan_cadences":0,"reproduce_cadences":0}}
        })";
        Configure(game);
        ASSERT_TRUE(game.CreateWorld("Flight", "777", "default")) << game.GetWorldOpenError();
        game.SetReplicatedSimulationAnchors({});
    }

    A::FlightTerrain Terrain() {
        A::FlightTerrain terrain;
        auto* const ground = game.GetWorldSystem();
        terrain.ground = [ground](float x, float z) {
            return ground->GetTerrainHeightAt(x, z);
        };
        terrain.water = [ground](float x, float z) {
            return ground->WaterLevelAt(x, z);
        };
        return terrain;
    }

    // The place inside the first region with the most landing ground around it.
    std::optional<Vec3> Meadow(const A::CreatureFlightParams& flight) {
        const auto terrain = Terrain();
        const auto lands = [&](float x, float z) {
            return A::FlightLandingSiteValid(flight, terrain, x, z);
        };
        std::optional<Vec3> best;
        int most = 0;
        for (int z = 64; z <= 448; z += 32) {
            for (int x = 64; x <= 448; x += 32) {
                const auto fx = static_cast<float>(x);
                const auto fz = static_cast<float>(z);
                if (!lands(fx, fz))
                    continue;
                int open = 1;
                for (int dz = -48; dz <= 48; dz += 24) {
                    for (int dx = -48; dx <= 48; dx += 24)
                        open +=
                            lands(fx + static_cast<float>(dx), fz + static_cast<float>(dz)) ? 1 : 0;
                }
                if (open > most) {
                    most = open;
                    best = Vec3{fx, terrain.Ground(fx, fz), fz};
                }
            }
        }
        return best;
    }
};

void Tick(GameSession& game) {
    ASSERT_EQ(game.TickSimulation(game.GetSimulationClock().fixed_dt()), 1u);
    if (const auto& fault = game.GetRegionSchedulerFault())
        FAIL() << fault->message;
}

TEST(GameSessionFlight, TakesOffGoesDistantIsRestoredInTheAirAndLands) {
    FlightWorld world;
    ASSERT_NO_FATAL_FAILURE(world.Start());
    auto& game = world.game;
    auto& registry = game.GetRegistry();
    ASSERT_NE(game.GetSpeciesTable(), nullptr);
    const auto* species = game.GetSpeciesTable()->Find(C::CreatureSpeciesId16(kSpecies));
    ASSERT_NE(species, nullptr);
    ASSERT_TRUE(species->flight.has_value());
    const auto params = species->flight.value_or(A::CreatureFlightParams{});
    const auto terrain = world.Terrain();
    const auto meadow = world.Meadow(params);
    ASSERT_TRUE(meadow.has_value()) << "the test world has no open landing ground";
    const Vec3 start = meadow.value_or(Vec3(0));

    const auto bird = registry.create();
    registry.emplace<C::TransformComponent>(bird).position = start;
    auto& creature = registry.emplace<C::CreatureComponent>(bird);
    creature.species_id = C::CreatureSpeciesId16(kSpecies);
    creature.move_speed = 1.5f;
    ASSERT_TRUE(game.AdmitCreature(bird));
    const auto id = registry.get<C::CreatureRegionComponent>(bird).persistent_id;

    // Near a player it leaves the ground by itself and climbs to clear height.
    game.SetReplicatedSimulationAnchors({start});
    const auto aloft = [&] {
        const auto* flight = registry.try_get<C::CreatureFlightComponent>(bird);
        return C::CreatureIsAirborne(flight) && flight->mode != CreatureFlightMode::TakingOff &&
               flight->agl > params.min_clearance_m;
    };
    for (int i = 0; i < 1200 && !aloft(); ++i)
        ASSERT_NO_FATAL_FAILURE(Tick(game));
    ASSERT_TRUE(aloft());
    ASSERT_EQ(registry.get<C::CreatureCoarseComponent>(bird).tier, CreatureTier::Full);

    // Without a player it becomes distant and its flight waits, still in the air.
    game.SetReplicatedSimulationAnchors({});
    ASSERT_NO_FATAL_FAILURE(Tick(game));
    ASSERT_EQ(registry.get<C::CreatureCoarseComponent>(bird).tier, CreatureTier::Coarse);
    const auto waiting = registry.get<C::CreatureFlightComponent>(bird);
    ASSERT_TRUE(C::CreatureIsAirborne(&waiting));
    for (int i = 0; i < 20; ++i)
        ASSERT_NO_FATAL_FAILURE(Tick(game));
    EXPECT_EQ(registry.get<C::CreatureFlightComponent>(bird).mode_ticks, waiting.mode_ticks);
    EXPECT_EQ(registry.get<C::CreatureFlightComponent>(bird).agl, waiting.agl);

    ASSERT_TRUE(game.SaveWorldState());
    GameSession restored;
    world.Configure(restored);
    ASSERT_TRUE(restored.LoadWorld(game.GetMetadata().worldId)) << restored.GetWorldOpenError();
    auto& reloaded = restored.GetRegistry();
    ASSERT_EQ(reloaded.view<C::CreatureFlightComponent>().size(), 1u);
    const auto copy = *reloaded.view<C::CreatureFlightComponent>().begin();
    EXPECT_EQ(reloaded.get<C::CreatureRegionComponent>(copy).persistent_id, id);
    EXPECT_EQ(reloaded.get<C::CreatureFlightComponent>(copy).mode, waiting.mode);
    EXPECT_EQ(A::ComputeEcologySubHash(reloaded), A::ComputeEcologySubHash(registry));

    // The player returns. One tick can climb or sink only a little, so the height above the
    // ground is the one it left with, not the ground and not the height of the coarse record.
    game.SetReplicatedSimulationAnchors({start});
    restored.SetReplicatedSimulationAnchors({start});
    ASSERT_NO_FATAL_FAILURE(Tick(game));
    ASSERT_NO_FATAL_FAILURE(Tick(restored));
    ASSERT_EQ(reloaded.get<C::CreatureCoarseComponent>(copy).tier, CreatureTier::Full);
    const auto back = reloaded.get<C::CreatureFlightComponent>(copy);
    ASSERT_TRUE(C::CreatureIsAirborne(&back));
    EXPECT_NEAR(back.agl, waiting.agl, 1.0f);
    const auto& position = reloaded.get<C::TransformComponent>(copy).position;
    EXPECT_NEAR(position.y - terrain.Surface(position.x, position.z), back.agl, 0.01f);
    EXPECT_EQ(A::ComputeEcologySubHash(reloaded), A::ComputeEcologySubHash(registry));

    // It runs out of breath and lands, on the same tick and the same spot in both sessions.
    const auto grounded = [&] {
        return reloaded.get<C::CreatureFlightComponent>(copy).mode == CreatureFlightMode::Grounded;
    };
    for (int i = 0; i < 6000 && !grounded(); ++i) {
        ASSERT_NO_FATAL_FAILURE(Tick(game));
        ASSERT_NO_FATAL_FAILURE(Tick(restored));
        ASSERT_EQ(A::ComputeEcologySubHash(reloaded), A::ComputeEcologySubHash(registry)) << i;
    }
    ASSERT_TRUE(grounded());
    EXPECT_FLOAT_EQ(position.y, terrain.Ground(position.x, position.z));
    EXPECT_GT(position.y, terrain.Water(position.x, position.z));
    EXPECT_EQ(registry.get<C::CreatureFlightComponent>(bird).mode, CreatureFlightMode::Grounded);
    EXPECT_EQ(reloaded.get<C::CreatureRegionComponent>(copy).persistent_id, id);
}

// Wounds stay on an animal that the distant tier holds, heal there at the same rate, and are
// saved with it.
TEST(GameSessionFlight, AWoundIsKeptInTheDistantTierAndInASave) {
    FlightWorld world;
    ASSERT_NO_FATAL_FAILURE(world.Start());
    auto& game = world.game;
    auto& registry = game.GetRegistry();
    const Vec3 start{100.0f, game.GetWorldSystem()->GetTerrainHeightAt(100.0f, 100.0f), 100.0f};
    const auto animal = registry.create();
    registry.emplace<C::TransformComponent>(animal).position = start;
    registry.emplace<C::CreatureComponent>(animal).species_id = C::CreatureSpeciesId16(kSpecies);
    ASSERT_TRUE(game.AdmitCreature(animal));
    game.SetReplicatedSimulationAnchors({start});
    ASSERT_NO_FATAL_FAILURE(Tick(game));
    ASSERT_EQ(registry.get<C::CreatureCoarseComponent>(animal).tier, CreatureTier::Full);
    ASSERT_EQ(A::HurtCreature(registry,
                              animal,
                              40,
                              {start.x - 1.0f, start.z},
                              game.GetSimulationTickCount(),
                              game.GetSpeciesTable()),
              A::CreatureHurt::Wounded);
    const auto wound = registry.get<C::CreatureWoundComponent>(animal);
    ASSERT_EQ(wound.health, 600'000u);

    game.SetReplicatedSimulationAnchors({});
    for (int i = 0; i < 20; ++i)
        ASSERT_NO_FATAL_FAILURE(Tick(game));
    ASSERT_EQ(registry.get<C::CreatureCoarseComponent>(animal).tier, CreatureTier::Coarse);
    ASSERT_TRUE(registry.all_of<C::CreatureWoundComponent>(animal));
    EXPECT_EQ(registry.get<C::CreatureWoundComponent>(animal).health, wound.health);
    EXPECT_EQ(registry.get<C::CreatureWoundComponent>(animal).hit_tick, wound.hit_tick);

    ASSERT_TRUE(game.SaveWorldState());
    GameSession restored;
    world.Configure(restored);
    ASSERT_TRUE(restored.LoadWorld(game.GetMetadata().worldId)) << restored.GetWorldOpenError();
    auto& reloaded = restored.GetRegistry();
    ASSERT_EQ(reloaded.view<C::CreatureWoundComponent>().size(), 1u);
    const auto copy = *reloaded.view<C::CreatureWoundComponent>().begin();
    EXPECT_EQ(reloaded.get<C::CreatureWoundComponent>(copy).health, wound.health);
    EXPECT_EQ(A::ComputeEcologySubHash(reloaded), A::ComputeEcologySubHash(registry));

    for (auto* session : {&game, &restored})
        session->SetReplicatedSimulationAnchors({start});
    ASSERT_NO_FATAL_FAILURE(Tick(game));
    ASSERT_NO_FATAL_FAILURE(Tick(restored));
    ASSERT_EQ(registry.get<C::CreatureCoarseComponent>(animal).tier, CreatureTier::Full);
    EXPECT_EQ(registry.get<C::CreatureWoundComponent>(animal).health, wound.health);
    EXPECT_EQ(A::ComputeEcologySubHash(reloaded), A::ComputeEcologySubHash(registry));
}
} // namespace
