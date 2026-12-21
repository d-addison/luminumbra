#pragma once

#include <cstdint>

namespace Luminumbra::Rendering {

// Seven mixed frames at eighths of the footprint. The sign of the shader
// parameter distinguishes the two complementary sides of the same threshold.
struct LodFade {
    static constexpr int steps = 8;
    std::uint64_t frame = 0;
    int target = -1;
    int source = -1;
    int step = 0;
    int age = 0;

    // Keep the low ranks assigned to the coarser level even on reversal.
    int mask() const {
        return !step ? 0 : target > source ? step : step - steps;
    }

    // Track the actual camera selection independently of measured hysteresis.
    // A repeated diagnostic submission must not advance the transition.
    void select(std::uint64_t now, int level, bool enabled) {
        if (frame == now && level == target && enabled)
            return;
        if (!enabled || target < 0 || now != frame + 1 || age >= steps - 1) {
            source = -1;
            step = 0;
        } else if (level != target) {
            // Reverse from the current coverage. A jump to a third band starts
            // a new pair, never a third simultaneous draw.
            step = level == source ? steps - step : 1;
            source = target;
        } else if (step) {
            ++step;
            if (step == steps) {
                source = -1;
                step = 0;
            }
        }
        // Bound extra submissions even if the camera oscillates across a band.
        age = step ? age + 1 : 0;
        target = level;
        frame = now;
    }
};

} // namespace Luminumbra::Rendering
