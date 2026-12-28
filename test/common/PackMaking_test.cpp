// Making, wearing and repairing on a carried store, with the shipped items and recipes.

#include "luminumbra_common/containers/ContainerOps.h"
#include "luminumbra_common/core/FilesystemPath.h"
#include "luminumbra_common/game/ItemCatalogue.h"
#include "luminumbra_common/game/MakingTable.h"
#include "luminumbra_common/game/PackMaking.h"

#include <gtest/gtest.h>

#include <map>
#include <stdexcept>

namespace {
namespace Box = Luminumbra::Containers;
using luminumbra::game::ItemCatalogue;
using luminumbra::game::MakeRecipe;
using luminumbra::game::MakeRefusal;
using luminumbra::game::RepairRefusal;

std::shared_ptr<const ItemCatalogue> Shipped() {
    static const auto items = [] {
        std::string error;
        auto read = ItemCatalogue::Installed(
            Luminumbra::Filesystem::PathFromUtf8(LUMINUMBRA_SOURCE_ROOT), error);
        if (!read)
            throw std::runtime_error("Items: " + error);
        return read;
    }();
    return items;
}

const MakeRecipe& Recipe(std::string_view id) {
    for (const auto& recipe : Shipped()->Making()->Recipes())
        if (recipe.id == id)
            return recipe;
    throw std::runtime_error("No recipe " + std::string(id));
}

Box::ItemStore Pack(std::size_t places = 12) {
    constexpr auto kAny = std::uint64_t{1} << 40;
    return Box::MakeStore(static_cast<std::uint32_t>(places), kAny, kAny);
}

void Put(Box::ItemStore& store,
         std::size_t place,
         const char* id,
         std::uint32_t count,
         std::uint8_t condition = 100) {
    Box::ItemStack stack{id, count, {}};
    stack.state.condition = condition;
    store.slots[place] = stack;
}

std::map<std::string, std::uint32_t> Counts(const Box::ItemStore& store) {
    std::map<std::string, std::uint32_t> counts;
    for (const auto& stack : store.slots)
        if (!stack.empty())
            counts[stack.item_id] += stack.count;
    return counts;
}

std::uint8_t ConditionOf(const Box::ItemStore& store, const char* id) {
    for (const auto& stack : store.slots)
        if (stack.item_id == id)
            return stack.state.condition;
    throw std::runtime_error(std::string("Not in the store: ") + id);
}

using Made = std::map<std::string, std::uint32_t>;

TEST(PackMaking, MakingUsesExactlyItsInputs) {
    auto store = Pack();
    Put(store, 0, "stone", 3);
    Put(store, 1, "stick", 5);
    Put(store, 4, "fibre", 2);
    ASSERT_EQ(luminumbra::game::Make(*Shipped(), Recipe("make-knife"), false, 700, store),
              MakeRefusal::None);
    EXPECT_EQ(Counts(store), (Made{{"stone", 2}, {"stick", 4}, {"fibre", 1}, {"knife", 1}}));
}

TEST(PackMaking, AToolOfTheRecipeWearsOnceAndStaysInThePack) {
    auto store = Pack();
    Put(store, 0, "stick", 2);
    Put(store, 1, "stone", 1);
    Put(store, 2, "fibre", 2);
    Put(store, 3, "knife", 1);
    ASSERT_EQ(luminumbra::game::Make(*Shipped(), Recipe("make-spear"), false, 0, store),
              MakeRefusal::None);
    EXPECT_EQ(Counts(store), (Made{{"knife", 1}, {"spear", 1}}));
    EXPECT_EQ(ConditionOf(store, "knife"), 96) << "one use of a knife takes 4 points";
    EXPECT_EQ(ConditionOf(store, "spear"), 100);
}

TEST(PackMaking, AWornOutToolStillWorksAndNeverDisappears) {
    auto store = Pack();
    Put(store, 0, "knife", 1, 2);
    for (int round = 0; round < 3; ++round) {
        Put(store, 1, "stick", 2);
        Put(store, 2, "stone", 1);
        Put(store, 3, "fibre", 2);
        store.slots[4] = {};
        ASSERT_EQ(luminumbra::game::Make(*Shipped(), Recipe("make-spear"), false, 0, store),
                  MakeRefusal::None)
            << round;
        EXPECT_EQ(ConditionOf(store, "knife"), 0) << "the wear stops at nothing";
        EXPECT_EQ(Counts(store), (Made{{"knife", 1}, {"spear", 1}})) << round;
        for (auto& stack : store.slots)
            if (stack.item_id == "spear")
                stack = {};
    }
}

TEST(PackMaking, AWornToolWorksLessWellThanANewOne) {
    using luminumbra::game::WorkTicksWithTool;
    EXPECT_EQ(WorkTicksWithTool(6, 100), 3u);
    EXPECT_GT(WorkTicksWithTool(6, 40), WorkTicksWithTool(6, 100));
    EXPECT_GT(WorkTicksWithTool(6, 0), WorkTicksWithTool(6, 40));
    EXPECT_EQ(WorkTicksWithTool(6, 0), 6u) << "no better than bare hands, and no worse";
    for (std::uint32_t condition = 1; condition <= 100; ++condition)
        EXPECT_LE(WorkTicksWithTool(120, condition), WorkTicksWithTool(120, condition - 1));
}

TEST(PackMaking, ALackOfAnyPartRefusesAndChangesNothing) {
    auto store = Pack();
    Put(store, 0, "stone", 1);
    Put(store, 1, "stick", 1);
    const auto before = store;
    EXPECT_EQ(luminumbra::game::Make(*Shipped(), Recipe("make-knife"), false, 0, store),
              MakeRefusal::Missing);
    EXPECT_EQ(store, before);

    Put(store, 2, "fibre", 2);
    Put(store, 3, "stick", 1);
    const auto before_spear = store;
    EXPECT_EQ(luminumbra::game::Make(*Shipped(), Recipe("make-spear"), false, 0, store),
              MakeRefusal::NeedsTool)
        << "all parts are there, the knife is not";
    EXPECT_EQ(store, before_spear);
}

TEST(PackMaking, AFullPackLosesNothing) {
    auto store = Pack();
    Put(store, 0, "stone", 2);
    Put(store, 1, "stick", 2);
    Put(store, 2, "fibre", 2);
    for (std::size_t place = 3; place < store.slots.size(); ++place)
        Put(store, place, "basket", 1);
    const auto before = store;
    // Each input keeps a unit, so no place is freed for the knife.
    EXPECT_EQ(luminumbra::game::Make(*Shipped(), Recipe("make-knife"), false, 0, store),
              MakeRefusal::NoRoom);
    EXPECT_EQ(store, before) << "the inputs are not used up when the output has no place";
}

TEST(PackMaking, AFreedPlaceTakesTheOutput) {
    auto store = Pack(3);
    Put(store, 0, "stone", 1);
    Put(store, 1, "stick", 1);
    Put(store, 2, "fibre", 1);
    ASSERT_EQ(luminumbra::game::Make(*Shipped(), Recipe("make-knife"), false, 0, store),
              MakeRefusal::None);
    EXPECT_EQ(Counts(store), (Made{{"knife", 1}}));
}

TEST(PackMaking, ARecipeOfTheFireNeedsOneWithinReach) {
    auto store = Pack();
    Put(store, 0, "stick", 2);
    Put(store, 1, "knife", 1);
    const auto before = store;
    EXPECT_EQ(luminumbra::game::Make(*Shipped(), Recipe("make-digging-stick"), false, 0, store),
              MakeRefusal::NeedsFire);
    EXPECT_EQ(store, before);
    ASSERT_EQ(luminumbra::game::Make(*Shipped(), Recipe("make-digging-stick"), true, 0, store),
              MakeRefusal::None);
    EXPECT_EQ(Counts(store), (Made{{"knife", 1}, {"digging_stick", 1}}));
}

TEST(PackMaking, AMadeToolStartsWholeAndFoodStartsItsClock) {
    const auto* torch = Shipped()->FindByContainerId("torch");
    const auto* fish = Shipped()->FindByContainerId("dried_fish");
    ASSERT_NE(torch, nullptr);
    ASSERT_NE(fish, nullptr);
    EXPECT_EQ(torch->NewState(900).made_tick, 0u) << "a tool does not age";
    EXPECT_EQ(fish->NewState(900).made_tick, 900u);
    EXPECT_EQ(fish->NewState(900).condition, 100);

    auto store = Pack();
    Put(store, 0, "stick", 1);
    Put(store, 1, "fibre", 2);
    ASSERT_EQ(luminumbra::game::Make(*Shipped(), Recipe("make-torch"), false, 900, store),
              MakeRefusal::None);
    EXPECT_EQ(ConditionOf(store, "torch"), 100);
    for (const auto& stack : store.slots) {
        if (stack.item_id == "torch") {
            EXPECT_EQ(stack.state.made_tick, 0u);
        }
    }
}

TEST(PackRepair, ARepairGivesBackPointsAndUsesOneUnitOfItsMaterial) {
    const auto gain = Shipped()->Making()->RepairGain();
    ASSERT_GT(gain, 0u);
    auto store = Pack();
    Put(store, 0, "knife", 1, 10);
    Put(store, 1, "stone", 3);
    ASSERT_EQ(luminumbra::game::Repair(*Shipped(), gain, 0, store), RepairRefusal::None);
    EXPECT_EQ(ConditionOf(store, "knife"), 10 + gain);
    EXPECT_EQ(Counts(store), (Made{{"knife", 1}, {"stone", 2}}));
}

TEST(PackRepair, ARepairStopsAtWholeAndTheToolStaysWhenTheMaterialIsGone) {
    auto store = Pack();
    Put(store, 0, "hatchet", 1, 95);
    Put(store, 1, "stone", 1);
    ASSERT_EQ(luminumbra::game::Repair(*Shipped(), 40, 0, store), RepairRefusal::None);
    EXPECT_EQ(ConditionOf(store, "hatchet"), 100) << "never over whole";
    EXPECT_EQ(luminumbra::game::Repair(*Shipped(), 40, 0, store), RepairRefusal::Whole);
    EXPECT_EQ(Counts(store), (Made{{"hatchet", 1}}));

    Put(store, 0, "hatchet", 1, 0);
    const auto before = store;
    EXPECT_EQ(luminumbra::game::Repair(*Shipped(), 40, 0, store), RepairRefusal::Missing);
    EXPECT_EQ(store, before) << "a worn-out tool without material is still a tool";
}

TEST(PackRepair, OnlyATool) {
    auto store = Pack();
    Put(store, 0, "stone", 2);
    EXPECT_EQ(luminumbra::game::Repair(*Shipped(), 40, 0, store), RepairRefusal::NotATool);
    EXPECT_EQ(luminumbra::game::Repair(*Shipped(), 40, 1, store), RepairRefusal::NothingThere);
    EXPECT_EQ(luminumbra::game::Repair(*Shipped(), 40, 99, store), RepairRefusal::NothingThere);
}

TEST(PackMaking, TheBestToolOfAJobIsUsedFirst) {
    auto store = Pack();
    Put(store, 0, "knife", 1, 20);
    Put(store, 1, "knife", 1, 80);
    Put(store, 2, "knife", 1, 80);
    const auto found = luminumbra::game::FindTool(*Shipped(), store, "cut");
    if (!found)
        FAIL() << "Expected a cutting tool";
    EXPECT_EQ(*found, 1u) << "the first of the best";
    EXPECT_FALSE(luminumbra::game::FindTool(*Shipped(), store, "chop").has_value());
}

TEST(DriedFood, ItKeepsLongerThanFreshFoodAndThenSpoils) {
    const auto& items = *Shipped();
    const auto* dried = items.FindByContainerId("dried_berries");
    const auto* fresh = items.FindByContainerId("berries");
    ASSERT_NE(dried, nullptr);
    ASSERT_NE(fresh, nullptr);
    const auto state = dried->NewState(1000);
    const auto before = dried->FoodAt(state, 1000 + dried->keep_ticks - 1);
    if (!before)
        FAIL() << "Expected a food state before expiry";
    EXPECT_EQ(before->state, luminumbra::game::FoodState::Dried);
    const auto after = dried->FoodAt(state, 1000 + dried->keep_ticks);
    if (!after)
        FAIL() << "Expected a food state at expiry";
    EXPECT_EQ(after->state, luminumbra::game::FoodState::Spoiled);
    EXPECT_GT(dried->keep_ticks, fresh->keep_ticks);
}

} // namespace
