// Cooking: the table that says what a fire does to things, and the food on a hearth.
#include "luminumbra_common/components/FuelBedComponent.h"
#include "luminumbra_common/core/ComponentRegistry.h"
#include "luminumbra_common/core/FilesystemPath.h"
#include "luminumbra_common/game/CookingTable.h"
#include "luminumbra_common/game/ItemCatalogue.h"
#include "luminumbra_common/world/Hearths.h"

#include <entt/entt.hpp>
#include <glm/vec3.hpp>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {

using Json = nlohmann::json;
using Luminumbra::ComponentRecord;
using Luminumbra::Components::FuelBedState;
using luminumbra::game::CookingTable;
using luminumbra::game::CookStage;
using luminumbra::game::ItemCatalogue;
using luminumbra::game::ItemTypeId;
using luminumbra::game::kCookPlaces;
using Luminumbra::world::CookOutput;
using Luminumbra::world::CookPlace;
using Luminumbra::world::Hearth;
using Luminumbra::world::HearthRefusal;
using Luminumbra::world::Hearths;
using Luminumbra::world::HearthWeatherSpan;

constexpr std::uint64_t kSecond = 30;
constexpr HearthWeatherSpan kDry{};
constexpr HearthWeatherSpan kDownpour{.rain_milli = 1000};
const glm::vec3 kAt{1.0f, 2.0f, 3.0f};

const std::uint32_t kFish = ItemTypeId("raw-fish");
const std::uint32_t kRoot = ItemTypeId("wild-root");
const std::uint32_t kCookedFish = ItemTypeId("cooked-fish");
const std::uint32_t kBakedRoot = ItemTypeId("baked-root");
const std::uint32_t kStew = ItemTypeId("fish-stew");
const std::uint32_t kBurnt = ItemTypeId("burnt-food");
const std::uint32_t kLog = ItemTypeId("log");

std::filesystem::path Root() {
    return Luminumbra::Filesystem::PathFromUtf8(LUMINUMBRA_SOURCE_ROOT);
}

std::string ReadFile(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        throw std::runtime_error("cannot read " + path.string());
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::string ShippedCookingBytes() {
    return ReadFile(Root() / CookingTable::kRelativePath);
}

std::shared_ptr<const ItemCatalogue> Shipped() {
    static const auto items = [] {
        std::string error;
        auto read = ItemCatalogue::Installed(Root(), error);
        if (!read)
            throw std::runtime_error("Items: " + error);
        return read;
    }();
    return items;
}

// The shipped items alone, without a cooking table.
ItemCatalogue Plain() {
    ItemCatalogue plain;
    std::string error;
    if (!ItemCatalogue::load(Root() / ItemCatalogue::kRelativePath, plain, error))
        throw std::runtime_error("Items: " + error);
    return plain;
}

bool Parses(const Json& document, std::string& error) {
    CookingTable table;
    return CookingTable::parse(document.dump(), *Shipped(), table, error);
}

// --- The table ---

TEST(CookingTableTest, TheShippedTableIsPartOfTheCatalogue) {
    const auto items = Shipped();
    const auto* table = items->Cooking().get();
    ASSERT_NE(table, nullptr);
    EXPECT_EQ(table->Holders().size(), 3u);
    EXPECT_EQ(table->Recipes().size(), 6u);
    EXPECT_EQ(table->FuelOf(kLog), 360u * luminumbra::game::kHeatUnitsPerSecond)
        << "a log burns as long as the fuel bed says";
    EXPECT_EQ(table->FuelOf(kFish), 0u);

    // The bytes are part of the digest, so that a host and a visitor with other rules differ.
    auto without = Plain();
    const auto before = without.Digest();
    std::string error;
    ASSERT_TRUE(without.AddCooking(ShippedCookingBytes(), error)) << error;
    EXPECT_NE(without.Digest(), before);

    // A table with other numbers is another world: its digest differs.
    Json other = Json::parse(ShippedCookingBytes());
    other["recipes"][0]["cook_seconds"] = 91;
    auto changed = Plain();
    ASSERT_TRUE(changed.AddCooking(other.dump(), error)) << error;
    EXPECT_NE(changed.Digest(), without.Digest());

    // A table that is refused leaves the catalogue as it was.
    auto refused = Plain();
    other["recipes"][0]["cook_seconds"] = 0;
    EXPECT_FALSE(refused.AddCooking(other.dump(), error));
    EXPECT_EQ(refused.Digest(), before);
    EXPECT_EQ(refused.Cooking(), nullptr);
}

TEST(CookingTableTest, EachFaultOfATableIsRefusedAndLeavesTheOutputAlone) {
    const Json good = Json::parse(ShippedCookingBytes());
    std::string error;
    ASSERT_TRUE(Parses(good, error)) << error;

    struct Fault {
        const char* what;
        void (*change)(Json&);
    };
    const Fault faults[] = {
        {"an unknown item",
         [](Json& j) {
             j["recipes"][0]["inputs"][0] = "no-such-thing";
         }},
        {"an input that is already cooked",
         [](Json& j) {
             j["recipes"][0]["inputs"][0] = "cooked-fish";
         }},
        {"a dish that is raw",
         [](Json& j) {
             j["recipes"][0]["output"] = "raw-fish";
         }},
        {"a burnt thing that is not burnt",
         [](Json& j) {
             j["recipes"][0]["burnt"] = "cooked-fish";
         }},
        {"a fuel that is food",
         [](Json& j) {
             j["fuels"][0]["item"] = "raw-fish";
         }},
        {"a fuel no log can hold",
         [](Json& j) {
             j["fuels"][0]["burn_seconds"] = 361;
         }},
        {"a fuel with no time",
         [](Json& j) {
             j["fuels"][0]["burn_seconds"] = 0;
         }},
        {"a fuel named twice",
         [](Json& j) {
             j["fuels"].push_back(j["fuels"][0]);
         }},
        {"an unknown holder",
         [](Json& j) {
             j["recipes"][0]["holder"] = "oven";
         }},
        {"a recipe bigger than its place",
         [](Json& j) {
             j["holders"][2]["slots"] = 1;
         }},
        {"a place with no room at all",
         [](Json& j) {
             j["holders"][0]["slots"] = 0;
         }},
        {"a holder named twice",
         [](Json& j) {
             j["holders"][1]["id"] = "spit";
         }},
        {"heat that is neither",
         [](Json& j) {
             j["holders"][0]["heat"] = "cold";
         }},
        {"more places than a hearth has",
         [](Json& j) {
             j["holders"].push_back({{"id", "extra"}, {"slots", 1}, {"heat", "any"}});
         }},
        {"two recipes for the same things on a place",
         [](Json& j) {
             auto again = j["recipes"][0];
             again["id"] = "fish-on-spit-again";
             j["recipes"].push_back(again);
         }},
        {"a cooking time that is not a number",
         [](Json& j) {
             j["recipes"][0]["cook_seconds"] = "long";
         }},
        {"no cooking time",
         [](Json& j) {
             j["recipes"][0]["cook_seconds"] = 0;
         }},
        {"a key that nobody reads",
         [](Json& j) {
             j["recipes"][0]["tasty"] = true;
         }},
        {"another schema",
         [](Json& j) {
             j["schema"] = "luminumbra.game.cooking.v2";
         }},
        {"an extra root key",
         [](Json& j) {
             j["tricks"] = Json::array();
         }},
    };
    for (const auto& fault : faults) {
        SCOPED_TRACE(fault.what);
        Json bad = good;
        fault.change(bad);
        CookingTable table;
        std::string reason;
        EXPECT_FALSE(CookingTable::parse(bad.dump(), *Shipped(), table, reason));
        EXPECT_FALSE(reason.empty());
        EXPECT_TRUE(table.Holders().empty()) << "a refused table leaves the output as it was";
        EXPECT_TRUE(table.Recipes().empty());
    }
    for (const char* bytes : {"", "{", "[]", "null"}) {
        CookingTable table;
        std::string reason;
        EXPECT_FALSE(CookingTable::parse(bytes, *Shipped(), table, reason)) << bytes;
    }
    // The same key twice is read as a fault, not as the last one winning.
    CookingTable table;
    std::string text = good.dump();
    text.insert(1, "\"schema\":\"luminumbra.game.cooking.v1\",");
    EXPECT_FALSE(CookingTable::parse(text, *Shipped(), table, error));
}

TEST(CookingTableTest, AnyOrderOfInputsMakesTheSameDish) {
    const auto* table = Shipped()->Cooking().get();
    ASSERT_NE(table, nullptr);
    const std::array<std::uint32_t, 2> stew{kFish, kRoot};
    const std::array<std::uint32_t, 2> reversed{kRoot, kFish};
    const auto* a = table->Complete(2, stew);
    const auto* b = table->Complete(2, reversed);
    ASSERT_NE(a, nullptr);
    EXPECT_EQ(a, b);
    EXPECT_EQ(a->output, kStew);
    EXPECT_EQ(a->burnt, kBurnt);

    // Half of a stew can still become one in the pot; embers dry raw fish.
    EXPECT_TRUE(table->Fits(2, std::span(&kFish, 1)));
    EXPECT_TRUE(table->Fits(1, std::span(&kFish, 1)));
    EXPECT_FALSE(table->Fits(0, std::span(&kRoot, 1)));
    EXPECT_EQ(table->Complete(2, std::span(&kFish, 1)), nullptr);
    EXPECT_TRUE(table->Fits(0, std::span(&kFish, 1)));
    EXPECT_NE(table->Complete(0, std::span(&kFish, 1)), nullptr);
    const std::array<std::uint32_t, 2> two_fish{kFish, kFish};
    EXPECT_FALSE(table->Fits(0, two_fish)) << "the spit holds one thing";
    EXPECT_FALSE(table->Fits(2, two_fish));
}

TEST(CookingTableTest, ADishIsRawThenDoneThenBurnt) {
    const auto* table = Shipped()->Cooking().get();
    ASSERT_NE(table, nullptr);
    const auto& recipe = *table->Complete(0, std::span(&kFish, 1));
    EXPECT_EQ(CookingTable::StageOf(recipe, 0), CookStage::Raw);
    EXPECT_EQ(CookingTable::StageOf(recipe, recipe.cook_units - 1), CookStage::Raw);
    EXPECT_EQ(CookingTable::StageOf(recipe, recipe.cook_units), CookStage::Done);
    EXPECT_EQ(CookingTable::StageOf(recipe, recipe.cook_units + recipe.burn_units - 1),
              CookStage::Done);
    EXPECT_EQ(CookingTable::StageOf(recipe, recipe.cook_units + recipe.burn_units),
              CookStage::Burnt);
}

// --- Food on a hearth ---

class CookingHearthTest : public testing::Test {
protected:
    Hearths hearths;
    std::uint64_t tick = 0;

    void SetUp() override {
        hearths.SetItems(Shipped());
        ASSERT_TRUE(hearths.Place(kAt, 1000, 3).ok());
    }
    const Hearth& Fire() const {
        return *hearths.Find(1);
    }
    FuelBedState State() const {
        return Hearths::Rules().StateOf(Fire().bed);
    }
    void Pass(HearthWeatherSpan weather, std::uint64_t ticks) {
        for (std::uint64_t i = 0; i < ticks; ++i)
            hearths.AdvanceTo(++tick, [&](const glm::vec3&) { return weather; });
    }
    // Two logs over the fire, 12 minutes of flames.
    void Burn() {
        ASSERT_TRUE(hearths.Add(1).ok());
        ASSERT_TRUE(hearths.Add(1).ok());
        ASSERT_TRUE(hearths.Light(1).ok());
        Pass(kDry, 5);
        ASSERT_EQ(State(), FuelBedState::Burning);
    }
    Luminumbra::Containers::ItemState Fresh(std::uint32_t type) const {
        return Shipped()->FindByType(type)->NewState(tick);
    }
    Luminumbra::world::HearthResult Give(std::uint32_t type, std::uint8_t place = 0) {
        return hearths.Give(1, kAt, type, Fresh(type), tick, place);
    }
    CookOutput Peek() {
        CookOutput out;
        EXPECT_TRUE(hearths.Peek(1, kAt, tick, out).ok());
        return out;
    }
};

TEST_F(CookingHearthTest, FishOnTheSpitIsRawThenDoneThenBurnt) {
    Burn();
    ASSERT_TRUE(Give(kFish).ok());
    ASSERT_EQ(Fire().cook[0].count, 1u) << "a fish goes to the spit";

    Pass(kDry, 60 * kSecond);
    EXPECT_EQ(Peek().type, kFish);
    EXPECT_FALSE(Peek().dish);

    Pass(kDry, 40 * kSecond); // 100 s on the flames: more than the 90 that it needs
    const auto done = Peek();
    EXPECT_EQ(done.type, kCookedFish);
    EXPECT_TRUE(done.dish);
    EXPECT_EQ(done.state.made_tick, tick) << "a dish is as new as the moment it is taken";

    Pass(kDry, 60 * kSecond); // 160 s: 90 to cook and 60 more to burn it
    EXPECT_EQ(Peek().type, kBurnt);
    EXPECT_TRUE(Peek().dish);
}

TEST_F(CookingHearthTest, TakingUncookedFoodBackGivesTheSameFoodAndKeepsItsAge) {
    Burn();
    const auto made = Fresh(kFish);
    ASSERT_TRUE(hearths.Give(1, kAt, kFish, made, tick, 0).ok());
    Pass(kDry, 30 * kSecond);
    CookOutput out;
    ASSERT_TRUE(hearths.Collect(1, kAt, tick, out).ok());
    EXPECT_EQ(out.type, kFish);
    EXPECT_FALSE(out.dish);
    EXPECT_EQ(out.state.made_tick, made.made_tick);
    EXPECT_EQ(Fire().cook[0], CookPlace{}) << "nothing is left behind, not even the heat";
    EXPECT_EQ(hearths.Collect(1, kAt, tick, out).refusal, HearthRefusal::NothingCooking);
}

TEST_F(CookingHearthTest, AHearthWithFoodOnItCannotBeRemovedAndLosesNothing) {
    Burn();
    ASSERT_TRUE(Give(kFish).ok());
    const auto before = Fire();
    const auto refused = hearths.Remove(1);
    EXPECT_EQ(refused.refusal, HearthRefusal::FoodOnFire);
    EXPECT_FALSE(Luminumbra::world::HearthRefusalText(refused).empty());
    ASSERT_NE(hearths.Find(1), nullptr) << "the fire went with its food";
    EXPECT_EQ(Fire().cook, before.cook);
    // With the food taken back, the hearth and its wood may go.
    CookOutput out;
    ASSERT_TRUE(hearths.Collect(1, kAt, tick, out).ok());
    EXPECT_EQ(out.type, kFish);
    EXPECT_TRUE(hearths.Remove(1).ok());
    EXPECT_EQ(hearths.Find(1), nullptr);
}

TEST(HearthCommandTest, OnlyTheActionsOfTheHearthItselfHaveATendLine) {
    using Luminumbra::world::HearthAction;
    using Luminumbra::world::HearthTendCommand;
    const std::array<std::int32_t, 3> at{1000, 2000, 3000};
    EXPECT_EQ(HearthTendCommand(4, HearthAction::Light, at), "hearth.tend 4 light 1000 2000 3000");
    // Give and Collect move an item and have their own command lines: asking for a tend line
    // of them is answered with nothing, and does not throw.
    EXPECT_EQ(HearthTendCommand(4, HearthAction::Give, at), "");
    EXPECT_EQ(HearthTendCommand(4, HearthAction::Collect, at), "");
}

TEST_F(CookingHearthTest, ADishThatIsTakenLeavesAnEmptyPlaceAndNothingElseMoves) {
    Burn();
    ASSERT_TRUE(Give(kFish).ok());
    Pass(kDry, 100 * kSecond);
    const auto before = Fire();
    CookOutput peeked;
    ASSERT_TRUE(hearths.Peek(1, kAt, tick, peeked).ok());
    EXPECT_EQ(Fire().cook, before.cook) << "looking changes nothing";
    EXPECT_EQ(Fire().bed, before.bed);
    CookOutput taken;
    ASSERT_TRUE(hearths.Collect(1, kAt, tick, taken).ok());
    EXPECT_EQ(taken.type, peeked.type) << "what was seen is what is taken";
    EXPECT_EQ(taken.state, peeked.state);
    EXPECT_EQ(Fire().cook[0], CookPlace{});
    EXPECT_EQ(Fire().bed, before.bed);
}

TEST_F(CookingHearthTest, RootsBakeInTheEmbersAndAStewNeedsThePot) {
    Burn();
    ASSERT_TRUE(Give(kRoot).ok());
    EXPECT_EQ(Fire().cook[1].count, 1u) << "a root goes to the embers";
    EXPECT_EQ(Give(kRoot, 1).refusal, HearthRefusal::NoPlace) << "not onto the spit";

    ASSERT_TRUE(Give(kFish, 3).ok());
    ASSERT_TRUE(Give(kRoot, 3).ok());
    EXPECT_EQ(Fire().cook[2].count, 2u);
    ASSERT_TRUE(Give(kFish, 1).ok()) << "the spit is still free for a fish of its own";

    Pass(kDry, 130 * kSecond);
    // The finished root comes first, then the first place that holds food.
    CookOutput first;
    ASSERT_TRUE(hearths.Collect(1, kAt, tick, first).ok());
    EXPECT_EQ(first.type, kCookedFish) << "the spit is the first place that is ready";
    ASSERT_TRUE(hearths.Collect(1, kAt, tick, first).ok());
    EXPECT_EQ(first.type, kBakedRoot);
    EXPECT_TRUE(first.dish);

    Pass(kDry, 60 * kSecond); // the stew has had 190 s of 180
    CookOutput stew;
    ASSERT_TRUE(hearths.Collect(1, kAt, tick, stew).ok());
    EXPECT_EQ(stew.type, kStew);
    EXPECT_TRUE(stew.dish);
    EXPECT_EQ(Fire().cook[2], CookPlace{});
}

TEST_F(CookingHearthTest, AFishThatTheSpitCannotTakeGoesToThePotAndNeverIsLost) {
    Burn();
    // Fill embers so the extra fish overflows past both spit and embers into the pot.
    ASSERT_TRUE(Give(kRoot, 2).ok());
    ASSERT_TRUE(Give(kFish).ok());
    const auto before = Fire();
    EXPECT_EQ(Give(kFish, 1).refusal, HearthRefusal::PlaceBusy) << "one thing on the spit";
    EXPECT_EQ(Fire().cook, before.cook);
    ASSERT_TRUE(Give(kFish).ok());
    EXPECT_EQ(Fire().cook[0].count, 1u);
    EXPECT_EQ(Fire().cook[2].count, 1u);
    // A dish that is ready is not stirred by more food.
    Pass(kDry, 100 * kSecond);
    const auto ready = Fire();
    EXPECT_EQ(Give(kFish, 1).refusal, HearthRefusal::PlaceBusy);
    EXPECT_EQ(Fire().cook, ready.cook);
}

TEST_F(CookingHearthTest, EveryRefusedGiveLeavesTheHearthAsItWas) {
    Burn();
    ASSERT_TRUE(Give(kFish, 1).ok());
    const auto& items = *Shipped();
    struct Case {
        const char* what;
        std::uint32_t type;
        Luminumbra::Containers::ItemState state;
        std::uint64_t at;
        std::uint8_t place;
        HearthRefusal refusal;
    };
    const auto fish = items.FindByType(kFish)->NewState(0);
    const Case cases[] = {
        {"cooked food",
         kCookedFish,
         items.FindByType(kCookedFish)->NewState(0),
         5,
         0,
         HearthRefusal::NotForTheFire},
        {"a burnt dish",
         kBurnt,
         items.FindByType(kBurnt)->NewState(0),
         5,
         0,
         HearthRefusal::NotForTheFire},
        {"an item that does not exist", 12345u, {}, 5, 0, HearthRefusal::NotForTheFire},
        {"food that has spoiled", kFish, fish, 2'000'000, 0, HearthRefusal::GoneOff},
        {"food from the future",
         kFish,
         items.FindByType(kFish)->NewState(100),
         5,
         0,
         HearthRefusal::GoneOff},
        {"a place that does not exist", kFish, fish, 5, 4, HearthRefusal::NoPlace},
        {"a place that does not take it",
         kRoot,
         items.FindByType(kRoot)->NewState(0),
         5,
         1,
         HearthRefusal::NoPlace},
        {"a place that is full", kFish, fish, 5, 1, HearthRefusal::PlaceBusy},
    };
    for (const auto& one : cases) {
        SCOPED_TRACE(one.what);
        Hearth copy = Fire();
        const auto result = Hearths::Give(copy, items, one.type, one.state, one.at, one.place);
        EXPECT_EQ(result.refusal, one.refusal);
        EXPECT_EQ(copy.cook, Fire().cook);
        EXPECT_EQ(copy.bed, Fire().bed);
        EXPECT_EQ(copy.pile, Fire().pile);
    }
    // A hearth that is not there takes nothing.
    EXPECT_EQ(hearths.Give(2, kAt, kFish, fish, tick, 0).refusal, HearthRefusal::NoHearth);
    EXPECT_EQ(hearths.Give(1, glm::vec3{9.0f, 9.0f, 9.0f}, kFish, fish, tick, 0).refusal,
              HearthRefusal::NoHearth)
        << "an id that belongs to a hearth elsewhere";
}

TEST_F(CookingHearthTest, ALogFromTheHandBurnsLikeALogFromThePile) {
    ASSERT_TRUE(hearths.Add(1).ok());
    const auto fuel = [&] {
        std::uint64_t total = 0;
        for (const auto& slot : Fire().bed.slots)
            total += slot.log.fuel;
        return total;
    };
    const auto one = fuel();
    ASSERT_GT(one, 0u);
    ASSERT_TRUE(hearths.Give(1, kAt, kLog, Fresh(kLog), tick, 0).ok());
    EXPECT_EQ(fuel(), 2 * one) << "the carried log is a full log";
    EXPECT_EQ(Fire().PileLogs(), 2u) << "the pile is not touched";
}

// --- Time, rain and embers ---

TEST_F(CookingHearthTest, TheSameWeatherCooksTheSameHoweverTheTicksAreCut) {
    Burn();
    ASSERT_TRUE(Give(kFish).ok());
    ASSERT_TRUE(Give(kRoot).ok());
    const Hearth start = Fire();
    const auto* table = Shipped()->Cooking().get();
    // Dry, then a downpour that puts the fire out, then more of it.
    const std::vector<HearthWeatherSpan> weather{
        {.ticks = 700}, {.rain_milli = 1000, .ticks = 3300}, {.rain_milli = 200, .ticks = 400}};
    Hearth whole = start;
    Hearths::Advance(whole, weather, table);
    Hearth singly = start;
    for (const auto& span : weather)
        for (std::uint64_t i = 0; i < span.ticks; ++i) {
            auto one = span;
            one.ticks = 1;
            Hearths::Advance(singly, std::span(&one, 1), table);
        }
    EXPECT_EQ(whole.cook, singly.cook);
    EXPECT_EQ(whole.bed, singly.bed);

    // The test only means something if the rain changed the fire inside a span.
    EXPECT_NE(Hearths::Rules().StateOf(whole.bed), FuelBedState::Burning);
    EXPECT_GT(whole.cook[0].progress, 0u);
    EXPECT_LT(whole.cook[0].progress, 4400u * 1000u) << "it did not burn all the time";
}

TEST_F(CookingHearthTest, HeavyRainPutsTheFireOutAndTheFoodStopsCooking) {
    Burn();
    ASSERT_TRUE(Give(kFish).ok());
    const Hearth start = Fire();
    const auto* table = Shipped()->Cooking().get();
    Hearth dry = start;
    Hearth wet = start;
    const HearthWeatherSpan span{.ticks = 4000};
    Hearths::Advance(dry, std::span(&span, 1), table);
    const HearthWeatherSpan rain{.rain_milli = 1000, .ticks = 4000};
    Hearths::Advance(wet, std::span(&rain, 1), table);

    EXPECT_EQ(Hearths::Rules().StateOf(dry.bed), FuelBedState::Burning);
    EXPECT_NE(Hearths::Rules().StateOf(wet.bed), FuelBedState::Burning);
    EXPECT_EQ(dry.cook[0].progress, 4000u * 1000u);
    EXPECT_GT(wet.cook[0].progress, 0u) << "it cooked while it burned";
    EXPECT_LT(wet.cook[0].progress, dry.cook[0].progress);

    const auto cooked = wet.cook[0].progress;
    const HearthWeatherSpan more{.rain_milli = 1000, .ticks = 3000};
    Hearths::Advance(wet, std::span(&more, 1), table);
    EXPECT_EQ(wet.cook[0].progress, cooked) << "a fire that is out does not cook";
}

TEST_F(CookingHearthTest, EmbersOnlyCookWhatAskedForThem) {
    ASSERT_TRUE(hearths.Add(1).ok());
    ASSERT_TRUE(hearths.Light(1).ok());
    ASSERT_TRUE(hearths.PutOut(1).ok());
    Pass(kDry, 5);
    ASSERT_EQ(State(), FuelBedState::Embers);
    ASSERT_TRUE(Give(kFish, 1).ok());
    ASSERT_TRUE(Give(kRoot).ok());
    ASSERT_EQ(Fire().cook[1].count, 1u);

    Pass(kDry, 600);
    ASSERT_EQ(State(), FuelBedState::Embers);
    EXPECT_EQ(Fire().cook[0].progress, 0u) << "the spit needs flames";
    EXPECT_GT(Fire().cook[1].progress, 0u);
    EXPECT_LE(Fire().cook[1].progress, 600u * Hearths::Rules().Tuning().ember_heat_milli)
        << "embers give less than a flame";
}

TEST_F(CookingHearthTest, ALogBurnsForSixMinutes) {
    ASSERT_TRUE(hearths.Add(1).ok());
    ASSERT_TRUE(hearths.Light(1).ok());
    Pass(kDry, 5);
    ASSERT_EQ(State(), FuelBedState::Burning);
    Pass(kDry, 5 * 60 * kSecond);
    EXPECT_EQ(State(), FuelBedState::Burning) << "one log is still burning after five minutes";
    Pass(kDry, 2 * 60 * kSecond);
    EXPECT_NE(State(), FuelBedState::Burning) << "and burnt down after seven";
}

// --- Saves ---

TEST_F(CookingHearthTest, FoodOnTheFireIsSavedAndComesBackAsItWas) {
    Burn();
    ASSERT_TRUE(Give(kFish).ok());
    ASSERT_TRUE(Give(kRoot).ok());
    ASSERT_TRUE(Give(kFish, 3).ok());
    Pass(kDry, 45 * kSecond);

    std::vector<ComponentRecord> records;
    const entt::registry entities;
    const auto codec = hearths.Module().components.front();
    ASSERT_TRUE(codec.encode(&hearths, entities, records));
    std::string reason;
    ASSERT_TRUE(codec.validate(records, reason)) << reason;

    Hearths copy;
    entt::registry sink;
    codec.decode(&copy, sink, records);
    ASSERT_NE(copy.Find(1), nullptr);
    EXPECT_EQ(copy.Find(1)->cook, Fire().cook);
    EXPECT_EQ(copy.Find(1)->bed, Fire().bed);

    ASSERT_EQ(records.size(), 1u);
    EXPECT_TRUE(Hearths::Admit(records[0], Shipped().get(), tick, reason)) << reason;
}

TEST_F(CookingHearthTest, ADamagedOrForeignSaveOfFoodIsRefused) {
    Burn();
    ASSERT_TRUE(Give(kFish).ok());
    Pass(kDry, 10 * kSecond);
    std::vector<ComponentRecord> records;
    const entt::registry entities;
    const auto codec = hearths.Module().components.front();
    ASSERT_TRUE(codec.encode(&hearths, entities, records));
    ASSERT_EQ(records.size(), 1u);
    const ComponentRecord good = records[0];
    std::string reason;
    ASSERT_TRUE(Hearths::Admit(good, Shipped().get(), tick, reason)) << reason;

    // The cooking part is the last 3 places of 1 + 4 + 4 * 12 bytes.
    constexpr std::size_t kPlaceBytes = 1 + 4 + 4 * 12;
    const std::size_t spit = good.bytes.size() - kCookPlaces * kPlaceBytes;
    const auto patched = [&](std::size_t at, const std::string& bytes) {
        ComponentRecord bad = good;
        bad.bytes.replace(at, bytes.size(), bytes);
        return bad;
    };
    const std::string zero4(4, '\0');

    // The record itself refuses these.
    {
        auto bad = patched(spit, std::string(1, '\x05')); // more things than a place holds
        std::vector<ComponentRecord> one{bad};
        EXPECT_FALSE(codec.validate(one, reason));
    }
    {
        auto bad = patched(spit + 1 + 4, zero4); // a thing that is nothing
        std::vector<ComponentRecord> one{bad};
        EXPECT_FALSE(codec.validate(one, reason));
    }
    {
        auto bad = patched(spit + kPlaceBytes + 1, std::string(1, '\x01') + std::string(3, '\0'));
        std::vector<ComponentRecord> one{bad}; // heat on a place that holds nothing
        EXPECT_FALSE(codec.validate(one, reason));
    }
    // This world refuses these: they are well formed, but this world cannot cook them.
    {
        auto bad = patched(spit + 1 + 4, std::string("\x01\x02\x03\x04", 4)); // not an item
        EXPECT_FALSE(Hearths::Admit(bad, Shipped().get(), tick, reason));
        EXPECT_FALSE(reason.empty());
    }
    {
        // A cooked fish where raw food belongs.
        std::string cooked;
        for (int i = 0; i < 4; ++i)
            cooked.push_back(static_cast<char>((kCookedFish >> (8 * i)) & 0xff));
        auto bad = patched(spit + 1 + 4, cooked);
        EXPECT_FALSE(Hearths::Admit(bad, Shipped().get(), tick, reason));
    }
    {
        // Food that is made after the world's time.
        std::string later(8, '\0');
        later[3] = '\x01'; // 16 777 216 ticks, long after the world's now
        auto bad = patched(spit + 1 + 4 + 4, later);
        EXPECT_FALSE(Hearths::Admit(bad, Shipped().get(), tick, reason));
    }
    {
        // A wild root on the spit: the table has no such recipe there.
        std::string root_id;
        for (int i = 0; i < 4; ++i)
            root_id.push_back(static_cast<char>((kRoot >> (8 * i)) & 0xff));
        auto bad = patched(spit + 1 + 4, root_id);
        EXPECT_FALSE(Hearths::Admit(bad, Shipped().get(), tick, reason));
    }
    {
        // More heat than the dish ever takes.
        const std::string heat = std::string("\x40\x4b\x4c\x00", 4); // 5 000 000 units
        auto bad = patched(spit + 1, heat);
        EXPECT_FALSE(Hearths::Admit(bad, Shipped().get(), tick, reason));
    }
    // A world that has no cooking table cannot hold food on a fire.
    const auto plain = std::make_shared<ItemCatalogue>(Plain());
    EXPECT_FALSE(Hearths::Admit(good, plain.get(), tick, reason));
    EXPECT_FALSE(Hearths::Admit(good, nullptr, tick, reason));
}

TEST_F(CookingHearthTest, ARestoredFireCooksLikeTheOneThatWasNeverSaved) {
    Burn();
    ASSERT_TRUE(Give(kFish).ok());
    Pass(kDry, 50 * kSecond);

    std::vector<ComponentRecord> records;
    const entt::registry entities;
    const auto codec = hearths.Module().components.front();
    ASSERT_TRUE(codec.encode(&hearths, entities, records));
    Hearths restored;
    restored.SetItems(Shipped());
    entt::registry sink;
    codec.decode(&restored, sink, records);

    std::uint64_t later = tick;
    for (std::uint64_t i = 0; i < 60 * kSecond; ++i) {
        hearths.AdvanceTo(++tick, [](const glm::vec3&) { return kDry; });
        restored.AdvanceTo(++later, [](const glm::vec3&) { return kDry; });
    }
    ASSERT_EQ(tick, later);
    ASSERT_NE(restored.Find(1), nullptr);
    EXPECT_EQ(restored.Find(1)->cook, Fire().cook) << "a host and a joiner agree";
    CookOutput a;
    CookOutput b;
    ASSERT_TRUE(hearths.Collect(1, kAt, tick, a).ok());
    ASSERT_TRUE(restored.Collect(1, kAt, later, b).ok());
    EXPECT_EQ(a.type, kCookedFish);
    EXPECT_EQ(a.type, b.type);
    EXPECT_EQ(a.state, b.state);
}

} // namespace
