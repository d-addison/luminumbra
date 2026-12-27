// The packs of the players: places and stacks, the hand, saves, joining players and leaving.

#include "../support/OptionalValue.h"
#include "../support/SessionBodyWorld.h"

#include "luminumbra_common/containers/ContainerOps.h"
#include "luminumbra_common/game/ItemCatalogue.h"
#include "luminumbra_common/game/MakingTable.h"
#include "luminumbra_common/game/RuntimeCheckpoint.h"
#include "luminumbra_common/game/SessionInput.h"
#include "luminumbra_common/game/ThrownItems.h"
#include "luminumbra_common/world/BodyNeeds.h"
#include "luminumbra_common/world/BodyPacks.h"
#include "luminumbra_common/world/WorldContainers.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>

namespace {
namespace Support = Luminumbra::TestSupport;
namespace Box = Luminumbra::Containers;
using namespace Luminumbra::Net;
using namespace Luminumbra::world;
using luminumbra::game::ItemCatalogue;
using Luminumbra::World::PlayerAvatar;
using Luminumbra::World::SessionBodyKey;
using Result = SessionActionResult;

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

void WithItems(GameSession& world) {
    std::string error;
    world.SetItems(Shipped());
    if (!world.RegisterPlayModules(error))
        throw std::runtime_error(error);
}

using Counts = std::map<std::string, std::uint32_t>;

class BodyPacksTest : public testing::Test {
protected:
    Support::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    SessionPlayers players;
    std::vector<PlayerAvatar> avatars;
    std::unique_ptr<GameSession> session;

    void SetUp() override {
        jobs.startup(1);
        session = Support::SessionBodyWorld(root.root_string(), jobs, players, {}, WithItems);
        session->ConfigureOwnerContinuation(avatars, 0, false, false);
        ASSERT_TRUE(Tick({Support::Arrival(1, Support::StandingEye(*session, 100.0f, 100.0f)),
                          Support::Arrival(2, Support::StandingEye(*session, 104.0f, 100.0f))}));
        ASSERT_TRUE(Wait(10));
    }
    bool Tick(std::vector<SessionEvent> events = {}) {
        SessionTickRecord record;
        record.tick = session->GetSimulationTickCount() + 1;
        record.events = std::move(events);
        return Support::AdvanceSession(*session, avatars, players, record);
    }
    bool Wait(int ticks) {
        for (int i = 0; i < ticks; ++i)
            if (!Tick())
                return false;
        return true;
    }
    BodyPacks& Packs() const {
        return *session->Packs();
    }
    void Give(std::uint64_t player, std::size_t slot, const char* item, std::uint32_t count) const {
        auto pack = Packs().Of(SessionBodyKey(player).id);
        pack.slots[slot] = {item, count};
        ASSERT_TRUE(Packs().Set(SessionBodyKey(player).id, pack));
    }
    Box::ItemStack Place(std::uint64_t player, std::size_t slot) const {
        return Packs().Of(SessionBodyKey(player).id).slots[slot];
    }
    // One act, and the tick in which the hand changes.
    Result Do(std::uint64_t player, const PackRequest& request) {
        const auto result = Packs().Use(SessionBodyKey(player), request);
        EXPECT_TRUE(Wait(2));
        return result;
    }
    const GroundObject* Held(std::uint64_t player) const {
        return session->HeldItemOf(SessionBodyKey(player));
    }
    // The packs that somebody left behind.
    static std::vector<const Box::ContainerComponent*> Left(const GameSession& game) {
        std::vector<const Box::ContainerComponent*> left;
        const auto& all = *game.PlacedContainers();
        for (const auto& placed : all.All())
            if (const auto* state = all.StateOf(placed);
                state && state->definition_id == WorldContainers::kLeftPack)
                left.push_back(state);
        return left;
    }
    // Everything in packs, in left packs, in hands and on the ground.
    static Counts Everything(const GameSession& game) {
        Counts counts;
        const auto add = [&](std::uint32_t type) {
            const auto* item = Shipped()->FindByType(type);
            ++counts[item ? item->container_id : "?"];
        };
        for (const auto& pack : game.Packs()->All())
            for (const auto& stack : pack.store.slots)
                if (!stack.empty())
                    counts[stack.item_id] += stack.count;
        for (const auto* state : Left(game))
            for (const auto& stack : state->store.slots)
                if (!stack.empty())
                    counts[stack.item_id] += stack.count;
        for (const auto& held : game.BodyCustody())
            if (held.retained)
                add(held.retained->type);
        for (const auto& [id, object] : game.GetGroundObjects().objects())
            add(object.type);
        return counts;
    }
};

TEST(PackRequestTest, ARequestSurvivesItsActionAndItsCommand) {
    const PackRequest request{PackAct::Arrange, 11, 4, ContainerItemTag("wild_root")};
    EXPECT_EQ(PackRequestOf(PackAct::Arrange, PackSubject(request)), request);
    EXPECT_EQ(PackCommand({PackAct::Hold, 3, 0, 7}), "pack.use hold 3 0 7");
    EXPECT_EQ(PackCommand({PackAct::Make, 0, 0, 5}), "pack.use make 0 0 5");
    EXPECT_EQ(PackRequestOf(PackAct::Repair, PackSubject({PackAct::Repair, 4, 0, 9})),
              (PackRequest{PackAct::Repair, 4, 0, 9}));
}

TEST_F(BodyPacksTest, AnItemGoesFromThePackToTheHandAndBack) {
    ASSERT_NO_FATAL_FAILURE(Give(1, 2, "log", 2));
    const auto before = Everything(*session);
    const auto log = ContainerItemTag("log");
    EXPECT_EQ(Do(1, {PackAct::Stow}), Result::NothingHeld);
    EXPECT_EQ(Do(1, {PackAct::Hold, 3, 0, log}), Result::NothingThere);
    EXPECT_EQ(Do(1, {PackAct::Hold, 2, 0, ContainerItemTag("stone")}), Result::NothingThere)
        << "another item than the player saw";
    EXPECT_EQ(Do(1, {PackAct::Hold, 12, 0, log}), Result::Unsupported);
    ASSERT_EQ(Do(1, {PackAct::Hold, 2, 0, log}), Result::Done);
    ASSERT_NE(Held(1), nullptr);
    EXPECT_EQ(Place(1, 2).count, 1u);
    EXPECT_EQ(Do(1, {PackAct::Hold, 2, 0, log}), Result::HandsFull);
    EXPECT_EQ(Everything(*session), before);
    ASSERT_EQ(Do(1, {PackAct::Stow}), Result::Done);
    EXPECT_EQ(Held(1), nullptr);
    EXPECT_EQ(Place(1, 2).count, 2u) << "with its own kind";
    EXPECT_EQ(Everything(*session), before);
    EXPECT_TRUE(Place(2, 2).empty()) << "everybody has a pack of their own";
}

TEST_F(BodyPacksTest, AFullPackRefusesAndTheHandKeepsItsItem) {
    const auto* log = Shipped()->FindByContainerId("log");
    ASSERT_NE(log, nullptr);
    ASSERT_NO_FATAL_FAILURE(Give(1, 0, "log", 1));
    ASSERT_EQ(Do(1, {PackAct::Hold, 0, 0, ContainerItemTag("log")}), Result::Done);
    for (std::size_t slot = 0; slot < BodyPacks::kPlaces; ++slot)
        ASSERT_NO_FATAL_FAILURE(Give(1, slot, "log", log->stack));
    const auto before = Everything(*session);
    EXPECT_EQ(Do(1, {PackAct::Stow}), Result::NoRoom);
    EXPECT_NE(Held(1), nullptr);
    EXPECT_EQ(Everything(*session), before);
    ASSERT_NO_FATAL_FAILURE(Give(1, 7, "log", log->stack - 1));
    EXPECT_EQ(Do(1, {PackAct::Stow}), Result::Done);
    EXPECT_EQ(Place(1, 7).count, log->stack);
}

TEST_F(BodyPacksTest, PlacesJoinTheSameKindAndSwapAnother) {
    const auto limit = Shipped()->FindByContainerId("stone")->stack;
    ASSERT_NO_FATAL_FAILURE(Give(1, 0, "stone", 3));
    ASSERT_NO_FATAL_FAILURE(Give(1, 1, "stone", limit - 1));
    ASSERT_NO_FATAL_FAILURE(Give(1, 2, "berries", 4));
    const auto stone = ContainerItemTag("stone");
    ASSERT_EQ(Do(1, {PackAct::Arrange, 0, 1, stone}), Result::Done);
    EXPECT_EQ(Place(1, 0).count, 2u);
    EXPECT_EQ(Place(1, 1).count, limit);
    EXPECT_EQ(Do(1, {PackAct::Arrange, 0, 1, stone}), Result::NoRoom);
    ASSERT_EQ(Do(1, {PackAct::Arrange, 0, 2, stone}), Result::Done);
    EXPECT_EQ(Place(1, 0).item_id, "berries");
    EXPECT_EQ(Place(1, 2).item_id, "stone");
    ASSERT_EQ(Do(1, {PackAct::Arrange, 2, 11, stone}), Result::Done);
    EXPECT_TRUE(Place(1, 2).empty());
    EXPECT_EQ(Place(1, 11).count, 2u);
    EXPECT_EQ(Do(1, {PackAct::Arrange, 11, 11, stone}), Result::Unsupported);
}

TEST_F(BodyPacksTest, FoodIsEatenFromThePack) {
    ASSERT_NO_FATAL_FAILURE(Give(1, 4, "berries", 2));
    ASSERT_NO_FATAL_FAILURE(Give(1, 5, "stone", 1));
    const auto berries = ContainerItemTag("berries");
    EXPECT_EQ(Do(1, {PackAct::Eat, 5, 0, ContainerItemTag("stone")}), Result::NotFood);
    EXPECT_EQ(Do(1, {PackAct::Eat, 4, 0, berries}), Result::NotHungry);
    EXPECT_EQ(Place(1, 4).count, 2u) << "nothing is wasted";
    ASSERT_EQ(session
                  ->SubmitCommand("needs.set " + std::to_string(SessionBodyKey(1).id) + " 1 0 0.2",
                                  {Luminumbra::Commands::EntryPoint::Headless,
                                   Luminumbra::Commands::Authority::Authoritative,
                                   Luminumbra::Commands::Permission::Modify})
                  .status,
              Luminumbra::Commands::Status::Queued);
    ASSERT_TRUE(Wait(2));
    EXPECT_EQ(Do(1, {PackAct::Eat, 4, 0, berries}), Result::Done);
    EXPECT_EQ(Place(1, 4).count, 1u);
}

TEST_F(BodyPacksTest, ALostLinkKeepsThePackAndLeavingPutsItDownWhole) {
    ASSERT_NO_FATAL_FAILURE(Give(1, 0, "log", 3));
    ASSERT_NO_FATAL_FAILURE(Give(1, 7, "stone", 5));
    ASSERT_NO_FATAL_FAILURE(Give(2, 0, "stone", 2));
    const auto before = Everything(*session);
    const auto feet = avatars[0].position;
    ASSERT_TRUE(Tick({{SessionEventKind::Suspend, 1, 1, {}}}));
    EXPECT_EQ(Place(1, 0).count, 3u);
    EXPECT_TRUE(Left(*session).empty());
    ASSERT_TRUE(Tick({{SessionEventKind::Resume, 1, 2, {}}}));
    EXPECT_EQ(Place(1, 0).count, 3u);
    ASSERT_TRUE(Tick({{SessionEventKind::Suspend, 1, 2, {}}}));
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 1, 2, {}}}));
    EXPECT_TRUE(Place(1, 0).empty());
    EXPECT_TRUE(session->GetGroundObjects().objects().empty()) << "not one object for each piece";
    const auto left = Left(*session);
    ASSERT_EQ(left.size(), 1u);
    EXPECT_EQ(left[0]->store.slots[0].count, 3u);
    EXPECT_EQ(left[0]->store.slots[7].count, 5u);
    const auto at = session->PlacedContainers()->All().front().Position();
    EXPECT_NEAR(at.x, feet.x, 0.1f);
    EXPECT_NEAR(at.y, feet.y, 0.5f);
    EXPECT_NEAR(at.z, feet.z, 0.1f);
    EXPECT_EQ(Place(2, 0).count, 2u);
    EXPECT_EQ(Everything(*session), before);
    // Nobody has to be near, and time does not take it.
    ASSERT_TRUE(Wait(60));
    EXPECT_EQ(Everything(*session), before);
}

TEST_F(BodyPacksTest, TheHandJoinsTheLeftPackOnlyWhenThePlaceExpires) {
    const auto log = ContainerItemTag("log");
    ASSERT_NO_FATAL_FAILURE(Give(1, 2, "log", 1));
    ASSERT_NO_FATAL_FAILURE(Give(2, 2, "log", 1));
    ASSERT_EQ(Do(1, {PackAct::Hold, 2, 0, log}), Result::Done);
    ASSERT_EQ(Do(2, {PackAct::Hold, 2, 0, log}), Result::Done);
    ASSERT_NE(Held(1), nullptr);
    ASSERT_NE(Held(2), nullptr);
    const auto before = Everything(*session);
    ASSERT_TRUE(Tick({{SessionEventKind::Suspend, 1, 1, {}}}));
    ASSERT_NE(Held(1), nullptr) << "kept with the place";
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 1, 1, {}}}));
    EXPECT_TRUE(session->GetGroundObjects().objects().empty());
    ASSERT_EQ(Left(*session).size(), 1u) << "also when the pack was empty";
    EXPECT_EQ(Left(*session)[0]->store.slots[0].item_id, "log");
    EXPECT_EQ(Left(*session)[0]->store.slots[0].count, 1u);
    EXPECT_EQ(Everything(*session), before);

    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 2, 1, {}}}));
    EXPECT_EQ(session->GetGroundObjects().objects().size(), 1u) << "left by choice";
    EXPECT_EQ(Left(*session).size(), 1u);
    EXPECT_EQ(Everything(*session), before);
}

TEST_F(BodyPacksTest, FullStoresKeepDepartingItemsAndFlights) {
    const auto* log = Shipped()->FindByContainerId("log");
    ASSERT_NE(log, nullptr);
    const auto at = avatars.front().position;
    const auto spawn = [&] {
        return session->SpawnGroundObject(log->type, at, log->despawn_after, log->payload);
    };
    const auto belt = spawn();
    ASSERT_NE(belt, 0u);
    SessionTickRecord pick;
    pick.tick = session->GetSimulationTickCount() + 1;
    const auto aim = Support::Value(SessionActionAim(at));
    const SessionAction action{1, SessionActionKind::PickUp, aim, 0};
    pick.inputs.push_back({1, JoinSessionInput(action, {})});
    ASSERT_TRUE(Support::AdvanceSession(*session, avatars, players, pick));
    ASSERT_NE(players.actions().Find(1), nullptr);
    ASSERT_EQ(Support::Value(players.actions().Find(1)->items.front()).id, belt);
    ASSERT_NO_FATAL_FAILURE(Give(1, 0, "log", 1));
    const PackRequest hold{PackAct::Hold, 0, 0, ContainerItemTag("log")};
    ASSERT_EQ(Do(1, hold), Result::Done);
    ASSERT_NE(Held(1), nullptr);
    const auto grip = Held(1)->id;
    const auto stack = Shipped()->FindByContainerId("stone")->stack;
    for (std::size_t slot = 0; slot < BodyPacks::kPlaces; ++slot)
        ASSERT_NO_FATAL_FAILURE(Give(1, slot, "stone", stack));
    ASSERT_NO_FATAL_FAILURE(Give(2, 0, "log", 1));
    ASSERT_TRUE(Tick({{SessionEventKind::Suspend, 1, 1, {}}}));
    const auto flight = Support::Value(session->TakeGroundObject(spawn()));
    auto& thrown = *session->Thrown();
    ASSERT_TRUE(thrown.Launch(1, flight, {0, -1000, 0}));

    auto& ground = const_cast<GroundObjectStore&>(session->GetGroundObjects());
    auto& ledger = const_cast<ActiveRegionLedger&>(session->GetActiveRegionLedger());
    const auto before = ground;
    auto filler = flight;
    filler.flags = GroundObject::kSettled;
    do {
        ASSERT_TRUE(ledger.allocate_persistent_id(filler.id));
    } while (ground.insert(filler));
    ASSERT_EQ(Packs().Use(SessionBodyKey(2), hold), Result::Unavailable);
    ASSERT_EQ(Place(2, 0).count, 1u);
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 1, 1, {}}}));
    for (std::uint64_t i = 0; i <= ThrownItems::kMaxTicks; ++i)
        thrown.Step(*session, session->GetSimulationTickCount() + i);
    ASSERT_EQ(Left(*session).size(), 1u);
    EXPECT_EQ(Held(1), nullptr);
    EXPECT_EQ(players.actions().Find(1), nullptr);
    ASSERT_EQ(session->WaitingDrops().size(), 2u);
    for (const auto id : {belt, grip}) {
        EXPECT_EQ(std::ranges::count(session->WaitingDrops(), id, &GroundObject::id), 1);
        EXPECT_EQ(ground.find(id), nullptr);
    }
    ASSERT_TRUE(thrown.Flies(flight.id));
    EXPECT_EQ(ground.find(flight.id), nullptr);
    ASSERT_TRUE(players.actions().ItemsFit(*session));

    ground = before;
    ASSERT_TRUE(Wait(2));
    EXPECT_TRUE(session->WaitingDrops().empty());
    EXPECT_TRUE(thrown.items().empty());
    for (const auto id : {belt, grip, flight.id})
        EXPECT_NE(ground.find(id), nullptr);
    const auto counts = Everything(*session);
    EXPECT_EQ(counts.at("log"), 4u);
    EXPECT_EQ(counts.at("stone"), BodyPacks::kPlaces * stack);
}

TEST_F(BodyPacksTest, WhatFindsNoRoomInTheLeftPackLiesOnTheGround) {
    ASSERT_NO_FATAL_FAILURE(Give(1, 0, "log", 1));
    ASSERT_EQ(Do(1, {PackAct::Hold, 0, 0, ContainerItemTag("log")}), Result::Done);
    ASSERT_NE(Held(1), nullptr);
    const auto stack = Shipped()->FindByContainerId("stone")->stack;
    for (std::size_t slot = 0; slot < BodyPacks::kPlaces; ++slot)
        ASSERT_NO_FATAL_FAILURE(Give(1, slot, "stone", stack));
    const auto before = Everything(*session);
    ASSERT_TRUE(Tick({{SessionEventKind::Suspend, 1, 1, {}}}));
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 1, 1, {}}}));
    EXPECT_EQ(session->GetGroundObjects().objects().size(), 1u);
    EXPECT_EQ(Left(*session).size(), 1u);
    EXPECT_EQ(Everything(*session), before);
}

TEST_F(BodyPacksTest, ALeftPackGoesOnceItIsEmptyAndClosed) {
    ASSERT_NO_FATAL_FAILURE(Give(1, 0, "log", 3));
    const auto before = Everything(*session);
    auto& all = *session->PlacedContainers();
    const auto feet = SessionActionAim(avatars[1].position);
    if (!feet) {
        FAIL() << "nobody stands there";
        return;
    }
    const auto id = all.LeavePack(Packs().Of(SessionBodyKey(1).id),
                                  {(*feet)[0] + 500, (*feet)[1] + 3000, (*feet)[2]});
    ASSERT_NE(id, 0u);
    ASSERT_TRUE(Packs().Set(SessionBodyKey(1).id, Packs().Of(99)));
    EXPECT_NEAR(all.Find(id)->Position().y, avatars[1].position.y, 0.5f) << "it does not float";
    ASSERT_TRUE(Wait(3));
    const auto use = [&](ContainerAct act) {
        const auto answer = all.Use(SessionBodyKey(2), {act, id});
        EXPECT_TRUE(Wait(2));
        return answer;
    };
    ASSERT_EQ(use(ContainerAct::Open), ContainerAnswer::Done);
    ASSERT_EQ(use(ContainerAct::TakeAll), ContainerAnswer::Done);
    EXPECT_NE(all.Find(id), nullptr) << "still open";
    EXPECT_EQ(Place(2, 0).count, 3u);
    ASSERT_EQ(use(ContainerAct::Close), ContainerAnswer::Done);
    EXPECT_EQ(all.Find(id), nullptr);
    EXPECT_TRUE(Left(*session).empty());
    EXPECT_EQ(Everything(*session), before);
}

TEST_F(BodyPacksTest, AFullPackCanBeLeft) {
    std::size_t slot = 0;
    for (const auto& [type, id] : Shipped()->Types()) {
        const auto* item = Shipped()->FindByType(type);
        if (item && item->payload == 0 && slot < BodyPacks::kPlaces) {
            ASSERT_NO_FATAL_FAILURE(Give(1, slot++, item->container_id.c_str(), item->stack));
        }
    }
    while (slot < BodyPacks::kPlaces)
        ASSERT_NO_FATAL_FAILURE(
            Give(1, slot++, "stone", Shipped()->FindByContainerId("stone")->stack));
    const auto before = Everything(*session);
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 1, 1, {}}}));
    EXPECT_EQ(Left(*session).size(), 1u);
    EXPECT_TRUE(session->Packs()->All().empty());
    EXPECT_EQ(Everything(*session), before);
}

TEST_F(BodyPacksTest, AJoiningPlayerSeesTheSamePacks) {
    ASSERT_NO_FATAL_FAILURE(Give(1, 0, "log", 3));
    ASSERT_NO_FATAL_FAILURE(Give(2, 11, "berries", 7));
    // The host can provision the next player before the join reaches the roster.
    ASSERT_NO_FATAL_FAILURE(Give(3, 3, "log", 4));
    ASSERT_NO_FATAL_FAILURE(Give(3, 4, "log", 3));
    ASSERT_TRUE(Wait(2));
    ASSERT_EQ(Place(3, 3).count, 4u);
    ASSERT_EQ(Place(3, 4).count, 3u);
    ASSERT_TRUE(Left(*session).empty());
    RuntimeCheckpointReport report;
    std::string checkpoint;
    const auto captured = RuntimeCheckpoint::Capture(*session, report);
    ASSERT_TRUE(captured) << report.error;
    ASSERT_TRUE(captured->Encode(checkpoint, report)) << report.error;
    SessionPlayers joined;
    auto copy = RuntimeCheckpoint::Restore(
        checkpoint,
        Support::SessionBodyWorld(root.root_string(), jobs, joined, {}, WithItems),
        root.path(),
        report);
    ASSERT_TRUE(copy) << report.error;
    std::string error;
    ASSERT_TRUE(joined.BindRestored(copy->session(), error)) << error;
    EXPECT_EQ(Everything(copy->session()), Everything(*session));
    EXPECT_EQ(copy->session().Packs()->Of(SessionBodyKey(2).id).slots[11].count, 7u);
    EXPECT_EQ(joined.Hash(copy->session()), players.Hash(*session));

    SessionTickRecord arrival;
    arrival.tick = session->GetSimulationTickCount() + 1;
    arrival.events = {Support::Arrival(3, Support::StandingEye(*session, 108.0f, 100.0f))};
    ASSERT_TRUE(Support::AdvanceSession(*session, avatars, players, arrival));
    ASSERT_TRUE(Support::AdvanceSession(copy->session(), copy->avatars(), joined, arrival));
    const auto provisioned = copy->session().Packs()->Of(SessionBodyKey(3).id);
    EXPECT_EQ(provisioned.slots[3].count, 4u);
    EXPECT_EQ(provisioned.slots[4].count, 3u);
    EXPECT_TRUE(Left(copy->session()).empty());
    EXPECT_EQ(joined.Hash(copy->session()), players.Hash(*session));
}

// A replay is told before its start which recorded packages are scripts that it has to load.
TEST_F(BodyPacksTest, TheContentOfTheGameIsNotAScriptPackage) {
    const auto recorded = session->PackageIdentities();
    ASSERT_FALSE(recorded.empty());
    for (const auto& package : recorded)
        EXPECT_TRUE(GameSession::IsPlayContent(package.id)) << package.id;
    EXPECT_FALSE(GameSession::IsPlayContent("test.breeze"));
}

TEST_F(BodyPacksTest, ASaveKeepsEveryPack) {
    session = std::make_unique<GameSession>();
    session->SetRootPath(root.root_string());
    session->SetJobSystem(&jobs);
    session->SetActiveRegionsEnabled(true);
    WithItems(*session);
    ASSERT_TRUE(session->CreateWorld("Packs", "1337", "default")) << session->GetWorldOpenError();
    ASSERT_NO_FATAL_FAILURE(Give(1, 3, "log", 2));
    ASSERT_NO_FATAL_FAILURE(Give(5, 0, "stone", 1));
    const auto before = Everything(*session);
    const auto save = root.path() / "packs";
    ASSERT_TRUE(session->SaveWorldStateTo(save, nullptr, true));
    ASSERT_NO_FATAL_FAILURE(Give(1, 3, "berries", 9));
    ASSERT_NO_FATAL_FAILURE(Give(5, 0, "berries", 9));
    ASSERT_TRUE(session->LoadWorldStateFrom(save)) << session->GetWorldOpenError();
    EXPECT_EQ(Everything(*session), before);
    EXPECT_EQ(Place(1, 3).count, 2u);
    EXPECT_EQ(Place(5, 0).count, 1u);
}

// Making, wearing and repairing in the pack, for the owner and for a guest alike.
std::uint32_t RecipeNumber(std::string_view id) {
    const auto recipes = Shipped()->Making()->Recipes();
    for (std::size_t i = 0; i < recipes.size(); ++i)
        if (recipes[i].id == id)
            return static_cast<std::uint32_t>(i);
    throw std::runtime_error("No recipe " + std::string(id));
}

TEST_F(BodyPacksTest, MakingTakesItsInputsAndAddsItsOutputForEveryPlayer) {
    for (const std::uint64_t player : {std::uint64_t{1}, std::uint64_t{2}}) {
        ASSERT_NO_FATAL_FAILURE(Give(player, 0, "stone", 2));
        ASSERT_NO_FATAL_FAILURE(Give(player, 1, "stick", 3));
        ASSERT_NO_FATAL_FAILURE(Give(player, 2, "fibre", 1));
        ASSERT_EQ(Do(player, {PackAct::Make, 0, 0, RecipeNumber("make-knife")}), Result::Done)
            << player;
        EXPECT_EQ(Place(player, 0).count, 1u);
        EXPECT_EQ(Place(player, 1).count, 2u);
        std::uint32_t knives = 0;
        for (const auto& stack : Packs().Of(SessionBodyKey(player).id).slots)
            if (stack.item_id == "knife")
                knives += stack.count;
        EXPECT_EQ(knives, 1u) << player;
        EXPECT_EQ(Do(player, {PackAct::Make, 0, 0, RecipeNumber("make-knife")}), Result::Missing)
            << "the fibre is gone";
    }
}

TEST_F(BodyPacksTest, MakingWithoutRoomOrFireChangesNothing) {
    ASSERT_NO_FATAL_FAILURE(Give(1, 0, "stone", 2));
    ASSERT_NO_FATAL_FAILURE(Give(1, 1, "stick", 2));
    ASSERT_NO_FATAL_FAILURE(Give(1, 2, "fibre", 2));
    for (std::size_t place = 3; place < BodyPacks::kPlaces; ++place)
        ASSERT_NO_FATAL_FAILURE(Give(1, place, "basket", 1));
    const auto before = Packs().Of(SessionBodyKey(1).id);
    EXPECT_EQ(Do(1, {PackAct::Make, 0, 0, RecipeNumber("make-knife")}), Result::NoRoom);
    EXPECT_EQ(Packs().Of(SessionBodyKey(1).id), before);
    EXPECT_EQ(Do(1, {PackAct::Make, 0, 0, RecipeNumber("make-digging-stick")}), Result::NeedsFire)
        << "a recipe of the fire, and no fire burns here";
    EXPECT_EQ(Packs().Of(SessionBodyKey(1).id), before);
    EXPECT_EQ(Do(1, {PackAct::Make, 0, 0, 9000}), Result::NothingThere) << "no such recipe";
}

TEST_F(BodyPacksTest, AWornToolIsMendedAndNeverLost) {
    // Four stones, a knife at 10 and a repair of 40 points a stone: 50, 90, then 100 (the cap)
    // with the third stone; the fourth repair finds the knife whole and keeps the last stone.
    Box::ItemStack knife{"knife", 1, {}};
    knife.state.condition = 10;
    auto pack = Packs().Of(SessionBodyKey(1).id);
    pack.slots[0] = knife;
    pack.slots[1] = {"stone", 4, {}};
    ASSERT_TRUE(Packs().Set(SessionBodyKey(1).id, pack));
    ASSERT_EQ(Shipped()->Making()->RepairGain(), 40u) << "the numbers below are for 40";
    const auto mend = [&] {
        return Do(1, {PackAct::Repair, 0, 0, ContainerItemTag("knife")});
    };
    ASSERT_EQ(mend(), Result::Done);
    EXPECT_EQ(Place(1, 0).state.condition, 50);
    EXPECT_EQ(Place(1, 1).count, 3u);
    EXPECT_EQ(Do(1, {PackAct::Repair, 1, 0, ContainerItemTag("stone")}), Result::NotAccepted)
        << "a stone is no tool";
    EXPECT_EQ(Place(1, 1).count, 3u);
    ASSERT_EQ(mend(), Result::Done);
    EXPECT_EQ(Place(1, 0).state.condition, 90);
    ASSERT_EQ(mend(), Result::Done);
    EXPECT_EQ(Place(1, 0).state.condition, 100) << "40 points on 90 stop at whole";
    EXPECT_EQ(Place(1, 1).count, 1u);
    EXPECT_EQ(mend(), Result::Whole);
    EXPECT_EQ(Place(1, 1).count, 1u) << "a whole tool uses no material";
    EXPECT_EQ(Place(1, 0).item_id, "knife");
}

// A worn-out tool without material to mend it is still in the pack.
TEST_F(BodyPacksTest, AWornOutToolWithoutMaterialStays) {
    Box::ItemStack knife{"knife", 1, {}};
    knife.state.condition = 0;
    auto pack = Packs().Of(SessionBodyKey(1).id);
    pack.slots[0] = knife;
    ASSERT_TRUE(Packs().Set(SessionBodyKey(1).id, pack));
    EXPECT_EQ(Do(1, {PackAct::Repair, 0, 0, ContainerItemTag("knife")}), Result::Missing);
    EXPECT_EQ(Place(1, 0), knife);
}

TEST_F(BodyPacksTest, ASaveKeepsWearAndTheAgeOfDriedFood) {
    session = std::make_unique<GameSession>();
    session->SetRootPath(root.root_string());
    session->SetJobSystem(&jobs);
    session->SetActiveRegionsEnabled(true);
    WithItems(*session);
    ASSERT_TRUE(session->CreateWorld("Packs", "1337", "default")) << session->GetWorldOpenError();
    // Food cannot be older than the world, so the world ages first.
    for (int i = 0; i < 10; ++i)
        ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
    const auto made = session->GetSimulationTickCount() - 3;
    ASSERT_GE(session->GetSimulationTickCount(), 4u);
    Box::ItemStack hatchet{"hatchet", 1, {}};
    hatchet.state.condition = 37;
    Box::ItemStack dried{"dried_fish", 4, {}};
    dried.state.made_tick = made;
    auto pack = Packs().Of(SessionBodyKey(1).id);
    pack.slots[0] = hatchet;
    pack.slots[1] = dried;
    ASSERT_TRUE(Packs().Set(SessionBodyKey(1).id, pack));
    const auto save = root.path() / "worn";
    ASSERT_TRUE(session->SaveWorldStateTo(save, nullptr, true));
    pack.slots[0] = {};
    pack.slots[1] = {};
    ASSERT_TRUE(Packs().Set(SessionBodyKey(1).id, pack));
    ASSERT_TRUE(session->LoadWorldStateFrom(save)) << session->GetWorldOpenError();
    EXPECT_EQ(Place(1, 0), hatchet);
    EXPECT_EQ(Place(1, 1), dried);
    const auto* fish = Shipped()->FindByContainerId("dried_fish");
    ASSERT_NE(fish, nullptr);
    EXPECT_FALSE(fish->Spoiled(Place(1, 1).state, made + fish->keep_ticks - 1));
    EXPECT_TRUE(fish->Spoiled(Place(1, 1).state, made + fish->keep_ticks));
}

TEST_F(BodyPacksTest, NobodyFindsThePackOfAStranger) {
    ASSERT_NO_FATAL_FAILURE(Give(1, 3, "log", 2));
    // Player 5 was a guest of a session that nobody can return to.
    ASSERT_NO_FATAL_FAILURE(Give(5, 0, "stone", 1));
    const auto before = Everything(*session);
    SessionPlayers host;
    auto own = avatars;
    ASSERT_EQ(own.size(), 2u);
    ASSERT_TRUE(host.AdoptHost(*session, own, own.size()));
    EXPECT_EQ(Place(1, 3).count, 2u);
    EXPECT_TRUE(Place(5, 0).empty());
    EXPECT_EQ(Left(*session).size(), 1u);
    EXPECT_EQ(Everything(*session), before);
}

TEST(BodyPacksRecordTest, ImpossibleRecordsAreRefused) {
    BodyPacks packs;
    const auto codec = packs.Module().components.front();
    auto pack = packs.Of(1);
    pack.slots[0] = {"log", 4};
    ASSERT_TRUE(packs.Set(1, pack));
    std::vector<Luminumbra::ComponentRecord> records;
    const entt::registry registry;
    ASSERT_TRUE(codec.encode(codec.state, registry, records));
    ASSERT_EQ(records.size(), 1u);
    std::string reason;
    EXPECT_TRUE(codec.validate_with_state(codec.state, records, reason)) << reason;
    const auto refused = [&](auto change) {
        auto bad = records;
        change(bad.front());
        return !codec.validate_with_state(codec.state, bad, reason);
    };
    EXPECT_TRUE(refused([](auto& record) { record.entity = 0; }));
    EXPECT_TRUE(refused([](auto& record) { record.bytes.pop_back(); }));
    EXPECT_TRUE(refused([](auto& record) { record.bytes.push_back('x'); }));
    EXPECT_TRUE(refused([](auto& record) { record.bytes[0] = 0; })) << "an item without a count";
    EXPECT_TRUE(refused([](auto& record) { record.bytes[3] = 127; })) << "far too many";
    EXPECT_TRUE(refused([](auto& record) { record.bytes[5] = ' '; })) << "no item name";
    EXPECT_TRUE(refused([](auto& record) { record.bytes.at(8) = 101; })) << "bad condition";
    pack.slots[0] = {};
    ASSERT_TRUE(packs.Set(1, pack));
    EXPECT_TRUE(packs.All().empty()) << "an empty pack needs no record";
}

} // namespace
