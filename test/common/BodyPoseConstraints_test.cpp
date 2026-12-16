// Ordered body pose layers, role retargeting and the legacy pose paths beside them.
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
#include <string>
#include <vector>

#include "luminumbra_common/animation/AnimationRuntime.h"
#include "luminumbra_common/animation/BodyPose.h"
#include "luminumbra_common/animation/MorphMesh.h"
#include "luminumbra_common/animation/RigCompanion.h"
#include "luminumbra_common/animation/SkinnedMeshFormat.h"
#include "luminumbra_common/body/RigGeometry.h"

namespace {

using luminumbra::animation::BlendPoses;
using luminumbra::animation::BodyLayerCounts;
using luminumbra::animation::BodyLayerKind;
using luminumbra::animation::BodyMask;
using luminumbra::animation::BodyPoseLayer;
using luminumbra::animation::BodyQuat;
using luminumbra::animation::BodyRetarget;
using luminumbra::animation::BodyRetargetSpec;
using luminumbra::animation::BodyRoleMap;
using luminumbra::animation::BodyTwistRule;
using luminumbra::animation::BodyVec3;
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

} // namespace
