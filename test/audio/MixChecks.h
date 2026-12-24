#pragma once

// Automatic checks for the faults the owner named while judging the listening
// demo: a storm that stays loud, too much low end in it, and footsteps that
// knock. The limits are the ones the accepted round 3 mix was held to.

#include "audio/LoudnessMeter.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <numbers>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace Luminumbra::TestSupport {

struct MixWindow {
    double from = 0.0;
    double to = 0.0;
};

struct MixTimeline {
    MixWindow calm;
    MixWindow storm;
    MixWindow cave;
    std::vector<MixWindow> walks;
    std::vector<double> steps; // Seconds.
};

struct MixReport {
    double calm_lufs = 0.0;
    double storm_over_calm = 0.0; // Loudest 5 s against the calm median, LU.
    double longest_loud_run_s = 0.0;
    double low_share = 0.0;
    double knock_db = -99.0;
    double cave_over_calm = 0.0;

    // Names the faults an owner would hear. Empty: the mix passes.
    [[nodiscard]] std::vector<std::string> Faults() const {
        std::vector<std::string> faults;
        if (storm_over_calm > 8.0)
            faults.push_back("storm too loud");
        if (longest_loud_run_s > 10.0)
            faults.push_back("storm loud for too long");
        if (low_share > 0.40)
            faults.push_back("too much low end");
        if (knock_db > 0.0)
            faults.push_back("footsteps knock");
        if (cave_over_calm > 8.0)
            faults.push_back("cave too loud");
        return faults;
    }
};

namespace MixDetail {

inline constexpr double kRate = 48'000.0;
inline constexpr double kBlock = 5.0;
inline constexpr double kHop = 0.25;

// Fourth-order Butterworth low-pass or high-pass, in place.
inline void Butterworth(std::vector<double>& x, double hz, bool high) {
    for (const double q : {0.5411961, 1.3065630}) {
        const double w = 2.0 * std::numbers::pi * hz / kRate;
        const double alpha = std::sin(w) / (2.0 * q);
        const double c = std::cos(w);
        const double a0 = 1.0 + alpha;
        const double b1 = (high ? -(1.0 + c) : 1.0 - c) / a0;
        const double b0 = std::abs(b1) / 2.0;
        const double a1 = -2.0 * c / a0;
        const double a2 = (1.0 - alpha) / a0;
        double z1 = 0.0, z2 = 0.0;
        for (double& v : x) {
            const double y = b0 * v + z1;
            z1 = b1 * v - a1 * y + z2;
            z2 = b0 * v - a2 * y;
            v = y;
        }
    }
}

// Running sum over frames of the band's energy in both channels.
inline std::vector<double> BandEnergy(std::span<const float> stereo, double low, double high) {
    std::vector<double> sums(stereo.size() / 2 + 1, 0.0);
    for (std::size_t channel = 0; channel < 2; ++channel) {
        std::vector<double> x(stereo.size() / 2);
        for (std::size_t i = 0; i < x.size(); ++i)
            x[i] = static_cast<double>(stereo[i * 2 + channel]);
        Butterworth(x, low, true);
        if (high > 0.0)
            Butterworth(x, high, false);
        double sum = 0.0;
        for (std::size_t i = 0; i < x.size(); ++i) {
            sum += x[i] * x[i];
            sums[i + 1] += sum;
        }
    }
    return sums;
}

inline double Median(std::vector<double> values) {
    if (values.empty())
        return 0.0;
    const auto middle = values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2);
    std::ranges::nth_element(values, middle);
    return *middle;
}

// How far the band rises with each step above its own usual level, in dB.
inline double StepRise(const std::vector<double>& energy,
                       const std::vector<double>& steps,
                       const MixWindow& window) {
    constexpr int before = 30, after = 90; // 5 ms steps: -0.15 to 0.45 s.
    std::vector<double> profile;
    for (int lag = -before; lag < after; ++lag) {
        double sum = 0.0;
        int count = 0;
        for (const double step : steps) {
            if (step < window.from || step > window.to)
                continue;
            const double at = (step + lag * 0.005) * kRate;
            if (at < 0.0 || at + 384.0 >= static_cast<double>(energy.size()))
                continue;
            const auto i = static_cast<std::size_t>(at);
            sum += 10.0 * std::log10((energy[i + 384] - energy[i]) / 384.0 + 1e-14); // 8 ms
            ++count;
        }
        profile.push_back(count > 0 ? sum / count : -140.0);
    }
    return *std::ranges::max_element(profile) - Median(profile);
}

} // namespace MixDetail

inline MixReport CheckMix(std::span<const float> stereo, const MixTimeline& timeline) {
    using namespace MixDetail;
    MixReport report;
    const auto blocks = Client::Audio::WindowLoudness(stereo,
                                                      2,
                                                      static_cast<std::size_t>(kBlock * kRate),
                                                      static_cast<std::size_t>(kHop * kRate));
    const auto within = [&](const MixWindow& window) {
        std::vector<std::pair<double, double>> out; // Start time, loudness.
        for (std::size_t i = 0; i < blocks.size(); ++i) {
            const double start = static_cast<double>(i) * kHop;
            if (start >= window.from && start + kBlock <= window.to)
                out.emplace_back(start, blocks[i]);
        }
        return out;
    };
    std::vector<double> calm;
    for (const auto& [start, lufs] : within(timeline.calm))
        calm.push_back(lufs);
    report.calm_lufs = Median(calm);

    const auto low = BandEnergy(stereo, 20.0, 150.0);
    const auto all = BandEnergy(stereo, 20.0, 0.0);
    double loudest = -120.0;
    int run = 0, longest = 0;
    for (const auto& [start, lufs] : within(timeline.storm)) {
        loudest = std::max(loudest, lufs);
        run = lufs > report.calm_lufs + 6.0 ? run + 1 : 0;
        longest = std::max(longest, run);
        if (lufs > report.calm_lufs + 3.0) {
            const auto from = static_cast<std::size_t>(start * kRate);
            const auto to = static_cast<std::size_t>((start + kBlock) * kRate);
            report.low_share =
                std::max(report.low_share, (low[to] - low[from]) / (all[to] - all[from] + 1e-30));
        }
    }
    report.storm_over_calm = loudest - report.calm_lufs;
    report.longest_loud_run_s = longest > 0 ? (longest - 1) * kHop + kBlock : 0.0;

    const auto mid = BandEnergy(stereo, 300.0, 1'700.0);
    const auto presence = BandEnergy(stereo, 1'700.0, 4'500.0);
    for (const MixWindow& walk : timeline.walks) {
        const double rise = StepRise(mid, timeline.steps, walk);
        if (rise > 4.0)
            report.knock_db =
                std::max(report.knock_db, rise - StepRise(presence, timeline.steps, walk));
    }

    double cave = -120.0;
    for (const auto& [start, lufs] : within(timeline.cave))
        cave = std::max(cave, lufs);
    report.cave_over_calm = cave - report.calm_lufs;
    return report;
}

} // namespace Luminumbra::TestSupport
