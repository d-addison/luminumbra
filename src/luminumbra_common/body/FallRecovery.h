#pragma once

#include "animation/ActionPose.h"
#include "body/BipedMotion.h"

namespace luminumbra::body {

// The landing speed is measured before contact clips velocity. The support's
// vertical motion is taken from the same frozen candidate the sweep chose.
[[nodiscard]] SweepFault LandingSpeed(const BodyState& landed,
                                      const CandidateSet& candidates,
                                      std::int64_t incident_y_mm_s,
                                      std::int32_t& descent_mm_s);
[[nodiscard]] GroundAction LandingReaction(std::int32_t descent_mm_s);

void ConstrainRecovery(const BodyState& previous, Decision& out);

// The proxy uses the rig's foot-anchored prone set. Recovery sweeps both
// adjacent expansions in scratch. A blocked rise keeps the entire proxy.
[[nodiscard]] SweepFault RecoverStanding(const BipedModules& biped,
                                         BodyState& state,
                                         SweepShapeSet& shapes,
                                         const CandidateSet& candidates,
                                         WorkBudget& budget,
                                         bool& clear);
} // namespace luminumbra::body
