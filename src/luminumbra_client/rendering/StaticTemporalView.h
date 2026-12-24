#pragma once

#include <glm/glm.hpp>

namespace Luminumbra::Rendering {

// A host with a temporal resolve supplies the jittered raster projection and the history
// camera. The draws stand still, so no per-instance history is needed.
struct StaticTemporalView {
    glm::mat4 projection{1.0f};
    glm::mat4 previous_view_projection{1.0f};
    glm::vec2 jitter{0.0f}; // Offset of the rasterized position, removed from motion vectors.
};

} // namespace Luminumbra::Rendering
