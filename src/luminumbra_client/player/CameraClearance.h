#pragma once

// How far ahead of the body's axis the first-person camera may sit before a wall would show
// through the near plane. The camera of a race sits ahead of the body's centre line (Lowhead's
// standing eye is 368 mm forward), further than the 150 mm capsule radius and the near plane
// together, so the body's own collision cannot keep it out of a wall.
//
// This is only the camera. It reads the same cover as the body's sweeps, so exactly what blocks
// the body blocks the camera: terrain, rocks, trunks, structures and props that are solid for
// the body. The body's own shape, the held item and passable plants are not in that cover.
// Nothing here is written to the simulation, and the action ray (game/SettledEye) is worked
// out on its own and is not changed by it.

#include "luminumbra_common/body/BodySweep.h"

#include <cstdint>

namespace Luminumbra::Rendering {

// The widest view the settings allow: setting_fov goes up to 110 degrees vertically, and
// 3440x1440 is the widest screen the game is qualified on.
inline constexpr float kWidestVerticalFovDegrees = 110.0f;
inline constexpr float kWidestAspect = 3440.0f / 1440.0f;

// Distance from the eye to the farthest corner of the near plane's rectangle, rounded up.
[[nodiscard]] std::int64_t
NearPlaneCornerMm(float vertical_fov_degrees, float aspect, float near_plane_metres);

// The radius of the camera's sweep: the near plane's corner distance at the widest view, so no
// point of the near plane can be on the far side of what the sweep stopped at.
[[nodiscard]] std::int64_t CameraClearanceRadiusMm();

// A sphere smaller than this cannot hold the near plane (0.1 m) in front of a wall.
inline constexpr std::int64_t kCameraMinimumRadiusMm = 50;

// Sweeps a sphere of CameraClearanceRadiusMm() from `axis` (the body's centre line at the eye
// height of its stance) along the body's facing by `wanted_mm` (negative is behind) and gives
// how far it gets, with the sign of `wanted_mm` and never more of it. A sphere that does not
// fit around the axis (a wall nearer than the radius, a low ceiling) is made smaller to fit,
// down to kCameraMinimumRadiusMm; where even that does not fit, or the cover cannot be read,
// the camera stays on the axis (0).
[[nodiscard]] std::int32_t ClearForwardMm(const luminumbra::body::Vec3i& axis,
                                          std::int32_t yaw,
                                          std::int32_t wanted_mm,
                                          const luminumbra::body::CandidateSet& cover,
                                          luminumbra::body::WorkBudget& budget);

// What the camera is given of the clear distance: it comes in at once and goes out slowly, so
// a wall is never in view for a frame and rough rock does not make the view flicker.
class ForwardHold {
public:
    static constexpr float kOutMmPerSecond = 1500.0f;

    // `wanted_mm` is what the pose asks for, `cleared_mm` what ClearForwardMm allows of it.
    // Returns the offset to use: never further than cleared_mm, same sign as wanted_mm.
    [[nodiscard]] float Step(float wanted_mm, float cleared_mm, float seconds);
    void Reset() {
        m_reach = -1.0f;
    }

private:
    float m_reach = -1.0f; // mm along the wanted direction, <0 not set
};

} // namespace Luminumbra::Rendering
