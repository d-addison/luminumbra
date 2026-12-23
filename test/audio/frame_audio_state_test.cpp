#include "app/FrameAudioState.h"
#include "app/WorldContentKit.h"

#include <entt/entt.hpp>
#include <gtest/gtest.h>

#include <array>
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
    EXPECT_TRUE(audio.stride.empty());
    EXPECT_FALSE(audio.footInitialized);
    EXPECT_EQ(audio.footLastPos, glm::vec3(0.0f));
    EXPECT_FLOAT_EQ(audio.footDist, 0.0f);
    EXPECT_FLOAT_EQ(audio.envTimer, 0.0f);
    EXPECT_FLOAT_EQ(audio.callTimer, 0.0f);
    EXPECT_FLOAT_EQ(audio.sleepTimer, 0.0f);
    EXPECT_FLOAT_EQ(audio.feedTimer, 0.0f);
    EXPECT_FLOAT_EQ(audio.colonyTimer, 0.0f);
    EXPECT_FLOAT_EQ(audio.thunderTimer, 0.0f);
    EXPECT_FALSE(audio.rainOn);
    EXPECT_FALSE(audio.waterOn);
    EXPECT_FALSE(audio.waterfallRoarOn);
    EXPECT_EQ(audio.waterfallRoarPosition, glm::vec3(0.0f));
    EXPECT_EQ(audio.sunUp, -1);
}

TEST(FrameAudioState, WorldReplacementDoesNotInheritReusedEntityStrideOrTimers) {
    FrameAudioState audio;
    std::uint32_t oldKey = 0;
    {
        entt::registry worldA;
        oldKey = entt::to_integral(worldA.create());
        audio.BeginCreatureFrame();
        EXPECT_FALSE(audio.CreatureFootfall(oldKey, {0.0f, 0.0f}, 1.7f));
        EXPECT_FALSE(audio.CreatureFootfall(oldKey, {1.5f, 0.0f}, 1.7f));
        EXPECT_FALSE(audio.PlayerFootstep({0.0f, 0.0f, 0.0f}, 0.5f));
        EXPECT_FALSE(audio.PlayerFootstep({1.5f, 0.0f, 0.0f}, 0.5f));
        audio.AdvanceTimers(0.49f);
        audio.soundscape.seconds = 2.5;
        audio.soundscape.attempt = 4;
        audio.soundscape.recent["forest"] = {"owl"};
        audio.thunderTimer = 21.5f;
        audio.sunUp = 1;
        audio.pendingThunder.push_back(
            {.event = {.strike_tick = 1, .magnitude = 1.0f}, .distance_m = 343.0f});
    }
    audio.Reset();
    ExpectFresh(audio);
    entt::registry worldB;
    const auto newKey = entt::to_integral(worldB.create());
    ASSERT_EQ(newKey, oldKey);
    // Old history would play a footfall immediately (1.5 + 0.5 >= 1.7).
    EXPECT_FALSE(audio.CreatureFootfall(newKey, {2.0f, 0.0f}, 1.7f));
    EXPECT_FALSE(audio.PlayerFootstep({2.0f, 0.0f, 0.0f}, 0.5f));
    audio.AdvanceTimers(0.02f);
    EXPECT_FLOAT_EQ(audio.envTimer, 0.02f);
    EXPECT_FLOAT_EQ(audio.callTimer, 0.02f);
    EXPECT_FLOAT_EQ(audio.sleepTimer, 0.02f);
    EXPECT_FLOAT_EQ(audio.feedTimer, 0.02f);
    EXPECT_FLOAT_EQ(audio.colonyTimer, 0.02f);
    EXPECT_FALSE(audio.CreatureFootfall(newKey, {3.5f, 0.0f}, 1.7f));
    EXPECT_TRUE(audio.CreatureFootfall(newKey, {4.0f, 0.0f}, 1.7f));
}

TEST(FrameAudioState, ResetStopsOnlyOwnedLoopsAndIsIdempotentWithOrWithoutBackend) {
    // All flag combinations include no loops, individual loops and all loops.
    for (unsigned flags = 0; flags < 8; ++flags) {
        for (const bool backend : {false, true}) {
            FrameAudioState audio;
            RecordingAudio manager;
            audio.rainOn = (flags & 1u) != 0;
            audio.waterOn = (flags & 2u) != 0;
            audio.waterfallRoarOn = (flags & 4u) != 0;
            audio.waterfallRoarPosition = glm::vec3(12.0f);
            std::vector<std::string> expected;
            if (backend && audio.rainOn)
                expected.emplace_back("ambient_rain");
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

TEST(FrameAudioState, PlayerCadenceRetainsSpeedGatesAndFirstEligibleFrameAnchoring) {
    FrameAudioState audio;
    EXPECT_FALSE(audio.PlayerFootstep({100.0f, 0.0f, 0.0f}, 0.5f));
    EXPECT_FALSE(audio.PlayerFootstep({101.0f, 20.0f, 0.0f}, 0.5f));
    EXPECT_TRUE(audio.PlayerFootstep({102.0f, 0.0f, 0.0f}, 0.5f));
    EXPECT_FLOAT_EQ(audio.footDist, 0.0f);
    EXPECT_FALSE(audio.PlayerFootstep({103.0f, 0.0f, 0.0f}, 0.5f));
    EXPECT_FALSE(audio.PlayerFootstep({103.0f, 0.0f, 0.0f}, 0.5f));
    EXPECT_FLOAT_EQ(audio.footDist, 0.0f);
    EXPECT_FALSE(audio.PlayerFootstep({200.0f, 0.0f, 0.0f}, 0.5f));
    EXPECT_FALSE(audio.PlayerFootstep({201.0f, 0.0f, 0.0f}, 0.0f));
    EXPECT_FALSE(audio.PlayerFootstep({202.0f, 0.0f, 0.0f}, -1.0f));
    EXPECT_FLOAT_EQ(audio.footDist, 0.0f);
    EXPECT_FALSE(audio.PlayerFootstep({203.0f, 0.0f, 0.0f}, 0.5f));
    EXPECT_TRUE(audio.PlayerFootstep({204.0f, 0.0f, 0.0f}, 0.5f));
}

TEST(FrameAudioState, CreatureGaitsRetainRemainderTeleportAndClearThreshold) {
    for (const float length : std::array{1.0f, 1.7f, 3.0f}) {
        FrameAudioState audio;
        EXPECT_FALSE(audio.CreatureFootfall(7, {0.0f, 0.0f}, length));
        EXPECT_FALSE(audio.CreatureFootfall(7, {0.5f, 0.0f}, length));
        EXPECT_FALSE(audio.CreatureFootfall(7, {10.0f, 0.0f}, length));
        EXPECT_FLOAT_EQ(audio.stride.at(7).second, 0.5f);
        EXPECT_TRUE(audio.CreatureFootfall(7, {10.0f + length, 0.0f}, length));
        EXPECT_NEAR(audio.stride.at(7).second, 0.5f, 0.00001f);
    }
    FrameAudioState audio;
    for (std::uint32_t key = 0; key < 512; ++key)
        EXPECT_FALSE(audio.CreatureFootfall(key, {0.0f, 0.0f}, 1.7f));
    audio.BeginCreatureFrame();
    EXPECT_EQ(audio.stride.size(), 512u);
    EXPECT_FALSE(audio.CreatureFootfall(512, {0.0f, 0.0f}, 1.7f));
    audio.BeginCreatureFrame();
    EXPECT_TRUE(audio.stride.empty());
}

TEST(FrameAudioState, IndependentOwnersNeverShareHistory) {
    FrameAudioState first;
    first.AdvanceTimers(10.0f);
    EXPECT_FALSE(first.CreatureFootfall(1, {0.0f, 0.0f}, 1.7f));
    FrameAudioState second;
    ExpectFresh(second);
    EXPECT_FLOAT_EQ(first.callTimer, 10.0f);
    EXPECT_EQ(first.stride.size(), 1u);
}
} // namespace
