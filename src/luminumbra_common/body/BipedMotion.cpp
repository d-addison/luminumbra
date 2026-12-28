#include "body/BipedMotion.h"

#include "body/BipedGaits.h"

#include <algorithm>
#include <cstdlib>

namespace luminumbra::body {
namespace {
// A cycle covers two contacts. Preserve each gait's cadence when tuning its speed,
// then scale the cycle by the actual rig's stride in StrideUm.
constexpr std::array<int, 4> Strides(const std::array<int, 4>& speeds,
                                     const std::array<int, 4>& steps_per_minute) {
    std::array<int, 4> ppm{};
    for (std::size_t i = 0; i < ppm.size(); ++i)
        ppm[i] = static_cast<int>(
            RoundDiv(120LL * speeds[i] * kRigUnit, steps_per_minute[i] * kDefaultStrideMm));
    return ppm;
}

// Contacts per minute for walk, sprint, crouch walk and crawl. Balanced crouches and
// crawls at the cadence of the authored clips, 1.2 m and 0.9 m per cycle; the other
// presets keep the slower cadence they were tuned with.
constexpr std::array<int, 4> kBalancedCadence{120, 180, 140, 80};
constexpr std::array<int, 4> kDefaultCadence{120, 180, 90, 45};

constexpr std::array<int, 4> kAgileSpeeds{4200, 7200, 2100, 1200};
constexpr std::array<int, 4> kMilsimSpeeds{3000, 5400, 1500, 600};
constexpr BipedTuning kBalanced{
    kBalancedSpeedsMmS, Strides(kBalancedSpeedsMmS, kBalancedCadence), 8, 5, {15, 9}, {5, 9}};
constexpr BipedTuning kAgile{
    kAgileSpeeds, Strides(kAgileSpeeds, kDefaultCadence), 6, 4, {18, 12}, {4, 7}};
constexpr BipedTuning kMilsim{
    kMilsimSpeeds, Strides(kMilsimSpeeds, kDefaultCadence), 10, 7, {12, 6}, {6, 12}};
constexpr std::array<std::string_view, 3> kMotionIds{
    "motion.balanced", "motion.agile", "motion.milsim"};
constexpr int kSlowStridePpm = 222'222; // the cycle at a crawl, of the rig's stride
constexpr int kDeadZone = 1024;         // 1/32 of normalized axis range
constexpr int kVelocityLimit = 1'000'000;

// Stride grows with speed, so a slow walk is not a slow-motion full stride and a
// sprint does not turn into a blur of steps. A limp is a slower, shorter walk.
std::int64_t StrideUm(
    std::int64_t rig_um, const BipedTuning& tune, std::size_t row, std::int64_t speed, bool limp) {
    const std::int64_t part = limp ? 65 : 100;
    const auto full = RoundDiv(tune.speeds[row] * part, 100);
    const auto ppm =
        kSlowStridePpm + RoundDiv((tune.strides_ppm[row] - kSlowStridePpm) * speed, full);
    return std::max<std::int64_t>(1, RoundDiv(RoundDiv(rig_um * ppm, kRigUnit) * part, 100));
}

const ResolvedFeature* MotionFeature(const BodyProfile& profile) {
    const auto preset = MotionPreset(profile);
    if (!preset)
        return nullptr;
    const auto* feature = profile.find(kMotionIds[static_cast<std::size_t>(*preset)]);
    constexpr auto channels = kWriteRoot | kWritePosture | kWriteGait | kWriteCamera | kWriteCost;
    if (!feature || feature->api_major != 1 || (feature->writes & channels) != channels ||
        feature->queries < 5 || feature->residency != FeatureResidency::Authority ||
        feature->state_schema != kBipedSchema || feature->state_bytes != kBipedBytes)
        return nullptr;
    return feature;
}

// Only the feature payload is private. BodyCodec owns record framing, cursor,
// residuals, slice order, lengths and all command and publication bytes.
template<class Memory, class Visit>
void Fields(Memory& m, Visit field) {
    auto& s = m.segment;
    for (auto& v : s.start)
        field(v);
    for (auto& v : s.target)
        field(v);
    for (auto& v : s.last)
        field(v);
    field(s.last_speed);
    field(s.elapsed);
    field(s.duration);
    field(s.braking);
    field(m.yaw_rate);
    field(m.aim_offset);
    field(m.turning);
    field(m.clocks.exertion);
    field(m.clocks.rest);
    field(m.pose.phase);
    field(m.pose.goal);
    field(m.pose.trim_mm);
    field(m.pose.lean_quarters);
    field(m.pose.look_yaw);
    field(m.pose.look_pitch);
    field(m.pose.recenter);
    field(m.pose.blocked);
}

} // namespace

bool WriteBiped(const BodyProfile& profile, const BipedMemory& memory, BodyState& state) {
    const auto* feature = MotionFeature(profile);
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
        it = slices.insert(it, {feature->module, kBipedSchema, {}});
    }
    auto& bytes = it->bytes;
    bytes.clear();
    bytes.reserve(kBipedBytes);
    Fields(memory, [&](auto value) {
        for (std::size_t i = 0; i < sizeof(value); ++i)
            bytes.push_back(
                static_cast<std::uint8_t>(static_cast<std::uint32_t>(value) >> (8 * i)));
    });
    return bytes.size() == kBipedBytes;
}

namespace {
using Planar = std::array<std::int32_t, 2>;

Vec3i Flat(Planar v) {
    return {v[0], 0, v[1]};
}
Planar Pair(Vec3i v) {
    return {static_cast<int>(v.x), static_cast<int>(v.z)};
}

Vec3i Scale(Vec3i v, std::int64_t numerator, std::int64_t denominator) {
    return {RoundDiv(v.x * numerator, denominator), 0, RoundDiv(v.z * numerator, denominator)};
}

// Evaluate the rational change only once, including odd loaded durations.
// For braking the middle knot is floor(B/2), for acceleration it is A/2.
Vec3i Sample(const VelocitySegment& s) {
    const int n = s.duration;
    const int t = s.elapsed;
    const int twice_mid = s.braking ? 2 * (n / 2) : n;
    const auto start = Flat(s.start);
    const auto change = Flat(s.target) - start;
    if (2 * t <= twice_mid)
        return start + Scale(change, 4 * t, 3 * twice_mid);
    return start +
           Scale(change, 2 * (2 * n - twice_mid) + 2 * t - twice_mid, 3 * (2 * n - twice_mid));
}

Vec3i Redirect(Vec3i current, Vec3i target, int cap) {
    const auto speed = Length(current);
    const auto desired = Length(target);
    if (!speed || !desired)
        return target;
    const auto turn = RotationOf(cap);
    // Project onto the unit turn first. A fully admitted impulse times
    // desired speed times Q30 can overflow a signed 64-bit product.
    if (Dot(current, target) >= RoundShift(speed * turn.c, 30) * desired)
        return target;
    const int sign = Cross(current, target).y >= 0 ? 1 : -1;
    return Scale(RotateYaw({turn.c, sign * turn.s}, current), desired, speed);
}

Vec3i AdvanceSegment(VelocitySegment& s,
                     Vec3i current,
                     Vec3i wish,
                     int speed,
                     int accel,
                     int brake,
                     int cap,
                     bool airborne) {
    const auto dot = Dot(current, wish);
    const auto opposing = dot < 0;
    // Brake only the opposing projection. A tangent survives a slanted reversal.
    const auto destination =
        opposing ? current - Scale(wish, dot, Dot(wish, wish)) : Redirect(current, wish, cap);
    const bool slowing = opposing || Length(destination) < Length(current) || wish == Vec3i{};
    const int duration = slowing ? brake : accel;
    const int bound_speed = std::max({speed, s.last_speed, static_cast<int>(Length(current))});
    if (wish != Vec3i{} && !opposing)
        s.last_speed = speed;
    if (s.target != Pair(destination) || s.duration != duration || s.last != Pair(current) ||
        (s.braking != 0) != slowing) {
        s.start = Pair(current);
        s.target = Pair(destination);
        s.duration = static_cast<std::uint8_t>(duration);
        s.elapsed = 0;
        s.braking = static_cast<std::uint8_t>(slowing);
    }
    if (s.elapsed < s.duration)
        ++s.elapsed;
    auto next = Sample(s);
    const auto delta = next - current;
    const auto length = Length(delta);
    const auto bound = std::max<std::int64_t>(
        1,
        RoundDiv(4LL * bound_speed,
                 3LL * (slowing ? 2 * (brake / 2) : accel) * (airborne ? 4 : 1)));
    if ((airborne || s.elapsed == 1) && length > bound) {
        next = current + Scale(delta, bound, length);
        s.duration = 0; // rebase at the achieved speed next tick
        s.elapsed = 0;
    }
    s.last = Pair(next);
    return next;
}

void Turn(const TickInput& input,
          const BodyState& previous,
          int cap,
          bool free,
          BipedMemory& memory,
          Decision& out) {
    const int yaw = free ? 0 : ClampLookDelta(input.look_yaw);
    const int pitch = free ? 0 : ClampLookDelta(input.look_pitch);
    out.pitch = std::clamp(previous.pitch + pitch, -kPitchMax, kPitchMax);
    const int half = (cap + 1) / 2;
    const int rate = std::clamp<int>(memory.yaw_rate, -cap, cap);
    const int wanted = std::clamp(yaw, -cap, cap);
    out.delta_yaw = yaw              ? std::clamp(wanted, rate - half, rate + half)
                    : memory.turning ? static_cast<int>(RoundDiv(rate, 2))
                                     : 0;
    memory.turning = static_cast<std::uint8_t>(yaw != 0);
    memory.yaw_rate = static_cast<std::int16_t>(out.delta_yaw);
    memory.aim_offset = static_cast<std::int16_t>(
        std::clamp(memory.aim_offset + yaw - out.delta_yaw, -75 * 256, 75 * 256));
}
} // namespace

const BipedTuning& Tuning(BipedPreset preset) {
    if (preset == BipedPreset::Agile)
        return kAgile;
    if (preset == BipedPreset::Milsim)
        return kMilsim;
    return kBalanced;
}

std::optional<BipedPreset> MotionPreset(const BodyProfile& profile) {
    std::optional<BipedPreset> result;
    for (std::size_t i = 0; i < kMotionIds.size(); ++i) {
        const auto* feature = profile.find(kMotionIds[i]);
        if (feature && feature->residency == FeatureResidency::Authority) {
            if (result)
                return std::nullopt;
            result = static_cast<BipedPreset>(i);
        }
    }
    return result;
}

bool ReadBiped(const BodyProfile& profile, const BodyState& state, BipedMemory& out) {
    const auto* feature = MotionFeature(profile);
    const auto preset = MotionPreset(profile);
    if (!feature || !preset || state.posture > 2)
        return false;
    const auto durations = Tuning(*preset).stance_ticks;
    const auto it =
        std::find_if(state.modules.begin(), state.modules.end(), [&](const auto& slice) {
            return slice.module_id == feature->module;
        });
    BipedMemory memory;
    if (it == state.modules.end()) {
        if (state.tick != 0)
            return false;
        memory.pose.goal = state.posture;
        memory.pose.phase = static_cast<std::uint8_t>((state.posture ? durations[0] : 0) +
                                                      (state.posture == 2 ? durations[1] : 0));
    } else {
        if (it->version != kBipedSchema || it->bytes.size() != kBipedBytes)
            return false;
        std::size_t offset = 0;
        Fields(memory, [&]<class T>(T& v) {
            std::uint32_t value = 0;
            for (std::size_t i = 0; i < sizeof(T); ++i)
                value |= static_cast<std::uint32_t>(it->bytes.at(offset++)) << (8 * i);
            v = static_cast<T>(value);
        });
        const auto& s = memory.segment;
        const auto& p = memory.pose;
        const auto in_range = [](Planar v) {
            return v[0] >= -kVelocityLimit && v[0] <= kVelocityLimit && v[1] >= -kVelocityLimit &&
                   v[1] <= kVelocityLimit;
        };
        if (!in_range(s.start) || !in_range(s.target) || !in_range(s.last) || s.last_speed < 0 ||
            s.last_speed > 7200 || s.duration > 14 || s.elapsed > s.duration || s.braking > 1 ||
            memory.turning > 1 || std::abs(memory.yaw_rate) > kLookDeltaMax ||
            std::abs(memory.aim_offset) > 75 * 256 || memory.clocks.exertion >= 90 ||
            memory.clocks.rest >= 300 || p.phase > durations[0] + durations[1] || p.goal > 2 ||
            p.recenter > 4 || std::abs(p.trim_mm) > 1000 || std::abs(p.lean_quarters) > 1000 ||
            std::abs(p.look_yaw) > 75 * 256 || std::abs(p.look_pitch) > 45 * 256 || p.blocked > 7)
            return false;
    }
    out = memory;
    return true;
}

SweepFault BipedModules::Decide(const DecideInput& in, BodyState& proposed, Decision& out) const {
    const auto preset = MotionPreset(profile);
    BodyModifiers mods;
    BipedMemory memory;
    const auto& previous = in.previous;
    if (!preset || !ReadBiped(profile, previous, memory) ||
        !ResolveResources(profile, input.load, previous, mods) || input.turn_cap < 0)
        return SweepFault::BadShape;
    const auto& tune = Tuning(*preset);
    const auto& control = in.resolved.input;
    Vec3i axes{control.axes[static_cast<std::size_t>(BodyAxis::Strafe)],
               0,
               control.axes[static_cast<std::size_t>(BodyAxis::Forward)]};
    const auto magnitude = Length(axes);
    const bool moving = magnitude > kDeadZone && control.pace > 2 * kDeadZone;
    const bool sprint =
        moving && !previous.posture && mods.sprint_allowed && (control.held & kHeldSprint);
    const int cap =
        std::min(input.turn_cap,
                 static_cast<int>(RoundDiv(
                     tune.yaw_degrees[sprint ? 1u : 0u] * 256LL * mods.turn_ppm, kRigUnit)));
    const bool allow_free = (profile.policy.camera & kCameraFreeLook) != 0;
    AdvanceFreeLook(memory.pose, control, allow_free);
    Turn(control, previous, cap, allow_free && (control.held & kHeldFreeLook), memory, out);
    const auto gait = previous.posture ? previous.posture + 1u : sprint ? 1u : 0u;
    const int top = stances.speeds_mm_s[std::min<std::size_t>(gait, 3)];
    const int speed = moving ? static_cast<int>(RoundDiv(
                                   (top ? top : tune.speeds[gait]) *
                                       static_cast<std::int64_t>(mods.speed_ppm) * control.pace,
                                   65535LL * kRigUnit))
                             : 0;
    const auto wish = RotateYaw(RotationOf(previous.yaw + out.delta_yaw),
                                Scale(axes, speed, std::max<std::int64_t>(magnitude, kAxisMax)));
    const Vec3i current{previous.velocity_mm_s[0], 0, previous.velocity_mm_s[2]};
    if (std::abs(current.x) > kVelocityLimit || std::abs(current.z) > kVelocityLimit)
        return SweepFault::OutOfRange;
    const bool air = previous.support.kind == SupportKind::None;
    const auto velocity = AdvanceSegment(memory.segment,
                                         current,
                                         wish,
                                         speed,
                                         tune.acceleration + mods.extra_accel,
                                         tune.braking + mods.extra_brake,
                                         cap,
                                         air);
    out.velocity_mm_s = {static_cast<int>(velocity.x),
                         air ? previous.velocity_mm_s[1] : 0,
                         static_cast<int>(velocity.z)};
    // A body pressed into a wall may slide no faster than this wish gives.
    // Coasting to a stop has no wish and is left to brake on its own.
    if (moving) {
        out.has_wish = true;
        out.wish_mm_s = {static_cast<int>(wish.x), static_cast<int>(wish.z)};
        out.wish_basis_mm_s = {out.velocity_mm_s[0], out.velocity_mm_s[2]};
    }
    out.mass_g = mods.mass_g;
    proposed.gait = static_cast<std::uint8_t>(!moving ? 0 : mods.limp ? 5 : gait + 1);
    out.stamina_cost = AdvanceResources(
        mods.stamina_enabled, sprint, !moving, mods.recovery_gain, memory.clocks, proposed);
    return WriteBiped(profile, memory, proposed) ? SweepFault::None : SweepFault::BadShape;
}

SweepFault BipedModules::Posture(const DecideInput& in,
                                 BodyState& proposed,
                                 SweepShapeSet& shapes,
                                 const CandidateSet& candidates,
                                 WorkBudget& budget) const {
    BipedMemory memory;
    const auto preset = MotionPreset(profile);
    if (!preset || !ReadBiped(profile, proposed, memory))
        return SweepFault::BadShape;
    const auto fault = AdvancePosture(stances,
                                      Tuning(*preset).stance_ticks,
                                      in.resolved,
                                      input.posture,
                                      memory.pose,
                                      proposed,
                                      shapes,
                                      candidates,
                                      budget);
    if (fault != SweepFault::None)
        return fault;
    // Phase advances only with achieved support-relative travel. A carried
    // idle owner and a blocked request cannot cycle the feet in place.
    if (stances.stride_um > 0 && proposed.support.kind != SupportKind::None) {
        const auto& old = in.previous.support;
        const auto& now = proposed.support;
        const bool same = old.kind == now.kind && old.support_id == now.support_id;
        const auto travel = [&](std::size_t axis) -> std::int64_t {
            return same ? static_cast<std::int64_t>(now.local_mm[axis]) - old.local_mm[axis]
                        : proposed.position_mm[axis] - in.previous.position_mm[axis];
        };
        const auto x = travel(0), z = travel(2);
        if (std::abs(x) > kSweepLocalRangeMm || std::abs(z) > kSweepLocalRangeMm)
            return SweepFault::OutOfRange;
        const bool limp = proposed.gait == 5;
        const auto distance = Length({x, 0, z});
        const auto stride = StrideUm(stances.stride_um,
                                     Tuning(*preset),
                                     proposed.posture     ? proposed.posture + 1u
                                     : proposed.gait == 2 ? 1u
                                                          : 0u,
                                     distance * kTickDivisor,
                                     limp);
        const auto phase = RoundDiv(distance * 65536 * 1000, stride);
        proposed.gait_phase = static_cast<std::uint16_t>(in.previous.gait_phase + phase);
    }
    return WriteBiped(profile, memory, proposed) ? SweepFault::None : SweepFault::BadShape;
}
} // namespace luminumbra::body
