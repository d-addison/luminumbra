#pragma once

#include <cstdint>

#include <glm/packing.hpp>
#include <glm/vec2.hpp>

namespace Luminumbra::Rendering::Motion {

// All offsets are in render pixels, right/down from the top left.
// The sequence index starts at zero and advances once per rendered frame.
inline constexpr unsigned kJitterPeriod = 16;

inline glm::dvec2 JitterPixels(std::uint64_t frame_index) {
    const auto phase = static_cast<unsigned>(frame_index % kJitterPeriod) + 1u;
    const auto halton = [phase](unsigned base) {
        double result = 0.0;
        double weight = 1.0;
        for (auto i = phase; i != 0; i /= base) {
            weight /= base;
            result += weight * (i % base);
        }
        return result;
    };
    return {halton(2) - 0.5, halton(3) - 0.5};
}

inline glm::dvec2 NdcDeltaToPixels(glm::dvec2 delta, glm::dvec2 render_size) {
    return delta * render_size * glm::dvec2(0.5, -0.5);
}

struct ProjectedSample {
    glm::dvec2 jittered_px;
    glm::dvec2 jitter_px;
};

// Both samples must describe the same surface point in the same history generation.
// Return the value a consumer reads from RG16F. Quantize only after removing
// both offsets so that subpixel cancellation noise rounds to zero.
inline glm::vec2 VectorPixels(ProjectedSample current, ProjectedSample previous) {
    const auto delta =
        (previous.jittered_px - previous.jitter_px) - (current.jittered_px - current.jitter_px);
    return glm::unpackHalf2x16(glm::packHalf2x16(glm::vec2(delta)));
}

// Reproject unjittered top-left UVs. The wrapper rejects out-of-bounds results.
inline glm::dvec2 PreviousUv(glm::dvec2 current_uv, glm::dvec2 vector_px, glm::dvec2 render_size) {
    return current_uv + vector_px / render_size;
}

} // namespace Luminumbra::Rendering::Motion
