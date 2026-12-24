#include "player/BodyView.h"

#include "luminumbra_common/body/BodyAim.h"
#include "rendering/Camera.h"

#include <glm/gtc/quaternion.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <cmath>

namespace Luminumbra::Rendering {
namespace {
using namespace luminumbra::body;
namespace anim = luminumbra::animation;

glm::vec3 Metres(Vec3i mm) {
    return glm::vec3(static_cast<float>(mm.x), static_cast<float>(mm.y), static_cast<float>(mm.z)) *
           0.001f;
}

bool Point(glm::vec3 metres, Vec3i& mm) {
    return MetresToMm(metres.x, kSweepWorldRangeMm, mm.x) &&
           MetresToMm(metres.y, kSweepWorldRangeMm, mm.y) &&
           MetresToMm(metres.z, kSweepWorldRangeMm, mm.z);
}

glm::mat4 Global(const std::vector<float>& globals, std::size_t joint) {
    return glm::make_mat4(globals.data() + 16 * joint);
}

// Evaluate virtual frames from their nearest mapped ancestor, in its
// animated frame. Bind-space viewOrigin is not a camera position.
bool Eye(const BodyViewInput& in,
         const std::vector<float>& globals,
         const glm::mat4& model,
         Vec3i& result) {
    glm::vec3 sum(0.0f);
    for (auto eye : in.rig.eyeRoles) {
        std::size_t role = eye;
        glm::mat4 local(1.0f);
        if (role >= in.rig.roles.size())
            return false;
        while (in.roles.roleJoint[role] < 0) {
            const auto& r = in.rig.roles[role];
            if (!r.isVirtual || r.parent < 0 || static_cast<std::size_t>(r.parent) >= role)
                return false;
            const auto& q = r.local.rotation;
            const auto& p = r.local.position;
            const glm::quat rotation(static_cast<float>(q.w),
                                     static_cast<float>(q.x),
                                     static_cast<float>(q.y),
                                     static_cast<float>(q.z));
            const glm::vec3 offset(
                static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z));
            local = glm::translate(glm::mat4(1.0f), offset / 1'000'000.0f) *
                    glm::mat4_cast(glm::normalize(rotation)) * local;
            role = static_cast<std::size_t>(r.parent);
        }
        const auto joint = static_cast<std::size_t>(in.roles.roleJoint[role]);
        if (joint >= in.skeleton.joints.size())
            return false;
        sum += glm::vec3(model * Global(globals, joint) * local[3]);
    }
    return Point(sum / static_cast<float>(in.rig.eyeRoles.size()), result);
}

bool Sweep(Vec3i from,
           Vec3i to,
           std::int64_t radius,
           const CandidateSet& cover,
           WorkBudget& budget,
           Vec3i& clear) {
    const auto delta = to - from;
    if (std::abs(delta.x) > 16000 || std::abs(delta.y) > 16000 || std::abs(delta.z) > 16000)
        return false;
    SweepShapeSet sphere;
    sphere.count = 1;
    sphere.shapes[0].radius = radius;
    SweepMotion path;
    path.start.position_mm = {from.x, from.y, from.z};
    path.window_begin = kToiOne;
    path.delta_mm = {
        static_cast<int>(delta.x), static_cast<int>(delta.y), static_cast<int>(delta.z)};
    SweepFault fault{};
    // Separation reports the gap minus the conservative distance slack.
    // A stationary or separating head may start inside that margin. Refuse
    // physical overlap and leave the full margin on every approaching cast.
    if (!WorkBudget::take(budget.casts, kSweepCastBudget) ||
        Separation(sphere, path.start, cover.view(), kToiOne, fault) < -kDistanceSlackMm ||
        fault != SweepFault::None)
        return false;
    CastResult cast;
    if (RelativeCast(sphere, path, cover.view(), budget, cast) != SweepFault::None)
        return false;
    clear = from + Vec3i{AtFraction(delta.x, cast.toi()),
                         AtFraction(delta.y, cast.toi()),
                         AtFraction(delta.z, cast.toi())};
    return true;
}

void Translate(anim::JointPose& head, const glm::mat4& parent_inverse, Vec3i mm) {
    const auto delta = glm::mat3(parent_inverse) * Metres(mm);
    head.translation[0] += delta.x;
    head.translation[1] += delta.y;
    head.translation[2] += delta.z;
}

int Bob(const BodyViewInput& input) {
    if (!input.state.gait)
        return 0;
    const auto gain = std::clamp(input.comfort_ppm, 0, kRigUnit);
    const auto visual = std::clamp(input.profile.presentation.comfort_gain_ppm, 0, kRigUnit);
    const int phase = input.state.gait_phase;
    const int wave = 16384 - std::abs((phase + 16384) % 65536 - 32768);
    return static_cast<int>(RoundDiv((input.aiming ? 8LL : 25LL) * wave * gain * visual,
                                     16384LL * kRigUnit * kRigUnit));
}

// Allocate gaze from the head towards its mapped neck and spine. Rig limits
// are in millidegrees. Never rotate an unmapped joint or the locomotion root.
bool Gaze(const BodyViewInput& in, anim::Pose& pose, const BodyViewFrame& frame) {
    const auto radians = [](int units) {
        return glm::radians(static_cast<float>(units) / 256.0f);
    };
    int yaw = frame.yaw - in.state.yaw;
    int pitch = frame.pitch;
    int roll = frame.roll;
    auto role = in.head_role;
    auto child = static_cast<int>(pose.joints.size());
    for (;;) {
        const auto& mapped = in.rig.roles[role];
        const auto index = in.roles.roleJoint[role];
        if (index >= 0) {
            if (index >= child)
                return false;
            if (role != in.head_role) {
                while (child > index)
                    child = in.skeleton.joints[static_cast<std::size_t>(child)].parentIndex;
                if (child != index)
                    return false;
            }
            child = index;
            auto& joint = pose.joints[static_cast<std::size_t>(index)];
            const auto portion = [&](int& angle, int limit) {
                const int cap = limit > 0 ? static_cast<int>(std::min(180000, limit) * 256LL / 1000)
                                : role == in.head_role ? 180 * 256
                                                       : 0;
                const int applied = std::clamp(angle, -cap, cap);
                angle -= applied;
                return radians(applied);
            };
            const auto rotation =
                glm::angleAxis(portion(yaw, mapped.twistMilliDeg), glm::vec3(0, 1, 0)) *
                glm::angleAxis(-portion(pitch, mapped.swingMilliDeg), glm::vec3(1, 0, 0)) *
                glm::angleAxis(-portion(roll, mapped.swingMilliDeg), glm::vec3(0, 0, 1));
            const auto result = glm::normalize(rotation * glm::make_quat(joint.rotation));
            std::copy_n(glm::value_ptr(result), 4, joint.rotation);
        }
        if ((!yaw && !pitch && !roll) || mapped.parent < 0)
            break;
        if (mapped.parent >= role)
            return false;
        role = static_cast<std::uint16_t>(mapped.parent);
        if (in.rig.roles[role].parent < 0)
            break;
    }
    return true;
}

bool PoseHead(const BodyViewInput& in,
              const AimState& aim,
              const CandidateSet& cover,
              WorkBudget& budget,
              BodyViewFrame& frame) {
    const auto head_index = static_cast<std::size_t>(in.roles.roleJoint[in.head_role]);
    if (head_index >= in.pose.joints.size())
        return false;
    auto posed = in.pose;
    auto& head = posed.joints[head_index];
    std::vector<float> globals;
    anim::ComputeGlobalMatrices(in.skeleton, posed, globals);
    const auto parent = in.skeleton.joints[head_index].parentIndex;
    if (parent >= static_cast<int>(head_index))
        return false;
    Vec3i anchor;
    if (!Point(glm::vec3(frame.model * Global(globals, head_index)[3]), anchor))
        return false;
    if (!Gaze(in, posed, frame))
        return false;
    anim::ComputeGlobalMatrices(in.skeleton, posed, globals);
    const auto parent_model =
        parent < 0 ? frame.model : frame.model * Global(globals, static_cast<std::size_t>(parent));
    const auto inverse = glm::inverse(parent_model);
    Vec3i moved;
    if (!Point(glm::vec3(frame.model * Global(globals, head_index)[3]), moved))
        return false;
    const auto wanted =
        moved + RotateYaw(RotationOf(in.state.yaw), {in.motion.pose.lean_mm(), Bob(in), 0});
    Vec3i center;
    auto from = anchor;
    if (!Sweep(from, wanted, 110, cover, budget, center)) {
        // The posed head reaches past the body's own collision shape, so a body
        // touching a wall holds its head inside it. The body's axis is clear.
        from = {in.state.position_mm[0], anchor.y, in.state.position_mm[2]};
        if (!Sweep(from, wanted, 110, cover, budget, center))
            return false;
    }
    Translate(head, inverse, center - moved);
    anim::ComputeGlobalMatrices(in.skeleton, posed, globals);
    Vec3i eye;
    if (!Eye(in, globals, frame.model, eye))
        return false;
    auto goal = eye;
    if (aim.fraction) {
        Vec3i root;
        if (!Point(glm::vec3(frame.model[3]), root))
            return false;
        const auto& offset = aim.sight_offset_mm;
        const auto delta = root + Vec3i{offset[0], offset[1], offset[2]} - eye;
        const auto blend = [&](std::int64_t mm) {
            return RoundDiv(mm * aim.fraction, 65535);
        };
        goal = eye + Vec3i{blend(delta.x), blend(delta.y), blend(delta.z)};
    }
    Vec3i safe;
    if (!Sweep(from, goal, 100, cover, budget, safe))
        return false;
    frame.retracted = center != wanted || safe != goal;
    if (safe != eye) {
        // Retract the actual head. All passes and both eyes share this pose.
        Translate(head, inverse, safe - eye);
        anim::ComputeGlobalMatrices(in.skeleton, posed, globals);
    }
    if (!Eye(in, globals, frame.model, frame.eye_mm))
        return false;
    anim::ComputeJointPalette(in.skeleton, posed, frame.palette);
    return std::all_of(
        frame.palette.begin(), frame.palette.end(), [](float v) { return std::isfinite(v); });
}
} // namespace

std::shared_ptr<const BodyViewFrame>
BuildBodyView(const BodyViewInput& in, const CandidateSet& cover, WorkBudget& budget) {
    const auto preset = MotionPreset(in.profile);
    if (!preset || !(in.profile.capabilities & kCapView) ||
        !(in.profile.policy.camera & kCameraFirstPerson) || in.rig.roles.size() > kMaxRigFrames ||
        in.roles.roleJoint.size() != in.rig.roles.size() || in.head_role >= in.rig.roles.size() ||
        in.rig.eyeRoles.empty() || in.rig.eyeRoles.size() > 2 ||
        in.pose.joints.size() != in.skeleton.joints.size() ||
        in.skeleton.joints.size() > anim::kMaxJointsPerSkeleton ||
        cover.fault != SweepFault::None || cover.count > kSweepCandidateBudget)
        return {};
    for (std::size_t i = 0; i < in.skeleton.joints.size(); ++i) {
        const auto parent = in.skeleton.joints[i].parentIndex;
        if (parent < -1 || parent >= static_cast<int>(i))
            return {};
    }
    const auto& state = in.state;
    auto frame = std::make_shared<BodyViewFrame>();
    frame->interior = in.interior;
    const auto& p = state.position_mm;
    frame->model = glm::translate(glm::mat4(1.0f), Metres({p[0], p[1], p[2]}) + in.root_correction);
    frame->model = glm::rotate(
        frame->model, glm::radians(static_cast<float>(state.yaw) / 256.0f), glm::vec3(0, 1, 0));
    frame->yaw = state.yaw + in.motion.aim_offset + in.motion.pose.look_yaw;
    frame->pitch = std::clamp(state.pitch + in.motion.pose.look_pitch, -kPitchMax, kPitchMax);
    frame->roll = in.motion.pose.roll();
    AimState aim;
    if (AimFeature(in.profile)) {
        HandState hands;
        if (!ReadAim(in.profile, state, aim) || !BodyHands::Read(in.profile, state, hands))
            return {};
        if (!hands.object.valid() || hands.obstruction)
            aim.fraction = 0;
        const auto blend = [&](int angle) {
            return static_cast<int>(RoundDiv(std::int64_t{angle} * aim.fraction, 65535));
        };
        const int delta = aim.angles.yaw - state.yaw - in.motion.aim_offset;
        frame->yaw +=
            blend((delta + 3 * kYawUnitsPerTurn / 2) % kYawUnitsPerTurn - kYawUnitsPerTurn / 2);
        frame->pitch = std::clamp(state.pitch + blend(aim.angles.pitch - state.pitch) +
                                      in.motion.pose.look_pitch,
                                  -kPitchMax,
                                  kPitchMax);
    }
    frame->yaw += in.look_yaw;
    frame->pitch = std::clamp(frame->pitch + in.look_pitch, -kPitchMax, kPitchMax);
    if (!PoseHead(in, aim, cover, budget, *frame))
        return {};
    frame->camera_mm = frame->eye_mm;
    if (in.third_person && in.server_allows_third && *preset != BipedPreset::Milsim &&
        (in.profile.policy.camera & kCameraThirdPerson)) {
        const auto pitch = RotationOf(frame->pitch);
        const auto boom =
            RotateYaw(RotationOf(frame->yaw),
                      {0, RoundShift(-3000 * pitch.s, 30), RoundShift(-3000 * pitch.c, 30)});
        Vec3i clear;
        if (Sweep(frame->eye_mm, frame->eye_mm + boom, 100, cover, budget, clear)) {
            frame->retracted |= clear != frame->eye_mm + boom;
            if (Length(clear - frame->eye_mm) >= 250) {
                frame->camera_mm = clear;
                frame->third_person = true;
            }
        } else
            return {};
    }
    frame->aiming_down_sights = !frame->third_person && aim.fraction != 0;
    return frame;
}

void BodyViewFrame::Apply(Camera& camera) const {
    camera.SetBodyFrame(Metres(camera_mm),
                        static_cast<float>(yaw) / 256.0f,
                        static_cast<float>(pitch) / 256.0f,
                        static_cast<float>(roll) / 256.0f);
}

BodyDrawPlan PlanBodyDraw(const BodyViewFrame& frame,
                          BodyPass pass,
                          std::uint32_t joints,
                          std::uint32_t indices) {
    BodyDrawPlan draw;
    if (!joints || joints > anim::kMaxJointsPerSkeleton || frame.palette.size() != 16u * joints ||
        indices > INT32_MAX || indices % 3)
        return draw;
    draw.palette = frame.palette;
    draw.ranges[0] = {0, indices};
    const auto hide = frame.interior;
    if (pass == BodyPass::Local && !frame.third_person && hide.count && hide.count < indices &&
        hide.first <= indices - hide.count && !(hide.first % 3) && !(hide.count % 3)) {
        draw.ranges[0].count = hide.first;
        draw.ranges[1] = {hide.first + hide.count, indices - hide.first - hide.count};
    }
    return draw;
}
} // namespace Luminumbra::Rendering
