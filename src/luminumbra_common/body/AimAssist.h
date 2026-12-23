#pragma once

#include "body/BipedMotion.h"

namespace luminumbra::body {

struct AimAngles {
    std::int32_t yaw = 0;
    std::int32_t pitch = 0;
    friend bool operator==(const AimAngles&, const AimAngles&) = default;
};

// Local vectors only (at most half the sweep range on each axis).
[[nodiscard]] AimAngles AimBearing(Vec3i delta);
[[nodiscard]] Vec3i AimDirectionQ15(AimAngles angles);

struct AimTarget {
    BodyKey key;
    Vec3i point_mm; // frozen end-of-tick interaction point
    bool eligible = false;
};

struct AssistPermission {
    bool server = false;
    bool mode = false;
    bool opt_in = false;
};

struct AssistResult {
    BodyKey selected;
    AimAngles correction;
    WorkCounter targets;
    WorkCounter queries;
    friend bool operator==(const AssistResult&, const AssistResult&) = default;
};

struct AimRay {
    Vec3i origin_mm;
    AimAngles angles;
    friend bool operator==(const AimRay&, const AimRay&) = default;
};

// All visibility checks use the frozen movement candidates. A denied request
// does not even enumerate targets. An incomplete search never selects a target.
[[nodiscard]] SweepFault AimAssist(const BodyProfile& profile,
                                   AssistPermission permission,
                                   const BodyKey& owner,
                                   const TickInput& look,
                                   const AimRay& ray,
                                   std::span<const AimTarget> targets,
                                   const CandidateSet& scene,
                                   WorkBudget& budget,
                                   AssistResult& out);

} // namespace luminumbra::body
