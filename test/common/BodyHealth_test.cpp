// Health, injury and death: the rules by themselves, and people who are hurt, die and come back
// in the running world of a session.

#include "../support/BodyHealthWorld.h"

namespace {
using namespace Luminumbra::TestSupport::Health;
using Rules = BodyHealthRules;

// --- The rules ---
// The numbers are those of docs/damage-and-death.md, so a changed rule fails here.

TEST(BodyHealthRulesTest, AHardLandingHurtsMoreTheFasterItIs) {
    EXPECT_EQ(Rules::FallLoss(7'999), 0u);
    EXPECT_EQ(Rules::FallLoss(8'000), 50'000u);
    EXPECT_EQ(Rules::FallLoss(13'000), 525'000u);
    EXPECT_EQ(Rules::FallLoss(17'900), 990'500u);
    EXPECT_EQ(Rules::FallLoss(18'000), 1'000'000u);
    EXPECT_EQ(Rules::FallLoss(INT32_MAX), 1'000'000u);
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
    EXPECT_EQ(own.down_ticks, 240u) << "8 seconds";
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
        for (int i = 1; i < 300; ++i) // 10 seconds
            Rules::Advance(own, tick);
        EXPECT_EQ(own.health, 500'000u) << "not yet";
        for (int i = 0; i < 100; ++i)
            Rules::Advance(own, tick);
        return own.health - 500'000u;
    };
    const auto plain = healed({});
    EXPECT_EQ(plain, 5'600u);
    EXPECT_EQ(healed({.resting = true}), 11'200u);
    EXPECT_EQ(healed({.needy = true}), 1'400u) << "a cold or hungry body still heals";
}

TEST(BodyHealthRulesTest, AnInjuredLegSlowsAndHeals) {
    BodyHealth own;
    Rules::Advance(own, {.player_points = 10, .leg_hit = true});
    const auto slowed = Rules::Condition(own, {});
    EXPECT_EQ(slowed.speed_ppm, 700'000);
    EXPECT_FALSE(slowed.down);
    EXPECT_EQ(Rules::Condition(own, {.speed_ppm = 500'000}).speed_ppm, 500'000) << "the worse one";
    for (int i = 0; i < 1'799; ++i)
        Rules::Advance(own, {});
    EXPECT_EQ(Rules::Condition(own, {}).speed_ppm, 700'000);
    Rules::Advance(own, {});
    EXPECT_EQ(Rules::Condition(own, {}).speed_ppm, body::kRigUnit);
    // A hard landing does the same, a softer one does not.
    Rules::Advance(own, {.landing_mm_s = 11'999});
    EXPECT_EQ(own.leg_ticks, 0u);
    Rules::Advance(own, {.landing_mm_s = 12'000});
    EXPECT_EQ(own.leg_ticks, 1'800u);
    // Little health left slows a body as well.
    BodyHealth weak{.health = 300'000};
    EXPECT_EQ(Rules::Condition(weak, {}).speed_ppm, 1'000'000);
    weak.health = 299'999;
    EXPECT_EQ(Rules::Condition(weak, {}).speed_ppm, 850'000);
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
    for (int i = 0; i < 300; ++i)
        ASSERT_FALSE(Rules::Advance(own, deadly)) << i;
    EXPECT_EQ(own.health, kFullHealth);
    EXPECT_TRUE(Rules::Advance(own, deadly)) << "the time is over";
    EXPECT_FALSE(Rules::Advance(striker, {.struck_out = true}));
    EXPECT_TRUE(Rules::Advance(striker, deadly)) << "it gave its safety up";
}

TEST(BodyHealthRules, APushThatMayNotHurtCoversTheFallItCauses) {
    BodyHealth own;
    Rules::Advance(own, {.pushed = true, .steady = false});
    Rules::Advance(own, {.steady = false});
    Rules::Advance(own, {.landing_mm_s = 30'000});
    EXPECT_EQ(own.health, 1'000'000u);
    EXPECT_FALSE(own.pushed);
    Rules::Advance(own, {.landing_mm_s = 13'000});
    EXPECT_EQ(own.health, 475'000u) << "the next fall is one by itself";
}

TEST(BodyHealthRulesTest, ImpossibleStatesAreRefused) {
    EXPECT_TRUE(Rules::Valid({}));
    EXPECT_FALSE(Rules::Valid({.health = kFullHealth + 1}));
    EXPECT_FALSE(Rules::Valid({.health = 0})) << "dead, but not down";
    EXPECT_FALSE(Rules::Valid({.down_ticks = 5})) << "down, but not dead";
    EXPECT_FALSE(Rules::Valid({.gear = DeathGear::Landing}));
    EXPECT_FALSE(Rules::Valid({.safe_ticks = 301}));
    EXPECT_FALSE(Rules::Valid({.cost = static_cast<DeathCost>(3)}));
}

// --- The running world ---

using BodyHealthTest = BodyHealthWorld;

TEST_F(BodyHealthTest, ACreatureStrikeHurtsThroughTheRulesOfEveryStrike) {
    ASSERT_NE(session->Health(), nullptr);
    auto strike = Bite(2);
    EXPECT_TRUE(Luminumbra::TestSupport::VisitAndStrike(*session, strike));
    EXPECT_FALSE(Luminumbra::TestSupport::VisitAndStrike(*session, strike))
        << "one creature, one strike in a tick";
    strike.creature = 0;
    EXPECT_FALSE(Luminumbra::TestSupport::VisitAndStrike(*session, strike));
    strike = Bite(2, 901);
    strike.target = SessionBodyKey(77);
    EXPECT_FALSE(Luminumbra::TestSupport::VisitAndStrike(*session, strike)) << "nobody there";
    const auto before = State(2).position_mm[2];
    ASSERT_TRUE(Tick());
    ASSERT_EQ(session->BodyCombat().impacts.size(), 1u);
    const auto hit = session->BodyCombat().impacts.front();
    EXPECT_EQ(hit.id.action.key.kind, body::BodyKind::Creature);
    EXPECT_EQ(hit.id.target, SessionBodyKey(2));
    EXPECT_GT(hit.damage, 0u);
    EXPECT_NE(hit.reaction, body::Reaction::None);
    EXPECT_LT(hit.impulse_mm_s[2], 0) << "away from the creature";
    EXPECT_EQ(Health(2).health, kFullHealth - hit.damage * 10'000);
    EXPECT_EQ(Health(2).last, HurtBy::Creature);
    EXPECT_EQ(Health(1).health, kFullHealth);
    ASSERT_TRUE(Wait(10));
    EXPECT_LT(State(2).position_mm[2], before);
    EXPECT_TRUE(session->BodyCombat().impacts.empty()) << "a strike lands once";

    // The head takes more than the body, and the legs are injured.
    strike = Bite(1, 902);
    strike.region = 1;
    strike.at_mm[1] = State(1).position_mm[1] + 1700;
    ASSERT_TRUE(Luminumbra::TestSupport::VisitAndStrike(*session, strike));
    ASSERT_TRUE(Tick());
    EXPECT_GT(session->BodyCombat().impacts.at(0).damage, hit.damage);
    EXPECT_FALSE(session->BodyCombat().impacts.at(0).leg_injury);
    EXPECT_EQ(Health(1).leg_ticks, 0u);
    strike = Bite(1, 903);
    strike.region = 2;
    strike.at_mm[1] = State(1).position_mm[1] + 375;
    strike.mass_g = 4'000;
    strike.closing_mm_s = 7'000;
    ASSERT_TRUE(Luminumbra::TestSupport::VisitAndStrike(*session, strike));
    ASSERT_TRUE(Tick());
    ASSERT_FALSE(Health(1).down());
    EXPECT_TRUE(session->BodyCombat().impacts.at(0).leg_injury);
    EXPECT_GT(Health(1).leg_ticks, 1'790u);
}

TEST_F(BodyHealthTest, AGuardHoldsACreatureOnlyFromTheFront) {
    const auto guarded = [&](std::int64_t side, int held) {
        for (int i = 0; i < held; ++i) {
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
        EXPECT_TRUE(Luminumbra::TestSupport::VisitAndStrike(*session, strike));
        EXPECT_TRUE(Tick());
        return session->BodyCombat().impacts.empty() ? body::Defense::Broken
                                                     : session->BodyCombat().impacts[0].defense;
    };
    EXPECT_EQ(guarded(1200, 2), body::Defense::Parry) << "raised just in time";
    EXPECT_EQ(Health(2).health, kFullHealth);
    ASSERT_TRUE(Wait(60));
    EXPECT_EQ(guarded(1200, 12), body::Defense::Block);
    EXPECT_EQ(Health(2).health, kFullHealth);
    ASSERT_TRUE(Wait(60));
    EXPECT_EQ(guarded(-1200, 12), body::Defense::Open);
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
    ASSERT_TRUE(Luminumbra::TestSupport::VisitAndStrike(*session, Bite(3)));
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
    const auto died = session->GetSimulationTickCount();
    ASSERT_TRUE(Wait(30));
    const auto lies = State(2).position_mm;
    ASSERT_EQ(State(2).posture, 2u);
    const auto prone_bite = Bite(2);
    ASSERT_TRUE(luminumbra::game::ValidCreatureStrike(prone_bite, State(2)))
        << "dead-target refusal must not rely on an invalid standing torso height";
    EXPECT_FALSE(Luminumbra::TestSupport::VisitAndStrike(*session, prone_bite))
        << "nobody strikes the dead";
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

    ASSERT_TRUE(Until([&] { return !Health(2).down(); }));
    EXPECT_EQ(session->GetSimulationTickCount() - died, 240u) << "8 seconds after its death";
    EXPECT_EQ(Health(2).health, kFullHealth);
    EXPECT_GT(Health(2).safe_ticks, 0u);
    EXPECT_LE(std::abs(State(2).position_mm[0] - start[0]), 100);
    EXPECT_LE(std::abs(State(2).position_mm[2] - start[2]), 100);
    ASSERT_TRUE(Wait(60));
    EXPECT_EQ(State(2).posture, 0) << "it stands";
    EXPECT_FALSE(Luminumbra::TestSupport::VisitAndStrike(*session, Bite(2))) << "still safe";
    ASSERT_TRUE(Tick());
    EXPECT_EQ(Health(2).health, kFullHealth);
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
    const auto before = Everything(*session);
    ASSERT_NO_FATAL_FAILURE(Kill(2));
    ASSERT_TRUE(Until([&] { return Health(2).gear == DeathGear::Settled; }, 30));
    EXPECT_EQ(all.All().size(), count);
    ASSERT_EQ(session->Packs()->Pending().size(), 1u);
    EXPECT_EQ(session->Packs()->Pending().front().store.slots[0].count, 2u);
    EXPECT_EQ(Everything(*session), before) << "and the one in the hand is somewhere";
    EXPECT_EQ(Carried(2) + session->GetGroundObjects().size(), 1u);
    ASSERT_TRUE(Until([&] { return !Health(2).down(); }));
    ASSERT_EQ(session->Packs()->Pending().size(), 1u);
    EXPECT_EQ(session->Packs()->Pending().front().store.slots[0].count, 2u);
    EXPECT_EQ(Everything(*session), before);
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
    ASSERT_TRUE(Tick());
    // The arms come back on their own; what counts is that nothing can be hit any more.
    EXPECT_TRUE(phase() == body::MeleePhase::Recovery || phase() == body::MeleePhase::Ready);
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
                    EXPECT_TRUE(Luminumbra::TestSupport::VisitAndStrike(
                        *world, Bite(player, 900 + player)));
        }
        if (i == 6 && Health(1).down() && Health(2).down())
            died = i;
        return Next();
    }));
    EXPECT_EQ(died, 6);
    EXPECT_FALSE(Health(1).down());
    EXPECT_FALSE(Health(2).down());
    EXPECT_EQ(Everything(*session), before);
    // Each of them left a pack and what it held.
    EXPECT_EQ(Carried(1), 0u);
    EXPECT_EQ(Carried(2), 0u);
    EXPECT_EQ(session->PlacedContainers()->All().size(), 2u);
    EXPECT_EQ(session->GetGroundObjects().size(), 2u);
}

TEST_F(BodyHealthTest, DeathInTheTickOfLeavingIsTheSameEverywhere) {
    ASSERT_NO_FATAL_FAILURE(Equip(2));
    const auto before = Everything(*session);
    ASSERT_NO_FATAL_FAILURE(Weaken(2));
    ASSERT_NO_FATAL_FAILURE(Together(20, [&](int i, GameSession& host, GameSession& guest) {
        if (i == 5) {
            for (auto* world : {&host, &guest})
                EXPECT_TRUE(Luminumbra::TestSupport::VisitAndStrike(*world, Bite(2)));
        }
        // Who leaves is gone before the strikes of the tick, so this one finds nobody.
        if (i == 6)
            for (auto* world : {&host, &guest}) {
                EXPECT_TRUE(world->BodyCombat().impacts.empty());
                EXPECT_EQ(world->Health()->Find(SessionBodyKey(2).id), nullptr);
            }
        return i == 5 ? Next({{SessionEventKind::Depart, 2, 1, {}}}) : Next();
    }));
    EXPECT_EQ(Everything(*session), before);
    // And in the tick after its death, before the gear is down. Somebody else stays.
    ASSERT_TRUE(Tick({Support::Arrival(3, Support::StandingEye(*session, 104.0f, 100.0f))}));
    ASSERT_TRUE(Tick());
    ASSERT_NO_FATAL_FAILURE(Equip(1));
    const auto then = Everything(*session);
    const auto left = session->PlacedContainers()->All().size();
    ASSERT_NO_FATAL_FAILURE(Kill(1));
    ASSERT_NE(Health(1).gear, DeathGear::Settled);
    ASSERT_NO_FATAL_FAILURE(Together(5, [&](int i, GameSession&, GameSession&) {
        return i == 0 ? Next({{SessionEventKind::Depart, 1, 1, {}}}) : Next();
    }));
    EXPECT_EQ(Everything(*session), then);
    EXPECT_EQ(session->PlacedContainers()->All().size(), left + 1);
    EXPECT_EQ(session->Health()->Find(SessionBodyKey(1).id), nullptr);
}

TEST_F(BodyHealthTest, AGuestThatJoinsOrReconnectsWhileSomeoneIsDownSeesTheSame) {
    ASSERT_NO_FATAL_FAILURE(Equip(2));
    const auto before = Everything(*session);
    ASSERT_NO_FATAL_FAILURE(Kill(2));
    // From the very tick of the death: the gear is still on its way.
    ASSERT_NO_FATAL_FAILURE(Together(20));
    EXPECT_EQ(Everything(*session), before);
    const auto left = Health(2).down_ticks;
    ASSERT_GT(left, 200u);
    ASSERT_TRUE(Tick({{SessionEventKind::Suspend, 2, 1, {}}}));
    // Longer than a dead body lies.
    ASSERT_NO_FATAL_FAILURE(Together(260));
    ASSERT_TRUE(Health(2).down());
    EXPECT_EQ(Health(2).down_ticks, left) << "its time waits for its player";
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

    // It dies a good way off.
    ASSERT_NO_FATAL_FAILURE(Move(2, 110.0f, 101.0f));
    ASSERT_GT(Away(2, 100.0f, 103.0f), 8.0);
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
    ASSERT_NO_FATAL_FAILURE(Move(2, 108.0f, 101.0f));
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

TEST_F(BodyHealthTest, ACheckpointKeepsTheDeadAndTheRule) {
    ASSERT_NO_FATAL_FAILURE(Equip(2));
    const auto before = Everything(*session);
    ASSERT_NO_FATAL_FAILURE(Kill(2));
    ASSERT_TRUE(Command("health.players_hurt 0"));
    // SessionPackTest.TheDeadSurviveARestartOfTheHost goes through the disk.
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
    broken[1].bytes[27] =
        static_cast<char>(static_cast<unsigned char>(broken[1].bytes[27]) | 0x80u);
    EXPECT_FALSE(codec.validate(broken, reason)) << "an unknown flag";
}

} // namespace
