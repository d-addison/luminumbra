// Hands and strikes in the running world of a session: input bytes go in as from a player, and
// the world itself moves the items and pushes the bodies.

#include "../support/OptionalValue.h"
#include "../support/SessionBodyWorld.h"

#include "luminumbra_common/ai/CreatureWounds.h"
#include "luminumbra_common/body/BodyHands.h"
#include "luminumbra_common/body/MeleeClock.h"
#include "luminumbra_common/game/LiveCombat.h"
#include "luminumbra_common/game/RuntimeCheckpoint.h"
#include "luminumbra_common/game/SessionInput.h"
#include "luminumbra_common/game/ThrownItems.h"
#include "luminumbra_common/world/SessionAction.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <memory>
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
    ASSERT_TRUE(Tick({}, {{1, Input(1, Hand(body::HandVerb::Release, charge))}}));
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

    ASSERT_TRUE(Tick({}, {{1, Input(1, Hand(body::HandVerb::Release, charge))}}));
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
} // namespace
