// Where the action ray of a player starts. The host and every guest work it out from the
// committed body and the race table in whole millimetres, and the reach is measured so that
// leaning gains nothing.
//
// Red: the ray stays at the standing height of the race, the pitch curve is not read, a lean
// adds reach, or the eye can lie inside or behind a wall.

#include "luminumbra_common/body/BodySweep.h"
#include "luminumbra_common/game/RaceBodies.h"
#include "luminumbra_common/game/SettledEye.h"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

namespace {
namespace body = luminumbra::body;
namespace game = luminumbra::game;

constexpr std::int32_t kDegree = 256;
constexpr std::array<std::int32_t, 3> kPitches{0, -45 * kDegree, -body::kPitchMax};

std::filesystem::path SourceRoot() {
    auto path = std::filesystem::path(__FILE__).parent_path();
    while (!std::filesystem::exists(path / game::kRaceBodiesPath) && path.has_parent_path() &&
           path != path.parent_path())
        path = path.parent_path();
    return path;
}

game::RaceBodies Shipped() {
    game::RaceBodies table;
    std::vector<std::string> errors;
    if (!table.Read(SourceRoot(), errors))
        ADD_FAILURE() << (errors.empty() ? "" : errors.front());
    return table;
}

body::BodyState Stand(std::uint8_t posture, std::int32_t pitch, std::int32_t yaw = 0) {
    body::BodyState state;
    state.position_mm = {1000, 2000, 3000};
    state.posture = posture;
    state.pitch = pitch;
    state.yaw = yaw;
    return state;
}

body::SweepCandidate Wall(std::int64_t z, std::int64_t thickness_half) {
    body::SweepCandidate box;
    box.kind = body::CandidateKind::Box;
    box.priority = body::Obstruction::Solid;
    box.target.kind = body::CandidateKind::Box;
    box.target.geometry = body::detail::SolidId({77, 1, 0}, 0);
    box.origin_mm = {1000, 3500, z};
    box.half_mm = {3000, 3000, thickness_half};
    return box;
}

body::CandidateSet Cover(const std::vector<body::SweepCandidate>& walls) {
    body::CandidateSet set;
    body::WorkBudget budget;
    for (const auto& wall : walls)
        EXPECT_EQ(body::AddCandidate(set, wall, budget), body::SweepFault::None);
    body::FinalizeCandidates(set);
    return set;
}

// A made-up race with a pitch curve, because the shipped races have none: 100 level, 120 at
// 45 degrees down and 370 straight down.
game::RaceBodies Curved() {
    game::RaceBodies table;
    std::vector<std::string> errors;
    if (!table.Parse(R"({"schema":"luminumbra.race_bodies.v1","races":{"curved":{
"selectable":true,"eye_height_mm":1500,"view_forward_mm":100,"stance_eye_mm":[1500,958,337],
"stance_forward_mm":[100,533,346],"view_forward_by_pitch":[[0,100],[-45,120],[-90,370]]}}})",
                     errors))
        ADD_FAILURE() << (errors.empty() ? "" : errors.front());
    return table;
}

TEST(SettledEye, ThePitchCurveIsWorkedOutInWholeMillimetresAndFollowsTheFloatOne) {
    const auto table = Curved();
    const auto& curved = table.Find("curved");
    EXPECT_EQ(game::SettledForwardMm(curved, 0, 0), 100);
    EXPECT_EQ(game::SettledForwardMm(curved, -45 * kDegree, 0), 120);
    EXPECT_EQ(game::SettledForwardMm(curved, -90 * kDegree, 0), 370);
    // Looking up adds nothing, and a crouch brings the whole curve forward by its own level.
    EXPECT_EQ(game::SettledForwardMm(curved, 30 * kDegree, 0), 100);
    EXPECT_EQ(game::SettledForwardMm(curved, 0, 1), 533);
    EXPECT_EQ(game::SettledForwardMm(curved, -90 * kDegree, 1), 533 + 270);
    auto races = Shipped().races();
    races.push_back(curved);
    for (const auto& race : races)
        for (std::size_t posture = 0; posture < 3; ++posture)
            for (std::int32_t units = -89 * kDegree; units <= 30 * kDegree; units += 97)
                EXPECT_NEAR(static_cast<float>(game::SettledForwardMm(race, units, posture)),
                            game::ViewForwardMm(race, static_cast<float>(units) / 256.0f, posture),
                            1.0f)
                    << race.id << " stance " << posture << " pitch " << units;
}

// Lowhead's eye is the model's eye in every stance, so the settled offset does not move with the
// pitch. Red: it was 100 level and 370 straight down.
TEST(SettledEye, LowheadsSettledEyeIsTheModelsEyeAtEveryPitch) {
    const auto table = Shipped();
    const auto& lowhead = table.Find("lowhead");
    for (const auto pitch : {30 * kDegree, 0, -45 * kDegree, -90 * kDegree}) {
        EXPECT_EQ(game::SettledForwardMm(lowhead, pitch, 0), 368) << pitch;
        EXPECT_EQ(game::SettledForwardMm(lowhead, pitch, 1), 533) << pitch;
        EXPECT_EQ(game::SettledForwardMm(lowhead, pitch, 2), 346) << pitch;
    }
}

// Dipsnout's action ray starts where its camera does: out of the cowl when the view tips down.
// Red: 90 mm at every pitch (63 level since the second build of the model).
TEST(SettledEye, DipsnoutsSettledEyeComesForwardOnTheTableCurve) {
    const auto table = Shipped();
    const auto& dipsnout = table.Find("dipsnout");
    EXPECT_EQ(game::SettledForwardMm(dipsnout, 30 * kDegree, 0), 63);
    EXPECT_EQ(game::SettledForwardMm(dipsnout, 0, 0), 63);
    EXPECT_EQ(game::SettledForwardMm(dipsnout, -45 * kDegree, 0), 83);
    EXPECT_EQ(game::SettledForwardMm(dipsnout, -90 * kDegree, 0), 333);
    EXPECT_EQ(game::SettledForwardMm(dipsnout, -90 * kDegree, 1), 620);
    EXPECT_EQ(game::SettledForwardMm(dipsnout, 0, 1), 350);
    EXPECT_EQ(game::SettledForwardMm(dipsnout, 0, 2), 107);
    EXPECT_EQ(game::SettleEye(&dipsnout, Stand(1, 0)).axis.y, 2000 + 1098);
    EXPECT_EQ(game::SettleEye(&dipsnout, Stand(2, 0)).axis.y, 2000 + 419);
}

TEST(SettledEye, EveryStanceAndPitchPutsTheEyeWhereTheRaceTableSays) {
    const auto table = Shipped();
    for (const auto& race : table.races()) {
        for (std::uint8_t posture = 0; posture < 3; ++posture) {
            for (const auto pitch : kPitches) {
                const auto state = Stand(posture, pitch);
                const auto eye = game::SettleEye(&race, state);
                const auto height = game::StanceEyeMm(race, posture);
                const auto forward = game::SettledForwardMm(race, pitch, posture);
                const auto where = race.id + " stance " + std::to_string(posture) + " pitch " +
                                   std::to_string(pitch);
                EXPECT_EQ(eye.axis, (body::Vec3i{1000, 2000 + height, 3000})) << where;
                EXPECT_EQ(eye.eye, (body::Vec3i{1000, 2000 + height, 3000 + forward})) << where;
                EXPECT_EQ(eye.level_forward_mm, game::SettledForwardMm(race, 0, posture)) << where;
                EXPECT_FALSE(eye.held_back);
            }
        }
    }
    // The race's own eye, not one height for everybody: Lowhead crouched sits at 958 mm.
    const auto& lowhead = table.Find("lowhead");
    EXPECT_EQ(game::SettleEye(&lowhead, Stand(1, 0)).axis.y, 2000 + 958);
    EXPECT_EQ(game::SettleEye(&lowhead, Stand(2, 0)).axis.y, 2000 + 337);
    EXPECT_EQ(game::SettleEye(&lowhead, Stand(0, 0)).axis.y, 2000 + 1500);
}

TEST(SettledEye, TheForwardFollowsTheWayTheBodyFaces) {
    const auto table = Shipped();
    const auto& lowhead = table.Find("lowhead");
    // A quarter turn: local forward is world +X.
    const auto forward = game::SettledForwardMm(lowhead, -body::kPitchMax, 0);
    ASSERT_GT(forward, 360);
    const auto turned = game::SettleEye(&lowhead, Stand(0, -body::kPitchMax, 90 * kDegree));
    EXPECT_EQ(turned.eye, (body::Vec3i{1000 + forward, 2000 + 1500, 3000}));
    const auto back = game::SettleEye(&lowhead, Stand(0, -body::kPitchMax, 180 * kDegree));
    EXPECT_EQ(back.eye, (body::Vec3i{1000, 2000 + 1500, 3000 - forward}));
}

TEST(SettledEye, TheHostAndAGuestWithTheirOwnReadOfTheTableGetTheSamePoint) {
    const auto host = Shipped();
    const auto guest = Shipped();
    for (const auto& race : host.races()) {
        const auto& other = guest.Find(race.id);
        for (std::uint8_t posture = 0; posture < 3; ++posture)
            for (const auto pitch : kPitches)
                for (const std::int32_t yaw : {0, 31 * kDegree, 200 * kDegree}) {
                    const auto state = Stand(posture, pitch, yaw);
                    const auto a = game::SettleEye(&race, state);
                    const auto b = game::SettleEye(&other, state);
                    EXPECT_EQ(a.axis, b.axis);
                    EXPECT_EQ(a.eye, b.eye);
                }
    }
}

TEST(SettledEye, ABodyOfNoRaceHasTheDefaultRace) {
    const auto& fallback = game::DefaultRaceBody();
    for (std::uint8_t posture = 0; posture < 3; ++posture)
        for (const auto pitch : kPitches) {
            const auto none = game::SettleEye(nullptr, Stand(posture, pitch));
            const auto def = game::SettleEye(&fallback, Stand(posture, pitch));
            EXPECT_EQ(none.eye, def.eye);
        }
    EXPECT_EQ(game::SettleEye(nullptr, Stand(0, 0)).axis.y, 2000 + 1700);
}

// The reach is the same from the same body whatever way the eye leans: looking down brings the
// eye forward, and that must not bring anything within reach that a body looking level cannot.
TEST(SettledEye, LeaningForwardGainsNoReach) {
    const auto table = Shipped();
    constexpr std::int64_t kReach = 4000;
    std::set<std::string> leaning_races;
    for (const auto& race : table.races()) {
        for (std::uint8_t posture = 0; posture < 3; ++posture) {
            const auto level = game::SettleEye(&race, Stand(posture, 0));
            const auto down = game::SettleEye(&race, Stand(posture, -body::kPitchMax));
            ASSERT_GE(down.eye.z, level.eye.z);
            bool eye_alone_would_have_gained = false;
            for (std::int32_t z = 3000; z < 3000 + 5000; z += 10) {
                const std::array<std::int32_t, 3> aim{1000, 2000, z};
                const auto level_axis = std::pow(static_cast<double>(z - 3000), 2) +
                                        std::pow(static_cast<double>(level.axis.y - 2000), 2);
                const double limit =
                    std::pow(static_cast<double>(kReach + level.level_forward_mm), 2);
                // Nothing beyond what the stance reaches from its own centre line.
                if (game::Reaches(down, aim, kReach)) {
                    EXPECT_LE(level_axis, limit)
                        << race.id << " stance " << int{posture} << " z " << z;
                }
                const auto from_eye = std::pow(static_cast<double>(z - down.eye.z), 2) +
                                      std::pow(static_cast<double>(down.eye.y - 2000), 2);
                if (from_eye <= std::pow(static_cast<double>(kReach), 2) && level_axis > limit)
                    eye_alone_would_have_gained = true;
            }
            // A race whose eye comes no further forward looking down than level has no lean.
            const bool leans = down.eye.z - down.axis.z > level.level_forward_mm;
            if (leans)
                leaning_races.insert(race.id);
            EXPECT_EQ(eye_alone_would_have_gained, leans)
                << race.id << " stance " << int{posture}
                << ": the test must reach past the point where a lean would have added";
        }
    }
    EXPECT_TRUE(leaning_races.contains("dipsnout")) << "the shipped table has a race that leans";
}

TEST(SettledEye, ThePointOnTheGroundAimedAtIsReachedFromTheSettledEyeNotTheStandingOne) {
    const auto table = Shipped();
    const auto& lowhead = table.Find("lowhead");
    constexpr std::int64_t kReach = 1000;
    // Crawling: the eye is 337 mm up. A point 900 mm ahead on the ground is in reach. From the
    // standing eye of 1500 mm the same point would have been 1750 mm away.
    const auto crawl = game::SettleEye(&lowhead, Stand(2, -body::kPitchMax));
    EXPECT_TRUE(game::Reaches(crawl, {1000, 2000, 3000 + 900}, kReach));
    const std::int64_t standing = 1500;
    EXPECT_GT(std::hypot(900.0, static_cast<double>(standing)), static_cast<double>(kReach));
    // And what is further than the reach of the crawling eye stays out.
    EXPECT_FALSE(game::Reaches(crawl, {1000, 2000, 3000 + 1500}, kReach));
}

TEST(SettledEye, AWallStopsTheEyeBeforeItAndNeverLetsItThrough) {
    const auto table = Shipped();
    const auto& lowhead = table.Find("lowhead");
    // Standing looking down: the eye wants about 364 mm ahead of the axis. A thin wall stands 300
    // mm ahead (its faces at 270 and 330), so the eye would end up behind it.
    auto eye = game::SettleEye(&lowhead, Stand(0, -body::kPitchMax));
    ASSERT_GT(eye.eye.z, 3330);
    const auto wall = Cover({Wall(3300, 30)});
    body::WorkBudget budget;
    game::HoldBack(eye, wall, budget);
    EXPECT_TRUE(eye.held_back);
    EXPECT_GE(eye.eye.z, 3000);
    EXPECT_LT(eye.eye.z, 3270) << "in front of the wall's face";
    EXPECT_EQ(eye.eye.x, 1000);
    EXPECT_EQ(eye.eye.y, 3500);
    EXPECT_EQ(eye.axis.z, 3000);
}

TEST(SettledEye, AWallAgainstTheBodyLeavesTheEyeOnTheAxis) {
    const auto table = Shipped();
    const auto& lowhead = table.Find("lowhead");
    auto eye = game::SettleEye(&lowhead, Stand(1, -45 * kDegree));
    ASSERT_NE(eye.eye, eye.axis);
    // The face of this wall is 60 mm ahead of the axis: no head fits between.
    const auto wall = Cover({Wall(3060 + 30, 30)});
    body::WorkBudget budget;
    game::HoldBack(eye, wall, budget);
    EXPECT_EQ(eye.eye, eye.axis);
    EXPECT_TRUE(eye.held_back);
}

TEST(SettledEye, ACoverThatCannotBeReadLeavesTheEyeOnTheAxis) {
    const auto table = Shipped();
    const auto& lowhead = table.Find("lowhead");
    auto eye = game::SettleEye(&lowhead, Stand(0, -body::kPitchMax));
    body::CandidateSet unknown;
    unknown.fault = body::SweepFault::UnknownGeometry;
    body::WorkBudget budget;
    game::HoldBack(eye, unknown, budget);
    EXPECT_EQ(eye.eye, eye.axis);
}

TEST(SettledEye, OpenGroundLeavesTheEyeWhereTheStanceAndPitchPutIt) {
    const auto table = Shipped();
    const auto& lowhead = table.Find("lowhead");
    auto eye = game::SettleEye(&lowhead, Stand(1, -45 * kDegree));
    const auto wanted = eye.eye;
    const auto open = Cover({Wall(9000, 30)});
    body::WorkBudget budget;
    game::HoldBack(eye, open, budget);
    EXPECT_EQ(eye.eye, wanted);
    EXPECT_FALSE(eye.held_back);
}
} // namespace
