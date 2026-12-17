#include "body/AimAssist.h"

#include <algorithm>
#include <cstdlib>

namespace luminumbra::body {
namespace {

constexpr int kCone = 4 * 256;
constexpr int kCorrection = 128;
constexpr int kHalfTurn = kYawUnitsPerTurn / 2;

// Invert the same Q30 rotation used by the solver. Compare at half-unit
// boundaries by adding adjacent unit vectors, with ties away from zero.
int Bearing(std::int64_t side, std::int64_t forward) {
    if (!side && !forward)
        return 0;
    int lo = 0, hi = kHalfTurn;
    while (lo < hi) {
        const auto mid = (lo + hi) / 2;
        const auto a = RotationOf(mid), b = RotationOf(mid + 1);
        if (std::abs(side) * (a.c + b.c) >= forward * (a.s + b.s))
            lo = mid + 1;
        else
            hi = mid;
    }
    return side < 0 ? -lo : lo;
}

Vec3i Precise(Vec3i delta) {
    // At most 2^28 per component. Retain sub-mm precision through the
    // horizontal length and the two rotations into the sight frame.
    return {delta.x * 8192, delta.y * 8192, delta.z * 8192};
}

int Error(Vec3i delta, AimAngles angles) {
    const auto local = UnrotateYaw(RotationOf(angles.yaw), Precise(delta));
    const auto pitch = RotationOf(angles.pitch);
    const auto y = RoundShift(local.y * pitch.c - local.z * pitch.s, 30);
    const auto z = RoundShift(local.z * pitch.c + local.y * pitch.s, 30);
    const auto radial = Length({local.x, y, 0});
    const auto cone = RotationOf(kCone);
    if (radial * cone.c > z * cone.s)
        return kCone + 1;
    return Bearing(radial, z);
}

bool Inside(Vec3i v, std::int64_t bound) {
    return v.x >= -bound && v.x <= bound && v.y >= -bound && v.y <= bound && v.z >= -bound &&
           v.z <= bound;
}

struct Ranked {
    BodyKey key;
    Vec3i delta;
    int error;
    std::int64_t distance2;
};

bool Before(const Ranked& a, const Ranked& b) {
    if (a.error != b.error)
        return a.error < b.error;
    if (a.distance2 != b.distance2)
        return a.distance2 < b.distance2;
    return CompareKeys(a.key, b.key) < 0;
}

AimAngles Correction(AimAngles from, Vec3i delta, int limit) {
    const auto to = AimBearing(delta);
    const auto yaw = (to.yaw - from.yaw + 3 * kHalfTurn) % kYawUnitsPerTurn - kHalfTurn;
    const auto pitch = std::clamp(to.pitch, -kPitchMax, kPitchMax) - from.pitch;
    const Vec3i change{yaw, pitch, 0};
    if (Dot(change, change) <= limit * limit)
        return {yaw, pitch};
    const auto length = Length(change);
    int x = static_cast<int>(RoundDiv(change.x * limit, length));
    int y = static_cast<int>(RoundDiv(change.y * limit, length));
    // Quantizing a diagonal independently can exceed the radial limit.
    while (x * x + y * y > limit * limit) {
        auto& larger = std::abs(x) >= std::abs(y) ? x : y;
        larger += larger > 0 ? -1 : 1;
    }
    return {x, y};
}

} // namespace

AimAngles AimBearing(Vec3i delta) {
    const auto v = Precise(delta);
    return {Bearing(v.x, v.z), Bearing(v.y, Length({v.x, 0, v.z}))};
}

Vec3i AimDirectionQ15(AimAngles angles) {
    const auto pitch = RotationOf(angles.pitch);
    return RotateYaw(RotationOf(angles.yaw),
                     {0, RoundShift(kQ15One * pitch.s, 30), RoundShift(kQ15One * pitch.c, 30)});
}

SweepFault AimAssist(const BodyProfile& profile,
                     AssistPermission permission,
                     const BodyKey& owner,
                     const TickInput& look,
                     const AimRay& ray,
                     std::span<const AimTarget> targets,
                     const CandidateSet& scene,
                     WorkBudget& budget,
                     AssistResult& out) {
    out = {};
    const auto* feature = profile.find("aim_assist");
    const auto preset = MotionPreset(profile);
    if (!permission.server || !permission.mode || !permission.opt_in || !feature || !preset ||
        *preset == BipedPreset::Milsim || feature->residency != FeatureResidency::Authority ||
        !feature->queries || profile.policy.assist_max_ppm <= 0 ||
        (!look.look_yaw && !look.look_pitch) || (look.held & kHeldFreeLook))
        return SweepFault::None;
    if (feature->api_major != kFeatureApiMajor || feature->api_minor > kFeatureApiMinor ||
        feature->phase != 3 || feature->writes != kWriteConstraint ||
        profile.policy.assist_max_ppm > kRigUnit || !Inside(ray.origin_mm, kSweepWorldRangeMm) ||
        ray.angles.yaw < 0 || ray.angles.yaw >= kYawUnitsPerTurn || ray.angles.pitch < -kPitchMax ||
        ray.angles.pitch > kPitchMax)
        return SweepFault::BadShape;
    const int limit = kCorrection * profile.policy.assist_max_ppm / kRigUnit;
    if (!limit)
        return SweepFault::None;
    if (scene.fault != SweepFault::None)
        return scene.fault;
    if (scene.count > kSweepCandidateBudget ||
        !WorkBudget::take(
            out.targets,
            kViewOwnerBudget,
            static_cast<std::uint32_t>(std::min<std::size_t>(targets.size(), UINT32_MAX))))
        return SweepFault::CandidateOverflow;
    std::vector<Ranked> ranked;
    for (const auto& target : targets) {
        if (!target.eligible || target.key == owner)
            continue;
        if (!target.key.valid() || !Inside(target.point_mm, kSweepWorldRangeMm))
            return SweepFault::OutOfRange;
        const auto delta = target.point_mm - ray.origin_mm;
        if (!Inside(delta, kSweepLocalRangeMm / 2))
            return SweepFault::OutOfRange;
        const auto error = Error(delta, ray.angles);
        if (error <= kCone && delta != Vec3i{})
            ranked.push_back({target.key, delta, error, Dot(delta, delta)});
    }
    if (ranked.empty())
        return SweepFault::None;
    std::sort(ranked.begin(), ranked.end(), Before);
    for (std::size_t i = 1; i < ranked.size(); ++i)
        for (std::size_t j = 0; j < i; ++j)
            if (ranked[i].key == ranked[j].key)
                return SweepFault::BadShape;

    const auto queries = std::min<std::uint32_t>(feature->queries, profile.limits.queries_per_tick);
    SweepShapeSet probe;
    probe.count = 1;
    probe.shapes[0].radius = 1;
    SweepMotion path;
    const auto& p = ray.origin_mm;
    path.start.position_mm = {p.x, p.y, p.z};
    path.window_begin = kToiOne;
    // RelativeCast intentionally ignores separating pairs. A ray which
    // starts inside cover must still be blocked.
    if (!WorkBudget::take(out.queries, queries) ||
        !WorkBudget::take(budget.casts, kSweepCastBudget))
        return SweepFault::CastBudget;
    SweepFault fault{};
    if (Separation(probe, path.start, scene.view(), kToiOne, fault) <= 0 ||
        fault != SweepFault::None)
        return fault;
    for (const auto& target : ranked) {
        if (!WorkBudget::take(out.queries, queries))
            return SweepFault::CastBudget;
        const auto d = target.delta;
        path.delta_mm = {static_cast<int>(d.x), static_cast<int>(d.y), static_cast<int>(d.z)};
        CastResult cast;
        if (auto f = RelativeCast(probe, path, scene.view(), budget, cast); f != SweepFault::None)
            return f;
        if (cast.hit()) {
            const auto& first = cast.hits.front().target;
            if (first.kind != CandidateKind::BodyShape || first.body != target.key)
                continue;
        }
        const auto change = Correction(ray.angles, d, limit);
        if (change.yaw * look.look_yaw + change.pitch * look.look_pitch < 0)
            break;
        out.selected = target.key;
        out.correction = change;
        break;
    }
    return SweepFault::None;
}
} // namespace luminumbra::body
