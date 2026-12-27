#include "body/GroundActions.h"

#include "animation/BodyRootPath.h"

#include <algorithm>
#include <cstdlib>
#include <utility>

namespace luminumbra::body {
namespace {
constexpr std::uint8_t kRearmTicks = 12;

const ResolvedFeature* Actions(const BodyProfile& profile) {
    const auto* feature = profile.find("ground.actions");
    constexpr auto writes = kWriteRoot | kWriteAction | kWriteCost;
    if (!feature || feature->residency != FeatureResidency::Authority || feature->api_major != 1 ||
        feature->phase != 2 || (feature->writes & writes) != writes || !feature->module_verbs ||
        feature->queries < 8 || feature->state_schema != kGroundSchema ||
        feature->state_bytes != kGroundBytes)
        return nullptr;
    return feature;
}

template<class Memory, class Visit>
void Fields(Memory& m, Visit field) {
    field(m.sequence);
    field(m.x);
    field(m.z);
    field(m.rearm);
    field(m.consecutive);
    field(m.impact_mm_s);
}

bool IsJump(const BodyEdge& edge) {
    return edge.verb_namespace == verbs::kCore && edge.verb == verbs::kJump;
}

GroundAction Requested(const BodyEdge& edge) {
    if (edge.verb_namespace != verbs::kModule)
        return GroundAction::None;
    switch (static_cast<GroundVerb>(edge.verb)) {
        case GroundVerb::Slide:
            return GroundAction::Slide;
        case GroundVerb::Dive:
            return GroundAction::Dive;
        case GroundVerb::Dolphin:
            return GroundAction::Dolphin;
        default:
            return GroundAction::None;
    }
}

const ResolvedFeature* Permission(const BodyProfile& profile, const BodyEdge& edge) {
    if (IsJump(edge))
        return profile.find("ground.jump");
    switch (Requested(edge)) {
        case GroundAction::Slide:
            return profile.find("ground.slide");
        case GroundAction::Dive:
            return profile.find("ground.dive");
        case GroundAction::Dolphin:
            return profile.find("ground.dolphin");
        default:
            return nullptr;
    }
}

void Finish(BodyState& state, GroundMemory& memory) {
    if (ActiveGroundAction(state) == GroundAction::Slide)
        memory.rearm = kRearmTicks;
    state.action_id = 0;
    state.action_phase = 0;
    state.action_start_tick = 0;
    memory.sequence = 0;
    memory.x = memory.z = 0;
}

void Start(BodyState& state, GroundAction action) {
    state.action_id = static_cast<std::uint32_t>(action);
    state.action_start_tick = state.tick;
    state.action_phase = 0;
}

Vec3i Heading(const TickInput& input, std::int32_t yaw, std::uint8_t sector) {
    Vec3i wish{input.axes[0], 0, input.axes[1]};
    if (sector)
        return RotateYaw(RotationOf(yaw + (sector - 1) * 45 * 256), {0, 0, kQ15One});
    if (wish == Vec3i{})
        return {};
    // Scale first so small diagonal stick inputs have a precise length.
    const auto n = NormalQ15({wish.x * 16384, 0, wish.z * 16384});
    return RotateYaw(RotationOf(yaw), {n[0], 0, n[2]});
}

Vec3i Horizontal(const BodyState& state) {
    return {state.velocity_mm_s[0], 0, state.velocity_mm_s[2]};
}

Vec3i Scale(Vec3i v, std::int64_t length, std::int64_t divisor) {
    return {RoundDiv(v.x * length, divisor), 0, RoundDiv(v.z * length, divisor)};
}

void Slide(const DecideInput& in, const MotionProfile& motion, int sprint, Decision& out) {
    const auto& old = in.previous;
    const auto velocity = Horizontal(old);
    const auto speed = Length(velocity);
    if (speed == 0) {
        out.velocity_mm_s = {};
        return;
    }
    auto heading = Scale(velocity, kQ15One, speed);
    const auto wish = Heading(in.resolved.input, old.yaw + out.delta_yaw, 0);
    if (wish != Vec3i{}) {
        const auto turn = RotationOf(Cross(heading, wish).y < 0 ? -5 * 256 : 5 * 256);
        const auto limit = RotateYaw(turn, heading);
        heading = Dot(heading, wish) >= Dot(heading, limit) ? wish : limit;
    }
    // Tangent rise has the opposite sign to the normal's horizontal
    // projection. Gravity accelerates downhill and brakes uphill.
    const auto& n = old.support.normal;
    const auto rise = -RoundDiv(heading.x * n[0] + heading.z * n[2], n[1]);
    const auto slope =
        RoundDiv(-rise * motion.gravity_per_tick_mm_s, Length({heading.x, rise, heading.z}));
    const auto next = std::clamp<std::int64_t>(speed - 200 + slope, 0, RoundDiv(sprint * 5LL, 4));
    const auto v = Scale(heading, next, kQ15One);
    out.velocity_mm_s = {static_cast<int>(v.x), 0, static_cast<int>(v.z)};
}

SweepFault Dive(const BodyState& state,
                const GroundMemory& memory,
                const MotionProfile& motion,
                Decision& out) {
    const auto& path = DivePath(ActiveGroundAction(state));
    if (state.action_phase >= path.steps.size())
        return SweepFault::BadShape;
    // Always use this tick's nominal delta. Blocked motion is never repaid.
    const auto& step = path.steps[state.action_phase];
    const auto v = Scale({memory.x, 0, memory.z}, step.z * kTickDivisor, kQ15One);
    const auto y = step.y * kTickDivisor +
                   (state.support.kind == SupportKind::None ? motion.gravity_per_tick_mm_s : 0LL);
    if (!std::in_range<std::int32_t>(y))
        return SweepFault::ArithmeticOverflow;
    out.velocity_mm_s = {static_cast<int>(v.x), static_cast<int>(y), static_cast<int>(v.z)};
    return SweepFault::None;
}

// Build the exact foot-anchored action set, including the mapped upper and
// carried volumes, through the same posture builder used for walking.
SweepFault ActionShapes(const BipedModules& biped,
                        Stance stance,
                        const BodyState& state,
                        const CandidateSet& set,
                        WorkBudget& budget,
                        SweepShapeSet& shapes) {
    BodyPosture pose;
    pose.phase = pose.goal = static_cast<std::uint8_t>(stance);
    BodyState trial = state;
    return AdvancePosture(biped.stances,
                          {1, 1},
                          {},
                          {stance, false, biped.input.posture.carried},
                          pose,
                          trial,
                          shapes,
                          set,
                          budget);
}

bool SetStance(const BodyProfile& profile, BodyState& state, Stance stance) {
    BipedMemory memory;
    const auto preset = MotionPreset(profile);
    if (!preset || !ReadBiped(profile, state, memory))
        return false;
    const auto& ticks = Tuning(*preset).stance_ticks;
    auto& pose = memory.pose;
    state.posture = pose.goal = static_cast<std::uint8_t>(stance);
    pose.phase = static_cast<std::uint8_t>(
        stance == Stance::Stand ? 0 : ticks[0] + (stance == Stance::Prone ? ticks[1] : 0));
    pose.trim_mm = pose.lean_quarters = pose.blocked = 0;
    state.gait = 0;
    return WriteBiped(profile, memory, state);
}

} // namespace

bool WriteGround(const BodyProfile& profile, const GroundMemory& memory, BodyState& state) {
    const auto* feature = Actions(profile);
    if (!feature)
        return false;
    auto& slices = state.modules;
    auto it = std::lower_bound(
        slices.begin(), slices.end(), feature->module, [](const ModuleSlice& slice, auto id) {
            return slice.module_id < id;
        });
    if (it == slices.end() || it->module_id != feature->module) {
        if (slices.size() >= profile.limits.modules)
            return false;
        it = slices.insert(it, {feature->module, kGroundSchema, {}});
    }
    auto& bytes = it->bytes;
    bytes.clear();
    Fields(memory, [&](auto value) {
        for (std::size_t i = 0; i < sizeof(value); ++i)
            bytes.push_back(
                static_cast<std::uint8_t>(static_cast<std::uint32_t>(value) >> (8 * i)));
    });
    return bytes.size() == kGroundBytes;
}

bool ReadGround(const BodyProfile& profile, const BodyState& state, GroundMemory& out) {
    const auto* feature = Actions(profile);
    if (!feature || state.action_id > static_cast<std::uint32_t>(GroundAction::Downed) ||
        state.medium > static_cast<std::uint8_t>(SurfaceMode::Air))
        return false;
    GroundMemory memory;
    const auto it =
        std::find_if(state.modules.begin(), state.modules.end(), [&](const auto& slice) {
            return slice.module_id == feature->module;
        });
    if (it == state.modules.end()) {
        if (state.tick != 0 || state.action_id != 0)
            return false;
    } else {
        if (it->version != kGroundSchema || it->bytes.size() != kGroundBytes)
            return false;
        std::size_t offset = 0;
        Fields(memory, [&]<class T>(T& field) {
            std::uint32_t value = 0;
            for (std::size_t i = 0; i < sizeof(T); ++i)
                value |= static_cast<std::uint32_t>(it->bytes.at(offset++)) << (8 * i);
            field = static_cast<T>(value);
        });
    }
    const auto action = ActiveGroundAction(state);
    const bool voluntary = action == GroundAction::Slide || Diving(action);
    const auto norm = Length({memory.x, 0, memory.z});
    if (memory.rearm > kRearmTicks || memory.consecutive > 1 || memory.impact_mm_s < 0 ||
        (memory.sequence != 0) != voluntary ||
        (Diving(action) ? std::abs(norm - kQ15One) > 3 : norm != 0) ||
        state.action_start_tick > state.tick ||
        (action == GroundAction::None
             ? state.action_start_tick != 0 || state.action_phase != 0
             : state.action_start_tick == 0 || state.action_phase > ActionDuration(action)))
        return false;
    out = memory;
    return true;
}

SweepFault
GroundActions::Prepare(const MediumView& view, const CollisionLease& lease, OwnerToken owner) {
    const auto& state = entry.ledger.state();
    const auto& profile = biped.profile;
    if (frozen.fault != SweepFault::None)
        return fault = frozen.fault;
    if (frozen.count > kSweepCandidateBudget)
        return fault = SweepFault::CandidateOverflow;
    if (entry.profile.gravity_per_tick_mm_s < 0 || !MotionPreset(profile) ||
        !ReadGround(profile, state, memory) ||
        !ResolveResources(profile, biped.input.load, state, modifiers))
        return fault = SweepFault::BadShape;
    water.consecutive = memory.consecutive;
    const auto* buoyancy = profile.find("buoyancy");
    if (buoyancy && (profile.physical.media & kMediumWater)) {
        if (buoyancy->residency != FeatureResidency::Authority || buoyancy->api_major != 1 ||
            buoyancy->phase != 1 || !(buoyancy->writes & kWriteAdditive) || !buoyancy->queries)
            return fault = SweepFault::BadShape;
        return fault = ReadSurface(view, lease, owner, state, profile, work, water);
    }
    water.mode = state.support.kind == SupportKind::None ? SurfaceMode::Air : SurfaceMode::Dry;
    return fault = SweepFault::None;
}

LegalityVerdict GroundActions::Legal(const LegalityQuery& query) {
    const auto refuse = [](GroundRefusal reason) {
        return LegalityVerdict::Refuse(static_cast<std::uint8_t>(reason));
    };
    const auto& old = entry.ledger.state();
    const auto& edge = query.queued.edge;
    const auto& profile = biped.profile;
    const auto active = ActiveGroundAction(old);
    if (fault != SweepFault::None || !profile.verbs.Supports(edge) ||
        biped.input.load.condition.inactive())
        return refuse(GroundRefusal::Disabled);
    if (!query.started_this_tick.empty())
        return LegalityVerdict::Wait();
    const bool module = edge.verb_namespace == verbs::kModule;
    if (module && (edge.module != Actions(profile)->module || edge.target || edge.seat))
        return refuse(GroundRefusal::Payload);
    if (module && edge.verb == static_cast<std::uint8_t>(GroundVerb::Cancel)) {
        if (!edge.addressed || !memory.sequence || *edge.addressed != memory.sequence ||
            edge.sector)
            return refuse(GroundRefusal::Payload);
        const bool allowed = active == GroundAction::Slide ? old.action_phase >= 4
                                                           : Diving(active) && old.action_phase < 2;
        return allowed ? LegalityVerdict::Start() : refuse(GroundRefusal::Committed);
    }
    if (edge.verb_namespace == verbs::kCore && edge.verb == verbs::kStanceStep)
        return active == GroundAction::None ? LegalityVerdict::Start() : LegalityVerdict::Wait();
    const auto action = Requested(edge);
    const auto* policy = Permission(profile, edge);
    if (!policy || policy->residency != FeatureResidency::Authority || policy->api_major != 1 ||
        policy->phase != 2 ||
        (MotionPreset(profile) == BipedPreset::Milsim &&
         (action == GroundAction::Slide || action == GroundAction::Dolphin)))
        return refuse(GroundRefusal::Disabled);
    if (edge.addressed || (edge.sector && !Diving(action)))
        return refuse(GroundRefusal::Payload);
    if (action == GroundAction::Slide && (memory.rearm || active == GroundAction::Slide))
        return refuse(GroundRefusal::Rearm);
    const bool interrupt = IsJump(edge) && active == GroundAction::Slide && old.action_phase >= 4;
    if ((active != GroundAction::None && !interrupt) || water.mode == SurfaceMode::Swim ||
        old.support.kind == SupportKind::None)
        return LegalityVerdict::Wait();
    if (modifiers.stamina_enabled && old.stamina < policy->cost)
        return refuse(GroundRefusal::Stamina);
    if (IsJump(edge))
        return LegalityVerdict::Start();
    // Gait 2 is the biped's resolved sprint, not a held button.
    if (action != GroundAction::Dive &&
        (old.gait != 2 || !modifiers.sprint_allowed ||
         (action == GroundAction::Slide && Length(Horizontal(old)) < 4500)))
        return refuse(GroundRefusal::Sprint);
    const auto stance = action == GroundAction::Slide ? Stance::Crouch : Stance::Prone;
    fault = ActionShapes(biped, stance, old, frozen, work, travel);
    if (fault != SweepFault::None)
        return LegalityVerdict::Wait();
    if (!WorkBudget::take(work.casts, kSweepCastBudget)) {
        fault = SweepFault::CastBudget;
        return LegalityVerdict::Wait();
    }
    const auto gap = Separation(travel, {old.position_mm, old.yaw}, frozen.view(), 0, fault);
    if (fault != SweepFault::None || gap < -kDistanceSlackMm)
        return refuse(GroundRefusal::Clearance);
    return LegalityVerdict::Start();
}

SweepFault GroundActions::Decide(const DecideInput& raw, BodyState& proposed, Decision& out) {
    const bool down = biped.input.load.condition.inactive();
    const ResolvedTick idle;
    const DecideInput in{raw.key, raw.previous, down ? idle : raw.resolved};
    if (fault != SweepFault::None)
        return fault;
    const auto& profile = biped.profile;
    const auto& motion = entry.profile;
    if (memory.rearm)
        --memory.rearm;
    memory.consecutive = water.consecutive;
    memory.impact_mm_s = 0;
    proposed.medium = static_cast<std::uint8_t>(water.mode);
    const bool swimming = water.mode == SurfaceMode::Swim;
    if ((down || swimming) && proposed.action_id != 0) {
        Finish(proposed, memory);
        // Knockdown may replace the usual ground posture step.
        if (down && !WriteGround(profile, memory, proposed))
            return SweepFault::BadShape;
    }

    bool jump = false;
    std::uint16_t cost = 0;
    for (const auto& start : in.resolved.started) {
        const auto& edge = start.edge;
        // The hands number their own verbs from one as well.
        if (edge.verb_namespace == verbs::kModule && edge.module != Actions(profile)->module)
            continue;
        if (IsJump(edge) || (edge.verb_namespace == verbs::kModule &&
                             edge.verb == static_cast<std::uint8_t>(GroundVerb::Cancel))) {
            Finish(proposed, memory);
            jump = IsJump(edge);
        }
        const auto action = Requested(edge);
        if (action != GroundAction::None) {
            Start(proposed, action);
            memory.sequence = edge.sequence;
            if (Diving(action)) {
                auto heading = Heading(in.resolved.input, in.previous.yaw, edge.sector);
                if (heading == Vec3i{})
                    heading = Heading(in.resolved.input, in.previous.yaw, 1);
                memory.x = static_cast<std::int16_t>(
                    std::clamp<std::int64_t>(heading.x, -kAxisMax, kAxisMax));
                memory.z = static_cast<std::int16_t>(
                    std::clamp<std::int64_t>(heading.z, -kAxisMax, kAxisMax));
            }
        }
        if (const auto* policy = Permission(profile, edge); policy && modifiers.stamina_enabled)
            cost = static_cast<std::uint16_t>(policy->cost);
    }
    const auto active = ActiveGroundAction(proposed);
    // Apply wade pace to the target, never repeatedly to achieved velocity.
    // During a commitment the action owns propulsion and its start debit.
    ResolvedTick control;
    control.input = in.resolved.input;
    if (water.mode == SurfaceMode::Wade)
        control.input.pace = static_cast<std::uint16_t>(RoundDiv(7LL * control.input.pace, 10));
    if (active != GroundAction::None || swimming || jump)
        control.input.held &= ~kHeldSprint;
    auto gait = biped;
    if (active == GroundAction::Slide)
        gait.input.turn_cap = std::min(gait.input.turn_cap, 5 * 256);
    const auto result = gait.Decide({in.key, in.previous, control}, proposed, out);
    if (result != SweepFault::None)
        return result;
    if (down) {
        out.delta_yaw = 0;
        out.pitch = in.previous.pitch;
    }
    if (active != GroundAction::None || jump)
        out.stamina_cost = cost;
    if (swimming) {
        proposed.support = {};
        proposed.gait = 0;
        return Swim(in, water, profile, motion, out);
    }
    if (jump)
        out.velocity_mm_s[1] = 5000;
    if (active == GroundAction::Downed || active == GroundAction::Stumble) {
        ConstrainRecovery(in.previous, out);
        proposed.gait = 0;
        return SweepFault::None;
    }
    if (active == GroundAction::None)
        return SweepFault::None;
    const auto stance = active == GroundAction::Slide ? Stance::Crouch : Stance::Prone;
    if (proposed.action_phase == 0) {
        if (!travel.count || !SetStance(profile, proposed, stance))
            return SweepFault::BadShape;
        out.travel_shapes = &travel;
    }
    proposed.gait = 0;
    if (Diving(active))
        return Dive(proposed, memory, motion, out);
    // The previous motion step already resolved the exact support face.
    // A valid layered slope must also admit the first tick of a slide.
    const auto& support = in.previous.support;
    if (!(support.kind == SupportKind::Terrain ? WalkableTerrain(support.normal)
                                               : Walkable(support.normal)))
        return SweepFault::BadShape;
    const auto preset = MotionPreset(profile);
    if (!preset)
        return SweepFault::BadShape;
    const int sprint = static_cast<int>(RoundDiv(
        static_cast<std::int64_t>(Tuning(*preset).speeds[1]) * modifiers.speed_ppm, kRigUnit));
    Slide(in, motion, sprint, out);
    return SweepFault::None;
}

SweepFault
GroundActions::Candidates(const BodyState& proposed, CandidateSet& set, WorkBudget& budget) {
    // Propose has already included last tick's impulses. Save the incoming
    // speed before the solver clips it on the support.
    incident_y_mm_s = proposed.velocity_mm_s[1];
    if (proposed.support.kind == SupportKind::None)
        incident_y_mm_s -= entry.profile.gravity_per_tick_mm_s;
    budget = work;
    set = frozen;
    return set.fault;
}

bool GroundActions::Interrupt(BodyState& proposed) {
    Finish(proposed, memory);
    return WriteGround(biped.profile, memory, proposed);
}

SweepFault GroundActions::Posture(const DecideInput& in,
                                  BodyState& proposed,
                                  SweepShapeSet& shapes,
                                  const CandidateSet& candidates,
                                  WorkBudget& budget) {
    const auto& profile = biped.profile;
    const bool supported = proposed.support.kind != SupportKind::None;
    const bool swimming = water.mode == SurfaceMode::Swim;
    if (!swimming && !supported)
        proposed.medium = static_cast<std::uint8_t>(SurfaceMode::Air);
    else if (supported && water.mode == SurfaceMode::Air)
        proposed.medium = static_cast<std::uint8_t>(water.immersed_mm >= 250 ? SurfaceMode::Wade
                                                                             : SurfaceMode::Dry);

    const auto active = ActiveGroundAction(proposed);
    if (active == GroundAction::None) {
        const ResolvedTick idle;
        const DecideInput pose{
            in.key, in.previous, biped.input.load.condition.inactive() ? idle : in.resolved};
        if (auto f = biped.Posture(pose, proposed, shapes, candidates, budget);
            f != SweepFault::None)
            return f;
    } else {
        const auto duration = ActionDuration(active);
        if (proposed.action_phase < duration)
            ++proposed.action_phase;
        if (active == GroundAction::Downed) {
            if (proposed.action_phase == duration) {
                bool clear = false;
                if (auto f = RecoverStanding(biped, proposed, shapes, candidates, budget, clear);
                    f != SweepFault::None)
                    return f;
                if (clear) {
                    if (!SetStance(profile, proposed, Stance::Stand))
                        return SweepFault::BadShape;
                    Finish(proposed, memory);
                }
            }
        } else if (proposed.action_phase == duration ||
                   (active == GroundAction::Slide &&
                    (!supported || Length(Horizontal(proposed)) < 2000)) ||
                   (active == GroundAction::Dive && !supported) ||
                   (active == GroundAction::Dolphin && !supported && incident_y_mm_s > 0 &&
                    proposed.velocity_mm_s[1] <= 0)) {
            Finish(proposed, memory);
        }
    }
    if (!swimming && supported && in.previous.support.kind == SupportKind::None) {
        if (auto f = LandingSpeed(proposed, candidates, incident_y_mm_s, memory.impact_mm_s);
            f != SweepFault::None)
            return f;
        const auto reaction = LandingReaction(memory.impact_mm_s);
        if (reaction != GroundAction::None) {
            Finish(proposed, memory);
            Start(proposed, reaction);
            proposed.gait = 0;
            if (reaction == GroundAction::Downed) {
                const auto f =
                    ActionShapes(biped, Stance::Prone, proposed, candidates, budget, shapes);
                if (f != SweepFault::None)
                    return f;
                if (!SetStance(profile, proposed, Stance::Prone))
                    return SweepFault::BadShape;
            }
        }
    }
    work = budget;
    if (!WriteGround(profile, memory, proposed))
        return SweepFault::BadShape;
    return SweepFault::None;
}

GroundActions::Snapshot GroundActions::Save() const {
    const auto& [b, e, f, w, m, wa, mod, tr, flt, inc] = *this;
    const auto& [p, st, inp] = b;
    (void)e;
    (void)f;
    (void)p;
    (void)st;
    return {inp, w, m, wa, mod, tr, flt, inc};
}

void GroundActions::Restore(const Snapshot& saved) {
    biped.input = saved.input;
    work = saved.work;
    memory = saved.memory;
    water = saved.water;
    modifiers = saved.modifiers;
    travel = saved.travel;
    fault = saved.fault;
    incident_y_mm_s = saved.incident_y_mm_s;
}

} // namespace luminumbra::body
