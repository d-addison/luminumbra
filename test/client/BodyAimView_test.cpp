#include "../support/BodyAimFixture.h"
#include "luminumbra_common/net/BodyCommands.h"
#include "player/BodyView.h"
#include "rendering/Camera.h"

#include <gtest/gtest.h>

namespace {
using namespace aim_fixture;
using namespace Luminumbra::Rendering;
namespace anim = luminumbra::animation;
constexpr AssistPermission kAllowed{true, true, true};
constexpr BodyKey kNear{BodyKind::Creature, 4, 1};
constexpr BodyKey kFar{BodyKind::Creature, 5, 1};

struct Selection {
    TickInput look;
    AimRay ray{{0, 1000, 0}, {}};
    CandidateSet scene;
    WorkBudget budget;
    std::vector<AimTarget> targets{{kNear, {500, 1000, 10000}, true}};
    AssistResult result;

    Selection() {
        look.look_yaw = 1;
    }
    SweepFault Run(const BodyProfile& profile, AssistPermission policy = kAllowed) {
        budget.begin_tick();
        return AimAssist(profile, policy, kOwner, look, ray, targets, scene, budget, result);
    }
    void Denied(const BodyProfile& profile, AssistPermission policy = kAllowed) {
        ASSERT_EQ(Run(profile, policy), SweepFault::None);
        EXPECT_EQ(result.queries.attempted, 0u) << "field assist.queries";
        EXPECT_EQ(result.targets.attempted, 0u);
        EXPECT_EQ(budget.casts.accepted, 0u);
        EXPECT_EQ(result.selected, BodyKey{});
        EXPECT_EQ(result.correction, AimAngles{});
    }
};

void CheckPermission() {
    const auto rig = Rig();
    const auto profile = Profile(rig);
    Selection fixture;
    fixture.Denied(*profile, {});
    fixture.Denied(*profile, {false, true, true});
    fixture.Denied(*profile, {true, false, true});
    fixture.Denied(*profile, {true, true, false});
    fixture.Denied(*Profile(rig, "milsim"));
    fixture.Denied(*Profile(rig, "balanced", false));
    fixture.Denied(*Profile(
        rig,
        "balanced",
        true,
        R"({"schema":"luminumbra.body_restriction.v1","id":"server","assist_max_ppm":0})"));
    fixture.look.held = kHeldFreeLook;
    fixture.Denied(*profile);
    fixture.look = {};
    fixture.Denied(*profile);
    fixture.look.look_yaw = 1;
    const auto limited = Profile(
        rig,
        "agile",
        true,
        R"({"schema":"luminumbra.body_restriction.v1","id":"server","assist_max_ppm":500000})");
    ASSERT_EQ(fixture.Run(*limited), SweepFault::None);
    EXPECT_EQ(fixture.result.correction.yaw, 64);
    fixture.look.look_yaw = -1;
    ASSERT_EQ(fixture.Run(*profile), SweepFault::None);
    EXPECT_EQ(fixture.result.selected, BodyKey{});
    EXPECT_EQ(fixture.result.correction, AimAngles{});
}

void CheckRanking() {
    const auto profile = Profile(Rig());
    Selection fixture;
    const BodyKey tie{BodyKind::Creature, 4, 2};
    fixture.targets = {{kOwner, {1, 1000, 10000}, true},
                       {{BodyKind::Other, 1, 1}, {2, 1000, 10000}, false},
                       {tie, {500, 1000, 10000}, true},
                       {kNear, {500, 1000, 10000}, true},
                       {kFar, {200, 1000, 15000}, true}};
    ASSERT_EQ(fixture.Run(*profile), SweepFault::None);
    EXPECT_EQ(fixture.result.selected, kFar);
    // Block only the smaller angular error. The second ray passes x=250.
    fixture.scene.items[0] = Box(4, {67, 1000, 5000}, {25, 150, 5});
    fixture.scene.count = 1;
    ASSERT_EQ(fixture.Run(*profile), SweepFault::None);
    EXPECT_EQ(fixture.result.selected, kNear) << "field assist.selected";
    EXPECT_NE(fixture.result.selected, kFar);
    EXPECT_EQ(fixture.result.queries.accepted, 3u);
    EXPECT_EQ(fixture.result.queries.peak, 3u);
    EXPECT_EQ(fixture.result.correction, (AimAngles{128, 0}));
    const auto before = fixture.result;
    std::reverse(fixture.targets.begin(), fixture.targets.end());
    ASSERT_EQ(fixture.Run(*profile), SweepFault::None);
    EXPECT_EQ(fixture.result, before);
    fixture.targets = {{kNear, {500, 1000, 10000}, true}, {kFar, {250, 1000, 5000}, true}};
    ASSERT_EQ(fixture.Run(*profile), SweepFault::None);
    EXPECT_EQ(fixture.result.selected, kFar);
    fixture.scene.items[0] = Box(4, {0, 1000, 4000}, {500, 500, 5});
    ASSERT_EQ(fixture.Run(*profile), SweepFault::None);
    EXPECT_EQ(fixture.result.selected, BodyKey{}) << "field occluded.selected";
    EXPECT_EQ(fixture.result.correction, AimAngles{});
    fixture.scene.items[0] = Box(4, fixture.ray.origin_mm, {100, 100, 100});
    ASSERT_EQ(fixture.Run(*profile), SweepFault::None);
    EXPECT_EQ(fixture.result.selected, BodyKey{});
    fixture.scene = {};
    fixture.targets = {{kNear, {699, 1000, 10000}, true}};
    ASSERT_EQ(fixture.Run(*profile), SweepFault::None);
    EXPECT_EQ(fixture.result.selected, kNear);
    fixture.targets.front().point_mm.x = 701;
    ASSERT_EQ(fixture.Run(*profile), SweepFault::None);
    EXPECT_EQ(fixture.result.selected, BodyKey{});
    fixture.targets.front().point_mm = {400, 1400, 10000};
    ASSERT_EQ(fixture.Run(*profile), SweepFault::None);
    const auto correction = fixture.result.correction;
    EXPECT_GT(correction.pitch, 0);
    EXPECT_GT(correction.yaw, 0);
    EXPECT_LE(correction.pitch * correction.pitch + correction.yaw * correction.yaw, 128 * 128);
    fixture.targets.front().point_mm = {600, 1600, 10000};
    ASSERT_EQ(fixture.Run(*profile), SweepFault::None);
    EXPECT_EQ(fixture.result.selected, BodyKey{});
    fixture.targets.clear();
    for (std::uint64_t i = 1; i <= 8; ++i)
        fixture.targets.push_back({{BodyKind::Other, i, 1}, {500, 1000, 10000}, true});
    fixture.scene.count = 1;
    fixture.scene.items[0] = Box(4, {0, 1000, 4000}, {500, 500, 5});
    EXPECT_EQ(fixture.Run(*profile), SweepFault::CastBudget);
    EXPECT_EQ(fixture.result.selected, BodyKey{});
    EXPECT_EQ(fixture.result.queries, (WorkCounter{9, 8, 1, 8}));
    fixture.targets.resize(kViewOwnerBudget + 1);
    EXPECT_EQ(fixture.Run(*profile), SweepFault::CandidateOverflow);
    EXPECT_EQ(fixture.result.targets.rejected, kViewOwnerBudget + 1);
}

void CheckViews(const Course& course, const AimSample& sample) {
    BipedMemory memory;
    ASSERT_TRUE(ReadBiped(*course.profile, course.State(), memory));
    anim::Skeleton skeleton;
    anim::BodyRoleMap roles;
    for (const auto& role : course.rig.roles) {
        roles.roleJoint.push_back(static_cast<std::int32_t>(skeleton.joints.size()));
        auto& joint = skeleton.joints.emplace_back();
        joint.parentIndex = role.parent;
        const auto p = role.local.position;
        joint.bindPose.translation[0] = static_cast<float>(p.x) * 1e-6f;
        joint.bindPose.translation[1] = static_cast<float>(p.y) * 1e-6f;
        joint.bindPose.translation[2] = static_cast<float>(p.z) * 1e-6f;
    }
    const auto pose = anim::MakeBindPose(skeleton);
    BodyViewInput input{
        *course.profile, course.rig, roles, skeleton, pose, course.State(), memory, 1};
    input.aiming = true;
    input.server_allows_third = true;
    const auto original = course.State();
    const auto axis = AimDirectionQ15(sample.ray.angles);
    const auto& p = original.position_mm;
    const auto& offset = sample.state.sight_offset_mm;
    const Vec3i sight{p[0] + offset[0], p[1] + offset[1], p[2] + offset[2]};
    for (bool third : {false, true}) {
        input.third_person = third;
        WorkBudget budget;
        const auto frame = BuildBodyView(input, {}, budget);
        ASSERT_TRUE(frame);
        EXPECT_EQ(frame->third_person, third);
        EXPECT_EQ(frame->aiming_down_sights, !third);
        EXPECT_EQ(frame->eye_mm, sight) << "field view.eye_mm";
        EXPECT_NE(frame->camera_mm, sample.ray.origin_mm) << "field camera origin";
        EXPECT_EQ(frame->yaw, sample.ray.angles.yaw);
        EXPECT_EQ(frame->pitch, sample.ray.angles.pitch);
        Camera camera;
        frame->Apply(camera);
        EXPECT_NEAR(camera.Front.x * kQ15One, static_cast<double>(axis.x), 1.1);
        EXPECT_NEAR(camera.Front.y * kQ15One, static_cast<double>(axis.y), 1.1);
        EXPECT_NEAR(camera.Front.z * kQ15One, static_cast<double>(axis.z), 1.1);
        const auto ray = sight - frame->camera_mm;
        EXPECT_NEAR(static_cast<double>(Length(ray)), third ? 3000.0 : 0.0, 1.0);
        EXPECT_LE(Length(Cross(ray, axis)), 2 * kQ15One);
        EXPECT_EQ(course.State(), original);
    }
}

void CheckPrediction() {
    Course authority, prediction(true);
    Luminumbra::Net::BodyCommandSender sender;
    authority.policy = prediction.policy = kAllowed;
    authority.targets = {{kNear, {620, 1350, 10600}, true}, {kFar, {740, 1350, 10600}, true}};
    prediction.targets = authority.targets;
    std::reverse(prediction.targets.begin(), prediction.targets.end());
    for (int tick = 1; tick <= 7; ++tick) {
        SCOPED_TRACE(testing::Message() << "tick " << tick << " owner 17 event 0");
        PollInput poll;
        poll.held = kHeldAim;
        if (tick >= 6)
            poll.look_yaw = 256;
        if (tick == 7) {
            const auto panel = Box(4, {300, 1350, 4000}, {700, 500, 5});
            authority.world.push_back(panel);
            prediction.world.push_back(panel);
        }
        ASSERT_TRUE(sender.Push(prediction.Queue(poll)));
        Luminumbra::Net::BodyCommandEnvelope envelope;
        ASSERT_TRUE(DecodeBodyCommand(EncodeBodyCommand(sender.Build(0)), envelope));
        const auto& newest = envelope.commands.back();
        ASSERT_EQ(authority.registry.Find(kOwner)->ledger.Admit(newest).status,
                  AdmitStatus::Accepted);
        ASSERT_EQ(prediction.Run().status, StepStatus::Published);
        ASSERT_EQ(authority.Run().status, StepStatus::Published);
        const auto& a = authority.samples.back();
        const auto& b = prediction.samples.back();
        EXPECT_EQ(a, b);
        EXPECT_EQ(authority.State(), prediction.State());
        EXPECT_EQ(authority.publications, prediction.publications);
        if (tick == 6) {
            EXPECT_EQ(a.state.selected, kNear);
            EXPECT_GT(a.state.correction.yaw, 0);
            EXPECT_EQ(a.state.fraction, 65535);
            CheckViews(prediction, b);
        } else {
            EXPECT_EQ(a.state.selected, BodyKey{});
            EXPECT_EQ(a.state.correction, AimAngles{});
        }
        std::vector<std::uint8_t> bytes;
        BodyState restored;
        ASSERT_TRUE(EncodeState(authority.State(), bytes).ok());
        ASSERT_TRUE(DecodeState(bytes, restored).ok());
        prediction.registry.Find(kOwner)->ledger =
            IntentLedger(restored, prediction.profile->verbs);
        sender.OnConsumed(restored.tick);
    }
}

void CheckBodyCover() {
    Course course;
    auto& blocker = *course.registry.Find(kOther);
    auto standing = blocker.ledger.state();
    standing.position_mm = {300, 0, 4000};
    blocker.ledger = IntentLedger(standing, course.profile->verbs);
    course.policy = kAllowed;
    course.targets = {{kNear, {620, 1350, 10600}, true}};
    PollInput look;
    look.look_yaw = 1;
    const auto blocked = course.Tick(look);
    EXPECT_GT(blocked.assist.queries.accepted, 0u);
    EXPECT_EQ(blocked.state.selected, BodyKey{});
    course.targets = {{kOther, {300, 1350, 4000}, true}};
    EXPECT_EQ(course.Tick(look).state.selected, kOther);
}

TEST(BodyAimTrace, Policy) {
    CheckPermission();
    CheckRanking();
    CheckPrediction();
    CheckBodyCover();
}
} // namespace
