// Hands and strikes in the running world of a session: input bytes go in as from a player, and
// the world itself moves the items and pushes the bodies.

#include "../support/OptionalValue.h"
#include "../support/SessionBodyWorld.h"

#include "luminumbra_client/session/ItemInSight.h"
#include "luminumbra_common/ai/CreatureWounds.h"
#include "luminumbra_common/body/BodyCodec.h"
#include "luminumbra_common/body/BodyContinuation.h"
#include "luminumbra_common/body/BodyHands.h"
#include "luminumbra_common/body/MeleeClock.h"
#include "luminumbra_common/core/Log.h"
#include "luminumbra_common/core/LogDispatcherSink.h"
#include "luminumbra_common/game/LiveCombat.h"
#include "luminumbra_common/game/RuntimeCheckpoint.h"
#include "luminumbra_common/game/SessionInput.h"
#include "luminumbra_common/game/ThrownHits.h"
#include "luminumbra_common/game/ThrownItems.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/world/SessionAction.h"

#include <gtest/gtest.h>
#include <spdlog/sinks/base_sink.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {
namespace body = luminumbra::body;
namespace Comp = Luminumbra::Components;
namespace Support = Luminumbra::TestSupport;
using namespace Luminumbra::Net;
using namespace Luminumbra::world;
using Luminumbra::Vec3;
using Luminumbra::World::PlayerAvatar;
using Luminumbra::World::SessionBodyKey;
using Bytes = std::vector<std::uint8_t>;

class LiveCombatTest : public testing::Test {
protected:
    Support::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    SessionPlayers players;
    std::vector<PlayerAvatar> avatars;
    std::unique_ptr<GameSession> session;

    // Both players look along +z, so player 1 has player 2 in front of it.
    void SetUp() override {
        jobs.startup(1);
        session = Support::SessionBodyWorld(root.root_string(), jobs, players);
        session->ConfigureOwnerContinuation(avatars, 0, false, false);
        ASSERT_TRUE(Tick({Support::Arrival(1, Support::StandingEye(*session, 100.0f, 100.0f)),
                          Support::Arrival(2, Support::StandingEye(*session, 100.0f, 101.0f))}));
        ASSERT_TRUE(Wait(10));
    }

    SessionTickRecord Next(std::vector<SessionEvent> events, std::vector<SessionInput> inputs) {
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

    const body::BodyState& State(std::uint64_t player) const {
        return session->BodyRoster().Find(SessionBodyKey(player))->ledger.state();
    }
    const body::BodyProfile& Profile() const {
        return *session->BodyPlan()->profile;
    }
    body::HandState Hands(std::uint64_t player) const {
        body::HandState hands;
        EXPECT_TRUE(body::BodyHands::Read(Profile(), State(player), hands));
        return hands;
    }
    body::MeleeState Melee(std::uint64_t player) const {
        body::MeleeState melee;
        EXPECT_TRUE(body::ReadMelee(Profile(), State(player), melee));
        return melee;
    }

    Bytes Input(std::uint64_t player, const body::BodyEdge& edge) const {
        auto poll = SessionWalkInput(State(player), 0.0f, 0.0f);
        poll.edges.push_back(edge);
        body::BodyIntentV1 command;
        if (luminumbra::ai::SealLocalInput(Profile(), State(player), poll, command) !=
            luminumbra::ai::WishStatus::Ready)
            return {};
        return EncodeSessionIntents({&command, 1});
    }
    static body::BodyEdge Verb(std::uint8_t verb, std::uint8_t sector = 0) {
        body::BodyEdge edge;
        edge.verb_namespace = body::verbs::kHandling;
        edge.verb = verb;
        edge.sector = sector;
        return edge;
    }
    static body::BodyEdge Grab(std::uint64_t object) {
        auto edge = Verb(body::verbs::kGrab);
        edge.target = luminumbra::game::GroundItemKey(object);
        return edge;
    }
    body::BodyEdge Hand(body::HandVerb verb, std::uint32_t addressed) const {
        body::BodyEdge edge;
        edge.verb_namespace = body::verbs::kModule;
        edge.verb = static_cast<std::uint8_t>(verb);
        edge.module = body::BodyHands::Select(Profile())->module;
        edge.addressed = addressed;
        return edge;
    }

    std::uint64_t Item(float x, float z) {
        const Vec3 at{x, session->GetWorldSystem()->GetTerrainHeightAt(x, z), z};
        const auto mm = Support::Value(SessionActionAim(at));
        return session->SpawnGroundObject(7, mm[0], mm[1], mm[2], 0, 0);
    }

    // An animal that stands still until it is hurt.
    entt::entity Deer(float x, float z) {
        auto& registry = session->GetRegistry();
        const auto deer = registry.create();
        const auto ground = session->GetWorldSystem()->GetTerrainHeightAt(x, z);
        registry.emplace<Comp::TransformComponent>(deer).position = Vec3{x, ground, z};
        auto& creature = registry.emplace<Comp::CreatureComponent>(deer);
        creature.species_id = Comp::CreatureSpeciesId16("deer");
        creature.move_speed = 0;
        return deer;
    }
    // Player 1 takes an item that lies beside it.
    std::uint64_t Take() {
        const auto id = Item(100.4f, 100.4f);
        EXPECT_TRUE(Tick({}, {{1, Input(1, Grab(id))}}));
        EXPECT_TRUE(Wait(3));
        EXPECT_TRUE(Hands(1).object.valid());
        return id;
    }
    // What a client sends in each tick while its player only holds keys down. Without input for
    // some ticks the session lets go of every held key.
    SessionInput Holding(std::uint64_t player) const {
        const auto poll = SessionWalkInput(State(player), 0.0f, 0.0f);
        body::BodyIntentV1 command;
        EXPECT_EQ(luminumbra::ai::SealLocalInput(Profile(), State(player), poll, command),
                  luminumbra::ai::WishStatus::Ready);
        return {player, EncodeSessionIntents({&command, 1})};
    }
    body::BodyIntentV1 FutureGrab(std::uint64_t player, std::uint64_t id) const {
        std::vector<body::BodyIntentV1> commands;
        if (!DecodeSessionIntents(Input(player, Grab(id)), commands) || commands.size() != 1) {
            ADD_FAILURE() << "Could not seal a grab";
            return {};
        }
        auto command = commands.front();
        command.tick += 8;
        command.command_sequence += 8;
        command.axes[static_cast<std::size_t>(body::BodyAxis::Forward)] = 1234;
        command.pace = 5000;
        return command;
    }
    void QueueGrab(const body::BodyIntentV1& command) {
        const auto tick = session->GetSimulationTickCount() + 1;
        const auto bytes = EncodeSessionIntents({&command, 1});
        ASSERT_EQ(AdmitSessionInput(*session, command.key, tick, bytes).accepted, 1U);
        const auto& ledger = session->BodyRoster().Find(command.key)->ledger;
        ASSERT_EQ(ledger.pending_commands().at(command.tick), command);
    }
    void CheckFuture(const body::BodyIntentV1& command, bool retained) const {
        const auto& ledger = session->BodyRoster().Find(command.key)->ledger;
        auto expected = command;
        if (!retained)
            expected.edges.clear();
        ASSERT_EQ(ledger.pending_commands().at(command.tick), expected);
        const auto sequence = command.edges.front().sequence;
        EXPECT_EQ(body::HasTerminalResult(ledger.state().ledger, sequence), !retained);
        EXPECT_EQ(std::ranges::count_if(ledger.history(),
                                        [&](const body::EdgeReceipt& receipt) {
                                            return receipt.sequence == sequence &&
                                                   receipt.status == body::EdgeStatus::Refused;
                                        }),
                  retained ? 0 : 1);
    }
    void CheckPublication(std::uint64_t player) const {
        const auto& published = session->LastBodyStep().published;
        const auto at =
            std::ranges::find(published, SessionBodyKey(player), &body::BodyPublication::key);
        ASSERT_NE(at, published.end());
        EXPECT_EQ(at->state, State(player));
        Bytes bytes;
        ASSERT_TRUE(body::EncodeState(State(player), bytes).ok());
        EXPECT_EQ(at->state_hash, body::HashBytes(bytes));
    }
    void CheckJoin() {
        RuntimeCheckpointReport report;
        std::string bytes;
        const auto captured = RuntimeCheckpoint::Capture(*session, report);
        ASSERT_TRUE(captured) << report.error;
        ASSERT_TRUE(captured->Encode(bytes, report)) << report.error;
        SessionPlayers joined;
        auto copy =
            RuntimeCheckpoint::Restore(bytes,
                                       Support::SessionBodyWorld(root.root_string(), jobs, joined),
                                       root.path(),
                                       report);
        ASSERT_TRUE(copy) << report.error;
        std::string error;
        ASSERT_TRUE(joined.BindRestored(copy->session(), error)) << error;
        const auto hash = players.Hash(*session);
        ASSERT_TRUE(hash);
        EXPECT_EQ(joined.Hash(copy->session()), hash);
        for (const auto& entry : session->BodyRoster().entries()) {
            const auto* peer = copy->session().BodyRoster().Find(entry.ledger.state().key);
            ASSERT_NE(peer, nullptr);
            EXPECT_EQ(peer->ledger.pending_commands(), entry.ledger.pending_commands());
        }
    }
    // The first hit within the time of one swing.
    std::optional<body::BodyImpact> Hit(std::uint64_t holding = 0) {
        for (int i = 0; i < 40; ++i) {
            if (!(holding ? Tick({}, {Holding(holding)}) : Tick()))
                return std::nullopt;
            if (!session->BodyCombat().impacts.empty())
                return session->BodyCombat().impacts.front();
        }
        return std::nullopt;
    }
};

TEST_F(LiveCombatTest, AnItemIsInTheHandOrOnTheGroundAndNeverBoth) {
    const auto id = Take();
    EXPECT_EQ(Hands(1).object, luminumbra::game::GroundItemKey(id));
    EXPECT_EQ(session->GetGroundObjects().find(id), nullptr);
    ASSERT_EQ(session->BodyCustody().size(), 1u);
    EXPECT_EQ(session->BodyCustody().front().object.parent, SessionBodyKey(1));

    // The other player asks for the same item too late.
    ASSERT_TRUE(Tick({}, {{2, Input(2, Grab(id))}}));
    ASSERT_TRUE(Wait(3));
    EXPECT_FALSE(Hands(2).object.valid());

    ASSERT_TRUE(Tick({}, {{1, Input(1, Hand(body::HandVerb::Drop, Hands(1).grab))}}));
    ASSERT_TRUE(Wait(3));
    EXPECT_FALSE(Hands(1).object.valid());
    EXPECT_TRUE(session->BodyCustody().empty());
    const auto* dropped = session->GetGroundObjects().find(id);
    ASSERT_NE(dropped, nullptr);
    EXPECT_EQ(dropped->type, 7u);
    EXPECT_EQ(dropped->flags & GroundObject::kHeld, 0);
}

TEST_F(LiveCombatTest, TwoGrabsShareTheLastDepartureSlot) {
    const auto first = Item(100.4f, 100.4f);
    const auto second = Item(100.4f, 101.4f);
    ASSERT_NE(first, 0u);
    ASSERT_NE(second, 0u);
    ASSERT_NO_FATAL_FAILURE(Support::FillGroundAndQueue(*session, players, first, 1));
    const auto& ground = session->GetGroundObjects();
    const auto& actions = players.actions();
    ASSERT_TRUE(Tick({}, {{1, Input(1, Grab(first))}, {2, Input(2, Grab(second))}}));
    for (int tick = 0; tick < 3 && session->BodyCombat().taken.empty(); ++tick) {
        ASSERT_TRUE(Tick());
    }
    ASSERT_EQ(session->BodyCombat().taken.size(), 1u);
    EXPECT_EQ(session->BodyCombat().taken.front().object, first);
    EXPECT_TRUE(Hands(1).object.valid());
    EXPECT_FALSE(Hands(2).object.valid());
    EXPECT_EQ(ground.find(first), nullptr);
    EXPECT_NE(ground.find(second), nullptr);
    EXPECT_FALSE(session->GiveGroundItem(SessionBodyKey(2), second));
    EXPECT_TRUE(actions.ItemsFit(*session));
}

TEST_F(LiveCombatTest, GiftAndGrabCompeteForTheLastDepartureSlot) {
    const auto first = Item(100.4f, 100.4f);
    const auto second = Item(100.4f, 101.4f);
    ASSERT_NE(second, 0u);
    ASSERT_NO_FATAL_FAILURE(Support::FillGroundAndQueue(*session, players, first, 1));
    ASSERT_TRUE(session->GiveGroundItem(SessionBodyKey(2), second));
    ASSERT_TRUE(Tick({}, {{1, Input(1, Grab(first))}}));
    ASSERT_EQ(session->BodyCombat().taken.size(), 1u);
    EXPECT_EQ(session->BodyCombat().taken.front().object, first);
    EXPECT_EQ(Hands(1).object, luminumbra::game::GroundItemKey(first));
    EXPECT_FALSE(Hands(2).object.valid());
    EXPECT_EQ(session->GetGroundObjects().find(first), nullptr);
    EXPECT_NE(session->GetGroundObjects().find(second), nullptr);
    EXPECT_EQ(session->GroundPickupRoom(), 0u);
    EXPECT_TRUE(players.actions().ItemsFit(*session));
}

TEST(ItemInSight, WaitingDropsRemainTargetableOutsideTheActionRange) {
    const Vec3 eye{32'001.0f, 1.0f, 0.0f};
    const Vec3 front{0.0f, 0.0f, 1.0f};
    ASSERT_FALSE(SessionActionAim(eye));
    GroundObject item{.id = 1, .type = 7, .x_mm = 32'001'000, .y_mm = 1000, .z_mm = 1000};
    GroundObjectStore ground;
    ASSERT_TRUE(ground.insert(item));
    item.id = 2;
    const std::deque<GroundObject> waiting{item};
    for (const bool room : {true, false}) {
        const auto target = Luminumbra::Client::ItemInSight(ground, eye, front, &waiting, room);
        if (!target)
            FAIL() << "Expected a waiting drop in sight";
        EXPECT_EQ(*target, item);
    }
    EXPECT_FALSE(Luminumbra::Client::ItemInSight(ground, eye, front));
    EXPECT_FALSE(Luminumbra::Client::ItemInSight(ground, eye, -front, &waiting));
}

TEST_F(LiveCombatTest, BodyGrabsRecoverWaitingDropsAtCapacity) {
    const auto ground_id = Item(100.4f, 100.4f);
    ASSERT_NO_FATAL_FAILURE(Support::FillGroundAndQueue(*session, players, ground_id, 0));
    const auto& drops = session->WaitingDrops();
    ASSERT_EQ(drops.size(), SessionActions::kMaxOutstanding);
    const auto first = drops.front();
    const auto full = session->GetGroundObjects().size();
    // A lower-id ground object and the entire queue occupy the same spot.
    const Vec3 eye = Support::StandingEye(*session, 100.0f, 100.0f);
    const Vec3 front = glm::normalize(Vec3(first.x_mm, first.y_mm, first.z_mm) * 0.001f - eye);
    const auto target = Luminumbra::Client::ItemInSight(*session, eye, front);
    if (!target)
        FAIL() << "Expected the first waiting drop in sight";
    EXPECT_EQ(target->id, first.id);
    ASSERT_TRUE(Tick({}, {{1, Input(1, Grab(target->id))}, {2, Input(2, Grab(target->id))}}));
    ASSERT_EQ(session->BodyCombat().taken.size(), 1u);
    EXPECT_EQ(Hands(1).object, luminumbra::game::GroundItemKey(first.id));
    EXPECT_FALSE(Hands(2).object.valid());
    ASSERT_NE(session->HeldItemOf(SessionBodyKey(1)), nullptr);
    EXPECT_EQ(*session->HeldItemOf(SessionBodyKey(1)), first);
    EXPECT_EQ(drops.size(), SessionActions::kMaxOutstanding - 1);
    EXPECT_EQ(std::ranges::count(drops, first.id, &GroundObject::id), 0);
    EXPECT_EQ(session->GetGroundObjects().size(), full);
    EXPECT_NE(session->GetGroundObjects().find(ground_id), nullptr);
    EXPECT_EQ(session->GroundPickupRoom(), 0u);
    EXPECT_TRUE(players.actions().ItemsFit(*session));

    // A checkpoint carries precisely the remaining queue and the new grip.
    RuntimeCheckpointReport report;
    const auto captured = RuntimeCheckpoint::Capture(*session, report);
    ASSERT_TRUE(captured) << report.error;
    std::string checkpoint;
    ASSERT_TRUE(captured->Encode(checkpoint, report)) << report.error;
    SessionPlayers joined;
    auto copy =
        RuntimeCheckpoint::Restore(checkpoint,
                                   Support::SessionBodyWorld(root.root_string(), jobs, joined),
                                   root.path(),
                                   report);
    ASSERT_TRUE(copy) << report.error;
    std::string error;
    ASSERT_TRUE(joined.BindRestored(copy->session(), error)) << error;
    EXPECT_EQ(copy->session().WaitingDrops(), drops);
    const auto* held = copy->session().HeldItemOf(SessionBodyKey(1));
    ASSERT_NE(held, nullptr);
    EXPECT_EQ(*held, first);
    EXPECT_EQ(copy->session().GetGroundObjects().size(), full);
    EXPECT_TRUE(joined.actions().ItemsFit(copy->session()));

    // Throwing the recovered item releases a slot for an ordinary ground grab.
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 2, 1, {}}}));
    ASSERT_TRUE(Tick({}, {{1, Input(1, Verb(body::verbs::kThrow))}}));
    ASSERT_TRUE(Wait(12));
    const auto charge = Hands(1).charge;
    ASSERT_NE(charge, 0u);
    ASSERT_TRUE(Tick({}, {{1, Input(1, Hand(body::HandVerb::Release, charge))}}));
    ASSERT_TRUE(Wait(3));
    ASSERT_TRUE(session->Thrown()->Flies(first.id));
    ASSERT_EQ(session->GroundPickupRoom(), 1u);
    const auto next = Luminumbra::Client::ItemInSight(*session, eye, front);
    if (!next)
        FAIL() << "Expected the ground item in sight";
    ASSERT_EQ(next->id, ground_id);
    ASSERT_TRUE(Tick({}, {{1, Input(1, Grab(next->id))}}));
    EXPECT_EQ(Hands(1).object, luminumbra::game::GroundItemKey(ground_id));
    EXPECT_EQ(session->GetGroundObjects().find(ground_id), nullptr);
    EXPECT_EQ(session->GroundPickupRoom(), 0u);
    EXPECT_TRUE(players.actions().ItemsFit(*session));
}

TEST_F(LiveCombatTest, RecoveringAWaitingDropLeavesRoomForAGift) {
    const auto first = Item(100.4f, 100.4f);
    const auto gift = Item(100.4f, 101.4f);
    ASSERT_NO_FATAL_FAILURE(Support::FillGroundAndQueue(*session, players, first, 1));
    const auto drop = session->WaitingDrops().front().id;
    ASSERT_TRUE(session->GiveGroundItem(SessionBodyKey(2), gift));
    ASSERT_TRUE(Tick({}, {{1, Input(1, Grab(drop))}}));
    ASSERT_EQ(session->BodyCombat().taken.size(), 2u);
    EXPECT_EQ(Hands(1).object, luminumbra::game::GroundItemKey(drop));
    EXPECT_EQ(Hands(2).object, luminumbra::game::GroundItemKey(gift));
    EXPECT_EQ(session->GetGroundObjects().find(gift), nullptr);
    EXPECT_EQ(session->WaitingDrops().size(), SessionActions::kMaxOutstanding - 2);
    EXPECT_EQ(session->GroundPickupRoom(), 0u);
    EXPECT_TRUE(players.actions().ItemsFit(*session));
}

TEST_F(LiveCombatTest, RefusedDropKeepsTheOriginalGripForRetry) {
    const auto id = Take();
    const auto hand = Hands(1);
    const auto* held = session->HeldItemOf(SessionBodyKey(1));
    ASSERT_NE(held, nullptr);
    // Occupy that ground key to force insertion to fail at the end of the step.
    ASSERT_TRUE(session->ReturnGroundObject(*held));
    const auto drop = Hand(body::HandVerb::Drop, hand.grab);
    ASSERT_TRUE(Tick({}, {{1, Input(1, drop)}}));
    EXPECT_TRUE(session->BodyCombat().custody.transfers.empty());
    ASSERT_TRUE(Wait(3));
    EXPECT_EQ(Hands(1).object, hand.object);
    EXPECT_EQ(Hands(1).grab, hand.grab);
    ASSERT_TRUE(session->TakeGroundObject(id));
    ASSERT_TRUE(Tick({}, {{1, Input(1, drop)}}));
    ASSERT_TRUE(Wait(3));
    EXPECT_FALSE(Hands(1).object.valid());
    EXPECT_TRUE(session->BodyCustody().empty());
    EXPECT_NE(session->GetGroundObjects().find(id), nullptr);
}

TEST_F(LiveCombatTest, AnItemOutOfReachStaysWhereItIs) {
    const auto id = Item(100.0f, 96.0f);
    ASSERT_TRUE(Tick({}, {{1, Input(1, Grab(id))}}));
    ASSERT_TRUE(Wait(5));
    EXPECT_FALSE(Hands(1).object.valid());
    EXPECT_NE(session->GetGroundObjects().find(id), nullptr);
}

TEST_F(LiveCombatTest, AChargedThrowLandsAwayFromThePlayer) {
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 2, 1, {}}})) << "nobody stands in the way";
    const auto id = Take();
    ASSERT_TRUE(Tick({}, {{1, Input(1, Verb(body::verbs::kThrow))}}));
    ASSERT_TRUE(Wait(12));
    const auto charge = Hands(1).charge;
    ASSERT_NE(charge, 0u);
    auto future = FutureGrab(1, id);
    ASSERT_EQ(future.edges.size(), 1U);
    ++future.edges.front().sequence; // the release comes first
    ASSERT_NO_FATAL_FAILURE(QueueGrab(future));
    ASSERT_TRUE(Tick({}, {{1, Input(1, Hand(body::HandVerb::Release, charge))}}));
    ASSERT_NO_FATAL_FAILURE(CheckFuture(future, false));
    ASSERT_NO_FATAL_FAILURE(CheckPublication(1));
    ASSERT_TRUE(Wait(3));
    EXPECT_FALSE(Hands(1).object.valid());
    ASSERT_TRUE(session->Thrown()->Flies(id)) << "it is on its way, not there at once";
    EXPECT_EQ(session->GetGroundObjects().find(id), nullptr);
    for (int i = 0; i < 300 && session->Thrown()->Flies(id); ++i)
        ASSERT_TRUE(Tick());
    ASSERT_EQ(session->Thrown()->landed().size(), 1u);
    const auto* thrown = session->GetGroundObjects().find(id);
    ASSERT_NE(thrown, nullptr);
    EXPECT_GT(thrown->z_mm, State(1).position_mm[2] + 1000);
}

TEST_F(LiveCombatTest, AThrowThatTheFullAirRefusesIsReportedAsADrop) {
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 2, 1, {}}}));
    const auto id = Take();
    ASSERT_TRUE(Tick({}, {{1, Input(1, Verb(body::verbs::kThrow))}}));
    ASSERT_TRUE(Wait(12));
    const auto charge = Hands(1).charge;
    ASSERT_NE(charge, 0u);
    // Straight up from high above, so that they are all still in the air.
    auto& flights = *session->Thrown();
    GroundObject other;
    other.type = 7;
    other.x_mm = 100000;
    other.y_mm = static_cast<std::int32_t>(State(1).position_mm[1]) + 20000;
    other.z_mm = 100000;
    for (other.id = 100000; flights.items().size() < ThrownItems::kMaxItems; ++other.id)
        ASSERT_TRUE(flights.Launch(1, other, {0, 5000, 0}));

    auto future = FutureGrab(1, id);
    ASSERT_EQ(future.edges.size(), 1U);
    ++future.edges.front().sequence; // the release comes first
    ASSERT_NO_FATAL_FAILURE(QueueGrab(future));
    ASSERT_TRUE(Tick({}, {{1, Input(1, Hand(body::HandVerb::Release, charge))}}));
    ASSERT_NO_FATAL_FAILURE(CheckFuture(future, true));
    ASSERT_NO_FATAL_FAILURE(CheckPublication(1));
    ASSERT_TRUE(Wait(3));
    EXPECT_FALSE(Hands(1).object.valid());
    EXPECT_FALSE(flights.Flies(id));
    EXPECT_NE(session->GetGroundObjects().find(id), nullptr) << "it fell at the hand";
    int drops = 0;
    for (const auto& deed : session->CombatLog())
        for (const auto& transfer : deed.report.custody.transfers) {
            EXPECT_FALSE(transfer.thrown);
            drops += transfer.object == luminumbra::game::GroundItemKey(id) ? 1 : 0;
        }
    EXPECT_EQ(drops, 1);
}

TEST_F(LiveCombatTest, AbsentAndSpentFutureGrabsPreserveMovementAndJoin) {
    const auto id = Take();
    const auto tick = session->GetSimulationTickCount() + 1;
    auto absent = FutureGrab(1, id + 1000);
    const auto bytes = EncodeSessionIntents({&absent, 1});
    ASSERT_EQ(AdmitSessionInput(*session, absent.key, tick, bytes).accepted, 1U);
    ASSERT_NO_FATAL_FAILURE(CheckFuture(absent, false));
    EXPECT_EQ(AdmitSessionInput(*session, absent.key, tick, bytes).repeated, 1U);
    auto conflict = absent;
    ++conflict.pace;
    auto& owner = session->BodyRoster().Find(absent.key)->ledger;
    EXPECT_EQ(owner.Admit(conflict).status, body::AdmitStatus::ConflictingDuplicate);
    const auto future = FutureGrab(2, id);
    ASSERT_NO_FATAL_FAILURE(QueueGrab(future));
    ASSERT_NO_FATAL_FAILURE(CheckJoin());
    ASSERT_TRUE(session->SpendHeldItem(SessionBodyKey(1), {}));
    ASSERT_TRUE(Tick());
    ASSERT_EQ(session->BodyCombat().spent.size(), 1U);
    ASSERT_NO_FATAL_FAILURE(CheckPublication(2));
    ASSERT_NO_FATAL_FAILURE(CheckFuture(future, false));
    auto& peer = session->BodyRoster().Find(future.key)->ledger;
    EXPECT_EQ(peer.Admit(future).status, body::AdmitStatus::Duplicate);
    ASSERT_NO_FATAL_FAILURE(CheckFuture(future, false));
    ASSERT_NO_FATAL_FAILURE(CheckJoin());
    ASSERT_TRUE(Wait(8));
    EXPECT_EQ(State(2).ledger.last_command_sequence, future.command_sequence);
    EXPECT_EQ(State(2).ledger.carry.axes, future.axes);
    EXPECT_FALSE(Hands(2).object.valid());
}

TEST_F(LiveCombatTest, DelayedGrabReleaseInAFrameWithANewerCommand) {
    const auto id = Item(100.4f, 100.4f);
    ASSERT_TRUE(Tick({}, {{1, Input(1, Grab(id))}}));
    auto up = Verb(body::verbs::kGrab);
    up.direction = body::EdgeDirection::Up;
    std::vector<body::BodyIntentV1> commands;
    ASSERT_TRUE(DecodeSessionIntents(Input(1, up), commands));
    ASSERT_EQ(commands.size(), 1U);
    ASSERT_TRUE(Tick());
    auto newer = commands.front();
    ++newer.tick;
    ++newer.command_sequence;
    auto drop = Hand(body::HandVerb::Drop, Hands(1).grab);
    drop.sequence = commands.front().edges.front().sequence + 1;
    newer.edges = {drop};
    commands.push_back(newer);
    const auto frame = EncodeSessionIntents(commands);
    std::vector<body::BodyIntentV1> decoded;
    ASSERT_TRUE(DecodeSessionIntents(frame, decoded));
    ASSERT_EQ(decoded, commands);
    ASSERT_TRUE(Tick({}, {{1, frame}}));
    ASSERT_EQ(session->BodyCombat().custody.transfers.size(), 1U);
    EXPECT_EQ(session->BodyCombat().custody.transfers.front().sequence,
              commands.front().edges.front().sequence);
    EXPECT_EQ(State(1).ledger.last_command_sequence, newer.command_sequence);
    EXPECT_EQ(State(1).ledger.receipt_cursor, drop.sequence);
    EXPECT_FALSE(Hands(1).object.valid());
    EXPECT_NE(session->GetGroundObjects().find(id), nullptr);
    ASSERT_NO_FATAL_FAILURE(CheckJoin());
}

TEST_F(LiveCombatTest, FullGroundDropChecksReferencesAfterPlacement) {
    const auto id = Take();
    // Fill the real store, including the space reserved for pending ground events.
    // Even with a longer id the origin takes fewer bytes than the drop near
    // the player. Each tick drains the previous batch of notifications.
    for (int batch = 0; batch < 64; ++batch) {
        const auto before = session->GetGroundObjects().size();
        while (session->SpawnGroundObject(7, 0, 0, 0, 0, 0)) {}
        if (session->GetGroundObjects().size() == before)
            break;
        ASSERT_TRUE(Tick());
    }
    ASSERT_GT(session->GetGroundObjects().size(), 1000U);
    ASSERT_EQ(session->SpawnGroundObject(7, 0, 0, 0, 0, 0), 0U);
    ASSERT_NO_FATAL_FAILURE(CheckJoin());
    const auto future = FutureGrab(2, id);
    ASSERT_NO_FATAL_FAILURE(QueueGrab(future));
    const auto sequence = State(1).ledger.receipt_cursor + 1;
    ASSERT_TRUE(Tick({}, {{1, Input(1, Hand(body::HandVerb::Drop, Hands(1).grab))}}));
    ASSERT_EQ(session->LastBodyStep().status, body::StepStatus::Published);
    ASSERT_TRUE(body::HasTerminalResult(State(1).ledger, sequence));
    ASSERT_EQ(session->GetGroundObjects().find(id), nullptr);
    const bool retained = std::ranges::any_of(session->BodyCustody(), [&](const auto& held) {
        return held.object.key == luminumbra::game::GroundItemKey(id);
    });
    EXPECT_EQ(Hands(1).object.valid(), retained);
    if (!retained) {
        const auto& transfers = session->BodyCombat().custody.transfers;
        ASSERT_EQ(transfers.size(), 1U);
        EXPECT_EQ(transfers.front().object, luminumbra::game::GroundItemKey(id));
    }
    ASSERT_NO_FATAL_FAILURE(CheckFuture(future, retained));
    ASSERT_NO_FATAL_FAILURE(CheckPublication(2));
    ASSERT_NO_FATAL_FAILURE(CheckJoin());
}

TEST_F(LiveCombatTest, APlayerThatLeavesDropsWhatItHeld) {
    const auto id = Take();
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 1, 1, {}}}));
    EXPECT_TRUE(session->BodyCustody().empty());
    EXPECT_NE(session->GetGroundObjects().find(id), nullptr);
}

TEST_F(LiveCombatTest, ASpentItemIsGoneFromTheHandAndTheWorld) {
    const auto id = Take();
    std::vector<GroundObject> spent;
    const auto keep = [&](const GroundObject& item) {
        spent.push_back(item);
    };
    EXPECT_FALSE(session->SpendHeldItem(SessionBodyKey(2), keep)) << "an empty hand";
    ASSERT_TRUE(session->SpendHeldItem(SessionBodyKey(1), keep));
    EXPECT_FALSE(session->SpendHeldItem(SessionBodyKey(1), keep)) << "it can only go once";
    EXPECT_TRUE(spent.empty()) << "nothing happens before the body steps";
    ASSERT_TRUE(Tick());

    ASSERT_EQ(spent.size(), 1u);
    EXPECT_EQ(spent[0].id, id);
    EXPECT_EQ(spent[0].type, 7u);
    EXPECT_FALSE(Hands(1).object.valid());
    EXPECT_TRUE(session->BodyCustody().empty());
    EXPECT_EQ(session->GetGroundObjects().find(id), nullptr);
    ASSERT_FALSE(session->CombatLog().empty());
    const auto& logged = session->CombatLog().back().report;
    ASSERT_EQ(logged.spent.size(), 1u);
    EXPECT_EQ(logged.spent[0].owner, SessionBodyKey(1));
    ASSERT_TRUE(logged.spent[0].item);
    EXPECT_EQ(Luminumbra::TestSupport::Value(logged.spent[0].item).id, id);
    EXPECT_TRUE(logged.custody.transfers.empty()) << "it was not dropped";

    // The hand is free again, and no request is left over for the next item.
    const auto next = Take();
    ASSERT_TRUE(Wait(5));
    EXPECT_EQ(Hands(1).object, luminumbra::game::GroundItemKey(next));
    EXPECT_EQ(spent.size(), 1u);
}

TEST_F(LiveCombatTest, AGiftGoesIntoAFreeHandAndOtherwiseStaysOnTheGround) {
    const auto far = Item(108.0f, 108.0f);
    EXPECT_FALSE(session->GiveGroundItem(SessionBodyKey(1), far + 1)) << "nothing lies there";
    ASSERT_TRUE(session->GiveGroundItem(SessionBodyKey(1), far));
    EXPECT_FALSE(session->GiveGroundItem(SessionBodyKey(1), far)) << "one hand, one gift";
    EXPECT_EQ(session->HeldItemOf(SessionBodyKey(1)), nullptr);
    ASSERT_TRUE(Tick());
    EXPECT_EQ(Hands(1).object, luminumbra::game::GroundItemKey(far));
    EXPECT_EQ(session->GetGroundObjects().find(far), nullptr);
    ASSERT_NE(session->HeldItemOf(SessionBodyKey(1)), nullptr);
    EXPECT_EQ(session->HeldItemOf(SessionBodyKey(1))->id, far);
    ASSERT_TRUE(Wait(5));
    EXPECT_TRUE(Hands(1).object.valid()) << "it stays there";

    const auto second = Item(100.4f, 100.4f);
    EXPECT_FALSE(session->GiveGroundItem(SessionBodyKey(1), second)) << "the hand is full";
    // Player 2 reaches for the same thing in the tick that would give it away.
    ASSERT_TRUE(session->GiveGroundItem(SessionBodyKey(2), second));
    ASSERT_TRUE(Tick({}, {{2, Input(2, Grab(second))}}));
    ASSERT_TRUE(Wait(2));
    EXPECT_EQ(Hands(2).object, luminumbra::game::GroundItemKey(second));
    EXPECT_EQ(session->BodyCustody().size(), 2u);

    ASSERT_TRUE(Tick({}, {{1, Input(1, Hand(body::HandVerb::Drop, Hands(1).grab))}}));
    ASSERT_TRUE(Wait(2));
    EXPECT_FALSE(Hands(1).object.valid());
    EXPECT_NE(session->GetGroundObjects().find(far), nullptr) << "it can be let go as usual";
}

// A player who is given something at the start has pressed nothing yet.
TEST_F(LiveCombatTest, TheVeryFirstPressCanLetGoOfAGift) {
    const auto id = Item(100.4f, 100.4f);
    ASSERT_TRUE(session->GiveGroundItem(SessionBodyKey(1), id));
    ASSERT_TRUE(Tick());
    ASSERT_EQ(Hands(1).object, luminumbra::game::GroundItemKey(id));
    const auto drop = Input(1, Hand(body::HandVerb::Drop, Hands(1).grab));
    ASSERT_FALSE(drop.empty()) << "the first press is refused before it is sent";
    ASSERT_TRUE(Tick({}, {{1, drop}}));
    ASSERT_TRUE(Wait(2));
    EXPECT_FALSE(Hands(1).object.valid());
    EXPECT_NE(session->GetGroundObjects().find(id), nullptr);

    // The same press, sent again, must not let go of the next gift.
    ASSERT_TRUE(session->GiveGroundItem(SessionBodyKey(1), id));
    ASSERT_TRUE(Tick());
    ASSERT_TRUE(Hands(1).object.valid());
    (void)Tick({}, {{1, drop}});
    ASSERT_TRUE(Wait(3));
    EXPECT_EQ(Hands(1).object, luminumbra::game::GroundItemKey(id));
    // A new press may.
    ASSERT_TRUE(Tick({}, {{1, Input(1, Hand(body::HandVerb::Drop, Hands(1).grab))}}));
    ASSERT_TRUE(Wait(2));
    EXPECT_FALSE(Hands(1).object.valid());
}

// Losing the connection starts the press numbers again. The item in the hand must follow.
TEST_F(LiveCombatTest, TheFirstPressAfterAReconnectCanLetGo) {
    const auto id = Take();
    ASSERT_TRUE(Tick({}, {{1, Input(1, Hand(body::HandVerb::Drop, Hands(1).grab))}}));
    ASSERT_TRUE(Wait(3));
    ASSERT_FALSE(Hands(1).object.valid());
    ASSERT_TRUE(Tick({}, {{1, Input(1, Grab(id))}}));
    ASSERT_TRUE(Wait(3));
    ASSERT_TRUE(Hands(1).object.valid());
    ASSERT_GT(Hands(1).grab, body::kHeldBeforeFirstPress);
    const auto old = Input(1, Hand(body::HandVerb::Drop, Hands(1).grab));
    ASSERT_FALSE(old.empty());
    const auto held = Hands(1).object;
    ASSERT_TRUE(Tick({{SessionEventKind::Suspend, 1, 1, {}}}));
    ASSERT_TRUE(Wait(3));
    ASSERT_TRUE(Tick({{SessionEventKind::Resume, 1, 2, {}}}));
    ASSERT_EQ(Hands(1).object, held);
    (void)Tick({}, {{1, old}});
    ASSERT_TRUE(Wait(3));
    EXPECT_EQ(Hands(1).object, held);
    const auto drop = Input(1, Hand(body::HandVerb::Drop, Hands(1).grab));
    ASSERT_FALSE(drop.empty());
    ASSERT_TRUE(Tick({}, {{1, drop}}));
    ASSERT_TRUE(Wait(3));
    EXPECT_FALSE(Hands(1).object.valid());
}

TEST_F(LiveCombatTest, OnlyTheFirstPressMayNameWhatWasHeldBeforeIt) {
    const auto encodes = [&](body::BodyEdge edge, std::uint32_t sequence, std::uint32_t named) {
        const auto poll = SessionWalkInput(State(1), 0.0f, 0.0f);
        body::BodyIntentV1 command;
        EXPECT_EQ(luminumbra::ai::SealLocalInput(Profile(), State(1), poll, command),
                  luminumbra::ai::WishStatus::Ready);
        edge.sequence = sequence;
        edge.addressed = named;
        command.edges = {edge};
        Bytes bytes;
        return body::EncodeIntent(command, bytes).ok();
    };
    const auto drop = Hand(body::HandVerb::Drop, 1);
    EXPECT_TRUE(encodes(drop, 1, 1));
    EXPECT_TRUE(encodes(drop, 2, 1));
    EXPECT_FALSE(encodes(drop, 1, 0));
    EXPECT_FALSE(encodes(drop, 1, 2));
    EXPECT_FALSE(encodes(drop, 2, 2));
    EXPECT_FALSE(encodes(drop, 2, 3));
}

TEST_F(LiveCombatTest, OnlyTheBodyThatAskedSpendsItsItem) {
    const auto first = Take();
    const auto second = Item(100.4f, 101.4f);
    ASSERT_TRUE(Tick({}, {{2, Input(2, Grab(second))}}));
    ASSERT_TRUE(Wait(3));
    ASSERT_EQ(session->BodyCustody().size(), 2u);
    ASSERT_TRUE(session->SpendHeldItem(SessionBodyKey(2), {}));
    ASSERT_TRUE(Tick());
    EXPECT_FALSE(Hands(2).object.valid());
    EXPECT_EQ(Hands(1).object, luminumbra::game::GroundItemKey(first));
    ASSERT_EQ(session->BodyCustody().size(), 1u);
    EXPECT_EQ(session->BodyCustody().front().object.parent, SessionBodyKey(1));
}

TEST_F(LiveCombatTest, AnItemThatIsSpentIsNotDroppedInTheSameTick) {
    const auto id = Take();
    int spent = 0;
    ASSERT_TRUE(session->SpendHeldItem(SessionBodyKey(1), [&](const GroundObject&) { ++spent; }));
    ASSERT_TRUE(Tick({}, {{1, Input(1, Hand(body::HandVerb::Drop, Hands(1).grab))}}));
    ASSERT_TRUE(Wait(3));
    EXPECT_EQ(spent, 1);
    EXPECT_EQ(session->GetGroundObjects().find(id), nullptr);
    EXPECT_TRUE(session->BodyCustody().empty());
}

TEST_F(LiveCombatTest, ASwingHitsAndPushesTheOtherPlayerOnly) {
    const auto self = State(1).position_mm;
    const auto other = State(2).position_mm;
    ASSERT_TRUE(Tick({}, {{1, Input(1, Verb(body::verbs::kMelee, 1))}}));
    EXPECT_NE(Melee(1).phase, body::MeleePhase::Ready);
    const auto hit = Hit();
    if (!hit)
        FAIL() << "nobody was hit";
    EXPECT_EQ(hit->id.target, SessionBodyKey(2));
    EXPECT_EQ(hit->defense, body::Defense::Open);
    EXPECT_GT(hit->impulse_mm_s[2], 0);
    ASSERT_FALSE(session->CombatLog().empty());
    EXPECT_FALSE(session->CombatLog().back().report.impacts.empty());
    ASSERT_TRUE(Wait(10));
    EXPECT_GT(State(2).position_mm[2], other[2]);
    EXPECT_LE(std::abs(State(1).position_mm[2] - self[2]), 20);
}

// A creature is much lower than a player, and the swing must still come down to it.
TEST_F(LiveCombatTest, ASwingHitsACreatureOnTheSameGroundOnce) {
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 2, 1, {}}}));
    const auto deer = Deer(100.0f, 101.0f);
    auto& registry = session->GetRegistry();

    std::vector<body::BodyImpact> hits;
    ASSERT_TRUE(Tick({}, {{1, Input(1, Verb(body::verbs::kMelee, 1))}}));
    for (int i = 0; i < 40; ++i) {
        ASSERT_TRUE(Tick());
        const auto& now = session->BodyCombat().impacts;
        hits.insert(hits.end(), now.begin(), now.end());
    }
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_EQ(hits[0].id.target.kind, body::BodyKind::Creature);
    std::size_t logged = 0;
    for (const auto& deed : session->CombatLog())
        logged += deed.report.impacts.size();
    EXPECT_EQ(logged, 1u) << "it is seen and heard once";
    // The one hit took health, and the animal runs from the player.
    ASSERT_TRUE(registry.valid(deer));
    EXPECT_FALSE(registry.get<Comp::CreatureComponent>(deer).eaten);
    const auto* wound = registry.try_get<Comp::CreatureWoundComponent>(deer);
    ASSERT_NE(wound, nullptr);
    EXPECT_EQ(wound->health,
              luminumbra::ai::kFullCreatureHealth -
                  luminumbra::ai::CreatureHealthLoss(hits[0].damage, 100, 1.0f));
    EXPECT_NEAR(wound->from_z, 100.0f, 0.5f);
}

TEST_F(LiveCombatTest, SwingsKillAnAnimalAndItsCarcassTakesNoMoreHits) {
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 2, 1, {}}}));
    const auto deer = Deer(100.0f, 101.0f);
    auto& registry = session->GetRegistry();
    std::size_t hits = 0;
    int swings = 0;
    for (; swings < 12 && !registry.get<Comp::CreatureComponent>(deer).eaten; ++swings) {
        ASSERT_TRUE(Tick({}, {{1, Input(1, Verb(body::verbs::kMelee, 1))}}));
        for (int i = 0; i < 40; ++i) {
            ASSERT_TRUE(Tick());
            hits += session->BodyCombat().impacts.size();
        }
    }
    ASSERT_TRUE(registry.get<Comp::CreatureComponent>(deer).eaten);
    EXPECT_GT(hits, 1u) << "one blow of the hand does not kill it";
    ASSERT_TRUE(Tick({}, {{1, Input(1, Verb(body::verbs::kMelee, 1))}}));
    EXPECT_FALSE(Hit());
}

TEST_F(LiveCombatTest, AThrownItemHurtsAnAnimalOnceAndItRunsFromTheThrower) {
    const auto deer = Deer(100.0f, 110.0f);
    auto& registry = session->GetRegistry();
    const auto ground = registry.get<Comp::TransformComponent>(deer).position.y;
    GroundObject item;
    item.id = Item(100.0f, 108.5f);
    const auto taken = session->TakeGroundObject(item.id);
    if (!taken)
        FAIL() << "the item is not there";
    item = *taken;
    item.y_mm = std::max<std::int64_t>(item.y_mm, std::llround(ground * 1000.0f)) + 600;
    ASSERT_TRUE(session->Thrown()->Launch(1, item, {0, 500, 12'000}));
    const auto logged = session->CombatLog().size();
    std::uint32_t after = 0;
    for (int i = 0; i < 60; ++i) {
        ASSERT_TRUE(Tick());
        const auto* wound = registry.try_get<Comp::CreatureWoundComponent>(deer);
        if (!wound)
            continue;
        if (after == 0) {
            after = wound->health;
            EXPECT_NEAR(wound->from_z, 100.0f, 0.5f) << "the place of the thrower";
        }
        EXPECT_EQ(wound->health, after) << "one throw hurts once";
    }
    EXPECT_GT(after, 0u);
    EXPECT_LT(after, 500'000u);
    ASSERT_EQ(session->CombatLog().size(), logged + 1) << "it is seen and heard once";
    EXPECT_EQ(session->CombatLog().back().report.impacts.front().id.action.key, SessionBodyKey(1));
    EXPECT_NE(session->GetGroundObjects().find(item.id), nullptr) << "it fell down beside it";
}

// Both are reached within the same 5 cm of the way.
TEST(ThrownHits, TheNearerTargetIsStruckAndNotTheLowerNumber) {
    using namespace luminumbra::game;
    const auto target = [](std::uint64_t id, std::int64_t x, std::int64_t z) {
        return CombatTarget{id, {x, 0, z}, 1'800, 350, 70'000};
    };
    const std::array near_last{target(1, 230, -360), target(2, 210, 360)};
    const auto struck = FirstStruck(near_last, {0, 900, 0}, {400, 900, 0}, 60);
    if (!struck)
        FAIL() << "Expected to strike the nearer target";
    EXPECT_EQ(struck->target.id, 2u);
    const std::array tie{target(8, 210, 360), target(5, 210, -360)};
    const auto first = FirstStruck(tie, {0, 900, 0}, {400, 900, 0}, 60);
    if (!first)
        FAIL() << "Expected a strike in a tie";
    EXPECT_EQ(first->target.id, 5u) << "an exact tie goes by the number";
}

TEST_F(LiveCombatTest, AnAnimalRunsFromTheContactWhenTheThrowerLeft) {
    const auto deer = Deer(100.0f, 110.0f);
    auto& registry = session->GetRegistry();
    const auto ground = registry.get<Comp::TransformComponent>(deer).position.y;
    const auto taken = session->TakeGroundObject(Item(100.0f, 108.5f));
    if (!taken)
        FAIL() << "the item is not there";
    auto item = *taken;
    item.y_mm = std::max<std::int64_t>(item.y_mm, std::llround(ground * 1000.0f)) + 600;
    ASSERT_TRUE(session->Thrown()->Launch(1, item, {0, 500, 12'000}));
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 1, 1, {}}}));
    const Comp::CreatureWoundComponent* wound = nullptr;
    for (int i = 0; i < 30 && !wound; ++i) {
        ASSERT_TRUE(Tick());
        wound = registry.try_get<Comp::CreatureWoundComponent>(deer);
    }
    ASSERT_NE(wound, nullptr);
    EXPECT_GT(wound->from_z, 109.0f);
    EXPECT_LT(wound->from_z, 110.0f);
}

TEST_F(LiveCombatTest, ASwingInTheEmptyAirHitsNobody) {
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 2, 1, {}}}));
    ASSERT_TRUE(Tick({}, {{1, Input(1, Verb(body::verbs::kMelee, 1))}}));
    EXPECT_FALSE(Hit());
    EXPECT_EQ(Melee(1).phase, body::MeleePhase::Ready);
}

TEST_F(LiveCombatTest, AnEarlyGuardBlocks) {
    // Player 2 turns round to face the blow, then raises its guard long before it lands.
    for (int i = 0; i < 90; ++i) {
        auto poll = SessionWalkInput(State(2), 0.0f, 0.0f);
        const int left = 180 * 256 - std::abs(static_cast<int>(State(2).yaw));
        poll.look_yaw = std::min(left, 6 * 256);
        body::BodyIntentV1 command;
        ASSERT_EQ(luminumbra::ai::SealLocalInput(Profile(), State(2), poll, command),
                  luminumbra::ai::WishStatus::Ready);
        ASSERT_TRUE(Tick({}, {{2, EncodeSessionIntents({&command, 1})}}));
    }
    ASSERT_TRUE(Tick({}, {{2, Input(2, Verb(body::verbs::kGuard))}}));
    for (int i = 0; i < 10; ++i)
        ASSERT_TRUE(Tick({}, {Holding(2)}));
    ASSERT_NE(Melee(2).guard, 0u);
    ASSERT_TRUE(Tick({}, {{1, Input(1, Verb(body::verbs::kMelee, 1))}, Holding(2)}));
    const auto hit = Hit(2);
    if (!hit)
        FAIL() << "nobody was hit";
    EXPECT_EQ(hit->defense, body::Defense::Block);
}

TEST_F(LiveCombatTest, ProneSwingUsesTuckedHandHeightAndClearsLowObstacle) {
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 2, 1, {}}}));
    (void)Take();
    body::BodyEdge lower;
    lower.verb_namespace = body::verbs::kCore;
    lower.verb = body::verbs::kStanceStep;
    for (unsigned posture = 1; posture <= 2; ++posture) {
        ASSERT_TRUE(Tick({}, {{1, Input(1, lower)}}));
        ASSERT_TRUE(Wait(35));
        ASSERT_EQ(State(1).posture, posture);
    }
    const auto feet = State(1).position_mm;
    const float fx = static_cast<float>(feet[0]) / 1000.0f;
    const float fy = static_cast<float>(feet[1]) / 1000.0f;
    const float fz = static_cast<float>(feet[2]) / 1000.0f;

    // A low obstacle at [0, 180] mm sits below the tucked 240 mm carried bottom
    // but would collide with an untucked prone swing at 100 +/- 60 mm.
    body::SolidDescriptor low;
    low.key = {42, 1, 0};
    low.center = {fx, fy + 0.09f, fz + 0.65f};
    low.half_extents = {0.5f, 0.09f, 0.05f};
    ASSERT_TRUE(session->GetPhysicsSystem()->register_collision_solid(low));
    ASSERT_TRUE(Tick({}, {{1, Input(1, Verb(body::verbs::kMelee, 1))}}));
    EXPECT_FALSE(Hit()) << "tucked prone swing must clear low obstacle below 240 mm";
    EXPECT_EQ(Melee(1).phase, body::MeleePhase::Ready);

    // Raising the obstacle to the tucked carry height [250, 350] mm intercepts the swing.
    session->GetPhysicsSystem()->remove_collision_solid(low.key);
    body::SolidDescriptor tucked;
    tucked.key = {42, 2, 0};
    tucked.center = {fx, fy + 0.30f, fz + 0.65f};
    tucked.half_extents = {0.5f, 0.05f, 0.05f};
    ASSERT_TRUE(session->GetPhysicsSystem()->register_collision_solid(tucked));
    ASSERT_TRUE(Tick({}, {{1, Input(1, Verb(body::verbs::kMelee, 1))}}));
    const auto hit = Hit();
    if (!hit)
        FAIL() << "Expected contact with the world";
    EXPECT_EQ(hit->contact.layer, body::ContactLayer::World);
}

TEST_F(LiveCombatTest, ProneGuardUsesTuckedHandHeightAboveGround) {
    // Player 2 turns round to face player 1, lies prone, and raises its guard.
    for (int i = 0; i < 90; ++i) {
        auto poll = SessionWalkInput(State(2), 0.0f, 0.0f);
        const int left = 180 * 256 - std::abs(static_cast<int>(State(2).yaw));
        poll.look_yaw = std::min(left, 6 * 256);
        body::BodyIntentV1 command;
        ASSERT_EQ(luminumbra::ai::SealLocalInput(Profile(), State(2), poll, command),
                  luminumbra::ai::WishStatus::Ready);
        ASSERT_TRUE(Tick({}, {{2, EncodeSessionIntents({&command, 1})}}));
    }
    body::BodyEdge lower;
    lower.verb_namespace = body::verbs::kCore;
    lower.verb = body::verbs::kStanceStep;
    ASSERT_TRUE(Tick({}, {{1, Input(1, lower)}, {2, Input(2, lower)}}));
    ASSERT_TRUE(Wait(35));
    ASSERT_EQ(State(1).posture, 1u);
    ASSERT_EQ(State(2).posture, 1u);
    ASSERT_TRUE(Tick({}, {{2, Input(2, lower)}}));
    ASSERT_TRUE(Wait(35));
    ASSERT_EQ(State(2).posture, 2u);

    ASSERT_TRUE(Tick({}, {{2, Input(2, Verb(body::verbs::kGuard))}}));
    for (int i = 0; i < 10; ++i)
        ASSERT_TRUE(Tick({}, {Holding(2)}));
    ASSERT_NE(Melee(2).guard, 0u);
    // Crouched swing sweeps at ~700 mm: hits the tucked prone guard [240, 840] mm,
    // whereas an untucked underground guard [-250, 350] mm misses completely.
    ASSERT_TRUE(Tick({}, {{1, Input(1, Verb(body::verbs::kMelee, 1))}, Holding(2)}));
    const auto hit = Hit(2);
    if (!hit)
        FAIL() << "Expected a blocked hit";
    EXPECT_EQ(hit->defense, body::Defense::Block);
}

TEST_F(LiveCombatTest, AJoiningWorldContinuesWithTheSameHands) {
    const auto id = Take();
    ASSERT_TRUE(Tick({}, {{2, Input(2, Verb(body::verbs::kMelee, 1))}}));
    RuntimeCheckpointReport report;
    std::string checkpoint;
    const auto captured = RuntimeCheckpoint::Capture(*session, report);
    ASSERT_TRUE(captured) << report.error;
    ASSERT_TRUE(captured->Encode(checkpoint, report)) << report.error;

    SessionPlayers joined;
    auto copy =
        RuntimeCheckpoint::Restore(checkpoint,
                                   Support::SessionBodyWorld(root.root_string(), jobs, joined),
                                   root.path(),
                                   report);
    ASSERT_TRUE(copy) << report.error;
    std::string error;
    ASSERT_TRUE(joined.BindRestored(copy->session(), error)) << error;
    ASSERT_EQ(copy->session().BodyCustody(), session->BodyCustody());
    ASSERT_EQ(joined.Hash(copy->session()), players.Hash(*session));
    const auto both = [&](std::vector<SessionInput> inputs) {
        const auto record = Next({}, std::move(inputs));
        ASSERT_TRUE(Support::AdvanceSession(*session, avatars, players, record));
        ASSERT_TRUE(Support::AdvanceSession(copy->session(), copy->avatars(), joined, record));
        ASSERT_EQ(joined.Hash(copy->session()), players.Hash(*session)) << record.tick;
    };
    for (int i = 0; i < 30; ++i)
        ASSERT_NO_FATAL_FAILURE(both({}));
    const auto drop = Input(1, Hand(body::HandVerb::Drop, Hands(1).grab));
    ASSERT_NO_FATAL_FAILURE(both({{1, drop}}));
    for (int i = 0; i < 3; ++i)
        ASSERT_NO_FATAL_FAILURE(both({}));
    EXPECT_NE(session->GetGroundObjects().find(id), nullptr);
    EXPECT_NE(copy->session().GetGroundObjects().find(id), nullptr);
}

TEST_F(LiveCombatTest, AJoiningWorldSeesAThrowComeDownAtTheSamePlace) {
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 2, 1, {}}}));
    const auto id = Take();
    ASSERT_TRUE(Tick({}, {{1, Input(1, Verb(body::verbs::kThrow))}}));
    ASSERT_TRUE(Wait(12));
    ASSERT_TRUE(Tick({}, {{1, Input(1, Hand(body::HandVerb::Release, Hands(1).charge))}}));
    ASSERT_TRUE(Wait(3));
    ASSERT_TRUE(session->Thrown()->Flies(id));

    RuntimeCheckpointReport report;
    std::string checkpoint;
    const auto captured = RuntimeCheckpoint::Capture(*session, report);
    ASSERT_TRUE(captured) << report.error;
    ASSERT_TRUE(captured->Encode(checkpoint, report)) << report.error;
    SessionPlayers joined;
    auto copy =
        RuntimeCheckpoint::Restore(checkpoint,
                                   Support::SessionBodyWorld(root.root_string(), jobs, joined),
                                   root.path(),
                                   report);
    ASSERT_TRUE(copy) << report.error;
    std::string error;
    ASSERT_TRUE(joined.BindRestored(copy->session(), error)) << error;
    ASSERT_TRUE(copy->session().Thrown()->Flies(id));
    for (int i = 0; i < 300 && session->Thrown()->Flies(id); ++i) {
        const auto record = Next({}, {});
        ASSERT_TRUE(Support::AdvanceSession(*session, avatars, players, record));
        ASSERT_TRUE(Support::AdvanceSession(copy->session(), copy->avatars(), joined, record));
        ASSERT_EQ(joined.Hash(copy->session()), players.Hash(*session)) << record.tick;
    }
    const auto* here = session->GetGroundObjects().find(id);
    const auto* there = copy->session().GetGroundObjects().find(id);
    ASSERT_NE(here, nullptr);
    ASSERT_NE(there, nullptr);
    EXPECT_EQ(*here, *there);
}

class LogCapture final : public spdlog::sinks::base_sink<std::mutex> {
public:
    std::vector<std::string> Snapshot() {
        const std::lock_guard lock(mutex_);
        return messages;
    }

private:
    std::vector<std::string> messages;

    void sink_it_(const spdlog::details::log_msg& message) override {
        messages.emplace_back(message.payload.data(), message.payload.size());
    }
    void flush_() override {}
};

// Finding 6a: Every permanent hold/isolation is logged once with its reason, does not
// spam on repeated ticks, and logs again only after the body recovers and faults anew.
TEST_F(LiveCombatTest, APermanentHoldLogsOnceWithItsReasonAndClearsOnRecovery) {
    Log::Init();
    auto capture = std::make_shared<LogCapture>();
    Log::GetDispatcherSink()->Attach(capture);
    struct DetachGuard {
        std::shared_ptr<LogCapture> sink;
        ~DetachGuard() {
            Log::GetDispatcherSink()->Detach(sink);
        }
    } detach{capture};

    auto* p1 = session->BodyRoster().Find(SessionBodyKey(1));
    ASSERT_NE(p1, nullptr);
    const auto saved_shapes = p1->shapes;
    const auto break_shape = [&] {
        // Capsule with box half extents set fails ValidSweepBox/CastShapes with BadShape.
        p1->shapes.shapes[0].half_mm = {100, 100, 100};
        p1->shapes.shapes[0].orientation = {0, 0, 0, body::kRigUnit};
    };

    const auto logs_before = session->BodyTrace().isolation_logs;
    break_shape();
    body::Isolation seen = body::Isolation::None;
    for (int i = 0; i < 5; ++i) {
        ASSERT_TRUE(Tick());
        const auto& step = session->LastBodyStep();
        ASSERT_EQ(step.status, body::StepStatus::Published);
        const auto it =
            std::ranges::find(step.outcomes, SessionBodyKey(1), &body::BodyOutcome::key);
        ASSERT_NE(it, step.outcomes.end());
        EXPECT_TRUE(it->isolation == body::Isolation::Held ||
                    it->isolation == body::Isolation::Unproven);
        EXPECT_EQ(it->fault, body::SweepFault::BadShape);
        EXPECT_EQ(it->cause, body::RefusalReason::Sweep);
        EXPECT_EQ(it->held_ticks, static_cast<std::uint32_t>(i + 1));
        seen = it->isolation;
    }
    EXPECT_EQ(session->BodyTrace().isolation_logs, logs_before + 1u)
        << "a permanent hold must log once, not zero times and not every tick";
    EXPECT_GE(session->BodyTrace().max_held_ticks, 5u);
    const auto messages = capture->Snapshot();
    const bool found_reason = std::ranges::any_of(messages, [&](const std::string& line) {
        return line.find("bad_shape") != std::string::npos &&
               line.find(body::IsolationName(seen)) != std::string::npos;
    });
    EXPECT_TRUE(found_reason)
        << "logged isolation warning must name the isolation and fault reason";

    // Recovering clears the logged-isolation state so a future fault logs once again.
    p1->shapes = saved_shapes;
    ASSERT_TRUE(Tick());
    EXPECT_EQ(p1->held_ticks, 0u);
    EXPECT_EQ(session->BodyTrace().isolation_logs, logs_before + 1u);

    break_shape();
    ASSERT_TRUE(Tick());
    ASSERT_TRUE(Tick());
    EXPECT_EQ(session->BodyTrace().isolation_logs, logs_before + 2u);
}

TEST_F(LiveCombatTest, DepartingWhileHeldClearsSuppressionBeforeTheKeyReturns) {
    const auto key = SessionBodyKey(1);
    const auto before = session->BodyTrace().isolation_logs;
    const auto fail = [&] {
        auto* entry = session->BodyRoster().Find(key);
        ASSERT_NE(entry, nullptr);
        const auto shapes = entry->shapes;
        entry->shapes.shapes[0].half_mm = {100, 100, 100};
        entry->shapes.shapes[0].orientation = {0, 0, 0, body::kRigUnit};
        ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
        EXPECT_EQ(entry->held_ticks, 1U);
        entry->shapes = shapes;
    };
    ASSERT_NO_FATAL_FAILURE(fail());
    ASSERT_EQ(session->BodyTrace().isolation_logs, before + 1);
    body::BodyOwnerChange change;
    change.removed = {key};
    change.added.push_back({key, Support::StandingEye(*session, 100.0f, 100.0f), 2});
    change.order = {key, SessionBodyKey(2)};
    std::string error;
    std::map<std::uint64_t, Luminumbra::world::GroundObject> released;
    ASSERT_TRUE(session->ChangeBodyOwners(change, Support::SessionPolicy(), released, error))
        << error;
    ASSERT_EQ(session->BodyRoster().Find(key)->held_ticks, 0U);
    ASSERT_NO_FATAL_FAILURE(fail());
    EXPECT_EQ(session->BodyTrace().isolation_logs, before + 2);
}

TEST_F(LiveCombatTest, RefusedSessionPreservesGrabReleaseAndRejectsMissingTarget) {
    const auto item = Item(100.4f, 100.4f);
    ASSERT_TRUE(Tick({}, {{1, Input(1, Grab(item))}}));
    ASSERT_EQ(Hands(1).object, luminumbra::game::GroundItemKey(item));
    auto* owner = session->BodyRoster().Find(SessionBodyKey(1));
    auto* peer = session->BodyRoster().Find(SessionBodyKey(2));
    ASSERT_NE(owner, nullptr);
    ASSERT_NE(peer, nullptr);
    const auto& state = owner->ledger.state();
    ASSERT_NE(state.ledger.carry.active_holds, 0U);
    body::BodyIntentV1 command;
    command.key = state.key;
    command.tick = state.tick + 1;
    command.session_epoch = state.session_epoch;
    command.control_epoch = state.control_epoch;
    command.command_sequence = state.ledger.last_command_sequence + 1;
    auto up = Verb(body::verbs::kGrab);
    up.direction = body::EdgeDirection::Up;
    up.sequence = state.ledger.receipt_cursor + 1;
    auto missing = Grab(item + 1000);
    missing.sequence = up.sequence + 1;
    command.edges = {up, missing};
    ASSERT_EQ(owner->ledger.Admit(command).status, body::AdmitStatus::Accepted);

    auto broken = peer->ledger.state();
    broken.ledger.terminal_ahead = {1, 1};
    peer->ledger = body::IntentLedger(broken, Profile().verbs);
    const auto dt = session->GetSimulationClock().fixed_dt();
    ASSERT_EQ(session->TickSimulation(dt), 1U);
    ASSERT_EQ(session->LastBodyStep().status, body::StepStatus::Refused);
    EXPECT_TRUE(State(1).ledger.queue.empty());
    EXPECT_EQ(State(1).ledger.receipt_cursor, missing.sequence);
    EXPECT_EQ(Hands(1).pending_drop, up.sequence);
    EXPECT_EQ(Hands(1).object, luminumbra::game::GroundItemKey(item));
    auto fixed = peer->ledger.state();
    fixed.ledger.terminal_ahead.clear();
    peer->ledger = body::IntentLedger(fixed, Profile().verbs);
    ASSERT_EQ(session->TickSimulation(dt), 1U);
    ASSERT_EQ(session->LastBodyStep().status, body::StepStatus::Published);
    ASSERT_EQ(session->BodyCombat().custody.transfers.size(), 1U);
    EXPECT_EQ(session->BodyCombat().custody.transfers.front().sequence, up.sequence);
    EXPECT_FALSE(Hands(1).object.valid());
    ASSERT_EQ(session->TickSimulation(dt), 1U);
    EXPECT_TRUE(session->BodyCombat().custody.transfers.empty());
}

TEST_F(LiveCombatTest, WholeStepRefusalHoldsAndReleasesADueCreature) {
    const auto tick = session->GetSimulationTickCount();
    body::BodyState creature;
    creature.key = {body::BodyKind::Creature, 50, 1};
    creature.session_epoch = creature.control_epoch = 1;
    creature.tick = tick;
    creature.position_mm = State(1).position_mm;
    creature.position_mm[0] += 3000;
    creature.position_mm[1] += 1000;
    creature.velocity_mm_s[2] = 500;
    ASSERT_TRUE(session->AddBodyParticipant(
        body::BodyEntry(creature, Support::SessionPolicy()->stances.sets[0])));
    ASSERT_TRUE(session->QueueBodyImpulse(creature.key, {100, 0, 0}, tick));
    auto reload = Verb(body::verbs::kReload);
    reload.sequence = 1;
    ASSERT_FALSE(Profile().verbs.Supports(reload));
    body::BodyIntentV1 command;
    command.key = creature.key;
    command.tick = tick + 1;
    command.session_epoch = creature.session_epoch;
    command.control_epoch = creature.control_epoch;
    command.command_sequence = 1;
    command.edges = {reload};
    auto& ledger = session->BodyRoster().Find(creature.key)->ledger;
    ASSERT_TRUE(ledger.verb_support().Supports(reload));
    ASSERT_EQ(ledger.Admit(command).status, body::AdmitStatus::Accepted);
    auto* other = session->BodyRoster().Find(SessionBodyKey(2));
    ASSERT_NE(other, nullptr);
    auto broken = other->ledger.state();
    broken.ledger.terminal_ahead = {1, 1};
    other->ledger = body::IntentLedger(broken, Profile().verbs);
    ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
    const auto& refused = session->LastBodyStep();
    ASSERT_EQ(refused.status, body::StepStatus::Refused);
    const auto at = std::ranges::find(refused.outcomes, creature.key, &body::BodyOutcome::key);
    ASSERT_NE(at, refused.outcomes.end());
    ASSERT_EQ(at->disposition, body::BodyDisposition::Refused);
    const auto* entry = session->BodyRoster().Find(creature.key);
    ASSERT_NE(entry, nullptr);
    EXPECT_EQ(entry->ledger.state().tick, tick + 1);
    EXPECT_EQ(entry->ledger.state().velocity_mm_s, (std::array<std::int32_t, 3>{}));
    EXPECT_EQ(entry->held_ticks, 1U);
    EXPECT_TRUE(entry->pending.empty());
    ASSERT_EQ(ledger.state().ledger.queue.size(), 1U);
    EXPECT_EQ(ledger.state().ledger.queue.front().edge, reload);
    EXPECT_FALSE(body::HasTerminalResult(ledger.state().ledger, reload.sequence));
    auto fixed = other->ledger.state();
    fixed.ledger.terminal_ahead.clear();
    other->ledger = body::IntentLedger(fixed, Profile().verbs);
    ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
    ASSERT_EQ(session->LastBodyStep().status, body::StepStatus::Published);
    EXPECT_EQ(entry->ledger.state().tick, tick + 2);
    EXPECT_TRUE(ledger.state().ledger.queue.empty());
    ASSERT_FALSE(ledger.history().empty());
    EXPECT_EQ(ledger.history().back().status, body::EdgeStatus::Started);
    EXPECT_EQ(ledger.history().back().sequence, reload.sequence);
    EXPECT_EQ(entry->held_ticks, 0U);
    EXPECT_EQ(entry->ledger.state().position_mm[0], creature.position_mm[0]);
}

// Holding participants after a refused or missed step must clear stale
// pending impulses, zero velocity and increment held_ticks so saves stay valid.
TEST_F(LiveCombatTest, HoldUnsteppedBipedsCleansPendingImpulsesAndStaysSaveable) {
    // A refused step consumes the pending impulse on Player 1.
    const auto tick_before = session->GetSimulationTickCount();
    ASSERT_TRUE(session->QueueBodyImpulse(SessionBodyKey(1), {400, 0, 0}, tick_before));
    auto* p2 = session->BodyRoster().Find(SessionBodyKey(2));
    ASSERT_NE(p2, nullptr);
    auto bad_p2 = p2->ledger.state();
    bad_p2.ledger.terminal_ahead = {1, 1}; // unencodable begin state -> RefusalReason::Encode
    p2->ledger = body::IntentLedger(bad_p2, Profile().verbs);

    ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
    ASSERT_EQ(session->LastBodyStep().status, body::StepStatus::Refused);
    ASSERT_EQ(session->LastBodyStep().reason, body::RefusalReason::Encode);
    const auto* p1 = session->BodyRoster().Find(SessionBodyKey(1));
    ASSERT_NE(p1, nullptr);
    EXPECT_EQ(p1->ledger.state().tick, tick_before + 1);
    EXPECT_TRUE(p1->pending.empty())
        << "stale pending impulse from tick_before must be cleared when held to tick_before + 1";
    EXPECT_EQ(p1->ledger.state().velocity_mm_s, (std::array<std::int32_t, 3>{0, 0, 0}));
    EXPECT_EQ(p1->held_ticks, 1u);
    EXPECT_TRUE(body::ValidContinuationState(p1->ledger.state(), p1->shapes, p1->pending));

    // Part 2: Repair Player 2, miss a tick via view_unavailable with a pending impulse on
    // Player 1, and confirm full RuntimeCheckpoint capture + restore still succeeds.
    auto fixed_p2 = p2->ledger.state();
    fixed_p2.ledger.terminal_ahead.clear();
    p2->ledger = body::IntentLedger(fixed_p2, Profile().verbs);
    ASSERT_TRUE(Tick());
    const auto tick_clean = session->GetSimulationTickCount();
    ASSERT_TRUE(session->QueueBodyImpulse(SessionBodyKey(1), {300, 0, 0}, tick_clean));
    bool spoil = true;
    session->SetBodyTickHooks({[&](std::uint64_t) {
                                   if (!std::exchange(spoil, false))
                                       return;
                                   body::CandidateSet scene;
                                   body::WorkBudget work;
                                   (void)session->GatherBodyScene(
                                       body::PathBoxOf(State(1), p1->shapes, 500),
                                       scene,
                                       work,
                                       Vec3{static_cast<float>(State(1).position_mm[0]) * 0.001f,
                                            static_cast<float>(State(1).position_mm[1]) * 0.001f,
                                            static_cast<float>(State(1).position_mm[2]) * 0.001f});
                               },
                               {}});
    ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
    session->SetBodyTickHooks({});
    EXPECT_EQ(session->BodyTrace().view_unavailable, 1u);
    EXPECT_TRUE(p1->pending.empty());
    EXPECT_EQ(p1->held_ticks, 1u);

    RuntimeCheckpointReport report;
    std::string checkpoint;
    const auto captured = RuntimeCheckpoint::Capture(*session, report);
    ASSERT_TRUE(captured) << report.error;
    ASSERT_TRUE(captured->Encode(checkpoint, report)) << report.error;
    SessionPlayers joined;
    auto copy =
        RuntimeCheckpoint::Restore(checkpoint,
                                   Support::SessionBodyWorld(root.root_string(), jobs, joined),
                                   root.path(),
                                   report);
    ASSERT_TRUE(copy) << report.error;
}

// Finding 11: ResetBodyRoster must clear m_loggedRefusal so the same refusal on a
// subsequent world is logged instead of being silently suppressed.
TEST_F(LiveCombatTest, ResetBodyRosterClearsLoggedRefusalForNextWorld) {
    auto* p2 = session->BodyRoster().Find(SessionBodyKey(2));
    ASSERT_NE(p2, nullptr);
    auto bad = p2->ledger.state();
    bad.ledger.terminal_ahead = {1, 1};
    p2->ledger = body::IntentLedger(bad, Profile().verbs);

    ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
    ASSERT_EQ(session->LastBodyStep().status, body::StepStatus::Refused);
    EXPECT_EQ(session->BodyTrace().refused_steps, 1u);
    EXPECT_EQ(session->BodyTrace().refusal_logs, 1u);

    // Repeating the identical refusal on the same world is deduplicated.
    ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
    EXPECT_EQ(session->BodyTrace().refused_steps, 2u);
    EXPECT_EQ(session->BodyTrace().refusal_logs, 1u);

    // Opening a new world calls ResetWorldSystems() -> ResetBodyRoster().
    ASSERT_TRUE(session->CreateTransientWorld("Session2", "1337", "default"));
    EXPECT_EQ(session->BodyTrace().refusal_logs, 0u);

    body::BodyState bad2;
    bad2.key = SessionBodyKey(2);
    bad2.tick = session->GetSimulationTickCount();
    bad2.session_epoch = 1;
    bad2.control_epoch = 1;
    const float ground_y = session->GetWorldSystem()->GetTerrainHeightAt(100.0f, 101.0f);
    bad2.position_mm = {
        100000, static_cast<std::int64_t>(std::llround(ground_y * 1000.0f)) + 2, 101000};
    bad2.ledger.terminal_ahead = {1, 1};
    ASSERT_TRUE(session->AddBodyParticipant(
        body::BodyEntry(bad2, Support::SessionPolicy()->stances.sets[0])));
    ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
    ASSERT_EQ(session->LastBodyStep().status, body::StepStatus::Refused);
    EXPECT_EQ(session->BodyTrace().refused_steps, 1u);
    EXPECT_EQ(session->BodyTrace().refusal_logs, 1u)
        << "ResetBodyRoster must clear m_loggedRefusal so World 2 logs its first refusal";
}
} // namespace
