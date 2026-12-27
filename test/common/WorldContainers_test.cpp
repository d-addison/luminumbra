// The containers of a world: they stand beside ruins, two players share one without doubling or
// losing anything, and saves and joining players carry them.

#include "../support/OptionalValue.h"
#include "../support/SessionBodyWorld.h"
#include "../support/StatefulItems.h"

#include "luminumbra_common/components/SimulationIdentityComponent.h"
#include "luminumbra_common/game/ItemCatalogue.h"
#include "luminumbra_common/game/RuntimeCheckpoint.h"
#include "luminumbra_common/game/SessionInput.h"
#include "luminumbra_common/game/ThrownItems.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/BodyNeeds.h"
#include "luminumbra_common/world/BodyPacks.h"
#include "luminumbra_common/world/Hearths.h"
#include "luminumbra_common/world/PlaceDiscovery.h"
#include "luminumbra_common/world/StructurePlacement.h"
#include "luminumbra_common/world/WorldContainers.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <utility>

namespace {
namespace Support = Luminumbra::TestSupport;
namespace Box = Luminumbra::Containers;
using namespace Luminumbra::Net;
using namespace Luminumbra::world;
using Luminumbra::Vec3;
using luminumbra::game::ItemCatalogue;
using Luminumbra::World::PlayerAvatar;
using Luminumbra::World::SessionBodyKey;
using Kind = SessionActionKind;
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

class WorldContainersTest : public testing::Test {
protected:
    Support::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    SessionPlayers players;
    std::vector<PlayerAvatar> avatars;
    std::unique_ptr<GameSession> session;
    std::map<std::uint64_t, std::uint32_t> sequences;

    void SetUp() override {
        jobs.startup(1);
        session = Support::SessionBodyWorld(root.root_string(), jobs, players, {}, WithItems);
        session->ConfigureOwnerContinuation(avatars, 0, false, false);
    }
    void Enter(float x, float z, float apart = 1.2f) {
        ASSERT_TRUE(Tick({Support::Arrival(1, Support::StandingEye(*session, x, z)),
                          Support::Arrival(2, Support::StandingEye(*session, x + apart, z))}));
        ASSERT_TRUE(Wait(10));
    }
    SessionTickRecord Next(std::vector<SessionEvent> events = {},
                           std::vector<SessionInput> inputs = {}) const {
        SessionTickRecord record;
        record.tick = session->GetSimulationTickCount() + 1;
        record.events = std::move(events);
        record.inputs = std::move(inputs);
        return record;
    }
    bool Tick(std::vector<SessionEvent> events = {}, std::vector<SessionInput> inputs = {}) {
        return Support::AdvanceSession(
            *session, avatars, players, Next(std::move(events), std::move(inputs)));
    }
    bool Wait(int ticks) {
        for (int i = 0; i < ticks; ++i)
            if (!Tick())
                return false;
        return true;
    }
    WorldContainers& Boxes() const {
        return *session->PlacedContainers();
    }
    std::uint32_t PlaceAt(float x, float z) {
        const float y = session->GetWorldSystem()->GetTerrainHeightAt(x, z);
        const auto at = SessionActionAim({x, y, z});
        return Boxes().Place("ruin_chest", Support::Value(at), 0);
    }
    Box::ContainerComponent& State(std::uint32_t id) const {
        return const_cast<Box::ContainerComponent&>(*Boxes().StateOf(*Boxes().Find(id)));
    }
    SessionInput Ask(std::uint64_t player, Kind kind, const ContainerRequest& request) {
        const auto* placed = Boxes().Find(request.id);
        const auto aim = placed ? placed->position_mm : std::array<std::int32_t, 3>{};
        return {player,
                JoinSessionInput(
                    SessionAction{++sequences[player], kind, aim, ContainerSubject(request)}, {})};
    }
    static ContainerRequest Slot(std::uint32_t id, std::uint32_t slot, const char* item) {
        return {ContainerAct::Take, id, slot, ContainerItemTag(item)};
    }
    Result Last(std::uint64_t player) const {
        return Support::Value(players.actions().Find(player)
                                  ? std::optional(players.actions().Find(player)->last_result)
                                  : std::nullopt);
    }
    Result Do(std::uint64_t player, Kind kind, const ContainerRequest& request) {
        const auto* hands = players.actions().Find(player);
        while (hands && session->GetSimulationTickCount() + 1 < hands->ready_tick)
            if (!Tick())
                throw std::runtime_error("A tick failed");
        if (!Tick({}, {Ask(player, kind, request)}))
            throw std::runtime_error("A tick failed");
        return Last(player);
    }
    const GroundObject* Held(std::uint64_t player) const {
        return session->HeldItemOf(SessionBodyKey(player));
    }
    Box::ItemStack InPack(std::uint64_t player, std::size_t slot) const {
        return session->Packs()->Of(SessionBodyKey(player).id).slots[slot];
    }
    void Pack(std::uint64_t player, std::size_t slot, const char* item, std::uint32_t count) const {
        auto pack = session->Packs()->Of(SessionBodyKey(player).id);
        pack.slots[slot] = {item, count};
        ASSERT_TRUE(session->Packs()->Set(SessionBodyKey(player).id, pack));
    }
    SessionInput AskPack(std::uint64_t player, Kind kind, const PackRequest& request) {
        return {player,
                JoinSessionInput(SessionAction{++sequences[player], kind, {}, PackSubject(request)},
                                 {})};
    }
    // Everything there is, in containers, packs and hands and on the ground.
    static Counts Everything(const GameSession& game) {
        Counts counts;
        const auto add = [&](std::uint32_t type) {
            const auto* item = Shipped()->FindByType(type);
            ++counts[item ? item->container_id : "?"];
        };
        for (const auto& placed : game.PlacedContainers()->All())
            for (const auto& stack : game.PlacedContainers()->StateOf(placed)->store.slots)
                if (!stack.empty())
                    counts[stack.item_id] += stack.count;
        for (const auto& pack : game.Packs()->All())
            for (const auto& stack : pack.store.slots)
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

void WithStatefulItems(GameSession& game) {
    std::string error;
    game.SetItems(Support::StatefulItems());
    if (!game.RegisterPlayModules(error)) {
        throw std::runtime_error(error);
    }
}

class ItemStateWorldTest : public WorldContainersTest {
protected:
    void SetUp() override {
        jobs.startup(1);
        session =
            Support::SessionBodyWorld(root.root_string(), jobs, players, {}, WithStatefulItems);
        session->ConfigureOwnerContinuation(avatars, 0, false, false);
    }

    void OpenDurableWorld() {
        session = std::make_unique<GameSession>();
        session->SetRootPath(root.root_string());
        session->SetJobSystem(&jobs);
        session->SetActiveRegionsEnabled(true);
        WithStatefulItems(*session);
        ASSERT_TRUE(session->CreateWorld("Items", "1337", "default"))
            << session->GetWorldOpenError();
        ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
    }

    void Hungry() {
        const auto command = "needs.set " + std::to_string(SessionBodyKey(1).id) + " 1 0 0.2";
        ASSERT_EQ(session
                      ->SubmitCommand(command,
                                      {Luminumbra::Commands::EntryPoint::Headless,
                                       Luminumbra::Commands::Authority::Authoritative,
                                       Luminumbra::Commands::Permission::Modify})
                      .status,
                  Luminumbra::Commands::Status::Queued);
        ASSERT_TRUE(Wait(2));
    }
};

TEST_F(ItemStateWorldTest, WornToolsKeepTheirConditionThroughHandsChestPackAndDrop) {
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f, 8.0f));
    const auto key = SessionBodyKey(1);
    const auto tag = ContainerItemTag("axe");
    const Box::ItemStack worn{"axe", 1, {.condition = 0}};
    auto pack = session->Packs()->Of(key.id);
    pack.slots.front() = {"axe", 2};
    EXPECT_FALSE(session->Packs()->Set(key.id, pack));
    pack.slots.front() = worn;
    pack.slots.at(1) = {"axe", 1, {.condition = 75}};
    ASSERT_TRUE(session->Packs()->Set(key.id, pack));
    EXPECT_EQ(session->Packs()->Use(key, {PackAct::Arrange, 0, 1, tag}), Result::NoRoom);
    ASSERT_EQ(session->Packs()->Use(key, {PackAct::Hold, 0, 0, tag}), Result::Done);
    ASSERT_TRUE(Wait(2));
    ASSERT_NE(Held(1), nullptr);
    EXPECT_EQ(Held(1)->state, worn.state);
    EXPECT_EQ(Held(1)->despawn_after, 0u);
    const auto id = PlaceAt(100.6f, 101.5f);
    ASSERT_NE(id, 0u);
    ASSERT_EQ(Do(1, Kind::OpenContainer, {ContainerAct::Open, id}), Result::Done);
    ASSERT_TRUE(Wait(12));
    ASSERT_EQ(Do(1, Kind::PutIn, {ContainerAct::Store, id}), Result::Done);
    EXPECT_EQ(State(id).store.slots.front(), worn);
    ASSERT_EQ(Do(1, Kind::TakeOut, Slot(id, 0, "axe")), Result::Done);
    ASSERT_NE(Held(1), nullptr);
    EXPECT_EQ(Held(1)->state, worn.state);
    ASSERT_EQ(session->Packs()->Use(key, {PackAct::Stow}), Result::Done);
    ASSERT_TRUE(Wait(2));
    EXPECT_EQ(InPack(1, 0), worn);
    EXPECT_EQ(InPack(1, 1).state.condition, 75);
    ASSERT_EQ(session->Packs()->Use(key, {PackAct::Hold, 0, 0, tag}), Result::Done);
    ASSERT_TRUE(Wait(2));
    ASSERT_NE(Held(1), nullptr);
    const auto ground_id = Held(1)->id;
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 1, 1, {}}}));
    ASSERT_TRUE(Wait(4));
    const auto* dropped = session->GetGroundObjects().find(ground_id);
    ASSERT_NE(dropped, nullptr);
    EXPECT_EQ(dropped->state, worn.state);
}

TEST_F(ItemStateWorldTest, SwappingAndMovingFoodThroughAChestNeverRedatesIt) {
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f));
    const auto key = SessionBodyKey(1);
    const auto id = PlaceAt(100.6f, 101.5f);
    ASSERT_NE(id, 0u);
    ASSERT_EQ(Do(1, Kind::OpenContainer, {ContainerAct::Open, id}), Result::Done);
    ASSERT_TRUE(Wait(12));
    auto pack = session->Packs()->Of(key.id);
    const Box::ItemStack fruit{"berries", 3, {.made_tick = 4}};
    const Box::ItemStack tool{"axe", 1, {.condition = 31}};
    pack.slots.front() = fruit;
    pack.slots.at(1) = tool;
    ASSERT_TRUE(session->Packs()->Set(key.id, pack));
    const auto tag = ContainerItemTag("berries");
    ASSERT_EQ(session->Packs()->Use(key, {PackAct::Arrange, 0, 1, tag}), Result::Done);
    EXPECT_EQ(InPack(1, 0), tool);
    EXPECT_EQ(InPack(1, 1), fruit);
    ASSERT_EQ(Do(1, Kind::PutFromPack, {ContainerAct::PutFromPack, id, 1, tag}), Result::Done);
    EXPECT_EQ(State(id).store.slots.front(), fruit);
    EXPECT_EQ(InPack(1, 1), Box::ItemStack{});
    ASSERT_EQ(Do(1, Kind::TakeOut, Slot(id, 0, "berries")), Result::Done);
    ASSERT_NE(Held(1), nullptr);
    EXPECT_EQ(Held(1)->state, fruit.state);
    EXPECT_GT(Held(1)->spawn_tick, fruit.state.made_tick);
    EXPECT_EQ(State(id).store.slots.front().state, fruit.state);
    ASSERT_EQ(Do(1, Kind::PutIn, {ContainerAct::Store, id}), Result::Done);
    EXPECT_EQ(State(id).store.slots.front(), fruit);
    ASSERT_EQ(Do(1, Kind::TakeAll, {ContainerAct::TakeAll, id}), Result::Done);
    EXPECT_EQ(InPack(1, 1), fruit);
    EXPECT_EQ(State(id).store.slots.front(), Box::ItemStack{});
}

TEST_F(ItemStateWorldTest, NobodyTakesWhileAnEarlierDepositSettles) {
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f));
    const auto id = PlaceAt(100.6f, 101.5f);
    ASSERT_NE(id, 0u);
    ASSERT_EQ(Do(1, Kind::OpenContainer, {ContainerAct::Open, id}), Result::Done);
    ASSERT_TRUE(Wait(12));
    const auto made = session->GetSimulationTickCount();
    const Box::ItemStack berry{"berries", 1, {.made_tick = made}};
    const auto first = SessionBodyKey(1);
    const auto tag = ContainerItemTag("berries");
    std::uint32_t stored = 5;
    State(id).store.slots.front() = {"berries", stored, berry.state};
    for (const auto& [kind, act] : {std::pair{Kind::TakeOut, ContainerAct::Take},
                                    std::pair{Kind::TakeToPack, ContainerAct::TakeToPack},
                                    std::pair{Kind::TakeAll, ContainerAct::TakeAll}}) {
        SCOPED_TRACE(static_cast<int>(act));
        ASSERT_TRUE(Wait(12)); // the pause between two actions
        auto pack = session->Packs()->Of(first.id);
        pack.slots.front() = berry;
        ASSERT_TRUE(session->Packs()->Set(first.id, pack));
        ASSERT_EQ(session->Packs()->Use(first, {PackAct::Hold, 0, 0, tag}), Result::Done);
        ASSERT_TRUE(Tick());
        ASSERT_NE(Held(1), nullptr);
        const auto before = Everything(*session);
        const auto record = Next(
            {}, {Ask(1, Kind::PutIn, {ContainerAct::Store, id}), Ask(2, kind, {act, id, 0, tag})});
        ASSERT_TRUE(players.Apply(*session, avatars, record));
        ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
        EXPECT_EQ(Last(1), Result::Done);
        EXPECT_EQ(Last(2), Result::Unavailable);
        EXPECT_EQ(Held(1), nullptr);
        EXPECT_EQ(Held(2), nullptr);
        EXPECT_TRUE(InPack(2, 0).empty());
        EXPECT_EQ(State(id).store.slots.front(),
                  (Box::ItemStack{"berries", ++stored, berry.state}));
        EXPECT_EQ(Everything(*session), before);
    }
}

TEST_F(ItemStateWorldTest, MixedDepositsKeepBatchDatesInRequestOrder) {
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f));
    const auto id = PlaceAt(100.6f, 101.5f);
    ASSERT_NE(id, 0u);
    ASSERT_EQ(Do(1, Kind::OpenContainer, {ContainerAct::Open, id}), Result::Done);
    ASSERT_TRUE(Wait(12));
    const auto made = session->GetSimulationTickCount();
    const Box::ItemStack fresh{"berries", 1, {.made_tick = made}};
    const Box::ItemStack old{"berries", 1, {.made_tick = 1}};
    const auto first = SessionBodyKey(1);
    const auto second = SessionBodyKey(2);
    auto pack = session->Packs()->Of(first.id);
    pack.slots.front() = fresh;
    ASSERT_TRUE(session->Packs()->Set(first.id, pack));
    pack.slots.front() = old;
    ASSERT_TRUE(session->Packs()->Set(second.id, pack));
    const auto tag = ContainerItemTag("berries");
    ASSERT_EQ(session->Packs()->Use(first, {PackAct::Hold, 0, 0, tag}), Result::Done);
    ASSERT_TRUE(Tick());
    ASSERT_NE(Held(1), nullptr);
    auto& chest = State(id);
    chest.store.slots.front() = {"berries", 19, fresh.state};
    const auto before = Everything(*session);
    const auto record = Next({},
                             {Ask(1, Kind::PutIn, {ContainerAct::Store, id}),
                              Ask(2, Kind::PutFromPack, {ContainerAct::PutFromPack, id, 0, tag})});
    ASSERT_TRUE(players.Apply(*session, avatars, record));
    EXPECT_EQ(InPack(2, 0), old);
    EXPECT_EQ(chest.store.slots.front().count, 19u);
    EXPECT_TRUE(players.actions().deeds().empty());
    ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
    EXPECT_EQ(Last(1), Result::Done);
    EXPECT_EQ(Last(2), Result::Done);
    EXPECT_EQ(Held(1), nullptr);
    EXPECT_TRUE(InPack(2, 0).empty());
    EXPECT_EQ(State(id).store.slots.front(), (Box::ItemStack{"berries", 20, fresh.state}));
    EXPECT_EQ(State(id).store.slots.at(1), old);
    EXPECT_EQ(Everything(*session), before);
    ASSERT_EQ(players.actions().deeds().size(), 2u);
    EXPECT_EQ(players.actions().deeds().front().player, 1u);
    EXPECT_EQ(players.actions().deeds().back().player, 2u);

    // If the promised second slot disappears, only the hand can commit.
    ASSERT_TRUE(Wait(8));
    pack.slots.front() = fresh;
    ASSERT_TRUE(session->Packs()->Set(first.id, pack));
    pack.slots.front() = old;
    ASSERT_TRUE(session->Packs()->Set(second.id, pack));
    ASSERT_EQ(session->Packs()->Use(first, {PackAct::Hold, 0, 0, tag}), Result::Done);
    ASSERT_TRUE(Tick());
    auto& slots = State(id).store.slots;
    std::ranges::fill(slots, Box::ItemStack{"axe", 1});
    slots.front() = {"berries", 19, fresh.state};
    slots.at(1) = {};
    const auto retry = Next({},
                            {Ask(1, Kind::PutIn, {ContainerAct::Store, id}),
                             Ask(2, Kind::PutFromPack, {ContainerAct::PutFromPack, id, 0, tag})});
    ASSERT_TRUE(players.Apply(*session, avatars, retry));
    slots.at(1) = {"axe", 1};
    const auto blocked = Everything(*session);
    ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
    EXPECT_EQ(Last(1), Result::Done);
    EXPECT_NE(Last(2), Result::Done);
    EXPECT_EQ(Held(1), nullptr);
    EXPECT_EQ(InPack(2, 0), old);
    EXPECT_EQ(State(id).store.slots.front(), (Box::ItemStack{"berries", 20, fresh.state}));
    EXPECT_EQ(Everything(*session), blocked);
    ASSERT_EQ(players.actions().deeds().size(), 1u);
    EXPECT_EQ(players.actions().deeds().front().player, 1u);
}

TEST_F(ItemStateWorldTest, TimeDoesNotRewriteStoresAndSpoiledFoodIsRefusedInPackAndHand) {
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f));
    ASSERT_NO_FATAL_FAILURE(Hungry());
    const auto key = SessionBodyKey(1);
    const auto tag = ContainerItemTag("berries");
    const auto made = session->GetSimulationTickCount();
    const auto* item = session->Items()->FindByName("berries");
    ASSERT_NE(item, nullptr);
    auto pack = session->Packs()->Of(key.id);
    pack.slots.front() = {"berries", 2, item->NewState(made)};
    pack.slots.at(1) = {"berries", 19, item->NewState(made - 1)};
    ASSERT_TRUE(session->Packs()->Set(key.id, pack));
    ASSERT_EQ(session->Packs()->Use(key, {PackAct::Arrange, 0, 1, tag}), Result::Done);
    EXPECT_EQ(InPack(1, 0).count, 1u);
    EXPECT_EQ(InPack(1, 0).state.made_tick, made);
    EXPECT_EQ(InPack(1, 1).count, 20u);
    EXPECT_EQ(InPack(1, 1).state.made_tick, made - 1);
    const auto id = PlaceAt(100.6f, 101.5f);
    ASSERT_NE(id, 0u);
    State(id).store.slots.front() = InPack(1, 0);
    const auto before = State(id);
    const auto slots = session->Packs()->Of(key.id).slots;
    EXPECT_TRUE(session->Packs()->Module().tasks.empty());
    ASSERT_TRUE(Wait(4));
    EXPECT_EQ(session->MayEat(key, item->type, InPack(1, 0).state), Result::Done);
    EXPECT_EQ(session->MayEat(key, item->type, InPack(1, 1).state), Result::Spoiled);
    ASSERT_TRUE(Tick());
    EXPECT_EQ(session->Packs()->Of(key.id).slots, slots);
    EXPECT_EQ(State(id).store.slots, before.store.slots);
    EXPECT_EQ(State(id).revision, before.revision);
    ASSERT_NE(session->Needs()->Find(key.id), nullptr);
    const auto needs = session->Needs()->Find(key.id)->needs;
    EXPECT_EQ(session->Packs()->Use(key, {PackAct::Eat, 0, 0, tag}), Result::Spoiled);
    EXPECT_EQ(PackRefusalText(Result::Spoiled), "That food has spoiled");
    EXPECT_EQ(session->Needs()->Find(key.id)->needs, needs);
    EXPECT_EQ(session->Packs()->Of(key.id).slots, slots);
    ASSERT_EQ(session->Packs()->Use(key, {PackAct::Hold, 0, 0, tag}), Result::Done);
    ASSERT_TRUE(Wait(2));
    ASSERT_NE(Held(1), nullptr);
    EXPECT_EQ(Held(1)->state.made_tick, made);
    EXPECT_EQ(session->EatHeldItem(key), Result::Spoiled);
    ASSERT_TRUE(Tick());
    ASSERT_NE(Held(1), nullptr);
    EXPECT_EQ(Held(1)->state.made_tick, made);
    EXPECT_LE(session->Needs()->Find(key.id)->needs.food, needs.food);
}

TEST_F(ItemStateWorldTest, OnlyOneMealCanClaimTheSameBodyInAStep) {
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f));
    ASSERT_NO_FATAL_FAILURE(Hungry());
    const auto key = SessionBodyKey(1);
    auto pack = session->Packs()->Of(key.id);
    pack.slots.front() = {"berries", 1, {.made_tick = session->GetSimulationTickCount()}};
    pack.slots.at(1) = {"cooked_fish", 2, {.made_tick = session->GetSimulationTickCount()}};
    ASSERT_TRUE(session->Packs()->Set(key.id, pack));
    const PackRequest hold{PackAct::Hold, 0, 0, ContainerItemTag("berries")};
    const PackRequest eat{PackAct::Eat, 1, 0, ContainerItemTag("cooked_fish")};
    ASSERT_EQ(session->Packs()->Use(key, hold), Result::Done);
    ASSERT_TRUE(Wait(2));
    ASSERT_EQ(session->EatHeldItem(key), Result::Done);
    EXPECT_EQ(session->Packs()->Use(key, eat), Result::Unavailable);
    ASSERT_TRUE(Tick());
    EXPECT_EQ(Held(1), nullptr);
    EXPECT_EQ(InPack(1, 1), pack.slots.at(1));
    EXPECT_NEAR(session->Needs()->Find(key.id)->needs.food, 320'000, 100);
    ASSERT_EQ(session->Packs()->Use(key, eat), Result::Done);
    EXPECT_EQ(session->Packs()->Use(key, eat), Result::Unavailable);
    EXPECT_EQ(InPack(1, 1).count, 1u);
}

TEST_F(ItemStateWorldTest, FailedFeedingKeepsTheHeldMeal) {
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f));
    ASSERT_NO_FATAL_FAILURE(Hungry());
    const auto key = SessionBodyKey(1);
    Pack(1, 0, "cooked_fish", 1);
    const PackRequest hold{PackAct::Hold, 0, 0, ContainerItemTag("cooked_fish")};
    ASSERT_EQ(session->Packs()->Use(key, hold), Result::Done);
    ASSERT_TRUE(Wait(2));
    ASSERT_NE(Held(1), nullptr);
    const auto id = Held(1)->id;
    ASSERT_EQ(session->EatHeldItem(key), Result::Done);
    const auto command = "needs.set " + std::to_string(key.id) + " 1 0 1";
    ASSERT_EQ(session
                  ->SubmitCommand(command,
                                  {Luminumbra::Commands::EntryPoint::Headless,
                                   Luminumbra::Commands::Authority::Authoritative,
                                   Luminumbra::Commands::Permission::Modify})
                  .status,
              Luminumbra::Commands::Status::Queued);
    ASSERT_TRUE(Tick());
    ASSERT_NE(Held(1), nullptr);
    EXPECT_EQ(Held(1)->id, id);
    EXPECT_TRUE(session->BodyCombat().spent.empty());
}

TEST_F(ItemStateWorldTest, ARefusedStowKeepsTheGripForTheNextAttempt) {
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f));
    const auto key = SessionBodyKey(1);
    Pack(1, 0, "log", 1);
    const PackRequest hold{PackAct::Hold, 0, 0, ContainerItemTag("log")};
    ASSERT_EQ(session->Packs()->Use(key, hold), Result::Done);
    ASSERT_TRUE(Wait(2));
    ASSERT_NE(Held(1), nullptr);
    const auto id = Held(1)->id;
    ASSERT_EQ(session->Packs()->Use(key, {PackAct::Stow}), Result::Done);
    auto pack = session->Packs()->Of(key.id);
    for (auto& slot : pack.slots) {
        slot = {"axe", 1};
    }
    ASSERT_TRUE(session->Packs()->Set(key.id, pack));
    ASSERT_TRUE(Tick());
    ASSERT_NE(Held(1), nullptr);
    EXPECT_EQ(Held(1)->id, id);
    EXPECT_EQ(session->GetGroundObjects().find(id), nullptr);
    pack.slots.front() = {};
    ASSERT_TRUE(session->Packs()->Set(key.id, pack));
    ASSERT_EQ(session->Packs()->Use(key, {PackAct::Stow}), Result::Done);
    ASSERT_TRUE(Tick());
    EXPECT_EQ(Held(1), nullptr);
    EXPECT_EQ(InPack(1, 0), (Box::ItemStack{"log", 1}));
}

TEST_F(ItemStateWorldTest, PackedFoodUsesTheCommandTickInATwoStepFrame) {
    session = std::make_unique<GameSession>(OwnerContinuationOptions{
        .owner_continuation = true, .body_plan = Support::SessionBodyPlan()});
    session->SetRootPath(root.root_string());
    session->SetJobSystem(&jobs);
    session->SetActiveRegionsEnabled(false);
    WithStatefulItems(*session);
    ASSERT_TRUE(session->CreateTransientWorld("Items", "1337", "default"));
    ASSERT_TRUE(players.Register(*session, Support::SessionPolicy()));
    session->ConfigureOwnerContinuation(avatars, 0, false, false);
    ASSERT_TRUE(Tick({Support::Arrival(1, Support::StandingEye(*session, 100.0f, 100.0f))}));
    ASSERT_TRUE(Wait(10));
    ASSERT_NO_FATAL_FAILURE(Hungry());
    const auto key = SessionBodyKey(1);
    auto pack = session->Packs()->Of(key.id);
    pack.slots.front() = {"berries", 1, {.made_tick = session->GetSimulationTickCount() - 3}};
    ASSERT_TRUE(session->Packs()->Set(key.id, pack));
    const auto command = PackCommand({PackAct::Eat, 0, 0, ContainerItemTag("berries")});
    ASSERT_EQ(session
                  ->SubmitCommand(command,
                                  {Luminumbra::Commands::EntryPoint::Headless,
                                   Luminumbra::Commands::Authority::Authoritative,
                                   Luminumbra::Commands::Permission::Modify})
                  .status,
              Luminumbra::Commands::Status::Queued);
    ASSERT_EQ(session->TickSimulation(2 * session->GetSimulationClock().fixed_dt()), 2u);
    EXPECT_TRUE(InPack(1, 0).empty());
    EXPECT_NEAR(session->Needs()->Find(key.id)->needs.food, 320'000, 100);
}

TEST_F(ItemStateWorldTest, AMealApprovedJustBeforeExpiryFeedsThePlayerOnce) {
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f));
    ASSERT_NO_FATAL_FAILURE(Hungry());
    const auto key = SessionBodyKey(1);
    auto pack = session->Packs()->Of(key.id);
    pack.slots.front() = {"berries", 1, {.made_tick = session->GetSimulationTickCount()}};
    ASSERT_TRUE(session->Packs()->Set(key.id, pack));
    const PackRequest hold{PackAct::Hold, 0, 0, ContainerItemTag("berries")};
    ASSERT_EQ(session->Packs()->Use(key, hold), Result::Done);
    ASSERT_TRUE(Wait(4));
    ASSERT_NE(Held(1), nullptr);
    ASSERT_EQ(session->EatHeldItem(key), Result::Done);
    ASSERT_TRUE(Wait(2));
    EXPECT_EQ(Held(1), nullptr);
    ASSERT_NE(session->Needs()->Find(key.id), nullptr);
    EXPECT_NEAR(session->Needs()->Find(key.id)->needs.food, 320'000, 100);
}

TEST_F(ItemStateWorldTest, JoiningRestoresHandsPacksChestAndDroppedPackAndHashesEachMove) {
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f, 8.0f));
    const auto first = SessionBodyKey(1);
    const auto second = SessionBodyKey(2);
    auto pack = session->Packs()->Of(first.id);
    const Box::ItemStack food{"raw_fish", 3, {.made_tick = 4}};
    const Box::ItemStack tool{"axe", 1, {.condition = 42}};
    pack.slots.at(1) = food;
    pack.slots.at(2) = tool;
    ASSERT_TRUE(session->Packs()->Set(first.id, pack));
    const auto initial = players.Hash(*session);
    ASSERT_TRUE(initial);
    pack.slots.at(2).state.condition = 41;
    ASSERT_TRUE(session->Packs()->Set(first.id, pack));
    const auto changed = players.Hash(*session);
    ASSERT_TRUE(changed);
    EXPECT_NE(initial, changed);
    const auto id = PlaceAt(100.6f, 101.5f);
    ASSERT_NE(id, 0u);
    State(id).store.slots.front() = food;
    const auto chest_hash = players.Hash(*session);
    ASSERT_TRUE(chest_hash);
    State(id).store.slots.front().state.made_tick = 3;
    const auto older = players.Hash(*session);
    ASSERT_TRUE(older);
    EXPECT_NE(chest_hash, older);

    pack.slots.at(2) = tool;
    ASSERT_TRUE(session->Packs()->Set(second.id, pack));
    const PackRequest hold{PackAct::Hold, 2, 0, ContainerItemTag("axe")};
    ASSERT_EQ(session->Packs()->Use(first, hold), Result::Done);
    ASSERT_EQ(session->Packs()->Use(second, hold), Result::Done);
    ASSERT_TRUE(Wait(2));
    ASSERT_NE(Held(1), nullptr);
    ASSERT_NE(Held(2), nullptr);
    ASSERT_TRUE(Tick({{SessionEventKind::Suspend, 2, 1, {}}}));
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 2, 1, {}}}));
    std::uint32_t dropped = 0;
    for (const auto& placed : Boxes().All()) {
        if (State(placed.id).definition_id == WorldContainers::kLeftPack) {
            dropped = placed.id;
        }
    }
    ASSERT_NE(dropped, 0u);
    EXPECT_EQ(State(dropped).store.slots.front(), tool);
    EXPECT_EQ(State(dropped).store.slots.at(1), food);

    RuntimeCheckpointReport report;
    std::string checkpoint;
    const auto captured = RuntimeCheckpoint::Capture(*session, report);
    ASSERT_TRUE(captured) << report.error;
    ASSERT_TRUE(captured->Encode(checkpoint, report)) << report.error;
    SessionPlayers joined;
    auto copy = RuntimeCheckpoint::Restore(
        checkpoint,
        Support::SessionBodyWorld(root.root_string(), jobs, joined, {}, WithStatefulItems),
        root.path(),
        report);
    ASSERT_TRUE(copy) << report.error;
    std::string error;
    auto& guest = copy->session();
    ASSERT_TRUE(joined.BindRestored(guest, error)) << error;
    ASSERT_NE(guest.HeldItemOf(first), nullptr);
    EXPECT_EQ(guest.HeldItemOf(first)->state.condition, 41);
    EXPECT_EQ(guest.Packs()->Of(first.id).slots.at(1), food);
    const auto& boxes = *guest.PlacedContainers();
    for (const auto place : {id, dropped}) {
        const auto* restored = boxes.Find(place);
        ASSERT_NE(restored, nullptr);
        ASSERT_NE(boxes.StateOf(*restored), nullptr);
        EXPECT_EQ(boxes.StateOf(*restored)->store.slots, State(place).store.slots);
    }

    for (int step = 0; step < 10; ++step) {
        const auto record = step == 0 ? Next({}, {AskPack(1, Kind::StowInPack, {})}) : Next();
        ASSERT_TRUE(Support::AdvanceSession(*session, avatars, players, record));
        ASSERT_TRUE(Support::AdvanceSession(guest, copy->avatars(), joined, record));
        const auto hash = players.Hash(*session);
        ASSERT_TRUE(hash);
        EXPECT_EQ(joined.Hash(guest), hash) << record.tick;
    }
    EXPECT_EQ(InPack(1, 0).state.condition, 41);
    EXPECT_EQ(guest.Packs()->Of(first.id).slots.front(), InPack(1, 0));
}

TEST_F(ItemStateWorldTest, CustodyInPlaceRestoreCannotRestoreTheSourceUnderALiveGrip) {
    ASSERT_NO_FATAL_FAILURE(OpenDurableWorld());
    ASSERT_FALSE(session->BodyPlan());
    const auto key = SessionBodyKey(1);
    auto plan = Support::SessionBodyPlan();
    plan->player = key;
    plan->host_checks_scene = false;
    luminumbra::body::RestoredBodies spawned;
    std::string error;
    const auto& spawn = session->GetMetadata().spawnPoint;
    const auto eye = Support::StandingEye(*session, spawn.x, spawn.z);
    ASSERT_TRUE(session->AdmitBodySpawn(*plan, eye, spawned, error)) << error;
    ASSERT_TRUE(session->AddBodyParticipant(std::move(spawned.roster.entries().front())));
    ASSERT_TRUE(session->ComposeBiped(key, Support::SessionPolicy()));
    Pack(1, 0, "axe", 1);
    const auto snapshot = root.path() / "packed";
    ASSERT_TRUE(session->SaveWorldStateTo(snapshot, nullptr, true));
    const auto tick = session->GetSimulationTickCount();
    const PackRequest hold{PackAct::Hold, 0, 0, ContainerItemTag("axe")};
    ASSERT_EQ(session->Packs()->Use(key, hold), Result::Done);
    EXPECT_FALSE(session->SaveWorldStateTo(root.path() / "unsettled", nullptr, true));
    EXPECT_FALSE(session->LoadWorldStateFrom(snapshot));
    ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
    ASSERT_NE(Held(1), nullptr);
    const auto id = Held(1)->id;
    ASSERT_EQ(Held(1)->spawn_tick, tick);
    EXPECT_FALSE(session->LoadWorldStateFrom(snapshot));
    ASSERT_NE(Held(1), nullptr);
    EXPECT_EQ(Held(1)->id, id);
    EXPECT_TRUE(InPack(1, 0).empty());
    EXPECT_EQ(session->GetGroundObjects().find(id), nullptr);
}

TEST_F(ItemStateWorldTest, CustodyLocalRemovalWaitsForGroundSpace) {
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f));
    const auto key = SessionBodyKey(1);
    Pack(1, 0, "log", 1);
    const PackRequest hold{PackAct::Hold, 0, 0, ContainerItemTag("log")};
    ASSERT_EQ(session->Packs()->Use(key, hold), Result::Done);
    ASSERT_TRUE(Wait(2));
    ASSERT_NE(Held(1), nullptr);
    auto filler = *Held(1);
    const auto id = filler.id;
    auto& ground = const_cast<GroundObjectStore&>(session->GetGroundObjects());
    const auto before = ground;
    filler.id = 1'000'000;
    while (ground.insert(filler)) {
        ++filler.id;
    }
    ASSERT_FALSE(session->RemoveBodyParticipant(key));
    ASSERT_NE(session->BodyRoster().Find(key), nullptr);
    ASSERT_NE(Held(1), nullptr);
    EXPECT_EQ(Held(1)->id, id);
    ground = before;
    EXPECT_TRUE(session->RemoveBodyParticipant(key));
    EXPECT_EQ(Held(1), nullptr);
    EXPECT_NE(ground.find(id), nullptr);
    EXPECT_FALSE(session->RemoveBodyParticipant(key));
}

TEST_F(ItemStateWorldTest, CustodyCheckpointWaitsForGiftAndStowCommit) {
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f));
    const auto key = SessionBodyKey(1);
    Pack(1, 0, "log", 1);
    const PackRequest hold{PackAct::Hold, 0, 0, ContainerItemTag("log")};
    RuntimeCheckpointReport report;
    ASSERT_EQ(session->Packs()->Use(key, hold), Result::Done);
    EXPECT_FALSE(RuntimeCheckpoint::Capture(*session, report));
    ASSERT_TRUE(Tick());
    ASSERT_NE(Held(1), nullptr);
    ASSERT_TRUE(RuntimeCheckpoint::Capture(*session, report)) << report.error;
    ASSERT_EQ(session->Packs()->Use(key, {PackAct::Stow}), Result::Done);
    EXPECT_FALSE(RuntimeCheckpoint::Capture(*session, report));
    std::string owners;
    EXPECT_FALSE(session->CaptureOwnerContinuation(owners));
    ASSERT_TRUE(Tick());
    ASSERT_TRUE(RuntimeCheckpoint::Capture(*session, report)) << report.error;
    EXPECT_EQ(Held(1), nullptr);
    EXPECT_EQ(InPack(1, 0), (Box::ItemStack{"log", 1}));
}

TEST_F(ItemStateWorldTest, CustodyDepartureCancelsTheMealAndDisposesOfTheGripOnce) {
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f));
    ASSERT_NO_FATAL_FAILURE(Hungry());
    const auto key = SessionBodyKey(1);
    auto pack = session->Packs()->Of(key.id);
    pack.slots.front() = {"berries", 1, {.made_tick = session->GetSimulationTickCount()}};
    ASSERT_TRUE(session->Packs()->Set(key.id, pack));
    const PackRequest hold{PackAct::Hold, 0, 0, ContainerItemTag("berries")};
    ASSERT_EQ(session->Packs()->Use(key, hold), Result::Done);
    ASSERT_TRUE(Wait(2));
    ASSERT_NE(Held(1), nullptr);
    const auto id = Held(1)->id;
    ASSERT_EQ(session->EatHeldItem(key), Result::Done);
    RuntimeCheckpointReport report;
    EXPECT_FALSE(RuntimeCheckpoint::Capture(*session, report));
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 1, 1, {}}, {SessionEventKind::Depart, 2, 1, {}}}));
    ASSERT_TRUE(session->BodyRoster().empty());
    EXPECT_TRUE(session->BodyCustody().empty());
    EXPECT_NE(session->GetGroundObjects().find(id), nullptr);
    EXPECT_FALSE(players.actions().HasItems());
    EXPECT_TRUE(RuntimeCheckpoint::Capture(*session, report)) << report.error;
}

TEST_F(ItemStateWorldTest, CustodyFlightMustPrecedeTheCursorAndAvoidContainerIds) {
    ASSERT_NO_FATAL_FAILURE(OpenDurableWorld());
    const auto chest = PlaceAt(100.6f, 101.5f);
    ASSERT_NE(chest, 0u);
    const auto type = luminumbra::game::ItemTypeId("berries");
    const auto id = session->SpawnGroundObject(type, 100000, 90000, 100000, 0, 0);
    ASSERT_NE(id, 0u);
    const auto item = *session->GetGroundObjects().find(id);
    ASSERT_TRUE(session->TakeGroundObject(id));
    ASSERT_TRUE(session->Thrown()->Launch(1, item, {}));
    const auto cursor = session->GetActiveRegionLedger().next_persistent_id();
    const auto occupied = Boxes().Find(chest)->identity;
    for (const auto conflict : {cursor, occupied}) {
        auto& flight = const_cast<ThrownItem&>(session->Thrown()->items().front());
        flight.item.id = conflict;
        const auto path = root.path() / ("flight-" + std::to_string(conflict));
        ASSERT_TRUE(session->SaveWorldStateTo(path, nullptr, true));
        flight.item.id = id;
        EXPECT_FALSE(session->LoadWorldStateFrom(path));
        ASSERT_FALSE(session->Thrown()->items().empty());
        EXPECT_EQ(session->Thrown()->items().front().item.id, id);
    }
}

TEST_F(ItemStateWorldTest, FuturePackRefusalLeavesTheLiveWorldIntact) {
    ASSERT_NO_FATAL_FAILURE(OpenDurableWorld());
    const auto key = SessionBodyKey(1);
    auto pack = session->Packs()->Of(key.id);
    pack.slots.front() = {"log", 1};
    pack.slots.at(1) = {"berries", 1, {.made_tick = session->GetSimulationTickCount()}};
    ASSERT_TRUE(session->Packs()->Set(key.id, pack));
    // Write a structurally valid pack from one tick beyond the saved clock.
    auto& stored = const_cast<BodyPack&>(session->Packs()->All().front());
    ++stored.store.slots.at(1).state.made_tick;
    const auto save = root.path() / "future-pack";
    ASSERT_TRUE(session->SaveWorldStateTo(save, nullptr, true));
    ASSERT_TRUE(session->Packs()->Set(key.id, pack));
    ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
    const auto now = session->GetSimulationTickCount();
    EXPECT_FALSE(session->LoadWorldStateFrom(save));
    EXPECT_EQ(session->GetSimulationTickCount(), now);
    EXPECT_EQ(session->Packs()->Of(key.id), pack);
}

TEST_F(ItemStateWorldTest, InvalidSourceCannotGiveFreeItemsOrMeals) {
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f));
    ASSERT_NO_FATAL_FAILURE(Hungry());
    const auto key = SessionBodyKey(1);
    auto pack = session->Packs()->Of(key.id);
    pack.slots.front() = {"log", 1};
    pack.slots.at(1) = {"berries", 1, {.made_tick = session->GetSimulationTickCount()}};
    pack.slots.at(2) = pack.slots.at(1);
    ASSERT_TRUE(session->Packs()->Set(key.id, pack));
    auto& stored = const_cast<BodyPack&>(session->Packs()->All().front());
    ++stored.store.slots.at(2).state.made_tick;
    const auto before = stored.store;
    const auto food = session->Needs()->Find(key.id)->needs.food;
    const PackRequest hold{PackAct::Hold, 0, 0, ContainerItemTag("log")};
    const PackRequest eat{PackAct::Eat, 1, 0, ContainerItemTag("berries")};
    EXPECT_EQ(session->Packs()->Use(key, hold), Result::Unavailable);
    EXPECT_EQ(session->Packs()->Use(key, eat), Result::Unavailable);
    EXPECT_EQ(session->Packs()->Of(key.id), before);
    EXPECT_TRUE(session->GetGroundObjects().objects().empty());
    EXPECT_EQ(session->Needs()->Find(key.id)->needs.food, food);
}

TEST_F(ItemStateWorldTest, ChestsAndLeftPacksUseTheIncomingClock) {
    ASSERT_NO_FATAL_FAILURE(OpenDurableWorld());
    const auto chest = PlaceAt(100.6f, 101.5f);
    ASSERT_NE(chest, 0u);
    auto pack = session->Packs()->Of(1);
    pack.slots.front() = {"berries", 1};
    const auto left = Boxes().LeavePack(pack, {100000, 90000, 100000});
    ASSERT_NE(left, 0u);
    const auto future = session->GetSimulationTickCount() + 1;
    for (const auto id : {chest, left}) {
        auto& slot = State(id).store.slots.front();
        const auto before = slot;
        slot = {"berries", 1, {.made_tick = future}};
        const auto save = root.path() / std::to_string(id);
        ASSERT_TRUE(session->SaveWorldStateTo(save, nullptr, true));
        slot = before;
        EXPECT_FALSE(session->LoadWorldStateFrom(save));
        EXPECT_EQ(State(id).store.slots.front(), before);
    }
}

TEST_F(ItemStateWorldTest, FlightsCannotBeFromTheFutureOrAlsoOnTheGround) {
    ASSERT_NO_FATAL_FAILURE(OpenDurableWorld());
    const auto type = luminumbra::game::ItemTypeId("berries");
    const auto id = session->SpawnGroundObject(type, 100000, 90000, 100000, 0, 0);
    ASSERT_NE(id, 0u);
    const auto item = *session->GetGroundObjects().find(id);
    ASSERT_TRUE(session->Thrown()->Launch(1, item, {}));
    const auto duplicate = root.path() / "duplicate";
    ASSERT_TRUE(session->SaveWorldStateTo(duplicate, nullptr, true));
    ASSERT_TRUE(session->TakeGroundObject(id));
    EXPECT_FALSE(session->LoadWorldStateFrom(duplicate));
    EXPECT_EQ(session->GetGroundObjects().find(id), nullptr);
    ASSERT_FALSE(session->Thrown()->items().empty());
    auto& flight = const_cast<ThrownItem&>(session->Thrown()->items().front());
    ++flight.item.spawn_tick;
    flight.item.state.made_tick = flight.item.spawn_tick;
    const auto future = root.path() / "future-flight";
    ASSERT_TRUE(session->SaveWorldStateTo(future, nullptr, true));
    flight.item = item;
    flight.item.flags = 0;
    EXPECT_FALSE(session->LoadWorldStateFrom(future));
    EXPECT_EQ(session->Thrown()->items().front().item.state, item.state);
}

TEST_F(ItemStateWorldTest, AFailedHeldCopyRefusesTheSave) {
    ASSERT_NO_FATAL_FAILURE(OpenDurableWorld());
    ASSERT_FALSE(session->BodyPlan());
    const auto type = luminumbra::game::ItemTypeId("axe");
    const auto id = session->SpawnGroundObject(type, 100000, 90000, 100000, 0, 0);
    ASSERT_NE(id, 0u);
    const auto save = root.path() / "held";
    ASSERT_TRUE(session->SaveWorldStateTo(save, nullptr, true));
    // The duplicate key makes the same store insertion fail as an exhausted byte budget.
    const auto item = *session->GetGroundObjects().find(id);
    session->BodyCustody().push_back({.object = {}, .retained = item});
    EXPECT_FALSE(session->SaveWorldStateTo(save, nullptr, true));
    ASSERT_TRUE(session->TakeGroundObject(id));
    EXPECT_TRUE(session->SaveWorldStateTo(save, nullptr, true));
}

TEST_F(ItemStateWorldTest, CatalogueRejectsTimedToolsAndDamagedFoodAtTickZero) {
    ASSERT_NO_FATAL_FAILURE(OpenDurableWorld());
    const auto type = luminumbra::game::ItemTypeId("axe");
    const auto id = session->SpawnGroundObject(type, 100000, 90000, 100000, 0, 0);
    ASSERT_NE(id, 0u);
    const auto item = session->TakeGroundObject(id);
    ASSERT_TRUE(item);
    auto invalid = Support::Value(item);
    invalid.despawn_after = 1;
    EXPECT_FALSE(session->Thrown()->Launch(1, invalid, {}));
    EXPECT_FALSE(session->ReturnGroundObject(invalid));
    invalid.type = luminumbra::game::ItemTypeId("berries");
    invalid.despawn_after = 0;
    invalid.state = {.condition = 42};
    EXPECT_FALSE(session->Thrown()->Launch(1, invalid, {}));
    EXPECT_FALSE(session->ReturnGroundObject(invalid));
    ASSERT_TRUE(session->ReturnGroundObject(Support::Value(item)));
    auto& stored = const_cast<GroundObject&>(*session->GetGroundObjects().find(id));
    stored.despawn_after = 1;
    const auto save = root.path() / "timed-tool";
    ASSERT_TRUE(session->SaveWorldStateTo(save, nullptr, true));
    stored.despawn_after = 0;
    EXPECT_FALSE(session->LoadWorldStateFrom(save));
    EXPECT_EQ(session->GetGroundObjects().find(id)->despawn_after, 0u);
}

TEST_F(ItemStateWorldTest, ACheckpointRejectsATimedToolInTheHand) {
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f));
    Pack(1, 0, "axe", 1);
    const PackRequest hold{PackAct::Hold, 0, 0, ContainerItemTag("axe")};
    ASSERT_EQ(session->Packs()->Use(SessionBodyKey(1), hold), Result::Done);
    ASSERT_TRUE(Wait(2));
    ASSERT_NE(Held(1), nullptr);
    auto& retained = session->BodyCustody().front().retained;
    ASSERT_TRUE(retained);
    retained->despawn_after = retained->active_age + 1;
    RuntimeCheckpointReport report;
    const auto captured = RuntimeCheckpoint::Capture(*session, report);
    ASSERT_TRUE(captured) << report.error;
    std::string bytes;
    ASSERT_TRUE(captured->Encode(bytes, report)) << report.error;
    SessionPlayers joined;
    const auto copy = RuntimeCheckpoint::Restore(
        bytes,
        Support::SessionBodyWorld(root.root_string(), jobs, joined, {}, WithStatefulItems),
        root.path(),
        report);
    EXPECT_FALSE(copy);
    EXPECT_TRUE(joined.roster().entries().empty());
}

TEST_F(ItemStateWorldTest, CompositeIncludesTheConditionOfTheHeldTool) {
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f));
    const auto key = SessionBodyKey(1);
    Pack(1, 0, "axe", 1);
    const PackRequest hold{PackAct::Hold, 0, 0, ContainerItemTag("axe")};
    ASSERT_EQ(session->Packs()->Use(key, hold), Result::Done);
    ASSERT_TRUE(Wait(2));
    ASSERT_NE(Held(1), nullptr);
    const auto parts = Luminumbra::Persistence::AuthorityCaptureParts::Composite;
    const auto full = session->CaptureAuthorityHashes({}, parts);
    ASSERT_TRUE(full.capture);
    auto& retained = session->BodyCustody().front().retained;
    ASSERT_TRUE(retained);
    retained->state.condition = 42;
    const auto worn = session->CaptureAuthorityHashes({}, parts);
    ASSERT_TRUE(worn.capture);
    EXPECT_NE(worn.capture->composite, full.capture->composite);
}

TEST_F(ItemStateWorldTest, SaveAndLoadKeepBatchDatesAndToolCondition) {
    ASSERT_NO_FATAL_FAILURE(OpenDurableWorld());
    const auto made = session->GetSimulationTickCount();
    ASSERT_GT(made, 0u);
    const auto key = SessionBodyKey(1);
    auto pack = session->Packs()->Of(key.id);
    pack.slots.front() = {"axe", 1, {.condition = 8}};
    pack.slots.at(1) = {"berries", 4, {.made_tick = made}};
    ASSERT_TRUE(session->Packs()->Set(key.id, pack));
    const auto id = PlaceAt(100.6f, 101.5f);
    ASSERT_NE(id, 0u);
    State(id).store.slots.at(2) = {"axe", 1, {.condition = 51}};
    State(id).store.slots.at(3) = {"raw_fish", 3, {.made_tick = made}};
    const auto chest = State(id).store.slots;
    const auto fish = luminumbra::game::ItemTypeId("raw-fish");
    const auto ground = session->SpawnGroundObject(fish, 100000, 90000, 100000, 0, 0);
    ASSERT_NE(ground, 0u);
    const auto save = root.path() / "items";
    ASSERT_TRUE(session->SaveWorldStateTo(save, nullptr, true));
    ASSERT_TRUE(session->Packs()->Set(key.id, session->Packs()->Of(99)));
    State(id).store.slots.at(2) = {};
    ASSERT_TRUE(session->TakeGroundObject(ground));
    ASSERT_TRUE(session->LoadWorldStateFrom(save)) << session->GetWorldOpenError();
    EXPECT_EQ(session->Packs()->Of(key.id).slots, pack.slots);
    ASSERT_NE(Boxes().Find(id), nullptr);
    EXPECT_EQ(State(id).store.slots, chest);
    const auto* restored = session->GetGroundObjects().find(ground);
    ASSERT_NE(restored, nullptr);
    EXPECT_EQ(restored->state.made_tick, made);
}

TEST(ContainerRequestTest, ARequestSurvivesItsActionAndItsCommand) {
    const ContainerRequest request{ContainerAct::Take, 4095, 63, ContainerItemTag("wild-root")};
    EXPECT_EQ(ContainerRequestOf(ContainerAct::Take, ContainerSubject(request)), request);
    EXPECT_EQ(ContainerCommand({ContainerAct::Store, 7, 0, 0}), "container.use store 7 0 0");
    std::map<std::uint32_t, std::string> tags;
    for (const auto& [type, name] : Shipped()->Types()) {
        const auto& id = Shipped()->FindByType(type)->container_id;
        EXPECT_TRUE(tags.emplace(ContainerItemTag(id), id).second) << id;
    }
}

TEST_F(WorldContainersTest, ARuinHasOneChestWithTheLootOfItsSeed) {
    const auto& world = *session->GetWorldSystem();
    std::optional<DiscoveredPlace> ruin;
    for (const auto& place : PlacesInArea(world, -800, -800, 800, 800))
        if (!ruin && place.kind == "ruin")
            ruin = place;
    ASSERT_TRUE(ruin) << "the test world has a ruin";
    const auto at = Support::Value(ruin).position;
    EXPECT_TRUE(Boxes().All().empty());
    ASSERT_NO_FATAL_FAILURE(Enter(static_cast<float>(at.x) + 20.0f, static_cast<float>(at.z)));
    ASSERT_TRUE(Wait(40));
    const auto near = std::ranges::find_if(Boxes().All(), [&](const PlacedContainer& placed) {
        return glm::distance(placed.Position(), glm::vec3(at.x, at.y, at.z)) < 24.0f;
    });
    ASSERT_NE(near, Boxes().All().end());
    const auto placed = *near;
    const auto& state = *Boxes().StateOf(placed);
    EXPECT_EQ(state.definition_id, "ruin_chest");
    EXPECT_EQ(state.lid, Box::LidState::Closed);
    EXPECT_FALSE(state.store.slots.front().empty());
    EXPECT_NEAR(placed.Position().y,
                world.GetTerrainHeightAt(placed.Position().x, placed.Position().z),
                0.4f);
    const auto all = std::vector(Boxes().All().begin(), Boxes().All().end());
    const auto loot = state.store;
    ASSERT_TRUE(Wait(90));
    EXPECT_EQ(std::vector(Boxes().All().begin(), Boxes().All().end()), all) << "once each";

    // Another world of the same seed finds the same one.
    SessionPlayers others;
    std::vector<PlayerAvatar> there;
    const auto twin = Support::SessionBodyWorld(root.root_string(), jobs, others, {}, WithItems);
    twin->ConfigureOwnerContinuation(there, 0, false, false);
    SessionTickRecord first;
    first.tick = 1;
    first.events = {Support::Arrival(
        1,
        Support::StandingEye(*twin, static_cast<float>(at.x), static_cast<float>(at.z) - 25.0f))};
    ASSERT_TRUE(Support::AdvanceSession(*twin, there, others, first));
    for (std::uint64_t tick = 2; tick < 40; ++tick) {
        SessionTickRecord record;
        record.tick = tick;
        ASSERT_TRUE(Support::AdvanceSession(*twin, there, others, record));
    }
    const auto same =
        std::ranges::find(twin->PlacedContainers()->All(), placed.site, &PlacedContainer::site);
    ASSERT_NE(same, twin->PlacedContainers()->All().end());
    EXPECT_EQ(same->position_mm, placed.position_mm);
    EXPECT_EQ(twin->PlacedContainers()->StateOf(*same)->store, loot);
}

TEST_F(WorldContainersTest, AnItemGoesFromTheChestToTheHandAndBack) {
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f, 8.0f));
    const auto id = PlaceAt(100.6f, 101.5f);
    ASSERT_NE(id, 0u);
    State(id).store.slots[2] = {"log", 2};
    const auto before = Everything(*session);

    EXPECT_EQ(Do(1, Kind::TakeOut, Slot(id, 2, "log")), Result::NotOpen);
    ASSERT_EQ(Do(1, Kind::OpenContainer, {ContainerAct::Open, id}), Result::Done);
    ASSERT_TRUE(Wait(12));
    ASSERT_EQ(State(id).lid, Box::LidState::Open);
    EXPECT_EQ(Do(1, Kind::PutIn, {ContainerAct::Store, id}), Result::NothingHeld);
    EXPECT_EQ(Do(1, Kind::TakeOut, Slot(id, 3, "log")), Result::NothingThere);
    EXPECT_EQ(Do(1, Kind::TakeOut, Slot(id, 2, "stone")), Result::NothingThere)
        << "another item than the player saw";
    ASSERT_EQ(Do(1, Kind::TakeOut, Slot(id, 2, "log")), Result::Done);
    ASSERT_NE(Held(1), nullptr) << "in the same tick";
    EXPECT_EQ(Held(1)->type, Shipped()->FindByContainerId("log")->type);
    EXPECT_EQ(State(id).store.slots[2].count, 1u);
    EXPECT_EQ(Do(1, Kind::TakeOut, Slot(id, 2, "log")), Result::HandsFull);
    EXPECT_EQ(Everything(*session), before);

    ASSERT_EQ(Do(1, Kind::PutIn, {ContainerAct::Store, id}), Result::Done);
    EXPECT_EQ(Held(1), nullptr);
    EXPECT_EQ(Everything(*session), before);
    EXPECT_EQ(Do(1, Kind::CloseContainer, {ContainerAct::Close, id}), Result::Done);
    ASSERT_TRUE(Wait(12));
    EXPECT_EQ(State(id).lid, Box::LidState::Closed);
    EXPECT_EQ(Do(1, Kind::OpenContainer, {ContainerAct::Open, id + 9}), Result::TooFar);

    Counts kinds;
    for (const auto& event : Boxes().DrainEvents())
        ++kinds[Box::EventKindName(event.kind)];
    EXPECT_EQ(kinds[Box::EventKindName(Box::EventKind::OpenStarted)], 1u);
    EXPECT_EQ(kinds[Box::EventKindName(Box::EventKind::ItemTaken)], 1u);
    EXPECT_EQ(kinds[Box::EventKindName(Box::EventKind::ItemPut)], 1u);
    EXPECT_EQ(kinds[Box::EventKindName(Box::EventKind::CloseStarted)], 1u);
}

TEST_F(WorldContainersTest, TwoPlayersAtOneChestNeitherDoubleNorLoseAnything) {
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f));
    const auto id = PlaceAt(100.6f, 101.5f);
    State(id).store.slots[0] = {"stone", 1};
    ASSERT_EQ(Do(1, Kind::OpenContainer, {ContainerAct::Open, id}), Result::Done);
    ASSERT_TRUE(Wait(12));
    const auto before = Everything(*session);

    // Both reach for the last stone in the same tick.
    ASSERT_TRUE(Tick({},
                     {Ask(1, Kind::TakeOut, Slot(id, 0, "stone")),
                      Ask(2, Kind::TakeOut, Slot(id, 0, "stone"))}));
    EXPECT_EQ(Last(1), Result::Done);
    EXPECT_EQ(Last(2), Result::NothingThere);
    EXPECT_NE(Held(1), nullptr);
    EXPECT_EQ(Held(2), nullptr);
    EXPECT_EQ(Everything(*session), before);

    // Closing it does not shut it in the face of the other one.
    ASSERT_EQ(Do(1, Kind::CloseContainer, {ContainerAct::Close, id}), Result::Done);
    EXPECT_EQ(State(id).lid, Box::LidState::Open);

    // Both put something into the last free place.
    const auto stone = Shipped()->FindByContainerId("stone")->type;
    const auto root_type = Shipped()->FindByContainerId("wild_root")->type;
    const auto motion = session->BodyParticipantMotion(SessionBodyKey(2));
    if (!motion) {
        FAIL() << "motion is missing";
    }
    const auto feet = motion->position;
    ASSERT_NE(session->SpawnGroundObject(root_type, feet, 0, 0), 0u);
    ASSERT_TRUE(session->GiveGroundItem(SessionBodyKey(2),
                                        session->GetGroundObjects().objects().rbegin()->first));
    ASSERT_TRUE(Wait(8));
    ASSERT_NE(Held(2), nullptr);
    ASSERT_EQ(Held(1)->type, stone);
    auto& slots = State(id).store.slots;
    for (std::size_t slot = 1; slot < slots.size(); ++slot)
        slots[slot] = {"berries", 1};
    const auto full = Everything(*session);
    ASSERT_TRUE(Tick({},
                     {Ask(1, Kind::PutIn, {ContainerAct::Store, id}),
                      Ask(2, Kind::PutIn, {ContainerAct::Store, id})}));
    EXPECT_EQ(Held(1), nullptr);
    EXPECT_EQ(Last(2), Result::NoRoom);
    ASSERT_NE(Held(2), nullptr);
    EXPECT_EQ(Held(2)->type, root_type);
    EXPECT_EQ(State(id).store.slots.front().count, 1u);
    EXPECT_TRUE(session->GetGroundObjects().objects().empty());
    EXPECT_EQ(Everything(*session), full);
}

TEST_F(WorldContainersTest, CustodyLastSlotGoesToTheFirstAcceptedRequest) {
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f));
    const auto id = PlaceAt(100.6f, 101.5f);
    ASSERT_NE(id, 0u);
    ASSERT_EQ(Do(1, Kind::OpenContainer, {ContainerAct::Open, id}), Result::Done);
    ASSERT_TRUE(Wait(12));
    for (const bool hand_first : {true, false}) {
        const auto hand = hand_first ? 1u : 2u;
        const auto pack = hand_first ? 2u : 1u;
        auto& slots = State(id).store.slots;
        for (auto& slot : slots) {
            slot = {"berries", 1};
        }
        slots.front() = {};
        Pack(hand, 1, "stone", 1);
        Pack(pack, 0, "wild_root", 1);
        const PackRequest hold{PackAct::Hold, 1, 0, ContainerItemTag("stone")};
        ASSERT_EQ(session->Packs()->Use(SessionBodyKey(hand), hold), Result::Done);
        ASSERT_TRUE(Wait(12));
        ASSERT_NE(Held(hand), nullptr);
        const auto before = Everything(*session);
        const auto store = Ask(hand, Kind::PutIn, {ContainerAct::Store, id});
        const auto put = Ask(pack,
                             Kind::PutFromPack,
                             {ContainerAct::PutFromPack, id, 0, ContainerItemTag("wild_root")});
        auto record = Next({}, {store, put});
        if (!hand_first) {
            std::ranges::reverse(record.inputs);
        }
        ASSERT_TRUE(players.Apply(*session, avatars, record));
        if (hand_first) {
            EXPECT_TRUE(players.actions().deeds().empty());
            RuntimeCheckpointReport report;
            EXPECT_FALSE(RuntimeCheckpoint::Capture(*session, report));
        }
        ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
        EXPECT_EQ(Last(1), Result::Done);
        EXPECT_EQ(Last(2), Result::NoRoom);
        ASSERT_EQ(players.actions().deeds().size(), 1u);
        EXPECT_EQ(players.actions().deeds().front().player, 1u);
        EXPECT_EQ(State(id).store.slots.front().item_id, hand_first ? "stone" : "wild_root");
        EXPECT_EQ(Held(hand) == nullptr, hand_first);
        EXPECT_EQ(InPack(pack, 0).empty(), !hand_first);
        EXPECT_EQ(Everything(*session), before);
    }
    // Refusal at commit cannot publish the provisional success.
    ASSERT_TRUE(Wait(12));
    State(id).store.slots.front() = {};
    ASSERT_TRUE(players.Apply(
        *session, avatars, Next({}, {Ask(2, Kind::PutIn, {ContainerAct::Store, id})})));
    EXPECT_TRUE(players.actions().deeds().empty());
    State(id).store.slots.front() = {"wild_root", 1};
    ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
    EXPECT_TRUE(players.actions().deeds().empty());
    EXPECT_NE(Last(2), Result::Done);
    EXPECT_NE(Held(2), nullptr);
}

TEST_F(WorldContainersTest, CustodyExpiredPackRetriesAtItsSavedPosition) {
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f));
    const auto key = SessionBodyKey(1);
    Pack(1, 0, "log", 1);
    const PackRequest hold{PackAct::Hold, 0, 0, ContainerItemTag("log")};
    ASSERT_EQ(session->Packs()->Use(key, hold), Result::Done);
    ASSERT_TRUE(Wait(2));
    ASSERT_TRUE(Tick({{SessionEventKind::Suspend, 1, 1, {}}}));
    ASSERT_NE(Held(1), nullptr);
    const auto at = Support::Value(SessionActionAim(avatars.front().position));
    auto filler = *Held(1);
    auto& ground = const_cast<GroundObjectStore&>(session->GetGroundObjects());
    const auto before = ground;
    filler.id = 1'000'000;
    while (ground.insert(filler)) {
        ++filler.id;
    }
    while (Boxes().All().size() + 2 < WorldContainers::kMaxContainers) {
        ASSERT_NE(Boxes().Place("ruin_chest", {500000, 90000, 500000}, 0), 0u);
    }
    const auto empty = Boxes().Place(WorldContainers::kLeftPack, {600000, 90000, 500000}, 0);
    ASSERT_NE(empty, 0u);
    const auto second = Boxes().Place(WorldContainers::kLeftPack, {601000, 90000, 500000}, 0);
    ASSERT_NE(second, 0u);
    const auto depart = Next({{SessionEventKind::Depart, 1, 1, {}}});
    ASSERT_TRUE(players.Apply(*session, avatars, depart));
    EXPECT_EQ(Held(1), nullptr);
    EXPECT_TRUE(InPack(1, 0).empty());
    EXPECT_FALSE(players.actions().HasItems());
    ground = before;
    // A second body left beyond the range of the container format.
    Pack(2, 0, "stone", 2);
    session->Packs()->PutDown(SessionBodyKey(2).id, {2'000'001.0f, 90.0f, 100.0f});
    EXPECT_TRUE(InPack(2, 0).empty());
    const auto spawn = Support::Value(SessionActionAim(session->GetMetadata().spawnPoint));
    const auto codec = session->Packs()->Module().components.front();
    std::vector<Luminumbra::ComponentRecord> records;
    ASSERT_TRUE(codec.encode(codec.state, session->GetRegistry(), records));
    ASSERT_EQ(records.size(), 2u);
    std::string reason;
    ASSERT_TRUE(codec.validate_with_state(codec.state, records, reason)) << reason;
    codec.decode(codec.state, session->GetRegistry(), {});
    codec.decode(codec.state, session->GetRegistry(), records);
    ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
    ASSERT_NE(Boxes().Find(empty), nullptr);
    EXPECT_EQ(Boxes().Find(empty)->position_mm.at(0), at.at(0));
    EXPECT_EQ(Boxes().Find(empty)->position_mm.at(2), at.at(2));
    EXPECT_EQ(State(empty).store.slots.front(), (Box::ItemStack{"log", 1}));
    ASSERT_TRUE(Tick());
    ASSERT_NE(Boxes().Find(second), nullptr);
    EXPECT_EQ(Boxes().Find(second)->position_mm.at(0), spawn.at(0));
    EXPECT_EQ(Boxes().Find(second)->position_mm.at(2), spawn.at(2));
    EXPECT_EQ(State(second).store.slots.front(), (Box::ItemStack{"stone", 2}));
    records.clear();
    ASSERT_TRUE(codec.encode(codec.state, session->GetRegistry(), records));
    EXPECT_TRUE(records.empty());
}

TEST_F(WorldContainersTest, WholePlacesGoBetweenTheChestAndThePack) {
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f, 8.0f));
    const auto id = PlaceAt(100.6f, 101.5f);
    auto& slots = State(id).store.slots;
    slots[0] = {"stone", 7};
    slots[3] = {"log", 3};
    slots[5] = {"berries", 9};
    const auto before = Everything(*session);
    const auto to_pack = [&](std::uint32_t slot, const char* item) {
        return ContainerRequest{ContainerAct::TakeToPack, id, slot, ContainerItemTag(item)};
    };
    EXPECT_EQ(Do(1, Kind::TakeToPack, to_pack(3, "log")), Result::NotOpen);
    ASSERT_EQ(Do(1, Kind::OpenContainer, {ContainerAct::Open, id}), Result::Done);
    ASSERT_TRUE(Wait(12));
    static_cast<void>(Boxes().DrainEvents());
    EXPECT_EQ(Do(1, Kind::TakeToPack, to_pack(3, "stone")), Result::NothingThere);
    EXPECT_EQ(Do(1, Kind::TakeToPack, to_pack(63, "stone")), Result::NothingThere);
    ASSERT_EQ(Do(1, Kind::TakeToPack, to_pack(3, "log")), Result::Done);
    EXPECT_EQ(InPack(1, 0).count, 3u);
    EXPECT_TRUE(State(id).store.slots[3].empty());
    ASSERT_EQ(Do(1, Kind::TakeAll, {ContainerAct::TakeAll, id}), Result::Done);
    EXPECT_EQ(Do(1, Kind::TakeAll, {ContainerAct::TakeAll, id}), Result::NothingThere);
    EXPECT_EQ(Everything(*session), before);
    EXPECT_EQ(Boxes().DrainEvents().size(), 2u) << "one sound for each deed that was done";

    ASSERT_EQ(Do(1, Kind::PutFromPack, {ContainerAct::PutFromPack, id, 0, ContainerItemTag("log")}),
              Result::Done);
    EXPECT_TRUE(InPack(1, 0).empty());
    EXPECT_EQ(Do(1, Kind::PutFromPack, {ContainerAct::PutFromPack, id, 0, ContainerItemTag("log")}),
              Result::NothingThere);
    EXPECT_EQ(Everything(*session), before);
}

TEST_F(WorldContainersTest, AFullPackTakesOnlyWhatFits) {
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f, 8.0f));
    const auto id = PlaceAt(100.6f, 101.5f);
    const auto limit = Shipped()->FindByContainerId("log")->stack;
    for (std::size_t slot = 0; slot < BodyPacks::kPlaces; ++slot)
        ASSERT_NO_FATAL_FAILURE(Pack(1, slot, "log", limit));
    ASSERT_NO_FATAL_FAILURE(Pack(1, 4, "log", limit - 1));
    State(id).store.slots[0] = {"log", 3};
    State(id).store.slots[1] = {"stone", 1};
    ASSERT_EQ(Do(1, Kind::OpenContainer, {ContainerAct::Open, id}), Result::Done);
    ASSERT_TRUE(Wait(12));
    const auto before = Everything(*session);
    ASSERT_EQ(Do(1, Kind::TakeAll, {ContainerAct::TakeAll, id}), Result::Done);
    EXPECT_EQ(State(id).store.slots[0].count, 2u);
    EXPECT_EQ(State(id).store.slots[1].count, 1u);
    EXPECT_EQ(Do(1, Kind::TakeAll, {ContainerAct::TakeAll, id}), Result::NoRoom);
    EXPECT_EQ(Do(1, Kind::TakeToPack, {ContainerAct::TakeToPack, id, 1, ContainerItemTag("stone")}),
              Result::NoRoom);
    EXPECT_EQ(Everything(*session), before);
}

TEST_F(WorldContainersTest, TwoPacksAtOneChestNeitherDoubleNorLoseAnything) {
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f));
    const auto id = PlaceAt(100.6f, 101.5f);
    State(id).store.slots[0] = {"stone", 6};
    State(id).store.slots[1] = {"berries", 4};
    ASSERT_NO_FATAL_FAILURE(Pack(2, 0, "log", 4));
    ASSERT_EQ(Do(1, Kind::OpenContainer, {ContainerAct::Open, id}), Result::Done);
    ASSERT_TRUE(Wait(12));
    const auto before = Everything(*session);
    const ContainerRequest stones{ContainerAct::TakeToPack, id, 0, ContainerItemTag("stone")};
    const ContainerRequest all{ContainerAct::TakeAll, id};

    // Both want the same stones in the same tick.
    ASSERT_TRUE(Tick({}, {Ask(1, Kind::TakeToPack, stones), Ask(2, Kind::TakeToPack, stones)}));
    EXPECT_EQ(Last(1), Result::Done);
    EXPECT_EQ(Last(2), Result::NothingThere);
    EXPECT_EQ(InPack(1, 0).count, 6u);
    EXPECT_EQ(Everything(*session), before);

    // One takes everything while the other puts something in.
    ASSERT_TRUE(Wait(8));
    ASSERT_TRUE(Tick(
        {},
        {Ask(1, Kind::TakeAll, all),
         Ask(2, Kind::PutFromPack, {ContainerAct::PutFromPack, id, 0, ContainerItemTag("log")})}));
    EXPECT_EQ(Last(1), Result::Done);
    EXPECT_EQ(Last(2), Result::Done);
    EXPECT_EQ(InPack(1, 1).item_id, "berries");
    EXPECT_TRUE(InPack(2, 0).empty());
    EXPECT_EQ(State(id).store.slots[0].count, 4u);
    EXPECT_EQ(Everything(*session), before);

    // Back and forth, both in every tick that allows it. Nothing is ever doubled or lost.
    for (int round = 0; round < 24; ++round) {
        ASSERT_TRUE(Wait(6));
        const auto step = [&](std::uint64_t player) {
            const auto pack = session->Packs()->Of(SessionBodyKey(player).id);
            const auto full =
                std::ranges::find_if(pack.slots, [](const auto& stack) { return !stack.empty(); });
            if ((static_cast<std::uint64_t>(round) + player) % 3 == 0 || full == pack.slots.end())
                return Ask(player, Kind::TakeAll, all);
            const auto slot = static_cast<std::uint32_t>(full - pack.slots.begin());
            return Ask(player,
                       Kind::PutFromPack,
                       {ContainerAct::PutFromPack, id, slot, ContainerItemTag(full->item_id)});
        };
        ASSERT_TRUE(Tick({}, {step(1), step(2)}));
        ASSERT_EQ(Everything(*session), before) << "round " << round;
    }
}

TEST_F(WorldContainersTest, PlayersUseTheirOwnPackThroughActions) {
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f));
    ASSERT_NO_FATAL_FAILURE(Pack(1, 0, "log", 2));
    const PackRequest log{PackAct::Hold, 0, 0, ContainerItemTag("log")};
    ASSERT_TRUE(
        Tick({}, {AskPack(1, Kind::HoldFromPack, log), AskPack(2, Kind::HoldFromPack, log)}));
    EXPECT_EQ(Last(1), Result::Done);
    EXPECT_EQ(Last(2), Result::NothingThere);
    ASSERT_TRUE(Wait(8));
    ASSERT_NE(Held(1), nullptr);
    EXPECT_EQ(Held(2), nullptr);
    ASSERT_TRUE(Tick({}, {AskPack(1, Kind::StowInPack, {})}));
    EXPECT_EQ(Last(1), Result::Done);
    ASSERT_TRUE(Wait(8));
    EXPECT_EQ(Held(1), nullptr);
    EXPECT_EQ(InPack(1, 0).count, 2u);
    ASSERT_TRUE(Tick({}, {AskPack(1, Kind::EatFromPack, log)}));
    EXPECT_EQ(Last(1), Result::NotFood);
}

TEST_F(WorldContainersTest, AChestBlocksTheWayAndClosesWhenEverybodyLeaves) {
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f));
    const auto id = PlaceAt(100.6f, 101.5f);
    ASSERT_TRUE(Tick());
    const auto choices = Boxes().Choices(SessionBodyKey(1), *Boxes().Find(id));
    ASSERT_FALSE(choices.empty());
    EXPECT_EQ(choices.front().verb, Box::Verb::Open);
    EXPECT_TRUE(choices.front().enabled());
    ASSERT_NE(Boxes().Within(SessionBodyKey(1)), nullptr);
    EXPECT_EQ(Boxes().Within(SessionBodyKey(1))->id, id);

    const auto in_the_way = [&] {
        return session->GetPhysicsSystem()->move_collision_solid(
            {luminumbra::body::kContainerProvider, 0, id},
            Boxes().Find(id)->Position() + Vec3(0.0f, 0.275f, 0.0f),
            0.0f,
            {},
            0.0f);
    };
    EXPECT_TRUE(in_the_way()) << "its solid is there";

    const auto far = PlaceAt(130.0f, 130.0f);
    State(far).lid = Box::LidState::Open;
    ASSERT_TRUE(Wait(12));
    EXPECT_EQ(State(far).lid, Box::LidState::Closed);
    EXPECT_EQ(Do(1, Kind::OpenContainer, {ContainerAct::Open, far}), Result::TooFar);
}

TEST_F(WorldContainersTest, OnlyTheSolidsNearAPlaceAreListedWithTheirTurn) {
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f));
    const auto place = [&](float x, float z, std::uint8_t turns) {
        const float y = session->GetWorldSystem()->GetTerrainHeightAt(x, z);
        return Boxes().Place("ruin_chest", Support::Value(SessionActionAim({x, y, z})), turns);
    };
    const auto flat = place(100.6f, 101.5f, 0);
    const auto turned = place(100.6f, 106.0f, 1);
    const auto far = place(160.0f, 160.0f, 0);
    ASSERT_NE(flat, 0u);
    ASSERT_NE(turned, 0u);
    ASSERT_NE(far, 0u);
    const auto expected = [&](std::uint32_t id) {
        const auto& placed = *Boxes().Find(id);
        const auto& h = Boxes().BodyOf(placed)->half_mm;
        Vec3 half = Vec3(h[0], h[1], h[2]) / 1000.0f;
        if (placed.quarter_turns % 2)
            std::swap(half.x, half.z);
        const auto centre = placed.Position() + Vec3(0.0f, half.y, 0.0f);
        return std::pair{centre - half, centre + half};
    };
    const auto boxes = Boxes().SolidBoxesNear(Vec3(100.6f, 0.0f, 103.0f), 4.0f);
    ASSERT_EQ(boxes.size(), 2u) << "the chest 60 metres away is not near";
    for (std::size_t i = 0; i < boxes.size(); ++i) {
        const auto [low, high] = expected(i ? turned : flat);
        EXPECT_FLOAT_EQ(boxes[i].low.x, low.x);
        EXPECT_FLOAT_EQ(boxes[i].low.y, low.y);
        EXPECT_FLOAT_EQ(boxes[i].low.z, low.z);
        EXPECT_FLOAT_EQ(boxes[i].high.x, high.x);
        EXPECT_FLOAT_EQ(boxes[i].high.y, high.y);
        EXPECT_FLOAT_EQ(boxes[i].high.z, high.z);
    }
    ASSERT_EQ(Boxes().SolidBoxesNear(Vec3(160.0f, 0.0f, 160.0f), 1.0f).size(), 1u);
    EXPECT_TRUE(Boxes().SolidBoxesNear(Vec3(-300.0f, 0.0f, -300.0f), 20.0f).empty());
}

TEST_F(WorldContainersTest, AJoiningPlayerHasTheSameContainers) {
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f));
    const auto id = PlaceAt(100.6f, 101.5f);
    State(id).store.slots[0] = {"log", 3};
    ASSERT_EQ(Do(1, Kind::OpenContainer, {ContainerAct::Open, id}), Result::Done);
    ASSERT_TRUE(Wait(12));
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
    const auto both = [&](std::vector<SessionInput> inputs) {
        const auto record = Next({}, std::move(inputs));
        ASSERT_TRUE(Support::AdvanceSession(*session, avatars, players, record));
        ASSERT_TRUE(Support::AdvanceSession(copy->session(), copy->avatars(), joined, record));
        ASSERT_EQ(joined.Hash(copy->session()), players.Hash(*session)) << record.tick;
        ASSERT_EQ(Everything(copy->session()), Everything(*session)) << record.tick;
    };
    ASSERT_NO_FATAL_FAILURE(both({}));
    ASSERT_NO_FATAL_FAILURE(both({Ask(2, Kind::TakeOut, Slot(id, 0, "log"))}));
    EXPECT_NE(Held(2), nullptr);
    EXPECT_NE(copy->session().HeldItemOf(SessionBodyKey(2)), nullptr);
    for (int i = 0; i < 8; ++i)
        ASSERT_NO_FATAL_FAILURE(both({}));
    ASSERT_NO_FATAL_FAILURE(both({Ask(2, Kind::PutIn, {ContainerAct::Store, id})}));
    for (int i = 0; i < 40; ++i)
        ASSERT_NO_FATAL_FAILURE(both({}));
    EXPECT_EQ(State(id).store.slots[0].count, 3u);
}

TEST_F(WorldContainersTest, ASaveKeepsContainersAndWhatIsInThem) {
    session = std::make_unique<GameSession>();
    session->SetRootPath(root.root_string());
    session->SetJobSystem(&jobs);
    session->SetActiveRegionsEnabled(true);
    WithItems(*session);
    ASSERT_TRUE(session->CreateWorld("Chests", "1337", "default")) << session->GetWorldOpenError();
    const auto id = PlaceAt(100.6f, 101.5f);
    ASSERT_NE(id, 0u);
    State(id).store.slots[2] = {"log", 2};
    State(id).lid = Box::LidState::Open;
    // Copies: the list belongs to the session, and the world may have containers of its own.
    const auto count = Boxes().All().size();
    const auto position = Boxes().Find(id)->position_mm;
    const auto before = Everything(*session);
    const auto save = root.path() / "chest";
    ASSERT_TRUE(session->SaveWorldStateTo(save, nullptr, true));
    State(id).store.slots[2] = {};
    State(id).store.slots[5] = {"stone", 1};
    State(id).lid = Box::LidState::Closed;
    ASSERT_NE(PlaceAt(104.0f, 104.0f), 0u);
    ASSERT_TRUE(session->LoadWorldStateFrom(save)) << session->GetWorldOpenError();
    ASSERT_EQ(Boxes().All().size(), count);
    ASSERT_NE(Boxes().Find(id), nullptr);
    EXPECT_EQ(Boxes().Find(id)->position_mm, position);
    EXPECT_EQ(Everything(*session), before);
    EXPECT_EQ(State(id).store.slots[2].count, 2u);
    EXPECT_EQ(State(id).lid, Box::LidState::Open);
}

// --- Food on a fire, from and to the hand ---

namespace {

std::uint32_t TypeOf(const char* name) {
    return Shipped()->FindByName(name)->type;
}

} // namespace

TEST_F(WorldContainersTest, FoodGoesFromTheHandOntoTheFireAndAFailureLosesNothing) {
    using Luminumbra::world::HearthRefusal;
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f, 8.0f));
    auto* fires = session->Fires();
    ASSERT_NE(fires, nullptr) << "play modules include the hearths";
    const auto key = SessionBodyKey(1);
    const auto feet = session->BodyParticipantMotion(key);
    ASSERT_TRUE(feet);
    ASSERT_TRUE(fires->Place(feet->position + Luminumbra::Vec3(2.0f, 0.0f, 0.0f), 1000, 3).ok());
    const auto at = fires->Find(1)->Position();
    const auto fish = TypeOf("raw-fish");

    const auto take_into_hand = [&](std::uint32_t type) {
        ASSERT_NE(session->SpawnGroundObject(type, feet->position, 0, 0), 0u);
        ASSERT_TRUE(
            session->GiveGroundItem(key, session->GetGroundObjects().objects().rbegin()->first));
        ASSERT_TRUE(Wait(2));
        ASSERT_NE(Held(1), nullptr);
    };
    ASSERT_NO_FATAL_FAILURE(take_into_hand(fish));

    // The first fish goes on the spit, and the hand is empty afterwards.
    ASSERT_TRUE(fires->GiveFromHand(*session, key, 1, at, 0).ok());
    ASSERT_TRUE(Wait(2));
    EXPECT_EQ(Held(1), nullptr);
    EXPECT_EQ(fires->Find(1)->cook[0].count, 1u);

    // A second one asked for the busy spit is refused, and stays in the hand.
    ASSERT_NO_FATAL_FAILURE(take_into_hand(fish));
    const auto before = fires->Find(1)->cook;
    EXPECT_EQ(fires->GiveFromHand(*session, key, 1, at, 1).refusal, HearthRefusal::PlaceBusy);
    ASSERT_TRUE(Wait(2));
    ASSERT_NE(Held(1), nullptr);
    EXPECT_EQ(Held(1)->type, fish);
    EXPECT_EQ(fires->Find(1)->cook, before);
    // A hand that is full cannot take the food back, and the fire keeps it.
    EXPECT_EQ(fires->CollectToHand(*session, key, 1, at).refusal, HearthRefusal::HandsFull);
    EXPECT_EQ(fires->Find(1)->cook, before);
    // Nothing that is not on the fire's side, and nothing far from it.
    EXPECT_EQ(fires->GiveFromHand(*session, key, 1, at + glm::vec3(5.0f, 0.0f, 0.0f), 0).refusal,
              HearthRefusal::NoHearth);
    EXPECT_NE(Held(1), nullptr);

    // Without an explicit place it goes to the pot, which still takes half a stew.
    ASSERT_TRUE(fires->GiveFromHand(*session, key, 1, at, 0).ok());
    ASSERT_TRUE(Wait(2));
    EXPECT_EQ(Held(1), nullptr);
    EXPECT_EQ(fires->Find(1)->cook[2].count, 1u);

    // The last thing put on comes back to the free hand, as the food that went on.
    ASSERT_TRUE(fires->CollectToHand(*session, key, 1, at).ok());
    ASSERT_TRUE(Wait(2));
    ASSERT_NE(Held(1), nullptr);
    EXPECT_EQ(Held(1)->type, fish);
    EXPECT_EQ(fires->Find(1)->cook[0].count, 0u);
    EXPECT_EQ(fires->Find(1)->cook[2].count, 1u);
    EXPECT_TRUE(session->GetGroundObjects().objects().empty())
        << "one fish in the hand and one on the fire: none lies about";
}

TEST_F(WorldContainersTest, ADoneDishComesIntoTheHandAsANewItem) {
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f, 8.0f));
    auto* fires = session->Fires();
    ASSERT_NE(fires, nullptr);
    const auto key = SessionBodyKey(1);
    const auto feet = session->BodyParticipantMotion(key);
    ASSERT_TRUE(feet);
    ASSERT_TRUE(fires->Place(feet->position + Luminumbra::Vec3(2.0f, 0.0f, 0.0f), 1000, 3).ok());
    const auto at = fires->Find(1)->Position();
    ASSERT_TRUE(
        fires->Give(1, at, TypeOf("raw-fish"), {}, session->GetSimulationTickCount(), 0).ok());

    // Heat takes 90 seconds; a saved record that has had it is the quick way to a done dish.
    auto codec = fires->Module().components.front();
    std::vector<Luminumbra::ComponentRecord> records;
    const entt::registry none;
    ASSERT_TRUE(codec.encode(fires, none, records));
    ASSERT_EQ(records.size(), 1u);
    constexpr std::size_t kPlaceBytes = 1 + 4 + 4 * 12;
    const std::size_t spit = records[0].bytes.size() - luminumbra::game::kCookPlaces * kPlaceBytes;
    const std::uint32_t units = Shipped()->Cooking()->Recipes()[0].cook_units;
    for (int i = 0; i < 4; ++i)
        records[0].bytes[spit + 1 + i] = static_cast<char>((units >> (8 * i)) & 0xff);
    std::string reason;
    ASSERT_TRUE(codec.validate(records, reason)) << reason;
    entt::registry entities;
    codec.decode(fires, entities, records);

    ASSERT_TRUE(fires->CollectToHand(*session, key, 1, at).ok());
    ASSERT_TRUE(Wait(2));
    ASSERT_NE(Held(1), nullptr);
    EXPECT_EQ(Held(1)->type, TypeOf("cooked-fish"));
    EXPECT_GT(Held(1)->state.made_tick, 0u) << "a dish is as old as the moment it was taken";
    EXPECT_EQ(fires->Find(1)->cook[0], Luminumbra::world::CookPlace{});
    EXPECT_TRUE(session->GetGroundObjects().objects().empty());
}

TEST_F(WorldContainersTest, TheWorldsOwnPlayerGivesAndCollectsByCommandWithAnotherAvatarThere) {
    using Luminumbra::world::HearthCollectCommand;
    using Luminumbra::world::HearthGiveCommand;
    using Luminumbra::world::HearthRefusal;
    ASSERT_NO_FATAL_FAILURE(Enter(100.0f, 100.0f));
    auto* fires = session->Fires();
    ASSERT_NE(fires, nullptr);
    const auto feet = session->BodyParticipantMotion(SessionBodyKey(1));
    ASSERT_TRUE(feet);
    ASSERT_TRUE(fires->Place(feet->position + Luminumbra::Vec3(2.0f, 0.0f, 0.0f), 1000, 3).ok());
    const auto at = fires->Find(1)->Position();
    const auto mm = fires->Find(1)->position_mm;
    const auto fish = TypeOf("raw-fish");
    const auto hold = [&](std::uint64_t player) {
        ASSERT_NE(session->SpawnGroundObject(fish, feet->position, 0, 0), 0u);
        ASSERT_TRUE(session->GiveGroundItem(SessionBodyKey(player),
                                            session->GetGroundObjects().objects().rbegin()->first));
        ASSERT_TRUE(Wait(2));
        ASSERT_NE(Held(player), nullptr);
    };
    const auto submit = [&](const std::string& line) {
        const auto sent = session->SubmitCommand(line,
                                                 {Luminumbra::Commands::EntryPoint::Headless,
                                                  Luminumbra::Commands::Authority::Authoritative,
                                                  Luminumbra::Commands::Permission::Modify});
        ASSERT_EQ(sent.status, Luminumbra::Commands::Status::Queued) << line;
        ASSERT_TRUE(Wait(3));
    };
    ASSERT_NO_FATAL_FAILURE(hold(1));
    ASSERT_NO_FATAL_FAILURE(hold(2));

    // Each says which body it is, and each fish goes where its player asked: places are counted
    // from 1, so 3 is the pot, which takes a fish alone, and 0 is any place (the spit is first).
    ASSERT_NO_FATAL_FAILURE(submit(HearthGiveCommand(1, 0, mm, SessionBodyKey(1).id)));
    ASSERT_NO_FATAL_FAILURE(submit(HearthGiveCommand(1, 3, mm, SessionBodyKey(2).id)));
    EXPECT_EQ(fires->Find(1)->cook[0].count, 1u);
    EXPECT_EQ(fires->Find(1)->cook[1].count, 0u);
    EXPECT_EQ(fires->Find(1)->cook[2].count, 1u);
    EXPECT_EQ(Held(1), nullptr);
    EXPECT_EQ(Held(2), nullptr);

    // The second player takes back what is on the fire, into its own hand only. Both hands are
    // empty now, so a fish in the hand afterwards can only have come from the fire.
    ASSERT_NO_FATAL_FAILURE(submit(HearthCollectCommand(1, mm, SessionBodyKey(2).id)));
    EXPECT_EQ(Held(1), nullptr);
    ASSERT_NE(Held(2), nullptr);
    EXPECT_EQ(Held(2)->type, fish);
    EXPECT_EQ(fires->Find(1)->cook[0].count, 0u) << "the first thing on the fire came back";
    EXPECT_EQ(fires->Find(1)->cook[2].count, 1u) << "the pot is left alone";

    // Only a body that is an avatar of this world can act. The refusal changes nothing.
    const auto cook = fires->Find(1)->cook;
    const auto other = static_cast<float>(SessionBodyKey(2).id);
    EXPECT_EQ(fires->GiveFromAvatar(other + 1000.0f, 1, at, 0).refusal, HearthRefusal::NoPlayer);
    EXPECT_EQ(fires->GiveFromAvatar(other + 0.5f, 1, at, 0).refusal, HearthRefusal::NoPlayer);
    EXPECT_EQ(fires->CollectForAvatar(other + 1000.0f, 1, at).refusal, HearthRefusal::NoPlayer);
    EXPECT_EQ(fires->GiveFromAvatar(static_cast<float>(SessionBodyKey(1).id), 1, at, 0).refusal,
              HearthRefusal::NeedsItem)
        << "the first player is found, and holds nothing";
    EXPECT_EQ(fires->Find(1)->cook, cook);
}

} // namespace
