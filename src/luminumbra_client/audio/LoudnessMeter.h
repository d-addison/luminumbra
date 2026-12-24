#pragma once

// Loudness (ITU-R BS.1770, 48 kHz) and true-peak measurement, shared by the
// clip loader, the master chain and the offline mix tests.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <numbers>
#include <span>
#include <vector>

namespace Luminumbra::Client::Audio {

inline constexpr double kSilenceLufs = -120.0;

[[nodiscard]] inline float DbToGain(float db) noexcept {
    return std::pow(10.0f, db * 0.05f);
}

[[nodiscard]] inline float GainToDb(float gain) noexcept {
    return 20.0f * std::log10(std::max(gain, 1e-6f));
}

// `power` is the mean square of the K-weighted signal, summed over channels.
[[nodiscard]] inline double PowerToLufs(double power) noexcept {
    return power > 1e-12 ? -0.691 + 10.0 * std::log10(power) : kSilenceLufs;
}

// K-weighting for one channel at 48 kHz.
class KWeightingFilter {
public:
    [[nodiscard]] double Process(double x) noexcept {
        const double shelf = 1.53512485958697 * x + z_[0];
        z_[0] = -2.69169618940638 * x + 1.69065929318241 * shelf + z_[1];
        z_[1] = 1.19839281085285 * x - 0.73248077421585 * shelf;
        const double y = shelf + z_[2];
        z_[2] = -2.0 * shelf + 1.99004745483398 * y + z_[3];
        z_[3] = shelf - 0.99007225036621 * y;
        return y;
    }
    void Flush() noexcept {
        for (double& z : z_)
            if (std::abs(z) < 1e-18)
                z = 0.0;
    }

private:
    std::array<double, 4> z_{};
};

// Four-times oversampled peak of one channel. Reports the largest magnitude
// between the input samples `kDelay` and `kDelay - 1` frames ago.
class TruePeakFilter {
public:
    static constexpr std::size_t kTaps = 16;
    static constexpr std::size_t kPhases = 4;
    static constexpr std::size_t kDelay = kTaps / 2;

    TruePeakFilter() {
        // Kaiser-windowed sinc, one row per quarter-sample offset.
        constexpr double beta = 6.0;
        for (std::size_t phase = 0; phase < kPhases; ++phase) {
            double sum = 0.0;
            for (std::size_t tap = 0; tap < kTaps; ++tap) {
                const double t = static_cast<double>(tap) - static_cast<double>(kDelay) +
                                 static_cast<double>(phase) / kPhases;
                const double u = t / static_cast<double>(kDelay);
                const double window =
                    std::abs(u) < 1.0 ? Bessel(beta * std::sqrt(1.0 - u * u)) / Bessel(beta) : 0.0;
                const double a = std::numbers::pi * t;
                const double sinc = std::abs(t) < 1e-9 ? 1.0 : std::sin(a) / a;
                coefficients_[phase][tap] = static_cast<float>(sinc * window);
                sum += sinc * window;
            }
            for (float& c : coefficients_[phase])
                c = static_cast<float>(c / sum);
        }
    }

    [[nodiscard]] float Process(float x) noexcept {
        position_ = (position_ + kTaps - 1) % kTaps;
        // Stored twice so every window is contiguous.
        history_[position_] = history_[position_ + kTaps] = x;
        float peak = 0.0f;
        for (const auto& row : coefficients_) {
            float y = 0.0f;
            for (std::size_t tap = 0; tap < kTaps; ++tap)
                y += row[tap] * history_[position_ + tap];
            peak = std::max(peak, std::abs(y));
        }
        return peak;
    }

private:
    static double Bessel(double x) {
        double sum = 1.0, term = 1.0;
        for (int k = 1; k < 24; ++k) {
            term *= (x / (2.0 * k)) * (x / (2.0 * k));
            sum += term;
        }
        return sum;
    }

    std::array<std::array<float, kTaps>, kPhases> coefficients_{};
    std::array<float, kTaps * 2> history_{};
    std::size_t position_ = 0;
};

// Loudness of consecutive windows of interleaved audio, `hop` frames apart.
// A signal shorter than one window counts as padded with silence.
[[nodiscard]] inline std::vector<double> WindowLoudness(std::span<const float> interleaved,
                                                        std::size_t channels,
                                                        std::size_t window,
                                                        std::size_t hop) {
    std::vector<double> result;
    if (channels == 0 || window == 0 || hop == 0 || interleaved.size() < channels)
        return result;
    const std::size_t frames = interleaved.size() / channels;
    std::vector<KWeightingFilter> filters(channels);
    std::vector<double> sums(frames + 1, 0.0);
    for (std::size_t i = 0; i < frames; ++i) {
        double power = 0.0;
        for (std::size_t c = 0; c < channels; ++c) {
            const double y = filters[c].Process(interleaved[i * channels + c]);
            power += y * y;
        }
        sums[i + 1] = sums[i] + power;
    }
    if (frames <= window)
        return {PowerToLufs(sums.back() / static_cast<double>(window))};
    for (std::size_t start = 0; start + window <= frames; start += hop)
        result.push_back(
            PowerToLufs((sums[start + window] - sums[start]) / static_cast<double>(window)));
    return result;
}

// Gated programme loudness (BS.1770-4).
[[nodiscard]] inline double IntegratedLoudness(std::span<const float> interleaved,
                                               std::size_t channels) {
    const auto blocks = WindowLoudness(interleaved, channels, 19'200, 4'800);
    const auto gated_mean = [&](double gate) {
        double power = 0.0;
        std::size_t count = 0;
        for (const double lufs : blocks) {
            if (lufs > gate) {
                power += std::pow(10.0, (lufs + 0.691) / 10.0);
                ++count;
            }
        }
        return count > 0 ? PowerToLufs(power / static_cast<double>(count)) : kSilenceLufs;
    };
    const double ungated = gated_mean(-70.0);
    return ungated <= kSilenceLufs ? kSilenceLufs : gated_mean(ungated - 10.0);
}

} // namespace Luminumbra::Client::Audio
