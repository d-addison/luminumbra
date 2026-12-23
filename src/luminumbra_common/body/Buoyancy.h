#pragma once

#include "body/BodyResources.h"
#include "body/BodyStep.h"
#include "body/MediumView.h"

namespace luminumbra::body {

// BodyState::medium is a state, distinct from ProfilePhysical::media permissions.
enum class SurfaceMode : std::uint8_t {
    Dry,
    Wade,
    Swim,
    Air
};

// One quantized observation for the whole step. Only the consecutive-sample
// counter and mode survive publication.
struct SurfaceWater {
    SurfaceMode mode = SurfaceMode::Dry;
    std::uint8_t consecutive = 0;
    std::int32_t immersed_mm = 0;
    std::array<std::int32_t, 2> flow_mm_s{};
};

[[nodiscard]] SweepFault ReadSurface(const MediumView& view,
                                     const CollisionLease& lease,
                                     OwnerToken owner,
                                     const BodyState& previous,
                                     const BodyProfile& profile,
                                     WorkBudget& budget,
                                     SurfaceWater& water);

// Add displacement and current-relative drag to the pre-gravity proposal.
// The same motion integrator as free fall subtracts world gravity once.
[[nodiscard]] SweepFault Swim(const DecideInput& in,
                              const SurfaceWater& water,
                              const BodyProfile& profile,
                              const MotionProfile& motion,
                              Decision& decision);

} // namespace luminumbra::body
