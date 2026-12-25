// The first-person camera of a race sits ahead of the body's axis, further than the capsule and
// the near plane reach (Lowhead standing: 368 mm). A wall nearer than that must never show
// through the near plane, the camera comes in at once and goes out slowly, and the action ray
// is not touched by any of it.
//
// Red: no clamp, a sphere as small as the head (100 mm) instead of the near plane's corner, a
// start inside a wall that gives up instead of shrinking, an instant return, or a clamp that
// moves the action ray.

#include "luminumbra_common/body/BodySweep.h"
#include "luminumbra_common/game/RaceBodies.h"
#include "luminumbra_common/game/SettledEye.h"
#include "player/CameraClearance.h"
#include "rendering/Camera.h"

#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <string>
#include <vector>

namespace {
using namespace Luminumbra::Rendering;
namespace body = luminumbra::body;
namespace game = luminumbra::game;

std::filesystem::path SourceRoot() {
    auto path = std::filesystem::path(__FILE__).parent_path();
    while (!std::filesystem::exists(path / game::kRaceBodiesPath) && path.has_parent_path() &&
           path != path.parent_path())
        path = path.parent_path();
    return path;
}

const game::RaceBody& Lowhead() {
    static const game::RaceBodies table = [] {
        game::RaceBodies shipped;
        std::vector<std::string> errors;
        if (!shipped.Read(SourceRoot(), errors))
            ADD_FAILURE() << (errors.empty() ? "" : errors.front());
        return shipped;
    }();
    return table.Find("lowhead");
}

body::BodyState Stand(std::uint8_t posture) {
    body::BodyState state;
    state.position_mm = {0, 0, 0};
    state.posture = posture;
    return state;
}

// A slab whose near face (the one the camera sees) is at `face`, along z, x or y.
body::SweepCandidate Slab(char axis, std::int64_t face, std::int64_t at, std::int64_t id) {
    body::SweepCandidate box;
    box.kind = body::CandidateKind::Box;
    box.priority = body::Obstruction::Solid;
    box.target.kind = body::CandidateKind::Box;
    box.target.geometry = body::detail::SolidId({88, 1, 0}, static_cast<std::size_t>(id));
    constexpr std::int64_t kHalf = 4000;
    constexpr std::int64_t kThick = 50;
    // `at` is the height of the slab's middle for walls and the x/z of the middle for ceilings.
    if (axis == 'z') {
        box.origin_mm = {0, at, face + kThick};
        box.half_mm = {kHalf, kHalf, kThick};
    } else if (axis == 'x') {
        box.origin_mm = {face + kThick, at, 0};
        box.half_mm = {kThick, kHalf, kHalf};
    } else if (axis == 'y') {
        box.origin_mm = {0, face + kThick, at};
        box.half_mm = {kHalf, kThick, kHalf};
    } else { // the floor, its top face at `face`
        box.origin_mm = {0, face - kThick, at};
        box.half_mm = {kHalf, kThick, kHalf};
    }
    return box;
}

body::CandidateSet Cover(const std::vector<body::SweepCandidate>& boxes) {
    body::CandidateSet set;
    body::WorkBudget budget;
    for (const auto& box : boxes)
        EXPECT_EQ(body::AddCandidate(set, box, budget), body::SweepFault::None);
    body::FinalizeCandidates(set);
    return set;
}

const game::RaceBody& Dipsnout() {
    static const game::RaceBodies table = [] {
        game::RaceBodies shipped;
        std::vector<std::string> errors;
        if (!shipped.Read(SourceRoot(), errors))
            ADD_FAILURE() << (errors.empty() ? "" : errors.front());
        return shipped;
    }();
    return table.Find("dipsnout");
}

std::int32_t ClearedFor(const game::RaceBody& race,
                        std::uint8_t posture,
                        float pitch_deg,
                        const std::vector<body::SweepCandidate>& boxes,
                        std::int32_t yaw = 0) {
    const auto axis = game::SettleEye(&race, Stand(posture)).axis;
    const auto cover = Cover(boxes);
    body::WorkBudget budget;
    const auto wanted =
        static_cast<std::int32_t>(std::lround(game::ViewForwardMm(race, pitch_deg, posture)));
    return ClearForwardMm(axis, yaw, wanted, cover, budget);
}

std::int32_t Cleared(std::uint8_t posture,
                     const std::vector<body::SweepCandidate>& boxes,
                     std::int32_t yaw = 0) {
    return ClearedFor(Lowhead(), posture, 0.0f, boxes, yaw);
}
} // namespace

TEST(CameraClearance, TheSweepHoldsEveryCornerOfTheNearPlaneAtTheWidestView) {
    // 110 degrees vertical on 3440x1440 at 0.1 m: half height 142.8, half width 341.2 mm.
    const double half_height = 0.1 * std::tan(55.0 * 3.14159265358979323846 / 180.0);
    const double half_width = half_height * 3440.0 / 1440.0;
    const double corner =
        1000.0 * std::sqrt(0.01 + half_height * half_height + half_width * half_width);
    EXPECT_GE(static_cast<double>(CameraClearanceRadiusMm()), corner);
    EXPECT_LE(static_cast<double>(CameraClearanceRadiusMm()), corner + 1.0);
    EXPECT_EQ(CameraClearanceRadiusMm(), 384);
    EXPECT_EQ(NEAR_PLANE, 0.1f);
    // The default view is narrower, so the widest one is the one that decides.
    EXPECT_LT(NearPlaneCornerMm(45.0f, 16.0f / 9.0f, NEAR_PLANE), CameraClearanceRadiusMm());
    // The head-sized sphere the sweeps of the pose use would leave the corners inside a wall.
    EXPECT_GT(CameraClearanceRadiusMm(), 110);
}

TEST(CameraClearance, OpenGroundLeavesTheEyeWhereTheRaceHasIt) {
    // Only a floor, far below the eye in every stance.
    const auto floor = Slab('f', 0, 0, 1);
    EXPECT_EQ(Cleared(0, {floor}), 368);
    EXPECT_EQ(Cleared(1, {floor}), 533);
    EXPECT_EQ(Cleared(2, {floor}), 346);
    EXPECT_EQ(Cleared(0, {}), 368);
    // And looking the other way round.
    EXPECT_EQ(Cleared(0, {floor}, 90 * 256), 368);
}

TEST(CameraClearance, AWallAheadStopsTheCameraShortOfTheNearPlane) {
    constexpr std::int64_t kRadius = 384;
    // Standing, the eye wants 368 mm. A wall 468 mm from the axis leaves room for 84 mm.
    const auto far = Cleared(0, {Slab('z', 468, 1500, 1)});
    EXPECT_LE(far, 468 - kRadius + 6);
    EXPECT_GE(far, 468 - kRadius - 16);
    // Nearer walls do not fit the sphere around the axis: it shrinks to fit, and the camera is
    // on the axis with the near plane (0.1 m) in front of it, short of the wall.
    for (const std::int64_t face : {150, 300}) {
        const auto reached = Cleared(0, {Slab('z', face, 1500, 1)});
        EXPECT_GE(reached, 0) << face;
        EXPECT_LE(reached, 10) << face;
        EXPECT_GE(face - reached, 100) << face;
    }
    // A wall through the axis leaves no room for any sphere: the camera stays on the axis.
    EXPECT_EQ(Cleared(0, {Slab('z', 20, 1500, 1)}), 0);
    // The wall also holds when the player faces other ways.
    EXPECT_LE(Cleared(0, {Slab('x', 468, 1500, 1)}, 64 * 256), 468 - kRadius + 6);
}

TEST(CameraClearance, ACornerAndAWallBesideTheBodyHoldTheCameraBack) {
    // Walls ahead and to the side, both inside the radius.
    EXPECT_LE(Cleared(0, {Slab('z', 468, 1500, 1), Slab('x', 200, 1500, 2)}), 468 - 100);
    // Pressed into the corner.
    const auto pressed = Cleared(0, {Slab('z', 150, 1500, 1), Slab('x', 150, 1500, 2)});
    EXPECT_GE(pressed, 0);
    EXPECT_LE(pressed, 10);
    // A wall only beside the body does not stop a forward move, and one far beside it does not
    // change the open-ground value.
    EXPECT_EQ(Cleared(0, {Slab('x', 900, 1500, 1)}), 368);
}

TEST(CameraClearance, CrouchingAndCrawlingGetTheSameClamp) {
    // The crouched eye wants 533 mm, the crawling eye 346 mm.
    EXPECT_LE(Cleared(1, {Slab('z', 700, 958, 1)}), 700 - 384 + 6);
    EXPECT_LE(Cleared(2, {Slab('z', 500, 347, 1)}), 500 - 100);
    EXPECT_LE(Cleared(1, {Slab('z', 150, 958, 1)}), 10);
}

TEST(CameraClearance, ALowCeilingEdgeHoldsACrouchedCameraBack) {
    // An overhang whose edge is 300 mm ahead and whose underside is 200 mm over the crouched
    // eye: the head-sized sphere would clear it, the near plane's corners would not.
    const auto& race = Lowhead();
    const auto axis = game::SettleEye(&race, Stand(1)).axis;
    auto overhang = Slab('y', axis.y + 200, 0, 1);
    overhang.origin_mm = {0, axis.y + 200 + 50, 300 + 4000};
    const auto reached = Cleared(1, {overhang});
    EXPECT_GE(reached, 0);
    EXPECT_LT(reached, 100);
    // Open ahead of the same player is the race's own 533.
    EXPECT_EQ(Cleared(1, {}), 533);
}

TEST(CameraClearance, DipsnoutsCurveForwardLookingDownIsHeldBackFromAWallToo) {
    const auto floor = Slab('f', 0, 0, 1);
    const auto& race = Dipsnout();
    // Level it is 90 mm ahead; straight down the table puts it 360 mm ahead, and open ground
    // leaves it there.
    EXPECT_EQ(ClearedFor(race, 0, 0.0f, {floor}), 90);
    EXPECT_EQ(ClearedFor(race, 0, -90.0f, {floor}), 360);
    EXPECT_EQ(ClearedFor(race, 1, -90.0f, {floor}), 620);
    // A wall 468 mm away holds the way down to 84 mm like any other; 150 mm leaves the axis.
    EXPECT_LE(ClearedFor(race, 0, -90.0f, {Slab('z', 468, 1500, 1)}), 468 - 384 + 6);
    EXPECT_LE(ClearedFor(race, 0, -90.0f, {Slab('z', 150, 1500, 1)}), 10);
    // Level, 90 mm ahead is inside what a wall 520 mm away allows (136 mm) and is left alone.
    EXPECT_EQ(ClearedFor(race, 0, 0.0f, {Slab('z', 520, 1500, 1)}), 90);
}

TEST(CameraClearance, ARefusedOrUnreadableCoverLeavesTheCameraOnTheAxis) {
    const auto& race = Lowhead();
    const auto axis = game::SettleEye(&race, Stand(0)).axis;
    body::CandidateSet unreadable;
    unreadable.fault = body::SweepFault::CandidateOverflow;
    body::WorkBudget budget;
    EXPECT_EQ(ClearForwardMm(axis, 0, 368, unreadable, budget), 0);
    body::WorkBudget spent;
    spent.casts.accepted = body::kSweepCastBudget;
    EXPECT_EQ(ClearForwardMm(axis, 0, 368, body::CandidateSet{}, spent), 0);
}

TEST(CameraClearance, TheViewComesInAtOnceAndGoesOutSlowly) {
    ForwardHold hold;
    // Open ground at first: the eye is where it wants to be.
    EXPECT_FLOAT_EQ(hold.Step(368.0f, 368.0f, 0.016f), 368.0f);
    // A wall: in the same frame, not eased.
    EXPECT_FLOAT_EQ(hold.Step(368.0f, 84.0f, 0.016f), 84.0f);
    // The wall is gone: the way out is limited to 1.5 m/s.
    const auto out = hold.Step(368.0f, 368.0f, 0.016f);
    EXPECT_GT(out, 84.0f);
    EXPECT_LE(out, 84.0f + ForwardHold::kOutMmPerSecond * 0.016f + 0.001f);
    // Rough rock: the clear distance jumps up and down, the view only ever moves out slowly
    // and is never beyond what is clear.
    float previous = hold.Step(368.0f, 100.0f, 0.016f);
    for (int frame = 0; frame < 120; ++frame) {
        const float clear = frame % 2 ? 300.0f : 100.0f;
        const float now = hold.Step(368.0f, clear, 0.016f);
        EXPECT_LE(now, clear + 0.001f) << frame;
        EXPECT_LE(now - previous, ForwardHold::kOutMmPerSecond * 0.016f + 0.001f) << frame;
        previous = now;
    }
    // After enough time on open ground it is all the way out, and never past the wish.
    for (int frame = 0; frame < 60; ++frame)
        previous = hold.Step(368.0f, 368.0f, 0.016f);
    EXPECT_FLOAT_EQ(previous, 368.0f);
    EXPECT_FLOAT_EQ(hold.Step(300.0f, 368.0f, 0.016f), 300.0f);
    // Behind the axis the sign is kept.
    ForwardHold behind;
    EXPECT_FLOAT_EQ(behind.Step(-200.0f, -120.0f, 0.016f), -120.0f);
    // A reset starts from what is clear.
    hold.Reset();
    EXPECT_FLOAT_EQ(hold.Step(368.0f, 90.0f, 0.016f), 90.0f);
}

TEST(CameraClearance, TheActionRayDoesNotDependOnTheCameraClamp) {
    const auto& race = Lowhead();
    const auto state = Stand(0);
    // The wall is where the camera clamp holds the view back and the ray still reaches.
    const auto cover = Cover({Slab('z', 468, 1500, 1)});
    const auto ray = [&] {
        auto eye = game::SettleEye(&race, state);
        body::WorkBudget budget;
        game::HoldBack(eye, cover, budget);
        return eye;
    };
    const auto before = ray();
    const auto camera = Cleared(0, {Slab('z', 468, 1500, 1)});
    const auto after = ray();
    EXPECT_EQ(before.eye, after.eye);
    EXPECT_EQ(before.held_back, after.held_back);
    // The ray starts where the head-sized sphere stops (a wall 468 away, 110 mm head), further
    // out than the camera.
    EXPECT_GT(after.eye.z, camera);
    // And with open ground the ray is the settled eye itself.
    auto open = game::SettleEye(&race, state);
    body::WorkBudget budget;
    game::HoldBack(open, Cover({}), budget);
    EXPECT_EQ(open.eye.z, 368);
    EXPECT_FALSE(open.held_back);
}
