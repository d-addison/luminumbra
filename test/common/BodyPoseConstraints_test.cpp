// Ordered body pose layers, role retargeting, plant and reach constraints, and the legacy pose
// paths beside them.
//
// Expected values are computed in this file with plain double arithmetic (forward kinematics,
// quaternion products and the documented nlerp), never by calling the evaluator under test.

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <ios>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "luminumbra_common/animation/AnimationRuntime.h"
#include "luminumbra_common/animation/BodyConstraints.h"
#include "luminumbra_common/animation/BodyPose.h"
#include "luminumbra_common/animation/MorphMesh.h"
#include "luminumbra_common/animation/RigCompanion.h"
#include "luminumbra_common/animation/SkinnedMeshFormat.h"
#include "luminumbra_common/body/RigGeometry.h"

namespace {

using luminumbra::animation::ApplyBodyConstraints;
using luminumbra::animation::BlendPoses;
using luminumbra::animation::BodyChainGoal;
using luminumbra::animation::BodyChainResult;
using luminumbra::animation::BodyConstraintCounts;
using luminumbra::animation::BodyConstraintKind;
using luminumbra::animation::BodyContactLedger;
using luminumbra::animation::BodyGait;
using luminumbra::animation::BodyGaitConfig;
using luminumbra::animation::BodyGaitReport;
using luminumbra::animation::BodyGaitSample;
using luminumbra::animation::BodyLayerCounts;
using luminumbra::animation::BodyLayerKind;
using luminumbra::animation::BodyMask;
using luminumbra::animation::BodyPoseLayer;
using luminumbra::animation::BodyQuat;
using luminumbra::animation::BodyRetarget;
using luminumbra::animation::BodyRetargetSpec;
using luminumbra::animation::BodyRoleMap;
using luminumbra::animation::BodyStrideWarp;
using luminumbra::animation::BodyTwistRule;
using luminumbra::animation::BodyVec3;
using luminumbra::animation::BuildBodyGaitConfig;
using luminumbra::animation::JointPose;
using luminumbra::animation::MakeBindPose;
using luminumbra::animation::Pose;
using luminumbra::animation::PoseChecksum;
using luminumbra::animation::Skeleton;

constexpr double kPi = 3.14159265358979323846;

// ---------------------------------------------------------------------------------------------
// Independent double math.

struct D3 {
    double x = 0, y = 0, z = 0;
};
struct DQ {
    double x = 0, y = 0, z = 0, w = 1;
};

D3 Add(D3 a, D3 b) {
    return {a.x + b.x, a.y + b.y, a.z + b.z};
}
D3 Sub(D3 a, D3 b) {
    return {a.x - b.x, a.y - b.y, a.z - b.z};
}
D3 Scale(D3 a, double s) {
    return {a.x * s, a.y * s, a.z * s};
}
double DotD(D3 a, D3 b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}
double LenD(D3 a) {
    return std::sqrt(DotD(a, a));
}
DQ Mul(DQ a, DQ b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
DQ Conj(DQ q) {
    return {-q.x, -q.y, -q.z, q.w};
}
DQ Norm(DQ q) {
    const double n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return {q.x / n, q.y / n, q.z / n, q.w / n};
}
D3 Rot(DQ q, D3 v) {
    const DQ r = Mul(Mul(q, DQ{v.x, v.y, v.z, 0}), Conj(q));
    return {r.x, r.y, r.z};
}
DQ AxisAngle(D3 axis, double degrees) {
    const double n = LenD(axis);
    const double h = degrees * kPi / 360.0;
    return {
        axis.x / n * std::sin(h), axis.y / n * std::sin(h), axis.z / n * std::sin(h), std::cos(h)};
}
// The documented legacy nlerp: shortest arc, lerp, normalize.
DQ NlerpD(DQ a, DQ b, double u) {
    const double dot = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    const double s = dot < 0 ? -1.0 : 1.0;
    return Norm({a.x * (1 - u) + s * b.x * u,
                 a.y * (1 - u) + s * b.y * u,
                 a.z * (1 - u) + s * b.z * u,
                 a.w * (1 - u) + s * b.w * u});
}
DQ FromJoint(const JointPose& j) {
    return {j.rotation[0], j.rotation[1], j.rotation[2], j.rotation[3]};
}
// Rotation distance in degrees, sign independent.
double AngleBetween(DQ a, DQ b) {
    const double d = std::fabs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w);
    return 2.0 * std::acos(std::min(1.0, d)) * 180.0 / kPi;
}
void SetRotation(JointPose& joint, DQ q) {
    joint.rotation[0] = static_cast<float>(q.x);
    joint.rotation[1] = static_cast<float>(q.y);
    joint.rotation[2] = static_cast<float>(q.z);
    joint.rotation[3] = static_cast<float>(q.w);
}

struct DFrame {
    DQ rotation;
    D3 position;
};

// Forward kinematics with unit scales, as the fixtures use.
std::vector<DFrame> ModelFrames(const Skeleton& skeleton, const Pose& pose) {
    std::vector<DFrame> frames(skeleton.joints.size());
    for (size_t j = 0; j < skeleton.joints.size(); ++j) {
        const JointPose& local = pose.joints[j];
        const DQ r = FromJoint(local);
        const D3 t{local.translation[0], local.translation[1], local.translation[2]};
        const int32_t parent = skeleton.joints[j].parentIndex;
        if (parent < 0) {
            frames[j] = {r, t};
        } else {
            const DFrame& p = frames[static_cast<size_t>(parent)];
            frames[j] = {Mul(p.rotation, r), Add(p.position, Rot(p.rotation, t))};
        }
    }
    return frames;
}

// ---------------------------------------------------------------------------------------------
// Fixture rigs, authored as model-space frames and converted to parent-relative bind poses.

struct JointSpec {
    std::string name;
    int parent = -1;
    D3 position;
    DQ rotation; // model-space bind rotation
};

Skeleton MakeSkeleton(const std::vector<JointSpec>& specs) {
    Skeleton skeleton;
    skeleton.joints.resize(specs.size());
    for (size_t j = 0; j < specs.size(); ++j) {
        const JointSpec& s = specs[j];
        auto& joint = skeleton.joints[j];
        joint.nameHash = luminumbra::animation::HashJointName(s.name);
        joint.parentIndex = s.parent;
        DQ local = s.rotation;
        D3 offset = s.position;
        if (s.parent >= 0) {
            const JointSpec& p = specs[static_cast<size_t>(s.parent)];
            local = Mul(Conj(p.rotation), s.rotation);
            offset = Rot(Conj(p.rotation), Sub(s.position, p.position));
        }
        joint.bindPose.translation[0] = static_cast<float>(offset.x);
        joint.bindPose.translation[1] = static_cast<float>(offset.y);
        joint.bindPose.translation[2] = static_cast<float>(offset.z);
        SetRotation(joint.bindPose, local);
    }
    return skeleton;
}

enum Joint : uint8_t {
    kRoot,
    kPelvis,
    kSpine,
    kLUpperArm,
    kLForeArm,
    kLForeArmTwist, // unmapped helper
    kLHand,
    kLFinger, // unmapped cosmetic child of the hand
    kLThigh,
    kLShin,
    kLFoot,
    kRThigh,
    kRShin,
    kRFoot,
    kPouch, // unmapped cosmetic child of the pelvis
    kJointCount
};

const std::vector<std::string>& RoleIds() {
    static const std::vector<std::string> ids{"root",
                                              "pelvis",
                                              "spine",
                                              "upper_arm_l",
                                              "forearm_l",
                                              "hand_l",
                                              "thigh_l",
                                              "shin_l",
                                              "foot_l",
                                              "thigh_r",
                                              "shin_r",
                                              "foot_r"};
    return ids;
}
const std::vector<int32_t>& RoleJoints() {
    static const std::vector<int32_t> joints{kRoot,
                                             kPelvis,
                                             kSpine,
                                             kLUpperArm,
                                             kLForeArm,
                                             kLHand,
                                             kLThigh,
                                             kLShin,
                                             kLFoot,
                                             kRThigh,
                                             kRShin,
                                             kRFoot};
    return joints;
}

// Biped with limb proportions and an optional twist of every limb joint's bind frame about its
// own bone axis, so the joint frames differ while the bone directions match.
std::vector<JointSpec> BipedSpecs(double legScale, double armScale, double frameTwistDegrees) {
    const double hip = 0.05 + 0.9 * legScale;
    const D3 down{0, -1, 0};
    const DQ twist = AxisAngle(down, frameTwistDegrees);
    const double shoulder = hip + 0.05 + 0.5;
    return {
        {"root", -1, {0, 0, 0}, {}},
        {"pelvis", 0, {0, hip + 0.05, 0}, {}},
        {"spine", 1, {0, hip + 0.25, 0}, {}},
        {"upper_arm_l", 2, {0.2, shoulder, 0}, twist},
        {"forearm_l", 3, {0.2, shoulder - 0.3 * armScale, 0}, twist},
        {"forearm_twist_l", 4, {0.2, shoulder - 0.42 * armScale, 0}, twist},
        {"hand_l", 4, {0.2, shoulder - 0.55 * armScale, 0}, twist},
        {"finger_l", 6, {0.2, shoulder - 0.63 * armScale, 0.01}, twist},
        {"thigh_l", 1, {0.1, hip, 0}, twist},
        {"shin_l", 8, {0.1, hip - 0.45 * legScale, 0}, twist},
        {"foot_l", 9, {0.1, hip - 0.9 * legScale, 0}, twist},
        {"thigh_r", 1, {-0.1, hip, 0}, twist},
        {"shin_r", 11, {-0.1, hip - 0.45 * legScale, 0}, twist},
        {"foot_r", 12, {-0.1, hip - 0.9 * legScale, 0}, twist},
        {"pouch", 1, {0.15, hip + 0.02, 0.1}, {}},
    };
}

// A compiled-companion stand-in: roles, chains and gait authored directly as the rig compiler
// would publish them.
luminumbra::body::RigGeometry MakeGeometry() {
    luminumbra::body::RigGeometry geometry;
    const std::vector<int> parents{-1, 0, 1, 2, 3, 4, 1, 6, 7, 1, 9, 10};
    for (size_t r = 0; r < RoleIds().size(); ++r) {
        luminumbra::body::RigRole role;
        role.id = RoleIds()[r];
        role.parent = static_cast<int16_t>(parents[r]);
        geometry.roles.push_back(role);
    }
    luminumbra::body::RigRole eye;
    eye.id = "eye";
    eye.parent = 2;
    eye.isVirtual = true;
    geometry.roles.push_back(eye);
    return geometry;
}

luminumbra::body::RigVisualBinding MakeVisual() {
    luminumbra::body::RigVisualBinding visual;
    for (size_t r = 0; r < RoleJoints().size(); ++r) {
        luminumbra::body::RigBinding binding;
        binding.role = static_cast<uint16_t>(r);
        binding.joint = static_cast<uint32_t>(RoleJoints()[r]);
        visual.bindings.push_back(binding);
    }
    visual.masks.push_back({"torso", {1, 2}});
    visual.masks.push_back({"hand_l", {5}});
    return visual;
}

BodyRoleMap MakeRoleMap() {
    BodyRoleMap map;
    std::string error;
    if (!luminumbra::animation::BuildBodyRoleMap(
            MakeGeometry(), MakeVisual(), kJointCount, map, &error))
        ADD_FAILURE() << error;
    return map;
}

BodyMask MakeMask(const Skeleton& skeleton, const BodyRoleMap& roles, size_t index) {
    BodyMask mask;
    std::string error;
    if (!luminumbra::animation::BuildBodyMask(
            MakeVisual().masks[index], roles, skeleton, mask, &error))
        ADD_FAILURE() << error;
    return mask;
}

void ExpectJointBits(const JointPose& actual, const JointPose& expected, const char* what) {
    for (int c = 0; c < 3; ++c) {
        EXPECT_EQ(actual.translation[c], expected.translation[c]) << what;
        EXPECT_EQ(actual.scale[c], expected.scale[c]) << what;
    }
    for (int c = 0; c < 4; ++c)
        EXPECT_EQ(actual.rotation[c], expected.rotation[c]) << what;
}

void ExpectRotationNear(const JointPose& actual, DQ expected, double degrees, const char* what) {
    EXPECT_LT(AngleBetween(FromJoint(actual), expected), degrees) << what;
}

// ---------------------------------------------------------------------------------------------
// Legacy paths.

// Pinned with the legacy evaluator on this fixture; the double-math nlerp below checks the
// same blend independently.
constexpr uint64_t kLegacyBlendChecksum = 0x56057168861e5aafull;

Pose LegacyBlend() {
    Pose a;
    Pose b;
    a.joints.resize(2);
    b.joints.resize(2);
    SetRotation(a.joints[0], AxisAngle({0, 1, 0}, 20));
    SetRotation(b.joints[0], AxisAngle({0, 1, 0}, 100));
    // b is stored with a negative w, so the shortest-arc correction decides the result.
    const DQ far = AxisAngle({1, 0, 1}, 70);
    SetRotation(a.joints[1], AxisAngle({0, 0, 1}, -30));
    SetRotation(b.joints[1], DQ{-far.x, -far.y, -far.z, -far.w});
    a.joints[1].translation[0] = 1.0f;
    b.joints[1].translation[0] = 3.0f;
    return BlendPoses(a, b, 0.25f);
}

void ExpectLegacyBlendStable() {
    const Pose blended = LegacyBlend();
    const DQ far = AxisAngle({1, 0, 1}, 70);
    const DQ e0 = NlerpD(AxisAngle({0, 1, 0}, 20), AxisAngle({0, 1, 0}, 100), 0.25);
    const DQ e1 = NlerpD(AxisAngle({0, 0, 1}, -30), DQ{-far.x, -far.y, -far.z, -far.w}, 0.25);
    const DQ a0 = FromJoint(blended.joints[0]);
    const DQ a1 = FromJoint(blended.joints[1]);
    EXPECT_NEAR(a0.x, e0.x, 1e-6);
    EXPECT_NEAR(a0.y, e0.y, 1e-6);
    EXPECT_NEAR(a0.w, e0.w, 1e-6);
    EXPECT_NEAR(a1.x, e1.x, 1e-6) << "legacy nlerp shortest-arc component";
    EXPECT_NEAR(a1.z, e1.z, 1e-6);
    EXPECT_NEAR(a1.w, e1.w, 1e-6) << "legacy nlerp shortest-arc component";
    EXPECT_FLOAT_EQ(blended.joints[1].translation[0], 1.5f);
    EXPECT_EQ(PoseChecksum(blended), kLegacyBlendChecksum) << std::hex << PoseChecksum(blended);
}

void ExpectMorphStable() {
    using namespace luminumbra::animation;
    MorphMeshData data;
    data.vertices.resize(3);
    data.vertices[0].position = {1.0f, 2.0f, 3.0f};
    data.vertices[1].position = {-1.0f, 0.5f, 0.0f};
    data.vertices[2].position = {0.0f, -2.0f, 1.0f};
    for (auto& v : data.vertices)
        v.normal = {0.0f, 0.0f, 1.0f};
    data.indices = {0, 1, 2};
    MorphTarget target;
    target.vertices.resize(3);
    target.vertices[0].position = {2.0f, 0.0f, 0.0f};
    target.vertices[1].position = {0.0f, 4.0f, 0.0f};
    target.vertices[2].position = {0.0f, 0.0f, -2.0f};
    data.targets.push_back(target);
    data.default_weights = {0.0f};
    std::shared_ptr<const MorphMeshAsset> asset;
    std::string error;
    if (!CreateMorphMeshAsset(data, asset, &error)) {
        FAIL() << error;
    }
    std::vector<uint8_t> before;
    ASSERT_TRUE(EncodeMorphMeshAsset(*asset, before));
    const float weights[1] = {0.5f};
    MorphFrame frame;
    if (!EvaluateMorphMesh(asset, weights, kMorphIdentity, frame, &error)) {
        FAIL() << error;
    }
    ASSERT_EQ(frame.vertices.size(), 3u);
    const std::array<std::array<float, 3>, 3> expected{
        {{2.0f, 2.0f, 3.0f}, {-1.0f, 2.5f, 0.0f}, {0.0f, -2.0f, 0.0f}}};
    for (size_t v = 0; v < 3; ++v) {
        for (size_t c = 0; c < 3; ++c)
            EXPECT_EQ(frame.vertices[v].position[c], expected[v][c]) << "morph vertex " << v;
    }
    std::vector<uint8_t> after;
    ASSERT_TRUE(EncodeMorphMeshAsset(*asset, after));
    EXPECT_EQ(before, after);
}

// ---------------------------------------------------------------------------------------------

TEST(BodyPoseConstraints, Order) {
    const Skeleton skeleton = MakeSkeleton(BipedSpecs(1.0, 1.0, 0.0));
    const BodyRoleMap roles = MakeRoleMap();
    ASSERT_EQ(roles.roleJoint.size(), RoleIds().size() + 1);
    EXPECT_EQ(roles.roleJoint.back(), -1) << "virtual eye takes no joint";
    const BodyMask torso = MakeMask(skeleton, roles, 0);
    const BodyMask hand = MakeMask(skeleton, roles, 1);
    EXPECT_EQ(hand.weights[kLHand], 1.0f);
    EXPECT_EQ(hand.weights[kLFinger], 1.0f) << "unmapped child follows its role";
    EXPECT_EQ(hand.weights[kLFoot], 0.0f);
    EXPECT_EQ(hand.weights[kLForeArmTwist], 0.0f);
    EXPECT_EQ(torso.weights[kSpine], 1.0f);
    EXPECT_EQ(torso.weights[kPouch], 1.0f) << "unmapped child of the covered pelvis follows it";

    // Base: bind with the pelvis turned 5 degrees.
    Pose base = MakeBindPose(skeleton);
    SetRotation(base.joints[kPelvis], AxisAngle({0, 1, 0}, 5));

    // Torso override: spine yaw 30 degrees.
    Pose torsoPose = MakeBindPose(skeleton);
    SetRotation(torsoPose.joints[kSpine], AxisAngle({0, 1, 0}, 30));
    SetRotation(torsoPose.joints[kPelvis], AxisAngle({0, 1, 0}, 5));

    // Hand override at 0.6: a hand turn stored non-normalized with negative w, a finger curl
    // and a foot turn that the hand mask must not let through.
    Pose handPose = MakeBindPose(skeleton);
    const DQ handTarget = AxisAngle({0, 0, 1}, 60);
    handPose.joints[kLHand].rotation[0] = static_cast<float>(-2.0 * handTarget.x);
    handPose.joints[kLHand].rotation[1] = static_cast<float>(-2.0 * handTarget.y);
    handPose.joints[kLHand].rotation[2] = static_cast<float>(-2.0 * handTarget.z);
    handPose.joints[kLHand].rotation[3] = static_cast<float>(-2.0 * handTarget.w);
    SetRotation(handPose.joints[kLFinger], AxisAngle({1, 0, 0}, 40));
    SetRotation(handPose.joints[kLFoot], AxisAngle({1, 0, 0}, 45));
    handPose.joints[kLFoot].translation[1] += 0.2f;

    // Additive relative to bind: spine pitch 10 degrees at half weight.
    const Pose reference = MakeBindPose(skeleton);
    Pose additive = MakeBindPose(skeleton);
    SetRotation(additive.joints[kSpine], AxisAngle({1, 0, 0}, 10));
    additive.joints[kSpine].translation[2] += 0.04f;

    const std::vector<BodyPoseLayer> layers{
        {BodyLayerKind::Override, &torsoPose, nullptr, &torso, 1.0f},
        {BodyLayerKind::Override, &handPose, nullptr, &hand, 0.6f},
        {BodyLayerKind::Additive, &additive, &reference, nullptr, 0.5f},
    };
    Pose out;
    BodyLayerCounts counts;
    std::string error;
    ASSERT_TRUE(luminumbra::animation::EvaluateBodyLayers(base, layers, out, &counts, &error))
        << error;
    EXPECT_EQ(counts.accepted, 3u);
    EXPECT_EQ(counts.rejected, 0u);
    EXPECT_EQ(counts.peak, 3u);

    // Spine: override replaces, then the additive applies on top (order matters).
    ExpectRotationNear(out.joints[kSpine],
                       Mul(AxisAngle({0, 1, 0}, 30), AxisAngle({1, 0, 0}, 5)),
                       1e-3,
                       "override then additive on the spine");
    EXPECT_NEAR(out.joints[kSpine].translation[2], 0.02, 1e-6);
    // Hand: the documented nlerp toward the normalized target.
    ExpectRotationNear(
        out.joints[kLHand],
        NlerpD(DQ{}, DQ{-handTarget.x, -handTarget.y, -handTarget.z, -handTarget.w}, 0.6),
        1e-3,
        "normalized override blended with nlerp");
    const DQ handActual = FromJoint(out.joints[kLHand]);
    EXPECT_NEAR(handActual.x * handActual.x + handActual.y * handActual.y +
                    handActual.z * handActual.z + handActual.w * handActual.w,
                1.0,
                1e-6);
    ExpectRotationNear(out.joints[kLFinger],
                       NlerpD(DQ{}, AxisAngle({1, 0, 0}, 40), 0.6),
                       1e-3,
                       "cosmetic finger follows the hand mask");
    // Unmasked joints: bit for bit the incoming value, including the foot under the hand mask.
    ExpectJointBits(out.joints[kLFoot], base.joints[kLFoot], "foot under the hand mask");
    ExpectJointBits(out.joints[kPouch], base.joints[kPouch], "pouch");
    ExpectJointBits(out.joints[kRThigh], base.joints[kRThigh], "right thigh");
    ExpectJointBits(out.joints[kLForeArmTwist], base.joints[kLForeArmTwist], "twist helper");
    // Pelvis: torso override with the same value as base, no additive delta.
    ExpectRotationNear(out.joints[kPelvis], AxisAngle({0, 1, 0}, 5), 1e-3, "pelvis");

    // A single unmasked override agrees bit for bit with the legacy blend.
    Pose single;
    const std::vector<BodyPoseLayer> one{
        {BodyLayerKind::Override, &torsoPose, nullptr, nullptr, 0.35f}};
    ASSERT_TRUE(luminumbra::animation::EvaluateBodyLayers(base, one, single, nullptr, &error));
    EXPECT_EQ(PoseChecksum(single), PoseChecksum(BlendPoses(base, torsoPose, 0.35f)));

    ExpectLegacyBlendStable();
    ExpectMorphStable();
}

TEST(BodyPoseConstraints, LayerRefusals) {
    const Skeleton skeleton = MakeSkeleton(BipedSpecs(1.0, 1.0, 0.0));
    const Pose base = MakeBindPose(skeleton);
    Pose other = base;
    Pose sentinel = base;
    SetRotation(sentinel.joints[kSpine], AxisAngle({0, 0, 1}, 12));
    const uint64_t sentinelSum = PoseChecksum(sentinel);
    BodyLayerCounts counts;
    std::string error;

    const BodyPoseLayer override{BodyLayerKind::Override, &other, nullptr, nullptr, 1.0f};
    const BodyPoseLayer additive{BodyLayerKind::Additive, &other, &base, nullptr, 1.0f};
    const std::vector<BodyPoseLayer> five(5, override);
    EXPECT_FALSE(luminumbra::animation::EvaluateBodyLayers(base, five, sentinel, &counts, &error));
    EXPECT_EQ(counts.rejected, 5u);
    EXPECT_EQ(counts.peak, 5u);
    const std::vector<BodyPoseLayer> four(4, override);
    EXPECT_TRUE(luminumbra::animation::EvaluateBodyLayers(base, four, other, &counts, &error));
    EXPECT_EQ(counts.accepted, 4u);

    const std::vector<BodyPoseLayer> wrongOrder{additive, override};
    EXPECT_FALSE(
        luminumbra::animation::EvaluateBodyLayers(base, wrongOrder, sentinel, &counts, &error));
    EXPECT_NE(error.find("after an additive"), std::string::npos) << error;

    BodyPoseLayer noReference = additive;
    noReference.reference = nullptr;
    const std::vector<BodyPoseLayer> missing{noReference};
    EXPECT_FALSE(
        luminumbra::animation::EvaluateBodyLayers(base, missing, sentinel, &counts, &error));

    BodyPoseLayer nanWeight = override;
    nanWeight.weight = std::nanf("");
    const std::vector<BodyPoseLayer> nan{nanWeight};
    EXPECT_FALSE(luminumbra::animation::EvaluateBodyLayers(base, nan, sentinel, &counts, &error));

    BodyMask shortMask;
    shortMask.weights.assign(3, 1.0f);
    BodyPoseLayer badMask = override;
    badMask.mask = &shortMask;
    const std::vector<BodyPoseLayer> masked{badMask};
    EXPECT_FALSE(
        luminumbra::animation::EvaluateBodyLayers(base, masked, sentinel, &counts, &error));

    Pose shortPose;
    shortPose.joints.resize(2);
    BodyPoseLayer badPose = override;
    badPose.pose = &shortPose;
    const std::vector<BodyPoseLayer> mismatched{badPose};
    EXPECT_FALSE(
        luminumbra::animation::EvaluateBodyLayers(base, mismatched, sentinel, &counts, &error));

    EXPECT_EQ(PoseChecksum(sentinel), sentinelSum) << "a refused evaluation keeps the output";

    // Role map refusals.
    luminumbra::body::RigVisualBinding twice = MakeVisual();
    twice.bindings[3].joint = twice.bindings[2].joint;
    BodyRoleMap map;
    EXPECT_FALSE(
        luminumbra::animation::BuildBodyRoleMap(MakeGeometry(), twice, kJointCount, map, &error));
    luminumbra::body::RigVisualBinding outside = MakeVisual();
    outside.bindings[0].joint = kJointCount;
    EXPECT_FALSE(
        luminumbra::animation::BuildBodyRoleMap(MakeGeometry(), outside, kJointCount, map, &error));
}

TEST(BodyPoseConstraints, Retarget) {
    const Skeleton source = MakeSkeleton(BipedSpecs(1.0, 1.0, 0.0));
    // Longer legs, shorter arms and limb joint frames turned 90 degrees about their bones.
    const Skeleton target = MakeSkeleton(BipedSpecs(1.25, 0.8, 90.0));
    const BodyRoleMap roles = MakeRoleMap();

    BodyRetargetSpec spec;
    spec.source = &source;
    spec.sourceRoles = &roles;
    spec.target = &target;
    spec.targetRoles = &roles;
    spec.motionRole = "root";
    spec.travelScale = 1.25f;
    BodyRetarget plain;
    std::string error;
    ASSERT_TRUE(luminumbra::animation::CompileBodyRetarget(spec, plain, &error)) << error;

    // Source clip frame: root travel, pelvis yaw, a bent knee, a raised arm and an 80 degree
    // forearm twist about the bone.
    Pose sourcePose = MakeBindPose(source);
    sourcePose.joints[kRoot].translation[0] = 0.3f;
    sourcePose.joints[kRoot].translation[2] = 0.5f;
    SetRotation(sourcePose.joints[kPelvis], AxisAngle({0, 1, 0}, 15));
    SetRotation(sourcePose.joints[kLThigh], AxisAngle({1, 0, 0}, -35));
    SetRotation(sourcePose.joints[kLShin], AxisAngle({1, 0, 0}, 60));
    SetRotation(sourcePose.joints[kLUpperArm], AxisAngle({0, 0, 1}, 50));
    SetRotation(sourcePose.joints[kLForeArm], AxisAngle({0, -1, 0}, 80));
    SetRotation(sourcePose.joints[kLHand], AxisAngle({1, 0, 0}, 20));

    Pose retargeted;
    ASSERT_TRUE(luminumbra::animation::RetargetBodyPose(plain, sourcePose, retargeted, &error))
        << error;

    const std::vector<DFrame> s = ModelFrames(source, sourcePose);
    const std::vector<DFrame> t = ModelFrames(target, retargeted);
    const Pose targetBind = MakeBindPose(target);
    const std::vector<DFrame> tb = ModelFrames(target, targetBind);

    // Same bone directions in model space, target bone lengths kept.
    const std::vector<std::array<int, 2>> bones{{kPelvis, kSpine},
                                                {kLUpperArm, kLForeArm},
                                                {kLForeArm, kLHand},
                                                {kLThigh, kLShin},
                                                {kLShin, kLFoot},
                                                {kRThigh, kRShin}};
    for (const auto& bone : bones) {
        const D3 sd = Sub(s[bone[1]].position, s[bone[0]].position);
        const D3 td = Sub(t[bone[1]].position, t[bone[0]].position);
        const D3 bd = Sub(tb[bone[1]].position, tb[bone[0]].position);
        EXPECT_NEAR(DotD(sd, td) / (LenD(sd) * LenD(td)), 1.0, 1e-6) << "bone " << bone[0];
        EXPECT_NEAR(LenD(td), LenD(bd), 1e-5) << "bone length " << bone[0];
    }
    // Model rotation deltas from bind match: target frame = source delta * target bind frame.
    const std::vector<DFrame> sb = ModelFrames(source, MakeBindPose(source));
    for (const int j : {kPelvis, kLThigh, kLShin, kLFoot, kLForeArm, kLHand}) {
        const DQ sourceDelta = Mul(s[j].rotation, Conj(sb[j].rotation));
        const DQ targetDelta = Mul(t[j].rotation, Conj(tb[j].rotation));
        EXPECT_LT(AngleBetween(sourceDelta, targetDelta), 1e-3) << "model delta of joint " << j;
    }
    // Root travel scaled by the length ratio.
    EXPECT_NEAR(retargeted.joints[kRoot].translation[0], 0.375, 1e-6);
    EXPECT_NEAR(retargeted.joints[kRoot].translation[2], 0.625, 1e-6);
    // Unmapped joints keep their bind pose bit for bit.
    ExpectJointBits(retargeted.joints[kLFinger], targetBind.joints[kLFinger], "finger");
    ExpectJointBits(retargeted.joints[kPouch], targetBind.joints[kPouch], "pouch");
    ExpectJointBits(retargeted.joints[kLForeArmTwist], targetBind.joints[kLForeArmTwist], "helper");

    // Twist distribution: forearm keeps 40 percent, the helper adds 60 percent on top.
    const DQ bindTwist = FromJoint(targetBind.joints[kLForeArm]);
    const D3 bone = Rot(Conj(tb[kLForeArm].rotation), D3{0, -1, 0});
    BodyTwistRule rule;
    rule.role = "forearm_l";
    rule.axis = {
        static_cast<float>(bone.x), static_cast<float>(bone.y), static_cast<float>(bone.z)};
    rule.shares = {{kLForeArm, 2.0f}, {kLForeArmTwist, 3.0f}};
    spec.twist = {rule};
    BodyRetarget twisted;
    ASSERT_TRUE(luminumbra::animation::CompileBodyRetarget(spec, twisted, &error)) << error;
    Pose distributed;
    ASSERT_TRUE(luminumbra::animation::RetargetBodyPose(twisted, sourcePose, distributed, &error));
    const DQ forearmDelta = Mul(Conj(bindTwist), FromJoint(distributed.joints[kLForeArm]));
    const double forearmTwist =
        2.0 *
        std::atan2(DotD({forearmDelta.x, forearmDelta.y, forearmDelta.z}, bone), forearmDelta.w) *
        180.0 / kPi;
    EXPECT_NEAR(forearmTwist, 32.0, 0.05) << "forearm keeps 2/5 of the twist";
    const DQ helperDelta = Mul(Conj(FromJoint(targetBind.joints[kLForeArmTwist])),
                               FromJoint(distributed.joints[kLForeArmTwist]));
    EXPECT_NEAR(AngleBetween(helperDelta, DQ{}), 48.0, 0.05) << "helper adds 3/5 of the twist";
    const std::vector<DFrame> d = ModelFrames(target, distributed);
    EXPECT_LT(AngleBetween(d[kLHand].rotation, t[kLHand].rotation), 1e-3)
        << "the hand keeps the full twist";
    EXPECT_NEAR(LenD(Sub(d[kLHand].position, t[kLHand].position)), 0.0, 1e-5);

    // Refusals.
    BodyRetargetSpec bad = spec;
    bad.twist[0].shares = {{kLHand, 1.0f}};
    EXPECT_FALSE(luminumbra::animation::CompileBodyRetarget(bad, twisted, &error))
        << "a mapped joint cannot receive another role's twist";
    bad = spec;
    bad.twist[0].shares = {{kPouch, 1.0f}};
    EXPECT_FALSE(luminumbra::animation::CompileBodyRetarget(bad, twisted, &error));
    bad = spec;
    bad.travelScale = 0.0f;
    EXPECT_FALSE(luminumbra::animation::CompileBodyRetarget(bad, twisted, &error));
    bad = spec;
    bad.motionRole = "tail";
    EXPECT_FALSE(luminumbra::animation::CompileBodyRetarget(bad, twisted, &error));
    Pose wrong;
    wrong.joints.resize(3);
    EXPECT_FALSE(luminumbra::animation::RetargetBodyPose(plain, wrong, distributed, &error));
}

// ---------------------------------------------------------------------------------------------
// Plant and reach.

D3 ToD3(const BodyVec3& v) {
    return {v[0], v[1], v[2]};
}
BodyVec3 ToF3(D3 v) {
    return {static_cast<float>(v.x), static_cast<float>(v.y), static_cast<float>(v.z)};
}
BodyQuat ToFQ(DQ q) {
    return {static_cast<float>(q.x),
            static_cast<float>(q.y),
            static_cast<float>(q.z),
            static_cast<float>(q.w)};
}
D3 Cross(D3 a, D3 b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

luminumbra::body::RigGeometry MakeGaitGeometry() {
    luminumbra::body::RigGeometry geometry = MakeGeometry();
    const auto chain = [](const char* id, std::vector<uint16_t> chainRoles) {
        luminumbra::body::RigChain c;
        c.id = id;
        c.roles = std::move(chainRoles);
        c.effector = c.roles.back();
        c.pole = {0, 0, luminumbra::body::kRigUnit};        // knees and elbows bend forward
        c.planeNormal = {0, luminumbra::body::kRigUnit, 0}; // ground plane y = 0
        return c;
    };
    geometry.chains.push_back(chain("arm_l", {3, 4, 5}));
    geometry.chains.push_back(chain("leg_l", {6, 7, 8}));
    geometry.chains.push_back(chain("leg_r", {9, 10, 11}));
    geometry.chains[1].support = true;
    geometry.chains[2].support = true;
    luminumbra::body::RigGaitGroup walk;
    walk.id = "walk";
    walk.stride = 700'000; // 0.7 m per cycle
    walk.supports.push_back({1, 0, 600'000});
    walk.supports.push_back({2, 500'000, 600'000});
    geometry.gait.push_back(walk);
    return geometry;
}

// A synthetic walk clip authored with a 0.6 m stride: thigh swing, knee bend, arm swing and a
// pelvis bob. The gait overrides the legs; the rest is the layered base.
Pose WalkClipPose(const Skeleton& skeleton, int64_t phase) {
    Pose pose = MakeBindPose(skeleton);
    const double u = 2.0 * kPi * static_cast<double>(phase % 1'000'000) / 1'000'000.0;
    SetRotation(pose.joints[kLThigh], AxisAngle({1, 0, 0}, -20.0 * std::sin(u)));
    SetRotation(pose.joints[kRThigh], AxisAngle({1, 0, 0}, 20.0 * std::sin(u)));
    SetRotation(pose.joints[kLShin], AxisAngle({1, 0, 0}, 15.0 * (1.0 - std::cos(u))));
    SetRotation(pose.joints[kRShin], AxisAngle({1, 0, 0}, 15.0 * (1.0 + std::cos(u))));
    SetRotation(pose.joints[kLUpperArm], AxisAngle({1, 0, 0}, 15.0 * std::sin(u)));
    pose.joints[kPelvis].translation[1] -= static_cast<float>(0.005 * (1.0 - std::cos(2.0 * u)));
    return pose;
}

struct DPlace {
    DQ rotation;
    D3 position;
};
D3 Apply(const DPlace& p, D3 v) {
    return Add(p.position, Rot(p.rotation, v));
}
D3 Unapply(const DPlace& p, D3 v) {
    return Rot(Conj(p.rotation), Sub(v, p.position));
}

struct StrideRun {
    int64_t finalPhase = 0;
    double expectedPhase = 0.0; // support-relative travel across the plane over the stride
    uint64_t finalChecksum = 0;
    size_t samples = 0;
};

// Walks two strides at four pose samples per 30 Hz tick on a moving, turning, tilted support.
// Every landmark is measured here with double forward kinematics: stance soles in support-local
// space, knee bend side and contact uniqueness.
StrideRun RunTwoStrides(const Skeleton& skeleton,
                        const BodyGaitConfig& config,
                        bool withClip,
                        const char* what) {
    StrideRun run;
    constexpr double kDt = 1.0 / 120.0;
    constexpr double kSpeed = 0.7; // forward metres per second on the support: about one stride
    const auto support = [&](double t) {
        const DQ tilt = AxisAngle({0, 0, 1}, 6.0);
        const DQ yaw = AxisAngle({0, 1, 0}, 25.0 * t);
        return DPlace{Mul(yaw, tilt), {2.0 + 0.4 * t, 0.5 + 0.05 * t, -1.0 + 0.2 * t}};
    };
    // The body weaves and turns on the support, so a plant that is not frozen slides.
    const auto bodyLocalAt = [&](double t) {
        return DPlace{AxisAngle({0, 1, 0}, 8.0 * std::sin(kPi * t)),
                      {0.03 * std::sin(kPi * t), 0.0, kSpeed * t}};
    };
    const auto sampleAt = [&](double t) {
        const DPlace s = support(t);
        const DPlace bodyLocal = bodyLocalAt(t);
        const DPlace body{Mul(s.rotation, bodyLocal.rotation), Apply(s, bodyLocal.position)};
        BodyGaitSample sample;
        sample.support = {ToF3(s.position), ToFQ(s.rotation)};
        sample.body = {ToF3(body.position), ToFQ(body.rotation)};
        return std::make_pair(sample, body);
    };

    BodyGait gait;
    std::string error;
    if (!gait.Reset(config, sampleAt(0.0).first, &error)) {
        ADD_FAILURE() << what << ": " << error;
        return run;
    }
    const size_t feet = config.feet.size();
    std::vector<std::vector<int64_t>> contacts(feet);
    std::vector<size_t> stances(feet, 0);
    std::vector<uint8_t> wasPlanted(feet, 0);
    std::vector<D3> anchor(feet);
    double worstDrift = 0.0;
    double worstGround = 0.0;
    double worstResidual = 0.0;
    double leastKneeSide = 1.0;
    double mostKneeSide = -1.0;
    Pose pose;
    BodyGaitReport report;
    for (int i = 0; i <= 240; ++i) {
        const double t = kDt * i;
        const auto [sample, body] = sampleAt(t);
        pose = withClip ? WalkClipPose(skeleton, gait.Phase()) : MakeBindPose(skeleton);
        if (!gait.Evaluate(skeleton, sample, pose, report, &error)) {
            ADD_FAILURE() << what << " sample " << i << ": " << error;
            return run;
        }
        ++run.samples;
        if (i > 0) {
            const D3 step = Sub(bodyLocalAt(t).position, bodyLocalAt(t - kDt).position);
            run.expectedPhase += std::sqrt(step.x * step.x + step.z * step.z) / 0.7 * 1'000'000.0;
        }
        for (const auto& contact : report.contacts)
            contacts[contact.foot].push_back(contact.cycle);
        const std::vector<DFrame> frames = ModelFrames(skeleton, pose);
        const DPlace bodyPlace = body;
        const DPlace supportPlace = support(t);
        for (size_t f = 0; f < feet; ++f) {
            const auto& joints = config.feet[f].joints;
            const D3 hip = frames[static_cast<size_t>(joints[0])].position;
            const D3 knee = frames[static_cast<size_t>(joints[1])].position;
            const D3 ankle = frames[static_cast<size_t>(joints[2])].position;
            const D3 line = Scale(Sub(ankle, hip), 1.0 / LenD(Sub(ankle, hip)));
            const D3 bend = Sub(Sub(knee, hip), Scale(line, DotD(Sub(knee, hip), line)));
            const double side = DotD(bend, ToD3(config.feet[f].pole));
            leastKneeSide = std::min(leastKneeSide, side);
            mostKneeSide = std::max(mostKneeSide, side);
            worstResidual = std::max(worstResidual, static_cast<double>(report.chains[f].residual));

            const D3 ankleLocal = Unapply(supportPlace, Apply(bodyPlace, ankle));
            const D3 sole = Sub(ankleLocal, {0, config.feet[f].effectorHeight, 0});
            const bool planted = report.planted[f] != 0;
            if (planted && wasPlanted[f] == 0) {
                ++stances[f];
                anchor[f] = sole;
            }
            if (planted) {
                worstDrift = std::max(worstDrift, LenD(Sub(sole, anchor[f])));
                worstGround = std::max(worstGround, std::fabs(sole.y));
            }
            wasPlanted[f] = report.planted[f];
        }
    }
    EXPECT_LE(worstDrift, 0.02) << what << ": a planted sole slid in support-local space";
    EXPECT_LE(worstGround, 0.02) << what << ": a planted sole left the support plane";
    EXPECT_LE(worstResidual, 0.02) << what << ": a support chain missed its goal";
    EXPECT_GT(leastKneeSide, -0.001) << what << ": a knee bent away from its pole";
    EXPECT_GT(mostKneeSide, 0.02) << what << ": the knees never bent toward their poles";
    for (size_t f = 0; f < feet; ++f) {
        EXPECT_EQ(contacts[f].size(), stances[f])
            << what << ": foot " << f << " contacts per stance";
        for (size_t c = 1; c < contacts[f].size(); ++c)
            EXPECT_EQ(contacts[f][c], contacts[f][c - 1] + 1)
                << what << ": foot " << f << " contact cycles";
        EXPECT_GE(stances[f], 2u) << what << ": foot " << f << " stances over two strides";
    }
    run.finalPhase = report.phase;
    run.finalChecksum = PoseChecksum(pose);
    return run;
}

void ExpectReach() {
    const Skeleton skeleton = MakeSkeleton(BipedSpecs(1.0, 1.0, 0.0));
    const Pose bind = MakeBindPose(skeleton);
    std::string error;

    // Analytic two-link: a reachable goal ahead of and below the hip.
    BodyChainGoal leg;
    leg.kind = BodyConstraintKind::Support;
    leg.joints = {kLThigh, kLShin, kLFoot};
    leg.goal = {0.1f, 0.3f, 0.25f};
    leg.pole = {0.0f, 0.0f, 1.0f};
    Pose pose = bind;
    std::vector<BodyChainResult> results;
    ASSERT_TRUE(ApplyBodyConstraints(skeleton, std::span(&leg, 1), pose, &results, nullptr, &error))
        << error;
    std::vector<DFrame> frames = ModelFrames(skeleton, pose);
    const D3 hip = frames[kLThigh].position;
    const D3 knee = frames[kLShin].position;
    const D3 ankle = frames[kLFoot].position;
    EXPECT_LT(LenD(Sub(ankle, ToD3(leg.goal))), 0.001) << "two-link reach";
    EXPECT_FALSE(results[0].clamped);
    EXPECT_NEAR(LenD(Sub(knee, hip)), 0.45, 1e-5) << "thigh length";
    EXPECT_NEAR(LenD(Sub(ankle, knee)), 0.45, 1e-5) << "shin length";
    const D3 line = Scale(Sub(ankle, hip), 1.0 / LenD(Sub(ankle, hip)));
    const D3 bend = Sub(Sub(knee, hip), Scale(line, DotD(Sub(knee, hip), line)));
    EXPECT_GT(bend.z, 0.05) << "the knee bends toward the pole";
    EXPECT_NEAR(bend.x, 0.0, 1e-5) << "the knee stays in the pole plane";
    EXPECT_LT(AngleBetween(frames[kLFoot].rotation, DQ{}), 0.01)
        << "the foot keeps its model rotation";

    // Out of reach: an explicit clamp, straight toward the goal.
    leg.goal = {0.1f, -1.5f, 0.0f};
    pose = bind;
    ASSERT_TRUE(ApplyBodyConstraints(skeleton, std::span(&leg, 1), pose, &results, nullptr, &error))
        << error;
    frames = ModelFrames(skeleton, pose);
    EXPECT_TRUE(results[0].clamped) << "an unreachable two-link goal clamps";
    const D3 straight =
        Add(hip, Scale(Sub(ToD3(leg.goal), hip), 0.9 / LenD(Sub(ToD3(leg.goal), hip))));
    EXPECT_LT(LenD(Sub(frames[kLFoot].position, straight)), 1e-4)
        << "clamped straight toward the goal";

    // A longer chain: shoulder, elbow, wrist, fingertip in at most four passes.
    BodyChainGoal arm;
    arm.joints = {kLUpperArm, kLForeArm, kLHand, kLFinger};
    const D3 shoulder = ModelFrames(skeleton, bind)[kLUpperArm].position;
    arm.goal = ToF3(Add(shoulder, {0.05, -0.3, 0.3}));
    arm.pole = {0.0f, 0.0f, 1.0f};
    arm.passes = 4;
    pose = bind;
    ASSERT_TRUE(ApplyBodyConstraints(skeleton, std::span(&arm, 1), pose, &results, nullptr, &error))
        << error;
    frames = ModelFrames(skeleton, pose);
    EXPECT_LE(LenD(Sub(frames[kLFinger].position, ToD3(arm.goal))), 0.02) << "long-chain reach";
    EXPECT_FALSE(results[0].clamped);
    EXPECT_LE(results[0].passes, 4u);
    EXPECT_NEAR(LenD(Sub(frames[kLForeArm].position, frames[kLUpperArm].position)), 0.3, 1e-5)
        << "upper arm length";

    arm.goal = ToF3(Add(shoulder, {0.0, -2.0, 0.0}));
    pose = bind;
    ASSERT_TRUE(ApplyBodyConstraints(skeleton, std::span(&arm, 1), pose, &results, nullptr, &error))
        << error;
    frames = ModelFrames(skeleton, pose);
    EXPECT_TRUE(results[0].clamped) << "an unreachable long-chain goal clamps";
    const D3 toward = Sub(frames[kLHand].position, frames[kLUpperArm].position);
    EXPECT_LT(LenD(Cross(Scale(toward, 1.0 / LenD(toward)), {0, -1, 0})), 1e-3)
        << "clamped chain points at the goal";
}

void ExpectLimitsAndOrder() {
    EXPECT_EQ(luminumbra::animation::kMaxBodyPoseLayers, 4u);
    EXPECT_EQ(luminumbra::animation::kMaxBodyIkChains, 8u);
    EXPECT_EQ(luminumbra::animation::kMaxBodyIkPasses, 4u);
    const Skeleton skeleton = MakeSkeleton(BipedSpecs(1.0, 1.0, 0.0));
    const Pose bind = MakeBindPose(skeleton);
    const D3 shoulder = ModelFrames(skeleton, bind)[kLUpperArm].position;
    std::string error;

    // Two overlapping grips: the solve order is pinned (kind, then effector joint), so storage
    // order never changes the result and the pair equals the forearm goal solved first.
    BodyChainGoal hand;
    hand.joints = {kLUpperArm, kLForeArm, kLHand};
    hand.goal = ToF3(Add(shoulder, {0.0, -0.2, 0.35}));
    hand.pole = {0.0f, -1.0f, 0.0f};
    BodyChainGoal elbow;
    elbow.joints = {kSpine, kLUpperArm, kLForeArm};
    elbow.goal = ToF3(Add(shoulder, {0.1, -0.1, 0.2}));
    elbow.pole = {1.0f, 0.0f, 0.0f};
    Pose forward = bind;
    Pose backward = bind;
    Pose manual = bind;
    const std::vector<BodyChainGoal> ab{hand, elbow};
    const std::vector<BodyChainGoal> ba{elbow, hand};
    ASSERT_TRUE(ApplyBodyConstraints(skeleton, ab, forward, nullptr, nullptr, &error)) << error;
    ASSERT_TRUE(ApplyBodyConstraints(skeleton, ba, backward, nullptr, nullptr, &error)) << error;
    ASSERT_TRUE(
        ApplyBodyConstraints(skeleton, std::span(&elbow, 1), manual, nullptr, nullptr, &error))
        << error;
    ASSERT_TRUE(
        ApplyBodyConstraints(skeleton, std::span(&hand, 1), manual, nullptr, nullptr, &error))
        << error;
    EXPECT_EQ(PoseChecksum(forward), PoseChecksum(backward)) << "storage order changed the solve";
    EXPECT_EQ(PoseChecksum(forward), PoseChecksum(manual))
        << "solve order is not kind then effector";

    // Budgets and malformed goals are refused, the pose untouched.
    BodyConstraintCounts counts;
    Pose sentinel = bind;
    const uint64_t before = PoseChecksum(sentinel);
    std::vector<BodyChainGoal> nine;
    const std::vector<std::vector<int32_t>> chains{{kRoot, kPelvis, kSpine},
                                                   {kPelvis, kSpine, kLUpperArm},
                                                   {kSpine, kLUpperArm, kLForeArm},
                                                   {kLUpperArm, kLForeArm, kLHand},
                                                   {kLForeArm, kLHand, kLFinger},
                                                   {kPelvis, kLThigh, kLShin},
                                                   {kLThigh, kLShin, kLFoot},
                                                   {kPelvis, kRThigh, kRShin},
                                                   {kRThigh, kRShin, kRFoot}};
    for (const auto& joints : chains) {
        BodyChainGoal g;
        g.joints = joints;
        g.pole = {0.0f, 0.0f, 1.0f};
        nine.push_back(g);
    }
    EXPECT_FALSE(ApplyBodyConstraints(skeleton, nine, sentinel, nullptr, &counts, &error))
        << "nine chains";
    EXPECT_EQ(counts.rejected, 9u);
    EXPECT_EQ(counts.peak, 9u);
    nine.pop_back();
    EXPECT_TRUE(ApplyBodyConstraints(skeleton, nine, sentinel, nullptr, &counts, &error)) << error;
    EXPECT_EQ(counts.accepted, 8u);
    sentinel = bind;
    BodyChainGoal longArm = hand;
    longArm.joints = {kLUpperArm, kLForeArm, kLHand, kLFinger};
    longArm.passes = 5;
    EXPECT_FALSE(
        ApplyBodyConstraints(skeleton, std::span(&longArm, 1), sentinel, nullptr, nullptr, &error))
        << "five passes";
    BodyChainGoal crossed = hand;
    crossed.joints = {kLThigh, kLForeArm, kLHand};
    EXPECT_FALSE(
        ApplyBodyConstraints(skeleton, std::span(&crossed, 1), sentinel, nullptr, nullptr, &error))
        << "not an ancestor chain";
    BodyChainGoal flat = hand;
    flat.pole = {0.0f, 0.0f, 0.0f};
    EXPECT_FALSE(
        ApplyBodyConstraints(skeleton, std::span(&flat, 1), sentinel, nullptr, nullptr, &error))
        << "degenerate pole";
    const std::vector<BodyChainGoal> twice{hand, hand};
    EXPECT_FALSE(ApplyBodyConstraints(skeleton, twice, sentinel, nullptr, nullptr, &error))
        << "one effector twice";
    EXPECT_EQ(PoseChecksum(sentinel), before) << "a refused solve changed the pose";

    // One contact per foot and cycle.
    BodyContactLedger ledger;
    ledger.Reset(2);
    EXPECT_TRUE(ledger.Admit(0, 3));
    EXPECT_FALSE(ledger.Admit(0, 3)) << "a duplicated contact was admitted";
    EXPECT_FALSE(ledger.Admit(0, 2)) << "an older cycle was admitted";
    EXPECT_TRUE(ledger.Admit(1, 3));
    EXPECT_TRUE(ledger.Admit(0, 4));
    EXPECT_FALSE(ledger.Admit(2, 0)) << "a missing foot was admitted";
    EXPECT_EQ(ledger.Accepted(), 3u);
    EXPECT_EQ(ledger.Rejected(), 3u);

    // Stride warp stays within 0.8 to 1.2.
    bool clamped = true;
    EXPECT_NEAR(BodyStrideWarp(600'000, 700'000, &clamped), 7.0 / 6.0, 1e-6);
    EXPECT_FALSE(clamped);
    EXPECT_EQ(BodyStrideWarp(500'000, 700'000, &clamped), 1.2f);
    EXPECT_TRUE(clamped);
    EXPECT_EQ(BodyStrideWarp(1'000'000, 700'000, &clamped), 0.8f);
    EXPECT_TRUE(clamped);
    EXPECT_EQ(BodyStrideWarp(0, 700'000, &clamped), 1.0f) << "no clip, no warp";
    EXPECT_FALSE(clamped);
}

TEST(BodyPoseConstraints, Plants) {
    const Skeleton skeleton = MakeSkeleton(BipedSpecs(1.0, 1.0, 0.0));
    const BodyRoleMap roles = MakeRoleMap();
    BodyGaitConfig config;
    std::string error;
    ASSERT_TRUE(BuildBodyGaitConfig(MakeGaitGeometry(), roles, skeleton, 0, config, &error))
        << error;
    ASSERT_EQ(config.feet.size(), 2u);
    EXPECT_EQ(config.strideUm, 700'000);
    EXPECT_EQ(config.pelvis, kPelvis);
    EXPECT_EQ(config.feet[0].joints, (std::vector<int32_t>{kLThigh, kLShin, kLFoot}));
    EXPECT_EQ(config.feet[1].phase, 500'000);
    EXPECT_NEAR(config.feet[0].effectorHeight, 0.05, 1e-6) << "ankle above the ground plane";
    EXPECT_NEAR(config.feet[1].rest[0], -0.1, 1e-6);
    EXPECT_NEAR(config.feet[1].rest[1], 0.0, 1e-6);
    EXPECT_NEAR(config.feet[0].pole[2], 1.0, 1e-6);

    ExpectReach();
    ExpectLimitsAndOrder();

    // Procedural gait from resolved travel, then the same walk over a 0.6 m clip warped by 7/6.
    const StrideRun procedural = RunTwoStrides(skeleton, config, false, "procedural");
    EXPECT_NEAR(static_cast<double>(procedural.finalPhase), procedural.expectedPhase, 2000.0)
        << "phase from travel";
    EXPECT_GT(procedural.expectedPhase, 2'000'000.0) << "at least two strides";
    BodyGaitConfig clipped = config;
    clipped.clipStrideUm = 600'000;
    const StrideRun withClip = RunTwoStrides(skeleton, clipped, true, "clip");
    EXPECT_NEAR(static_cast<double>(withClip.finalPhase), withClip.expectedPhase, 2000.0)
        << "warped clip phase";

    // Storage order of the feet does not change the pose.
    BodyGaitConfig reversed = config;
    std::swap(reversed.feet[0], reversed.feet[1]);
    const StrideRun swapped = RunTwoStrides(skeleton, reversed, false, "reversed feet");
    EXPECT_EQ(swapped.finalChecksum, procedural.finalChecksum)
        << "foot storage order changed the pose";

    // A clip too far from the rig stride clamps the warp at 1.2.
    BodyGaitConfig far = config;
    far.clipStrideUm = 500'000;
    BodyGait gait;
    const BodyGaitSample still;
    ASSERT_TRUE(gait.Reset(far, still, &error)) << error;
    Pose pose = MakeBindPose(skeleton);
    BodyGaitReport report;
    ASSERT_TRUE(gait.Evaluate(skeleton, still, pose, report, &error)) << error;
    EXPECT_EQ(report.warp, 1.2f);
    EXPECT_TRUE(report.warpClamped);
    EXPECT_EQ(report.strideUm, 600'000);

    // A teleport longer than one stride is refused and changes nothing.
    BodyGaitSample jump = still;
    jump.body.position = {0.0f, 0.0f, 0.8f};
    const uint64_t before = PoseChecksum(pose);
    EXPECT_FALSE(gait.Evaluate(skeleton, jump, pose, report, &error));
    EXPECT_EQ(PoseChecksum(pose), before);
    EXPECT_EQ(gait.Phase(), 0);
}

} // namespace
