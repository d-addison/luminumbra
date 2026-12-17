#include "body/Buoyancy.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace luminumbra::body {

SweepFault ReadSurface(const MediumView& view,
                       const CollisionLease& lease,
                       OwnerToken owner,
                       const BodyState& previous,
                       const BodyProfile& profile,
                       WorkBudget& budget,
                       SurfaceWater& water) {
    if (!WorkBudget::take(budget.probes, kSweepProbeBudget))
        return SweepFault::ProbeBudget;
    if (!lease.named() || !view.valid || view.tick != previous.tick + 1 ||
        view.tick != lease.tick || view.generation != lease.generation ||
        view.edit_revision != lease.edit_revision || view.count > view.samples.size() ||
        view.content_hash != HashMedium(view))
        return SweepFault::UnknownGeometry;
    const WaterSample* sample = nullptr;
    for (std::size_t i = 0; i < view.count; ++i) {
        if (view.samples[i].token == owner) {
            if (sample)
                return SweepFault::UnknownGeometry;
            sample = &view.samples[i].water;
        }
    }
    // Absent still carries the provider's datum.
    if (!sample ||
        (sample->status != FieldStatus::Present && sample->status != FieldStatus::Absent))
        return SweepFault::UnknownGeometry;
    std::int64_t level = 0, x = 0, z = 0;
    const auto height = profile.physical.height_mm;
    const auto feet = previous.position_mm[1];
    if (height <= 0 || height > 10000 || feet < -kSweepWorldRangeMm || feet > kSweepWorldRangeMm ||
        !MetresToMm(sample->level, kSweepWorldRangeMm, level) ||
        !MetresToMm(sample->flow.x, kSweepLocalRangeMm, x) ||
        !MetresToMm(sample->flow.y, kSweepLocalRangeMm, z))
        return SweepFault::OutOfRange;
    const auto depth = level - feet;
    water.flow_mm_s = {static_cast<int>(x), static_cast<int>(z)};
    water.immersed_mm = static_cast<int>(std::clamp<std::int64_t>(depth, 0, height));
    const bool supported = previous.support.kind != SupportKind::None;
    const bool swimming = previous.medium == static_cast<std::uint8_t>(SurfaceMode::Swim);
    const bool enabled =
        (profile.physical.media & kMediumWater) && (profile.capabilities & kCapSwim);
    const bool change =
        swimming ? supported && depth * 2 < height : enabled && depth * 100 >= 65LL * height;
    const bool transition = change && water.consecutive == 1;
    water.consecutive = static_cast<std::uint8_t>(change && !transition);
    water.mode = swimming != transition ? SurfaceMode::Swim
                 : !supported           ? SurfaceMode::Air
                 : depth >= 250         ? SurfaceMode::Wade
                                        : SurfaceMode::Dry;
    return SweepFault::None;
}

SweepFault Swim(const DecideInput& in,
                const SurfaceWater& water,
                const BodyProfile& profile,
                const MotionProfile& motion,
                Decision& decision) {
    const auto& input = in.resolved.input;
    const Vec3i axes{input.axes[0], 0, input.axes[1]};
    const auto scale = std::max<std::int64_t>(Length(axes), kAxisMax) * 65535;
    const auto wish = RotateYaw(RotationOf(in.previous.yaw + decision.delta_yaw),
                                {RoundDiv(axes.x * 2400 * input.pace, scale),
                                 0,
                                 RoundDiv(axes.z * 2400 * input.pace, scale)});
    const auto& velocity = in.previous.velocity_mm_s;
    // Remove a quarter of the error per tick with a bounded acceleration.
    const auto drag = [](std::int64_t error) {
        return std::clamp<std::int64_t>(RoundDiv(error, 4), -600, 600);
    };
    const auto gravity = motion.gravity_per_tick_mm_s;
    const auto height = profile.physical.height_mm;
    if (!decision.mass_g || height <= 0 || height > 10000 || profile.physical.mass_g <= 0 ||
        profile.physical.mass_g > 1'000'000'000 || gravity < 0 || water.immersed_mm < 0 ||
        water.immersed_mm > height)
        return SweepFault::OutOfRange;

    // A swimmer can breach the surface before the supported exit window.
    // Keep the biped's airborne proposal until water touches it again.
    if (water.immersed_mm == 0)
        return SweepFault::None;

    // The reference body displaces its own mass at 70% immersion. Compute
    // the displaced grams first to keep the gravity product bounded.
    const auto displaced = RoundDiv(profile.physical.mass_g * water.immersed_mm * 10, 7LL * height);
    std::int64_t product = 0;
    if (!CheckedMul(gravity, displaced, product) ||
        product > std::numeric_limits<std::int64_t>::max() - decision.mass_g)
        return SweepFault::ArithmeticOverflow;
    const auto lift = RoundDiv(product, decision.mass_g);
    if (!std::in_range<std::int32_t>(lift))
        return SweepFault::ArithmeticOverflow;
    const auto up = input.axes[static_cast<std::size_t>(BodyAxis::Vertical)];
    const auto vertical =
        up > 0 ? RoundDiv(1500LL * up, kAxisMax) + gravity : velocity[1] + lift - drag(velocity[1]);
    const auto steer = [&](std::size_t axis, std::int64_t target) {
        return velocity[axis] + drag(target - velocity[axis]);
    };
    const auto x = steer(0, wish.x + water.flow_mm_s[0]);
    const auto z = steer(2, wish.z + water.flow_mm_s[1]);
    if (!std::in_range<std::int32_t>(vertical) || !std::in_range<std::int32_t>(x) ||
        !std::in_range<std::int32_t>(z))
        return SweepFault::ArithmeticOverflow;
    decision.velocity_mm_s = {static_cast<int>(x), static_cast<int>(vertical), static_cast<int>(z)};
    return SweepFault::None;
}

} // namespace luminumbra::body
