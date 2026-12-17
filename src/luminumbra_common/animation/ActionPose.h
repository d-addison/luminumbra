#pragma once

#include "body/BodyState.h"

namespace luminumbra::body {

enum class GroundAction : std::uint32_t {
    None,
    Slide,
    Dive,
    Dolphin,
    Stumble,
    Downed
};

[[nodiscard]] constexpr GroundAction ActiveGroundAction(const BodyState& state) {
    return static_cast<GroundAction>(state.action_id);
}

[[nodiscard]] constexpr bool Diving(GroundAction action) {
    return action == GroundAction::Dive || action == GroundAction::Dolphin;
}

// Fixed role offsets for a procedural layer. The settled root already carries
// the translation. Angles are in 1/256 degree, light response in millionths.
struct ActionPose {
    std::int32_t torso_pitch = 0;
    std::int32_t knee_flexion = 0;
    std::int32_t light_flinch_ppm = 1'000'000;
    bool hands_free = true;
    friend constexpr bool operator==(const ActionPose&, const ActionPose&) = default;
};

[[nodiscard]] ActionPose
SampleActionPose(GroundAction action, std::uint16_t elapsed, bool resist_light = false);
[[nodiscard]] std::uint16_t ActionDuration(GroundAction action);

struct RootPath;
// Clip-independent, one-shot displacement in the chosen direction.
[[nodiscard]] const RootPath& DivePath(GroundAction action);

} // namespace luminumbra::body
