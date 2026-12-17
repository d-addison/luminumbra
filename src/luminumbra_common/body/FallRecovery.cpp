#include "body/FallRecovery.h"

#include <algorithm>
#include <utility>

namespace luminumbra::body {

SweepFault LandingSpeed(const BodyState& landed,
                        const CandidateSet& candidates,
                        std::int64_t incident_y_mm_s,
                        std::int32_t& descent_mm_s) {
    if (candidates.fault != SweepFault::None)
        return candidates.fault;
    if (candidates.count > kSweepCandidateBudget)
        return SweepFault::CandidateOverflow;
    if (!std::in_range<std::int32_t>(incident_y_mm_s))
        return SweepFault::ArithmeticOverflow;
    for (const auto& candidate : candidates.view()) {
        if (TargetDigest(candidate.target) != landed.support.support_id)
            continue;
        const std::int64_t support =
            static_cast<std::int64_t>(candidate.delta_mm[1]) * kTickDivisor;
        const auto descent = std::max<std::int64_t>(0, support - incident_y_mm_s);
        if (!std::in_range<std::int32_t>(descent))
            return SweepFault::ArithmeticOverflow;
        descent_mm_s = static_cast<int>(descent);
        return SweepFault::None;
    }
    return SweepFault::UnknownGeometry;
}

GroundAction LandingReaction(std::int32_t descent_mm_s) {
    return descent_mm_s < 5000   ? GroundAction::None
           : descent_mm_s < 8000 ? GroundAction::Stumble
                                 : GroundAction::Downed;
}

void ConstrainRecovery(const BodyState& previous, Decision& out) {
    const auto action = ActiveGroundAction(previous);
    if (action == GroundAction::Stumble && previous.action_phase >= 3)
        return;
    // Keep momentum while the feet cannot steer. Physics still clips it.
    for (const std::size_t axis : {0u, 2u})
        out.velocity_mm_s[axis] = static_cast<int>(RoundDiv(3LL * previous.velocity_mm_s[axis], 4));
    out.delta_yaw = 0;
}

SweepFault RecoverStanding(const BipedModules& biped,
                           BodyState& state,
                           SweepShapeSet& shapes,
                           const CandidateSet& candidates,
                           WorkBudget& budget,
                           bool& clear) {
    clear = false;
    if (state.support.kind == SupportKind::None)
        return SweepFault::None;
    auto trial = state;
    auto expanded = shapes;
    BodyPosture proxy;
    proxy.phase = 2;
    PostureRequest request{Stance::Stand, false, biped.input.posture.carried};
    for (int stage = 0; stage < 2; ++stage) {
        const auto fault = AdvancePosture(
            biped.stances, {1, 1}, {}, request, proxy, trial, expanded, candidates, budget);
        if (fault != SweepFault::None || proxy.blocked)
            return fault;
    }
    shapes = expanded;
    state.posture = trial.posture;
    clear = true;
    return SweepFault::None;
}

} // namespace luminumbra::body
