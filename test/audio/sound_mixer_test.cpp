#include "audio/DopplerShift.h"
#include "audio/LoudnessMeter.h"
#include "audio/MasterChain.h"
#include "audio/OfflineSoundRender.h"
#include "audio/SoundMixer.h"
#include "audio/SoundSynth.h"

#include "../support/AllocationScope.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <cmath>
#include <functional>
#include <map>
#include <numbers>
#include <set>
#include <string>
#include <thread>
#include <vector>

using namespace Luminumbra::Client::Audio;
using Json = nlohmann::json;

namespace {

// Test recordings. "tone_<hz>": 1 s sine. "bed_<hz>": 4 s sine with whole cycles.
bool Decode(const std::string& path, SoundClip& clip) {
    const auto split = path.find('_');
    if (split == std::string::npos)
        return false;
    const double hz = std::stod(path.substr(split + 1));
    const bool bed = path.starts_with("bed");
    clip.samples.resize(bed ? 192'000 : 48'000);
    for (std::size_t i = 0; i < clip.samples.size(); ++i)
        clip.samples[i] = static_cast<float>(
            0.3 * std::sin(2.0 * std::numbers::pi * hz * static_cast<double>(i) / 48'000.0));
    return true;
}

Json OneShot(const char* role, std::vector<std::string> clips) {
    return {{"role", role}, {"layers", {{{"clips", std::move(clips)}}}}};
}
Json Bed(const char* role, const char* clip) {
    return {{"role", role},
            {"spatial", false},
            {"fade_in_s", 0.5},
            {"fade_out_s", 0.5},
            {"layers", {{{"clips", {clip}}, {"loop", true}}}}};
}

std::unique_ptr<SoundMixer> Mixer(Json events, auto configure) {
    SoundMixerConfig config;
    config.library = SoundLibrary::Parse(
        Json{{"schema", "luminumbra.sound_events.v1"}, {"events", std::move(events)}}.dump());
    config.decoder = Decode;
    config.telemetry = true;
    configure(config);
    auto mixer = std::make_unique<SoundMixer>(std::move(config));
    mixer->Clips().Wait();
    return mixer;
}
std::unique_ptr<SoundMixer> Mixer(Json events) {
    return Mixer(std::move(events), [](SoundMixerConfig&) {});
}

std::uint32_t Id(const SoundMixer& mixer, std::string_view name) {
    return mixer.Library().Find(name).value_or(UINT32_MAX);
}
SoundRequest At(const SoundMixer& mixer, std::string_view name, glm::vec3 position = {}) {
    SoundRequest request;
    request.event = Id(mixer, name);
    request.state.position = position;
    return request;
}

// A spatial sound is rendered from the second update on: the spatializer sees it first.
void Show(SoundMixer& mixer, float dt) {
    mixer.Update(0.0f);
    mixer.Update(dt);
}

std::size_t RenderedCount(const SoundMixer& mixer) {
    return static_cast<std::size_t>(std::ranges::count_if(
        mixer.Rendered(), [](const auto& info) { return static_cast<bool>(info.handle); }));
}
std::map<std::string, std::size_t> RenderedByEvent(const SoundMixer& mixer) {
    std::map<std::string, std::size_t> counts;
    for (const auto& info : mixer.Rendered())
        if (info.handle)
            ++counts[mixer.Library().Events()[info.event].name];
    return counts;
}

double Rms(std::span<const float> audio) {
    double sum = 0.0;
    for (const float s : audio)
        sum += static_cast<double>(s) * s;
    return std::sqrt(sum / static_cast<double>(std::max<std::size_t>(audio.size(), 1)));
}
std::span<const float> Between(const std::vector<float>& audio, double from, double to) {
    const auto at = [](double s) {
        return static_cast<std::size_t>(s * 48'000.0) * 2;
    };
    return std::span(audio).subspan(at(from), at(to) - at(from));
}
// Largest second difference: a click stands far above a smooth tone.
float Roughness(std::span<const float> audio) {
    float worst = 0.0f;
    for (std::size_t i = 4; i < audio.size(); i += 2)
        worst = std::max(worst, std::abs(audio[i] - 2.0f * audio[i - 2] + audio[i - 4]));
    return worst;
}

} // namespace

TEST(SoundMixer, RecordingPlaysAtItsRoleLevelWhateverItsOwnLevel) {
    auto mixer =
        Mixer({{"hit", OneShot("impact", {"tone_1000"})}, {"wind", Bed("wind", "bed_500")}});
    const auto hit = RenderOffline(*mixer, 1.2, [&](double t) {
        if (t == 0.0) {
            EXPECT_TRUE(mixer->Play(At(*mixer, "hit")));
        }
    });
    const auto blocks = WindowLoudness(hit, 2, 19'200, 4'800);
    EXPECT_NEAR(
        *std::ranges::max_element(blocks), DefaultRoleMix(SoundRole::Impact).level_lufs, 0.2);

    const auto wind =
        RenderOffline(*mixer, 6.0, [&](double) { mixer->Sustain(1, At(*mixer, "wind")); });
    EXPECT_NEAR(IntegratedLoudness(Between(wind, 2.0, 6.0), 2),
                DefaultRoleMix(SoundRole::Wind).level_lufs,
                0.5); // The loop crossfade lifts a pure tone a little; noise it does not.
}

TEST(SoundMixer, SameCallsGiveTheSameSamplesForAnyCallbackSize) {
    const auto render = [](std::size_t frames) {
        Json event = OneShot("impact", {"tone_300", "tone_400", "tone_500"});
        event["layers"][0]["pitch_jitter"] = 2.0;
        auto mixer = Mixer({{"hit", event}});
        for (int i = 0; i < 3; ++i)
            mixer->Play(At(*mixer, "hit", {static_cast<float>(i), 0, 0}));
        Show(*mixer, 0.0f);
        std::vector<float> out(48'000, 0.0f);
        for (std::size_t i = 0; i < out.size(); i += frames * 2)
            mixer->MixInto(std::span(out).subspan(i, std::min(frames * 2, out.size() - i)));
        return out;
    };
    const auto reference = render(480);
    EXPECT_GT(Rms(reference), 0.001);
    EXPECT_EQ(render(480), reference);
    EXPECT_EQ(render(137), reference);
    EXPECT_EQ(render(1'024), reference);
}

TEST(SoundMixer, OverBudgetTheLowestPriorityLosesItsPlace) {
    Json quiet = OneShot("debris", {"tone_200"});
    Json loud = OneShot("impact", {"tone_900"});
    quiet["max_instances"] = loud["max_instances"] = 256;
    auto mixer = Mixer({{"debris", quiet}, {"impact", loud}},
                       [](SoundMixerConfig& config) { config.bus_caps.fill(256); });
    for (int i = 0; i < 60; ++i)
        ASSERT_TRUE(mixer->Play(At(*mixer, "debris")));
    Show(*mixer, 0.01f);
    EXPECT_EQ(RenderedByEvent(*mixer)["debris"], 60u);
    for (int i = 0; i < 40; ++i)
        ASSERT_TRUE(mixer->Play(At(*mixer, "impact")));
    Show(*mixer, 0.01f);
    auto counts = RenderedByEvent(*mixer);
    EXPECT_EQ(counts["impact"], 40u);
    EXPECT_EQ(counts["debris"], kMaxRenderedVoices - 40u);
    EXPECT_EQ(mixer->Counters().displaced, 60u - (kMaxRenderedVoices - 40u));
}

TEST(SoundMixer, EachBusKeepsToItsCap) {
    Json torch = Bed("fire", "bed_300");
    torch["max_instances"] = 256;
    Json hit = OneShot("impact", {"tone_900"});
    hit["max_instances"] = 256;
    auto mixer = Mixer({{"torch", torch}, {"hit", hit}},
                       [](SoundMixerConfig& config) { config.bus_caps = {4, 24, 32, 12, 8, 8}; });
    for (std::uint64_t i = 0; i < 60; ++i) {
        mixer->Sustain(i + 1, At(*mixer, "torch"));
        mixer->Play(At(*mixer, "hit"));
    }
    Show(*mixer, 0.01f);
    auto counts = RenderedByEvent(*mixer);
    EXPECT_EQ(counts["torch"], 24u);
    EXPECT_EQ(counts["hit"], 32u);
}

TEST(SoundMixer, NearestOfAThousandSourcesAreHeard) {
    Json torch = Bed("fire", "bed_300");
    torch["spatial"] = true;
    torch["max_instances"] = 256;
    torch["max_distance_m"] = 5'000.0;
    Json events = Json::object();
    for (int e = 0; e < 5; ++e)
        events["torch_" + std::to_string(e)] = torch;
    auto mixer = Mixer(events, [](SoundMixerConfig& config) { config.bus_caps.fill(64); });
    for (std::uint64_t i = 0; i < 1'100; ++i)
        mixer->Sustain(i + 1,
                       At(*mixer,
                          "torch_" + std::to_string(i % 5),
                          {static_cast<float>((i * 7) % 1'100) * 0.05f + 1.0f, 0, 0}));
    EXPECT_EQ(mixer->PlayingCount(), kMaxSoundSources);
    Show(*mixer, 0.6f);
    EXPECT_EQ(RenderedCount(*mixer), kMaxRenderedVoices);
    float quietest = 0.0f;
    for (const auto& info : mixer->Rendered())
        quietest = std::min(quietest, info.audibility_lufs);
    // The 64th nearest is about 4.2 m away.
    EXPECT_GT(quietest, DefaultRoleMix(SoundRole::Fire).level_lufs - 45.0f);
    const auto out = RenderOffline(*mixer, 0.1);
    EXPECT_GT(Rms(out), 0.0);
}

TEST(SoundMixer, RecordingsDoNotRepeatWhileOthersAreFresh) {
    auto mixer = Mixer(
        {{"step",
          OneShot("footstep", {"tone_1", "tone_2", "tone_3", "tone_4", "tone_5", "tone_6"})}});
    std::vector<std::uint32_t> order;
    std::map<std::uint32_t, int> uses;
    for (int i = 0; i < 600; ++i) {
        const SoundHandle handle = mixer->Play(At(*mixer, "step"));
        Show(*mixer, 0.01f);
        for (const auto& info : mixer->Rendered()) {
            if (info.handle == handle) {
                order.push_back(info.clip);
                ++uses[info.clip];
            }
        }
        mixer->Stop(handle, 0.001f);
        mixer->Update(0.01f);
        mixer->Update(0.01f);
    }
    ASSERT_EQ(order.size(), 600u);
    for (std::size_t i = 0; i < order.size(); ++i)
        for (std::size_t back = 1; back <= 3 && back <= i; ++back)
            ASSERT_NE(order[i], order[i - back]) << i;
    for (const auto& [clip, count] : uses)
        EXPECT_NEAR(count, 100, 35) << clip;
}

TEST(SoundMixer, OneWorldEventSoundsOnceAndARejectedOneFades) {
    auto mixer = Mixer({{"hit", OneShot("impact", {"tone_1000"})}});
    SoundRequest predicted = At(*mixer, "hit");
    predicted.event_id = 77;
    const SoundHandle handle = mixer->Play(predicted);
    EXPECT_TRUE(handle);
    EXPECT_FALSE(mixer->Play(predicted)); // The server confirms it.
    EXPECT_EQ(mixer->Counters().duplicate, 1u);
    EXPECT_EQ(mixer->PlayingCount(), 1u);

    const auto audio = RenderOffline(*mixer, 0.6, [&](double t) {
        if (std::abs(t - 0.2) < 1e-9)
            mixer->Reject(77);
    });
    EXPECT_GT(Rms(Between(audio, 0.05, 0.2)), 0.01);
    EXPECT_LT(Rms(Between(audio, 0.4, 0.6)), 1e-5);
    EXPECT_FALSE(mixer->IsPlaying(handle));
    EXPECT_FALSE(mixer->Play(predicted));

    // Rejected before it was ever heard: the late request stays silent too.
    mixer->Reject(78);
    predicted.event_id = 78;
    EXPECT_FALSE(mixer->Play(predicted));
    mixer->ForgetEventIds();
    EXPECT_TRUE(mixer->Play(predicted));
}

TEST(SoundMixer, SustainedSoundFollowsTheWorldWithoutClicks) {
    Json wind = Bed("wind", "bed_200");
    wind["start_above"] = 0.2;
    wind["stop_below"] = 0.1;
    auto mixer = Mixer({{"wind", wind}});
    SoundHandle first;
    std::set<std::uint64_t> handles;
    const auto audio = RenderOffline(*mixer, 8.0, [&](double t) {
        SoundRequest request = At(*mixer, "wind");
        // Calm, wind, a lull that ends while the sound is still fading, wind, nothing.
        request.state.parameters[0] = t < 1.0 ? 0.15f : t < 3.0 ? 1.0f : t < 3.3 ? 0.0f : 1.0f;
        if (t < 6.0) {
            const SoundHandle handle = mixer->Sustain(9, request);
            if (handle)
                handles.insert(handle.value);
        }
    });
    EXPECT_EQ(handles.size(), 1u); // One voice, never a second on top.
    EXPECT_LT(Rms(Between(audio, 0.0, 1.0)), 1e-6);
    EXPECT_GT(Rms(Between(audio, 2.0, 3.0)), 0.005);
    EXPECT_GT(Rms(Between(audio, 5.0, 6.0)), 0.005);
    EXPECT_LT(Rms(Between(audio, 7.2, 8.0)), 1e-5);
    EXPECT_EQ(mixer->PlayingCount(), 0u);
    EXPECT_LT(Roughness(audio), 1.5f * Roughness(Between(audio, 2.0, 3.0)));
}

TEST(SoundMixer, AnotherEventUnderTheSameKeyCrossfades) {
    auto mixer = Mixer({{"rain", Bed("rain", "bed_200")}, {"storm", Bed("rain", "bed_250")}});
    const auto audio = RenderOffline(
        *mixer, 6.0, [&](double t) { mixer->Sustain(4, At(*mixer, t < 3.0 ? "rain" : "storm")); });
    EXPECT_EQ(mixer->PlayingCount(), 1u);
    const double steady = Rms(Between(audio, 2.0, 3.0));
    for (double t = 2.8; t < 3.8; t += 0.05)
        EXPECT_GT(Rms(Between(audio, t, t + 0.05)), 0.25 * steady) << t;
    EXPECT_LT(Roughness(audio), 2.0f * Roughness(Between(audio, 2.0, 3.0)));
}

TEST(SoundMixer, TeleportEndsTheOldPlaceButNotMusic) {
    Json torch = Bed("fire", "bed_300");
    torch["spatial"] = true;
    auto mixer = Mixer({{"torch", torch}, {"song", Bed("music", "bed_400")}});
    const SoundHandle old_torch = mixer->Sustain(1, At(*mixer, "torch"));
    const SoundHandle song = mixer->Sustain(2, At(*mixer, "song"));
    (void)RenderOffline(*mixer, 1.0, [&](double) {
        mixer->Sustain(1, At(*mixer, "torch"));
        mixer->Sustain(2, At(*mixer, "song"));
    });
    mixer->ResetWorld();
    EXPECT_FALSE(mixer->IsPlaying(old_torch));
    EXPECT_TRUE(mixer->IsPlaying(song));
    const SoundHandle new_torch = mixer->Sustain(1, At(*mixer, "torch", {500, 0, 0}));
    EXPECT_NE(new_torch, old_torch);
    mixer->Update(0.2f);
    mixer->Update(0.2f);
    EXPECT_EQ(mixer->PlayingCount(), 2u);
}

TEST(SoundMixer, LongLoopHasNoSeam) {
    Json hum = Bed("room_air", "bed_200.25"); // Does not fit whole cycles.
    hum["layers"][0]["loop_crossfade_s"] = 0.5;
    auto mixer = Mixer({{"hum", hum}});
    const auto audio =
        RenderOffline(*mixer, 12.0, [&](double) { mixer->Sustain(1, At(*mixer, "hum")); });
    const auto steady = Between(audio, 1.0, 12.0);
    EXPECT_LT(Roughness(steady), 1.6f * 0.3f); // Sanity bound on the raw clip.
    float loudest = 0.0f;
    for (const float s : steady)
        loudest = std::max(loudest, std::abs(s));
    const double w = 2.0 * std::numbers::pi * 200.25 / 48'000.0;
    EXPECT_LT(Roughness(steady), 1.5 * loudest * w * w);
}

TEST(SoundMixer, UnheardSoundKeepsItsPlaceInTime) {
    auto mixer = Mixer({{"hit", OneShot("impact", {"tone_1000"})}});
    const auto audio = RenderOffline(*mixer, 1.5, [&](double t) {
        if (t == 0.0)
            mixer->Play(At(*mixer, "hit"));
        mixer->SetBusGain(MixBus::Sfx, t > 0.2 && t < 0.6 ? 0.0f : 1.0f);
    });
    EXPECT_LT(Rms(Between(audio, 0.3, 0.55)), 1e-6);
    EXPECT_GT(Rms(Between(audio, 0.7, 0.9)), 0.01);
    EXPECT_LT(Rms(Between(audio, 1.05, 1.5)), 1e-5); // Ends when it would have ended.
}

TEST(SoundMixer, WetnessAndWearShapeTheSound) {
    Json step = Json::parse(R"({"role": "footstep", "layers": [
        {"clips": ["tone_4000"], "wear": {"lowpass_hz": [[0, 20000], [1, 500]]}},
        {"clips": ["tone_700"], "wetness": {"gain_db": [[0.1, -90], [1, 0]]}}]})");
    auto mixer = Mixer({{"step", step}});
    const auto play = [&](float wetness, float wear) {
        SoundRequest request = At(*mixer, "step");
        request.state.parameters = {1.0f, wetness, wear};
        mixer->Play(request);
        Show(*mixer, 0.0f);
        const std::size_t layers = RenderedCount(*mixer);
        const double level = Rms(RenderOffline(*mixer, 0.5));
        mixer->ResetWorld(0.01f);
        (void)RenderOffline(*mixer, 0.1);
        return std::pair{layers, level};
    };
    const auto dry = play(0.0f, 0.0f);
    const auto wet = play(1.0f, 0.0f);
    const auto worn = play(0.0f, 1.0f);
    EXPECT_EQ(dry.first, 1u);
    EXPECT_EQ(wet.first, 2u);
    EXPECT_GT(wet.second, dry.second * 1.2);
    EXPECT_LT(worn.second, dry.second * 0.3);
}

TEST(SoundMixer, DuckStepsTheBedsBackSlowlyAndReturns) {
    Json thunder = Bed("thunder", "bed_60");
    thunder["duck_beds_db"] = -3.0;
    auto mixer = Mixer({{"thunder", thunder}, {"wind", Bed("wind", "bed_500")}});
    float before = 0.0f, fastest = 0.0f, lowest = 0.0f;
    (void)RenderOffline(*mixer, 10.0, [&](double t) {
        fastest = std::max(fastest, std::abs(mixer->DuckDb() - before) / 0.01f);
        before = mixer->DuckDb();
        lowest = std::min(lowest, before);
        mixer->Sustain(1, At(*mixer, "wind"));
        if (t > 1.0 && t < 5.0)
            mixer->Sustain(2, At(*mixer, "thunder"));
    });
    EXPECT_NEAR(lowest, -3.0f, 0.01f);
    EXPECT_NEAR(mixer->DuckDb(), 0.0f, 0.01f);
    EXPECT_LE(fastest, 1.51f);
}

TEST(SoundMixer, ClippingMixStaysUnderTheCeiling) {
    Json hit = OneShot("impact", {"tone_80", "tone_120", "tone_3000"});
    hit["max_instances"] = 64;
    hit["level_lufs"] = -14;
    hit["layers"][0]["gain_db"] = 6.0;
    for (std::size_t p = 0; p < kSoundPresetCount; ++p) {
        auto mixer = Mixer({{"hit", hit}});
        const auto preset = static_cast<SoundPreset>(p);
        mixer->SetPreset(preset);
        float lowest = 1.0f;
        const auto audio = RenderOffline(*mixer, 3.0, [&](double) {
            mixer->Play(At(*mixer, "hit"));
            lowest = std::min(lowest, mixer->LimiterGain());
        });
        TruePeakFilter left, right;
        float peak = 0.0f;
        for (std::size_t i = 0; i < audio.size(); i += 2)
            peak = std::max({peak, left.Process(audio[i]), right.Process(audio[i + 1])});
        EXPECT_LE(GainToDb(peak), PresetMix(preset).true_peak_db + 0.1f) << PresetMix(preset).name;
        EXPECT_LT(lowest, 0.7f) << "the fixture must need limiting";
    }
}

TEST(SoundMixer, MasterZeroIsSilentAndOtherAudioPassesThrough) {
    auto mixer = Mixer({{"wind", Bed("wind", "bed_500")}});
    mixer->SetMasterGain(0.0f);
    const auto audio =
        RenderOffline(*mixer, 2.0, [&](double) { mixer->Sustain(1, At(*mixer, "wind")); });
    EXPECT_LT(Rms(Between(audio, 0.5, 2.0)), 1e-9);

    std::vector<float> other(9'600, 0.25f);
    mixer->MixInto(other);
    EXPECT_NEAR(other.back(), 0.25f, 1e-6f);
}

TEST(SoundMixer, BadInputIsRefusedAndABrokenEffectCannotSilenceTheMix) {
    struct Broken final : IBusEffect {
        int blocks = 0;
        void Process(StereoMix mix) noexcept override {
            if (++blocks == 3)
                mix.left[7] = std::nanf("");
        }
    };
    auto mixer =
        Mixer({{"hit", OneShot("impact", {"tone_1000"})}, {"gone", OneShot("impact", {"missing"})}},
              [](SoundMixerConfig& config) {
                  config.bus_effects[static_cast<std::size_t>(MixBus::Sfx)] =
                      std::make_unique<Broken>();
              });
    EXPECT_FALSE(mixer->Play(At(*mixer, "hit", {std::nanf(""), 0, 0})));
    EXPECT_FALSE(mixer->Play({.event = 99}));
    EXPECT_FALSE(mixer->Play(At(*mixer, "gone")));
    EXPECT_EQ(mixer->Counters().not_loaded, 1u);
    EXPECT_FALSE(mixer->Sustain(1, At(*mixer, "hit"))); // A one-shot cannot be held.
    mixer->Play(At(*mixer, "hit"));
    const auto audio = RenderOffline(*mixer, 0.8);
    for (const float s : audio)
        ASSERT_TRUE(std::isfinite(s));
    EXPECT_GT(Rms(Between(audio, 0.3, 0.8)), 0.01);
}

TEST(SoundMixer, AudioThreadNeverAllocatesWhileTheGameKeepsChangingEverything) {
    Json synth = Json::parse(R"({"role": "rain_drops", "layers": [
        {"synth": {"kind": "drops", "low_hz": 800, "high_hz": 5000, "rate_hz": 60}},
        {"synth": {"kind": "noise", "low_hz": 300, "high_hz": 6000, "gust_depth": 0.5}}]})");
    Json knock = Json::parse(R"({"role": "impact", "layers": [
        {"synth": {"kind": "impact", "noise": 0.5, "modes": [{"hz": 240, "decay_s": 0.2}]}}]})");
    Json hit = OneShot("impact", {"tone_500", "tone_900"});
    hit["max_instances"] = knock["max_instances"] = 200;
    auto mixer =
        Mixer({{"rain", synth}, {"knock", knock}, {"hit", hit}, {"wind", Bed("wind", "bed_90")}});
    std::atomic<bool> stop{false};
    std::atomic<std::size_t> allocations{1};
    std::atomic<bool> finite{true};
    std::thread audio([&] {
        std::vector<float> out(960);
        const Luminumbra::TestSupport::AllocationScope scope;
        while (!stop.load()) {
            std::ranges::fill(out, 0.0f);
            mixer->MixInto(out);
            for (const float s : out)
                if (!std::isfinite(s))
                    finite = false;
        }
        allocations = scope.calls();
    });
    SoundRandom random(5);
    for (int i = 0; i < 3'000; ++i) {
        mixer->Play(At(*mixer, i % 2 ? "hit" : "knock", {random.Between(-20, 20), 0, 3}));
        if (i % 500 < 300)
            mixer->Sustain(1, At(*mixer, "rain", {2, 0, 0}));
        mixer->Sustain(2, At(*mixer, "wind"));
        if (i % 700 == 0)
            mixer->ResetWorld();
        mixer->SetPreset(static_cast<SoundPreset>(i / 100 % kSoundPresetCount));
        mixer->Update(0.016f);
    }
    stop = true;
    audio.join();
    EXPECT_EQ(allocations.load(), 0u);
    EXPECT_TRUE(finite.load());
}

namespace {
// Records what the mixer hands over, and renders every voice hard left.
struct SeenVoices {
    std::set<std::uint64_t> listed;
    std::set<std::uint64_t> rendered;
    bool rendered_unlisted = false;
    float send = -1.0f;
};
class RecordingSpatializer final : public ISpatializer {
public:
    explicit RecordingSpatializer(SeenVoices& seen)
        : m_seen(seen) {}
    bool Prepare() override {
        return true;
    }
    void UpdateScene(const ListenerPose&, std::span<const SpatialSceneSource> sources) override {
        // A real one works on another thread: results arrive after this update.
        m_seen.listed.insert(m_next.begin(), m_next.end());
        m_next.clear();
        for (const auto& source : sources)
            m_next.insert(source.sound);
    }
    void BeginBlock(const SpatialBlock&) noexcept override {}
    void StartVoice(std::size_t) noexcept override {}
    void
    RenderVoice(const SpatialVoice& voice, MonoBlock samples, StereoMix mix) noexcept override {
        m_seen.rendered.insert(voice.sound);
        m_seen.rendered_unlisted |= !m_seen.listed.contains(voice.sound);
        m_seen.send = voice.reverb_send;
        for (std::size_t i = 0; i < kMixBlockFrames; ++i)
            mix.left[i] += samples[i];
    }

private:
    SeenVoices& m_seen;
    std::set<std::uint64_t> m_next;
};

std::unique_ptr<SoundMixer> Recorded(Json events, SeenVoices& seen) {
    return Mixer(std::move(events), [&](SoundMixerConfig& config) {
        config.spatializer = std::make_unique<RecordingSpatializer>(seen);
    });
}
double SideRms(const std::vector<float>& audio, std::size_t side) {
    double sum = 0.0;
    for (std::size_t i = side; i < audio.size(); i += 2)
        sum += static_cast<double>(audio[i]) * audio[i];
    return std::sqrt(sum / static_cast<double>(audio.size() / 2));
}
} // namespace

TEST(SoundMixer, InterfaceAndMusicBypassTheSpatializerAndStayCentred) {
    for (const char* role : {"interface", "music"}) {
        SeenVoices seen;
        auto mixer = Recorded(
            {{"sound", OneShot(role, {"tone_440"})}, {"world", OneShot("impact", {"tone_440"})}},
            seen);
        // Far to the right of a listener who faces away: neither may matter.
        mixer->SetListener({{0, 0, 0}, {0, 0, 1}, {0, 1, 0}});
        ASSERT_TRUE(mixer->Play(At(*mixer, "sound", {40, 0, 0}))) << role;
        const auto out = RenderOffline(*mixer, 0.5);
        EXPECT_GT(SideRms(out, 0), 1e-4) << role;
        for (std::size_t i = 0; i < out.size(); i += 2)
            ASSERT_EQ(out[i], out[i + 1]) << role;
        EXPECT_TRUE(seen.listed.empty()) << role;
        EXPECT_TRUE(seen.rendered.empty()) << role;

        // The same rig does see a world sound, so the checks above can fail.
        ASSERT_TRUE(mixer->Play(At(*mixer, "world", {1, 0, 0})));
        const auto world = RenderOffline(*mixer, 0.3);
        EXPECT_EQ(seen.rendered.size(), 1u);
        EXPECT_GT(SideRms(world, 0), SideRms(world, 1) * 1.1);
    }
}

TEST(SoundMixer, SpatializerSeesASoundOneUpdateBeforeItIsRendered) {
    SeenVoices seen;
    Json late = OneShot("impact", {"tone_700"});
    late["layers"][0]["delay_s"] = {0.05, 0.06};
    auto mixer = Recorded({{"hit", OneShot("impact", {"tone_900"})}, {"late", late}}, seen);
    const auto out = RenderOffline(*mixer, 1.5, [&](double t) {
        if (t == 0.0) {
            mixer->Play(At(*mixer, "hit", {2, 0, 0}));
            mixer->Play(At(*mixer, "late", {3, 0, 0}));
        }
    });
    EXPECT_EQ(seen.rendered.size(), 2u);
    EXPECT_FALSE(seen.rendered_unlisted);
    EXPECT_GT(Rms(Between(out, 0.1, 0.9)), 1e-4);

    // Out of earshot for a while: the old path is stale, so it is listed again first.
    SeenVoices again;
    Json fire = Bed("fire", "bed_300");
    fire["spatial"] = true;
    fire["max_distance_m"] = 20.0;
    auto torch = Recorded({{"torch", fire}}, again);
    std::set<std::uint64_t> before;
    (void)RenderOffline(*torch, 3.0, [&](double t) {
        const float x = t < 1.0 || t >= 2.0 ? 2.0f : 100.0f;
        torch->Sustain(1, At(*torch, "torch", {x, 0, 0}));
        if (t >= 1.5 && t < 1.9)
            again.listed.clear();
    });
    EXPECT_FALSE(again.rendered_unlisted);
    EXPECT_FALSE(again.rendered.empty());
}

TEST(SoundMixer, HeldStartLosesNoneOfTheRecording) {
    // The wait for the spatializer delays a hit; it must not cut its attack.
    auto mixer = Mixer({{"hit", OneShot("impact", {"tone_1000"})}});
    ASSERT_TRUE(mixer->Play(At(*mixer, "hit")));
    mixer->Update(0.016f);
    mixer->Update(0.016f);
    std::vector<float> out(48'000 * 3, 0.0f);
    for (std::size_t i = 0; i < out.size(); i += 960) {
        mixer->MixInto(std::span(out).subspan(i, 960));
        mixer->Update(0.01f);
    }
    std::size_t first = 0, last = 0;
    for (std::size_t i = 0; i < out.size(); i += 2)
        if (std::abs(out[i]) > 1e-5f) {
            first = first ? first : i / 2;
            last = i / 2;
        }
    EXPECT_NEAR(static_cast<double>(last - first), 48'000.0, 100.0);
}

TEST(SoundMixer, ReverbSendMakesUpForDistanceUpToFourTimes) {
    const auto send = [](float distance, double event_send) {
        SeenVoices seen;
        Json hit = OneShot("impact", {"tone_900"});
        hit["min_distance_m"] = 1.0;
        hit["max_distance_m"] = 1'000.0;
        hit["reverb_send"] = event_send;
        auto mixer = Recorded({{"hit", hit}}, seen);
        mixer->Play(At(*mixer, "hit", {distance, 0, 0}));
        (void)RenderOffline(*mixer, 0.1);
        return seen.send;
    };
    EXPECT_NEAR(send(0.5f, 1.0), 1.0f, 1e-4f);
    EXPECT_NEAR(send(3.0f, 1.0), 3.0f, 1e-3f);
    EXPECT_NEAR(send(30.0f, 1.0), 4.0f, 1e-4f);
    EXPECT_NEAR(send(3.0f, 0.5), 1.5f, 1e-3f);
}

namespace {
Json Flat(Json event) {
    event["spatial"] = false;
    return event;
}
std::size_t FirstSound(std::span<const float> audio) {
    for (std::size_t i = 0; i < audio.size(); ++i)
        if (std::abs(audio[i]) > 1e-4f)
            return i / 2;
    return audio.size() / 2;
}
} // namespace

// Fault: a request made on a game update starts on that update's block edge, so a sound due
// part-way through a block is up to a block early or late.
TEST(SoundMixer, DelayedStartIsExactToTheSample) {
    const auto firstFrame = [](float delay_s) {
        auto mixer = Mixer({{"hit", Flat(OneShot("impact", {"tone_1000"}))}});
        SoundRequest request = At(*mixer, "hit");
        request.delay_s = delay_s;
        EXPECT_TRUE(mixer->Play(request));
        return FirstSound(RenderOffline(*mixer, 0.8));
    };
    EXPECT_EQ(firstFrame(0.1234f) - firstFrame(0.0f), 5'923u); // floor(0.1234 * 48000)
    // Past the limit it is held to it, and a bad value does not start the sound at once.
    EXPECT_EQ(firstFrame(5.0f) - firstFrame(0.0f), 24'000u);
    EXPECT_EQ(firstFrame(std::nanf("")), firstFrame(0.0f));
}

// Fault: the reflections of a clap are held to the event's instance limit and its minimum
// interval, which drop them.
TEST(SoundMixer, EchoesAreNotHeldToTheEventsOwnLimits) {
    const auto play = [](bool echo) {
        Json event = Flat(OneShot("impact", {"tone_1000"}));
        event["max_instances"] = 1;
        event["min_interval_s"] = 1.0;
        auto mixer = Mixer({{"clap", event}});
        SoundRequest request = At(*mixer, "clap");
        EXPECT_TRUE(mixer->Play(request));
        for (std::uint64_t i = 1; i <= 3; ++i) {
            request.event_id = i;
            request.echo = echo;
            request.delay_s = 0.1f * static_cast<float>(i);
            (void)mixer->Play(request);
        }
        return mixer->Counters();
    };
    EXPECT_EQ(play(true).started, 4u);
    EXPECT_EQ(play(true).too_soon, 0u);
    EXPECT_EQ(play(true).refused, 0u);
    // The same requests that are not echoes are the limits' to refuse.
    EXPECT_EQ(play(false).started, 1u);
    EXPECT_EQ(play(false).too_soon, 3u);
}

// Fault: reflections of an earlier clap count against the event's instance limit, so the next
// (quieter) clap finds the limit full of echoes and is refused.
TEST(SoundMixer, EchoesDoNotUseUpTheEventsInstanceLimit) {
    Json event = Flat(OneShot("impact", {"tone_1000"}));
    event["max_instances"] = 2;
    auto mixer = Mixer({{"clap", event}});
    SoundRequest echo = At(*mixer, "clap");
    echo.echo = true;
    for (std::uint64_t i = 1; i <= 3; ++i) {
        echo.event_id = i;
        echo.delay_s = 0.5f * static_cast<float>(i);
        EXPECT_TRUE(mixer->Play(echo));
    }
    SoundRequest clap = At(*mixer, "clap");
    clap.state.gain_db = -20.0f; // Quieter than the echoes still waiting.
    EXPECT_TRUE(mixer->Play(clap));
    EXPECT_EQ(mixer->Counters().refused, 0u);
    EXPECT_EQ(mixer->Counters().started, 4u);
}

// Fault: the muffling the world puts on a sound (walls and air between) is not applied.
TEST(SoundMixer, WorldLowpassMufflesTheSound) {
    const auto level = [](float lowpass_hz) {
        Json event = Flat(OneShot("impact", {"tone_6000"}));
        event["level_lufs"] = -14;
        auto mixer = Mixer({{"hit", event}});
        SoundRequest request = At(*mixer, "hit");
        request.state.lowpass_hz = lowpass_hz;
        EXPECT_TRUE(mixer->Play(request));
        return Rms(Between(RenderOffline(*mixer, 0.6), 0.1, 0.5));
    };
    const double open = level(kOpenLowpassHz);
    EXPECT_GT(open, 0.05);
    EXPECT_LT(level(400.0f), 0.2 * open);
}

// Catches a second preset table drifting from the one list: every listed name must find its
// preset in the live mixer, and the mixer's own table must carry the same name and bus trims.
TEST(SoundPresets, TheLiveMixerUsesTheOneListOfPresets) {
    namespace presets = luminumbra::core::mix_presets;
    ASSERT_EQ(kSoundPresetCount, presets::kList.size());
    for (const auto& entry : presets::kList) {
        const auto found = FindSoundPreset(entry.name);
        ASSERT_TRUE(found.has_value()) << entry.name;
        EXPECT_EQ(*found, entry.id);
        const SoundPresetMix& mix = PresetMix(*found);
        EXPECT_EQ(mix.name, entry.name);
        EXPECT_EQ(mix.bus_trim_db, entry.bus_trim_db) << entry.name;
    }
    EXPECT_FALSE(FindSoundPreset("natural").has_value()); // Old names are moved when settings load.
    EXPECT_FALSE(FindSoundPreset("night").has_value());
}

// Fault: a preset's loudness target is set from its output gain alone, so the gain its own bus
// trims add is left in (the cinematic target was -4 dB with +0.32 dB of trims on top). On the six
// equal reference stems of the mix policy, the target step from the default preset must equal the
// output gain plus what the trims add.
TEST(SoundPresets, TheTargetStepIncludesWhatTheBusTrimsAdd) {
    const auto trim_offset_db = [](const SoundPresetMix& mix) {
        double power = 0.0;
        for (const float trim : mix.bus_trim_db)
            power += std::pow(10.0, trim / 10.0);
        return 10.0 * std::log10(power / static_cast<double>(mix.bus_trim_db.size()));
    };
    const SoundPresetMix& base = PresetMix(SoundPreset::StylisedReadable);
    for (std::size_t p = 0; p < kSoundPresetCount; ++p) {
        const SoundPresetMix& mix = PresetMix(static_cast<SoundPreset>(p));
        const double step = mix.output_gain_db + trim_offset_db(mix) - trim_offset_db(base);
        EXPECT_NEAR(step, mix.target_lufs - base.target_lufs, 0.01) << mix.name;
        EXPECT_NEAR(step, mix.max_5s_lufs - base.max_5s_lufs, 0.01) << mix.name;
    }
}

namespace {

// A steady 4 kHz bed that spreads in the room, so its pitch can be read from the zero crossings.
Json SteadyTone() {
    return {{"role", "wind"},
            {"min_distance_m", 10.0},
            {"max_distance_m", 200.0},
            {"layers", {{{"clips", {"bed_4000"}}, {"loop", true}}}}};
}
// Rising zero crossings of the mixed channels: cycles per second when divided by the seconds.
double Crossings(std::span<const float> stereo) {
    double count = 0.0;
    // Left plus right, so a hard pan cannot empty the signal.
    const auto mono = [&](std::size_t frame) {
        return stereo[frame * 2] + stereo[frame * 2 + 1];
    };
    for (std::size_t i = 1; i < stereo.size() / 2; ++i)
        if (mono(i - 1) < 0.0f && mono(i) >= 0.0f)
            count += 1.0;
    return count;
}
// Plays the bed with the source at `source(t)` and the listener at `listener(t)`.
std::vector<float> RenderMoving(bool doppler,
                                double seconds,
                                const std::function<glm::vec3(double)>& source,
                                const std::function<glm::vec3(double)>& listener,
                                bool zero_length_update = false) {
    auto mixer = Mixer({{"tone", SteadyTone()}});
    mixer->SetDoppler(doppler);
    return RenderOffline(*mixer, seconds, [&](double t) {
        ListenerPose pose;
        pose.position = listener(t);
        mixer->SetListener(pose);
        mixer->Sustain(1, At(*mixer, "tone", source(t)));
        if (zero_length_update) // A paused or first frame: no time passes.
            mixer->Update(0.0f);
    });
}

} // namespace

// Fault: the pitch does not follow a source that closes on the listener, follows it the wrong
// way, or changes while the setting is off.
TEST(SoundMixerDoppler, ASourceClosingOnTheListenerRisesInPitchOnlyWhenOn) {
    const auto source = [](double t) {
        return glm::vec3(40.0 - 30.0 * t, 0.0, 0.0); // 30 m/s toward the listener at the origin
    };
    const auto still = [](double) {
        return glm::vec3(0.0);
    };
    const double expected = 4000.0 * 343.0 / (343.0 - 30.0);
    const auto hz = [&](bool on) {
        return Crossings(Between(RenderMoving(on, 1.0, source, still), 0.4, 0.9)) / 0.5;
    };
    EXPECT_NEAR(hz(true), expected, 0.012 * expected);
    EXPECT_NEAR(hz(false), 4000.0, 0.012 * 4000.0);
    // Leaving lowers it.
    const auto leaving = [](double t) {
        return glm::vec3(10.0 + 30.0 * t, 0.0, 0.0);
    };
    const double lowered =
        Crossings(Between(RenderMoving(true, 1.0, leaving, still), 0.4, 0.9)) / 0.5;
    EXPECT_NEAR(lowered, 4000.0 * 343.0 / (343.0 + 30.0), 0.012 * 4000.0);
}

// Fault: an update that lets no time pass (a paused frame) resets the pitch to 1 and moves the
// remembered positions on, so every following update measures no motion and the sound loses its
// Doppler shift for as long as such updates keep coming.
TEST(SoundMixerDoppler, AnUpdateOfNoDurationDoesNotEraseTheMotion) {
    const auto source = [](double t) {
        return glm::vec3(40.0 - 30.0 * t, 0.0, 0.0);
    };
    const auto still = [](double) {
        return glm::vec3(0.0);
    };
    const double expected = 4000.0 * 343.0 / (343.0 - 30.0);
    const double hz =
        Crossings(Between(RenderMoving(true, 1.0, source, still, true), 0.4, 0.9)) / 0.5;
    EXPECT_NEAR(hz, expected, 0.012 * expected);
}

// Fault: a listener walking toward a fixed source is not heard as moving.
TEST(SoundMixerDoppler, AListenerWalkingTowardASourceHearsItHigher) {
    const auto source = [](double) {
        return glm::vec3(40.0, 0.0, 0.0);
    };
    const auto walking = [](double t) {
        return glm::vec3(30.0 * t, 0.0, 0.0);
    };
    const double hz = Crossings(Between(RenderMoving(true, 1.0, source, walking), 0.4, 0.9)) / 0.5;
    EXPECT_NEAR(hz, 4000.0 * (343.0 + 30.0) / 343.0, 0.012 * 4000.0);
}

// Fault: a teleport or a new world is a speed of thousands of metres a second, which bends the
// sound for several updates. The cycles of the 0.1 s after the jump must be the plain ones.
TEST(SoundMixerDoppler, ATeleportOfTheListenerAddsNoPitchChange) {
    const auto source = [](double) {
        return glm::vec3(60.0, 0.0, 0.0);
    };
    const auto jumping = [](double t) {
        return t < 0.5 ? glm::vec3(0.0) : glm::vec3(45.0, 0.0, 0.0);
    };
    const auto cycles = Crossings(Between(RenderMoving(true, 1.0, source, jumping), 0.5, 0.6));
    EXPECT_NEAR(cycles, 400.0, 2.0);
}

// The ratio itself: bounded, silent for a jump, and the right sign.
TEST(SoundMixerDoppler, TheRatioIsBoundedAndIgnoresJumps) {
    const glm::vec3 zero(0.0f);
    const glm::vec3 far(100.0f, 0.0f, 0.0f);
    // 30 m/s closing: 343 / 313.
    EXPECT_NEAR(
        DopplerRatio(zero, zero, far, far - glm::vec3(0.3f, 0, 0), 0.01f), 343.0f / 313.0f, 1e-4f);
    EXPECT_LT(DopplerRatio(zero, zero, far, far + glm::vec3(0.3f, 0, 0), 0.01f), 1.0f);
    // Across the line: no change.
    EXPECT_NEAR(DopplerRatio(zero, zero, far, far + glm::vec3(0, 0.3f, 0), 0.01f), 1.0f, 1e-3f);
    // Jumps and bad numbers: exactly 1.
    EXPECT_EQ(DopplerRatio(zero, glm::vec3(50.0f, 0, 0), far, far, 0.01f), 1.0f);
    EXPECT_EQ(DopplerRatio(zero, zero, far, far - glm::vec3(5.0f, 0, 0), 0.01f), 1.0f);
    EXPECT_EQ(DopplerRatio(zero, zero, far, far - glm::vec3(0.3f, 0, 0), 0.0f), 1.0f);
    EXPECT_EQ(DopplerRatio(zero, zero, far, glm::vec3(std::nanf(""), 0, 0), 0.01f), 1.0f);
    // At the limit of what counts as motion it still stays inside the bounds.
    const float fast = kMaxDopplerSpeed * 0.01f;
    const float top = DopplerRatio(zero, zero, far, far - glm::vec3(fast, 0, 0), 0.01f);
    EXPECT_LE(top, kMaxDopplerRatio);
    EXPECT_GE(top, 1.0f);
}
