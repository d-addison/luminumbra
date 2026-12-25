#include "SettledEye.h"

#include "../body/BodyState.h"

#include <algorithm>
#include <cstdlib>

namespace luminumbra::game {
namespace {
using body::Vec3i;

// A head, as the camera sweeps it.
constexpr std::int64_t kHeadRadiusMm = 110;
constexpr std::int64_t kLongestWayMm = 16000;

std::int64_t Square(std::int64_t value) {
    return value * value;
}

std::int64_t DistanceSquared(const Vec3i& from, const std::array<std::int32_t, 3>& to) {
    return Square(from.x - to[0]) + Square(from.y - to[1]) + Square(from.z - to[2]);
}
} // namespace

SettledEye SettleEye(const RaceBody* race, const body::BodyState& state) {
    static const RaceBody kDefault;
    const RaceBody& shape = race ? *race : kDefault;
    SettledEye out;
    const auto& feet = state.position_mm;
    out.axis = {feet[0], feet[1] + StanceEyeMm(shape, state.posture), feet[2]};
    out.level_forward_mm = SettledForwardMm(shape, 0, state.posture);
    const auto forward = SettledForwardMm(shape, state.pitch, state.posture);
    out.eye = out.axis + body::RotateYaw(body::RotationOf(state.yaw), {0, 0, forward});
    return out;
}

void HoldBack(SettledEye& eye, const body::CandidateSet& cover, body::WorkBudget& budget) {
    const auto delta = eye.eye - eye.axis;
    if (delta == Vec3i{})
        return;
    const auto refuse = [&] {
        eye.eye = eye.axis;
        eye.held_back = true;
    };
    if (cover.fault != body::SweepFault::None || std::abs(delta.x) > kLongestWayMm ||
        std::abs(delta.z) > kLongestWayMm)
        return refuse();
    body::SweepShapeSet sphere;
    sphere.count = 1;
    sphere.shapes[0].radius = kHeadRadiusMm;
    body::SweepMotion path;
    path.start.position_mm = {eye.axis.x, eye.axis.y, eye.axis.z};
    path.window_begin = body::kToiOne;
    path.delta_mm = {
        static_cast<int>(delta.x), static_cast<int>(delta.y), static_cast<int>(delta.z)};
    body::SweepFault fault{};
    // As for the camera: a head that starts inside a wall, or a cast that cannot be told, gives
    // the way up and keeps the axis.
    if (!body::WorkBudget::take(budget.casts, body::kSweepCastBudget) ||
        body::Separation(sphere, path.start, cover.view(), body::kToiOne, fault) <
            -body::kDistanceSlackMm ||
        fault != body::SweepFault::None)
        return refuse();
    body::CastResult cast;
    if (body::RelativeCast(sphere, path, cover.view(), budget, cast) != body::SweepFault::None)
        return refuse();
    if (!cast.hit())
        return;
    eye.eye = eye.axis + Vec3i{body::AtFraction(delta.x, cast.toi()),
                               body::AtFraction(delta.y, cast.toi()),
                               body::AtFraction(delta.z, cast.toi())};
    eye.held_back = true;
}

bool Reaches(const SettledEye& eye,
             const std::array<std::int32_t, 3>& aim_mm,
             std::int64_t reach_mm) {
    return DistanceSquared(eye.eye, aim_mm) <= Square(reach_mm) &&
           DistanceSquared(eye.axis, aim_mm) <= Square(reach_mm + eye.level_forward_mm);
}

} // namespace luminumbra::game
