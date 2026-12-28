#include "body/BodyResources.h"
#include "body/BodySweep.h"

#include <algorithm>

namespace luminumbra::body {
namespace {
std::int64_t Added(const BodyLoad& load) {
    return static_cast<std::int64_t>(load.gear_g) + load.inventory_g + load.supported_g;
}
} // namespace

bool CanCarry(const BodyProfile& profile, const BodyLoad& load, std::uint32_t pickup_g) {
    return Added(load) + pickup_g <= profile.physical.mass_g / 2;
}

bool ResolveResources(const BodyProfile& profile,
                      const BodyLoad& load,
                      const BodyState& state,
                      BodyModifiers& out) {
    const auto base = profile.physical.mass_g;
    if (base < 2 || base > 1'000'000'000 || Added(load) + base > UINT32_MAX)
        return false;
    out = {};
    out.mass_g = static_cast<std::uint32_t>(base + Added(load));
    out.capabilities = profile.capabilities;
    const auto rating = base / 2;
    const auto added = std::min(Added(load), rating);
    const auto penalty = [&](int full) {
        return static_cast<std::int32_t>(RoundDiv(full * added, rating));
    };
    out.extra_accel = penalty(4);
    out.extra_brake = penalty(2);
    out.speed_ppm -= penalty(200'000);
    out.turn_ppm -= penalty(250'000);
    const auto enabled = [&](std::string_view name) {
        const auto* feature = profile.find(name);
        return feature && feature->residency == FeatureResidency::Authority;
    };
    if (enabled("injury")) {
        if (load.wing_incapacitated)
            out.capabilities &= ~kCapLift;
        if (load.leg_injured) {
            out.limp = true;
            out.stride_ppm = 650'000;
            out.speed_ppm = static_cast<std::int32_t>(RoundDiv(out.speed_ppm * 65LL, 100));
        }
    }
    const auto condition = [](std::int64_t value, std::int32_t ppm) {
        return RoundDiv(value * std::clamp(ppm, 0, kRigUnit), kRigUnit);
    };
    out.speed_ppm = static_cast<std::int32_t>(condition(out.speed_ppm, load.condition.speed_ppm));
    out.recovery_gain =
        static_cast<std::uint16_t>(condition(out.recovery_gain, load.condition.recovery_ppm));
    out.stamina_enabled = enabled("stamina");
    if (out.stamina_enabled) {
        if (state.fatigue > 4000 || state.stamina > 10000 - state.fatigue)
            return false;
        if (state.stamina < 1500) {
            out.sprint_allowed = false;
            out.recovery_ticks = 2;
        }
    }
    return true;
}

std::uint16_t
AdvanceResources(bool enabled, bool sprint, bool idle, BodyResources& clocks, BodyState& proposed) {
    return AdvanceResources(enabled, sprint, idle, BodyModifiers{}.recovery_gain, clocks, proposed);
}

std::uint16_t AdvanceResources(bool enabled,
                               bool sprint,
                               bool idle,
                               std::uint16_t recovery_gain,
                               BodyResources& clocks,
                               BodyState& proposed) {
    if (!enabled)
        return 0;
    auto& fatigue = proposed.fatigue;
    auto& stamina = proposed.stamina;
    if (!idle || sprint) {
        clocks.rest = 0;
        if (sprint && ++clocks.exertion == 90) {
            clocks.exertion = 0;
            fatigue = static_cast<std::uint16_t>(std::min(4000, fatigue + 500));
            // The actual charge still belongs to Settle.
            stamina = std::min(stamina, static_cast<std::uint16_t>(10000 - fatigue + 40));
        }
        return sprint ? 40 : 0;
    }
    if (++clocks.rest % 150 == 0) {
        fatigue = static_cast<std::uint16_t>(std::max(0, fatigue - 500));
        clocks.rest = 150; // already rested, do not reapply the initial delay
    }
    if (clocks.rest > 15)
        stamina = static_cast<std::uint16_t>(std::min(10000 - fatigue, stamina + recovery_gain));
    return 0;
}

} // namespace luminumbra::body
