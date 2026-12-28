#include "../support/OptionalValue.h"
#include "../support/UniqueTempPath.h"
#include "luminumbra_common/containers/ContainerPersistence.h"
#include "luminumbra_common/core/FilesystemPath.h"
#include "luminumbra_common/game/ItemCatalogue.h"
#include "luminumbra_common/game/ItemContainers.h"
#include "luminumbra_common/persistence/SavedInputLimits.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <functional>
#include <gtest/gtest.h>
#include <iterator>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
namespace C = Luminumbra::Containers;
using luminumbra::game::ChargeSource;
using luminumbra::game::ContainerPlace;
using luminumbra::game::ItemCatalogue;
using luminumbra::game::ItemContainers;
using luminumbra::game::ItemTypeId;
using luminumbra::game::kCellTag;
using luminumbra::game::PinnedKitParts;
using Json = nlohmann::json;
Json CatalogueItem(std::string_view id) {
    return {{"id", id}, {"despawn_after", 900}, {"payload", 0}, {"mass_g", 7}, {"volume_ml", 11}};
}
Json CatalogueDocument() {
    return {{"schema", ItemCatalogue::kSchema},
            {"items", Json::array({CatalogueItem("farming-seed")})}};
}
std::string Bytes(const Json& document) {
    return document.dump() + "\n";
}

void CheckContainerTraits(const Json& rows, const ItemCatalogue& catalogue) {
    const auto& table = catalogue.ContainerTraits();
    EXPECT_EQ(table.size(), rows.size());
    std::set<std::string> ids;
    for (const auto& row : rows) {
        const auto name = row.at("id").get<std::string>();
        SCOPED_TRACE(name);
        const auto* item = catalogue.FindByName(name);
        ASSERT_NE(item, nullptr);
        EXPECT_EQ(catalogue.FindByType(ItemTypeId(name)), item);
        EXPECT_TRUE(C::IsValidId(item->container_id)) << item->container_id;
        EXPECT_TRUE(ids.insert(item->container_id).second) << item->container_id;
        const auto* traits = table.Find(item->container_id);
        ASSERT_NE(traits, nullptr);
        EXPECT_EQ(item->mass_g, row.at("mass_g").get<std::uint32_t>());
        EXPECT_EQ(item->volume_ml, row.at("volume_ml").get<std::uint32_t>());
        EXPECT_EQ(traits->mass_g, item->mass_g);
        EXPECT_EQ(traits->volume_ml, item->volume_ml);
    }
}

TEST(ItemCatalogueTest, PinnedTypeVectorsAndRealCollision) {
    EXPECT_EQ(ItemTypeId(""), 2166136261u);
    EXPECT_EQ(ItemTypeId("a"), 3826002220u);
    EXPECT_EQ(ItemTypeId("farming-seed"), 516719959u);
    EXPECT_EQ(ItemTypeId("costarring"), 1582148253u);
    EXPECT_EQ(ItemTypeId("liquid"), 1582148253u);
    EXPECT_EQ(ItemTypeId("fxdsatwp"), 0u);
}
TEST(ItemCatalogueTest, EveryShippedItemHasUniqueValidContainerTraits) {
    const auto path =
        Luminumbra::Filesystem::PathFromUtf8(LUMINUMBRA_SOURCE_ROOT) / ItemCatalogue::kRelativePath;
    ItemCatalogue catalogue;
    std::string error;
    ASSERT_TRUE(ItemCatalogue::load(path, catalogue, error)) << error;
    ASSERT_TRUE(catalogue.ValidateGameAdmission(error)) << error;
    std::ifstream input(path, std::ios::binary);
    const auto document = Json::parse(input);
    CheckContainerTraits(document.at("items"), catalogue);
}
TEST(ItemCatalogueTest, ShippedItemsHaveASoundAFallbackAndTheAgreedFood) {
    std::string error;
    const auto root = Luminumbra::Filesystem::PathFromUtf8(LUMINUMBRA_SOURCE_ROOT);
    const auto items = ItemCatalogue::Installed(root, error);
    ASSERT_NE(items, nullptr) << error;
    std::ifstream input(root / "data/common/physical_materials.json", std::ios::binary);
    std::set<std::string> materials;
    const auto document = Json::parse(input);
    for (const auto& material : document.at("materials"))
        materials.insert(material.at("id").get<std::string>());
    for (const auto& [type, name] : items->Types()) {
        const auto* item = items->FindByType(type);
        ASSERT_NE(item, nullptr);
        EXPECT_TRUE(materials.contains(item->sound)) << name << " " << item->sound;
        EXPECT_FALSE(item->fallback.empty()) << name;
        EXPECT_GT(item->mass_g, 0u) << name;
    }
    const std::map<std::string, std::uint32_t> food{{"berries", 120},
                                                    {"cooked-fish", 400},
                                                    {"farming-seed", 0},
                                                    {"garden-greens", 250},
                                                    {"log", 0},
                                                    {"raw-fish", 80},
                                                    {"stone", 0},
                                                    {"wild-root", 200}};
    for (const auto& [name, amount] : food) {
        const auto* item = items->FindByName(name);
        ASSERT_NE(item, nullptr) << name;
        EXPECT_EQ(item->food_milli, amount) << name;
    }
    EXPECT_NE(items->Digest(), 0u);
}
Json StatefulDocument() {
    auto document = CatalogueDocument();
    auto tool = CatalogueItem("hatchet");
    tool.update({{"kind", "tool"},
                 {"tool_action", "chop"},
                 {"wear_per_use", 7},
                 {"repair_material", "stone"}});
    auto dried = CatalogueItem("jerky");
    dried.update({{"kind", "food"},
                  {"food_state", "dried"},
                  {"keep_ticks", 2'160'000},
                  {"spoils_into", "spoiled-food"},
                  {"food_milli", 100}});
    auto spoiled = CatalogueItem("spoiled-food");
    spoiled.update({{"kind", "food"}, {"food_state", "spoiled"}});
    auto& rows = document.at("items");
    rows.push_back(tool);
    rows.push_back(dried);
    rows.push_back(spoiled);
    rows.push_back(CatalogueItem("stone"));
    return document;
}

TEST(ItemCatalogueTest, OnlySuccessfulUsesWearOneToolAndItStillWorksAtZero) {
    using luminumbra::game::AfterUse;
    using luminumbra::game::WorkSpeedMilli;
    ItemCatalogue catalogue;
    std::string error;
    auto document = StatefulDocument();
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(document), catalogue, error)) << error;
    const auto* tool = catalogue.FindByName("hatchet");
    ASSERT_NE(tool, nullptr);
    EXPECT_EQ(tool->kind, luminumbra::game::ItemKind::Tool);
    EXPECT_EQ(tool->tool_action, "chop");
    EXPECT_EQ(tool->repair_material, "stone");
    EXPECT_EQ(tool->stack, 1u);
    auto state = tool->NewState(60);
    EXPECT_EQ(state.condition, 100);
    EXPECT_EQ(state.made_tick, 0u);
    EXPECT_EQ(AfterUse(*tool, state, false), state);
    state = AfterUse(*tool, state, true);
    EXPECT_EQ(state.condition, 93);
    EXPECT_EQ(AfterUse(*tool, state, false), state);
    EXPECT_EQ(tool->NewState(61).condition, 100);
    state.condition = 6;
    state = AfterUse(*tool, state, true);
    EXPECT_EQ(state.condition, 0);
    EXPECT_EQ(AfterUse(*tool, state, true), state);
    EXPECT_EQ(WorkSpeedMilli(0), 500u);
    EXPECT_EQ(WorkSpeedMilli(50), 750u);
    EXPECT_EQ(WorkSpeedMilli(100), 1000u);
    EXPECT_EQ(WorkSpeedMilli(101), 1000u);

    const auto digest = catalogue.Digest();
    document.at("items").at(1).at("wear_per_use") = 8;
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(document), catalogue, error)) << error;
    EXPECT_NE(catalogue.Digest(), digest);
}

TEST(ItemCatalogueTest, FoodChangesAtTheExactExpiryTickWithoutChangingItsBatch) {
    using luminumbra::game::FoodState;
    using Luminumbra::TestSupport::Value;
    const auto root = Luminumbra::Filesystem::PathFromUtf8(LUMINUMBRA_SOURCE_ROOT);
    std::string error;
    const auto items = ItemCatalogue::Installed(root, error);
    ASSERT_NE(items, nullptr) << error;
    const std::map<std::string, std::uint32_t> lifetimes{{"raw-fish", 108'000},
                                                         {"berries", 162'000},
                                                         {"garden-greens", 216'000},
                                                         {"wild-root", 432'000},
                                                         {"cooked-fish", 540'000}};
    constexpr std::uint64_t made = 5'000'000'000;
    for (const auto& [name, ticks] : lifetimes) {
        SCOPED_TRACE(name);
        const auto* item = items->FindByName(name);
        ASSERT_NE(item, nullptr);
        const auto batch = item->NewState(made);
        ASSERT_EQ(batch.made_tick, made);
        const auto fresh = Value(item->FoodAt(batch, made + ticks - 1));
        EXPECT_EQ(fresh.state, name == "cooked-fish" ? FoodState::Cooked : FoodState::Raw);
        const auto expired = Value(item->FoodAt(batch, made + ticks));
        EXPECT_EQ(expired.state, FoodState::Spoiled);
        EXPECT_EQ(expired.id, name);
        EXPECT_TRUE(item->Spoiled(item->NewState(0), ticks));
    }
    constexpr auto plain = std::to_array<const char*>({"log", "stone", "farming-seed"});
    for (const auto* name : plain) {
        const auto* item = items->FindByName(name);
        ASSERT_NE(item, nullptr);
        EXPECT_EQ(item->NewState(made), C::ItemState{});
        EXPECT_FALSE(item->FoodAt({}, made));
    }

    ItemCatalogue catalogue;
    auto document = StatefulDocument();
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(document), catalogue, error)) << error;
    const auto* dried = catalogue.FindByName("jerky");
    ASSERT_NE(dried, nullptr);
    const auto fresh = Value(dried->FoodAt({}, 20 * 3600 * 30 - 1));
    const auto expired = Value(dried->FoodAt({}, 20 * 3600 * 30));
    EXPECT_EQ(fresh.state, FoodState::Dried);
    EXPECT_EQ(expired.state, FoodState::Spoiled);
    EXPECT_EQ(expired.id, "spoiled-food");
    const auto* spoiled = catalogue.FindByName(expired.id);
    ASSERT_NE(spoiled, nullptr);
    EXPECT_TRUE(spoiled->Spoiled(spoiled->NewState(made), made));
    EXPECT_EQ(luminumbra::game::AfterUse(*dried, {}, true), C::ItemState{});
    const auto digest = catalogue.Digest();
    document.at("items").at(2).at("keep_ticks") = 1;
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(document), catalogue, error)) << error;
    EXPECT_NE(catalogue.Digest(), digest);
}

TEST(ItemCatalogueTest, BurntFoodHasNoFurtherTransition) {
    auto document = StatefulDocument();
    auto& row = document.at("items").at(2);
    row.at("food_state") = "burnt";
    row.erase("keep_ticks");
    row.erase("spoils_into");
    ItemCatalogue catalogue;
    std::string error;
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(document), catalogue, error)) << error;
    const auto* burnt = catalogue.FindByName("jerky");
    ASSERT_NE(burnt, nullptr);
    const auto status = Luminumbra::TestSupport::Value(burnt->FoodAt({}, 9'000'000));
    EXPECT_EQ(status.state, luminumbra::game::FoodState::Burnt);
}

TEST(ItemCatalogueTest, RejectsBadKindsBoundsAndReferencesTransactionally) {
    ItemCatalogue catalogue;
    std::string error;
    const auto document = StatefulDocument();
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(document), catalogue, error)) << error;
    const auto digest = catalogue.Digest();
    const auto refuse = [&](std::size_t index, const char* key, const Json& value) {
        auto bad = document;
        auto& row = bad.at("items").at(index);
        if (value.is_null()) {
            row.erase(key);
        } else {
            row[key] = value;
        }
        EXPECT_FALSE(ItemCatalogue::parse(Bytes(bad), catalogue, error)) << row.dump();
        EXPECT_FALSE(error.empty());
        EXPECT_EQ(catalogue.Digest(), digest);
    };
    refuse(0, "kind", "seed");
    refuse(0, "wear_per_use", 1);
    refuse(1, "stack", 2);
    refuse(1, "food_milli", 1);
    refuse(1, "tool_action", nullptr);
    refuse(1, "tool_action", "Bad action");
    refuse(1, "repair_material", "hatchet");
    refuse(1, "repair_material", "unknown");
    refuse(1, "wear_per_use", 0);
    refuse(1, "wear_per_use", 101);
    refuse(1, "wear_per_use", 2.5);
    refuse(2, "food_state", "frozen");
    refuse(2, "food_state", "burnt");
    refuse(2, "keep_ticks", nullptr);
    refuse(2, "keep_ticks", 0);
    refuse(2, "keep_ticks", -1);
    refuse(2, "keep_ticks", 4'294'967'296ULL);
    refuse(2, "spoils_into", "stone");
    refuse(2, "spoils_into", "unknown");
    refuse(2, "payload", 1);
    refuse(3, "food_milli", 1);
    refuse(3, "keep_ticks", 2);
}

Json PowerDocument() {
    auto document = CatalogueDocument();
    auto cell = CatalogueItem("power-cell");
    cell.update({{"kind", "cell"},
                 {"despawn_after", 0},
                 {"repair_material", "stone"},
                 {"cell",
                  {{"capacity", 100},
                   {"progress_per_unit", 1080},
                   {"crank_cooldown_ticks", 30},
                   {"crank_units", 1}}}});
    auto spade = CatalogueItem("relic-spade");
    spade.update(
        {{"kind", "tool"},
         {"tool_action", "dig"},
         {"wear_per_use", 1},
         {"despawn_after", 0},
         {"repair_material", "stone"},
         {"socket",
          {{"hand_speed_milli", 1000}, {"powered_speed_milli", 2000}, {"charge_per_use", 1}}}});
    auto& rows = document.at("items");
    rows.push_back(cell);
    rows.push_back(spade);
    rows.push_back(CatalogueItem("stone"));
    return document;
}

C::ItemState LooseCell(std::uint64_t serial, std::uint16_t charge, std::uint16_t progress = 0) {
    return {.cell = {.serial = serial, .charge = charge, .progress = progress}};
}
C::ItemState Powered(std::uint8_t condition, std::uint16_t charge) {
    return {.condition = condition, .tool_serial = 9, .cell = {.serial = 7, .charge = charge}};
}

TEST(ItemCatalogueTest, PoweredWorkTakesTheQuotedTicksAndSpendsExactlyTheDeclaredCharge) {
    using luminumbra::game::AfterWork;
    using luminumbra::game::QuoteWork;
    ItemCatalogue catalogue;
    std::string error;
    auto document = PowerDocument();
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(document), catalogue, error)) << error;
    const auto* spade = catalogue.FindByName("relic-spade");
    ASSERT_NE(spade, nullptr);
    ASSERT_NE(catalogue.CellItem(), nullptr);
    EXPECT_EQ(catalogue.CellItem()->id, "power-cell");
    EXPECT_EQ(catalogue.ContainerTraits().Find("relic_spade")->socket_item, "power_cell");
    const auto ticks = [&](C::ItemState state) {
        return QuoteWork(*spade, state).ticks;
    };
    // No cell and an empty cell work at the hand speed, a charged one at twice that.
    EXPECT_EQ(ticks({.tool_serial = 9}), 6u);
    EXPECT_EQ(ticks(Powered(100, 0)), 6u);
    EXPECT_EQ(ticks(Powered(100, 1)), 3u);
    EXPECT_EQ(ticks(Powered(0, 0)), 12u);
    EXPECT_EQ(ticks(Powered(0, 100)), 6u);
    EXPECT_FALSE(QuoteWork(*spade, Powered(100, 0)).powered);
    EXPECT_TRUE(QuoteWork(*spade, Powered(0, 100)).powered);

    // The last unit powers the current action; the next one is at hand speed.
    auto state = Powered(100, 1);
    const auto quote = QuoteWork(*spade, state);
    ASSERT_TRUE(quote.powered);
    state = AfterWork(*spade, state, quote.powered);
    EXPECT_EQ(state.condition, 99) << "wear is separate from charge";
    EXPECT_EQ(state.cell.charge, 0);
    EXPECT_EQ(state.cell.serial, 7u);
    EXPECT_EQ(state.tool_serial, 9u);
    EXPECT_FALSE(QuoteWork(*spade, state).powered);
    // Work at hand speed wears the tool and keeps the charge.
    auto idle = Powered(50, 0);
    idle.cell.progress = 500;
    EXPECT_EQ(AfterWork(*spade, idle, false).cell, idle.cell);
    EXPECT_EQ(AfterWork(*spade, idle, false).condition, 49);
    // Charge never goes below zero even when asked to spend again.
    EXPECT_EQ(AfterWork(*spade, Powered(100, 0), true).cell.charge, 0);
    // Wear stops at zero; charge still pays.
    EXPECT_EQ(AfterWork(*spade, Powered(0, 5), true).condition, 0);
    EXPECT_EQ(AfterWork(*spade, Powered(0, 5), true).cell.charge, 4);

    // A cost above one unit is all or nothing.
    document.at("items").at(2).at("socket").at("charge_per_use") = 2;
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(document), catalogue, error)) << error;
    spade = catalogue.FindByName("relic-spade");
    EXPECT_FALSE(QuoteWork(*spade, Powered(100, 1)).powered);
    EXPECT_EQ(AfterWork(*spade, Powered(100, 1), false).cell.charge, 1);
    EXPECT_TRUE(QuoteWork(*spade, Powered(100, 2)).powered);
    EXPECT_EQ(AfterWork(*spade, Powered(100, 2), true).cell.charge, 0);
}

TEST(ItemCatalogueTest, ShippedPowerItemsHaveTheAgreedWorkSpeeds) {
    std::string error;
    const auto items = ItemCatalogue::Installed(
        Luminumbra::Filesystem::PathFromUtf8(LUMINUMBRA_SOURCE_ROOT), error);
    ASSERT_NE(items, nullptr) << error;
    const auto* cell = items->CellItem();
    ASSERT_NE(cell, nullptr);
    EXPECT_EQ(cell->id, "power-cell");
    EXPECT_EQ(cell->cell->capacity, 100u);
    EXPECT_EQ(cell->cell->progress_per_unit, 1080u);
    for (const auto* name : {"relic-spade", "relic-tamper"}) {
        const auto* tool = items->FindByName(name);
        ASSERT_NE(tool, nullptr) << name;
        ASSERT_TRUE(tool->socket) << name;
        EXPECT_EQ(tool->despawn_after, 0u) << name;
        EXPECT_EQ(tool->socket->cell.capacity, cell->cell->capacity) << name;
        EXPECT_EQ(luminumbra::game::QuoteWork(*tool, Powered(100, 1)).ticks, 3u) << name;
        EXPECT_EQ(luminumbra::game::QuoteWork(*tool, Powered(100, 0)).ticks, 6u) << name;
        EXPECT_EQ(luminumbra::game::QuoteWork(*tool, Powered(0, 1)).ticks, 6u) << name;
        EXPECT_EQ(luminumbra::game::QuoteWork(*tool, Powered(0, 0)).ticks, 12u) << name;
    }
    EXPECT_EQ(items->FindByName("relic-spade")->tool_action, "dig");
    EXPECT_EQ(items->FindByName("relic-tamper")->tool_action, "fill");
}

TEST(ItemCatalogueTest, ACellOrSocketedToolRefusesEveryImpossibleState) {
    ItemCatalogue catalogue;
    std::string error;
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(PowerDocument()), catalogue, error)) << error;
    const auto& cell = *catalogue.CellItem();
    const auto& spade = *catalogue.FindByName("relic-spade");
    const auto& seed = *catalogue.FindByName("farming-seed");
    EXPECT_TRUE(cell.Accepts(LooseCell(7, 0), 0));
    EXPECT_TRUE(cell.Accepts(LooseCell(7, 99, 1079), 0));
    EXPECT_TRUE(cell.Accepts(LooseCell(7, 100), 0));
    auto damaged = LooseCell(7, 40, 3);
    damaged.cell.damaged = 1;
    damaged.cell.last_turn_plus_one = 501;
    EXPECT_TRUE(cell.Accepts(damaged, 0));

    EXPECT_FALSE(cell.Accepts({}, 0)) << "serial zero is no cell";
    EXPECT_FALSE(cell.Accepts(LooseCell(7, 0), 900)) << "no despawn";
    EXPECT_FALSE(cell.Accepts(LooseCell(7, 101), 0)) << "above capacity";
    EXPECT_FALSE(cell.Accepts(LooseCell(7, 100, 1), 0)) << "full cell holds no progress";
    EXPECT_FALSE(cell.Accepts(LooseCell(7, 5, 1080), 0)) << "progress is below one unit";
    auto bad = LooseCell(7, 5);
    bad.cell.damaged = 2;
    EXPECT_FALSE(cell.Accepts(bad, 0));
    bad = LooseCell(7, 5);
    bad.cell.last_turn_plus_one = Luminumbra::world::WorldClock::kTickLimit + 1;
    EXPECT_FALSE(cell.Accepts(bad, 0));
    bad = LooseCell(7, 5);
    bad.tool_serial = 9;
    EXPECT_FALSE(cell.Accepts(bad, 0)) << "a loose cell has no tool serial";
    bad = LooseCell(7, 5);
    bad.condition = 50;
    EXPECT_FALSE(cell.Accepts(bad, 0));
    bad = LooseCell(7, 5);
    bad.made_tick = 1;
    EXPECT_FALSE(cell.Accepts(bad, 0));
    // An absent cell carries no leftover fields.
    EXPECT_FALSE(cell.Accepts(LooseCell(0, 5), 0));
    EXPECT_FALSE(seed.Accepts({.cell = {.serial = 7}}, 900)) << "a cell state on plain food";
    EXPECT_FALSE(seed.Accepts({.tool_serial = 3}, 900));

    EXPECT_TRUE(spade.Accepts({.tool_serial = 9}, 0));
    EXPECT_TRUE(spade.Accepts(Powered(37, 100), 0));
    EXPECT_FALSE(spade.Accepts({}, 0)) << "a socketed tool has a serial";
    EXPECT_FALSE(spade.Accepts({.tool_serial = 9}, 900));
    EXPECT_FALSE(spade.Accepts({.tool_serial = 9, .cell = {.charge = 5}}, 0)) << "absent cell";
    EXPECT_FALSE(spade.Accepts(Powered(100, 101), 0));
    auto same = Powered(100, 5);
    same.cell.serial = same.tool_serial;
    EXPECT_FALSE(spade.Accepts(same, 0)) << "one serial is one item";
    auto installed = Powered(100, 5);
    installed.cell.damaged = 1;
    EXPECT_FALSE(spade.Accepts(installed, 0)) << "a socket takes no damaged cell";
    auto dated = Powered(100, 5);
    dated.made_tick = 4;
    EXPECT_FALSE(spade.Accepts(dated, 0));
}

TEST(ItemCatalogueTest, CellAndSocketDefinitionsAreStrictAndTransactional) {
    ItemCatalogue catalogue;
    std::string error;
    const auto document = PowerDocument();
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(document), catalogue, error)) << error;
    const auto digest = catalogue.Digest();
    const auto refuse = [&](const std::function<void(Json&)>& edit) {
        auto bad = document;
        edit(bad.at("items"));
        EXPECT_FALSE(ItemCatalogue::parse(Bytes(bad), catalogue, error)) << bad.dump();
        EXPECT_FALSE(error.empty());
        EXPECT_EQ(catalogue.Digest(), digest);
    };
    // Rows: 0 seed, 1 power-cell, 2 relic-spade, 3 stone.
    refuse([](Json& rows) { rows[2].at("socket").erase("charge_per_use"); });
    refuse([](Json& rows) { rows[2].at("socket")["extra"] = 1; });
    refuse([](Json& rows) { rows[2].at("socket")["hand_speed_milli"] = 0; });
    refuse([](Json& rows) { rows[2].at("socket")["powered_speed_milli"] = 0; });
    refuse([](Json& rows) { rows[2].at("socket")["hand_speed_milli"] = 1000.5; });
    refuse([](Json& rows) { rows[2].at("socket")["charge_per_use"] = 0; });
    refuse([](Json& rows) { rows[2].at("socket")["charge_per_use"] = 101; });
    // Equal and slower powered speeds, and one that does not shorten the rounded duration.
    refuse([](Json& rows) { rows[2].at("socket")["powered_speed_milli"] = 1000; });
    refuse([](Json& rows) { rows[2].at("socket")["powered_speed_milli"] = 900; });
    refuse([](Json& rows) { rows[2].at("socket")["powered_speed_milli"] = 1100; });
    refuse([](Json& rows) { rows[2].at("socket") = Json::array(); });
    refuse([](Json& rows) { rows[2]["despawn_after"] = 5; });
    refuse([](Json& rows) { rows[2]["stack"] = 2; });
    refuse([](Json& rows) { rows[2]["kind"] = "plain"; });
    refuse([](Json& rows) { rows[0]["socket"] = rows[2].at("socket"); });
    refuse([](Json& rows) { rows[2]["repair_material"] = "power-cell"; });
    refuse([](Json& rows) { rows[2]["repair_material"] = "relic-spade"; });
    refuse([](Json& rows) { rows[1]["repair_material"] = "power-cell"; });
    refuse([](Json& rows) { rows[1]["repair_material"] = "relic-spade"; });
    // The cell definition itself.
    refuse([](Json& rows) { rows[1].erase("cell"); });
    refuse([](Json& rows) { rows[1].at("cell").erase("crank_units"); });
    refuse([](Json& rows) { rows[1].at("cell")["extra"] = 1; });
    refuse([](Json& rows) { rows[1].at("cell")["capacity"] = 0; });
    refuse([](Json& rows) { rows[1].at("cell")["capacity"] = 65536; });
    refuse([](Json& rows) { rows[1].at("cell")["progress_per_unit"] = 0; });
    refuse([](Json& rows) { rows[1].at("cell")["crank_cooldown_ticks"] = 0; });
    refuse([](Json& rows) { rows[1].at("cell")["crank_units"] = 101; });
    refuse([](Json& rows) { rows[1]["stack"] = 3; });
    refuse([](Json& rows) { rows[1]["despawn_after"] = 900; });
    refuse([](Json& rows) { rows[1]["payload"] = 1; });
    refuse([](Json& rows) { rows[1]["food_milli"] = 10; });
    refuse([](Json& rows) { rows[0]["cell"] = rows[1].at("cell"); });
    // A tool may not charge more than the cell can hold.
    refuse([](Json& rows) {
        rows[1].at("cell")["capacity"] = 1;
        rows[1].at("cell")["crank_units"] = 1;
        rows[2].at("socket")["charge_per_use"] = 2;
    });
    // A second cell definition, and a socket without any cell.
    refuse([](Json& rows) {
        auto second = rows[1];
        second["id"] = "power-cell-two";
        rows.insert(rows.begin() + 2, second);
    });
    refuse([](Json& rows) { rows.erase(rows.begin() + 1); });
}

TEST(ItemCatalogueTest, SoundFallbackAndFoodAreOptionalAndStrict) {
    ItemCatalogue catalogue;
    std::string error;
    auto document = CatalogueDocument();
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(document), catalogue, error)) << error;
    const auto plain = catalogue.Digest();
    document["items"][0]["sound"] = "wood_dry";
    document["items"][0]["fallback"] = "seeds";
    document["items"][0]["food_milli"] = 1000;
    document["items"][0]["stack"] = 50;
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(document), catalogue, error)) << error;
    EXPECT_NE(catalogue.Digest(), plain);
    const auto* seed = catalogue.FindByName("farming-seed");
    ASSERT_NE(seed, nullptr);
    EXPECT_EQ(seed->sound, "wood_dry");
    EXPECT_EQ(seed->fallback, "seeds");
    EXPECT_EQ(seed->food_milli, 1000u);
    EXPECT_EQ(seed->stack, 50u);
    const auto* traits = catalogue.ContainerTraits().Find(seed->container_id);
    ASSERT_NE(traits, nullptr);
    EXPECT_EQ(traits->max_stack, 50u);
    const std::vector<std::pair<const char*, Json>> refused{{"sound", ""},
                                                            {"sound", "Wood dry"},
                                                            {"sound", 4},
                                                            {"fallback", "../box"},
                                                            {"food_milli", 0},
                                                            {"food_milli", 1001},
                                                            {"food_milli", 0.5},
                                                            {"stack", 0},
                                                            {"stack", 1'000'001},
                                                            {"edible", 1}};
    for (const auto& [key, value] : refused) {
        auto bad = document;
        bad["items"][0][key] = value;
        EXPECT_FALSE(ItemCatalogue::parse(Bytes(bad), catalogue, error)) << bad.dump();
    }
    EXPECT_FALSE(ItemCatalogue::Installed("no-such-root", error));
    EXPECT_TRUE(error.empty());
}
TEST(ItemCatalogueTest, ContainerIdsCoverDigitPrefixesHyphensAndMaximumLength) {
    auto document = CatalogueDocument();
    document["items"] = Json::array({CatalogueItem("0"),
                                     CatalogueItem(std::string(64, '9')),
                                     CatalogueItem("a-b-c"),
                                     CatalogueItem("a-bc"),
                                     CatalogueItem("ab-c"),
                                     CatalogueItem("abc"),
                                     CatalogueItem("item-" + std::to_string(ItemTypeId("0"))),
                                     CatalogueItem(std::string(64, 'z'))});
    document["items"][0]["mass_g"] = 2;
    document["items"][1]["volume_ml"] = 3;
    ItemCatalogue catalogue;
    std::string error;
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(document), catalogue, error)) << error;
    CheckContainerTraits(document.at("items"), catalogue);
    EXPECT_NE(catalogue.ContainerTraits().Find("a_b_c"), nullptr);
    EXPECT_NE(catalogue.ContainerTraits().Find("abc"), nullptr);
    EXPECT_NE(catalogue.ContainerTraits().Find("item__" + std::to_string(ItemTypeId("0"))),
              nullptr);
}
TEST(ItemCatalogueTest, SavedSeedTypePutsPersistsAndTakesAStack) {
    ItemCatalogue catalogue;
    std::string error;
    ASSERT_TRUE(ItemCatalogue::load(Luminumbra::Filesystem::PathFromUtf8(LUMINUMBRA_SOURCE_ROOT) /
                                        ItemCatalogue::kRelativePath,
                                    catalogue,
                                    error))
        << error;
    const auto* seed = catalogue.FindByType(516719959u);
    ASSERT_NE(seed, nullptr);
    EXPECT_EQ(seed->id, "farming-seed");
    EXPECT_EQ(seed->container_id, "farming_seed");
    EXPECT_EQ(catalogue.ContainerTraits().Find(seed->id), nullptr);

    C::ContainerDefinition chest;
    chest.id = "chest";
    chest.max_mass_g = 2;
    chest.max_volume_ml = 2;
    C::ContainerTables tables;
    tables.items = catalogue.ContainerTraits();
    ASSERT_TRUE(tables.definitions.Add(chest, error)) << error;
    const C::OpContext context{tables.items, tables.definitions};
    auto bag = C::MakeStore(1, 10, 10);
    bag.slots[0] = {seed->container_id, 3};
    const C::Actor actor{0, 0, 0, &bag};
    auto container = C::MakeContainer(chest);
    ASSERT_TRUE(C::Open(context, 1, container, actor).ok());
    ASSERT_TRUE(C::Put(context, 1, container, actor, 0, 2).ok());
    EXPECT_EQ(C::StoreMassG(container.store, tables.items), 2u);
    EXPECT_EQ(C::StoreVolumeMl(container.store, tables.items), 2u);
    EXPECT_EQ(C::CheckPut(context, container, actor, 0, 1), C::Refusal::MassLimit);

    const auto bytes = C::SerializeContainerSnapshot({{{1, container}}});
    C::ContainerSnapshot loaded;
    ASSERT_TRUE(C::LoadContainerSnapshot(bytes, tables.definitions, tables.items, loaded, error))
        << error;
    ASSERT_EQ(loaded.containers.size(), 1u);
    auto& restored = loaded.containers.front().state;
    EXPECT_TRUE(restored.SameState(container));
    ASSERT_TRUE(C::Take(context, 1, restored, actor, 0, 2).ok());
    EXPECT_EQ(bag.slots[0], (C::ItemStack{"farming_seed", 3}));
}
TEST(ItemCatalogueTest, FindByNameAndTypeAndUnsignedBoundaries) {
    ItemCatalogue catalogue;
    std::string error;
    auto document = CatalogueDocument();
    document["items"][0]["despawn_after"] = UINT32_MAX;
    document["items"][0]["payload"] = UINT32_MAX;
    document["items"][0]["mass_g"] = UINT32_MAX;
    document["items"][0]["volume_ml"] = UINT32_MAX;
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(document), catalogue, error)) << error;
    const auto* seed = catalogue.FindByName("farming-seed");
    ASSERT_NE(seed, nullptr);
    EXPECT_EQ(catalogue.FindByType(516719959u), seed);
    EXPECT_EQ(seed->despawn_after, UINT32_MAX);
    EXPECT_EQ(seed->payload, UINT32_MAX);
    EXPECT_EQ(seed->mass_g, UINT32_MAX);
    EXPECT_EQ(seed->volume_ml, UINT32_MAX);
    EXPECT_EQ(catalogue.FindByName("Farming-seed"), nullptr);
    EXPECT_EQ(catalogue.FindByType(0), nullptr);
    EXPECT_FALSE(catalogue.ValidateGameAdmission(error));
    document["items"][0]["payload"] = 0;
    document["items"][0]["despawn_after"] = 0;
    document["items"][0]["mass_g"] = 0;
    document["items"][0]["volume_ml"] = 0;
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(document), catalogue, error));
    EXPECT_TRUE(catalogue.ValidateGameAdmission(error));
    seed = catalogue.FindByName("farming-seed");
    ASSERT_NE(seed, nullptr);
    EXPECT_EQ(seed->despawn_after, 0u);
    CheckContainerTraits(document.at("items"), catalogue);
}
TEST(ItemCatalogueTest, StrictRefusalsLeavePreviouslyParsedStateUnchanged) {
    ItemCatalogue catalogue;
    std::string error;
    const auto valid = CatalogueDocument();
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(valid), catalogue, error));
    std::vector<std::string> invalid = {
        "",
        "{}\n",
        "[]\n",
        Bytes(valid) + "{}\n",
        Bytes(valid).substr(0, Bytes(valid).size() - 1),
        "\xef\xbb\xbf" + Bytes(valid),
        "{\r\n}\r\n",
        "{\"schema\":\"luminumbra.game.items.v1\",\"schema\":\"luminumbra.game.items.v1\","
        "\"items\":[]}\n",
        "{\"schema\":\"luminumbra.game.items.v1\",\"items\":[{\"id\":\"a\",\"payload\":0,"
        "\"payload\":0,\"despawn_after\":1,\"mass_g\":7,\"volume_ml\":11}]}\n"};
    for (const char* key : {"schema", "items"}) {
        auto document = valid;
        document.erase(key);
        invalid.push_back(Bytes(document));
    }
    for (const char* key : {"id", "payload", "despawn_after", "mass_g", "volume_ml"}) {
        auto document = valid;
        document["items"][0].erase(key);
        invalid.push_back(Bytes(document));
    }
    for (const Json& value : {Json(true),
                              Json(false),
                              Json(1.5),
                              Json("1"),
                              Json(-1),
                              Json(nullptr),
                              Json(4294967296ull)}) {
        for (const char* key : {"payload", "despawn_after", "mass_g", "volume_ml"}) {
            auto document = valid;
            document["items"][0][key] = value;
            invalid.push_back(Bytes(document));
        }
    }
    for (const auto& name : {"", "A", "a_b", "-a", "a-", "a--b", "fxdsatwp"}) {
        auto document = valid;
        document["items"][0]["id"] = name;
        invalid.push_back(Bytes(document));
    }
    for (const std::string& name :
         {std::string(65, 'a'), std::string("a\0b", 3), std::string("caf\xc3\xa9")}) {
        auto document = valid;
        document["items"][0]["id"] = name;
        invalid.push_back(Bytes(document));
    }
    auto document = valid;
    document["items"][0].erase("mass_g");
    document["items"][0].erase("volume_ml");
    invalid.push_back(Bytes(document));
    document = valid;
    document["unknown"] = 1;
    invalid.push_back(Bytes(document));
    document = valid;
    document["schema"] = "luminumbra.game.items.v2";
    invalid.push_back(Bytes(document));
    document = valid;
    document["items"][0]["type"] = 516719959u;
    invalid.push_back(Bytes(document));
    document = valid;
    document["items"].push_back(document["items"][0]);
    invalid.push_back(Bytes(document));
    document = valid;
    document["items"].push_back(CatalogueItem("a"));
    invalid.push_back(Bytes(document));
    document = valid;
    document["items"] = Json::array();
    for (const char* name : {"costarring", "liquid"})
        document["items"].push_back(CatalogueItem(name));
    invalid.push_back(Bytes(document));
    auto decimal = Bytes(valid);
    decimal.replace(decimal.find("900"), 3, "900.0");
    invalid.push_back(decimal);
    auto exponent = Bytes(valid);
    exponent.replace(exponent.find("900"), 3, "9e2");
    invalid.push_back(exponent);
    auto bad_utf8 = Bytes(valid);
    bad_utf8.insert(bad_utf8.find("farming-seed"), 1, '\xff');
    invalid.push_back(bad_utf8);
    invalid.push_back(std::string(ItemCatalogue::kMaxBytes + 1, ' '));
    for (const auto& bytes : invalid) {
        EXPECT_FALSE(ItemCatalogue::parse(bytes, catalogue, error)) << bytes.substr(0, 180);
        EXPECT_FALSE(error.empty());
        ASSERT_NE(catalogue.FindByName("farming-seed"), nullptr);
        const auto* seed = catalogue.FindByType(516719959u);
        ASSERT_NE(seed, nullptr);
        EXPECT_EQ(seed->despawn_after, 900u);
        CheckContainerTraits(valid.at("items"), catalogue);
    }
}
TEST(ItemCatalogueTest, OptionalRenderIsStrictAndRequiresReferenceResolution) {
    ItemCatalogue catalogue;
    std::string error;
    auto document = CatalogueDocument();
    document["items"][0]["render"] = {{"model_id", "atlas-fixture-v1:fern"}, {"material_id", 2}};
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(document), catalogue, error));
    EXPECT_FALSE(catalogue.ValidateGameAdmission(error));
    for (const Json& render :
         {Json(nullptr),
          Json::object(),
          Json{{"model_id", "atlas-fixture-v1:fern"}},
          Json{{"model_id", "atlas-fixture-v1:fern"}, {"material_id", true}},
          Json{{"model_id", "atlas-fixture-v1:fern"}, {"material_id", 2}, {"extra", 0}}}) {
        document["items"][0]["render"] = render;
        EXPECT_FALSE(ItemCatalogue::parse(Bytes(document), catalogue, error));
        const auto* seed = catalogue.FindByName("farming-seed");
        ASSERT_NE(seed, nullptr);
        const auto& saved_render = seed->render;
        if (saved_render.has_value()) {
            EXPECT_EQ(saved_render->material_id, 2u);
        } else {
            FAIL() << "Refused parsing discarded the saved render reference.";
        }
    }
}
const std::string kPin(64, 'a');
Json RenderingCatalogue(const std::string& model_id) {
    auto document = CatalogueDocument();
    document["items"].push_back({{"id", "tin-cup"},
                                 {"despawn_after", 0},
                                 {"payload", 3},
                                 {"mass_g", 180},
                                 {"volume_ml", 250},
                                 {"render", {{"model_id", model_id}, {"material_id", 0}}}});
    return document;
}
PinnedKitParts SalvagePins() {
    PinnedKitParts pins;
    std::string error;
    EXPECT_TRUE(pins.Add("salvage-v1", kPin, {"tin_cup", "glass_cup"}, error)) << error;
    return pins;
}
TEST(ItemCatalogueTest, RenderReferenceToAPinnedKitPartIsAdmitted) {
    ItemCatalogue catalogue;
    std::string error;
    ASSERT_TRUE(
        ItemCatalogue::parse(Bytes(RenderingCatalogue("salvage-v1:tin_cup")), catalogue, error))
        << error;
    const auto pins = SalvagePins();
    EXPECT_TRUE(catalogue.ValidateGameAdmission(pins, error)) << error;
    EXPECT_TRUE(error.empty());
    const auto named = catalogue.FindByModel("salvage-v1:tin_cup");
    ASSERT_EQ(named.size(), 1u);
    EXPECT_EQ(named.front(), catalogue.FindByName("tin-cup"));
    const auto& render = named.front()->render;
    ASSERT_TRUE(render.has_value());
    if (!render.has_value())
        return;
    EXPECT_EQ(render->material_id, 0u);
    EXPECT_TRUE(catalogue.FindByModel("salvage-v1:glass_cup").empty());
    // The reviewed engine parts library pins the Atlas fixture by its manifest bytes.
    PinnedKitParts library;
    ASSERT_TRUE(PinnedKitParts::LoadPartsLibrary(
        Luminumbra::Filesystem::PathFromUtf8(LUMINUMBRA_SOURCE_ROOT) / "parts-library",
        library,
        error))
        << error;
    ASSERT_NE(library.Pin("atlas-fixture-v1"), nullptr);
    EXPECT_EQ(*library.Pin("atlas-fixture-v1"),
              "d306d53e2d83aec67d964603f7171be6784bb1dbe5e1390c5480e6b3514358df");
    ASSERT_TRUE(
        ItemCatalogue::parse(Bytes(RenderingCatalogue("atlas-fixture-v1:fern")), catalogue, error));
    EXPECT_TRUE(catalogue.ValidateGameAdmission(library, error)) << error;
}
TEST(ItemCatalogueTest, RenderReferenceToAnUnknownPartIsRefused) {
    ItemCatalogue catalogue;
    std::string error;
    ASSERT_TRUE(
        ItemCatalogue::parse(Bytes(RenderingCatalogue("salvage-v1:tin_pot")), catalogue, error));
    EXPECT_FALSE(catalogue.ValidateGameAdmission(SalvagePins(), error));
    EXPECT_EQ(error,
              "Item catalogue render reference names an unknown part of a pinned kit: tin-cup "
              "names salvage-v1:tin_pot");
}
TEST(ItemCatalogueTest, RenderReferenceToAnUnpinnedKitIsRefused) {
    ItemCatalogue catalogue;
    std::string error;
    const auto pins = SalvagePins();
    for (const char* model : {"salvage-v2:tin_cup", "salvage-v1.1:tin_cup", "pantry-v1:tin_cup"}) {
        ASSERT_TRUE(ItemCatalogue::parse(Bytes(RenderingCatalogue(model)), catalogue, error));
        EXPECT_FALSE(catalogue.ValidateGameAdmission(pins, error));
        EXPECT_EQ(
            error,
            std::string("Item catalogue render reference names an unpinned kit: tin-cup names ") +
                model);
    }
    // Without pins no kit is pinned, and a kit cannot be recorded without a SHA-256 pin.
    ASSERT_TRUE(
        ItemCatalogue::parse(Bytes(RenderingCatalogue("salvage-v1:tin_cup")), catalogue, error));
    EXPECT_FALSE(catalogue.ValidateGameAdmission(error));
    EXPECT_NE(error.find("unpinned kit"), std::string::npos) << error;
    PinnedKitParts unpinned;
    for (const auto& pin : {std::string(), std::string(63, 'a'), std::string(64, 'A'), kPin + "a"})
        EXPECT_FALSE(unpinned.Add("salvage-v1", pin, {"tin_cup"}, error)) << pin;
    EXPECT_EQ(unpinned.Pin("salvage-v1"), nullptr);
    EXPECT_FALSE(catalogue.ValidateGameAdmission(unpinned, error));
    EXPECT_NE(error.find("unpinned kit"), std::string::npos) << error;
}
TEST(ItemCatalogueTest, MalformedRenderReferenceIsRefused) {
    ItemCatalogue catalogue;
    std::string error;
    ASSERT_TRUE(
        ItemCatalogue::parse(Bytes(RenderingCatalogue("salvage-v1:tin_cup")), catalogue, error));
    for (const auto& model : {std::string("farming-seed"),
                              std::string("tin_cup"),
                              std::string("salvage-v1"),
                              std::string("salvage-v1:"),
                              std::string(":tin_cup"),
                              std::string("salvage:tin_cup"),
                              std::string("salvage-v:tin_cup"),
                              std::string("salvage-v1.:tin_cup"),
                              std::string("salvage-v1..2:tin_cup"),
                              std::string("-v1:tin_cup"),
                              std::string("Salvage-v1:tin_cup"),
                              std::string("salvage-v1:Tin_cup"),
                              std::string("salvage-v1:tin-cup"),
                              std::string("salvage-v1:1tin"),
                              std::string("salvage-v1:tin:cup"),
                              std::string("salvage-v1/tin_cup"),
                              "salvage-v1:" + std::string(65, 'a'),
                              std::string(62, 'a') + "-v1:tin_cup"}) {
        EXPECT_FALSE(ItemCatalogue::parse(Bytes(RenderingCatalogue(model)), catalogue, error))
            << model;
        EXPECT_NE(error.find("malformed render model_id"), std::string::npos)
            << model << ": " << error;
        const auto* kept = catalogue.FindByName("tin-cup");
        ASSERT_NE(kept, nullptr);
        const auto& render = kept->render;
        ASSERT_TRUE(render.has_value());
        if (!render.has_value())
            return;
        EXPECT_EQ(render->model_id, "salvage-v1:tin_cup");
    }
    for (const auto& model : {std::string("a-v1:b"),
                              std::string("salvage-v1.2.10:tin_cup"),
                              std::string("old-v2-kit-v3:tin_2"),
                              std::string(61, 'a') + "-v1:" + std::string(64, 'b')})
        EXPECT_TRUE(ItemCatalogue::parse(Bytes(RenderingCatalogue(model)), catalogue, error))
            << model << ": " << error;
}
TEST(ItemCatalogueTest, PinnedLibraryRequiresTheReviewedManifestBytes) {
    const auto root = Luminumbra::TestSupport::CreateUniqueTempDirectory("pinned_kit_parts_");
    struct Cleanup {
        std::filesystem::path root;
        ~Cleanup() {
            std::error_code ec;
            std::filesystem::remove_all(root, ec);
        }
    } cleanup{root};
    const auto source =
        Luminumbra::Filesystem::PathFromUtf8(LUMINUMBRA_SOURCE_ROOT) / "parts-library";
    std::filesystem::copy(source, root / "library", std::filesystem::copy_options::recursive);
    const auto library = root / "library";
    PinnedKitParts pins;
    std::string error;
    ASSERT_TRUE(PinnedKitParts::LoadPartsLibrary(library, pins, error)) << error;
    EXPECT_TRUE(pins.Contains("atlas-fixture-v1", "fern"));
    EXPECT_FALSE(pins.Contains("atlas-fixture-v1", "tin_cup"));
    const auto manifest = library / "manifests/atlas-fixture-v1.json";
    std::string bytes;
    {
        std::ifstream input(manifest, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(input), {});
    }
    // Same size, one changed part ID byte.
    auto altered = bytes;
    altered.replace(altered.find("\"fern\""), 6, "\"ferm\"");
    std::ofstream(manifest, std::ios::binary | std::ios::trunc) << altered;
    EXPECT_FALSE(PinnedKitParts::LoadPartsLibrary(library, pins, error));
    EXPECT_NE(error.find("reviewed manifest does not match its pin: atlas-fixture-v1"),
              std::string::npos)
        << error;
    EXPECT_TRUE(pins.Contains("atlas-fixture-v1", "fern"));
    std::filesystem::remove(manifest);
    EXPECT_FALSE(PinnedKitParts::LoadPartsLibrary(library, pins, error));
    EXPECT_NE(error.find("atlas-fixture-v1.json"), std::string::npos) << error;
    EXPECT_TRUE(pins.Contains("atlas-fixture-v1", "fern"));
}
TEST(ItemCatalogueTest, RawNulCannotHideTrailingBytes) {
    ItemCatalogue items;
    std::string error;
    auto bytes = Bytes(CatalogueDocument());
    ASSERT_TRUE(ItemCatalogue::parse(bytes, items, error)) << error;
    const auto digest = items.Digest();
    bytes.push_back('\0');
    bytes += "hidden\n";
    EXPECT_FALSE(ItemCatalogue::parse(bytes, items, error));
    EXPECT_NE(error.find("NUL"), std::string::npos);
    EXPECT_EQ(items.Digest(), digest);
}

TEST(ItemCatalogueTest, GameRequiresUsableSeedAndInstalledPins) {
    const auto root = Luminumbra::TestSupport::CreateUniqueTempDirectory("game_items_");
    struct Cleanup {
        std::filesystem::path root;
        ~Cleanup() {
            std::error_code ec;
            std::filesystem::remove_all(root, ec);
        }
    } cleanup{root};
    std::string error;
    EXPECT_FALSE(ItemCatalogue::Installed(root, error));
    EXPECT_TRUE(error.empty());
    EXPECT_FALSE(ItemCatalogue::ForGame(root, error));
    EXPECT_FALSE(error.empty());
    const auto path = root / ItemCatalogue::kRelativePath;
    std::filesystem::create_directories(path.parent_path());
    const auto library =
        Luminumbra::Filesystem::PathFromUtf8(LUMINUMBRA_SOURCE_ROOT) / "parts-library";
    const auto write = [&](const Json& doc) {
        std::ofstream(path, std::ios::binary) << Bytes(doc);
        return ItemCatalogue::ForGame(root, error);
    };
    auto document = CatalogueDocument();
    document["items"].clear();
    EXPECT_FALSE(write(document));
    EXPECT_NE(error.find("farming-seed"), std::string::npos);
    document = CatalogueDocument();
    document["items"][0]["payload"] = 1;
    EXPECT_FALSE(write(document));
    EXPECT_NE(error.find("payload"), std::string::npos);
    EXPECT_TRUE(write(CatalogueDocument())) << error;
    EXPECT_FALSE(write(RenderingCatalogue("atlas-fixture-v1:fern")));
    EXPECT_NE(error.find("unpinned kit"), std::string::npos);
    std::filesystem::copy(
        library, root / "parts-library", std::filesystem::copy_options::recursive);
    EXPECT_FALSE(write(RenderingCatalogue("atlas-fixture-v1:unknown")));
    EXPECT_NE(error.find("unknown part"), std::string::npos);
    EXPECT_TRUE(write(RenderingCatalogue("atlas-fixture-v1:fern"))) << error;
}

TEST(ItemCatalogueTest, SharedJsonDepthLimitRefusesBeforeRecursiveSerialization) {
    constexpr auto limit = Luminumbra::Persistence::SavedInputLimits::kJsonNestingDepth;
    ItemCatalogue catalogue;
    std::string error;
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(CatalogueDocument()), catalogue, error)) << error;
    // Construct bounded text directly: the test must not recurse while building its input.
    for (const bool objects : {false, true}) {
        for (const auto depth : {limit, limit + 1, std::size_t{4096}}) {
            std::string bytes;
            for (std::size_t index = 0; index < depth; ++index)
                bytes += objects ? "{\"child\":" : "[";
            bytes += "0";
            bytes.append(depth, objects ? '}' : ']');
            bytes += '\n';
            ASSERT_LT(bytes.size(), ItemCatalogue::kMaxBytes);
            EXPECT_FALSE(ItemCatalogue::parse(bytes, catalogue, error));
            EXPECT_NE(error.find(depth > limit ? "nesting depth" : "root/schema"),
                      std::string::npos)
                << error;
            const auto* seed = catalogue.FindByName("farming-seed");
            ASSERT_NE(seed, nullptr);
            EXPECT_EQ(seed->despawn_after, 900u);
        }
    }
    // Quoted brackets and escaped quotes do not count as containers.
    auto quoted = CatalogueDocument();
    quoted["items"][0]["id"] = std::string(limit + 1, '[') + "\\\"{}]";
    EXPECT_FALSE(ItemCatalogue::parse(Bytes(quoted), catalogue, error));
    EXPECT_NE(error.find("item id"), std::string::npos) << error;
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(CatalogueDocument()), catalogue, error)) << error;
    EXPECT_TRUE(error.empty());
    EXPECT_TRUE(catalogue.ValidateGameAdmission(error));
}
TEST(ItemCatalogueTest, EntryLimitAndRequiredSeedAdmission) {
    ItemCatalogue catalogue;
    std::string error;
    auto document = CatalogueDocument();
    document["items"] = Json::array();
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(document), catalogue, error));
    EXPECT_FALSE(catalogue.ValidateGameAdmission(error));
    for (std::size_t i = 0; i < ItemCatalogue::kMaxItems; ++i) {
        const auto digits = std::to_string(i);
        document["items"].push_back(
            CatalogueItem("entry-" + std::string(4 - digits.size(), '0') + digits));
    }
    ASSERT_TRUE(ItemCatalogue::parse(Bytes(document), catalogue, error)) << error;
    EXPECT_NE(catalogue.FindByName("entry-4095"), nullptr);
    document["items"].push_back(CatalogueItem("entry-4096"));
    EXPECT_FALSE(ItemCatalogue::parse(Bytes(document), catalogue, error));
    EXPECT_NE(error.find("limit"), std::string::npos);
}
TEST(ItemCatalogueTest, LoaderRefusesAbsentNonregularAndMalformedContentTransactionally) {
    const auto root = Luminumbra::TestSupport::CreateUniqueTempDirectory("item_catalogue_");
    struct Cleanup {
        std::filesystem::path root;
        ~Cleanup() {
            std::error_code ec;
            std::filesystem::remove_all(root, ec);
        }
    } cleanup{root};
    ItemCatalogue catalogue;
    std::string error;
    const auto path = root / "items.json";
    std::ofstream(path, std::ios::binary) << Bytes(CatalogueDocument());
    ASSERT_TRUE(ItemCatalogue::load(path, catalogue, error));
    EXPECT_FALSE(ItemCatalogue::load(root / "absent.json", catalogue, error));
    EXPECT_FALSE(ItemCatalogue::load(root, catalogue, error));
    std::ofstream(path, std::ios::binary) << "{}\n";
    EXPECT_FALSE(ItemCatalogue::load(path, catalogue, error));
    const auto* seed = catalogue.FindByName("farming-seed");
    ASSERT_NE(seed, nullptr);
    EXPECT_EQ(seed->type, 516719959u);
}

TEST(ItemContainersTest, TheShippedContainersReadAndEveryBreakIsRefused) {
    std::string error;
    const auto root = Luminumbra::Filesystem::PathFromUtf8(LUMINUMBRA_SOURCE_ROOT);
    const auto items = ItemCatalogue::Installed(root, error);
    ASSERT_NE(items, nullptr) << error;
    ASSERT_NE(items->Containers(), nullptr);
    EXPECT_TRUE(items->Containers()->bodies.contains("ruin_chest"));
    const auto* left = items->Containers()->tables->definitions.Find("dropped_pack");
    ASSERT_NE(left, nullptr) << "what a left pack is put down as";
    EXPECT_EQ(left->slots, 12u) << "every place of a pack";
    EXPECT_FALSE(items->Containers()->places.empty());

    std::ifstream input(root / ItemContainers::kRelativePath, std::ios::binary);
    const auto shipped = Json::parse(input);
    ItemContainers read;
    ASSERT_TRUE(ItemContainers::parse(shipped.dump(), *items, read, error)) << error;
    const auto places = read.places.size();
    const auto refused = [&](const auto& change) {
        auto broken = shipped;
        change(broken);
        error.clear();
        EXPECT_FALSE(ItemContainers::parse(broken.dump(), *items, read, error)) << broken.dump();
        EXPECT_FALSE(error.empty());
        EXPECT_EQ(read.places.size(), places) << "unchanged";
    };
    refused([](Json& data) { data["schema"] = "luminumbra.game.containers.v2"; });
    refused([](Json& data) { data["surprise"] = 1; });
    refused([](Json& data) { data["places"][0]["container"] = "no_such_chest"; });
    refused([](Json& data) {
        data["parts"][0]["container"]["slots"] = ItemContainers::kMaxSlots + 1; // the page's rows
    });
    refused([](Json& data) { data["places"][0]["loot"][0]["item"] = "no-such-item"; });
    refused([](Json& data) { data["places"][0]["loot"][0]["max"] = 100000; });
    refused([](Json& data) { data["places"][0]["loot"][0]["min"] = 9; });
}

TEST(ItemContainersTest, ChargersAndRecoveredLootReadFromDataAndEveryBreakIsRefused) {
    std::string error;
    const auto root = Luminumbra::Filesystem::PathFromUtf8(LUMINUMBRA_SOURCE_ROOT);
    const auto items = ItemCatalogue::Installed(root, error);
    ASSERT_NE(items, nullptr) << error;
    const auto& shipped_rules = *items->Containers();

    // The rates and the sources are data: the code names none of them.
    ASSERT_TRUE(shipped_rules.chargers.contains("sun_rack"));
    ASSERT_TRUE(shipped_rules.chargers.contains("river_wheel"));
    EXPECT_EQ(shipped_rules.chargers.at("sun_rack").source, ChargeSource::Sun);
    EXPECT_EQ(shipped_rules.chargers.at("sun_rack").rate, 1u);
    EXPECT_EQ(shipped_rules.chargers.at("river_wheel").source, ChargeSource::Wheel);
    EXPECT_EQ(shipped_rules.chargers.at("river_wheel").rate, 3u);
    EXPECT_FALSE(shipped_rules.chargers.contains("ruin_chest"));
    ASSERT_EQ(shipped_rules.banks.size(), 1u);
    EXPECT_EQ(shipped_rules.banks.front().container, "river_wheel");

    // A charger lets in cells and nothing else: a tool that holds a cell is not a cell.
    const auto* cell = items->FindByName("power-cell");
    const auto* spade = items->FindByName("relic-spade");
    ASSERT_NE(cell, nullptr);
    ASSERT_NE(spade, nullptr);
    const auto* cell_traits = items->ContainerTraits().Find(cell->container_id);
    const auto* spade_traits = items->ContainerTraits().Find(spade->container_id);
    ASSERT_NE(cell_traits, nullptr);
    ASSERT_NE(spade_traits, nullptr);
    EXPECT_EQ(cell_traits->tags, std::vector<std::string>{kCellTag});
    EXPECT_TRUE(spade_traits->tags.empty());
    const auto* rack = shipped_rules.tables->definitions.Find("sun_rack");
    ASSERT_NE(rack, nullptr);
    EXPECT_EQ(rack->slots, 1u);
    EXPECT_EQ(rack->allowed_tags, std::vector<std::string>{kCellTag});

    // The first four rows of the ruin chest keep their order, so the draws they got before
    // recovered loot existed are the draws they get now; the new rows come after them.
    const auto chest = std::ranges::find(
        shipped_rules.places, std::string("ruin_chest"), &ContainerPlace::container);
    ASSERT_NE(chest, shipped_rules.places.end());
    ASSERT_GE(chest->loot.size(), 7u);
    const std::array<const char*, 4> before{"log", "farming-seed", "wild-root", "stone"};
    for (std::size_t row = 0; row < before.size(); ++row) {
        EXPECT_EQ(chest->loot[row].item, items->FindByName(before[row])->container_id);
        EXPECT_FALSE(chest->loot[row].recovered);
    }
    std::size_t usable = 0, damaged = 0, tools = 0;
    for (std::size_t row = before.size(); row < chest->loot.size(); ++row) {
        const auto& loot = chest->loot[row];
        EXPECT_TRUE(loot.recovered) << "only recovered rows make individual items";
        EXPECT_EQ(loot.max, 1u) << "one piece, one serial";
        usable += loot.item == cell->container_id && !loot.damaged;
        damaged += loot.item == cell->container_id && loot.damaged;
        tools += loot.item == spade->container_id;
    }
    EXPECT_GE(usable, 1u);
    EXPECT_GE(damaged, 1u);
    EXPECT_GE(tools, 1u);
    const auto rack_row = std::ranges::find(
        shipped_rules.places, std::string("sun_rack"), &ContainerPlace::container);
    ASSERT_NE(rack_row, shipped_rules.places.end());
    EXPECT_EQ(rack_row->pool, chest->pool) << "beside the same ruins as the chest";
    EXPECT_TRUE(rack_row->loot.empty());

    std::ifstream input(root / ItemContainers::kRelativePath, std::ios::binary);
    const auto shipped = Json::parse(input);
    ItemContainers read;
    ASSERT_TRUE(ItemContainers::parse(shipped.dump(), *items, read, error)) << error;
    const auto charger_count = read.chargers.size();
    const auto part = [](Json& data, const char* id) -> Json& {
        for (auto& one : data["parts"])
            if (one["id"] == id)
                return one;
        throw std::logic_error("no such part");
    };
    const auto refused = [&](const char* what, const auto& change) {
        auto broken = shipped;
        change(broken);
        error.clear();
        EXPECT_FALSE(ItemContainers::parse(broken.dump(), *items, read, error)) << what;
        EXPECT_FALSE(error.empty()) << what;
        EXPECT_EQ(read.chargers.size(), charger_count) << what << ": unchanged";
    };
    refused("two places in a charger",
            [&](Json& data) { part(data, "sun_rack")["container"]["slots"] = 2; });
    refused("a charger that takes any item",
            [&](Json& data) { part(data, "sun_rack")["container"].erase("allowed_tags"); });
    refused("a charger that takes a tool as well", [&](Json& data) {
        part(data, "sun_rack")["container"]["allowed_tags"] = Json::array({"power_cell", "x"});
    });
    refused("a charger that locks",
            [&](Json& data) { part(data, "sun_rack")["container"]["lockable"] = true; });
    refused("no rate", [&](Json& data) { part(data, "sun_rack")["charger"]["rate"] = 0; });
    refused("a rate that overflows", [&](Json& data) {
        part(data, "sun_rack")["charger"]["rate"] = ItemContainers::kMaxChargeRate + 1;
    });
    refused("a source that does not exist",
            [&](Json& data) { part(data, "sun_rack")["charger"]["source"] = "moon"; });
    refused("a charger key that is not known",
            [&](Json& data) { part(data, "sun_rack")["charger"]["boost"] = 2; });
    refused("a charger that is stocked", [&](Json& data) {
        for (auto& row : data["places"])
            if (row["container"] == "sun_rack")
                row["loot"] = Json::array({Json{{"item", "stone"}, {"min", 0}, {"max", 1}}});
    });
    refused("two rows for one container beside one structure",
            [&](Json& data) { data["places"].push_back(data["places"][0]); });
    refused("a stack of recovered cells",
            [&](Json& data) { data["places"][0]["loot"][4]["max"] = 2; });
    refused("a charge on something that has none",
            [&](Json& data) { data["places"][0]["loot"][0]["charge"] = 1; });
    refused("more charge than a cell holds",
            [&](Json& data) { data["places"][0]["loot"][4]["charge"] = cell->cell->capacity + 1; });
    refused("a condition on a cell",
            [&](Json& data) { data["places"][0]["loot"][4]["condition"] = 50; });
    refused("damage as a number", [&](Json& data) { data["places"][0]["loot"][5]["damaged"] = 1; });
    refused("a key that is not known",
            [&](Json& data) { data["places"][0]["loot"][4]["luck"] = 1; });
    refused("a bank of something unknown",
            [&](Json& data) { data["banks"][0]["container"] = "no_such_wheel"; });
    refused("two banks for one container",
            [&](Json& data) { data["banks"].push_back(data["banks"][0]); });
    refused("a bank of a charger that needs the sun",
            [&](Json& data) { data["banks"][0]["container"] = "sun_rack"; });
    refused("a bank that searches further than its cell", [&](Json& data) {
        data["banks"][0]["search_m"] = 32;
        data["banks"][0]["cell_m"] = 64;
    });
    refused("probes further apart than the search",
            [&](Json& data) { data["banks"][0]["probe_m"] = 30; });
    refused("a bank key that is not known", [&](Json& data) { data["banks"][0]["depth_m"] = 1; });
}

} // namespace
