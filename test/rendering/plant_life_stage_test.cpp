#include "luminumbra_common/foliage/PlantLifeStage.h"
#include "luminumbra_common/persistence/PlantPersistence.h"
#include "luminumbra_common/systems/FarmingSystem.h"
#include "luminumbra_common/systems/PlantGrowthSystem.h"
#include "luminumbra_common/world/ActiveRegionLedger.h"

#include <gtest/gtest.h>

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>

namespace {
namespace C = Luminumbra::Components;
namespace F = luminumbra::foliage;
using F::LifeStage;
using Luminumbra::world::PlantCondition;

const std::filesystem::path root = LUMINUMBRA_SOURCE_ROOT;

nlohmann::json ShippedTable() {
    std::ifstream in(root / "data/common/foliage/scatter_set.json");
    return nlohmann::json::parse(in).at("plant_visual").at("life_stages");
}

F::LifeStageRules Shipped() {
    F::LifeStageRules rules;
    std::string error;
    EXPECT_TRUE(F::ParseLifeStageRules(ShippedTable(), rules, error)) << error;
    return rules;
}

constexpr auto kFruiting = static_cast<std::uint8_t>(C::PlantStage::Fruiting);

F::LifeStageInputs
Crop(const C::CropLifecycleComponent& crop, std::uint8_t stage, std::uint16_t species = 1) {
    F::LifeStageInputs in;
    in.species = species;
    in.simStage = stage;
    in.crop = &crop;
    return in;
}

TEST(PlantLifeStage, EverySimulationStageHasOneLifeStage) {
    const auto rules = Shipped();
    const LifeStage expected[] = {LifeStage::Sprout,
                                  LifeStage::Sprout,
                                  LifeStage::Young,
                                  LifeStage::Adult,
                                  LifeStage::Adult,
                                  LifeStage::Adult};
    for (std::uint8_t stage = 0; stage < C::kPlantStageCount; ++stage) {
        F::LifeStageInputs in;
        in.simStage = stage;
        EXPECT_EQ(F::LifeStageOf(rules, in), expected[stage]) << int(stage);
    }
    // A stage past the end of the table is held at the last row, never read out of range.
    F::LifeStageInputs in;
    in.simStage = 200;
    EXPECT_EQ(F::LifeStageOf(rules, in), LifeStage::Adult);
}

TEST(PlantLifeStage, ACropTurnsOldNearTheEndOfItsRipeLifespanAndNotBefore) {
    const auto rules = Shipped();
    C::CropLifecycleComponent crop;
    crop.lifespan_ticks = 1000;
    crop.ripe_ticks = 749;
    EXPECT_EQ(F::LifeStageOf(rules, Crop(crop, kFruiting)), LifeStage::Adult);
    crop.ripe_ticks = 750;
    EXPECT_EQ(F::LifeStageOf(rules, Crop(crop, kFruiting)), LifeStage::Old);
    // The counter only means something at the terminal stage.
    EXPECT_EQ(F::LifeStageOf(rules, Crop(crop, kFruiting - 1)), LifeStage::Adult);
    // A perennial that reset to a vegetative stage grows again from the start.
    crop.ripe_ticks = 0;
    EXPECT_EQ(F::LifeStageOf(rules, Crop(crop, static_cast<std::uint8_t>(C::PlantStage::Sprout))),
              LifeStage::Sprout);
}

TEST(PlantLifeStage, MortalAgeAndTheDeathFlagDecideOldAndDead) {
    const auto rules = Shipped();
    C::MortalComponent mortal;
    mortal.lifespan_ticks = 2000;
    F::LifeStageInputs in;
    in.simStage = static_cast<std::uint8_t>(C::PlantStage::Mature);
    in.mortal = &mortal;
    mortal.age_ticks = 1499;
    EXPECT_EQ(F::LifeStageOf(rules, in), LifeStage::Adult);
    mortal.age_ticks = 1500;
    EXPECT_EQ(F::LifeStageOf(rules, in), LifeStage::Old);
    mortal.dead = 1;
    EXPECT_EQ(F::LifeStageOf(rules, in), LifeStage::Dead);
    // The default lifespan means never.
    mortal = {};
    mortal.age_ticks = 0xFFFFFFFEu;
    EXPECT_EQ(F::LifeStageOf(rules, in), LifeStage::Adult);
}

TEST(PlantLifeStage, FireAndDiseaseKillAnyPlantButSicknessAndFlamesAloneDoNot) {
    const auto rules = Shipped();
    for (const auto species : {std::uint16_t{1}, F::SpeciesId16("wild")}) {
        F::LifeStageInputs in;
        in.species = species;
        in.simStage = static_cast<std::uint8_t>(C::PlantStage::Mature);
        for (const auto condition :
             {PlantCondition::Living, PlantCondition::Sick, PlantCondition::Burning}) {
            in.condition = condition;
            EXPECT_EQ(F::LifeStageOf(rules, in), LifeStage::Adult);
        }
        for (const auto condition : {PlantCondition::Withered, PlantCondition::Burnt}) {
            in.condition = condition;
            EXPECT_EQ(F::LifeStageOf(rules, in), LifeStage::Dead);
        }
    }
}

TEST(PlantLifeStage, WildPlantsStopAtTheCapUnlessTheyCarryTheirOwnMortality) {
    const auto rules = Shipped();
    const auto wild = F::SpeciesId16("wild");
    ASSERT_TRUE(rules.wildSpecies.count(wild));
    ASSERT_TRUE(rules.wildSpecies.count(F::SpeciesId16("wild_tree")));
    C::CropLifecycleComponent crop;
    crop.lifespan_ticks = 4800; // what a promoted scatter plant carries
    crop.ripe_ticks = 4800;
    EXPECT_EQ(F::LifeStageOf(rules, Crop(crop, kFruiting, wild)), LifeStage::Adult);
    // The same counters on a crop species do turn it old.
    EXPECT_EQ(F::LifeStageOf(rules, Crop(crop, kFruiting, wild + 1)), LifeStage::Old);
    // A saved mortality counter is the saved state that lifts the cap.
    C::MortalComponent mortal;
    mortal.lifespan_ticks = 100;
    mortal.age_ticks = 100;
    auto in = Crop(crop, kFruiting, wild);
    in.mortal = &mortal;
    EXPECT_EQ(F::LifeStageOf(rules, in), LifeStage::Old);
    // A lower cap holds a grown wild plant at that stage.
    auto young = rules;
    young.wildCap = LifeStage::Young;
    EXPECT_EQ(F::LifeStageOf(young, Crop(crop, kFruiting, wild)), LifeStage::Young);
}

TEST(PlantLifeStage, CorruptOrUnknownTablesAreRefusedWithoutChangingTheResult) {
    const auto good = ShippedTable();
    const auto mutate = [&](auto&& edit) {
        auto table = good;
        edit(table);
        F::LifeStageRules out;
        out.oldFromPermille = 321;
        std::string error;
        EXPECT_FALSE(F::ParseLifeStageRules(table, out, error)) << table.dump();
        EXPECT_FALSE(error.empty());
        EXPECT_EQ(out.oldFromPermille, 321u) << "a refused table must leave the result alone";
    };
    mutate([](auto& t) { t["extra"] = 1; });
    mutate([](auto& t) { t.erase("wild_cap"); });
    mutate([](auto& t) { t["sim_stage"]["mature"] = "old"; });
    mutate([](auto& t) { t["sim_stage"]["mature"] = "dead"; });
    mutate([](auto& t) { t["sim_stage"]["fruiting"] = "young"; }); // goes backwards
    mutate([](auto& t) { t["sim_stage"].erase("seed"); });
    mutate([](auto& t) { t["sim_stage"]["seed"] = "tall"; });
    mutate([](auto& t) { t["wild_cap"] = "dead"; });
    mutate([](auto& t) { t["wild_cap"] = 3; });
    mutate([](auto& t) { t["wild_species"] = {"wild", "wild"}; });
    mutate([](auto& t) { t["wild_species"] = {""}; });
    mutate([](auto& t) { t["old_from_permille"] = 0; });
    mutate([](auto& t) { t["old_from_permille"] = 1001; });
    mutate([](auto& t) { t["old_from_permille"] = 750.5; });
    mutate([](auto& t) { t["change_seconds"]["old"] = 0.1; });
    mutate([](auto& t) { t["change_seconds"]["dead"] = 500; });
    mutate([](auto& t) { t["change_seconds"].erase("young"); });
    mutate([](auto& t) { t["animate_within_m"] = 0; });
    mutate([](auto& t) { t["animate_within_m"] = "near"; });
    F::LifeStageRules out;
    std::string error;
    EXPECT_FALSE(F::ParseLifeStageRules(nlohmann::json::array(), out, error));
}

// The visitor reads the same components the host saved, so the same stage must come back.
TEST(PlantLifeStage, StagesSurviveSaveAndLoad) {
    const auto rules = Shipped();
    Luminumbra::world::ActiveRegionLedger savedIds, loadedIds;
    entt::registry live, restored;
    live.ctx().emplace<F::PlantIdentitySource>(&savedIds);
    restored.ctx().emplace<F::PlantIdentitySource>(&loadedIds);
    struct Row {
        std::uint16_t species;
        std::uint8_t stage;
        std::uint32_t ripe;
        bool mortal;
        std::uint32_t age;
    };
    const Row rows[] = {{1, 1, 0, false, 0},
                        {1, 2, 0, false, 0},
                        {1, kFruiting, 100, false, 0},
                        {1, kFruiting, 900, false, 0},
                        {F::SpeciesId16("wild"), kFruiting, 4800, false, 0},
                        {F::SpeciesId16("wild"), 3, 0, true, 90},
                        {1, 3, 0, true, 95}};
    float x = 0;
    for (const auto& row : rows) {
        const auto plant = F::PlantSeed(live, {x += 2, 0, 0}, {}, row.species, 0);
        ASSERT_TRUE(plant != entt::null);
        live.get<C::PlantGrowthComponent>(plant).stage = row.stage;
        auto& crop = live.emplace<C::CropLifecycleComponent>(plant);
        crop.lifespan_ticks = 1000;
        crop.ripe_ticks = row.ripe;
        if (row.mortal) {
            auto& mortal = live.emplace<C::MortalComponent>(plant);
            mortal.lifespan_ticks = 100;
            mortal.age_ticks = row.age;
        }
    }
    const auto stages = [&](entt::registry& reg) {
        std::map<std::uint64_t, LifeStage> result;
        for (const auto plant : reg.view<C::PlantTag>()) {
            F::LifeStageInputs in;
            const auto& growth = reg.get<const C::PlantGrowthComponent>(plant);
            in.species = growth.species_id;
            in.simStage = growth.stage;
            in.crop = reg.try_get<const C::CropLifecycleComponent>(plant);
            in.mortal = reg.try_get<const C::MortalComponent>(plant);
            result.emplace(F::PlantSimulationId(reg, plant), F::LifeStageOf(rules, in));
        }
        return result;
    };
    const auto before = stages(live);
    ASSERT_EQ(before.size(), std::size(rows));
    ASSERT_TRUE(F::ApplyPlantEntitySnapshot(restored, F::BuildPlantEntitySnapshot(live)));
    EXPECT_EQ(stages(restored), before);
    // The rows really cover the interesting stages.
    std::map<LifeStage, int> seen;
    for (const auto& [id, stage] : before)
        ++seen[stage];
    EXPECT_GT(seen[LifeStage::Sprout], 0);
    EXPECT_GT(seen[LifeStage::Young], 0);
    EXPECT_GT(seen[LifeStage::Adult], 0);
    EXPECT_GT(seen[LifeStage::Old], 0);
}
} // namespace
