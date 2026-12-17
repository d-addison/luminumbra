#pragma once

#include "body/BodyProfile.h"

namespace luminumbra::body {

// Inputs from the equipment and health owners at Read. Each mass belongs to
// exactly one category. The reference carry rating is half the unloaded mass.
struct BodyLoad {
    std::uint32_t gear_g = 0;
    std::uint32_t inventory_g = 0;
    std::uint32_t supported_g = 0;
    bool leg_injured = false;
    bool wing_incapacitated = false;
};

struct BodyResources {
    std::uint16_t exertion = 0;
    std::uint16_t rest = 0;
};

struct BodyModifiers {
    std::uint32_t mass_g = 0;
    std::uint32_t capabilities = 0;
    std::int32_t speed_ppm = kRigUnit;
    std::int32_t turn_ppm = kRigUnit;
    std::int32_t stride_ppm = kRigUnit;
    std::int32_t extra_accel = 0;
    std::int32_t extra_brake = 0;
    std::uint16_t recovery_ticks = 0;
    bool stamina_enabled = false;
    bool sprint_allowed = true;
    bool limp = false;
};

[[nodiscard]] bool
CanCarry(const BodyProfile& profile, const BodyLoad& load, std::uint32_t pickup_g);
[[nodiscard]] bool ResolveResources(const BodyProfile& profile,
                                    const BodyLoad& load,
                                    const BodyState& state,
                                    BodyModifiers& out);

// Stamina and lost ceiling (fatigue) are hundredths. Returns the debit for
// StepStage::Settle. Credits and clocks are applied to the proposed state only.
[[nodiscard]] std::uint16_t
AdvanceResources(bool enabled, bool sprint, bool idle, BodyResources& clocks, BodyState& proposed);

} // namespace luminumbra::body
