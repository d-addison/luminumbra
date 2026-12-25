#pragma once

// Where a player's action ray starts: the eye of the body after it has settled into its
// stance and pitch, worked out with whole millimetres only. The host and every guest read the
// same body state, the same race table and the same world, so they get the same point. The
// camera of a player is smoothed on the way to it, the ray is not.
//
// Reach is measured so that leaning gains nothing. Two distances have to hold: the aim is
// within reach of the settled eye, and it is within reach, plus what the stance puts forward
// when looking level, of the point on the body's centre line at the eye height. Looking down
// moves the eye forward and so adds to the first distance, but never to the second.

#include "../body/BodySweep.h"
#include "RaceBodies.h"

#include <array>
#include <cstdint>

namespace luminumbra::body {
struct BodyState;
}

namespace luminumbra::game {

struct SettledEye {
    // On the centre line of the body, at the eye height of its stance.
    body::Vec3i axis;
    // Where the ray starts: forward of the axis by the stance and the pitch.
    body::Vec3i eye;
    // How far forward of the axis the stance puts the eye when looking level.
    std::int32_t level_forward_mm = 0;
    // A wall stopped the eye short of its place.
    bool held_back = false;
};

// Without walls. A body of a race that is not in the table (null) has the default race: the
// eye of every body before races existed, brought up to the stance and the pitch.
[[nodiscard]] SettledEye SettleEye(const RaceBody* race, const body::BodyState& state);

// Moves the eye back along its way from the axis to the first thing that a sphere the size
// of a head cannot pass. The axis is inside the body's own shape, so it stays as it is. The
// way is not tried when the cover is unreadable: then the eye is the axis.
void HoldBack(SettledEye& eye, const body::CandidateSet& cover, body::WorkBudget& budget);

// Whether `aim` (millimetres) is within `reach_mm` of the settled eye and of the axis.
[[nodiscard]] bool Reaches(const SettledEye& eye,
                           const std::array<std::int32_t, 3>& aim_mm,
                           std::int64_t reach_mm);

} // namespace luminumbra::game
