#include "BodyConstraints.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "AnimationRuntime.h"
#include "BodyPose.h"

#include "../body/RigGeometry.h"
#include "../core/DeterministicMath.h"

namespace luminumbra::animation {

namespace {

namespace math = Luminumbra::DeterministicMath;

constexpr float kTiny = 1e-6f;
constexpr float kConverged = 1e-4f; // a chain closer than this stops passing early
constexpr float kMicro = 1e-6f;     // metres per rig length unit
// A planted foot farther than this share of its leg reach drops the pelvis, keeping the knee
// off the straight-leg singularity.
constexpr float kPlantReachShare = 0.98f;

bool Fail(std::string* error, const std::string& message) {
    if (error != nullptr)
        *error = message;
    return false;
}

BodyVec3 Add(const BodyVec3& a, const BodyVec3& b) {
    return {a[0] + b[0], a[1] + b[1], a[2] + b[2]};
}
BodyVec3 Sub(const BodyVec3& a, const BodyVec3& b) {
    return {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
}
BodyVec3 Scale(const BodyVec3& a, float s) {
    return {a[0] * s, a[1] * s, a[2] * s};
}
float Dot(const BodyVec3& a, const BodyVec3& b) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}
float Length(const BodyVec3& a) {
    return math::Sqrt(Dot(a, a));
}
BodyVec3 Normalized(const BodyVec3& a, const BodyVec3& fallback) {
    const float n = Length(a);
    if (!(n > kTiny))
        return fallback;
    return Scale(a, 1.0f / n);
}
bool Finite(const BodyVec3& v) {
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
}
bool Finite(const BodyQuat& q) {
    return std::isfinite(q[0]) && std::isfinite(q[1]) && std::isfinite(q[2]) && std::isfinite(q[3]);
}
// Any unit vector perpendicular to a unit vector.
BodyVec3 Perpendicular(const BodyVec3& a) {
    const BodyVec3 other =
        std::fabs(a[0]) < 0.9f ? BodyVec3{1.0f, 0.0f, 0.0f} : BodyVec3{0.0f, 1.0f, 0.0f};
    const BodyVec3 p = Sub(other, Scale(a, Dot(other, a)));
    return Normalized(p, BodyVec3{0.0f, 0.0f, 1.0f});
}

void SetLocalRotation(JointPose& joint, const BodyQuat& q) {
    const BodyQuat n = BodyQuatNormalize(q);
    for (size_t c = 0; c < 4; ++c)
        joint.rotation[c] = n[c];
}

BodyQuat ParentModelRotation(const Skeleton& skeleton, const BodyModelPose& model, int32_t joint) {
    const int32_t parent = skeleton.joints[static_cast<size_t>(joint)].parentIndex;
    if (parent < 0)
        return {0.0f, 0.0f, 0.0f, 1.0f};
    return model.rotation[static_cast<size_t>(parent)];
}

// Give joint the model rotation `rotation`, then refresh the model pose.
void SetModelRotation(const Skeleton& skeleton,
                      int32_t joint,
                      const BodyQuat& rotation,
                      Pose& pose,
                      BodyModelPose& model) {
    const BodyQuat parent = ParentModelRotation(skeleton, model, joint);
    SetLocalRotation(pose.joints[static_cast<size_t>(joint)],
                     BodyQuatMultiply(BodyQuatConjugate(parent), rotation));
    ComputeBodyModelPose(skeleton, pose, model);
}

// Turn joint so that the direction from it to `child` points along `direction`.
void Aim(const Skeleton& skeleton,
         int32_t joint,
         int32_t child,
         const BodyVec3& direction,
         Pose& pose,
         BodyModelPose& model) {
    const BodyVec3 current =
        Sub(model.position[static_cast<size_t>(child)], model.position[static_cast<size_t>(joint)]);
    if (!(Length(current) > kTiny) || !(Length(direction) > kTiny))
        return;
    const BodyQuat turn =
        BodyQuatFromTo(Normalized(current, current), Normalized(direction, direction));
    SetModelRotation(skeleton,
                     joint,
                     BodyQuatMultiply(turn, model.rotation[static_cast<size_t>(joint)]),
                     pose,
                     model);
}

bool IsAncestor(const Skeleton& skeleton, int32_t ancestor, int32_t joint) {
    int32_t walk = skeleton.joints[static_cast<size_t>(joint)].parentIndex;
    while (walk >= 0) {
        if (walk == ancestor)
            return true;
        walk = skeleton.joints[static_cast<size_t>(walk)].parentIndex;
    }
    return false;
}

bool ValidateGoal(const Skeleton& skeleton, const BodyChainGoal& goal, std::string* error) {
    const size_t count = skeleton.joints.size();
    if (goal.joints.size() < 3)
        return Fail(error, "an IK chain needs at least three joints");
    for (const int32_t joint : goal.joints) {
        if (joint < 0 || static_cast<size_t>(joint) >= count)
            return Fail(error, "an IK chain joint is outside the skeleton");
    }
    for (size_t i = 0; i + 1 < goal.joints.size(); ++i) {
        if (!IsAncestor(skeleton, goal.joints[i], goal.joints[i + 1]))
            return Fail(error, "IK chain joints must run from an ancestor to its descendant");
    }
    if (goal.joints.size() > 3 && (goal.passes == 0 || goal.passes > kMaxBodyIkPasses))
        return Fail(error, "an IK chain asks for more passes than the body budget allows");
    if (!Finite(goal.goal) || !Finite(goal.pole))
        return Fail(error, "an IK goal or pole is not finite");
    if (!(Length(goal.pole) > kTiny))
        return Fail(error, "an IK pole is degenerate");
    return true;
}

// Analytic two-link solve: the middle joint bends toward the pole, an unreachable goal clamps
// to the nearest reachable distance along the goal direction.
BodyChainResult SolveTwoLink(const Skeleton& skeleton,
                             const BodyChainGoal& goal,
                             Pose& pose,
                             BodyModelPose& model) {
    BodyChainResult result;
    const int32_t a = goal.joints[0];
    const int32_t b = goal.joints[1];
    const int32_t c = goal.joints[2];
    const BodyQuat effectorRotation = model.rotation[static_cast<size_t>(c)];
    const BodyVec3 pa = model.position[static_cast<size_t>(a)];
    const BodyVec3 pb = model.position[static_cast<size_t>(b)];
    const BodyVec3 pc = model.position[static_cast<size_t>(c)];
    const float upper = Length(Sub(pb, pa));
    const float lower = Length(Sub(pc, pb));
    const BodyVec3 toGoal = Sub(goal.goal, pa);
    const BodyVec3 dir = Normalized(toGoal, Normalized(Sub(pc, pa), BodyVec3{0.0f, -1.0f, 0.0f}));
    float distance = Length(toGoal);
    const float longest = upper + lower;
    const float shortest = std::fabs(upper - lower);
    if (distance > longest) {
        distance = longest;
        result.clamped = true;
    } else if (distance < shortest) {
        distance = shortest;
        result.clamped = true;
    }

    // Bend plane: the pole with its goal-direction component removed, or the current bend, or
    // any perpendicular when both are degenerate.
    const BodyVec3 pole = Normalized(goal.pole, goal.pole);
    BodyVec3 bend = Sub(pole, Scale(dir, Dot(pole, dir)));
    if (!(Length(bend) > kTiny)) {
        const BodyVec3 current = Sub(pb, pa);
        bend = Sub(current, Scale(dir, Dot(current, dir)));
    }
    bend = Normalized(bend, Perpendicular(dir));

    float cosine = 1.0f;
    if (upper > kTiny && distance > kTiny)
        cosine = (upper * upper + distance * distance - lower * lower) / (2.0f * upper * distance);
    cosine = std::clamp(cosine, -1.0f, 1.0f);
    const float sine = math::Sqrt(std::max(0.0f, 1.0f - cosine * cosine));
    const BodyVec3 knee = Add(pa, Add(Scale(dir, upper * cosine), Scale(bend, upper * sine)));
    const BodyVec3 end = Add(pa, Scale(dir, distance));

    Aim(skeleton, a, b, Sub(knee, pa), pose, model);
    Aim(skeleton, b, c, Sub(end, model.position[static_cast<size_t>(b)]), pose, model);
    SetModelRotation(skeleton, c, effectorRotation, pose, model);
    result.passes = 1;
    return result;
}

// Bounded reaching passes for chains longer than two links. Interior joints start bent toward
// the pole so a straight chain can fold.
BodyChainResult SolveLongChain(const Skeleton& skeleton,
                               const BodyChainGoal& goal,
                               Pose& pose,
                               BodyModelPose& model) {
    BodyChainResult result;
    const size_t n = goal.joints.size();
    const int32_t tip = goal.joints[n - 1];
    const BodyQuat effectorRotation = model.rotation[static_cast<size_t>(tip)];
    std::vector<BodyVec3> points(n);
    std::vector<float> lengths(n - 1);
    float total = 0.0f;
    for (size_t i = 0; i < n; ++i)
        points[i] = model.position[static_cast<size_t>(goal.joints[i])];
    for (size_t i = 0; i + 1 < n; ++i) {
        lengths[i] = Length(Sub(points[i + 1], points[i]));
        total += lengths[i];
    }
    const BodyVec3 root = points[0];
    const BodyVec3 toGoal = Sub(goal.goal, root);
    const BodyVec3 dir =
        Normalized(toGoal, Normalized(Sub(points[n - 1], root), BodyVec3{0.0f, -1.0f, 0.0f}));

    if (Length(toGoal) >= total) {
        // Out of reach: straighten toward the goal.
        float along = 0.0f;
        for (size_t i = 0; i + 1 < n; ++i) {
            along += lengths[i];
            points[i + 1] = Add(root, Scale(dir, along));
        }
        result.clamped = true;
        result.passes = 1;
    } else {
        const BodyVec3 pole = Normalized(goal.pole, goal.pole);
        const BodyVec3 bend = Normalized(Sub(pole, Scale(dir, Dot(pole, dir))), Perpendicular(dir));
        float shortest = total;
        for (const float l : lengths)
            shortest = std::min(shortest, l);
        for (size_t i = 1; i + 1 < n; ++i)
            points[i] = Add(points[i], Scale(bend, 0.25f * shortest));
        for (uint32_t pass = 0; pass < goal.passes; ++pass) {
            points[n - 1] = goal.goal;
            for (size_t i = n - 1; i-- > 0;)
                points[i] = Add(points[i + 1],
                                Scale(Normalized(Sub(points[i], points[i + 1]), dir), lengths[i]));
            points[0] = root;
            for (size_t i = 0; i + 1 < n; ++i)
                points[i + 1] = Add(
                    points[i], Scale(Normalized(Sub(points[i + 1], points[i]), dir), lengths[i]));
            result.passes = pass + 1;
            if (Length(Sub(points[n - 1], goal.goal)) < kConverged)
                break;
        }
    }
    for (size_t i = 0; i + 1 < n; ++i)
        Aim(skeleton,
            goal.joints[i],
            goal.joints[i + 1],
            Sub(points[i + 1], model.position[static_cast<size_t>(goal.joints[i])]),
            pose,
            model);
    SetModelRotation(skeleton, tip, effectorRotation, pose, model);
    return result;
}

int64_t FloorDiv(int64_t a, int64_t b) {
    int64_t q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0)))
        --q;
    return q;
}
int64_t PositiveMod(int64_t a, int64_t b) {
    return a - FloorDiv(a, b) * b;
}

BodyVec3 ToSupportLocal(const BodyFrame& support, const BodyVec3& world) {
    return BodyQuatRotate(BodyQuatConjugate(support.rotation), Sub(world, support.position));
}
BodyVec3 FromSupportLocal(const BodyFrame& support, const BodyVec3& local) {
    return Add(support.position, BodyQuatRotate(support.rotation, local));
}
BodyVec3 ToBodyModel(const BodyFrame& body, const BodyVec3& world) {
    return BodyQuatRotate(BodyQuatConjugate(body.rotation), Sub(world, body.position));
}

bool UsableRotation(const BodyQuat& q) {
    return Finite(q) &&
           (std::fabs(q[0]) + std::fabs(q[1]) + std::fabs(q[2]) + std::fabs(q[3])) > kTiny;
}

bool FiniteSample(const BodyGaitSample& sample) {
    return Finite(sample.body.position) && Finite(sample.support.position) &&
           UsableRotation(sample.body.rotation) && UsableRotation(sample.support.rotation);
}

BodyGaitSample NormalizedSample(const BodyGaitSample& sample) {
    BodyGaitSample out = sample;
    out.body.rotation = BodyQuatNormalize(sample.body.rotation);
    out.support.rotation = BodyQuatNormalize(sample.support.rotation);
    return out;
}

} // namespace

bool ApplyBodyConstraints(const Skeleton& skeleton,
                          std::span<const BodyChainGoal> goals,
                          Pose& pose,
                          std::vector<BodyChainResult>* results,
                          BodyConstraintCounts* counts,
                          std::string* error) {
    if (counts != nullptr) {
        counts->attempted += goals.size();
        counts->peak = std::max<uint64_t>(counts->peak, goals.size());
    }
    const auto refuse = [&](const std::string& message) {
        if (counts != nullptr)
            counts->rejected += goals.size();
        return Fail(error, message);
    };
    if (goals.size() > kMaxBodyIkChains)
        return refuse("more IK chains than the body budget allows");
    if (pose.joints.size() != skeleton.joints.size())
        return refuse("the pose does not match the skeleton");
    for (const JointPose& joint : pose.joints) {
        for (size_t c = 0; c < 3; ++c) {
            if (!std::isfinite(joint.translation[c]) || !std::isfinite(joint.scale[c]))
                return refuse("the pose is not finite");
        }
        for (const float r : joint.rotation) {
            if (!std::isfinite(r))
                return refuse("the pose is not finite");
        }
    }
    for (size_t g = 0; g < goals.size(); ++g) {
        std::string why;
        if (!ValidateGoal(skeleton, goals[g], &why))
            return refuse(why);
        for (size_t h = 0; h < g; ++h) {
            if (goals[h].joints.back() == goals[g].joints.back())
                return refuse("two IK goals drive one effector");
        }
    }

    // Pinned solve order: kind, then effector joint. Storage order never matters.
    std::vector<size_t> order(goals.size());
    for (size_t g = 0; g < order.size(); ++g)
        order[g] = g;
    std::sort(order.begin(), order.end(), [&](size_t x, size_t y) {
        if (goals[x].kind != goals[y].kind)
            return goals[x].kind < goals[y].kind;
        return goals[x].joints.back() < goals[y].joints.back();
    });

    Pose solved = pose;
    BodyModelPose model;
    ComputeBodyModelPose(skeleton, solved, model);
    std::vector<BodyChainResult> out(goals.size());
    for (const size_t g : order) {
        const BodyChainGoal& goal = goals[g];
        BodyChainResult result = goal.joints.size() == 3
                                     ? SolveTwoLink(skeleton, goal, solved, model)
                                     : SolveLongChain(skeleton, goal, solved, model);
        result.residual =
            Length(Sub(model.position[static_cast<size_t>(goal.joints.back())], goal.goal));
        if (result.residual > kBodyReachTolerance)
            result.clamped = true;
        out[g] = result;
    }

    if (counts != nullptr) {
        counts->accepted += goals.size();
        for (const BodyChainResult& r : out)
            counts->clamped += r.clamped ? 1u : 0u;
    }
    pose = std::move(solved);
    if (results != nullptr)
        *results = std::move(out);
    return true;
}

void BodyContactLedger::Reset(size_t feet) {
    m_last.assign(feet, 0);
    m_seen.assign(feet, 0);
    m_attempted = 0;
    m_accepted = 0;
}

bool BodyContactLedger::Admit(size_t foot, int64_t cycle) {
    ++m_attempted;
    if (foot >= m_last.size())
        return false;
    if (m_seen[foot] != 0 && cycle <= m_last[foot])
        return false;
    m_seen[foot] = 1;
    m_last[foot] = cycle;
    ++m_accepted;
    return true;
}

bool BuildBodyGaitConfig(const body::RigGeometry& geometry,
                         const BodyRoleMap& roles,
                         const Skeleton& skeleton,
                         size_t group,
                         BodyGaitConfig& out,
                         std::string* error) {
    if (group >= geometry.gait.size())
        return Fail(error, "the rig has no such gait group");
    const body::RigGaitGroup& gait = geometry.gait[group];
    if (gait.stride <= 0)
        return Fail(error, "the gait group has no stride");
    if (gait.supports.empty() || gait.supports.size() > kMaxBodyIkChains)
        return Fail(error, "the gait group support count is outside the body budget");
    if (roles.roleJoint.size() != geometry.roles.size())
        return Fail(error, "the role map does not match the rig");

    const Pose bind = MakeBindPose(skeleton);
    BodyModelPose model;
    ComputeBodyModelPose(skeleton, bind, model);

    BodyGaitConfig config;
    config.strideUm = gait.stride;
    std::vector<int32_t> hips;
    for (const body::RigGaitSupport& support : gait.supports) {
        if (support.chain >= geometry.chains.size())
            return Fail(error, "a gait support names a missing chain");
        const body::RigChain& chain = geometry.chains[support.chain];
        if (!chain.support)
            return Fail(error, "gait support chain " + chain.id + " does not carry weight");
        BodyGaitFoot foot;
        for (const uint16_t role : chain.roles) {
            if (role >= roles.roleJoint.size() || roles.roleJoint[role] < 0)
                return Fail(error, "gait support chain " + chain.id + " has an unbound role");
            foot.joints.push_back(roles.roleJoint[role]);
        }
        if (foot.joints.size() < 3)
            return Fail(error, "gait support chain " + chain.id + " needs at least three roles");
        for (const int32_t joint : foot.joints) {
            if (static_cast<size_t>(joint) >= skeleton.joints.size())
                return Fail(error, "gait support chain " + chain.id + " is outside the skeleton");
        }
        foot.phase = support.phasePpm;
        foot.stance = support.stancePpm;
        foot.pole = {static_cast<float>(chain.pole.x) * kMicro,
                     static_cast<float>(chain.pole.y) * kMicro,
                     static_cast<float>(chain.pole.z) * kMicro};
        // Contact plane in model rest space: normal . x = offset.
        const BodyVec3 normal = {static_cast<float>(chain.planeNormal.x) * kMicro,
                                 static_cast<float>(chain.planeNormal.y) * kMicro,
                                 static_cast<float>(chain.planeNormal.z) * kMicro};
        const BodyVec3 effector = model.position[static_cast<size_t>(foot.joints.back())];
        foot.effectorHeight =
            Dot(normal, effector) - static_cast<float>(chain.planeOffset) * kMicro;
        foot.rest = Sub(effector, Scale(normal, foot.effectorHeight));
        hips.push_back(foot.joints.front());
        config.feet.push_back(std::move(foot));
    }

    // The pelvis is the deepest joint that is a strict ancestor of every support chain root.
    int32_t pelvis = skeleton.joints[static_cast<size_t>(hips.front())].parentIndex;
    while (pelvis >= 0) {
        bool common = true;
        for (const int32_t hip : hips)
            common = common && IsAncestor(skeleton, pelvis, hip);
        if (common)
            break;
        pelvis = skeleton.joints[static_cast<size_t>(pelvis)].parentIndex;
    }
    config.pelvis = pelvis;
    out = std::move(config);
    return true;
}

float BodyStrideWarp(int64_t clipStrideUm, int64_t strideUm, bool* clamped) {
    if (clamped != nullptr)
        *clamped = false;
    if (clipStrideUm <= 0 || strideUm <= 0)
        return 1.0f;
    const float raw = static_cast<float>(strideUm) / static_cast<float>(clipStrideUm);
    const float warp = std::clamp(raw, kBodyStrideWarpMin, kBodyStrideWarpMax);
    if (clamped != nullptr)
        *clamped = warp != raw;
    return warp;
}

BodyVec3
BodyGait::Landing(size_t foot, const BodyGaitSample& sample, int64_t sinceTouchdown) const {
    // A plant sits ahead of its rest point by half the stance travel, less the travel since
    // touchdown, so the foot passes under its hip at mid-stance. Body-local +z is forward.
    const BodyGaitFoot& f = m_config.feet[foot];
    const float stride = static_cast<float>(m_stride) * kMicro;
    const float ahead = stride *
                        (0.5f * static_cast<float>(f.stance) - static_cast<float>(sinceTouchdown)) /
                        static_cast<float>(kBodyGaitCycle);
    const BodyVec3 model = Add(f.rest, BodyVec3{0.0f, 0.0f, ahead});
    const BodyVec3 world = Add(sample.body.position, BodyQuatRotate(sample.body.rotation, model));
    BodyVec3 local = ToSupportLocal(sample.support, world);
    local[1] = 0.0f;
    return local;
}

bool BodyGait::Reset(const BodyGaitConfig& config,
                     const BodyGaitSample& rawSample,
                     std::string* error) {
    if (config.strideUm <= 0 || config.clipStrideUm < 0)
        return Fail(error, "a gait needs a positive stride");
    if (config.feet.empty() || config.feet.size() > kMaxBodyIkChains)
        return Fail(error, "the gait foot count is outside the body budget");
    if (!std::isfinite(config.liftHeight) || config.liftHeight < 0.0f ||
        !std::isfinite(config.maxPelvisDrop) || config.maxPelvisDrop < 0.0f)
        return Fail(error, "the gait lift or pelvis bound is invalid");
    for (const BodyGaitFoot& foot : config.feet) {
        if (foot.joints.size() < 3)
            return Fail(error, "a gait foot chain needs at least three joints");
        if (foot.phase < 0 || foot.phase >= kBodyGaitCycle || foot.stance <= 0 ||
            foot.stance >= kBodyGaitCycle)
            return Fail(error, "a gait foot phase or stance is outside one cycle");
        if (!Finite(foot.pole) || !(Length(foot.pole) > kTiny) || !Finite(foot.rest) ||
            !std::isfinite(foot.effectorHeight))
            return Fail(error, "a gait foot pole, rest point or height is invalid");
    }
    if (!FiniteSample(rawSample))
        return Fail(error, "the gait sample is not finite");
    const BodyGaitSample sample = NormalizedSample(rawSample);

    m_config = config;
    m_warp = 1.0f;
    m_warpClamped = false;
    m_stride = config.strideUm;
    if (config.clipStrideUm > 0) {
        m_warp = BodyStrideWarp(config.clipStrideUm, config.strideUm, &m_warpClamped);
        m_stride =
            std::max<int64_t>(1, std::llround(static_cast<double>(config.clipStrideUm) * m_warp));
    }
    m_phase = 0;
    m_remainder = 0;
    m_lastLocal = ToSupportLocal(sample.support, sample.body.position);
    m_feet.assign(config.feet.size(), FootState{});
    m_ledger.Reset(config.feet.size());
    for (size_t f = 0; f < m_feet.size(); ++f) {
        const BodyGaitFoot& foot = config.feet[f];
        const int64_t since = PositiveMod(m_phase - foot.phase, kBodyGaitCycle);
        FootState& state = m_feet[f];
        state.cycle = FloorDiv(m_phase - foot.phase, kBodyGaitCycle);
        if (since < foot.stance) {
            state.planted = true;
            state.plant = Landing(f, sample, since);
            state.lift = state.plant;
        } else {
            // Mid-swing: lift-off happened at the end of the last stance.
            state.lift = Landing(f, sample, since);
        }
    }
    m_ready = true;
    return true;
}

bool BodyGait::Evaluate(const Skeleton& skeleton,
                        const BodyGaitSample& rawSample,
                        Pose& pose,
                        BodyGaitReport& report,
                        std::string* error) {
    if (!m_ready)
        return Fail(error, "the gait has not been reset");
    if (pose.joints.size() != skeleton.joints.size())
        return Fail(error, "the pose does not match the skeleton");
    for (const BodyGaitFoot& foot : m_config.feet) {
        for (const int32_t joint : foot.joints) {
            if (joint < 0 || static_cast<size_t>(joint) >= skeleton.joints.size())
                return Fail(error, "a gait foot chain is outside the skeleton");
        }
    }
    if (m_config.pelvis >= 0 && static_cast<size_t>(m_config.pelvis) >= skeleton.joints.size())
        return Fail(error, "the gait pelvis is outside the skeleton");
    if (!FiniteSample(rawSample))
        return Fail(error, "the gait sample is not finite");
    const BodyGaitSample sample = NormalizedSample(rawSample);

    // Integer phase from support-relative travel across the support plane.
    const BodyVec3 local = ToSupportLocal(sample.support, sample.body.position);
    const BodyVec3 travel = Sub(local, m_lastLocal);
    const float across = math::Sqrt(travel[0] * travel[0] + travel[2] * travel[2]);
    const int64_t travelUm = std::llround(static_cast<double>(across) * 1e6);
    if (travelUm > m_stride)
        return Fail(error,
                    "travel since the last sample is longer than one stride; reset the gait");
    const int64_t scaled = travelUm * kBodyGaitCycle + m_remainder;
    const int64_t phase = m_phase + scaled / m_stride;
    const int64_t remainder = scaled % m_stride;

    // Plants: freeze in support-local space at touchdown, release at lift-off. A planted foot
    // offers a contact every sample; the ledger admits one per foot and cycle.
    std::vector<FootState> feet = m_feet;
    BodyContactLedger ledger = m_ledger;
    std::vector<BodyContactEvent> contacts;
    std::vector<BodyVec3> soles(feet.size());
    for (size_t f = 0; f < feet.size(); ++f) {
        const BodyGaitFoot& foot = m_config.feet[f];
        FootState& state = feet[f];
        const int64_t since = PositiveMod(phase - foot.phase, kBodyGaitCycle);
        const int64_t cycle = FloorDiv(phase - foot.phase, kBodyGaitCycle);
        const bool stance = since < foot.stance;
        if (stance && (!state.planted || cycle != state.cycle)) {
            state.planted = true;
            state.plant = Landing(f, sample, since);
        } else if (!stance && state.planted) {
            state.planted = false;
            state.lift = state.plant;
        }
        state.cycle = cycle;
        if (state.planted) {
            soles[f] = state.plant;
            if (ledger.Admit(f, cycle))
                contacts.push_back({static_cast<uint16_t>(f), cycle, state.plant});
        } else {
            // Swing toward the plant predicted for the coming touchdown.
            const int64_t swing = kBodyGaitCycle - foot.stance;
            const float s = static_cast<float>(since - foot.stance) / static_cast<float>(swing);
            const BodyVec3 landing = Landing(f, sample, -(kBodyGaitCycle - since));
            const float blend = s * s * (3.0f - 2.0f * s);
            BodyVec3 sole = Add(state.lift, Scale(Sub(landing, state.lift), blend));
            sole[1] = m_config.liftHeight * 4.0f * s * (1.0f - s);
            soles[f] = sole;
        }
    }

    // Effector goals in body model space; the support plane normal is support-local +y.
    const BodyVec3 up =
        BodyQuatRotate(BodyQuatConjugate(sample.body.rotation),
                       BodyQuatRotate(sample.support.rotation, BodyVec3{0.0f, 1.0f, 0.0f}));
    std::vector<BodyChainGoal> goals(feet.size());
    for (size_t f = 0; f < feet.size(); ++f) {
        const BodyGaitFoot& foot = m_config.feet[f];
        const BodyVec3 sole = ToBodyModel(sample.body, FromSupportLocal(sample.support, soles[f]));
        goals[f].kind = BodyConstraintKind::Support;
        goals[f].joints = foot.joints;
        goals[f].goal = Add(sole, Scale(up, foot.effectorHeight));
        goals[f].pole = foot.pole;
    }

    // Lower the pelvis within its bound when a planted foot would overreach.
    Pose working = pose;
    float drop = 0.0f;
    if (m_config.pelvis >= 0) {
        BodyModelPose model;
        ComputeBodyModelPose(skeleton, working, model);
        for (size_t f = 0; f < feet.size(); ++f) {
            if (!feet[f].planted)
                continue;
            const std::vector<int32_t>& joints = m_config.feet[f].joints;
            float reach = 0.0f;
            for (size_t i = 0; i + 1 < joints.size(); ++i)
                reach += Length(Sub(model.position[static_cast<size_t>(joints[i + 1])],
                                    model.position[static_cast<size_t>(joints[i])]));
            reach *= kPlantReachShare;
            const BodyVec3 offset =
                Sub(model.position[static_cast<size_t>(joints.front())], goals[f].goal);
            const float height = Dot(offset, up);
            const BodyVec3 across3 = Sub(offset, Scale(up, height));
            const float flat = Dot(across3, across3);
            if (Dot(offset, offset) <= reach * reach || flat >= reach * reach)
                continue;
            drop = std::max(drop, height - math::Sqrt(reach * reach - flat));
        }
        drop = std::clamp(drop, 0.0f, m_config.maxPelvisDrop);
        if (drop > 0.0f) {
            const BodyQuat parent = ParentModelRotation(skeleton, model, m_config.pelvis);
            const BodyVec3 shift = BodyQuatRotate(BodyQuatConjugate(parent), Scale(up, -drop));
            JointPose& pelvis = working.joints[static_cast<size_t>(m_config.pelvis)];
            for (size_t c = 0; c < 3; ++c)
                pelvis.translation[c] += shift[c];
        }
    }

    std::vector<BodyChainResult> chains;
    if (!ApplyBodyConstraints(skeleton, goals, working, &chains, nullptr, error))
        return false;

    pose = std::move(working);
    m_phase = phase;
    m_remainder = remainder;
    m_lastLocal = local;
    m_feet = std::move(feet);
    m_ledger = ledger;

    report.phase = m_phase;
    report.strideUm = m_stride;
    report.warp = m_warp;
    report.warpClamped = m_warpClamped;
    report.pelvisDrop = drop;
    report.planted.resize(m_feet.size());
    for (size_t f = 0; f < m_feet.size(); ++f)
        report.planted[f] = m_feet[f].planted ? 1u : 0u;
    report.contacts = std::move(contacts);
    report.chains = std::move(chains);
    return true;
}

} // namespace luminumbra::animation
