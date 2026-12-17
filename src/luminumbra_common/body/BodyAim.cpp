#include "body/BodyAim.h"

#include <algorithm>
#include <cstdlib>

namespace luminumbra::body {
namespace {

template<class State, class Visit>
void Fields(State& s, Visit field) {
    field(s.phase);
    field(s.fraction);
    field(s.lag);
    field(s.velocity);
    field(s.kick_pitch_q16);
    field(s.kick_yaw_q16);
    field(s.last_event);
    for (auto& v : s.sight_offset_mm)
        field(v);
    field(s.angles.yaw);
    field(s.angles.pitch);
    field(s.selected.kind);
    field(s.selected.id);
    field(s.selected.generation);
    field(s.correction.yaw);
    field(s.correction.pitch);
}

bool WriteAim(const BodyProfile& profile, const AimState& aim, BodyState& state) {
    const auto* feature = AimFeature(profile);
    if (!feature)
        return false;
    ModuleSlice slice{feature->module, kAimSchema, {}};
    slice.bytes.reserve(kAimBytes);
    Fields(aim, [&](auto v) {
        for (std::size_t i = 0; i < sizeof(v); ++i)
            slice.bytes.push_back(
                static_cast<std::uint8_t>(static_cast<std::uint64_t>(v) >> (8 * i)));
    });
    if (slice.bytes.size() != kAimBytes)
        return false;
    auto& modules = state.modules;
    const auto pos = std::lower_bound(
        modules.begin(), modules.end(), slice.module_id, [](const ModuleSlice& s, auto id) {
            return s.module_id < id;
        });
    if (pos != modules.end() && pos->module_id == slice.module_id)
        *pos = std::move(slice);
    else if (modules.size() < profile.limits.modules)
        modules.insert(pos, std::move(slice));
    else
        return false;
    return true;
}

std::uint16_t Ease(std::int64_t x, std::int64_t n) {
    // Smoothstep, evaluated once at the exact rational phase. n <= 255^2.
    // Reduce the numerator before scaling for longer authored transitions.
    const auto curved = x * x * (3 * n - 2 * x);
    const auto denominator = n * n * n;
    const auto scaled = curved * 32767;
    const auto whole = scaled / denominator;
    return static_cast<std::uint16_t>(2 * whole +
                                      RoundDiv(2 * (scaled % denominator) + curved, denominator));
}

int Blend(int from, int to, std::uint16_t weight) {
    return static_cast<int>(RoundDiv(from * (65535LL - weight) + to * std::int64_t{weight}, 65535));
}

SweepFault
Transition(const DecideInput& in, const AimItem& item, BipedModules& modules, AimSample& sample) {
    auto& s = sample.state;
    const auto& t = item.tuning;
    const auto& look = in.resolved.input;
    const int n = t.raise_ticks * t.lower_ticks;
    if (!n || s.phase > n || s.fraction != Ease(s.phase, n))
        return SweepFault::BadShape;
    const int step = (look.held & kHeldAim) ? t.lower_ticks : -t.raise_ticks;
    s.phase = static_cast<std::uint16_t>(std::clamp(s.phase + step, 0, n));
    s.fraction = Ease(s.phase, n);

    BodyModifiers mods;
    const auto preset = MotionPreset(modules.profile);
    if (!preset || !ResolveResources(modules.profile, modules.input.load, in.previous, mods))
        return SweepFault::BadShape;
    const bool sprint = (look.held & kHeldSprint) && mods.sprint_allowed && !in.previous.posture &&
                        look.pace > 2048 && Length({look.axes[0], 0, look.axes[1]}) > 1024;
    const auto cap = Tuning(*preset).yaw_degrees[sprint ? 1u : 0u] * 256LL;
    const auto multiplier = Blend(kRigUnit, t.turn_ppm, s.fraction);
    const auto loaded = RoundDiv(cap * mods.turn_ppm, kRigUnit);
    sample.turn_cap =
        std::min(modules.input.turn_cap, static_cast<int>(RoundDiv(loaded * multiplier, kRigUnit)));
    modules.input.turn_cap = sample.turn_cap;
    const auto amplitude = Blend(t.lowered_sway, t.raised_sway, s.fraction);
    const auto phase = RoundDiv(
        static_cast<std::int64_t>(sample.tick % t.period_ticks) * kYawUnitsPerTurn, t.period_ticks);
    sample.sway = static_cast<int>(RoundShift(RotationOf(phase).s * amplitude, 30));
    if (mods.stamina_enabled && in.previous.stamina < 1500)
        sample.sway *= 2;
    return SweepFault::None;
}

void Lag(const AimItem& item, int acceleration, AimState& s) {
    const auto& t = item.tuning;
    const auto drive =
        RoundDiv(static_cast<std::int64_t>(acceleration) * item.grip.mass_g, t.reference_mass_g);
    const auto velocity = RoundDiv(
        s.velocity * std::int64_t{t.retention_ppm} - (s.lag + drive) * t.correction_ppm, kRigUnit);
    const auto limit = std::int64_t{t.lag_limit};
    s.velocity = static_cast<std::int16_t>(std::clamp(velocity, -limit, limit));
    s.lag = static_cast<std::int16_t>(std::clamp(s.lag + s.velocity, -t.lag_limit, t.lag_limit));
}

void Kick(std::uint64_t seed,
          std::uint16_t module,
          const AimTuning& tuning,
          BodyState& state,
          AimSample& sample) {
    auto& s = sample.state;
    const auto decay = [&](int kick) {
        const auto next = RoundDiv(std::int64_t{kick} * tuning.decay_ppm, kRigUnit);
        return std::abs(next) < kKickScale ? 0 : static_cast<int>(next);
    };
    s.kick_pitch_q16 = decay(s.kick_pitch_q16);
    s.kick_yaw_q16 = decay(s.kick_yaw_q16);
    if (!sample.event)
        return;
    auto stream = detail::kFnvOffset;
    detail::fold(stream, seed);
    detail::fold(stream, static_cast<std::uint8_t>(state.key.kind));
    detail::fold(stream, state.key.id);
    detail::fold(stream, state.key.generation);
    detail::fold(stream, state.tick);
    detail::fold(stream, module);
    detail::fold(stream, state.rng_ordinal++);
    detail::fold(stream, sample.event);
    s.last_event = sample.event;
    const int yaw = (stream >> 63) ? tuning.kick_yaw : -tuning.kick_yaw;
    constexpr auto bound = kLookDeltaMax * kKickScale;
    s.kick_pitch_q16 = std::min(bound, s.kick_pitch_q16 + tuning.kick_pitch * kKickScale);
    s.kick_yaw_q16 = std::clamp(s.kick_yaw_q16 + yaw * kKickScale, -bound, bound);
}

// The resolved grip already includes the swept parent motion and posture.
// Certify the entire sight-to-grip segment at the settled boundary, including
// initial overlap. A blocked extension never authorizes a game effect.
SweepFault Clearance(
    Vec3i sight, Vec3i grip, const CandidateSet& scene, CustodyTrace& trace, AimSample& sample) {
    SweepShapeSet point;
    point.count = 1;
    point.shapes[0].radius = 1;
    SweepMotion path;
    path.window_begin = kToiOne;
    path.start.position_mm = {sight.x, sight.y, sight.z};
    const auto d = grip - sight;
    path.delta_mm = {static_cast<int>(d.x), static_cast<int>(d.y), static_cast<int>(d.z)};
    if (auto f = trace.held.Charge(1, scene.count); f != SweepFault::None)
        return f;
    if (!WorkBudget::take(trace.budget.casts, kSweepCastBudget))
        return SweepFault::CastBudget;
    SweepFault fault{};
    auto gap = Separation(point, path.start, scene.view(), kToiOne, fault);
    if (fault != SweepFault::None)
        return fault;
    CastResult cast;
    if (gap > 0) {
        if (auto f = trace.held.Charge(1, scene.count); f != SweepFault::None)
            return f;
        if (auto f = RelativeCast(point, path, scene.view(), trace.budget, cast);
            f != SweepFault::None)
            return f;
    }
    const auto clear = gap > 0 ? cast.toi() : 0u;
    sample.obstruction = static_cast<std::uint16_t>(std::min(kToiOne - clear, kToiOne - 1));
    sample.ray.origin_mm =
        sight + Vec3i{AtFraction(d.x, clear), AtFraction(d.y, clear), AtFraction(d.z, clear)};
    return SweepFault::None;
}

int Wrap(int angle) {
    return (angle % kYawUnitsPerTurn + kYawUnitsPerTurn) % kYawUnitsPerTurn;
}

} // namespace

const ResolvedFeature* AimFeature(const BodyProfile& profile) {
    const auto* f = profile.find("ads");
    if (!f || !f->module || f->api_major != kFeatureApiMajor || f->api_minor > kFeatureApiMinor ||
        f->state_schema != kAimSchema || f->state_bytes != kAimBytes ||
        f->residency != FeatureResidency::Authority || f->writes != kWriteConstraint ||
        f->phase != 3 || f->queries < 2 || !f->events)
        return nullptr;
    return f;
}

bool ReadAim(const BodyProfile& profile, const BodyState& state, AimState& out) {
    const auto* feature = AimFeature(profile);
    if (!feature)
        return false;
    AimState s;
    const auto it =
        std::find_if(state.modules.begin(), state.modules.end(), [&](const ModuleSlice& slice) {
            return slice.module_id == feature->module;
        });
    if (it == state.modules.end()) {
        if (state.tick)
            return false;
    } else {
        if (it->version != kAimSchema || it->bytes.size() != kAimBytes)
            return false;
        std::size_t offset = 0;
        Fields(s, [&]<class T>(T& field) {
            std::uint64_t v = 0;
            for (std::size_t i = 0; i < sizeof(T); ++i)
                v |= static_cast<std::uint64_t>(it->bytes.at(offset++)) << (8 * i);
            field = static_cast<T>(v);
        });
        const auto& a = s.angles;
        const auto& c = s.correction;
        if (std::abs(s.lag) > 3 * 256 || std::abs(s.velocity) > 3 * 256 || s.kick_pitch_q16 < 0 ||
            s.kick_pitch_q16 > kLookDeltaMax * kKickScale ||
            std::abs(std::int64_t{s.kick_yaw_q16}) > kLookDeltaMax * kKickScale || a.yaw < 0 ||
            a.yaw >= kYawUnitsPerTurn || a.pitch < -kPitchMax || a.pitch > kPitchMax ||
            std::abs(std::int64_t{c.yaw}) > 128 || std::abs(std::int64_t{c.pitch}) > 128 ||
            c.yaw * c.yaw + c.pitch * c.pitch > 128 * 128 ||
            (!s.selected.valid() && (s.selected != BodyKey{} || c != AimAngles{})))
            return false;
    }
    out = s;
    return true;
}

SweepFault
AimPass::Decide(const DecideInput& in, const CarryObject* object, BipedModules& modules) {
    auto& sample = samples.emplace_back();
    auto& pending = pending_.emplace_back();
    sample.owner = in.key;
    sample.tick = in.resolved.tick;
    const auto& item = inputs_.item;
    BipedMemory previous;
    if (inputs_.requests.size() > kViewOwnerBudget ||
        item.profile_digest != profile_.authority_sha256 ||
        !ReadAim(profile_, in.previous, sample.state) ||
        !ReadBiped(profile_, in.previous, previous))
        return SweepFault::BadShape;
    if (!object || object->type != item.type)
        return SweepFault::None;
    if (object->grip != item.grip)
        return SweepFault::BadShape;
    pending.old_rate = previous.yaw_rate;
    pending.look = in.resolved.input;
    const AimRequest* request = nullptr;
    for (const auto& r : inputs_.requests) {
        if (r.owner != in.key)
            continue;
        if (request)
            return SweepFault::BadShape;
        request = &r;
    }
    if (request) {
        pending.opt_in = request->opt_in;
        const auto confirmations = request->confirmations;
        if (!WorkBudget::take(sample.confirmations,
                              profile_.caps.events,
                              static_cast<std::uint32_t>(
                                  std::min<std::size_t>(confirmations.size(), UINT32_MAX))))
            return SweepFault::CandidateOverflow;
        for (const auto& start : in.resolved.started) {
            const auto& edge = start.edge;
            if (edge.verb_namespace == verbs::kHandling && edge.verb == verbs::kUse &&
                std::find(confirmations.begin(), confirmations.end(), edge.sequence) !=
                    confirmations.end()) {
                // One response slot. Refuse excess distinct events before motion.
                if (pending.use)
                    return SweepFault::CandidateOverflow;
                pending.use = edge.sequence;
            }
        }
    }
    return Transition(in, item, modules, sample);
}

SweepFault AimPass::Resolve(BodyState& state,
                            HandState& hands,
                            const CarryObject* object,
                            const CandidateSet& scene,
                            CustodyTrace& trace) {
    const auto it = std::find_if(samples.begin(), samples.end(), [&](const auto& sample) {
        return sample.owner == state.key;
    });
    const auto* feature = AimFeature(profile_);
    if (it == samples.end() || !feature)
        return SweepFault::BadShape;
    auto& sample = *it;
    auto& s = sample.state;
    const auto& item = inputs_.item;
    if (!object || object->type != item.type) {
        s = {};
        return WriteAim(profile_, s, state) ? SweepFault::None : SweepFault::BadShape;
    }
    const auto& pending = pending_[static_cast<std::size_t>(it - samples.begin())];
    BipedMemory biped;
    if (!ReadBiped(profile_, state, biped) || object->key != hands.object)
        return SweepFault::BadShape;
    const auto& p = object->pose.position_mm;
    const Vec3i grip{p[0], p[1], p[2]};
    const auto sight = grip + RotateYaw(RotationOf(state.yaw), item.sight_mm - item.contact_mm);
    const auto& feet = state.position_mm;
    const auto offset = sight - Vec3i{feet[0], feet[1], feet[2]};
    if (std::max({std::abs(offset.x), std::abs(offset.y), std::abs(offset.z)}) > INT16_MAX)
        return SweepFault::OutOfRange;
    s.sight_offset_mm = {static_cast<std::int16_t>(offset.x),
                         static_cast<std::int16_t>(offset.y),
                         static_cast<std::int16_t>(offset.z)};
    if (auto f = Clearance(sight, grip, scene, trace, sample); f != SweepFault::None)
        return f;
    hands.obstruction = std::max(hands.obstruction, sample.obstruction);
    sample.obstruction = hands.obstruction;
    if (!sample.obstruction && !hands.charge && !hands.pending_drop && pending.use) {
        if (state.rng_ordinal == UINT64_MAX)
            return SweepFault::ArithmeticOverflow;
        sample.event = pending.use;
    }
    Lag(item, biped.yaw_rate - pending.old_rate, s);
    Kick(inputs_.seed, feature->module, item.tuning, state, sample);
    const int yaw = state.yaw + biped.aim_offset + item.sight_axis.yaw + s.lag +
                    static_cast<int>(RoundDiv(s.kick_yaw_q16, kKickScale));
    const int pitch = state.pitch + item.sight_axis.pitch + sample.sway +
                      static_cast<int>(RoundDiv(s.kick_pitch_q16, kKickScale));
    sample.ray.angles = {Wrap(yaw), std::clamp(pitch, -kPitchMax, kPitchMax)};
    if (!sample.obstruction) {
        const AssistPermission policy{inputs_.server, inputs_.mode, pending.opt_in};
        if (auto f = AimAssist(profile_,
                               policy,
                               state.key,
                               pending.look,
                               sample.ray,
                               inputs_.targets,
                               scene,
                               trace.budget,
                               sample.assist);
            f != SweepFault::None)
            return f;
    }
    s.selected = sample.assist.selected;
    s.correction = sample.assist.correction;
    s.angles = {Wrap(sample.ray.angles.yaw + s.correction.yaw),
                std::clamp(sample.ray.angles.pitch + s.correction.pitch, -kPitchMax, kPitchMax)};
    sample.ray.angles = s.angles;
    return WriteAim(profile_, s, state) ? SweepFault::None : SweepFault::BadShape;
}
} // namespace luminumbra::body
