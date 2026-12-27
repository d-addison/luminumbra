// Plays a walk through forest, storm and cave with generated sounds at the
// engine's default role levels, and holds the result to the limits of the
// listening demo the owner accepted. No recording, no device.

#include "MixChecks.h"
#include "audio/OfflineSoundRender.h"
#include "audio/SoundMixer.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <string>
#include <vector>

using namespace Luminumbra::Client::Audio;
using namespace Luminumbra::TestSupport;
using Json = nlohmann::json;

namespace {

constexpr double kSceneSeconds = 90.0;

Json Events() {
    return Json::parse(R"({
      "wind": {"role": "wind", "spatial": false, "fade_in_s": 1.5, "fade_out_s": 2, "layers": [
        {"synth": {"kind": "noise", "low_hz": 150, "high_hz": 1200, "gust_depth": 0.4, "gust_hz": 0.4}}]},
      "leaves": {"role": "foliage", "spatial": false, "fade_in_s": 1.5, "fade_out_s": 2, "layers": [
        {"synth": {"kind": "noise", "low_hz": 1500, "high_hz": 7000, "gust_depth": 0.5, "gust_hz": 0.6}}]},
      "rain": {"role": "rain", "spatial": false, "fade_in_s": 2, "fade_out_s": 2, "layers": [
        {"synth": {"kind": "noise", "low_hz": 500, "high_hz": 8000}}]},
      "drops": {"role": "rain_drops", "spatial": false, "fade_in_s": 2, "fade_out_s": 2, "layers": [
        {"synth": {"kind": "drops", "low_hz": 1200, "high_hz": 6000, "rate_hz": 40, "decay_s": 0.03}}]},
      "insects": {"role": "insects", "spatial": false, "fade_in_s": 1.5, "fade_out_s": 2, "layers": [
        {"synth": {"kind": "noise", "low_hz": 3500, "high_hz": 6000}}]},
      "room": {"role": "room_air", "spatial": false, "fade_in_s": 1.5, "fade_out_s": 2, "layers": [
        {"synth": {"kind": "noise", "low_hz": 100, "high_hz": 800}}]},
      "torch": {"role": "fire", "min_distance_m": 1, "fade_in_s": 1, "fade_out_s": 1, "layers": [
        {"synth": {"kind": "noise", "low_hz": 300, "high_hz": 4000, "gust_depth": 0.6, "gust_hz": 5}}]},
      "bird": {"role": "birds", "min_distance_m": 8, "layers": [
        {"synth": {"kind": "impact", "modes": [{"hz": 3100, "decay_s": 0.5}, {"hz": 4300, "decay_s": 0.3, "gain": 0.5}]}}]},
      "thunder": {"role": "thunder", "spatial": false, "duck_beds_db": -2, "layers": [
        {"synth": {"kind": "impact", "low_hz": 80, "high_hz": 900, "noise": 1, "noise_decay_s": 1}}]},
      "step": {"role": "footstep", "min_distance_m": 2, "layers": [
        {"synth": {"kind": "impact", "low_hz": 700, "high_hz": 6000, "noise": 1, "noise_decay_s": 0.12},
         "gain_jitter_db": 1.5}]},
      "drip": {"role": "drip", "min_distance_m": 3, "layers": [
        {"synth": {"kind": "impact", "modes": [{"hz": 1400, "decay_s": 0.15}]}}]},
      "hit": {"role": "impact", "min_distance_m": 2, "duck_beds_db": -3, "layers": [
        {"synth": {"kind": "impact", "low_hz": 300, "high_hz": 5000, "noise": 0.6, "noise_decay_s": 0.4,
                   "modes": [{"hz": 420, "decay_s": 1.2}, {"hz": 930, "decay_s": 0.8, "gain": 0.6}]}}]},
      "strain": {"role": "strain", "min_distance_m": 2, "fade_in_s": 0.3, "fade_out_s": 0.4, "layers": [
        {"synth": {"kind": "noise", "low_hz": 400, "high_hz": 3000, "gust_depth": 0.8, "gust_hz": 6}}]}
    })");
}

MixTimeline Timeline() {
    MixTimeline timeline{{3, 16}, {22, 56}, {60, 90}, {{4, 16}, {24, 34}, {34, 43}, {60, 71}}, {}};
    for (int i = 0; i < 128; ++i) // Uneven, as real walking is.
        timeline.steps.push_back(3.5 + i * 0.54 + 0.03 * std::sin(i * 2.4));
    return timeline;
}

// Four crossed echoes standing in for a cave, loud enough to add what the
// demo's reverb added: about 5 LU on a cave walk. Outside it is silent.
class TestCave final : public ISpatializer {
public:
    static constexpr float kEntranceX = 100.0f;

    bool Prepare() override {
        return m_pan.Prepare();
    }
    void BeginBlock(const SpatialBlock& block) noexcept override {
        m_inside = block.listener.position.x > kEntranceX;
        m_send.fill(0.0f);
        m_pan.BeginBlock(block);
    }
    void StartVoice(std::size_t slot) noexcept override {
        m_pan.StartVoice(slot);
    }
    void
    RenderVoice(const SpatialVoice& voice, MonoBlock samples, StereoMix mix) noexcept override {
        for (std::size_t i = 0; m_inside && i < kMixBlockFrames; ++i)
            m_send[i] += samples[i] * voice.reverb_send;
        m_pan.RenderVoice(voice, samples, mix);
    }
    void EndBlock(StereoMix mix) noexcept override {
        constexpr std::array<std::size_t, 4> length{1'549, 1'867, 2'213, 2'591};
        for (std::size_t i = 0; i < kMixBlockFrames; ++i, ++m_frame) {
            std::array<float, 4> out{};
            float sum = 0.0f;
            for (std::size_t line = 0; line < 4; ++line)
                sum += out[line] = m_lines[line][m_frame % length[line]];
            for (std::size_t line = 0; line < 4; ++line)
                m_lines[line][m_frame % length[line]] =
                    m_send[i] * 0.5f + 0.85f * (out[line] - 0.5f * sum);
            mix.left[i] += kReturn * (out[0] + out[1]);
            mix.right[i] += kReturn * (out[2] + out[3]);
        }
    }

private:
    static constexpr float kReturn = 0.5f;
    PanSpatializer m_pan;
    bool m_inside = false;
    std::size_t m_frame = 0;
    std::array<float, kMixBlockFrames> m_send{};
    std::array<std::array<float, 2'600>, 4> m_lines{};
};

struct Scene {
    std::vector<float> audio;
    float guard_db = 0.0f;
};

Scene Render(SoundPreset preset, const Json& events, bool cave = true, float storm_gain_db = 0.0f) {
    SoundMixerConfig config;
    config.library = SoundLibrary::Parse(
        Json{{"schema", "luminumbra.sound_events.v1"}, {"events", events}}.dump());
    if (cave)
        config.spatializer = std::make_unique<TestCave>();
    SoundMixer mixer(std::move(config));
    mixer.SetPreset(preset);
    const MixTimeline timeline = Timeline();
    const auto ramp = [](double t, double from, double to) {
        return static_cast<float>(std::clamp((t - from) / (to - from), 0.0, 1.0));
    };
    std::size_t next_step = 0;
    double next_bird = 1.0, next_drip = 58.0;
    std::size_t next_thunder = 0, next_hit = 0;
    const std::vector<double> thunder{37.0, 45.5, 50.0};
    const std::vector<double> hits{76.0, 77.3, 78.4, 80.0, 81.1, 82.5, 83.8, 85.0};
    Scene scene;
    scene.audio = RenderOffline(mixer, kSceneSeconds, [&](double t) {
        scene.guard_db = std::max(scene.guard_db, mixer.GuardReductionDb());
        // The cave lies far to the east; positions below are relative to the listener.
        const glm::vec3 here{t < 58.0 ? 0.0f : 200.0f, 0, 0};
        mixer.SetListener({.position = here});
        const auto request = [&](const char* name, float gain_db, glm::vec3 position = {}) {
            SoundRequest r;
            r.event = mixer.Library().Find(name).value();
            r.state.gain_db = gain_db;
            r.state.position = here + position;
            return r;
        };
        const auto bed =
            [&](std::uint64_t key, const char* name, float level, float gain_db = 0.0f) {
                if (level <= 0.0f)
                    return;
                SoundRequest r = request(name, gain_db + GainToDb(level));
                mixer.Sustain(key, r);
            };
        const float outside = 1.0f - ramp(t, 55.0, 59.0);
        const float storm = ramp(t, 40.0, 46.0) * outside;
        bed(1, "wind", outside, 3.0f * storm + storm_gain_db * storm);
        bed(2, "leaves", outside, 3.0f * storm);
        bed(3, "insects", 1.0f - ramp(t, 20.0, 30.0));
        bed(4, "rain", ramp(t, 32.0, 46.0) * outside, 1.0f * storm + storm_gain_db * storm);
        bed(5, "drops", ramp(t, 32.0, 40.0) * outside);
        bed(6, "room", ramp(t, 55.0, 60.0));
        if (t > 58.0)
            mixer.Sustain(7, request("torch", 0.0f, {static_cast<float>(t - 66.0), 0, 1.5f}));
        if (t > 86.0)
            mixer.Sustain(8, request("strain", 0.0f, {0, 0, -1}));
        if (next_step < timeline.steps.size() && t >= timeline.steps[next_step]) {
            mixer.Play(request("step", 0.0f, {0, -1.6f, 0}));
            ++next_step;
        }
        if (t < 24.0 && t >= next_bird) {
            mixer.Play(request("bird", 0.0f, {8, 5, -4}));
            next_bird += 1.7;
        }
        if (t >= next_drip) {
            mixer.Play(request("drip", 0.0f, {-3, 2, 2}));
            next_drip += 1.3;
        }
        if (next_thunder < thunder.size() && t >= thunder[next_thunder]) {
            mixer.Play(request("thunder", 0.0f));
            ++next_thunder;
        }
        if (next_hit < hits.size() && t >= hits[next_hit]) {
            mixer.Play(request("hit", 0.0f, {0, 0, -1.5f}));
            ++next_hit;
        }
    });
    return scene;
}

std::string Describe(const MixReport& r, const std::vector<float>& audio) {
    std::string text =
        "calm " + std::to_string(r.calm_lufs) + " storm+ " + std::to_string(r.storm_over_calm) +
        " run " + std::to_string(r.longest_loud_run_s) + " low " + std::to_string(r.low_share) +
        " knock " + std::to_string(r.knock_db) + " cave+ " + std::to_string(r.cave_over_calm) +
        " integrated " + std::to_string(IntegratedLoudness(audio, 2)) + " faults:";
    for (const auto& fault : r.Faults())
        text += " [" + fault + "]";
    return text;
}

bool Has(const MixReport& report, const std::string& fault) {
    const auto faults = report.Faults();
    return std::ranges::find(faults, fault) != faults.end();
}

} // namespace

TEST(DefaultMix, EveryPresetReachesItsTargetWithoutTheKnownFaults) {
    for (std::size_t p = 0; p < kSoundPresetCount; ++p) {
        const auto preset = static_cast<SoundPreset>(p);
        const SoundPresetMix& mix = PresetMix(preset);
        SCOPED_TRACE(std::string(mix.name));
        const Scene scene = Render(preset, Events());
        const MixReport report = CheckMix(scene.audio, Timeline());
        SCOPED_TRACE(Describe(report, scene.audio));
        EXPECT_TRUE(report.Faults().empty());
        EXPECT_NEAR(IntegratedLoudness(scene.audio, 2), mix.target_lufs, 1.0);
        const auto blocks = WindowLoudness(scene.audio, 2, 240'000, 12'000);
        EXPECT_LE(*std::ranges::max_element(blocks), mix.max_5s_lufs + 0.5);
        RecordProperty(std::string(mix.name), Describe(report, scene.audio));
    }
}

TEST(DefaultMix, ReadablePresetSitsWhereTheAcceptedDemoSat) {
    struct Segment {
        const char* name;
        double from, to;
        double dry, wet; // Loudness of demo round 3 without and with its reverb, LUFS.
    };
    const std::vector<Segment> segments{{"forest", 3, 16, -28.9, -28.8},
                                        {"rain builds", 34, 45, -26.5, -26.5},
                                        {"storm peak", 46, 55, -24.9, -24.9},
                                        {"cave walk", 62, 71, -30.3, -25.6},
                                        {"cave hits", 76, 82, -26.6, -22.3}};
    for (const bool cave : {false, true}) {
        const Scene scene = Render(SoundPreset::StylisedReadable, Events(), cave);
        for (const Segment& segment : segments) {
            const auto at = [](double s) {
                return static_cast<std::size_t>(s * 48'000.0) * 2;
            };
            const double level = IntegratedLoudness(
                std::span(scene.audio).subspan(at(segment.from), at(segment.to) - at(segment.from)),
                2);
            EXPECT_NEAR(level, cave ? segment.wet : segment.dry, 2.0)
                << segment.name << (cave ? " with reverb" : " dry");
        }
        EXPECT_LT(scene.guard_db, 0.5f); // Right by itself, not held down.
    }
}

TEST(DefaultMix, ChecksCatchTheFaultsTheOwnerHeard) {
    {
        const Scene scene = Render(SoundPreset::StylisedReadable, Events(), true, 14.0f);
        const MixReport report = CheckMix(scene.audio, Timeline());
        SCOPED_TRACE(Describe(report, scene.audio));
        EXPECT_TRUE(Has(report, "storm loud for too long"));
        EXPECT_GT(scene.guard_db, 1.0f);
    }
    {
        Json events = Events();
        events["wind"]["layers"][0]["synth"]["low_hz"] = 25;
        events["wind"]["layers"][0]["synth"]["high_hz"] = 90;
        const Scene scene = Render(SoundPreset::StylisedReadable, events);
        const MixReport report = CheckMix(scene.audio, Timeline());
        SCOPED_TRACE(Describe(report, scene.audio));
        EXPECT_TRUE(Has(report, "too much low end"));
    }
    {
        Json events = Events();
        events["step"]["layers"][0]["synth"] = {{"kind", "impact"},
                                                {"modes", {{{"hz", 600}, {"decay_s", 0.12}}}}};
        const Scene scene = Render(SoundPreset::StylisedReadable, events);
        const MixReport report = CheckMix(scene.audio, Timeline());
        SCOPED_TRACE(Describe(report, scene.audio));
        EXPECT_TRUE(Has(report, "footsteps knock"));
    }
}
