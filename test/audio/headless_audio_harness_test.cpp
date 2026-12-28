#include "../support/UniqueTempPath.h"
#include "audio/HeadlessAudioHarness.h"
#include "audio/MasterChain.h"
#include "luminumbra_common/systems/AmbientContinuation.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <numbers>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace Luminumbra::Client {
struct HeadlessAudioHarnessTestPeer {
    static auto& Files(HeadlessAudioHarness& harness) {
        return harness.m_files;
    }
};
} // namespace Luminumbra::Client

namespace {
namespace Audio = Luminumbra::Client::Audio;
using Luminumbra::Client::BusId;
using Luminumbra::Client::HeadlessAudioHarness;
using Luminumbra::Client::MiniaudioManager;
using Block = HeadlessAudioHarness::Block;
constexpr auto kFrames = MiniaudioManager::kPeriodFrames;
constexpr auto kRate = MiniaudioManager::kSampleRate;

bool WriteFixture(const std::string& path,
                  const std::vector<float>& samples,
                  ma_uint32 rate,
                  ma_uint32 channels) {
    const auto format =
        ma_encoder_config_init(ma_encoding_format_wav, ma_format_f32, channels, rate);
    ma_encoder encoder{};
    if (ma_encoder_init_file(path.c_str(), &format, &encoder) != MA_SUCCESS)
        return false;
    const auto frames = samples.size() / channels;
    ma_uint64 written = 0;
    const auto result = ma_encoder_write_pcm_frames(&encoder, samples.data(), frames, &written);
    ma_encoder_uninit(&encoder);
    return result == MA_SUCCESS && written == frames;
}

std::vector<float> Tone(ma_uint32 rate, ma_uint32 channels) {
    std::vector<float> samples;
    for (ma_uint32 i = 0; i < rate / 2; ++i) {
        const double phase = 2 * std::numbers::pi * i / rate;
        samples.push_back(static_cast<float>(0.5 * std::sin(400 * phase)));
        if (channels == 2)
            samples.push_back(static_cast<float>(0.25 * std::sin(700 * phase)));
    }
    return samples;
}

// Each tone spans an integral number of periods in one block. Project onto both
// quadratures so resampler latency can shift phase without changing the level.
double Amplitude(const Block& block, std::size_t channel, double frequency) {
    double sine = 0;
    double cosine = 0;
    for (std::size_t i = 0; i < kFrames; ++i) {
        const double phase = 2 * std::numbers::pi * frequency * static_cast<double>(i) / kRate;
        sine += block[2 * i + channel] * std::sin(phase);
        cosine += block[2 * i + channel] * std::cos(phase);
    }
    return 2 * std::hypot(sine, cosine) / kFrames;
}

class HeadlessAudioTest : public testing::Test {
protected:
    Luminumbra::TestSupport::ScopedTempFile bank{"offline-mix-", ".json"};
    const std::string root = bank.Path().parent_path().generic_string() + "/";
    const std::string manifest = bank.Path().filename().string();
    HeadlessAudioHarness harness{root};
    Block block{};

    void SetUp() override {
        std::ofstream output(bank.Path());
        output << R"({"events":{
            "tone":{"files":["tone.wav"],"is_2d":true},
            "track":{"files":["tone.wav"],"is_2d":true,"looping":true},
            "thunder":{"files":["tone.wav"],"is_2d":true},
            "spatial":{"files":["tone.wav"]},
            "impulse":{"files":["impulse.wav"],"is_2d":true},
            "cue":{"files":["cue.wav"],"is_2d":true},
            "invalid":{"files":["invalid.wav"],"is_2d":true}
        }})";
        output.close();
        ASSERT_TRUE(output.good());
        ASSERT_TRUE(WriteFixture(root + "tone.wav", Tone(kRate, 2), kRate, 2));
    }

    void TearDown() override {
        EXPECT_TRUE(harness.Shutdown());
    }

    void StartStormForSoak(bool master);
    void RunReloadSoakCycle(bool master, std::size_t base_nodes);
    void ReloadAndCancelSoak(bool master);

    void PullBlocks(int count) {
        for (int i = 0; i < count; ++i) {
            ASSERT_EQ(harness.Pull(block), kFrames);
        }
    }

    void CheckStopped() {
        const auto resources = harness.Resources();
        EXPECT_EQ(resources.voices, 0u);
        EXPECT_EQ(resources.nodes, 0u);
        EXPECT_EQ(resources.files, 0u);
        EXPECT_EQ(resources.allocations, 0u);
        EXPECT_EQ(resources.spatial_sources, 0u);
        EXPECT_EQ(harness.Manager().Sounds(), nullptr);
        EXPECT_FALSE(harness.Manager().PlayOneShot2D("tone"));
        block.fill(1.0f);
        EXPECT_EQ(harness.Pull(block), 0u);
        EXPECT_EQ(block, Block{});
        EXPECT_FALSE(harness.DumpWav(root + "stopped.wav", block));
        EXPECT_FALSE(std::filesystem::exists(root + "stopped.wav"));
    }
};

// The wind and rain loops of a passing storm (#87), repeated: every start, blend and stop
// must hand back the voice it took. Mixer allocations and nodes show a leak that the
// bed map alone would miss.
TEST_F(HeadlessAudioTest, WeatherLoopCyclesLeaveNoVoiceBehind) {
    ASSERT_TRUE(harness.Load(manifest));
    auto& manager = harness.Manager();
    const auto settle = [&] {
        for (int i = 0; i < 30; ++i) {
            ASSERT_EQ(harness.Pull(block), kFrames);
            manager.Update();
        }
    };
    const auto storm = [&] {
        manager.SetAmbientBedTarget("tone", 0.4f);
        ASSERT_NO_FATAL_FAILURE(settle());
        EXPECT_EQ(manager.AmbientBedCount(), 1u);
        manager.SetAmbientBedTarget("track", 0.8f);
        ASSERT_NO_FATAL_FAILURE(settle());
        EXPECT_EQ(manager.AmbientBedCount(), 2u);
        manager.SetAmbientBedTarget("tone", 1.0f);
        manager.SetAmbientBedTarget("track", 0.2f);
        ASSERT_NO_FATAL_FAILURE(settle());
        EXPECT_EQ(manager.AmbientBedCount(), 2u);
        manager.SetAmbientBedTarget("tone", 0.0f);
        manager.ReleaseAmbientBed("track");
        ASSERT_NO_FATAL_FAILURE(settle());
        EXPECT_EQ(manager.AmbientBedCount(), 0u);
    };
    // miniaudio frees a finished sound on its own thread, so a count taken right after a
    // stop can still hold it. Wait until the count has been still for a while.
    const auto settled = [&] {
        auto last = harness.Resources();
        int still = 0;
        for (int i = 0; i < 1000 && still < 20; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            const auto now = harness.Resources();
            still = now.allocations == last.allocations ? still + 1 : 0;
            last = now;
        }
        return last;
    };
    ASSERT_NO_FATAL_FAILURE(storm());
    const auto after_first = settled();
    // Enough storms that one lost allocation in each stands far above a late free.
    for (int cycle = 0; cycle < 8; ++cycle) {
        ASSERT_NO_FATAL_FAILURE(storm());
    }
    const auto after_more = settled();
    EXPECT_EQ(after_more.voices, after_first.voices);
    EXPECT_EQ(after_more.nodes, after_first.nodes);
    EXPECT_EQ(after_more.files, after_first.files);
    EXPECT_EQ(after_more.allocations, after_first.allocations);
}

TEST_F(HeadlessAudioTest, DecodesEveryRateAndLayoutThroughTheRoomToStereo) {
    for (const auto rate : {22050u, 44100u, 48000u, 96000u}) {
        SCOPED_TRACE(rate);
        for (const auto channels : {1u, 2u}) {
            SCOPED_TRACE(channels);
            ASSERT_TRUE(WriteFixture(root + "tone.wav", Tone(rate, channels), rate, channels));
            ASSERT_TRUE(harness.Load(manifest));
            auto& manager = harness.Manager();
            EXPECT_FALSE(manager.AcceptanceState().device_started);
            manager.SetGlobalReverb(0.5f, 0.5f, 0.0f);
            ASSERT_TRUE(manager.PlayOneShot2D("tone", BusId::Ambient));
            ASSERT_NO_FATAL_FAILURE(PullBlocks(4));
            // The first reflection arrives after 90 ms. Only the dry half is present here.
            EXPECT_NEAR(Amplitude(block, 0, 400), 0.25, 0.003);
            EXPECT_NEAR(Amplitude(block, 0, 700), 0.0, 0.003);
            EXPECT_NEAR(Amplitude(block, 1, 400), channels == 1 ? 0.25 : 0.0, 0.003);
            EXPECT_NEAR(Amplitude(block, 1, 700), channels == 1 ? 0.0 : 0.125, 0.003);
            ASSERT_TRUE(harness.Shutdown());
        }
    }
}

TEST_F(HeadlessAudioTest, DecodedTonesDuckRecoverAndMuteThroughTheProductionMaster) {
    ASSERT_TRUE(WriteFixture(root + "cue.wav", std::vector<float>(8 * kFrames), kRate, 1));
    for (const auto rate : {22050u, 44100u, 48000u, 96000u}) {
        SCOPED_TRACE(rate);
        for (const auto channels : {1u, 2u}) {
            SCOPED_TRACE(channels);
            ASSERT_TRUE(WriteFixture(root + "tone.wav", Tone(rate, channels), rate, channels));
            ASSERT_TRUE(harness.LoadWithMaster(manifest));
            auto& manager = harness.Manager();
            ASSERT_NE(manager.Sounds(), nullptr);
            EXPECT_FALSE(manager.AcceptanceState().device_started);
            manager.SetGlobalReverb(0.0f, 1.0f, 0.0f);
            manager.SetDuckParams(
                {.attack_seconds = 0.02f, .release_seconds = 0.02f, .floor_gain = 0.25f});
            manager.SetBusVolume(BusId::Master, 0.5f);
            manager.SetBusVolume(BusId::Sfx, 0.5f);
            manager.SetBusVolume(BusId::Ambient, 0.5f);
            ASSERT_TRUE(manager.PlayOneShot2D("tone", BusId::Ambient));
            // The limiter's lookahead holds the start of the tone. Bypassing the
            // production master would put signal in the first quarter block.
            ASSERT_NO_FATAL_FAILURE(PullBlocks(1));
            EXPECT_TRUE(std::ranges::all_of(std::span(block).first(kFrames / 2),
                                            [](float sample) { return sample == 0.0f; }));
            ASSERT_NO_FATAL_FAILURE(PullBlocks(3));
            EXPECT_NEAR(Amplitude(block, 0, 400), 0.0625, 0.001);
            EXPECT_NEAR(Amplitude(block, 1, channels == 1 ? 400 : 700),
                        channels == 1 ? 0.0625 : 0.03125,
                        0.001);
            ASSERT_TRUE(manager.PlayOneShot2D("cue", BusId::Events));
            ASSERT_NO_FATAL_FAILURE(PullBlocks(5));
            EXPECT_NEAR(Amplitude(block, 0, 400), 0.015625, 0.001);
            ASSERT_NO_FATAL_FAILURE(PullBlocks(10));
            EXPECT_NEAR(Amplitude(block, 0, 400), 0.0625, 0.001);
            manager.SetBusVolume(BusId::Ambient, 0.0f);
            ASSERT_NO_FATAL_FAILURE(PullBlocks(4));
            EXPECT_EQ(block, Block{});
            ASSERT_TRUE(harness.Shutdown());
            CheckStopped();
        }
    }
}

TEST_F(HeadlessAudioTest, ScalesEachRouteAndMutesPlayingVoices) {
    struct RouteLevel {
        BusId bus;
        double gain;
    };
    constexpr auto routes = std::to_array<RouteLevel>({
        {BusId::Master, 0.5},
        {BusId::Music, 0.5 * 0.75},
        {BusId::Sfx, 0.5 * 0.5},
        {BusId::Ambient, 0.5 * 0.5 * 0.25},
        {BusId::Events, 0.5 * 0.5 * 0.75},
        {BusId::Ui, 0.5 * 0.5 * 0.5},
    });
    for (const auto& route : routes) {
        SCOPED_TRACE(static_cast<int>(route.bus));
        ASSERT_TRUE(harness.Load(manifest));
        auto& manager = harness.Manager();
        manager.SetBusVolume(BusId::Master, 0.5f);
        manager.SetBusVolume(BusId::Music, 0.75f);
        manager.SetBusVolume(BusId::Sfx, 0.5f);
        manager.SetBusVolume(BusId::Ambient, 0.25f);
        manager.SetBusVolume(BusId::Events, 0.75f);
        manager.SetBusVolume(BusId::Ui, 0.5f);
        if (route.bus == BusId::Music) {
            manager.PlayMusic("track");
        } else {
            ASSERT_TRUE(manager.PlayOneShot2D("tone", route.bus));
        }
        ASSERT_NO_FATAL_FAILURE(PullBlocks(3));
        EXPECT_NEAR(Amplitude(block, 0, 400), 0.5 * route.gain, 0.0001);
        EXPECT_NEAR(Amplitude(block, 1, 700), 0.25 * route.gain, 0.0001);
        manager.SetBusVolume(route.bus, 0.0f);
        ASSERT_NO_FATAL_FAILURE(PullBlocks(3));
        EXPECT_EQ(block, Block{});
    }
}

TEST_F(HeadlessAudioTest, EventSidechainAttacksAndReleasesInBlockTime) {
    ASSERT_TRUE(WriteFixture(root + "cue.wav", std::vector<float>(5 * kFrames), kRate, 1));
    ASSERT_TRUE(harness.Load(manifest));
    auto& manager = harness.Manager();
    manager.SetDuckParams({.attack_seconds = 0.02f, .release_seconds = 0.02f, .floor_gain = 0.25f});
    manager.SetBusVolume(BusId::Ambient, 0.5f);
    ASSERT_TRUE(manager.PlayOneShot2D("tone", BusId::Ambient));
    ASSERT_NO_FATAL_FAILURE(PullBlocks(2));
    EXPECT_NEAR(Amplitude(block, 0, 400), 0.25, 0.0001);
    ASSERT_TRUE(manager.PlayOneShot2D("cue", BusId::Events));
    ASSERT_NO_FATAL_FAILURE(PullBlocks(1));
    EXPECT_NEAR(Amplitude(block, 0, 400), 0.25 * 0.625, 0.001);
    ASSERT_NO_FATAL_FAILURE(PullBlocks(3));
    EXPECT_NEAR(Amplitude(block, 0, 400), 0.25 * 0.25, 0.0001);
    ASSERT_NO_FATAL_FAILURE(PullBlocks(8));
    EXPECT_EQ(harness.Resources().voices, 1u);
    EXPECT_NEAR(Amplitude(block, 0, 400), 0.25, 0.0001);
}

TEST_F(HeadlessAudioTest, ImpulseBypassIsTransparentAndRoomProducesDelayedFeedback) {
    constexpr std::size_t onset = 100;
    std::vector<float> impulse(21 * kFrames);
    impulse[onset] = 0.5f;
    ASSERT_TRUE(WriteFixture(root + "impulse.wav", impulse, kRate, 1));
    Block direct{};
    std::size_t direct_frame = 0;
    std::array<double, 20> energy{};
    for (int pass = 0; pass < 4; ++pass) {
        SCOPED_TRACE(pass);
        ASSERT_TRUE(pass == 3 ? harness.LoadWithMaster(manifest) : harness.Load(manifest));
        auto& manager = harness.Manager();
        manager.SetBusVolume(BusId::Ambient, 0.5f);
        manager.SetBusVolume(BusId::Sfx, 0.5f);
        manager.SetMasterVolume(0.5f);
        if (pass == 1 || pass == 3)
            manager.SetGlobalReverb(0.0f, 1.0f, 0.0f);
        if (pass == 2) {
            manager.SetGlobalReverb(0.5f, 0.25f, 1.2f);
            // The room glides to new settings; measure it once it has arrived.
            ASSERT_NO_FATAL_FAILURE(PullBlocks(50));
        }
        Block expected_direct = direct;
        if (pass == 3) {
            expected_direct = Block{};
            const auto delayed = direct_frame + Audio::TruePeakLimiter::kLatencyFrames;
            ASSERT_LT(delayed, kFrames);
            expected_direct[2 * delayed] = 0.0625f;
            expected_direct[2 * delayed + 1] = 0.0625f;
        }
        ASSERT_TRUE(manager.PlayOneShot2D("impulse", BusId::Ambient));
        for (int index = 0; index < 20; ++index) {
            ASSERT_EQ(harness.Pull(block), kFrames);
            if (pass == 0 && index == 0) {
                // Unity-pitch group resamplers may introduce a few frames of latency.
                const auto peak = std::ranges::max_element(block);
                const auto frame = static_cast<std::size_t>(peak - block.begin()) / 2;
                ASSERT_GE(frame, onset);
                ASSERT_LE(frame, onset + 4);
                direct_frame = frame;
                direct[2 * frame] = 0.0625f;
                direct[2 * frame + 1] = 0.0625f;
                expected_direct = direct;
            }
            if (pass == 2) {
                for (const float sample : block)
                    energy[static_cast<std::size_t>(index)] += static_cast<double>(sample) * sample;
                if (index == 0) {
                    const auto peak =
                        static_cast<std::size_t>(std::ranges::max_element(direct) - direct.begin());
                    EXPECT_NEAR(block[peak], 0.25f * direct[peak], 1e-6f);
                }
                continue;
            }
            ASSERT_EQ(block, index == 0 ? expected_direct : Block{}) << "block " << index;
        }
        if (pass == 2) {
            for (std::size_t index = 5; index < 20; ++index)
                EXPECT_GT(energy[index], 0.0) << "block " << index;
            const auto window = [&] {
                double sum = 0.0;
                for (int index = 0; index < 20; ++index) {
                    EXPECT_EQ(harness.Pull(block), kFrames);
                    for (const float sample : block)
                        sum += static_cast<double>(sample) * sample;
                }
                return sum;
            };
            // 600 ms of a 1.2 s decay is 30 dB.
            const double early = window();
            ASSERT_NO_FATAL_FAILURE(PullBlocks(40));
            const double late = window();
            EXPECT_NEAR(10.0 * std::log10(late / early), -30.0, 3.0);
        }
    }
}

TEST_F(HeadlessAudioTest, FloatDumpRoundTripsAndReloadRepeatsTheSameBlocks) {
    ASSERT_TRUE(harness.Load(manifest));
    ASSERT_TRUE(harness.Manager().PlayOneShot2D("tone", BusId::Ui));
    std::vector<float> mix;
    for (int i = 0; i < 4; ++i) {
        ASSERT_EQ(harness.Pull(block), kFrames);
        mix.insert(mix.end(), block.begin(), block.end());
    }
    EXPECT_GT(Amplitude(block, 0, 400), 0.49);
    const auto path = root + "master.wav";
    ASSERT_TRUE(harness.DumpWav(path, mix));
    EXPECT_EQ(harness.Resources().files, 0u);
    ma_decoder decoder{};
    ASSERT_EQ(ma_decoder_init_file(path.c_str(), nullptr, &decoder), MA_SUCCESS);
    EXPECT_EQ(decoder.outputChannels, 2u);
    EXPECT_EQ(decoder.outputSampleRate, kRate);
    EXPECT_EQ(decoder.outputFormat, ma_format_f32);
    std::vector<float> decoded(mix.size());
    ma_uint64 read = 0;
    if (decoder.outputChannels == 2 && decoder.outputFormat == ma_format_f32) {
        EXPECT_EQ(ma_decoder_read_pcm_frames(&decoder, decoded.data(), mix.size() / 2, &read),
                  MA_SUCCESS);
    }
    ma_decoder_uninit(&decoder);
    EXPECT_EQ(read, mix.size() / 2);
    EXPECT_EQ(decoded, mix);
    ASSERT_TRUE(harness.Load(manifest));
    ASSERT_TRUE(harness.Manager().PlayOneShot2D("tone", BusId::Ui));
    for (std::size_t offset = 0; offset < mix.size(); offset += block.size()) {
        ASSERT_EQ(harness.Pull(block), kFrames);
        EXPECT_TRUE(std::ranges::equal(block, std::span(mix).subspan(offset, block.size())));
    }
}

TEST_F(HeadlessAudioTest, NonFiniteSamplesBecomeSilenceWithoutPoisoningTheNextEcho) {
    constexpr auto infinity = std::numeric_limits<float>::infinity();
    constexpr auto invalid =
        std::array{std::numeric_limits<float>::quiet_NaN(), infinity, -infinity};
    std::vector<float> samples(2 * 24 * kFrames, 0.25f);
    auto silenced = samples;
    for (std::size_t i = 0; i < 5 * kFrames; ++i) {
        samples[2 * i] = invalid[i % invalid.size()];
        silenced[2 * i] = 0.0f;
    }
    ASSERT_TRUE(WriteFixture(root + "invalid.wav", samples, kRate, 2));
    ASSERT_TRUE(WriteFixture(root + "impulse.wav", silenced, kRate, 2));
    for (const auto bus : {BusId::Master, BusId::Ambient}) {
        SCOPED_TRACE(static_cast<int>(bus));
        const auto render = [&](const char* event, std::vector<Block>& blocks) {
            ASSERT_TRUE(harness.Load(manifest));
            auto& manager = harness.Manager();
            if (bus == BusId::Ambient)
                manager.SetGlobalReverb(0.5f, 1.0f, 1.2f);
            ASSERT_TRUE(manager.PlayOneShot2D(event, bus));
            for (int index = 0; index < 17; ++index) {
                ASSERT_EQ(harness.Pull(block), kFrames);
                blocks.push_back(block);
            }
        };
        std::vector<Block> actual;
        std::vector<Block> expected;
        ASSERT_NO_FATAL_FAILURE(render("invalid", actual));
        ASSERT_NO_FATAL_FAILURE(render("impulse", expected));
        // The room and the mix must hear the bad samples as plain silence, now and later.
        for (std::size_t index = 0; index < actual.size(); ++index) {
            ASSERT_TRUE(
                std::ranges::all_of(actual[index], [](float x) { return std::isfinite(x); }));
            ASSERT_EQ(actual[index], expected[index]) << "block " << index;
        }
        if (bus == BusId::Master) {
            ASSERT_EQ(actual[2][200], 0.0f);
            ASSERT_EQ(actual[2][201], 0.25f);
            ASSERT_EQ(actual[12][200], 0.25f);
        }
    }
}

TEST_F(HeadlessAudioTest, ShutdownRejectsAnUnclosedMusicStreamUntilItsFileIsReleased) {
    ASSERT_TRUE(harness.Load(manifest));
    auto& manager = harness.Manager();
    manager.SetGlobalReverb(0.5f, 1.0f, 1.0f);
    manager.PlayMusic("track");
    ASSERT_NO_FATAL_FAILURE(PullBlocks(2));
    const auto live = harness.Resources();
    EXPECT_EQ(live.voices, 1u);
    EXPECT_EQ(live.nodes, 7u);
    ASSERT_EQ(live.files, 1u);
    EXPECT_GT(live.allocations, 0u);
    EXPECT_FALSE(live.Empty());

    // Fail the native close of the one streaming decoder. The worker can hand the
    // real file back to us only during teardown, through the harness's tracked VFS.
    auto& files = Luminumbra::Client::HeadlessAudioHarnessTestPeer::Files(harness);
    static std::atomic<ma_vfs_file> retained{nullptr};
    const auto native_close = files.original.onClose;
    files.original.onClose = [](ma_vfs*, ma_vfs_file file) {
        retained.store(file);
        return MA_IO_ERROR;
    };
    EXPECT_FALSE(harness.Shutdown());
    files.original.onClose = native_close;
    const auto stopped = harness.Resources();
    EXPECT_EQ(stopped.voices, 0u);
    EXPECT_EQ(stopped.nodes, 0u);
    EXPECT_EQ(stopped.allocations, 0u);
    EXPECT_EQ(stopped.spatial_sources, 0u);
    EXPECT_EQ(stopped.files, 1u);
    EXPECT_FALSE(stopped.Empty());

    const auto file = retained.exchange(nullptr);
    ASSERT_NE(file, nullptr);
    ASSERT_EQ(ma_vfs_close(&files, file), MA_SUCCESS);
    ASSERT_TRUE(harness.Shutdown());
    const auto drained = harness.Resources();
    EXPECT_TRUE(drained.Empty());
    // Seed each leak independently so no one counter can mask a missing check.
    using Resources = Luminumbra::Client::AudioGraphResources;
    for (auto member : {&Resources::voices,
                        &Resources::nodes,
                        &Resources::files,
                        &Resources::allocations,
                        &Resources::spatial_sources}) {
        auto leaked = drained;
        leaked.*member = 1;
        EXPECT_FALSE(leaked.Empty());
    }
    CheckStopped();
}

TEST_F(HeadlessAudioTest, AnAmbientBedCountsAsAVoiceWithItsOwnEnvelopeNode) {
    ASSERT_TRUE(harness.Load(manifest));
    const auto before = harness.Resources();
    harness.Manager().SetAmbientBedTarget("track", 1.0f);
    ASSERT_EQ(harness.Manager().AmbientBedCount(), 1u);
    const auto live = harness.Resources();
    EXPECT_EQ(live.voices, before.voices + 1);
    EXPECT_EQ(live.nodes, before.nodes + 2);
    ASSERT_TRUE(harness.Shutdown());
    CheckStopped();
}

TEST_F(HeadlessAudioTest, FailedReloadClosesTheStreamAndCanRecover) {
    ASSERT_TRUE(harness.Load(manifest));
    harness.Manager().PlayMusic("track");
    ASSERT_EQ(harness.Resources().files, 1u);
    ASSERT_FALSE(harness.Load("absent.json"));
    CheckStopped();

    ASSERT_TRUE(harness.Load(manifest));
    ASSERT_FALSE(harness.Manager().PlayOneShot2D("cue"));
    EXPECT_EQ(harness.Resources().voices, 0u);
    harness.Manager().PlayMusic("track");
    ASSERT_NO_FATAL_FAILURE(PullBlocks(2));
    EXPECT_NEAR(Amplitude(block, 0, 400), 0.5, 0.0001);
}

void HeadlessAudioTest::StartStormForSoak(bool master) {
    auto& manager = harness.Manager();
    const auto before = harness.Resources();
    // No reflecting surfaces here. One strike queues one delayed, filtered voice.
    const Luminumbra::Systems::StrikeEvent strike{.world_x = 343.0f, .magnitude = 1.0f};
    ASSERT_TRUE(manager.ScheduleThunder(strike, 0.0f, glm::vec3(0.0f), 0.0));
    ASSERT_EQ(harness.Resources().voices, before.voices + 1);
    ASSERT_EQ(harness.Resources().nodes, before.nodes + 2);
    Audio::SoundHandle wind_handle{};
    if (master) {
        auto* mixer = manager.Sounds();
        ASSERT_NE(mixer, nullptr);
        const auto wind = mixer->Library().Find("wind");
        if (!wind)
            FAIL() << "Missing wind event";
        wind_handle = mixer->Sustain(1, {.event = *wind});
        ASSERT_TRUE(wind_handle);
    }
    ASSERT_EQ(harness.Pull(block), kFrames);
    ASSERT_EQ(harness.Resources().voices, before.voices + (master ? 2u : 1u));
    ASSERT_EQ(harness.Resources().nodes, before.nodes + 2);
    if (master) {
        // Spatial wind publishes its scene on the first update and takes a render slot
        // on the second; require the live handle in Rendered() before reload or shutdown.
        ASSERT_EQ(harness.Pull(block), kFrames);
        const auto* mixer = manager.Sounds();
        ASSERT_NE(mixer, nullptr);
        ASSERT_TRUE(std::ranges::any_of(
            mixer->Rendered(), [&](const auto& voice) { return voice.handle == wind_handle; }));
        ASSERT_EQ(harness.Resources().voices, before.voices + 2u);
        ASSERT_EQ(harness.Resources().nodes, before.nodes + 2);
    }
}

void HeadlessAudioTest::RunReloadSoakCycle(bool master, std::size_t base_nodes) {
    const auto load = [&] {
        return master ? harness.LoadWithMaster(manifest) : harness.Load(manifest);
    };
    auto& manager = harness.Manager();
    ASSERT_TRUE(load());
    manager.SetEnvironment({});
    manager.SetGlobalReverb(0.5f, 0.5f, 1.2f);
    manager.PlayMusic("track");
    ASSERT_TRUE(manager.PlayOneShot2D("tone", BusId::Ambient));
    AudioEventHandle handle{};
    ASSERT_TRUE(manager.PlayEvent("spatial", handle));
    ASSERT_EQ(harness.Resources().voices, 3u);
    ASSERT_EQ(harness.Resources().nodes, base_nodes + 4);
    ASSERT_EQ(harness.Resources().spatial_sources, 1u);
    ASSERT_NO_FATAL_FAILURE(PullBlocks(2));
    ASSERT_TRUE(manager.StopEvent(handle));
    EXPECT_FALSE(manager.StopEvent(handle));
    EXPECT_EQ(harness.Resources().voices, 2u);
    EXPECT_EQ(harness.Resources().nodes, base_nodes + 2);
    ASSERT_NO_FATAL_FAILURE(StartStormForSoak(master));

    // Replace a running graph with a pending room tail and an open music stream.
    ASSERT_TRUE(load());
    EXPECT_EQ(harness.Resources().voices, 0u);
    EXPECT_EQ(harness.Resources().nodes, base_nodes);
    EXPECT_EQ(harness.Resources().files, 0u);
    manager.PlayMusic("track");
    ASSERT_EQ(harness.Resources().files, 1u);
    ASSERT_EQ(harness.Pull(block), kFrames);
    if (master) {
        const auto lookahead = std::span(block).first<2 * Audio::TruePeakLimiter::kLatencyFrames>();
        EXPECT_TRUE(std::ranges::all_of(lookahead, [](float x) { return x == 0.0f; }));
    }
    ASSERT_EQ(harness.Pull(block), kFrames);
    EXPECT_NEAR(Amplitude(block, 0, 400), 0.5, 0.0001);
    ASSERT_TRUE(manager.PlayEvent("spatial", handle));
    ASSERT_TRUE(manager.PlayOneShot2D("tone", BusId::Events));
    ASSERT_NO_FATAL_FAILURE(StartStormForSoak(master));
    ASSERT_TRUE(harness.Shutdown());
    CheckStopped();
    EXPECT_TRUE(harness.Shutdown());
}

void HeadlessAudioTest::ReloadAndCancelSoak(bool master) {
    constexpr int cycles = 32;
    const auto base_nodes = master ? 7u : 6u;
    for (int cycle = 0; cycle < cycles; ++cycle) {
        SCOPED_TRACE(cycle);
        ASSERT_NO_FATAL_FAILURE(RunReloadSoakCycle(master, base_nodes));
    }
}

TEST_F(HeadlessAudioTest, ReloadAndCancelSoakDrainsActiveDecodersAndSpatialNodes) {
    ReloadAndCancelSoak(false);
}

TEST_F(HeadlessAudioTest, ReloadAndCancelSoakDrainsMixerAndPendingThunder) {
    std::filesystem::create_directories(root + "data/audio");
    std::ofstream events(root + "data/audio/sound_events.json");
    events << R"({"schema":"luminumbra.sound_events.v1","events":{
        "wind":{"role":"wind","layers":[
            {"synth":{"kind":"noise","low_hz":100,"high_hz":2000}}]}
    }})";
    events.close();
    ASSERT_TRUE(events.good());
    ReloadAndCancelSoak(true);
}

TEST_F(HeadlessAudioTest, MasterReloadRepeatsSynthesizedOutput) {
    std::filesystem::create_directories(root + "data/audio");
    std::ofstream events(root + "data/audio/sound_events.json");
    events << R"({"schema":"luminumbra.sound_events.v1","events":{
        "wind":{"role":"wind","layers":[
            {"synth":{"kind":"noise","low_hz":100,"high_hz":2000}}]}
    }})";
    events.close();
    ASSERT_TRUE(events.good());

    const auto render = [&](std::vector<Block>& out) {
        ASSERT_TRUE(harness.LoadWithMaster(manifest));
        auto* mixer = harness.Manager().Sounds();
        ASSERT_NE(mixer, nullptr);
        const auto wind = mixer->Library().Find("wind");
        if (!wind)
            FAIL() << "Missing wind event";
        const auto wind_handle = mixer->Sustain(1, {.event = *wind});
        ASSERT_TRUE(wind_handle);
        out.clear();
        for (int i = 0; i < 6; ++i) {
            ASSERT_EQ(harness.Pull(block), kFrames);
            out.push_back(block);
        }
        ASSERT_TRUE(std::ranges::any_of(
            mixer->Rendered(), [&](const auto& voice) { return voice.handle == wind_handle; }));
    };

    std::vector<Block> first;
    std::vector<Block> second;
    ASSERT_NO_FATAL_FAILURE(render(first));
    double energy = 0.0;
    for (const auto& chunk : first) {
        for (const float sample : chunk)
            energy += static_cast<double>(sample) * sample;
    }
    EXPECT_GT(energy, 1e-4);

    ASSERT_NO_FATAL_FAILURE(render(second));
    EXPECT_EQ(second, first);
    ASSERT_TRUE(harness.Shutdown());
    CheckStopped();
}

TEST_F(HeadlessAudioTest, FileBackedMixerLayerUsesTrackedVfsAndCleanlyDrains) {
    std::filesystem::create_directories(root + "data/audio");
    std::ofstream events(root + "data/audio/sound_events.json");
    events << R"({"schema":"luminumbra.sound_events.v1","events":{
        "chime":{"role":"interface","layers":[{"clips":["tone.wav"]}]}
    }})";
    events.close();
    ASSERT_TRUE(events.good());

    auto& files = Luminumbra::Client::HeadlessAudioHarnessTestPeer::Files(harness);
    const auto render = [&](std::vector<Block>& out) {
        ASSERT_TRUE(harness.LoadWithMaster(manifest));
        auto* mixer = harness.Manager().Sounds();
        ASSERT_NE(mixer, nullptr);
        mixer->Clips().Wait();
        EXPECT_EQ(mixer->Clips().StateOf(0), Audio::SoundClipStore::State::Ready);
        // The clip decoder must open and close tone.wav through the harness VFS.
        EXPECT_EQ(files.opens.load(), 1u);
        EXPECT_EQ(harness.Resources().files, 0u);
        const auto chime = mixer->Library().Find("chime");
        if (!chime)
            FAIL() << "Missing chime event";
        const auto handle = mixer->Play({.event = *chime});
        ASSERT_TRUE(handle);
        out.clear();
        for (int i = 0; i < 4; ++i) {
            ASSERT_EQ(harness.Pull(block), kFrames);
            out.push_back(block);
        }
        ASSERT_TRUE(std::ranges::any_of(mixer->Rendered(), [&](const auto& voice) {
            return voice.handle == handle && voice.clip == 0u;
        }));
    };

    std::vector<Block> first;
    std::vector<Block> second;
    ASSERT_NO_FATAL_FAILURE(render(first));
    EXPECT_GT(Amplitude(first.back(), 0, 400), 0.01);
    EXPECT_LT(Amplitude(first.back(), 0, 700), 0.002);
    EXPECT_LT(Amplitude(first.back(), 1, 400), 0.002);
    EXPECT_GT(Amplitude(first.back(), 1, 700), 0.005);

    ASSERT_NO_FATAL_FAILURE(render(second));
    EXPECT_EQ(second, first);
    ASSERT_TRUE(harness.Shutdown());
    CheckStopped();
}
} // namespace
