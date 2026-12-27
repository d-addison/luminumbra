#include "body/BodyPosture.h"

#include <algorithm>
#include <cstdlib>

namespace luminumbra::body {
namespace {
using Durations = std::array<int, 2>;

int Stop(int stance, Durations ticks) {
    return stance == 0 ? 0 : ticks[0] + (stance == 2 ? ticks[1] : 0);
}

int Height(const BipedStances& rig, Durations ticks, const BodyPosture& p) {
    const std::size_t i = p.phase <= ticks[0] ? 0 : 1;
    const int t = p.phase - (i == 0 ? 0 : ticks[0]);
    return p.trim_mm +
           static_cast<int>(
               RoundDiv(rig.heights_mm[i] * (ticks[i] - t) + rig.heights_mm[i + 1] * t, ticks[i]));
}

Vec3i Offset(const BipedStances& rig, Durations ticks, const BodyPosture& p) {
    return {p.lean_mm(), Height(rig, ticks, p) - rig.heights_mm[0], 0};
}

// Callers reject inputs that could exceed the budget before appending; the
// guard keeps the write in bounds where the compiler cannot see that check.
void Append(SweepShapeSet& set, SweepShape shape, Vec3i offset) {
    if (set.count >= set.shapes.size())
        return;
    shape.a = shape.a + offset;
    shape.b = shape.b + offset;
    shape.index = static_cast<std::uint8_t>(set.count);
    set.shapes[set.count++] = shape;
}

// A transition keeps the supporting foot. The upper end follows the
// interpolated ceiling and the moving volumes persist into the next sweep.
SweepShapeSet Shapes(const BipedStances& rig,
                     Durations ticks,
                     const BodyPosture& p,
                     std::span<const SweepShape> carried) {
    const std::size_t i = p.phase == 0 ? 0 : p.phase <= ticks[0] ? 1 : 2;
    auto set = rig.sets[i];
    const auto height = Height(rig, ticks, p);
    for (std::size_t n = 0; n < set.count; ++n) {
        auto& shape = set.shapes[n];
        if (shape.box()) {
            // A rigid box translates with the top of the stance.
            shape.a.y += height - rig.heights_mm[i];
            shape.b = shape.a;
        } else {
            shape.b.y = std::max(shape.a.y, shape.b.y + height - rig.heights_mm[i]);
        }
    }
    const auto offset = Offset(rig, ticks, p);
    for (std::size_t n = 0; n < rig.upper.count; ++n)
        Append(set, rig.upper.shapes[n], offset);
    const auto grip = CarryOffset(carried, offset);
    for (const auto& shape : carried)
        Append(set, shape, grip);
    return set;
}

SweepFault Fits(const SweepShapeSet& before,
                const SweepShapeSet& next,
                const BodyState& state,
                const CandidateSet& candidates,
                WorkBudget& budget,
                bool& clear) {
    if (!WorkBudget::take(budget.casts, kSweepCastBudget))
        return SweepFault::CastBudget;
    const SweepPose at{state.position_mm, state.yaw};
    clear = true;
    // Compare each obstacle separately. A resting foot touching the floor
    // must never mask new penetration into a different object overhead.
    for (const auto& obstacle : candidates.view()) {
        const std::span<const SweepCandidate> one(&obstacle, 1);
        SweepFault fault{};
        const auto grown = Separation(next, at, one, kToiOne, fault);
        if (fault != SweepFault::None)
            return fault;
        if (grown >= 0)
            continue;
        const auto old = Separation(before, at, one, kToiOne, fault);
        if (fault != SweepFault::None)
            return fault;
        if (grown < old) {
            clear = false;
            break;
        }
    }
    return SweepFault::None;
}

SweepFault SweepUpper(std::span<const SweepShape> upper,
                      Vec3i from,
                      Vec3i to,
                      const BodyState& state,
                      const CandidateSet& candidates,
                      WorkBudget& budget,
                      std::uint32_t& fraction) {
    fraction = kToiOne;
    if (from == to)
        return SweepFault::None;
    SweepShapeSet moving;
    for (const auto& shape : upper)
        Append(moving, shape, from);
    const auto delta = RotateYaw(RotationOf(state.yaw), to - from);
    SweepMotion motion;
    motion.start = {state.position_mm, state.yaw};
    motion.delta_mm = {
        static_cast<int>(delta.x), static_cast<int>(delta.y), static_cast<int>(delta.z)};
    motion.window_begin = kToiOne;
    CastResult cast;
    const auto fault = RelativeCast(moving, motion, candidates.view(), budget, cast);
    fraction = cast.toi();
    return fault;
}

void SelectGoal(const ResolvedTick& tick,
                const PostureRequest& request,
                Durations ticks,
                BodyPosture& p) {
    if (request.target) {
        p.goal = static_cast<std::uint8_t>(*request.target);
        return;
    }
    for (const auto& start : tick.started) {
        if (start.edge.verb_namespace != verbs::kCore || start.edge.verb != verbs::kStanceStep)
            continue;
        const auto trim = tick.input.axes[static_cast<std::size_t>(BodyAxis::StanceTrim)];
        // V1 stance_step has no payload. Pressing again mid-transition
        // reverses it. At crouch a positive trim requests the higher stance.
        const bool up = p.phase != Stop(p.goal, ticks) ? p.phase < Stop(p.goal, ticks)
                                                       : p.goal == 2 || (p.goal == 1 && trim > 0);
        p.goal = static_cast<std::uint8_t>(std::clamp(p.goal + (up ? -1 : 1), 0, 2));
    }
}
} // namespace

Vec3i TorsoOffset(const BipedStances& rig, const SweepShapeSet& shapes, std::size_t carried) {
    if (shapes.count < rig.upper.count + carried)
        return {}; // initial standing capsule
    return shapes.shapes[shapes.count - rig.upper.count - carried].a - rig.upper.shapes[0].a;
}

Vec3i CarryOffset(std::span<const SweepShape> carried, Vec3i offset) {
    // Tuck the grip up as the torso lowers, leaving room above the feet on a slope.
    constexpr std::int64_t kClearanceMm = 240;
    for (const auto& shape : carried)
        offset.y = std::max(offset.y,
                            kClearanceMm + ShapeExtent(shape).y - std::min(shape.a.y, shape.b.y));
    return offset;
}

std::int32_t BodyPosture::lean_mm() const {
    return static_cast<int>(RoundDiv(lean_quarters, 4));
}
std::int32_t BodyPosture::roll() const {
    return static_cast<int>(RoundDiv(lean_quarters * 12 * 256, 1000));
}

SweepFault CompileStances(const RigGeometry& rig, BipedStances& out) {
    if (rig.plan != RigPlan::Biped || rig.stances.size() < 3 || rig.roles.size() > kMaxRigFrames ||
        rig.eyeRoles.empty() || rig.eyeRoles.size() > 2 || rig.eyeRoles.front() >= rig.roles.size())
        return SweepFault::BadShape;
    BipedStances pose;
    if (!rig.gait.empty()) {
        if (rig.gait.front().stride <= 0)
            return SweepFault::BadShape;
        pose.stride_um = rig.gait.front().stride;
    }
    for (std::size_t i = 0; i < 3; ++i) {
        auto& set = pose.sets[i];
        const auto fault = CompileShapeSet(rig, i, set);
        if (fault != SweepFault::None)
            return fault;
        if (set.count + 3 > kSweepShapeBudget)
            return SweepFault::ShapeBudget;
        for (std::size_t j = 0; j < set.count; ++j) {
            const auto& s = set.shapes[j];
            const auto extent = ShapeExtent(s).y;
            if (s.a.y < extent || s.b.y < s.a.y || s.b.y + extent > 10000)
                return SweepFault::BadShape;
            pose.heights_mm[i] = std::max(pose.heights_mm[i], static_cast<int>(s.b.y + extent));
        }
        if (i && pose.heights_mm[i] >= pose.heights_mm[i - 1])
            return SweepFault::BadShape;
    }
    const auto scale = [&](int mm) {
        return RoundDiv(mm * pose.heights_mm[0], 1800);
    };
    pose.trim_limit_mm = static_cast<int>(scale(100));
    const Vec3i eye{RoundDiv(rig.viewOrigin.x, 1000),
                    RoundDiv(rig.viewOrigin.y, 1000),
                    RoundDiv(rig.viewOrigin.z, 1000)};
    if (eye.y <= 0 || eye.y > pose.heights_mm[0] || pose.heights_mm[2] < scale(550))
        return SweepFault::BadShape;
    const auto volume = [&](Vec3i at, int radius) {
        Append(pose.upper, {rig.eyeRoles.front(), 0, at, at, scale(radius)}, {});
    };
    volume({0, pose.heights_mm[0] - scale(300), 0}, 140); // torso
    volume({0, pose.heights_mm[0] - scale(110), 0}, 110); // head
    volume(eye, 25);
    out = pose;
    return SweepFault::None;
}

void AdvanceFreeLook(BodyPosture& p, const TickInput& input, bool allowed) {
    if (!allowed) {
        p.look_yaw = p.look_pitch = 0;
        p.recenter = 0;
    } else if (input.held & kHeldFreeLook) {
        p.look_yaw = static_cast<std::int16_t>(
            std::clamp(p.look_yaw + ClampLookDelta(input.look_yaw), -75 * 256, 75 * 256));
        p.look_pitch = static_cast<std::int16_t>(
            std::clamp(p.look_pitch + ClampLookDelta(input.look_pitch), -45 * 256, 45 * 256));
        p.recenter = 4;
    } else if (p.recenter) {
        const auto center = [&](int angle) {
            return static_cast<std::int16_t>(RoundDiv(angle * (p.recenter - 1), p.recenter));
        };
        p.look_yaw = center(p.look_yaw);
        p.look_pitch = center(p.look_pitch);
        --p.recenter;
    }
}

SweepFault AdvancePosture(const BipedStances& rig,
                          Durations ticks,
                          const ResolvedTick& tick,
                          const PostureRequest& request,
                          BodyPosture& p,
                          BodyState& state,
                          SweepShapeSet& shapes,
                          const CandidateSet& candidates,
                          WorkBudget& budget) {
    if (candidates.fault != SweepFault::None)
        return candidates.fault;
    if (candidates.count > kSweepCandidateBudget)
        return SweepFault::CandidateOverflow;
    if (ticks[0] < 1 || ticks[0] > 100 || ticks[1] < 1 || ticks[1] > 100 ||
        p.phase > ticks[0] + ticks[1] || p.goal > 2 || rig.upper.count == 0 ||
        (request.target && *request.target > Stance::Prone))
        return SweepFault::BadShape;
    if (request.carried.size() > kMaxRigHeldShapes || rig.upper.count > kSweepShapeBudget)
        return SweepFault::ShapeBudget;
    for (const auto& set : rig.sets)
        if (!set.count || set.count + rig.upper.count + request.carried.size() > kSweepShapeBudget)
            return SweepFault::ShapeBudget;
    const auto sweep = [&](Vec3i from, Vec3i to, std::uint32_t& fraction) {
        const auto fault = SweepUpper({rig.upper.shapes.data(), rig.upper.count},
                                      from,
                                      to,
                                      state,
                                      candidates,
                                      budget,
                                      fraction);
        if (fault != SweepFault::None || request.carried.empty())
            return fault;
        std::uint32_t held = 0;
        const auto result = SweepUpper(request.carried,
                                       CarryOffset(request.carried, from),
                                       CarryOffset(request.carried, to),
                                       state,
                                       candidates,
                                       budget,
                                       held);
        fraction = std::min(fraction, held);
        return result;
    };
    const auto offset = [&](const BodyPosture& pose) {
        return Offset(rig, ticks, pose);
    };
    const auto build = [&](const BodyPosture& pose) {
        return Shapes(rig, ticks, pose, request.carried);
    };
    p.blocked = 0;
    SelectGoal(tick, request, ticks, p);
    const auto goal = Stop(p.goal, ticks);
    const auto try_raise = [&](BodyPosture trial, std::uint8_t flag) {
        bool clear = false;
        const auto fault = Fits(shapes, build(trial), state, candidates, budget, clear);
        if (fault != SweepFault::None)
            return fault;
        std::uint32_t fraction = 0;
        if (clear) {
            const auto swept = sweep(offset(p), offset(trial), fraction);
            if (swept != SweepFault::None)
                return swept;
        }
        if (!clear || fraction < kToiOne)
            p.blocked |= flag;
        return SweepFault::None;
    };
    if (goal != p.phase) {
        BodyPosture next = p;
        next.phase = static_cast<std::uint8_t>(p.phase + (goal > p.phase ? 1 : -1));
        BodyPosture check = next;
        // Test the entire adjacent expansion before starting it, and again on
        // every tick in case a roof moves into the way.
        if (goal < p.phase)
            check.phase = static_cast<std::uint8_t>(p.phase > ticks[0] ? ticks[0] : 0);
        if (auto f = try_raise(check, kBlockedStance); f != SweepFault::None)
            return f;
        if (!(p.blocked & kBlockedStance)) {
            p.phase = next.phase;
            for (int i = 0; i < 3; ++i)
                if (p.phase == Stop(i, ticks))
                    state.posture = static_cast<std::uint8_t>(i);
            shapes = build(p);
        }
    }
    auto trim = tick.input.axes[static_cast<std::size_t>(BodyAxis::StanceTrim)];
    BodyPosture adjusted = p;
    adjusted.trim_mm = static_cast<std::int16_t>(RoundDiv(trim * rig.trim_limit_mm, kAxisMax));
    if (adjusted.trim_mm != p.trim_mm) {
        if (auto f = try_raise(adjusted, kBlockedTrim); f != SweepFault::None)
            return f;
        if (!(p.blocked & kBlockedTrim))
            p.trim_mm = adjusted.trim_mm;
    }

    const int lean = tick.input.axes[static_cast<std::size_t>(BodyAxis::Lean)];
    const int desired = !lean && request.lean_lock
                            ? p.lean_quarters
                            : static_cast<int>(RoundDiv(lean * 1000, kAxisMax));
    auto next = p;
    const int step = std::clamp(desired - p.lean_quarters, -250, 250);
    next.lean_quarters = static_cast<std::int16_t>(p.lean_quarters + step);
    std::uint32_t fraction = 0;
    if (auto f = sweep(offset(p), offset(next), fraction); f != SweepFault::None)
        return f;
    if (fraction < kToiOne) {
        p.blocked |= kBlockedLean;
        next.lean_quarters = static_cast<std::int16_t>(
            p.lean_quarters + step * static_cast<int>(fraction) / static_cast<int>(kToiOne));
    }
    p.lean_quarters = next.lean_quarters;
    shapes = build(p);
    return SweepFault::None;
}
} // namespace luminumbra::body
