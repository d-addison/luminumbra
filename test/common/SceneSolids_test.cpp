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
#include "luminumbra_common/systems/PlantGrowthSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/BodyNeeds.h"
#include "luminumbra_common/world/GrownTrunks.h"
#include "luminumbra_common/world/LooseProps.h"
#include "luminumbra_common/world/PropKinds.h"
#include "luminumbra_common/world/PropSites.h"
#include "luminumbra_common/world/SceneSolids.h"
#include "luminumbra_common/world/SolidDigest.h"
#include "luminumbra_common/world/TerrainSpawn.h"
#include "luminumbra_common/world/TreeTrunks.h"

#include <entt/entt.hpp>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <random>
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

// An unannounced write through the exposed session registry: the plant trunk publication must
// still see it, which is what these tests pin.
entt::registry& Raw(Luminumbra::world::SessionRegistry& registry) {
    return registry;
}

constexpr int kColumn = Luminumbra::CHUNK_SIZE_X;

std::unique_ptr<SHIELD_WorldSystem> FlatWorld(bool caves = true) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.base_amplitude = 0;
    params.peaks_amplitude = 0;
    params.height_offset = 8;
    params.caves_enabled = caves;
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

TEST(SceneSolidsTest, SceneryRejectsANonFiniteHeightBeforeCachingThePose) {
    const SceneSolids solids({}, [](int, int) {
        return std::vector<body::RockPose>{
            {1, 0, {4, std::numeric_limits<float>::infinity(), 4}, 0, 1}};
    });
    EXPECT_FALSE(solids.column(0, 0, nullptr));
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
    registry.emplace<C::PlantRegionComponent>(plant).persistent_id = 17;
    Plant(registry, {6, 8, 4}, C::PlantStage::Juvenile);
    Plant(registry, {8, 8, 4}, C::PlantStage::Fruiting, 0); // a bush
    const auto wild = Plant(registry, {10, 8, 4}, C::PlantStage::Fruiting);
    registry.get<C::PlantGrowthComponent>(wild).species_id = F::WildTreeSpecies();
    auto trunks = GrownTrunks(registry);
    ASSERT_EQ(trunks.size(), 1u);
    EXPECT_EQ(trunks[0].id, 17u);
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

// A reader that missed publications gets the bounds of each of them, while they are kept.
TEST(SceneSolidsTest, AReaderThatMissedPublicationsGetsTheBoundsOfEachOne) {
    SceneSolids solids({}, Grove);
    constexpr int kPublications = 24;
    std::vector<GrownTrunk> trunks;
    std::vector<std::uint64_t> revisions;
    for (int i = 0; i < kPublications; ++i) {
        trunks.push_back({static_cast<std::uint64_t>(i + 1), {4 + 20.0f * i, 8, 4}, 0.2f, 3});
        solids.SetGrown(trunks);
        revisions.push_back(solids.grown_revision());
    }
    std::vector<body::RockBox> none;
    EXPECT_FALSE(solids.GrownBoundsSince(0, none));
    EXPECT_TRUE(solids.GrownBoundsSince(revisions.back(), none));
    EXPECT_TRUE(none.empty());
    std::size_t retained = 0;
    std::size_t later = 0;
    for (int i = kPublications - 2; i >= 0; --i) {
        std::vector<body::RockBox> bounds;
        if (!solids.GrownBoundsSince(revisions[i], bounds)) {
            // Older ones are gone, and none newer than a gone one is missing.
            for (int j = i; j >= 0; --j)
                EXPECT_FALSE(solids.GrownBoundsSince(revisions[j], bounds)) << j;
            break;
        }
        ++retained;
        // Every publication after the reader's adds a trunk, so every one adds bounds.
        EXPECT_GT(bounds.size(), later) << i;
        later = bounds.size();
    }
    // The history is bounded, and holds more than the latest change alone.
    EXPECT_GE(retained, 2u);
    EXPECT_LT(retained, static_cast<std::size_t>(kPublications - 1));
}

// ---- places ----------------------------------------------------------------

std::vector<body::RockPose> Bare(int, int) {
    return {};
}

void ExpectSameColumn(const body::ColumnRocksPtr& actual, const body::ColumnRocksPtr& expected) {
    ASSERT_EQ(actual != nullptr, expected != nullptr);
    if (expected) {
        EXPECT_EQ(actual->digest, expected->digest);
        EXPECT_EQ(actual->poses, expected->poses);
    }
}

// What a full rebuild from the registry would give, column by column.
void ExpectFullRebuild(const entt::registry& registry, const SceneSolids& solids, int columns) {
    SceneSolids full({}, Bare);
    full.SetGrown(GrownTrunks(registry));
    for (int z = 0; z < columns; ++z)
        for (int x = 0; x < columns; ++x) {
            SCOPED_TRACE(testing::Message() << x << ", " << z);
            ExpectSameColumn(solids.column(x, z, nullptr), full.column(x, z, nullptr));
        }
}

TEST(SceneSolidsTest, RecycledHandlesAndCreationOrderLeaveTheSameTrunksAtTheColumnLimit) {
    entt::registry live, fresh;
    SceneSolids a({}, Bare), b({}, Bare);
    GrownTrunkTracker tracker, other;
    const auto old = Plant(live, {1, 8, 1}, C::PlantStage::Fruiting);
    tracker.Refresh(live, a);
    live.destroy(old);

    const auto add = [](entt::registry& registry, std::size_t i) {
        const Vec3 position{1 + static_cast<float>(i) / 4, 8, 4};
        const auto plant = Plant(registry, position, C::PlantStage::Fruiting);
        registry.emplace<C::SimulationIdentityComponent>(plant).id = i + 1;
        return plant;
    };
    constexpr auto kCount = SceneSolids::kMaxGrownPerColumn + 3;
    const auto first = add(live, 0);
    ASSERT_EQ(entt::to_entity(first), entt::to_entity(old));
    ASSERT_NE(first, old);
    for (std::size_t i = 1; i < kCount; ++i)
        add(live, i);
    for (std::size_t i = kCount; i > 0; --i)
        add(fresh, i - 1);
    // Detached registries may also have plants without either identity.
    for (const float x : {18.0f, 22.0f}) {
        Plant(live, {x, 8, 4}, C::PlantStage::Fruiting);
        Plant(fresh, {40 - x, 8, 4}, C::PlantStage::Fruiting);
    }
    tracker.Refresh(live, a);
    other.Refresh(fresh, b);
    EXPECT_EQ(GrownTrunks(live), GrownTrunks(fresh));
    const auto column = a.column(0, 0, nullptr);
    ASSERT_TRUE(column);
    ASSERT_EQ(column->poses.size(), SceneSolids::kMaxGrownPerColumn);
    EXPECT_EQ(column->poses.front().origin, Vec3(1, 8, 4));
    ExpectSameColumn(column, b.column(0, 0, nullptr));
    ExpectSameColumn(a.column(1, 0, nullptr), b.column(1, 0, nullptr));
    ExpectFullRebuild(live, a, 2);

    // Changing just the identity can change which trunk makes the cut.
    live.get<C::SimulationIdentityComponent>(first).id = kCount + 1;
    tracker.Refresh(live, a);
    const auto changed = a.column(0, 0, nullptr);
    ASSERT_TRUE(changed);
    EXPECT_NE(changed->digest, column->digest);
    EXPECT_EQ(tracker.work().full, 1u);
    ExpectFullRebuild(live, a, 1);
}

TEST(SceneSolidsTest, RegionSessionAndSceneryIdsStayDistinct) {
    entt::registry registry;
    const auto regional = Plant(registry, {19, 8, 4}, C::PlantStage::Fruiting);
    const auto session = Plant(registry, {21, 8, 4}, C::PlantStage::Fruiting);
    registry.emplace<C::PlantRegionComponent>(regional).persistent_id = 10;
    registry.emplace<C::SimulationIdentityComponent>(session).id = 10;
    const auto trunks = GrownTrunks(registry);
    ASSERT_EQ(trunks.size(), 2u);
    EXPECT_EQ(trunks.front().id, 10u);
    EXPECT_EQ(trunks.back().id, ActiveRegionLedger::kPersistentIdLimit | 10u);
    registry.emplace<C::SimulationIdentityComponent>(regional).id = 10;
    EXPECT_EQ(GrownTrunks(registry), trunks);

    SceneSolids solids({}, Grove);
    GrownTrunkTracker tracker;
    tracker.Refresh(registry, solids);
    const auto column = solids.column(1, 0, nullptr);
    ASSERT_TRUE(column);
    ASSERT_EQ(column->poses.size(), 5u);
    EXPECT_EQ(column->poses.back().id.source, body::RockPoseId::Source::Grown);
    for (const auto& pose : column->poses)
        EXPECT_EQ(std::ranges::count(column->poses, pose.id, &body::RockPose::id), 1);
    SceneSolids rebuilt({}, Grove);
    rebuilt.SetGrown(trunks);
    ExpectSameColumn(column, rebuilt.column(1, 0, nullptr));
    registry.get<C::PlantRegionComponent>(regional).persistent_id = 11;
    tracker.Refresh(registry, solids);
    const auto changed = solids.column(1, 0, nullptr);
    ASSERT_TRUE(changed);
    EXPECT_NE(changed->digest, column->digest);
    rebuilt.SetGrown(GrownTrunks(registry));
    ExpectSameColumn(changed, rebuilt.column(1, 0, nullptr));
}

TEST(SceneSolidsTest, InvalidIdsFallBackWithoutCrossingDomains) {
    entt::registry registry;
    const auto plant = Plant(registry, {4, 8, 4}, C::PlantStage::Fruiting);
    auto& region = registry.emplace<C::PlantRegionComponent>(plant).persistent_id;
    auto& session = registry.emplace<C::SimulationIdentityComponent>(plant).id;
    const auto check = [&](std::uint64_t expected) {
        const auto trunks = GrownTrunks(registry);
        ASSERT_EQ(trunks.size(), 1u);
        EXPECT_EQ(trunks.front().id, expected);
    };
    constexpr auto limit = ActiveRegionLedger::kPersistentIdLimit;
    session = 9;
    region = limit;
    check(limit | 9u);
    region = 0;
    check(limit | 9u);
    session = limit + 9;
    check(0);
    session = 0;
    check(0);
}

TEST(SceneSolidsTest, OtherwiseIdenticalPosesDigestTheirSource) {
    const std::array scenery{body::RockPose{7, 0, {4, 8, 4}, 0, 1}};
    auto grown = scenery;
    grown.front().id.source = body::RockPoseId::Source::Grown;
    EXPECT_NE(scenery, grown);
    EXPECT_NE(ColumnDigest(42, scenery), ColumnDigest(42, grown));
}

TEST(SceneSolidsTest, RevisionWrapSkipsTheRebuildSentinel) {
    std::atomic<std::uint64_t> counter{std::numeric_limits<std::uint64_t>::max()};
    EXPECT_EQ(Luminumbra::World::detail::NextGrownRevision(counter), 1u);
    EXPECT_EQ(Luminumbra::World::detail::NextGrownRevision(counter), 2u);
}

TEST(SceneSolidsTest, DuplicateIdsAreRemovedByPoseAndInsertedInRebuildOrder) {
    const GrownTrunk small{7, {4, 8, 4}, 0.2f, 2};
    const GrownTrunk tall{7, {4, 8, 4}, 0.2f, 3};
    const GrownTrunk missing{7, {4, 8, 4}, 0.3f, 3};
    SceneSolids incremental({}, Bare), full({}, Bare);
    incremental.SetGrown({small, tall});
    const auto original = incremental.column(0, 0, nullptr);
    const auto revision = incremental.grown_revision();
    const GrownTrunk between{7, {4, 8, 4}, 0.2f, 2.5f};
    EXPECT_EQ(incremental.ChangeGrown(std::array{between}, {}), 0u);
    EXPECT_EQ(incremental.ChangeGrown(std::array{missing}, {}), 0u);
    EXPECT_EQ(incremental.grown_revision(), revision);
    EXPECT_EQ(incremental.column(0, 0, nullptr), original);
    EXPECT_EQ(incremental.ChangeGrown(std::array{tall}, {}), 1u);
    full.SetGrown({small});
    ExpectSameColumn(incremental.column(0, 0, nullptr), full.column(0, 0, nullptr));

    // Insert in reverse order, including an exact repeat and ties on both sides of the cap.
    std::vector<GrownTrunk> more{small, tall};
    for (std::size_t i = 0; i < SceneSolids::kMaxGrownPerColumn; ++i)
        more.push_back({7, {5 + static_cast<float>(i) / 4, 8, 4}, 0.2f, 2});
    full.SetGrown(more);
    std::ranges::reverse(more);
    EXPECT_EQ(incremental.ChangeGrown({}, more), 1u);
    EXPECT_EQ(incremental.ChangeGrown(std::array{small}, {}), 1u);
    const auto column = incremental.column(0, 0, nullptr);
    ASSERT_TRUE(column);
    ASSERT_EQ(column->poses.size(), SceneSolids::kMaxGrownPerColumn);
    ExpectSameColumn(column, full.column(0, 0, nullptr));
    // Removing a visible trunk promotes the next pose that was outside the cut.
    ASSERT_EQ(incremental.ChangeGrown(std::array{small}, {}), 1u);
    EXPECT_EQ(incremental.grown_change().bounds.size(), 2u); // removed and promoted
    more.pop_back();                                         // the first entry before the reversal
    full.SetGrown(more);
    const auto promoted = incremental.column(0, 0, nullptr);
    ASSERT_TRUE(promoted);
    ASSERT_EQ(promoted->poses.size(), SceneSolids::kMaxGrownPerColumn);
    EXPECT_NE(promoted->poses.back(), column->poses.back());
    ExpectSameColumn(promoted, full.column(0, 0, nullptr));
}

TEST(SceneSolidsTest, NonFinitePositionOrSizeRemovesTheTrunkUntilRepaired) {
    entt::registry registry;
    const Vec3 at{4, 8, 4};
    const auto plant = Plant(registry, at, C::PlantStage::Fruiting);
    auto& position = registry.get<C::TransformComponent>(plant).position;
    auto& genome = registry.get<C::PlantGenomeComponent>(plant);
    auto& size = genome.genes[static_cast<std::size_t>(C::PlantGene::MaxScale)];
    auto& yield = genome.genes[static_cast<std::size_t>(C::PlantGene::Yield)];
    SceneSolids solids({}, Bare);
    GrownTrunkTracker tracker;
    tracker.Refresh(registry, solids);
    const auto healthy = solids.column(0, 0, nullptr);
    ASSERT_TRUE(healthy);
    const auto check = [&] {
        ASSERT_TRUE(GrownTrunks(registry).empty());
        tracker.Refresh(registry, solids);
        EXPECT_FALSE(solids.column(0, 0, nullptr));
        position = at;
        size = 1;
        yield = 0.5f;
        tracker.Refresh(registry, solids);
        ExpectSameColumn(solids.column(0, 0, nullptr), healthy);
    };
    for (const auto bad : {std::numeric_limits<float>::quiet_NaN(),
                           std::numeric_limits<float>::infinity(),
                           -std::numeric_limits<float>::infinity()}) {
        for (auto* value : {&position.x, &position.y, &position.z, &size, &yield}) {
            *value = bad;
            ASSERT_NO_FATAL_FAILURE(check());
        }
    }
    for (const float outside : {-3e9f, 3e9f})
        for (auto* coordinate : {&position.x, &position.z}) {
            *coordinate = outside;
            ASSERT_NO_FATAL_FAILURE(check());
        }
    size = std::numeric_limits<float>::max(); // finite input, overflowing dimensions
    ASSERT_NO_FATAL_FAILURE(check());
    EXPECT_EQ(tracker.work().full, 1u);
}

TEST(SceneSolidsTest, DirectEditsRejectInvalidDimensionsAndUnrepresentableStretch) {
    const Vec3 at{4, 8, 4};
    const GrownTrunk good{1, at, 0.2f, 3};
    const auto inf = std::numeric_limits<float>::infinity();
    const std::vector<GrownTrunk> invalid{{1, at, 0, 3},
                                          {1, at, 0.2f, 0},
                                          {1, at, -1, -3},
                                          {1, at, inf, 3},
                                          {1, at, 0.2f, inf},
                                          {1, at, 1e-30f, 1e20f},
                                          {1, at, 2e38f, 1},
                                          {1, at, 1e30f, 1e-30f}};
    for (const auto& trunk : invalid)
        ASSERT_FALSE(trunk.valid()) << trunk.radius << ", " << trunk.height;
    SceneSolids solids({}, Bare);
    const auto empty = solids.grown_revision();
    solids.SetGrown(invalid);
    EXPECT_EQ(solids.grown_revision(), empty);
    EXPECT_FALSE(solids.column(0, 0, nullptr));
    solids.SetGrown({good});
    const auto standing = solids.column(0, 0, nullptr);
    ASSERT_TRUE(standing);
    const auto revision = solids.grown_revision();
    EXPECT_EQ(solids.ChangeGrown(invalid, invalid), 0u);
    EXPECT_EQ(solids.grown_revision(), revision);
    EXPECT_EQ(solids.column(0, 0, nullptr), standing);
}

TEST(SceneSolidsTest, MovingTwoDeadSlotsCannotHideTheirLiveReplacements) {
    entt::registry registry;
    SceneSolids solids({}, Bare);
    GrownTrunkTracker tracker;
    for (int i = 0; i < 5; ++i)
        Plant(registry, Vec3(1 + i, 8, 4), C::PlantStage::Fruiting);
    tracker.Refresh(registry, solids);
    // Destroy in scan order. Both indices at the back will be reused before the next pass.
    const auto plants = registry.view<const C::PlantTag>();
    const std::vector<entt::entity> order(plants.begin(), plants.end());
    for (const auto plant : order)
        registry.destroy(plant);
    const auto first = Plant(registry, {8, 8, 4}, C::PlantStage::Fruiting);
    const auto second = Plant(registry, {9, 8, 4}, C::PlantStage::Fruiting);
    ASSERT_EQ(entt::to_entity(first), entt::to_entity(order.back()));
    ASSERT_EQ(entt::to_entity(second), entt::to_entity(order[3]));
    tracker.Refresh(registry, solids);
    ExpectFullRebuild(registry, solids, 2);
    const auto before = tracker.work();
    const auto column = solids.column(0, 0, nullptr);
    tracker.Refresh(registry, solids);
    EXPECT_EQ(tracker.work().trunks, before.trunks);
    EXPECT_EQ(tracker.work().columns, before.columns);
    EXPECT_EQ(solids.column(0, 0, nullptr), column);
    registry.get<C::TransformComponent>(first).position.x = 20;
    tracker.Refresh(registry, solids);
    ExpectFullRebuild(registry, solids, 2);
}

TEST(SceneSolidsTest, ComponentLossAndRestorationWorkWithOrWithoutAFullPass) {
    for (bool scan : {false, true}) {
        GrownTrunkTracker tracker;
        entt::registry registry;
        tracker.Observe(registry);
        SceneSolids solids({}, Bare);
        const auto plant = Plant(registry, {4, 8, 4}, C::PlantStage::Fruiting);
        tracker.Flush(registry, solids);
        const auto standing = solids.column(0, 0, nullptr);
        ASSERT_TRUE(standing);
        const auto update = [&] {
            if (scan)
                tracker.Refresh(registry, solids);
            else
                tracker.Flush(registry, solids);
        };
        const auto cycle = [&]<typename T>(const T& component) {
            const auto saved = component;
            registry.remove<T>(plant);
            update();
            EXPECT_TRUE(registry.valid(plant));
            EXPECT_FALSE(solids.column(0, 0, nullptr));
            registry.emplace<T>(plant, saved);
            update();
            ExpectSameColumn(solids.column(0, 0, nullptr), standing);
        };
        cycle(C::PlantTag{});
        cycle(registry.get<C::PlantGrowthComponent>(plant));
        cycle(registry.get<C::PlantGenomeComponent>(plant));
        cycle(registry.get<C::TransformComponent>(plant));
        EXPECT_EQ(tracker.work().scans, scan ? 9u : 1u);
        EXPECT_EQ(tracker.work().full, 1u);
        ASSERT_GT(tracker.retained_bytes(), 0u);
        tracker.Reset();
        EXPECT_EQ(tracker.retained_bytes(), 0u);
        tracker.Flush(registry, solids);
        EXPECT_EQ(tracker.work().full, 2u);
        ExpectSameColumn(solids.column(0, 0, nullptr), standing);
    }
}

TEST(SceneSolidsTest, ExternalChangesToTheSameSolidsForceARebuild) {
    entt::registry registry;
    SceneSolids solids({}, Bare);
    GrownTrunkTracker tracker;
    Plant(registry, {4, 8, 4}, C::PlantStage::Fruiting);
    tracker.Refresh(registry, solids);
    solids.SetGrown({});
    tracker.Flush(registry, solids);
    EXPECT_EQ(tracker.work().full, 2u);
    ExpectFullRebuild(registry, solids, 2);
    const std::array extra{GrownTrunk{7, {20, 8, 4}, 0.2f, 3}};
    ASSERT_EQ(solids.ChangeGrown({}, extra), 1u);
    tracker.Refresh(registry, solids);
    EXPECT_EQ(tracker.work().full, 3u);
    ExpectFullRebuild(registry, solids, 2);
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
        // A changed input that gives the same shape need not invalidate a cached column.
        auto& genome = registry.get<C::PlantGenomeComponent>(plants.front());
        genome.genes[static_cast<std::size_t>(C::PlantGene::Yield)] = 0.75f;
        done(1, 0);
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
    std::mt19937 random;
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
    std::uint64_t next = 1;
    const auto add = [&] {
        const auto plant =
            Plant(registry, place(), static_cast<C::PlantStage>(pick(C::kPlantStageCount)));
        if (pick(2) == 0)
            registry.emplace<C::SimulationIdentityComponent>(plant).id = next++;
        else
            registry.emplace<C::PlantRegionComponent>(plant).persistent_id = next++;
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

bool HitsTrunk(const PhysicsSystem& physics, const Vec3& base) {
    return physics.audio_raycast(base + Vec3(-1, 1, 0), base + Vec3(1, 1, 0)).hit;
}

TEST(SceneSolidsTest, ATrunkChangeExpiresTheLeaseAndTheSameTickTerrain) {
    auto world = FlatWorld();
    world->set_durable_residency(true);
    auto solids = std::make_shared<SceneSolids>(SolidShapes{}, Bare);
    world->set_scene_solids(solids);
    PhysicsSystem physics;
    physics.startup();
    physics.set_world_system(world.get());
    const Vec3 at{20, 20, 4};
    const std::array owners{body::OwnerRequest{1, at}};
    const auto old = physics.prepare_collision_view(owners, {}, 7);
    ASSERT_TRUE(old.ok());
    ASSERT_EQ(physics.freeze_collision_view(old.lease), body::Refusal::None);
    ASSERT_TRUE(physics.collision_lease_valid(old.lease));
    ASSERT_TRUE(physics.simulation_collisions_ready());
    ASSERT_FALSE(HitsTrunk(physics, at));
    solids->SetGrown({{1, at, 0.2f, 3}});
    EXPECT_FALSE(physics.collision_lease_valid(old.lease));
    EXPECT_EQ(physics.collision_view(old.lease), nullptr);
    EXPECT_FALSE(physics.simulation_collisions_ready());
    ASSERT_TRUE(physics.prepare_simulation_collisions(std::array{at}, 7));
    EXPECT_TRUE(HitsTrunk(physics, at));
    const auto next = physics.prepare_collision_view(owners, {}, 7);
    ASSERT_TRUE(next.ok());
    EXPECT_GT(next.lease.generation, old.lease.generation);
    ASSERT_EQ(physics.freeze_collision_view(next.lease), body::Refusal::None);
    ASSERT_TRUE(physics.collision_view(next.lease));
    EXPECT_EQ(physics.collision_view(next.lease)->solid_count, 1u);
    PhysicsSystem::SimulationTerrainState saved, after;
    ASSERT_TRUE(physics.capture_simulation_terrain(saved));
    ASSERT_FALSE(saved.columns.empty());
    solids->SetGrown({});
    ASSERT_TRUE(physics.refresh_grown_collisions());
    EXPECT_FALSE(physics.collision_lease_valid(next.lease));
    EXPECT_TRUE(physics.simulation_collisions_ready());
    EXPECT_FALSE(HitsTrunk(physics, at));
    ASSERT_TRUE(physics.capture_simulation_terrain(after));
    EXPECT_EQ(after.bodies, saved.bodies);
    ASSERT_EQ(after.columns.size(), saved.columns.size());
    for (std::size_t i = 0; i < saved.columns.size(); ++i) {
        EXPECT_EQ(after.columns[i].id, saved.columns[i].id);
        EXPECT_EQ(after.columns[i].heights, saved.columns[i].heights);
    }
    physics.shutdown();
    // A continuation carries the ground. Its trunks come from the restored plants.
    PhysicsSystem loaded;
    loaded.startup();
    loaded.set_world_system(world.get());
    ASSERT_TRUE(loaded.restore_simulation_terrain(saved));
    EXPECT_FALSE(HitsTrunk(loaded, at));
    solids->SetGrown({{1, at, 0.2f, 3}});
    ASSERT_TRUE(loaded.refresh_grown_collisions());
    EXPECT_TRUE(HitsTrunk(loaded, at));
}

TEST(SceneSolidsTest, StreamedGroundKeepsItsBodyWhenATrunkAppearsAndDisappears) {
    auto world = FlatWorld();
    world->set_durable_residency(false);
    auto solids = std::make_shared<SceneSolids>(SolidShapes{}, Bare);
    world->set_scene_solids(solids);
    PhysicsSystem physics;
    physics.startup();
    physics.set_world_system(world.get());
    Luminumbra::Chunk chunk(Luminumbra::IVec3(1, 0, 0));
    chunk.heightmap_data.assign(body::kColumnSamples, 8.0f);
    ASSERT_TRUE(physics.add_chunk_collision(chunk));
    const auto id = physics.chunk_collision_body(chunk.get_id());
    ASSERT_TRUE(id);
    const Vec3 at{20, 20, 4};
    ASSERT_FALSE(HitsTrunk(physics, at));
    solids->SetGrown({{1, at, 0.2f, 3}});
    ASSERT_TRUE(physics.refresh_grown_collisions());
    EXPECT_TRUE(HitsTrunk(physics, at));
    EXPECT_EQ(physics.chunk_collision_body(chunk.get_id()), id);
    solids->SetGrown({});
    ASSERT_TRUE(physics.refresh_grown_collisions());
    EXPECT_FALSE(HitsTrunk(physics, at));
    EXPECT_EQ(physics.chunk_collision_body(chunk.get_id()), id);
    EXPECT_TRUE(physics.audio_raycast(at, at - Vec3(0, 18, 0)).hit);
}

TEST(SceneSolidsTest, SparseRefitsVisitOnlyChangedColumnsInBothTerrainModes) {
    for (const bool regional : {false, true}) {
        SCOPED_TRACE(regional);
        auto world = FlatWorld();
        world->set_durable_residency(regional);
        auto solids = std::make_shared<SceneSolids>(SolidShapes{}, Bare);
        world->set_scene_solids(solids);
        PhysicsSystem physics;
        physics.startup();
        physics.set_world_system(world.get());
        for (int x = -3; x <= 3; ++x) {
            Luminumbra::Chunk chunk(Luminumbra::IVec3(x, 0, 0));
            chunk.heightmap_data.assign(body::kColumnSamples, 8.0f);
            ASSERT_TRUE(physics.add_chunk_collision(chunk));
        }
        // A second streamed slab of one changed column must also be found.
        Luminumbra::Chunk upper(Luminumbra::IVec3(1, 1, 0));
        upper.heightmap_data.assign(body::kColumnSamples, 24.0f);
        ASSERT_TRUE(physics.add_chunk_collision(upper));
        ASSERT_TRUE(physics.prepare_simulation_collisions(std::array{Vec3(4, 32, 4)}));
        const GrownTrunk old{1, {-4, 32, 4}, 0.25f, 3};
        const GrownTrunk moved{1, {20, 32, 4}, 0.25f, 3};
        const GrownTrunk kept{2, {4, 32, 4}, 0.25f, 3};
        solids->SetGrown({old, kept});
        ASSERT_TRUE(physics.refresh_grown_collisions());
        ASSERT_TRUE(HitsTrunk(physics, old.base));
        const auto visits = physics.grown_collision_visits();
        ASSERT_EQ(solids->ChangeGrown(std::array{old}, std::array{moved}), 2u);
        ASSERT_TRUE(physics.refresh_grown_collisions());
        EXPECT_EQ(physics.grown_collision_visits() - visits, regional ? 2u : 3u);
        EXPECT_FALSE(HitsTrunk(physics, old.base));
        EXPECT_TRUE(HitsTrunk(physics, moved.base));
        EXPECT_TRUE(HitsTrunk(physics, kept.base));

        // Missing a revision must repair both edits, even the one absent from the last delta.
        solids->ChangeGrown(std::array{moved}, {});
        solids->ChangeGrown({}, std::array{old});
        ASSERT_TRUE(physics.refresh_grown_collisions());
        EXPECT_TRUE(HitsTrunk(physics, old.base));
        EXPECT_FALSE(HitsTrunk(physics, moved.base));
    }
}

TEST(SceneSolidsTest, MovingATrunkWakesOnlyOverlappingSleepersInBothTerrainModes) {
    for (const bool regional : {false, true}) {
        SCOPED_TRACE(regional);
        auto world = FlatWorld(false);
        world->set_durable_residency(regional);
        auto solids = std::make_shared<SceneSolids>(SolidShapes{}, Bare);
        world->set_scene_solids(solids);
        const GrownTrunk trunk{1, {4, 8, 4}, 0.5f, 3};
        const GrownTrunk moved{1, {12, 8, 4}, 0.5f, 3};
        const GrownTrunk kept{2, {8, 8, 12}, 0.5f, 3};
        solids->SetGrown({trunk, kept});
        PhysicsSystem physics;
        physics.startup();
        physics.set_world_system(world.get());
        Luminumbra::Chunk chunk(Luminumbra::IVec3(0, 0, 0));
        chunk.heightmap_data.assign(body::kColumnSamples, 8.0f);
        ASSERT_TRUE(physics.add_chunk_collision(chunk));
        const auto drop = [&](const Vec3& at) {
            return physics.create_dynamic_sphere(at, Vec3(0), 0.2f);
        };
        const auto supported = drop({4, 11.3f, 4});
        const auto beside = drop({12.65f, 8.3f, 4});
        const auto distant = drop({8, 11.3f, 12});
        for (const auto id : {supported, beside, distant})
            ASSERT_FALSE(id.IsInvalid());
        for (int tick = 0; tick < 180; ++tick) {
            ASSERT_TRUE(physics.prepare_simulation_collisions({}));
            physics.update(1.0f / 60);
        }
        for (const auto id : {supported, beside, distant})
            ASSERT_FALSE(physics.body_is_active(id));
        ASSERT_NEAR(physics.get_body_position(supported).y, 11.2f, 0.1f);
        ASSERT_NEAR(physics.get_body_position(beside).y, 8.2f, 0.1f);
        solids->ChangeGrown(std::array{trunk}, std::array{moved});
        EXPECT_FALSE(physics.simulation_collisions_ready());
        ASSERT_TRUE(physics.prepare_simulation_collisions({}));
        EXPECT_TRUE(physics.body_is_active(supported));
        EXPECT_TRUE(physics.body_is_active(beside));
        EXPECT_FALSE(physics.body_is_active(distant));
        for (int tick = 0; tick < 60; ++tick) {
            ASSERT_TRUE(physics.prepare_simulation_collisions({}));
            physics.update(1.0f / 60);
        }
        EXPECT_LT(physics.get_body_position(supported).y, 9);
    }
}

TEST(SceneSolidsTest, AnAnimalIsNeverPlacedWhereTheCallerSaysTheSpotIsTaken) {
    const auto world = FlatWorld();
    const Vec3 at{12.5f, world->GetTerrainHeightAt(12.5f, 12.5f), 12.5f};
    ASSERT_EQ(AnimalGroundClearOfSolids(*world, at), at);
    const auto taken = [&](const Vec3& place) {
        return glm::distance(place, at) < 1.5f;
    };
    const auto moved = Support::Value(AnimalGroundClearOfSolids(*world, at, taken));
    EXPECT_NE(moved, at);
    EXPECT_FALSE(taken(moved));
    // A spot nobody holds is kept as it was.
    EXPECT_EQ(AnimalGroundClearOfSolids(*world, at, [](const Vec3&) { return false; }), at);
    // When every place around is held, there is no place to give.
    EXPECT_FALSE(AnimalGroundClearOfSolids(*world, at, [](const Vec3&) { return true; }));
}

TEST(SceneSolidsTest, AnAnimalBoxedInByRockStillPromotesWhereASpotIsOnlyTakenBySomeoneElse) {
    const auto world = FlatWorld();
    const Vec3 at{8.5f, world->GetTerrainHeightAt(8.5f, 8.5f), 8.5f};
    // A trunk at every metre round it: no place within reach is free of rock.
    world->set_scene_solids(std::make_shared<SceneSolids>(SolidShapes{}, [&](int x, int z) {
        std::vector<body::RockPose> poses;
        if (x != 0 || z != 0)
            return poses;
        std::uint64_t id = 1;
        // 5x5 = 25 scaled trunks covering the full 16x16 column, within kMaxSceneryPerColumn (32).
        for (const int i : {2, 5, 8, 11, 14})
            for (const int j : {2, 5, 8, 11, 14}) {
                const float px = static_cast<float>(i) + 0.5f, pz = static_cast<float>(j) + 0.5f;
                poses.push_back({id++,
                                 SceneSolids::TreeShape(0),
                                 {px, world->GetTerrainHeightAt(px, pz), pz},
                                 0,
                                 3.0f});
            }
        return poses;
    }));
    ASSERT_TRUE(RockBlocks(*world, at, 0.9f));
    ASSERT_FALSE(AnimalGroundClearOfSolids(*world, at));
    // It stays where it is, as before residents existed.
    EXPECT_EQ(AnimalPlaceOnPromotion(*world, at), at);
    EXPECT_EQ(AnimalPlaceOnPromotion(*world, at, [](const Vec3&) { return false; }), at);
    // Where a resident holds the spot and nothing free is near, it waits.
    EXPECT_FALSE(AnimalPlaceOnPromotion(*world, at, [](const Vec3&) { return true; }));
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
        if (!top)
            FAIL() << "no structure reaches the upper slab";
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
    // A single-player world that can be saved, as the client plays it.
    std::unique_ptr<GameSession> OpenSavable(const char* name) {
        auto game = std::make_unique<GameSession>();
        game->SetRootPath(root.root_string());
        game->SetJobSystem(&jobs);
        game->SetActiveRegionsEnabled(true);
        game->SetSceneSolidSource(WorldSceneSolids({}));
        std::string error;
        if (!game->RegisterPlayModules(error))
            throw std::runtime_error(error);
        if (!game->CreateWorld(name, "1337", "default"))
            throw std::runtime_error(game->GetWorldOpenError());
        return game;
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

    static std::uint64_t LaunchCrate(Peer& peer, const Tree& tree) {
        const auto kinds = InstalledPropKinds(LUMINUMBRA_SOURCE_ROOT);
        const auto* crate = kinds ? kinds->Find(PropKindKey("engine_crate")) : nullptr;
        if (!crate)
            throw std::runtime_error("Missing crate kind");
        const glm::dvec3 hand(tree.at.x, tree.at.y, tree.at.z - 3);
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
        return site.id;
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
    const auto thrown = [&](Peer& peer) {
        LaunchCrate(peer, tree);
        auto& props = *peer.session->Props();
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

std::shared_ptr<SceneSolids> PlantsOnly(const SHIELD_WorldSystem&) {
    return std::make_shared<SceneSolids>(SolidShapes{}, Bare);
}

TEST_F(SolidSessionTest, ACrateInFlightReopensOnlyForNearbyGrowthOrFelling) {
    struct Flight final : PropListener {
        std::uint64_t island = 0;
        std::size_t obstacles = 0;
        glm::vec3 before{};
        void OnPropStep(const PropStepReport& step) override {
            island = step.island;
            obstacles = step.scene.obstacles.size();
            ASSERT_EQ(step.before.size(), 1u);
            before = step.before.begin()->second;
        }
        void OnPropDamage(const PropDamageReport&) override {}
    };
    const auto tree = Lone(*host->session);
    for (const bool fell : {false, true}) {
        Flight flight;
        auto peer = Open(PlantsOnly);
        auto& game = *peer->session;
        auto& props = *game.Props();
        auto& registry = game.GetRegistry();
        entt::entity plant = entt::null;
        if (fell)
            plant = Plant(registry, tree.at, C::PlantStage::Fruiting);
        const auto id = LaunchCrate(*peer, tree);
        props.SetListener(&flight);
        ASSERT_TRUE(Tick(*peer));
        ASSERT_EQ(props.Islands(), 1u);
        ASSERT_EQ(flight.obstacles, fell ? 1u : 0u);
        const auto original = flight.island;
        const auto motion = Support::Value(props.Find(id));
        ASSERT_GT(motion.velocity.z, 0);

        const auto next = game.GetSimulationTickCount() + 1;
        Plant(registry, tree.at + Vec3(100, 0, 0), C::PlantStage::Fruiting);
        ASSERT_TRUE(game.PrepareSimulationCollisions(next));
        EXPECT_EQ(props.Islands(), 1u);
        if (fell)
            registry.destroy(plant);
        else
            Plant(registry, tree.at, C::PlantStage::Fruiting);
        ASSERT_TRUE(game.PrepareSimulationCollisions(next));
        EXPECT_EQ(props.Islands(), 0u); // no stale scene for a checkpoint to capture
        EXPECT_EQ(Support::Value(props.Find(id)), motion);
        ASSERT_TRUE(Tick(*peer));
        EXPECT_NE(flight.island, original);
        EXPECT_EQ(flight.obstacles, fell ? 0u : 1u);
        EXPECT_EQ(flight.before, motion.velocity);
    }
}

TEST_F(SolidSessionTest, CapturingOnOnePeerCannotRestartAnIslandBetweenEdits) {
    struct Flight final : PropListener {
        std::uint64_t island = 0;
        void OnPropStep(const PropStepReport& step) override {
            island = step.island;
        }
        void OnPropDamage(const PropDamageReport&) override {}
    } first, second;
    const auto tree = Lone(*host->session);
    auto left = Open(PlantsOnly);
    auto right = Open(PlantsOnly);
    auto& a = *left->session;
    auto& b = *right->session;
    const auto far = tree.at + Vec3(100, 0, 0);
    const auto plant_a = Plant(a.GetRegistry(), far, C::PlantStage::Fruiting);
    const auto plant_b = Plant(b.GetRegistry(), far, C::PlantStage::Fruiting);
    const auto id = LaunchCrate(*left, tree);
    ASSERT_EQ(LaunchCrate(*right, tree), id);
    a.Props()->SetListener(&first);
    b.Props()->SetListener(&second);
    ASSERT_TRUE(Tick(*left));
    ASSERT_TRUE(Tick(*right));
    ASSERT_EQ(a.Props()->Islands(), 1u);
    ASSERT_EQ(b.Props()->Islands(), 1u);
    const auto original = first.island;
    ASSERT_NE(original, 0u);
    ASSERT_EQ(second.island, original);
    const auto move = [&](const Vec3& at) {
        Raw(a.GetRegistry()).get<C::TransformComponent>(plant_a).position = at;
        Raw(b.GetRegistry()).get<C::TransformComponent>(plant_b).position = at;
    };
    const auto revision = a.GetWorldSystem()->collision_grown_revision();
    RuntimeCheckpointReport report;
    move(tree.at);
    // Even a refused export of this transient world must leave the solver alone.
    EXPECT_FALSE(a.SaveWorldStateTo(root.path() / "pending", nullptr, true));
    EXPECT_EQ(a.GetWorldSystem()->collision_grown_revision(), revision);
    EXPECT_EQ(a.Props()->Islands(), 1u);
    EXPECT_FALSE(RuntimeCheckpoint::Capture(a, report));
    EXPECT_EQ(report.error, "Checkpoint awaits plant publication");
    EXPECT_FALSE(RuntimeCheckpoint::Capture(a, report, {.bytes = 8}));
    EXPECT_EQ(a.GetWorldSystem()->collision_grown_revision(), revision);
    EXPECT_EQ(a.Props()->Islands(), 1u);
    move(far);
    EXPECT_FALSE(RuntimeCheckpoint::Capture(a, report, {.bytes = 8}));
    EXPECT_EQ(report.error, "Checkpoint byte limit");
    ASSERT_TRUE(RuntimeCheckpoint::Capture(a, report)) << report.error;
    EXPECT_EQ(a.GetWorldSystem()->collision_grown_revision(), revision);
    for (int i = 0; i < 5; ++i) {
        first.island = second.island = 0;
        ASSERT_TRUE(Tick(*left));
        ASSERT_TRUE(Tick(*right));
        EXPECT_EQ(first.island, original);
        EXPECT_EQ(second.island, original);
        EXPECT_EQ(Support::Value(a.Props()->Find(id)), Support::Value(b.Props()->Find(id)));
        EXPECT_EQ(State(*left), State(*right));
        const auto hash = Hash(a);
        ASSERT_FALSE(hash.empty());
        EXPECT_EQ(hash, Hash(b));
    }
}

TEST_F(SolidSessionTest, ReopeningWithoutSolidsReleasesAllPlantStorage) {
    auto& game = *host->session;
    Plant(game.GetRegistry(), {4, 8, 4}, C::PlantStage::Fruiting);
    ASSERT_TRUE(game.PrepareSimulationCollisions(1));
    ASSERT_GT(game.grown_trunk_storage_bytes(), 0u);
    game.SetSceneSolidSource({});
    ASSERT_TRUE(game.CreateTransientWorld("Empty", "1337", "default"));
    EXPECT_EQ(game.grown_trunk_storage_bytes(), 0u);
}

TEST_F(SolidSessionTest, HostsShareOneEntryScanAcrossFramesRosterAndReadOnlyHooks) {
    auto peer = Open(PlantsOnly);
    auto& game = *peer->session;
    ASSERT_TRUE(game.SimulationHostIntegrationEnabled());
    auto& registry = game.GetRegistry();
    const auto plant = Plant(registry, {4, 8, 4}, C::PlantStage::Fruiting);
    unsigned calls = 0;
    game.SetBodyTickHooks({.before = [&](std::uint64_t) { ++calls; },
                           .after = [&](std::uint64_t) { ++calls; },
                           .reads_plants_only = true});
    const auto before = game.grown_trunk_work().scans;
    constexpr auto frame = std::numeric_limits<std::uint64_t>::max();
    ASSERT_TRUE(game.PrepareSimulationCollisions(frame));
    ASSERT_TRUE(game.PrepareSimulationCollisions(frame));
    EXPECT_EQ(game.grown_trunk_work().scans, before);
    {
        const GameSession::PlantCollisionScope admission(game);
        ASSERT_TRUE(game.PreparePlantCollisions());
        ASSERT_TRUE(Column(game, 0, 0));
        Luminumbra::Net::SessionTickRecord record;
        record.tick = 1;
        record.events.push_back(Support::Arrival(1, Support::StandingEye(game, 100, 100)));
        ASSERT_TRUE(peer->players.Apply(game, peer->avatars, record));
        ASSERT_TRUE(game.PrepareSimulationCollisions(record.tick));
        EXPECT_EQ(game.grown_trunk_work().scans, before + 1);
        ASSERT_EQ(game.TickSimulation(game.GetSimulationClock().fixed_dt()), 1u);
        ASSERT_FALSE(game.GetRegionSchedulerFault());
    }
    EXPECT_EQ(calls, 2u);
    EXPECT_EQ(game.grown_trunk_work().scans, before + 2); // admission and foliage
    game.SetBodyTickHooks({});
    WorldSessionHost server(game, peer->avatars, peer->players, {});
    const GameSession::PlantCollisionScope admission(game);
    ASSERT_TRUE(server.Open());
    ASSERT_TRUE(game.PrepareSimulationCollisions(2));
    EXPECT_EQ(game.grown_trunk_work().scans, before + 3);
    registry.patch<C::TransformComponent>(plant, [](auto& t) { t.position.x = 36; });
    ASSERT_TRUE(game.PrepareSimulationCollisions(2));
    EXPECT_TRUE(Column(game, 2, 0));
    EXPECT_EQ(game.grown_trunk_work().scans, before + 3);
    Raw(game.GetRegistry()).get<C::TransformComponent>(plant).position.x = 20;
    ASSERT_TRUE(game.PrepareSimulationCollisions(2));
    EXPECT_FALSE(Column(game, 0, 0));
    EXPECT_TRUE(Column(game, 1, 0));
    EXPECT_FALSE(Column(game, 2, 0));
    EXPECT_EQ(game.grown_trunk_work().scans, before + 4);
    ASSERT_EQ(game.TickSimulation(game.GetSimulationClock().fixed_dt()), 1u);
    ASSERT_FALSE(game.GetRegionSchedulerFault());
    server.Close();
    EXPECT_EQ(game.grown_trunk_work().scans, before + 5);
}

TEST_F(SolidSessionTest, GrowthReachesCompletionAndRaycastsAtPublication) {
    bool seen = false;
    auto peer = Open(PlantsOnly);
    auto& game = *peer->session;
    SessionModule module;
    module.reports_plant_edits = true;
    module.tasks.push_back({.id = "check.trunk",
                            .phase = "Completion",
                            .after = {"danger.complete"},
                            .state = &seen,
                            .run = [](void* state, const SessionTaskContext& context) {
                                const auto column = Column(context.session, 0, 0);
                                *static_cast<bool*>(state) = column != nullptr;
                            }});
    ASSERT_EQ(game.RegisterModule("check", std::move(module)), SessionModuleResult::Ok);
    auto& registry = game.GetRegistry();
    const Vec3 at{4, game.GetWorldSystem()->GetTerrainHeightAt(4, 4) + 10, 4};
    const auto plant = Plant(registry, at, C::PlantStage::Juvenile);
    Raw(registry).get<C::PlantGrowthComponent>(plant).growth_points =
        F::StageThreshold(static_cast<std::uint8_t>(C::PlantStage::Flowering));
    ASSERT_TRUE(game.SetHostSimulationAnchors(std::array{at}));
    const auto publications = game.GetFoliageRegistryPublications();
    ASSERT_TRUE(game.PrepareSimulationCollisions(std::numeric_limits<std::uint64_t>::max()));
    ASSERT_TRUE(game.PrepareSimulationCollisions(1));
    ASSERT_TRUE(game.PrepareSimulationCollisions(1));
    const auto old = game.ReserveBodyView(1, std::array{body::OwnerRequest{1, at}});
    ASSERT_TRUE(old.ok());
    ASSERT_EQ(game.FreezeBodyView(), body::Refusal::None);
    ASSERT_TRUE(game.BodyCollisionView());
    auto& physics = *game.GetPhysicsSystem();
    ASSERT_FALSE(Column(game, 0, 0));
    ASSERT_FALSE(HitsTrunk(physics, at));
    const auto before = game.grown_trunk_work().scans;
    ASSERT_EQ(game.TickSimulation(game.GetSimulationClock().fixed_dt()), 1u);
    ASSERT_FALSE(game.GetRegionSchedulerFault());
    EXPECT_EQ(game.GetFoliageRegistryPublications(), publications + 1);
    EXPECT_EQ(registry.get<C::PlantGrowthComponent>(plant).stage,
              static_cast<std::uint8_t>(C::PlantStage::Fruiting));
    EXPECT_TRUE(seen);
    EXPECT_TRUE(Column(game, 0, 0));
    // One scan for the escaped registry at tick entry and one for raw foliage writes.
    EXPECT_EQ(game.grown_trunk_work().scans, before + 2);
    EXPECT_EQ(game.BodyCollisionView(), nullptr);
    EXPECT_EQ(game.BodyMediumView(), nullptr);
    EXPECT_FALSE(physics.collision_lease_valid(old.lease));
    EXPECT_TRUE(physics.simulation_collisions_ready());
    EXPECT_TRUE(HitsTrunk(physics, at));

    // Completion also changes live plants when a burnt stem resprouts.
    auto& fuel = registry.get_or_emplace<C::CombustibleComponent>(plant);
    fuel.set_state(C::BurnState::Burnt);
    fuel.burn_ticks_remaining = 1;
    ASSERT_EQ(game.TickSimulation(game.GetSimulationClock().fixed_dt()), 1u);
    ASSERT_FALSE(game.GetRegionSchedulerFault());
    EXPECT_EQ(registry.get<C::PlantGrowthComponent>(plant).stage,
              static_cast<std::uint8_t>(C::PlantStage::Seed));
    EXPECT_FALSE(seen);
    EXPECT_FALSE(Column(game, 0, 0));
    EXPECT_FALSE(HitsTrunk(physics, at));
    EXPECT_EQ(game.grown_trunk_work().scans, before + 4);
}

TEST_F(SolidSessionTest, APerennialHarvestSignalsItsEditAndReachesPreflight) {
    GrownTrunkTracker tracker;
    auto peer = Open(PlantsOnly);
    auto& game = *peer->session;
    auto& registry = game.GetRegistry();
    tracker.Observe(registry);
    SceneSolids tracked({}, Bare);
    const auto plant = Plant(registry, {4, 8, 4}, C::PlantStage::Fruiting);
    registry.emplace<C::CropLifecycleComponent>(plant).perennial = true;
    tracker.Flush(registry, tracked);
    ASSERT_TRUE(tracked.has_grown(0, 0));
    ASSERT_TRUE(game.PrepareSimulationCollisions(1));
    ASSERT_TRUE(Column(game, 0, 0));
    const auto before = game.grown_trunk_work().scans;
    F::FarmingController farm;
    ASSERT_TRUE(farm.Harvest(registry, plant).harvestable);
    ASSERT_TRUE(registry.valid(plant));
    tracker.Flush(registry, tracked);
    EXPECT_FALSE(tracked.has_grown(0, 0));
    EXPECT_EQ(tracker.work().scans, 1u);
    ASSERT_TRUE(game.PrepareSimulationCollisions(1));
    EXPECT_FALSE(Column(game, 0, 0));
    EXPECT_EQ(game.grown_trunk_work().scans, before + 1);
}

TEST_F(SolidSessionTest, RawMovesReachPreflightAndTheVeryNextCompletionConsumer) {
    struct Move {
        entt::entity plant = entt::null;
        Vec3 from{};
        Vec3 to{};
        bool observed = false;
    } move;
    auto peer = Open(PlantsOnly);
    auto& game = *peer->session;
    auto& registry = game.GetRegistry();
    const Vec3 at{4, game.GetWorldSystem()->GetTerrainHeightAt(4, 4) + 30, 4};
    move.plant = Plant(registry, at, C::PlantStage::Fruiting);
    move.from = at + Vec3(5, 0, 0);
    move.to = at + Vec3(16, 0, 0);
    ASSERT_TRUE(game.SetHostSimulationAnchors(std::array{at}));
    ASSERT_TRUE(Tick(*peer));
    auto& physics = *game.GetPhysicsSystem();
    ASSERT_TRUE(HitsTrunk(physics, at));
    ASSERT_TRUE(game.PrepareSimulationCollisions(2));
    const auto steps = physics.solver_steps();
    Raw(registry).get<C::TransformComponent>(move.plant).position = move.from;
    ASSERT_TRUE(game.PrepareSimulationCollisions(2));
    EXPECT_EQ(physics.solver_steps(), steps);
    EXPECT_FALSE(HitsTrunk(physics, at));
    EXPECT_TRUE(HitsTrunk(physics, move.from));

    SessionModule module;
    module.tasks = {{.id = "move.write",
                     .phase = "Completion",
                     .after = {"terrain.destruction"},
                     .state = &move,
                     .run =
                         [](void* state, const SessionTaskContext& context) {
                             const auto& edit = *static_cast<Move*>(state);
                             context.registry.get<C::TransformComponent>(edit.plant).position =
                                 edit.to;
                         }},
                    {.id = "move.read",
                     .phase = "Completion",
                     .after = {"move.write"},
                     .state = &move,
                     .run = [](void* state, const SessionTaskContext& context) {
                         auto& edit = *static_cast<Move*>(state);
                         const auto& solver = *context.session.GetPhysicsSystem();
                         edit.observed =
                             !Column(context.session, 0, 0) && Column(context.session, 1, 0) &&
                             !HitsTrunk(solver, edit.from) && HitsTrunk(solver, edit.to);
                     }}};
    ASSERT_EQ(game.RegisterModule("move", std::move(module)), SessionModuleResult::Ok);
    ASSERT_TRUE(Tick(*peer));
    EXPECT_TRUE(move.observed);
    ASSERT_TRUE(game.PrepareSimulationCollisions(3));
    EXPECT_FALSE(HitsTrunk(physics, move.from));
    EXPECT_TRUE(HitsTrunk(physics, move.to));
}

TEST_F(SolidSessionTest, DistantGrowthPreservesSubmergedDepthAndNeeds) {
    struct Lake final : body::MediumProvider {
        body::WaterSample Water(const glm::vec3& position) const override {
            return {body::FieldStatus::Present, position.y + 2.0f, {0, 0}};
        }
        body::WindSample Wind(const glm::vec3&) const override {
            return {body::FieldStatus::Present, {0, 0}};
        }
    } lake;
    auto unchanged = Open(PlantsOnly);
    auto growing = Open(PlantsOnly);
    auto& changed = *growing->session;
    Plant(unchanged->session->GetRegistry(), {4, 8, 4}, C::PlantStage::Juvenile);
    const auto plant = Plant(changed.GetRegistry(), {4, 8, 4}, C::PlantStage::Juvenile);
    changed.GetSimulationEventBus().subscribe([&](const auto& event) {
        if (event.topic == "grow")
            Raw(changed.GetRegistry()).get<C::PlantGrowthComponent>(plant).stage =
                static_cast<std::uint8_t>(C::PlantStage::Fruiting);
    });
    changed.GetSimulationEventBus().publish(1, "grow", "");
    const auto key = SessionBodyKey(1);
    for (auto* peer : {unchanged.get(), growing.get()}) {
        auto& game = *peer->session;
        game.SetBodyTickHooks(
            {.before =
                 [&](std::uint64_t) { EXPECT_EQ(game.FreezeBodyView(&lake), body::Refusal::None); },
             .after = {}});
        ASSERT_TRUE(Tick(*peer, {Support::Arrival(1, Support::StandingEye(game, 100, 100))}));
        game.SetBodyTickHooks({});
        ASSERT_GT(game.BodyWaterDepth(key), 1.0f);
        const auto* person = game.Needs()->Find(key.id);
        ASSERT_TRUE(person);
        EXPECT_GE(person->needs.wetness, BodyNeedsTuning{}.water_wet_per_tick);
    }
    EXPECT_FALSE(Column(*unchanged->session, 0, 0));
    ASSERT_TRUE(Column(changed, 0, 0));
    EXPECT_EQ(changed.BodyMediumView(), nullptr);
    EXPECT_EQ(changed.BodyWaterDepth(key), unchanged->session->BodyWaterDepth(key));
    EXPECT_EQ(changed.Needs()->Find(key.id)->needs,
              unchanged->session->Needs()->Find(key.id)->needs);
}

TEST_F(SolidSessionTest, AThrowingCallbackPublishesItsLastLiveEdit) {
    auto peer = Open(PlantsOnly);
    auto& game = *peer->session;
    auto& registry = game.GetRegistry();
    const Vec3 at{4, game.GetWorldSystem()->GetTerrainHeightAt(4, 4) + 10, 4};
    const auto plant = Plant(registry, at, C::PlantStage::Fruiting);
    ASSERT_TRUE(game.SetHostSimulationAnchors(std::array{at}));
    ASSERT_TRUE(game.PrepareSimulationCollisions(1));
    ASSERT_TRUE(HitsTrunk(*game.GetPhysicsSystem(), at));
    game.GetSimulationEventBus().subscribe([&](const auto& event) {
        if (event.topic == "fell") {
            Raw(registry).get<C::PlantGrowthComponent>(plant).stage =
                static_cast<std::uint8_t>(C::PlantStage::Seed);
            throw std::runtime_error("interrupted callback");
        }
    });
    game.GetSimulationEventBus().publish(1, "fell", "");
    EXPECT_EQ(game.TickSimulation(game.GetSimulationClock().fixed_dt()), 1u);
    ASSERT_TRUE(game.GetRegionSchedulerFault());
    EXPECT_TRUE(GrownTrunks(registry).empty());
    EXPECT_FALSE(Column(game, 0, 0));
    EXPECT_FALSE(HitsTrunk(*game.GetPhysicsSystem(), at));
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
        std::ranges::sort(
            found, {}, [&](auto e) { return F::RequirePlantSimulationId(registry, e); });
        return found.at(i);
    };
    const auto compare = [&](GameSession& peer) {
        EXPECT_EQ(GrownTrunks(peer.GetRegistry()), GrownTrunks(a.GetRegistry()));
        for (int x = 0; x <= 6; ++x) {
            SCOPED_TRACE(x);
            ExpectSameColumn(Column(peer, x, 0), Column(a, x, 0));
        }
    };
    const auto same = [&] {
        for (GameSession* session : {&a, &b})
            ASSERT_NO_FATAL_FAILURE(LikeFullRebuild(*session));
        compare(b);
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
    // Reuse the slot in the same column as another plant, clear of the boulder beside it.
    const Vec3 replacement{87, world.GetTerrainHeightAt(87, 5), 5};
    const Vec3 vacancy{91, world.GetTerrainHeightAt(91, 9), 9};
    const auto eye = Support::StandingEye(a, vacancy.x, vacancy.z);
    const auto feet = eye - Vec3(0, 1.8f * 0.95f, 0);
    ASSERT_FALSE(RockBlocks(world, feet, 0.3f));
    for (auto* session : {&a, &b}) {
        auto& registry = session->GetRegistry();
        const auto tree = Plant(registry, replacement, C::PlantStage::Fruiting);
        session->GetSimulationEventBus().subscribe([session, tree, vacancy](const auto& event) {
            if (event.topic == "move")
                Raw(session->GetRegistry()).get<C::TransformComponent>(tree).position = vacancy;
        });
        session->GetSimulationEventBus().publish(session->GetSimulationTickCount() + 1, "move", "");
    }
    ASSERT_NO_FATAL_FAILURE(tick());
    const auto moved = GrownTrunks(a.GetRegistry());
    ASSERT_TRUE(
        std::ranges::any_of(moved, [&](const GrownTrunk& trunk) { return trunk.base == vacancy; }));

    // An arrival will use the spot vacated by an unreported move between ticks.
    const Vec3 shift{0, 0, 2};
    ASSERT_TRUE(RockBlocks(world, feet, 0.3f));
    ASSERT_TRUE(RockBlocks(*b.GetWorldSystem(), feet, 0.3f));
    ASSERT_FALSE(RockBlocks(world, feet + shift, 0.3f));
    const auto before_capture = Column(a, 5, 0);
    ASSERT_TRUE(before_capture);
    change([&](entt::registry& registry) {
        for (const auto entity : registry.view<const C::PlantTag, C::TransformComponent>()) {
            auto& at = registry.get<C::TransformComponent>(entity).position;
            if (at == vacancy)
                at += shift;
        }
    });
    RuntimeCheckpointReport report;
    std::string bytes, error;
    EXPECT_FALSE(RuntimeCheckpoint::Capture(a, report));
    EXPECT_EQ(report.error, "Checkpoint awaits plant publication");
    EXPECT_EQ(Column(a, 5, 0), before_capture);
    // The host opens the tick before polling for a checkpoint. The established guest
    // enters it only on receiving the record, and the newcomer starts from the snapshot.
    ASSERT_TRUE(a.PreparePlantCollisions());
    ASSERT_FALSE(RockBlocks(world, feet, 0.3f));
    ASSERT_TRUE(RockBlocks(world, feet + shift, 0.3f));
    ASSERT_TRUE(RockBlocks(*b.GetWorldSystem(), feet, 0.3f));
    const auto frozen = RuntimeCheckpoint::Capture(a, report);
    ASSERT_TRUE(frozen) << report.error;
    EXPECT_NE(Column(a, 5, 0), before_capture);
    ASSERT_NO_FATAL_FAILURE(LikeFullRebuild(a));
    ASSERT_TRUE(frozen->Encode(bytes, report)) << report.error;
    auto joined = Open(WorldSceneSolids({}), false);
    const auto world_joined =
        RuntimeCheckpoint::Restore(bytes, std::move(joined->session), root.path(), report);
    ASSERT_TRUE(world_joined) << report.error;
    auto& c = world_joined->session();
    ASSERT_FALSE(RockBlocks(*c.GetWorldSystem(), feet, 0.3f));
    ASSERT_TRUE(RockBlocks(*c.GetWorldSystem(), feet + shift, 0.3f));
    ASSERT_TRUE(joined->players.BindRestored(c, error)) << error;
    compare(c);
    ASSERT_NO_FATAL_FAILURE(LikeFullRebuild(c));
    for (int i = 0; i < 5; ++i) {
        Luminumbra::Net::SessionTickRecord record;
        record.tick = c.GetSimulationTickCount() + 1;
        if (i == 0)
            record.events.push_back(Support::Arrival(1, eye));
        ASSERT_TRUE(Tick(*host, record.events));
        ASSERT_TRUE(Tick(*guest, record.events));
        ASSERT_FALSE(RockBlocks(*b.GetWorldSystem(), feet, 0.3f));
        ASSERT_NO_FATAL_FAILURE(same());
        ASSERT_TRUE(Support::AdvanceSession(c, world_joined->avatars(), joined->players, record));
        const auto* arrival = c.BodyRoster().Find(SessionBodyKey(1));
        ASSERT_TRUE(arrival);
        ASSERT_TRUE(a.BodyRoster().Find(SessionBodyKey(1)));
        ASSERT_TRUE(b.BodyRoster().Find(SessionBodyKey(1)));
        EXPECT_EQ(State(*host), State(*guest));
        EXPECT_EQ(State(*host), arrival->ledger.state());
        if (i == 0) {
            EXPECT_LT(Side(State(*host), {feet, 0}), 0.1f);
        }
        compare(c);
        ASSERT_NO_FATAL_FAILURE(LikeFullRebuild(c));
        ASSERT_FALSE(Hash(c).empty());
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
    bool moved = false;
    session->GetSimulationEventBus().subscribe([&](const auto& event) {
        if (event.topic == "move") {
            Raw(registry).get<C::TransformComponent>(plants[3]).position.z = 9;
            moved = true;
        }
    });
    session->GetSimulationEventBus().publish(session->GetSimulationTickCount() + 1, "move", "");
    ASSERT_TRUE(tick(*session));
    ASSERT_TRUE(moved);
    ASSERT_NO_FATAL_FAILURE(LikeFullRebuild(*session));
    const auto standing = GrownTrunks(registry);
    EXPECT_GE(standing.size(), 2u);
    const auto saved_columns = std::array{Column(*session, 2, 0), Column(*session, 3, 0)};

    const auto save = root.path() / "plants";
    std::filesystem::create_directories(save);
    auto& position = Raw(registry).get<C::TransformComponent>(plants[3]).position;
    const auto published = position;
    position.z += 2;
    const auto spawn = session->GetMetadata().spawnPoint;
    session->SetSpawnPoint(position);
    EXPECT_EQ(session->GetMetadata().spawnPoint, spawn);
    EXPECT_FALSE(session->SaveWorldStateTo(save, nullptr, true));
    EXPECT_FALSE(session->StartAutosave());
    EXPECT_EQ(Column(*session, 3, 0), saved_columns.back());
    position = published;
    ASSERT_TRUE(session->SaveWorldStateTo(save, nullptr, true));
    // Changes after the save must not survive the load.
    registry.destroy(plants[2]);
    ASSERT_TRUE(tick(*session));
    const auto full = session->grown_trunk_work().full;
    ASSERT_TRUE(session->LoadWorldStateFrom(save)) << session->GetWorldOpenError();
    EXPECT_EQ(session->grown_trunk_work().full, full + 1);
    EXPECT_EQ(GrownTrunks(session->GetRegistry()), standing);
    ExpectSameColumn(Column(*session, 2, 0), saved_columns.front());
    ExpectSameColumn(Column(*session, 3, 0), saved_columns.back());
    ASSERT_NO_FATAL_FAILURE(LikeFullRebuild(*session));
    for (int i = 0; i < 5; ++i) {
        ASSERT_TRUE(tick(*session));
        ASSERT_NO_FATAL_FAILURE(LikeFullRebuild(*session));
    }
}

// The client edits plants between ticks, and quits, saves or moves the spawn before the next one.
// Publishing the trunks at the edit leaves nothing for those to wait on, and a save taken
// afterwards leaves the world exactly as one that was never saved.
TEST_F(SolidSessionTest, ATrunkEditPublishedAtTheEditNeverBlocksASaveOrChangesTheWorld) {
    auto saved = OpenSavable("PlantsSaved");
    auto twin = OpenSavable("PlantsTwin");
    std::vector<entt::entity> plants[2];
    const auto tick = [](GameSession& game) {
        return game.TickSimulation(game.GetSimulationClock().fixed_dt()) == 1u;
    };
    int which = 0;
    for (auto* game : {saved.get(), twin.get()}) {
        ASSERT_TRUE(tick(*game));
        for (int i = 0; i < 3; ++i) {
            const float x = 3 + 20 * static_cast<float>(i), z = 5;
            plants[which].push_back(Plant(game->GetRegistry(),
                                          {x, game->GetWorldSystem()->GetTerrainHeightAt(x, z), z},
                                          C::PlantStage::Fruiting));
        }
        ASSERT_TRUE(tick(*game));
        ASSERT_EQ(GrownTrunks(game->GetRegistry()).size(), 3u);
        ++which;
    }
    ASSERT_EQ(Hash(*saved), Hash(*twin));

    // The harvest of a plant, as the player's verb performs it, between two ticks.
    which = 0;
    for (auto* game : {saved.get(), twin.get()}) {
        F::FarmingController farm;
        ASSERT_TRUE(farm.Harvest(game->GetRegistry(), plants[which++][1]).harvestable);
        ASSERT_EQ(GrownTrunks(game->GetRegistry()).size(), 2u);
    }
    const auto save = root.path() / "plants-saved";
    std::filesystem::create_directories(save);
    const auto spawn = saved->GetMetadata().spawnPoint;
    const Vec3 elsewhere = spawn + Vec3(5, 0, 0);
    // Until the edit is published a save would be of other trunks than the world has.
    saved->SetSpawnPoint(elsewhere);
    EXPECT_EQ(saved->GetMetadata().spawnPoint, spawn);
    EXPECT_FALSE(saved->SaveWorldStateTo(save, nullptr, true));

    ASSERT_TRUE(saved->PreparePlantCollisions());
    ASSERT_TRUE(twin->PreparePlantCollisions());
    saved->SetSpawnPoint(elsewhere);
    twin->SetSpawnPoint(elsewhere);
    EXPECT_EQ(saved->GetMetadata().spawnPoint, elsewhere);
    ASSERT_TRUE(saved->SaveWorldStateTo(save, nullptr, true));
    for (int i = 0; i < 6; ++i) {
        ASSERT_TRUE(tick(*saved));
        ASSERT_TRUE(tick(*twin));
        ASSERT_NO_FATAL_FAILURE(LikeFullRebuild(*saved));
        ASSERT_NO_FATAL_FAILURE(LikeFullRebuild(*twin));
        ASSERT_EQ(Hash(*saved), Hash(*twin)) << "tick " << i;
        for (int x = 0; x <= 3; ++x)
            ExpectSameColumn(Column(*saved, x, 0), Column(*twin, x, 0));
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
