#include "body/RoleContacts.h"

#include <algorithm>
#include <cstdlib>
#include <tuple>

namespace luminumbra::body {
namespace {
constexpr std::uint32_t kQuarter = kToiOne / kReleaseIntervals;

int Turn(int from, int to) {
    const auto d = (to - from + kYawUnitsPerTurn + kYawUnitsPerTurn / 2) % kYawUnitsPerTurn;
    return d - kYawUnitsPerTurn / 2;
}

bool InWorld(const SweepPose& p) {
    return p.yaw >= 0 && p.yaw < kYawUnitsPerTurn &&
           std::all_of(p.position_mm.begin(), p.position_mm.end(), [](auto v) {
               return v >= -kSweepWorldRangeMm && v <= kSweepWorldRangeMm;
           });
}
bool Local(Vec3i p) {
    constexpr auto limit = kSweepLocalRangeMm / 2;
    return p.x >= -limit && p.x <= limit && p.y >= -limit && p.y <= limit && p.z >= -limit &&
           p.z <= limit;
}

bool Valid(const RoleVolume& volume) {
    const auto& c = volume.shape;
    if (c.target.kind != c.kind || !InWorld({c.origin_mm, c.yaw}) ||
        volume.layer > ContactLayer::Hurt || !Local(c.p) || !Local(c.q) ||
        c.delta_yaw < -kYawUnitsPerTurn || c.delta_yaw > kYawUnitsPerTurn ||
        (volume.layer != ContactLayer::World && !c.target.body.valid()))
        return false;
    if (c.kind == CandidateKind::Box)
        return c.half_mm.x > 0 && c.half_mm.y > 0 && c.half_mm.z > 0 &&
               c.half_mm.x <= kSweepBoxRangeMm && c.half_mm.y <= kSweepBoxRangeMm &&
               c.half_mm.z <= kSweepBoxRangeMm;
    if (c.kind == CandidateKind::BodyShape)
        return c.half_mm != Vec3i{}
                   ? c.radius == 0 && c.p == c.q && ValidSweepBox(c.half_mm, c.orientation)
                   : c.radius > 0 && c.radius <= kSweepLocalRangeMm;
    return c.kind == CandidateKind::Triangle && volume.layer == ContactLayer::World &&
           Cross(c.p, c.q) != Vec3i{};
}

Vec3i Vector(const auto& p) {
    return {p[0], p[1], p[2]};
}

Vec3i At(const auto& start, const auto& delta, std::uint32_t t) {
    return Vector(start) +
           Vec3i{AtFraction(delta[0], t), AtFraction(delta[1], t), AtFraction(delta[2], t)};
}

// Track the *same* material point from one boundary to the other. The
// translation already includes parent movement, so no root velocity is added.
Vec3i Travel(Vec3i point, Vec3i pivot, Vec3i delta, int yaw, std::uint32_t t) {
    if (!yaw)
        return delta;
    const auto offset = point - pivot;
    const auto before = AtFraction(yaw, t);
    return delta + RotateYaw(RotationOf(yaw - before), offset) -
           RotateYaw(RotationOf(-before), offset);
}

Vec3i RelativeTravel(const SweepHit& hit, const SweepMotion& m, const SweepCandidate& c) {
    const auto point = Vector(hit.point_mm);
    const auto own = Travel(point,
                            At(m.start.position_mm, m.delta_mm, hit.toi),
                            Vector(m.delta_mm),
                            m.delta_yaw,
                            hit.toi);
    const auto begin = m.window_begin, end = m.window_end;
    const auto at = begin + static_cast<std::uint32_t>(AtFraction(end - begin, hit.toi));
    const auto turn =
        static_cast<int>(AtFraction(c.delta_yaw, end) - AtFraction(c.delta_yaw, begin));
    const auto target =
        Travel(point,
               At(c.origin_mm, c.delta_mm, at),
               At(c.origin_mm, c.delta_mm, end) - At(c.origin_mm, c.delta_mm, begin),
               turn,
               hit.toi);
    return own - target;
}

struct Sweep {
    const ReleasePath& path;
    HeldWork& held;
    WorkBudget& budget;
    std::vector<RoleVolume> volumes;
    std::vector<SweepCandidate> candidates;
    std::vector<RoleContact> result;

    SweepFault Gather(std::span<const RoleVolume> scene) {
        if (scene.size() > kSweepCandidateBudget)
            return SweepFault::CandidateOverflow;
        for (const auto& v : scene) {
            if (!Valid(v))
                return SweepFault::BadShape;
            if (v.layer != ContactLayer::World && v.shape.target.body == path.owner)
                continue;
            volumes.push_back(v);
        }
        std::sort(volumes.begin(), volumes.end(), [](const auto& a, const auto& b) {
            if (a.layer != b.layer)
                return a.layer < b.layer;
            return CompareTargets(a.shape.target, b.shape.target) < 0;
        });
        for (std::size_t i = 0; i < volumes.size(); ++i) {
            const auto& v = volumes[i];
            if (i && v.layer == volumes[i - 1].layer &&
                v.shape.target == volumes[i - 1].shape.target) {
                if (v != volumes[i - 1])
                    return SweepFault::UnknownGeometry;
                continue;
            }
            auto candidate = v.shape;
            // Temporary dense index distinguishes guard and hurt on one role.
            candidate.target.shape = static_cast<std::uint8_t>(i);
            candidates.push_back(candidate);
        }
        return SweepFault::None;
    }

    SweepFault Overlaps(const SweepPose& pose, std::vector<SweepHit>& hits) {
        if (auto f = held.Charge(path.item.count, candidates.size()); f != SweepFault::None)
            return f;
        if (!WorkBudget::take(budget.casts, kSweepCastBudget))
            return SweepFault::CastBudget;
        for (std::size_t i = 0; i < path.item.count; ++i) {
            const auto& shape = path.item.shapes[i];
            const SweepShapeSet one{1, {shape}};
            for (const auto& c : candidates) {
                SweepFault fault{};
                const auto gap = Separation(one, pose, {&c, 1}, 0, fault);
                if (fault != SweepFault::None)
                    return fault;
                if (gap > -kDistanceSlackMm ||
                    std::any_of(hits.begin(), hits.end(), [&](const auto& h) {
                        return h.toi == 0 && h.target == c.target && h.shape == shape.index;
                    }))
                    continue;
                const auto p = Vector(pose.position_mm) + RotateYaw(RotationOf(pose.yaw), shape.a);
                SweepHit h;
                h.target = c.target;
                h.priority = c.priority;
                h.role = shape.role;
                h.shape = shape.index;
                h.point_mm = {p.x, p.y, p.z};
                h.normal = NormalQ15(p - Vector(c.origin_mm));
                h.separation_mm = gap;
                hits.push_back(h);
            }
        }
        return SweepFault::None;
    }

    SweepFault Interval(const SweepMotion& motion, bool reduced, bool& blocked) {
        if (auto f = held.Charge(path.item.count, candidates.size()); f != SweepFault::None)
            return f;
        CastResult cast;
        if (auto f = RelativeCast(path.item, motion, candidates, budget, cast);
            f != SweepFault::None)
            return f;
        if (!motion.window_begin && !reduced) {
            if (auto f = Overlaps(motion.start, cast.hits); f != SweepFault::None)
                return f;
        }
        std::vector<RoleContact> sorted;
        const auto duration = motion.window_end - motion.window_begin;
        for (auto hit : cast.hits) {
            const auto& v = volumes[hit.target.shape];
            const auto travel = RelativeTravel(hit, motion, v.shape);
            const auto closing =
                std::max<std::int64_t>(0, -RoundDiv(Dot(travel, Vector(hit.normal)), kQ15One));
            const auto speed = RoundDiv(closing * kTickDivisor * kToiOne, duration);
            if (speed > INT32_MAX)
                return SweepFault::ArithmeticOverflow;
            hit.target = v.shape.target;
            hit.toi = static_cast<std::uint16_t>(
                motion.window_begin + static_cast<std::uint64_t>(duration) * hit.toi / kToiOne);
            const bool glance = !reduced && v.layer == ContactLayer::World && closing > 0 &&
                                !motion.delta_yaw &&
                                v.shape.delta_mm == std::array<std::int32_t, 3>{} &&
                                !v.shape.delta_yaw && closing * 3 < Length(travel);
            sorted.push_back({path.owner,
                              hit,
                              v.layer,
                              path.labels[hit.shape],
                              v.region,
                              static_cast<std::int32_t>(speed),
                              glance,
                              reduced});
        }
        std::sort(sorted.begin(), sorted.end(), ContactBefore);
        for (const auto& contact : sorted) {
            result.push_back(contact);
            if (contact.layer == ContactLayer::Hurt)
                continue;
            blocked = true;
            if (!contact.glance)
                break;
            SweepMotion slide;
            slide.start = motion.start;
            slide.window_begin = contact.hit.toi;
            slide.window_end = motion.window_end;
            const auto t = static_cast<std::uint32_t>((slide.window_begin - motion.window_begin) *
                                                      kToiOne / duration);
            const auto n = Vector(contact.hit.normal);
            const auto inward = RoundDiv(Dot(n, Vector(motion.delta_mm)), kQ15One);
            for (std::size_t axis = 0; axis < 3; ++axis) {
                slide.start.position_mm[axis] += AtFraction(motion.delta_mm[axis], t);
                const auto tangent =
                    motion.delta_mm[axis] - RoundDiv(inward * contact.hit.normal[axis], kQ15One);
                slide.delta_mm[axis] = static_cast<int>(AtFraction(tangent, kToiOne - t));
            }
            return Interval(slide, true, blocked);
        }
        return SweepFault::None;
    }
};
} // namespace

bool ContactBefore(const RoleContact& a, const RoleContact& b) {
    if (a.hit.toi != b.hit.toi)
        return a.hit.toi < b.hit.toi;
    if (a.layer != b.layer)
        return a.layer < b.layer;
    if (auto order = CompareTargets(a.hit.target, b.hit.target); order != 0)
        return order < 0;
    if (auto order = CompareKeys(a.owner, b.owner); order != 0)
        return order < 0;
    return std::tie(a.hit.role, a.hit.shape) < std::tie(b.hit.role, b.hit.shape);
}

SweepFault BuildReleasePath(const MeleeClock& clock,
                            const GripBinding& grip,
                            SweepPose begin,
                            SweepPose end,
                            std::int32_t arc,
                            ReleasePath& out) {
    const auto& s = clock.state;
    if (!InWorld(begin) || !InWorld(end) || !s.release || s.phase != MeleePhase::Release ||
        clock.from() > s.progress || s.progress > s.release || arc < -180 * 256 ||
        arc > 180 * 256 || !grip.solids.count || grip.solids.count > kMaxRigHeldShapes)
        return SweepFault::BadShape;
    const int turn = Turn(begin.yaw, end.yaw);
    if (std::abs(turn) > kReleaseTurn)
        return SweepFault::OutOfRange;
    out.item = DetachedShapes(grip);
    for (std::uint32_t i = 0; i <= kReleaseIntervals; ++i) {
        auto& knot = out.knots[i];
        for (std::size_t axis = 0; axis < 3; ++axis)
            knot.position_mm[axis] =
                begin.position_mm[axis] +
                AtFraction(end.position_mm[axis] - begin.position_mm[axis], i * kQuarter);
        const auto progress = clock.from() * 4 + (s.progress - clock.from()) * static_cast<int>(i);
        const auto swing =
            RoundDiv(static_cast<std::int64_t>(arc) * (progress - s.release * 2), s.release * 4);
        const auto yaw = begin.yaw + AtFraction(turn, i * kQuarter) + swing;
        knot.yaw = static_cast<int>((yaw + kYawUnitsPerTurn) % kYawUnitsPerTurn);
        if (i && std::abs(Turn(out.knots[i - 1].yaw, knot.yaw)) > kLookDeltaMax)
            return SweepFault::OutOfRange;
    }
    return SweepFault::None;
}

SweepFault SweepRoles(const ReleasePath& path,
                      std::span<const RoleVolume> scene,
                      HeldWork& held,
                      WorkBudget& budget,
                      std::vector<RoleContact>& contacts) {
    contacts.clear();
    if (!path.owner.valid() || !path.item.count || path.item.count > kMaxRigHeldShapes)
        return SweepFault::ShapeBudget;
    for (std::size_t i = 0; i < path.item.count; ++i) {
        const auto& shape = path.item.shapes[i];
        const bool valid = shape.box() ? shape.radius == 0 && shape.a == shape.b &&
                                             ValidSweepBox(shape.half_mm, shape.orientation) &&
                                             Local(ShapeExtent(shape))
                                       : shape.radius > 0 && shape.radius <= kSweepLocalRangeMm / 4;
        if (shape.index != i || !Local(shape.a) || !Local(shape.b) || !valid ||
            path.labels[i] > ItemRegion::Tip)
            return SweepFault::BadShape;
    }
    Sweep sweep{path, held, budget, {}, {}, {}};
    if (auto f = sweep.Gather(scene); f != SweepFault::None)
        return f;
    bool blocked = false;
    for (std::uint32_t i = 0; i < kReleaseIntervals; ++i) {
        const auto& start = path.knots[i];
        const auto& end = path.knots[i + 1];
        if (!InWorld(start) || !InWorld(end))
            return SweepFault::OutOfRange;
        SweepMotion motion{start, {}, Turn(start.yaw, end.yaw), i * kQuarter, (i + 1) * kQuarter};
        if (std::abs(motion.delta_yaw) > kLookDeltaMax)
            return SweepFault::OutOfRange;
        for (std::size_t j = 0; j < 3; ++j) {
            const auto d = end.position_mm[j] - start.position_mm[j];
            if (std::abs(d) > kSweepLocalRangeMm / 2)
                return SweepFault::OutOfRange;
            motion.delta_mm[j] = static_cast<int>(d);
        }
        if (!blocked) {
            if (auto f = sweep.Interval(motion, false, blocked); f != SweepFault::None)
                return f;
        }
    }
    contacts = std::move(sweep.result);
    return SweepFault::None;
}
} // namespace luminumbra::body
