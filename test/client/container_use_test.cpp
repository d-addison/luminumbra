// What a player sees and hears of a chest: its prompt, its screen, putting the held item away,
// its sounds and its look. And how items look without an installed model.

#include "../support/SessionBodyWorld.h"

#include "luminumbra_client/app/CommandResultFeed.h"
#include "luminumbra_client/app/ContainerDraws.h"
#include "luminumbra_client/app/ContainerUse.h"
#include "luminumbra_client/app/KitBrowser.h"
#include "luminumbra_client/app/StandInShapes.h"
#include "luminumbra_client/audio/WorldSounds.h"
#include "luminumbra_client/debug/DeveloperConsole.h"
#include "luminumbra_common/game/ItemCatalogue.h"
#include "luminumbra_common/game/SessionInput.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <span>
#include <variant>

namespace {
namespace Support = Luminumbra::TestSupport;
namespace Box = Luminumbra::Containers;
namespace Net = Luminumbra::Net;
using namespace Luminumbra::Client::App;
using namespace Luminumbra::world;
using Luminumbra::Client::UI::ItemSide;
using Luminumbra::Client::UI::ItemSpot;
using luminumbra::game::ItemCatalogue;
using Luminumbra::World::SessionBodyKey;

std::shared_ptr<const ItemCatalogue> Shipped() {
    static const auto items = [] {
        std::string error;
        auto read = ItemCatalogue::Installed(
            Luminumbra::Filesystem::PathFromUtf8(LUMINUMBRA_SOURCE_ROOT), error);
        if (!read)
            throw std::runtime_error(error);
        return read;
    }();
    return items;
}

SessionActionKind KindOf(ContainerAct act) {
    switch (act) {
        case ContainerAct::Open:
            return SessionActionKind::OpenContainer;
        case ContainerAct::Close:
            return SessionActionKind::CloseContainer;
        case ContainerAct::Take:
            return SessionActionKind::TakeOut;
        case ContainerAct::TakeToPack:
            return SessionActionKind::TakeToPack;
        case ContainerAct::PutFromPack:
            return SessionActionKind::PutFromPack;
        case ContainerAct::TakeAll:
            return SessionActionKind::TakeAll;
        case ContainerAct::Store:
            break;
    }
    return SessionActionKind::PutIn;
}
SessionActionKind KindOf(PackAct act) {
    switch (act) {
        case PackAct::Stow:
            return SessionActionKind::StowInPack;
        case PackAct::Hold:
            return SessionActionKind::HoldFromPack;
        case PackAct::Eat:
            return SessionActionKind::EatFromPack;
        case PackAct::Make:
            return SessionActionKind::MakeItem;
        case PackAct::Repair:
            return SessionActionKind::RepairItem;
        case PackAct::Arrange:
            break;
    }
    return SessionActionKind::ArrangePack;
}
using Asked = std::variant<ContainerRequest, PackRequest>;
constexpr ItemSpot ChestSpot(std::uint32_t slot) {
    return {ItemSide::Chest, slot};
}
constexpr ItemSpot PackSpot(std::uint32_t slot) {
    return {ItemSide::Pack, slot};
}
constexpr ItemSpot kHand{ItemSide::Hand};

// Two players at one chest. The screen of player 1 asks through the shared session.
class ContainerUseTest : public testing::Test {
protected:
    static constexpr double kTick = 1.0 / 30.0;

    Support::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    SessionPlayers players;
    std::vector<Luminumbra::World::PlayerAvatar> avatars;
    std::unique_ptr<GameSession> session;
    std::map<std::uint64_t, std::uint32_t> sequences;
    std::vector<Asked> asked;
    ContainerScreen screen;
    std::uint32_t chest = 0;
    double now = 10.0;

    void SetUp() override {
        jobs.startup(1);
        session =
            Support::SessionBodyWorld(root.root_string(), jobs, players, {}, [](GameSession& game) {
                std::string error;
                game.SetItems(Shipped());
                if (!game.RegisterPlayModules(error))
                    throw std::runtime_error(error);
            });
        session->ConfigureOwnerContinuation(avatars, 0, false, false);
        ASSERT_TRUE(Tick({Support::Arrival(1, Support::StandingEye(*session, 100.0f, 100.0f)),
                          Support::Arrival(2, Support::StandingEye(*session, 101.2f, 100.0f))}));
        ASSERT_TRUE(Wait(10));
        const float y = session->GetWorldSystem()->GetTerrainHeightAt(100.6f, 101.5f);
        const auto at = SessionActionAim({100.6f, y, 101.5f});
        if (!at) {
            FAIL() << "at is missing";
        }
        chest = session->PlacedContainers()->Place("ruin_chest", *at, 0);
        ASSERT_NE(chest, 0u);
        State().store.slots[2] = {"log", 2};
        State().store.slots[4] = {"stone", 1};
    }
    Box::ContainerComponent& State() const {
        const auto& all = *session->PlacedContainers();
        return const_cast<Box::ContainerComponent&>(*all.StateOf(*all.Find(chest)));
    }
    ContainerHands Hands(std::uint64_t body = 1) {
        const auto ask = [this](const auto& request) {
            asked.emplace_back(request);
        };
        return {.session = *session, .body = body, .send = ask, .pack = ask};
    }
    bool Tick(std::vector<Net::SessionEvent> events = {},
              std::vector<Net::SessionInput> inputs = {}) {
        Net::SessionTickRecord record;
        record.tick = session->GetSimulationTickCount() + 1;
        record.events = std::move(events);
        record.inputs = std::move(inputs);
        now += kTick;
        return Support::AdvanceSession(*session, avatars, players, record);
    }
    bool Wait(int ticks) {
        for (int i = 0; i < ticks; ++i)
            if (!Tick())
                return false;
        return true;
    }
    // Sends what was asked, one request for each time that the player may act.
    bool Deliver(std::uint64_t player = 1) {
        for (const auto& request : std::exchange(asked, {})) {
            const auto* hands = players.actions().Find(player);
            while (hands && session->GetSimulationTickCount() + 1 < hands->ready_tick)
                if (!Tick())
                    return false;
            SessionAction action{.sequence = ++sequences[player]};
            if (const auto* use = std::get_if<ContainerRequest>(&request)) {
                action.kind = KindOf(use->act);
                action.aim_mm = session->PlacedContainers()->Find(use->id)->position_mm;
                action.subject = ContainerSubject(*use);
            } else {
                const auto& pack = std::get<PackRequest>(request);
                const auto body = session->BodyParticipantMotion(SessionBodyKey(player));
                const auto at = body ? SessionActionAim(body->position) : std::nullopt;
                if (!at)
                    return false;
                action.kind = KindOf(pack.act);
                action.aim_mm = *at;
                action.subject = PackSubject(pack);
            }
            if (!Tick({}, {{player, JoinSessionInput(action, {})}}))
                return false;
        }
        return true;
    }
    std::string Held(std::uint64_t player) const {
        const auto* held = session->HeldItemOf(SessionBodyKey(player));
        const auto* item = held ? Shipped()->FindByType(held->type) : nullptr;
        return item ? item->container_id : "";
    }
    std::uint32_t InPack(std::uint64_t player, const std::string& item) const {
        std::uint32_t count = 0;
        for (const auto& stack : session->Packs()->Of(player).slots)
            count += stack.item_id == item ? stack.count : 0;
        return count;
    }
    // Shows the page once more, and lets the world do what was asked there.
    bool Do() {
        return screen.Update(Hands(), nullptr, now) && Deliver() &&
               screen.Update(Hands(), nullptr, now);
    }
    bool OtherLeaves() {
        return Tick({{Net::SessionEventKind::Depart, 2, 1, {}}});
    }
    bool OpenIt() {
        screen.Open(Hands(), chest, now);
        return screen.Update(Hands(), nullptr, now) && Deliver() && Wait(12) &&
               screen.Update(Hands(), nullptr, now) && State().lid == Box::LidState::Open;
    }
};

TEST_F(ContainerUseTest, TheUseKeyMeansTheChestInFrontOfThePlayer) {
    const auto& all = *session->PlacedContainers();
    const auto at = glm::dvec3(all.Find(chest)->Position());
    const glm::dvec3 eye(100.0, at.y + 1.6, 100.0);
    const auto front = glm::normalize(at - eye);
    const auto* seen = ContainerInSight(Hands(), eye, front);
    ASSERT_NE(seen, nullptr);
    EXPECT_EQ(seen->id, chest);
    EXPECT_EQ(ContainerPrompt(*seen, all, "F"), "<div><strong>F</strong> Open chest</div>");
    EXPECT_EQ(ContainerPrompt(*seen, all, ""), "") << "no key is bound";
    EXPECT_EQ(ContainerInSight(Hands(), eye, -front), nullptr) << "behind the player";
    EXPECT_EQ(ContainerInSight(Hands(0), eye, front), nullptr) << "nobody";
}

TEST_F(ContainerUseTest, TheScreenTakesStoresAndClosesThroughTheSession) {
    ASSERT_TRUE(OtherLeaves()) << "a chest stays open for whoever still stands at it";
    ASSERT_TRUE(OpenIt());
    EXPECT_EQ(screen.shown(), chest);
    auto view = DescribeContainer(Hands(), chest);
    if (!view) {
        FAIL() << "view is missing";
    }
    EXPECT_EQ(view->title, "Chest");
    ASSERT_EQ(view->rows.size(), 8u);
    EXPECT_EQ(view->rows[2].name, "Log");
    EXPECT_EQ(view->rows[2].count, 2u);
    EXPECT_TRUE(view->rows[2].can_move);
    EXPECT_TRUE(view->can_take_all);
    EXPECT_EQ(view->pack.size(), 12u);
    EXPECT_EQ(view->pack_load, "0 of 12");
    EXPECT_EQ(view->notice, "");

    screen.Hold(ChestSpot(2));
    ASSERT_TRUE(Do());
    EXPECT_EQ(Held(1), "log");
    view = DescribeContainer(Hands(), chest);
    if (!view) {
        FAIL() << "view is missing";
    }
    EXPECT_EQ(view->rows[2].count, 1u);
    EXPECT_EQ(view->hand.name, "Log");
    EXPECT_TRUE(view->hand.can_move);

    screen.Move(kHand, ChestSpot(0));
    ASSERT_TRUE(Do());
    EXPECT_EQ(Held(1), "");
    EXPECT_EQ(State().store.slots[2].count, 2u);

    screen.Close();
    EXPECT_FALSE(screen.Update(Hands(), nullptr, now));
    screen.Leave(Hands());
    EXPECT_EQ(screen.shown(), 0u);
    ASSERT_TRUE(Deliver());
    ASSERT_TRUE(Wait(12));
    EXPECT_EQ(State().lid, Box::LidState::Closed);
}

TEST_F(ContainerUseTest, AClickBringsAPlaceToTheOtherSideAndLightsIt) {
    ASSERT_TRUE(OpenIt());
    screen.Move(ChestSpot(2));
    ASSERT_TRUE(Do());
    EXPECT_EQ(InPack(1, "log"), 2u);
    EXPECT_TRUE(State().store.slots[2].empty());
    EXPECT_TRUE(screen.view().pack[0].lit);
    EXPECT_FALSE(screen.view().pack[1].lit);
    ASSERT_TRUE(screen.Update(Hands(), nullptr, now + 2.0));
    EXPECT_FALSE(screen.view().pack[0].lit) << "for a moment only";

    screen.Move(PackSpot(0));
    ASSERT_TRUE(Do());
    EXPECT_EQ(InPack(1, "log"), 0u);

    screen.TakeAll();
    ASSERT_TRUE(Do());
    EXPECT_EQ(InPack(1, "log"), 2u);
    EXPECT_EQ(InPack(1, "stone"), 1u);

    screen.Hold(PackSpot(0));
    ASSERT_TRUE(Do());
    ASSERT_TRUE(Wait(2));
    EXPECT_EQ(InPack(1, "log"), 1u);
    EXPECT_NE(Held(1), "");
    ASSERT_TRUE(screen.Update(Hands(), nullptr, now));
    screen.Move(kHand);
    ASSERT_TRUE(Do());
    EXPECT_EQ(InPack(1, "log"), 2u);
    EXPECT_EQ(Held(1), "");
}

TEST_F(ContainerUseTest, ThePackOpensWithoutAChestAndFeedsThePlayer) {
    auto pack = session->Packs()->Of(1);
    pack.slots[0] = {"berries", 3};
    pack.slots[1] = {"stone", 2};
    ASSERT_TRUE(session->Packs()->Set(1, pack));
    ASSERT_TRUE(screen.OpenPack(Hands()));
    EXPECT_EQ(screen.shown(), ContainerScreen::kPackOnly);
    ASSERT_TRUE(screen.Update(Hands(), nullptr, now));
    const auto& view = screen.view();
    EXPECT_EQ(view.title, "") << "no chest";
    EXPECT_TRUE(view.rows.empty());
    EXPECT_TRUE(view.pack[0].can_eat);
    EXPECT_FALSE(view.pack[1].can_eat);
    EXPECT_EQ(view.pack[0].picture, "item-shape-berries") << "it has no model yet";

    screen.Eat(PackSpot(1));
    screen.TakeAll();
    screen.Move(PackSpot(4));
    screen.Move(PackSpot(0), ChestSpot(0));
    ASSERT_TRUE(screen.Update(Hands(), nullptr, now));
    EXPECT_TRUE(asked.empty()) << "none of these mean anything here";

    screen.Eat(PackSpot(0));
    ASSERT_TRUE(screen.Update(Hands(), nullptr, now));
    ASSERT_EQ(asked.size(), 1u);
    EXPECT_EQ(std::get<PackRequest>(asked[0]),
              (PackRequest{.act = PackAct::Eat, .item = ContainerItemTag("berries")}));
    asked.clear();

    screen.Move(PackSpot(1), PackSpot(7));
    ASSERT_TRUE(Do());
    EXPECT_EQ(session->Packs()->Of(1).slots[7].item_id, "stone");
    screen.Move(PackSpot(7));
    ASSERT_TRUE(Do());
    ASSERT_TRUE(Wait(2));
    EXPECT_EQ(Held(1), "stone") << "a click brings it into the hand";

    screen.Leave(Hands());
    EXPECT_TRUE(asked.empty()) << "there is no lid";
    EXPECT_EQ(screen.shown(), 0u);
    EXPECT_FALSE(screen.OpenPack(Hands(0))) << "nobody";
}

TEST_F(ContainerUseTest, APackMoveSoundsWhenTheWorldDidItAndNotWhenItRefusedIt) {
    ASSERT_TRUE(OtherLeaves());
    ASSERT_TRUE(Wait(2));
    const auto* traits = Shipped()->ContainerTraits().Find("log");
    ASSERT_NE(traits, nullptr);
    auto pack = session->Packs()->Of(1);
    pack.slots[0] = {"log", traits->max_stack};
    pack.slots[1] = {"log", traits->max_stack};
    pack.slots[2] = {"stone", 1};
    ASSERT_TRUE(session->Packs()->Set(1, pack));

    PackSounds sounds;
    auto own = LocalContainerHands(*session, nullptr, nullptr, &sounds);
    std::vector<SessionActionKind> heard;
    // As the frame does it: one drain, then the reader.
    CommandResultFeed feed;
    const auto settle = [&] {
        feed.BeginFrame();
        feed.Drain(*session);
        sounds.Settle(feed.Results(), [&](SessionActionKind kind) { heard.push_back(kind); });
    };
    // The command is only queued when it is asked. Nothing is heard before its tick.
    own.pack({.act = PackAct::Arrange, .slot = 0, .to = 1, .item = ContainerItemTag("log")});
    EXPECT_EQ(sounds.waiting(), 1u);
    settle();
    EXPECT_TRUE(heard.empty());
    // Onto a full stack of the same kind there is no room: refused, so silent.
    ASSERT_TRUE(Wait(2));
    settle();
    EXPECT_TRUE(heard.empty());
    EXPECT_EQ(sounds.waiting(), 0u);
    EXPECT_EQ(session->Packs()->Of(1).slots[0].count, traits->max_stack);

    own.pack({.act = PackAct::Arrange, .slot = 2, .to = 5, .item = ContainerItemTag("stone")});
    ASSERT_TRUE(Wait(2));
    settle();
    EXPECT_EQ(heard, std::vector{SessionActionKind::ArrangePack});
    EXPECT_EQ(session->Packs()->Of(1).slots[5].item_id, "stone");
    EXPECT_EQ(sounds.waiting(), 0u);
}

// The fault was in the frame: the developer console took the session's results first, so the
// pack sounds never saw them. Every reader of a frame must see the same batch, in any order.
TEST_F(ContainerUseTest, EveryReaderOfAFramesCommandResultsSeesTheSameBatchInAnyOrder) {
    ASSERT_TRUE(OtherLeaves());
    ASSERT_TRUE(Wait(2));
    auto pack = session->Packs()->Of(1);
    pack.slots[2] = {"stone", 1};
    ASSERT_TRUE(session->Packs()->Set(1, pack));

    for (const bool console_first : {true, false}) {
        SCOPED_TRACE(console_first ? "console first" : "pack sounds first");
        const int from = console_first ? 2 : 5;
        const int to = console_first ? 5 : 2;
        PackSounds sounds;
        auto own = LocalContainerHands(*session, nullptr, nullptr, &sounds);
        own.pack({.act = PackAct::Arrange,
                  .slot = static_cast<std::uint32_t>(from),
                  .to = static_cast<std::uint32_t>(to),
                  .item = ContainerItemTag("stone")});
        ASSERT_TRUE(Wait(2));

        Luminumbra::Client::Debug::DeveloperConsole console;
        std::vector<SessionActionKind> heard;
        const auto hear = [&](SessionActionKind kind) {
            heard.push_back(kind);
        };
        const auto report = [&](std::span<const Luminumbra::Commands::HistoryEntry> results) {
            console.ReportSessionResults(results);
        };
        const auto console_lines = [&] {
            std::size_t lines = 0;
            for (const auto& record : console.Log()->Snapshot())
                lines += record.message.find("pack.use") != std::string::npos;
            return lines;
        };

        CommandResultFeed feed;
        feed.BeginFrame();
        feed.Drain(*session);
        EXPECT_TRUE(session->TakeCommandResults().empty())
            << "the frame's drain is the only one: nothing is left to take";
        if (console_first) {
            report(feed.Results());
            sounds.Settle(feed.Results(), hear);
        } else {
            sounds.Settle(feed.Results(), hear);
            report(feed.Results());
        }
        EXPECT_EQ(heard, std::vector{SessionActionKind::ArrangePack});
        EXPECT_EQ(sounds.waiting(), 0u);
        EXPECT_EQ(console_lines(), 1u);
        EXPECT_EQ(session->Packs()->Of(1).slots[to].item_id, "stone");

        // The next frame does not read this batch again.
        feed.BeginFrame();
        EXPECT_TRUE(feed.Results().empty());
    }
}

TEST_F(ContainerUseTest, AHostHearsOneRequestAtATime) {
    ASSERT_TRUE(OpenIt());
    auto hands = Hands();
    hands.pause = 0.25;
    screen.Move(ChestSpot(2));
    screen.Move(ChestSpot(4));
    ASSERT_TRUE(screen.Update(hands, nullptr, now));
    EXPECT_EQ(asked.size(), 1u);
    ASSERT_TRUE(screen.Update(hands, nullptr, now + 0.1));
    EXPECT_EQ(asked.size(), 1u);
    ASSERT_TRUE(screen.Update(hands, nullptr, now + 0.3));
    EXPECT_EQ(asked.size(), 2u);
}

TEST_F(ContainerUseTest, AClickOnWhatSomebodyElseTookGivesNothingElse) {
    ASSERT_TRUE(OpenIt());
    screen.Hold(ChestSpot(4));
    ASSERT_TRUE(screen.Update(Hands(), nullptr, now));
    const auto mine = std::exchange(asked, {});
    asked = {ContainerRequest{ContainerAct::Take, chest, 4, ContainerItemTag("stone")}};
    ASSERT_TRUE(Deliver(2));
    State().store.slots[4] = {"log", 1}; // and put something else there
    asked = mine;
    ASSERT_TRUE(Deliver());
    EXPECT_EQ(Held(2), "stone");
    EXPECT_EQ(Held(1), "");
    EXPECT_EQ(State().store.slots[4].count, 1u);
}

TEST_F(ContainerUseTest, TheScreenGoesWhenTheChestIsShutOrNothingAnswers) {
    ASSERT_TRUE(OpenIt());
    State().lid = Box::LidState::Closed;
    EXPECT_FALSE(screen.Update(Hands(), nullptr, now)) << "somebody else shut it";
    screen.Leave(Hands());
    asked.clear();

    screen.Open(Hands(), chest, now);
    EXPECT_TRUE(screen.Update(Hands(), nullptr, now + 1.0));
    EXPECT_FALSE(screen.Update(Hands(), nullptr, now + 5.0)) << "the request was lost";
    screen.Open(Hands(), chest + 9, now);
    EXPECT_FALSE(screen.Update(Hands(), nullptr, now)) << "there is no such chest";
}

TEST_F(ContainerUseTest, PuttingAwayOpensTheChestFirst) {
    ASSERT_TRUE(OtherLeaves()) << "a chest stays open for whoever still stands at it";
    ASSERT_TRUE(OpenIt());
    screen.Hold(ChestSpot(2));
    ASSERT_TRUE(screen.Update(Hands(), nullptr, now));
    ASSERT_TRUE(Deliver());
    screen.Leave(Hands());
    ASSERT_TRUE(Deliver());
    ASSERT_TRUE(Wait(12));
    ASSERT_EQ(State().lid, Box::LidState::Closed);
    ASSERT_EQ(Held(1), "log");

    screen.PutAway(Hands(), now);
    for (int tick = 0; tick < 20; ++tick) {
        screen.Continue(Hands(), now);
        ASSERT_TRUE(Deliver());
        ASSERT_TRUE(Wait(1));
    }
    EXPECT_EQ(Held(1), "");
    EXPECT_EQ(State().store.slots[2].count, 2u);
    screen.PutAway(Hands(), now);
    EXPECT_TRUE(asked.empty()) << "nothing is held";
}

TEST_F(ContainerUseTest, TheLidAndAStoredItemAreHeardOnceEach) {
    auto& all = *session->PlacedContainers();
    (void)all.DrainEvents();
    ASSERT_TRUE(OpenIt());
    EXPECT_EQ(ContainerSounds(all.DrainEvents(), all, Shipped().get()).size(), 1u);
    screen.Hold(ChestSpot(2));
    ASSERT_TRUE(Do()); // the page must show the log in the hand before it can be moved
    EXPECT_TRUE(ContainerSounds(all.DrainEvents(), all, Shipped().get()).empty())
        << "taking is the hand's sound";
    screen.Move(kHand, ChestSpot(0));
    ASSERT_TRUE(screen.Update(Hands(), nullptr, now));
    ASSERT_TRUE(Deliver());
    const auto stored = ContainerSounds(all.DrainEvents(), all, Shipped().get());
    ASSERT_EQ(stored.size(), 1u);
    EXPECT_FALSE(stored[0].material.empty());

    // Nothing passes through the hand between a pack and the chest, so the item itself is heard.
    asked = {ContainerRequest{ContainerAct::TakeToPack, chest, 2, ContainerItemTag("log")}};
    ASSERT_TRUE(Deliver());
    EXPECT_EQ(ContainerSounds(all.DrainEvents(), all, Shipped().get()).size(), 1u);
    asked = {ContainerRequest{ContainerAct::PutFromPack, chest, 0, ContainerItemTag("log")}};
    ASSERT_TRUE(Deliver());
    EXPECT_EQ(ContainerSounds(all.DrainEvents(), all, Shipped().get()).size(), 1u);
}

TEST_F(ContainerUseTest, AChestIsDrawnWhereItStandsAndItsLidMoves) {
    ContainerDraws draws;
    const auto* all = session->PlacedContainers();
    const auto at = all->Find(chest)->Position();
    const auto closed = draws.Frame(all, at);
    ASSERT_NE(closed, nullptr);
    EXPECT_EQ(draws.Frame(all, at), closed) << "nothing changed";
    double low = 1e9, high = -1e9;
    for (const auto& draw : closed->draws) {
        low = std::min(low, draw.world_bounds.minimum[1]);
        high = std::max(high, draw.world_bounds.maximum[1]);
        EXPECT_NEAR(0.5 * (draw.world_bounds.minimum[0] + draw.world_bounds.maximum[0]), at.x, 0.4);
    }
    EXPECT_NEAR(low, at.y, 0.01);
    EXPECT_NEAR(high, at.y + 0.55, 0.02);

    ASSERT_TRUE(OpenIt());
    const auto open = draws.Frame(all, at);
    ASSERT_NE(open, nullptr);
    double raised = -1e9;
    for (const auto& draw : open->draws)
        raised = std::max(raised, draw.world_bounds.maximum[1]);
    EXPECT_GT(raised, high + 0.2);

    const auto world = std::make_shared<const Luminumbra::Rendering::StaticDrawSnapshot>();
    EXPECT_EQ(draws.AddTo(world)->draws.size(), open->draws.size());
    EXPECT_EQ(draws.Frame(all, at + glm::vec3(500.0f, 0.0f, 0.0f)), nullptr);
    EXPECT_EQ(draws.AddTo(world), world);
    EXPECT_EQ(draws.Frame(nullptr, at), nullptr) << "a world without containers";
}

TEST(StandInItemTest, EveryShippedItemHasAShapeUntilItsModelIsInstalled) {
    for (const auto& [type, name] : Shipped()->Types()) {
        const auto& item = *Shipped()->FindByType(type);
        const auto model = ItemModel(std::nullopt, Shipped().get(), item.type);
        if (!model) {
            FAIL() << item.container_id << " has no model";
        }
        ASSERT_NE(model->draws, nullptr) << item.container_id;
        EXPECT_EQ(model->material, item.sound);
        EXPECT_LT(model->position.y, 0.0) << "it stands on the ground";
        for (const auto& draw : model->draws->draws)
            for (int axis = 0; axis < 3; ++axis) {
                const auto i = static_cast<std::size_t>(axis);
                EXPECT_LT(draw.mesh->bounds.minimum[i], 0.0f);
                EXPECT_LT(draw.mesh->bounds.maximum[i], 0.5f);
            }
        KitPlacement kit;
        kit.draws = std::make_shared<const Luminumbra::Rendering::StaticDrawSnapshot>();
        const auto installed = ItemModel(kit, Shipped().get(), item.type);
        if (!installed) {
            FAIL() << "installed is missing";
        }
        EXPECT_EQ(installed->draws, kit.draws);
    }
    EXPECT_FALSE(ItemModel(std::nullopt, Shipped().get(), 1u));
    EXPECT_FALSE(ItemModel(std::nullopt, nullptr, 1u));
    EXPECT_EQ(FindStandInItem("nothing"), nullptr);
}

} // namespace
