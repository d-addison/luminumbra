#pragma once

// Frozen single-delay reference for the historical loudness fixture and
// negative controls in the diffuse response measurements.
#include "luminumbra_client/audio/EnvironmentalAudioModel.h"

namespace Luminumbra::Client::AudioModel {
inline constexpr float kReverbProxyDelayMs = 90.0f;     // fixed slap-back time
inline constexpr float kReverbProxyMaxFeedback = 0.85f; // hard stability cap (< 1)
inline constexpr float kReverbProxyDecayHalf = 1.2f;    // decay (s) giving ~half-scale feedback

struct ReverbProxyParams {
    float wet = 0.0f;
    float dry = 1.0f;
    float feedback = 0.0f;
};

inline ReverbProxyParams ReverbProxyFromParams(float wet, float dry, float decaySeconds) {
    ReverbProxyParams p;
    p.wet = Clamp01(wet);
    p.dry = Clamp01(dry);
    const float d = std::max(0.0f, decaySeconds);
    p.feedback = std::min(kReverbProxyMaxFeedback, d / (d + kReverbProxyDecayHalf));
    return p;
}

inline float StepReverbProxySample(float input, float& echoState, const ReverbProxyParams& params) {
    const float output = input * params.dry + echoState * params.wet;
    echoState = input + echoState * params.feedback;
    return output;
}

} // namespace Luminumbra::Client::AudioModel
