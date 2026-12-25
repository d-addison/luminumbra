#include "body/HeldMotion.h"

#include <algorithm>
#include <limits>

namespace luminumbra::body {
namespace {

bool InWorld(const SweepPose& pose) {
    return pose.yaw >= 0 && pose.yaw < kYawUnitsPerTurn &&
           std::all_of(pose.position_mm.begin(), pose.position_mm.end(), [](auto v) {
               return v >= -kSweepWorldRangeMm && v <= kSweepWorldRangeMm;
           });
}

SweepFault Reserve(const CandidateSet& scene, const SweepShapeSet& shapes, HeldWork& work) {
    if (scene.fault != SweepFault::None)
        return scene.fault;
    return work.Charge(shapes.count, scene.count);
}

// Ground is a mesh, so an item that lies on it also touches the faces beside the one below it.
bool SameSurface(const SweepTarget& a, const SweepTarget& b) {
    if (a.kind != b.kind || a.body != b.body || a.geometry.kind != b.geometry.kind)
        return false;
    return a.geometry.kind == GeometryKind::TerrainFace ||
           (a.geometry.primary == b.geometry.primary &&
            a.geometry.subshape == b.geometry.subshape &&
            a.geometry.generation == b.geometry.generation);
}

// What one pose touches. `overlap` is how deep it is in the surface that carries it.
struct PoseContact {
    std::int64_t overlap = 0;
    bool blocked = false;

    [[nodiscard]] bool clear() const {
        return !blocked && overlap == 0;
    }
};

SweepFault MeasurePose(const SweepShapeSet& shapes,
                       const SweepPose& pose,
                       const CandidateSet& scene,
                       WorkBudget& budget,
                       HeldWork& work,
                       PoseContact& contact,
                       const SweepTarget* support = nullptr,
                       std::uint32_t at = kToiOne) {
    contact = {};
    if (auto f = Reserve(scene, shapes, work); f != SweepFault::None)
        return f;
    if (!WorkBudget::take(budget.casts, kSweepCastBudget))
        return SweepFault::CastBudget;
    for (const auto& obstacle : scene.view()) {
        SweepFault fault{};
        const auto gap = Separation(shapes, pose, {&obstacle, 1}, at, fault);
        if (fault != SweepFault::None)
            return fault;
        // Only the surface below may touch. Separation includes the narrow phase's conservative
        // distance slack, and is the largest number there is for an obstacle out of its reach.
        if (support && SameSurface(obstacle.target, *support))
            contact.overlap =
                std::max(contact.overlap, gap < -kDistanceSlackMm ? -kDistanceSlackMm - gap : 0);
        else if (gap < 0)
            contact.blocked = true;
    }
    return SweepFault::None;
}

SweepFault CheckPose(const SweepShapeSet& shapes,
                     const CandidateSet& scene,
                     WorkBudget& budget,
                     HeldWork& work,
                     HeldPath& path,
                     const SweepTarget* support = nullptr,
                     std::uint32_t at = kToiOne) {
    PoseContact contact;
    if (auto f = MeasurePose(shapes, path.pose, scene, budget, work, contact, support, at);
        f != SweepFault::None)
        return f;
    if (!contact.clear())
        path.obstruction = UINT16_MAX;
    return SweepFault::None;
}

SweepFault Cast(const SweepShapeSet& shapes,
                const SweepMotion& motion,
                const CandidateSet& scene,
                WorkBudget& budget,
                HeldWork& work,
                HeldPath& path,
                std::uint32_t interval = 0,
                std::uint32_t intervals = 1) {
    if (auto f = Reserve(scene, shapes, work); f != SweepFault::None)
        return f;
    CastResult cast;
    if (auto f = RelativeCast(shapes, motion, scene.view(), budget, cast); f != SweepFault::None)
        return f;
    if (cast.hit()) {
        const auto elapsed = (interval * kToiOne + cast.toi()) / intervals;
        path.obstruction = static_cast<std::uint16_t>(std::min(kToiOne - elapsed, kToiOne - 1));
    }
    return SweepFault::None;
}

} // namespace

SweepFault HeldWork::Charge(std::size_t shapes, std::size_t candidates, std::uint32_t count) {
    if (!shapes || shapes > kMaxRigHeldShapes)
        return SweepFault::ShapeBudget;
    if (candidates > kSweepCandidateBudget)
        return SweepFault::CandidateOverflow;
    if (!WorkBudget::take(casts, kHeldCastBudget, count))
        return SweepFault::CastBudget;
    if (!WorkBudget::take(
            pairs, kHeldPairBudget, static_cast<std::uint32_t>(shapes * candidates * count)))
        return SweepFault::PairBudget;
    return SweepFault::None;
}

SweepPose GripPose(const GripBinding& grip, Vec3i offset, const BodyState& state) {
    const auto p = RotateYaw(RotationOf(state.yaw), grip.primary.contact_mm + offset);
    return {{state.position_mm[0] + p.x, state.position_mm[1] + p.y, state.position_mm[2] + p.z},
            state.yaw};
}

SweepShapeSet DetachedShapes(const GripBinding& grip) {
    auto result = grip.solids;
    for (std::size_t i = 0; i < result.count; ++i) {
        auto& shape = result.shapes[i];
        shape.a = shape.a - grip.primary.contact_mm;
        shape.b = shape.b - grip.primary.contact_mm;
    }
    return result;
}

SweepFault LiftToGrip(const GripBinding& grip,
                      const SweepPose& from,
                      const CandidateSet& scene,
                      WorkBudget& budget,
                      HeldWork& work,
                      HeldPath& path) {
    if (!grip.solids.count || grip.solids.count > kMaxRigHeldShapes)
        return SweepFault::ShapeBudget;
    if (!InWorld(from) || !InWorld(path.pose))
        return SweepFault::OutOfRange;
    SweepMotion motion;
    motion.start = from;
    motion.window_end = 0;
    for (std::size_t i = 0; i < 3; ++i) {
        const auto delta = path.pose.position_mm[i] - from.position_mm[i];
        if (delta < -kSweepLocalRangeMm / 2 || delta > kSweepLocalRangeMm / 2)
            return SweepFault::OutOfRange;
        motion.delta_mm[i] = static_cast<std::int32_t>(delta);
    }
    motion.delta_yaw = path.pose.yaw - from.yaw;
    if (motion.delta_yaw > kYawUnitsPerTurn / 2)
        motion.delta_yaw -= kYawUnitsPerTurn;
    if (motion.delta_yaw < -kYawUnitsPerTurn / 2)
        motion.delta_yaw += kYawUnitsPerTurn;
    const auto shapes = DetachedShapes(grip);
    if (auto f = Cast(shapes, motion, scene, budget, work, path);
        f != SweepFault::None || !path.clear())
        return f;
    return CheckPose(shapes, scene, budget, work, path, nullptr, 0);
}

SweepFault PlaceHeld(const GripBinding& grip,
                     const CandidateSet& scene,
                     WorkBudget& budget,
                     HeldWork& work,
                     HeldPath& path) {
    if (scene.fault != SweepFault::None)
        return scene.fault;
    if (scene.count > kSweepCandidateBudget)
        return SweepFault::CandidateOverflow;
    if (!InWorld(path.pose))
        return SweepFault::OutOfRange;
    if (!grip.solids.count || grip.solids.count > kMaxRigHeldShapes)
        return SweepFault::ShapeBudget;
    const auto shapes = DetachedShapes(grip);
    Vec3i foot;
    std::int64_t low = std::numeric_limits<std::int64_t>::max();
    for (std::size_t i = 0; i < shapes.count; ++i) {
        const auto& shape = shapes.shapes[i];
        const auto extent = ShapeExtent(shape).y;
        for (const auto& end : {shape.a, shape.b}) {
            if (end.y - extent < low) {
                low = end.y - extent;
                foot = RotateYaw(RotationOf(path.pose.yaw), end);
            }
        }
    }
    const auto& p = path.pose.position_mm;
    ProbeHit support;
    const auto bottom = p[1] + low;
    if (const auto f = ProbeDown(scene.view(),
                                 p[0] + foot.x,
                                 p[2] + foot.z,
                                 bottom,
                                 bottom - kSweepLocalRangeMm / 2,
                                 kToiOne,
                                 budget,
                                 support);
        f != SweepFault::None)
        return f;
    if (!support.hit || !Walkable(support.normal)) {
        path.obstruction = UINT16_MAX;
        return SweepFault::None;
    }
    SweepMotion motion;
    motion.start = path.pose;
    motion.window_begin = kToiOne;
    motion.delta_mm[1] = static_cast<std::int32_t>(support.y_mm - bottom);
    if (auto f = Reserve(scene, shapes, work); f != SweepFault::None)
        return f;
    CastResult cast;
    if (auto f = RelativeCast(shapes, motion, scene.view(), budget, cast); f != SweepFault::None)
        return f;
    // On a slope or a fold the item comes to rest before its lowest point is down.
    if (cast.hit()) {
        const auto& first = cast.hits.front();
        if (!SameSurface(first.target, support.target) || !Walkable(first.normal)) {
            path.obstruction =
                static_cast<std::uint16_t>(std::min(kToiOne - first.toi, kToiOne - 1));
            return SweepFault::None;
        }
        // The cast stops short of the surface by its own margins and one rounded millimetre.
        // Give that back along the vertical, then measure what the item really touches there.
        const auto stop = std::int64_t{motion.delta_mm[1]} * first.toi / std::int64_t{kToiOne};
        const auto vertical = [&](std::int64_t along_normal) {
            return (along_normal * kQ15One + first.normal[1] - 1) / first.normal[1];
        };
        const auto given = std::max(std::int64_t{motion.delta_mm[1]},
                                    stop - vertical(kDistanceSlackMm + kContactGapMm + 1));
        const auto start = path.pose.position_mm[1];
        path.velocity_mm_s = {};
        path.pose.position_mm[1] = start + given;
        PoseContact contact;
        if (auto f = MeasurePose(shapes, path.pose, scene, budget, work, contact, &support.target);
            f != SweepFault::None || contact.clear())
            return f;
        // Too deep: lift it out by what was measured. The cast's own stop is the last resort.
        const auto lifted = std::min(stop, given + vertical(contact.overlap));
        if (!contact.blocked && lifted < stop) {
            path.pose.position_mm[1] = start + lifted;
            if (auto f =
                    MeasurePose(shapes, path.pose, scene, budget, work, contact, &support.target);
                f != SweepFault::None || contact.clear())
                return f;
        }
        path.pose.position_mm[1] = start + stop;
        return CheckPose(shapes, scene, budget, work, path, &support.target);
    }
    path.pose.position_mm[1] += motion.delta_mm[1];
    path.velocity_mm_s = {};
    return CheckPose(shapes, scene, budget, work, path, &support.target);
}

SweepFault ReleaseHeld(const GripBinding& grip,
                       const ThrowProfile& profile,
                       std::uint32_t mass_g,
                       std::uint8_t ticks,
                       const CandidateSet& scene,
                       WorkBudget& budget,
                       HeldWork& work,
                       HeldPath& path) {
    if (!mass_g || !profile.reference_mass_g || profile.speed_mm_s <= 0 ||
        profile.speed_mm_s > 1'000'000 || !ticks || ticks > kMaxChargeTicks)
        return SweepFault::BadShape;
    if (!InWorld(path.pose))
        return SweepFault::OutOfRange;
    if (!grip.solids.count || grip.solids.count > kMaxRigHeldShapes)
        return SweepFault::ShapeBudget;
    const auto shapes = DetachedShapes(grip);
    if (auto f = CheckPose(shapes, scene, budget, work, path);
        f != SweepFault::None || !path.clear())
        return f;
    const auto speed = RoundDiv(static_cast<std::int64_t>(profile.speed_mm_s) * ticks *
                                    std::min(mass_g, profile.reference_mass_g),
                                static_cast<std::int64_t>(mass_g) * kMaxChargeTicks);
    const auto forward = RotateYaw(RotationOf(path.pose.yaw), grip.forward_q15);
    const std::array axis{forward.x, forward.y, forward.z};
    for (std::size_t i = 0; i < 3; ++i) {
        const auto value = path.velocity_mm_s[i] + RoundDiv(axis[i] * speed, kQ15One);
        if (value < INT32_MIN || value > INT32_MAX)
            return SweepFault::ArithmeticOverflow;
        path.velocity_mm_s[i] = static_cast<std::int32_t>(value);
    }
    // Certify the first free-flight corridor in four adjacent intervals.
    // This is only a clearance query. The new owner starts at the socket.
    for (std::uint32_t part = 0; part < kReleaseIntervals; ++part) {
        SweepMotion motion;
        motion.start = path.pose;
        motion.window_begin = kToiOne;
        for (std::size_t i = 0; i < 3; ++i) {
            const auto at = [&](std::int64_t n) {
                return RoundDiv(path.velocity_mm_s[i] * n, kTickDivisor * kReleaseIntervals);
            };
            motion.start.position_mm[i] += at(part);
            motion.delta_mm[i] = static_cast<std::int32_t>(at(part + 1) - at(part));
        }
        if (auto f = Cast(shapes, motion, scene, budget, work, path, part, kReleaseIntervals);
            f != SweepFault::None || !path.clear())
            return f;
    }
    return SweepFault::None;
}

SweepFault ShieldCoverage(const SweepBody& shield,
                          const SweepBody& incoming,
                          std::uint16_t region_toi,
                          WorkBudget& budget,
                          HeldWork& work,
                          std::optional<SweepHit>& contact) {
    contact.reset();
    if (!shield.key.valid() || !incoming.key.valid() || shield.key == incoming.key)
        return SweepFault::BadShape;
    if (auto f = work.Charge(shield.shapes.count, incoming.shapes.count); f != SweepFault::None)
        return f;
    if (!incoming.shapes.count || incoming.shapes.count > kSweepShapeBudget)
        return SweepFault::ShapeBudget;
    CandidateSet candidates;
    if (auto f = BodyCandidates(shield.key,
                                shield.shapes,
                                shield.start.position_mm,
                                shield.start.yaw,
                                shield.delta_mm,
                                shield.delta_yaw,
                                candidates,
                                budget);
        f != SweepFault::None)
        return f;
    FinalizeCandidates(candidates);
    SweepMotion path{incoming.start, incoming.delta_mm, incoming.delta_yaw};
    path.material_contact = true;
    CastResult cast;
    if (auto f = RelativeCast(incoming.shapes, path, candidates.view(), budget, cast);
        f != SweepFault::None)
        return f;
    for (const auto& hit : cast.hits) {
        if (hit.toi > region_toi)
            break;
        // Iteration exhaustion can yield a conservative stop short of contact.
        if (hit.separation_mm <= -kDistanceSlackMm) {
            contact = hit;
            break;
        }
    }
    return SweepFault::None;
}
} // namespace luminumbra::body
