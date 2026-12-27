// Race body settings: data in, the same default body out, each race its own view and build.
//
// Red: a race entry cannot change the eye, stance heights, stride or gait speeds, an unusable
// entry is accepted, or the default race stops being the body every player had before.

#include "../support/GameSessionTestWorld.h"
#include "luminumbra_common/animation/RigCompanion.h"
#include "luminumbra_common/body/BipedGaits.h"
#include "luminumbra_common/game/BipedRoster.h"
#include "luminumbra_common/game/RaceBodies.h"
#include "luminumbra_common/game/RuntimeCheckpoint.h"
#include "luminumbra_server/ServerWorldRunner.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace {
namespace body = luminumbra::body;
namespace game = luminumbra::game;
namespace server = Luminumbra::Server;
namespace world = Luminumbra::world;
using Runner = server::ServerWorldRunner;

constexpr body::BodyKey kPlayer{body::BodyKind::Avatar, 93, 1};

// The pin every body had before races existed.
constexpr const char* kOriginalPin =
    "luminumbra.biped.v2:base.eye:1700,90/r150/1800,1200,600/step350/paths2,3/stride3600"
    "/arm:-180,1450,0;0,-230,120;100,80,180/pole-y/grip:r60@40/swing:r60,240@300"
    "/guard:250,300,40@1250,400/hurt:body120,300@1050;head120@1700;legs100,275@375";

bool Parse(game::RaceBodies& table, const std::string& text, std::vector<std::string>& errors) {
    return table.Parse(text, errors);
}

std::string Doc(const std::string& race) {
    return R"({"schema":"luminumbra.race_bodies.v1","races":{"tall":)" + race + "}}";
}

std::filesystem::path SourceRoot() {
    auto path = std::filesystem::path(__FILE__).parent_path();
    while (!std::filesystem::exists(path / game::kRaceBodiesPath) && path.has_parent_path() &&
           path != path.parent_path())
        path = path.parent_path();
    return path;
}

TEST(RaceBodies, TheShippedTableGivesEachRaceItsOwnViewAndTheSameBuild) {
    game::RaceBodies table;
    std::vector<std::string> errors;
    ASSERT_TRUE(table.Read(SourceRoot(), errors)) << (errors.empty() ? "" : errors.front());
    ASSERT_TRUE(table.Has("lowhead"));
    ASSERT_TRUE(table.Has("dipsnout"));
    const auto& lowhead = table.Find("lowhead");
    const auto& dipsnout = table.Find("dipsnout");
    EXPECT_EQ(lowhead.eye_height_mm, 1500);
    EXPECT_EQ(lowhead.view_forward_mm, 368);
    EXPECT_EQ(dipsnout.eye_height_mm, 1620);
    EXPECT_FALSE(game::SameView(lowhead, dipsnout));
    // The model's eye heights for standing, crouching and crawling are data.
    EXPECT_EQ(lowhead.stance_eye_mm, (std::array<std::int32_t, 3>{1500, 958, 284}));
    EXPECT_EQ(game::StanceEyeMm(lowhead, 1), 958);
    EXPECT_EQ(game::StanceEyeMm(lowhead, 2), 284);
    EXPECT_FALSE(game::SameView(lowhead, game::DefaultRaceBody()));
    // Peers need no new rules for the shipped races: the simulated body is the default.
    EXPECT_TRUE(game::SameBuild(lowhead, game::DefaultRaceBody()));
    EXPECT_TRUE(game::SameBuild(dipsnout, game::DefaultRaceBody()));
}

// Lowhead's eye sits where the model's eye is: 368 mm ahead of the root standing, 533 crouching and
// 357 crawling, measured in the model's idle, crouch and crawl clips. Tipping the view adds
// nothing, so the view's centre line and the action ray part only by the eye's own offset times the
// sine of the pitch. Red: the table still said 100 standing, with 270 added looking down.
TEST(RaceBodies, LowheadsEyeIsTheModelsEyeInEveryStanceAndPitch) {
    game::RaceBodies table;
    std::vector<std::string> errors;
    ASSERT_TRUE(table.Read(SourceRoot(), errors)) << (errors.empty() ? "" : errors.front());
    const auto& lowhead = table.Find("lowhead");
    EXPECT_EQ(lowhead.view_forward_mm, 368);
    EXPECT_EQ(lowhead.stance_forward_mm, (std::array<std::int32_t, 3>{368, 533, 357}));
    EXPECT_TRUE(lowhead.view_forward_by_pitch.empty());
    for (const float pitch : {40.0f, 0.0f, -22.5f, -45.0f, -90.0f, -120.0f})
        EXPECT_FLOAT_EQ(game::ViewForwardMm(lowhead, pitch), 368.0f) << pitch;
    EXPECT_FLOAT_EQ(game::ViewForwardMm(lowhead, 0.0f, 1), 533.0f);
    EXPECT_FLOAT_EQ(game::ViewForwardMm(lowhead, 0.0f, 2), 357.0f);
    EXPECT_FLOAT_EQ(game::ViewForwardMm(lowhead, -90.0f, 1), 533.0f);
    EXPECT_NEAR(game::ViewRayGapMm(lowhead, 0.0f), 0.0f, 1e-3f);
    EXPECT_NEAR(game::ViewRayGapMm(lowhead, -90.0f), 368.0f, 1e-2f);
    // The wall probe reaches past the eye and the 0.1 m near plane in every stance, so a wall is
    // sensed before the camera can be inside it.
    constexpr std::int32_t kNearPlaneMm = 100;
    for (const auto& race : table.races())
        for (std::size_t stance = 0; stance < 3; ++stance) {
            const auto level = race.stance_forward_mm[stance] > 0 ? race.stance_forward_mm[stance]
                                                                  : race.view_forward_mm;
            // Looking straight down is where a pitch curve puts the eye furthest forward.
            const auto furthest = std::max(
                level,
                static_cast<std::int32_t>(std::lround(game::ViewForwardMm(race, -90.0f, stance))));
            EXPECT_GT(race.wall_reach_mm[stance], furthest + kNearPlaneMm)
                << race.id << " " << stance;
        }
    // The eye eases between stances, and standing is now closer to crouching than it was.
    EXPECT_LT(lowhead.stance_forward_mm[1] - lowhead.stance_forward_mm[0], 533 - 100);
}

// Dipsnout's view with the head tipped far down showed the inside of the cowl, so its eye comes
// forward on a curve (63 level, 83 at 45 degrees, 333 straight down) and the eye heights and
// offsets of the crouch and the crawl are the model's. Red: the table had the default crouch
// (1020) and 90 mm at every pitch and stance. The second build of the model sits its head
// 27 mm further back, so the level offset is 63.
TEST(RaceBodies, DipsnoutsEyeLeavesTheCowlWhenTheViewTipsDown) {
    game::RaceBodies table;
    std::vector<std::string> errors;
    ASSERT_TRUE(table.Read(SourceRoot(), errors)) << (errors.empty() ? "" : errors.front());
    const auto& dipsnout = table.Find("dipsnout");
    EXPECT_EQ(dipsnout.stance_eye_mm, (std::array<std::int32_t, 3>{1620, 1098, 419}));
    EXPECT_EQ(dipsnout.stance_forward_mm, (std::array<std::int32_t, 3>{63, 350, 107}));
    ASSERT_EQ(dipsnout.view_forward_by_pitch.size(), 3u);
    EXPECT_FLOAT_EQ(game::ViewForwardMm(dipsnout, 30.0f), 63.0f);
    EXPECT_FLOAT_EQ(game::ViewForwardMm(dipsnout, 0.0f), 63.0f);
    EXPECT_FLOAT_EQ(game::ViewForwardMm(dipsnout, -22.5f), 73.0f);
    EXPECT_FLOAT_EQ(game::ViewForwardMm(dipsnout, -45.0f), 83.0f);
    EXPECT_FLOAT_EQ(game::ViewForwardMm(dipsnout, -90.0f), 333.0f);
    // The curve adds the same to every stance's own level offset.
    EXPECT_FLOAT_EQ(game::ViewForwardMm(dipsnout, -90.0f, 1), 350.0f + 270.0f);
    EXPECT_FLOAT_EQ(game::ViewForwardMm(dipsnout, -90.0f, 2), 107.0f + 270.0f);
    EXPECT_EQ(game::StanceEyeMm(dipsnout, 1), 1098);
    EXPECT_EQ(game::StanceEyeMm(dipsnout, 2), 419);
    // The wall probe still reaches past the furthest eye and the near plane (checked for every
    // race above); Dipsnout lists its own reach for that.
    EXPECT_GT(dipsnout.wall_reach_mm[1], 350 + 270 + 100);
    // The simulated body is still the shared one.
    EXPECT_TRUE(game::SameBuild(dipsnout, game::DefaultRaceBody()));
}

// A race may list how far further forward the eye sits when the view tips down, so that it stays
// out of the chest. This pins the curve with a made-up race.
TEST(RaceBodies, AListedPitchCurveBringsTheEyeForwardLookingDown) {
    game::RaceBodies table;
    std::vector<std::string> errors;
    ASSERT_TRUE(Parse(table,
                      Doc(R"({"eye_height_mm":1500,"view_forward_mm":100,
"stance_eye_mm":[1500,958,337],"stance_forward_mm":[100,533,346],
"view_forward_by_pitch":[[0,100],[-45,120],[-90,370]]})"),
                      errors));
    const auto& tall = table.Find("tall");
    EXPECT_FLOAT_EQ(game::ViewForwardMm(tall, 0.0f), 100.0f);
    EXPECT_FLOAT_EQ(game::ViewForwardMm(tall, 40.0f), 100.0f) << "looking up changes nothing";
    EXPECT_FLOAT_EQ(game::ViewForwardMm(tall, -45.0f), 120.0f);
    EXPECT_FLOAT_EQ(game::ViewForwardMm(tall, -22.5f), 110.0f);
    EXPECT_FLOAT_EQ(game::ViewForwardMm(tall, -90.0f), 370.0f);
    EXPECT_FLOAT_EQ(game::ViewForwardMm(tall, -120.0f), 370.0f);
    EXPECT_NEAR(game::ViewRayGapMm(tall, 0.0f), 0.0f, 1e-3f);
    for (float pitch = -45.0f; pitch <= 60.0f; pitch += 5.0f)
        EXPECT_LT(game::ViewRayGapMm(tall, pitch), 90.0f) << pitch;
    EXPECT_NEAR(game::ViewRayGapMm(tall, -90.0f), 370.0f, 1e-2f);
    EXPECT_FLOAT_EQ(game::ViewForwardMm(tall, -90.0f, 1), 533.0f + 270.0f);
}

// Races without the list, and a missing entry, keep one offset at every pitch.
TEST(RaceBodies, ARaceWithoutAPitchCurveKeepsOneOffsetAndEachRaceHasItsStances) {
    game::RaceBodies table;
    std::vector<std::string> errors;
    ASSERT_TRUE(table.Read(SourceRoot(), errors)) << (errors.empty() ? "" : errors.front());
    const auto& lowhead = table.Find("lowhead");
    EXPECT_FLOAT_EQ(game::ViewForwardMm(lowhead, -80.0f), 368.0f);
    EXPECT_FLOAT_EQ(game::ViewForwardMm(game::DefaultRaceBody(), -80.0f), 90.0f);
    EXPECT_EQ(game::StanceEyeMm(game::DefaultRaceBody(), 0), 1700);
    EXPECT_EQ(game::StanceEyeMm(game::DefaultRaceBody(), 1), 1100);
    EXPECT_EQ(game::StanceEyeMm(game::DefaultRaceBody(), 2), 500);
    // A crouched snout needs a longer and lower probe.
    const auto standing = game::WallProbeOf(lowhead, 0);
    const auto crouched = game::WallProbeOf(lowhead, 1);
    const auto prone = game::WallProbeOf(lowhead, 2);
    EXPECT_NEAR(standing.height_m, 0.97f, 0.01f);
    EXPECT_LT(crouched.height_m, standing.height_m);
    EXPECT_LT(prone.height_m, crouched.height_m);
    EXPECT_GT(crouched.reach_m, 0.774f) << "past the crouch walking snout";
    EXPECT_GT(prone.reach_m, 0.516f);
    const auto before = game::WallProbeOf(game::DefaultRaceBody(), 0);
    EXPECT_NEAR(before.height_m, 1.1f, 1e-4f);
    EXPECT_FLOAT_EQ(before.reach_m, 0.7f);
}

TEST(RaceBodies, AMissingEntryOrFileIsTheBodyOfBefore) {
    game::RaceBodies table;
    std::vector<std::string> errors;
    Luminumbra::TestSupport::HeadlessRoot root;
    ASSERT_TRUE(table.Read(root.path(), errors));
    EXPECT_TRUE(errors.empty());
    EXPECT_FALSE(table.Has("lowhead"));
    const auto& body = table.Find("lowhead");
    EXPECT_EQ(body.eye_height_mm, 1700);
    EXPECT_EQ(body.view_forward_mm, 90);
    EXPECT_EQ(body.stance_heights_mm, (std::array<std::int32_t, 3>{1800, 1200, 600}));
    EXPECT_EQ(body.stride_mm, 3600);
    EXPECT_EQ(body.speeds_mm_s, (std::array<std::int32_t, 4>{3600, 6000, 1400, 600}));
    EXPECT_EQ(body.speeds_mm_s, body::Tuning(body::BipedPreset::Balanced).speeds);
}

TEST(RaceBodies, AnEntryKeepsTheDefaultForEveryFieldItLeavesOut) {
    game::RaceBodies table;
    std::vector<std::string> errors;
    ASSERT_TRUE(Parse(table, Doc(R"({"eye_height_mm":1400,"stride_mm":3000})"), errors));
    const auto& race = table.Find("tall");
    EXPECT_EQ(race.eye_height_mm, 1400);
    EXPECT_EQ(race.stride_mm, 3000);
    EXPECT_EQ(race.view_forward_mm, 90);
    EXPECT_EQ(race.speeds_mm_s, game::DefaultRaceBody().speeds_mm_s);
}

TEST(RaceBodies, UnusableEntriesAreRefusedAndLeaveTheTableAlone) {
    game::RaceBodies table;
    std::vector<std::string> errors;
    ASSERT_TRUE(Parse(table, Doc(R"({"eye_height_mm":1400})"), errors));
    for (const char* bad : {R"({"eye_height_mm":50})",
                            R"({"eye_height_mm":"high"})",
                            R"({"eye_height_mm":1900})", // above the standing capsule
                            R"({"stance_heights_mm":[1800,1800,600]})",
                            R"({"stance_heights_mm":[1800,1200]})",
                            R"({"stance_eye_mm":[1700,1300,500]})", // above the crouch capsule
                            R"({"stance_eye_mm":[1600,1000,400]})", // not from the standing eye
                            R"({"view_forward_by_pitch":[[0,90],[-45,100],[-30,110]]})",
                            R"({"view_forward_by_pitch":[[-10,90]]})",
                            R"({"view_forward_by_pitch":[[0,50]]})", // not view_forward_mm
                            R"({"view_forward_by_pitch":[]})",
                            R"({"stance_forward_mm":[100,0,100]})",
                            R"({"wall_reach_mm":[700,100,700]})",
                            R"({"speeds_mm_s":[7000,6000,1800,900]})", // walks faster than sprints
                            R"({"speed":1})",
                            R"({"selectable":"yes"})"}) {
        errors.clear();
        EXPECT_FALSE(Parse(table, Doc(bad), errors)) << bad;
        EXPECT_FALSE(errors.empty()) << bad;
        EXPECT_EQ(table.Find("tall").eye_height_mm, 1400) << bad;
    }
    errors.clear();
    EXPECT_FALSE(Parse(table, R"({"schema":"other","races":{}})", errors));
    EXPECT_FALSE(Parse(table, "not json", errors));
    EXPECT_FALSE(
        Parse(table, R"({"schema":"luminumbra.race_bodies.v1","races":{"Bad Name":{}}})", errors));
}

TEST(RaceBodies, TheDefaultRaceIsExactlyTheBalancedBodyOfBefore) {
    std::string error;
    const auto balanced = game::CompileBalancedBiped(error);
    ASSERT_NE(balanced, nullptr) << error;
    EXPECT_EQ(balanced->profile->rig_authority, body::Sha256Hex(kOriginalPin));
    const auto race = game::CompileRaceBiped(game::DefaultRaceBody(), error);
    ASSERT_NE(race, nullptr) << error;
    EXPECT_EQ(race->profile->rig_authority, balanced->profile->rig_authority);
    EXPECT_EQ(race->profile->authority_sha256, balanced->profile->authority_sha256);
    EXPECT_EQ(race->stances.heights_mm, balanced->stances.heights_mm);
    EXPECT_EQ(race->stances.stride_um, 3600000);
    // The shipped races do not change the simulated body either.
    game::RaceBodies table;
    std::vector<std::string> errors;
    ASSERT_TRUE(table.Read(SourceRoot(), errors));
    for (const char* id : {"lowhead", "dipsnout"}) {
        const auto policy = game::CompileRaceBiped(table.Find(id), error);
        ASSERT_NE(policy, nullptr) << error;
        EXPECT_EQ(policy->profile->authority_sha256, balanced->profile->authority_sha256) << id;
    }
}

TEST(RaceBodies, AChangedBuildIsAnotherPinnedBody) {
    std::string error;
    game::RaceBody race = game::DefaultRaceBody();
    race.id = "short";
    race.stance_heights_mm = {1750, 1150, 600};
    race.stride_mm = 3000;
    const auto policy = game::CompileRaceBiped(race, error);
    ASSERT_NE(policy, nullptr) << error;
    const auto balanced = game::CompileBalancedBiped(error);
    ASSERT_NE(balanced, nullptr);
    EXPECT_NE(policy->profile->rig_authority, balanced->profile->rig_authority);
    EXPECT_EQ(policy->stances.heights_mm[0], 1750);
    EXPECT_EQ(policy->stances.heights_mm[1], 1150);
    EXPECT_EQ(policy->stances.stride_um, 3000000);
    EXPECT_EQ(policy->rig.envelope.height, 1750000);
}

server::ServerWorldRunnerConfig Config(const std::string& root,
                                       std::shared_ptr<const game::BipedPolicy> policy) {
    server::ServerWorldRunnerConfig config;
    config.root_path = root;
    config.seed = "1337";
    config.surface_radius = config.collision_radius = config.test_streaming_radius_cap = 1;
    config.finite_hydrology = false;
    config.avatar_count = 1;
    auto& plan = config.body_plan.emplace();
    plan.owners = {{0, 1, kPlayer}};
    plan.spawn.profile = policy->profile;
    plan.spawn.standing = policy->stances.sets[0];
    plan.spawn.motion = policy->motion;
    plan.spawn.policy_epoch = 1;
    plan.spawn.join_epoch = 5;
    plan.spawn.item_digest = body::Sha256Hex("none");
    plan.spawn.module_digest = body::Sha256Hex(body::kBipedMovementPolicy);
    plan.biped = std::move(policy);
    return config;
}

// The fastest the player moves along z in 12 ticks of full forward input.
int PeakWalk(const std::shared_ptr<const game::BipedPolicy>& policy) {
    Luminumbra::TestSupport::HeadlessRoot root;
    Runner runner(Config(root.root_string(), policy));
    EXPECT_TRUE(runner.Boot()) << runner.GetBootError();
    if (!runner.Session())
        return -1;
    auto& session = *runner.Session();
    for (int i = 0; i < 90; ++i)
        EXPECT_EQ(runner.RunFixedTicks(1).ticks_executed, 1u);
    int peak = 0;
    for (int i = 0; i < 12; ++i) {
        auto* entry = session.BodyRoster().Find(kPlayer);
        if (!entry)
            return -1;
        body::BodyIntentV1 command;
        const auto& state = entry->ledger.state();
        command.key = state.key;
        command.session_epoch = state.session_epoch;
        command.control_epoch = state.control_epoch;
        command.tick = entry->ledger.next_tick();
        command.command_sequence = static_cast<std::uint32_t>(command.tick);
        command.axes[static_cast<std::size_t>(body::BodyAxis::Forward)] = body::kAxisMax;
        command.pace = 65535;
        EXPECT_EQ(entry->ledger.Admit(command).status, body::AdmitStatus::Accepted);
        EXPECT_EQ(runner.RunFixedTicks(1).ticks_executed, 1u);
        peak = std::max(peak, std::abs(entry->ledger.state().velocity_mm_s[2]));
    }
    return peak;
}

TEST(RaceBodies, ARaceWalksAtItsOwnSpeedAndTheDefaultAtTheOldOne) {
    std::string error;
    game::RaceBody slow = game::DefaultRaceBody();
    slow.id = "slow";
    slow.speeds_mm_s = {1200, 3000, 900, 450};
    const auto slow_policy = game::CompileRaceBiped(slow, error);
    ASSERT_NE(slow_policy, nullptr) << error;
    // Only the speeds differ, so peers share the pin and only the walk changes.
    EXPECT_EQ(slow_policy->profile->rig_authority,
              game::CompileBalancedBiped(error)->profile->rig_authority);
    const int slow_peak = PeakWalk(slow_policy);
    EXPECT_GT(slow_peak, 600);
    EXPECT_LE(slow_peak, 1200);
    const int default_peak = PeakWalk(game::CompileRaceBiped(game::DefaultRaceBody(), error));
    EXPECT_GT(default_peak, 1800);
    EXPECT_LE(default_peak, 3600);
}

// A host gives a player the race it asked for when that race can be started and otherwise the
// first one that can. It never refuses, and a world with no table gives no race at all, which is
// the body every player had before races existed.
TEST(RaceBodies, TheHostGivesWhatWasAskedForOrTheFirstStartableRace) {
    game::RaceBodies table;
    std::vector<std::string> errors;
    ASSERT_TRUE(table.Read(SourceRoot(), errors)) << (errors.empty() ? "" : errors.front());
    EXPECT_EQ(table.Startable(), (std::vector<std::string>{"lowhead", "dipsnout"}));
    EXPECT_EQ(table.Admit("dipsnout"), "dipsnout");
    EXPECT_EQ(table.Admit("lowhead"), "lowhead");
    EXPECT_EQ(table.Admit(""), "lowhead") << "nobody asked: the first one";
    EXPECT_EQ(table.Admit("grovestrider"), "lowhead") << "not a race";
    EXPECT_EQ(table.Admit("Dipsnout"), "lowhead") << "ids are exact, not case folded";

    game::RaceBodies locked;
    ASSERT_TRUE(Parse(locked, Doc(R"({"eye_height_mm":1400})"), errors));
    EXPECT_TRUE(locked.Startable().empty());
    EXPECT_EQ(locked.Admit("tall"), "") << "a race that is not selectable cannot be begun as";
    game::RaceBodies none;
    EXPECT_EQ(none.Admit("lowhead"), "");
}

// Red: a villager's row is missing, can be begun as, changes the shared build, or makes the host
// treat an id without a row differently.
TEST(RaceBodies, TheVillagersHaveBodiesButNobodyBeginsAsThem) {
    game::RaceBodies table;
    std::vector<std::string> errors;
    ASSERT_TRUE(table.Read(SourceRoot(), errors)) << (errors.empty() ? "" : errors.front());
    EXPECT_TRUE(errors.empty());
    for (const std::string id : {"sen", "ilo"}) {
        ASSERT_TRUE(table.Has(id)) << id;
        EXPECT_FALSE(table.Find(id).selectable) << id;
        EXPECT_EQ(table.Admit(id), "lowhead") << id << " was asked for as a starting race";
        // Peers need no new rules for them: only the view and the figure's height are their own.
        EXPECT_TRUE(game::SameBuild(table.Find(id), game::DefaultRaceBody())) << id;
    }
    EXPECT_EQ(table.Startable(), (std::vector<std::string>{"lowhead", "dipsnout"}));
    // The eyes of the two figures in standing, crouching and crawling.
    EXPECT_EQ(table.Find("sen").stance_eye_mm, (std::array<std::int32_t, 3>{1500, 1026, 397}));
    EXPECT_EQ(table.Find("ilo").stance_eye_mm, (std::array<std::int32_t, 3>{1737, 1088, 417}));
    EXPECT_FALSE(table.Has("nobody"));
    EXPECT_EQ(table.Find("nobody").eye_height_mm, game::DefaultRaceBody().eye_height_mm);
    EXPECT_EQ(table.Admit("nobody"), "lowhead");
}

// Red: a peer with another table cannot be told apart, or a harmless change of spacing or notes
// does. Green: the digest follows every value in table order, and nothing else.
TEST(RaceBodies, TheDigestFollowsEveryValueAndNothingElse) {
    const auto digest = [](const std::string& text) {
        game::RaceBodies table;
        std::vector<std::string> errors;
        EXPECT_TRUE(table.Parse(text, errors)) << text;
        return table.Digest();
    };
    const auto two = [](const std::string& a, const std::string& b) {
        return std::string(R"({"schema":"luminumbra.race_bodies.v1","races":{"a":)") + a +
               R"(,"b":)" + b + "}}";
    };
    const std::string tall = R"({"eye_height_mm":1500,"selectable":true})";
    const std::string small = R"({"eye_height_mm":1620,"stride_mm":3000})";
    const auto base = digest(two(tall, small));
    EXPECT_NE(base, 0u);
    EXPECT_EQ(digest(two(tall, small)), base);
    EXPECT_EQ(digest(two(R"({ "selectable" : true , "eye_height_mm" : 1500, "note":"x" })", small)),
              base)
        << "spacing, key order and notes are not values";
    game::RaceBodies empty;
    EXPECT_EQ(empty.Digest(), 0u);

    const auto changes = std::to_array<std::pair<const char*, std::string>>({
        {"eye", R"({"eye_height_mm":1501,"selectable":true})"},
        {"selectable", R"({"eye_height_mm":1500})"},
        {"forward", R"({"eye_height_mm":1500,"selectable":true,"view_forward_mm":91})"},
        {"stance eye",
         R"({"eye_height_mm":1500,"selectable":true,"stance_eye_mm":[1500,900,300]})"},
        {"stance forward",
         R"({"eye_height_mm":1500,"selectable":true,"stance_forward_mm":[100,500,300]})"},
        {"wall reach", R"({"eye_height_mm":1500,"selectable":true,"wall_reach_mm":[700,900,650]})"},
        {"pitch curve",
         R"({"eye_height_mm":1500,"selectable":true,"view_forward_by_pitch":[[0,90],[-45,120]]})"},
        {"stride", R"({"eye_height_mm":1500,"selectable":true,"stride_mm":3000})"},
        {"speeds",
         R"({"eye_height_mm":1500,"selectable":true,"speeds_mm_s":[3600,6000,1800,800]})"},
    });
    for (const auto& [what, race] : changes)
        EXPECT_NE(digest(two(race, small)), base) << what;
    EXPECT_NE(digest(two(small, tall)), base) << "the order of the races is a value";
    EXPECT_NE(digest(std::string(R"({"schema":"luminumbra.race_bodies.v1","races":{"c":)") + tall +
                     R"(,"b":)" + small + "}}"),
              base)
        << "so is a race's id";
    EXPECT_NE(
        digest(std::string(R"({"schema":"luminumbra.race_bodies.v1","races":{"a":)") + tall + "}}"),
        base)
        << "and a missing race";
}

// The complete player table that older hosts and guests hash, in its original order.
constexpr const char* kOriginalRaces = R"({"schema":"luminumbra.race_bodies.v1","races":{
        "lowhead":{"selectable":true,"eye_height_mm":1500,"view_forward_mm":368,
            "stance_eye_mm":[1500,958,284],"stance_forward_mm":[368,533,357],
            "wall_reach_mm":[700,900,650],"body_height_mm":1620},
        "dipsnout":{"selectable":true,"eye_height_mm":1620,"view_forward_mm":63,
            "stance_eye_mm":[1620,1098,419],"stance_forward_mm":[63,350,107],
            "view_forward_by_pitch":[[0,63],[-45,83],[-90,333]],
            "wall_reach_mm":[700,900,700],"body_height_mm":1850}
    }})";
constexpr std::uint64_t kOriginalRaceDigest = 0x4111c914acd91bb4ull;

TEST(RaceBodies, VillagersKeepTheOriginalTwoRaceSessionDigest) {
    game::RaceBodies original, shipped;
    std::vector<std::string> errors;
    ASSERT_TRUE(original.Parse(kOriginalRaces, errors));
    ASSERT_TRUE(shipped.Read(SourceRoot(), errors));
    EXPECT_EQ(original.Digest(), kOriginalRaceDigest);
    EXPECT_NE(shipped.Digest(), original.Digest());
    EXPECT_EQ(original.SessionDigest(), original.Digest());
    EXPECT_EQ(shipped.SessionDigest(), original.Digest());
    game::RaceBodies locked;
    ASSERT_TRUE(locked.Parse(Doc(R"({"selectable":false})"), errors));
    EXPECT_NE(locked.Digest(), 0u);
    EXPECT_EQ(locked.SessionDigest(), 0u);
}

// The fingerprint follows the player rows on both sides of a join.
TEST(RaceBodies, ABootedWorldFingerprintsItsOwnRaceTable) {
    const auto booted = [](const std::string& table, std::uint64_t& digest, bool guest = false) {
        Luminumbra::TestSupport::HeadlessRoot root;
        if (!table.empty()) {
            const auto path = root.path() / game::kRaceBodiesPath;
            std::filesystem::create_directories(path.parent_path());
            std::ofstream(path) << table;
        }
        server::ServerWorldRunnerConfig config;
        config.root_path = root.root_string();
        config.seed = "1337";
        config.surface_radius = config.collision_radius = 1;
        config.test_streaming_radius_cap = 2;
        config.finite_hydrology = false;
        config.autosave_interval_ticks = 0;
        Luminumbra::Net::SessionJoinLimits limits;
        limits.players = 2;
        limits.reserve_ticks = 100000;
        if (guest)
            config.joins_session = true;
        else
            config.session_host = limits;
        Runner runner(std::move(config));
        EXPECT_TRUE(runner.Boot()) << runner.GetBootError();
        if (!runner.Session())
            return std::uint64_t{0};
        digest = runner.Session()->GameTablesDigest();
        EXPECT_EQ(runner.SessionFingerprint(),
                  world::RuntimeCheckpoint::Fingerprint(*runner.Session()));
        return runner.SessionFingerprint();
    };
    const std::string first = Doc(R"({"eye_height_mm":1500,"selectable":true})");
    const std::string second = Doc(R"({"eye_height_mm":1620,"selectable":true})");
    std::uint64_t none = 1, a = 0, b = 0, again = 0;
    const auto bare = booted("", none);
    const auto one = booted(first, a);
    const auto two = booted(second, b);
    const auto repeat = booted(first, again);
    EXPECT_EQ(none, 0u);
    game::RaceBodies table;
    std::vector<std::string> errors;
    ASSERT_TRUE(table.Parse(first, errors));
    EXPECT_EQ(a, table.Digest());
    EXPECT_NE(a, b);
    EXPECT_EQ(again, a);
    EXPECT_NE(one, 0u);
    EXPECT_EQ(one, repeat);
    EXPECT_NE(one, two) << "another table is another fingerprint";
    EXPECT_NE(one, bare);

    const auto shipped =
        Luminumbra::TestSupport::ReadClockTestFile(SourceRoot() / game::kRaceBodiesPath);
    const std::string original = kOriginalRaces;
    for (const bool old_host : {false, true}) {
        SCOPED_TRACE(old_host ? "original host table" : "original guest table");
        std::uint64_t host_digest = 0, guest_digest = 0;
        const auto host = booted(old_host ? original : shipped, host_digest);
        const auto guest = booted(old_host ? shipped : original, guest_digest, true);
        EXPECT_NE(host, 0u);
        EXPECT_EQ(host, guest);
        EXPECT_EQ(host_digest, kOriginalRaceDigest);
        EXPECT_EQ(guest_digest, kOriginalRaceDigest);
    }
}

TEST(RaceBodies, ALoadedTableIsNeverNullAndNamesItsProblems) {
    std::vector<std::string> errors;
    const auto shipped = game::LoadRaceBodies(SourceRoot(), errors);
    ASSERT_NE(shipped, nullptr);
    EXPECT_TRUE(shipped->Has("dipsnout"));
    EXPECT_TRUE(errors.empty());
    Luminumbra::TestSupport::HeadlessRoot root;
    const auto empty = game::LoadRaceBodies(root.path(), errors);
    ASSERT_NE(empty, nullptr);
    EXPECT_TRUE(empty->races().empty());
}

} // namespace
