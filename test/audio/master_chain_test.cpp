#include "audio/MasterChain.h"

#include <gtest/gtest.h>

#include <cmath>
#include <numbers>
#include <vector>

using namespace Luminumbra::Client::Audio;

namespace {

std::vector<float> Tone(double hz, double amplitude, double seconds, double phase = 0.0) {
    std::vector<float> out(static_cast<std::size_t>(seconds * 48'000.0) * 2);
    for (std::size_t i = 0; i < out.size() / 2; ++i)
        out[i * 2] = out[i * 2 + 1] = static_cast<float>(
            amplitude *
            std::sin(2.0 * std::numbers::pi * hz * static_cast<double>(i) / 48'000.0 + phase));
    return out;
}

float TruePeak(const std::vector<float>& stereo) {
    TruePeakFilter left, right;
    float peak = 0.0f;
    for (std::size_t i = 0; i + 1 < stereo.size(); i += 2)
        peak = std::max({peak, left.Process(stereo[i]), right.Process(stereo[i + 1])});
    return peak;
}

void Limit(std::vector<float>& stereo, float ceiling) {
    TruePeakLimiter limiter;
    for (std::size_t i = 0; i + 1 < stereo.size(); i += 2)
        limiter.Process(stereo[i], stereo[i + 1], ceiling);
}

} // namespace

TEST(LoudnessMeter, ReferenceTonesReadTheStandardValue) {
    // EBU Tech 3341 case 1: a stereo 1 kHz sine at -23 dBFS reads -23 LUFS.
    EXPECT_NEAR(
        IntegratedLoudness(Tone(1'000.0, std::pow(10.0, -23.0 / 20.0), 10.0), 2), -23.0, 0.1);
    EXPECT_NEAR(
        IntegratedLoudness(Tone(1'000.0, std::pow(10.0, -33.0 / 20.0), 10.0), 2), -33.0, 0.1);
}

TEST(LoudnessMeter, SilenceDoesNotCountTowardsTheAverage) {
    auto audio = Tone(1'000.0, 0.1, 5.0);
    const double loud = IntegratedLoudness(audio, 2);
    audio.resize(audio.size() * 3, 0.0f);
    EXPECT_NEAR(IntegratedLoudness(audio, 2), loud, 0.3);
    EXPECT_EQ(IntegratedLoudness(std::vector<float>(96'000, 0.0f), 2), kSilenceLufs);
}

TEST(LoudnessMeter, TruePeakSeesBetweenSamples) {
    // Sampled 45 degrees off its crests, this tone peaks 3 dB above any sample.
    const auto audio = Tone(12'000.0, 1.0, 0.1, std::numbers::pi / 4.0);
    float sample_peak = 0.0f;
    for (const float s : audio)
        sample_peak = std::max(sample_peak, std::abs(s));
    EXPECT_NEAR(sample_peak, 0.7071f, 0.001f);
    EXPECT_GT(TruePeak(audio), 0.95f);
}

TEST(TruePeakLimiter, ClippingFixtureStaysUnderTheCeiling) {
    const float ceiling = DbToGain(-1.3f);
    for (const double hz : {55.0, 997.0, 6'000.0, 12'000.0}) {
        auto audio = Tone(hz, 4.0, 1.0, 0.7);
        // Isolated spikes on top: the hardest case for a look-ahead limiter.
        for (std::size_t i = 9'000; i < audio.size(); i += 20'002)
            audio[i] = 9.0f;
        Limit(audio, ceiling);
        EXPECT_LE(TruePeak(audio), ceiling * 1.01f) << hz;
        EXPECT_GT(TruePeak(audio), ceiling * 0.7f) << hz;
    }
}

TEST(TruePeakLimiter, QuietAudioIsOnlyDelayed) {
    const auto input = Tone(440.0, 0.3, 0.5);
    auto output = input;
    Limit(output, DbToGain(-1.3f));
    const std::size_t delay = TruePeakLimiter::kLatencyFrames * 2;
    for (std::size_t i = delay; i < output.size(); ++i)
        ASSERT_NEAR(output[i], input[i - delay], 1e-6f) << i;
}

TEST(LoudnessGuard, SettlesALoudMixOnTheLimitAndNeverLiftsAQuietOne) {
    LoudnessGuard guard;
    auto loud = Tone(1'000.0, DbToGain(-12.0f), 20.0);
    for (std::size_t i = 0; i < loud.size(); i += 2) {
        const float gain = guard.Process(loud[i], loud[i + 1], -20.0f);
        loud[i] *= gain;
        loud[i + 1] *= gain;
    }
    const auto windows = WindowLoudness(loud, 2, 240'000, 48'000);
    EXPECT_NEAR(windows.back(), -20.0, 0.2);

    LoudnessGuard idle;
    const auto quiet = Tone(1'000.0, DbToGain(-40.0f), 6.0);
    for (std::size_t i = 0; i < quiet.size(); i += 2)
        ASSERT_FLOAT_EQ(idle.Process(quiet[i], quiet[i + 1], -20.0f), 1.0f);
}
