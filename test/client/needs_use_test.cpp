// Which food the use key offers, and when the needs of the own body are shown.
#include "../support/CreatureStrike.h"
#include "../support/OptionalValue.h"
#include "../support/SessionBodyWorld.h"

#include "luminumbra_client/app/NeedsUse.h"

#include "luminumbra_common/game/ItemCatalogue.h"
#include "luminumbra_common/world/BodyHealth.h"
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

TEST(NeedsDisplayTest, OnlyARowThatAsksForItShowsAFall) {
    NeedsDisplay display;
    const std::vector<NeedRow> rows{{Need::Energy, 25, 10}, {Need::Health, 60, 30, 1}};
    display.Update(rows, {100, 100, 100, 100, 100}, "a", 0.0);
    const auto hit = display.Update(rows, {100, 100, 100, 80, 90}, "a", 1.0);
    EXPECT_FALSE(hit[0].shown);
    EXPECT_TRUE(hit[1].shown);
    EXPECT_FALSE(display.Update(rows, {100, 100, 100, 80, 91}, "a", 6.0)[1].shown)
        << "slow healing stays out of the way";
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
    std::vector<Luminumbra::World::PlayerAvatar> avatars;
    const auto session = Support::SessionBodyWorld(root.root_string(), jobs, players);
    std::string error;
    const auto items = luminumbra::game::ItemCatalogue::Installed(LUMINUMBRA_SOURCE_ROOT, error);
    ASSERT_TRUE(items) << error;
    session->ConfigureOwnerContinuation(avatars, 0, false, false);
    const auto tick = [&](std::vector<Luminumbra::Net::SessionEvent> events) {
        Luminumbra::Net::SessionTickRecord record;
        record.tick = session->GetSimulationTickCount() + 1;
        record.events = std::move(events);
        return Support::AdvanceSession(*session, avatars, players, record);
    };
    ASSERT_TRUE(tick({Support::Arrival(1, Support::StandingEye(*session, 100.0f, 100.0f))}));
    ASSERT_TRUE(tick({}));
    const auto id = Luminumbra::World::SessionBodyKey(1).id;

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
    EXPECT_EQ(values[4], 100) << "nobody hurt this one";
    EXPECT_FALSE(ReadNeeds(*session, id + 77));

    // The world learns the saved choice, and is asked again only after a while.
    auto& health = *session->Health();
    DeathCostChoice choice;
    EXPECT_FALSE(choice.Update(*session, id, "drop", 1.0)) << "it is so already";
    EXPECT_EQ(choice.Update(*session, id, "keep", 1.0), 1u);
    EXPECT_FALSE(choice.Update(*session, id, "keep", 1.1));
    EXPECT_EQ(choice.Update(*session, id, "keep", 1.1 + DeathCostChoice::kAskSeconds), 1u);
    ASSERT_EQ(session
                  ->SubmitCommand("health.death_cost " + std::to_string(id) + " 1",
                                  {Luminumbra::Commands::EntryPoint::Shortcut,
                                   Luminumbra::Commands::Authority::Authoritative})
                  .status,
              Luminumbra::Commands::Status::Queued);
    ASSERT_TRUE(tick({}));
    EXPECT_FALSE(choice.Update(*session, id, "keep", 100.0));
    EXPECT_FALSE(choice.Update(*session, id + 77, "lose", 100.0));

    // So does the free camera, both ways.
    WatchingNotice free_camera;
    EXPECT_FALSE(free_camera.Update(*session, id, false, 1.0)) << "it is so already";
    EXPECT_FALSE(free_camera.Update(*session, 0, true, 1.0)) << "nobody is there";
    EXPECT_EQ(free_camera.Update(*session, id, true, 1.0), true);
    EXPECT_FALSE(free_camera.Update(*session, id, true, 1.1));
    ASSERT_EQ(session
                  ->SubmitCommand("hunters.watching " + std::to_string(id) + " 1",
                                  {Luminumbra::Commands::EntryPoint::Shortcut,
                                   Luminumbra::Commands::Authority::Authoritative})
                  .status,
              Luminumbra::Commands::Status::Queued);
    ASSERT_TRUE(tick({}));
    EXPECT_FALSE(free_camera.Update(*session, id, true, 100.0));
    EXPECT_EQ(free_camera.Update(*session, id, false, 100.0), false);

    // A death is told until the body gets up.
    EXPECT_EQ(DownNotice(*session, id), "");
    auto own =
        Support::Value(health.Find(id) ? std::optional(health.Find(id)->health) : std::nullopt);
    own.health = 1;
    ASSERT_TRUE(health.Set(id, own));
    EXPECT_EQ(Support::Value(ReadNeeds(*session, id))[4], 1) << "not dead yet";
    const auto feet = session->BodyRoster()
                          .Find(Luminumbra::World::SessionBodyKey(1))
                          ->ledger.state()
                          .position_mm;
    ASSERT_TRUE(Luminumbra::TestSupport::VisitAndStrike(
        *session,
        {.creature = 9,
         .target = Luminumbra::World::SessionBodyKey(1),
         .from_mm = {feet[0], feet[1] + 800, feet[2] + 1200},
         .at_mm = {feet[0], feet[1] + 1000, feet[2] + 200},
         .mass_g = 2'000,
         .closing_mm_s = 5'000}));
    ASSERT_TRUE(tick({}));
    const auto notice = DownNotice(*session, id);
    EXPECT_NE(notice.find("An animal"), std::string::npos) << notice;
    EXPECT_NE(notice.find("You keep"), std::string::npos) << notice;
    EXPECT_NE(notice.find("in 8 s"), std::string::npos) << notice;
    EXPECT_EQ(Support::Value(ReadNeeds(*session, id))[4], 0);
}

TEST(DeathCostNamesTest, AnUnknownNameDropsTheGear) {
    EXPECT_EQ(DeathCostOf("drop"), 0u);
    EXPECT_EQ(DeathCostOf("keep"), 1u);
    EXPECT_EQ(DeathCostOf("lose"), 2u);
    EXPECT_EQ(DeathCostOf("?"), 0u);
}

} // namespace
