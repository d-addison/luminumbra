#pragma once

#include <algorithm>
#include <cstdint>

namespace Luminumbra::Client {

// --profile-fly keeps its start height, so rising land can swallow the camera. Frames
// taken inside a hill draw a different picture and must not be read as a renderer cost.
struct ProfileFlyGround {
    double camera_y = 0.0;
    double ground_y = 0.0;
    double deepest = 0.0;          // metres below the surface, worst frame
    std::uint64_t underground = 0; // frames with the camera below the surface

    constexpr void observe(double camera, double ground) {
        camera_y = camera;
        ground_y = ground;
        if (is_underground()) {
            ++underground;
            deepest = std::max(deepest, ground - camera);
        }
    }
    [[nodiscard]] constexpr bool is_underground() const {
        return camera_y < ground_y;
    }
};

} // namespace Luminumbra::Client
