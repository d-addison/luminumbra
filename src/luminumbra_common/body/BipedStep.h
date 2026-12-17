#pragma once

#include "body/BodyContinuation.h"
#include "body/GroundActions.h"

namespace luminumbra::body {
struct BipedPolicy {
    RigGeometry rig;
    BipedStances stances;
    ContinuationPlan spawn;
    std::shared_ptr<const BodyProfile> traversal;
};

struct BipedFrame {
    const PreparedCollisionView& collision;
    const MediumView& medium;
    CollisionLease lease;
    std::span<const BodyKey> owners;
    std::function<BodyLoad(BodyKey)> load;
};
using EquippedStep = std::function<BodyStepResult(const CandidateSet&)>;
} // namespace luminumbra::body

namespace luminumbra::game {
[[nodiscard]] body::BipedPolicy CompileBipedPolicy();
[[nodiscard]] body::BodyStepResult StepBipedMotion(const body::BipedPolicy& policy,
                                                   body::BodyRegistry& registry,
                                                   std::uint64_t tick,
                                                   body::StepHooks hooks,
                                                   const body::BipedFrame& frame,
                                                   const body::EquippedStep& equipped);
} // namespace luminumbra::game
