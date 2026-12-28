#include "GhostingMetrics.h"

#include <algorithm>
#include <cstdlib>
#include <stdexcept>

namespace Luminumbra::Rendering::Motion {
namespace {

bool ValidExtent(const Reference& frames, std::size_t i) {
    const auto& frame = frames[i];
    const auto size = frame.size;
    return size.x > 0 && size.y > 0 &&
           frame.pixels.size() ==
               static_cast<std::size_t>(size.x) * static_cast<std::size_t>(size.y) &&
           (i == 0 || frame.reset || frames[i - 1].size == size);
}

// Restrict history to the current 3x3 neighborhood. At a high-contrast edge
// also limit the excursion from the center to 16 linear grayscale levels.
int ClampHistory(const ReferenceFrame& frame, glm::ivec2 p, int history) {
    const int center = frame.pixels[frame.index(p)].luma;
    int low = center;
    int high = center;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            const auto q = p + glm::ivec2(x, y);
            if (frame.contains(q)) {
                const int sample = frame.pixels[frame.index(q)].luma;
                low = std::min(low, sample);
                high = std::max(high, sample);
            }
        }
    }
    return std::clamp(history, std::max(low, center - 16), std::min(high, center + 16));
}

} // namespace

LumaSequence Resolve(const Reference& frames, bool clamp_history) {
    LumaSequence resolved;
    RenderHistory history(1);
    const auto writes = ResolveWrites();
    for (std::size_t i = 0; i < frames.size(); ++i) {
        const auto& frame = frames[i];
        if (!ValidExtent(frames, i)) {
            throw std::invalid_argument("invalid motion fixture extent or missing reset");
        }
        if (frame.reset) {
            history.reset(*frame.reset);
        }
        const auto color = history.read(HistoryResource::Color);
        const bool valid = color && color == history.read(HistoryResource::Depth);
        auto& output = resolved[i];
        output.reserve(frame.pixels.size());
        for (int y = 0; y < frame.size.y; ++y) {
            for (int x = 0; x < frame.size.x; ++x) {
                const glm::ivec2 p(x, y);
                const auto& pixel = frame.pixels[frame.index(p)];
                int luma = pixel.luma;
                const auto q = frame.previous_pixel(p);
                if (valid && !pixel.disoccluded && pixel.reactive < 255 &&
                    frames[i - 1].contains(q) &&
                    frame.depth_matches(p, frames[i - 1].pixels[frames[i - 1].index(q)].depth)) {
                    int prior = resolved[i - 1][frames[i - 1].index(q)];
                    if (clamp_history) {
                        prior = ClampHistory(frame, p, prior);
                    }
                    // Half history at zero reactivity, rounded to the nearest level.
                    const int weight = 255 - pixel.reactive;
                    luma = (prior * weight + pixel.luma * (510 - weight) + 255) / 510;
                }
                output.push_back(static_cast<std::uint8_t>(luma));
            }
        }
        if (!history.publish(history.next_write(), writes)) {
            throw std::logic_error("CPU reference failed to publish history");
        }
    }
    return resolved;
}

std::optional<std::array<GhostingMetrics, kFrameCount>>
MeasureGhostingFrames(const Reference& truth, const LumaSequence& resolved) {
    std::array<GhostingMetrics, kFrameCount> frames{};
    for (std::size_t i = 0; i < truth.size(); ++i) {
        const auto& frame = truth[i];
        if (!ValidExtent(truth, i) || resolved[i].size() != frame.pixels.size()) {
            return std::nullopt;
        }
        auto& result = frames[i];
        // At a cut there is no comparable prior image. Count all error against
        // the clean start. A trail cannot span a scanline or frame boundary.
        const bool continuous = i > 0 && !frame.reset;
        std::vector<int> vertical(static_cast<std::size_t>(frame.size.x));
        for (int y = 0; y < frame.size.y; ++y) {
            int horizontal = 0;
            for (int x = 0; x < frame.size.x; ++x) {
                const auto index = frame.index({x, y});
                const int error = resolved[i][index] - frame.pixels[index].luma;
                result.max_error = std::max(result.max_error, std::abs(error));
                const int previous =
                    continuous ? resolved[i - 1][index] - truth[i - 1].pixels[index].luma : 0;
                // Difference of errors equals the residual of temporal differences.
                const bool trail = std::abs(error - previous) > 8;
                auto& column = vertical[static_cast<std::size_t>(x)];
                column = trail ? column + 1 : 0;
                horizontal = trail ? horizontal + 1 : 0;
                result.trail_px = std::max({result.trail_px, column, horizontal});
            }
        }
    }
    return frames;
}

std::optional<GhostingMetrics> MeasureGhosting(const Reference& truth,
                                               const LumaSequence& resolved) {
    const auto frames = MeasureGhostingFrames(truth, resolved);
    if (!frames) {
        return std::nullopt;
    }
    GhostingMetrics result;
    for (const auto& frame : *frames) {
        result.max_error = std::max(result.max_error, frame.max_error);
        result.trail_px = std::max(result.trail_px, frame.trail_px);
    }
    return result;
}
} // namespace Luminumbra::Rendering::Motion
