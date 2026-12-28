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
            low_middle_ += (middle - low_middle_) * kLowPart;
            low_side_ += (side - low_side_) * kLowPart;
            const float high_middle = middle - low_middle_;
            const float high_side = side - low_side_;
            // What both ears shared and what set them apart, each split into two unrelated
            // halves: one the same in both ears, one opposed. Whatever came in, the ears
            // then differ by as much as they agree.
            const float shared =
                low_middle_ + kHalfPower * (high_middle + Spread(side_stages_, high_side));
            const float opposed =
                low_side_ + kHalfPower * (Spread(middle_stages_, high_middle) + high_side);
            left[i] = shared + opposed;
            right[i] = shared - opposed;
        }
        Settle(low_middle_);
        Settle(low_side_);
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
    using Stages = std::array<Allpass, 4>;
    static float Spread(Stages& stages, float x) noexcept {
        for (Allpass& stage : stages)
            x = stage.Process(x);
        return x;
    }
    static void Settle(float& state) noexcept {
        if (state < 1e-20f && state > -1e-20f)
            state = 0.0f;
    }
    // Primes, so the stages do not ring together.
    Stages middle_stages_{Allpass{.length = 149},
                          Allpass{.length = 331},
                          Allpass{.length = 677},
                          Allpass{.length = 1'103}};
    Stages side_stages_{Allpass{.length = 173},
                        Allpass{.length = 379},
                        Allpass{.length = 613},
                        Allpass{.length = 997}};
    float low_middle_ = 0.0f;
    float low_side_ = 0.0f;
};

} // namespace Luminumbra::Client::Audio
