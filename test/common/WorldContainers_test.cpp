// The containers of a world: they stand beside ruins, two players share one without doubling or
// losing anything, and saves and joining players carry them.

#include "../support/OptionalValue.h"
#include "../support/SessionBodyWorld.h"

#include "luminumbra_common/components/SimulationIdentityComponent.h"
#include "luminumbra_common/game/ItemCatalogue.h"
#include "luminumbra_common/game/RuntimeCheckpoint.h"
#include "luminumbra_common/game/SessionInput.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/BodyPacks.h"
#include "luminumbra_common/world/PlaceDiscovery.h"
#include "luminumbra_common/world/StructurePlacement.h"
#include "luminumbra_common/world/WorldContainers.h"

#include <gtest/gtest.h>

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
    EXPECT_EQ(Held(2), nullptr) << "it lies at the feet";
    EXPECT_EQ(State(id).store.slots[0].count, 1u);
    EXPECT_EQ(session->GetGroundObjects().objects().size(), 1u);
    EXPECT_EQ(Everything(*session), full);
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

} // namespace
