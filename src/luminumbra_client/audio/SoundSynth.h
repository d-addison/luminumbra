#pragma once

// Small synthesized sounds: filtered noise with gusts, struck resonances and
// random drops. Runs on the audio thread: fixed size, no allocation.

#include "audio/SoundEvents.h"
#include "audio/Spatializer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <span>

namespace Luminumbra::Client::Audio {

// Small deterministic generator, so a render repeats exactly from its seed.
class SoundRandom {
public:
    explicit SoundRandom(std::uint32_t seed = 1) noexcept
        : m_state(seed * 2'654'435'769u + 1u) {}

    [[nodiscard]] std::uint32_t Next() noexcept {
        m_state = m_state * 747'796'405u + 2'891'336'453u; // PCG-RXS-M-XS 32
        const std::uint32_t word = ((m_state >> ((m_state >> 28u) + 4u)) ^ m_state) * 277'803'737u;
        return (word >> 22u) ^ word;
    }
    // [0, 1)
    [[nodiscard]] float Unit() noexcept {
        return static_cast<float>(Next() >> 8u) * (1.0f / 16'777'216.0f);
    }
    [[nodiscard]] float Between(float low, float high) noexcept {
        return low + (high - low) * Unit();
    }

private:
    std::uint32_t m_state;
};

// Share of the way a one-pole low-pass moves per sample.
[[nodiscard]] inline float OnePoleStep(float hz) noexcept {
    return 1.0f - std::exp(-2.0f * std::numbers::pi_v<float> * std::clamp(hz, 1.0f, 23'000.0f) /
                           static_cast<float>(kMixSampleRate));
}

class SynthVoice {
public:
    // Seconds until an impact has rung out. Noise and drops never end by themselves.
    [[nodiscard]] static double LengthSeconds(const SynthSpec& spec, float pitch) noexcept {
        double length = spec.noise > 0.0f ? spec.noise_decay_s : 0.0;
        for (std::size_t i = 0; i < spec.mode_count; ++i)
            length = std::max(length, static_cast<double>(spec.modes[i].decay_s));
        return 1.2 * length / std::max(pitch, 0.05f); // To -72 dB.
    }

    void Start(const SynthSpec& spec, std::uint32_t seed, float pitch, double elapsed_s) noexcept {
        *this = SynthVoice{};
        m_random = SoundRandom(seed);
        m_elapsed = static_cast<std::uint64_t>(elapsed_s * kMixSampleRate);
        if (spec.kind == SynthKind::Impact) {
            m_length = static_cast<std::uint64_t>(LengthSeconds(spec, pitch) * kMixSampleRate);
            for (std::size_t i = 0; i < spec.mode_count; ++i) {
                const SynthMode& mode = spec.modes[i];
                if (mode.hz * pitch < 0.45f * static_cast<float>(kMixSampleRate))
                    m_rings[m_ring_count++].Strike(
                        mode.hz * pitch, mode.decay_s / pitch, mode.gain, elapsed_s);
            }
            m_noise_gain = spec.noise * Decay(spec.noise_decay_s / pitch, elapsed_s);
            m_noise_fall = Decay(spec.noise_decay_s / pitch, 1.0 / kMixSampleRate);
        }
        m_gust_from = m_random.Unit();
        m_gust_to = m_random.Unit();
    }

    // Overwrites `out`. `density` scales how often drops fall. False once the sound has ended.
    [[nodiscard]] bool
    Render(const SynthSpec& spec, std::span<float> out, float pitch, float density) noexcept {
        std::ranges::fill(out, 0.0f);
        if (spec.kind == SynthKind::Noise)
            RenderNoise(spec, out, pitch);
        else if (spec.kind == SynthKind::Impact)
            RenderImpact(spec, out);
        else if (spec.kind == SynthKind::Drops)
            RenderDrops(spec, out, pitch, density);
        m_elapsed += out.size();
        return spec.kind != SynthKind::Impact || m_elapsed < m_length;
    }

private:
    // A decaying sine as a two-term recurrence.
    struct Ring {
        float y1 = 0.0f;
        float y2 = 0.0f;
        float a1 = 0.0f;
        float a2 = 0.0f;

        void Strike(float hz, float decay_s, float gain, double elapsed_s) noexcept {
            const double w = 2.0 * std::numbers::pi * hz / kMixSampleRate;
            const double r = Decay(decay_s, 1.0 / kMixSampleRate);
            const double at = elapsed_s * kMixSampleRate;
            const double now = gain * Decay(decay_s, elapsed_s);
            a1 = static_cast<float>(2.0 * r * std::cos(w));
            a2 = static_cast<float>(-r * r);
            y1 = static_cast<float>(now / r * std::sin(w * (at - 1.0)));
            y2 = static_cast<float>(now / (r * r) * std::sin(w * (at - 2.0)));
        }
        [[nodiscard]] float Next() noexcept {
            const float y = a1 * y1 + a2 * y2;
            y2 = y1;
            y1 = std::abs(y) < 1e-12f ? 0.0f : y;
            return y;
        }
    };

    // Level left after `elapsed_s` of a decay that falls 60 dB in `decay_s`.
    static float Decay(float decay_s, double elapsed_s) noexcept {
        return static_cast<float>(std::exp(-6.907755 * elapsed_s / std::max(decay_s, 0.001f)));
    }

    float Band(float input) noexcept {
        m_filter[0] += (input - m_filter[0]) * m_high;
        m_filter[1] += (m_filter[0] - m_filter[1]) * m_high;
        m_filter[2] += (m_filter[1] - m_filter[2]) * m_low;
        const float first = m_filter[1] - m_filter[2];
        m_filter[3] += (first - m_filter[3]) * m_low;
        return first - m_filter[3];
    }

    void SetBand(const SynthSpec& spec, float pitch) noexcept {
        m_high = OnePoleStep(spec.high_hz * pitch);
        m_low = OnePoleStep(spec.low_hz * pitch);
    }

    void RenderNoise(const SynthSpec& spec, std::span<float> out, float pitch) noexcept {
        SetBand(spec, pitch);
        const float step = spec.gust_hz / static_cast<float>(kMixSampleRate);
        for (float& sample : out) {
            m_gust_phase += step;
            if (m_gust_phase >= 1.0f) {
                m_gust_phase -= 1.0f;
                m_gust_from = m_gust_to;
                m_gust_to = m_random.Unit();
            }
            const float t = m_gust_phase * m_gust_phase * (3.0f - 2.0f * m_gust_phase);
            const float gust = m_gust_from + (m_gust_to - m_gust_from) * t;
            sample = Band(m_random.Between(-1.0f, 1.0f)) * (1.0f - spec.gust_depth * gust);
        }
    }

    void RenderImpact(const SynthSpec& spec, std::span<float> out) noexcept {
        for (std::size_t i = 0; i < m_ring_count; ++i)
            for (float& sample : out)
                sample += m_rings[i].Next();
        if (m_noise_gain > 1e-6f) {
            SetBand(spec, 1.0f);
            for (float& sample : out) {
                sample += Band(m_random.Between(-1.0f, 1.0f)) * m_noise_gain;
                m_noise_gain *= m_noise_fall;
            }
        }
    }

    void
    RenderDrops(const SynthSpec& spec, std::span<float> out, float pitch, float density) noexcept {
        const float chance =
            spec.rate_hz * std::clamp(density, 0.0f, 1.0f) / static_cast<float>(kMixSampleRate);
        const float octaves = std::log2(spec.high_hz / spec.low_hz);
        for (float& sample : out) {
            if (m_random.Unit() < chance) {
                // Oldest ring first: by then it has the least left to say.
                const float hz = spec.low_hz * std::exp2(octaves * m_random.Unit()) * pitch;
                const float gain = m_random.Unit();
                m_rings[m_ring_count].Strike(
                    std::min(hz, 20'000.0f), spec.decay_s, gain * gain, 0.0);
                m_ring_count = (m_ring_count + 1) % m_rings.size();
            }
            for (Ring& ring : m_rings)
                sample += ring.Next();
        }
    }

    SoundRandom m_random;
    std::uint64_t m_elapsed = 0;
    std::uint64_t m_length = 0;
    std::array<Ring, SynthSpec::kMaxModes> m_rings{};
    std::size_t m_ring_count = 0;
    std::array<float, 4> m_filter{};
    float m_low = 0.0f;
    float m_high = 1.0f;
    float m_noise_gain = 0.0f;
    float m_noise_fall = 0.0f;
    float m_gust_phase = 0.0f;
    float m_gust_from = 0.0f;
    float m_gust_to = 0.0f;
};

} // namespace Luminumbra::Client::Audio
