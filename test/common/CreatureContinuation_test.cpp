#include "../support/GameSessionTestWorld.h"
#include "../support/IndexedSaveFixture.h"

#include "ai/CreaturePersistence.h"
#include "components/InstinctComponents.h"
#include "core/JobSystem.h"
#include "persistence/PlantPersistence.h"
#include "persistence/SaveTransaction.h"
#include "persistence/WorldSaveService.h"

#include <gtest/gtest.h>
#include <set>

namespace {
using namespace Luminumbra;
namespace C = Luminumbra::Components;
namespace ai = luminumbra::ai;
using world::ActiveRegionLedger;
using world::GameSession;
using world::RegionKey;

entt::entity Spawn(entt::registry& registry, std::uint64_t id, Vec3 position) {
    const auto entity = registry.create();
    registry.emplace<C::TransformComponent>(entity).position = position;
    registry.emplace<C::CreatureComponent>(entity).species_id =
        C::CreatureSpeciesId16("grovestrider");
    const auto key = ActiveRegionLedger::region_at(position);
    registry.emplace<C::CreatureRegionComponent>(entity, id, key.x, key.z, 0u);
    registry.emplace<C::CreatureCoarseComponent>(entity);
    return entity;
}

TEST(CreatureContinuation, PersistentProjectionIgnoresHandlesAndCoversReferencesAndCooldown) {
    entt::registry first, second;
    const auto a = Spawn(first, 1, {2, 0, 0});
    const auto b = Spawn(first, 2, {3, 0, 0});
    first.emplace<C::SensesComponent>(a).nearest_food_source = b;
    first.emplace<C::CreatureGenomeComponent>(a);
    (void)second.create();
    const auto other_b = Spawn(second, 2, {3, 0, 0});
    const auto other_a = Spawn(second, 1, {2, 0, 0});
    auto& senses = second.emplace<C::SensesComponent>(other_a);
    senses.nearest_food_source = other_b;
    auto& genome = second.emplace<C::CreatureGenomeComponent>(other_a);
    const auto baseline = ai::ComputeEcologySubHash(first);
    EXPECT_EQ(baseline, ai::ComputeEcologySubHash(second));
    auto& target = first.get<C::SensesComponent>(a).nearest_food_source;
    target = entt::null;
    EXPECT_NE(baseline, ai::ComputeEcologySubHash(first));
    target = b;
    first.get<C::CreatureGenomeComponent>(a).reproduce_cooldown = 7;
    EXPECT_NE(baseline, ai::ComputeEcologySubHash(first));
    genome.reproduce_cooldown = 7;
    EXPECT_EQ(ai::ComputeEcologySubHash(first), ai::ComputeEcologySubHash(second));
    first.emplace<ai::ReproductionBorn>(a);
    EXPECT_NE(ai::ComputeEcologySubHash(first), ai::ComputeEcologySubHash(second));
    second.emplace<ai::ReproductionBorn>(other_a);
    first.get<C::CreatureRegionComponent>(a).persistent_id = 3;
    EXPECT_NE(ai::ComputeEcologySubHash(first), ai::ComputeEcologySubHash(second));
}

class CreatureRegionTest : public testing::Test {
protected:
    TestSupport::HeadlessRoot root;
    JobSystem jobs;
    GameSession session;
    const RegionKey owner{10, -3};
    void Configure(GameSession& game) {
        game.SetRootPath(root.root_string());
        game.SetJobSystem(&jobs);
        game.SetActiveRegionsEnabled(true);
        game.SetRegionSchedulerConfig({.work_limit = 0, .hold_ticks = 8, .reduced_shift = 4});
        game.SetAetherStateEnabled(false);
        game.SetWeatherRainEnabled(false);
        game.SetReplicatedSimulationAnchors({});
    }

    void SetUp() override {
        jobs.startup(1);
        const auto species = root.path() / "data/common/creatures/species";
        std::filesystem::create_directories(species);
        std::filesystem::copy_file(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                                       "data/common/creatures/species/grovestrider.json",
                                   species / "grovestrider.json");
        Configure(session);
        ASSERT_TRUE(session.CreateWorld("Creature retention", "1337", "default"));
        const auto save = session.GetWorldSaveDir();
        auto ledger = session.GetActiveRegionLedger();
        ASSERT_TRUE(ledger.reserve_persistent_ids(3));
        ledger.activate_owned(owner, world::WorldClock{});
        // A due tick creates ambient pages, which independently retain the region.
        // Use a real reduced-cadence interval spanning the retention boundary.
        const auto threshold = ActiveRegionLedger::kIdleEvictionTicks;
        ledger.schedule(world::WorldClock(threshold - 10), std::span<const Vec3>{});
        const std::array pressure{world::RegionWork{owner, 1}};
        for (auto tick = threshold - 9; tick < threshold - 1; ++tick)
            ledger.schedule(world::WorldClock(tick), std::span<const Vec3>{}, pressure);
        ASSERT_EQ(ledger.records().at(owner).state, world::RegionState::Reduced);
        const world::WorldClock before(threshold - 1);
        ledger.schedule(before, std::span<const Vec3>{});
        auto metadata =
            nlohmann::json::parse(TestSupport::ReadClockTestFile(save / "world_info.json"));
        before.write_metadata(metadata);
        // The reserved creature identities advance the shared allocator, so the plant
        // roster must publish the same cursor with the ledger or admission refuses it.
        const auto plants = luminumbra::foliage::BuildPlantEntitySnapshot(
            entt::registry{}, ledger.next_persistent_id());
        ASSERT_TRUE(Luminumbra::Test::PublishIndexedSave(save, [&] {
            return Persistence::WorldSaveService::save_plant_entities(plants, save) &&
                   Persistence::WorldSaveService::save_metadata_and_active_regions(
                       metadata.dump(), ledger, save);
        }));
        ASSERT_TRUE(session.LoadWorldStateFrom(save)) << session.GetWorldOpenError();
        auto& registry = session.GetRegistry();
        Spawn(registry, 1, {5200, 0, -1500});
        Spawn(registry, 2, {5210, 0, -1500});
    }
    void Tick(GameSession& game) {
        game.SetReplicatedSimulationAnchors({});
        ASSERT_EQ(game.TickSimulation(game.GetSimulationClock().fixed_dt()), 1u);
        if (const auto& fault = game.GetRegionSchedulerFault())
            FAIL() << fault->message;
    }
};

TEST_F(CreatureRegionTest, LastOwnerReleasesOtherwiseIdleRegionAfterReload) {
    ASSERT_NO_FATAL_FAILURE(Tick(session));
    const auto& records = session.GetActiveRegionLedger().records();
    ASSERT_TRUE(records.contains(owner));
    EXPECT_TRUE(records.at(owner).populated);
    EXPECT_FALSE(records.at(owner).edited || records.at(owner).pinned);
    EXPECT_EQ(records.at(owner).last_proximity, 0u);
    EXPECT_EQ(records.at(owner).water_cursor, 0u);
    ASSERT_TRUE(session.SaveWorldState());
    GameSession reopened;
    Configure(reopened);
    ASSERT_TRUE(reopened.LoadWorld(session.GetMetadata().worldId)) << reopened.GetWorldOpenError();
    ASSERT_TRUE(reopened.LoadWorldState()) << reopened.GetWorldOpenError();
    auto& registry = reopened.GetRegistry();
    auto creatures = registry.view<C::CreatureComponent>();
    ASSERT_EQ(creatures.size(), 2u);
    std::set<std::uint64_t> ids;
    for (const auto entity : creatures)
        ids.insert(registry.get<C::CreatureRegionComponent>(entity).persistent_id);
    EXPECT_EQ(ids, (std::set<std::uint64_t>{1, 2}));
    EXPECT_EQ(reopened.GetActiveRegionLedger().next_persistent_id(), 3u);
    registry.destroy(*creatures.begin());
    ASSERT_NO_FATAL_FAILURE(Tick(reopened));
    const auto& restored = reopened.GetActiveRegionLedger().records();
    ASSERT_TRUE(restored.contains(owner));
    EXPECT_TRUE(restored.at(owner).populated);
    ASSERT_FALSE(reopened.GetFieldPages().owns_region(owner));
    ASSERT_FALSE(reopened.GetGroundObjects().owns_region(owner));
    ASSERT_FALSE(reopened.GetActiveRegionLedger().completed_work().contains(owner));
    ASSERT_FALSE(reopened.GetActiveRegionLedger().energy_ages().contains(owner));
    ASSERT_FALSE(reopened.GetActiveRegionLedger().water_debts().contains(owner));
    registry.destroy(*creatures.begin());
    ASSERT_NO_FATAL_FAILURE(Tick(reopened));
    EXPECT_FALSE(restored.contains(owner));
    EXPECT_EQ(reopened.GetRegionSchedule().evicted, (std::vector<RegionKey>{owner}));
    ASSERT_TRUE(reopened.SaveWorldState());
    EXPECT_FALSE(std::filesystem::exists(reopened.GetWorldSaveDir() / ai::kCreaturePath));
    ASSERT_TRUE(reopened.LoadWorldState()) << reopened.GetWorldOpenError();
    EXPECT_TRUE(registry.view<C::CreatureComponent>().empty());
    EXPECT_FALSE(reopened.GetActiveRegionLedger().records().contains(owner));
}

TEST_F(CreatureRegionTest, UnadmittedLiveCreaturesStillProtectTheirLocation) {
    auto& registry = session.GetRegistry();
    registry.clear<C::CreatureRegionComponent>();
    registry.clear<C::CreatureCoarseComponent>();
    ASSERT_NO_FATAL_FAILURE(Tick(session));
    const auto& records = session.GetActiveRegionLedger().records();
    ASSERT_TRUE(records.contains(owner));
    EXPECT_FALSE(records.at(owner).populated);
}

TEST_F(CreatureRegionTest, AbortedOuterSaveRestoresRosterAndIndex) {
    ASSERT_TRUE(session.SaveWorldState());
    const auto directory = session.GetWorldSaveDir();
    const auto path = directory / ai::kCreaturePath;
    const auto original = TestSupport::ReadClockTestFile(path);
    const auto hash = ai::ComputeEcologySubHash(session.GetRegistry());
    auto& registry = session.GetRegistry();
    registry.destroy(*registry.view<C::CreatureComponent>().begin());
    {
        Persistence::SaveTransaction transaction(directory,
                                                 session.GetWorldClock().tick(),
                                                 {},
                                                 Persistence::WorldSaveService::member_digest);
        ASSERT_TRUE(transaction.begin(nullptr));
        ASSERT_TRUE(session.SaveWorldState());
        EXPECT_NE(original, TestSupport::ReadClockTestFile(path));
        transaction.abort(nullptr);
    }
    EXPECT_EQ(original, TestSupport::ReadClockTestFile(path));
    ASSERT_TRUE(session.LoadWorldState()) << session.GetWorldOpenError();
    EXPECT_EQ(hash, ai::ComputeEcologySubHash(registry));
}

TEST_F(CreatureRegionTest, RefusedDanglingTargetLeavesLastCheckpointIntact) {
    auto& registry = session.GetRegistry();
    auto it = registry.view<C::CreatureComponent>().begin();
    const auto actor = *it++;
    const auto target = *it;
    registry.emplace<C::SensesComponent>(actor).nearest_food_source = target;
    ASSERT_TRUE(session.SaveWorldState());
    const auto path = session.GetWorldSaveDir() / ai::kCreaturePath;
    const auto original = TestSupport::ReadClockTestFile(path);
    ASSERT_FALSE(original.empty());
    registry.destroy(target);
    EXPECT_FALSE(session.SaveWorldState());
    EXPECT_EQ(original, TestSupport::ReadClockTestFile(path));
    ASSERT_TRUE(session.LoadWorldState()) << session.GetWorldOpenError();
    ASSERT_EQ(registry.view<C::CreatureComponent>().size(), 2u);
    ASSERT_EQ(registry.view<C::SensesComponent>().size(), 1u);
    const auto restored = *registry.view<C::SensesComponent>().begin();
    const auto reference = registry.get<C::SensesComponent>(restored).nearest_food_source;
    EXPECT_NE(reference, restored);
    ASSERT_TRUE(registry.valid(reference));
    EXPECT_TRUE(registry.all_of<C::CreatureComponent>(reference));
    // The index must catch loss of the entire member before replacing live state.
    const auto before = ai::ComputeEcologySubHash(registry);
    ASSERT_TRUE(std::filesystem::remove(path));
    EXPECT_FALSE(session.LoadWorldState());
    EXPECT_EQ(ai::ComputeEcologySubHash(registry), before);
}

TEST_F(CreatureRegionTest, MovementTransfersPopulationOnlyAfterTheLastDeparture) {
    auto& registry = session.GetRegistry();
    auto it = registry.view<C::CreatureComponent>().begin();
    const auto first = *it++;
    const auto second = *it;
    const RegionKey destination{11, -3};
    registry.patch<C::TransformComponent>(first, [](auto& tf) { tf.position.x += 512; });
    ASSERT_NO_FATAL_FAILURE(Tick(session));
    const auto& records = session.GetActiveRegionLedger().records();
    ASSERT_TRUE(records.at(destination).populated);
    EXPECT_TRUE(records.at(owner).populated);
    registry.patch<C::TransformComponent>(second, [](auto& tf) { tf.position.x += 512; });
    ASSERT_NO_FATAL_FAILURE(Tick(session));
    EXPECT_TRUE(records.at(destination).populated);
    EXPECT_TRUE(!records.contains(owner) || !records.at(owner).populated);
    EXPECT_TRUE(session.SaveWorldState());
}

TEST_F(CreatureRegionTest, FreshLoadRestoresRosterBeforeFirstTick) {
    auto& registry = session.GetRegistry();
    registry.emplace<ai::ReproductionBorn>(*registry.view<C::CreatureComponent>().begin());
    ASSERT_TRUE(session.SaveWorldState());
    GameSession reopened;
    Configure(reopened);
    ASSERT_TRUE(reopened.LoadWorld(session.GetMetadata().worldId)) << reopened.GetWorldOpenError();
    EXPECT_EQ(reopened.GetRegistry().view<C::CreatureComponent>().size(), 2u);
    EXPECT_EQ(reopened.GetRegistry().view<ai::ReproductionBorn>().size(), 1u);
    EXPECT_EQ(ai::ComputeEcologySubHash(reopened.GetRegistry()),
              ai::ComputeEcologySubHash(session.GetRegistry()));
}
} // namespace
