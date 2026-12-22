#include "LegacyReverbProxy.h"
#include "audio/DiffuseReverb.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <limits>
#include <numbers>
#include <span>
#include <string>
#include <vector>

namespace {
using Luminumbra::Client::Audio::DiffuseReverb;
using Luminumbra::Client::Audio::DiffuseReverbParams;
using Luminumbra::Client::Audio::ReverbStage;
namespace legacy = Luminumbra::Client::AudioModel;

constexpr unsigned kRate = 48000;

DiffuseReverbParams Wet(float seconds) {
    return {.wet = 1, .dry = 0, .size = 0, .rt60 = {seconds, seconds, seconds}};
}

std::vector<float> Impulse(unsigned rate, DiffuseReverbParams params, std::size_t frames) {
    DiffuseReverb room(rate, params);
    std::vector<float> stereo(frames * 2);
    stereo[0] = stereo[1] = 1;
    room.process(stereo);
    return stereo;
}

// Plot only synthetic samples and perform all file I/O outside the render.
void WritePlot(const char* filename,
               const char* title,
               std::span<const double> values,
               double minimum,
               double maximum,
               unsigned durationMs) {
    const std::filesystem::path folder(LUMINUMBRA_TEST_ARTIFACT_DIR);
    std::filesystem::create_directories(folder);
    std::ofstream out(folder / filename);
    ASSERT_TRUE(out);
    out << R"(<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 900 320">)"
        << R"(<rect width="900" height="320" fill="white"/>)"
        << R"(<g font-family="sans-serif" fill="#172d42"><text x="70" y="25">)" << title
        << "</text>";
    for (int i = 0; i <= 4; ++i) {
        const int y = 50 + 55 * i;
        out << "<path stroke='#dce5eb' d='M70 " << y << "h800'/>" << "<text x='60' y='" << y + 5
            << "' text-anchor='end'>" << maximum - (maximum - minimum) * i / 4 << "</text>"
            << "<text x='" << 70 + 200 * i << "' y='298' text-anchor='middle'>"
            << durationMs * static_cast<unsigned>(i) / 4 << " ms</text>";
    }
    out << "<polyline fill='none' stroke='#076c89' stroke-width='1.5' points='";
    for (std::size_t i = 0; i < values.size(); ++i) {
        const double x = static_cast<double>(i) / static_cast<double>(values.size() - 1);
        const double y = (maximum - std::clamp(values[i], minimum, maximum)) / (maximum - minimum);
        out << 70 + 800 * x << ',' << 50 + 220 * y << ' ';
    }
    out << "'/></g></svg>";
    out.close();
    EXPECT_TRUE(out);
}

// Schroeder reverse integration followed by least-squares T30 extrapolation.
// Only the samples and clock enter the estimator. Reject silence and fits that
// don't span the required dynamic range.
double MeasureSeconds(std::span<const float> stereo, unsigned rate, bool plot = false) {
    std::vector<double> decay(stereo.size() / 2);
    double energy = 0;
    for (auto i = decay.size(); i > 0; --i) {
        const double left = stereo[2 * i - 2];
        const double right = stereo[2 * i - 1];
        energy += left * left + right * right;
        decay[i - 1] = energy;
    }
    if (!std::isfinite(energy) || energy <= 0)
        return 0;
    if (plot) {
        std::vector<double> db;
        for (std::size_t i = 0; i < decay.size(); i += rate / 1000)
            db.push_back(10 * std::log10(std::max(1.0e-8, decay[i] / energy)));
        WritePlot("reverb-impulse.svg",
                  "Impulse energy decay (dB), 2 s target at 48 kHz",
                  db,
                  -80,
                  0,
                  static_cast<unsigned>(db.size() - 1));
    }
    double n = 0;
    double x = 0;
    double y = 0;
    double xx = 0;
    double xy = 0;
    double range = 0;
    double first = 0;
    for (std::size_t i = 0; i < decay.size() && decay[i] > 0; ++i) {
        const double db = 10 * std::log10(decay[i] / energy);
        if (db > -5)
            continue;
        if (db < -35)
            break;
        if (n == 0)
            first = db;
        range = first - db;
        const double seconds = static_cast<double>(i) / rate;
        n += 1;
        x += seconds;
        y += db;
        xx += seconds * seconds;
        xy += seconds * db;
    }
    if (range < 25 || n < 2 || n * xy >= x * y)
        return 0;
    return -60 * (n * xx - x * x) / (n * xy - x * y);
}

// Reject isolated repeats even if the decay of the individual echoes fits.
double Occupancy(std::span<const float> stereo, unsigned rate) {
    unsigned occupied = 0;
    for (unsigned i = rate / 10; i < rate / 5; ++i)
        if (std::abs(stereo[2 * i]) + std::abs(stereo[2 * i + 1]) > 1.0e-7f)
            ++occupied;
    return static_cast<double>(occupied) / (rate / 10);
}

TEST(DiffuseReverb, MeasuredDecayAndDensityAcrossSampleRates) {
    for (const unsigned rate : {44100u, 48000u, 96000u}) {
        for (const unsigned ms : {300u, 500u, 800u, 1200u, 2000u, 3000u, 4000u}) {
            SCOPED_TRACE(::testing::Message() << rate << " Hz, " << ms << " ms");
            const auto samples =
                Impulse(rate, Wet(static_cast<float>(ms) / 1000.0f), rate * (ms + 500u) / 1000u);
            const double measured = MeasureSeconds(samples, rate, rate == kRate && ms == 2000);
            RecordProperty("rt60_ms_" + std::to_string(rate) + "_" + std::to_string(ms),
                           std::to_string(1000 * measured));
            EXPECT_NEAR(1000 * measured, ms, 0.2 * ms);
            EXPECT_GT(Occupancy(samples, rate), 0.8);
        }
    }
}

TEST(DiffuseReverb, EstimatorRejectsTheSingleDelay) {
    std::vector<float> samples(2 * 5 * kRate);
    std::vector<float> history(kRate * 90 / 1000);
    const auto params = legacy::ReverbProxyFromParams(1, 0, 4);
    for (std::size_t i = 0; i < samples.size() / 2; ++i) {
        samples[2 * i] = legacy::StepReverbProxySample(
            i == 0 ? 1.0f : 0.0f, history[i % history.size()], params);
    }
    const double measured = MeasureSeconds(samples, kRate);
    EXPECT_GT(measured, 0);
    EXPECT_GT(std::abs(measured - 4), 0.8);
    EXPECT_LT(Occupancy(samples, kRate), 0.01);
}

// Sum Hann-windowed Fourier power in the second half of a one-second
// impulse response. Use a probe well inside each band and include both ears.
double LatePower(std::span<const float> samples, double frequency) {
    constexpr unsigned window = kRate / 20;
    double power = 0;
    for (std::size_t base = kRate; base + 2 * window <= samples.size(); base += 2 * window) {
        for (unsigned channel = 0; channel < 2; ++channel) {
            double real = 0;
            double imag = 0;
            for (unsigned i = 0; i < window; ++i) {
                const double phase = 2 * std::numbers::pi * i;
                const double x = samples[base + 2 * i + channel] * (1 - std::cos(phase / window));
                real += x * std::cos(phase * frequency / kRate);
                imag += x * std::sin(phase * frequency / kRate);
            }
            power += real * real + imag * imag;
        }
    }
    return power;
}

TEST(DiffuseReverb, SizeMovesTheWetOnset) {
    auto params = Wet(2);
    const auto full = Impulse(kRate, params, kRate);
    params.size = 1;
    const auto large = Impulse(kRate, params, kRate);
    const auto onset = [](const auto& samples) {
        return std::find_if(
                   samples.begin(), samples.end(), [](float x) { return std::abs(x) > 1.0e-6f; }) -
               samples.begin();
    };
    EXPECT_EQ(onset(large) - onset(full), 2 * static_cast<int>(kRate) / 40);
}

TEST(DiffuseReverb, BandDecayIsSelectiveAndDampingShortensTheBrightTail) {
    constexpr std::array frequencies{200.0, 2500.0, 16000.0};
    const auto full = Impulse(kRate, Wet(2), kRate);
    for (std::size_t band = 0; band < frequencies.size(); ++band) {
        auto params = Wet(2);
        params.rt60[band] = 0.5f;
        const auto shortened = Impulse(kRate, params, kRate);
        for (std::size_t probe = 0; probe < frequencies.size(); ++probe) {
            SCOPED_TRACE(::testing::Message() << "band " << band << ", probe " << probe);
            const double baseline = LatePower(full, frequencies[probe]);
            ASSERT_GT(baseline, 1.0e-8);
            const double relative = LatePower(shortened, frequencies[probe]) / baseline;
            if (band == probe) {
                EXPECT_LT(relative, 0.1);
            } else {
                EXPECT_GT(relative, 0.2);
            }
        }
    }
    auto damped = Wet(2);
    damped.damping = 1;
    EXPECT_LT(LatePower(Impulse(kRate, damped, kRate), frequencies.back()),
              0.1 * LatePower(full, frequencies.back()));
}

TEST(DiffuseReverb, ToneTransitionsStayContinuousAcrossCallbackBoundaries) {
    DiffuseReverb room(kRate);
    std::array<float, 2 * 240> block{};
    std::array<float, 2> previous{};
    std::vector<double> transition;
    float maxStep = 0;
    float maxDifference = 0;
    for (unsigned b = 0; b < 400; ++b) {
        // Change at the peak of the input to expose abrupt gain changes.
        if (b % 40 == 1) {
            auto params = Wet(b % 160 == 1 ? 0.3f : 2.5f);
            params.size = b % 80 == 1 ? 1.0f : 0.0f;
            params.damping = params.size;
            params.bypass = b % 160 == 121;
            room.set_parameters(params);
        }
        for (unsigned i = 0; i < block.size() / 2; ++i) {
            const double phase = 2 * std::numbers::pi * 50 * (240 * b + i) / kRate;
            block[2 * i] = block[2 * i + 1] = 0.125f * static_cast<float>(std::sin(phase));
        }
        const float input = block.front();
        room.process(block);
        maxDifference = std::max(maxDifference, std::abs(input - block.front()));
        if (b % 160 == 129) {
            EXPECT_FLOAT_EQ(block.front(), input);
        }
        for (std::size_t i = 0; i < block.size(); ++i) {
            ASSERT_TRUE(std::isfinite(block[i]));
            maxStep = std::max(maxStep, std::abs(block[i] - previous[i % 2]));
            previous[i % 2] = block[i];
            if (b >= 117 && b < 133 && i % 2 == 0)
                transition.push_back(block[i]);
        }
    }
    WritePlot(
        "reverb-tone.svg", "50 Hz left output, bypass starts at 20 ms", transition, -0.5, 0.5, 80);
    RecordProperty("max_sample_delta", std::to_string(maxStep));
    EXPECT_GT(maxDifference, 0.05f);
    EXPECT_LT(maxStep, 0.025f);
}

TEST(DiffuseReverb, InvalidControlsAreBoundedAndSilenceClearsHistory) {
    auto params = Wet(100);
    params.rt60[0] = -1;
    params.rt60[1] = std::numeric_limits<float>::quiet_NaN();
    params.damping = std::numeric_limits<float>::infinity();
    const auto samples = Impulse(kRate, params, 10 * kRate);
    EXPECT_GT(Occupancy(samples, kRate), 0.8);
    EXPECT_TRUE(std::all_of(samples.begin(), samples.end(), [](float x) {
        return std::isfinite(x) && std::abs(x) < 1.0f;
    }));
    EXPECT_TRUE(
        std::all_of(samples.end() - 2 * kRate, samples.end(), [](float x) { return x == 0; }));
}

class TwoTapConvolution final : public ReverbStage {
public:
    void process(std::span<float> stereo) noexcept override {
        for (std::size_t i = 0; i < stereo.size(); ++i) {
            const float input = stereo[i];
            if (samplesSeen++ > 2 && input != 0)
                receivedTail = true;
            stereo[i] += 0.5f * previous[i % 2];
            previous[i % 2] = input;
        }
    }
    std::array<float, 2> previous{};
    std::size_t samplesSeen = 0;
    bool receivedTail = false;
};

TEST(DiffuseReverb, ConvolutionReceivesWetOutputAcrossIrregularBlocks) {
    const auto expected = Impulse(kRate, Wet(1), kRate / 4);
    ASSERT_GT(Occupancy(expected, kRate), 0.8);
    TwoTapConvolution convolution;
    DiffuseReverb room(kRate, Wet(1), &convolution);
    std::vector<float> actual(expected.size());
    actual[0] = actual[1] = 1;
    std::span<float> rest(actual);
    while (!rest.empty()) {
        const auto n = std::min<std::size_t>(rest.size(), 2 * 137);
        room.process(rest.first(n));
        rest = rest.subspan(n);
    }
    EXPECT_EQ(convolution.samplesSeen, actual.size());
    EXPECT_TRUE(convolution.receivedTail);
    for (std::size_t i = 2; i < actual.size(); ++i)
        ASSERT_FLOAT_EQ(actual[i], expected[i] + 0.5f * expected[i - 2]);
}
} // namespace
