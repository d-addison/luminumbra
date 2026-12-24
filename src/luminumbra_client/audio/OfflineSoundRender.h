#pragma once

// Runs a sound mixer without a device or a clock. The same calls give the same
// samples every time.

#include "audio/SoundMixer.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <functional>
#include <span>
#include <vector>

namespace Luminumbra::Client::Audio {

// Interleaved stereo at 48 kHz. `step` is called with the time in seconds before
// each update; make the game's sound calls there.
[[nodiscard]] inline std::vector<float>
RenderOffline(SoundMixer& mixer,
              double seconds,
              const std::function<void(double)>& step = {},
              std::size_t frames_per_update = kMixBlockFrames) {
    std::vector<float> out(static_cast<std::size_t>(std::llround(seconds * kMixSampleRate)) * 2);
    const auto dt = static_cast<float>(static_cast<double>(frames_per_update) / kMixSampleRate);
    for (std::size_t frame = 0; frame * 2 < out.size(); frame += frames_per_update) {
        if (step)
            step(static_cast<double>(frame) / kMixSampleRate);
        mixer.Update(dt);
        mixer.MixInto(std::span(out).subspan(
            frame * 2, std::min(frames_per_update * 2, out.size() - frame * 2)));
    }
    return out;
}

} // namespace Luminumbra::Client::Audio
