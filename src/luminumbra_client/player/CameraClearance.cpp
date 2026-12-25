#include "player/CameraClearance.h"

#include "rendering/Camera.h"

#include <algorithm>
#include <cstdlib>
#include <cmath>
#include <numbers>

namespace Luminumbra::Rendering {
namespace {
using namespace luminumbra::body;

constexpr std::int64_t kLongestWayMm = 16000;

SweepShapeSet Sphere(std::int64_t radius_mm) {
    SweepShapeSet sphere;
    sphere.count = 1;
    sphere.shapes[0].radius = radius_mm;
    return sphere;
}
} // namespace

std::int64_t NearPlaneCornerMm(float vertical_fov_degrees, float aspect, float near_plane_metres) {
    const double near_m = near_plane_metres;
    const double half_height =
        std::tan(static_cast<double>(vertical_fov_degrees) * std::numbers::pi / 360.0) * near_m;
    const double half_width = half_height * static_cast<double>(aspect);
    return static_cast<std::int64_t>(
        std::ceil(1000.0 *
                  std::sqrt(near_m * near_m + half_height * half_height + half_width * half_width)));
}

std::int64_t CameraClearanceRadiusMm() {
    return NearPlaneCornerMm(kWidestVerticalFovDegrees, kWidestAspect, NEAR_PLANE);
}

std::int32_t ClearForwardMm(const Vec3i& axis,
                            std::int32_t yaw,
                            std::int32_t wanted_mm,
                            const CandidateSet& cover,
                            WorkBudget& budget) {
    if (wanted_mm == 0)
        return 0;
    // As for the action ray: cover that cannot be read leaves the camera on the axis.
    if (cover.fault != SweepFault::None || std::abs(wanted_mm) > kLongestWayMm)
        return 0;
    const auto delta = RotateYaw(RotationOf(yaw), {0, 0, wanted_mm});
    SweepMotion path;
    path.start.position_mm = {axis.x, axis.y, axis.z};
    path.window_begin = kToiOne;
    path.delta_mm = {
        static_cast<int>(delta.x), static_cast<int>(delta.y), static_cast<int>(delta.z)};
    if (!WorkBudget::take(budget.casts, kSweepCastBudget))
        return 0;
    SweepFault fault{};
    auto radius = CameraClearanceRadiusMm();
    auto gap = Separation(Sphere(radius), path.start, cover.view(), kToiOne, fault) +
               kDistanceSlackMm;
    if (fault != SweepFault::None)
        return 0;
    if (gap < 0) {
        // Something is nearer to the axis than the radius: a wall beside the body, a low
        // ceiling when crouched. The sphere shrinks by the overlap and keeps a hair of gap.
        radius += gap - kContactGapMm;
        if (radius < kCameraMinimumRadiusMm)
            return 0;
        gap = Separation(Sphere(radius), path.start, cover.view(), kToiOne, fault) +
              kDistanceSlackMm;
        if (fault != SweepFault::None || gap < 0)
            return 0;
    }
    CastResult cast;
    if (RelativeCast(Sphere(radius), path, cover.view(), budget, cast) != SweepFault::None)
        return 0;
    if (!cast.hit())
        return wanted_mm;
    const auto reached = std::abs(AtFraction(wanted_mm, cast.toi()));
    return static_cast<std::int32_t>(wanted_mm < 0 ? -reached : reached);
}

float ForwardHold::Step(float wanted_mm, float cleared_mm, float seconds) {
    const float sign = wanted_mm < 0.0f ? -1.0f : 1.0f;
    const float wanted = std::fabs(wanted_mm);
    const float cleared = std::min(wanted, std::fabs(cleared_mm));
    if (m_reach < 0.0f || cleared <= m_reach)
        m_reach = cleared;
    else
        m_reach = std::min(cleared, m_reach + std::max(0.0f, seconds) * kOutMmPerSecond);
    return sign * m_reach;
}

} // namespace Luminumbra::Rendering
