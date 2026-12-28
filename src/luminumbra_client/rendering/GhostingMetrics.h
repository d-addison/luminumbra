#pragma once

#include "MotionFixtures.h"

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

namespace Luminumbra::Rendering::Motion {

// Top-down, render-sized linear grayscale. A future capture can supply these
// planes to MeasureGhosting without depending on the CPU resolve.
using LumaSequence = std::array<std::vector<std::uint8_t>, kFrameCount>;

LumaSequence Resolve(const Reference& frames, bool clamp_history = true);

struct GhostingMetrics {
    int trail_px = 0;
    int max_error = 0;

    bool within(GhostingMetrics limits) const {
        return trail_px <= limits.trail_px && max_error <= limits.max_error;
    }
};

std::optional<GhostingMetrics> MeasureGhosting(const Reference& truth,
                                               const LumaSequence& resolved);

// The same measurement for each frame alone, so a limit that allows one artifact frame after a
// reset can be checked where the capture is taken.
std::optional<std::array<GhostingMetrics, kFrameCount>>
MeasureGhostingFrames(const Reference& truth, const LumaSequence& resolved);

} // namespace Luminumbra::Rendering::Motion
