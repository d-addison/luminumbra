#pragma once

// Ordered body pose evaluation next to SamplePose, BlendPoses and ComputeJointPalette.
//
// A body pose is evaluated in a pinned order: a base pose (a sampled clip or the bind pose), then
// masked override layers in declaration order, then additive layers relative to a named reference
// pose in declaration order. Constraints and IK (BodyConstraints.h) run after the layers and before
// globals and the skin palette. Retargeting maps a source pose onto another skeleton by semantic
// role: bind-relative rotation deltas travel through each rig's model-space role basis, limb
// travel scales by the length ratio, twist is distributed over authored joints and unmapped
// target joints keep their bind pose bit for bit.
//
// This is an optional path. AnimationPlayerComponent, SamplePosesOnTick and the static morph
// evaluator (MorphMesh.h) are untouched, and morph output never feeds contact queries.
//
// All math is scalar float math in a translation unit built under the engine floating-point
// contract, and trigonometry uses the deterministic approximations in DeterministicMath.h.
// Every evaluation writes its output only after complete success.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "AnimationRuntime.h"

namespace luminumbra::body {
struct RigGeometry;
struct RigMask;
struct RigVisualBinding;
} // namespace luminumbra::body

namespace luminumbra::animation {

// Count budget: four pose layers per detailed rig (body controller count budgets).
inline constexpr size_t kMaxBodyPoseLayers = 4;

using BodyVec3 = std::array<float, 3>;
using BodyQuat = std::array<float, 4>; // x, y, z, w

BodyQuat BodyQuatMultiply(const BodyQuat& a, const BodyQuat& b);
BodyQuat BodyQuatConjugate(const BodyQuat& q);
// Unit length; a zero or non-finite quaternion becomes the identity.
BodyQuat BodyQuatNormalize(const BodyQuat& q);
BodyVec3 BodyQuatRotate(const BodyQuat& q, const BodyVec3& v);
// Shortest-arc rotation taking the direction of from onto the direction of to.
BodyQuat BodyQuatFromTo(const BodyVec3& from, const BodyVec3& to);
// Twist of q about a unit axis (swing-twist decomposition), returned as a signed angle in
// radians. Zero when q carries no rotation about the axis.
float BodyTwistAngle(const BodyQuat& q, const BodyVec3& axis);
// Rotation by angle radians about a unit axis.
BodyQuat BodyQuatAxisAngle(const BodyVec3& axis, float angle);

// Model-space frame of every joint. Child offsets are scaled by the parent's scale.
struct BodyModelPose {
    std::vector<BodyQuat> rotation;
    std::vector<BodyVec3> position;
};
void ComputeBodyModelPose(const Skeleton& skeleton, const Pose& pose, BodyModelPose& out);

// Semantic role to expanded joint map for one skeleton. Virtual roles map to -1.
struct BodyRoleMap {
    std::vector<std::string> roleIds;
    std::vector<int32_t> roleJoint;
};

// Resolve a compiled rig companion's roles against a skeleton of jointCount joints. Refuses a
// binding outside the skeleton, a binding to an unknown role and two roles on one joint.
bool BuildBodyRoleMap(const body::RigGeometry& geometry,
                      const body::RigVisualBinding& visual,
                      size_t jointCount,
                      BodyRoleMap& out,
                      std::string* error = nullptr);

// Per-joint layer weight in [0, 1].
struct BodyMask {
    std::vector<float> weights;
};

// A mask covers the joints bound to its roles plus every unmapped joint whose nearest mapped
// ancestor is covered, so cosmetic children follow their role. Any other mapped joint, such as a
// foot under a hand mask, carries weight zero.
bool BuildBodyMask(const body::RigMask& mask,
                   const BodyRoleMap& roles,
                   const Skeleton& skeleton,
                   BodyMask& out,
                   std::string* error = nullptr);

enum class BodyLayerKind : uint8_t {
    Override, // replace masked joints, blended by weight
    Additive  // add the difference between pose and reference, scaled by weight
};

struct BodyPoseLayer {
    BodyLayerKind kind = BodyLayerKind::Override;
    const Pose* pose = nullptr;
    const Pose* reference = nullptr; // additive only: the pose the additive was authored against
    const BodyMask* mask = nullptr;  // null covers every joint
    float weight = 1.0f;             // clamped to [0, 1]
};

// Cumulative admission counts. peak is the largest layer list seen.
struct BodyLayerCounts {
    uint64_t attempted = 0;
    uint64_t accepted = 0;
    uint64_t rejected = 0;
    uint64_t peak = 0;
};

// Base, then overrides in order, then additives in order. A joint whose effective weight is zero
// keeps its incoming value bit for bit. Non-unit override rotations are normalized before use
// (a unit one passes as stored, so a plain override equals BlendPoses) and blend with
// NlerpRotation; additive rotations apply the normalized reference-relative delta in joint
// space. Refuses, leaving out untouched, more than kMaxBodyPoseLayers layers, an override after
// an additive, a missing pose or reference, mismatched joint counts, a mask of the wrong size and
// any non-finite input. Optional scratch is a separate reusable pose whose storage
// is exchanged with out on success. It must not alias an input or out.
bool EvaluateBodyLayers(const Pose& base,
                        std::span<const BodyPoseLayer> layers,
                        Pose& out,
                        BodyLayerCounts* counts = nullptr,
                        std::string* error = nullptr,
                        Pose* scratch = nullptr);

// One joint receiving part of a role's twist.
struct BodyTwistShare {
    int32_t joint = -1; // target joint: the role's own joint or an unmapped descendant
    float weight = 0.0f;
};

// Distribute the twist of a role about its bone axis over several target joints. The role joint
// keeps its own share, each receiver adds its share on top of its parent chain, and children of
// the role joint outside the rule are compensated so the end of the limb keeps the full twist.
struct BodyTwistRule {
    std::string role;
    BodyVec3 axis{1.0f, 0.0f, 0.0f}; // in the target role joint's bind-local frame
    std::vector<BodyTwistShare> shares;
};

struct BodyRetargetSpec {
    const Skeleton* source = nullptr;
    const BodyRoleMap* sourceRoles = nullptr;
    const Skeleton* target = nullptr;
    const BodyRoleMap* targetRoles = nullptr;
    std::string motionRole;   // role whose translation carries travel, usually the motion root
    float travelScale = 1.0f; // target over source length ratio applied to motion-role travel
    std::vector<BodyTwistRule> twist;
};

struct BodyRetargetLink {
    int32_t source = -1;
    int32_t target = -1;
    BodyQuat sourceBasis{0, 0, 0, 1};       // model-space bind rotation of the source joint
    BodyQuat targetBasis{0, 0, 0, 1};       // model-space bind rotation of the target joint
    BodyQuat sourceParentBasis{0, 0, 0, 1}; // model-space bind rotation of the source parent
    BodyQuat targetParentBasis{0, 0, 0, 1}; // model-space bind rotation of the target parent
    BodyQuat sourceBindLocal{0, 0, 0, 1};   // bind-local rotation of the source joint
    BodyVec3 sourceBindTranslation{0, 0, 0};
    float lengthRatio = 1.0f; // target over source bind offset length
    int32_t twist = -1;       // index into BodyRetarget::twist
};

struct BodyRetargetTwist {
    BodyVec3 axis{1.0f, 0.0f, 0.0f}; // role joint frame
    float roleWeight = 0.0f;         // share kept by the role joint
    std::vector<int32_t> joints;     // other receiving joints
    std::vector<float> weights;
    std::vector<BodyVec3> axes; // the role axis in each receiving joint's bind frame
    // Children of the role joint that receive no share. They take back the twist the role gave
    // up, so their model-space frames and everything below them stay exact.
    std::vector<int32_t> compensate;
};

// Compiled retarget between two skeletons. Links are ordered by target joint.
struct BodyRetarget {
    size_t sourceJointCount = 0;
    Pose targetBind;
    std::vector<BodyRetargetLink> links;
    std::vector<BodyRetargetTwist> twist;
};

// Pair roles by semantic id. Refuses invalid parent order, a missing motion role, a non-positive
// or non-finite travel scale, a twist share on a mapped joint other than the role's own or on a
// joint outside the role's subtree, non-positive weights and a role named by two twist rules.
bool CompileBodyRetarget(const BodyRetargetSpec& spec,
                         BodyRetarget& out,
                         std::string* error = nullptr);

// Map a source pose onto the target skeleton. Unmapped target joints keep their bind pose.
bool RetargetBodyPose(const BodyRetarget& retarget,
                      const Pose& source,
                      Pose& out,
                      std::string* error = nullptr);

} // namespace luminumbra::animation
