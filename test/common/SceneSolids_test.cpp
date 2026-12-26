// Trees, boulders and structures that stop bodies: the shapes and their places, bodies, props and
// thrown items against them in sessions, and places that stay clear of them.

#include "../fixtures/TerrainFixtureParams.h"
#include "../support/OptionalValue.h"
#include "../support/SessionBodyWorld.h"

#include "luminumbra_common/components/CombustionComponents.h"
#include "luminumbra_common/components/GrazeableComponent.h"
#include "luminumbra_common/components/PlantComponents.h"
#include "luminumbra_common/components/SimulationIdentityComponent.h"
#include "luminumbra_common/foliage/SpeciesRegistry.h"
#include "luminumbra_common/game/RuntimeCheckpoint.h"
#include "luminumbra_common/game/SessionInput.h"
#include "luminumbra_common/game/ThrownItems.h"
#include "luminumbra_common/systems/FarmingSystem.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/GrownTrunks.h"
#include "luminumbra_common/world/LooseProps.h"
#include "luminumbra_common/world/PropKinds.h"
#include "luminumbra_common/world/PropSites.h"
#include "luminumbra_common/world/SceneSolids.h"
#include "luminumbra_common/world/TerrainSpawn.h"
#include "luminumbra_common/world/TreeTrunks.h"

#include <entt/entt.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace C = Luminumbra::Components;
namespace F = luminumbra::foliage;
namespace Support = Luminumbra::TestSupport;
namespace body = luminumbra::body;
namespace verbs = luminumbra::body::verbs;
using Luminumbra::Vec3;
using Luminumbra::Systems::PhysicsSystem;
using Luminumbra::Systems::SHIELD_WorldSystem;
using namespace Luminumbra::World;
using namespace Luminumbra::world;

constexpr int kColumn = Luminumbra::CHUNK_SIZE_X;

std::unique_ptr<SHIELD_WorldSystem> FlatWorld() {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.base_amplitude = 0;
    params.peaks_amplitude = 0;
    params.height_offset = 8;
    params.continental_spline = {{{-1, 0}}, {{1, 0}}};
    return std::make_unique<SHIELD_WorldSystem>(nullptr, nullptr, params, 4242);
}

// ---- shapes ----------------------------------------------------------------

TEST(SceneSolidsTest, ATrunkFollowsTheDrawnTrunk) {
    const auto shapes = GeneratedTrunkShapes();
    ASSERT_EQ(shapes->size(), kGeneratedTrunks.size());
    for (std::size_t tree = 0; tree < shapes->size(); ++tree) {
        SCOPED_TRACE(tree);
        const auto& recipe = kGeneratedTrunks[tree];
        auto rng = luminumbra::core::DeterministicRng::seeded(kTreeStream, recipe.seed);
        const auto line = GrowTrunk(recipe, rng);
        for (int i = 0; i <= 20; ++i) {
            // Up to the crown, which starts above every body.
            const float along = 0.5f * static_cast<float>(i) / 20 * kTrunkSegments;
            const int segment = std::min(static_cast<int>(along), kTrunkSegments - 1);
            const float t = along - static_cast<float>(segment);
            const auto at = static_cast<std::size_t>(segment);
            const auto point = glm::mix(line.points[at], line.points[at + 1], t);
            float nearest = 1e9f;
            for (const auto& solid : (*shapes)[tree].solids) {
                ASSERT_EQ(solid.kind, body::RockSolid::Kind::Capsule);
                if (std::abs(point.y - solid.center.y) <= solid.half_height + solid.radius)
                    nearest = std::min(
                        nearest,
                        glm::length(glm::vec2(point.x - solid.center.x, point.z - solid.center.z)) -
                            solid.radius);
            }
            EXPECT_LT(nearest, 0.0f) << "the line at " << point.y << " m is inside";
        }
        for (const auto& solid : (*shapes)[tree].solids)
            EXPECT_LE(solid.radius, recipe.radius * 2) << "leaves and branches stay passable";
    }
}

// Two trees and a boulder in one column.
std::vector<body::RockPose> Grove(int cell_x, int cell_z) {
    if (cell_x != 0 || cell_z != 0)
        return {};
    return {{30, SceneSolids::TreeShape(0), {20, 8, 4}, 0.3f, 1},
            {10, SceneSolids::BoulderShape(3, 2), {24, 8, 9}, 0, 1.5f, 0.8f},
            {20, SceneSolids::TreeShape(2), {28, 8, 12}, 0, 1}};
}

TEST(SceneSolidsTest, AColumnIsTheSameInAnyOrderAndAfterItReturns) {
    const SceneSolids first({}, Grove);
    const SceneSolids second({}, [](int x, int z) {
        auto poses = Grove(x, z);
        std::ranges::reverse(poses);
        return poses;
    });
    for (int x = 40; x > 1; --x) // another way to the same column
        (void)second.column(x, 0, nullptr);
    const auto a = first.column(1, 0, nullptr);
    const auto b = second.column(1, 0, nullptr);
    ASSERT_TRUE(a && b);
    ASSERT_EQ(a->poses.size(), 3u);
    EXPECT_EQ(a->digest, b->digest);
    for (std::size_t i = 0; i < 3; ++i)
        EXPECT_EQ(a->poses[i].id, 10 * (i + 1)) << "by id, not by arrival";
    EXPECT_EQ(b->poses[1].origin.x, 28 - kColumn);
    EXPECT_EQ(first.column(2, 0, nullptr), nullptr);
}

TEST(SceneSolidsTest, ADenseColumnHasALimitThatEveryPeerAppliesAlike) {
    const auto dense = [](bool reverse) {
        return SceneSolids({}, [reverse](int x, int z) {
            std::vector<body::RockPose> poses;
            for (std::uint64_t i = 0; x == 0 && z == 0 && i < 200; ++i)
                poses.push_back({i * 7919 % 200 + 1, 0, {4, 8, 4}, 0, 1});
            if (reverse)
                std::ranges::reverse(poses);
            return poses;
        });
    };
    const auto a = dense(false).column(0, 0, nullptr);
    const auto b = dense(true).column(0, 0, nullptr);
    ASSERT_TRUE(a && b);
    EXPECT_EQ(a->poses.size(), SceneSolids::kMaxSceneryPerColumn);
    EXPECT_EQ(a->digest, b->digest);
}

// ---- grown plants ----------------------------------------------------------

entt::entity Plant(entt::registry& registry, const Vec3& at, C::PlantStage stage, float size = 1) {
    const auto entity = registry.create();
    registry.emplace<C::PlantTag>(entity);
    auto& genome = registry.emplace<C::PlantGenomeComponent>(entity);
    genome.genes.fill(0.5f);
    genome.genes[static_cast<std::size_t>(C::PlantGene::MaxScale)] = size;
    C::PlantGrowthComponent growth;
    growth.species_id = 77;
    growth.stage = static_cast<std::uint8_t>(stage);
    registry.emplace<C::PlantGrowthComponent>(entity, growth);
    registry.emplace<C::TransformComponent>(entity).position = at;
    return entity;
}

TEST(SceneSolidsTest, OnlyAGrownThickHealthyPlantHasATrunk) {
    entt::registry registry;
    const auto plant = Plant(registry, {4, 8, 4}, C::PlantStage::Fruiting);
    Plant(registry, {6, 8, 4}, C::PlantStage::Juvenile);
    Plant(registry, {8, 8, 4}, C::PlantStage::Fruiting, 0); // a bush
    const auto wild = Plant(registry, {10, 8, 4}, C::PlantStage::Fruiting);
    registry.get<C::PlantGrowthComponent>(wild).species_id = F::WildTreeSpecies();
    auto trunks = GrownTrunks(registry);
    ASSERT_EQ(trunks.size(), 1u);
    EXPECT_EQ(trunks[0].id, F::PlantSimulationId(registry, plant));
    EXPECT_EQ(trunks[0].base, Vec3(4, 8, 4));
    EXPECT_GE(trunks[0].radius, kSolidStemRadius);
    EXPECT_GT(trunks[0].height, 1.8f);

    auto& food = registry.emplace<C::GrazeableComponent>(plant);
    food.biomass = 0.5f;
    EXPECT_TRUE(GrownTrunks(registry).empty());
    food.biomass = 1.0f;
    EXPECT_EQ(GrownTrunks(registry), trunks);
}

TEST(SceneSolidsTest, FellingAPlantChangesOnlyItsColumn) {
    SceneSolids solids({}, Grove);
    const auto grove = solids.column(1, 0, nullptr);
    solids.SetGrown({{5, {4, 8, 4}, 0.2f, 3}});
    const auto grown = solids.column(0, 0, nullptr);
    ASSERT_TRUE(grown);
    EXPECT_EQ(solids.column(1, 0, nullptr), grove);
    solids.SetGrown({});
    EXPECT_EQ(solids.column(0, 0, nullptr), nullptr);
    solids.SetGrown({{5, {4, 8, 4}, 0.2f, 3}});
    ASSERT_TRUE(solids.column(0, 0, nullptr));
    EXPECT_EQ(solids.column(0, 0, nullptr)->digest, grown->digest);
}

// ---- places ----------------------------------------------------------------

std::vector<body::RockPose> Bare(int, int) {
    return {};
}

// What a full rebuild from the registry would give, column by column.
void ExpectFullRebuild(const entt::registry& registry, const SceneSolids& solids, int columns) {
    SceneSolids full({}, Bare);
    full.SetGrown(GrownTrunks(registry));
    for (int z = 0; z < columns; ++z)
        for (int x = 0; x < columns; ++x) {
            const auto expected = full.column(x, z, nullptr);
            const auto actual = solids.column(x, z, nullptr);
            ASSERT_EQ(actual != nullptr, expected != nullptr) << x << ", " << z;
            if (!expected)
                continue;
            ASSERT_EQ(actual->digest, expected->digest) << x << ", " << z;
            ASSERT_TRUE(std::ranges::equal(
                actual->poses, expected->poses, {}, &body::RockPose::id, &body::RockPose::id));
        }
}

TEST(SceneSolidsTest, AnUnchangedWorldMakesNoTrunkAndOnlyChangedPlantsAreMade) {
    for (const int count : {1000, 4000, 16000}) {
        SCOPED_TRACE(count);
        entt::registry registry;
        std::vector<entt::entity> plants;
        // One plant in each column, 128 columns wide.
        const auto at = [](int i) {
            return Vec3((i % 128) * kColumn + 4, 8, (i / 128) * kColumn + 4);
        };
        for (int i = 0; i < count; ++i)
            plants.push_back(Plant(registry, at(i), C::PlantStage::Fruiting));
        SceneSolids solids({}, Bare);
        GrownTrunkTracker tracker;
        tracker.Refresh(registry, solids);
        EXPECT_EQ(tracker.work().full, 1u);
        EXPECT_EQ(tracker.work().trunks, static_cast<std::uint64_t>(count));

        auto before = tracker.work();
        const auto done = [&](std::uint64_t trunks, std::uint64_t columns) {
            tracker.Refresh(registry, solids);
            const auto& now = tracker.work();
            EXPECT_EQ(now.trunks - before.trunks, trunks);
            EXPECT_EQ(now.columns - before.columns, columns);
            EXPECT_EQ(now.full, before.full);
            before = now;
        };
        const auto kept = solids.column(0, 0, nullptr);
        done(0, 0);
        done(0, 0);
        // Food above the healthy form does not change the trunk.
        registry.emplace<C::GrazeableComponent>(plants[1]).biomass = 0.9f;
        done(0, 0);
        registry.get<C::GrazeableComponent>(plants[1]).biomass = 0.5f; // grazed
        done(0, 1);
        registry.get<C::GrazeableComponent>(plants[1]).biomass = 1.0f; // grown back
        done(1, 1);
        registry.get<C::TransformComponent>(plants[2]).position = at(3); // old and new column
        done(1, 2);
        registry.destroy(plants[4]);
        done(0, 1);
        const auto born = Plant(registry, at(4), C::PlantStage::Juvenile); // takes the index again
        done(0, 0);
        registry.get<C::PlantGrowthComponent>(born).stage =
            static_cast<std::uint8_t>(C::PlantStage::Mature);
        done(1, 1);
        done(0, 0);
        EXPECT_EQ(solids.column(0, 0, nullptr), kept) << "an unchanged column was made again";
    }
}

TEST(SceneSolidsTest, ChangedPlantsGiveTheSameColumnsAsAFullRebuild) {
    constexpr int kColumns = 4;
    std::mt19937 random(2983);
    const auto pick = [&](std::size_t limit) {
        return random() % limit;
    };
    const auto place = [&] {
        return Vec3(static_cast<float>(pick(kColumns * kColumn * 4)) / 4,
                    8,
                    static_cast<float>(pick(kColumns * kColumn * 4)) / 4);
    };
    entt::registry registry;
    std::vector<entt::entity> plants;
    std::uint64_t next = 1000;
    const auto add = [&] {
        const auto plant =
            Plant(registry, place(), static_cast<C::PlantStage>(pick(C::kPlantStageCount)));
        if (pick(2) == 0) // some keep the id made from their handle
            registry.emplace<C::SimulationIdentityComponent>(plant).id = next--;
        plants.push_back(plant);
    };
    // More than the limit in some columns, so its cut is compared too.
    for (int i = 0; i < 700; ++i)
        add();
    auto solids = std::make_unique<SceneSolids>(SolidShapes{}, Bare);
    GrownTrunkTracker tracker;
    tracker.Refresh(registry, *solids);
    for (int step = 0; step < 400; ++step) {
        SCOPED_TRACE(step);
        for (std::size_t change = pick(4); change > 0; --change) {
            const auto index = pick(plants.size());
            const auto plant = plants[index];
            switch (pick(7)) {
                case 0: // grows, is harvested or sprouts again
                    registry.get<C::PlantGrowthComponent>(plant).stage =
                        static_cast<std::uint8_t>(pick(C::kPlantStageCount));
                    break;
                case 1:
                    registry.get_or_emplace<C::GrazeableComponent>(plant).biomass =
                        static_cast<float>(pick(9)) / 8;
                    break;
                case 2:
                    registry.get<C::TransformComponent>(plant).position = place();
                    break;
                case 3:
                    registry.get<C::PlantGenomeComponent>(plant).genes[pick(C::kPlantGeneCount)] =
                        static_cast<float>(pick(9)) / 8;
                    break;
                case 4:
                    registry.get<C::PlantGrowthComponent>(plant).species_id =
                        pick(2) == 0 ? F::WildTreeSpecies() : std::uint16_t{77};
                    break;
                case 5: // eaten, burnt down or dug out
                    registry.destroy(plant);
                    plants[index] = plants.back();
                    plants.pop_back();
                    break;
                default:
                    add();
            }
        }
        if (step == 200) // another world opens
            solids = std::make_unique<SceneSolids>(SolidShapes{}, Bare);
        if (step == 300) {
            registry.clear();
            plants.clear();
            for (int i = 0; i < 300; ++i)
                add();
        }
        tracker.Refresh(registry, *solids);
        ExpectFullRebuild(registry, *solids, kColumns);
        if (HasFatalFailure())
            return;
    }
    EXPECT_EQ(tracker.work().full, 2u);
}

TEST(SceneSolidsTest, PlayersAndAnimalsStartBesideATrunk) {
    const auto world = FlatWorld();
    const Vec3 trunk{4.5f, world->GetTerrainHeightAt(4.5f, 4.5f), 4.5f};
    EXPECT_FALSE(RockBlocks(*world, trunk, 0.3f));
    world->set_scene_solids(std::make_shared<SceneSolids>(SolidShapes{}, [&](int x, int z) {
        std::vector<body::RockPose> poses;
        if (x == 0 && z == 0)
            poses.push_back({1, SceneSolids::TreeShape(0), trunk, 0, 1});
        return poses;
    }));
    EXPECT_TRUE(RockBlocks(*world, trunk, 0.3f));
    const auto player = Support::Value(GroundClearOfRocks(*world, trunk));
    ASSERT_GT(player.y, 0.0f);
    EXPECT_FALSE(RockBlocks(*world, player, 0.6f));
    const auto animal = Support::Value(AnimalGroundClearOfSolids(*world, trunk));
    ASSERT_GT(animal.y, 0.0f);
    EXPECT_FALSE(RockBlocks(*world, animal, 0.9f));
    EXPECT_LE(glm::distance(animal, trunk), 4.0f);
    // One that stands free stays.
    const Vec3 free = trunk + Vec3(5, 0, 5);
    EXPECT_EQ(AnimalGroundClearOfSolids(*world, free), free);
}

// ---- structures ------------------------------------------------------------

TEST(SceneSolidsTest, StructuresAreSolidToTheTopWithAndWithoutCaves) {
    for (const bool caves : {false, true}) {
        SCOPED_TRACE(caves);
        auto params = Luminumbra::Test::SyntheticTerrainParams();
        params.base_amplitude = 0;
        params.peaks_amplitude = 0;
        params.height_offset = 15; // so that they reach into the slab above
        params.continental_spline = {{{-1, 0}}, {{1, 0}}};
        params.caves_enabled = caves;
        params.structures_enabled = true;
        params.structures_data_dir =
            (std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "data/common/structures").string();
        SHIELD_WorldSystem world(nullptr, nullptr, params, 4242);
        ASSERT_TRUE(world.structures_enabled());
        world.set_durable_residency(true);
        PhysicsSystem physics;
        physics.startup();
        physics.set_world_system(&world);

        // The stamped stone of the drawn chunks is what a ray must find.
        std::optional<glm::ivec3> top;
        for (int z = -20; z < 20 && !top; ++z)
            for (int x = -20; x < 20 && !top; ++x) {
                if (world.StructurePieces(x * 16, z * 16, x * 16 + 15, z * 16 + 15).empty())
                    continue;
                Luminumbra::Chunk upper(Luminumbra::IVec3(x, 1, z));
                world.GenerateChunkData(upper, 1);
                for (int y = 14; y >= 1 && !top; --y)
                    for (int i = 2; i < 14 && !top; ++i)
                        for (int j = 2; j < 14 && !top; ++j)
                            if (upper.sdf_data[static_cast<std::size_t>(i + 17 * y + 289 * j)] < 0)
                                top = glm::ivec3(x * 16 + i, 16 + y, z * 16 + j);
            }
        ASSERT_TRUE(top) << "no structure reaches the upper slab";
        const Vec3 at(*top);
        ASSERT_TRUE(physics.prepare_simulation_collisions(std::span(&at, 1), 1));
        const auto hit = physics.audio_raycast(at + Vec3(0, 6, 0), at - Vec3(0, 6, 0));
        ASSERT_TRUE(hit.hit);
        EXPECT_NEAR(hit.hit_point.y, at.y, 1.0f);
        physics.shutdown();
    }
}

// ---- sessions --------------------------------------------------------------

// A host and a guest that apply the same records in the default world.
class SolidSessionTest : public testing::Test {
protected:
    struct Peer {
        SessionPlayers players;
        std::vector<PlayerAvatar> avatars;
        std::unique_ptr<GameSession> session;
    };
    struct Tree {
        Vec3 at{0.0f};
        float radius = 0;
    };
    Support::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    std::unique_ptr<Peer> host, guest;

    void SetUp() override {
        jobs.startup(1);
        host = Open(WorldSceneSolids({}));
        guest = Open(WorldSceneSolids({}));
    }
    std::unique_ptr<Peer> Open(const SceneSolidSource& solids, bool owner = true) {
        auto peer = std::make_unique<Peer>();
        peer->session =
            Support::SessionBodyWorld(root.root_string(), jobs, peer->players, {}, [&](auto& game) {
                game.SetSceneSolidSource(solids);
                if (std::string error; !game.RegisterPlayModules(error))
                    throw std::runtime_error(error);
            });
        if (owner) // not the target of a checkpoint
            peer->session->ConfigureOwnerContinuation(peer->avatars, 0, false, false);
        return peer;
    }
    static bool Tick(Peer& peer,
                     std::vector<Luminumbra::Net::SessionEvent> events = {},
                     std::vector<Luminumbra::Net::SessionInput> inputs = {}) {
        Luminumbra::Net::SessionTickRecord record;
        record.tick = peer.session->GetSimulationTickCount() + 1;
        record.events = std::move(events);
        record.inputs = std::move(inputs);
        return Support::AdvanceSession(*peer.session, peer.avatars, peer.players, record);
    }
    static body::ColumnRocksPtr Column(GameSession& session, int x, int z) {
        return session.GetWorldSystem()->collision_rocks(x, z);
    }
    // The solids of the session, against the solids of a new world with the same plants.
    static void LikeFullRebuild(GameSession& session) {
        auto full = WorldSceneSolids({})(*session.GetWorldSystem());
        full->SetGrown(GrownTrunks(session.GetRegistry()));
        for (int z = -2; z < 3; ++z)
            for (int x = -2; x < 9; ++x) {
                const auto expected = full->column(x, z, nullptr);
                const auto actual = Column(session, x, z);
                ASSERT_EQ(actual ? actual->digest : 0, expected ? expected->digest : 0)
                    << x << ", " << z;
            }
    }
    // A trunk that stands alone on nearly level, dry ground.
    static Tree Lone(GameSession& session) {
        const auto& world = *session.GetWorldSystem();
        for (int z = -24; z < 24; ++z)
            for (int x = -24; x < 24; ++x) {
                const auto column = Column(session, x, z);
                if (!column)
                    continue;
                for (const auto& pose : column->poses) {
                    const Vec3 at = pose.origin + Vec3(x * kColumn, 0, z * kColumn);
                    const float radius =
                        (*column->shapes)[pose.shape].solids.front().radius * pose.scale;
                    if (pose.shape < 3 && radius > 0.12f && Alone(world, at) && Level(world, at))
                        return {at, radius};
                }
            }
        throw std::runtime_error("The world has no lone tree");
    }
    static bool Alone(const SHIELD_WorldSystem& world, const Vec3& at) {
        int near = 0;
        const int cx = static_cast<int>(std::floor(at.x / kColumn));
        const int cz = static_cast<int>(std::floor(at.z / kColumn));
        for (int z = cz - 1; z <= cz + 1; ++z)
            for (int x = cx - 1; x <= cx + 1; ++x)
                if (const auto column = world.collision_rocks(x, z))
                    for (const auto& pose : column->poses)
                        near += glm::distance(glm::vec2(pose.origin.x, pose.origin.z) +
                                                  glm::vec2(x * kColumn, z * kColumn),
                                              glm::vec2(at.x, at.z)) < 6;
        return near == 1;
    }
    static bool Level(const SHIELD_WorldSystem& world, const Vec3& at) {
        for (int z = -4; z <= 4; ++z)
            for (int x = -2; x <= 2; ++x) {
                const float px = at.x + static_cast<float>(x), pz = at.z + static_cast<float>(z);
                const float h = world.GetTerrainHeightAt(px, pz);
                if (std::abs(h - at.y) > 1.0f || h < world.WaterLevelAt(px, pz) + 0.3f)
                    return false;
            }
        return true;
    }

    const body::BodyState& State(Peer& peer) const {
        return peer.session->BodyRoster().Find(SessionBodyKey(1))->ledger.state();
    }
    static float Side(const body::BodyState& state, const Tree& tree) {
        return std::hypot(static_cast<float>(state.position_mm[0]) / 1000 - tree.at.x,
                          static_cast<float>(state.position_mm[2]) / 1000 - tree.at.z);
    }
    enum class Pace {
        Walk,
        Run,
        Crawl
    };
    std::vector<std::uint8_t> Step(Peer& peer, Pace pace, bool stance) const {
        const auto& state = State(peer);
        auto poll = SessionWalkInput(state, 0, 1);
        if (pace == Pace::Run)
            poll.held |= body::kHeldSprint;
        if (stance) {
            body::BodyEdge edge;
            edge.verb_namespace = verbs::kCore;
            edge.verb = verbs::kStanceStep;
            poll = SessionWalkInput(state, 0, 0);
            poll.edges.push_back(edge);
        }
        body::BodyIntentV1 command;
        if (luminumbra::ai::SealLocalInput(
                *peer.session->BodyPlan()->profile, state, poll, command) !=
            luminumbra::ai::WishStatus::Ready)
            return {};
        return EncodeSessionIntents({&command, 1});
    }
    struct Walk {
        float nearest = 1e9f; // to the axis of the trunk
        float past = 0;       // the end, beyond the trunk
        body::BodyState end;
    };
    // From 2.5 m before the trunk and `aside` beside its middle, straight on along +z.
    Walk Go(Peer& peer, const Tree& tree, Pace pace, float aside, int ticks = 120) {
        Walk walk;
        EXPECT_TRUE(Tick(
            peer,
            {Support::Arrival(
                1, Support::StandingEye(*peer.session, tree.at.x + aside, tree.at.z - 2.5f))}));
        for (int i = 0; i < 90; ++i) {
            const bool stance = pace == Pace::Crawl && (i == 5 || i == 45);
            EXPECT_TRUE(Tick(
                peer,
                {},
                stance ? std::vector<Luminumbra::Net::SessionInput>{{1, Step(peer, pace, true)}}
                       : std::vector<Luminumbra::Net::SessionInput>{}));
        }
        if (pace == Pace::Crawl) {
            EXPECT_GT(State(peer).posture, 0u);
        }
        for (int i = 0; i < ticks; ++i) {
            EXPECT_TRUE(Tick(peer, {}, {{1, Step(peer, pace, false)}}));
            walk.nearest = std::min(walk.nearest, Side(State(peer), tree));
        }
        walk.end = State(peer);
        walk.past = static_cast<float>(walk.end.position_mm[2]) / 1000 - tree.at.z;
        return walk;
    }
    static std::string Hash(GameSession& session) {
        namespace P = Luminumbra::Persistence;
        const auto result = session.CaptureAuthorityHashes({}, P::AuthorityCaptureParts::Composite);
        return result.capture ? result.capture->composite : std::string{};
    }
};

TEST_F(SolidSessionTest, HostAndGuestStandTheSameTreesInAnyOrder) {
    std::map<std::pair<int, int>, std::uint64_t> seen;
    std::size_t solids = 0, most = 0, columns = 0;
    for (int z = -16; z < 16; ++z)
        for (int x = -16; x < 16; ++x) {
            const auto column = Column(*host->session, x, z);
            seen[{x, z}] = column ? column->digest : 0;
            const auto count = column ? column->poses.size() : 0;
            solids += count;
            most = std::max(most, count);
            ++columns;
        }
    EXPECT_GT(solids, 0u);
    EXPECT_LE(most, SceneSolids::kMaxSceneryPerColumn + SceneSolids::kMaxGrownPerColumn);
    RecordProperty("solids", static_cast<int>(solids));
    RecordProperty("most_in_a_column", static_cast<int>(most));
    std::printf(
        "[ measured ] %zu solids in %zu columns, at most %zu in one\n", solids, columns, most);
    for (int z = 15; z >= -16; --z)
        for (int x = 15; x >= -16; --x) {
            const auto column = Column(*guest->session, x, z);
            ASSERT_EQ(column ? column->digest : 0, (seen[{x, z}])) << x << ", " << z;
        }
    EXPECT_EQ(host->session->RockKitDigest(), guest->session->RockKitDigest());
}

TEST_F(SolidSessionTest, ATrunkStopsWalkingRunningAndCrawling) {
    const auto tree = Lone(*host->session);
    for (const auto pace : {Pace::Walk, Pace::Run, Pace::Crawl}) {
        SCOPED_TRACE(static_cast<int>(pace));
        auto open = Open({});
        auto solid = Open(WorldSceneSolids({}));
        EXPECT_LT(Go(*open, tree, pace, 0).nearest, tree.radius) << "no trunk, no stop";
        EXPECT_GT(Go(*solid, tree, pace, 0).nearest, tree.radius);
    }
}

TEST_F(SolidSessionTest, ABodySlidesRoundATrunkAlikeInEveryWorld) {
    const auto tree = Lone(*host->session);
    const auto here = Go(*host, tree, Pace::Walk, 0.3f, 200);
    const auto there = Go(*guest, tree, Pace::Walk, 0.3f, 200);
    EXPECT_GT(here.nearest, tree.radius);
    EXPECT_GT(here.past, 0.5f);
    EXPECT_GT(std::abs(static_cast<float>(here.end.position_mm[0]) / 1000 - tree.at.x), 0.3f)
        << "it was pushed aside";
    EXPECT_EQ(here.end.position_mm, there.end.position_mm);
    EXPECT_EQ(Hash(*host->session), Hash(*guest->session));
}

TEST_F(SolidSessionTest, AThrownItemStopsAtATrunkInEveryWorld) {
    const auto tree = Lone(*host->session);
    const auto land = [&](Peer& peer) {
        EXPECT_TRUE(
            Tick(peer,
                 {Support::Arrival(
                     1, Support::StandingEye(*peer.session, tree.at.x + 3, tree.at.z - 3))}));
        const auto mm = Support::Value(SessionActionAim(tree.at + Vec3(0, 1.2f, -2)));
        GroundObject item;
        item.id = 900001;
        item.type = 7;
        item.x_mm = mm[0];
        item.y_mm = mm[1];
        item.z_mm = mm[2];
        EXPECT_TRUE(peer.session->Thrown()->Launch(1, item, {0, 1500, 9000}));
        for (int i = 0; i < 300 && peer.session->Thrown()->Flies(item.id); ++i)
            EXPECT_TRUE(Tick(peer));
        const auto* landed = peer.session->GetGroundObjects().find(item.id);
        return landed ? static_cast<float>(landed->z_mm) / 1000 - tree.at.z : 1e9f;
    };
    auto open = Open({});
    EXPECT_GT(land(*open), 0.5f);
    const float stopped = land(*host);
    EXPECT_LT(stopped, 0.0f);
    EXPECT_EQ(stopped, land(*guest));
}

TEST_F(SolidSessionTest, AThrownPropStopsAtATrunkInEveryWorld) {
    const auto tree = Lone(*host->session);
    const auto kinds = InstalledPropKinds(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(kinds);
    const auto* crate = kinds->Find(PropKindKey("engine_crate"));
    ASSERT_NE(crate, nullptr);
    const glm::dvec3 hand(tree.at.x, tree.at.y, tree.at.z - 3);
    const auto thrown = [&](Peer& peer) {
        auto& props = *peer.session->Props();
        const double ground =
            peer.session->GetWorldSystem()->GetTerrainHeightAt(tree.at.x, tree.at.z - 2);
        const glm::dvec3 place(
            hand.x, ground - static_cast<double>(crate->whole.low.y), hand.z + 1);
        const auto cell = PropCellAt(place.x, place.z);
        const PropSite site{.id = PropId(cell.x, cell.z, 0),
                            .kind = crate->key,
                            .position = place,
                            .ground = ground};
        props.SetKinds(kinds);
        props.OpenForTest([site](PropCell at) {
            return PropCellOf(site.id) == at ? std::vector{site} : std::vector<PropSite>{};
        });
        EXPECT_TRUE(
            Tick(peer,
                 {Support::Arrival(
                     1, Support::StandingEye(*peer.session, tree.at.x + 3, tree.at.z - 3))}));
        const PropWalker walker{.body = 1, .feet = hand};
        EXPECT_TRUE(props.PickUp(walker, props.CenterOf(Support::Value(props.Find(site.id)))).ok());
        EXPECT_TRUE(props.Release(walker, hand + glm::dvec3(0, 1.2, 9)).ok());
        for (int i = 0; i < 150; ++i)
            EXPECT_TRUE(Tick(peer));
        double furthest = -1e9; // whole or in pieces
        for (const auto& prop : props.Near(glm::dvec3(tree.at), 20))
            furthest = std::max(furthest, props.CenterOf(prop).z - static_cast<double>(tree.at.z));
        return furthest;
    };
    EXPECT_GT(thrown(*Open({})), 0.5);
    const auto stopped = thrown(*host);
    EXPECT_LT(stopped, 0.0);
    EXPECT_EQ(stopped, thrown(*guest));
}

TEST_F(SolidSessionTest, AFelledPlantLetsABodyThroughInTheSameTick) {
    // The place of a lone tree in a world without scenery.
    const auto tree = Lone(*host->session);
    const auto bare = [this] {
        return Open([](const SHIELD_WorldSystem&) {
            return std::make_shared<SceneSolids>(
                SolidShapes{}, [](int, int) { return std::vector<body::RockPose>{}; });
        });
    };
    const int x = static_cast<int>(std::floor(tree.at.x / kColumn));
    const int z = static_cast<int>(std::floor(tree.at.z / kColumn));
    auto peer = bare();
    auto& registry = peer->session->GetRegistry();
    const auto plant = Plant(registry, tree.at, C::PlantStage::Fruiting);
    EXPECT_EQ(Column(*peer->session, x, z), nullptr);
    const auto stopped = Go(*peer, {tree.at, 0.1f}, Pace::Walk, 0);
    EXPECT_GT(stopped.nearest, 0.1f);
    const auto grown = Column(*peer->session, x, z);
    ASSERT_TRUE(grown);

    registry.destroy(plant);
    ASSERT_TRUE(Tick(*peer));
    EXPECT_EQ(Column(*peer->session, x, z), nullptr);
    float past = stopped.past;
    for (int i = 0; i < 90; ++i) {
        ASSERT_TRUE(Tick(*peer, {}, {{1, Step(*peer, Pace::Walk, false)}}));
        past = static_cast<float>(State(*peer).position_mm[2]) / 1000 - tree.at.z;
    }
    EXPECT_GT(past, 0.5f);

    Plant(registry, tree.at, C::PlantStage::Fruiting);
    ASSERT_TRUE(Tick(*peer));
    EXPECT_NE(Column(*peer->session, x, z), nullptr) << "it grew back";
}

TEST_F(SolidSessionTest, PlantChangesKeepEveryWorldAlikeAndOneThatJoins) {
    auto& a = *host->session;
    auto& b = *guest->session;
    ASSERT_EQ(Hash(a), Hash(b));
    const auto change = [&](const auto& work) {
        work(a.GetRegistry());
        work(b.GetRegistry());
    };
    const auto& world = *a.GetWorldSystem();
    std::array<Vec3, 6> places;
    for (std::size_t i = 0; i < places.size(); ++i) {
        const float x = 3 + 20 * static_cast<float>(i), z = 5;
        places[i] = {x, world.GetTerrainHeightAt(x, z), z};
    }
    const auto plant = [](entt::registry& registry, std::size_t i) {
        std::vector<entt::entity> found;
        for (const auto entity : registry.view<const C::PlantTag>())
            found.push_back(entity);
        std::ranges::sort(found, {}, [&](auto e) { return F::PlantSimulationId(registry, e); });
        return found.at(i);
    };
    const auto same = [&] {
        for (GameSession* session : {&a, &b})
            ASSERT_NO_FATAL_FAILURE(LikeFullRebuild(*session));
        ASSERT_EQ(Hash(a), Hash(b));
    };
    const auto tick = [&] {
        ASSERT_TRUE(Tick(*host));
        ASSERT_TRUE(Tick(*guest));
        same();
    };
    change([&](entt::registry& registry) {
        for (const auto& at : places)
            Plant(registry, at, C::PlantStage::Fruiting);
    });
    ASSERT_NO_FATAL_FAILURE(tick());
    EXPECT_EQ(GrownTrunks(a.GetRegistry()).size(), places.size());
    // The systems of the game run on these plants while the ticks pass.
    for (int i = 0; i < 20; ++i)
        ASSERT_NO_FATAL_FAILURE(tick());

    change([&](entt::registry& registry) { // grazed
        registry.get_or_emplace<C::GrazeableComponent>(plant(registry, 0)).biomass = 0.2f;
    });
    ASSERT_NO_FATAL_FAILURE(tick());
    change([&](entt::registry& registry) { // harvested
        F::FarmingController farm;
        const auto target = plant(registry, 1);
        registry.get<C::PlantGrowthComponent>(target).stage =
            static_cast<std::uint8_t>(C::PlantStage::Fruiting);
        ASSERT_TRUE(farm.Harvest(registry, target).harvestable);
    });
    ASSERT_NO_FATAL_FAILURE(tick());
    change([&](entt::registry& registry) { // burnt, but it still stands
        auto& fuel = registry.get_or_emplace<C::CombustibleComponent>(plant(registry, 2));
        fuel.set_state(C::BurnState::Burnt);
    });
    ASSERT_NO_FATAL_FAILURE(tick());
    change([&](entt::registry& registry) { registry.destroy(plant(registry, 3)); }); // dug out
    ASSERT_NO_FATAL_FAILURE(tick());

    // A third player joins from a checkpoint of the host.
    RuntimeCheckpointReport report;
    std::string bytes, error;
    const auto frozen = RuntimeCheckpoint::Capture(a, report);
    ASSERT_TRUE(frozen) << report.error;
    ASSERT_TRUE(frozen->Encode(bytes, report)) << report.error;
    auto joined = Open(WorldSceneSolids({}), false);
    const auto world_joined =
        RuntimeCheckpoint::Restore(bytes, std::move(joined->session), root.path(), report);
    ASSERT_TRUE(world_joined) << report.error;
    auto& c = world_joined->session();
    ASSERT_TRUE(joined->players.BindRestored(c, error)) << error;
    ASSERT_NO_FATAL_FAILURE(LikeFullRebuild(c));
    for (int i = 0; i < 5; ++i) {
        Luminumbra::Net::SessionTickRecord record;
        record.tick = c.GetSimulationTickCount() + 1;
        ASSERT_NO_FATAL_FAILURE(tick());
        ASSERT_TRUE(Support::AdvanceSession(c, world_joined->avatars(), joined->players, record));
        ASSERT_NO_FATAL_FAILURE(LikeFullRebuild(c));
        ASSERT_EQ(Hash(c), Hash(a));
    }
}

TEST_F(SolidSessionTest, ASaveGivesTheSameTrunksAfterALoad) {
    const auto open = [this] {
        auto game = std::make_unique<GameSession>();
        game->SetRootPath(root.root_string());
        game->SetJobSystem(&jobs);
        game->SetActiveRegionsEnabled(true);
        game->SetSceneSolidSource(WorldSceneSolids({}));
        std::string error;
        if (!game->RegisterPlayModules(error))
            throw std::runtime_error(error);
        if (!game->CreateWorld("Plants", "1337", "default"))
            throw std::runtime_error(game->GetWorldOpenError());
        return game;
    };
    const auto tick = [](GameSession& game) {
        return game.TickSimulation(game.GetSimulationClock().fixed_dt()) == 1u;
    };
    auto session = open();
    ASSERT_TRUE(tick(*session));
    auto& registry = session->GetRegistry();
    std::vector<entt::entity> plants;
    for (int i = 0; i < 4; ++i) {
        const float x = 3 + 20 * static_cast<float>(i), z = 5;
        plants.push_back(Plant(registry,
                               {x, session->GetWorldSystem()->GetTerrainHeightAt(x, z), z},
                               C::PlantStage::Fruiting));
    }
    ASSERT_TRUE(tick(*session));
    registry.get_or_emplace<C::GrazeableComponent>(plants[0]).biomass = 0.2f;
    registry.destroy(plants[1]);
    ASSERT_TRUE(tick(*session));
    ASSERT_NO_FATAL_FAILURE(LikeFullRebuild(*session));
    const std::size_t standing = GrownTrunks(registry).size();
    EXPECT_GE(standing, 2u);

    const auto save = root.path() / "plants";
    std::filesystem::create_directories(save);
    ASSERT_TRUE(session->SaveWorldStateTo(save, nullptr, true));
    // Changes after the save must not survive the load.
    registry.destroy(plants[2]);
    ASSERT_TRUE(tick(*session));
    const auto full = session->grown_trunk_work().full;
    ASSERT_TRUE(session->LoadWorldStateFrom(save)) << session->GetWorldOpenError();
    EXPECT_EQ(session->grown_trunk_work().full, full + 1);
    EXPECT_EQ(GrownTrunks(session->GetRegistry()).size(), standing);
    ASSERT_NO_FATAL_FAILURE(LikeFullRebuild(*session));
    for (int i = 0; i < 5; ++i) {
        ASSERT_TRUE(tick(*session));
        ASSERT_NO_FATAL_FAILURE(LikeFullRebuild(*session));
    }
}

TEST_F(SolidSessionTest, NobodyArrivesInsideATrunk) {
    const auto tree = Lone(*host->session);
    const auto start = [&](GameSession& session) {
        session.SetSpawnPoint(Support::StandingEye(session, tree.at.x, tree.at.z));
        const auto& spawn = session.GetMetadata().spawnPoint;
        return std::hypot(spawn.x - tree.at.x, spawn.z - tree.at.z);
    };
    EXPECT_GT(start(*host->session), tree.radius + 0.3f);
    EXPECT_LT(start(*Open({})->session), 0.01f);
}

} // namespace
