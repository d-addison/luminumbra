#include "app/FrameAudioState.h"
#include "app/WorldContentKit.h"
#include "audio/OfflineSoundRender.h"

#include <entt/entt.hpp>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <array>
#include <cmath>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace {
using Luminumbra::Client::BusId;
using Luminumbra::Client::App::FrameAudioState;

class RecordingAudio final : public Luminumbra::Client::IAudioManager {
public:
    std::vector<Luminumbra::Client::PropVoice> props;
    void PlayPropVoices(std::span<const Luminumbra::Client::PropVoice> batch) override {
        props.insert(props.end(), batch.begin(), batch.end());
    }
    void ClearPropVoices() override {
        props.clear();
    }
    std::vector<std::string> stopped;
    // The sound engine and the thunder plan a backend with one would give.
    Luminumbra::Client::Audio::SoundMixer* mixer = nullptr;
    std::optional<Luminumbra::Client::Audio::ThunderCue> plan;
    Luminumbra::Client::Audio::SoundMixer* Sounds() override {
        return mixer;
    }
    std::optional<Luminumbra::Client::Audio::ThunderCue>
    PlanThunder(const Luminumbra::Systems::StrikeEvent&, float, const glm::vec3&) const override {
        return plan;
    }
    bool Init() override {
        return true;
    }
    void Update() override {}
    void Shutdown() override {}
    bool IsPlaybackEnabled() const override {
        return true;
    }
    bool LoadBank(const std::string&) override {
        return true;
    }
    void UnloadBank(const std::string&) override {}
    void SetListenerTransform(const glm::vec3&, const glm::vec3&, const glm::vec3&) override {}
    bool PlayEvent(const AudioEventID&, AudioEventHandle&) override {
        return true;
    }
    bool PlayOneShot(const AudioEventID&, const glm::vec3&, BusId) override {
        return true;
    }
    bool PlayOneShot2D(const AudioEventID&, BusId, float) override {
        return true;
    }
    void PlayMusic(const AudioEventID&) override {}
    void StopMusic() override {}
    void PlayAmbientLoop(const AudioEventID&, const glm::vec3&, float) override {}
    void StopAmbientLoop(const AudioEventID& event) override {
        stopped.push_back(event);
    }
    void SetAmbientVolume(const AudioEventID&, float) override {}
    void SetMasterVolume(float) override {}
    void SetMusicVolume(float) override {}
    void SetSfxVolume(float) override {}
    void SetBusVolume(BusId, float) override {}
    std::vector<AudioEventHandle> retired;
    std::vector<float> biomeGains;
    AudioEventHandle UpdateBiomeLoop(const AudioEventID& id,
                                     AudioEventHandle handle,
                                     const glm::vec3&,
                                     float gain) override {
        biomeGains.push_back(gain);
        const AudioEventHandle expected = id == "ambient_wind" ? 7 : 8;
        EXPECT_EQ(handle, gain == .5f && id == "ambient_wind" ? expected : 0u);
        return expected;
    }
    float lastWetness = 0;
    AudioEventHandle PlayPart(const Luminumbra::Client::App::PartSound& sound,
                              std::uint64_t site,
                              std::size_t lod,
                              const glm::vec3&,
                              float wetness) override {
        EXPECT_EQ(sound.soundId, "sound_tuft");
        EXPECT_EQ(lod, 0u);
        lastWetness = wetness;
        return site + 1;
    }
    bool StopEvent(AudioEventHandle handle, bool) override {
        retired.push_back(handle);
        return true;
    }
    bool SetEventPosition(AudioEventHandle, const glm::vec3&) override {
        return true;
    }
    bool SetEventVolume(AudioEventHandle, float) override {
        return true;
    }
    bool SetEventParameter(AudioEventHandle, const AudioParamID&, float) override {
        return true;
    }
};

TEST(BiomeEnvironment, ListenerCrossfadesWithoutRestartingOrStoppingGlobalBeds) {
    FrameAudioState frame;
    RecordingAudio backend;
    frame.UpdateBiomeBeds(backend, {}, {});
    EXPECT_TRUE(backend.biomeGains.empty());
    frame.UpdateBiomeBeds(backend, {}, {{"ambient_wind", 1.0f}});
    const std::map<AudioEventID, float> border{{"ambient_wind", .5f}, {"frogs", .5f}};
    frame.UpdateBiomeBeds(backend, {}, border);
    frame.UpdateBiomeBeds(backend, {}, border);
    EXPECT_EQ(backend.biomeGains, (std::vector<float>{1.0f, .5f, .5f}));
    frame.UpdateBiomeBeds(backend, {}, {{"frogs", .5f}});
    EXPECT_EQ(backend.retired, (std::vector<AudioEventHandle>{7}));
    frame.Reset(&backend);
    EXPECT_EQ(backend.retired, (std::vector<AudioEventHandle>{7, 8}));
    EXPECT_TRUE(backend.stopped.empty());
    EXPECT_TRUE(frame.biomeBeds.empty());
}

TEST(FrameAudioState, CaveBedsAndHumStopOnceOnWorldReset) {
    FrameAudioState frame;
    RecordingAudio backend;
    frame.caves.handles = {10, 11};
    frame.hum.event = "quiet";
    frame.Reset(&backend);
    frame.Reset(&backend);
    EXPECT_EQ(backend.retired, (std::vector<AudioEventHandle>{10, 11}));
    EXPECT_EQ(backend.stopped, (std::vector<std::string>{"quiet"}));
}

TEST(FrameAudioState, PropRecordingChoicePreservesFallbackAndWorldLifetime) {
    using namespace Luminumbra::Client::PropAudio;
    FrameAudioState frame;
    RecordingAudio backend;
    Cue cue{{{42, 1, "latch"}, 1, "contact"},
            Layer::Contact,
            8050,
            {1, 2, 3},
            {480, 120, 0.5f, 1, 0.1f, 400, "unavailable", false}};
    auto invalid = cue;
    invalid.phase = invalid.recipe.samples;
    EXPECT_THROW(frame.props.Submit(invalid), std::invalid_argument);
    ASSERT_TRUE(frame.props.Submit(cue));
    cue.recipe.suppress_recording = true;
    ++cue.event.ordinal;
    cue.sample += kTick;
    ASSERT_TRUE(frame.props.Submit(cue));
    frame.props.Flush(&backend);
    ASSERT_EQ(backend.props.size(), 2u);
    const auto& first = backend.props[0];
    const auto& second = backend.props[1];
    EXPECT_EQ(first.recording, "unavailable");
    EXPECT_TRUE(second.recording.empty());
    EXPECT_EQ(second.sample - first.sample, kTick);
    EXPECT_EQ(first.point, cue.point);
    ASSERT_EQ(first.fallback.size(), cue.recipe.samples);
    EXPECT_GT(first.fallback.front(), 0);
    EXPECT_EQ(first.fallback.back(), 0);
    EXPECT_EQ(first.fallback, second.fallback);
    frame.props.Flush(&backend);
    EXPECT_EQ(backend.props.size(), 2u);
    frame.Reset(&backend);
    EXPECT_TRUE(backend.props.empty());
    EXPECT_TRUE(frame.props.Submit(cue));
}

TEST(FrameAudioState, RustleUpdatesOneSiteAndRetiresOnChangeLossAndReset) {
    using namespace Luminumbra::Client::App;
    const PartSound sound{"sound_tuft", "ambient_forest", AcousticClass::Rustle, 2};
    FrameAudioState state;
    RecordingAudio audio;
    state.UpdateRustle(audio, &sound, 5, {}, 0);
    state.UpdateRustle(audio, &sound, 5, {}, 0.8f);
    EXPECT_TRUE(audio.retired.empty());
    EXPECT_EQ(state.rustleHandle, 6u);
    EXPECT_FLOAT_EQ(audio.lastWetness, 0.8f);
    state.UpdateRustle(audio, &sound, 9, {}, 0);
    state.UpdateRustle(audio, nullptr, 0, {}, 0);
    EXPECT_EQ(state.rustleHandle, 0u);
    state.UpdateRustle(audio, &sound, 12, {}, 0);
    state.Reset(&audio);
    EXPECT_EQ(audio.retired, (std::vector<AudioEventHandle>{6, 10, 13}));
    EXPECT_EQ(state.rustleHandle, 0u);
}

void ExpectFresh(const FrameAudioState& audio) {
    EXPECT_TRUE(audio.soundscape.recent.empty());
    EXPECT_EQ(audio.soundscape.attempt, 0u);
    EXPECT_DOUBLE_EQ(audio.soundscape.seconds, 0.);
    EXPECT_TRUE(audio.pendingThunder.empty());
    EXPECT_FLOAT_EQ(audio.envTimer, 0.0f);
    EXPECT_FALSE(audio.waterOn);
    EXPECT_FALSE(audio.waterfallRoarOn);
    EXPECT_EQ(audio.waterfallRoarPosition, glm::vec3(0.0f));
    EXPECT_EQ(audio.sunUp, -1);
}

namespace {
// A step of an undrawn animal, `metres` from the origin.
std::size_t StepsAt(FrameAudioState& audio, std::uint32_t entity, float metres) {
    const std::array animals{Luminumbra::Client::Audio::AnimalHeard{
        .key = entity + 1ull, .position = {metres, 0.0f, 0.0f}}};
    return audio.world.animals.Frame(animals, glm::vec3(0.0f), 1.0f).steps.size();
}
} // namespace

TEST(FrameAudioState, WorldReplacementDoesNotInheritReusedEntityHistory) {
    FrameAudioState audio;
    std::uint32_t oldKey = 0;
    {
        entt::registry worldA;
        oldKey = entt::to_integral(worldA.create());
        EXPECT_EQ(StepsAt(audio, oldKey, 0.0f), 0u);
        EXPECT_EQ(StepsAt(audio, oldKey, 2.0f), 1u);
        audio.envTimer = 0.49f;
        audio.soundscape.seconds = 2.5;
        audio.soundscape.attempt = 4;
        audio.soundscape.recent["forest"] = {"owl"};
        audio.sunUp = 1;
        audio.pendingThunder.push_back(
            {.event = {.strike_tick = 1, .magnitude = 1.0f}, .distance_m = 343.0f});
    }
    audio.Reset();
    ExpectFresh(audio);
    entt::registry worldB;
    const auto newKey = entt::to_integral(worldB.create());
    ASSERT_EQ(newKey, oldKey);
    // With the old history this would be a move of two metres, and a step.
    EXPECT_EQ(StepsAt(audio, newKey, 4.0f), 0u);
    EXPECT_EQ(StepsAt(audio, newKey, 6.0f), 1u);
}

TEST(FrameAudioState, ResetStopsOnlyOwnedLoopsAndIsIdempotentWithOrWithoutBackend) {
    // All flag combinations include no loops, individual loops and all loops.
    for (unsigned flags = 0; flags < 4; ++flags) {
        for (const bool backend : {false, true}) {
            FrameAudioState audio;
            RecordingAudio manager;
            audio.waterOn = (flags & 1u) != 0;
            audio.waterfallRoarOn = (flags & 2u) != 0;
            audio.waterfallRoarPosition = glm::vec3(12.0f);
            std::vector<std::string> expected;
            if (backend && audio.waterOn)
                expected.emplace_back("ambient_stream");
            if (backend && audio.waterfallRoarOn)
                expected.emplace_back("waterfall_roar");
            audio.Reset(backend ? &manager : nullptr);
            ExpectFresh(audio);
            EXPECT_EQ(manager.stopped, expected);
            audio.Reset(backend ? &manager : nullptr);
            ExpectFresh(audio);
            EXPECT_EQ(manager.stopped, expected);
        }
    }
}

TEST(FrameAudioState, FootstepNamesTheSurfaceAndWaterWins) {
    using Luminumbra::MaterialType;
    EXPECT_STREQ(FrameAudioState::FootstepEvent(MaterialType::Stone, false), "footstep_stone");
    EXPECT_STREQ(FrameAudioState::FootstepEvent(MaterialType::Sand, false), "footstep_sand");
    EXPECT_STREQ(FrameAudioState::FootstepEvent(MaterialType::Stone, true), "footstep_water");
    EXPECT_STREQ(FrameAudioState::FootstepEvent(MaterialType::Grass, false), "footstep_grass");
    // No surface, no sound: not grass.
    EXPECT_EQ(FrameAudioState::FootstepEvent(MaterialType::Air, false), nullptr);
}

TEST(FrameAudioState, IndependentOwnersNeverShareHistory) {
    FrameAudioState first;
    first.envTimer = 10.0f;
    EXPECT_EQ(StepsAt(first, 1, 0.0f), 0u);
    FrameAudioState second;
    ExpectFresh(second);
    EXPECT_EQ(StepsAt(second, 1, 2.0f), 0u);
    EXPECT_EQ(StepsAt(first, 1, 2.0f), 1u);
}

// Recorded thunder takes the same road as generated thunder: the clap after its travel time,
// then each reflection the plan found, none dropped by the event's own limits.
// Faults: the engine path sent one sound at the flash frame, ignoring the plan's delay,
// absorption and reflections; or its reflections were refused as repeats of the clap.
TEST(FrameAudioState, RecordedThunderFollowsThePlanWithItsReflections) {
    using namespace Luminumbra::Client::Audio;
    const auto event = [] {
        return nlohmann::json{{"role", "impact"},
                              {"spatial", false},
                              {"max_instances", 2},
                              {"min_interval_s", 1.0},
                              {"layers",
                               {{{"synth",
                                  {{"kind", "impact"},
                                   {"modes", {{{"hz", 400}, {"decay_s", 0.05}, {"gain", 1}}}},
                                   {"noise", 0.1}}}}}}};
    };
    SoundMixerConfig config;
    config.library = SoundLibrary::Parse(
        nlohmann::json{{"schema", "luminumbra.sound_events.v1"},
                       {"events", {{"thunder_near", event()}, {"thunder_far", event()}}}}
            .dump());
    config.telemetry = true;
    SoundMixer mixer(std::move(config));

    ThunderCue cue;
    cue.distance = 100.0f;
    cue.delay_seconds = 0.30f;
    cue.volume_multiplier = 0.5f;
    cue.low_pass_hz = 20'000.0f;
    cue.reflection_count = kMaxThunderReflections;
    const std::array delays{0.50f, 0.75f, 1.05f};
    for (std::size_t i = 0; i < cue.reflection_count; ++i)
        cue.reflections[i] = {.distance = 100.0f + 50.0f * static_cast<float>(i + 1),
                              .delay_seconds = delays[i],
                              .volume_multiplier = 0.2f,
                              .low_pass_hz = 6'000.0f};
    RecordingAudio audio;
    audio.mixer = &mixer;
    audio.plan = cue;

    FrameAudioState frame;
    frame.pendingThunder.push_back(
        {.event = {.strike_tick = 5, .world_x = 100.0f, .magnitude = 1.0f},
         .fired_at_seconds = 0.0,
         .distance_m = 100.0f});

    std::map<long, std::uint64_t> started; // by hundredths of a second
    (void)RenderOffline(mixer, 1.6, [&](double t) {
        frame.DispatchThunder(audio, t);
        started[std::lround(t * 100.0)] = mixer.Counters().started;
    });
    // Each arrival goes out the send-ahead before it is due, not at the flash: the clap at
    // 0.30 s, the first reflection at 0.50 s, the last at 1.05 s.
    EXPECT_EQ(started[3], 0u);
    EXPECT_EQ(started[10], 1u);
    EXPECT_EQ(started[40], 2u);
    EXPECT_EQ(started[100], 1 + kMaxThunderReflections);
    EXPECT_TRUE(frame.pendingThunder.empty());
    EXPECT_EQ(mixer.Counters().started, 1 + kMaxThunderReflections);
    // Reflections are not held to the event's two instances or its one-second interval.
    EXPECT_EQ(mixer.Counters().too_soon, 0u);
    EXPECT_EQ(mixer.Counters().refused, 0u);
    EXPECT_EQ(mixer.Counters().duplicate, 0u);
}

TEST(FrameAudioState, RecordedThunderIsHeardAtTheClapsTravelTimeNotAtTheFlash) {
    using namespace Luminumbra::Client::Audio;
    SoundMixerConfig config;
    config.library = SoundLibrary::Parse(nlohmann::json{
        {"schema", "luminumbra.sound_events.v1"},
        {"events",
         {{"thunder_near",
           {{"role", "impact"},
            {"spatial", false},
            {"layers",
             {{{"synth",
                {{"kind", "impact"},
                 {"modes", {{{"hz", 400}, {"decay_s", 0.2}, {"gain", 1}}}},
                 {"noise", 0.1}}}}}}}},
          {"thunder_far",
           {{"role", "impact"},
            {"spatial", false},
            {"layers",
             {{{"synth",
                {{"kind", "impact"},
                 {"modes", {{{"hz", 400}, {"decay_s", 0.2}, {"gain", 1}}}},
                 {"noise", 0.1}}}}}}}}}}}.dump());
    SoundMixer mixer(std::move(config));
    RecordingAudio audio;
    audio.mixer = &mixer;
    ThunderCue cue;
    cue.distance = 343.0f;
    cue.delay_seconds = 1.0f; // The planned travel time.
    audio.plan = cue;
    FrameAudioState frame;
    frame.pendingThunder.push_back(
        {.event = {.strike_tick = 5, .world_x = 343.0f, .magnitude = 1.0f},
         .fired_at_seconds = 0.0,
         .distance_m = 343.0f});
    const auto out = RenderOffline(mixer, 1.5, [&](double t) { frame.DispatchThunder(audio, t); });
    const auto energy = [&](double from, double to) {
        double sum = 0.0;
        for (std::size_t i = static_cast<std::size_t>(from * 48'000) * 2;
             i < static_cast<std::size_t>(to * 48'000) * 2;
             ++i)
            sum += static_cast<double>(out[i]) * out[i];
        return sum;
    };
    EXPECT_EQ(energy(0.0, 0.98), 0.0);
    EXPECT_GT(energy(1.0, 1.1), 1e-4);
}
} // namespace
