#pragma once

// Gives the reverb tail its width.
//
// The room response reaches both ears as nearly the same signal, which is heard inside the
// head. In a real room the late sound at the two ears is unrelated above a few hundred
// hertz and nearly equal below, because low waves are longer than the head is wide.

#include <array>
#include <cstddef>
#include <span>

namespace Luminumbra::Client::Audio {

// Audio thread. No allocation; keeps the energy of what it widens.
class ReverbWidth {
public:
    void Process(std::span<float> left, std::span<float> right) noexcept {
        for (std::size_t i = 0; i < left.size(); ++i) {
            const float middle = 0.5f * (left[i] + right[i]);
            const float side = 0.5f * (left[i] - right[i]);
            low_ += (middle - low_) * kLowPart;
            const float high = middle - low_;
            float spread = high;
            for (Allpass& stage : stages_)
                spread = stage.Process(spread);
            // Two unrelated signals of half the power each: one shared, one opposed.
            const float shared = low_ + kHalfPower * high;
            const float opposed = kHalfPower * spread + side;
            left[i] = shared + opposed;
            right[i] = shared - opposed;
        }
        if (low_ < 1e-20f && low_ > -1e-20f)
            low_ = 0.0f;
    }

private:
    static constexpr float kHalfPower = 0.70710678f;
    static constexpr float kLowPart = 0.0510f; // One pole at 400 Hz.

    struct Allpass {
        static constexpr float kFeedback = 0.6f;
        std::array<float, 1'103> line{};
        std::size_t length = 1;
        std::size_t at = 0;
        float Process(float in) noexcept {
            const float held = line[at];
            float next = in + kFeedback * held;
            if (next < 1e-20f && next > -1e-20f)
                next = 0.0f;
            line[at] = next;
            at = at + 1 == length ? 0 : at + 1;
            return held - kFeedback * next;
        }
    };
    // Primes, so the stages do not ring together.
    std::array<Allpass, 4> stages_{Allpass{.length = 149},
                                   Allpass{.length = 331},
                                   Allpass{.length = 677},
                                   Allpass{.length = 1'103}};
    float low_ = 0.0f;
};

} // namespace Luminumbra::Client::Audio
