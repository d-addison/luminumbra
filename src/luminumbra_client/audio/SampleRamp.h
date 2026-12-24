#pragma once
// Gain math for the audio callback. Standard library only.

#include <algorithm>
#include <cmath>

namespace Luminumbra::Client::AudioModel {

inline float Clamp01(float v) {
    return std::min(1.0f, std::max(0.0f, v));
}

// Linear, sample-clocked transition shared by ambience and its room response.
// Retarget from the last rendered sample. Repeating a target never extends a fade.
template<unsigned Frames>
class SampleRamp {
public:
    static_assert(Frames > 0);

    explicit SampleRamp(float initial = 0.f)
        : m_from(initial)
        , m_to(initial)
        , m_value(initial) {}

    void Set(float target) {
        if (m_to != target) {
            m_from = m_value;
            m_to = target;
            m_elapsed = 0;
        }
    }

    float Next() {
        if (m_elapsed < Frames) {
            const float t = static_cast<float>(++m_elapsed) / static_cast<float>(Frames);
            m_value = std::lerp(m_from, m_to, t);
        }
        return m_value;
    }

    [[nodiscard]] bool Silent() const {
        return m_to == 0.f && m_elapsed == Frames;
    }

private:
    float m_from;
    float m_to;
    float m_value;
    unsigned m_elapsed = Frames;
};

} // namespace Luminumbra::Client::AudioModel
