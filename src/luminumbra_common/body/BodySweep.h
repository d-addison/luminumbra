#pragma once

// Continuous body sweeps in fixed arithmetic.
//
// Engine values only: no Jolt, ECS or client types appear here. A body is a
// small set of capsules and oriented boxes in its own frame (yawed about +Y at the body origin).
// Obstacles are candidates in integer millimetres: terrain triangles taken
// from a frozen PreparedCollisionView, explicit solids as analytic yawed boxes
// with their per-tick motion, and other bodies' shapes. RelativeCast advances
// every (shape, candidate) pair conservatively over the cast window, so a thin
// wall or a corner swept by a rotating secondary shape stops the body even
// when both end poses are clear.
//
// Every quantity is an integer: positions int64 mm, yaw in 1/256 degree,
// rotations Q30, normals Q15 and times of impact u16 fractions of the cast
// window rounded earlier. Hits order by (toi, obstruction priority, typed
// target, own role, own shape), so equal inputs give equal bits on every host
// and in every registration, storage or body order.
//
// Work is bounded per body per tick by WorkBudget. Exceeding a budget refuses
// the work with a typed fault; nothing is silently truncated.

#include "BodyState.h"
#include "CollisionView.h"
#include "RigGeometry.h"

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

namespace luminumbra::body {

// ----- limits ---------------------------------------------------------------

// Per full body per tick, across every caller (motion, posture, traversal).
inline constexpr std::uint32_t kSweepPassBudget = 4;
inline constexpr std::uint32_t kSweepCastBudget = 64;
inline constexpr std::uint32_t kSweepProbeBudget = 16;
inline constexpr std::uint32_t kSweepCandidateBudget = 128;
inline constexpr std::uint32_t kSweepPairBudget = 64;
inline constexpr std::size_t kSweepShapeBudget = kMaxRigStructuralShapes;

// Points and triangle vertices must lie within this distance of the cast
// origin on every axis; that keeps every product of the narrow phase inside
// int64 without wide intermediates. Farther geometry is refused, not clipped.
inline constexpr std::int64_t kSweepLocalRangeMm = std::int64_t{1} << 16;
// Box centres and half extents may be larger (a long wall); their maths only
// needs a rotation product.
inline constexpr std::int64_t kSweepBoxRangeMm = std::int64_t{1} << 30;
// World coordinates accepted anywhere in a sweep: about 1.1e9 km.
inline constexpr std::int64_t kSweepWorldRangeMm = std::int64_t{1} << 40;

// The time axis of a cast or a tick: [0, kToiOne]. A reported toi is the
// earliest certified fraction, rounded towards the start.
inline constexpr std::uint32_t kToiOne = 65536;

// Separation at which an approaching pair counts as touching.
inline constexpr std::int64_t kContactGapMm = 2;
// Every narrow-phase distance is lowered by this much, which covers rounding
// of closest points, square roots and the segment search, so a computed
// separation never exceeds the true one.
inline constexpr std::int64_t kDistanceSlackMm = 6;
// A resting body counts as obstructed by another shape only when its computed
// separation is below this. A cast stops one contact gap short, and the computed
// distance is lowered by the slack, so a body that came to rest against a shape
// is never obstructed by it.
inline constexpr std::int64_t kObstructedGapMm = -kDistanceSlackMm - kContactGapMm;
// Conservative advancement steps per pair before the cast stops at the last
// certified time with a hit.
inline constexpr int kAdvanceIterations = 24;

inline constexpr std::int32_t kQ15One = 32767;
inline constexpr std::int64_t kQ30One = std::int64_t{1} << 30;

// ----- faults and work accounting --------------------------------------------

enum class SweepFault : std::uint8_t {
    None,
    ArithmeticOverflow, // a checked product or sum left its range
    CandidateOverflow,  // more than kSweepCandidateBudget candidates
    CastBudget,         // more than kSweepCastBudget world casts
    ProbeBudget,        // more than kSweepProbeBudget environment probes
    PassBudget,         // more than kSweepPassBudget motion passes
    PairBudget,         // more than kSweepPairBudget neighbour pairs
    ShapeBudget,        // more than kSweepShapeBudget structural shapes
    OutOfRange,         // geometry beyond the fixed-point range of the cast
    UnknownGeometry,    // the gather was refused, truncated or left admitted space
    BadShape,           // a stance or shape that cannot be compiled
};

[[nodiscard]] std::string_view SweepFaultName(SweepFault fault);

struct WorkCounter {
    std::uint32_t attempted = 0;
    std::uint32_t accepted = 0;
    std::uint32_t rejected = 0;
    std::uint32_t peak = 0; // largest `accepted` seen across ticks
    friend bool operator==(const WorkCounter&, const WorkCounter&) = default;
};

// One body's work for one tick. begin_tick clears the per-tick counts and
// keeps the peaks.
struct WorkBudget {
    WorkCounter passes;
    WorkCounter casts;
    WorkCounter probes;
    WorkCounter candidates;
    WorkCounter pairs;

    void begin_tick();
    // Accepts `amount` units if the counter stays within `limit`; otherwise
    // accepts nothing and counts the attempt as rejected.
    [[nodiscard]] static bool
    take(WorkCounter& counter, std::uint32_t limit, std::uint32_t amount = 1);
    friend bool operator==(const WorkBudget&, const WorkBudget&) = default;
};

// ----- fixed-point maths -------------------------------------------------------

struct Vec3i {
    std::int64_t x = 0;
    std::int64_t y = 0;
    std::int64_t z = 0;
    friend constexpr bool operator==(const Vec3i&, const Vec3i&) = default;
};

[[nodiscard]] constexpr Vec3i operator+(const Vec3i& a, const Vec3i& b) {
    return {a.x + b.x, a.y + b.y, a.z + b.z};
}
[[nodiscard]] constexpr Vec3i operator-(const Vec3i& a, const Vec3i& b) {
    return {a.x - b.x, a.y - b.y, a.z - b.z};
}
[[nodiscard]] constexpr std::int64_t Dot(const Vec3i& a, const Vec3i& b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}
[[nodiscard]] constexpr Vec3i Cross(const Vec3i& a, const Vec3i& b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

// Division rounded to nearest, halfway away from zero. `den` must be positive.
[[nodiscard]] constexpr std::int64_t RoundDiv(std::int64_t num, std::int64_t den) {
    return num >= 0 ? (num + den / 2) / den : -((-num + den / 2) / den);
}
// Arithmetic right shift rounded to nearest, halfway away from zero.
[[nodiscard]] constexpr std::int64_t RoundShift(std::int64_t value, int bits) {
    const std::int64_t half = std::int64_t{1} << (bits - 1);
    return value >= 0 ? (value + half) >> bits : -((-value + half) >> bits);
}
// `delta` scaled by a fraction of kToiOne, rounded to nearest: the pose a
// cast certifies at that fraction.
[[nodiscard]] constexpr std::int64_t AtFraction(std::int64_t delta, std::uint32_t fraction) {
    return RoundDiv(delta * static_cast<std::int64_t>(fraction), kToiOne);
}
// Floor of the square root.
[[nodiscard]] std::uint64_t ISqrt(std::uint64_t value);
// Euclidean length of a vector whose components are below 2^31, floored.
[[nodiscard]] std::int64_t Length(const Vec3i& v);

[[nodiscard]] bool CheckedAdd(std::int64_t a, std::int64_t b, std::int64_t& out);
[[nodiscard]] bool CheckedMul(std::int64_t a, std::int64_t b, std::int64_t& out);

// cos and sin of a yaw in 1/256 degree, Q30.
struct YawRotation {
    std::int64_t c = kQ30One;
    std::int64_t s = 0;
    friend constexpr bool operator==(const YawRotation&, const YawRotation&) = default;
};

[[nodiscard]] YawRotation RotationOf(std::int64_t yaw_units);
// Body or box frame to world, the convention of CollisionView's FrameOf:
// local +X maps to (c, 0, -s) and local +Z to (s, 0, c).
[[nodiscard]] Vec3i RotateYaw(const YawRotation& rotation, const Vec3i& local);
[[nodiscard]] Vec3i UnrotateYaw(const YawRotation& rotation, const Vec3i& world);
// Unit vector in Q15; zero stays zero.
[[nodiscard]] std::array<std::int16_t, 3> NormalQ15(const Vec3i& v);
// Upper bound of the arc length of radius `radius_mm` swept by `yaw_units`.
[[nodiscard]] std::int64_t ArcBoundMm(std::int64_t yaw_units, std::int64_t radius_mm);

// Metres to millimetres, rounded halfway away from zero; false when not finite
// or beyond `limit`.
[[nodiscard]] bool MetresToMm(float metres, std::int64_t limit, std::int64_t& out);
// Radians to yaw units, rounded, reduced to [0, kYawUnitsPerTurn).
[[nodiscard]] std::int32_t RadiansToYaw(float radians);

// ----- body shapes -------------------------------------------------------------

// Capsules have segment ends a,b and a radius. For a box a == b is the
// centre, radius is zero and the local axes include the complete rig rotation.
struct SweepShape {
    std::uint16_t role = 0; // RigShape::role
    std::uint8_t index = 0; // position in the compiled set
    Vec3i a{};              // segment ends, mm, body frame
    Vec3i b{};
    std::int64_t radius = 0; // mm
    Vec3i half_mm{};
    QQuat orientation{};
    [[nodiscard]] bool box() const {
        return half_mm != Vec3i{};
    }
    friend constexpr bool operator==(const SweepShape&, const SweepShape&) = default;
};

// Body-frame extents about a segment end or box centre.
[[nodiscard]] Vec3i ShapeExtent(const SweepShape& shape);
[[nodiscard]] bool ValidSweepBox(Vec3i half, QQuat orientation);

struct SweepShapeSet {
    std::size_t count = 0;
    std::array<SweepShape, kSweepShapeBudget> shapes{};
    friend constexpr bool operator==(const SweepShapeSet&, const SweepShapeSet&) = default;
};

// Compiles the structural (non-sensor) shapes of `stance` from the rig's rest
// frames with integer quaternion maths. A capsule's segment spans its half
// height along the shape's local +Y. Boxes retain their oriented faces.
// More than kSweepShapeBudget structural shapes is ShapeBudget.
[[nodiscard]] SweepFault
CompileShapeSet(const RigGeometry& rig, std::size_t stance, SweepShapeSet& out);

// ----- candidates --------------------------------------------------------------

enum class CandidateKind : std::uint8_t {
    Triangle = 1,  // a static terrain face
    Box = 2,       // an explicit solid, moving by its descriptor
    BodyShape = 3, // one shape of another body
};

// Obstruction priority: lower values win ties at equal toi.
enum class Obstruction : std::uint8_t {
    Terrain = 0,
    Solid = 1,
    Body = 2,
};

// A kinematic obstacle has no rig or owner to carry a supported body across ticks.
// This role is outside the range of compiled rig frames.
inline constexpr std::uint16_t kObstacleRole = UINT16_MAX;

// What a hit names. Comparison order: kind, geometry, body, role, shape.
struct SweepTarget {
    CandidateKind kind = CandidateKind::Triangle;
    GeometryId geometry{};
    BodyKey body{};
    std::uint16_t role = 0;
    std::uint8_t shape = 0;
    friend constexpr bool operator==(const SweepTarget&, const SweepTarget&) = default;
};

[[nodiscard]] std::strong_ordering CompareKeys(const BodyKey& a, const BodyKey& b);
[[nodiscard]] std::strong_ordering CompareTargets(const SweepTarget& a, const SweepTarget& b);

struct SweepCandidate {
    CandidateKind kind = CandidateKind::Triangle;
    Obstruction priority = Obstruction::Terrain;
    SweepTarget target{};
    // Pose at the start of the tick. Triangle: vertex a; box: centre; body:
    // body origin.
    std::array<std::int64_t, 3> origin_mm{};
    std::int32_t yaw = 0;
    // Triangle: vertices b and c relative to a. Body: segment ends in the body
    // frame, or p == q at the box centre.
    Vec3i p{};
    Vec3i q{};
    Vec3i half_mm{};         // box half extents
    std::int64_t radius = 0; // body capsule radius
    // Motion over the whole tick.
    std::array<std::int32_t, 3> delta_mm{};
    std::int32_t delta_yaw = 0;
    QQuat orientation{}; // box local rotation before body yaw
    friend constexpr bool operator==(const SweepCandidate&, const SweepCandidate&) = default;
};

// At most kSweepCandidateBudget candidates, sorted by target and unique.
struct CandidateSet {
    SweepFault fault = SweepFault::None;
    std::size_t count = 0;
    std::array<SweepCandidate, kSweepCandidateBudget> items{};
    [[nodiscard]] std::span<const SweepCandidate> view() const {
        return {items.data(), count};
    }
};

// Appends one candidate. The 129th is refused: the whole set faults with
// CandidateOverflow and keeps no partial order.
[[nodiscard]] SweepFault
AddCandidate(CandidateSet& set, const SweepCandidate& candidate, WorkBudget& budget);
// Sorts by target and removes duplicates. Idempotent.
void FinalizeCandidates(CandidateSet& set);

// Converts a solid descriptor (metres, radians, per second) into a box
// candidate (mm, yaw units, per tick). Half extents round up by one extra mm
// so the quantized yaw never uncovers the descriptor's box.
[[nodiscard]] SweepFault BoxCandidate(const SolidDescriptor& solid, SweepCandidate& out);
// Converts one terrain triangle; vertices round to the nearest mm.
[[nodiscard]] SweepFault TriangleCandidate(const Triangle& triangle, SweepCandidate& out);
// The structural shapes of a body as candidates moving with that body.
[[nodiscard]] SweepFault BodyCandidates(const BodyKey& key,
                                        const SweepShapeSet& shapes,
                                        const std::array<std::int64_t, 3>& origin_mm,
                                        std::int32_t yaw,
                                        const std::array<std::int32_t, 3>& delta_mm,
                                        std::int32_t delta_yaw,
                                        CandidateSet& set,
                                        WorkBudget& budget);

// The A3.1 candidate adapter extended to sweeps: terrain faces from the
// gather and every explicit solid it touched, as one analytic box each. A
// blocked gather is UnknownGeometry.
[[nodiscard]] SweepFault CandidatesFromGather(const PreparedCollisionView& view,
                                              const GeometryGather& gather,
                                              CandidateSet& set,
                                              WorkBudget& budget);
// Gathers `box` from the frozen view and converts it.
[[nodiscard]] SweepFault GatherCandidates(const PreparedCollisionView& view,
                                          const GatherBox& box,
                                          CandidateSet& set,
                                          WorkBudget& budget);

// ----- casts -----------------------------------------------------------------

struct SweepPose {
    std::array<std::int64_t, 3> position_mm{};
    std::int32_t yaw = 0;
    friend constexpr bool operator==(const SweepPose&, const SweepPose&) = default;
};

// Static world-space bounds for clearance, before converting a peer to local coordinates.
[[nodiscard]] bool BodyBoundsOverlap(const SweepShapeSet& a,
                                     const SweepPose& at,
                                     const SweepShapeSet& b,
                                     const SweepPose& other,
                                     std::int64_t margin_mm);

// A body's motion across one cast: from `start` by `delta_mm` and `delta_yaw`.
// The cast spans the tick fractions [window_begin, window_end]; candidates are
// posed at those fractions of their own per-tick motion.
struct SweepMotion {
    SweepPose start{};
    std::array<std::int32_t, 3> delta_mm{};
    std::int32_t delta_yaw = 0;
    std::uint32_t window_begin = 0;
    std::uint32_t window_end = kToiOne;
    bool material_contact = false; // shield coverage excludes movement clearance
};

struct SweepHit {
    std::uint16_t toi = 0; // fraction of the cast, rounded earlier
    Obstruction priority = Obstruction::Terrain;
    SweepTarget target{};
    std::uint16_t role = 0;                 // own shape role
    std::uint8_t shape = 0;                 // own shape index
    std::array<std::int16_t, 3> normal{};   // Q15, from the obstacle towards the body
    std::array<std::int64_t, 3> point_mm{}; // obstacle point at the hit, world mm
    std::int64_t separation_mm = 0;         // conservative separation at toi
    std::int64_t closing_mm = 0;            // approach over the whole cast, >= 0
    friend constexpr bool operator==(const SweepHit&, const SweepHit&) = default;
};

// Hit order: toi, priority, target, role, shape.
[[nodiscard]] bool HitBefore(const SweepHit& a, const SweepHit& b);

struct CastResult {
    SweepFault fault = SweepFault::None;
    std::vector<SweepHit> hits; // the first hit of every pair that hits, ordered
    [[nodiscard]] bool hit() const {
        return !hits.empty();
    }
    [[nodiscard]] std::uint32_t toi() const {
        return hits.empty() ? kToiOne : hits.front().toi;
    }
};

// One world cast: every shape against every candidate. Spends one cast unit.
[[nodiscard]] SweepFault RelativeCast(const SweepShapeSet& shapes,
                                      const SweepMotion& motion,
                                      std::span<const SweepCandidate> candidates,
                                      WorkBudget& budget,
                                      CastResult& out);

// Conservative separation of the shape set at `pose` (tick fraction `tick_at`
// for the candidates), the minimum over every pair; max() when no pair is
// within reach. Used for atomic posture changes and resting contacts.
[[nodiscard]] std::int64_t Separation(const SweepShapeSet& shapes,
                                      const SweepPose& pose,
                                      std::span<const SweepCandidate> candidates,
                                      std::uint32_t tick_at,
                                      SweepFault& fault);

// ----- probes -----------------------------------------------------------------

struct ProbeHit {
    bool hit = false;
    std::int64_t y_mm = 0;                // surface height under the probe
    std::array<std::int16_t, 3> normal{}; // Q15 upward surface normal
    SweepTarget target{};
    std::array<std::int32_t, 3> delta_mm{}; // the surface's per-tick motion
    std::int32_t delta_yaw = 0;
    std::array<std::int64_t, 3> origin_mm{}; // the surface frame origin (box centre)
    std::int32_t yaw = 0;
};

// The highest upward-facing surface crossed by the vertical segment at
// (x, z) from `top_mm` down to `bottom_mm`, with candidates posed at
// `tick_at`. Spends one probe unit.
[[nodiscard]] SweepFault ProbeDown(std::span<const SweepCandidate> candidates,
                                   std::int64_t x_mm,
                                   std::int64_t z_mm,
                                   std::int64_t top_mm,
                                   std::int64_t bottom_mm,
                                   std::uint32_t tick_at,
                                   WorkBudget& budget,
                                   ProbeHit& out);

// ----- neighbour pairs ------------------------------------------------------

struct SweepBody {
    BodyKey key{};
    SweepShapeSet shapes{};
    SweepPose start{};
    std::array<std::int32_t, 3> delta_mm{};
    std::int32_t delta_yaw = 0;
};

struct PairContact {
    BodyKey first{}; // the lower key
    BodyKey second{};
    SweepHit hit{}; // first's shape against second's shape
    friend constexpr bool operator==(const PairContact&, const PairContact&) = default;
};

struct PairResolution {
    SweepFault fault = SweepFault::None;
    std::uint32_t pairs_tested = 0;
    // Indices in typed-key order. The first pass includes all overlapping
    // bounds for integration. A material recheck lists just blocking pairs.
    std::vector<std::pair<std::size_t, std::size_t>> neighbours;
    std::vector<PairContact> contacts; // ordered by (toi, first, second, hit order)
    // When `fault` is set: the indices (in typed-key order) of the bodies the
    // fault belongs to. A cast or candidate fault names its pair or its body; an
    // exhausted pair budget names every body whose swept bounds overlap another's,
    // listed without spending any budget. Empty when no body is to blame.
    std::vector<std::size_t> faulted;
};

// Sorts bodies by typed key, tests every overlapping swept pair once (lower
// key against higher) and orders the contacts. The result does not depend on
// the input order. The 65th overlapping pair stops with PairBudget; contacts
// already certified in key order are kept.
[[nodiscard]] SweepFault ResolveBodyPairs(std::span<const SweepBody> bodies,
                                          WorkBudget& budget,
                                          PairResolution& out,
                                          bool material_contact = false);
// The same, where `frozen[i] != 0` marks a body whose path is fixed for good (an
// isolated one). A pair of two frozen bodies cannot be changed by either, so it
// is neither tested nor counted. `frozen` is indexed like `bodies`; an empty
// span freezes nobody, which is the overload above.
[[nodiscard]] SweepFault ResolveBodyPairs(std::span<const SweepBody> bodies,
                                          WorkBudget& budget,
                                          PairResolution& out,
                                          bool material_contact,
                                          std::span<const std::uint8_t> frozen);

[[nodiscard]] bool PairBefore(const PairContact& a, const PairContact& b);

} // namespace luminumbra::body
