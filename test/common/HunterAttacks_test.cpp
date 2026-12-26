// Hunting animals that warn and attack people, in the running world of a session.

#include "../support/OptionalValue.h"
#include "../support/SessionBodyWorld.h"

#include "luminumbra_common/ai/CreatureSpeciesRegistry.h"
#include "luminumbra_common/ai/CreatureWounds.h"
#include "luminumbra_common/components/MortalComponents.h"
#include "luminumbra_common/game/ItemCatalogue.h"
#include "luminumbra_common/game/RuntimeCheckpoint.h"
#include "luminumbra_common/game/SessionInput.h"
#include "luminumbra_common/world/BodyHealth.h"
#include "luminumbra_common/world/Hearths.h"
#include "luminumbra_common/world/HunterAttacks.h"
#include "luminumbra_common/world/SessionAction.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
namespace body = luminumbra::body;
namespace Support = Luminumbra::TestSupport;
namespace Comp = Luminumbra::Components;
using namespace Luminumbra::Net;
using namespace Luminumbra::world;
using Luminumbra::Vec3;
using luminumbra::ai::CreatureAttackParams;
using luminumbra::game::ItemCatalogue;
using Luminumbra::World::PlayerAvatar;
using Luminumbra::World::SessionBodyKey;
using Stage = Comp::CreatureThreatStage;
using Threat = Comp::CreatureThreatComponent;

constexpr std::array<const char*, 3> kHunters{"gloomstalker", "mire_lurker", "ridgeback_stalker"};
constexpr auto& kT = HunterAttacks::kTuning;

// A test root has no animals of its own. With `everything`, wild ones are placed too.
void WithAnimals(const Support::HeadlessRoot& root, bool everything) {
    const auto from =
        Luminumbra::Filesystem::PathFromUtf8(LUMINUMBRA_SOURCE_ROOT) / "data" / "common";
    const auto to = root.path() / "data" / "common" / (everything ? "" : "creatures");
    std::filesystem::copy(everything ? from : from / "creatures",
                          to,
                          std::filesystem::copy_options::recursive |
                              std::filesystem::copy_options::overwrite_existing);
}

void WithItems(GameSession& world) {
    static const auto items = [] {
        std::string error;
        auto read = ItemCatalogue::Installed(
            Luminumbra::Filesystem::PathFromUtf8(LUMINUMBRA_SOURCE_ROOT), error);
        if (!read)
            throw std::runtime_error("Items: " + error);
        return read;
    }();
    std::string error;
    world.SetItems(items);
    if (!world.RegisterPlayModules(error))
        throw std::runtime_error(error);
}

class HunterAttacksTest : public testing::Test {
protected:
    static constexpr float kX = 100.0f;
    static constexpr float kZ = 100.0f;

    Support::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    SessionPlayers players;
    std::vector<PlayerAvatar> avatars;
    std::unique_ptr<GameSession> session;
    std::uint32_t sequence = 0;

    // One player, and only the animals of the test.
    void SetUp() override {
        jobs.startup(1);
        WithAnimals(root, false);
        session = Support::SessionBodyWorld(root.root_string(), jobs, players, {}, WithItems);
        session->ConfigureOwnerContinuation(avatars, 0, false, false);
        ASSERT_NO_FATAL_FAILURE(Join(1, kX, kZ));
        ASSERT_NE(session->Hunters(), nullptr);
        ASSERT_NE(session->GetSpeciesTable(), nullptr);
        // The wild animals of the region would disturb the scenes.
        auto& registry = session->GetRegistry();
        const auto animals = registry.view<Comp::CreatureComponent>();
        registry.destroy(animals.begin(), animals.end());
    }

    void Join(std::uint64_t player, float x, float z) {
        ASSERT_TRUE(Tick({Support::Arrival(player, Support::StandingEye(*session, x, z))}));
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
    bool Until(const auto& done, int limit = 600) {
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

    entt::entity
    Hunter(const char* species, float x, float z, float hunger = 0.0f, bool admit = true) {
        auto& registry = session->GetRegistry();
        const auto hunter = registry.create();
        registry.emplace<Comp::TransformComponent>(hunter).position =
            Vec3{x, session->GetWorldSystem()->GetTerrainHeightAt(x, z), z};
        auto& creature = registry.emplace<Comp::CreatureComponent>(hunter);
        creature.species_id = Comp::CreatureSpeciesId16(species);
        creature.is_predator = true;
        creature.hunger = hunger;
        const auto* kind = session->GetSpeciesTable()->Find(creature.species_id);
        if (!kind || !kind->attack)
            throw std::runtime_error("No hunter");
        creature.move_speed = 4.5f;
        // Only an admitted animal is saved.
        if (admit && !session->AdmitCreature(hunter))
            throw std::runtime_error("Hunter refused");
        return hunter;
    }
    CreatureAttackParams Params(entt::entity hunter) const {
        const auto id = session->GetRegistry().get<Comp::CreatureComponent>(hunter).species_id;
        return Support::Value(session->GetSpeciesTable()->Find(id)->attack);
    }
    const Threat* ThreatOf(entt::entity hunter) const {
        return session->GetRegistry().try_get<Threat>(hunter);
    }
    std::optional<Stage> StageOf(entt::entity hunter) const {
        const auto* threat = ThreatOf(hunter);
        return threat ? std::optional(threat->stage) : std::nullopt;
    }
    bool In(entt::entity hunter, Stage stage) const {
        return StageOf(hunter) == stage;
    }
    // Ran at the player or struck.
    bool Attacks(entt::entity hunter) const {
        const auto stage = StageOf(hunter);
        return stage && *stage != Stage::Warn && *stage != Stage::Leave;
    }

    body::BodyKey Key(std::uint64_t player) const {
        return SessionBodyKey(player);
    }
    const body::BodyState& State(std::uint64_t player) const {
        return session->BodyRoster().Find(Key(player))->ledger.state();
    }
    const BodyHealth& Health(std::uint64_t player) const {
        return session->Health()->Find(Key(player).id)->health;
    }
    void Weaken(std::uint64_t player, std::uint32_t health) {
        auto own = Health(player);
        own.health = health;
        ASSERT_TRUE(session->Health()->Set(Key(player).id, own));
    }
    std::vector<std::uint8_t> Input(std::uint64_t player, std::uint8_t verb) const {
        auto poll = SessionWalkInput(State(player), 0.0f, 0.0f);
        if (verb != 0) {
            body::BodyEdge edge;
            edge.verb_namespace = body::verbs::kHandling;
            edge.verb = verb;
            poll.edges.push_back(edge);
        }
        body::BodyIntentV1 command;
        if (luminumbra::ai::SealLocalInput(
                *session->BodyPlan()->profile, State(player), poll, command) !=
            luminumbra::ai::WishStatus::Ready)
            return {};
        return EncodeSessionIntents({&command, 1});
    }
    // Holds what it holds, and presses `verb` if there is one.
    bool Hold(std::uint8_t verb = 0) {
        return Tick({}, {{1, Input(1, verb)}});
    }
    bool Walk(float x, float z) {
        return Tick({}, {{1, Support::WalkBytes(*session, Key(1), x, z)}});
    }
    SessionActionResult Act(SessionActionKind kind, std::uint32_t subject) {
        const auto at = SessionActionAim(avatars[0].position);
        const auto bytes =
            JoinSessionInput(SessionAction{++sequence, kind, Support::Value(at), subject}, {});
        EXPECT_TRUE(Tick({}, {{1, bytes}}));
        const auto* hands = players.actions().Find(1);
        return hands ? hands->last_result : SessionActionResult::Unavailable;
    }
    double Away(entt::entity hunter, std::uint64_t player = 1) const {
        const auto& from = session->GetRegistry().get<Comp::TransformComponent>(hunter).position;
        const auto& at = State(player).position_mm;
        return std::hypot(static_cast<double>(at[0]) / 1000.0 - from.x,
                          static_cast<double>(at[2]) / 1000.0 - from.z);
    }

    // The host's world and one that joins now, tick for tick.
    void Together(int ticks) {
        SessionPlayers joined;
        RuntimeCheckpointReport report;
        std::string bytes;
        const auto captured = RuntimeCheckpoint::Capture(*session, report);
        ASSERT_TRUE(captured && captured->Encode(bytes, report)) << report.error;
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
            const auto record = Next();
            ASSERT_TRUE(Support::AdvanceSession(*session, avatars, players, record));
            ASSERT_TRUE(Support::AdvanceSession(copy->session(), copy->avatars(), joined, record));
            ASSERT_EQ(joined.Hash(copy->session()), players.Hash(*session)) << record.tick;
        }
        EXPECT_EQ(copy->session().Health()->Find(Key(1).id)->health.health, Health(1).health);
    }
    // Close enough that every hunter attacks, if it is hungry too.
    entt::entity Bold(const char* species = "gloomstalker") {
        return Hunter(species, kX, kZ - 4.0f, 1.0f);
    }
};

// --- The attack ---

TEST_F(HunterAttacksTest, AWarningAndAWindUpAlwaysComeBeforeTheStrike) {
    for (const auto* species : kHunters) {
        SCOPED_TRACE(species);
        const auto hunter = Hunter(species, kX, kZ - 3.0f, 1.0f);
        const auto& params = Params(hunter);
        ASSERT_NO_FATAL_FAILURE(Weaken(1, kFullHealth / 2));
        std::vector<Stage> stages;
        std::map<Stage, std::uint64_t> ticks;
        std::uint32_t before = Health(1).health;
        std::uint64_t hurt = 0;
        for (int i = 0; i < 600 && hurt == 0; ++i) {
            ASSERT_TRUE(Tick());
            const auto stage = StageOf(hunter);
            if (!stage)
                FAIL() << "it let go";
            if (stages.empty() || stages.back() != *stage)
                stages.push_back(*stage);
            ++ticks[*stage];
            // Healing only ever adds.
            if (Health(1).health < before)
                hurt = session->GetSimulationTickCount();
            before = Health(1).health;
        }
        ASSERT_NE(hurt, 0u) << "it never struck";
        EXPECT_EQ(Health(1).last, HurtBy::Creature);
        EXPECT_FALSE(Health(1).down()) << "one strike is no death";
        ASSERT_GE(stages.size(), 4u);
        EXPECT_EQ(stages[0], Stage::Warn);
        EXPECT_EQ(stages[1], Stage::Close);
        EXPECT_EQ(stages[stages.size() - 2], Stage::WindUp);
        EXPECT_EQ(stages.back(), Stage::Recover);
        EXPECT_EQ(ThreatOf(hunter)->strike_tick, hurt) << "the same tick";
        EXPECT_GE(ticks[Stage::Warn], params.warn_ticks);
        EXPECT_GE(ticks[Stage::WindUp], params.windup_ticks);
        session->GetRegistry().destroy(hunter);
        ASSERT_TRUE(Wait(5));
    }
}

TEST_F(HunterAttacksTest, AHealthyPersonAtADistanceIsOnlyWarned) {
    const auto hunter = Hunter("gloomstalker", kX, kZ - 10.0f);
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::Warn); }, 30));
    const auto from = Away(hunter);
    const auto warned = Params(hunter).warn_ticks;
    for (std::uint32_t i = 0; i < 2 * warned + 5; ++i) {
        ASSERT_TRUE(Tick());
        ASSERT_FALSE(Attacks(hunter)) << i;
    }
    EXPECT_TRUE(In(hunter, Stage::Leave));
    EXPECT_NEAR(Away(hunter), from, 1.0) << "it stood while it warned";
    ASSERT_TRUE(Wait(60));
    EXPECT_GT(Away(hunter), from + 1.0) << "it walks off";
    EXPECT_EQ(Health(1).health, kFullHealth);
}

TEST_F(HunterAttacksTest, TheSameDistanceIsDangerousForAnInjuredPerson) {
    ASSERT_NO_FATAL_FAILURE(Weaken(1, kFullHealth * 3 / 10));
    const auto hunter = Hunter("gloomstalker", kX, kZ - 8.0f, 0.3f);
    EXPECT_TRUE(Until([&] { return Attacks(hunter); }, 200));
}

TEST_F(HunterAttacksTest, CompanyKeepsHuntersOff) {
    ASSERT_NO_FATAL_FAILURE(Join(2, kX + 2.0f, kZ));
    const auto hunter = Hunter("gloomstalker", kX, kZ - 5.0f);
    for (int i = 0; i < 200; ++i) {
        ASSERT_TRUE(Tick());
        ASSERT_FALSE(Attacks(hunter)) << i;
    }
}

TEST_F(HunterAttacksTest, SteppingAsideInTheWindUpAvoidsTheStrike) {
    const auto hunter = Bold();
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::WindUp); }));
    // It comes from -z.
    for (std::uint32_t i = 0; i < Params(hunter).windup_ticks + 2; ++i)
        ASSERT_TRUE(Walk(0.6f, 0.8f));
    EXPECT_TRUE(In(hunter, Stage::Recover)) << "it struck";
    EXPECT_NE(ThreatOf(hunter)->strike_tick, 0u);
    EXPECT_EQ(Health(1).health, kFullHealth) << "at nothing";
}

TEST_F(HunterAttacksTest, OutrunningItEndsTheChase) {
    const auto hunter = Bold();
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::Close); }));
    const auto begun = session->GetSimulationTickCount();
    ASSERT_TRUE(Until(
        [&] {
            (void)Walk(0.0f, 1.0f);
            return !Attacks(hunter);
        },
        static_cast<int>(Params(hunter).chase_ticks) * 3));
    EXPECT_TRUE(In(hunter, Stage::Leave));
    EXPECT_LE(session->GetSimulationTickCount() - begun,
              Params(hunter).chase_ticks + Params(hunter).windup_ticks +
                  2 * Params(hunter).recover_ticks + 10);
}

TEST_F(HunterAttacksTest, AGuardHoldsItAndAWellTimedOneStopsItForLonger) {
    // The recovery that follows a strike which player 1 meets with a guard raised `early` ticks
    // before it, and how it was met.
    const auto met = [&](std::uint32_t early) {
        // In front of the player, who looks along +z.
        const auto& at = State(1).position_mm;
        const auto hunter = Hunter("gloomstalker",
                                   static_cast<float>(at[0]) / 1000.0f,
                                   static_cast<float>(at[2]) / 1000.0f + 4.0f,
                                   1.0f);
        const auto windup = Params(hunter).windup_ticks;
        EXPECT_TRUE(Until([&] { return In(hunter, Stage::Close); }));
        bool raised = false;
        auto defense = body::Defense::Open;
        for (int i = 0; i < 400; ++i) {
            const auto* threat = ThreatOf(hunter);
            if (!threat || threat->stage == Stage::Recover)
                break;
            const bool now =
                !raised && threat->stage == Stage::WindUp &&
                session->GetSimulationTickCount() + 1 + early >= threat->since + windup;
            raised = raised || now;
            EXPECT_TRUE(Hold(now ? body::verbs::kGuard : 0));
            if (!session->BodyCombat().impacts.empty())
                defense = session->BodyCombat().impacts[0].defense;
        }
        const auto* threat = ThreatOf(hunter);
        const auto rest = threat ? threat->until - threat->strike_tick : 0;
        session->GetRegistry().destroy(hunter);
        EXPECT_TRUE(Wait(60));
        return std::pair{defense, rest};
    };
    const auto block = met(12);
    const auto parry = met(1);
    const auto recover =
        Support::Value(
            session->GetSpeciesTable()->Find(Comp::CreatureSpeciesId16("gloomstalker"))->attack)
            .recover_ticks;
    EXPECT_EQ(block.first, body::Defense::Block);
    EXPECT_EQ(block.second, recover);
    EXPECT_TRUE(parry.first == body::Defense::Parry || parry.first == body::Defense::Perfect);
    EXPECT_EQ(parry.second, 2 * recover);
    EXPECT_EQ(Health(1).health, kFullHealth);
}

TEST_F(HunterAttacksTest, OnlyAHitThatHurtsDrivesItOff) {
    const auto hunter = Bold();
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::Close); }));
    auto& registry = session->GetRegistry();
    const auto hit = [&](std::uint32_t damage) {
        return luminumbra::ai::HurtCreature(registry,
                                            hunter,
                                            damage,
                                            {kX, kZ},
                                            session->GetSimulationTickCount(),
                                            session->GetSpeciesTable());
    };
    ASSERT_EQ(hit(0), luminumbra::ai::CreatureHurt::Nothing);
    ASSERT_TRUE(Tick());
    EXPECT_TRUE(Attacks(hunter));
    ASSERT_EQ(hit(1), luminumbra::ai::CreatureHurt::Wounded);
    const auto away = Away(hunter);
    ASSERT_TRUE(Wait(2));
    ASSERT_TRUE(In(hunter, Stage::Leave));
    ASSERT_TRUE(Wait(60));
    EXPECT_GT(Away(hunter), away + 3.0) << "it runs";
    const auto until = ThreatOf(hunter)->until;
    EXPECT_GE(until, session->GetSimulationTickCount() + Params(hunter).calm_ticks);
    // Even next to the player it stays calm for that time.
    for (int i = 0; i < 400; ++i) {
        ASSERT_TRUE(Tick());
        ASSERT_FALSE(Attacks(hunter) || In(hunter, Stage::Warn)) << i;
    }
    EXPECT_EQ(Health(1).health, kFullHealth);
}

TEST_F(HunterAttacksTest, AWeakHunterDoesNotStartAFight) {
    const auto hunter = Bold();
    auto& wound = session->GetRegistry().emplace<Comp::CreatureWoundComponent>(hunter);
    wound.health = Params(hunter).min_health_ppm - 1;
    wound.hit_tick = session->GetSimulationTickCount();
    for (int i = 0; i < 300; ++i) {
        ASSERT_TRUE(Tick());
        ASSERT_FALSE(ThreatOf(hunter)) << i;
    }
}

TEST_F(HunterAttacksTest, OneHunterEngagesWhileTheOthersWait) {
    std::vector<entt::entity> pack;
    for (const float x : {-2.0f, 0.0f, 2.0f, 4.0f})
        pack.push_back(Hunter("gloomstalker", kX + x, kZ - 4.0f, 1.0f));
    std::map<entt::entity, std::uint64_t> strikes;
    std::vector<std::uint64_t> all;
    for (int i = 0; i < 500 && !Health(1).down(); ++i) {
        ASSERT_TRUE(Tick());
        std::size_t dealing = 0, engaged = 0;
        for (const auto hunter : pack) {
            const auto* threat = ThreatOf(hunter);
            if (!threat)
                continue;
            dealing += threat->stage == Stage::Leave ? 0U : 1U;
            engaged += Attacks(hunter) ? 1U : 0U;
            if (threat->strike_tick != 0 && strikes[hunter] != threat->strike_tick) {
                strikes[hunter] = threat->strike_tick;
                all.push_back(threat->strike_tick);
            }
        }
        ASSERT_LE(dealing, kT.hunters_per_player) << i;
        ASSERT_LE(engaged, 1u) << i;
    }
    ASSERT_GE(all.size(), 2u);
    for (std::size_t i = 1; i < all.size(); ++i)
        EXPECT_GE(all[i] - all[i - 1], kT.strike_gap_ticks);
}

// --- Whom they leave alone ---

TEST_F(HunterAttacksTest, TheWorldMayForbidIt) {
    EXPECT_TRUE(session->Hunters()->attack_players()) << "the default";
    const auto hunter = Bold();
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::Close); }));
    ASSERT_TRUE(Command("hunters.attack_players 0"));
    EXPECT_FALSE(session->Hunters()->attack_players());
    for (int i = 0; i < 300; ++i) {
        ASSERT_TRUE(Tick());
        ASSERT_FALSE(ThreatOf(hunter)) << "not even a warning";
    }
    ASSERT_NO_FATAL_FAILURE(Together(30));
    EXPECT_EQ(Health(1).health, kFullHealth);
}

TEST_F(HunterAttacksTest, NobodyAttacksAPersonThatIsDownOrJustReturned) {
    ASSERT_NO_FATAL_FAILURE(Weaken(1, 1));
    const auto hunter = Hunter("gloomstalker", kX, kZ - 3.0f, 1.0f);
    ASSERT_TRUE(Until([&] { return Health(1).down(); }));
    ASSERT_TRUE(Wait(1));
    EXPECT_FALSE(Attacks(hunter)) << "the attack ends with the death";
    // Others that come by do not notice the body.
    const auto other = Hunter("gloomstalker", kX + 2.0f, kZ, 1.0f);
    ASSERT_TRUE(Until([&] {
        EXPECT_FALSE(ThreatOf(other));
        return Health(1).safe_ticks != 0;
    }));
    // A hunter near a person that just returned walks away from it.
    const auto& at = State(1).position_mm;
    const auto near = Hunter("gloomstalker",
                             static_cast<float>(at[0]) / 1000.0f,
                             static_cast<float>(at[2]) / 1000.0f - 5.0f,
                             1.0f);
    const auto from = Away(near);
    for (int i = 0; i < 120; ++i) {
        ASSERT_TRUE(Tick());
        ASSERT_FALSE(Attacks(near) || In(near, Stage::Warn)) << i;
    }
    EXPECT_GT(Away(near), from + 2.0);
}

TEST_F(HunterAttacksTest, NobodyAttacksAPersonInAFreeCamera) {
    const auto hunter = Bold();
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::Close); }));
    EXPECT_EQ(Act(SessionActionKind::Watch, 2), SessionActionResult::Unsupported);
    ASSERT_TRUE(Wait(15)); // actions have a pace
    ASSERT_EQ(Act(SessionActionKind::Watch, 1), SessionActionResult::Done);
    EXPECT_TRUE(session->Hunters()->watching(Key(1).id));
    ASSERT_TRUE(Wait(1));
    EXPECT_FALSE(Attacks(hunter));
    const auto other = Bold();
    for (int i = 0; i < 200; ++i) {
        ASSERT_TRUE(Tick());
        ASSERT_FALSE(ThreatOf(other)) << i;
    }
    ASSERT_NO_FATAL_FAILURE(Together(20));
    session->GetRegistry().destroy(other);
    ASSERT_EQ(Act(SessionActionKind::Watch, 0), SessionActionResult::Done);
    const auto last = Bold();
    EXPECT_TRUE(Until([&] { return Attacks(last); }));
}

TEST_F(HunterAttacksTest, NobodyAttacksAPersonWhoLostTheConnection) {
    const auto hunter = Bold();
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::Close); }));
    ASSERT_TRUE(Tick({{SessionEventKind::Suspend, 1, 1, {}}}));
    ASSERT_NE(session->BodyRoster().Find(Key(1)), nullptr) << "the body stays";
    ASSERT_TRUE(Wait(1));
    EXPECT_FALSE(Attacks(hunter));
    const auto other = Bold();
    for (int i = 0; i < 200; ++i) {
        ASSERT_TRUE(Tick());
        ASSERT_FALSE(ThreatOf(other)) << i;
    }
    EXPECT_EQ(Health(1).health, kFullHealth);
}

TEST_F(HunterAttacksTest, AnAttackEndsWhenThePersonLeaves) {
    const auto hunter = Bold();
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::Close); }));
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 1, 1, {}}}));
    ASSERT_TRUE(Wait(2));
    EXPECT_FALSE(Attacks(hunter));
}

TEST_F(HunterAttacksTest, AFireKeepsHuntersAway) {
    const float y = session->GetWorldSystem()->GetTerrainHeightAt(kX, kZ + 3.0f);
    ASSERT_TRUE(Command("hearth.place " + std::to_string(kX) + ' ' + std::to_string(y) + ' ' +
                        std::to_string(kZ + 3.0f) + " 0 8"));
    for (int i = 0; i < 3; ++i)
        ASSERT_TRUE(Command("hearth.add 1"));
    ASSERT_TRUE(Command("hearth.light 1"));
    ASSERT_TRUE(Wait(30));
    const auto hunter = Bold();
    for (int i = 0; i < 300; ++i) {
        ASSERT_TRUE(Tick());
        ASSERT_FALSE(Attacks(hunter) || In(hunter, Stage::Warn)) << i;
    }
}

// --- What it cannot reach ---

TEST_F(HunterAttacksTest, APersonOnAHighMoundIsOutOfReach) {
    const float x = kX + 14.0f;
    const float z = kZ;
    const float ground = session->GetWorldSystem()->GetTerrainHeightAt(x, z);
    ASSERT_TRUE(session->EditTerrain({x, ground + 1.0f, z}, 2.5f, true));
    ASSERT_TRUE(Tick({Support::Arrival(2, Vec3(x, ground + 3.8f + 1.8f * 0.95f, z))}));
    ASSERT_TRUE(Wait(30));
    const auto* body = session->BodyRoster().Find(SessionBodyKey(2));
    ASSERT_NE(body, nullptr);
    ASSERT_GT(static_cast<float>(body->ledger.state().position_mm[1]) / 1000.0f, ground + 2.5f);
    ASSERT_NO_FATAL_FAILURE(Weaken(2, kFullHealth / 4));
    const auto before = Health(2).health;
    const auto hunter = Hunter("gloomstalker", x + 7.0f, z, 1.0f);
    ASSERT_TRUE(Until([&] { return Attacks(hunter); })) << "it tries";
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::Leave) || Health(2).health < before; }, 900))
        << "it never stopped";
    EXPECT_TRUE(In(hunter, Stage::Leave));
    EXPECT_GE(Health(2).health, before);
    // And it does not begin again at once.
    ASSERT_TRUE(Wait(200));
    EXPECT_FALSE(Attacks(hunter) || In(hunter, Stage::Warn));
}

TEST_F(HunterAttacksTest, DeepWaterStopsAHunterAndItGivesUp) {
    // The person stands on the shore and the hunter in water that is too deep to wade through.
    const auto* world = session->GetWorldSystem();
    const auto wet = [&](float x, float z) {
        return world->WaterLevelAt(x, z) - world->GetTerrainHeightAt(x, z);
    };
    const auto deep = [&](float x, float z) {
        for (const float dx : {-1.0f, 0.0f, 1.0f})
            for (const float dz : {-1.0f, 0.0f, 1.0f})
                if (wet(x + dx, z + dz) <= HunterAttacks::kTuning.wade_m)
                    return false;
        return true;
    };
    const auto fits = [&](float x, float z) {
        std::string error;
        return session->ProbeBodySpawn(Support::StandingEye(*session, x, z), error);
    };
    constexpr std::array<std::array<float, 2>, 4> kSides{{{1, 0}, {-1, 0}, {0, 1}, {0, -1}}};
    std::optional<std::array<float, 4>> found; // x, z of the person, x, z of the hunter
    float deepest = 0.0f;
    int shores = 0;
    for (float x = -600.0f; x <= 600.0f && !found; x += 2.0f)
        for (float z = -600.0f; z <= 600.0f && !found; z += 2.0f) {
            const float water = wet(x, z);
            deepest = std::max(deepest, water);
            if (water > -0.1f || water < -3.0f)
                continue;
            for (const auto [dx, dz] : kSides)
                for (const float away : {6.0f, 8.0f, 10.0f})
                    if (!found && deep(x + dx * away, z + dz * away)) {
                        ++shores;
                        if (fits(x, z))
                            found = {x, z, x + dx * away, z + dz * away};
                    }
        }
    if (!found)
        FAIL() << "this world has no such place: " << shores << " shores, " << deepest << " m deep";
    const auto [x, z, from_x, from_z] = *found;
    SCOPED_TRACE(testing::Message()
                 << x << ' ' << z << " from " << from_x << ' ' << from_z << ", water " << wet(x, z)
                 << ", heights " << world->GetTerrainHeightAt(x, z) << ' '
                 << world->GetTerrainHeightAt(from_x, from_z));
    ASSERT_NO_FATAL_FAILURE(Join(2, x, z));
    ASSERT_NO_FATAL_FAILURE(Weaken(2, kFullHealth / 4));
    const auto before = Health(2).health;
    const auto hunter = Hunter("gloomstalker", from_x, from_z, 1.0f);
    ASSERT_TRUE(Until([&] { return Attacks(hunter); })) << "it tries";
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::Leave) || Health(2).health < before; }, 900))
        << "it never stopped";
    EXPECT_TRUE(In(hunter, Stage::Leave));
    EXPECT_GE(Health(2).health, before);
    // And it does not begin again at once.
    ASSERT_TRUE(Wait(200));
    EXPECT_FALSE(Attacks(hunter) || In(hunter, Stage::Warn));
}

// --- Saving, joining and cost ---

TEST_F(HunterAttacksTest, AWorldThatIsJoinedInAnyStageGoesOnTheSame) {
    for (const auto stage :
         {Stage::Warn, Stage::Close, Stage::WindUp, Stage::Recover, Stage::Leave}) {
        SCOPED_TRACE(static_cast<int>(stage));
        const auto hunter = Bold();
        ASSERT_TRUE(Until([&] { return In(hunter, stage); }, 2000));
        ASSERT_NO_FATAL_FAILURE(Together(150));
        session->GetRegistry().destroy(hunter);
        ASSERT_NO_FATAL_FAILURE(Weaken(1, kFullHealth));
        ASSERT_TRUE(Wait(60));
    }
}

TEST_F(HunterAttacksTest, AnAttackThatWasInterruptedDoesNotGoOn) {
    for (const auto stage : {Stage::Warn, Stage::Close, Stage::WindUp, Stage::Recover}) {
        SCOPED_TRACE(static_cast<int>(stage));
        const auto hunter = Bold();
        ASSERT_TRUE(Until([&] { return In(hunter, stage); }, 2000));
        const auto health = Health(1).health;
        // As after a time in the distant tier.
        session->GetRegistry().get<Threat>(hunter).seen_tick -= 5;
        ASSERT_TRUE(Tick());
        EXPECT_TRUE(In(hunter, Stage::Leave));
        ASSERT_TRUE(Wait(100));
        EXPECT_GE(Health(1).health, health);
        session->GetRegistry().destroy(hunter);
        ASSERT_NO_FATAL_FAILURE(Weaken(1, kFullHealth));
        ASSERT_TRUE(Wait(60));
    }
}

TEST_F(HunterAttacksTest, OnlyHuntersNearPeopleCost) {
    for (int i = 0; i < 300; ++i)
        Hunter("gloomstalker",
               kX + 60.0f + static_cast<float>(i % 20),
               kZ + static_cast<float>(i),
               0.0f,
               false);
    ASSERT_TRUE(Tick());
    EXPECT_EQ(session->Hunters()->considered(), 0u);
    Hunter("gloomstalker", kX, kZ - 6.0f, 0.0f, false);
    Hunter("gloomstalker", kX, kZ - 7.0f, 0.0f, false);
    ASSERT_TRUE(Tick());
    EXPECT_EQ(session->Hunters()->considered(), 2u);
    ASSERT_TRUE(Command("hunters.attack_players 0"));
    EXPECT_EQ(session->Hunters()->considered(), 0u);
}

TEST_F(HunterAttacksTest, TheRecordOfTheWorldIsChecked) {
    auto module = session->Hunters()->Module();
    ASSERT_EQ(module.components.size(), 1u);
    const auto& codec = module.components[0];
    std::string reason;
    const auto valid = [&](std::vector<Luminumbra::ComponentRecord> records) {
        return codec.validate(records, reason);
    };
    EXPECT_TRUE(valid({}));
    EXPECT_TRUE(valid({{5, "\1"}}));
    EXPECT_FALSE(valid({{0, "\1"}}));
    EXPECT_FALSE(valid({{5, "x"}}));
    std::vector<Luminumbra::ComponentRecord> many;
    for (std::uint64_t i = 1; i <= HunterAttacks::kMaxWatching + 1; ++i)
        many.push_back({i, "\1"});
    EXPECT_FALSE(valid(many));
}

// --- A long time beside a player ---

struct Living {
    std::size_t hunters = 0;
    std::size_t others = 0;
};

// The shipped world with its own animals, and a player who stays beside a hunter's ground.
struct LongRun {
    std::vector<Living> curve; // the start, then every tenth of the time
    std::size_t strikes = 0;
    std::size_t deaths = 0;
};

LongRun
RunBesidePlayer(Luminumbra::JobSystem& jobs, const std::string& root, bool attack, int ticks) {
    SessionPlayers players;
    std::vector<PlayerAvatar> avatars;
    auto session = Support::SessionBodyWorld(root, jobs, players, {}, WithItems);
    session->ConfigureOwnerContinuation(avatars, 0, false, false);
    const auto step = [&](std::vector<SessionEvent> events = {}) {
        SessionTickRecord record;
        record.tick = session->GetSimulationTickCount() + 1;
        record.events = std::move(events);
        if (!Support::AdvanceSession(*session, avatars, players, record))
            throw std::runtime_error("Tick failed");
    };
    step({Support::Arrival(1, Support::StandingEye(*session, 100.0f, 100.0f))});
    session->Hunters()->SetAttackPlayers(attack);
    auto& registry = session->GetRegistry();
    const auto alive = [&](entt::entity e) {
        const auto* mortal = registry.try_get<Comp::MortalComponent>(e);
        return !registry.get<Comp::CreatureComponent>(e).eaten && !(mortal && mortal->dead);
    };
    const auto count = [&] {
        Living now;
        for (const auto e : registry.view<Comp::CreatureComponent>()) {
            const auto* kind = session->GetSpeciesTable()->Find(
                registry.get<Comp::CreatureComponent>(e).species_id);
            if (alive(e))
                ++(kind && kind->attack ? now.hunters : now.others);
        }
        return now;
    };
    LongRun run;
    for (int i = 0; i < 30; ++i)
        step();
    // Bring the hunters that live here to the player, so that they meet it often.
    const auto& at = avatars[0].position;
    int moved = 0;
    for (const auto e : registry.view<Comp::CreatureComponent>()) {
        const auto* kind =
            session->GetSpeciesTable()->Find(registry.get<Comp::CreatureComponent>(e).species_id);
        if (!kind || !kind->attack || moved == 3)
            continue;
        const float x = at.x + 9.0f + 4.0f * static_cast<float>(moved++);
        registry.get<Comp::TransformComponent>(e).position =
            Vec3{x, session->GetWorldSystem()->GetTerrainHeightAt(x, at.z), at.z};
    }
    run.curve.push_back(count());
    std::uint32_t health = kFullHealth;
    const auto id = SessionBodyKey(1).id;
    for (int i = 1; i <= ticks; ++i) {
        step();
        const auto& own = session->Health()->Find(id)->health;
        if (own.health < health && own.last == HurtBy::Creature) {
            ++run.strikes;
            run.deaths += own.down() ? 1U : 0U;
        }
        health = own.health;
        if (i % (ticks / 10) == 0)
            run.curve.push_back(count());
    }
    return run;
}

TEST(HunterPopulation, AttackingPlayersNeitherWipesHuntersOutNorMultipliesThem) {
    const Support::HeadlessRoot root;
    WithAnimals(root, true);
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    // LUMINUMBRA_LONG_POPULATION=1 runs two hours instead of ten minutes.
    const int ticks = std::getenv("LUMINUMBRA_LONG_POPULATION") != nullptr ? 216'000 : 18'000;
    std::array<LongRun, 2> runs;
    for (const bool attack : {false, true}) {
        auto& run = runs[attack ? 1 : 0];
        run = RunBesidePlayer(jobs, root.root_string(), attack, ticks);
        std::printf("attack %d: %zu strikes, %zu deaths; hunters/others",
                    attack ? 1 : 0,
                    run.strikes,
                    run.deaths);
        for (const auto& now : run.curve)
            std::printf(" %zu/%zu", now.hunters, now.others);
        std::printf("\n");
        const auto first = run.curve.front();
        ASSERT_GT(first.hunters, 0u);
        ASSERT_GT(first.others, 0u);
        for (const auto& now : run.curve) {
            EXPECT_GE(now.hunters * 2, first.hunters);
            EXPECT_LE(now.hunters, first.hunters * 2);
            EXPECT_GE(now.others * 2, first.others);
            EXPECT_LE(now.others, first.others * 2);
        }
    }
    EXPECT_EQ(runs[0].strikes, 0u);
    EXPECT_GT(runs[1].strikes, 0u) << "the run shows nothing if they never meet";
}

} // namespace
