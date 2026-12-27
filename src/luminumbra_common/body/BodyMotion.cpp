#include "BodyMotion.h"

#include <algorithm>
#include <cstddef>
#include <limits>

namespace luminumbra::body {

namespace {

[[nodiscard]] std::int64_t Abs64(std::int64_t v) {
    return v < 0 ? -v : v;
}

[[nodiscard]] Vec3i FromArray(const std::array<std::int64_t, 3>& v) {
    return {v[0], v[1], v[2]};
}

[[nodiscard]] Vec3i FromArray(const std::array<std::int32_t, 3>& v) {
    return {v[0], v[1], v[2]};
}

[[nodiscard]] Vec3i FromNormal(const std::array<std::int16_t, 3>& n) {
    return {n[0], n[1], n[2]};
}

[[nodiscard]] std::array<std::int64_t, 3> ToArray(const Vec3i& v) {
    return {v.x, v.y, v.z};
}

[[nodiscard]] std::int64_t Get(const Vec3i& v, std::size_t axis) {
    return axis == 0 ? v.x : (axis == 1 ? v.y : v.z);
}

void Set(Vec3i& v, std::size_t axis, std::int64_t value) {
    (axis == 0 ? v.x : (axis == 1 ? v.y : v.z)) = value;
}

[[nodiscard]] bool FitsInt32(const Vec3i& v) {
    constexpr std::int64_t lo = std::numeric_limits<std::int32_t>::min();
    constexpr std::int64_t hi = std::numeric_limits<std::int32_t>::max();
    return v.x >= lo && v.x <= hi && v.y >= lo && v.y <= hi && v.z >= lo && v.z <= hi;
}

[[nodiscard]] std::array<std::int32_t, 3> ToArray32(const Vec3i& v) {
    return {static_cast<std::int32_t>(v.x),
            static_cast<std::int32_t>(v.y),
            static_cast<std::int32_t>(v.z)};
}

[[nodiscard]] bool InWorld(const Vec3i& v) {
    const auto ok = [](std::int64_t c) {
        return c >= -kSweepWorldRangeMm && c <= kSweepWorldRangeMm;
    };
    return ok(v.x) && ok(v.y) && ok(v.z);
}

// value * num / den without forming the full product: den > 0, |num| < 2^17,
// |value| < 2^62. Rounded away from zero in the direction of num when `away`,
// towards zero otherwise.
[[nodiscard]] std::int64_t
MulDiv(std::int64_t value, std::int64_t num, std::int64_t den, bool away) {
    const std::int64_t whole = value / den;
    const std::int64_t part = value % den;
    const std::int64_t product = num * part;
    std::int64_t frac = product / den;
    if (away && product % den != 0) {
        frac += product > 0 ? 1 : -1;
    }
    return num * whole + frac;
}

// Removes the part of `v` pointing into the Q15 normal `n`. Each component
// rounds outwards along `n`, so the result never points into `n`.
[[nodiscard]] Vec3i ClipInto(const Vec3i& v, const Vec3i& n) {
    const std::int64_t d = Dot(v, n);
    const std::int64_t nn = Dot(n, n);
    if (d >= 0 || nn == 0) {
        return v;
    }
    const std::int64_t s = -d;
    return {v.x + MulDiv(s, n.x, nn, true),
            v.y + MulDiv(s, n.y, nn, true),
            v.z + MulDiv(s, n.z, nn, true)};
}

// The part of `v` along the crease of two Q15 normals; zero when they are
// parallel.
[[nodiscard]] Vec3i AlongCrease(const Vec3i& v, const Vec3i& n1, const Vec3i& n2) {
    const Vec3i full = Cross(n1, n2); // below 2^31 per component
    const Vec3i c{full.x / (1 << 15), full.y / (1 << 15), full.z / (1 << 15)};
    const std::int64_t cc = Dot(c, c);
    if (cc == 0) {
        return {};
    }
    const std::int64_t d = Dot(v, c);
    return {MulDiv(d, c.x, cc, false), MulDiv(d, c.y, cc, false), MulDiv(d, c.z, cc, false)};
}

[[nodiscard]] Vec3i Horizontal(const Vec3i& n) {
    const Vec3i flat{n.x, 0, n.z};
    if (flat == Vec3i{}) {
        return {};
    }
    const auto q = NormalQ15(flat);
    return FromNormal(q);
}

// A surface too steep to walk on blocks horizontal motion like a wall while
// vertical motion slides along it, so pushing into a steep slope never climbs
// it, grounded or not. Both parts end tangent to `n`.
[[nodiscard]] Vec3i ClipSteep(const Vec3i& v, const Vec3i& n) {
    const Vec3i h = Horizontal(n);
    return ClipInto(Vec3i{0, v.y, 0}, n) + ClipInto(Vec3i{v.x, 0, v.z}, h == Vec3i{} ? n : h);
}

// A body that slides along a wall may not go faster than its wish gives
// along its travel: the wish has been clipped by the same contacts, so this is
// what walking in a straight line into that wall would give. The horizontal
// velocity keeps its direction and loses speed above that; a wish that points
// against the travel stops it. `remaining` shrinks by the same ratio so the
// tick's own displacement agrees with the velocity it stores.
void LimitSlide(Vec3i& velocity, Vec3i& remaining, const Vec3i& wish, bool scale_remaining) {
    const Vec3i flat{velocity.x, 0, velocity.z};
    const std::int64_t speed_sq = Dot(flat, flat);
    if (speed_sq == 0) {
        return;
    }
    const std::int64_t along = Dot(Vec3i{wish.x, 0, wish.z}, flat);
    if (along >= speed_sq) {
        return;
    }
    const std::int64_t keep = along > 0 ? along : 0;
    velocity.x = MulDiv(velocity.x, keep, speed_sq, false);
    velocity.z = MulDiv(velocity.z, keep, speed_sq, false);
    if (scale_remaining) {
        remaining.x = MulDiv(remaining.x, keep, speed_sq, false);
        remaining.z = MulDiv(remaining.z, keep, speed_sq, false);
    }
}

[[nodiscard]] std::int64_t WrapYaw(std::int64_t yaw) {
    const std::int64_t turn = kYawUnitsPerTurn;
    const std::int64_t r = yaw % turn;
    return r < 0 ? r + turn : r;
}

[[nodiscard]] const SweepCandidate* FindCandidate(std::span<const SweepCandidate> candidates,
                                                  const SweepTarget& target) {
    for (const auto& candidate : candidates) {
        if (candidate.target == target) {
            return &candidate;
        }
    }
    return nullptr;
}

[[nodiscard]] SupportKind KindOf(const SweepCandidate& candidate) {
    switch (candidate.kind) {
        case CandidateKind::Triangle:
            return candidate.priority == Obstruction::Terrain ? SupportKind::Terrain
                                                              : SupportKind::Rigid;
        case CandidateKind::Box:
            return SupportKind::Rigid;
        case CandidateKind::BodyShape:
            return SupportKind::Body;
    }
    return SupportKind::None;
}

struct Frame {
    Vec3i origin;
    std::int64_t yaw = 0;
};

[[nodiscard]] Frame FrameAt(const SweepCandidate& candidate, std::uint32_t tick_at) {
    return {FromArray(candidate.origin_mm) + Vec3i{AtFraction(candidate.delta_mm[0], tick_at),
                                                   AtFraction(candidate.delta_mm[1], tick_at),
                                                   AtFraction(candidate.delta_mm[2], tick_at)},
            candidate.yaw + AtFraction(candidate.delta_yaw, tick_at)};
}

// The body origin in a support's frame. Triangles are static and unrotated.
[[nodiscard]] Vec3i
ToSupportFrame(const SweepCandidate& candidate, const Frame& frame, const Vec3i& world) {
    if (candidate.kind == CandidateKind::Triangle) {
        return world - frame.origin;
    }
    return UnrotateYaw(RotationOf(frame.yaw), world - frame.origin);
}

[[nodiscard]] Vec3i
FromSupportFrame(const SweepCandidate& candidate, const Frame& frame, const Vec3i& local) {
    if (candidate.kind == CandidateKind::Triangle) {
        return frame.origin + local;
    }
    return frame.origin + RotateYaw(RotationOf(frame.yaw), local);
}

[[nodiscard]] bool MovingSolid(const SweepCandidate& candidate) {
    return candidate.kind == CandidateKind::Box &&
           (candidate.delta_mm != std::array<std::int32_t, 3>{} || candidate.delta_yaw != 0);
}

// How far a solid carries a point of its surface from `from` to the tick's end.
[[nodiscard]] Vec3i
SurfaceTravel(const SweepCandidate& solid, const Vec3i& point, std::uint32_t from) {
    const Vec3i local = ToSupportFrame(solid, FrameAt(solid, from), point);
    return FromSupportFrame(solid, FrameAt(solid, kToiOne), local) - point;
}

bool LayerContact(const SweepTarget& target) {
    return target.kind == CandidateKind::Triangle &&
           target.geometry.kind == GeometryKind::TerrainFace &&
           target.geometry.generation == kLayerGeneration;
}

struct StepAttempt {
    bool accepted = false;
    Vec3i landing;
    Vec3i consumed; // horizontal displacement used by the across cast
    SweepTarget target;
};

// Up, across and down casts at the world pose of `window`, then a probe just
// past the landing contact. Any blocked cast, missing or steep landing or a
// rise above the profile refuses the step without moving the body.
[[nodiscard]] SweepFault TryStep(const SweepShapeSet& shapes,
                                 std::span<const SweepCandidate> view,
                                 const Vec3i& pos,
                                 std::int64_t yaw,
                                 const Vec3i& across_wanted,
                                 std::uint32_t window,
                                 const MotionProfile& profile,
                                 WorkBudget& budget,
                                 MotionResult& result,
                                 StepAttempt& out) {
    out = {};
    const std::int64_t step = profile.step_up_mm;
    ProbeHit start;
    if (const auto fault =
            ProbeDown(view, pos.x, pos.z, pos.y + step, pos.y - step, window, budget, start);
        fault != SweepFault::None) {
        return fault;
    }
    if (!start.hit) {
        return SweepFault::None;
    }
    const auto cast = [&](const Vec3i& from, const Vec3i& delta, CastResult& hit) {
        ++result.step_casts;
        SweepMotion motion;
        motion.start = {ToArray(from), static_cast<std::int32_t>(yaw)};
        motion.delta_mm = ToArray32(delta);
        motion.window_begin = window;
        motion.window_end = window;
        return RelativeCast(shapes, motion, view, budget, hit);
    };
    const Vec3i up{0, step, 0};
    CastResult rise;
    if (const auto fault = cast(pos, up, rise); fault != SweepFault::None) {
        return fault;
    }
    if (rise.hit()) {
        return SweepFault::None; // a roof: no step
    }
    const Vec3i raised = pos + up;
    CastResult forward;
    if (const auto fault = cast(raised, across_wanted, forward); fault != SweepFault::None) {
        return fault;
    }
    const Vec3i across{
        AtFraction(across_wanted.x, forward.toi()), 0, AtFraction(across_wanted.z, forward.toi())};
    if (across == Vec3i{}) {
        return SweepFault::None;
    }
    const Vec3i over = raised + across;
    const Vec3i down{0, -(step + kContactGapMm + kDistanceSlackMm), 0};
    CastResult fall;
    if (const auto fault = cast(over, down, fall); fault != SweepFault::None) {
        return fault;
    }
    if (!fall.hit()) {
        return SweepFault::None; // nothing to land on within the step
    }
    const auto& contact = fall.hits.front();
    const Vec3i landing = over + Vec3i{0, AtFraction(down.y, contact.toi), 0};
    const std::int64_t length = Length(across);
    const Vec3i lead{length == 0 ? 0 : RoundDiv(across.x * kStepProbeLeadMm, length),
                     0,
                     length == 0 ? 0 : RoundDiv(across.z * kStepProbeLeadMm, length)};
    ProbeHit land;
    if (const auto fault = ProbeDown(view,
                                     contact.point_mm[0] + lead.x,
                                     contact.point_mm[2] + lead.z,
                                     start.y_mm + 2 * step,
                                     start.y_mm,
                                     window,
                                     budget,
                                     land);
        fault != SweepFault::None) {
        return fault;
    }
    if (!land.hit || !WalkableContact(land.target, land.normal) || land.y_mm - start.y_mm > step) {
        return SweepFault::None;
    }
    out.accepted = true;
    out.landing = landing;
    out.consumed = across;
    out.target = land.target;
    return SweepFault::None;
}

// Whether a walkable contact is an edge: the surface just past it along the
// motion is walkable and its normal is more than one degree from the
// contact's. Spends one probe.
[[nodiscard]] SweepFault LowEdge(std::span<const SweepCandidate> view,
                                 const SweepHit& hit,
                                 const Vec3i& flat,
                                 std::uint32_t window,
                                 WorkBudget& budget,
                                 bool& edge) {
    edge = false;
    const std::int64_t length = Length(flat);
    if (length == 0) {
        return SweepFault::None;
    }
    const std::int64_t reach = kStepProbeLeadMm + kPerchToleranceMm;
    ProbeHit past;
    if (const auto fault = ProbeDown(view,
                                     hit.point_mm[0] + RoundDiv(flat.x * kStepProbeLeadMm, length),
                                     hit.point_mm[2] + RoundDiv(flat.z * kStepProbeLeadMm, length),
                                     hit.point_mm[1] + reach,
                                     hit.point_mm[1] - reach,
                                     window,
                                     budget,
                                     past);
        fault != SweepFault::None) {
        return fault;
    }
    if (past.hit && WalkableContact(past.target, past.normal)) {
        // The sine tells small angles apart, which the cosine of two rounded
        // unit normals (length 32767) does not.
        constexpr std::int64_t kSameFace = 18'738'234; // 32767^2 * sin(1 degree)
        const Vec3i a = FromNormal(hit.normal);
        const Vec3i b = FromNormal(past.normal);
        const Vec3i cross{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
        edge = Dot(cross, cross) > kSameFace * kSameFace;
    }
    return SweepFault::None;
}

void Feed(std::uint64_t& hash, std::uint64_t value, int bytes) {
    for (int i = 0; i < bytes; ++i) {
        hash ^= (value >> (8 * i)) & 0xffU;
        hash *= 1099511628211ULL;
    }
}

} // namespace

bool Walkable(const std::array<std::int16_t, 3>& normal) {
    const std::int64_t x = normal[0];
    const std::int64_t y = normal[1];
    const std::int64_t z = normal[2];
    return y > 0 && y * y >= x * x + z * z;
}

bool WalkableTerrain(const std::array<std::int16_t, 3>& normal) {
    // tan(50 degrees)^2, rounded down in millionths. All products fit i64.
    const std::int64_t x = normal[0];
    const std::int64_t y = normal[1];
    const std::int64_t z = normal[2];
    return y > 0 && y * y * 1'420'276 >= (x * x + z * z) * 1'000'000;
}

bool WalkableContact(const SweepTarget& target, const std::array<std::int16_t, 3>& normal) {
    if (target.kind == CandidateKind::BodyShape && target.role == kObstacleRole)
        return false;
    return LayerContact(target) ? WalkableTerrain(normal) : Walkable(normal);
}

std::uint64_t TargetDigest(const SweepTarget& target) {
    std::uint64_t hash = 14695981039346656037ULL;
    Feed(hash, static_cast<std::uint8_t>(target.kind), 1);
    Feed(hash, static_cast<std::uint8_t>(target.geometry.kind), 1);
    Feed(hash, target.geometry.face, 1);
    Feed(hash, target.geometry.cell, 2);
    Feed(hash, target.geometry.generation, 4);
    Feed(hash, target.geometry.subshape, 4);
    Feed(hash, target.geometry.primary, 8);
    Feed(hash, static_cast<std::uint8_t>(target.body.kind), 1);
    Feed(hash, target.body.id, 8);
    Feed(hash, target.body.generation, 4);
    Feed(hash, target.role, 2);
    Feed(hash, target.shape, 1);
    return hash;
}

namespace {

constexpr int kTurnProofSteps = 5;

// How much of `turn` (yaw units) the body can turn on the spot at `pos`.
// One cast of the pure rotation shortens it at the first contact the rotation
// closes on. The end pose is then proved free: a rotation about a body that
// is long (a crawling one) swings a far end into a wall that the closest pair
// at the start does not show, so a pose that is worse than the start pose, or
// that overlaps, halves the turn, at most kTurnProofSteps times, down to none.
SweepFault GrantTurn(const SweepShapeSet& shapes,
                     std::span<const SweepCandidate> view,
                     const Vec3i& pos,
                     std::int64_t yaw,
                     std::int64_t turn,
                     std::uint32_t window,
                     WorkBudget& budget,
                     std::int64_t& granted) {
    granted = 0;
    SweepMotion motion;
    motion.start = {ToArray(pos), static_cast<std::int32_t>(WrapYaw(yaw))};
    motion.delta_yaw = static_cast<std::int32_t>(turn);
    motion.window_begin = window;
    motion.window_end = kToiOne;
    CastResult cast;
    if (const auto f = RelativeCast(shapes, motion, view, budget, cast); f != SweepFault::None)
        return f;
    std::int64_t candidate = cast.hit() ? AtFraction(turn, cast.hits.front().toi) : turn;
    if (candidate == 0)
        return SweepFault::None;
    const auto separation = [&](std::int64_t at, SweepFault& f) {
        if (!WorkBudget::take(budget.casts, kSweepCastBudget)) {
            f = SweepFault::CastBudget;
            return std::int64_t{0};
        }
        const SweepPose pose{ToArray(pos), static_cast<std::int32_t>(WrapYaw(at))};
        return Separation(shapes, pose, view, kToiOne, f);
    };
    SweepFault f = SweepFault::None;
    const std::int64_t now = separation(yaw, f);
    if (f != SweepFault::None)
        return f;
    const std::int64_t floor = std::min<std::int64_t>(now, 0);
    for (int step = 0; step < kTurnProofSteps && candidate != 0; ++step) {
        const std::int64_t after = separation(yaw + candidate, f);
        if (f != SweepFault::None)
            return f;
        if (after >= floor) {
            granted = candidate;
            return SweepFault::None;
        }
        candidate /= 2;
    }
    return SweepFault::None;
}

// The turn the sweep already applied (`turn` from `base`) is proved at the
// pose the body ends in: a rotation about a long body swings a far end into a
// wall that a closest pair does not show, and a cast that found no contact
// along the way has not proved the end pose. The turn is granted whole when
// the end pose is no worse than the pose without it (or free), else halved at
// most kTurnProofSteps times, down to none.
SweepFault ProveTurn(const SweepShapeSet& shapes,
                     std::span<const SweepCandidate> view,
                     const Vec3i& pos,
                     std::int64_t base,
                     std::int64_t turn,
                     WorkBudget& budget,
                     std::int64_t& granted) {
    granted = turn;
    SweepFault f = SweepFault::None;
    const auto separation = [&](std::int64_t at) {
        if (!WorkBudget::take(budget.casts, kSweepCastBudget)) {
            f = SweepFault::CastBudget;
            return std::int64_t{0};
        }
        const SweepPose pose{ToArray(pos), static_cast<std::int32_t>(WrapYaw(at))};
        return Separation(shapes, pose, view, kToiOne, f);
    };
    const std::int64_t now = separation(base);
    if (f != SweepFault::None)
        return f;
    const std::int64_t floor = std::min<std::int64_t>(now, 0);
    std::int64_t candidate = turn;
    for (int step = 0; step < kTurnProofSteps && candidate != 0; ++step) {
        const std::int64_t after = separation(base + candidate);
        if (f != SweepFault::None)
            return f;
        if (after >= floor) {
            granted = candidate;
            return SweepFault::None;
        }
        candidate /= 2;
    }
    granted = 0;
    return SweepFault::None;
}

} // namespace

SweepFault IntegrateAndConstrain(BodyState& state,
                                 const SweepShapeSet& shapes,
                                 const MotionRequest& request,
                                 const CandidateSet& candidates,
                                 const MotionProfile& profile,
                                 WorkBudget& budget,
                                 MotionResult& result) {
    result = {};
    const auto refuse = [&](SweepFault fault) {
        result.fault = fault;
        return fault;
    };
    // A refused gather or candidate overflow moves nothing: no partial set.
    if (candidates.fault != SweepFault::None) {
        return refuse(candidates.fault);
    }
    const auto view = candidates.view();
    const bool was_grounded = state.support.kind != SupportKind::None;

    // Velocity: gravity only while unsupported.
    Vec3i velocity = FromArray(state.velocity_mm_s);
    if (!was_grounded) {
        velocity.y -= profile.gravity_per_tick_mm_s;
    } else if (velocity.y < 0) {
        velocity.y = 0;
    }
    if (!FitsInt32(velocity)) {
        return refuse(SweepFault::ArithmeticOverflow);
    }

    // Integration at 30 Hz with a signed remainder per axis.
    Vec3i own;
    std::array<std::int32_t, 3> residual = state.position_residual;
    for (std::size_t axis = 0; axis < 3; ++axis) {
        const std::int64_t num = Get(velocity, axis) + residual[axis];
        const std::int64_t step = num / kTickDivisor;
        residual[axis] = static_cast<std::int32_t>(num - step * kTickDivisor);
        Set(own, axis, step);
    }

    // Carry by a moving support: the stored anchor posed at the tick's end.
    Vec3i carry;
    std::int64_t carry_yaw = 0;
    bool on_layer = false;
    Vec3i pos = FromArray(state.position_mm);
    if (was_grounded) {
        for (const auto& candidate : view) {
            if (TargetDigest(candidate.target) != state.support.support_id) {
                continue;
            }
            on_layer = LayerContact(candidate.target);
            const bool moving =
                candidate.delta_mm != std::array<std::int32_t, 3>{} || candidate.delta_yaw != 0;
            if (moving) {
                const Vec3i target = FromSupportFrame(
                    candidate, FrameAt(candidate, kToiOne), FromArray(state.support.local_mm));
                const Vec3i offset = target - pos;
                if (InWorld(target) && Abs64(offset.x) <= kSweepLocalRangeMm / 4 &&
                    Abs64(offset.y) <= kSweepLocalRangeMm / 4 &&
                    Abs64(offset.z) <= kSweepLocalRangeMm / 4) {
                    carry = offset;
                    carry_yaw = candidate.kind == CandidateKind::Triangle ? 0 : candidate.delta_yaw;
                }
            }
            break;
        }
    }

    Vec3i remaining;
    for (std::size_t axis = 0; axis < 3; ++axis) {
        std::int64_t moved = 0;
        std::int64_t end = 0;
        if (!CheckedAdd(Get(own, axis), Get(carry, axis), moved) ||
            !CheckedAdd(Get(pos, axis), moved, end) || end < -kSweepWorldRangeMm ||
            end > kSweepWorldRangeMm) {
            return refuse(SweepFault::ArithmeticOverflow);
        }
        Set(remaining, axis, moved);
    }
    if (!InWorld(pos)) {
        return refuse(SweepFault::OutOfRange);
    }

    const Vec3i start = pos;
    // A solid that moves can reach a body that does not, so one pass is due.
    bool pass_due = std::any_of(view.begin(), view.end(), MovingSolid);
    std::int64_t yaw = state.yaw;
    std::int64_t yaw_left = static_cast<std::int64_t>(request.delta_yaw) + carry_yaw;
    std::uint32_t window = 0;
    std::int64_t turn_left = 0; // turn a contact kept out of the passes
    std::array<Vec3i, kSweepPassBudget> normals{};
    std::array<SweepTarget, kSweepPassBudget> touched{};
    std::size_t clips = 0;
    const Vec3i wanted = velocity;
    Vec3i wish{request.wish_mm_s[0], 0, request.wish_mm_s[1]};
    SweepFault fault = SweepFault::None;

    while (pass_due || remaining != Vec3i{} || yaw_left != 0) {
        pass_due = false;
        if (!WorkBudget::take(budget.passes, kSweepPassBudget)) {
            fault = SweepFault::PassBudget;
            break;
        }
        ++result.passes;
        if (!FitsInt32(remaining)) {
            fault = SweepFault::OutOfRange;
            break;
        }
        SweepMotion motion;
        motion.start = {ToArray(pos), static_cast<std::int32_t>(WrapYaw(yaw))};
        motion.delta_mm = ToArray32(remaining);
        motion.delta_yaw = static_cast<std::int32_t>(yaw_left);
        motion.window_begin = window;
        motion.window_end = kToiOne;
        CastResult cast;
        if (const auto f = RelativeCast(shapes, motion, view, budget, cast);
            f != SweepFault::None) {
            fault = f;
            break;
        }
        const SweepHit* hit = nullptr;
        for (const auto& candidate_hit : cast.hits) {
            // After clipping our inward component the peer resolves its own
            // approach. Its frozen proposal must not consume every tangent pass.
            const bool peer_clipped = candidate_hit.target.kind == CandidateKind::BodyShape &&
                                      Dot(remaining, FromNormal(candidate_hit.normal)) >= 0;
            const bool sliding = candidate_hit.toi == 0 &&
                                 (candidate_hit.closing_mm <= kSlideToleranceMm || peer_clipped) &&
                                 std::find(touched.begin(),
                                           touched.begin() + static_cast<std::ptrdiff_t>(clips),
                                           candidate_hit.target) !=
                                     touched.begin() + static_cast<std::ptrdiff_t>(clips);
            if (!sliding) {
                hit = &candidate_hit;
                break;
            }
        }
        if (hit == nullptr) {
            pos = pos + remaining;
            yaw += yaw_left;
            remaining = {};
            yaw_left = 0;
            break;
        }
        result.contacts.push_back(*hit);
        const Vec3i advance{AtFraction(remaining.x, hit->toi),
                            AtFraction(remaining.y, hit->toi),
                            AtFraction(remaining.z, hit->toi)};
        pos = pos + advance;
        remaining = remaining - advance;
        const std::int64_t turned = AtFraction(yaw_left, hit->toi);
        yaw += turned;
        // A turn is not part of the translation's clip: what is left of it
        // waits until the body has stopped moving, and is then granted as far
        // as the pose it ends in is free (see GrantTurn).
        turn_left += yaw_left - turned;
        yaw_left = 0;
        window += static_cast<std::uint32_t>(AtFraction(kToiOne - window, hit->toi));

        const Vec3i n = FromNormal(hit->normal);
        const auto* solid = FindCandidate(view, hit->target);
        const Vec3i surface = solid != nullptr && MovingSolid(*solid)
                                  ? SurfaceTravel(*solid, FromArray(hit->point_mm), window)
                                  : Vec3i{};
        const bool advancing = Dot(surface, n) > 0;
        const bool walkable = WalkableContact(hit->target, hit->normal);
        const Vec3i flat{remaining.x, 0, remaining.z};
        bool step_due = was_grounded && flat != Vec3i{} && !result.stepped &&
                        hit->target.kind != CandidateKind::BodyShape;
        // A slope is followed. A low edge under the rounded capsule also has a
        // walkable normal, but the ground past it does not lean that way: it is
        // a step like any higher one.
        if (walkable && was_grounded && !result.stepped &&
            hit->target.kind != CandidateKind::BodyShape) {
            const Vec3i heading = flat != Vec3i{} ? flat : Vec3i{velocity.x, 0, velocity.z};
            bool edge = false;
            if (const auto f = LowEdge(view, *hit, heading, window, budget, edge);
                f != SweepFault::None) {
                fault = f;
                break;
            }
            // The tick ends at the edge: the next one takes the step.
            if (edge && flat == Vec3i{} && remaining == Vec3i{} && !advancing) {
                break;
            }
            step_due = step_due && edge;
        }
        if (step_due) {
            StepAttempt attempt;
            auto step_profile = profile;
            if (LayerContact(hit->target) && profile.step_up_mm == kStepUpMm)
                step_profile.step_up_mm = kLayerStepMm;
            if (const auto f = TryStep(
                    shapes, view, pos, yaw, flat, window, step_profile, budget, result, attempt);
                f != SweepFault::None) {
                fault = f;
                break;
            }
            // The step's casts hold solids still. Past an advancing one only a
            // step onto it is real.
            if (attempt.accepted && (!advancing || attempt.target == hit->target)) {
                result.stepped = true;
                pos = attempt.landing;
                remaining = remaining - attempt.consumed;
                remaining.y = 0;
                continue;
            }
        }
        if (!walkable && n.y > 0) {
            remaining = ClipSteep(remaining, n);
            velocity = ClipSteep(velocity, n);
            wish = ClipSteep(wish, n);
        } else {
            remaining = ClipInto(remaining, n);
            velocity = ClipInto(velocity, n);
            wish = ClipInto(wish, n);
        }
        // An advancing solid takes the body along its normal for the rest of
        // the tick. A surface met earlier wins, so a body is never pushed
        // through a wall. The push moves the body and leaves its velocity.
        if (advancing) {
            const Vec3i pushed = ClipInto(remaining - surface, n) + surface;
            bool free = true;
            for (std::size_t i = 0; i < clips; ++i) {
                free = free && (touched[i] == hit->target || Dot(pushed, normals[i]) >= 0);
            }
            if (free) {
                remaining = pushed;
            }
        }
        for (std::size_t i = 0; i < clips; ++i) {
            // A controller-driven body that slides along a wall treats a
            // facet that the clipped motion leaves by no more than the slide
            // tolerance as the surface it already follows. Two facets of one
            // lumpy wall differ by a fraction of a degree, and the crease of
            // such a pair is a vertical line: it would stop the slide for good.
            const bool within_tolerance =
                request.limit_slide && -Dot(remaining, normals[i]) <= (kSlideToleranceMm << 15) &&
                -Dot(velocity, normals[i]) <= ((kSlideToleranceMm * kTickDivisor) << 15);
            if (!within_tolerance &&
                (Dot(remaining, normals[i]) < 0 || Dot(velocity, normals[i]) < 0)) {
                remaining = AlongCrease(remaining, normals[i], n);
                velocity = AlongCrease(velocity, normals[i], n);
                // The wish follows the velocity into the crease, never ahead
                // of it: near parallel facets must not zero a wish the
                // velocity kept.
                wish = AlongCrease(wish, normals[i], n);
            }
        }
        // Only a wall the controller walks into limits the slide; ground,
        // neighbours and solids that carry the body along do not.
        if (request.limit_slide && !walkable && !advancing &&
            hit->target.kind != CandidateKind::BodyShape) {
            LimitSlide(velocity, remaining, wish, carry == Vec3i{});
        }
        if (clips < normals.size()) {
            normals[clips] = n;
            touched[clips] = hit->target;
            ++clips;
        }
    }

    // Residuals belong to the velocity that produced them: an axis whose
    // velocity a contact changed starts again from zero.
    for (std::size_t axis = 0; axis < 3; ++axis) {
        if (Get(velocity, axis) != Get(wanted, axis)) {
            residual[axis] = 0;
        }
    }
    if (!FitsInt32(velocity)) {
        fault = fault == SweepFault::None ? SweepFault::ArithmeticOverflow : fault;
        velocity = wanted;
    }

    if (fault != SweepFault::None) {
        // Stop at the last certified position with the reason. The remainder
        // stays as it was before the move that did not finish. A body that moved off its
        // anchor loses the support until it is found again.
        state.position_mm = ToArray(pos);
        state.yaw = static_cast<std::int32_t>(WrapYaw(yaw));
        state.velocity_mm_s = ToArray32(velocity);
        if (pos != start) {
            state.support = {};
        }
        return refuse(fault);
    }

    // Support: one downward cast at the tick's end pose unless the body
    // itself moves up (a jump; a slope's tangent does not count). A supported
    // body follows the ground down by the snap distance. A steep first contact
    // is an edge under the capsule: it supports when a walkable surface lies
    // at the contact's height right below it (one probe).
    std::int64_t snap = was_grounded ? profile.snap_down_mm : kContactGapMm + kDistanceSlackMm + 1;
    if (on_layer && snap == kStepUpMm)
        snap = kLayerStepMm;
    const auto stop = [&](SweepFault f) {
        state.position_mm = ToArray(pos);
        state.yaw = static_cast<std::int32_t>(WrapYaw(yaw));
        state.velocity_mm_s = ToArray32(velocity);
        if (pos != start) {
            state.support = {};
        }
        return refuse(f);
    };
    std::int64_t drop = 0;
    bool supported = false;
    SweepTarget support_target;
    std::array<std::int16_t, 3> support_normal{};
    CastResult ground;
    if (wanted.y <= 0) {
        SweepMotion motion;
        motion.start = {ToArray(pos), static_cast<std::int32_t>(WrapYaw(yaw))};
        motion.delta_mm = {0, static_cast<std::int32_t>(-snap), 0};
        motion.window_begin = kToiOne;
        motion.window_end = kToiOne;
        if (const auto f = RelativeCast(shapes, motion, view, budget, ground);
            f != SweepFault::None) {
            return stop(f);
        }
        if (ground.hit()) {
            const auto& first = ground.hits.front();
            if (WalkableContact(first.target, first.normal)) {
                supported = true;
                support_target = first.target;
                support_normal = first.normal;
            } else {
                ProbeHit perch;
                if (const auto f = ProbeDown(view,
                                             first.point_mm[0],
                                             first.point_mm[2],
                                             first.point_mm[1] + kPerchToleranceMm,
                                             first.point_mm[1] - kPerchToleranceMm,
                                             kToiOne,
                                             budget,
                                             perch);
                    f != SweepFault::None) {
                    return stop(f);
                }
                if (perch.hit && WalkableContact(perch.target, perch.normal)) {
                    supported = true;
                    support_target = perch.target;
                    support_normal = perch.normal;
                }
            }
            if (supported) {
                drop = AtFraction(-snap, first.toi);
                pos.y += drop;
            }
        }
    }

    SupportFrame support;
    if (supported) {
        result.grounded = true;
        // Supported motion is horizontal: the slope's tangent is not kept.
        velocity.y = 0;
        residual[1] = 0;
        const auto* candidate = FindCandidate(view, support_target);
        if (candidate != nullptr) {
            const Frame frame = FrameAt(*candidate, kToiOne);
            support.kind = KindOf(*candidate);
            support.support_id = TargetDigest(candidate->target);
            support.normal = support_normal;
            const bool same = state.support.kind == support.kind &&
                              state.support.support_id == support.support_id;
            const bool idle = own == Vec3i{} && request.delta_yaw == 0 && result.contacts.empty() &&
                              drop == 0 && !result.stepped;
            if (same && idle) {
                support.local_mm = state.support.local_mm;
            } else {
                const Vec3i local = ToSupportFrame(*candidate, frame, pos);
                if (!FitsInt32(local)) {
                    support = {};
                } else {
                    support.local_mm = ToArray32(local);
                }
            }
            if (support.kind != SupportKind::None) {
                support.contact_age_ticks =
                    same ? static_cast<std::uint16_t>(std::min<std::uint32_t>(
                               state.support.contact_age_ticks + 1U, 0xffffU))
                         : 0;
            }
        }
    }

    // The controller's own turn that the passes applied is proved at the pose
    // the body ends in. A turn that a platform carries is not the body's to
    // refuse.
    if (fault == SweepFault::None && carry_yaw == 0 && yaw != state.yaw) {
        std::int64_t granted = 0;
        if (const auto f =
                ProveTurn(shapes, view, pos, state.yaw, yaw - state.yaw, budget, granted);
            f != SweepFault::None) {
            fault = f;
        } else {
            if (granted != yaw - state.yaw)
                turn_left = 0; // a turn that was cut back does not go on
            yaw = state.yaw + granted;
        }
    }

    // A turn a contact interrupted: the body turns on the spot as far as the
    // pose it ends in is free. It never turns into a solid, and a turn away
    // from a wall is not held back by the wall.
    if (fault == SweepFault::None && turn_left != 0) {
        std::int64_t granted = 0;
        if (const auto f = GrantTurn(shapes, view, pos, yaw, turn_left, window, budget, granted);
            f != SweepFault::None) {
            fault = f;
        } else {
            yaw += granted;
        }
    }

    // Posture: the larger shape set must fit at the end pose, or nothing
    // changes. It spends one world cast.
    if (fault == SweepFault::None && request.expand_to != nullptr) {
        if (!WorkBudget::take(budget.casts, kSweepCastBudget)) {
            result.expansion_refused = true;
            fault = SweepFault::CastBudget;
        } else {
            const SweepPose pose{ToArray(pos), static_cast<std::int32_t>(WrapYaw(yaw))};
            SweepFault f_current = SweepFault::None;
            SweepFault f_grown = SweepFault::None;
            const std::int64_t current = Separation(shapes, pose, view, kToiOne, f_current);
            const std::int64_t grown = Separation(*request.expand_to, pose, view, kToiOne, f_grown);
            if (f_current != SweepFault::None || f_grown != SweepFault::None) {
                result.expansion_refused = true;
                fault = f_current != SweepFault::None ? f_current : f_grown;
            } else if (grown < std::min<std::int64_t>(current, 0)) {
                result.expansion_refused = true;
            } else {
                result.expanded = true;
            }
        }
    }

    state.position_mm = ToArray(pos);
    state.yaw = static_cast<std::int32_t>(WrapYaw(yaw));
    state.velocity_mm_s = ToArray32(velocity);
    state.position_residual = residual;
    state.support = support;
    if (fault != SweepFault::None) {
        return refuse(fault);
    }
    return SweepFault::None;
}

} // namespace luminumbra::body
