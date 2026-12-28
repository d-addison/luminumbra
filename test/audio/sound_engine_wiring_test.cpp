// The sound engine as the game creates it: MiniaudioManager owns the mixer, loads
// data/audio/sound_events.json, and passes on volumes, world changes and device state.
// Every test here fails when its connection is removed.
#include "audio/AudioManagerFactory.h"
#include "audio/HeadlessAudioHarness.h"
#include "audio/SoundMixer.h"

#include "../support/UniqueTempPath.h"
#include "ScriptedOutputDevice.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <thread>

using namespace Luminumbra::Client;
using namespace std::chrono_literals;

namespace {

// Has a headphone mode without needing the filter file.
class SilentHeadphones final : public Audio::ISpatializer {
public:
    bool Prepare() override {
        return true;
    }
    void BeginBlock(const Audio::SpatialBlock&) noexcept override {}
    void StartVoice(std::size_t) noexcept override {}
    void
    RenderVoice(const Audio::SpatialVoice&, Audio::MonoBlock, Audio::StereoMix) noexcept override {}
    bool HasHeadphoneMode() const noexcept override {
        return true;
    }
};

class SoundEngineWiring : public testing::Test {
protected:
    Luminumbra::TestSupport::ScopedTempFile marker{"sound-engine-", ".json"};
    const std::filesystem::path root_dir = marker.Path().parent_path();
    const std::string root = root_dir.generic_string() + "/";

    void SetUp() override {
        std::filesystem::create_directories(root_dir / "data/audio");
        std::ofstream(root_dir / "bank.json") << R"({"events":{}})";
        std::ofstream events(root_dir / "data/audio/sound_events.json");
        // Synthesis only, so the test needs no recording.
        events << R"({"schema": "luminumbra.sound_events.v1", "events": {
            "wind": {"role": "wind", "layers": [
                {"synth": {"kind": "noise", "low_hz": 100, "high_hz": 2000}}]},
            "far_hiss": {"role": "wind", "min_distance_m": 300, "max_distance_m": 900, "layers": [
                {"synth": {"kind": "noise", "low_hz": 8000, "high_hz": 16000}}]},
            "click": {"role": "interface", "layers": [
                {"synth": {"kind": "noise", "low_hz": 100, "high_hz": 2000}}]}}})";
        events.close();
        ASSERT_TRUE(events.good());
    }

    static Audio::SoundRequest Request(const Audio::SoundMixer& sounds, const char* name) {
        Audio::SoundRequest request;
        request.event = sounds.Library().Find(name).value_or(UINT32_MAX);
        return request;
    }
    // Level of the last tenth of `seconds`, while `each` runs once per block.
    template<class Each>
    static double Level(HeadlessAudioHarness& harness, double seconds, Each each) {
        const int blocks = static_cast<int>(seconds * 100.0);
        double sum = 0.0;
        HeadlessAudioHarness::Block block{};
        for (int i = 0; i < blocks; ++i) {
            each();
            EXPECT_EQ(harness.Pull(block), MiniaudioManager::kPeriodFrames);
            if (i >= blocks * 9 / 10)
                for (const float sample : block)
                    sum += static_cast<double>(sample) * sample;
        }
        return std::sqrt(sum);
    }
};

} // namespace

TEST_F(SoundEngineWiring, EventsFromTheDataFileReachTheOutput) {
    HeadlessAudioHarness harness(root);
    ASSERT_TRUE(harness.LoadWithMaster("bank.json"));
    auto* sounds = harness.Manager().Sounds();
    ASSERT_NE(sounds, nullptr);
    const auto wind = Request(*sounds, "wind");
    const auto blow = [&] {
        sounds->Sustain(1, wind);
    };
    EXPECT_LT(Level(harness, 0.5, [] {}), 1e-6);
    const double full = Level(harness, 3.0, blow);
    EXPECT_GT(full, 0.01);

    // Player volumes reach it too: half of each is a quarter.
    harness.Manager().SetMasterVolume(0.5f);
    harness.Manager().SetSfxVolume(0.5f);
    EXPECT_NEAR(Level(harness, 3.0, blow) / full, 0.25, 0.05);
    harness.Manager().SetSfxVolume(0.0f);
    EXPECT_LT(Level(harness, 1.0, blow), 1e-4);
    harness.Manager().SetSfxVolume(1.0f);
    harness.Manager().SetMasterVolume(1.0f);

    // The night preset lowers the same scene.
    const double again = Level(harness, 3.0, blow);
    ASSERT_TRUE(harness.Manager().SetSoundPreset("cinematic"));
    EXPECT_FALSE(harness.Manager().SetSoundPreset("loudest"));
    EXPECT_LT(Level(harness, 3.0, blow), again * 0.8);

    // It stops by itself when the world no longer asks for it.
    EXPECT_LT(Level(harness, 6.0, [] {}), 1e-4);
    EXPECT_TRUE(harness.Shutdown());
    EXPECT_EQ(harness.Manager().Sounds(), nullptr);
}

// Catches an ambient level that is stored but never reaches the mixer's ambient bus, or one that
// also turns down other buses: wind (ambient) follows it, the interface click does not.
TEST_F(SoundEngineWiring, TheAmbientLevelTurnsDownOnlyTheAmbientBus) {
    HeadlessAudioHarness harness(root);
    ASSERT_TRUE(harness.LoadWithMaster("bank.json"));
    auto& sounds = *harness.Manager().Sounds();
    const auto wind = Request(sounds, "wind");
    const auto click = Request(sounds, "click");
    const auto blow = [&] {
        sounds.Sustain(1, wind);
    };
    const auto tap = [&] {
        sounds.Sustain(2, click);
    };
    const double wind_full = Level(harness, 3.0, blow);
    const double click_full = Level(harness, 3.0, tap);
    ASSERT_GT(wind_full, 0.01);
    ASSERT_GT(click_full, 0.01);

    harness.Manager().SetBusVolume(BusId::Ambient, 0.5f);
    EXPECT_NEAR(Level(harness, 3.0, blow) / wind_full, 0.5, 0.05);
    EXPECT_NEAR(Level(harness, 3.0, tap) / click_full, 1.0, 0.05);
    harness.Manager().SetBusVolume(BusId::Ambient, 0.0f);
    EXPECT_LT(Level(harness, 1.0, blow), 1e-4);
    EXPECT_GT(Level(harness, 1.0, tap), 0.01);
    EXPECT_TRUE(harness.Shutdown());
}

TEST_F(SoundEngineWiring, NewWorldEndsTheOldSoundsAndItsEventIds) {
    HeadlessAudioHarness harness(root);
    ASSERT_TRUE(harness.LoadWithMaster("bank.json"));
    auto& sounds = *harness.Manager().Sounds();
    auto wind = Request(sounds, "wind");
    sounds.Sustain(1, wind);
    auto click = Request(sounds, "click");
    click.event_id = 77;
    ASSERT_TRUE(sounds.Play(click));
    EXPECT_FALSE(sounds.Play(click)); // One world event, one sound.
    (void)Level(harness, 0.5, [&] { sounds.Sustain(1, wind); });
    const auto playing = sounds.PlayingCount();
    EXPECT_GE(playing, 2u);

    harness.Manager().DetachPhysicsSystem();
    (void)Level(harness, 0.5, [] {});
    EXPECT_LT(sounds.PlayingCount(), playing);
    EXPECT_TRUE(sounds.Play(click)); // The new world counts from the start.
    EXPECT_TRUE(harness.Shutdown());
}

TEST_F(SoundEngineWiring, MissingDeviceIsReportedAndTheGameKeepsItsSounds) {
    Audio::Script script;
    MiniaudioManager manager(root);
    ASSERT_TRUE(manager.Init(std::make_unique<Audio::ScriptedDevice>(script)));
    EXPECT_TRUE(manager.IsPlaybackEnabled());
    EXPECT_EQ(manager.OutputUnavailableReason(), "No audio output device found");
    EXPECT_FALSE(manager.AcceptanceState().playback_enabled);
    EXPECT_FALSE(manager.AcceptanceState().device_started);
    ASSERT_NE(manager.Sounds(), nullptr);

    // Someone plugs in headphones: no restart, no new graph.
    const auto revision = manager.PlaybackRevision();
    manager.SetMasterVolume(0.25f);
    {
        const std::lock_guard lock(script.mutex);
        script.present = Audio::OutputDeviceName{"usb", 44'100};
        script.event = Audio::OutputDeviceEvent::Rerouted;
    }
    for (int i = 0; i < 10'000 && !manager.OutputUnavailableReason().empty(); ++i)
        std::this_thread::sleep_for(1ms);
    EXPECT_EQ(manager.OutputUnavailableReason(), "");
    EXPECT_TRUE(manager.AcceptanceState().playback_enabled);
    EXPECT_TRUE(manager.AcceptanceState().device_started);
    EXPECT_FLOAT_EQ(manager.OutputState().effective_master, 0.25f);
    EXPECT_EQ(manager.PlaybackRevision(), revision);
    manager.Shutdown();
    EXPECT_FALSE(manager.IsPlaybackEnabled());
    EXPECT_FALSE(manager.OutputUnavailableReason().empty());
}

TEST_F(SoundEngineWiring, AutomaticListeningFollowsTheDeviceAndAFixedChoiceDoesNot) {
    Audio::Script script;
    MiniaudioManager manager(root);
    manager.UseSpatializer([] { return std::make_unique<SilentHeadphones>(); });
    ASSERT_TRUE(manager.Init(std::make_unique<Audio::ScriptedDevice>(script)));
    ASSERT_TRUE(manager.HasHeadphoneMode());
    EXPECT_FALSE(manager.SetListening("cinema"));
    ASSERT_TRUE(manager.SetListening("automatic"));

    const auto plug_in = [&](const char* name) {
        const std::lock_guard lock(script.mutex);
        script.present = Audio::OutputDeviceName{name, 48'000};
        script.event = Audio::OutputDeviceEvent::Rerouted;
    };
    const auto reaches = [&](const std::string& name, Audio::SpatialOutputMode mode) {
        for (int i = 0; i < 10'000; ++i) {
            manager.Update();
            const auto state = manager.OutputState();
            if (state.output_active && state.active_device_id == name &&
                state.effective_spatial_mode == mode)
                return true;
            std::this_thread::sleep_for(1ms);
        }
        return false;
    };
    using enum Audio::SpatialOutputMode;
    plug_in("Headphones (USB Audio)");
    EXPECT_TRUE(reaches("Headphones (USB Audio)", HeadphonesHrtf));
    plug_in("Living Room TV");
    EXPECT_TRUE(reaches("Living Room TV", Speakers));

    ASSERT_TRUE(manager.SetListening("speakers"));
    plug_in("Wireless Headset");
    EXPECT_TRUE(reaches("Wireless Headset", Speakers));
    ASSERT_TRUE(manager.SetListening("automatic"));
    EXPECT_TRUE(reaches("Wireless Headset", HeadphonesHrtf));
    manager.Shutdown();
}

TEST_F(SoundEngineWiring, BrokenEventFileLeavesTheRestOfTheSoundWorking) {
    std::ofstream(root_dir / "data/audio/sound_events.json") << "{ not json";
    HeadlessAudioHarness harness(root);
    ASSERT_TRUE(harness.LoadWithMaster("bank.json"));
    ASSERT_NE(harness.Manager().Sounds(), nullptr);
    EXPECT_FALSE(harness.Manager().Sounds()->Library().Find("wind"));
    EXPECT_TRUE(harness.Shutdown());
}

// The game's factory adds the acoustic spatializer: air dulls what is far away, which
// the panner does not do.
TEST_F(SoundEngineWiring, GameSoundsGoThroughTheAcousticSpatializer) {
    std::filesystem::copy_file(LUMINUMBRA_ACOUSTIC_MATERIALS,
                               root_dir / "data/audio/acoustic_materials.json");
    const auto level = [&](bool terrain) {
        HeadlessAudioHarness harness(root);
        if (terrain)
            UseTerrainAcoustics(harness.Manager(), root);
        EXPECT_EQ(harness.Manager().FollowsWorld(), terrain);
        EXPECT_TRUE(harness.LoadWithMaster("bank.json"));
        auto* sounds = harness.Manager().Sounds();
        auto hiss = Request(*sounds, "far_hiss");
        hiss.state.position = {0.0f, 0.0f, -300.0f};
        const double heard = Level(harness, 3.0, [&] { sounds->Sustain(1, hiss); });
        harness.Manager().DetachPhysicsSystem(); // Leaving a world is safe with none attached.
        EXPECT_TRUE(harness.Shutdown());
        return heard;
    };
    const double panned = level(false);
    EXPECT_GT(panned, 0.01);
    EXPECT_LT(level(true), panned * 0.7);

    // An unreadable table leaves the panner.
    std::ofstream(root_dir / "data/audio/acoustic_materials.json") << "{}";
    EXPECT_NEAR(level(true) / panned, 1.0, 0.1);

    const auto game = CreateAudioManager(root);
    const auto* manager = dynamic_cast<const MiniaudioManager*>(game.get());
    ASSERT_NE(manager, nullptr);
    EXPECT_TRUE(manager->FollowsWorld());
}
