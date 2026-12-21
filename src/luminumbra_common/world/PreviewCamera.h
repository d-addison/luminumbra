#pragma once

namespace Luminumbra::World {

struct PreviewCamera {
    static constexpr float verticalFov = 50.0f;
    bool walk = false;
    // Fractions of the region, measured from its minimum XZ corner.
    float x = 0.5f, z = 1.0f, yawDegrees = 0;
};

} // namespace Luminumbra::World
