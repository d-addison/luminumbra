#include "../support/GameSessionTestWorld.h"
#include "luminumbra_common/core/FilesystemPath.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/game/ItemCatalogue.h"
#include "luminumbra_common/game/ItemDrop.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/systems/FarmingSystem.h"
#include "luminumbra_common/world/GameSession.h"

#include <cstdint>
#include <gtest/gtest.h>
#include <limits>
#include <nlohmann/json.hpp>
#include <string>

namespace {
using luminumbra::game::ItemCatalogue;
using luminumbra::game::ParseFarmingInventory;
using Luminumbra::Persistence::WorldSaveService;
using Luminumbra::TestSupport::ReadClockTestFile;
using Luminumbra::TestSupport::SessionWorldHash;
using Luminumbra::world::GameSession;

TEST(SeedInventory, OnlyAnAbsentBlockGetsTheLegacyDefault) {
    int seeds = 5;
    std::string error;
    ASSERT_TRUE(ParseFarmingInventory("{}", seeds, error));
    EXPECT_EQ(seeds, 5);
    constexpr auto empty = R"({"farmingInventory":{"version":1,"seeds":0}})";
    ASSERT_TRUE(ParseFarmingInventory(empty, seeds, error));
    EXPECT_EQ(seeds, 0);
    for (const char* block : {"null",
                              R"({"version":1})",
                              R"({"version":2,"seeds":5})",
                              R"({"version":1,"seeds":true})",
                              R"({"version":1,"seeds":-1})",
                              R"({"version":1,"seeds":1.0})",
                              R"({"version":1,"seeds":18446744073709551615})",
                              R"({"version":1,"seeds":3,"extra":4})",
                              R"({"version":1,"seeds":1,"seeds":2})",
                              R"(null,"farmingInventory":{"version":1,"seeds":5})"}) {
        SCOPED_TRACE(block);
        const auto metadata = std::string(R"({"farmingInventory":)") + block + "}";
        EXPECT_FALSE(ParseFarmingInventory(metadata, seeds, error));
        EXPECT_FALSE(error.empty());
        EXPECT_EQ(seeds, 0);
    }
}

TEST(SeedInventory, HarvestAtTheLimitKeepsTheBalanceRepresentable) {
    entt::registry registry;
    const auto plant = registry.create();
    auto& growth = registry.emplace<Luminumbra::Components::PlantGrowthComponent>(plant);
    growth.stage = static_cast<std::uint8_t>(Luminumbra::Components::PlantStage::Mature);
    growth.quality = 100;
    registry.emplace<Luminumbra::Components::PlantGenomeComponent>(plant);
    luminumbra::foliage::FarmingController farming;
    farming.seeds = std::numeric_limits<int>::max();
    const auto result = farming.Harvest(registry, plant);
    ASSERT_TRUE(result.harvestable);
    ASSERT_GT(result.seeds, 0);
    EXPECT_EQ(farming.seeds, std::numeric_limits<int>::max());
}

class ItemDropTest : public testing::Test {
protected:
    void SetUp() override {
        jobs.startup(1);
        Configure(live);
        std::string error;
        const auto source = Luminumbra::Filesystem::PathFromUtf8(LUMINUMBRA_SOURCE_ROOT);
        live.SetItems(ItemCatalogue::Installed(source, error));
        ASSERT_NE(live.Items(), nullptr) << error;
    }

    void Configure(GameSession& session) {
        session.SetRootPath(root.root_string());
        session.SetJobSystem(&jobs);
        session.SetActiveRegionsEnabled(true);
        session.SetWaterHighResEnabled(false);
        session.SetWeatherRainEnabled(false);
    }

    std::uint64_t Drop() {
        return live.DropFarmingSeed({320, 12, 320}, {3, 0, 4});
    }

    Luminumbra::TestSupport::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    GameSession live;
};

TEST_F(ItemDropTest, OnlySuccessfulSpawnsSpendSeedsAndBothSurviveReload) {
    ASSERT_TRUE(live.CreateWorld("Seed drops", "1337", "default"));
    const auto* seed = live.Items()->FindByName("farming-seed");
    ASSERT_NE(seed, nullptr);
    const auto hash = SessionWorldHash(live);
    live.GetFarmingController().seeds = 1;
    EXPECT_EQ(SessionWorldHash(live), hash);
    EXPECT_EQ(live.DropFarmingSeed({320, 12, 320}, {0, 1, 0}), 0u);
    EXPECT_EQ(live.DropFarmingSeed({1e9f, 0, 0}, {1, 0, 0}), 0u);
    EXPECT_EQ(live.GetFarmingController().seeds, 1);
    const auto id = Drop();
    ASSERT_NE(id, 0u);
    ASSERT_TRUE(live.SaveWorldState());
    const auto world = live.GetMetadata().worldId;
    live.GetFarmingController().seeds = 5;
    ASSERT_TRUE(live.LoadWorld(world)) << live.GetWorldOpenError();
    EXPECT_EQ(live.GetFarmingController().seeds, 0);
    EXPECT_EQ(Drop(), 0u);
    ASSERT_EQ(live.GetGroundObjects().size(), 1u);
    const auto* object = live.GetGroundObjects().find(id);
    ASSERT_NE(object, nullptr);
    EXPECT_EQ(object->type, seed->type);
    EXPECT_EQ(object->payload, seed->payload);
    EXPECT_EQ(object->despawn_after, seed->despawn_after);
    EXPECT_EQ(object->x_mm, 320600);
    EXPECT_EQ(object->z_mm, 320800);
}

TEST_F(ItemDropTest, UnknownTypesCannotConsumeIdsOrPoisonTheNextSave) {
    ASSERT_TRUE(live.CreateWorld("Catalogue admission", "1337", "default"));
    ASSERT_EQ(live.Items()->FindByType(7), nullptr);
    const auto cursor = live.GetActiveRegionLedger().next_persistent_id();
    EXPECT_EQ(live.SpawnGroundObject(7, {320, 12, 320}, 0, 0), 0u);
    EXPECT_EQ(live.GetActiveRegionLedger().next_persistent_id(), cursor);
    const auto id = Drop();
    ASSERT_NE(id, 0u);
    const auto item = live.TakeGroundObject(id);
    if (!item)
        FAIL() << "Expected a ground item";
    auto unknown = *item;
    unknown.type = 7;
    EXPECT_FALSE(live.ReturnGroundObject(unknown));
    EXPECT_FALSE(live.RestGroundObject(unknown));
    ASSERT_EQ(live.GetGroundObjects().find(id), nullptr);
    ASSERT_TRUE(live.ReturnGroundObject(*item));
    ASSERT_TRUE(live.SaveWorldState());
    const auto world = live.GetMetadata().worldId;
    ASSERT_TRUE(live.LoadWorld(world)) << live.GetWorldOpenError();
    ASSERT_NE(live.GetGroundObjects().find(id), nullptr);
    EXPECT_EQ(live.GetGroundObjects().find(id)->type, item->type);
    EXPECT_EQ(live.GetFarmingController().seeds, 4);
}

TEST_F(ItemDropTest, LegacyLoadReplacesTheLiveBalanceAndStampsTheNextSave) {
    GameSession legacy;
    Configure(legacy);
    ASSERT_TRUE(legacy.CreateWorld("Legacy seeds", "1337", "default"));
    ASSERT_TRUE(legacy.SaveWorldState());
    const auto path = legacy.GetWorldSaveDir() / "world_info.json";
    ASSERT_FALSE(nlohmann::json::parse(ReadClockTestFile(path)).contains("farmingInventory"));
    ASSERT_TRUE(live.CreateWorld("Another world", "42", "default"));
    ASSERT_NE(Drop(), 0u);
    ASSERT_TRUE(live.LoadWorld(legacy.GetMetadata().worldId)) << live.GetWorldOpenError();
    EXPECT_EQ(live.GetFarmingController().seeds, 5);
    ASSERT_TRUE(live.SaveWorld());
    const auto saved = nlohmann::json::parse(ReadClockTestFile(path));
    EXPECT_EQ(saved.at("farmingInventory"), (nlohmann::json{{"version", 1}, {"seeds", 5}}));
}

TEST_F(ItemDropTest, RefusedCandidatesLeaveTheLiveWorldAbleToDropAndSave) {
    ASSERT_TRUE(live.CreateWorld("Live seeds", "1337", "default"));
    const auto world = live.GetMetadata().worldId;
    ASSERT_NE(Drop(), 0u);
    const auto before = live.GetGroundObjects().serialize();
    GameSession candidate;
    Configure(candidate);
    ASSERT_TRUE(candidate.CreateWorld("Bad seeds", "42", "default"));
    ASSERT_TRUE(candidate.SaveWorldState());
    const auto dir = candidate.GetWorldSaveDir();
    auto metadata = nlohmann::json::parse(ReadClockTestFile(dir / "world_info.json"));
    metadata["farmingInventory"] = {{"version", 1}, {"seeds", -1}};
    ASSERT_TRUE(WorldSaveService::write_member_bytes(dir, "world_info.json", metadata.dump()));
    ASSERT_TRUE(WorldSaveService::validate_save(dir));
    EXPECT_FALSE(live.LoadWorld(candidate.GetMetadata().worldId));
    EXPECT_NE(live.GetWorldOpenError().find("farming inventory"), std::string::npos);
    EXPECT_FALSE(live.LoadWorldStateFrom(dir));
    EXPECT_EQ(live.GetFarmingController().seeds, 4);
    EXPECT_EQ(live.GetGroundObjects().serialize(), before);

    ASSERT_TRUE(candidate.CreateWorld("Unknown item", "43", "default"));
    ASSERT_EQ(live.Items()->FindByType(7), nullptr);
    ASSERT_NE(candidate.SpawnGroundObject(7, {320, 12, 320}, 0, 0), 0u);
    ASSERT_TRUE(candidate.SaveWorldState());
    EXPECT_FALSE(live.LoadWorld(candidate.GetMetadata().worldId));
    EXPECT_NE(live.GetWorldOpenError().find("Unknown item type"), std::string::npos);
    EXPECT_FALSE(live.LoadWorldStateFrom(candidate.GetWorldSaveDir()));
    EXPECT_EQ(live.GetMetadata().worldId, world);
    EXPECT_EQ(live.GetGroundObjects().serialize(), before);
    ASSERT_NE(Drop(), 0u);
    EXPECT_EQ(live.GetFarmingController().seeds, 3);
    EXPECT_TRUE(live.SaveWorldState());
}
} // namespace
