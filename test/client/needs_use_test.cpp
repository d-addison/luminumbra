// Which food the use key offers, and when the needs of the own body are shown.
#include "../support/OptionalValue.h"
#include "../support/SessionBodyWorld.h"

#include "luminumbra_client/app/NeedsUse.h"

#include "luminumbra_common/game/ItemCatalogue.h"
#include "luminumbra_common/world/BodyNeeds.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace {

using namespace Luminumbra::Client::App;
namespace Support = Luminumbra::TestSupport;

const std::vector<NeedRow> kRows{
    {Need::Food, 50, 25}, {Need::Warmth, 50, 25}, {Need::Dryness, 50, 25}, {Need::Energy, 25, 10}};

TEST(NeedsDisplayTest, NothingShowsWhileThePlayerIsFine) {
    NeedsDisplay display;
    for (double now = 0; now < 20; now += 1)
        for (const auto& row : display.Update(kRows, {80, 100, 100, 60}, "a", now)) {
            EXPECT_FALSE(row.shown);
            EXPECT_FALSE(row.worsened);
        }
}

TEST(NeedsDisplayTest, ALowNeedShowsAloneAndIsHeardOnce) {
    NeedsDisplay display;
    (void)display.Update(kRows, {60, 100, 100, 100}, "a", 0);
    auto rows = display.Update(kRows, {49, 100, 100, 100}, "a", 1);
    EXPECT_TRUE(rows[0].shown);
    EXPECT_TRUE(rows[0].worsened);
    EXPECT_EQ(rows[0].level, NeedLevel::Low);
    EXPECT_FALSE(rows[1].shown);
    rows = display.Update(kRows, {48, 100, 100, 100}, "a", 60);
    EXPECT_TRUE(rows[0].shown) << "it stays while it is low";
    EXPECT_FALSE(rows[0].worsened);
    rows = display.Update(kRows, {24, 100, 100, 100}, "a", 61);
    EXPECT_EQ(rows[0].level, NeedLevel::Bad);
    EXPECT_TRUE(rows[0].worsened);
}

TEST(NeedsDisplayTest, AMealShowsForAMoment) {
    NeedsDisplay display;
    (void)display.Update(kRows, {60, 100, 100, 100}, "a", 0);
    EXPECT_TRUE(display.Update(kRows, {85, 100, 100, 100}, "a", 1)[0].shown);
    EXPECT_TRUE(display.Update(kRows, {85, 100, 100, 100}, "a", 5)[0].shown);
    EXPECT_FALSE(
        display.Update(kRows, {85, 100, 100, 100}, "a", 1.1 + NeedsDisplay::kShowSeconds)[0].shown);
}

TEST(NeedsDisplayTest, AValueAtItsLimitDoesNotFlicker) {
    NeedsDisplay display;
    (void)display.Update(kRows, {100, 60, 100, 100}, "a", 0);
    int heard = 0;
    for (int i = 0; i < 20; ++i) {
        const auto& rows = display.Update(kRows, {100, 49 + i % 3, 100, 100}, "a", 1.0 + i);
        heard += rows[1].worsened ? 1 : 0;
        EXPECT_TRUE(rows[1].shown);
    }
    EXPECT_EQ(heard, 1);
    EXPECT_EQ(display.Update(kRows, {100, 56, 100, 100}, "a", 30)[1].level, NeedLevel::Fine);
}

TEST(NeedsDisplayTest, AnotherWorldStartsWithoutACue) {
    NeedsDisplay display;
    (void)display.Update(kRows, {100, 100, 100, 100}, "a", 0);
    const auto rows = display.Update(kRows, {20, 100, 100, 100}, "b", 1);
    EXPECT_TRUE(rows[0].shown);
    EXPECT_FALSE(rows[0].worsened);
}

TEST(NeedsDisplayTest, TheSurvivalRuleIsToldOnceInEveryWorld) {
    NeedsDisplay display;
    EXPECT_FALSE(display.Announce("a", false));
    EXPECT_TRUE(display.Announce("a", true));
    EXPECT_FALSE(display.Announce("a", true));
    EXPECT_TRUE(display.Announce("b", true));
    EXPECT_FALSE(display.Announce("c", false));
    EXPECT_TRUE(display.Announce("b", true));
}

TEST(EatPromptTest, ItNamesTheKeyAndTheFood) {
    EXPECT_EQ(EatPrompt("cooked fish", "F"), "<div><strong>F</strong> Eat cooked fish</div>");
    EXPECT_EQ(EatPrompt("a", "<"), "<div><strong>&lt;</strong> Eat a</div>");
}

TEST(FoodAtHandTest, OnlyAHungryPlayerWithFoodIsAsked) {
    Support::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    Luminumbra::world::SessionPlayers players;
    std::vector<Luminumbra::world::PlayerAvatar> avatars;
    const auto session = Support::SessionBodyWorld(root.root_string(), jobs, players);
    std::string error;
    const auto items = luminumbra::game::ItemCatalogue::Installed(LUMINUMBRA_SOURCE_ROOT, error);
    ASSERT_TRUE(items) << error;
    session->ConfigureOwnerContinuation(avatars, 0, false, false);
    const auto tick = [&](std::vector<Luminumbra::world::SessionEvent> events) {
        Luminumbra::world::SessionTickRecord record;
        record.tick = session->GetSimulationTickCount() + 1;
        record.events = std::move(events);
        return Support::AdvanceSession(*session, avatars, players, record);
    };
    ASSERT_TRUE(tick({Support::Arrival(1, Support::StandingEye(*session, 100.0f, 100.0f))}));
    ASSERT_TRUE(tick({}));
    const auto id = Luminumbra::world::SessionBodyKey(1).id;

    Luminumbra::world::SessionHands hands;
    const auto carry = [&](bool food) {
        const auto& types = items->Types();
        const auto found = std::ranges::find_if(types, [&](const auto& entry) {
            return food ? entry.second == "cooked-fish"
                        : items->FindByType(entry.first)->food_milli == 0;
        });
        ASSERT_NE(found, types.end());
        hands.items[hands.in_hand].emplace().type = found->first;
    };
    ASSERT_NO_FATAL_FAILURE(carry(true));
    EXPECT_FALSE(FoodAtHand(*session, id, &hands)) << "a world without items has no food";
    session->SetItems(items);
    EXPECT_FALSE(FoodAtHand(*session, id, &hands)) << "a full player is not asked";

    ASSERT_EQ(session
                  ->SubmitCommand("needs.set " + std::to_string(id) + " 0.6 0.25 0.2",
                                  {Luminumbra::Commands::EntryPoint::Headless,
                                   Luminumbra::Commands::Authority::Authoritative,
                                   Luminumbra::Commands::Permission::Modify})
                  .status,
              Luminumbra::Commands::Status::Queued);
    ASSERT_TRUE(tick({}));
    EXPECT_EQ(FoodAtHand(*session, id, &hands), "cooked fish");
    EXPECT_FALSE(FoodAtHand(*session, id, nullptr));
    EXPECT_FALSE(FoodAtHand(*session, id + 77, &hands));
    ASSERT_NO_FATAL_FAILURE(carry(false));
    EXPECT_FALSE(FoodAtHand(*session, id, &hands));

    const auto values = Support::Value(ReadNeeds(*session, id));
    EXPECT_NEAR(values[0], 20, 1);
    EXPECT_NEAR(values[1], 60, 1);
    EXPECT_NEAR(values[2], 75, 1) << "dryness, not wetness";
    EXPECT_GT(values[3], 50);
    EXPECT_FALSE(ReadNeeds(*session, id + 77));
}

} // namespace
