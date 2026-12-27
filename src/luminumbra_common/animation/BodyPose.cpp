#include "BodyPose.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "AnimationRuntime.h"
#include "RigCompanion.h"

#include "../body/RigGeometry.h"
#include "../core/DeterministicMath.h"

// Scalar float math only, under the engine floating-point contract (no fused multiply-add).

namespace luminumbra::animation {

namespace {

namespace math = Luminumbra::DeterministicMath;

constexpr BodyQuat kIdentity{0.0f, 0.0f, 0.0f, 1.0f};
constexpr float kUnitTolerance = 1e-5f; // squared-length slack for an already unit rotation

bool Fail(std::string* error, const std::string& message) {
    if (error)
        *error = message;
    return false;
}

bool Finite3(const float v[3]) {
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}

bool FiniteJoint(const JointPose& joint) {
    return Finite3(joint.translation) && Finite3(joint.scale) && std::isfinite(joint.rotation[0]) &&
           std::isfinite(joint.rotation[1]) && std::isfinite(joint.rotation[2]) &&
           std::isfinite(joint.rotation[3]);
}

bool FinitePose(const Pose& pose) {
    return std::all_of(pose.joints.begin(), pose.joints.end(), FiniteJoint);
}

BodyQuat ToQuat(const float q[4]) {
    return {q[0], q[1], q[2], q[3]};
}

void StoreQuat(const BodyQuat& q, float out[4]) {
    std::copy(q.begin(), q.end(), out);
}

float Length(const BodyVec3& v) {
    return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
}

float Dot(const BodyVec3& a, const BodyVec3& b) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

bool ValidParents(const Skeleton& skeleton) {
    for (size_t j = 0; j < skeleton.joints.size(); ++j) {
        const int32_t parent = skeleton.joints[j].parentIndex;
        if (parent >= 0 && static_cast<size_t>(parent) >= j)
            return false;
    }
    return true;
}

// Model-space bind rotation of every joint.
std::vector<BodyQuat> BindBases(const Skeleton& skeleton) {
    std::vector<BodyQuat> bases(skeleton.joints.size(), kIdentity);
    for (size_t j = 0; j < skeleton.joints.size(); ++j) {
        const BodyQuat local = BodyQuatNormalize(ToQuat(skeleton.joints[j].bindPose.rotation));
        const int32_t parent = skeleton.joints[j].parentIndex;
        bases[j] =
            parent >= 0
                ? BodyQuatNormalize(BodyQuatMultiply(bases[static_cast<size_t>(parent)], local))
                : local;
    }
    return bases;
}

bool IsDescendantOrSelf(const Skeleton& skeleton, int32_t joint, int32_t ancestor) {
    while (joint >= 0) {
        if (joint == ancestor)
            return true;
        joint = skeleton.joints[static_cast<size_t>(joint)].parentIndex;
    }
    return false;
}

int32_t FindRole(const BodyRoleMap& roles, const std::string& id) {
    for (size_t r = 0; r < roles.roleIds.size(); ++r) {
        if (roles.roleIds[r] == id)
            return static_cast<int32_t>(r);
    }
    return -1;
}

bool ValidRoleMap(const BodyRoleMap& roles, size_t jointCount) {
    if (roles.roleIds.size() != roles.roleJoint.size())
        return false;
    std::vector<uint8_t> used(jointCount, 0);
    for (const int32_t joint : roles.roleJoint) {
        if (joint < -1 || (joint >= 0 && static_cast<size_t>(joint) >= jointCount))
            return false;
        if (joint >= 0) {
            if (used[static_cast<size_t>(joint)])
                return false;
            used[static_cast<size_t>(joint)] = 1;
        }
    }
    return true;
}

} // namespace

BodyQuat BodyQuatMultiply(const BodyQuat& a, const BodyQuat& b) {
    return {a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1],
            a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
            a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3],
            a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2]};
}

BodyQuat BodyQuatConjugate(const BodyQuat& q) {
    return {-q[0], -q[1], -q[2], q[3]};
}

BodyQuat BodyQuatNormalize(const BodyQuat& q) {
    const float norm = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
    if (!std::isfinite(norm) || norm <= 0.0f)
        return kIdentity;
    const float scale = 1.0f / std::sqrt(norm);
    return {q[0] * scale, q[1] * scale, q[2] * scale, q[3] * scale};
}

BodyVec3 BodyQuatRotate(const BodyQuat& q, const BodyVec3& v) {
    // v' = v + 2w (u x v) + 2 u x (u x v), u = (x, y, z).
    const BodyVec3 u{q[0], q[1], q[2]};
    const BodyVec3 t{2.0f * (u[1] * v[2] - u[2] * v[1]),
                     2.0f * (u[2] * v[0] - u[0] * v[2]),
                     2.0f * (u[0] * v[1] - u[1] * v[0])};
    return {v[0] + q[3] * t[0] + (u[1] * t[2] - u[2] * t[1]),
            v[1] + q[3] * t[1] + (u[2] * t[0] - u[0] * t[2]),
            v[2] + q[3] * t[2] + (u[0] * t[1] - u[1] * t[0])};
}

BodyQuat BodyQuatFromTo(const BodyVec3& from, const BodyVec3& to) {
    const float lf = Length(from);
    const float lt = Length(to);
    if (!(lf > 0.0f) || !(lt > 0.0f) || !std::isfinite(lf) || !std::isfinite(lt))
        return kIdentity;
    const BodyVec3 a{from[0] / lf, from[1] / lf, from[2] / lf};
    const BodyVec3 b{to[0] / lt, to[1] / lt, to[2] / lt};
    const float d = Dot(a, b);
    if (d < -0.999999f) {
        // Opposite directions: half turn about any axis perpendicular to a.
        BodyVec3 axis{0.0f, -a[2], a[1]}; // a x (1, 0, 0)
        if (Length(axis) < 1e-3f)
            axis = {a[2], 0.0f, -a[0]}; // a x (0, 1, 0)
        const float la = Length(axis);
        return {axis[0] / la, axis[1] / la, axis[2] / la, 0.0f};
    }
    return BodyQuatNormalize({a[1] * b[2] - a[2] * b[1],
                              a[2] * b[0] - a[0] * b[2],
                              a[0] * b[1] - a[1] * b[0],
                              1.0f + d});
}

float BodyTwistAngle(const BodyQuat& q, const BodyVec3& axis) {
    const float projection = q[0] * axis[0] + q[1] * axis[1] + q[2] * axis[2];
    if (projection == 0.0f && q[3] == 0.0f)
        return 0.0f;
    float angle = 2.0f * math::Atan2(projection, q[3]);
    // Keep the shortest representation in (-pi, pi].
    if (angle > math::kPi)
        angle -= 2.0f * math::kPi;
    else if (angle <= -math::kPi)
        angle += 2.0f * math::kPi;
    return angle;
}

BodyQuat BodyQuatAxisAngle(const BodyVec3& axis, float angle) {
    const float half = 0.5f * angle;
    const float s = math::Sin(half);
    return {axis[0] * s, axis[1] * s, axis[2] * s, math::Cos(half)};
}

void ComputeBodyModelPose(const Skeleton& skeleton, const Pose& pose, BodyModelPose& out) {
    const size_t count = std::min(skeleton.joints.size(), pose.joints.size());
    out.rotation.assign(count, kIdentity);
    out.position.assign(count, BodyVec3{0.0f, 0.0f, 0.0f});
    std::vector<BodyVec3> scale(count, BodyVec3{1.0f, 1.0f, 1.0f});
    for (size_t j = 0; j < count; ++j) {
        const JointPose& local = pose.joints[j];
        const BodyQuat rotation = ToQuat(local.rotation);
        const BodyVec3 translation{
            local.translation[0], local.translation[1], local.translation[2]};
        const int32_t parent = skeleton.joints[j].parentIndex;
        if (parent >= 0 && static_cast<size_t>(parent) < j) {
            const size_t p = static_cast<size_t>(parent);
            const BodyVec3 scaled{translation[0] * scale[p][0],
                                  translation[1] * scale[p][1],
                                  translation[2] * scale[p][2]};
            const BodyVec3 offset = BodyQuatRotate(out.rotation[p], scaled);
            out.position[j] = {out.position[p][0] + offset[0],
                               out.position[p][1] + offset[1],
                               out.position[p][2] + offset[2]};
            out.rotation[j] = BodyQuatMultiply(out.rotation[p], rotation);
            scale[j] = {scale[p][0] * local.scale[0],
                        scale[p][1] * local.scale[1],
                        scale[p][2] * local.scale[2]};
        } else {
            out.position[j] = translation;
            out.rotation[j] = rotation;
            scale[j] = {local.scale[0], local.scale[1], local.scale[2]};
        }
    }
}

bool BuildBodyRoleMap(const body::RigGeometry& geometry,
                      const body::RigVisualBinding& visual,
                      size_t jointCount,
                      BodyRoleMap& out,
                      std::string* error) {
    BodyRoleMap map;
    map.roleIds.reserve(geometry.roles.size());
    for (const body::RigRole& role : geometry.roles)
        map.roleIds.push_back(role.id);
    map.roleJoint.assign(geometry.roles.size(), -1);
    std::vector<uint8_t> used(jointCount, 0);
    for (const body::RigBinding& binding : visual.bindings) {
        if (binding.role >= geometry.roles.size())
            return Fail(error, "binding names an unknown role");
        if (geometry.roles[binding.role].isVirtual)
            return Fail(error, "binding targets a virtual role " + geometry.roles[binding.role].id);
        if (binding.joint >= jointCount)
            return Fail(error,
                        "role " + geometry.roles[binding.role].id + " binds outside the skeleton");
        if (map.roleJoint[binding.role] >= 0)
            return Fail(error, "role " + geometry.roles[binding.role].id + " is bound twice");
        if (used[binding.joint])
            return Fail(error, "two roles bind one joint");
        used[binding.joint] = 1;
        map.roleJoint[binding.role] = static_cast<int32_t>(binding.joint);
    }
    out = std::move(map);
    return true;
}

bool BuildBodyMask(const body::RigMask& mask,
                   const BodyRoleMap& roles,
                   const Skeleton& skeleton,
                   BodyMask& out,
                   std::string* error) {
    const size_t jointCount = skeleton.joints.size();
    if (!ValidParents(skeleton))
        return Fail(error, "skeleton parents must precede children");
    if (!ValidRoleMap(roles, jointCount))
        return Fail(error, "role map does not fit the skeleton");
    // 0 unmapped, 1 mapped and covered, 2 mapped and not covered.
    std::vector<uint8_t> state(jointCount, 0);
    for (const int32_t joint : roles.roleJoint) {
        if (joint >= 0)
            state[static_cast<size_t>(joint)] = 2;
    }
    for (const uint16_t role : mask.roles) {
        if (role >= roles.roleJoint.size())
            return Fail(error, "mask " + mask.id + " names an unknown role");
        const int32_t joint = roles.roleJoint[role];
        if (joint >= 0)
            state[static_cast<size_t>(joint)] = 1;
    }
    BodyMask result;
    result.weights.assign(jointCount, 0.0f);
    std::vector<uint8_t> covered(jointCount, 0);
    for (size_t j = 0; j < jointCount; ++j) {
        if (state[j] == 1) {
            covered[j] = 1;
        } else if (state[j] == 0) {
            const int32_t parent = skeleton.joints[j].parentIndex;
            covered[j] = parent >= 0 ? covered[static_cast<size_t>(parent)] : 0;
        }
        result.weights[j] = covered[j] ? 1.0f : 0.0f;
    }
    out = std::move(result);
    return true;
}

bool EvaluateBodyLayers(const Pose& base,
                        std::span<const BodyPoseLayer> layers,
                        Pose& out,
                        BodyLayerCounts* counts,
                        std::string* error,
                        Pose* scratch) {
    if (counts) {
        counts->attempted += layers.size();
        counts->peak = std::max<uint64_t>(counts->peak, layers.size());
    }
    const auto refuse = [&](const std::string& message) {
        if (counts)
            counts->rejected += layers.size();
        return Fail(error, message);
    };
    if (layers.size() > kMaxBodyPoseLayers)
        return refuse("more than the four admitted pose layers");
    const size_t count = base.joints.size();
    if (!FinitePose(base))
        return refuse("base pose is not finite");
    bool additiveSeen = false;
    for (const BodyPoseLayer& layer : layers) {
        if (layer.kind == BodyLayerKind::Override && additiveSeen)
            return refuse("override layer after an additive layer");
        if (layer.kind == BodyLayerKind::Additive)
            additiveSeen = true;
        if (!layer.pose || layer.pose->joints.size() != count || !FinitePose(*layer.pose))
            return refuse("layer pose is missing, mismatched or not finite");
        if (layer.kind == BodyLayerKind::Additive &&
            (!layer.reference || layer.reference->joints.size() != count ||
             !FinitePose(*layer.reference)))
            return refuse("additive reference is missing, mismatched or not finite");
        if (!std::isfinite(layer.weight))
            return refuse("layer weight is not finite");
        if (layer.mask) {
            if (layer.mask->weights.size() != count)
                return refuse("mask does not cover the skeleton");
            for (const float w : layer.mask->weights) {
                if (!std::isfinite(w))
                    return refuse("mask weight is not finite");
            }
        }
    }

    if (scratch && (scratch == &base || scratch == &out ||
                    std::ranges::any_of(layers, [scratch](const BodyPoseLayer& layer) {
                        return scratch == layer.pose || scratch == layer.reference;
                    }))) {
        return refuse("layer scratch must be separate from inputs and output");
    }
    std::optional<Pose> temporary;
    Pose& result = scratch ? *scratch : temporary.emplace();
    result = base;
    for (const BodyPoseLayer& layer : layers) {
        const float layerWeight = std::clamp(layer.weight, 0.0f, 1.0f);
        for (size_t j = 0; j < count; ++j) {
            const float maskWeight =
                layer.mask ? std::clamp(layer.mask->weights[j], 0.0f, 1.0f) : 1.0f;
            const float w = layerWeight * maskWeight;
            if (!(w > 0.0f))
                continue; // untouched bit for bit
            JointPose& joint = result.joints[j];
            const JointPose& source = layer.pose->joints[j];
            if (layer.kind == BodyLayerKind::Override) {
                // A unit target passes as stored, so a plain override matches the legacy blend
                // bit for bit; anything else is normalized first.
                float target[4];
                const BodyQuat stored = ToQuat(source.rotation);
                const float lengthSq = stored[0] * stored[0] + stored[1] * stored[1] +
                                       stored[2] * stored[2] + stored[3] * stored[3];
                StoreQuat(std::fabs(lengthSq - 1.0f) <= kUnitTolerance ? stored
                                                                       : BodyQuatNormalize(stored),
                          target);
                if (w >= 1.0f) {
                    std::copy_n(source.translation, 3, joint.translation);
                    std::copy_n(target, 4, joint.rotation);
                    std::copy_n(source.scale, 3, joint.scale);
                    continue;
                }
                float rotation[4];
                NlerpRotation(joint.rotation, target, w, rotation);
                std::copy_n(rotation, 4, joint.rotation);
                for (int c = 0; c < 3; ++c) {
                    joint.translation[c] =
                        joint.translation[c] * (1.0f - w) + source.translation[c] * w;
                    joint.scale[c] = joint.scale[c] * (1.0f - w) + source.scale[c] * w;
                }
            } else {
                const JointPose& reference = layer.reference->joints[j];
                const BodyQuat delta = BodyQuatNormalize(BodyQuatMultiply(
                    BodyQuatConjugate(BodyQuatNormalize(ToQuat(reference.rotation))),
                    BodyQuatNormalize(ToQuat(source.rotation))));
                BodyQuat weighted = delta;
                if (w < 1.0f) {
                    float blended[4];
                    float d[4];
                    float identity[4];
                    StoreQuat(delta, d);
                    StoreQuat(kIdentity, identity);
                    NlerpRotation(identity, d, w, blended);
                    weighted = ToQuat(blended);
                }
                StoreQuat(BodyQuatNormalize(BodyQuatMultiply(ToQuat(joint.rotation), weighted)),
                          joint.rotation);
                for (int c = 0; c < 3; ++c) {
                    joint.translation[c] += w * (source.translation[c] - reference.translation[c]);
                    joint.scale[c] += w * (source.scale[c] - reference.scale[c]);
                }
            }
        }
    }
    if (!FinitePose(result))
        return refuse("layered pose is not finite");
    if (counts)
        counts->accepted += layers.size();
    out.joints.swap(result.joints);
    out.morphWeights.swap(result.morphWeights);
    return true;
}

bool CompileBodyRetarget(const BodyRetargetSpec& spec, BodyRetarget& out, std::string* error) {
    if (!spec.source || !spec.target || !spec.sourceRoles || !spec.targetRoles)
        return Fail(error, "retarget needs both skeletons and both role maps");
    const Skeleton& source = *spec.source;
    const Skeleton& target = *spec.target;
    if (!ValidParents(source) || !ValidParents(target))
        return Fail(error, "skeleton parents must precede children");
    if (!ValidRoleMap(*spec.sourceRoles, source.joints.size()) ||
        !ValidRoleMap(*spec.targetRoles, target.joints.size()))
        return Fail(error, "role map does not fit its skeleton");
    if (!std::isfinite(spec.travelScale) || !(spec.travelScale > 0.0f))
        return Fail(error, "travel scale must be positive and finite");
    for (const SkeletonJoint& joint : source.joints) {
        if (!FiniteJoint(joint.bindPose))
            return Fail(error, "source bind pose is not finite");
    }
    for (const SkeletonJoint& joint : target.joints) {
        if (!FiniteJoint(joint.bindPose))
            return Fail(error, "target bind pose is not finite");
    }

    const int32_t motionSource = FindRole(*spec.sourceRoles, spec.motionRole);
    const int32_t motionTarget = FindRole(*spec.targetRoles, spec.motionRole);
    if (motionSource < 0 || motionTarget < 0 ||
        spec.sourceRoles->roleJoint[static_cast<size_t>(motionSource)] < 0 ||
        spec.targetRoles->roleJoint[static_cast<size_t>(motionTarget)] < 0)
        return Fail(error, "motion role " + spec.motionRole + " is not bound on both rigs");

    const std::vector<BodyQuat> sourceBases = BindBases(source);
    const std::vector<BodyQuat> targetBases = BindBases(target);

    BodyRetarget result;
    result.sourceJointCount = source.joints.size();
    result.targetBind = MakeBindPose(target);
    const int32_t motionJoint = spec.targetRoles->roleJoint[static_cast<size_t>(motionTarget)];

    for (size_t r = 0; r < spec.targetRoles->roleIds.size(); ++r) {
        const int32_t t = spec.targetRoles->roleJoint[r];
        if (t < 0)
            continue;
        const int32_t sr = FindRole(*spec.sourceRoles, spec.targetRoles->roleIds[r]);
        if (sr < 0)
            continue;
        const int32_t s = spec.sourceRoles->roleJoint[static_cast<size_t>(sr)];
        if (s < 0)
            continue;
        BodyRetargetLink link;
        link.source = s;
        link.target = t;
        const size_t si = static_cast<size_t>(s);
        const size_t ti = static_cast<size_t>(t);
        link.sourceBasis = sourceBases[si];
        link.targetBasis = targetBases[ti];
        const int32_t sp = source.joints[si].parentIndex;
        const int32_t tp = target.joints[ti].parentIndex;
        link.sourceParentBasis = sp >= 0 ? sourceBases[static_cast<size_t>(sp)] : kIdentity;
        link.targetParentBasis = tp >= 0 ? targetBases[static_cast<size_t>(tp)] : kIdentity;
        const JointPose& sourceBind = source.joints[si].bindPose;
        link.sourceBindLocal = BodyQuatNormalize(ToQuat(sourceBind.rotation));
        link.sourceBindTranslation = {
            sourceBind.translation[0], sourceBind.translation[1], sourceBind.translation[2]};
        if (t == motionJoint) {
            link.lengthRatio = spec.travelScale;
        } else {
            const SkeletonJoint& sj = source.joints[si];
            const SkeletonJoint& tj = target.joints[ti];
            const float sl = Length({sj.bindPose.translation[0],
                                     sj.bindPose.translation[1],
                                     sj.bindPose.translation[2]});
            const float tl = Length({tj.bindPose.translation[0],
                                     tj.bindPose.translation[1],
                                     tj.bindPose.translation[2]});
            link.lengthRatio = sl > 1e-6f ? tl / sl : 1.0f;
        }
        result.links.push_back(link);
    }
    std::sort(
        result.links.begin(),
        result.links.end(),
        [](const BodyRetargetLink& a, const BodyRetargetLink& b) { return a.target < b.target; });

    std::vector<uint8_t> mapped(target.joints.size(), 0);
    for (const int32_t joint : spec.targetRoles->roleJoint) {
        if (joint >= 0)
            mapped[static_cast<size_t>(joint)] = 1;
    }
    std::vector<uint8_t> shared(target.joints.size(), 0);
    for (const BodyTwistRule& rule : spec.twist) {
        const int32_t role = FindRole(*spec.targetRoles, rule.role);
        if (role < 0 || spec.targetRoles->roleJoint[static_cast<size_t>(role)] < 0)
            return Fail(error, "twist rule names unbound role " + rule.role);
        const int32_t roleJoint = spec.targetRoles->roleJoint[static_cast<size_t>(role)];
        auto link = std::find_if(result.links.begin(),
                                 result.links.end(),
                                 [&](const BodyRetargetLink& l) { return l.target == roleJoint; });
        if (link == result.links.end())
            return Fail(error, "twist rule role " + rule.role + " has no source");
        if (link->twist >= 0)
            return Fail(error, "role " + rule.role + " has two twist rules");
        const float axisLength = Length(rule.axis);
        if (!std::isfinite(axisLength) || axisLength < 1e-6f)
            return Fail(error, "twist axis of " + rule.role + " is degenerate");
        BodyRetargetTwist twist;
        twist.axis = {
            rule.axis[0] / axisLength, rule.axis[1] / axisLength, rule.axis[2] / axisLength};
        float total = 0.0f;
        for (const BodyTwistShare& share : rule.shares) {
            if (!std::isfinite(share.weight) || !(share.weight > 0.0f))
                return Fail(error, "twist share weights must be positive");
            if (share.joint < 0 || static_cast<size_t>(share.joint) >= target.joints.size())
                return Fail(error, "twist share outside the skeleton");
            if (share.joint != roleJoint) {
                const size_t sj = static_cast<size_t>(share.joint);
                if (mapped[sj])
                    return Fail(error, "twist share on a joint driven by another role");
                if (!IsDescendantOrSelf(target, share.joint, roleJoint))
                    return Fail(error, "twist share outside the role subtree");
                if (shared[sj])
                    return Fail(error, "joint receives twist from two rules");
                shared[sj] = 1;
            }
            total += share.weight;
        }
        if (!(total > 0.0f))
            return Fail(error, "twist rule of " + rule.role + " has no shares");
        for (const BodyTwistShare& share : rule.shares) {
            const float weight = share.weight / total;
            if (share.joint == roleJoint) {
                twist.roleWeight += weight;
                continue;
            }
            // The role axis in the receiving joint's bind frame.
            BodyQuat relative = kIdentity;
            for (int32_t j = share.joint; j != roleJoint;
                 j = target.joints[static_cast<size_t>(j)].parentIndex) {
                relative =
                    BodyQuatMultiply(BodyQuatNormalize(ToQuat(
                                         target.joints[static_cast<size_t>(j)].bindPose.rotation)),
                                     relative);
            }
            twist.joints.push_back(share.joint);
            twist.weights.push_back(weight);
            twist.axes.push_back(BodyQuatRotate(BodyQuatConjugate(relative), twist.axis));
        }
        for (size_t j = 0; j < target.joints.size(); ++j) {
            if (target.joints[j].parentIndex != roleJoint)
                continue;
            const bool receiver =
                std::find(twist.joints.begin(), twist.joints.end(), static_cast<int32_t>(j)) !=
                twist.joints.end();
            if (!receiver)
                twist.compensate.push_back(static_cast<int32_t>(j));
        }
        link->twist = static_cast<int32_t>(result.twist.size());
        result.twist.push_back(std::move(twist));
    }
    out = std::move(result);
    return true;
}

bool RetargetBodyPose(const BodyRetarget& retarget,
                      const Pose& source,
                      Pose& out,
                      std::string* error) {
    if (source.joints.size() != retarget.sourceJointCount)
        return Fail(error, "source pose does not match the retarget source skeleton");
    if (!FinitePose(source))
        return Fail(error, "source pose is not finite");
    Pose result = retarget.targetBind;
    struct Compensation {
        int32_t joint;
        BodyQuat rotation;
    };
    std::vector<Compensation> compensations;
    for (const BodyRetargetLink& link : retarget.links) {
        const JointPose& sourceJoint = source.joints[static_cast<size_t>(link.source)];
        JointPose& joint = result.joints[static_cast<size_t>(link.target)];
        // Bind-local delta of the source joint, expressed in model space through the source role
        // basis and brought into the target joint's bind frame through the target role basis.
        const BodyQuat sourceDelta = BodyQuatNormalize(BodyQuatMultiply(
            BodyQuatConjugate(link.sourceBindLocal), ToQuat(sourceJoint.rotation)));
        const BodyQuat modelDelta = BodyQuatMultiply(
            BodyQuatMultiply(link.sourceBasis, sourceDelta), BodyQuatConjugate(link.sourceBasis));
        BodyQuat targetDelta = BodyQuatNormalize(BodyQuatMultiply(
            BodyQuatMultiply(BodyQuatConjugate(link.targetBasis), modelDelta), link.targetBasis));
        const BodyQuat targetBindLocal = BodyQuatNormalize(ToQuat(joint.rotation));

        if (link.twist >= 0) {
            const BodyRetargetTwist& twist = retarget.twist[static_cast<size_t>(link.twist)];
            const float angle = BodyTwistAngle(targetDelta, twist.axis);
            const BodyQuat full = BodyQuatAxisAngle(twist.axis, angle);
            const BodyQuat swing =
                BodyQuatNormalize(BodyQuatMultiply(targetDelta, BodyQuatConjugate(full)));
            targetDelta = BodyQuatNormalize(
                BodyQuatMultiply(swing, BodyQuatAxisAngle(twist.axis, angle * twist.roleWeight)));
            for (size_t i = 0; i < twist.joints.size(); ++i) {
                JointPose& receiver = result.joints[static_cast<size_t>(twist.joints[i])];
                StoreQuat(BodyQuatNormalize(BodyQuatMultiply(
                              ToQuat(receiver.rotation),
                              BodyQuatAxisAngle(twist.axes[i], angle * twist.weights[i]))),
                          receiver.rotation);
            }
            const BodyQuat removed =
                BodyQuatAxisAngle(twist.axis, angle * (1.0f - twist.roleWeight));
            for (const int32_t child : twist.compensate)
                compensations.push_back({child, removed});
        }
        StoreQuat(BodyQuatNormalize(BodyQuatMultiply(targetBindLocal, targetDelta)),
                  joint.rotation);

        // Translation travel relative to the source bind, carried through the parents' model-space
        // bases and scaled by the length ratio. Zero travel leaves the target bind offset exact.
        const BodyVec3 travel{sourceJoint.translation[0] - link.sourceBindTranslation[0],
                              sourceJoint.translation[1] - link.sourceBindTranslation[1],
                              sourceJoint.translation[2] - link.sourceBindTranslation[2]};
        if (travel[0] != 0.0f || travel[1] != 0.0f || travel[2] != 0.0f) {
            const BodyVec3 model = BodyQuatRotate(link.sourceParentBasis, travel);
            const BodyVec3 scaled{model[0] * link.lengthRatio,
                                  model[1] * link.lengthRatio,
                                  model[2] * link.lengthRatio};
            const BodyVec3 local =
                BodyQuatRotate(BodyQuatConjugate(link.targetParentBasis), scaled);
            for (int c = 0; c < 3; ++c)
                joint.translation[c] += local[static_cast<size_t>(c)];
        }
    }
    // Applied after every link so a mapped child's own retargeted rotation is final first.
    for (const Compensation& compensation : compensations) {
        JointPose& child = result.joints[static_cast<size_t>(compensation.joint)];
        StoreQuat(
            BodyQuatNormalize(BodyQuatMultiply(compensation.rotation, ToQuat(child.rotation))),
            child.rotation);
        const BodyVec3 offset = BodyQuatRotate(
            compensation.rotation,
            BodyVec3{child.translation[0], child.translation[1], child.translation[2]});
        std::copy(offset.begin(), offset.end(), child.translation);
    }
    out = std::move(result);
    return true;
}

} // namespace luminumbra::animation
