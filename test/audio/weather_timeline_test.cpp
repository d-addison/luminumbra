// A scripted weather timeline through the real mixer: clear, rain, storm, clear, an abrupt
// jump and a teleport.
//
// Red: a loop starts or stops at the wrong time, a fade turns back or clicks, or a voice is
// left behind.

#include "audio/OfflineSoundRender.h"
#include "audio/SoundMixer.h"
#include "audio/WorldSounds.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <complex>
#include <functional>
#include <map>
#include <numbers>
#include <set>
#include <span>
#include <string>
#include <vector>

using namespace Luminumbra::Client::Audio;

namespace {

constexpr double kFade = 0.5;

// "<hz>.wav": a 4 s sine with whole cycles, so a loop has no seam and any click is ours.
bool Decode(const std::string& path, SoundClip& clip) {
    const double hz = std::stod(path);
    clip.samples.resize(192'000);
    for (std::size_t i = 0; i < clip.samples.size(); ++i)
        clip.samples[i] = static_cast<float>(
            0.3 * std::sin(2.0 * std::numbers::pi * hz * static_cast<double>(i) / 48'000.0));
    return true;
}

std::unique_ptr<SoundMixer> Mixer() {
    const auto bed = [](const char* name, const char* role, const char* clip) {
        return "\"" + std::string(name) + R"(": {"role": ")" + role +
               R"(", "spatial": false, "fade_in_s": 0.5, "fade_out_s": 0.5, "max_instances": 5, "layers": [{"clips": [")" +
               clip +
               R"("], "loop": true, "loop_crossfade_s": 0, "intensity": {"gain_db": [[0, -12], [1, 0]]}}]})";
    };
    SoundMixerConfig config;
    config.library = SoundLibrary::Parse(R"({"schema": "luminumbra.sound_events.v1", "events": {)" +
                                         bed("rain_open", "rain", "200.wav") + "," +
                                         bed("wind_open", "wind", "300.wav") + "}}");
    config.decoder = Decode;
    config.telemetry = true;
    auto mixer = std::make_unique<SoundMixer>(std::move(config));
    mixer->Clips().Wait();
    return mixer;
}

struct Moment {
    float rain = 0.0f;
    float wind_mps = 0.0f;
    float openness = 1.0f;
};
using Script = std::function<Moment(double)>;

struct Run {
    std::vector<float> audio;
    std::map<std::string, std::vector<double>> starts, stops; // As rendered.
};

Run Play(SoundMixer& mixer, double seconds, const Script& script, double teleport_at = -1.0) {
    Run run;
    SoundGaps gaps;
    std::set<std::string> before;
    bool teleported = false;
    run.audio = RenderOffline(mixer, seconds, [&](double t) {
        std::set<std::string> now;
        for (const auto& voice : mixer.Rendered())
            if (voice.handle)
                now.insert(mixer.Library().Events()[voice.event].name);
        for (const auto& name : now)
            if (!before.contains(name))
                run.starts[name].push_back(t);
        for (const auto& name : before)
            if (!now.contains(name))
                run.stops[name].push_back(t);
        before = std::move(now);
        if (teleport_at >= 0.0 && t >= teleport_at && !teleported) {
            mixer.ResetWorld();
            teleported = true;
        }
        const Moment moment = script(t);
        for (const auto& sound :
             SurroundingSounds({.openness = moment.openness},
                               {.wind_mps = {moment.wind_mps, 0.0f}, .precipitation = moment.rain},
                               {},
                               {}))
            (void)SendWorldSound(&mixer, nullptr, sound, gaps);
    });
    return run;
}

double Rms(const std::vector<float>& audio, double from, double to) {
    const auto first = static_cast<std::size_t>(from * 48'000.0) * 2;
    const auto last = std::min(static_cast<std::size_t>(to * 48'000.0) * 2, audio.size());
    double sum = 0.0;
    for (std::size_t i = first; i < last; ++i)
        sum += static_cast<double>(audio[i]) * audio[i];
    return std::sqrt(sum / static_cast<double>(std::max<std::size_t>(last - first, 1)));
}

// Strength of one frequency.
double Tone(const std::vector<float>& audio, double hz, double from, double to) {
    const auto first = static_cast<std::size_t>(from * 48'000.0);
    const auto last = std::min(static_cast<std::size_t>(to * 48'000.0), audio.size() / 2);
    std::complex<double> sum;
    for (std::size_t i = first; i < last; ++i)
        sum += static_cast<double>(audio[2 * i]) *
               std::polar(1.0, 2.0 * std::numbers::pi * hz * static_cast<double>(i) / 48'000.0);
    return std::abs(sum) / static_cast<double>(std::max<std::size_t>(last - first, 1));
}

// The largest step between two samples of one channel. The highest tone here moves at most
// 4.5 % of its amplitude per sample, so a cut loop stands far above the limit.
void ExpectNoClick(const std::vector<float>& audio) {
    float peak = 0.0f, step = 0.0f;
    for (std::size_t i = 2; i < audio.size(); ++i) {
        peak = std::max(peak, std::abs(audio[i]));
        step = std::max(step, std::abs(audio[i] - audio[i - 2]));
    }
    ASSERT_GT(peak, 0.0f);
    EXPECT_LT(step, 0.06f * peak);
}

void ExpectOnce(const Run& run, const std::string& event, double start, double stop) {
    ASSERT_TRUE(run.starts.contains(event)) << event;
    ASSERT_TRUE(run.stops.contains(event)) << event;
    ASSERT_EQ(run.starts.at(event).size(), 1u) << event;
    ASSERT_EQ(run.stops.at(event).size(), 1u) << event;
    EXPECT_NEAR(run.starts.at(event)[0], start, 0.1) << event;
    EXPECT_NEAR(run.stops.at(event)[0], stop, 0.15) << event;
}

float Ramp(double t, double from, double to) {
    return static_cast<float>(std::clamp((t - from) / (to - from), 0.0, 1.0));
}

// Loops the world no longer asks for end after this and their fade.
constexpr double kGrace = 0.25;

} // namespace

TEST(WeatherTimeline, RainStormAndClearStartAndStopEachLoopOnce) {
    auto mixer = Mixer();
    // Rain from 1 s, storm wind from 3 s, both gone by 6 s.
    const auto run = Play(*mixer, 8.0, [](double t) {
        const float leaving = 1.0f - Ramp(t, 5.0, 6.0);
        return Moment{.rain = Ramp(t, 1.0, 2.0) * leaving,
                      .wind_mps = 18.0f * Ramp(t, 3.0, 4.0) * leaving};
    });
    ASSERT_EQ(run.starts.size(), 2u) << "rain and wind are one event each";
    ExpectOnce(run, "rain_open", 1.0, 6.0 + kGrace + kFade);
    ExpectOnce(run, "wind_open", 3.0, 6.0 + kGrace + kFade);
    ExpectNoClick(run.audio);
    EXPECT_LT(Rms(run.audio, 0.0, 0.9), 1e-6);
    // Five places play the same tone at their own phase, so only its presence is certain.
    EXPECT_GT(Tone(run.audio, 300.0, 4.0, 5.0), 20.0 * Tone(run.audio, 300.0, 2.2, 2.9))
        << "the storm is heard over the rain";
    EXPECT_LT(Rms(run.audio, 7.5, 8.0), 1e-6);
    EXPECT_EQ(mixer->PlayingCount(), 0u);
}

TEST(WeatherTimeline, FadesNeverTurnBack) {
    auto mixer = Mixer();
    const auto run = Play(*mixer, 7.0, [](double t) {
        return Moment{.rain = Ramp(t, 0.5, 2.5) * (1.0f - Ramp(t, 4.0, 6.0))};
    });
    // Windows of twenty whole cycles. Two per cent covers a gain step inside a window.
    for (double t = 0.5; t < 2.8; t += 0.1)
        EXPECT_GE(Rms(run.audio, t + 0.1, t + 0.2), 0.98 * Rms(run.audio, t, t + 0.1)) << t;
    for (double t = 4.0; t < 6.8; t += 0.1)
        EXPECT_LE(Rms(run.audio, t + 0.1, t + 0.2), 1.02 * Rms(run.audio, t, t + 0.1) + 1e-7) << t;
}

TEST(WeatherTimeline, AnAbruptJumpStillFades) {
    auto mixer = Mixer();
    // As after sleeping or a time command: full storm and back within one frame.
    const auto run = Play(*mixer, 5.0, [](double t) {
        const bool storm = t >= 1.0 && t < 3.0;
        return Moment{.rain = storm ? 1.0f : 0.0f, .wind_mps = storm ? 18.0f : 0.0f};
    });
    ExpectOnce(run, "rain_open", 1.0, 3.0 + kGrace + kFade);
    ExpectOnce(run, "wind_open", 1.0, 3.0 + kGrace + kFade);
    ExpectNoClick(run.audio);
    EXPECT_EQ(mixer->PlayingCount(), 0u);
}

TEST(WeatherTimeline, WalkingIntoACaveKeepsTheLoops) {
    auto mixer = Mixer();
    const auto run = Play(*mixer, 6.0, [](double t) {
        return Moment{.rain = t < 4.0 ? 0.8f : 0.0f, .openness = 1.0f - Ramp(t, 1.0, 2.0)};
    });
    ASSERT_EQ(run.starts.size(), 1u) << "no second loop takes over";
    ExpectOnce(run, "rain_open", 0.0, 4.0 + kGrace + kFade);
    EXPECT_EQ(mixer->Counters().started, 5u) << "every place around the listener starts once";
    ExpectNoClick(run.audio);
    EXPECT_EQ(mixer->PlayingCount(), 0u);
}

TEST(WeatherTimeline, ATeleportEndsTheOldWeatherWithoutAClick) {
    auto mixer = Mixer();
    // From a storm into a dry place.
    const auto run =
        Play(*mixer, 4.0, [](double t) { return Moment{.rain = t < 2.0 ? 1.0f : 0.0f}; }, 2.0);
    ExpectOnce(run, "rain_open", 0.0, 2.15);
    ExpectNoClick(run.audio);
    EXPECT_EQ(mixer->PlayingCount(), 0u);
}

TEST(WeatherTimeline, ClosingAndReopeningStartsClean) {
    const Script rain = [](double) {
        return Moment{.rain = 0.7f};
    };
    std::vector<float> first, second;
    for (auto* audio : {&first, &second}) {
        auto mixer = Mixer(); // Torn down while the loop still plays.
        EXPECT_EQ(mixer->PlayingCount(), 0u);
        *audio = Play(*mixer, 1.5, rain).audio;
        EXPECT_EQ(mixer->PlayingCount(), 5u);
        EXPECT_EQ(mixer->Counters().started, 5u);
    }
    EXPECT_EQ(first, second);
}

TEST(WeatherTimeline, TheSameWeatherIsAskedForWithoutAudio) {
    // No mixer, as without a device: the requests are the same and nothing fails.
    SoundGaps gaps;
    const auto asked =
        SurroundingSounds({}, {.wind_mps = {9.0f, 0.0f}, .precipitation = 0.5f}, {}, {});
    ASSERT_EQ(asked.size(), 10u) << "wind and rain from five places each";
    for (const auto& sound : asked)
        EXPECT_FALSE(SendWorldSound(nullptr, nullptr, sound, gaps));
    EXPECT_TRUE(gaps.TakeNew().empty()) << "silence without a device is no gap";
}
