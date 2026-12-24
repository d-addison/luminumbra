#pragma once

#include <glm/glm.hpp>

namespace Luminumbra::Rendering {

// A host with a temporal resolve supplies the jittered raster projection and the history
// camera. Placements stand still and only sway in
// StaticWind, which carries its own previous time, so no per-instance history is needed.
struct StaticTemporalView {
    glm::mat4 projection{1.0f};
    glm::mat4 previous_view_projection{1.0f};
    glm::vec2 jitter{0.0f}; // Offset of the rasterized position, removed from motion vectors.
};

// The clock of the wind sway in static_asset.vert. Without one, every draw stands still.
struct StaticWind {
    float time = 0.0f;
    float previous_time = 0.0f;
    float strength = 1.0f; // As in Canopy::windStrength.
};

} // namespace Luminumbra::Rendering
