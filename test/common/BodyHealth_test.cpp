// Health, injury and death: the rules by themselves, and people who are hurt, die and come back
// in the running world of a session.

#include "../support/OptionalValue.h"
#include "../support/SessionBodyWorld.h"

#include "luminumbra_common/body/BodyHands.h"
#include "luminumbra_common/body/MeleeClock.h"
#include "luminumbra_common/containers/ContainerOps.h"
#include "luminumbra_common/game/ItemCatalogue.h"
#include "luminumbra_common/game/LiveCombat.h"
#include "luminumbra_common/game/RuntimeCheckpoint.h"
#include "luminumbra_common/game/SessionInput.h"
#include "luminumbra_common/world/BodyHealth.h"
#include "luminumbra_common/world/BodyPacks.h"
#include "luminumbra_common/world/Hearths.h"
#include "luminumbra_common/world/SessionAction.h"
#include "luminumbra_common/world/WorldContainers.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
namespace body = luminumbra::body;
namespace Support = Luminumbra::TestSupport;
namespace Box = Luminumbra::Containers;
using namespace Luminumbra::Net;
using namespace Luminumbra::world;
using Luminumbra::Vec3;
using luminumbra::game::CreatureStrike;
using luminumbra::game::ItemCatalogue;
using Luminumbra::World::PlayerAvatar;
using Luminumbra::World::SessionBodyKey;
using Rules = BodyHealthRules;

constexpr auto& kT = Rules::kTuning;

// --- The rules ---

TEST(BodyHealthRulesTest, AHardLandingHurtsMoreTheFasterItIs) {
    EXPECT_EQ(Rules::FallLoss(kT.fall_from_mm_s - 1), 0u);
    EXPECT_EQ(Rules::FallLoss(kT.fall_from_mm_s), kT.fall_least);
    EXPECT_LT(Rules::FallLoss(12'000), Rules::FallLoss(15'000));
    EXPECT_LT(Rules::FallLoss(kT.fall_deadly_mm_s - 100), kFullHealth);
    EXPECT_EQ(Rules::FallLoss(kT.fall_deadly_mm_s), kFullHealth);
    EXPECT_EQ(Rules::FallLoss(INT32_MAX), kFullHealth);
}

TEST(BodyHealthRulesTest, HitsTakeHealthUntilTheBodyDiesOnce) {
    BodyHealth own;
    EXPECT_FALSE(Rules::Advance(own, {.player_points = 35}));
    EXPECT_EQ(own.health, 650'000u);
    EXPECT_EQ(own.last, HurtBy::Player);
    EXPECT_FALSE(Rules::Advance(own, {.creature_points = 35}));
    EXPECT_EQ(own.last, HurtBy::Creature);
    EXPECT_TRUE(Rules::Advance(own, {.creature_points = UINT32_MAX}));
    EXPECT_EQ(own.health, 0u);
    EXPECT_EQ(own.gear, DeathGear::Waiting);
    EXPECT_EQ(own.down_ticks, kT.down_ticks);
    EXPECT_FALSE(Rules::Advance(own, {.player_points = 1000})) << "nobody dies twice";
    for (int i = 0; i < 1000; ++i)
        Rules::Advance(own, {});
    EXPECT_EQ(own.down_ticks, 1u) << "it waits for the host";
    EXPECT_TRUE(Rules::Valid(own));
}

TEST(BodyHealthRulesTest, HealingStartsAfterAQuietTimeAndIsFasterAtAFire) {
    const auto healed = [](const BodyHealthTick& tick) {
        BodyHealth own;
        Rules::Advance(own, {.player_points = 50});
        for (std::uint32_t i = 1; i < kT.quiet_ticks; ++i)
            Rules::Advance(own, tick);
        EXPECT_EQ(own.health, 500'000u) << "not yet";
        for (int i = 0; i < 100; ++i)
            Rules::Advance(own, tick);
        return own.health - 500'000u;
    };
    const auto plain = healed({});
    EXPECT_EQ(plain, 100 * kT.heal_per_tick);
    EXPECT_EQ(healed({.resting = true}), 2 * plain);
    EXPECT_EQ(healed({.needy = true}), plain / 4) << "a cold or hungry body still heals";
}

TEST(BodyHealthRulesTest, AnInjuredLegSlowsAndHeals) {
    BodyHealth own;
    Rules::Advance(own, {.player_points = 10, .leg_hit = true});
    const auto slowed = Rules::Condition(own, {});
    EXPECT_EQ(slowed.speed_ppm, kT.leg_speed_ppm);
    EXPECT_FALSE(slowed.down);
    EXPECT_EQ(Rules::Condition(own, {.speed_ppm = 500'000}).speed_ppm, 500'000) << "the worse one";
    for (std::uint32_t i = 0; i < kT.leg_ticks; ++i)
        Rules::Advance(own, {});
    EXPECT_EQ(Rules::Condition(own, {}).speed_ppm, body::kRigUnit);
    // A hard landing does the same, a softer one does not.
    Rules::Advance(own, {.landing_mm_s = kT.fall_leg_mm_s - 1});
    EXPECT_EQ(own.leg_ticks, 0u);
    Rules::Advance(own, {.landing_mm_s = kT.fall_leg_mm_s});
    EXPECT_EQ(own.leg_ticks, kT.leg_ticks);
}

TEST(BodyHealthRulesTest, NothingHurtsABodyThatJustReturnedUntilItStrikes) {
    BodyHealth own{.cost = DeathCost::Keep};
    ASSERT_TRUE(Rules::Advance(own, {.landing_mm_s = 30'000}));
    Rules::Return(own);
    EXPECT_EQ(own.health, kFullHealth);
    EXPECT_EQ(own.cost, DeathCost::Keep);
    EXPECT_EQ(own.last, HurtBy::Fall) << "the player still sees what happened";
    const BodyHealthTick deadly{
        .player_points = 500, .creature_points = 500, .landing_mm_s = 30'000, .leg_hit = true};
    auto striker = own;
    for (std::uint32_t i = 0; i < kT.safe_ticks; ++i)
        ASSERT_FALSE(Rules::Advance(own, deadly)) << i;
    EXPECT_EQ(own.health, kFullHealth);
    EXPECT_TRUE(Rules::Advance(own, deadly)) << "the time is over";
    EXPECT_FALSE(Rules::Advance(striker, {.struck_out = true}));
    EXPECT_TRUE(Rules::Advance(striker, deadly)) << "it gave its safety up";
}

TEST(BodyHealthRulesTest, ImpossibleStatesAreRefused) {
    EXPECT_TRUE(Rules::Valid({}));
    EXPECT_FALSE(Rules::Valid({.health = kFullHealth + 1}));
    EXPECT_FALSE(Rules::Valid({.health = 0})) << "dead, but not down";
    EXPECT_FALSE(Rules::Valid({.down_ticks = 5})) << "down, but not dead";
    EXPECT_FALSE(Rules::Valid({.gear = DeathGear::Landing}));
    EXPECT_FALSE(Rules::Valid({.safe_ticks = kT.safe_ticks + 1}));
    EXPECT_FALSE(Rules::Valid({.cost = static_cast<DeathCost>(3)}));
}

// --- The running world ---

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

class BodyHealthTest : public testing::Test {
protected:
    Support::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    SessionPlayers players;
    std::vector<PlayerAvatar> avatars;
    std::unique_ptr<GameSession> session;
    std::map<std::uint64_t, std::uint32_t> sequences;

    // Both players look along +z, so player 1 has player 2 in front of it.
    void SetUp() override {
        jobs.startup(1);
        session = Support::SessionBodyWorld(root.root_string(), jobs, players, {}, WithItems);
        session->ConfigureOwnerContinuation(avatars, 0, false, false);
        ASSERT_TRUE(Tick({Support::Arrival(1, Support::StandingEye(*session, 100.0f, 100.0f)),
                          Support::Arrival(2, Support::StandingEye(*session, 100.0f, 101.0f))}));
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
    bool Until(const auto& done, int limit = 400) {
        for (int i = 0; i < limit && !done(); ++i)
            if (!Tick())
                return false;
        return done();
    }
    bool Command(const std::string& line) {
        const auto queued = session->SubmitCommand(line,
                                                   {Luminumbra::Commands::EntryPoint::Headless,
                                                    Luminumbra::Commands::Authority::Authoritative,
                                                    Luminumbra::Commands::Permission::Modify});
        return queued.status == Luminumbra::Commands::Status::Queued && Tick();
    }

    const body::BodyState& State(std::uint64_t player) const {
        return session->BodyRoster().Find(SessionBodyKey(player))->ledger.state();
    }
    const BodyHealthRecord& Person(std::uint64_t player) const {
        const auto* person = session->Health()->Find(SessionBodyKey(player).id);
        if (!person)
            throw std::runtime_error("No health yet");
        return *person;
    }
    const BodyHealth& Health(std::uint64_t player) const {
        return Person(player).health;
    }
    void Weaken(std::uint64_t player, std::uint32_t health = 1) {
        auto own = Health(player);
        own.health = health;
        ASSERT_TRUE(session->Health()->Set(SessionBodyKey(player).id, own));
    }
    void Prefer(std::uint64_t player, DeathCost cost) {
        ASSERT_TRUE(session->Health()->Choose(SessionBodyKey(player).id, cost));
    }
    CreatureStrike Bite(std::uint64_t player, std::uint64_t creature = 900) const {
        const auto& at = State(player).position_mm;
        CreatureStrike strike;
        strike.creature = creature;
        strike.target = SessionBodyKey(player);
        strike.from_mm = {at[0], at[1] + 800, at[2] + 1200};
        strike.at_mm = {at[0], at[1] + 1000, at[2] + 200};
        strike.mass_g = 2000;
        strike.closing_mm_s = 5000;
        return strike;
    }
    // One deadly bite.
    void Kill(std::uint64_t player) {
        ASSERT_NO_FATAL_FAILURE(Weaken(player));
        ASSERT_TRUE(session->StrikeAvatar(Bite(player)));
        ASSERT_TRUE(Tick());
        ASSERT_TRUE(Health(player).down());
    }

    std::vector<std::uint8_t> Input(std::uint64_t player, const body::BodyEdge& edge) const {
        auto poll = SessionWalkInput(State(player), 0.0f, 0.0f);
        poll.edges.push_back(edge);
        body::BodyIntentV1 command;
        if (luminumbra::ai::SealLocalInput(
                *session->BodyPlan()->profile, State(player), poll, command) !=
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
    body::HandState Hands(std::uint64_t player) const {
        body::HandState hands;
        EXPECT_TRUE(body::BodyHands::Read(*session->BodyPlan()->profile, State(player), hands));
        return hands;
    }
    SessionActionResult Act(std::uint64_t player, SessionActionKind kind, std::uint32_t subject) {
        const auto at = SessionActionAim(avatars[player - 1].position);
        const auto bytes = JoinSessionInput(
            SessionAction{++sequences[player], kind, Support::Value(at), subject}, {});
        EXPECT_TRUE(Tick({}, {{player, bytes}}));
        const auto* hands = players.actions().Find(player);
        return hands ? hands->last_result : SessionActionResult::Unavailable;
    }

    void Give(std::uint64_t player, std::size_t slot, const char* item, std::uint32_t count) const {
        auto pack = session->Packs()->Of(SessionBodyKey(player).id);
        pack.slots[slot] = {item, count};
        ASSERT_TRUE(session->Packs()->Set(SessionBodyKey(player).id, pack));
    }
    // Two logs in the pack and one in the hand.
    void Equip(std::uint64_t player) {
        ASSERT_NO_FATAL_FAILURE(Give(player, 0, "log", 3));
        ASSERT_EQ(session->Packs()->Use(SessionBodyKey(player),
                                        {PackAct::Hold, 0, 0, ContainerItemTag("log")}),
                  SessionActionResult::Done);
        ASSERT_TRUE(Wait(2));
        ASSERT_NE(session->HeldItemOf(SessionBodyKey(player)), nullptr);
    }
    std::uint32_t Carried(std::uint64_t player) const {
        std::uint32_t count = session->HeldItemOf(SessionBodyKey(player)) ? 1 : 0;
        for (const auto& stack : session->Packs()->Of(SessionBodyKey(player).id).slots)
            count += stack.count;
        return count;
    }
    // Everything in packs, in left packs, in hands and on the ground.
    static std::uint32_t Everything(const GameSession& game) {
        std::uint32_t count = 0;
        for (const auto& pack : game.Packs()->All())
            for (const auto& stack : pack.store.slots)
                count += stack.count;
        for (const auto& placed : game.PlacedContainers()->All())
            if (const auto* state = game.PlacedContainers()->StateOf(placed))
                for (const auto& stack : state->store.slots)
                    count += stack.count;
        for (const auto& held : game.BodyCustody())
            count += held.retained ? 1u : 0u;
        return count + static_cast<std::uint32_t>(game.GetGroundObjects().size());
    }

    std::string Snapshot() {
        RuntimeCheckpointReport report;
        std::string bytes;
        const auto captured = RuntimeCheckpoint::Capture(*session, report);
        EXPECT_TRUE(captured && captured->Encode(bytes, report)) << report.error;
        return bytes;
    }
    // The host's world and one that joins now, tick for tick.
    template<typename Records>
    void Together(int ticks, const Records& records) {
        SessionPlayers joined;
        RuntimeCheckpointReport report;
        const auto bytes = Snapshot();
        auto copy = RuntimeCheckpoint::Restore(
            bytes,
            Support::SessionBodyWorld(root.root_string(), jobs, joined, {}, WithItems),
            root.path(),
            report);
        ASSERT_TRUE(copy) << report.error;
        std::string error;
        ASSERT_TRUE(joined.BindRestored(copy->session(), error)) << error;
        ASSERT_EQ(joined.Hash(copy->session()), players.Hash(*session));
        for (int i = 0; i < ticks; ++i) {
            const auto record = records(i, *session, copy->session());
            ASSERT_TRUE(Support::AdvanceSession(*session, avatars, players, record));
            ASSERT_TRUE(Support::AdvanceSession(copy->session(), copy->avatars(), joined, record));
            ASSERT_EQ(joined.Hash(copy->session()), players.Hash(*session)) << record.tick;
        }
        EXPECT_EQ(Everything(copy->session()), Everything(*session));
    }
    void Together(int ticks) {
        Together(ticks, [&](int, GameSession&, GameSession&) { return Next(); });
    }

    // A burning hearth. Its id is the first free one.
    void Fire(std::uint32_t id, float x, float z) {
        const float y = session->GetWorldSystem()->GetTerrainHeightAt(x, z);
        ASSERT_TRUE(Command("hearth.place " + std::to_string(x) + ' ' + std::to_string(y) + ' ' +
                            std::to_string(z) + " 0 8"));
        const auto name = std::to_string(id);
        for (int i = 0; i < 3; ++i)
            ASSERT_TRUE(Command("hearth.add " + name));
        ASSERT_TRUE(Command("hearth.light " + name));
        ASSERT_EQ(session->PlacedHearths().size(), id);
        ASSERT_TRUE(Wait(30));
    }
    double Away(std::uint64_t player, float x, float z) const {
        const auto& at = State(player).position_mm;
        return std::hypot(static_cast<double>(at[0]) / 1000.0 - x,
                          static_cast<double>(at[2]) / 1000.0 - z);
    }
};

TEST_F(BodyHealthTest, ACreatureStrikeHurtsThroughTheRulesOfEveryStrike) {
    ASSERT_NE(session->Health(), nullptr);
    auto strike = Bite(2);
    EXPECT_TRUE(session->StrikeAvatar(strike));
    EXPECT_FALSE(session->StrikeAvatar(strike)) << "one creature, one strike in a tick";
    strike.creature = 0;
    EXPECT_FALSE(session->StrikeAvatar(strike));
    strike = Bite(2, 901);
    strike.target = SessionBodyKey(77);
    EXPECT_FALSE(session->StrikeAvatar(strike)) << "nobody there";
    const auto before = State(2).position_mm[2];
    ASSERT_TRUE(Tick());
    ASSERT_EQ(session->BodyCombat().impacts.size(), 1u);
    const auto hit = session->BodyCombat().impacts.front();
    EXPECT_EQ(hit.id.action.key.kind, body::BodyKind::Creature);
    EXPECT_EQ(hit.id.target, SessionBodyKey(2));
    EXPECT_GT(hit.damage, 0u);
    EXPECT_NE(hit.reaction, body::Reaction::None);
    EXPECT_LT(hit.impulse_mm_s[2], 0) << "away from the creature";
    EXPECT_EQ(Health(2).health, kFullHealth - hit.damage * kT.per_point);
    EXPECT_EQ(Health(2).last, HurtBy::Creature);
    EXPECT_EQ(Health(1).health, kFullHealth);
    ASSERT_TRUE(Wait(10));
    EXPECT_LT(State(2).position_mm[2], before);
    EXPECT_TRUE(session->BodyCombat().impacts.empty()) << "a strike lands once";

    // The head takes more than the body, and the legs are injured.
    strike = Bite(1);
    strike.region = 1;
    ASSERT_TRUE(session->StrikeAvatar(strike));
    ASSERT_TRUE(Tick());
    EXPECT_GT(session->BodyCombat().impacts.at(0).damage, hit.damage);
    strike.region = 2;
    ASSERT_TRUE(session->StrikeAvatar(strike));
    ASSERT_TRUE(Tick());
    EXPECT_EQ(session->BodyCombat().impacts.at(0).leg_injury, Health(1).leg_ticks != 0);
}

TEST_F(BodyHealthTest, AGuardHoldsACreatureOnlyFromTheFront) {
    const auto guarded = [&](std::int64_t side) {
        for (int i = 0; i < 12; ++i) {
            std::vector<SessionInput> inputs;
            if (i == 0) {
                inputs = {{2, Input(2, Verb(body::verbs::kGuard))}};
            } else {
                const auto poll = SessionWalkInput(State(2), 0.0f, 0.0f);
                body::BodyIntentV1 command;
                EXPECT_EQ(luminumbra::ai::SealLocalInput(
                              *session->BodyPlan()->profile, State(2), poll, command),
                          luminumbra::ai::WishStatus::Ready);
                inputs = {{2, EncodeSessionIntents({&command, 1})}};
            }
            EXPECT_TRUE(Tick({}, inputs));
        }
        auto strike = Bite(2);
        strike.from_mm[2] = State(2).position_mm[2] + side;
        strike.at_mm[2] = State(2).position_mm[2] + side / 6;
        EXPECT_TRUE(session->StrikeAvatar(strike));
        EXPECT_TRUE(Tick());
        return session->BodyCombat().impacts.empty() ? body::Defense::Broken
                                                     : session->BodyCombat().impacts[0].defense;
    };
    EXPECT_EQ(guarded(1200), body::Defense::Block);
    EXPECT_EQ(Health(2).health, kFullHealth);
    ASSERT_TRUE(Wait(60));
    EXPECT_EQ(guarded(-1200), body::Defense::Open);
    EXPECT_LT(Health(2).health, kFullHealth);
}

TEST_F(BodyHealthTest, PlayersHurtEachOtherUnlessTheWorldForbidsIt) {
    const auto swing = [&] {
        EXPECT_TRUE(Tick({}, {{1, Input(1, Verb(body::verbs::kMelee, 1))}}));
        return Until([&] { return !session->BodyCombat().impacts.empty(); }, 40);
    };
    EXPECT_TRUE(session->Health()->players_hurt()) << "the default";
    ASSERT_TRUE(swing());
    const auto hurt = Health(2).health;
    EXPECT_LT(hurt, kFullHealth);
    EXPECT_EQ(Health(2).last, HurtBy::Player);

    ASSERT_TRUE(Command("health.players_hurt 0"));
    EXPECT_FALSE(session->Health()->players_hurt());
    ASSERT_TRUE(Until([&] { return State(2).velocity_mm_s[2] == 0; }));
    ASSERT_TRUE(Wait(30));
    // The first blow pushed player 2 away, so stand in front of player 1 again.
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 2, 1, {}}}));
    ASSERT_TRUE(Tick({Support::Arrival(3, Support::StandingEye(*session, 100.0f, 101.0f))}));
    ASSERT_TRUE(Wait(10));
    ASSERT_TRUE(swing()) << "the strike itself still lands and pushes";
    EXPECT_EQ(Health(3).health, kFullHealth);
    // A creature does not care for that rule.
    ASSERT_TRUE(session->StrikeAvatar(Bite(3)));
    ASSERT_TRUE(Tick());
    EXPECT_LT(Health(3).health, kFullHealth);
}

TEST_F(BodyHealthTest, AHardLandingHurtsAndADeeperOneKills) {
    auto high = Support::StandingEye(*session, 110.0f, 100.0f);
    high.y += 6.0f;
    auto deadly = Support::StandingEye(*session, 116.0f, 100.0f);
    deadly.y += 25.0f;
    auto low = Support::StandingEye(*session, 122.0f, 100.0f);
    low.y += 1.0f;
    ASSERT_TRUE(
        Tick({Support::Arrival(3, high), Support::Arrival(4, deadly), Support::Arrival(5, low)}));
    ASSERT_TRUE(Until([&] { return Health(4).down(); }, 120));
    EXPECT_EQ(Health(4).last, HurtBy::Fall);
    EXPECT_LT(Health(3).health, kFullHealth);
    EXPECT_GT(Health(3).health, 0u);
    EXPECT_EQ(Health(3).last, HurtBy::Fall);
    EXPECT_EQ(Health(5).health, kFullHealth);
    const auto after = Health(3).health;
    ASSERT_TRUE(Wait(20));
    EXPECT_EQ(Health(3).health, after) << "one landing hurts once";
}

TEST_F(BodyHealthTest, TheDeadLieStillAndReturnWhole) {
    const auto start = State(2).position_mm;
    ASSERT_NO_FATAL_FAILURE(Kill(2));
    ASSERT_TRUE(Wait(30));
    const auto lies = State(2).position_mm;
    EXPECT_FALSE(session->StrikeAvatar(Bite(2))) << "nobody strikes the dead";
    EXPECT_EQ(Act(2, SessionActionKind::ChooseDeathCost, 1), SessionActionResult::Down);
    EXPECT_FALSE(session->Health()->Choose(SessionBodyKey(2).id, DeathCost::Keep));
    ASSERT_TRUE(Tick({}, {{2, Input(2, Verb(body::verbs::kMelee, 1))}}));
    ASSERT_TRUE(Wait(5));
    body::MeleeState melee;
    ASSERT_TRUE(body::ReadMelee(*session->BodyPlan()->profile, State(2), melee));
    EXPECT_EQ(melee.phase, body::MeleePhase::Ready);
    EXPECT_EQ(State(2).posture, 2) << "it lies";
    for (std::size_t i = 0; i < 3; ++i) // it settles by a hair on the ground
        EXPECT_LE(std::abs(State(2).position_mm[i] - lies[i]), 10);

    std::uint32_t waited = 0;
    ASSERT_TRUE(Until([&] { return ++waited, !Health(2).down(); }));
    EXPECT_LE(waited, kT.down_ticks);
    EXPECT_EQ(Health(2).health, kFullHealth);
    EXPECT_GT(Health(2).safe_ticks, 0u);
    EXPECT_LE(std::abs(State(2).position_mm[0] - start[0]), 100);
    EXPECT_LE(std::abs(State(2).position_mm[2] - start[2]), 100);
    ASSERT_TRUE(Wait(60));
    EXPECT_EQ(State(2).posture, 0) << "it stands";
    ASSERT_TRUE(session->StrikeAvatar(Bite(2)));
    ASSERT_TRUE(Tick());
    EXPECT_EQ(Health(2).health, kFullHealth) << "still safe";
}

TEST_F(BodyHealthTest, DeathDropsTheGearOnceAndAWalkBackFindsIt) {
    ASSERT_NO_FATAL_FAILURE(Equip(2));
    const auto before = Everything(*session);
    ASSERT_NO_FATAL_FAILURE(Kill(2));
    ASSERT_TRUE(Until([&] { return Health(2).gear == DeathGear::Settled; }, 30));
    EXPECT_EQ(Carried(2), 0u);
    EXPECT_FALSE(Hands(2).object.valid());
    EXPECT_EQ(session->GetGroundObjects().size(), 1u) << "what was in the hand";
    ASSERT_EQ(session->PlacedContainers()->All().size(), 1u) << "the pack";
    EXPECT_EQ(Everything(*session), before);
    ASSERT_TRUE(Until([&] { return !Health(2).down(); }));
    EXPECT_EQ(Carried(2), 0u);
    EXPECT_EQ(Everything(*session), before);
}

TEST_F(BodyHealthTest, TheGearIsKeptOrLostWhenThePlayerWantsThat) {
    ASSERT_NO_FATAL_FAILURE(Equip(1));
    ASSERT_NO_FATAL_FAILURE(Equip(2));
    ASSERT_EQ(Act(1, SessionActionKind::ChooseDeathCost, 1), SessionActionResult::Done);
    ASSERT_NO_FATAL_FAILURE(Prefer(2, DeathCost::Lose));
    const auto before = Everything(*session);
    ASSERT_NO_FATAL_FAILURE(Kill(1));
    ASSERT_NO_FATAL_FAILURE(Kill(2));
    ASSERT_TRUE(Wait(10));
    EXPECT_EQ(Carried(1), 3u);
    EXPECT_EQ(Carried(2), 0u);
    EXPECT_EQ(Everything(*session), before - 3);
    EXPECT_TRUE(session->PlacedContainers()->All().empty());
    ASSERT_TRUE(Until([&] { return !Health(1).down() && !Health(2).down(); }));
    EXPECT_EQ(Carried(1), 3u);
    EXPECT_EQ(Health(1).cost, DeathCost::Keep) << "the choice stays";
}

TEST_F(BodyHealthTest, GearIsNeverLostWhenTheWorldCannotHoldIt) {
    ASSERT_NO_FATAL_FAILURE(Equip(2));
    // The world is full of containers.
    auto& all = *session->PlacedContainers();
    Box::ItemStore one = Box::MakeStore(BodyPacks::kPlaces, 0, 0);
    one.slots[0] = {"stone", 1};
    const auto aim = Support::Value(SessionActionAim(avatars[0].position));
    const std::array<std::int64_t, 3> feet{aim[0], aim[1], aim[2]};
    while (all.LeavePack(one, feet) != 0) {}
    const auto count = all.All().size();
    ASSERT_NO_FATAL_FAILURE(Kill(2));
    ASSERT_TRUE(Until([&] { return Health(2).gear == DeathGear::Settled; }, 30));
    EXPECT_EQ(all.All().size(), count);
    EXPECT_EQ(session->Packs()->Of(SessionBodyKey(2).id).slots[0].count, 2u);
    ASSERT_TRUE(Until([&] { return !Health(2).down(); }));
    EXPECT_EQ(session->Packs()->Of(SessionBodyKey(2).id).slots[0].count, 2u);
}

TEST_F(BodyHealthTest, ABodyThatDiesInTheAirDropsItsGearOnTheGround) {
    auto high = Support::StandingEye(*session, 116.0f, 100.0f);
    high.y += 8.0f;
    ASSERT_TRUE(Tick({Support::Arrival(3, high)}));
    ASSERT_TRUE(Tick());
    ASSERT_NO_FATAL_FAILURE(Give(3, 0, "log", 4));
    ASSERT_NO_FATAL_FAILURE(Kill(3));
    ASSERT_TRUE(Wait(5));
    EXPECT_EQ(Health(3).gear, DeathGear::Waiting);
    EXPECT_EQ(Carried(3), 4u);
    ASSERT_TRUE(Until([&] { return Health(3).gear == DeathGear::Settled; }, 120));
    EXPECT_EQ(Carried(3), 0u);
    ASSERT_EQ(session->PlacedContainers()->All().size(), 1u);
    const auto at = session->PlacedContainers()->All().front().Position();
    EXPECT_NEAR(at.y, session->GetWorldSystem()->GetTerrainHeightAt(at.x, at.z), 0.3f);
}

TEST_F(BodyHealthTest, DeathEndsAChargedThrow) {
    ASSERT_NO_FATAL_FAILURE(Prefer(2, DeathCost::Keep));
    ASSERT_NO_FATAL_FAILURE(Equip(2));
    ASSERT_TRUE(Tick({}, {{2, Input(2, Verb(body::verbs::kThrow))}}));
    ASSERT_TRUE(Wait(4));
    ASSERT_NE(Hands(2).charge, 0u);
    ASSERT_NO_FATAL_FAILURE(Kill(2));
    ASSERT_TRUE(Tick());
    EXPECT_EQ(Hands(2).charge, 0u);
    EXPECT_TRUE(Hands(2).object.valid()) << "kept, as its player chose";
}

TEST_F(BodyHealthTest, DeathEndsASwingUnderWay) {
    const auto phase = [&] {
        body::MeleeState melee;
        EXPECT_TRUE(body::ReadMelee(*session->BodyPlan()->profile, State(2), melee));
        return melee.phase;
    };
    ASSERT_TRUE(Tick({}, {{2, Input(2, Verb(body::verbs::kMelee, 1))}}));
    ASSERT_TRUE(Tick());
    ASSERT_NE(phase(), body::MeleePhase::Ready);
    ASSERT_NO_FATAL_FAILURE(Kill(2));
    EXPECT_EQ(phase(), body::MeleePhase::Ready) << "on the lethal tick";
    ASSERT_TRUE(Tick());
    EXPECT_EQ(phase(), body::MeleePhase::Ready);
}

TEST_F(BodyHealthTest, ANonlethalKnockdownKeepsSwingRecovery) {
    ASSERT_TRUE(Tick({}, {{2, Input(2, Verb(body::verbs::kMelee, 1))}}));
    body::MeleeState melee;
    ASSERT_TRUE(body::ReadMelee(*session->BodyPlan()->profile, State(2), melee));
    ASSERT_EQ(melee.phase, body::MeleePhase::Windup);
    auto strike = Bite(2);
    strike.closing_mm_s = 10'000;
    ASSERT_TRUE(session->StrikeAvatar(strike));
    ASSERT_TRUE(Tick());
    ASSERT_FALSE(Health(2).down());
    ASSERT_EQ(session->BodyCombat().impacts.size(), 1u);
    ASSERT_EQ(session->BodyCombat().impacts.front().reaction, body::Reaction::Knockdown);
    ASSERT_TRUE(body::ReadMelee(*session->BodyPlan()->profile, State(2), melee));
    EXPECT_EQ(melee.phase, body::MeleePhase::Recovery);
}

TEST_F(BodyHealthTest, DeathClosesTheChestThatThePlayerHeldOpen) {
    auto& boxes = *session->PlacedContainers();
    const float y = session->GetWorldSystem()->GetTerrainHeightAt(100.6f, 102.0f);
    const auto at = Support::Value(SessionActionAim({100.6f, y, 102.0f}));
    const auto id = boxes.Place("ruin_chest", at, 0);
    ASSERT_NE(id, 0u);
    const ContainerRequest open{ContainerAct::Open, id};
    ASSERT_TRUE(Tick(
        {},
        {{2,
          JoinSessionInput(
              SessionAction{
                  ++sequences[2], SessionActionKind::OpenContainer, at, ContainerSubject(open)},
              {})}}));
    ASSERT_EQ(players.actions().Find(2)->last_result, SessionActionResult::Done);
    const auto lid = [&] {
        return boxes.StateOf(*boxes.Find(id))->lid;
    };
    // Player 1 stands near enough to keep the lid up as well.
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 1, 1, {}}}));
    ASSERT_TRUE(Until([&] { return lid() == Box::LidState::Open; }, 40));
    ASSERT_TRUE(Wait(60));
    ASSERT_EQ(lid(), Box::LidState::Open) << "the holder is still there";
    ASSERT_NO_FATAL_FAILURE(Kill(2));
    EXPECT_TRUE(Until([&] { return lid() == Box::LidState::Closed; }, 40));
}

TEST_F(BodyHealthTest, TwoDeathsInOneTickAreTheSameEverywhere) {
    ASSERT_NO_FATAL_FAILURE(Equip(1));
    ASSERT_NO_FATAL_FAILURE(Equip(2));
    const auto before = Everything(*session);
    ASSERT_NO_FATAL_FAILURE(Weaken(1));
    ASSERT_NO_FATAL_FAILURE(Weaken(2));
    int died = -1;
    ASSERT_NO_FATAL_FAILURE(Together(300, [&](int i, GameSession& host, GameSession& guest) {
        if (i == 5) {
            for (auto* world : {&host, &guest})
                for (const std::uint64_t player : {1u, 2u})
                    EXPECT_TRUE(world->StrikeAvatar(Bite(player)));
        }
        if (i == 6 && Health(1).down() && Health(2).down())
            died = i;
        return Next();
    }));
    EXPECT_EQ(died, 6);
    EXPECT_FALSE(Health(1).down());
    EXPECT_FALSE(Health(2).down());
    EXPECT_EQ(Everything(*session), before);
}

TEST_F(BodyHealthTest, DeathInTheTickOfLeavingIsTheSameEverywhere) {
    ASSERT_NO_FATAL_FAILURE(Equip(2));
    const auto before = Everything(*session);
    ASSERT_NO_FATAL_FAILURE(Weaken(2));
    ASSERT_NO_FATAL_FAILURE(Together(20, [&](int i, GameSession& host, GameSession& guest) {
        if (i == 5) {
            for (auto* world : {&host, &guest})
                EXPECT_TRUE(world->StrikeAvatar(Bite(2)));
        }
        return i == 5 ? Next({{SessionEventKind::Depart, 2, 1, {}}}) : Next();
    }));
    EXPECT_EQ(Everything(*session), before);
    // And in the tick after its death, before the gear is down. Somebody else stays.
    ASSERT_TRUE(Tick({Support::Arrival(3, Support::StandingEye(*session, 104.0f, 100.0f))}));
    ASSERT_TRUE(Tick());
    ASSERT_NO_FATAL_FAILURE(Equip(1));
    const auto then = Everything(*session);
    ASSERT_NO_FATAL_FAILURE(Kill(1));
    ASSERT_NO_FATAL_FAILURE(Together(5, [&](int i, GameSession&, GameSession&) {
        return i == 0 ? Next({{SessionEventKind::Depart, 1, 1, {}}}) : Next();
    }));
    EXPECT_EQ(Everything(*session), then);
}

TEST_F(BodyHealthTest, AGuestThatJoinsOrReconnectsWhileSomeoneIsDownSeesTheSame) {
    ASSERT_NO_FATAL_FAILURE(Equip(2));
    const auto before = Everything(*session);
    ASSERT_NO_FATAL_FAILURE(Kill(2));
    // From the very tick of the death: the gear is still on its way.
    ASSERT_NO_FATAL_FAILURE(Together(20));
    EXPECT_EQ(Everything(*session), before);
    ASSERT_TRUE(Tick({{SessionEventKind::Suspend, 2, 1, {}}}));
    ASSERT_NO_FATAL_FAILURE(Together(20));
    ASSERT_TRUE(Tick({{SessionEventKind::Resume, 2, 2, {}}}));
    ASSERT_TRUE(Health(2).down());
    ASSERT_NO_FATAL_FAILURE(Together(280));
    EXPECT_FALSE(Health(2).down());
    EXPECT_EQ(Everything(*session), before);
}

TEST_F(BodyHealthTest, LeavingForGoodWhileDownLeavesTheGearOnce) {
    ASSERT_NO_FATAL_FAILURE(Prefer(2, DeathCost::Keep));
    ASSERT_NO_FATAL_FAILURE(Equip(2));
    const auto before = Everything(*session);
    ASSERT_NO_FATAL_FAILURE(Kill(2));
    ASSERT_TRUE(Wait(10));
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 2, 1, {}}}));
    ASSERT_TRUE(Wait(5));
    EXPECT_EQ(Everything(*session), before);
}

TEST_F(BodyHealthTest, ThePlayerReturnsBesideTheFireItRestedAt) {
    // Player 2 stands beside the first fire, and player 1 is out of its reach.
    ASSERT_NO_FATAL_FAILURE(Fire(1, 100.0f, 103.0f));
    ASSERT_TRUE(Until([&] { return Person(2).fire == 1; }, 200));
    const auto hearth = session->PlacedHearths().front();
    EXPECT_EQ(Person(2).fire_mm, hearth.position_mm);

    // The start place is far away for this one.
    ASSERT_TRUE(Command("hearth.put_out 1"));
    ASSERT_NO_FATAL_FAILURE(Kill(2));
    ASSERT_TRUE(Until([&] { return !Health(2).down(); }));
    const auto away = Away(2, 100.0f, 103.0f);
    EXPECT_GT(away, 1.5) << "never in the fire";
    EXPECT_LT(away, 3.2) << "a fire that is out still counts";
    ASSERT_TRUE(Wait(30));
    EXPECT_GT(Away(2, 100.0f, 103.0f), 1.5);
}

TEST_F(BodyHealthTest, WithoutTheFireThePlayerReturnsToTheStart) {
    ASSERT_NO_FATAL_FAILURE(Fire(1, 100.0f, 103.0f));
    ASSERT_TRUE(Until([&] { return Person(2).fire == 1; }, 200));
    const auto start = Person(2).start_mm;
    ASSERT_TRUE(Command("hearth.remove 1"));
    // Another fire takes the same id somewhere else, and that is not the one it knows.
    ASSERT_NO_FATAL_FAILURE(Fire(1, 130.0f, 100.0f));
    ASSERT_NO_FATAL_FAILURE(Kill(2));
    ASSERT_TRUE(Until([&] { return !Health(2).down(); }));
    EXPECT_LE(std::abs(State(2).position_mm[0] - start[0]), 100);
    EXPECT_LE(std::abs(State(2).position_mm[2] - start[2]), 100);
}

TEST_F(BodyHealthTest, NobodyReturnsIntoABodyOrAFireAtTheStart) {
    // A fire burns where player 2 first stood.
    ASSERT_NO_FATAL_FAILURE(Fire(1, 100.0f, 101.0f));
    ASSERT_NO_FATAL_FAILURE(Kill(2));
    ASSERT_TRUE(Until([&] { return !Health(2).down(); }));
    EXPECT_GE(Away(2, 100.0f, 101.0f), 1.5);
    const auto& a = State(1).position_mm;
    const auto& b = State(2).position_mm;
    EXPECT_GT(std::hypot(static_cast<double>(a[0] - b[0]), static_cast<double>(a[2] - b[2])),
              400.0);
}

TEST_F(BodyHealthTest, ARestartedHostKeepsTheDeadAndTheRule) {
    ASSERT_NO_FATAL_FAILURE(Equip(2));
    const auto before = Everything(*session);
    ASSERT_NO_FATAL_FAILURE(Kill(2));
    ASSERT_TRUE(Command("health.players_hurt 0"));
    // The host stops and starts again from what it saved.
    RuntimeCheckpointReport report;
    const auto bytes = Snapshot();
    SessionPlayers again;
    auto copy = RuntimeCheckpoint::Restore(
        bytes,
        Support::SessionBodyWorld(root.root_string(), jobs, again, {}, WithItems),
        root.path(),
        report);
    ASSERT_TRUE(copy) << report.error;
    const auto* health = copy->session().Health();
    EXPECT_FALSE(health->players_hurt());
    ASSERT_NE(health->Find(SessionBodyKey(2).id), nullptr);
    EXPECT_EQ(health->Find(SessionBodyKey(2).id)->health, Health(2));
    EXPECT_EQ(Everything(copy->session()), before);
}

TEST_F(BodyHealthTest, DamagedRecordsAreRefused) {
    const auto module = session->Health()->Module();
    const auto& codec = module.components.at(0);
    std::vector<Luminumbra::ComponentRecord> records;
    ASSERT_TRUE(codec.encode(session->Health(), entt::registry{}, records));
    ASSERT_EQ(records.size(), 2u) << "one for each body, and none for a rule that is as usual";
    std::string reason;
    EXPECT_TRUE(codec.validate(records, reason)) << reason;
    auto broken = records;
    broken[0].bytes.pop_back();
    EXPECT_FALSE(codec.validate(broken, reason));
    broken = records;
    broken[0].bytes[4] = 0;
    broken[0].bytes[5] = 0;
    broken[0].bytes[6] = 0;
    EXPECT_FALSE(codec.validate(broken, reason)) << "dead and up";
    broken = records;
    broken[1].bytes[27] = 1;
    EXPECT_FALSE(codec.validate(broken, reason)) << "an unknown flag";
}

} // namespace
