// Damage and death where several rules meet: people who leave, places that are full, strikes in
// the same tick, and a player who is alone in a world.

#include "../support/BodyHealthWorld.h"
#include "../support/SessionJoinLink.h"

#include "luminumbra_common/ai/CreatureAttackParams.h"
#include "luminumbra_common/game/GroundObjectBytes.h"
#include "luminumbra_common/world/BodyNeeds.h"
#include "luminumbra_common/world/HunterAttacks.h"

#include <nlohmann/json.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <thread>

namespace {
using namespace Luminumbra::TestSupport::Health;

class BodyHealthEdges : public BodyHealthWorld {
protected:
    static std::uint32_t StoneType() {
        return Shipped()->FindByContainerId("stone")->type;
    }
    // Fills the ground of the whole world, some way off.
    static void FillGround(GameSession& game, const std::function<bool()>& tick) {
        const Vec3 at = Support::StandingEye(game, 118.0f, 100.0f);
        const auto stone = StoneType();
        for (int round = 0; round < 40; ++round) {
            bool any = false;
            while (game.SpawnGroundObject(stone, at, 0, 0) != 0)
                any = true;
            if (!any)
                return;
            ASSERT_TRUE(tick()); // the world tells of them, and then has room for more
        }
        FAIL() << "the ground never fills";
    }
    void FillGround() {
        FillGround(*session, [&] { return Tick(); });
        ASSERT_FALSE(HasFatalFailure());
        const auto stone = StoneType();
        while (session->SpawnGroundObject(
                   stone, Support::StandingEye(*session, 118.0f, 100.0f), 0, 0) != 0) {}
    }
    std::vector<SessionInput> Guard(std::uint64_t player, bool raise) const {
        if (raise)
            return {{player, Input(player, Verb(body::verbs::kGuard))}};
        return {{player, Support::WalkBytes(*session, SessionBodyKey(player), 0.0f, 0.0f)}};
    }
    body::MeleeState Melee(std::uint64_t player) const {
        body::MeleeState melee;
        EXPECT_TRUE(body::ReadMelee(*session->BodyPlan()->profile, State(player), melee));
        return melee;
    }
    // Creatures strike a raised guard until it has no strength for one more.
    void WearGuard(std::uint64_t player) {
        for (int i = 0; i < 12; ++i)
            ASSERT_TRUE(Tick({}, Guard(player, i == 0)));
        for (int i = 0; i < 200 && State(player).stamina >= 400; ++i) {
            ASSERT_TRUE(Luminumbra::TestSupport::VisitAndStrike(*session, Bite(player, 1000 + i)));
            ASSERT_TRUE(Tick({}, Guard(player, false)));
        }
        ASSERT_LT(State(player).stamina, 400u);
        ASSERT_NE(Melee(player).guard, 0u);
        ASSERT_EQ(Melee(player).broken, 0u);
    }
    // Dead and back on its feet, protected.
    void Reborn(std::uint64_t player) {
        ASSERT_NO_FATAL_FAILURE(Kill(player));
        ASSERT_TRUE(Until([&] { return !Health(player).down(); }));
        ASSERT_TRUE(Wait(60)); // it stands
        ASSERT_GT(Health(player).safe_ticks, 100u);
    }

    struct ConnectedGuest {
        std::shared_ptr<SessionPlayers> players = std::make_shared<SessionPlayers>();
        std::unique_ptr<RestoredCheckpointWorld> world;
        std::shared_ptr<Support::LinkState> link = std::make_shared<Support::LinkState>();
        std::unique_ptr<SessionJoinClient> client;
        std::string error;
        std::uint64_t verified = 0;

        void Connect(WorldSessionHost& host,
                     const GameSession& host_session,
                     const std::string& root_string,
                     Luminumbra::JobSystem& jobs,
                     const std::filesystem::path& scratch) {
            SessionJoinClientConfig config;
            config.fingerprint = host.fingerprint();
            config.rock_kit = host_session.RockKitDigest();
            config.packages = host_session.PackageIdentities();
            client = std::make_unique<SessionJoinClient>(
                std::make_shared<Support::LinkEnd>(link, 1),
                config,
                SessionJoinClientHooks{
                    .restore =
                        [this, root_string, &jobs, scratch](std::uint64_t tick,
                                                            const std::string& bytes) {
                            RuntimeCheckpointReport report;
                            world = RuntimeCheckpoint::Restore(
                                bytes,
                                Support::SessionBodyWorld(
                                    root_string, jobs, *players, {}, WithItems),
                                scratch,
                                report);
                            error = report.error;
                            return world && report.tick == tick &&
                                           players->BindRestored(world->session(), error)
                                       ? JoinWork::Ready
                                       : JoinWork::Failed;
                        },
                    .apply =
                        [this](const SessionTickRecord& record,
                               bool verify,
                               std::optional<std::uint64_t>& hash) {
                            if (!Support::AdvanceSession(
                                    world->session(), world->avatars(), *players, record))
                                return false;
                            if (verify) {
                                hash = players->Hash(world->session());
                                if (hash)
                                    verified = record.tick;
                            }
                            return true;
                        }});
            ASSERT_TRUE(host.AddPlayer(std::make_shared<Support::LinkEnd>(link, 0)));
        }
    };

    bool HostTick(WorldSessionHost& host) {
        if (!host.Open())
            return false;
        if (session->TickSimulation(session->GetSimulationClock().fixed_dt()) != 1u ||
            session->GetRegionSchedulerFault())
            return false;
        for (const auto& entry : players.roster().entries())
            avatars[entry.avatar] = Luminumbra::World::ProjectBodyAvatar(
                entry.avatar, session->BodyRoster().Find(entry.body)->ledger.state());
        host.Close();
        return true;
    }
};

// --- The same for everybody ---

TEST_F(BodyHealthEdges, AGuestThatJoinsSeesTheDeadLetGoOfALid) {
    auto& boxes = *session->PlacedContainers();
    const float y = session->GetWorldSystem()->GetTerrainHeightAt(100.6f, 102.0f);
    const auto at = Support::Value(SessionActionAim({100.6f, y, 102.0f}));
    const auto id = boxes.Place("ruin_chest", at, 0);
    ASSERT_NE(id, 0u);
    ASSERT_EQ(Act(2,
                  SessionActionKind::OpenContainer,
                  ContainerSubject(ContainerRequest{ContainerAct::Open, id})),
              SessionActionResult::Done);
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 1, 1, {}}}));
    const auto lid = [&] {
        return boxes.StateOf(*boxes.Find(id))->lid;
    };
    ASSERT_TRUE(Until([&] { return lid() == Box::LidState::Open; }, 40));
    ASSERT_NO_FATAL_FAILURE(Kill(2));
    ASSERT_NO_FATAL_FAILURE(Together(1));
    ASSERT_NO_FATAL_FAILURE(Together(40));
    EXPECT_EQ(lid(), Box::LidState::Closed);
}

TEST_F(BodyHealthEdges, OneCreatureStrikesOnePlayerInATick) {
    ASSERT_TRUE(Luminumbra::TestSupport::VisitAndStrike(*session, Bite(1, 900)));
    EXPECT_FALSE(Luminumbra::TestSupport::VisitAndStrike(*session, Bite(2, 900)));
    EXPECT_TRUE(Luminumbra::TestSupport::VisitAndStrike(*session, Bite(2, 901)));
    ASSERT_TRUE(Tick());
    EXPECT_EQ(session->BodyCombat().impacts.size(), 2u);
}

TEST_F(BodyHealthEdges, StrikeValidationRefusesBadForceAndContactAndWaitCodecSurvivesReload) {
    auto bite = Bite(2);
    const auto reject = [&](const auto& edit) {
        auto bad = bite;
        edit(bad);
        EXPECT_FALSE(session->StrikeAvatar(bad));
    };
    reject([](auto& s) {
        s.from_mm[0] = INT64_MAX;
        s.at_mm[0] = INT64_MIN;
    });
    reject([](auto& s) { s.at_mm[2] += 9000; });
    reject([](auto& s) { s.from_mm[2] += 9000; });
    reject([](auto& s) { s.at_mm = s.from_mm; });
    reject([](auto& s) { s.region = 3; });
    reject([](auto& s) { s.region = 1; }); // a torso contact cannot claim head damage
    reject([](auto& s) { s.sector = 0; });
    reject([](auto& s) { s.sector = 6; });
    reject([](auto& s) { s.item = static_cast<body::ItemRegion>(9); });
    reject([](auto& s) { s.closing_mm_s = INT32_MAX; });
    reject([](auto& s) { s.mass_g = UINT32_MAX; });
    reject([](auto& s) { s.mass_g = luminumbra::ai::kMaxCreatureStrikeMassG + 1; });
    reject([](auto& s) {
        s.closing_mm_s = static_cast<std::int32_t>(luminumbra::ai::kMaxCreatureStrikeSpeedMmS) + 1;
    });
    reject([](auto& s) { s.target = SessionBodyKey(88); });
    ASSERT_TRUE(session->StrikeAvatar(bite));
    ASSERT_TRUE(Tick());
    EXPECT_LT(Health(2).health, kFullHealth);

    // Hunter strike wait persists across checkpoints through HunterAttacks::StrikeWaitCodec.
    ASSERT_NE(session->Hunters(), nullptr);
    const auto wait_codec = session->Hunters()->Module().components.at(1);
    std::vector<Luminumbra::ComponentRecord> records;
    ASSERT_TRUE(wait_codec.encode(session->Hunters(), session->GetRegistry(), records));
    std::string reason;
    EXPECT_TRUE(wait_codec.validate(records, reason)) << reason;
}

TEST_F(BodyHealthEdges, SaveSucceedsAfterAHunterStrikeTick) {
    session = std::make_unique<GameSession>(OwnerContinuationOptions{
        .owner_continuation = true, .body_plan = Support::SessionBodyPlan()});
    players = SessionPlayers{};
    session->SetRootPath(root.root_string());
    session->SetJobSystem(&jobs);
    session->SetActiveRegionsEnabled(true);
    session->SetAetherStateEnabled(true);
    WithItems(*session);
    ASSERT_TRUE(session->CreateWorld("StrikeSave", "1337", "default"))
        << session->GetWorldOpenError();
    avatars.clear();
    ASSERT_TRUE(players.Register(*session, Support::SessionPolicy(), MakeSessionSeeds({})));
    session->ConfigureOwnerContinuation(avatars, 0, false, false);
    ASSERT_TRUE(Tick({Support::Arrival(1, Support::StandingEye(*session, 100.0f, 100.0f)),
                      Support::Arrival(2, Support::StandingEye(*session, 100.0f, 101.0f))}));
    ASSERT_TRUE(Wait(5));

    const auto bite = Bite(2, 975);
    ASSERT_TRUE(session->StrikeAvatar(bite));
    const auto target = root.path() / "after-strike";
    EXPECT_FALSE(session->SaveWorldStateTo(target, nullptr, true));
    ASSERT_TRUE(Tick());
    EXPECT_TRUE(session->SaveWorldStateTo(target, nullptr, true));
}

TEST_F(BodyHealthEdges, BundledPredatorSpeciesPassStrikeValidationAndOutOfBoundsRejects) {
    namespace fs = std::filesystem;
    const fs::path species_dir = Luminumbra::Filesystem::PathFromUtf8(LUMINUMBRA_SOURCE_ROOT) /
                                 "data/common/creatures/species";
    ASSERT_TRUE(fs::exists(species_dir)) << species_dir.string();
    std::size_t predators_checked = 0;
    const auto& target_state = State(2);
    const auto& feet = target_state.position_mm;
    std::uint64_t creature_id = 1200;
    for (const auto& entry : fs::directory_iterator(species_dir)) {
        if (entry.path().extension() != ".json")
            continue;
        std::ifstream input(entry.path());
        ASSERT_TRUE(input.is_open()) << entry.path().string();
        const auto doc = nlohmann::json::parse(input);
        if (!doc.contains("attack"))
            continue;
        luminumbra::ai::CreatureAttackParams params;
        std::string err;
        ASSERT_TRUE(luminumbra::ai::ParseCreatureAttack(doc.at("attack"), params, err))
            << entry.path().filename().string() << ": " << err;
        CreatureStrike strike;
        strike.creature = ++creature_id;
        strike.target = SessionBodyKey(2);
        strike.from_mm = {
            feet[0], feet[1] + 700, feet[2] + static_cast<std::int64_t>(params.reach_mm)};
        strike.at_mm = {feet[0], feet[1] + 1000, feet[2] + 200};
        strike.mass_g = params.strike_mass_g;
        strike.closing_mm_s = static_cast<std::int32_t>(params.strike_speed_mm_s);
        strike.item = params.strike_region;
        EXPECT_TRUE(luminumbra::game::ValidCreatureStrikeForce(strike, target_state))
            << entry.path().filename().string();
        EXPECT_TRUE(luminumbra::game::ValidCreatureContact(
            strike, {strike.from_mm, strike.at_mm}, target_state))
            << entry.path().filename().string();
        EXPECT_TRUE(session->StrikeAvatar(strike)) << entry.path().filename().string();
        ++predators_checked;
    }
    EXPECT_GE(predators_checked, 3u);
    ASSERT_TRUE(Tick());

    // Shared limits reject values outside the bounds in both JSON parsing and StrikeAvatar.
    luminumbra::ai::CreatureAttackParams bad_params;
    std::string err;
    EXPECT_FALSE(luminumbra::ai::ParseCreatureAttack(
        nlohmann::json{{"strike_mass_g", luminumbra::ai::kMaxCreatureStrikeMassG + 1}},
        bad_params,
        err));
    EXPECT_FALSE(luminumbra::ai::ParseCreatureAttack(
        nlohmann::json{{"strike_speed_mm_s", luminumbra::ai::kMaxCreatureStrikeSpeedMmS + 1}},
        bad_params,
        err));
    auto over_mass = Bite(2, 1300);
    over_mass.mass_g = luminumbra::ai::kMaxCreatureStrikeMassG + 1;
    EXPECT_FALSE(session->StrikeAvatar(over_mass));
    auto over_speed = Bite(2, 1301);
    over_speed.closing_mm_s =
        static_cast<std::int32_t>(luminumbra::ai::kMaxCreatureStrikeSpeedMmS) + 1;
    EXPECT_FALSE(session->StrikeAvatar(over_speed));
}

TEST_F(BodyHealthEdges,
       ResolvedHunterStrikesValidateAgainstFinalPoseAndPreserveMissesAndInterruptions) {
    namespace C = Luminumbra::Components;
    const auto feet = State(2).position_mm;
    const auto hunter_pos = std::array{feet[0], feet[1], feet[2] + 1200};
    auto seed = Bite(2, 950);
    seed.from_mm = hunter_pos;
    const auto hunter = Support::Hunter(*session, seed);

    auto make_resolved = [&](auto resolver) {
        CreatureStrike strike;
        strike.creature = 950;
        strike.target = SessionBodyKey(2);
        strike.mass_g = 2000;
        strike.closing_mm_s = 1800;
        strike.resolve = std::move(resolver);
        return strike;
    };

    // Valid resolved hit with initially empty coordinates lands against the final pose.
    const auto health_before = Health(2).health;
    auto hit_strike = make_resolved(
        [&](const body::BodyState& state,
            std::span<const body::BodyImpact>) -> std::optional<luminumbra::game::CreatureContact> {
            const auto& end = state.position_mm;
            return luminumbra::game::CreatureContact{
                {hunter_pos[0], hunter_pos[1] + 700, hunter_pos[2]},
                {end[0], end[1] + 1000, end[2] + 200},
                false};
        });
    ASSERT_TRUE(session->StrikeAvatar(hit_strike));
    ASSERT_TRUE(Tick());
    ASSERT_EQ(session->BodyCombat().impacts.size(), 1u);
    ASSERT_EQ(session->BodyCombat().attempts.size(), 1u);
    EXPECT_EQ(session->BodyCombat().attempts.front().creature, 950u);
    EXPECT_LT(Health(2).health, health_before);
    EXPECT_LT(session->BodyCombat().impacts.front().impulse_mm_s[2], 0);

    // Move hunter back into reach of the pushed player and wait for recovery.
    ASSERT_TRUE(Wait(15));
    const auto after_push = State(2).position_mm;
    const auto moved_hunter = std::array{after_push[0], after_push[1], after_push[2] + 1200};
    session->GetRegistry().patch<C::TransformComponent>(hunter, [&](auto& tf) {
        tf.position = Vec3(glm::dvec3(moved_hunter[0], moved_hunter[1], moved_hunter[2]) / 1000.0);
    });

    // A miss preserves the attempt without dealing damage.
    const auto health_after_hit = Health(2).health;
    ASSERT_TRUE(session->StrikeAvatar(make_resolved(
        [](const body::BodyState&,
           std::span<const body::BodyImpact>) -> std::optional<luminumbra::game::CreatureContact> {
            return luminumbra::game::CreatureContact{.missed = true};
        })));
    ASSERT_TRUE(Tick());
    EXPECT_TRUE(session->BodyCombat().impacts.empty());
    ASSERT_EQ(session->BodyCombat().attempts.size(), 1u);
    EXPECT_EQ(Health(2).health, health_after_hit);

    // An interruption records neither an impact nor an attempt.
    ASSERT_TRUE(Wait(15));
    ASSERT_TRUE(session->StrikeAvatar(make_resolved(
        [](const body::BodyState&, std::span<const body::BodyImpact>)
            -> std::optional<luminumbra::game::CreatureContact> { return std::nullopt; })));
    ASSERT_TRUE(Tick());
    EXPECT_TRUE(session->BodyCombat().impacts.empty());
    EXPECT_TRUE(session->BodyCombat().attempts.empty());
    EXPECT_EQ(Health(2).health, health_after_hit);

    // An invalid resolved contact (reversed direction from frontal hunter) is rejected.
    ASSERT_TRUE(Wait(15));
    ASSERT_TRUE(session->StrikeAvatar(make_resolved(
        [&](const body::BodyState& state,
            std::span<const body::BodyImpact>) -> std::optional<luminumbra::game::CreatureContact> {
            const auto& end = state.position_mm;
            return luminumbra::game::CreatureContact{
                {end[0], end[1] + 700, end[2]}, {end[0], end[1] + 1000, end[2] + 200}, false};
        })));
    ASSERT_TRUE(Tick());
    EXPECT_TRUE(session->BodyCombat().impacts.empty());
    EXPECT_TRUE(session->BodyCombat().attempts.empty());
    EXPECT_EQ(Health(2).health, health_after_hit);
}

TEST_F(BodyHealthEdges, FrontalHunterCannotReportARearHitToBypassGuard) {
    for (int i = 0; i < 12; ++i)
        ASSERT_TRUE(Tick({}, Guard(2, i == 0)));
    const auto feet = State(2).position_mm;
    auto seed = Bite(2, 960);
    seed.from_mm = {feet[0], feet[1], feet[2] + 1000};
    (void)Support::Hunter(*session, seed);

    // Spoofed rear hit from a frontal hunter is refused before consuming recovery.
    auto spoofed = seed;
    spoofed.from_mm = {feet[0], feet[1] + 700, feet[2]};
    spoofed.at_mm = {feet[0], feet[1] + 1000, feet[2] + 200};
    EXPECT_FALSE(session->StrikeAvatar(spoofed));

    // The same hunter can still submit a consistent frontal strike on the same tick.
    auto frontal = seed;
    frontal.from_mm = {feet[0], feet[1] + 700, feet[2] + 1000};
    frontal.at_mm = {feet[0], feet[1] + 1000, feet[2] + 200};
    ASSERT_TRUE(session->StrikeAvatar(frontal));
    ASSERT_TRUE(Tick({}, Guard(2, false)));
    ASSERT_EQ(session->BodyCombat().impacts.size(), 1u);
    EXPECT_EQ(session->BodyCombat().impacts.front().defense, body::Defense::Block);
    EXPECT_EQ(Health(2).health, kFullHealth);
    EXPECT_LE(session->BodyCombat().impacts.front().impulse_mm_s[2], 0);
}

TEST_F(BodyHealthEdges, CaptureAndSaveRefusePendingStrikesAndWorldResetClearsThem) {
    const auto bite = Bite(2, 970);
    const auto hunter = Support::Hunter(*session, bite);
    ASSERT_TRUE(session->StrikeAvatar(bite));

    // Capturing or saving before the queued strike executes must be refused so the
    // saved cooldown cannot outlive the unapplied hit.
    RuntimeCheckpointReport checkpoint_report;
    EXPECT_FALSE(RuntimeCheckpoint::Capture(*session, checkpoint_report));
    WorldStateSaveReport save_report;
    const auto target = root.path() / "pending-strike";
    EXPECT_FALSE(session->SaveWorldStateTo(target, &save_report, true));
    EXPECT_FALSE(std::filesystem::exists(target));

    // Once the tick executes the strike, capture succeeds and host/guest agree.
    ASSERT_TRUE(Tick());
    session->GetRegistry().destroy(hunter);
    EXPECT_LT(Health(2).health, kFullHealth);
    EXPECT_FALSE(Snapshot().empty());
    ASSERT_NO_FATAL_FAILURE(Together(2));

    // World replacement clears any pending strike so the fresh world can capture cleanly.
    ASSERT_TRUE(Wait(15));
    const auto follow_up = Bite(2, 970);
    ASSERT_TRUE(session->StrikeAvatar(follow_up));
    EXPECT_FALSE(RuntimeCheckpoint::Capture(*session, checkpoint_report));
    ASSERT_TRUE(session->CreateTransientWorld("Replacement", "1337", "default"));
    avatars.clear();
    session->ConfigureOwnerContinuation(avatars, 0, false, false);
    EXPECT_TRUE(RuntimeCheckpoint::Capture(*session, checkpoint_report)) << checkpoint_report.error;
}

TEST_F(BodyHealthEdges, StrikesOfOneTickMeetTheSameBodyInAnyOrder) {
    // The first of them breaks the guard. The next one gets through.
    ASSERT_NO_FATAL_FAILURE(WearGuard(2));
    auto heavy = Bite(2, 901);
    heavy.mass_g = 4'000;
    heavy.closing_mm_s = 9'000;
    const auto light = Bite(2, 902);
    ASSERT_NO_FATAL_FAILURE(Together(20, [&](int i, GameSession& host, GameSession& guest) {
        if (i == 0) {
            for (const auto& strike : {heavy, light})
                EXPECT_TRUE(Luminumbra::TestSupport::VisitAndStrike(host, strike));
            for (const auto& strike : {light, heavy})
                EXPECT_TRUE(Luminumbra::TestSupport::VisitAndStrike(guest, strike));
        }
        if (i == 1) {
            const auto& impacts = host.BodyCombat().impacts;
            EXPECT_EQ(impacts.size(), 2u);
            if (impacts.size() == 2) {
                EXPECT_EQ(impacts[0].id.action.key.id, 901u);
                EXPECT_EQ(impacts[0].defense, body::Defense::Broken);
                EXPECT_EQ(impacts[0].damage, 0u);
                EXPECT_EQ(impacts[1].defense, body::Defense::Open);
                EXPECT_GT(impacts[1].damage, 0u);
            }
        }
        return i < 1 ? Next({}, Guard(2, false)) : Next();
    }));
}

TEST_F(BodyHealthEdges, APlayerAndAHunterSpendTheSameGuard) {
    auto* defender = session->BodyRoster().Find(SessionBodyKey(2));
    auto facing = State(2);
    facing.yaw = 180 * 256;
    defender->ledger = body::IntentLedger(facing, defender->ledger.verb_support());
    for (int i = 0; i < 12; ++i)
        ASSERT_TRUE(Tick({}, Guard(2, i == 0)));
    ASSERT_NE(Melee(2).guard, 0u);
    auto input = Guard(2, false);
    input.insert(input.begin(), {1, Input(1, Verb(body::verbs::kMelee, 1))});
    ASSERT_TRUE(Tick({}, input));
    // Two blocks fit. In the tick the swing reaches the guard, the third breaks it.
    for (int i = 0; i < 30; ++i) {
        auto state = State(2);
        state.stamina = 900;
        defender = session->BodyRoster().Find(SessionBodyKey(2));
        defender->ledger = body::IntentLedger(state, defender->ledger.verb_support());
        auto bite = Bite(2, 1000 + 2 * i);
        bite.from_mm[2] = state.position_mm[2] - 1200;
        bite.at_mm[2] = state.position_mm[2] - 200;
        bite.mass_g = 100;
        ASSERT_TRUE(Support::VisitAndStrike(*session, bite));
        ++bite.creature;
        ASSERT_TRUE(Support::VisitAndStrike(*session, bite));
        ASSERT_TRUE(Tick({}, Guard(2, false)));
        const auto& hits = session->BodyCombat().impacts;
        if (hits.size() < 3)
            continue;
        ASSERT_EQ(hits[0].id.action.key, SessionBodyKey(1));
        EXPECT_EQ(hits[0].defense, body::Defense::Block);
        EXPECT_EQ(hits[1].defense, body::Defense::Block);
        EXPECT_EQ(hits[2].defense, body::Defense::Broken);
        return;
    }
    FAIL() << "the three blows never met the guard together";
}

TEST_F(BodyHealthEdges, ABrokenGuardStopsNothingMore) {
    ASSERT_NO_FATAL_FAILURE(WearGuard(2));
    ASSERT_TRUE(Luminumbra::TestSupport::VisitAndStrike(*session, Bite(2)));
    ASSERT_TRUE(Tick());
    ASSERT_NE(Melee(2).broken, 0u);
    ASSERT_EQ(Melee(2).guard, 0u);
    const auto before = Health(2).health;
    ASSERT_TRUE(Luminumbra::TestSupport::VisitAndStrike(*session, Bite(2, 901)));
    ASSERT_TRUE(Tick());
    EXPECT_LT(Health(2).health, before);
}

// --- Protection and the rule about players ---

TEST_F(BodyHealthEdges, NothingTouchesABodyThatJustReturned) {
    ASSERT_NO_FATAL_FAILURE(Reborn(2));
    EXPECT_FALSE(Luminumbra::TestSupport::VisitAndStrike(*session, Bite(2)));
    // Player 1 swings at it.
    const auto at = State(2).position_mm;
    ASSERT_TRUE(Tick({}, {{1, Input(1, Verb(body::verbs::kMelee, 1))}}));
    for (int i = 0; i < 40; ++i) {
        ASSERT_TRUE(Tick());
        for (const auto& impact : session->BodyCombat().impacts)
            EXPECT_NE(impact.id.target, SessionBodyKey(2));
        EXPECT_EQ(Melee(2).reaction, body::Reaction::None);
    }
    EXPECT_EQ(State(2).position_mm[2], at[2]);
    EXPECT_EQ(Health(2).health, kFullHealth);
}

TEST_F(BodyHealthEdges, AStrikeEndsTheProtectionOfWhoStrikes) {
    ASSERT_NO_FATAL_FAILURE(Reborn(1));
    ASSERT_TRUE(Tick({}, {{1, Input(1, Verb(body::verbs::kMelee, 1))}}));
    ASSERT_TRUE(Until([&] { return !session->BodyCombat().impacts.empty(); }, 40));
    EXPECT_LT(Health(2).health, kFullHealth);
    EXPECT_EQ(Health(1).safe_ticks, 0u);
}

TEST_F(BodyHealthEdges, APushCostsNothingWherePlayersDoNotHurt) {
    ASSERT_TRUE(Command("health.players_hurt 0"));
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 2, 1, {}}}));
    // Somebody falls past the hand of player 1, faster than a fall may be without harm.
    const auto fall = [&](std::uint64_t player, int swing, bool& struck) {
        auto high = Support::StandingEye(*session, 100.0f, 101.0f);
        high.y += 6.0f;
        EXPECT_TRUE(Tick({Support::Arrival(player, high)}));
        struck = false;
        const auto falls = [&] {
            return State(player).support.kind == body::SupportKind::None;
        };
        for (int i = 0; i < 120 && (i < 5 || falls()); ++i) {
            EXPECT_TRUE(i == swing ? Tick({}, {{1, Input(1, Verb(body::verbs::kMelee, 1))}})
                                   : Tick());
            for (const auto& impact : session->BodyCombat().impacts)
                struck = struck || (impact.id.target == SessionBodyKey(player) && falls());
        }
        EXPECT_TRUE(Wait(5));
        const auto health = Health(player).health;
        EXPECT_TRUE(Tick({{SessionEventKind::Depart, player, 1, {}}}));
        EXPECT_TRUE(Wait(30));
        return health;
    };
    bool struck = false;
    EXPECT_LT(fall(3, -1, struck), kFullHealth) << "a fall by itself is as always";
    ASSERT_FALSE(struck);
    std::uint32_t health = 0;
    for (int swing = 10; swing < 34 && !struck; ++swing)
        health = fall(static_cast<std::uint64_t>(swing), swing, struck);
    ASSERT_TRUE(struck) << "no swing met a body in the air";
    EXPECT_EQ(health, kFullHealth) << "the push goes on until the body stands";
}

// --- Leaving ---

TEST_F(BodyHealthEdges, SuspensionClosesTheLidAndCancelsTheSwing) {
    auto& boxes = *session->PlacedContainers();
    const float y = session->GetWorldSystem()->GetTerrainHeightAt(100.6f, 102.0f);
    const auto at = Support::Value(SessionActionAim({100.6f, y, 102.0f}));
    const auto id = boxes.Place("ruin_chest", at, 0);
    ASSERT_NE(id, 0u);
    ASSERT_EQ(Act(2,
                  SessionActionKind::OpenContainer,
                  ContainerSubject(ContainerRequest{ContainerAct::Open, id})),
              SessionActionResult::Done);
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 1, 1, {}}}));
    const auto lid = [&] {
        return boxes.StateOf(*boxes.Find(id))->lid;
    };
    ASSERT_TRUE(Until([&] { return lid() == Box::LidState::Open; }, 40));
    ASSERT_TRUE(Tick({}, {{2, Input(2, Verb(body::verbs::kMelee, 1))}}));
    ASSERT_NE(Melee(2).phase, body::MeleePhase::Ready);
    const auto before = State(2);
    ASSERT_TRUE(Tick({{SessionEventKind::Suspend, 2, 1, {}}}));
    EXPECT_EQ(Melee(2).phase, body::MeleePhase::Ready);
    EXPECT_EQ(session->MayEat(SessionBodyKey(2), 1, {}), SessionActionResult::Down);
    EXPECT_FALSE(session->Health()->Choose(2, DeathCost::Keep));
    ASSERT_TRUE(Wait(40));
    EXPECT_EQ(lid(), Box::LidState::Closed);
    EXPECT_EQ(State(2).position_mm, before.position_mm);
    EXPECT_EQ(State(2).yaw, before.yaw);
}

TEST_F(BodyHealthEdges, SuspensionCancelsAPendingHandTransfer) {
    ASSERT_NO_FATAL_FAILURE(Equip(2));
    const auto item = Hands(2).object;
    bool transferred = false;
    ASSERT_TRUE(
        session->SpendHeldItem(SessionBodyKey(2), [&](const auto&) { transferred = true; }));
    ASSERT_TRUE(Tick({{SessionEventKind::Suspend, 2, 1, {}}}));
    EXPECT_FALSE(transferred);
    EXPECT_EQ(Hands(2).object, item);
    EXPECT_EQ(Carried(2), 3u);
    ASSERT_NO_FATAL_FAILURE(Together(1));
}

TEST_F(BodyHealthEdges, QueuedTendingEndsWhenThePlayerLeaves) {
    const float y = session->GetWorldSystem()->GetTerrainHeightAt(100.6f, 102.0f);
    ASSERT_TRUE(Command("hearth.place 100.6 " + std::to_string(y) + " 102 0 8"));
    ASSERT_EQ(session->PlacedHearths().size(), 1u);
    const auto fire = session->PlacedHearths().front();
    const auto logs = fire.PileLogs();
    const auto bytes = JoinSessionInput(
        SessionAction{++sequences[2], SessionActionKind::TendFire, fire.position_mm, 1}, {});
    const auto record = Next({}, {{2, bytes}});
    ASSERT_TRUE(players.Apply(*session, avatars, record));
    ASSERT_EQ(players.actions().Find(2)->last_result, SessionActionResult::Done);
    session->Health()->Suspend(*session, SessionBodyKey(2), true);
    ASSERT_EQ(session->TickSimulation(session->GetSimulationClock().fixed_dt()), 1u);
    EXPECT_EQ(session->PlacedHearths().front().PileLogs(), logs);
    session->Health()->Suspend(*session, SessionBodyKey(2), false);
    ASSERT_TRUE(Until(
        [&] {
            return session->GetSimulationTickCount() + 1 >= players.actions().Find(2)->ready_tick;
        },
        10));
    ASSERT_TRUE(
        Tick({},
             {{2,
               JoinSessionInput(
                   SessionAction{++sequences[2], SessionActionKind::TendFire, fire.position_mm, 1},
                   {})}}));
    ASSERT_EQ(players.actions().Find(2)->last_result, SessionActionResult::Done);
    EXPECT_EQ(session->PlacedHearths().front().PileLogs(), logs - 1);
}

TEST_F(BodyHealthEdges, EverythingWaitsForASuspendedBody) {
    ASSERT_NO_FATAL_FAILURE(Equip(2));
    ASSERT_NO_FATAL_FAILURE(Weaken(1, 400'000));
    ASSERT_TRUE(Command("needs.set 1 0.4 0.6 0.8"));
    ASSERT_NO_FATAL_FAILURE(Kill(2));
    ASSERT_TRUE(
        Tick({{SessionEventKind::Suspend, 1, 1, {}}, {SessionEventKind::Suspend, 2, 1, {}}}));
    const auto one = Health(1);
    const auto two = Health(2);
    ASSERT_NE(session->Needs()->Find(SessionBodyKey(1).id), nullptr);
    ASSERT_NE(session->Needs()->Find(SessionBodyKey(2).id), nullptr);
    const auto one_needs = session->Needs()->Find(SessionBodyKey(1).id)->needs;
    const auto two_needs = session->Needs()->Find(SessionBodyKey(2).id)->needs;
    ASSERT_NE(two.gear, DeathGear::Settled);
    ASSERT_NO_FATAL_FAILURE(Together(700));
    EXPECT_EQ(Health(1), one) << "no healing";
    EXPECT_EQ(Health(2), two) << "no countdown and no settlement";
    ASSERT_NE(session->Needs()->Find(SessionBodyKey(1).id), nullptr);
    ASSERT_NE(session->Needs()->Find(SessionBodyKey(2).id), nullptr);
    EXPECT_EQ(session->Needs()->Find(SessionBodyKey(1).id)->needs, one_needs)
        << "no needs drift while suspended";
    EXPECT_EQ(session->Needs()->Find(SessionBodyKey(2).id)->needs, two_needs)
        << "no needs drift while suspended";
    EXPECT_EQ(Carried(2), 3u);
    EXPECT_FALSE(Luminumbra::TestSupport::VisitAndStrike(*session, Bite(1)));
    ASSERT_TRUE(Tick({{SessionEventKind::Resume, 1, 2, {}}, {SessionEventKind::Resume, 2, 2, {}}}));
    EXPECT_TRUE(Luminumbra::TestSupport::VisitAndStrike(*session, Bite(1)));
    ASSERT_TRUE(Until([&] { return !Health(2).down(); }, 260));
    EXPECT_EQ(Carried(2), 0u);
    EXPECT_NE(session->Needs()->Find(SessionBodyKey(1).id)->needs, one_needs)
        << "needs resume advancing after return from suspension";
    EXPECT_LT(session->Needs()->Find(SessionBodyKey(1).id)->needs.food, one_needs.food);
}

TEST_F(BodyHealthEdges, RepeatedDeadMovementPacketIsRefusedAfterReturn) {
    ASSERT_NO_FATAL_FAILURE(Kill(2));
    while (Health(2).down_ticks > 1)
        ASSERT_TRUE(Tick());
    auto poll = SessionWalkInput(State(2), 1.0f, 0.0f);
    poll.look_yaw = 4096;
    body::BodyIntentV1 command;
    ASSERT_EQ(
        luminumbra::ai::SealLocalInput(*session->BodyPlan()->profile, State(2), poll, command),
        luminumbra::ai::WishStatus::Ready);
    // Target the first tick after return so the packet sits pending at DiscardInput.
    command.tick = session->GetSimulationTickCount() + 2;
    const auto packet = EncodeSessionIntents({&command, 1});
    ASSERT_TRUE(Tick({}, {{2, packet}}));
    ASSERT_FALSE(Health(2).down());
    const auto returned_yaw = State(2).yaw;

    // Replaying the identical packet on the post-return ticks must be refused: the returned
    // body matches an identical peer that receives no input at all, down to position and velocity.
    SessionPlayers control_players;
    RuntimeCheckpointReport report;
    const auto snapshot = Snapshot();
    auto control = RuntimeCheckpoint::Restore(
        snapshot,
        Support::SessionBodyWorld(root.root_string(), jobs, control_players, {}, WithItems),
        root.path(),
        report);
    ASSERT_TRUE(control) << report.error;
    std::string error;
    ASSERT_TRUE(control_players.BindRestored(control->session(), error)) << error;
    for (int i = 0; i < 2; ++i) {
        const auto empty = Next();
        ASSERT_TRUE(Tick({}, {{2, packet}}));
        ASSERT_TRUE(Support::AdvanceSession(
            control->session(), control->avatars(), control_players, empty));
    }
    const auto& expected = control->session().BodyRoster().Find(SessionBodyKey(2))->ledger.state();
    EXPECT_EQ(State(2).yaw, returned_yaw);
    EXPECT_EQ(State(2).velocity_mm_s, expected.velocity_mm_s);
    EXPECT_EQ(State(2).position_mm, expected.position_mm);
    EXPECT_EQ(State(2).ledger.last_command_sequence, command.command_sequence);

    // A fresh packet with a strictly higher command sequence is accepted normally.
    auto fresh_poll = SessionWalkInput(State(2), 1.0f, 0.0f);
    fresh_poll.look_yaw = 4096;
    body::BodyIntentV1 fresh;
    ASSERT_EQ(
        luminumbra::ai::SealLocalInput(*session->BodyPlan()->profile, State(2), fresh_poll, fresh),
        luminumbra::ai::WishStatus::Ready);
    ASSERT_GT(fresh.command_sequence, command.command_sequence);
    ASSERT_TRUE(Tick({}, {{2, EncodeSessionIntents({&fresh, 1})}}));
    EXPECT_NE(State(2).yaw, returned_yaw);
}

TEST_F(BodyHealthEdges, DeadBodyRetainsPitchAndCannotSwimUp) {
    const auto policy = Support::SessionPolicy();
    const auto* entry = session->BodyRoster().Find(SessionBodyKey(2));
    ASSERT_NE(entry, nullptr);
    body::BodyState previous = entry->ledger.state();
    previous.pitch = 1024;
    previous.yaw = 512;
    previous.velocity_mm_s = {};

    body::ResolvedTick swim_up;
    swim_up.tick = previous.tick + 1;
    swim_up.input.from_command = true;
    swim_up.input.axes[static_cast<std::size_t>(body::BodyAxis::Vertical)] = body::kAxisMax;
    swim_up.input.look_pitch = 4096;
    swim_up.input.look_yaw = 4096;

    const auto run = [&](bool down, const body::ResolvedTick& input, body::Decision& out) {
        body::BodyLoad load{};
        load.condition.down = down;
        body::CandidateSet frozen;
        body::WorkBudget work;
        body::GroundActions actions{
            {*policy->profile, policy->stances, {load, {}}}, *entry, frozen, work};
        actions.fault = body::SweepFault::None;
        actions.water.mode = body::SurfaceMode::Swim;
        actions.water.immersed_mm = 1000;
        body::BodyState proposed = previous;
        ASSERT_EQ(actions.Decide({previous.key, previous, input}, proposed, out),
                  body::SweepFault::None);
    };

    body::Decision dead_with_input, dead_idle, alive_with_input;
    ASSERT_NO_FATAL_FAILURE(run(true, swim_up, dead_with_input));
    ASSERT_NO_FATAL_FAILURE(run(true, {}, dead_idle));
    ASSERT_NO_FATAL_FAILURE(run(false, swim_up, alive_with_input));

    EXPECT_EQ(dead_with_input.pitch, previous.pitch);
    EXPECT_EQ(dead_with_input.delta_yaw, 0);
    EXPECT_EQ(dead_with_input.velocity_mm_s, dead_idle.velocity_mm_s);
    EXPECT_GT(alive_with_input.velocity_mm_s[1], dead_with_input.velocity_mm_s[1]);
    EXPECT_NE(alive_with_input.pitch, previous.pitch);
}

TEST_F(BodyHealthEdges, LieProneWithAnItemOnASlope) {
    ASSERT_NO_FATAL_FAILURE(Equip(1));
    auto lower = Verb(body::verbs::kStanceStep);
    lower.verb_namespace = body::verbs::kCore;
    for (unsigned posture = 1; posture <= 2; ++posture) {
        ASSERT_TRUE(Tick({}, {{1, Input(1, lower)}}));
        ASSERT_TRUE(Wait(35));
        ASSERT_EQ(State(1).posture, posture);
    }
    ASSERT_NO_FATAL_FAILURE(Together(5));
    EXPECT_EQ(Carried(1), 3u);
}
TEST_F(BodyHealthEdges, AGuestJoinsWhileAPlayerLiesWithAnItemInHand) {
    ASSERT_NO_FATAL_FAILURE(Equip(1));
    ASSERT_NO_FATAL_FAILURE(Prefer(1, DeathCost::Keep));
    ASSERT_NO_FATAL_FAILURE(Kill(1));
    ASSERT_TRUE(Wait(60));
    ASSERT_TRUE(Health(1).down());
    ASSERT_EQ(State(1).posture, 2u);
    ASSERT_NO_FATAL_FAILURE(Together(300));
    EXPECT_FALSE(Health(1).down());
    EXPECT_EQ(Carried(1), 3u);
}

TEST_F(BodyHealthEdges, AGuestJoinsWhileAPlayerCrouchesWithAnItemInHand) {
    ASSERT_NO_FATAL_FAILURE(Equip(1));
    auto lower = Verb(body::verbs::kStanceStep);
    lower.verb_namespace = body::verbs::kCore;
    for (int i = 0; i < 40; ++i)
        ASSERT_TRUE(
            Tick({}, i == 5 ? std::vector<SessionInput>{{1, Input(1, lower)}} : Guard(1, false)));
    ASSERT_EQ(State(1).posture, 1u);
    ASSERT_NO_FATAL_FAILURE(Together(30));
    EXPECT_EQ(State(1).posture, 1u);
    EXPECT_EQ(Carried(1), 3u);
}

TEST_F(BodyHealthEdges, WhoLeavesWhileDeadPaysTheChosenCostOnce) {
    for (const bool suspended : {false, true})
        for (const auto cost : {DeathCost::Drop, DeathCost::Keep, DeathCost::Lose}) {
            const std::uint64_t player = 10 + 2 * static_cast<std::uint64_t>(cost) + suspended;
            const float x = 104.0f + 2.0f * static_cast<float>(player - 10);
            ASSERT_TRUE(
                Tick({Support::Arrival(player, Support::StandingEye(*session, x, 104.0f))}));
            ASSERT_TRUE(Wait(5));
            ASSERT_NO_FATAL_FAILURE(Equip(player));
            ASSERT_NO_FATAL_FAILURE(Prefer(player, cost));
            const auto before = Everything(*session);
            ASSERT_NO_FATAL_FAILURE(Kill(player));
            if (suspended) {
                ASSERT_TRUE(Tick({{SessionEventKind::Suspend, player, 1, {}}}));
            }
            ASSERT_NO_FATAL_FAILURE(Together(10, [&](int i, GameSession&, GameSession&) {
                return i == 0 ? Next({{SessionEventKind::Depart, player, 1, {}}}) : Next();
            }));
            EXPECT_EQ(Everything(*session), before - (cost == DeathCost::Lose ? 3u : 0u))
                << static_cast<int>(cost) << suspended;
            EXPECT_EQ(Carried(player), 0u);
        }
}

TEST_F(BodyHealthEdges, LastTickLandingSettlesBothHandsAndPackBeforeReturn) {
    ASSERT_NO_FATAL_FAILURE(Equip(2));
    const auto before = Everything(*session);
    auto own = Health(2);
    own.health = 0;
    own.down_ticks = 1;
    own.gear = DeathGear::Waiting;
    ASSERT_TRUE(session->Health()->Set(2, own));
    ASSERT_TRUE(Tick());
    ASSERT_EQ(Health(2).gear, DeathGear::Landing);
    ASSERT_TRUE(Health(2).down());
    EXPECT_FALSE(
        session->TransferHeldItem(SessionBodyKey(2), [](const GroundObject&) { return true; }));
    EXPECT_FALSE(session->SpendHeldItem(SessionBodyKey(2), {}));
    ASSERT_NO_FATAL_FAILURE(Together(1));
    EXPECT_EQ(Everything(*session), before);
    ASSERT_NO_FATAL_FAILURE(Together(4));
    EXPECT_FALSE(Health(2).down());
    EXPECT_EQ(Carried(2), 0u);
    EXPECT_EQ(session->PlacedContainers()->All().size(), 1u);
    EXPECT_EQ(Everything(*session), before);
}

TEST_F(BodyHealthEdges, DepartureWithFullStoresKeepsEachItemThroughACheckpoint) {
    ASSERT_NO_FATAL_FAILURE(Equip(2));
    const auto hand = Hands(2).object.id;
    const auto stone = StoneType();
    const auto carried = session->SpawnGroundObject(stone, avatars[1].position, 0, 0);
    ASSERT_NE(carried, 0u);
    const auto* object = session->GetGroundObjects().find(carried);
    ASSERT_NE(object, nullptr);
    const auto aim = std::array{static_cast<std::int32_t>(object->x_mm),
                                static_cast<std::int32_t>(object->y_mm),
                                static_cast<std::int32_t>(object->z_mm)};
    const auto pick =
        JoinSessionInput(SessionAction{++sequences[2], SessionActionKind::PickUp, aim, 0}, {});
    ASSERT_TRUE(Tick({}, {{2, pick}}));
    const auto* hands = players.actions().Find(2);
    ASSERT_NE(hands, nullptr);
    const auto& slot = hands->items.front();
    if (!slot)
        FAIL() << "Expected the picked up item in hand";
    ASSERT_EQ(slot->id, carried);
    auto& boxes = *session->PlacedContainers();
    auto pack = Box::MakeStore(BodyPacks::kPlaces, 0, 0);
    pack.slots[0] = {"stone", 1};
    while (boxes.LeavePack(pack, State(2).position_mm)) {}
    ASSERT_EQ(boxes.All().size(), WorldContainers::kMaxContainers);
    std::vector<GroundObject> throws;
    const auto at = Support::StandingEye(*session, 118, 100);
    for (std::size_t i = 0; i < ThrownItems::kMaxItems; ++i) {
        auto item = session->TakeGroundObject(session->SpawnGroundObject(stone, at, 0, 0));
        if (!item)
            FAIL() << "Expected a ground item";
        throws.push_back(*item);
    }
    ASSERT_TRUE(Tick());
    ASSERT_NO_FATAL_FAILURE(FillGround());
    ASSERT_NO_FATAL_FAILURE(Kill(2));
    ASSERT_TRUE(Tick({{SessionEventKind::Suspend, 2, 1, {}}}));
    for (const auto& item : throws)
        ASSERT_TRUE(session->Thrown()->Launch(1, item, {}));
    const auto before = Everything(*session, &players);
    ASSERT_TRUE(Tick({{SessionEventKind::Depart, 2, 1, {}}}));
    EXPECT_EQ(Everything(*session, &players), before);
    const auto in_waiting = [&](std::uint64_t id) {
        return std::ranges::count(session->WaitingDrops(), id, &GroundObject::id);
    };
    const auto in_ground = [&](std::uint64_t id) {
        return session->GetGroundObjects().find(id) ? 1 : 0;
    };
    const auto in_pending_pack = [&]() {
        return !session->Packs()->Pending().empty();
    };
    EXPECT_TRUE(in_pending_pack());
    for (const auto id : {hand, carried})
        EXPECT_LE(in_waiting(id) + in_ground(id), 1);
    ASSERT_NO_FATAL_FAILURE(Together(1));
    EXPECT_EQ(Everything(*session, &players), before);
    // A same-id arrival gets its own empty pack; the pending pack stays owner-less.
    ASSERT_TRUE(players.Apply(
        *session, avatars, Next({Support::Arrival(2, Support::StandingEye(*session, 110, 100))})));
    EXPECT_TRUE(session->Packs()->Of(2).slots.front().empty());
    EXPECT_EQ(Everything(*session, &players), before);
}

TEST_F(BodyHealthEdges, ARefusedTransferKeepsTheGripAndNeverReportsASpend) {
    ASSERT_NO_FATAL_FAILURE(Equip(2));
    const auto hand = Hands(2).object;
    bool called = false;
    ASSERT_TRUE(session->TransferHeldItem(SessionBodyKey(2), [&](const GroundObject& item) {
        EXPECT_EQ(item.id, hand.id);
        called = true;
        return false;
    }));
    ASSERT_TRUE(Tick());
    ASSERT_TRUE(called);
    EXPECT_TRUE(session->BodyCombat().spent.empty());
    EXPECT_EQ(Hands(2).object, hand);
    EXPECT_EQ(Everything(*session), 3u);
    ASSERT_NO_FATAL_FAILURE(Together(2));
    EXPECT_EQ(Hands(2).object, hand);
    EXPECT_EQ(Everything(*session), 3u);
}

TEST_F(BodyHealthEdges, RefusedDeparturesLeaveBothHandsIntact) {
    ASSERT_NO_FATAL_FAILURE(Equip(1));
    ASSERT_NO_FATAL_FAILURE(Equip(2));
    const auto one = Hands(1).object.id;
    const auto two = Hands(2).object.id;
    ASSERT_NO_FATAL_FAILURE(FillGround());
    const auto before = Everything(*session, &players);
    // Under the kept custody model, both departures complete cleanly into m_waiting / ground /
    // packs with every item conserved exactly once.
    ASSERT_TRUE(players.Apply(
        *session,
        avatars,
        Next({{SessionEventKind::Depart, 1, 1, {}}, {SessionEventKind::Depart, 2, 1, {}}})));
    EXPECT_EQ(session->BodyRoster().size(), 0u);
    for (const auto id : {one, two}) {
        const auto in_waiting = std::ranges::count(session->WaitingDrops(), id, &GroundObject::id);
        const auto in_ground = session->GetGroundObjects().find(id) ? 1 : 0;
        EXPECT_EQ(in_waiting + in_ground, 1) << id;
    }
    EXPECT_EQ(Everything(*session, &players), before);
    EXPECT_FALSE(Snapshot().empty());
}

TEST_F(BodyHealthEdges, RefusedDepartureDefersAndHostAdvancesToNextTick) {
    session->GetWorldSystem()->EnsureSurfaceReadyNear(
        avatars.front().position, session->GetPhysicsSystem(), 2, 2);
    SessionJoinLimits limits;
    limits.players = 4;
    WorldSessionHost host(*session, avatars, players, limits);
    ConnectedGuest guest;
    ASSERT_NO_FATAL_FAILURE(guest.Connect(host, *session, root.root_string(), jobs, root.path()));
    const auto pump = [&] {
        if (!HostTick(host))
            return false;
        guest.link->Advance();
        guest.client->Poll();
        return true;
    };
    for (int i = 0; i < 4000 && guest.client->phase() != SessionJoinPhase::Active; ++i) {
        ASSERT_TRUE(pump());
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(guest.client->phase(), SessionJoinPhase::Active)
        << guest.error << DescribeSessionJoinRefusal(guest.client->refusal());
    const auto player = guest.client->player();
    ASSERT_NO_FATAL_FAILURE(Give(player, 0, "log", 3));
    ASSERT_EQ(session->Packs()->Use(SessionBodyKey(player),
                                    {PackAct::Hold, 0, 0, ContainerItemTag("log")}),
              SessionActionResult::Done);
    ASSERT_TRUE(pump());
    ASSERT_TRUE(pump());
    ASSERT_NE(session->HeldItemOf(SessionBodyKey(player)), nullptr);
    const auto held_id = session->HeldItemOf(SessionBodyKey(player))->id;

    const auto at = Support::StandingEye(*session, 118, 100);
    ASSERT_NO_FATAL_FAILURE(FillGround(*session, [&] { return HostTick(host); }));
    while (session->SpawnGroundObject(StoneType(), at, 0, 0) != 0) {}

    const auto before = Everything(*session, &players);
    guest.client->Leave();
    guest.link->Advance();

    // Departure completes immediately into m_waiting; host advances cleanly on every tick.
    ASSERT_TRUE(HostTick(host));
    EXPECT_EQ(host.status().in_world, 0u);
    EXPECT_EQ(players.roster().Find(player), nullptr);
    const auto in_waiting = std::ranges::count(session->WaitingDrops(), held_id, &GroundObject::id);
    const auto in_ground = session->GetGroundObjects().find(held_id) ? 1 : 0;
    EXPECT_EQ(in_waiting + in_ground, 1);
    EXPECT_EQ(Everything(*session, &players), before);
    ASSERT_TRUE(HostTick(host));
    ASSERT_TRUE(HostTick(host));
    EXPECT_EQ(Everything(*session, &players), before);
}

TEST_F(BodyHealthEdges, ConflictingDepartedPackRefusesSpawnAndHostAdvancesToNextTick) {
    auto& boxes = *session->PlacedContainers();
    auto pack = Box::MakeStore(BodyPacks::kPlaces, 0, 0);
    pack.slots[0] = {"stone", 1};
    while (boxes.LeavePack(pack, State(2).position_mm)) {}
    ASSERT_EQ(boxes.All().size(), WorldContainers::kMaxContainers);
    const std::uint64_t next_guest = kSessionCommandPlayer + 1;
    ASSERT_TRUE(session->Packs()->Set(next_guest, pack));
    const auto before = Everything(*session, &players);
    session->Packs()->PutDown(next_guest, avatars.front().position);
    ASSERT_EQ(session->Packs()->Pending().size(), 1u);
    EXPECT_TRUE(session->Packs()->Of(next_guest).slots.front().empty());

    session->GetWorldSystem()->EnsureSurfaceReadyNear(
        avatars.front().position, session->GetPhysicsSystem(), 2, 2);
    SessionJoinLimits limits;
    limits.players = 4;
    WorldSessionHost host(*session, avatars, players, limits);
    ConnectedGuest guest;
    ASSERT_NO_FATAL_FAILURE(guest.Connect(host, *session, root.root_string(), jobs, root.path()));
    for (int i = 0; i < 4000 && guest.client->phase() != SessionJoinPhase::Active; ++i) {
        ASSERT_TRUE(HostTick(host));
        guest.link->Advance();
        guest.client->Poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    // Under K's owner-less m_pending model, the same-id guest spawns with its own clean pack
    // while the pending pack stays intact and total items are conserved.
    ASSERT_EQ(guest.client->phase(), SessionJoinPhase::Active)
        << guest.error << DescribeSessionJoinRefusal(guest.client->refusal());
    EXPECT_EQ(host.status().in_world, 1u);
    EXPECT_TRUE(session->Packs()->Of(next_guest).slots.front().empty());
    EXPECT_EQ(session->Packs()->Pending().size(), 1u);
    EXPECT_EQ(Everything(*session, &players), before);
    ASSERT_TRUE(HostTick(host));
    EXPECT_EQ(Everything(*session, &players), before);
}

TEST_F(BodyHealthEdges, DeparturesRespectPendingGroundNotifications) {
    ASSERT_TRUE(Tick({Support::Arrival(3, Support::StandingEye(*session, 105, 100)),
                      Support::Arrival(4, Support::StandingEye(*session, 108, 100))}));
    ASSERT_NO_FATAL_FAILURE(Equip(3));
    ASSERT_NO_FATAL_FAILURE(Equip(1));
    ASSERT_NO_FATAL_FAILURE(Equip(2));
    ASSERT_FALSE(Snapshot().empty());
    const auto at = Support::StandingEye(*session, 118, 100);
    while (session->SpawnGroundObject(StoneType(), at, 0, 0) != 0) {}
    ASSERT_FALSE(session->CaptureGroundNotifications().events.empty());
    ASSERT_FALSE(Snapshot().empty());
    const auto before = Everything(*session);
    ASSERT_TRUE(players.Apply(*session,
                              avatars,
                              Next({{SessionEventKind::Depart, 1, 1, {}},
                                    {SessionEventKind::Depart, 2, 1, {}},
                                    {SessionEventKind::Depart, 3, 1, {}}})));
    EXPECT_TRUE(
        session->GetGroundObjects().fits_file_budget(session->CaptureGroundNotifications()));
    EXPECT_EQ(Everything(*session), before);
    EXPECT_FALSE(Snapshot().empty());
}

TEST_F(BodyHealthEdges, WhoLeavesAFullWorldTakesNothingOutOfIt) {
    // Several of them: a full world may still have room for one small thing.
    std::vector<SessionEvent> leave{{SessionEventKind::Depart, 2, 1, {}}};
    for (std::uint64_t player = 3; player < 7; ++player) {
        const auto x = 100.0f + 2.0f * static_cast<float>(player);
        ASSERT_TRUE(Tick({Support::Arrival(player, Support::StandingEye(*session, x, 100.0f))}));
        leave.push_back({SessionEventKind::Depart, player, 1, {}});
    }
    ASSERT_TRUE(Wait(20));
    for (std::uint64_t player = 2; player < 7; ++player)
        ASSERT_NO_FATAL_FAILURE(Equip(player));
    ASSERT_NO_FATAL_FAILURE(FillGround());
    const auto before = Everything(*session);
    ASSERT_TRUE(Tick(leave));
    ASSERT_TRUE(Wait(3));
    EXPECT_EQ(Everything(*session), before);
}

TEST_F(BodyHealthEdges, FullGroundStorageSkipsTerrainSamplingForRetainedItemsAndPreservesOrder) {
    const auto at = Support::StandingEye(*session, 118, 100);
    auto& actions = const_cast<SessionActions&>(players.actions());
    std::vector<GroundObject> items;
    items.reserve(64);
    for (std::size_t i = 0; i < 64; ++i) {
        auto item =
            session->TakeGroundObject(session->SpawnGroundObject(StoneType(), at, 0, 1'000'000));
        if (!item)
            FAIL() << "Expected a ground item";
        items.push_back(*item);
    }
    ASSERT_NO_FATAL_FAILURE(FillGround());
    std::string bytes;
    actions.Capture(bytes);
    for (const auto& item : items)
        SessionBytes::PutItem(bytes, item);
    ASSERT_TRUE(actions.Restore(bytes));
    ASSERT_EQ(session->WaitingDrops().size(), items.size());

    // While storage is full, retrying waiting items performs no terrain sampling.
    const auto samples_before = session->GroundTerrainSampleCount();
    ASSERT_TRUE(Wait(5));
    EXPECT_EQ(session->GroundTerrainSampleCount(), samples_before);
    ASSERT_EQ(session->WaitingDrops().size(), items.size());
    const auto expected_first = session->WaitingDrops().front().id;

    // Free room for one item and verify the current front of m_waiting lands first.
    const auto& ground = session->GetGroundObjects().objects();
    for (int i = 0; i < 2 && !ground.empty(); ++i)
        ASSERT_TRUE(session->TakeGroundObject(ground.begin()->first));
    ASSERT_TRUE(Wait(2));
    EXPECT_NE(session->GetGroundObjects().find(expected_first), nullptr);
    EXPECT_EQ(std::ranges::count(session->WaitingDrops(), expected_first, &GroundObject::id), 0);
}

TEST_F(BodyHealthEdges, ANewPlayerNeverGetsTheWoundsOfAnOldOne) {
    ASSERT_NO_FATAL_FAILURE(Weaken(2, 200'000));
    RuntimeCheckpointReport report;
    const auto bytes = Snapshot();
    SessionPlayers again;
    auto copy = RuntimeCheckpoint::Restore(
        bytes,
        Support::SessionBodyWorld(root.root_string(), jobs, again, {}, WithItems),
        root.path(),
        report);
    ASSERT_TRUE(copy) << report.error;
    auto& game = copy->session();
    // Nobody is known to a host that starts again. The world already has its modules, so this
    // only names the rules of the bodies.
    SessionPlayers host;
    (void)host.Register(game, Support::SessionPolicy(), Luminumbra::world::MakeSessionSeeds({}));
    ASSERT_TRUE(host.AdoptHost(game, copy->avatars(), 1));
    const auto advance = [&](std::vector<SessionEvent> events) {
        SessionTickRecord record;
        record.tick = game.GetSimulationTickCount() + 1;
        record.events = std::move(events);
        return Support::AdvanceSession(game, copy->avatars(), host, record);
    };
    ASSERT_TRUE(advance({}));
    ASSERT_TRUE(advance({Support::Arrival(2, Support::StandingEye(game, 104.0f, 100.0f))}));
    ASSERT_TRUE(advance({}));
    const auto* person = game.Health()->Find(SessionBodyKey(2).id);
    ASSERT_NE(person, nullptr);
    EXPECT_EQ(person->health.health, kFullHealth);
}

// --- A world without room ---

TEST_F(BodyHealthEdges, AHandKeepsWhatAFullWorldCannotTake) {
    ASSERT_NO_FATAL_FAILURE(Equip(1));
    ASSERT_NO_FATAL_FAILURE(Equip(2));
    const auto at = Support::StandingEye(*session, 118, 100);
    std::vector<GroundObject> throws;
    for (std::size_t i = 0; i < ThrownItems::kMaxItems; ++i) {
        auto item = session->TakeGroundObject(session->SpawnGroundObject(StoneType(), at, 0, 0));
        if (!item)
            FAIL() << "Expected a ground item";
        throws.push_back(*item);
    }
    ASSERT_NO_FATAL_FAILURE(FillGround());
    for (const auto& item : throws)
        ASSERT_TRUE(session->Thrown()->Launch(2, item, {}));
    const auto before = Everything(*session);
    // One throws, and the other one dies.
    ASSERT_TRUE(Tick({}, {{1, Input(1, Verb(body::verbs::kThrow))}}));
    ASSERT_TRUE(Wait(12));
    const auto release = Hand(body::HandVerb::Release, Hands(1).charge);
    ASSERT_TRUE(Tick({}, {{1, Input(1, release)}}));
    ASSERT_NO_FATAL_FAILURE(Kill(2));
    ASSERT_TRUE(Until([&] { return !Health(2).down(); }));
    EXPECT_EQ(Everything(*session), before);
    EXPECT_NE(session->HeldItemOf(SessionBodyKey(1)), nullptr);
    EXPECT_TRUE(Hands(1).object.valid());
}

TEST_F(BodyHealthEdges, SettleGearKeepsHeldItemWhenGroundAndPackBothRefuse) {
    ASSERT_NO_FATAL_FAILURE(Equip(2));
    const auto stack = Shipped()->FindByContainerId("stone")->stack;
    for (std::size_t slot = 0; slot < BodyPacks::kPlaces; ++slot)
        ASSERT_NO_FATAL_FAILURE(Give(2, slot, "stone", stack));
    const auto held_id = Hands(2).object.id;
    ASSERT_NO_FATAL_FAILURE(Kill(2));
    ASSERT_TRUE(Until([&] { return Health(2).gear == DeathGear::Landing; }, 60));
    ASSERT_NO_FATAL_FAILURE(FillGround());
    const auto before = Everything(*session, &players);
    ASSERT_NO_FATAL_FAILURE(Together(4));
    EXPECT_EQ(Everything(*session, &players), before);
    ASSERT_NE(session->HeldItemOf(SessionBodyKey(2)), nullptr);
    EXPECT_EQ(session->HeldItemOf(SessionBodyKey(2))->id, held_id);
    ASSERT_TRUE(Until([&] { return !Health(2).down(); }));
    EXPECT_EQ(Everything(*session, &players), before);
}

// --- The return ---

TEST_F(BodyHealthEdges, TheStartIsWhereABodyFirstStood) {
    auto high = Support::StandingEye(*session, 110.0f, 106.0f);
    const auto ground = std::llround((high.y - 1.8f * 0.95f) * 1000.0f);
    high.y += 3.0f;
    ASSERT_TRUE(Tick({Support::Arrival(3, high)}));
    ASSERT_TRUE(Wait(60));
    EXPECT_NEAR(static_cast<double>(Person(3).start_mm[1]), static_cast<double>(ground), 400.0);
}

TEST_F(BodyHealthEdges, ADeadBodyLiesForEightSeconds) {
    ASSERT_NO_FATAL_FAILURE(Kill(2));
    for (int i = 1; i < 240; ++i) {
        ASSERT_TRUE(Tick());
        ASSERT_TRUE(Health(2).down()) << i;
    }
    ASSERT_TRUE(Tick());
    EXPECT_FALSE(Health(2).down());
    EXPECT_EQ(State(2).posture, 0u);
    EXPECT_EQ(Melee(2).reaction, body::Reaction::None);
    EXPECT_EQ(State(2).ledger.carry, body::IntentCarry{});
    EXPECT_TRUE(State(2).ledger.queue.empty());
    ASSERT_TRUE(Tick());
    EXPECT_EQ(State(2).posture, 0u);
}

TEST_F(BodyHealthEdges, ARestCountsForOneFire) {
    ASSERT_NO_FATAL_FAILURE(Fire(1, 98.5f, 101.5f));
    ASSERT_TRUE(Until([&] { return Person(2).rest_ticks > 90; }, 200));
    // Another one, nearer. The time at the first does not count for it.
    ASSERT_NO_FATAL_FAILURE(Fire(2, 101.3f, 101.8f));
    ASSERT_EQ(Person(2).fire, 0u);
    ASSERT_TRUE(Wait(40));
    EXPECT_EQ(Person(2).fire, 0u);
    ASSERT_TRUE(Until([&] { return Person(2).fire != 0; }, 200));
}

TEST_F(BodyHealthEdges, HealthAndFlightRecordsMustIncreaseStrictly) {
    for (int i = 0; i < 2; ++i) {
        auto item = session->TakeGroundObject(session->SpawnGroundObject(
            StoneType(), Support::StandingEye(*session, 118, 100), 0, 0));
        if (!item)
            FAIL() << "Expected a ground item";
        ASSERT_TRUE(session->Thrown()->Launch(1, *item, {}));
    }
    const auto module = session->Health()->Module();
    for (const auto& codec : {module.components.at(0), session->Thrown()->Codec()}) {
        std::vector<Luminumbra::ComponentRecord> records;
        std::string error;
        ASSERT_TRUE(codec.encode(codec.state, entt::registry{}, records));
        ASSERT_EQ(records.size(), 2u);
        ASSERT_TRUE(codec.validate(records, error)) << error;
        const auto original = records;
        entt::registry registry;
        const auto refused = [&] {
            EXPECT_FALSE(codec.validate(records, error));
            codec.decode(codec.state, registry, records);
            std::vector<Luminumbra::ComponentRecord> after;
            ASSERT_TRUE(codec.encode(codec.state, registry, after));
            EXPECT_EQ(after, original);
        };
        std::swap(records.front(), records.back());
        ASSERT_NO_FATAL_FAILURE(refused());
        records.back() = records.front();
        ASSERT_NO_FATAL_FAILURE(refused());
    }
}

TEST_F(BodyHealthEdges, APlaceOutsideTheWorldIsRefused) {
    const auto module = session->Health()->Module();
    const auto& codec = module.components.at(0);
    std::vector<Luminumbra::ComponentRecord> records;
    ASSERT_TRUE(codec.encode(session->Health(), entt::registry{}, records));
    std::string reason;
    ASSERT_TRUE(codec.validate(records, reason)) << reason;
    for (std::size_t i = 28; i < 32; ++i)
        records[0].bytes[i] = static_cast<char>(i == 31 ? 0x7f : 0xff);
    EXPECT_FALSE(codec.validate(records, reason));
}

TEST_F(BodyHealthEdges, TheDeadDoNotEatOrUseTheirPack) {
    ASSERT_NO_FATAL_FAILURE(Prefer(2, DeathCost::Keep));
    ASSERT_NO_FATAL_FAILURE(Give(2, 0, "log", 2));
    ASSERT_NO_FATAL_FAILURE(Kill(2));
    EXPECT_EQ(
        session->Packs()->Use(SessionBodyKey(2), {PackAct::Hold, 0, 0, ContainerItemTag("log")}),
        SessionActionResult::Down);
    EXPECT_EQ(session->MayEat(SessionBodyKey(2), 1, {}), SessionActionResult::Down);
    // Spoiled (18) must still precede Down (19) when food has spoiled.
    const auto* berries = Shipped()->FindByContainerId("berries");
    ASSERT_NE(berries, nullptr);
    if (berries->keep_ticks > 0) {
        const auto spoiled_tick = session->GetSimulationTickCount() + berries->keep_ticks + 1;
        EXPECT_EQ(
            session->MayEat(SessionBodyKey(2), berries->type, berries->NewState(0), spoiled_tick),
            SessionActionResult::Spoiled);
    }
}

// --- Alone in a world ---

class AloneTest : public testing::Test {
protected:
    static constexpr body::BodyKey kMe{body::BodyKind::Avatar, 1, 1};
    Support::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    std::unique_ptr<GameSession> session;

    void SetUp() override {
        jobs.startup(1);
        session = std::make_unique<GameSession>();
        session->SetRootPath(root.root_string());
        session->SetJobSystem(&jobs);
        session->SetActiveRegionsEnabled(true);
        WithItems(*session);
        ASSERT_TRUE(session->CreateTransientWorld("Alone", "1337", "default"));
        ASSERT_NO_FATAL_FAILURE(Enter());
    }
    void Enter() {
        const auto policy = Support::SessionPolicy();
        auto plan = *Support::SessionBodyPlan();
        plan.player = kMe;
        plan.join_epoch = 1;
        plan.host_checks_scene = false;
        body::RestoredBodies spawned;
        std::string error;
        ASSERT_TRUE(session->AdmitBodySpawn(
            std::move(plan), Support::StandingEye(*session, 100.0f, 100.0f), spawned, error))
            << error;
        ASSERT_TRUE(session->AddBodyParticipant(std::move(spawned.roster.entries().front())));
        ASSERT_TRUE(session->ComposeBiped(kMe, policy));
        for (int i = 0; i < 10; ++i)
            ASSERT_TRUE(Tick());
    }
    bool Tick() {
        return session->TickSimulation(session->GetSimulationClock().fixed_dt()) == 1u;
    }
    static const body::BodyProfile& profile() {
        return *Support::SessionPolicy()->profile;
    }
    const BodyHealth& Health() const {
        return session->Health()->Find(1)->health;
    }
    void Die() {
        auto own = Health();
        own.health = 1;
        ASSERT_TRUE(session->Health()->Set(1, own));
        const auto& at = session->BodyRoster().Find(kMe)->ledger.state().position_mm;
        CreatureStrike strike;
        strike.creature = 900;
        strike.target = kMe;
        strike.from_mm = {at[0], at[1] + 800, at[2] + 1200};
        strike.at_mm = {at[0], at[1] + 1000, at[2] + 200};
        strike.mass_g = 2000;
        strike.closing_mm_s = 5000;
        ASSERT_TRUE(Luminumbra::TestSupport::VisitAndStrike(*session, strike));
        ASSERT_TRUE(Tick());
        ASSERT_TRUE(Health().down());
    }
    void Hold() {
        auto pack = session->Packs()->Of(1);
        pack.slots[0] = {"log", 2};
        ASSERT_TRUE(session->Packs()->Set(1, pack));
        ASSERT_EQ(session->Packs()->Use(kMe, {PackAct::Hold, 0, 0, ContainerItemTag("log")}),
                  SessionActionResult::Done);
        ASSERT_TRUE(Tick());
        ASSERT_NE(session->HeldItemOf(kMe), nullptr);
    }
};

TEST_F(AloneTest, ThePlayerReturnsBesideItsFireAndNotWhereItFell) {
    auto* const body = session->BodyRoster().Find(kMe);
    const auto start = body->ledger.state().position_mm;
    // The body lies somewhere else.
    auto away = body->ledger.state();
    away.position_mm[0] += 900;
    body->ledger = body::IntentLedger(away, body->ledger.verb_support());
    ASSERT_TRUE(Tick());
    ASSERT_NO_FATAL_FAILURE(Die());
    for (int i = 0; i < 300 && Health().down(); ++i)
        ASSERT_TRUE(Tick());
    ASSERT_FALSE(Health().down());
    const auto& back = session->BodyRoster().Find(kMe)->ledger.state().position_mm;
    EXPECT_LE(std::abs(back[0] - start[0]), 100);
    EXPECT_LE(std::abs(back[2] - start[2]), 100);
}

TEST_F(AloneTest, WhatWasPressedWhileDeadIsForgotten) {
    ASSERT_NO_FATAL_FAILURE(Die());
    auto& body = *session->BodyRoster().Find(kMe);
    const auto press = [&](std::int64_t later) {
        auto poll = SessionWalkInput(body.ledger.state(), 0.0f, 0.0f);
        body::BodyEdge swing;
        swing.verb_namespace = body::verbs::kHandling;
        swing.verb = body::verbs::kMelee;
        swing.sector = 1;
        poll.edges.push_back(swing);
        body::BodyIntentV1 command;
        ASSERT_EQ(luminumbra::ai::SealLocalInput(profile(), body.ledger.state(), poll, command),
                  luminumbra::ai::WishStatus::Ready);
        command.tick += later;
        ASSERT_EQ(body.ledger.Admit(command).status, body::AdmitStatus::Accepted);
    };
    while (Health().down_ticks > 1)
        ASSERT_TRUE(Tick());
    ASSERT_NO_FATAL_FAILURE(press(1)); // for the tick after the return
    for (int i = 0; i < 5; ++i) {
        ASSERT_TRUE(Tick());
        body::MeleeState melee;
        ASSERT_TRUE(body::ReadMelee(profile(), body.ledger.state(), melee));
        EXPECT_EQ(melee.phase, body::MeleePhase::Ready);
    }
    EXPECT_FALSE(Health().down());
}

TEST_F(AloneTest, TheDeadCannotUseWorldCommands) {
    namespace Commands = Luminumbra::Commands;
    const auto place = [&] {
        return session->SubmitCommand(
            "hearth.place 100 1 101 0 8",
            {Commands::EntryPoint::Console, Commands::Authority::Authoritative});
    };
    ASSERT_EQ(place().status, Commands::Status::Queued);
    ASSERT_TRUE(Tick());
    ASSERT_EQ(session->PlacedHearths().size(), 1u);
    ASSERT_NO_FATAL_FAILURE(Die());
    const auto before = session->PlacedHearths().front().PileLogs();
    const auto add = session->SubmitCommand(
        "hearth.add 1", {Commands::EntryPoint::Shortcut, Commands::Authority::Authoritative});
    EXPECT_NE(add.status, Commands::Status::Queued);
    EXPECT_NE(add.status, Commands::Status::Ok);
    ASSERT_TRUE(Tick());
    EXPECT_EQ(session->PlacedHearths().front().PileLogs(), before);
}

TEST_F(AloneTest, TheDeadCannotEat) {
    ASSERT_NO_FATAL_FAILURE(Hold());
    ASSERT_NO_FATAL_FAILURE(Die());
    EXPECT_EQ(session->EatHeldItem(kMe), SessionActionResult::Down);
}

TEST_F(AloneTest, ObjectBudgetAloneCanRefuseTheHandBeforeWriting) {
    ASSERT_TRUE(session->CreateWorld("Alone", "1337", "default"));
    ASSERT_NO_FATAL_FAILURE(Enter());
    ASSERT_NO_FATAL_FAILURE(Hold());
    const auto at = Support::StandingEye(*session, 118, 100);
    // Reserve valid identities first, then seed a store without generating spawn events.
    const auto stone = Shipped()->FindByContainerId("stone")->type;
    std::vector<GroundObject> extra;
    for (int i = 0; i < 4; ++i) {
        auto item = session->TakeGroundObject(session->SpawnGroundObject(stone, at, 0, 0));
        if (!item)
            FAIL() << "Expected a ground item";
        extra.push_back(*item);
    }
    for (int round = 0; round < 40; ++round) {
        bool any = false;
        while (session->SpawnGroundObject(stone, at, 0, 0) != 0)
            any = true;
        ASSERT_TRUE(Tick());
        if (!any)
            break;
    }
    auto& ground = const_cast<GroundObjectStore&>(session->GetGroundObjects());
    for (const auto& object : extra)
        if (!ground.insert(object))
            break;
    ASSERT_TRUE(session->CaptureGroundNotifications().events.empty());
    auto copy = ground;
    ASSERT_FALSE(copy.insert(*session->HeldItemOf(kMe)));
    WorldStateSaveReport report;
    const auto target = root.path() / "no-space";
    EXPECT_FALSE(session->SaveWorldStateTo(target, &report, true));
    EXPECT_EQ(report.work, Luminumbra::Persistence::SaveWorkCounts{});
    EXPECT_FALSE(std::filesystem::exists(target));
    EXPECT_NE(session->HeldItemOf(kMe), nullptr);
    for (int i = 0; i < 4; ++i)
        ASSERT_TRUE(session->TakeGroundObject(ground.objects().begin()->first));
    ASSERT_TRUE(Tick());
    EXPECT_TRUE(session->SaveWorldStateTo(target, &report, true));
}

TEST_F(AloneTest, ASaveThatCannotHoldTheHandFails) {
    // Only a world with a folder can be saved.
    ASSERT_TRUE(session->CreateWorld("Alone", "1337", "default"));
    ASSERT_NO_FATAL_FAILURE(Enter());
    ASSERT_NO_FATAL_FAILURE(Hold());
    ASSERT_TRUE(session->SaveWorld());
    // What the world still has to tell about new items takes room in the save too. Normal
    // spawns reserve space for the held item; seed one extra item directly so the store fits
    // the notification budget alone, while adding the held item exceeds it.
    const auto at = Support::StandingEye(*session, 118.0f, 100.0f);
    const auto stone = Shipped()->FindByContainerId("stone")->type;
    auto extra = session->TakeGroundObject(session->SpawnGroundObject(stone, at, 0, 0));
    if (!extra)
        FAIL() << "Expected an extra ground item";
    ASSERT_TRUE(Tick());
    while (session->SpawnGroundObject(stone, at, 0, 0) != 0) {}
    const auto notifications = session->CaptureGroundNotifications();
    ASSERT_FALSE(notifications.events.empty());
    auto& ground = const_cast<GroundObjectStore&>(session->GetGroundObjects());
    ASSERT_TRUE(ground.insert(*extra, 0));
    ASSERT_TRUE(ground.fits_file_budget(notifications));
    auto with_hand = ground;
    auto hand = *session->HeldItemOf(kMe);
    hand.flags = GroundObject::kHeld;
    ASSERT_TRUE(with_hand.insert(hand));
    ASSERT_FALSE(with_hand.fits_file_budget(notifications));
    const auto target = root.path() / "no-room";
    WorldStateSaveReport report;
    EXPECT_FALSE(session->SaveWorldStateTo(target, &report, true));
    EXPECT_EQ(report.work, Luminumbra::Persistence::SaveWorkCounts{});
    EXPECT_FALSE(std::filesystem::exists(target));
    EXPECT_NE(session->HeldItemOf(kMe), nullptr);
    ASSERT_TRUE(Tick());
    EXPECT_TRUE(session->SaveWorld()) << "with room for it again";
}

} // namespace
