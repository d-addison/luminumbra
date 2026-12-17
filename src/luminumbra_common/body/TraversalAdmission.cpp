#include "body/TraversalAdmission.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <tuple>

namespace luminumbra::body {
namespace {

constexpr std::int64_t kRange = kSweepLocalRangeMm / 4;
constexpr std::int64_t kRailApproach = 400;
constexpr std::int64_t kHandRadius = 20;

constexpr int PeakTick(Traversal action) {
    return action == Traversal::Vault ? 7 : 13;
}

Vec3i Feet(const BodyState& state) {
    return {state.position_mm[0], state.position_mm[1], state.position_mm[2]};
}

Vec3i Forward(const BodyState& state) {
    const auto yaw = RotationOf(state.yaw);
    return {yaw.s, 0, yaw.c};
}

bool Near(Vec3i v) {
    return v.x >= -kRange && v.x <= kRange && v.y >= -kRange && v.y <= kRange && v.z >= -kRange &&
           v.z <= kRange;
}

Traversal Requested(const BodyEdge& edge, const ResolvedFeature& feature) {
    if (edge.verb_namespace == verbs::kCore && edge.verb == verbs::kJump)
        return Traversal::Jump;
    if (edge.verb_namespace == verbs::kModule && edge.module == feature.module &&
        feature.module_verbs && edge.verb >= static_cast<unsigned>(Traversal::Vault) &&
        edge.verb <= static_cast<unsigned>(Traversal::Climb))
        return static_cast<Traversal>(edge.verb);
    return Traversal::None;
}

struct Approach {
    GeometryId id;
    TraversalTag tag;
    Vec3i grip;
    Vec3i outward;
    Vec3i far_face;
    std::int64_t distance2;
    TraversalAdmission result;
};

// Reconstruct the face in fixed arithmetic from the same analytic box as
// BodySweep. In particular, never rank by floating-point face normals.
bool ApproachOf(const TraversalView& view,
                const BodyState& state,
                const TraversalDescriptor& descriptor,
                Approach& out) {
    const auto& id = descriptor.id;
    const bool ladder = descriptor.tag == TraversalTag::Ladder;
    if ((!ladder && descriptor.tag != TraversalTag::Ledge) || id.kind != GeometryKind::SolidFace ||
        id.primary > UINT32_MAX || id.face != (ladder ? 4 : 2) || id.cell != 0)
        return false;
    auto box_id = id;
    box_id.face = 0;
    const auto candidates = view.candidates.view();
    const auto it = std::find_if(candidates.begin(), candidates.end(), [&](const auto& c) {
        return c.kind == CandidateKind::Box && c.target.geometry == box_id;
    });
    if (it == candidates.end() || !Near(it->half_mm) || it->half_mm.y <= 0 || it->half_mm.x <= 0 ||
        it->half_mm.z <= 0)
        return false;
    Vec3i center{it->origin_mm[0], it->origin_mm[1], it->origin_mm[2]};
    for (const auto axis : it->origin_mm)
        if (axis < -kSweepWorldRangeMm || axis > kSweepWorldRangeMm)
            return false;
    center = center + Vec3i{it->delta_mm[0], it->delta_mm[1], it->delta_mm[2]};
    auto rotation = RotationOf(static_cast<std::int64_t>(it->yaw) + it->delta_yaw);
    const Vec3i feet = Feet(state);
    if (!Near(center - feet))
        return false;

    // A ledge tags the top. Use the rim opposing the body's +Z, which
    // stays fixed as the feet pass the centre. A ladder tags only face 4.
    if (!ladder && Dot(Forward(state), {rotation.s, 0, rotation.c}) > 0)
        rotation = {-rotation.c, -rotation.s};

    out.id = id;
    out.tag = descriptor.tag;
    out.outward = RotateYaw(rotation, {0, 0, kHandRadius + kTraversalGap + 2});
    auto& result = out.result;
    result.target = TraversalKey(id);
    result.top = center.y + it->half_mm.y;
    result.bottom = center.y - it->half_mm.y;
    const auto face = center + RotateYaw(rotation, {0, 0, it->half_mm.z});
    out.grip = {
        face.x, ladder ? std::clamp(feet.y, result.bottom, result.top) : result.top, face.z};
    const auto offset = out.grip - feet;
    out.distance2 = Dot(offset, offset);
    const auto inset = view.profile.physical.radius_mm + 20LL;
    result.rail = face + RotateYaw(rotation, {0, 0, inset});
    result.rail.y = feet.y;
    // Vault beyond the far face. A mantle or top exit lands inside the top.
    out.far_face = center + RotateYaw(rotation, {0, 0, -it->half_mm.z - inset});
    result.landing = center + RotateYaw(rotation, {0, 0, it->half_mm.z - inset});
    result.landing.y = result.top + kTraversalGap;
    return true;
}

std::uint32_t CastLimit(const TraversalView& view) {
    const auto* feature = view.profile.find("traversal");
    return feature ? std::min<std::uint32_t>(feature->queries, kSweepCastBudget) : 0U;
}

bool Clear(const TraversalView& view,
           const SweepShapeSet& shapes,
           Vec3i start,
           Vec3i end,
           std::int32_t yaw,
           WorkBudget& budget,
           TraversalAdmission& result) {
    const auto d = end - start;
    if (!Near(d)) {
        result.reason = RouteReason::Reach;
        return false;
    }
    // RelativeCast accounts for an admitted cast itself. Account for a
    // narrower profile refusing it before any work reaches the caster.
    const auto limit = CastLimit(view);
    if (budget.casts.accepted >= limit) {
        (void)WorkBudget::take(budget.casts, limit);
        result.fault = SweepFault::CastBudget;
        return false;
    }
    SweepMotion motion;
    motion.start = {{start.x, start.y, start.z}, yaw};
    motion.delta_mm = {static_cast<int>(d.x), static_cast<int>(d.y), static_cast<int>(d.z)};
    motion.window_begin = kToiOne; // preflight in the frozen end frame
    CastResult cast;
    result.fault = RelativeCast(shapes, motion, view.candidates.view(), budget, cast);
    if (cast.hit())
        result.reason = RouteReason::Clearance;
    return !cast.hit() && result.fault == SweepFault::None;
}

bool Reach(const TraversalView& view,
           const BodyState& state,
           Approach& approach,
           WorkBudget& budget) {
    auto& result = approach.result;
    auto grip = approach.grip;
    const auto feet = Feet(state);
    const auto height = view.profile.physical.height_mm;
    if (result.action == Traversal::Ladder)
        grip.y = std::min(result.top, feet.y + height / 2);
    // The fixture can lower the hand along the standing envelope. Measure
    // the remaining reach to the actual grip, including vertical excess.
    const Vec3i hand{
        feet.x, std::clamp(grip.y, feet.y + kHandRadius + kTraversalGap, feet.y + height), feet.z};
    const auto offset = grip - hand;
    const std::int64_t reach = view.limits.reach_mm;
    if (reach <= 0 || Dot(offset, offset) > reach * reach) {
        result.reason = RouteReason::Reach;
        return false;
    }
    SweepShapeSet sensor;
    sensor.count = 1;
    sensor.shapes[0].radius = kHandRadius;
    // Approach the grip from above when crossing onto the top.
    const auto offset_from_rim =
        feet.y >= result.top ? Vec3i{0, kHandRadius + kTraversalGap + 2, 0} : approach.outward;
    return Clear(view, sensor, hand, grip + offset_from_rim, 0, budget, result);
}

void Landing(const TraversalView& view,
             const BodyState& state,
             const SweepShapeSet& shapes,
             TraversalAdmission& result,
             bool active,
             WorkBudget& budget) {
    const bool vault = result.action == Traversal::Vault;
    auto& end = result.landing;
    ProbeHit support;
    result.fault = ProbeDown(view.candidates.view(),
                             end.x,
                             end.z,
                             result.top,
                             result.top - (vault ? 1350 : 0),
                             kToiOne,
                             budget,
                             support);
    if (result.fault != SweepFault::None)
        return;
    if (!support.hit || !Walkable(support.normal) ||
        (vault ? (!active &&
                  std::abs(support.y_mm - state.position_mm[1]) > kStepUpMm + kTraversalGap)
               : TraversalKey(support.target.geometry) != result.target)) {
        result.reason = RouteReason::Support;
        return;
    }
    result.support = TargetDigest(support.target);
    end.y = support.y_mm + kTraversalGap;
    if (!WorkBudget::take(budget.casts, CastLimit(view))) {
        result.fault = SweepFault::CastBudget;
        return;
    }
    const SweepPose pose{{end.x, end.y, end.z}, state.yaw};
    if (Separation(shapes, pose, view.candidates.view(), kToiOne, result.fault) < 0) {
        result.reason = RouteReason::Clearance;
        return;
    }
    // At the contact gap the cast can already report the landing itself.
    // Stop one millimetre above contact. The pose test above includes
    // the endpoint, and the step sweeps the actual touchdown.
    const Vec3i above{end.x, support.y_mm + kRailExitGap, end.z};
    if (!RootLed(result.action)) {
        end = above;
        const Vec3i across{end.x, support.y_mm + kRailCrossingGap, end.z};
        if (Clear(view, shapes, Feet(state), across, state.yaw, budget, result))
            Clear(view, shapes, across, above, state.yaw, budget, result);
        return;
    }
    if (active)
        return;
    const auto start = Feet(state);
    const auto facing = RotationOf(state.yaw);
    const auto local = UnrotateYaw(facing, end - start);
    const auto apex = result.top + kTraversalClearance - start.y;
    const auto ticks = TraversalTicks(result.action);
    auto from = start;
    for (int i = 1; i <= ticks; ++i) {
        auto to = start + RotateYaw(facing, TraversalPoint(result.action, local, apex, i));
        if (i == ticks)
            to.y = above.y;
        if (!Clear(view, shapes, from, to, state.yaw, budget, result))
            return;
        from = to;
    }
}

TraversalAdmission Inspect(const TraversalView& view,
                           const BodyState& state,
                           const SweepShapeSet& shapes,
                           Approach& approach,
                           bool active,
                           WorkBudget& budget) {
    auto& result = approach.result;
    const auto feet = Feet(state);
    if (!active && (Dot(Forward(state), approach.grip - feet) <= 0 ||
                    Dot(feet - approach.grip, approach.outward) <= 0))
        return {.reason = RouteReason::Reach};
    if (!active && approach.tag == TraversalTag::Ledge && result.action != Traversal::Climb) {
        if (state.support.kind == SupportKind::None)
            return {.reason = RouteReason::Support};
        ProbeHit ground;
        result.fault = ProbeDown(view.candidates.view(),
                                 feet.x,
                                 feet.z,
                                 feet.y + kContactGapMm,
                                 feet.y - kTraversalGap - 1,
                                 0,
                                 budget,
                                 ground);
        if (result.fault != SweepFault::None)
            return result;
        if (!ground.hit || !Walkable(ground.normal))
            return {.reason = RouteReason::Support};
        const auto height = result.top - ground.y_mm;
        const auto kind = height <= 1000 ? Traversal::Vault : Traversal::Mantle;
        if (height < 360 || height > 1800 ||
            (result.action != Traversal::None && result.action != kind))
            return {.reason = RouteReason::Step};
        result.action = kind;
    }
    if (result.action == Traversal::None)
        result.action = Traversal::Ladder;
    if (result.action == Traversal::Vault)
        result.landing = approach.far_face;
    if (result.action == Traversal::Ladder && approach.distance2 > kRailApproach * kRailApproach)
        return {.reason = RouteReason::Reach};
    const bool starting_vault = result.action == Traversal::Vault && !active;
    if (starting_vault && state.stamina < kVaultDebit)
        return {.reason = RouteReason::Stamina};
    // Release the hands once the body has risen over the lip. The target
    // and the far support stay mandatory all the way through touchdown.
    if ((!active || !RootLed(result.action) ||
         (state.action_phase < PeakTick(result.action) && feet.y < result.top)) &&
        !Reach(view, state, approach, budget))
        return result;
    if (RootLed(result.action) || feet.y >= result.top + kRailCrossingGap)
        Landing(view, state, shapes, result, active, budget);
    else if (!active && result.action == Traversal::Ladder)
        Clear(view, shapes, feet, result.rail, state.yaw, budget, result);
    if (starting_vault && result.reason == RouteReason::None && result.fault == SweepFault::None)
        result.debit = kVaultDebit;
    return result;
}

} // namespace

Vec3i TraversalPoint(Traversal action, Vec3i end, std::int64_t apex, int tick) {
    if (tick <= 0)
        return {};
    if (tick >= TraversalTicks(action))
        return end;
    // Horizontal progress in ten-thousandths, sampled from the easing
    // functions in the traversal fixture spec. The vault must clear the
    // far rim before the steep part of the descent.
    constexpr auto vault = std::to_array<int>(
        {0, 34, 160, 532, 1473, 3407, 6136, 8401, 9512, 9876, 9965, 9987, 10000});
    constexpr auto mantle =
        std::to_array<int>({0,    25,   110,  270,  525,  890,  1379, 2000, 2747, 3600, 4525,
                            5475, 6400, 7253, 8000, 8621, 9110, 9475, 9730, 9890, 9975, 10000});
    static_assert(vault.size() == TraversalTicks(Traversal::Vault) + 1);
    static_assert(mantle.size() == TraversalTicks(Traversal::Mantle) + 1);
    const auto index = static_cast<std::size_t>(tick);
    const auto fraction = action == Traversal::Vault ? vault[index] : mantle[index];
    const int peak = PeakTick(action);
    const int span = tick <= peak ? peak : TraversalTicks(action) - peak;
    const auto drop = tick <= peak ? apex : apex - end.y;
    const int offset = tick - peak;
    return {RoundDiv(end.x * fraction, 10000),
            apex - RoundDiv(drop * offset * offset, span * span),
            RoundDiv(end.z * fraction, 10000)};
}

BodyKey TraversalKey(const GeometryId& id) {
    return {BodyKind::Other, (id.primary << 32) | id.subshape, id.generation};
}

TraversalAdmission AdmitTraversal(const TraversalView& view,
                                  const BodyState& state,
                                  const SweepShapeSet& shapes,
                                  const BodyEdge& edge,
                                  std::uint8_t grace,
                                  WorkBudget& budget,
                                  Traversal active) {
    const auto& profile = view.profile;
    const auto* feature = profile.find("traversal");
    if (!feature || feature->residency != FeatureResidency::Authority ||
        !(profile.capabilities & kCapBipedGait) || profile.plan != RigPlan::Biped ||
        !(profile.physical.media & kMediumGround) || !profile.verbs.Supports(edge))
        return {.reason = RouteReason::Disabled};
    if (view.candidates.fault != SweepFault::None)
        return {.fault = view.candidates.fault};
    if (!shapes.count || shapes.count > kSweepShapeBudget || profile.physical.height_mm < 100 ||
        profile.physical.height_mm > kRange || profile.physical.radius_mm <= 0 ||
        profile.physical.radius_mm > kRange)
        return {.fault = SweepFault::BadShape};
    if (view.candidates.count > kSweepCandidateBudget || view.descriptors.size() > kViewSolidBudget)
        return {.fault = SweepFault::CandidateOverflow};
    for (const auto axis : state.position_mm)
        if (axis < -kSweepWorldRangeMm || axis > kSweepWorldRangeMm)
            return {.fault = SweepFault::OutOfRange};

    const bool follow = active != Traversal::None;
    const auto requested = follow ? active : Requested(edge, *feature);
    const bool jump = requested == Traversal::Jump;
    if (view.link) {
        if (!view.grid || view.link->mode != (jump ? TravelMode::Jump : TravelMode::Traverse))
            return {.reason = RouteReason::Invalid};
        // Stamina gates entry. Recheck the corridor and policy without
        // requiring a second reserve after spending the first one.
        const auto available = follow ? view.link->stamina : state.stamina;
        const auto reason = CheckLink({profile, view.limits, available}, *view.grid, *view.link);
        if (reason != RouteReason::None)
            return {.reason = reason};
    }
    if (jump) {
        if (!view.limits.jump_enabled)
            return {.reason = RouteReason::Disabled};
        if (feature->cost < 0 || feature->cost > state.stamina)
            return {.reason = RouteReason::Stamina};
        if (state.support.kind == SupportKind::None && !grace)
            return {.reason = RouteReason::Support};
        return {.action = Traversal::Jump, .debit = static_cast<std::uint16_t>(feature->cost)};
    }
    if (!view.limits.traversal_enabled || !view.free_hands ||
        (requested == Traversal::None &&
         (edge.verb_namespace != verbs::kCore || edge.verb != verbs::kTraverse ||
          (!edge.target && !view.contextual))))
        return {.reason = RouteReason::Disabled};

    std::vector<Approach> choices;
    for (const auto& descriptor : view.descriptors) {
        if (edge.target && TraversalKey(descriptor.id) != *edge.target)
            continue;
        if (requested != Traversal::None &&
            (descriptor.tag == TraversalTag::Ladder) != (requested == Traversal::Ladder))
            continue;
        Approach a{};
        a.result.action = requested;
        if (ApproachOf(view, state, descriptor, a))
            choices.push_back(a);
    }
    std::sort(choices.begin(), choices.end(), [](const auto& a, const auto& b) {
        return std::tie(a.distance2, a.id) < std::tie(b.distance2, b.id);
    });
    TraversalAdmission first{.reason = RouteReason::Blocked};
    for (auto& choice : choices) {
        const auto result = Inspect(view, state, shapes, choice, follow, budget);
        if (result.fault != SweepFault::None || result.reason == RouteReason::None)
            return result;
        if (&choice == &choices.front())
            first = result;
    }
    return first;
}
} // namespace luminumbra::body
