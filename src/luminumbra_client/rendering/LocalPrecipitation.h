#pragma once

#include <glm/glm.hpp>

#include <algorithm>
#include <array>
#include <cmath>

namespace Luminumbra::Rendering {

// Viewer-local, world-aligned samples shared by deferred snow and surface water.
// Store changes relative to open ground so a zero field is neutral.
struct LocalPrecipitation {
    static constexpr float step = 3.f;
    glm::vec4 roof{0}; // first XZ, inverse spacing, enabled
    glm::mat4 heights{0};
    glm::mat4 catchment{0};

    template<class Height>
    void Terrain(glm::vec2 camera, Height height) {
        const auto first = (glm::floor(camera / step) - 1.5f) * step;
        roof = {first, 1.f / step, 1.f};
        // Include a one-sample border so curvature is independent of camera motion.
        std::array<std::array<float, 6>, 6> samples{};
        for (std::size_t row = 0; row < samples.size(); ++row)
            for (std::size_t col = 0; col < samples.size(); ++col)
                samples[row][col] = height(first.x + step * (static_cast<float>(col) - 1.f),
                                           first.y + step * (static_cast<float>(row) - 1.f));
        for (int row = 0; row < 4; ++row) {
            for (int col = 0; col < 4; ++col) {
                const auto r = static_cast<std::size_t>(row + 1);
                const auto c = static_cast<std::size_t>(col + 1);
                const float mean = (samples[r - 1][c] + samples[r + 1][c] + samples[r][c - 1] +
                                    samples[r][c + 1]) *
                                   .25f;
                heights[row][col] = samples[r][c];
                catchment[row][col] = std::clamp(mean - samples[r][c], 0.f, .6f);
            }
        }
    }

    void Shelter(glm::vec3 center, float radius) {
        if (radius <= 0)
            return;
        for (int row = 0; row < 4; ++row) {
            for (int col = 0; col < 4; ++col) {
                if (center.y + radius <= heights[row][col] + .4f)
                    continue;
                const glm::vec2 delta(roof.x + step * static_cast<float>(col) - center.x,
                                      roof.y + step * static_cast<float>(row) - center.z);
                // Filter the edge over a cell. Overlapping crowns use the
                // densest cover, independent of query order and duplicate parts.
                const float cover =
                    std::clamp(.5f + (radius - glm::length(delta)) / step, 0.f, 1.f);
                if (cover > 0)
                    catchment[row][col] = std::min(catchment[row][col], -.85f * cover);
            }
        }
    }
};

} // namespace Luminumbra::Rendering
