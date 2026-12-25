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
#include "luminumbra_common/world/PlaceDiscovery.h"
#include "luminumbra_common/world/StructurePlacement.h"
#include "luminumbra_common/world/WorldContainers.h"

#include <gtest/gtest.h>

#include <map>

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
    // Everything there is, in containers, in hands and on the ground.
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
    const auto placed = Boxes().All();
    const auto before = Everything(*session);
    const auto save = root.path() / "chest";
    ASSERT_TRUE(session->SaveWorldStateTo(save, nullptr, true));
    State(id).store.slots[2] = {};
    State(id).store.slots[5] = {"stone", 1};
    State(id).lid = Box::LidState::Closed;
    ASSERT_NE(PlaceAt(104.0f, 104.0f), 0u);
    ASSERT_TRUE(session->LoadWorldStateFrom(save)) << session->GetWorldOpenError();
    ASSERT_EQ(Boxes().All().size(), placed.size());
    EXPECT_EQ(Boxes().Find(id)->position_mm, placed.back().position_mm);
    EXPECT_EQ(Everything(*session), before);
    EXPECT_EQ(State(id).store.slots[2].count, 2u);
    EXPECT_EQ(State(id).lid, Box::LidState::Open);
}

} // namespace
