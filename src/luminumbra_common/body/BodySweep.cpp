#include "BodySweep.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <tuple>

namespace luminumbra::body {

namespace {

// round(pi / 46080 * 2^46): yaw units (1/256 degree) to Q46 radians.
constexpr std::int64_t kYawToRadQ46 = 4797524517;
// round(pi / 46080 * 2^30): yaw units to Q30 radians.
constexpr std::int64_t kYawToRadQ30 = 73204;
// An upper bound of pi / 46080 * 10^9, for arc bounds that must not shrink.
constexpr std::int64_t kYawToRadCeilE9 = 68178;
constexpr std::int32_t kQuarterTurn = kYawUnitsPerTurn / 4;
constexpr std::int32_t kEighthTurn = kYawUnitsPerTurn / 8;
// World coordinates accepted from metres: about 1.1e9 km, far beyond any map.
constexpr std::int64_t kWorldRangeMm = kSweepWorldRangeMm;
constexpr std::int64_t kRigMicroPerMm = 1000;

[[nodiscard]] std::int64_t Abs(std::int64_t v) {
    return v < 0 ? -v : v;
}

[[nodiscard]] Vec3i FromArray(const std::array<std::int64_t, 3>& v) {
    return {v[0], v[1], v[2]};
}

[[nodiscard]] Vec3i FromArray(const std::array<std::int32_t, 3>& v) {
    return {v[0], v[1], v[2]};
}

[[nodiscard]] std::array<std::int64_t, 3> ToArray(const Vec3i& v) {
    return {v.x, v.y, v.z};
}

[[nodiscard]] Vec3i Scale(const Vec3i& v, std::int64_t num, std::int64_t den) {
    return {RoundDiv(v.x * num, den), RoundDiv(v.y * num, den), RoundDiv(v.z * num, den)};
}

[[nodiscard]] bool InRange(const Vec3i& v, std::int64_t limit) {
    return Abs(v.x) <= limit && Abs(v.y) <= limit && Abs(v.z) <= limit;
}

[[nodiscard]] std::int64_t HorizontalLength(const Vec3i& v) {
    return Length({v.x, 0, v.z});
}

// Unit vector in Q30; zero stays zero.
[[nodiscard]] Vec3i NormalQ30(const Vec3i& v) {
    std::int64_t largest = std::max({Abs(v.x), Abs(v.y), Abs(v.z)});
    if (largest == 0) {
        return {};
    }
    std::int64_t divisor = 1;
    while (largest / divisor >= (std::int64_t{1} << 30)) {
        divisor *= 2;
    }
    const Vec3i reduced{v.x / divisor, v.y / divisor, v.z / divisor};
    const auto length =
        static_cast<std::int64_t>(ISqrt(static_cast<std::uint64_t>(reduced.x * reduced.x) +
                                        static_cast<std::uint64_t>(reduced.y * reduced.y) +
                                        static_cast<std::uint64_t>(reduced.z * reduced.z)));
    if (length == 0) {
        return {};
    }
    return {RoundDiv(reduced.x * kQ30One, length),
            RoundDiv(reduced.y * kQ30One, length),
            RoundDiv(reduced.z * kQ30One, length)};
}

// ----- poses -------------------------------------------------------------------

struct CandidatePose {
    Vec3i origin; // world mm
    std::int64_t yaw = 0;
};

[[nodiscard]] CandidatePose PoseAt(const SweepCandidate& candidate, std::uint32_t tick_at) {
    return {FromArray(candidate.origin_mm) + Vec3i{AtFraction(candidate.delta_mm[0], tick_at),
                                                   AtFraction(candidate.delta_mm[1], tick_at),
                                                   AtFraction(candidate.delta_mm[2], tick_at)},
            candidate.yaw + AtFraction(candidate.delta_yaw, tick_at)};
}

[[nodiscard]] Vec3i RotateMicro(const std::array<std::int64_t, 4>& q, const Vec3i& v);

struct OrientedBox {
    Vec3i center;
    Vec3i half;
    std::array<Vec3i, 3> axes; // unit axes in Q30
};

OrientedBox BoxAt(Vec3i center, Vec3i half, QQuat q, YawRotation yaw) {
    const auto axis = [&](Vec3i v) {
        if (q != QQuat{})
            v = NormalQ30(RotateMicro({q.x, q.y, q.z, q.w}, v));
        return RotateYaw(yaw, v);
    };
    return {center, half, {axis({kQ30One, 0, 0}), axis({0, kQ30One, 0}), axis({0, 0, kQ30One})}};
}

std::int64_t Project(Vec3i point, Vec3i unit) {
    return RoundShift(Dot(point, unit), 30);
}

Vec3i InBoxFrame(const OrientedBox& box, Vec3i v) {
    return {Project(v, box.axes[0]), Project(v, box.axes[1]), Project(v, box.axes[2])};
}

Vec3i FromBoxFrame(const OrientedBox& box, Vec3i v) {
    const auto& [x, y, z] = box.axes;
    return {Project(v, {x.x, y.x, z.x}), Project(v, {x.y, y.y, z.y}), Project(v, {x.z, y.z, z.z})};
}

std::int64_t ProjectionRadius(const OrientedBox& box, Vec3i unit) {
    const auto local = InBoxFrame(box, unit);
    return Project(box.half, {Abs(local.x), Abs(local.y), Abs(local.z)});
}

Vec3i BoxExtent(const OrientedBox& box) {
    return {ProjectionRadius(box, {kQ30One, 0, 0}),
            ProjectionRadius(box, {0, kQ30One, 0}),
            ProjectionRadius(box, {0, 0, kQ30One})};
}

// A candidate placed in cast-local coordinates at one instant.
struct Placed {
    CandidateKind kind = CandidateKind::Triangle;
    Vec3i a, b, c;  // triangle vertices
    Vec3i n15, n30; // triangle normal, zero when degenerate
    Vec3i pivot;    // box centre or body origin
    YawRotation rotation;
    OrientedBox box;
    Vec3i sa, sb; // body capsule segment
    std::int64_t radius = 0;
};

[[nodiscard]] SweepFault Place(const SweepCandidate& candidate,
                               const Vec3i& cast_origin,
                               std::uint32_t tick_at,
                               Placed& out) {
    const auto pose = PoseAt(candidate, tick_at);
    const Vec3i local = pose.origin - cast_origin;
    out.kind = candidate.kind;
    switch (candidate.kind) {
        case CandidateKind::Triangle: {
            out.a = local;
            out.b = local + candidate.p;
            out.c = local + candidate.q;
            if (!InRange(out.a, kSweepLocalRangeMm) || !InRange(out.b, kSweepLocalRangeMm) ||
                !InRange(out.c, kSweepLocalRangeMm)) {
                return SweepFault::OutOfRange;
            }
            const Vec3i n = Cross(candidate.p, candidate.q);
            out.n30 = NormalQ30(n);
            out.n15 = {
                RoundShift(out.n30.x, 15), RoundShift(out.n30.y, 15), RoundShift(out.n30.z, 15)};
            return SweepFault::None;
        }
        case CandidateKind::Box:
            if (!InRange(local, kSweepBoxRangeMm)) {
                return SweepFault::OutOfRange;
            }
            out.pivot = local;
            out.rotation = RotationOf(pose.yaw);
            out.box = BoxAt(local, candidate.half_mm, {}, out.rotation);
            return SweepFault::None;
        case CandidateKind::BodyShape:
            if (!InRange(local, kSweepLocalRangeMm / 2)) {
                return SweepFault::OutOfRange;
            }
            out.pivot = local;
            out.rotation = RotationOf(pose.yaw);
            out.sa = local + RotateYaw(out.rotation, candidate.p);
            out.sb = local + RotateYaw(out.rotation, candidate.q);
            if (candidate.half_mm != Vec3i{}) {
                if (candidate.radius != 0 || candidate.p != candidate.q ||
                    !ValidSweepBox(candidate.half_mm, candidate.orientation))
                    return SweepFault::BadShape;
                out.kind = CandidateKind::Box;
                out.box = BoxAt(out.sa, candidate.half_mm, candidate.orientation, out.rotation);
            }
            out.radius = candidate.radius;
            return SweepFault::None;
    }
    return SweepFault::BadShape;
}

// ----- point queries -----------------------------------------------------------

struct PointQuery {
    std::int64_t distance = 0;
    Vec3i closest; // on the obstacle
    // Q15 face normal towards the point when the closest point lies on the
    // interior of one face (triangle or box side); zero on edges and corners.
    // Face contacts report this exact normal instead of the rounded
    // closest-point direction, so a surface's slope class is stable.
    Vec3i face;
};

[[nodiscard]] PointQuery PointSegment(const Vec3i& point, const Vec3i& u, const Vec3i& v) {
    const Vec3i e = v - u;
    const std::int64_t den = Dot(e, e);
    Vec3i closest = u;
    if (den > 0) {
        const std::int64_t t = Dot(point - u, e);
        if (t >= den) {
            closest = v;
        } else if (t > 0) {
            closest =
                u + Vec3i{RoundDiv(e.x * t, den), RoundDiv(e.y * t, den), RoundDiv(e.z * t, den)};
        }
    }
    return {Length(point - closest), closest, {}};
}

[[nodiscard]] PointQuery PointTriangle(const Vec3i& point, const Placed& tri) {
    if (tri.n15 != Vec3i{}) {
        const bool inside = Dot(Cross(tri.b - tri.a, point - tri.a), tri.n15) >= 0 &&
                            Dot(Cross(tri.c - tri.b, point - tri.b), tri.n15) >= 0 &&
                            Dot(Cross(tri.a - tri.c, point - tri.c), tri.n15) >= 0;
        if (inside) {
            const std::int64_t h = RoundShift(Dot(point - tri.a, tri.n30), 30);
            const Vec3i closest{point.x - RoundShift(tri.n30.x * h, 30),
                                point.y - RoundShift(tri.n30.y * h, 30),
                                point.z - RoundShift(tri.n30.z * h, 30)};
            const Vec3i up{std::clamp<std::int64_t>(tri.n15.x, -kQ15One, kQ15One),
                           std::clamp<std::int64_t>(tri.n15.y, -kQ15One, kQ15One),
                           std::clamp<std::int64_t>(tri.n15.z, -kQ15One, kQ15One)};
            return {Abs(h), closest, h >= 0 ? up : Vec3i{} - up};
        }
    }
    auto best = PointSegment(point, tri.a, tri.b);
    for (const auto& edge :
         {PointSegment(point, tri.b, tri.c), PointSegment(point, tri.c, tri.a)}) {
        if (edge.distance < best.distance) {
            best = edge;
        }
    }
    return best;
}

[[nodiscard]] PointQuery PointBox(const Vec3i& point, const OrientedBox& box) {
    const Vec3i local = InBoxFrame(box, point - box.center);
    const Vec3i clamped{std::clamp(local.x, -box.half.x, box.half.x),
                        std::clamp(local.y, -box.half.y, box.half.y),
                        std::clamp(local.z, -box.half.z, box.half.z)};
    Vec3i excess = local - clamped;
    constexpr std::int64_t kFar = std::int64_t{1} << 30;
    excess = {std::clamp(excess.x, -kFar, kFar),
              std::clamp(excess.y, -kFar, kFar),
              std::clamp(excess.z, -kFar, kFar)};
    const auto sign = [](std::int64_t v) -> std::int64_t {
        return v > 0 ? 1 : (v < 0 ? -1 : 0);
    };
    const int axes = (excess.x != 0 ? 1 : 0) + (excess.y != 0 ? 1 : 0) + (excess.z != 0 ? 1 : 0);
    Vec3i face;
    if (axes == 1) {
        face = FromBoxFrame(
            box,
            Vec3i{sign(excess.x) * kQ15One, sign(excess.y) * kQ15One, sign(excess.z) * kQ15One});
    }
    return {Length(excess), box.center + FromBoxFrame(box, clamped), face};
}

[[nodiscard]] PointQuery PointObstacle(const Vec3i& point, const Placed& obstacle) {
    switch (obstacle.kind) {
        case CandidateKind::Triangle:
            return PointTriangle(point, obstacle);
        case CandidateKind::Box:
            return PointBox(point, obstacle.box);
        case CandidateKind::BodyShape:
            return PointSegment(point, obstacle.sa, obstacle.sb);
    }
    return {};
}

struct SegmentQuery {
    std::int64_t distance = 0; // between the segment and the obstacle core
    Vec3i body_point;          // on the segment
    Vec3i obstacle_point;      // on the obstacle core
    Vec3i face;                // PointQuery::face of the closest point
};

// Distance from a segment to a convex obstacle is convex along the segment,
// so an integer ternary search finds its minimum; kDistanceSlackMm covers the
// rounding that can mislead a comparison.
[[nodiscard]] SegmentQuery SegmentObstacle(const Vec3i& a, const Vec3i& b, const Placed& obstacle) {
    const Vec3i e = b - a;
    const std::int64_t n = Length(e);
    SegmentQuery best;
    best.distance = std::numeric_limits<std::int64_t>::max();
    const auto eval = [&](std::int64_t s) {
        const Vec3i point = n == 0 ? a : a + Scale(e, s, n);
        const auto q = PointObstacle(point, obstacle);
        if (q.distance < best.distance) {
            best = {q.distance, point, q.closest, q.face};
        }
        return q.distance;
    };
    if (n == 0) {
        eval(0);
        return best;
    }
    std::int64_t lo = 0;
    std::int64_t hi = n;
    while (hi - lo > 3) {
        const std::int64_t m1 = lo + (hi - lo) / 3;
        const std::int64_t m2 = hi - (hi - lo) / 3;
        if (eval(m1) <= eval(m2)) {
            hi = m2;
        } else {
            lo = m1;
        }
    }
    for (std::int64_t s = lo; s <= hi; ++s) {
        eval(s);
    }
    return best;
}

// A separating plane gives a lower bound on travel to contact. Test both
// sets of face normals and every edge cross product (15 axes for boxes,
// 13 for a triangle). Recompute the axes at each conservative advance.
SegmentQuery BoxObstacle(const OrientedBox& box, const Placed& obstacle) {
    const bool triangle = obstacle.kind == CandidateKind::Triangle;
    const auto& other = obstacle.box;
    std::int64_t gap = std::numeric_limits<std::int64_t>::min();
    Vec3i normal;
    const auto test = [&](Vec3i axis) {
        if (axis == Vec3i{})
            return;
        const auto radius = ProjectionRadius(box, axis);
        std::int64_t lo = 0;
        std::int64_t hi = 0;
        if (triangle) {
            const auto a = Project(obstacle.a - box.center, axis);
            const auto b = Project(obstacle.b - box.center, axis);
            const auto c = Project(obstacle.c - box.center, axis);
            lo = std::min({a, b, c});
            hi = std::max({a, b, c});
        } else {
            const auto middle = Project(other.center - box.center, axis);
            const auto extent = ProjectionRadius(other, axis);
            lo = middle - extent;
            hi = middle + extent;
        }
        const auto distance = std::max(lo, -hi) - radius;
        if (distance > gap) {
            gap = distance;
            normal = lo > -hi ? Vec3i{} - axis : axis;
        }
    };
    for (const auto& axis : box.axes)
        test(axis);
    const auto edges = [&](Vec3i edge) {
        for (const auto& axis : box.axes)
            test(NormalQ30(Cross(axis, edge)));
    };
    if (triangle) {
        test(obstacle.n30);
        edges(obstacle.b - obstacle.a);
        edges(obstacle.c - obstacle.b);
        edges(obstacle.a - obstacle.c);
    } else {
        for (const auto& axis : other.axes) {
            test(axis);
            edges(axis);
        }
    }
    // A face normal leaves two coordinates free. Use the point opposite
    // the obstacle on that face so turning speed includes its lever arm.
    const auto witness = PointObstacle(box.center, obstacle).closest;
    const auto p = PointBox(witness, box).closest;
    const auto n = NormalQ15(normal);
    return {gap, p, PointObstacle(p, obstacle).closest, {n[0], n[1], n[2]}};
}

// ----- swept bounds ----------------------------------------------------------

struct Bounds {
    Vec3i lo{std::numeric_limits<std::int64_t>::max(),
             std::numeric_limits<std::int64_t>::max(),
             std::numeric_limits<std::int64_t>::max()};
    Vec3i hi{std::numeric_limits<std::int64_t>::min(),
             std::numeric_limits<std::int64_t>::min(),
             std::numeric_limits<std::int64_t>::min()};
    void add(const Vec3i& p) {
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
    void grow(std::int64_t by) {
        lo = lo - Vec3i{by, by, by};
        hi = hi + Vec3i{by, by, by};
    }
    [[nodiscard]] bool overlaps(const Bounds& o) const {
        return lo.x <= o.hi.x && hi.x >= o.lo.x && lo.y <= o.hi.y && hi.y >= o.lo.y &&
               lo.z <= o.hi.z && hi.z >= o.lo.z;
    }
};

[[nodiscard]] std::int64_t ShapeReach(const SweepShape& shape) {
    return std::max(HorizontalLength(shape.a), HorizontalLength(shape.b)) +
           (shape.box() ? Length(shape.half_mm) + 1 : 0);
}

// Bounds of a shape posed at the start and at the end of a motion, grown by
// the radius and by the arc of its rotation.
[[nodiscard]] Bounds ShapeBounds(const SweepShape& shape,
                                 const Vec3i& start_local,
                                 std::int64_t yaw0,
                                 const Vec3i& delta,
                                 std::int64_t delta_yaw) {
    Bounds bounds;
    for (const auto& [offset, yaw] :
         {std::pair{start_local, yaw0}, std::pair{start_local + delta, yaw0 + delta_yaw}}) {
        const auto rotation = RotationOf(yaw);
        const auto center = offset + RotateYaw(rotation, shape.a);
        if (shape.box()) {
            const auto extent =
                BoxExtent(BoxAt(center, shape.half_mm, shape.orientation, rotation));
            bounds.add(center - extent);
            bounds.add(center + extent);
        } else {
            bounds.add(center);
            bounds.add(offset + RotateYaw(rotation, shape.b));
        }
    }
    bounds.grow(shape.radius + ArcBoundMm(delta_yaw, ShapeReach(shape)) + 1);
    return bounds;
}

[[nodiscard]] SweepFault CandidateBounds(const SweepCandidate& candidate,
                                         const Vec3i& cast_origin,
                                         std::uint32_t begin,
                                         std::uint32_t end,
                                         Bounds& out) {
    out = {};
    std::int64_t grow = 1;
    for (const auto at : {begin, end}) {
        Placed placed;
        if (const auto fault = Place(candidate, cast_origin, at, placed);
            fault != SweepFault::None) {
            return fault;
        }
        switch (placed.kind) {
            case CandidateKind::Triangle:
                out.add(placed.a);
                out.add(placed.b);
                out.add(placed.c);
                break;
            case CandidateKind::Box: {
                const auto extent = candidate.kind == CandidateKind::BodyShape
                                        ? BoxExtent(placed.box)
                                        : Vec3i{HorizontalLength(placed.box.half) + 1,
                                                placed.box.half.y,
                                                HorizontalLength(placed.box.half) + 1};
                out.add(placed.box.center + extent);
                out.add(placed.box.center - extent);
                break;
            }
            case CandidateKind::BodyShape:
                out.add(placed.sa);
                out.add(placed.sb);
                break;
        }
    }
    if (candidate.kind == CandidateKind::BodyShape) {
        const std::int64_t span_yaw =
            AtFraction(candidate.delta_yaw, end) - AtFraction(candidate.delta_yaw, begin);
        const std::int64_t reach =
            std::max(HorizontalLength(candidate.p), HorizontalLength(candidate.q)) +
            (candidate.half_mm == Vec3i{} ? 0 : Length(candidate.half_mm) + 1);
        grow += candidate.radius + ArcBoundMm(span_yaw, reach);
    }
    out.grow(grow);
    return SweepFault::None;
}

// ----- the pair cast -----------------------------------------------------------

struct PairSetup {
    const SweepShape* shape = nullptr;
    const SweepCandidate* candidate = nullptr;
    Vec3i cast_origin;     // body start position, world mm
    std::int64_t yaw0 = 0; // body yaw at the cast start
    Vec3i delta;           // body translation over the cast
    std::int64_t delta_yaw = 0;
    std::uint32_t begin = 0; // tick fractions spanned by the cast
    std::uint32_t end = kToiOne;
    std::int64_t gap = kContactGapMm;
};

struct PairSample {
    std::int64_t separation = 0; // conservative, may be negative
    Vec3i body_point;
    Vec3i obstacle_point;
    Vec3i body_pivot;
    Vec3i obstacle_pivot;
    Vec3i face;
};

[[nodiscard]] std::uint32_t TickAt(const PairSetup& setup, std::int64_t u) {
    return setup.begin + static_cast<std::uint32_t>(RoundDiv(
                             static_cast<std::int64_t>(setup.end - setup.begin) * u, kToiOne));
}

[[nodiscard]] SweepFault SamplePair(const PairSetup& setup, std::int64_t u, PairSample& out) {
    const Vec3i pivot{AtFraction(setup.delta.x, static_cast<std::uint32_t>(u)),
                      AtFraction(setup.delta.y, static_cast<std::uint32_t>(u)),
                      AtFraction(setup.delta.z, static_cast<std::uint32_t>(u))};
    const auto rotation =
        RotationOf(setup.yaw0 + AtFraction(setup.delta_yaw, static_cast<std::uint32_t>(u)));
    const Vec3i a = pivot + RotateYaw(rotation, setup.shape->a);
    const Vec3i b = pivot + RotateYaw(rotation, setup.shape->b);
    if (!InRange(a, kSweepLocalRangeMm) || !InRange(b, kSweepLocalRangeMm)) {
        return SweepFault::OutOfRange;
    }
    Placed placed;
    if (const auto fault = Place(*setup.candidate, setup.cast_origin, TickAt(setup, u), placed);
        fault != SweepFault::None) {
        return fault;
    }
    SegmentQuery q;
    if (!setup.shape->box()) {
        q = SegmentObstacle(a, b, placed);
    } else {
        const auto box = BoxAt(a, setup.shape->half_mm, setup.shape->orientation, rotation);
        if (placed.kind == CandidateKind::BodyShape) {
            // Reuse the capsule/box distance with the roles reversed.
            Placed own;
            own.kind = CandidateKind::Box;
            own.box = box;
            q = SegmentObstacle(placed.sa, placed.sb, own);
            std::swap(q.body_point, q.obstacle_point);
            q.face = Vec3i{} - q.face;
        } else {
            q = BoxObstacle(box, placed);
        }
    }
    out.separation = q.distance - setup.shape->radius - placed.radius - kDistanceSlackMm;
    out.body_point = q.body_point;
    out.obstacle_point = q.obstacle_point;
    out.body_pivot = pivot;
    out.obstacle_pivot = placed.pivot;
    out.face = q.face;
    return SweepFault::None;
}

// Velocity over the whole cast of a point at `r` from a pivot turning by
// `delta_yaw`: omega x r for a rotation about +Y.
[[nodiscard]] Vec3i TurnVelocity(std::int64_t delta_yaw, const Vec3i& arm) {
    // Arms beyond 2^24 mm only occur on huge boxes; clamping keeps the product in range.
    constexpr std::int64_t kArm = std::int64_t{1} << 24;
    const std::int64_t turn =
        std::clamp<std::int64_t>(delta_yaw, -kYawUnitsPerTurn, kYawUnitsPerTurn);
    const Vec3i r{std::clamp(arm.x, -kArm, kArm), 0, std::clamp(arm.z, -kArm, kArm)};
    return {
        RoundShift(turn * r.z * kYawToRadQ30, 30), 0, -RoundShift(turn * r.x * kYawToRadQ30, 30)};
}

[[nodiscard]] SweepFault CastPair(const PairSetup& setup, bool& hit, SweepHit& out) {
    hit = false;
    const auto& candidate = *setup.candidate;
    const Vec3i obstacle_delta{AtFraction(candidate.delta_mm[0], setup.end) -
                                   AtFraction(candidate.delta_mm[0], setup.begin),
                               AtFraction(candidate.delta_mm[1], setup.end) -
                                   AtFraction(candidate.delta_mm[1], setup.begin),
                               AtFraction(candidate.delta_mm[2], setup.end) -
                                   AtFraction(candidate.delta_mm[2], setup.begin)};
    const std::int64_t obstacle_turn =
        AtFraction(candidate.delta_yaw, setup.end) - AtFraction(candidate.delta_yaw, setup.begin);

    // Broad test on swept bounds.
    Bounds obstacle;
    if (const auto fault =
            CandidateBounds(candidate, setup.cast_origin, setup.begin, setup.end, obstacle);
        fault != SweepFault::None) {
        return fault;
    }
    auto body = ShapeBounds(*setup.shape, {}, setup.yaw0, setup.delta, setup.delta_yaw);
    body.grow(kContactGapMm + kDistanceSlackMm + 2);
    if (!body.overlaps(obstacle)) {
        return SweepFault::None;
    }

    std::int64_t obstacle_reach = 0;
    if (candidate.kind == CandidateKind::Box) {
        obstacle_reach = HorizontalLength({candidate.half_mm.x, 0, candidate.half_mm.z}) + 1;
    } else if (candidate.kind == CandidateKind::BodyShape) {
        obstacle_reach = std::max(HorizontalLength(candidate.p), HorizontalLength(candidate.q)) +
                         (candidate.half_mm == Vec3i{} ? 0 : Length(candidate.half_mm) + 1);
    }
    const std::int64_t turn_bound = ArcBoundMm(setup.delta_yaw, ShapeReach(*setup.shape)) +
                                    ArcBoundMm(obstacle_turn, obstacle_reach);
    const Vec3i relative = setup.delta - obstacle_delta;

    std::int64_t u = 0;
    PairSample sample;
    std::array<std::int16_t, 3> normal{};
    std::int64_t closing = 0;
    for (int iteration = 0; iteration < kAdvanceIterations; ++iteration) {
        if (const auto fault = SamplePair(setup, u, sample); fault != SweepFault::None) {
            return fault;
        }
        normal = sample.face != Vec3i{}
                     ? std::array<std::int16_t, 3>{static_cast<std::int16_t>(sample.face.x),
                                                   static_cast<std::int16_t>(sample.face.y),
                                                   static_cast<std::int16_t>(sample.face.z)}
                     : NormalQ15(sample.body_point - sample.obstacle_point);
        if (normal == std::array<std::int16_t, 3>{}) {
            normal = {0, static_cast<std::int16_t>(kQ15One), 0};
        }
        const Vec3i n{normal[0], normal[1], normal[2]};
        const Vec3i body_velocity =
            setup.delta + TurnVelocity(setup.delta_yaw, sample.body_point - sample.body_pivot);
        const Vec3i obstacle_velocity =
            obstacle_delta +
            TurnVelocity(obstacle_turn, sample.obstacle_point - sample.obstacle_pivot);
        closing = -RoundDiv(Dot(n, body_velocity - obstacle_velocity), kQ15One);
        if (sample.separation <= setup.gap) {
            if (closing <= 0) {
                return SweepFault::None; // resting or separating: no hit
            }
            hit = true;
            break;
        }
        // Linear approach is exact along a convex pair; turning adds its arc.
        const std::int64_t linear = std::max<std::int64_t>(0, -RoundDiv(Dot(n, relative), kQ15One));
        const std::int64_t speed = linear + turn_bound + 1;
        const std::int64_t step =
            std::max<std::int64_t>(1, (sample.separation - setup.gap) * kToiOne / speed);
        u += step;
        if (u >= kToiOne) {
            return SweepFault::None;
        }
    }
    if (!hit) {
        hit = true; // iterations exhausted: stop at the last certified time
        closing = std::max<std::int64_t>(closing, 0);
    }
    out.toi = static_cast<std::uint16_t>(u);
    out.priority = candidate.priority;
    out.target = candidate.target;
    out.role = setup.shape->role;
    out.shape = setup.shape->index;
    out.normal = normal;
    out.point_mm = ToArray(setup.cast_origin + sample.obstacle_point);
    out.separation_mm = sample.separation;
    out.closing_mm = closing;
    return SweepFault::None;
}

[[nodiscard]] SweepFault CastShapes(const SweepShapeSet& shapes,
                                    const SweepMotion& motion,
                                    std::span<const SweepCandidate> candidates,
                                    std::vector<SweepHit>& hits) {
    if (shapes.count > kSweepShapeBudget)
        return SweepFault::ShapeBudget;
    if (motion.window_begin > motion.window_end || motion.window_end > kToiOne) {
        return SweepFault::OutOfRange;
    }
    PairSetup setup;
    setup.cast_origin = FromArray(motion.start.position_mm);
    setup.yaw0 = motion.start.yaw;
    setup.delta = FromArray(motion.delta_mm);
    setup.delta_yaw = motion.delta_yaw;
    setup.begin = motion.window_begin;
    setup.end = motion.window_end;
    if (motion.material_contact)
        setup.gap = -kDistanceSlackMm;
    if (!InRange(setup.delta, kSweepLocalRangeMm / 2)) {
        return SweepFault::OutOfRange;
    }
    for (std::size_t s = 0; s < shapes.count; ++s) {
        setup.shape = &shapes.shapes[s];
        if (setup.shape->box() && (setup.shape->a != setup.shape->b || setup.shape->radius != 0 ||
                                   !ValidSweepBox(setup.shape->half_mm, setup.shape->orientation)))
            return SweepFault::BadShape;
        for (const auto& candidate : candidates) {
            setup.candidate = &candidate;
            bool hit = false;
            SweepHit result;
            if (const auto fault = CastPair(setup, hit, result); fault != SweepFault::None) {
                return fault;
            }
            if (hit) {
                hits.push_back(result);
            }
        }
    }
    std::sort(hits.begin(), hits.end(), HitBefore);
    return SweepFault::None;
}

// ----- rig maths ------------------------------------------------------------------

struct MicroFrame {
    Vec3i p;                                          // micro-units
    std::array<std::int64_t, 4> q{0, 0, 0, kRigUnit}; // x y z w, micro-units
};

[[nodiscard]] Vec3i RotateMicro(const std::array<std::int64_t, 4>& q, const Vec3i& v) {
    const Vec3i u{q[0], q[1], q[2]};
    const Vec3i c = Cross(u, v);
    const Vec3i t{
        RoundDiv(2 * c.x, kRigUnit), RoundDiv(2 * c.y, kRigUnit), RoundDiv(2 * c.z, kRigUnit)};
    const Vec3i c2 = Cross(u, t);
    return {v.x + RoundDiv(q[3] * t.x + c2.x, kRigUnit),
            v.y + RoundDiv(q[3] * t.y + c2.y, kRigUnit),
            v.z + RoundDiv(q[3] * t.z + c2.z, kRigUnit)};
}

[[nodiscard]] std::array<std::int64_t, 4> MultiplyMicro(const std::array<std::int64_t, 4>& a,
                                                        const std::array<std::int64_t, 4>& b) {
    std::array<std::int64_t, 4> r{a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1],
                                  a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0],
                                  a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3],
                                  a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2]};
    for (auto& value : r) {
        value = RoundDiv(value, kRigUnit);
    }
    const auto length = static_cast<std::int64_t>(
        ISqrt(static_cast<std::uint64_t>(r[0] * r[0] + r[1] * r[1] + r[2] * r[2] + r[3] * r[3])));
    if (length > 0) {
        for (auto& value : r) {
            value = RoundDiv(value * kRigUnit, length);
        }
    }
    return r;
}

[[nodiscard]] MicroFrame ToMicro(const QFrame& frame) {
    return {{frame.position.x, frame.position.y, frame.position.z},
            {frame.rotation.x, frame.rotation.y, frame.rotation.z, frame.rotation.w}};
}

[[nodiscard]] MicroFrame Compose(const MicroFrame& a, const MicroFrame& b) {
    return {a.p + RotateMicro(a.q, b.p), MultiplyMicro(a.q, b.q)};
}

[[nodiscard]] Vec3i MicroToMm(const Vec3i& v) {
    return {RoundDiv(v.x, kRigMicroPerMm),
            RoundDiv(v.y, kRigMicroPerMm),
            RoundDiv(v.z, kRigMicroPerMm)};
}

[[nodiscard]] std::int64_t MicroToMmCeil(std::int64_t v) {
    return (v + kRigMicroPerMm - 1) / kRigMicroPerMm;
}

} // namespace

// ----- public functions ---------------------------------------------------------

std::string_view SweepFaultName(SweepFault fault) {
    switch (fault) {
        case SweepFault::None:
            return "none";
        case SweepFault::ArithmeticOverflow:
            return "arithmetic_overflow";
        case SweepFault::CandidateOverflow:
            return "candidate_overflow";
        case SweepFault::CastBudget:
            return "cast_budget";
        case SweepFault::ProbeBudget:
            return "probe_budget";
        case SweepFault::PassBudget:
            return "pass_budget";
        case SweepFault::PairBudget:
            return "pair_budget";
        case SweepFault::ShapeBudget:
            return "shape_budget";
        case SweepFault::OutOfRange:
            return "out_of_range";
        case SweepFault::UnknownGeometry:
            return "unknown_geometry";
        case SweepFault::BadShape:
            return "bad_shape";
    }
    return "unknown";
}

void WorkBudget::begin_tick() {
    for (auto* counter : {&passes, &casts, &probes, &candidates, &pairs}) {
        counter->attempted = 0;
        counter->accepted = 0;
        counter->rejected = 0;
    }
}

bool WorkBudget::take(WorkCounter& counter, std::uint32_t limit, std::uint32_t amount) {
    counter.attempted += amount;
    if (amount > limit || counter.accepted > limit - amount) {
        counter.rejected += amount;
        return false;
    }
    counter.accepted += amount;
    counter.peak = std::max(counter.peak, counter.accepted);
    return true;
}

std::uint64_t ISqrt(std::uint64_t value) {
    std::uint64_t result = 0;
    std::uint64_t bit = std::uint64_t{1} << 62;
    while (bit > value) {
        bit >>= 2;
    }
    while (bit != 0) {
        if (value >= result + bit) {
            value -= result + bit;
            result = (result >> 1) + bit;
        } else {
            result >>= 1;
        }
        bit >>= 2;
    }
    return result;
}

std::int64_t Length(const Vec3i& v) {
    return static_cast<std::int64_t>(ISqrt(static_cast<std::uint64_t>(v.x * v.x) +
                                           static_cast<std::uint64_t>(v.y * v.y) +
                                           static_cast<std::uint64_t>(v.z * v.z)));
}

bool CheckedAdd(std::int64_t a, std::int64_t b, std::int64_t& out) {
    constexpr auto kMax = std::numeric_limits<std::int64_t>::max();
    constexpr auto kMin = std::numeric_limits<std::int64_t>::min();
    if ((b > 0 && a > kMax - b) || (b < 0 && a < kMin - b)) {
        return false;
    }
    out = a + b;
    return true;
}

bool CheckedMul(std::int64_t a, std::int64_t b, std::int64_t& out) {
    constexpr auto kMax = std::numeric_limits<std::int64_t>::max();
    constexpr auto kMin = std::numeric_limits<std::int64_t>::min();
    if (a != 0 && b != 0) {
        const bool overflow =
            a > 0 ? (b > 0 ? a > kMax / b : b < kMin / a) : (b > 0 ? a < kMin / b : b < kMax / a);
        if (overflow) {
            return false;
        }
    }
    out = a * b;
    return true;
}

YawRotation RotationOf(std::int64_t yaw_units) {
    std::int64_t m = yaw_units % kYawUnitsPerTurn;
    if (m < 0) {
        m += kYawUnitsPerTurn;
    }
    const std::int64_t quadrant = m / kQuarterTurn;
    const std::int64_t rest = m % kQuarterTurn;
    const bool mirrored = rest > kEighthTurn;
    const std::int64_t x_units = mirrored ? kQuarterTurn - rest : rest;
    const std::int64_t x = (x_units * kYawToRadQ46) >> 16; // Q30 radians, <= pi/4
    const std::int64_t x2 = RoundShift(x * x, 30);
    std::int64_t sin_t = kQ30One;
    for (const std::int64_t k : {110, 72, 42, 20, 6}) {
        sin_t = kQ30One - RoundDiv(RoundShift(x2 * sin_t, 30), k);
    }
    std::int64_t cos_t = kQ30One;
    for (const std::int64_t k : {90, 56, 30, 12, 2}) {
        cos_t = kQ30One - RoundDiv(RoundShift(x2 * cos_t, 30), k);
    }
    std::int64_t s0 = RoundShift(x * sin_t, 30);
    std::int64_t c0 = cos_t;
    if (mirrored) {
        std::swap(s0, c0);
    }
    switch (quadrant) {
        case 0:
            return {c0, s0};
        case 1:
            return {-s0, c0};
        case 2:
            return {-c0, -s0};
        default:
            return {s0, -c0};
    }
}

Vec3i RotateYaw(const YawRotation& r, const Vec3i& local) {
    return {RoundShift(r.c * local.x + r.s * local.z, 30),
            local.y,
            RoundShift(-r.s * local.x + r.c * local.z, 30)};
}

Vec3i UnrotateYaw(const YawRotation& r, const Vec3i& world) {
    return {RoundShift(r.c * world.x - r.s * world.z, 30),
            world.y,
            RoundShift(r.s * world.x + r.c * world.z, 30)};
}

std::array<std::int16_t, 3> NormalQ15(const Vec3i& v) {
    const Vec3i n = NormalQ30(v);
    return {
        static_cast<std::int16_t>(std::clamp<std::int64_t>(RoundShift(n.x, 15), -kQ15One, kQ15One)),
        static_cast<std::int16_t>(std::clamp<std::int64_t>(RoundShift(n.y, 15), -kQ15One, kQ15One)),
        static_cast<std::int16_t>(
            std::clamp<std::int64_t>(RoundShift(n.z, 15), -kQ15One, kQ15One))};
}

std::int64_t ArcBoundMm(std::int64_t yaw_units, std::int64_t radius_mm) {
    const std::int64_t turn = std::min<std::int64_t>(Abs(yaw_units), std::int64_t{1} << 20);
    const std::int64_t radius = std::clamp<std::int64_t>(radius_mm, 0, std::int64_t{1} << 20);
    constexpr std::int64_t kE9 = 1'000'000'000;
    return (turn * radius * kYawToRadCeilE9 + kE9 - 1) / kE9;
}

bool MetresToMm(float metres, std::int64_t limit, std::int64_t& out) {
    if (!std::isfinite(metres)) {
        return false;
    }
    const double mm = static_cast<double>(metres) * 1000.0;
    if (!(std::fabs(mm) <= static_cast<double>(limit))) {
        return false;
    }
    out = std::llround(mm);
    return true;
}

std::int32_t RadiansToYaw(float radians) {
    if (!std::isfinite(radians)) {
        return 0;
    }
    constexpr double kUnitsPerRadian = 46080.0 / 3.14159265358979323846;
    const double units = std::fmod(static_cast<double>(radians) * kUnitsPerRadian,
                                   static_cast<double>(kYawUnitsPerTurn));
    auto rounded = std::llround(units) % kYawUnitsPerTurn;
    if (rounded < 0) {
        rounded += kYawUnitsPerTurn;
    }
    return static_cast<std::int32_t>(rounded);
}

bool ValidSweepBox(Vec3i half, QQuat orientation) {
    if (half.x <= 0 || half.y <= 0 || half.z <= 0 || !InRange(half, kSweepLocalRangeMm))
        return false;
    std::int64_t sum = 0;
    for (const std::int64_t component :
         {orientation.x, orientation.y, orientation.z, orientation.w}) {
        if (Abs(component) > kRigUnit)
            return false;
        sum += component * component;
    }
    return Abs(static_cast<std::int64_t>(ISqrt(static_cast<std::uint64_t>(sum))) - kRigUnit) <= 10;
}

Vec3i ShapeExtent(const SweepShape& shape) {
    if (shape.box())
        return BoxExtent(BoxAt({}, shape.half_mm, shape.orientation, {}));
    return {shape.radius, shape.radius, shape.radius};
}

SweepFault CompileShapeSet(const RigGeometry& rig, std::size_t stance, SweepShapeSet& out) {
    out = {};
    if (stance >= rig.stances.size()) {
        return SweepFault::BadShape;
    }
    std::vector<MicroFrame> world(rig.roles.size());
    for (std::size_t i = 0; i < rig.roles.size(); ++i) {
        const auto& role = rig.roles[i];
        if (role.parent >= static_cast<std::int16_t>(i)) {
            return SweepFault::BadShape;
        }
        world[i] = role.parent < 0
                       ? ToMicro(role.local)
                       : Compose(world[static_cast<std::size_t>(role.parent)], ToMicro(role.local));
    }
    for (const auto& shape : rig.stances[stance].shapes) {
        if (shape.sensor) {
            continue;
        }
        if (shape.role >= world.size()) {
            return SweepFault::BadShape;
        }
        if (out.count >= kSweepShapeBudget) {
            out = {};
            return SweepFault::ShapeBudget;
        }
        const auto frame = Compose(world[shape.role], ToMicro(shape.local));
        const Vec3i d{shape.dimensions.x, shape.dimensions.y, shape.dimensions.z};
        Vec3i axis{};
        std::int64_t radius = 0;
        switch (shape.kind) {
            case ShapeKind::Capsule:
                axis = {0, d.y, 0};
                radius = d.x;
                break;
            case ShapeKind::Sphere:
                radius = d.x;
                break;
            case ShapeKind::Box: {
                auto& box = out.shapes[out.count];
                box.role = shape.role;
                box.index = static_cast<std::uint8_t>(out.count);
                box.a = box.b = MicroToMm(frame.p);
                box.half_mm = {MicroToMmCeil(d.x), MicroToMmCeil(d.y), MicroToMmCeil(d.z)};
                box.orientation = {static_cast<std::int32_t>(frame.q[0]),
                                   static_cast<std::int32_t>(frame.q[1]),
                                   static_cast<std::int32_t>(frame.q[2]),
                                   static_cast<std::int32_t>(frame.q[3])};
                if (!ValidSweepBox(box.half_mm, box.orientation)) {
                    out = {};
                    return SweepFault::BadShape;
                }
                ++out.count;
                continue;
            }
        }
        if (radius <= 0) {
            out = {};
            return SweepFault::BadShape;
        }
        const Vec3i rotated = RotateMicro(frame.q, axis);
        auto& compiled = out.shapes[out.count];
        compiled.role = shape.role;
        compiled.index = static_cast<std::uint8_t>(out.count);
        compiled.a = MicroToMm(frame.p - rotated);
        compiled.b = MicroToMm(frame.p + rotated);
        compiled.radius = MicroToMmCeil(radius);
        ++out.count;
    }
    return out.count == 0 ? SweepFault::BadShape : SweepFault::None;
}

std::strong_ordering CompareKeys(const BodyKey& a, const BodyKey& b) {
    return std::tuple{static_cast<std::uint8_t>(a.kind), a.id, a.generation} <=>
           std::tuple{static_cast<std::uint8_t>(b.kind), b.id, b.generation};
}

std::strong_ordering CompareTargets(const SweepTarget& a, const SweepTarget& b) {
    if (const auto c = static_cast<std::uint8_t>(a.kind) <=> static_cast<std::uint8_t>(b.kind);
        c != 0) {
        return c;
    }
    if (const auto c = a.geometry <=> b.geometry; c != 0) {
        return c;
    }
    if (const auto c = CompareKeys(a.body, b.body); c != 0) {
        return c;
    }
    return std::tuple{a.role, a.shape} <=> std::tuple{b.role, b.shape};
}

bool HitBefore(const SweepHit& a, const SweepHit& b) {
    if (a.toi != b.toi) {
        return a.toi < b.toi;
    }
    if (a.priority != b.priority) {
        return a.priority < b.priority;
    }
    if (const auto c = CompareTargets(a.target, b.target); c != 0) {
        return c < 0;
    }
    return std::tuple{a.role, a.shape} < std::tuple{b.role, b.shape};
}

SweepFault AddCandidate(CandidateSet& set, const SweepCandidate& candidate, WorkBudget& budget) {
    if (set.fault != SweepFault::None) {
        return set.fault;
    }
    if (set.count >= set.items.size() ||
        !WorkBudget::take(budget.candidates, kSweepCandidateBudget)) {
        set.fault = SweepFault::CandidateOverflow;
        set.count = 0; // refuse the whole set: no unordered truncation
        return set.fault;
    }
    set.items[set.count++] = candidate;
    return SweepFault::None;
}

void FinalizeCandidates(CandidateSet& set) {
    const auto first = set.items.begin();
    const auto last = first + static_cast<std::ptrdiff_t>(set.count);
    std::sort(first, last, [](const SweepCandidate& a, const SweepCandidate& b) {
        return CompareTargets(a.target, b.target) < 0;
    });
    const auto end = std::unique(first, last, [](const SweepCandidate& a, const SweepCandidate& b) {
        return CompareTargets(a.target, b.target) == 0;
    });
    set.count = static_cast<std::size_t>(end - first);
}

SweepFault BoxCandidate(const SolidDescriptor& solid, SweepCandidate& out) {
    out = {};
    out.kind = CandidateKind::Box;
    out.priority = Obstruction::Solid;
    out.target.kind = CandidateKind::Box;
    out.target.geometry = detail::SolidId(solid.key, 0);
    std::array<std::int64_t, 3> half{};
    for (int axis = 0; axis < 3; ++axis) {
        if (!MetresToMm(
                solid.center[axis], kWorldRangeMm, out.origin_mm[static_cast<std::size_t>(axis)])) {
            return SweepFault::OutOfRange;
        }
        const float extent = solid.half_extents[axis];
        if (!std::isfinite(extent) || extent <= 0.0f ||
            static_cast<double>(extent) * 1000.0 > static_cast<double>(kSweepBoxRangeMm)) {
            return SweepFault::OutOfRange;
        }
        half[static_cast<std::size_t>(axis)] =
            static_cast<std::int64_t>(std::ceil(static_cast<double>(extent) * 1000.0)) + 1;
        const double per_tick = static_cast<double>(solid.velocity[axis]) * 1000.0 / kTickDivisor;
        if (!std::isfinite(per_tick) ||
            std::fabs(per_tick) > static_cast<double>(kSweepLocalRangeMm / 4)) {
            return SweepFault::OutOfRange;
        }
        out.delta_mm[static_cast<std::size_t>(axis)] =
            static_cast<std::int32_t>(std::llround(per_tick));
    }
    out.half_mm = {half[0], half[1], half[2]};
    out.yaw = RadiansToYaw(solid.yaw);
    constexpr double kUnitsPerRadian = 46080.0 / 3.14159265358979323846;
    const double turn = static_cast<double>(solid.yaw_rate) * kUnitsPerRadian / kTickDivisor;
    if (!std::isfinite(turn) || std::fabs(turn) > static_cast<double>(kYawUnitsPerTurn)) {
        return SweepFault::OutOfRange;
    }
    out.delta_yaw = static_cast<std::int32_t>(std::llround(turn));
    return SweepFault::None;
}

SweepFault TriangleCandidate(const Triangle& triangle, SweepCandidate& out) {
    out = {};
    out.kind = CandidateKind::Triangle;
    out.priority =
        triangle.id.kind == GeometryKind::TerrainFace ? Obstruction::Terrain : Obstruction::Solid;
    out.target.kind = CandidateKind::Triangle;
    out.target.geometry = triangle.id;
    std::array<Vec3i, 3> v{};
    const std::array<const glm::vec3*, 3> source{&triangle.a, &triangle.b, &triangle.c};
    for (std::size_t i = 0; i < 3; ++i) {
        std::array<std::int64_t, 3> mm{};
        for (int axis = 0; axis < 3; ++axis) {
            if (!MetresToMm(
                    (*source[i])[axis], kWorldRangeMm, mm[static_cast<std::size_t>(axis)])) {
                return SweepFault::OutOfRange;
            }
        }
        v[i] = {mm[0], mm[1], mm[2]};
    }
    out.origin_mm = ToArray(v[0]);
    out.p = v[1] - v[0];
    out.q = v[2] - v[0];
    if (!InRange(out.p, kSweepLocalRangeMm) || !InRange(out.q, kSweepLocalRangeMm)) {
        return SweepFault::OutOfRange;
    }
    return SweepFault::None;
}

bool BodyBoundsOverlap(const SweepShapeSet& a,
                       const SweepPose& at,
                       const SweepShapeSet& b,
                       const SweepPose& other,
                       std::int64_t margin_mm) {
    const auto bounds = [](const SweepShapeSet& shapes, const SweepPose& pose) {
        Bounds result;
        for (std::size_t i = 0; i < shapes.count; ++i) {
            const auto box =
                ShapeBounds(shapes.shapes[i], FromArray(pose.position_mm), pose.yaw, {}, 0);
            result.add(box.lo);
            result.add(box.hi);
        }
        return result;
    };
    if (!a.count || !b.count || a.count > kSweepShapeBudget || b.count > kSweepShapeBudget)
        return true; // Let the caller report the invalid shape set.
    auto query = bounds(a, at);
    query.grow(margin_mm);
    return query.overlaps(bounds(b, other));
}

SweepFault BodyCandidates(const BodyKey& key,
                          const SweepShapeSet& shapes,
                          const std::array<std::int64_t, 3>& origin_mm,
                          std::int32_t yaw,
                          const std::array<std::int32_t, 3>& delta_mm,
                          std::int32_t delta_yaw,
                          CandidateSet& set,
                          WorkBudget& budget) {
    if (shapes.count > kSweepShapeBudget)
        return SweepFault::ShapeBudget;
    for (std::size_t i = 0; i < shapes.count; ++i) {
        const auto& shape = shapes.shapes[i];
        SweepCandidate candidate;
        candidate.kind = CandidateKind::BodyShape;
        candidate.priority = Obstruction::Body;
        candidate.target = {.kind = CandidateKind::BodyShape,
                            .geometry = {},
                            .body = key,
                            .role = shape.role,
                            .shape = shape.index};
        candidate.origin_mm = origin_mm;
        candidate.yaw = yaw;
        candidate.p = shape.a;
        candidate.q = shape.b;
        candidate.radius = shape.radius;
        candidate.half_mm = shape.half_mm;
        candidate.orientation = shape.orientation;
        candidate.delta_mm = delta_mm;
        candidate.delta_yaw = delta_yaw;
        if (const auto fault = AddCandidate(set, candidate, budget); fault != SweepFault::None) {
            return fault;
        }
    }
    return SweepFault::None;
}

SweepFault CandidatesFromGather(const PreparedCollisionView& view,
                                const GeometryGather& gather,
                                CandidateSet& set,
                                WorkBudget& budget) {
    if (set.fault != SweepFault::None) {
        return set.fault;
    }
    if (gather.blocked()) {
        set.fault = SweepFault::UnknownGeometry;
        set.count = 0;
        return set.fault;
    }
    for (const auto& triangle : gather.triangles) {
        if (triangle.id.kind != GeometryKind::TerrainFace) {
            continue; // explicit solids sweep as analytic boxes below
        }
        SweepCandidate candidate;
        if (const auto fault = TriangleCandidate(triangle, candidate); fault != SweepFault::None) {
            set.fault = fault;
            set.count = 0;
            return fault;
        }
        if (const auto fault = AddCandidate(set, candidate, budget); fault != SweepFault::None) {
            return fault;
        }
    }
    for (std::size_t i = 0; i < view.solid_count; ++i) {
        const auto& solid = view.solids[i];
        const auto id = detail::SolidId(solid.key, 0);
        const auto found = std::lower_bound(
            gather.solid_faces.begin(),
            gather.solid_faces.end(),
            id,
            [](const SolidFace& face, const GeometryId& key) { return face.id < key; });
        const bool touched = found != gather.solid_faces.end() && found->id == id;
        if (!touched) {
            continue;
        }
        SweepCandidate candidate;
        if (const auto fault = BoxCandidate(solid, candidate); fault != SweepFault::None) {
            set.fault = fault;
            set.count = 0;
            return fault;
        }
        if (const auto fault = AddCandidate(set, candidate, budget); fault != SweepFault::None) {
            return fault;
        }
    }
    FinalizeCandidates(set);
    return SweepFault::None;
}

SweepFault GatherCandidates(const PreparedCollisionView& view,
                            const GatherBox& box,
                            CandidateSet& set,
                            WorkBudget& budget) {
    // Solids move during the tick: widen the gather by each solid's travel so
    // a solid that enters the swept box is still a candidate.
    GatherBox widened = box;
    for (std::size_t i = 0; i < view.solid_count; ++i) {
        const auto& solid = view.solids[i];
        const float travel = glm::length(solid.velocity) / static_cast<float>(kTickDivisor) +
                             std::abs(solid.yaw_rate) / static_cast<float>(kTickDivisor) *
                                 glm::length(solid.half_extents);
        if (std::isfinite(travel)) {
            widened.min -= glm::vec3(travel);
            widened.max += glm::vec3(travel);
        }
    }
    GeometryGather gather;
    GatherGeometry(view, widened, gather);
    return CandidatesFromGather(view, gather, set, budget);
}

SweepFault RelativeCast(const SweepShapeSet& shapes,
                        const SweepMotion& motion,
                        std::span<const SweepCandidate> candidates,
                        WorkBudget& budget,
                        CastResult& out) {
    out.hits.clear();
    out.fault = SweepFault::None;
    if (!WorkBudget::take(budget.casts, kSweepCastBudget)) {
        out.fault = SweepFault::CastBudget;
        return out.fault;
    }
    out.fault = CastShapes(shapes, motion, candidates, out.hits);
    if (out.fault != SweepFault::None) {
        out.hits.clear();
    }
    return out.fault;
}

std::int64_t Separation(const SweepShapeSet& shapes,
                        const SweepPose& pose,
                        std::span<const SweepCandidate> candidates,
                        std::uint32_t tick_at,
                        SweepFault& fault) {
    fault = SweepFault::None;
    if (shapes.count > kSweepShapeBudget) {
        fault = SweepFault::ShapeBudget;
        return 0;
    }
    std::int64_t best = std::numeric_limits<std::int64_t>::max();
    PairSetup setup;
    setup.cast_origin = FromArray(pose.position_mm);
    setup.yaw0 = pose.yaw;
    setup.begin = tick_at;
    setup.end = tick_at;
    constexpr std::int64_t kReach = 256;
    for (std::size_t s = 0; s < shapes.count; ++s) {
        setup.shape = &shapes.shapes[s];
        auto body = ShapeBounds(*setup.shape, {}, pose.yaw, {}, 0);
        body.grow(kReach);
        for (const auto& candidate : candidates) {
            setup.candidate = &candidate;
            Bounds obstacle;
            if (const auto f =
                    CandidateBounds(candidate, setup.cast_origin, tick_at, tick_at, obstacle);
                f != SweepFault::None) {
                fault = f;
                return std::numeric_limits<std::int64_t>::min();
            }
            if (!body.overlaps(obstacle)) {
                continue;
            }
            PairSample sample;
            if (const auto f = SamplePair(setup, 0, sample); f != SweepFault::None) {
                fault = f;
                return std::numeric_limits<std::int64_t>::min();
            }
            best = std::min(best, sample.separation);
        }
    }
    return best;
}

SweepFault ProbeDown(std::span<const SweepCandidate> candidates,
                     std::int64_t x_mm,
                     std::int64_t z_mm,
                     std::int64_t top_mm,
                     std::int64_t bottom_mm,
                     std::uint32_t tick_at,
                     WorkBudget& budget,
                     ProbeHit& out) {
    out = {};
    if (!WorkBudget::take(budget.probes, kSweepProbeBudget)) {
        return SweepFault::ProbeBudget;
    }
    const Vec3i origin{x_mm, top_mm, z_mm};
    for (const auto& candidate : candidates) {
        Placed placed;
        if (candidate.kind == CandidateKind::BodyShape) {
            continue;
        }
        if (const auto fault = Place(candidate, origin, tick_at, placed);
            fault != SweepFault::None) {
            if (fault == SweepFault::OutOfRange) {
                continue; // far geometry cannot lie under the probe
            }
            return fault;
        }
        std::int64_t y = 0;
        std::array<std::int16_t, 3> normal{};
        if (candidate.kind == CandidateKind::Triangle) {
            const Vec3i n = Cross(placed.b - placed.a, placed.c - placed.a);
            if (n.y <= 0) {
                continue; // vertical or downward face
            }
            // The probe at local (0, *, 0) inside the XZ projection.
            const auto edge = [](const Vec3i& p0, const Vec3i& p1) {
                return (p1.x - p0.x) * (0 - p0.z) - (p1.z - p0.z) * (0 - p0.x);
            };
            const std::int64_t e0 = edge(placed.a, placed.b);
            const std::int64_t e1 = edge(placed.b, placed.c);
            const std::int64_t e2 = edge(placed.c, placed.a);
            const bool inside = (e0 >= 0 && e1 >= 0 && e2 >= 0) || (e0 <= 0 && e1 <= 0 && e2 <= 0);
            if (!inside) {
                continue;
            }
            y = placed.a.y - RoundDiv(n.x * (0 - placed.a.x) + n.z * (0 - placed.a.z), n.y);
            normal = NormalQ15(n);
        } else {
            const Vec3i local = UnrotateYaw(placed.rotation, Vec3i{0, 0, 0} - placed.pivot);
            if (Abs(local.x) > placed.box.half.x || Abs(local.z) > placed.box.half.z) {
                continue;
            }
            y = placed.pivot.y + placed.box.half.y;
            normal = {0, static_cast<std::int16_t>(kQ15One), 0};
        }
        const std::int64_t world_y = top_mm + y;
        if (world_y > top_mm || world_y < bottom_mm) {
            continue;
        }
        const bool higher =
            !out.hit || world_y > out.y_mm ||
            (world_y == out.y_mm && CompareTargets(candidate.target, out.target) < 0);
        if (!higher) {
            continue;
        }
        const auto pose = PoseAt(candidate, tick_at);
        out.hit = true;
        out.y_mm = world_y;
        out.normal = normal;
        out.target = candidate.target;
        out.delta_mm = candidate.delta_mm;
        out.delta_yaw = candidate.delta_yaw;
        out.origin_mm = ToArray(pose.origin);
        out.yaw = static_cast<std::int32_t>(pose.yaw);
    }
    return SweepFault::None;
}

SweepFault ResolveBodyPairs(std::span<const SweepBody> bodies,
                            WorkBudget& budget,
                            PairResolution& out,
                            bool material_contact) {
    return ResolveBodyPairs(bodies, budget, out, material_contact, {});
}

SweepFault ResolveBodyPairs(std::span<const SweepBody> bodies,
                            WorkBudget& budget,
                            PairResolution& out,
                            bool material_contact,
                            std::span<const std::uint8_t> frozen) {
    out = {};
    std::vector<const SweepBody*> order;
    order.reserve(bodies.size());
    for (const auto& body : bodies) {
        order.push_back(&body);
    }
    std::sort(order.begin(), order.end(), [](const SweepBody* a, const SweepBody* b) {
        return CompareKeys(a->key, b->key) < 0;
    });
    // Whole-body swept bounds in world mm.
    std::vector<Bounds> bounds(order.size());
    for (std::size_t i = 0; i < order.size(); ++i) {
        const auto& body = *order[i];
        if (body.shapes.count > kSweepShapeBudget) {
            out.fault = SweepFault::ShapeBudget;
            out.faulted.push_back(static_cast<std::size_t>(order[i] - bodies.data()));
            return out.fault;
        }
        const Vec3i start = FromArray(body.start.position_mm);
        for (std::size_t s = 0; s < body.shapes.count; ++s) {
            const auto shape = ShapeBounds(body.shapes.shapes[s],
                                           start,
                                           body.start.yaw,
                                           FromArray(body.delta_mm),
                                           body.delta_yaw);
            bounds[i].add(shape.lo);
            bounds[i].add(shape.hi);
        }
        bounds[i].grow(kContactGapMm + kDistanceSlackMm + 2);
    }
    for (std::size_t i = 0; i < order.size(); ++i) {
        for (std::size_t j = i + 1; j < order.size(); ++j) {
            if (CompareKeys(order[i]->key, order[j]->key) == 0 || !bounds[i].overlaps(bounds[j])) {
                continue;
            }
            const auto fixed = [&](std::size_t k) {
                const auto at = static_cast<std::size_t>(order[k] - bodies.data());
                return at < frozen.size() && frozen[at] != 0;
            };
            if (fixed(i) && fixed(j)) {
                continue; // neither path can change: nothing to resolve
            }
            const auto blame = [&](std::size_t k) {
                out.faulted.push_back(static_cast<std::size_t>(order[k] - bodies.data()));
            };
            if (!WorkBudget::take(budget.pairs, kSweepPairBudget)) {
                out.fault = SweepFault::PairBudget;
                // A crowd: every body that overlaps another and can still be
                // changed. Listed without spending budget, in key order.
                for (std::size_t a = 0; a < order.size(); ++a) {
                    for (std::size_t b = a + 1; b < order.size(); ++b) {
                        if (CompareKeys(order[a]->key, order[b]->key) != 0 &&
                            bounds[a].overlaps(bounds[b]) && !(fixed(a) && fixed(b))) {
                            for (const std::size_t k : {a, b}) {
                                const auto at = static_cast<std::size_t>(order[k] - bodies.data());
                                if (std::find(out.faulted.begin(), out.faulted.end(), at) ==
                                    out.faulted.end())
                                    out.faulted.push_back(at);
                            }
                        }
                    }
                }
                std::sort(out.faulted.begin(), out.faulted.end());
                break;
            }
            ++out.pairs_tested;
            const auto& first = *order[i];
            const auto& second = *order[j];
            CandidateSet others;
            WorkBudget scratch;
            if (const auto fault = BodyCandidates(second.key,
                                                  second.shapes,
                                                  second.start.position_mm,
                                                  second.start.yaw,
                                                  second.delta_mm,
                                                  second.delta_yaw,
                                                  others,
                                                  scratch);
                fault != SweepFault::None) {
                out.fault = fault;
                blame(j);
                break;
            }
            SweepMotion motion;
            motion.material_contact = material_contact;
            motion.start = first.start;
            motion.delta_mm = first.delta_mm;
            motion.delta_yaw = first.delta_yaw;
            std::vector<SweepHit> hits;
            if (const auto fault = CastShapes(first.shapes, motion, others.view(), hits);
                fault != SweepFault::None) {
                out.fault = fault;
                blame(i);
                blame(j);
                std::sort(out.faulted.begin(), out.faulted.end());
                break;
            }
            if (!material_contact || !hits.empty())
                out.neighbours.emplace_back(i, j);
            for (const auto& hit : hits) {
                out.contacts.push_back({first.key, second.key, hit});
            }
        }
        if (out.fault != SweepFault::None) {
            break;
        }
    }
    std::sort(out.contacts.begin(), out.contacts.end(), PairBefore);
    return out.fault;
}

bool PairBefore(const PairContact& a, const PairContact& b) {
    if (a.hit.toi != b.hit.toi) {
        return a.hit.toi < b.hit.toi;
    }
    if (const auto c = CompareKeys(a.first, b.first); c != 0) {
        return c < 0;
    }
    if (const auto c = CompareKeys(a.second, b.second); c != 0) {
        return c < 0;
    }
    return HitBefore(a.hit, b.hit);
}

} // namespace luminumbra::body
