// Hunting animals that warn and attack people, in the running world of a session.

#include "../support/OptionalValue.h"
#include "../support/SessionBodyWorld.h"

#include "luminumbra_common/ai/CreaturePersistence.h"
#include "luminumbra_common/ai/CreatureSpeciesRegistry.h"
#include "luminumbra_common/ai/CreatureTickAdmission.h"
#include "luminumbra_common/ai/CreatureWounds.h"
#include "luminumbra_common/ai/DistantPolicy.h"
#include "luminumbra_common/components/MortalComponents.h"
#include "luminumbra_common/game/ItemCatalogue.h"
#include "luminumbra_common/game/RuntimeCheckpoint.h"
#include "luminumbra_common/game/SessionInput.h"
#include "luminumbra_common/persistence/CreatedWorldArtifacts.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/world/BodyHealth.h"
#include "luminumbra_common/world/Hearths.h"
#include "luminumbra_common/world/HunterAttacks.h"
#include "luminumbra_common/world/SceneSolids.h"
#include "luminumbra_common/world/SessionAction.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <utility>
#include <variant>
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

// The session registry hands out positions read-only. Moving one announces the change.
void MoveTo(SessionRegistry& registry, entt::entity entity, const Vec3& at) {
    registry.patch<Comp::TransformComponent>(entity,
                                             [&](auto& transform) { transform.position = at; });
}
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
    entt::entity ControlledHunter(const char* species, float x, float z, float hunger = 1.0f) {
        const auto hunter = Hunter(species, x, z, hunger, false);
        auto& registry = session->GetRegistry();
        registry.emplace<Comp::CreatureControllerComponent>(hunter, true);
        registry.emplace<Comp::CreatureLocomotionStateComponent>(hunter).grounded = true;
        auto& genome = registry.emplace<Comp::CreatureGenomeComponent>(hunter);
        genome.age_ticks = session->GetReproductionTuning().maturity_ticks;
        genome.move_speed = 4.5f;
        registry.get<Comp::CreatureComponent>(hunter).move_speed = genome.move_speed;
        if (!session->AdmitCreature(hunter))
            throw std::runtime_error("Controlled hunter refused");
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
            if (verb == body::verbs::kMelee)
                edge.sector = 1;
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

    // Run just the decision phase to vary residency or admission with identical body state.
    void DecideNext(std::uint64_t elapsed = 1) {
        const auto module = session->Hunters()->Module();
        const auto& task = module.tasks.front();
        ASSERT_EQ(task.id, "hunters.decide");
        Luminumbra::ModuleRegistry modules;
        task.run(task.state,
                 {.session = *session,
                  .registry = session->GetRegistry(),
                  .tick = session->GetSimulationTickCount() + elapsed,
                  .module = HunterAttacks::kModule,
                  .modules = modules});
    }

    unsigned StrikeWait() const {
        const auto module = session->Hunters()->Module();
        const auto& waits = module.components.at(1);
        std::vector<Luminumbra::ComponentRecord> records;
        EXPECT_TRUE(waits.encode(waits.state, session->GetRegistry(), records));
        if (records.empty())
            return 0;
        EXPECT_EQ(records.size(), 1u);
        EXPECT_EQ(records.front().entity, Key(1).id);
        return static_cast<unsigned char>(records.front().bytes.at(4));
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

TEST_F(HunterAttacksTest, ASecondStrikeNeedsANewFullWarningAndWindUp) {
    const auto hunter = Hunter("gloomstalker", kX, kZ - 1.3f, 1.0f);
    const auto params = Params(hunter);
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::Recover); }));
    const auto first = ThreatOf(hunter)->strike_tick;
    const auto chase = ThreatOf(hunter)->chase_tick;
    const auto hurt = Health(1).health;
    ASSERT_LT(hurt, kFullHealth);
    ASSERT_EQ(StrikeWait(), kT.strike_gap_ticks);
    ASSERT_TRUE(Wait(static_cast<int>(params.recover_ticks)));
    for (const auto stage : {Stage::Warn, Stage::WindUp}) {
        const auto duration = stage == Stage::Warn ? params.warn_ticks : params.windup_ticks;
        for (std::uint32_t i = 0; i < duration; ++i) {
            ASSERT_TRUE(In(hunter, stage)) << i;
            EXPECT_EQ(ThreatOf(hunter)->strike_tick, first);
            EXPECT_EQ(ThreatOf(hunter)->chase_tick, chase);
            EXPECT_GE(Health(1).health, hurt);
            ASSERT_TRUE(Tick());
        }
    }
    ASSERT_TRUE(In(hunter, Stage::Recover));
    EXPECT_EQ(ThreatOf(hunter)->strike_tick, session->GetSimulationTickCount());
    EXPECT_LT(Health(1).health, hurt);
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

TEST_F(HunterAttacksTest, SteppingOutOfReachOnTheStrikeTickAvoidsTheHit) {
    const auto hunter = Bold();
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::WindUp); }));
    const auto params = Params(hunter);
    ASSERT_TRUE(Wait(static_cast<int>(params.windup_ticks) - 1));
    const auto at = State(1).position_mm;
    session->GetRegistry().patch<Comp::TransformComponent>(hunter, [&](auto& transform) {
        transform.position.x = static_cast<float>(at[0]) / 1000.0f;
        transform.position.z = static_cast<float>(at[2] - params.reach_mm) / 1000.0f;
    });
    ASSERT_EQ(std::llround(Away(hunter) * 1000.0), params.reach_mm);
    ASSERT_TRUE(Walk(0.0f, 1.0f));
    ASSERT_GT(State(1).position_mm[2], at[2]);
    EXPECT_EQ(StrikeWait(), kT.strike_gap_ticks);
    ASSERT_TRUE(In(hunter, Stage::Recover));
    EXPECT_EQ(Health(1).health, kFullHealth);
}

TEST_F(HunterAttacksTest, CrossingTheEdgeOfTheConeOnTheStrikeTickAvoidsTheHit) {
    const auto x = static_cast<float>(State(1).position_mm[0]) / 1000.0f;
    const auto hunter = Hunter("gloomstalker", x, kZ - 1.5f, 1.0f);
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::WindUp); }));
    ASSERT_TRUE(Wait(static_cast<int>(Params(hunter).windup_ticks) - 1));
    ASSERT_EQ(ThreatOf(hunter)->aim_x_mm, 0);
    ASSERT_GT(ThreatOf(hunter)->aim_z_mm, 0);
    const auto at = State(1).position_mm;
    session->GetRegistry().patch<Comp::TransformComponent>(hunter, [&](auto& transform) {
        transform.position.x = static_cast<float>(at[0] - 1000) / 1000.0f;
        transform.position.z = static_cast<float>(at[2] - 1000) / 1000.0f;
    });
    ASSERT_TRUE(Walk(1.0f, 0.0f));
    ASSERT_GT(State(1).position_mm[0] - at[0], State(1).position_mm[2] - at[2]);
    ASSERT_LT(Away(hunter) * 1000.0, Params(hunter).reach_mm);
    ASSERT_TRUE(In(hunter, Stage::Recover));
    EXPECT_EQ(Health(1).health, kFullHealth);
}

TEST_F(HunterAttacksTest, HeightLimitsNoticeAndContactAtTheEndOfTheStep) {
    const auto hunter = Hunter("gloomstalker", kX, kZ - 1.5f, 1.0f);
    const auto above = [&](std::int64_t mm) {
        session->GetRegistry().patch<Comp::TransformComponent>(hunter, [&](auto& transform) {
            transform.position.y = static_cast<float>(State(1).position_mm[1] + mm) / 1000.0f;
        });
    };
    above(kT.notice_height_mm + 1);
    ASSERT_TRUE(Tick());
    EXPECT_FALSE(ThreatOf(hunter));
    above(kT.notice_height_mm);
    ASSERT_TRUE(Tick());
    ASSERT_TRUE(In(hunter, Stage::Warn));
    above(0);
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::WindUp); }));
    ASSERT_TRUE(Wait(static_cast<int>(Params(hunter).windup_ticks) - 1));
    bool raised = false;
    GameSession::BodyTickHooks hooks;
    hooks.before = [&](std::uint64_t tick) {
        ASSERT_TRUE(In(hunter, Stage::Recover));
        ASSERT_EQ(ThreatOf(hunter)->since, tick);
        EXPECT_EQ(ThreatOf(hunter)->strike_tick, 0u);
        EXPECT_EQ(StrikeWait(), 0u);
        above(kT.strike_height_mm + 1);
        raised = true;
    };
    session->SetBodyTickHooks(std::move(hooks));
    ASSERT_TRUE(Tick());
    session->SetBodyTickHooks({});
    ASSERT_TRUE(raised);
    EXPECT_EQ(Health(1).health, kFullHealth);
}

TEST_F(HunterAttacksTest, AHunterKilledBeforeBodyContactCannotFinishTheStrike) {
    const auto hunter = Bold();
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::WindUp); }));
    ASSERT_TRUE(Wait(static_cast<int>(Params(hunter).windup_ticks) - 1));
    bool killed = false;
    GameSession::BodyTickHooks hooks;
    hooks.before = [&](std::uint64_t tick) {
        ASSERT_TRUE(In(hunter, Stage::Recover));
        ASSERT_EQ(ThreatOf(hunter)->since, tick);
        EXPECT_EQ(ThreatOf(hunter)->strike_tick, 0u);
        EXPECT_EQ(StrikeWait(), 0u);
        ASSERT_EQ(luminumbra::ai::HurtCreature(session->GetRegistry(),
                                               hunter,
                                               100'000,
                                               {kX, kZ},
                                               tick,
                                               session->GetSpeciesTable()),
                  luminumbra::ai::CreatureHurt::Killed);
        killed = true;
    };
    session->SetBodyTickHooks(std::move(hooks));
    ASSERT_TRUE(Tick());
    session->SetBodyTickHooks({});
    ASSERT_TRUE(killed);
    EXPECT_EQ(StrikeWait(), 0u);
    EXPECT_EQ(Health(1).health, kFullHealth);
}

TEST_F(HunterAttacksTest, ARefusedStrikeCannotStartThePause) {
    const auto hunter = Bold();
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::WindUp); }));
    ASSERT_TRUE(Wait(static_cast<int>(Params(hunter).windup_ticks) - 1));
    // Reserve this pair first. StrikeAvatar refuses a second entry for the same pair.
    bool resolved = false;
    luminumbra::game::CreatureStrike other;
    other.creature = luminumbra::ai::CreatureId(session->GetRegistry(), hunter);
    other.target = Key(1);
    other.mass_g = 1;
    other.closing_mm_s = 1;
    other.resolve = [&](const body::BodyState&, std::span<const body::BodyImpact>) {
        resolved = true;
        return std::optional<luminumbra::game::CreatureContact>{};
    };
    ASSERT_TRUE(session->StrikeAvatar(other));
    ASSERT_TRUE(Tick());
    ASSERT_TRUE(resolved);
    ASSERT_TRUE(In(hunter, Stage::Recover));
    EXPECT_EQ(ThreatOf(hunter)->strike_tick, 0u);
    EXPECT_EQ(StrikeWait(), 0u);
    EXPECT_EQ(Health(1).health, kFullHealth);
}

TEST_F(HunterAttacksTest, MortalityAndFreshWoundsInterruptContactWithoutAHandImpact) {
    auto& registry = session->GetRegistry();
    for (const bool died : {false, true}) {
        const auto hunter = Bold();
        ASSERT_TRUE(Until([&] { return In(hunter, Stage::WindUp); }));
        ASSERT_TRUE(Wait(static_cast<int>(Params(hunter).windup_ticks) - 1));
        bool interrupted = false;
        GameSession::BodyTickHooks hooks;
        hooks.before = [&](std::uint64_t tick) {
            ASSERT_TRUE(In(hunter, Stage::Recover));
            if (died) {
                registry.get_or_emplace<Comp::MortalComponent>(hunter).dead = 1;
            } else {
                ASSERT_EQ(luminumbra::ai::HurtCreature(
                              registry, hunter, 1, {kX, kZ}, tick, session->GetSpeciesTable()),
                          luminumbra::ai::CreatureHurt::Wounded);
            }
            ASSERT_FALSE(registry.get<Comp::CreatureComponent>(hunter).eaten);
            interrupted = true;
        };
        session->SetBodyTickHooks(std::move(hooks));
        ASSERT_TRUE(Tick());
        session->SetBodyTickHooks({});
        ASSERT_TRUE(interrupted);
        EXPECT_TRUE(session->BodyCombat().impacts.empty());
        EXPECT_EQ(Health(1).health, kFullHealth);
        EXPECT_EQ(StrikeWait(), 0u);
        registry.destroy(hunter);
    }
}

TEST_F(HunterAttacksTest, AHandBlowOnTheContactTickInterruptsTheHunterBeforeWoundsAreApplied) {
    auto& registry = session->GetRegistry();
    const auto approach = [&] {
        return Hunter("gloomstalker", kX, kZ + 1.0f, 1.0f);
    };
    // Measure first contact with the equipped hand and the same stance and target.
    const auto first = approach();
    ASSERT_TRUE(Until([&] { return In(first, Stage::Warn); }));
    const auto start = session->GetSimulationTickCount();
    ASSERT_TRUE(Hold(body::verbs::kMelee));
    ASSERT_TRUE(Until([&] { return !session->BodyCombat().impacts.empty(); }, 30));
    const auto swing = session->GetSimulationTickCount() - start;
    ASSERT_TRUE(registry.all_of<Comp::CreatureWoundComponent>(first));
    ASSERT_TRUE(Tick());
    ASSERT_TRUE(In(first, Stage::Leave));
    registry.destroy(first);
    ASSERT_TRUE(Wait(60));

    const auto hunter = approach();
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::Warn); }));
    const auto params = Params(hunter);
    const auto delay = params.warn_ticks + params.windup_ticks;
    const auto contact = ThreatOf(hunter)->since + delay;
    ASSERT_LE(swing, delay);
    ASSERT_TRUE(Wait(static_cast<int>(delay - swing)));
    if (swing > 1) {
        ASSERT_TRUE(Hold(body::verbs::kMelee));
        ASSERT_TRUE(Wait(static_cast<int>(swing) - 2));
    }
    ASSERT_TRUE(In(hunter, Stage::WindUp));
    ASSERT_EQ(ThreatOf(hunter)->since + params.windup_ticks, contact);
    ASSERT_TRUE(Hold(swing == 1 ? body::verbs::kMelee : 0));
    ASSERT_EQ(session->GetSimulationTickCount(), contact);
    ASSERT_TRUE(In(hunter, Stage::Recover));
    EXPECT_EQ(ThreatOf(hunter)->since, contact);
    EXPECT_EQ(ThreatOf(hunter)->strike_tick, 0u);
    const auto& hits = session->BodyCombat().impacts;
    ASSERT_EQ(hits.size(), 1u);
    EXPECT_EQ(hits.front().tick, contact);
    EXPECT_EQ(hits.front().id.action.key, Key(1));
    EXPECT_EQ(hits.front().id.target.kind, body::BodyKind::Creature);
    EXPECT_EQ(hits.front().id.target.id, luminumbra::ai::CreatureId(registry, hunter));
    EXPECT_GT(hits.front().damage, 0u);
    ASSERT_TRUE(registry.all_of<Comp::CreatureWoundComponent>(hunter));
    EXPECT_FALSE(registry.get<Comp::CreatureComponent>(hunter).eaten);
    EXPECT_EQ(Health(1).health, kFullHealth);
    EXPECT_EQ(StrikeWait(), 0u);
    ASSERT_TRUE(Tick());
    EXPECT_TRUE(In(hunter, Stage::Leave));
    EXPECT_EQ(StrikeWait(), 0u);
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
        EXPECT_EQ(StrikeWait(), kT.strike_gap_ticks);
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
    const auto params = Support::Value(
        session->GetSpeciesTable()->Find(Comp::CreatureSpeciesId16("gloomstalker"))->attack);
    const luminumbra::ai::CreatureWoundRules rules{};
    // Advance past both flee and calm windows so only the minimum-health check suppresses notice.
    ASSERT_TRUE(Wait(static_cast<int>(rules.flee_ticks + params.calm_ticks)));
    const auto hunter = Bold();
    auto& registry = session->GetRegistry();
    registry.get<Comp::CreatureComponent>(hunter).move_speed = 0.0f;
    const auto now = session->GetSimulationTickCount();
    const std::uint64_t hit_tick = 1;
    const std::uint64_t final_weak_tick = now + 300;
    ASSERT_GE(now + 1, hit_tick + rules.flee_ticks + params.calm_ticks);
    const std::uint64_t healed_by_final =
        (final_weak_tick - hit_tick - rules.rest_ticks) * rules.heal_per_tick;
    ASSERT_LT(healed_by_final, params.min_health_ppm);
    auto& wound = registry.emplace<Comp::CreatureWoundComponent>(hunter);
    wound.hit_tick = hit_tick;
    wound.health = static_cast<std::uint32_t>(params.min_health_ppm - 1 - healed_by_final);
    ASSERT_LT(luminumbra::ai::CreatureHealthAt(wound, final_weak_tick), params.min_health_ppm);
    ASSERT_GE(luminumbra::ai::CreatureHealthAt(wound, final_weak_tick + 1), params.min_health_ppm);
    for (int i = 0; i < 300; ++i) {
        ASSERT_TRUE(Tick());
        ASSERT_FALSE(ThreatOf(hunter)) << i;
    }
    ASSERT_TRUE(Tick());
    EXPECT_TRUE(In(hunter, Stage::Warn));
}

TEST_F(HunterAttacksTest, AHitBeforeJoiningCancelsTheStrikeAndStartsOneFleeWindow) {
    const auto hunter = Bold();
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::WindUp); }));
    const auto params = Params(hunter);
    ASSERT_TRUE(Wait(static_cast<int>(params.windup_ticks) - 1));
    const auto hit = session->GetSimulationTickCount();
    ASSERT_EQ(hit + 1, ThreatOf(hunter)->since + params.windup_ticks);
    ASSERT_EQ(luminumbra::ai::HurtCreature(
                  session->GetRegistry(), hunter, 1, {kX, kZ}, hit, session->GetSpeciesTable()),
              luminumbra::ai::CreatureHurt::Wounded);
    ASSERT_NO_FATAL_FAILURE(Together(2));
    ASSERT_TRUE(In(hunter, Stage::Leave));
    EXPECT_EQ(Health(1).health, kFullHealth);
    const auto duration = luminumbra::ai::CreatureWoundRules{}.flee_ticks;
    EXPECT_EQ(ThreatOf(hunter)->until, hit + duration + params.calm_ticks);
    ASSERT_TRUE(Wait(static_cast<int>(duration)));
    ASSERT_TRUE(In(hunter, Stage::Leave));
    EXPECT_EQ(ThreatOf(hunter)->until, hit + duration + params.calm_ticks);
}

TEST_F(HunterAttacksTest, AHitAheadOfTheClockPreventsNoticeImmediately) {
    const auto hunter = Bold();
    auto& wound = session->GetRegistry().emplace<Comp::CreatureWoundComponent>(hunter);
    wound.health = 900'000;
    wound.hit_tick = session->GetSimulationTickCount() + 100;
    ASSERT_TRUE(Tick());
    EXPECT_FALSE(ThreatOf(hunter));
    EXPECT_EQ(wound.hit_tick, session->GetSimulationTickCount());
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

TEST_F(HunterAttacksTest, TheStrikeGapSurvivesTheHuntersDeathAndAJoin) {
    auto first = Hunter("gloomstalker", kX, kZ - 1.4f, 1.0f);
    auto second = Hunter("gloomstalker", kX, kZ + 1.4f, 1.0f);
    ASSERT_TRUE(Until([&] { return In(first, Stage::Recover) || In(second, Stage::Recover); }));
    if (In(second, Stage::Recover))
        std::swap(first, second);
    ASSERT_TRUE(In(second, Stage::Warn));
    const auto strike = ThreatOf(first)->strike_tick;
    ASSERT_EQ(strike, session->GetSimulationTickCount());
    auto& registry = session->GetRegistry();
    ASSERT_EQ(luminumbra::ai::HurtCreature(
                  registry, first, 100'000, {kX, kZ}, strike, session->GetSpeciesTable()),
              luminumbra::ai::CreatureHurt::Killed);
    ASSERT_TRUE(Tick());
    ASSERT_FALSE(ThreatOf(first));
    ASSERT_NO_FATAL_FAILURE(Together(static_cast<int>(kT.strike_gap_ticks) - 2));
    ASSERT_NE(ThreatOf(second), nullptr);
    EXPECT_EQ(ThreatOf(second)->strike_tick, 0u);
    ASSERT_TRUE(Until([&] { return In(second, Stage::Recover); }, 30));
    EXPECT_GE(ThreatOf(second)->strike_tick, strike + kT.strike_gap_ticks);
}

TEST_F(HunterAttacksTest, AStrikeSavedOnlyOnTheHunterRestoresThePlayersWait) {
    const auto hunter = Bold();
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::Recover); }));
    ASSERT_EQ(ThreatOf(hunter)->strike_tick, session->GetSimulationTickCount());
    auto& registry = session->GetRegistry();
    const auto module = session->Hunters()->Module();
    ASSERT_EQ(module.components.size(), 2u);
    const auto& waits = module.components[1];
    // As on loading a save with a threat and no separate wait records.
    waits.decode(waits.state, registry, {});
    ASSERT_TRUE(Tick());
    registry.destroy(hunter);
    ASSERT_TRUE(Tick());
    std::vector<Luminumbra::ComponentRecord> records;
    ASSERT_TRUE(waits.encode(waits.state, registry, records));
    ASSERT_EQ(records.size(), 1u);
    EXPECT_EQ(records.front().entity, Key(1).id);
    ASSERT_EQ(records.front().bytes.size(), 5u);
    EXPECT_EQ(static_cast<unsigned char>(records.front().bytes.back()), kT.strike_gap_ticks - 2);
}

TEST_F(HunterAttacksTest, AThawedWindUpWithThePlayerStillInReachBreaksOff) {
    const auto hunter = Bold();
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::WindUp); }));
    const auto windup = Params(hunter).windup_ticks;
    auto& registry = session->GetRegistry();
    auto& admission = registry.ctx().get<luminumbra::ai::CreatureTickAdmission>();
    const auto seen = ThreatOf(hunter)->seen_tick;
    admission.Forget(hunter);
    admission.DeferNewborn(hunter);
    ASSERT_NO_FATAL_FAILURE(DecideNext());
    ASSERT_TRUE(In(hunter, Stage::WindUp));
    EXPECT_EQ(ThreatOf(hunter)->seen_tick, seen);
    admission.Forget(hunter);
    ASSERT_TRUE(admission.Allows(hunter));
    ASSERT_NO_FATAL_FAILURE(DecideNext(windup));
    ASSERT_TRUE(In(hunter, Stage::Leave));
    EXPECT_EQ(ThreatOf(hunter)->strike_tick, 0u);
    EXPECT_EQ(StrikeWait(), 0u);
}

TEST_F(HunterAttacksTest, ADemotedHunterLeavesWithoutSteering) {
    const auto hunter = Bold();
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::Close); }));
    auto& registry = session->GetRegistry();
    registry.get<Comp::CreatureCoarseComponent>(hunter).tier = Comp::CreatureTier::Coarse;
    ASSERT_NO_FATAL_FAILURE(DecideNext());
    ASSERT_TRUE(In(hunter, Stage::Leave));
    EXPECT_FALSE(ThreatOf(hunter)->steers);
    EXPECT_EQ(ThreatOf(hunter)->go_z, 0.0f);
}

TEST_F(HunterAttacksTest, AStrikeOnASuspendedOwnerStillProtectsThePlayer) {
    const auto hunter = Bold();
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::Recover); }));
    const auto seen = ThreatOf(hunter)->seen_tick;
    auto& registry = session->GetRegistry();
    auto& admission = registry.ctx().get<luminumbra::ai::CreatureTickAdmission>();
    admission.Forget(hunter);
    admission.DeferNewborn(hunter);
    ASSERT_FALSE(admission.Allows(hunter) || admission.AllowsCoarse(hunter));
    const auto module = session->Hunters()->Module();
    const auto& waits = module.components.at(1);
    waits.decode(waits.state, registry, {});
    ASSERT_EQ(StrikeWait(), 0u);
    ASSERT_NO_FATAL_FAILURE(DecideNext());
    ASSERT_TRUE(In(hunter, Stage::Recover));
    EXPECT_EQ(ThreatOf(hunter)->seen_tick, seen);
    EXPECT_EQ(StrikeWait(), kT.strike_gap_ticks - 1);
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
    const auto nearby = Hunter("gloomstalker",
                               static_cast<float>(at[0]) / 1000.0f,
                               static_cast<float>(at[2]) / 1000.0f - 5.0f,
                               1.0f);
    const auto from = Away(nearby);
    for (int i = 0; i < 120; ++i) {
        ASSERT_TRUE(Tick());
        ASSERT_FALSE(Attacks(nearby) || In(nearby, Stage::Warn)) << i;
    }
    EXPECT_GT(Away(nearby), from + 2.0);
}

TEST_F(HunterAttacksTest, AFractionalBodyIdCannotPutSomeoneInAFreeCamera) {
    ASSERT_TRUE(Command("hunters.watching 1.9 1"));
    EXPECT_FALSE(session->Hunters()->watching(1));
    ASSERT_TRUE(Command("hunters.watching 1 1"));
    EXPECT_TRUE(session->Hunters()->watching(1));
}

TEST_F(HunterAttacksTest, CrouchingAndLyingDownShortenTheNoticeRange) {
    const auto closer = Hunter("gloomstalker", kX, kZ - 4.0f);
    const auto farther = Hunter("gloomstalker", kX, kZ - 8.0f);
    const auto posture = [&](std::uint8_t value) {
        auto* entry = session->BodyRoster().Find(Key(1));
        if (!entry)
            return false;
        auto state = entry->ledger.state();
        state.posture = value;
        entry->ledger = body::IntentLedger(state);
        return Tick();
    };
    ASSERT_TRUE(posture(2));
    EXPECT_FALSE(ThreatOf(closer));
    EXPECT_FALSE(ThreatOf(farther));
    ASSERT_TRUE(posture(1));
    EXPECT_TRUE(In(closer, Stage::Warn));
    EXPECT_FALSE(ThreatOf(farther));
    ASSERT_TRUE(posture(0));
    EXPECT_TRUE(In(farther, Stage::Warn));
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
    const auto hunter = Bold();
    ASSERT_TRUE(Tick());
    ASSERT_TRUE(In(hunter, Stage::Warn)) << "An unlit hearth gives no protection";
    ASSERT_TRUE(Command("hearth.light 1"));
    ASSERT_TRUE(Wait(30));
    const auto newcomer = Bold();
    for (int i = 0; i < 300; ++i) {
        ASSERT_TRUE(Tick());
        ASSERT_FALSE(Attacks(hunter) || In(hunter, Stage::Warn)) << i;
        ASSERT_FALSE(ThreatOf(newcomer)) << i;
    }
}

TEST_F(HunterAttacksTest, EnteringHearthProtectionOnTheContactTickInterruptsTheStrike) {
    const auto start = State(1).position_mm;
    const float px = static_cast<float>(start[0]) / 1000.0f;
    const float pz = static_cast<float>(start[2]) / 1000.0f;
    // 5 mm outside the 10 m radius so a single walk tick (~20 mm) crosses inside protection.
    const float fire_z = pz + static_cast<float>(kT.fire_mm) / 1000.0f + 0.005f;
    const float fire_y = session->GetWorldSystem()->GetTerrainHeightAt(px, fire_z);
    ASSERT_TRUE(Command("hearth.place " + std::to_string(px) + ' ' + std::to_string(fire_y) + ' ' +
                        std::to_string(fire_z) + " 0 8"));
    for (int i = 0; i < 3; ++i)
        ASSERT_TRUE(Command("hearth.add 1"));
    ASSERT_TRUE(Command("hearth.light 1"));
    ASSERT_TRUE(Wait(30));
    ASSERT_EQ(session->PlacedHearths().size(), 1u);
    const auto hearth = session->PlacedHearths().front();
    ASSERT_NE(Hearths::Rules().Read(hearth.bed).heat_milli, 0);
    const auto dist_to_fire = [&](std::int64_t x, std::int64_t z) {
        return std::hypot(static_cast<double>(x - hearth.position_mm[0]),
                          static_cast<double>(z - hearth.position_mm[2]));
    };

    // Player starts just outside the 10 m hearth radius and steps inside on the contact tick
    // while staying within reach and directly ahead of the hunter's fixed aim.
    const auto hunter = Hunter("gloomstalker", px, pz - 1.3f, 1.0f);
    const auto params = Params(hunter);
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::WindUp); }));
    ASSERT_TRUE(Wait(static_cast<int>(params.windup_ticks) - 1));
    ASSERT_EQ(ThreatOf(hunter)->aim_x_mm, 0);
    ASSERT_GT(ThreatOf(hunter)->aim_z_mm, 0);
    ASSERT_GE(dist_to_fire(State(1).position_mm[0], State(1).position_mm[2]),
              static_cast<double>(kT.fire_mm));

    ASSERT_TRUE(Walk(0.0f, 1.0f));
    ASSERT_LT(dist_to_fire(State(1).position_mm[0], State(1).position_mm[2]),
              static_cast<double>(kT.fire_mm));
    ASSERT_LT(Away(hunter) * 1000.0, static_cast<double>(params.reach_mm));
    ASSERT_TRUE(In(hunter, Stage::Recover));
    EXPECT_EQ(Health(1).health, kFullHealth);
    EXPECT_TRUE(session->BodyCombat().impacts.empty());
    EXPECT_EQ(ThreatOf(hunter)->strike_tick, 0u);
    EXPECT_EQ(StrikeWait(), 0u);
    ASSERT_TRUE(Tick());
    EXPECT_TRUE(In(hunter, Stage::Leave));
    session->GetRegistry().destroy(hunter);

    // A hunter that enters hearth protection on the contact tick is interrupted too,
    // even while the player remains outside the 10 m boundary and inside reach and cone.
    for (int i = 0; i < 30 && dist_to_fire(State(1).position_mm[0], State(1).position_mm[2]) <
                                  static_cast<double>(kT.fire_mm);
         ++i)
        ASSERT_TRUE(Walk(0.0f, -1.0f));
    ASSERT_TRUE(Wait(10));
    const auto p2 = State(1).position_mm;
    ASSERT_GE(dist_to_fire(p2[0], p2[2]), static_cast<double>(kT.fire_mm));
    const float p2x = static_cast<float>(p2[0]) / 1000.0f;
    const float p2z = static_cast<float>(p2[2]) / 1000.0f;
    const auto second = Hunter("gloomstalker", p2x - 1.3f, p2z, 1.0f);
    ASSERT_TRUE(Until([&] { return In(second, Stage::WindUp); }));
    ASSERT_TRUE(Wait(static_cast<int>(params.windup_ticks) - 1));
    bool moved_into_fire = false;
    GameSession::BodyTickHooks hooks;
    hooks.before = [&](std::uint64_t) {
        ASSERT_TRUE(In(second, Stage::Recover));
        Vec3 pos{};
        pos.x = p2x - 0.8f;
        pos.z = static_cast<float>(hearth.position_mm[2] - kT.fire_mm + 350) / 1000.0f;
        pos.y = session->GetWorldSystem()->GetTerrainHeightAt(pos.x, pos.z);
        session->GetRegistry().patch<Comp::TransformComponent>(
            second, [&](auto& transform) { transform.position = pos; });
        const auto hx = std::llround(static_cast<double>(pos.x) * 1000.0);
        const auto hz = std::llround(static_cast<double>(pos.z) * 1000.0);
        ASSERT_LT(dist_to_fire(hx, hz), static_cast<double>(kT.fire_mm));
        ASSERT_LT(std::abs(p2[2] - hz), p2[0] - hx);
        ASSERT_LT(Away(second) * 1000.0, static_cast<double>(params.reach_mm));
        moved_into_fire = true;
    };
    session->SetBodyTickHooks(std::move(hooks));
    ASSERT_TRUE(Tick());
    session->SetBodyTickHooks({});
    ASSERT_TRUE(moved_into_fire);
    EXPECT_EQ(Health(1).health, kFullHealth);
    EXPECT_TRUE(session->BodyCombat().impacts.empty());
    EXPECT_EQ(ThreatOf(second)->strike_tick, 0u);
    EXPECT_EQ(StrikeWait(), 0u);
}

// --- What it cannot reach ---

TEST_F(HunterAttacksTest, StreamingWaterAndChangingThePublishedHorizonCannotChangeTheDecision) {
    const auto hunter = Bold();
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::Close); }));
    auto& registry = session->GetRegistry();
    const auto original = registry.get<Threat>(hunter);
    const auto feet = registry.get<Comp::TransformComponent>(hunter).position;
    auto* world = session->GetWorldSystem();
    const float z = feet.z + static_cast<float>(kT.step_m);
    const auto coords = world->world_to_chunk_coords({feet.x, 0, z});
    auto column = world->find_streamed_chunk(coords);
    if (!column) {
        column = std::make_shared<Luminumbra::Chunk>(coords);
        ASSERT_TRUE(world->adopt_streamed_chunk(column));
    }
    column->has_water_sim.store(false);
    ASSERT_NO_FATAL_FAILURE(DecideNext());
    ASSERT_TRUE(In(hunter, Stage::Close));
    const auto dry = registry.get<Threat>(hunter);
    ASSERT_GT(dry.go_z, 0.9f);

    column->current_water_resolution.store(2);
    const auto bed = static_cast<std::int32_t>(std::lround(feet.y * 1000.0f)) - 500;
    column->water_bed_mm.assign(4, bed);
    column->water_depth_mm.assign(4, 4000);
    column->has_water_sim.store(true);
    const auto resident = world->ResidentWaterAt(feet.x, z);
    if (!resident)
        FAIL() << "expected resident water in the flooded column";
    ASSERT_EQ(resident->level_mm, bed + 4000);
    for (const bool publish : {true, false}) {
        registry.get<Threat>(hunter) = original;
        if (!publish)
            session->GetPhysicsSystem()->clear_simulation_collisions();
        ASSERT_NO_FATAL_FAILURE(DecideNext());
        ASSERT_TRUE(In(hunter, Stage::Close));
        const auto& wet = registry.get<Threat>(hunter);
        EXPECT_EQ(wet.steers, dry.steers);
        EXPECT_EQ(wet.go_x, dry.go_x);
        EXPECT_EQ(wet.go_z, dry.go_z);
    }
}

TEST_F(HunterAttacksTest, OnlyAnEditBetweenHunterAndPlayerBreaksTheWarning) {
    namespace Commands = Luminumbra::Commands;
    Commands::Definition fill;
    fill.name = "brush.fill";
    fill.description = "Raise a mound across the line of sight";
    fill.arguments = {{"offset", Commands::ArgumentType::Float, false, {}, -64, 64}};
    fill.authority = Commands::Authority::Authoritative;
    fill.state = session.get();
    fill.execute = [](void* opaque, const Commands::Invocation& invocation) {
        auto& game = *static_cast<GameSession*>(opaque);
        const float x = kX + std::get<float>(invocation.arguments.front());
        constexpr float z = kZ - 3.0f;
        const float y = game.GetWorldSystem()->GetTerrainHeightAt(x, z);
        const bool changed = game.EditTerrain({x, y + 0.8f, z}, 1.6f, true);
        // An edit normally refreshes the solver immediately. Exercise an unpublished view too.
        if (x != kX)
            game.GetPhysicsSystem()->clear_simulation_collisions();
        return Commands::Result{changed ? Commands::Status::Ok : Commands::Status::Failed, {}};
    };
    SessionModule module;
    module.commands.push_back(std::move(fill));
    ASSERT_EQ(session->RegisterModule("brush", std::move(module)), SessionModuleResult::Ok);
    const auto hunter = Hunter("gloomstalker", kX, kZ - 6.0f, 1.0f);
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::Warn); }));
    const auto since = ThreatOf(hunter)->since;
    const auto* world = session->GetWorldSystem();
    const auto revision = world->collision_edit_revision();
    ASSERT_TRUE(Command("brush.fill 40"));
    ASSERT_GT(world->collision_edit_revision(), revision);
    ASSERT_TRUE(In(hunter, Stage::Warn));
    EXPECT_EQ(ThreatOf(hunter)->since, since);
    const auto at = session->GetRegistry().get<Comp::TransformComponent>(hunter).position;
    const Vec3 from = at + Vec3(0, 0.7f, 0);
    const Vec3 to{kX, static_cast<float>(State(1).position_mm[1]) / 1000.0f + 1.0f, kZ};
    auto* physics = session->GetPhysicsSystem();
    ASSERT_FALSE(physics->authority_hit(from, to));
    ASSERT_TRUE(Command("brush.fill 0"));
    EXPECT_FALSE(ThreatOf(hunter));
    EXPECT_TRUE(physics->authority_hit(from, to));
    EXPECT_TRUE(physics->world_blocks(from, to));
}

TEST(HunterRules, UnstreamedTerrainStillBlocksSightWithRegionsOff) {
    Support::HeadlessRoot root;
    WithAnimals(root, false);
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    GameSession game;
    game.SetRootPath(root.root_string());
    game.SetJobSystem(&jobs);
    game.SetActiveRegionsEnabled(false);
    WithItems(game);
    ASSERT_TRUE(game.CreateTransientWorld("Hunters", "1337", "default"));
    const auto* physics = game.GetPhysicsSystem();
    ASSERT_NE(physics, nullptr);
    ASSERT_FALSE(physics->simulation_collisions_enabled());
    const float y = game.GetWorldSystem()->GetTerrainHeightAt(1001, 1001);
    const Vec3 from{1001, y + 4, 1001}, to{1001, y - 4, 1001};
    ASSERT_FALSE(physics->world_blocks(from, to));
    const auto hit = physics->simulation_hit(from, to);
    if (!hit)
        FAIL() << "the ray missed the unstreamed terrain";
    EXPECT_NEAR(*hit, 0.5f, 0.05f);
    EXPECT_FALSE(physics->simulation_hit(from, from + Vec3(1, 0, 0)));
}

TEST_F(HunterAttacksTest, APostInsideStrikeRangeRequiresASidestepBeforeWindUp) {
    const auto hunter = Bold();
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::Close); }));
    const Vec3 feet{kX, session->GetWorldSystem()->GetTerrainHeightAt(kX, kZ - 1), kZ - 1};
    MoveTo(session->GetRegistry(), hunter, feet);
    body::SolidDescriptor post;
    post.key = {76, 1, 1};
    post.center = feet + Vec3(0, 0.7f, 0.4f);
    post.half_extents = {0.12f, 1.0f, 0.08f};
    ASSERT_TRUE(session->GetPhysicsSystem()->register_collision_solid(post));
    ASSERT_TRUE(Tick());
    ASSERT_TRUE(In(hunter, Stage::Close));
    EXPECT_GT(std::abs(ThreatOf(hunter)->go_x), 0.5f);
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::WindUp); }, static_cast<int>(kT.stuck_ticks)));
    const auto& moved = session->GetRegistry().get<Comp::TransformComponent>(hunter).position;
    EXPECT_GT(std::abs(moved.x - kX), post.half_extents.x);
}

TEST_F(HunterAttacksTest, AWalkableCeilingAndALowLedgeAllowForwardProgress) {
    const auto hunter = Bold();
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::Close); }));
    auto* physics = session->GetPhysicsSystem();
    const auto& feet = session->GetRegistry().get<Comp::TransformComponent>(hunter).position;
    body::SolidDescriptor slab;
    slab.key = {75, 1, 1};
    slab.half_extents = {1.0f, 0.1f, 1.0f};
    // Ceilings above the real 2.6 m capsule and a 0.4 m step ledge allow forward progress.
    for (const float height : {2.9f, 2.8f, 0.3f}) {
        SCOPED_TRACE(height);
        slab.center = feet + Vec3(0, height, height < 0.5f ? 1.3f : 0.3f);
        ASSERT_TRUE(physics->register_collision_solid(slab));
        const auto z = feet.z;
        ASSERT_TRUE(Tick());
        ASSERT_TRUE(In(hunter, Stage::Close));
        EXPECT_GT(ThreatOf(hunter)->go_z, 0.9f);
        EXPECT_GT(feet.z, z);
        physics->remove_collision_solid(slab.key);
    }
    // Low ceilings that clear 0.7 m but cannot accommodate the 2.6 m capsule block straight
    // progress.
    std::uint64_t elapsed = 1;
    for (const float height : {2.4f, 1.0f, 0.9f}) {
        SCOPED_TRACE(height);
        slab.center = feet + Vec3(0, height, 0.3f);
        ASSERT_TRUE(physics->register_collision_solid(slab));
        ASSERT_NO_FATAL_FAILURE(DecideNext(elapsed++));
        ASSERT_TRUE(In(hunter, Stage::Close));
        EXPECT_LE(ThreatOf(hunter)->go_z, 0.0f);
        physics->remove_collision_solid(slab.key);
    }
}

TEST_F(HunterAttacksTest, AControlledHunterSteersAroundALowTerrainArchAndUnderAHighOne) {
    auto* physics = session->GetPhysicsSystem();
    auto* world = session->GetWorldSystem();
    auto& registry = session->GetRegistry();
    ASSERT_NE(physics, nullptr);
    ASSERT_NE(world, nullptr);
    const auto player_mm = State(1).position_mm;
    const float px = static_cast<float>(player_mm[0]) / 1000.0f;
    const float py = static_cast<float>(player_mm[1]) / 1000.0f;
    const float pz = static_cast<float>(player_mm[2]) / 1000.0f;

    // A low terrain arch whose underside clears the old 0.7 m ray but blocks the real
    // 2.6 m creature capsule, with open terrain to the sides.
    const float arch_z = pz - 2.6f;
    const float arch_y = world->GetTerrainHeightAt(px, arch_z);
    ASSERT_TRUE(session->EditTerrain({px, arch_y + 2.8f, arch_z}, 1.3f, true));
    const Vec3 low_from{px, world->GetTerrainHeightAt(px, pz - 5.0f) + 0.7f, pz - 5.0f};
    const Vec3 low_to{px, py + 0.7f, pz};
    ASSERT_FALSE(physics->authority_hit(low_from, low_to))
        << "the 0.7 m ray passes underneath the arch";
    ASSERT_TRUE(physics->authority_hit({px, arch_y + 2.2f, pz - 5.0f}, {px, arch_y + 2.2f, pz}))
        << "the terrain arch blocks the upper capsule";

    const auto hunter = ControlledHunter("gloomstalker", px, pz - 5.0f, 1.0f);
    ASSERT_TRUE(Tick());
    ASSERT_TRUE(registry.all_of<Comp::CreaturePhysicsComponent>(hunter));
    double max_sidestep = 0.0;
    ASSERT_TRUE(Until(
        [&] {
            const auto& pos = registry.get<Comp::TransformComponent>(hunter).position;
            max_sidestep = std::max(max_sidestep, std::abs(static_cast<double>(pos.x) - px));
            return In(hunter, Stage::WindUp);
        },
        400))
        << "the controlled hunter must take the open side route around the low terrain arch";
    EXPECT_GT(max_sidestep, 1.0);
    registry.destroy(hunter);
    ASSERT_TRUE(Wait(5));

    // A high terrain arch above the 2.6 m capsule allows the controlled hunter straight through.
    const float high_z = pz + 2.5f;
    const float high_y = world->GetTerrainHeightAt(px, high_z);
    ASSERT_TRUE(session->EditTerrain({px, high_y + 4.4f, high_z}, 1.2f, true));
    ASSERT_TRUE(physics->authority_hit({px, high_y + 0.2f, high_z}, {px, high_y + 5.0f, high_z}));
    ASSERT_FALSE(physics->authority_hit(
        {px, high_y + 0.2f, high_z},
        {px, high_y + Luminumbra::Systems::PhysicsSystem::kCreatureCapsuleHeightM + 0.1f, high_z}));

    const auto under = ControlledHunter("gloomstalker", px, pz + 4.5f, 1.0f);
    ASSERT_TRUE(Tick());
    ASSERT_TRUE(registry.all_of<Comp::CreaturePhysicsComponent>(under));
    double max_drift = 0.0;
    ASSERT_TRUE(Until(
        [&] {
            const auto& pos = registry.get<Comp::TransformComponent>(under).position;
            max_drift = std::max(max_drift, std::abs(static_cast<double>(pos.x) - px));
            return In(under, Stage::WindUp);
        },
        300));
    EXPECT_LT(max_drift, 0.75);
}

TEST_F(HunterAttacksTest, ARegisteredSolidStopsNoticeAndADrawnBackStrike) {
    auto* physics = session->GetPhysicsSystem();
    ASSERT_NE(physics, nullptr);
    body::SolidDescriptor wall;
    wall.key = {77, 1, 1};
    wall.center = {kX, static_cast<float>(State(1).position_mm[1]) / 1000.0f + 0.8f, kZ - 2.0f};
    wall.half_extents = {1.5f, 1.5f, 0.1f};
    wall.yaw = 0.4f;
    ASSERT_TRUE(physics->register_collision_solid(wall));
    const auto hunter = Hunter("gloomstalker", kX, kZ - 4.0f, 1.0f, false);
    auto& registry = session->GetRegistry();
    registry.emplace<Comp::CreatureControllerComponent>(hunter, true);
    registry.emplace<Comp::CreatureLocomotionStateComponent>(hunter).grounded = true;
    auto& genome = registry.emplace<Comp::CreatureGenomeComponent>(hunter);
    genome.age_ticks = session->GetReproductionTuning().maturity_ticks;
    registry.get<Comp::CreatureComponent>(hunter).move_speed = genome.move_speed;
    ASSERT_TRUE(session->AdmitCreature(hunter));
    ASSERT_TRUE(Tick());
    ASSERT_TRUE(registry.all_of<Comp::CreaturePhysicsComponent>(hunter));
    EXPECT_FALSE(ThreatOf(hunter));
    physics->remove_collision_solid(wall.key);
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::Warn); }));
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::Close); }));
    wall.center.z = registry.get<Comp::TransformComponent>(hunter).position.z + 0.4f;
    ASSERT_TRUE(physics->register_collision_solid(wall));
    ASSERT_TRUE(Tick());
    ASSERT_TRUE(In(hunter, Stage::Close));
    EXPECT_FLOAT_EQ(ThreatOf(hunter)->go_z, 0.0f);
    physics->remove_collision_solid(wall.key);
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::WindUp); }));
    ASSERT_TRUE(Wait(static_cast<int>(Params(hunter).windup_ticks) - 1));
    bool placed = false;
    GameSession::BodyTickHooks hooks;
    hooks.before = [&](std::uint64_t) {
        ASSERT_TRUE(In(hunter, Stage::Recover));
        const auto& position = registry.get<Comp::TransformComponent>(hunter).position;
        wall.center.z = (kZ + position.z) / 2.0f;
        placed = physics->register_collision_solid(wall);
    };
    session->SetBodyTickHooks(std::move(hooks));
    ASSERT_TRUE(Tick());
    session->SetBodyTickHooks({});
    ASSERT_TRUE(In(hunter, Stage::Recover));
    ASSERT_TRUE(placed);
    EXPECT_EQ(StrikeWait(), kT.strike_gap_ticks);
    EXPECT_TRUE(session->BodyCombat().impacts.empty());
    EXPECT_EQ(Health(1).health, kFullHealth);
}

TEST_F(HunterAttacksTest, ASidestepKeepsClearOfTheBlockedAxis) {
    const auto hunter = Bold();
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::Close); }));
    const float x = kX - 3.0f, z = kZ + 0.05f;
    const Vec3 feet{x, session->GetWorldSystem()->GetTerrainHeightAt(x, z), z};
    MoveTo(session->GetRegistry(), hunter, feet);
    body::SolidDescriptor wall;
    wall.key = {77, 1, 1};
    wall.center = feet + Vec3(0.4f, 0.7f, 0.0f);
    wall.half_extents = {0.1f, 1.5f, 1.5f};
    ASSERT_TRUE(session->GetPhysicsSystem()->register_collision_solid(wall));
    ASSERT_NO_FATAL_FAILURE(DecideNext());
    ASSERT_TRUE(In(hunter, Stage::Close));
    EXPECT_FLOAT_EQ(ThreatOf(hunter)->go_x, 0.0f);
    EXPECT_FLOAT_EQ(std::abs(ThreatOf(hunter)->go_z), 1.0f);
}

TEST_F(HunterAttacksTest, SightUsesTheBodyYawOfARegisteredSolid) {
    auto* physics = session->GetPhysicsSystem();
    body::SolidDescriptor wall;
    wall.key = {77, 1, 1};
    wall.center = {kX, 500.0f, kZ};
    wall.half_extents = {4.0f, 1.0f, 0.25f};
    // Both small turns round to zero at the body's resolution of 1/256 degree.
    const Vec3 from{kX + 3.0f, 500.0f, kZ - 1.0f}, to{kX + 3.0f, 500.0f, kZ + 1.0f};
    for (const float yaw : {-0.00002f, 0.00002f}) {
        wall.yaw = yaw;
        ASSERT_TRUE(physics->register_collision_solid(wall));
        const auto hit = physics->authority_hit(from, to);
        if (!hit)
            FAIL() << "the ray missed the wall at yaw " << yaw;
        EXPECT_FLOAT_EQ(*hit, 0.375f);
    }
}

TEST_F(HunterAttacksTest, ATrunkAcrossAColumnBoundaryBlocksAndClearsTheSameRay) {
    namespace World = Luminumbra::World;
    auto trees = std::make_shared<World::SceneSolids>(
        World::SolidShapes{}, [](int, int) { return std::vector<body::RockPose>{}; });
    session->GetWorldSystem()->set_scene_solids(trees);
    const auto* physics = session->GetPhysicsSystem();
    const Vec3 from{96.05f, 501, kZ - 1}, to{96.05f, 501, kZ + 1};
    ASSERT_FALSE(physics->authority_hit(from, to));
    trees->SetGrown({{5, {95.95f, 500, kZ}, 0.3f, 3}});
    const auto hit = physics->authority_hit(from, to);
    if (!hit)
        FAIL() << "the ray missed the trunk";
    EXPECT_GT(*hit, 0.0f);
    EXPECT_LT(*hit, 0.5f);
    trees->SetGrown({});
    EXPECT_FALSE(physics->authority_hit(from, to));
}

TEST_F(HunterAttacksTest, AGapBetweenPublishedColumnsBlocksSight) {
    auto* physics = session->GetPhysicsSystem();
    ASSERT_NE(physics, nullptr);
    const std::array<Vec3, 2> anchors{{{kX, 500.0f, kZ}, {kX + 96.0f, 500.0f, kZ}}};
    ASSERT_TRUE(physics->prepare_simulation_collisions(anchors));
    ASSERT_FALSE(physics->simulation_hit(anchors.front(), anchors.front() + Vec3(8, 0, 0)));
    ASSERT_FALSE(physics->world_blocks(anchors.front(), anchors.back()));
    EXPECT_TRUE(physics->simulation_hit(anchors.front(), anchors.back()));
    EXPECT_TRUE(physics->simulation_hit(anchors.back(), anchors.front()));
    EXPECT_FALSE(physics->authority_hit(anchors.front(), anchors.back()));
}

TEST_F(HunterAttacksTest, AuthorityRaysReusePublishedCollisionShapesPastTheFallbackCache) {
    auto* physics = session->GetPhysicsSystem();
    auto* world = session->GetWorldSystem();
    ASSERT_NE(physics, nullptr);
    ASSERT_NE(world, nullptr);

    const float px = static_cast<float>(State(1).position_mm[0]) / 1000.0f;
    const float pz = static_cast<float>(State(1).position_mm[2]) / 1000.0f;
    // Publish 5 disjoint 3x3 rings = 45 distinct published columns (> 32 fallback slots).
    std::array<Vec3, 5> anchors{};
    for (std::size_t i = 0; i < anchors.size(); ++i) {
        const float x = px + static_cast<float>(i) * 96.0f;
        anchors[i] = {x, world->GetTerrainHeightAt(x, pz), pz};
    }
    ASSERT_TRUE(
        physics->prepare_simulation_collisions(anchors, session->GetSimulationTickCount() + 1));
    ASSERT_GE(physics->simulation_collision_sample_count(), 45u);

    std::vector<Vec3> centers;
    centers.reserve(45);
    for (const auto& anchor : anchors) {
        const auto base = world->world_to_chunk_coords(anchor);
        for (int dz = -1; dz <= 1; ++dz) {
            for (int dx = -1; dx <= 1; ++dx) {
                const float x = static_cast<float>((base.x + dx) * Luminumbra::CHUNK_SIZE_X) + 8.0f;
                const float z = static_cast<float>((base.z + dz) * Luminumbra::CHUNK_SIZE_Z) + 8.0f;
                centers.emplace_back(x, world->GetTerrainHeightAt(x, z), z);
            }
        }
    }
    ASSERT_EQ(centers.size(), 45u);

    // Steady-state authority rays across 45 (> 32) published columns construct zero new shapes.
    const auto steady = physics->terrain_shape_build_count();
    for (int round = 0; round < 3; ++round) {
        for (const auto& c : centers) {
            const auto hit = physics->authority_hit(c + Vec3(0, 4, 0), c - Vec3(0, 4, 0));
            ASSERT_TRUE(hit) << round;
        }
        EXPECT_EQ(physics->terrain_shape_build_count(), steady) << round;
    }

    // An unpublished column builds once in the bounded fallback cache and then reuses it.
    const float far_x = px + 1200.0f;
    const float far_y = world->GetTerrainHeightAt(far_x, pz);
    const Vec3 far_from{far_x, far_y + 4.0f, pz};
    const Vec3 far_to{far_x, far_y - 4.0f, pz};
    ASSERT_TRUE(physics->authority_hit(far_from, far_to));
    EXPECT_EQ(physics->terrain_shape_build_count(), steady + 1);
    ASSERT_TRUE(physics->authority_hit(far_from, far_to));
    EXPECT_EQ(physics->terrain_shape_build_count(), steady + 1);

    // Editing a published column without republishing misses the stale published shape,
    // rebuilds via the fallback cache against the new samples, and reuses that entry.
    const Vec3 edited = centers.front();
    ASSERT_TRUE(world->PrepareTerrainVoxelEdit(edited + Vec3(0, 1.0f, 0), 1.6f));
    ASSERT_GT(world->EditTerrainVoxel(edited + Vec3(0, 1.0f, 0), 1.6f, true, nullptr), 0);
    const auto edited_hit = physics->authority_hit(edited + Vec3(0, 4, 0), edited - Vec3(0, 4, 0));
    if (!edited_hit)
        FAIL() << "the ray missed the edited terrain";
    EXPECT_LT(*edited_hit, 0.45f);
    EXPECT_EQ(physics->terrain_shape_build_count(), steady + 2);
    ASSERT_TRUE(physics->authority_hit(edited + Vec3(0, 4, 0), edited - Vec3(0, 4, 0)));
    EXPECT_EQ(physics->terrain_shape_build_count(), steady + 2);
}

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
    const auto clear_sight = [&](float x, float z, float hx, float hz) {
        if (std::abs(world->WaterLevelAt(x, z) - world->WaterLevelAt(hx, hz)) > 0.1f)
            return false;
        const float gy = world->GetTerrainHeightAt(x, z);
        const float hgy = world->GetTerrainHeightAt(hx, hz);
        if (std::abs(gy - hgy) >= 2.5f)
            return false;
        const float py = gy + 1.0f;
        const float hy = hgy + 0.7f;
        for (int step = 1; step < 10; ++step) {
            const float t = static_cast<float>(step) / 10.0f;
            const float sx = x + (hx - x) * t;
            const float sz = z + (hz - z) * t;
            if (world->GetTerrainHeightAt(sx, sz) >= py + (hy - py) * t - 0.1f)
                return false;
        }
        return true;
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
                for (const float away : {6.0f, 8.0f, 10.0f}) {
                    const float hx = x + dx * away;
                    const float hz = z + dz * away;
                    if (!found && deep(hx, hz) && clear_sight(x, z, hx, hz)) {
                        ++shores;
                        if (fits(x, z))
                            found = {x, z, hx, hz};
                    }
                }
        }
    if (!found)
        FAIL() << "this world has no such place: " << shores << " shores, " << deepest << " m deep";
    const auto [x, z, from_x, from_z] = *found;
    SCOPED_TRACE(testing::Message()
                 << x << ' ' << z << " from " << from_x << ' ' << from_z << ", water " << wet(x, z)
                 << ", heights " << world->GetTerrainHeightAt(x, z) << ' '
                 << world->GetTerrainHeightAt(from_x, from_z));
    ASSERT_TRUE(session->SetHostSimulationAnchors(std::array{Vec3{kX, 0, kZ}, Vec3{x, 0, z}}));
    ASSERT_NO_FATAL_FAILURE(Join(2, x, z));
    {
        auto& reg = session->GetRegistry();
        const auto wild = reg.view<Comp::CreatureComponent>();
        reg.destroy(wild.begin(), wild.end());
    }
    ASSERT_NO_FATAL_FAILURE(Weaken(2, kFullHealth / 4));
    const auto before = Health(2).health;
    const auto hunter = Hunter("gloomstalker", from_x, from_z, 1.0f);
    ASSERT_TRUE(Until([&] { return Attacks(hunter); })) << "it tries";
    ASSERT_TRUE(In(hunter, Stage::Close));
    EXPECT_EQ(ThreatOf(hunter)->go_x, 0.0f);
    EXPECT_EQ(ThreatOf(hunter)->go_z, 0.0f);
    ASSERT_TRUE(Until([&] { return In(hunter, Stage::Leave) || Health(2).health < before; }, 900))
        << "it never stopped";
    EXPECT_TRUE(In(hunter, Stage::Leave));
    EXPECT_GE(Health(2).health, before);
    // And it does not begin again at once.
    ASSERT_TRUE(Wait(200));
    EXPECT_FALSE(Attacks(hunter) || In(hunter, Stage::Warn));

    // Cut a pit below the original water bed. The open pit is flooded, while the
    // same path under a walkable cave roof is dry. Both checks use the very same floor.
    const float bed = world->GetTerrainHeightAt(from_x, from_z);
    const float water = world->WaterLevelAt(from_x, from_z);
    ASSERT_TRUE(session->EditTerrain({from_x, bed, from_z}, 3.0f, false));
    ASSERT_TRUE(session->EditTerrain({from_x, bed - 1.5f, from_z}, 3.0f, false));
    auto* physics = session->GetPhysicsSystem();
    const auto bottom =
        physics->authority_hit({from_x, bed + 1, from_z}, {from_x, bed - 6, from_z});
    if (!bottom)
        FAIL() << "the ray missed the pit floor";
    const float floor = bed + 1 - *bottom * 7;
    ASSERT_LT(floor, bed - 1.5f);
    ASSERT_GT(water - floor, Luminumbra::Systems::PhysicsSystem::kCreatureCapsuleHeightM + 0.4f);
    auto& registry = session->GetRegistry();
    MoveTo(registry, hunter, {from_x, floor, from_z});
    ASSERT_TRUE(In(hunter, Stage::Leave));
    auto& threat = registry.get<Threat>(hunter);
    threat.since = session->GetSimulationTickCount();
    threat.aim_x_mm = 1000;
    threat.aim_z_mm = 0;
    ASSERT_NO_FATAL_FAILURE(DecideNext());
    ASSERT_TRUE(In(hunter, Stage::Leave));
    EXPECT_EQ(threat.go_x, 0.0f);
    EXPECT_EQ(threat.go_z, 0.0f);
    body::SolidDescriptor roof;
    roof.key = {78, 1, 1};
    roof.center = {from_x, floor + 2.8f, from_z};
    roof.half_extents = {1.5f, 0.1f, 1.5f};
    ASSERT_TRUE(physics->register_collision_solid(roof));
    ASSERT_NO_FATAL_FAILURE(DecideNext(2));
    EXPECT_GT(threat.go_x, 0.9f);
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

void ReopenOrRollBack(bool regions, bool rollback) {
    Support::HeadlessRoot root;
    WithAnimals(root, false);
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    const auto configure = [&](GameSession& game) {
        game.SetRootPath(root.root_string());
        game.SetJobSystem(&jobs);
        game.SetActiveRegionsEnabled(regions);
        WithItems(game);
    };
    Luminumbra::Persistence::CreatedWorldArtifacts artifacts;
    std::filesystem::path directory;
    std::string id;
    {
        GameSession created;
        configure(created);
        auto options = created.CaptureWorldPreparationOptions();
        options.hunters_attack = false;
        const auto prepared =
            GameSession::PrepareWorldCreation(options, "Peace", "1337", "default", nullptr);
        ASSERT_TRUE(created.AdoptPreparedWorld(prepared, &artifacts))
            << created.GetWorldOpenError();
        ASSERT_EQ(created.GetSimulationTickCount(), 0u);
        EXPECT_FALSE(created.Hunters()->attack_players());
        id = created.GetMetadata().worldId;
        directory = options.save_root / "worlds/saves" / id;
        ASSERT_TRUE(std::filesystem::is_regular_file(directory / "chunks/region/components.cmp"));
        if (!rollback)
            artifacts.release();
    }
    if (rollback) {
        EXPECT_EQ(artifacts.rollback(), "");
        EXPECT_FALSE(std::filesystem::exists(directory));
        return;
    }
    GameSession reopened;
    configure(reopened);
    ASSERT_TRUE(reopened.LoadWorld(id)) << reopened.GetWorldOpenError();
    EXPECT_FALSE(reopened.Hunters()->attack_players());
}

TEST(HunterRules, AWorldReopenedBeforeItsFirstTickKeepsTheOptOut) {
    for (const bool regions : {false, true}) {
        SCOPED_TRACE(regions);
        ASSERT_NO_FATAL_FAILURE(ReopenOrRollBack(regions, false));
        ASSERT_NO_FATAL_FAILURE(ReopenOrRollBack(regions, true));
    }
}

TEST(HunterRules, ALightlyWoundedCalmHunterKeepsItsCalmPeriodAcrossHealingAndReload) {
    namespace ai = luminumbra::ai;
    Support::HeadlessRoot root;
    WithAnimals(root, false);
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    const auto configure = [&](GameSession& game, SessionPlayers& session_players) {
        game.SetRootPath(root.root_string());
        game.SetJobSystem(&jobs);
        game.SetActiveRegionsEnabled(true);
        game.SetAetherStateEnabled(true);
        WithItems(game);
        ASSERT_TRUE(session_players.Register(game, Support::SessionPolicy(), MakeSessionSeeds({})));
    };
    const auto opts = [] {
        return OwnerContinuationOptions{.owner_continuation = true,
                                        .body_plan = Support::SessionBodyPlan()};
    };
    std::string world_id;
    std::uint64_t hit_tick = 0;
    std::uint64_t calm_until = 0;
    std::uint64_t hunter_id = 0;
    constexpr float kX = 100.0f;
    constexpr float kZ = 100.0f;
    const ai::CreatureWoundRules rules{};
    {
        SessionPlayers session_players;
        std::vector<PlayerAvatar> session_avatars;
        GameSession game(opts());
        ASSERT_NO_FATAL_FAILURE(configure(game, session_players));
        ASSERT_TRUE(game.CreateWorld("CalmReload", "1337", "default")) << game.GetWorldOpenError();
        game.ConfigureOwnerContinuation(session_avatars, 0, false, false);
        const float y = game.GetWorldSystem()->GetTerrainHeightAt(kX, kZ);
        game.SetReplicatedSimulationAnchors({{kX, y, kZ}});
        auto& registry = game.GetRegistry();
        const auto existing = registry.view<Comp::CreatureComponent>();
        registry.destroy(existing.begin(), existing.end());

        const auto hunter = registry.create();
        registry.emplace<Comp::TransformComponent>(hunter).position =
            Vec3{kX, game.GetWorldSystem()->GetTerrainHeightAt(kX, kZ - 4.0f), kZ - 4.0f};
        auto& creature = registry.emplace<Comp::CreatureComponent>(hunter);
        creature.species_id = Comp::CreatureSpeciesId16("gloomstalker");
        creature.is_predator = true;
        creature.move_speed = 0.0f;
        ASSERT_TRUE(game.AdmitCreature(hunter));
        hunter_id = ai::CreatureId(registry, hunter);
        const auto* species = game.GetSpeciesTable()->Find(creature.species_id);
        ASSERT_NE(species, nullptr);
        const auto params = Support::Value(species->attack);

        const auto step_no_players = [&] {
            ASSERT_EQ(game.TickSimulation(game.GetSimulationClock().fixed_dt()), 1u);
            ASSERT_FALSE(game.GetRegionSchedulerFault());
        };
        ASSERT_NO_FATAL_FAILURE(step_no_players());
        hit_tick = game.GetSimulationTickCount();
        ASSERT_EQ(ai::HurtCreature(registry, hunter, 1, {kX, kZ}, hit_tick, game.GetSpeciesTable()),
                  ai::CreatureHurt::Wounded);
        ASSERT_FALSE(registry.all_of<Threat>(hunter));
        const auto loss =
            ai::kFullCreatureHealth - registry.get<Comp::CreatureWoundComponent>(hunter).health;
        const auto healed_tick =
            hit_tick + rules.rest_ticks + (loss + rules.heal_per_tick - 1) / rules.heal_per_tick;
        calm_until = hit_tick + rules.flee_ticks + params.calm_ticks;
        ASSERT_LT(healed_tick + 10, calm_until);

        while (game.GetSimulationTickCount() < healed_tick + 10)
            ASSERT_NO_FATAL_FAILURE(step_no_players());
        ASSERT_TRUE(registry.all_of<Comp::CreatureWoundComponent>(hunter));
        const auto& wound = registry.get<Comp::CreatureWoundComponent>(hunter);
        EXPECT_EQ(wound.hit_tick, hit_tick);
        EXPECT_EQ(ai::CreatureHealthAt(wound, game.GetSimulationTickCount()),
                  ai::kFullCreatureHealth);
        EXPECT_FALSE(wound.flees);
        EXPECT_FALSE(registry.all_of<Threat>(hunter));

        world_id = game.GetMetadata().worldId;
        ASSERT_TRUE(game.SaveWorldState());
    }

    SessionPlayers reloaded_players;
    std::vector<PlayerAvatar> reloaded_avatars;
    GameSession reloaded(opts());
    ASSERT_NO_FATAL_FAILURE(configure(reloaded, reloaded_players));
    ASSERT_TRUE(reloaded.LoadWorld(world_id)) << reloaded.GetWorldOpenError();
    reloaded.ConfigureOwnerContinuation(reloaded_avatars, 0, false, false);
    auto& registry = reloaded.GetRegistry();
    entt::entity hunter = entt::null;
    for (const auto e : registry.view<Comp::CreatureComponent>())
        if (ai::CreatureId(registry, e) == hunter_id)
            hunter = e;
    ASSERT_NE(hunter, entt::entity{entt::null});
    ASSERT_TRUE(registry.all_of<Comp::CreatureWoundComponent>(hunter));
    EXPECT_EQ(registry.get<Comp::CreatureWoundComponent>(hunter).hit_tick, hit_tick);
    EXPECT_FALSE(registry.all_of<Threat>(hunter));

    const auto advance = [&](std::vector<SessionEvent> events = {}) {
        SessionTickRecord record;
        record.tick = reloaded.GetSimulationTickCount() + 1;
        record.events = std::move(events);
        return Support::AdvanceSession(reloaded, reloaded_avatars, reloaded_players, record);
    };
    ASSERT_TRUE(advance({Support::Arrival(1, Support::StandingEye(reloaded, kX, kZ))}));
    ASSERT_LT(reloaded.GetSimulationTickCount(), calm_until - 1);
    while (reloaded.GetSimulationTickCount() < calm_until - 1) {
        ASSERT_TRUE(advance());
        ASSERT_FALSE(registry.all_of<Threat>(hunter)) << reloaded.GetSimulationTickCount();
        ASSERT_TRUE(registry.all_of<Comp::CreatureWoundComponent>(hunter));
    }
    ASSERT_EQ(reloaded.GetSimulationTickCount(), calm_until - 1);
    ASSERT_TRUE(advance());
    ASSERT_EQ(reloaded.GetSimulationTickCount(), calm_until);
    ASSERT_TRUE(registry.all_of<Threat>(hunter));
    EXPECT_EQ(registry.get<Threat>(hunter).stage, Stage::Warn);
    EXPECT_FALSE(registry.all_of<Comp::CreatureWoundComponent>(hunter));
}

void FreezeAndThaw(bool attacks) {
    namespace ai = luminumbra::ai;
    Support::HeadlessRoot root;
    WithAnimals(root, false);
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    GameSession game;
    game.SetRootPath(root.root_string());
    game.SetJobSystem(&jobs);
    game.SetActiveRegionsEnabled(true);
    game.SetRegionSchedulerConfig({.work_limit = 0, .hold_ticks = 1, .reduced_shift = 4});
    WithItems(game);
    ASSERT_TRUE(game.CreateTransientWorld("Hunters", "1337", "default"));
    game.SetReplicatedSimulationAnchors({});
    auto& registry = game.GetRegistry();
    const auto hunter = registry.create();
    registry.emplace<Comp::TransformComponent>(hunter).position = {100, 100, 100};
    auto& creature = registry.emplace<Comp::CreatureComponent>(hunter);
    creature.is_predator = true;
    creature.species_id = Comp::CreatureSpeciesId16("gloomstalker");
    ASSERT_TRUE(game.AdmitCreature(hunter));
    const auto wounded = registry.create();
    registry.emplace<Comp::TransformComponent>(wounded).position = {101, 100, 100};
    auto prey = creature;
    prey.is_predator = false;
    prey.species_id = Comp::CreatureSpeciesId16("tide_grazer");
    registry.emplace<Comp::CreatureComponent>(wounded, prey);
    ASSERT_TRUE(game.AdmitCreature(wounded));
    const auto step = [&] {
        ASSERT_EQ(game.TickSimulation(game.GetSimulationClock().fixed_dt()), 1u);
        ASSERT_FALSE(game.GetRegionSchedulerFault());
    };
    ASSERT_NO_FATAL_FAILURE(step());
    const RegionKey key{0, 0};
    ASSERT_NE(ActiveRegionLedger::phase(key, 4), 2u);
    auto& threat = registry.emplace<Threat>(hunter);
    threat.target = 1;
    threat.target_generation = 1;
    threat.seen_tick = 1;
    threat.since = 1;
    // A separate animal's healed wound must survive until its next admitted brain step.
    // The hunter itself has no reason to flee from a wound.
    registry.emplace<Comp::CreatureWoundComponent>(wounded).hit_tick = 1;
    const auto sealed = ai::CreatureRegionProjection(registry, key);
    ASSERT_FALSE(sealed.empty());
    for (int i = 0; i < 3; ++i) {
        if (i == 2)
            game.Hunters()->SetAttackPlayers(attacks);
        game.RecordActiveRegionWork({.key = key, .entity_updates = 1});
        ASSERT_NO_FATAL_FAILURE(step());
        ASSERT_EQ(game.GetActiveRegionLedger().records().at(key).state,
                  i == 0 ? RegionState::Reduced : RegionState::Frozen);
        const auto& admission = registry.ctx().get<ai::CreatureTickAdmission>();
        ASSERT_FALSE(admission.Allows(hunter));
        ASSERT_FALSE(admission.AllowsCoarse(hunter));
        ASSERT_TRUE(registry.all_of<Comp::CreatureWoundComponent>(wounded));
        EXPECT_EQ(registry.get<Comp::CreatureWoundComponent>(wounded).hit_tick, 1u);
        EXPECT_EQ(ai::CreatureRegionProjection(registry, key), sealed);
    }
    game.SetReplicatedSimulationAnchors({{100, 100, 100}});
    ASSERT_NO_FATAL_FAILURE(step());
    EXPECT_EQ(game.GetActiveRegionLedger().records().at(key).state, RegionState::Active);
    if (attacks) {
        ASSERT_TRUE(registry.all_of<Threat>(hunter));
        const auto& thawed = registry.get<Threat>(hunter);
        EXPECT_EQ(thawed.stage, Stage::Leave);
        EXPECT_EQ(thawed.strike_tick, 0u);
        EXPECT_EQ(thawed.seen_tick, game.GetSimulationTickCount());
    } else {
        EXPECT_FALSE(registry.all_of<Threat>(hunter));
    }
    EXPECT_FALSE(registry.all_of<Comp::CreatureWoundComponent>(wounded));
}

TEST(HunterRegions, OffPhaseAndFrozenOwnersKeepTheirThreatUntilAdmitted) {
    ASSERT_NO_FATAL_FAILURE(FreezeAndThaw(false));
    ASSERT_NO_FATAL_FAILURE(FreezeAndThaw(true));
}

TEST_F(HunterAttacksTest, WalkingOffSharesTheMovementBudgetInIdentityOrder) {
    std::vector<entt::entity> pack;
    for (std::size_t i = 0; i < 2 * kT.moves_per_stage; ++i) {
        const auto hunter = Hunter("gloomstalker", kX, kZ - 4, 1, false);
        pack.push_back(hunter);
        auto& threat = session->GetRegistry().emplace<Threat>(hunter);
        threat.stage = Stage::Leave;
        threat.since = threat.seen_tick = session->GetSimulationTickCount();
        threat.until = threat.since + kT.walk_ticks;
        threat.aim_z_mm = 1000;
    }
    std::vector<entt::entity> moved;
    for (int i = 0; i < 2; ++i) {
        ASSERT_TRUE(Tick());
        const auto before = moved.size();
        for (const auto hunter : pack) {
            ASSERT_TRUE(In(hunter, Stage::Leave));
            if (ThreatOf(hunter)->go_z > 0.9f)
                moved.push_back(hunter);
        }
        EXPECT_EQ(moved.size() - before, kT.moves_per_stage);
    }
    std::ranges::sort(moved);
    std::ranges::sort(pack);
    EXPECT_EQ(moved, pack);
}

TEST_F(HunterAttacksTest, BlockedSightHasAFixedBudgetAndEveryHunterGetsATurn) {
    auto& registry = session->GetRegistry();
    body::SolidDescriptor wall;
    wall.key = {74, 1, 1};
    wall.center = {kX, static_cast<float>(State(1).position_mm[1]) / 1000.0f + 0.8f, kZ - 2};
    wall.half_extents = {2, 2, 0.1f};
    ASSERT_TRUE(session->GetPhysicsSystem()->register_collision_solid(wall));
    std::vector<entt::entity> hunters;
    for (std::size_t i = 0; i < 3 * kT.notice_queries; ++i) {
        const auto hunter = Hunter("gloomstalker", kX, kZ - 4, 1, false);
        registry.get<Comp::CreatureComponent>(hunter).move_speed = 0;
        hunters.push_back(hunter);
    }
    std::ranges::sort(
        hunters, {}, [&](entt::entity e) { return luminumbra::ai::CreatureId(registry, e); });
    ASSERT_TRUE(Tick());
    ASSERT_EQ(session->Hunters()->notice_queries(), kT.notice_queries);
    ASSERT_TRUE(registry.view<Threat>().empty());
    // Make the last candidate visible. A fixed prefix would never consider it.
    const auto visible = hunters.back();
    registry.patch<Comp::TransformComponent>(
        visible, [&](auto& transform) { transform.position.z = kZ + 4; });
    for (int i = 0; i < 3; ++i) {
        ASSERT_TRUE(Tick());
        EXPECT_LE(session->Hunters()->notice_queries(), kT.notice_queries);
    }
    EXPECT_TRUE(In(visible, Stage::Warn));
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
    ASSERT_EQ(module.components.size(), 2u);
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
    const auto& waits = module.components[1];
    std::vector<Luminumbra::ComponentRecord> records{{1, std::string(5, '\0')}};
    EXPECT_FALSE(waits.validate(records, reason));
    records.front().bytes.back() = static_cast<char>(kT.strike_gap_ticks);
    EXPECT_TRUE(waits.validate(records, reason));
    ++records.front().bytes.back();
    EXPECT_FALSE(waits.validate(records, reason));
    records.front().bytes.clear();
    EXPECT_FALSE(waits.validate(records, reason));
}

TEST_F(HunterAttacksTest, StrikeWaitRecordsRoundTripWithGenerationsAndRejectInvalidOwners) {
    const auto module = session->Hunters()->Module();
    const auto& waits = module.components.at(1);
    std::string reason;
    std::vector<Luminumbra::ComponentRecord> records{{0, std::string("\x44\x33\x22\x11\x2d", 5)}};
    EXPECT_FALSE(waits.validate(records, reason));
    records.front().entity = std::numeric_limits<std::uint64_t>::max();
    EXPECT_FALSE(waits.validate(records, reason));
    records.front().entity = 1;
    for (std::uint64_t i = 2; i <= BodyHealthModule::kMaxPeople + 1; ++i)
        records.push_back({i, std::string("\x01\0\0\0\x01", 5)});
    EXPECT_FALSE(waits.validate(records, reason));
    records.pop_back();
    ASSERT_TRUE(waits.validate(records, reason)) << reason;
    records.resize(2);

    Luminumbra::ComponentRegistry codecs;
    ASSERT_EQ(codecs.Add({&waits, 1}), Luminumbra::ComponentResult::Ok);
    auto& registry = session->GetRegistry();
    waits.decode(waits.state, registry, records);
    std::string bytes;
    ASSERT_TRUE(codecs.Encode(registry, Luminumbra::ComponentScope::Required, bytes, reason));
    std::vector<Luminumbra::ComponentBlock> blocks;
    ASSERT_TRUE(Luminumbra::DecodeComponentBlocks(bytes, blocks, reason)) << reason;
    ASSERT_TRUE(codecs.Admit(blocks, reason)) << reason;
    codecs.Restore(registry, {});
    EXPECT_EQ(StrikeWait(), 0u);
    codecs.Restore(registry, blocks);
    std::vector<Luminumbra::ComponentRecord> restored;
    ASSERT_TRUE(waits.encode(waits.state, registry, restored));
    EXPECT_EQ(restored, records);
    std::string saved;
    ASSERT_TRUE(codecs.Encode(registry, Luminumbra::ComponentScope::Required, saved, reason));
    EXPECT_EQ(saved, bytes);
}

TEST_F(HunterAttacksTest, TwoCreaturesTargetingOneAvatarKeepAUniqueEncodableWait) {
    auto& registry = session->GetRegistry();
    // Completed attempts without a corresponding hunter threat add no wait and keep checkpoints
    // valid.
    for (const std::uint64_t id : {std::uint64_t{9001}, std::uint64_t{9002}}) {
        luminumbra::game::CreatureStrike strike;
        strike.creature = id;
        strike.target = Key(1);
        strike.mass_g = 2'000;
        strike.closing_mm_s = 1'800;
        strike.resolve = [](const body::BodyState&, std::span<const body::BodyImpact>) {
            return std::optional(luminumbra::game::CreatureContact{.missed = true});
        };
        ASSERT_TRUE(session->StrikeAvatar(strike));
    }
    ASSERT_TRUE(Tick());
    EXPECT_EQ(session->BodyCombat().attempts.size(), 2u);
    EXPECT_EQ(StrikeWait(), 0u);
    ASSERT_NO_FATAL_FAILURE(Together(2));

    // Two hunters completing attempts against the same avatar in the same tick collapse into
    // one wait record for that avatar id and round-trip cleanly through a checkpoint.
    const auto first = Hunter("gloomstalker", kX, kZ - 1.3f, 1.0f);
    ASSERT_TRUE(Until([&] { return In(first, Stage::WindUp); }));
    const auto params = Params(first);
    ASSERT_TRUE(Wait(static_cast<int>(params.windup_ticks) - 1));

    const auto second = Hunter("gloomstalker", kX, kZ + 1.3f, 1.0f);
    auto& second_threat = registry.emplace<Threat>(second);
    second_threat.stage = Stage::WindUp;
    second_threat.since = session->GetSimulationTickCount() + 1 - params.windup_ticks;
    second_threat.chase_tick = second_threat.since;
    second_threat.seen_tick = session->GetSimulationTickCount();
    second_threat.target = Key(1).id;
    second_threat.target_generation = Key(1).generation;
    second_threat.aim_z_mm = -1000;

    luminumbra::game::CreatureStrike extra;
    extra.creature = luminumbra::ai::CreatureId(registry, second);
    extra.target = Key(1);
    extra.mass_g = params.strike_mass_g;
    extra.closing_mm_s = static_cast<std::int32_t>(params.strike_speed_mm_s);
    extra.item = params.strike_region;
    extra.resolve = [](const body::BodyState&, std::span<const body::BodyImpact>) {
        return std::optional(luminumbra::game::CreatureContact{.missed = true});
    };
    ASSERT_TRUE(session->StrikeAvatar(extra));

    ASSERT_TRUE(Tick());
    const auto strike_tick = session->GetSimulationTickCount();
    ASSERT_EQ(session->BodyCombat().attempts.size(), 2u);
    EXPECT_EQ(ThreatOf(first)->strike_tick, strike_tick);
    EXPECT_EQ(ThreatOf(second)->strike_tick, strike_tick);
    EXPECT_EQ(StrikeWait(), kT.strike_gap_ticks);
    ASSERT_NO_FATAL_FAILURE(Together(5));

    // A hunter threat with a mismatched target generation cannot refresh or duplicate the wait.
    const auto third = Hunter("gloomstalker", kX + 1.3f, kZ, 1.0f);
    const auto wait_before = StrikeWait();
    ASSERT_GT(wait_before, 1u);
    luminumbra::game::CreatureStrike stale;
    stale.creature = luminumbra::ai::CreatureId(registry, third);
    stale.target = Key(1);
    stale.mass_g = params.strike_mass_g;
    stale.closing_mm_s = static_cast<std::int32_t>(params.strike_speed_mm_s);
    stale.resolve = [](const body::BodyState&, std::span<const body::BodyImpact>) {
        return std::optional(luminumbra::game::CreatureContact{.missed = true});
    };
    ASSERT_TRUE(session->StrikeAvatar(stale));
    GameSession::BodyTickHooks hooks;
    hooks.before = [&](std::uint64_t tick) {
        auto& third_threat = registry.get_or_emplace<Threat>(third);
        third_threat.stage = Stage::Recover;
        third_threat.since = tick;
        third_threat.chase_tick = tick;
        third_threat.until = tick + params.recover_ticks;
        third_threat.seen_tick = tick;
        third_threat.target = Key(1).id;
        third_threat.target_generation = Key(1).generation + 1;
    };
    session->SetBodyTickHooks(std::move(hooks));
    ASSERT_TRUE(Tick());
    session->SetBodyTickHooks({});
    EXPECT_EQ(ThreatOf(third)->strike_tick, 0u);
    EXPECT_EQ(StrikeWait(), wait_before - 1);
    ASSERT_NO_FATAL_FAILURE(Together(2));
}

TEST_F(HunterAttacksTest, FightingBackDrivesOffTheWoundedHunterAndLeavesThePackIntact) {
    auto& registry = session->GetRegistry();
    const auto front = Hunter("gloomstalker", kX, kZ + 1, 1);
    const auto behind = Hunter("gloomstalker", kX, kZ - 1.4f, 1);
    ASSERT_TRUE(Until([&] { return In(front, Stage::Warn) && In(behind, Stage::Warn); }));
    ASSERT_TRUE(Hold(body::verbs::kMelee));
    ASSERT_TRUE(Until([&] { return In(front, Stage::Leave); }, 30));
    ASSERT_TRUE(registry.all_of<Comp::CreatureWoundComponent>(front));
    const auto fled = Away(front);
    ASSERT_TRUE(Until([&] { return In(behind, Stage::Recover); }));
    EXPECT_LT(Health(1).health, kFullHealth);
    EXPECT_GT(Away(front), fled);
    EXPECT_EQ(registry.view<Comp::CreatureComponent>().size(), 2u);
    for (const auto e : {front, behind}) {
        ASSERT_TRUE(registry.valid(e));
        EXPECT_FALSE(registry.get<Comp::CreatureComponent>(e).eaten);
    }
}

// --- A long time beside a player ---

struct Living {
    std::vector<std::uint64_t> hunters;
    std::vector<std::uint64_t> founders;
    std::size_t others = 0;
};

// The shipped world with its own animals, and a player who stays beside a hunter's ground.
struct LongRun {
    std::vector<Living> curve; // the start, then every tenth of the time
    std::size_t strikes = 0;
    std::size_t deaths = 0;
    std::vector<std::uint64_t> placed;
    std::size_t engaged = 0;
    std::size_t distinct_squares = 0;
    std::map<std::uint64_t, std::size_t> strikes_by_hunter;
};

LongRun
RunBesidePlayer(Luminumbra::JobSystem& jobs, const std::string& root, bool attack, int ticks) {
    namespace ai = luminumbra::ai;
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
    auto* world = session->GetWorldSystem();
    auto* physics = session->GetPhysicsSystem();
    constexpr std::array<Vec3, 4> quadrants{
        {{-1.0f, 0, -1.0f}, {1.0f, 0, -1.0f}, {-1.0f, 0, 1.0f}, {1.0f, 0, 1.0f}}};
    // Pick a deterministic dry, rock-free 64 m square corner inside region (0, 0) so each
    // placed predator occupies its own legal square under the shipped predator-density rule.
    std::vector<std::pair<int, int>> corners;
    for (int sx = 1; sx <= 7; ++sx)
        for (int sz = 1; sz <= 7; ++sz)
            corners.emplace_back(sx, sz);
    std::ranges::sort(corners, {}, [](const std::pair<int, int>& c) {
        const double dx = static_cast<double>(c.first * 64) - 100.0;
        const double dz = static_cast<double>(c.second * 64) - 100.0;
        return std::tuple{dx * dx + dz * dz, c.first, c.second};
    });
    std::optional<Vec3> corner;
    std::vector<Vec3> open_quadrants;
    for (const auto& [sx, sz] : corners) {
        const float bx = static_cast<float>(sx * 64);
        const float bz = static_cast<float>(sz * 64);
        const float by = world->GetTerrainHeightAt(bx, bz);
        if (world->WaterLevelAt(bx, bz) - by > 0.0f)
            continue;
        const Vec3 clear = physics->feet_clear_of_rocks({bx, by, bz});
        if (std::hypot(static_cast<double>(clear.x) - bx, static_cast<double>(clear.z) - bz) > 0.1)
            continue;
        std::string spawn_error;
        if (!session->ProbeBodySpawn(Support::StandingEye(*session, bx, bz), spawn_error))
            continue;
        std::vector<Vec3> usable;
        for (const auto& off : quadrants) {
            const float ox = bx + off.x;
            const float oz = bz + off.z;
            const float oy = world->GetTerrainHeightAt(ox, oz);
            if (world->WaterLevelAt(ox, oz) - oy > kT.wade_m ||
                std::abs(oy - by) > static_cast<float>(kT.strike_height_mm) / 1000.0f - 0.2f)
                continue;
            if (physics->authority_hit({ox, oy + 0.7f, oz}, {bx, by + 1.0f, bz}))
                continue;
            usable.push_back(off);
        }
        if (usable.size() >= kHunters.size()) {
            corner = Vec3{bx, by, bz};
            open_quadrants = std::move(usable);
            break;
        }
    }
    if (!corner)
        throw std::runtime_error("No dry 64 m square corner found in region (0, 0)");

    step({Support::Arrival(1, Support::StandingEye(*session, corner->x, corner->z))});
    session->Hunters()->SetAttackPlayers(false);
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
            if (kind && kind->attack) {
                const auto id = ai::CreatureId(registry, e);
                now.founders.push_back(id);
                if (alive(e)) {
                    now.hunters.push_back(id);
                } else {
                    // Founders persist as carcasses in this preset. Only the lifespan
                    // step can kill one here, and the player never strikes it.
                    const auto& mortal = registry.get<Comp::MortalComponent>(e);
                    EXPECT_TRUE(mortal.dead &&
                                (mortal.age_ticks >= mortal.lifespan_ticks ||
                                 registry.get<Comp::CreatureComponent>(e).hunger >= 1.0f))
                        << id;
                }
            } else if (alive(e)) {
                ++now.others;
            }
        }
        std::ranges::sort(now.hunters);
        std::ranges::sort(now.founders);
        EXPECT_EQ(std::ranges::adjacent_find(now.founders), now.founders.end());
        return now;
    };
    LongRun run;
    for (int i = 0; i < 30; ++i)
        step();
    const auto* policy = session->GetDistantPolicy();
    if (!policy || !policy->Bounds())
        throw std::runtime_error("Expected shipped distant policy with wildlife bounds");
    const auto square_of_pos = [](const Vec3& p) {
        return ai::DistantPolicy::SquareAt(std::llround(static_cast<double>(p.x) * 1000.0),
                                           std::llround(static_cast<double>(p.z) * 1000.0));
    };
    const auto square_of_entity = [&](entt::entity e) {
        if (const auto* coarse = registry.try_get<Comp::CreatureCoarseComponent>(e);
            coarse && coarse->tier == Comp::CreatureTier::Coarse)
            return ai::DistantPolicy::SquareAt(coarse->x_mm, coarse->z_mm);
        return square_of_pos(registry.get<Comp::TransformComponent>(e).position);
    };
    // Place one adult of each available hunting species inside its reach in distinct legal 64 m
    // squares around the corner. Move the saved coarse position too, so promotion cannot put it
    // back at its old site.
    std::vector<entt::entity> founders;
    for (const auto e : registry.view<Comp::CreatureComponent>()) {
        const auto* kind =
            session->GetSpeciesTable()->Find(registry.get<Comp::CreatureComponent>(e).species_id);
        if (kind && kind->attack && alive(e))
            founders.push_back(e);
    }
    std::ranges::sort(founders, {}, [&](entt::entity e) {
        const auto& owner = registry.get<Comp::CreatureRegionComponent>(e);
        return std::tuple{owner.owner_x != 0 || owner.owner_z != 0, owner.persistent_id};
    });
    std::vector<entt::entity> chosen;
    for (const auto* name : kHunters) {
        const auto found = std::ranges::find_if(founders, [&](entt::entity e) {
            return registry.get<Comp::CreatureComponent>(e).species_id ==
                   Comp::CreatureSpeciesId16(name);
        });
        if (found != founders.end())
            chosen.push_back(*found);
    }
    ai::DistantPopulation census;
    for (const auto e : registry.view<Comp::CreatureComponent, Comp::TransformComponent>()) {
        if (!alive(e) || std::ranges::find(chosen, e) != chosen.end())
            continue;
        policy->Arrive(
            census, square_of_entity(e), registry.get<Comp::CreatureComponent>(e).is_predator);
    }

    const auto at = avatars.front().position;
    std::vector<entt::entity> placed;
    std::set<ai::SquareKey> placed_squares;
    std::uint64_t encounter = 0;
    for (const auto e : chosen) {
        const auto species = registry.get<Comp::CreatureComponent>(e).species_id;
        const auto params = Support::Value(session->GetSpeciesTable()->Find(species)->attack);
        std::optional<Vec3> slot;
        for (const auto& off : open_quadrants) {
            Vec3 candidate{corner->x + off.x, 0.0f, corner->z + off.z};
            candidate.y = world->GetTerrainHeightAt(candidate.x, candidate.z);
            const auto sq = square_of_pos(candidate);
            if (placed_squares.contains(sq) || !policy->SquareOpen(census, sq, true))
                continue;
            if (std::hypot(static_cast<double>(candidate.x) - at.x,
                           static_cast<double>(candidate.z) - at.z) >
                static_cast<double>(params.reach_mm) / 1000.0 - 0.05)
                continue;
            slot = candidate;
            policy->Arrive(census, sq, true);
            placed_squares.insert(sq);
            break;
        }
        if (!slot)
            continue;
        // Survive even the longest first encounter, including the walk away. Over
        // hours a founder can starve whether or not players are prey.
        encounter = std::max(encounter,
                             2 * params.warn_ticks + params.chase_ticks + params.windup_ticks +
                                 2 * params.recover_ticks + kT.walk_ticks);
        const auto pos = *slot;
        MoveTo(registry, e, pos);
        auto& owner = registry.get<Comp::CreatureRegionComponent>(e);
        const auto region = ActiveRegionLedger::region_at(pos);
        owner.owner_x = region.x;
        owner.owner_z = region.z;
        owner.region_stamp = session->GetSimulationTickCount();
        auto& coarse = registry.get<Comp::CreatureCoarseComponent>(e);
        if (coarse.tier == Comp::CreatureTier::Coarse) {
            coarse.x_mm = std::llround(pos.x * 1000.0);
            coarse.y_mm = std::llround(pos.y * 1000.0);
            coarse.z_mm = std::llround(pos.z * 1000.0);
        }
        auto& genome = registry.get<Comp::CreatureGenomeComponent>(e);
        genome.age_ticks =
            std::max(genome.age_ticks, session->GetReproductionTuning().maturity_ticks);
        registry.get<Comp::MortalComponent>(e).age_ticks = genome.age_ticks;
        registry.get<Comp::CreatureLocomotionStateComponent>(e) = {};
        run.placed.push_back(ai::CreatureId(registry, e));
        placed.push_back(e);
    }
    run.distinct_squares = placed_squares.size();
    // Verify the complete living population obeys the shipped square density bounds.
    ai::DistantPopulation verified;
    for (const auto e : registry.view<Comp::CreatureComponent, Comp::TransformComponent>())
        if (alive(e))
            policy->Arrive(verified,
                           square_of_entity(e),
                           registry.get<Comp::CreatureComponent>(e).is_predator);
    for (const auto& [sq, load] : verified.squares) {
        (void)sq;
        EXPECT_LE(load.predators, policy->Bounds()->predators_per_square);
        EXPECT_LE(load.animals, policy->Bounds()->animals_per_square);
    }

    std::vector<bool> engaged(placed.size());
    run.curve.push_back(count());
    session->Hunters()->SetAttackPlayers(attack);
    std::uint32_t health = kFullHealth;
    const auto target_key = SessionBodyKey(1);
    const auto id = target_key.id;
    for (int i = 1; i <= ticks; ++i) {
        step();
        for (std::size_t j = 0; j < placed.size(); ++j) {
            const auto e = placed[j];
            if (!registry.valid(e) || !registry.all_of<Comp::CreatureComponent>(e) ||
                ai::CreatureId(registry, e) != run.placed[j] ||
                (!alive(e) && static_cast<std::uint64_t>(i) <= encounter))
                throw std::runtime_error("Lost a hunter beside the player at tick " +
                                         std::to_string(i));
            if (const auto* threat = registry.try_get<Threat>(e);
                threat && threat->stage != Stage::Leave && !engaged[j]) {
                engaged[j] = true;
                ++run.engaged;
            }
        }
        const auto now_tick = session->GetSimulationTickCount();
        for (const auto& impact : session->BodyCombat().impacts) {
            if (impact.tick == now_tick && impact.id.action.key.kind == body::BodyKind::Creature &&
                impact.id.target == target_key && impact.damage != 0)
                ++run.strikes_by_hunter[impact.id.action.key.id];
        }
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
        std::printf("attack %d: %zu strikes (%zu attackers), %zu deaths; hunters/others",
                    attack ? 1 : 0,
                    run.strikes,
                    run.strikes_by_hunter.size(),
                    run.deaths);
        for (const auto& now : run.curve)
            std::printf(" %zu/%zu", now.hunters.size(), now.others);
        std::printf("\n");
        const auto first = run.curve.front();
        ASSERT_FALSE(first.hunters.empty());
        ASSERT_GE(run.placed.size(), kT.hunters_per_player);
        EXPECT_EQ(run.distinct_squares, run.placed.size());
        ASSERT_GT(first.others, 0u);
        for (const auto& now : run.curve) {
            // No new regions, predator mating or coarse births in this stationary run.
            // A dead founder cannot be replaced by another identity.
            EXPECT_EQ(now.founders, first.founders);
            EXPECT_TRUE(std::ranges::includes(first.hunters, now.hunters));
            EXPECT_GE(now.hunters.size() * 2, first.hunters.size());
            EXPECT_GE(now.others * 2, first.others);
            EXPECT_LE(now.others, first.others * 2);
        }
    }
    EXPECT_EQ(runs[0].strikes, 0u);
    EXPECT_TRUE(runs[0].strikes_by_hunter.empty());
    EXPECT_EQ(runs[0].engaged, 0u);
    EXPECT_EQ(runs[0].placed, runs[1].placed);
    // Two awake hunters in distinct legal squares each land at least one successful attack.
    EXPECT_GE(runs[1].engaged, kT.hunters_per_player);
    EXPECT_GE(runs[1].strikes, kT.hunters_per_player);
    EXPECT_GE(runs[1].strikes_by_hunter.size(), kT.hunters_per_player);
    std::size_t attributed_strikes = 0;
    for (const auto& [attacker, hits] : runs[1].strikes_by_hunter) {
        EXPECT_GT(hits, 0u) << attacker;
        EXPECT_TRUE(std::ranges::binary_search(runs[1].curve.front().founders, attacker))
            << attacker;
        attributed_strikes += hits;
    }
    EXPECT_EQ(attributed_strikes, runs[1].strikes);
    EXPECT_LE(runs[1].strikes, 1 + (static_cast<std::uint64_t>(ticks) - 1) / kT.strike_gap_ticks);
    ASSERT_EQ(runs[0].curve.size(), runs[1].curve.size());
    // The player never fights back. Require exactly the same survivors at each age,
    // including natural attrition among the animals outside this encounter.
    for (std::size_t i = 0; i < runs[0].curve.size(); ++i)
        EXPECT_EQ(runs[0].curve[i].hunters, runs[1].curve[i].hunters) << i;
}

} // namespace
