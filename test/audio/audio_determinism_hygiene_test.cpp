// Audio callback allocation/lock probe and audio-agnostic simulation determinism tests.
//
// Proves two invariants without opening hardware audio devices or a GL context:
//   1. Steady-state audio mix/DSP callbacks perform zero heap allocations and zero
//      lock acquisitions, while the probe fails loudly against deliberately
//      allocating or locking callback test doubles.
//   2. Authoritative simulation and world-state digests are bit-identical across
//      audio enabled, audio disabled, and null-backend modes, proving audio reads
//      simulation state read-only and never mutates authority state.

#include "../support/ActiveRegionAcceptanceWorld.h"
#include "../support/AllocationScope.h"
#include "../support/UniqueTempPath.h"

#include "audio/EnvironmentalAudioSystem.h"
#include "audio/MiniaudioManager.h"
#include "audio/MixerModel.h"
#include "audio/NullAudioManager.h"
#include "luminumbra_common/persistence/WorldSaveService.h"
#include "luminumbra_common/world/BiomeTable.h"

#include <glm/vec3.hpp>
#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <new>
#ifdef LUMINUMBRA_WRAP_PTHREAD
#include <pthread.h>
#endif
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;

constexpr ma_uint32 kSampleRate = Luminumbra::Client::MiniaudioManager::kSampleRate;
constexpr ma_uint32 kPeriodFrames = Luminumbra::Client::MiniaudioManager::kPeriodFrames;
using StereoFrameBlock = std::array<float, 2u * kPeriodFrames>;

// Thread-local lock acquisition detector matching AllocationScope's RAII contract.
struct LockProbeState {
    bool enabled = false;
    std::size_t acquisitions = 0;
};

LockProbeState& CurrentLockProbe() noexcept {
    static thread_local LockProbeState state;
    return state;
}

void RecordLockAcquisition() noexcept {
    auto& state = CurrentLockProbe();
    if (state.enabled) {
        ++state.acquisitions;
    }
}

#ifdef LUMINUMBRA_WRAP_PTHREAD
} // namespace

// Observe direct pthread calls from linked objects, including ordinary
// std::mutex use in the DSP, in addition to the portable tracked double.
extern "C" int __real_pthread_mutex_lock(pthread_mutex_t*);
extern "C" int __real_pthread_mutex_trylock(pthread_mutex_t*);
extern "C" int __wrap_pthread_mutex_lock(pthread_mutex_t* mutex) {
    RecordLockAcquisition();
    return __real_pthread_mutex_lock(mutex);
}
extern "C" int __wrap_pthread_mutex_trylock(pthread_mutex_t* mutex) {
    RecordLockAcquisition();
    return __real_pthread_mutex_trylock(mutex);
}

namespace {
#endif

class LockProbeScope {
public:
    LockProbeScope() noexcept {
        CurrentLockProbe() = {true, 0};
    }
    ~LockProbeScope() {
        CurrentLockProbe().enabled = false;
    }
    LockProbeScope(const LockProbeScope&) = delete;
    LockProbeScope& operator=(const LockProbeScope&) = delete;

    [[nodiscard]] std::size_t acquisitions() const noexcept {
        return CurrentLockProbe().acquisitions;
    }
};

// BasicLockable mutex double that reports every lock acquisition to LockProbeScope.
class TrackedMutex {
public:
    void lock() {
#ifdef LUMINUMBRA_WRAP_PTHREAD
        pthread_mutex_lock(mutex_.native_handle());
#else
        RecordLockAcquisition();
        mutex_.lock();
#endif
    }
    bool try_lock() {
#ifdef LUMINUMBRA_WRAP_PTHREAD
        return pthread_mutex_trylock(mutex_.native_handle()) == 0;
#else
        RecordLockAcquisition();
        return mutex_.try_lock();
#endif
    }
    void unlock() {
#ifdef LUMINUMBRA_WRAP_PTHREAD
        pthread_mutex_unlock(mutex_.native_handle());
#else
        mutex_.unlock();
#endif
    }

private:
    std::mutex mutex_;
};

struct CallbackHygieneCounts {
    std::size_t allocations = 0;
    std::size_t lock_acquisitions = 0;
};

class CallbackHygieneProbe {
public:
    CallbackHygieneProbe() = default;
    CallbackHygieneProbe(const CallbackHygieneProbe&) = delete;
    CallbackHygieneProbe& operator=(const CallbackHygieneProbe&) = delete;

    [[nodiscard]] CallbackHygieneCounts counts() const noexcept {
        return {.allocations = allocation_scope_.calls(),
                .lock_acquisitions = lock_scope_.acquisitions()};
    }

private:
    Luminumbra::TestSupport::AllocationScope allocation_scope_;
    LockProbeScope lock_scope_;
};

void WriteU16LE(std::ofstream& out, std::uint16_t value) {
    const std::array<char, 2> bytes = {static_cast<char>(value & 0xFFu),
                                       static_cast<char>((value >> 8u) & 0xFFu)};
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

void WriteU32LE(std::ofstream& out, std::uint32_t value) {
    const std::array<char, 4> bytes = {static_cast<char>(value & 0xFFu),
                                       static_cast<char>((value >> 8u) & 0xFFu),
                                       static_cast<char>((value >> 16u) & 0xFFu),
                                       static_cast<char>((value >> 24u) & 0xFFu)};
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

bool WriteSyntheticToneWav(const fs::path& wav_path, std::uint32_t frame_count) {
    constexpr std::uint16_t kChannels = 1;
    constexpr std::uint16_t kBitsPerSample = 16;
    constexpr std::uint16_t kBlockAlign = kChannels * (kBitsPerSample / 8u);
    constexpr std::uint32_t kByteRate = kSampleRate * kBlockAlign;
    const std::uint32_t data_bytes = frame_count * kBlockAlign;
    const std::uint32_t riff_bytes = 36u + data_bytes;

    std::ofstream out(wav_path, std::ios::binary);
    if (!out.is_open()) {
        return false;
    }
    out.write("RIFF", 4);
    WriteU32LE(out, riff_bytes);
    out.write("WAVE", 4);
    out.write("fmt ", 4);
    WriteU32LE(out, 16u);
    WriteU16LE(out, 1u);
    WriteU16LE(out, kChannels);
    WriteU32LE(out, kSampleRate);
    WriteU32LE(out, kByteRate);
    WriteU16LE(out, kBlockAlign);
    WriteU16LE(out, kBitsPerSample);
    out.write("data", 4);
    WriteU32LE(out, data_bytes);

    constexpr float kTwoPi = 6.2831853071795864769f;
    constexpr float kFrequencyHz = 440.0f;
    constexpr float kAmplitude = 2048.0f;
    for (std::uint32_t i = 0; i < frame_count; ++i) {
        const float phase =
            kTwoPi * kFrequencyHz * static_cast<float>(i) / static_cast<float>(kSampleRate);
        const auto sample = static_cast<std::int16_t>(std::sin(phase) * kAmplitude);
        WriteU16LE(out, static_cast<std::uint16_t>(sample));
    }
    return out.good();
}

bool WriteSyntheticBank(const fs::path& bank_path, const std::string& wav_filename) {
    const nlohmann::json files = nlohmann::json::array({wav_filename});
    const nlohmann::json bank = {{"bank_id", "synthetic_determinism_fixture"},
                                 {"streaming", false},
                                 {"events",
                                  {{"ambient_bed",
                                    {{"files", files},
                                     {"volume", 0.5f},
                                     {"pitch_variation", 0.0f},
                                     {"looping", true},
                                     {"is_2d", false},
                                     {"min_distance", 1.0f},
                                     {"max_distance", 64.0f}}},
                                   {"spatial_sfx",
                                    {{"files", files},
                                     {"volume", 0.6f},
                                     {"pitch_variation", 0.0f},
                                     {"looping", true},
                                     {"is_2d", false},
                                     {"min_distance", 1.0f},
                                     {"max_distance", 64.0f}}},
                                   {"event_cue",
                                    {{"files", files},
                                     {"volume", 0.7f},
                                     {"pitch_variation", 0.0f},
                                     {"looping", false},
                                     {"is_2d", false},
                                     {"min_distance", 1.0f},
                                     {"max_distance", 64.0f}}},
                                   {"ui_ping",
                                    {{"files", files},
                                     {"volume", 0.4f},
                                     {"pitch_variation", 0.0f},
                                     {"looping", false},
                                     {"is_2d", true}}}}}};

    std::ofstream out(bank_path);
    if (!out.is_open()) {
        return false;
    }
    out << bank.dump(2);
    return out.good();
}

float StereoEnergy(const StereoFrameBlock& output) {
    float total = 0.0f;
    for (const float sample : output) {
        total += sample * sample;
    }
    return total;
}

bool AllFinite(const StereoFrameBlock& output) {
    return std::all_of(
        output.begin(), output.end(), [](float sample) { return std::isfinite(sample); });
}

struct SimulationDigestTrace {
    std::vector<std::string> authority_composites;
    std::vector<std::string> world_hashes;
    std::vector<nlohmann::json> sub_hashes;
    float rendered_audio_energy = 0.0f;
};

class NullBackendAudioFixture : public ::testing::Test {
protected:
    Luminumbra::TestSupport::ScopedTempFile bank_file_{"audio-hygiene-", ".bank.json"};
    Luminumbra::Client::MiniaudioManager manager_{bank_file_.Path().parent_path().generic_string() +
                                                  "/"};
    inline static ma_context context_{};
    inline static ma_device* device_ = nullptr;
    inline static ma_uint64 produced_frames_ = 0;
    inline static bool inject_allocation_ = false;
    inline static bool inject_lock_ = false;
    inline static TrackedMutex callback_double_mutex_{};
    bool context_initialized_ = false;

    static ma_result InitializeNullEngine(const ma_engine_config* incoming, ma_engine* engine) {
        if (!incoming || incoming->channels != 2u || incoming->sampleRate != kSampleRate ||
            incoming->periodSizeInFrames != kPeriodFrames) {
            return MA_INVALID_ARGS;
        }
        ma_engine_config config = *incoming;
        config.pContext = &context_;
        config.noAutoStart = MA_TRUE;
        config.allocationCallbacks = {nullptr,
                                      [](std::size_t size, void*) {
                                          Luminumbra::TestSupport::RecordAllocation();
                                          return std::malloc(size);
                                      },
                                      [](void* ptr, std::size_t size, void*) {
                                          Luminumbra::TestSupport::RecordAllocation();
                                          return std::realloc(ptr, size);
                                      },
                                      [](void* ptr, void*) {
                                          std::free(ptr);
                                      }};
        config.pProcessUserData = engine;
        config.onProcess = [](void* user_data, float*, ma_uint64 frame_count) {
            produced_frames_ += frame_count;
            if (inject_allocation_) {
                auto* hooks = &static_cast<ma_engine*>(user_data)->allocationCallbacks;
                ma_free(ma_malloc(32u, hooks), hooks);
                ::operator delete(::operator new(32u));
            }
            if (inject_lock_) {
                const std::lock_guard<TrackedMutex> guard(callback_double_mutex_);
            }
        };
        const ma_result result = ma_engine_init(&config, engine);
        if (result == MA_SUCCESS) {
            device_ = ma_engine_get_device(engine);
        }
        return result;
    }

    void SetUp() override {
        device_ = nullptr;
        produced_frames_ = 0;
        inject_allocation_ = false;
        inject_lock_ = false;

        const ma_backend backend = ma_backend_null;
        ASSERT_EQ(ma_context_init(&backend, 1u, nullptr, &context_), MA_SUCCESS);
        context_initialized_ = true;

        const fs::path wav_path = bank_file_.Path().parent_path() / "synthetic_tone.wav";
        ASSERT_TRUE(WriteSyntheticToneWav(wav_path, 4800u));
        ASSERT_TRUE(WriteSyntheticBank(bank_file_.Path(), "synthetic_tone.wav"));
        ASSERT_TRUE(manager_.Init(InitializeNullEngine));
        ASSERT_NE(device_, nullptr);
        ASSERT_EQ(device_->pContext->backend, ma_backend_null);
        ASSERT_EQ(device_->sampleRate, kSampleRate);
        ASSERT_TRUE(manager_.LoadBank(bank_file_.Path().filename().string()));
        manager_.SetListenerTransform(
            glm::vec3(0.0f), glm::vec3(0.0f, 0.0f, -1.0f), glm::vec3(0.0f, 1.0f, 0.0f));
    }

    void TearDown() override {
        inject_allocation_ = false;
        inject_lock_ = false;
        manager_.Shutdown();
        device_ = nullptr;
        if (context_initialized_) {
            ma_context_uninit(&context_);
            context_initialized_ = false;
        }
    }

    struct CallbackResult {
        StereoFrameBlock samples{};
        CallbackHygieneCounts hygiene{};
    };

    CallbackResult RenderCallback(bool trigger_allocation, bool trigger_lock) {
        CallbackResult result;
        result.samples.fill(std::numeric_limits<float>::quiet_NaN());
        produced_frames_ = 0;
        inject_allocation_ = trigger_allocation;
        inject_lock_ = trigger_lock;
        {
            const CallbackHygieneProbe probe;
            device_->onData(device_, result.samples.data(), nullptr, kPeriodFrames);
            result.hygiene = probe.counts();
        }
        inject_allocation_ = false;
        inject_lock_ = false;
        EXPECT_EQ(produced_frames_, kPeriodFrames) << "callback underrun";
        EXPECT_TRUE(AllFinite(result.samples)) << "non-finite stereo sample in callback output";
        return result;
    }

    // Preserve the shipping bank gains. Constant stereo markers isolate each bed's
    // envelope, including callback boundaries and wraps of the short synthetic clips.
    void LoadWeatherBank() {
        std::ifstream input(fs::path(LUMINUMBRA_SOURCE_ROOT) / "data/audio/sfx_main.bank.json");
        ASSERT_TRUE(input);
        const auto manifest = nlohmann::json::parse(input);
        nlohmann::json weather;
        const auto root = bank_file_.Path().parent_path();
        for (std::size_t channel = 0; channel < 2; ++channel) {
            const std::string id = channel == 0 ? "ambient_wind" : "ambient_rain";
            const auto filename = id + ".wav";
            auto& event = weather["events"][id];
            event = manifest.at("events").at(id);
            event["files"] = {filename};
            auto format =
                ma_encoder_config_init(ma_encoding_format_wav, ma_format_s16, 2, kSampleRate);
            ma_encoder encoder{};
            const auto path = (root / filename).string();
            ASSERT_EQ(ma_encoder_init_file(path.c_str(), &format, &encoder), MA_SUCCESS);
            std::array<ma_int16, 9600> samples{};
            for (auto i = channel; i < samples.size(); i += 2)
                samples[i] = 8192;
            const auto written =
                ma_encoder_write_pcm_frames(&encoder, samples.data(), samples.size() / 2, nullptr);
            ma_encoder_uninit(&encoder);
            ASSERT_EQ(written, MA_SUCCESS);
        }
        std::ofstream(root / "weather.bank.json") << weather;
        ASSERT_TRUE(manager_.LoadBank("weather.bank.json"));
    }

    void RunDeterministicSimulation(Luminumbra::Client::IAudioManager* audio,
                                    bool render_enabled_mix,
                                    bool inject_authority_mutation,
                                    SimulationDigestTrace& out_trace) {
        Luminumbra::TestSupport::ActiveRegionAcceptanceWorld fixture(1u);
        Luminumbra::world::GameSession session;
        fixture.Configure(session);
        fixture.AdoptAuthority(session);

        if (audio != nullptr && audio->IsPlaybackEnabled()) {
            audio->PlayAmbientLoop("ambient_bed", glm::vec3(256.0f, 0.0f, 255.0f), 32.0f);
        }

        Luminumbra::Client::EnvironmentalAudioSystem environment(
            dynamic_cast<Luminumbra::Client::MiniaudioManager*>(audio));
        constexpr std::size_t kTicks = 12u;
        for (std::size_t tick = 0; tick < kTicks; ++tick) {
            const glm::vec3 listener(256.0f + static_cast<float>(tick), 0.0f, 256.0f);
            session.SetLocalPlayerSimulationPosition(listener, true);
            if (inject_authority_mutation && tick == 0u) {
                ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);
            }
            ASSERT_EQ(session.TickSimulation(session.GetSimulationClock().fixed_dt()), 1u);

            if (audio != nullptr) {
                environment.Update(listener, 1.f / 30.f);
                environment.UpdateAtmosphere({6, 0, 0}, tick < 6 ? 0.f : .75f, 0.f);
                audio->SetListenerTransform(
                    listener, glm::vec3(0.0f, 0.0f, -1.0f), glm::vec3(0.0f, 1.0f, 0.0f));
                audio->SetBusVolume(Luminumbra::Client::BusId::Ambient, 0.85f);
                if (tick % 3u == 0u) {
                    EXPECT_TRUE(audio->PlayOneShot("event_cue",
                                                   listener + glm::vec3(1.0f, 0.0f, 0.0f),
                                                   Luminumbra::Client::BusId::Events));
                }
                if (tick % 4u == 0u) {
                    EXPECT_TRUE(
                        audio->PlayOneShot2D("ui_ping", Luminumbra::Client::BusId::Ui, 0.5f));
                }
                audio->Update();
                if (render_enabled_mix && audio->IsPlaybackEnabled()) {
                    const CallbackResult block = RenderCallback(false, false);
                    EXPECT_EQ(block.hygiene.allocations, 0u);
                    EXPECT_EQ(block.hygiene.lock_acquisitions, 0u);
                    out_trace.rendered_audio_energy += StereoEnergy(block.samples);
                }
            }

            const auto authority = session.CaptureAuthorityHashes();
            if (!authority.capture.has_value()) {
                if (inject_authority_mutation) {
                    out_trace.authority_composites.push_back("faulted");
                    out_trace.world_hashes.push_back(
                        Luminumbra::TestSupport::SessionWorldHash(session));
                    out_trace.sub_hashes.push_back(
                        Luminumbra::TestSupport::SessionWorldSubHashes(session));
                    return;
                }
                ADD_FAILURE() << "missing authority hash capture at tick " << tick;
                return;
            }
            const std::string& composite = authority.capture->composite;
            ASSERT_FALSE(composite.empty());
            out_trace.authority_composites.push_back(composite);
            out_trace.world_hashes.push_back(Luminumbra::TestSupport::SessionWorldHash(session));
            out_trace.sub_hashes.push_back(Luminumbra::TestSupport::SessionWorldSubHashes(session));
        }

        if (audio != nullptr) {
            audio->StopAmbientLoop("ambient_bed");
        }
    }
};

// Uses only the original atmosphere API so a disabled rain path fails on actual output.
TEST_F(NullBackendAudioFixture, StormWithoutLocalPrecipitationRendersRain) {
    ASSERT_NO_FATAL_FAILURE(LoadWeatherBank());
    Luminumbra::Client::EnvironmentalAudioSystem weather(&manager_);
    weather.ApplyBiomeReverb("open", 0.f, 1.f, 0.f);
    weather.UpdateAtmosphere({}, 0.f, 1.f);
    weather.Update({}, .1f);
    ASSERT_TRUE(weather.CurrentAtmosphere().rain.present);
    for (int block = 0; block < 25; ++block)
        RenderCallback(false, false);
    const auto mix = RenderCallback(false, false);
    EXPECT_GT(mix.samples.back(), .1f);
}

TEST_F(NullBackendAudioFixture, WeatherTimelineRampsBothBedsAndRetiresAtSilence) {
    ASSERT_NO_FATAL_FAILURE(LoadWeatherBank());
    using Luminumbra::Client::EnvironmentalAudioSystem;
    EnvironmentalAudioSystem live(&manager_);
    EnvironmentalAudioSystem muted(nullptr);
    std::array<float, 2> previous{};
    std::array<float, 2> start{};

    // Isolate the direct signal from the delayed reflections. Each full transition
    // is 250 ms at 48 kHz. Check both channels across every block boundary.
    const auto render = [&](float wind, float rain, int blocks = 25) {
        manager_.SetGlobalReverb(0.f, 1.f, 0.f);
        const std::array<float, 2> target{wind * .05f, rain * .1375f};
        int elapsed = 0;
        for (int block = 0; block < blocks; ++block) {
            const auto result = RenderCallback(false, false);
            ASSERT_EQ(result.hygiene.allocations, 0u);
            ASSERT_EQ(result.hygiene.lock_acquisitions, 0u);
            for (std::size_t i = 0; i < result.samples.size(); i += 2) {
                const float t = static_cast<float>(++elapsed) / 12000.f;
                for (std::size_t ch = 0; ch < 2; ++ch) {
                    const float actual = result.samples[i + ch];
                    const float delta = actual - previous[ch];
                    previous[ch] = actual;
                    // Allow a few frames of group resampler latency on the dry path.
                    ASSERT_NEAR(actual, start[ch] + (target[ch] - start[ch]) * t, .0001f)
                        << "channel " << ch << " frame " << elapsed;
                    ASSERT_LE(std::abs(delta), .000012f);
                    if (elapsed <= 8)
                        continue; // The bus can still be draining the previous ramp.
                    if (target[ch] >= start[ch]) {
                        ASSERT_GE(delta, -1e-7f);
                    } else {
                        ASSERT_LE(delta, 1e-7f);
                    }
                }
            }
            manager_.Update();
            ASSERT_LE(manager_.AmbientBedCount(), 2u);
        }
        for (std::size_t ch = 0; ch < 2; ++ch)
            start[ch] += (target[ch] - start[ch]) * (static_cast<float>(blocks) / 25.f);
    };
    const auto sample = [&](float speed, float precip, float storm) {
        for (auto* system : {&live, &muted}) {
            system->UpdateAtmosphere({0.f, 0.f, speed}, precip, storm);
            const auto count = system->CurrentAtmosphere().apply_count;
            system->UpdateAtmosphere({0.f, 0.f, speed}, precip, storm);
            EXPECT_EQ(system->CurrentAtmosphere().apply_count, count);
        }
        EXPECT_EQ(live.CurrentAtmosphere().apply_count, muted.CurrentAtmosphere().apply_count);
        EXPECT_EQ(live.CurrentAtmosphere().rain.present, muted.CurrentAtmosphere().rain.present);
        EXPECT_EQ(live.CurrentAtmosphere().wind.volume, muted.CurrentAtmosphere().wind.volume);
        EXPECT_EQ(live.CurrentAtmosphere().rain.volume, muted.CurrentAtmosphere().rain.volume);
    };

    sample(6, 0, 0);
    ASSERT_EQ(manager_.AmbientBedCount(), 1u);
    ASSERT_NO_FATAL_FAILURE(render(.5f, 0));
    sample(6, .18f, 0);
    EXPECT_FALSE(muted.CurrentAtmosphere().rain.present);
    ASSERT_EQ(manager_.AmbientBedCount(), 1u);
    sample(3, .6f, 0);
    ASSERT_EQ(manager_.AmbientBedCount(), 2u);
    ASSERT_NO_FATAL_FAILURE(render(.25f, .6f));
    sample(3, .08f, 0);
    EXPECT_TRUE(muted.CurrentAtmosphere().rain.present);
    ASSERT_NO_FATAL_FAILURE(render(.25f, .08f));
    sample(18, .3f, 1);
    ASSERT_NO_FATAL_FAILURE(render(1, 1));
    sample(0, 0, 0);
    ASSERT_EQ(manager_.AmbientBedCount(), 2u);
    ASSERT_NO_FATAL_FAILURE(render(.04f, 0));
    ASSERT_EQ(manager_.AmbientBedCount(), 1u);

    // Reverse a release mid-ramp without restarting or jumping to either endpoint.
    sample(12, 1, 0);
    ASSERT_NO_FATAL_FAILURE(render(1, 1));
    sample(0, 0, 0);
    ASSERT_NO_FATAL_FAILURE(render(.04f, 0, 10));
    sample(3, 0, .9f);
    ASSERT_NO_FATAL_FAILURE(render(.25f, .9f));

    // Even a wet-to-wet teleport drains the old pair before the new world starts.
    for (auto* system : {&live, &muted}) {
        system->Update({}, .01f);
        system->Update({1, 0, 0}, .01f);
        EXPECT_TRUE(system->CurrentAtmosphere().applied);
        system->Update({101, 0, 0}, .01f);
        EXPECT_FALSE(system->CurrentAtmosphere().applied);
    }
    sample(9, .4f, 0);
    ASSERT_NO_FATAL_FAILURE(render(0, 0));
    ASSERT_EQ(manager_.AmbientBedCount(), 2u);
    ASSERT_NO_FATAL_FAILURE(render(.75f, .4f));
    for (auto* system : {&live, &muted}) {
        system->ResetAtmosphere();
        system->ResetAtmosphere();
        EXPECT_FALSE(system->CurrentAtmosphere().applied);
        EXPECT_EQ(system->CurrentAtmosphere().apply_count, 0u);
    }
    ASSERT_NO_FATAL_FAILURE(render(0, 0));
    EXPECT_EQ(manager_.AmbientBedCount(), 0u);
    RenderCallback(false, false);
    EXPECT_FLOAT_EQ(StereoEnergy(RenderCallback(false, false).samples), 0.f);
}

TEST_F(NullBackendAudioFixture, WeatherRestartsAfterReopenAndCancelsQueuedWorld) {
    ASSERT_NO_FATAL_FAILURE(LoadWeatherBank());
    Luminumbra::Client::EnvironmentalAudioSystem weather(&manager_);
    weather.UpdateWeatherConditions(.5f, {1, 0, 0}, true);
    ASSERT_EQ(manager_.AmbientBedCount(), 2u);
    EXPECT_GT(StereoEnergy(RenderCallback(false, false).samples), 0.f);
    manager_.SetBusVolume(Luminumbra::Client::BusId::Ambient, .5f);
    manager_.Shutdown();
    ASSERT_EQ(manager_.AmbientBedCount(), 0u);
    weather.Update({}, .1f);
    ASSERT_EQ(manager_.AmbientBedCount(), 0u);
    ASSERT_TRUE(manager_.Init(InitializeNullEngine));
    weather.Update({}, .1f);
    ASSERT_EQ(manager_.AmbientBedCount(), 2u);
    EXPECT_EQ(weather.CurrentAtmosphere().apply_count, 1u);
    const auto first = RenderCallback(false, false);
    EXPECT_GT(first.samples.back(), 0.f);
    EXPECT_LT(first.samples.back(), .003f);
    for (int i = 0; i < 25; ++i)
        RenderCallback(false, false);
    const auto steady = RenderCallback(false, false);
    EXPECT_GT(steady.samples.back(), .05f);
    EXPECT_LT(steady.samples.back(), .08f);

    weather.ResetAtmosphere();
    weather.UpdateAtmosphere({12, 0, 0}, 1, 1);
    weather.ResetAtmosphere();
    for (int i = 0; i < 26; ++i) {
        RenderCallback(false, false);
        manager_.Update();
    }
    EXPECT_EQ(manager_.AmbientBedCount(), 0u);
}

TEST_F(NullBackendAudioFixture, SteadyStateMixAndDspCallbacksHaveZeroAllocationsAndZeroLocks) {
    manager_.SetGlobalReverb(0.25f, 0.75f, 0.9f);
    manager_.PlayAmbientLoop("ambient_bed", glm::vec3(2.0f, 0.0f, -1.0f), 24.0f);
    Luminumbra::Common::AudioEventHandle spatial_handle = 0;
    ASSERT_TRUE(manager_.PlayEvent("spatial_sfx", spatial_handle));
    ASSERT_NE(spatial_handle, 0u);
    ASSERT_TRUE(manager_.SetEventPosition(spatial_handle, glm::vec3(-2.0f, 0.0f, -1.0f)));
    ASSERT_TRUE(manager_.PlayOneShot(
        "event_cue", glm::vec3(0.5f, 0.0f, -1.0f), Luminumbra::Client::BusId::Events));
    ASSERT_TRUE(manager_.PlayOneShot2D("ui_ping", Luminumbra::Client::BusId::Ui, 0.5f));

    constexpr int kSteadyStateBlocks = 32;
    float total_energy = 0.0f;
    for (int block_index = 0; block_index < kSteadyStateBlocks; ++block_index) {
        const CallbackResult result = RenderCallback(false, false);
        EXPECT_EQ(result.hygiene.allocations, 0u) << "allocation during block " << block_index;
        EXPECT_EQ(result.hygiene.lock_acquisitions, 0u) << "lock during block " << block_index;
        total_energy += StereoEnergy(result.samples);
    }
    EXPECT_GT(total_energy, 0.0f) << "steady-state mix produced silence";

    // Pure mixer/DSP envelope math must also remain allocation-free and lock-free.
    Luminumbra::Client::Audio::MixerDucker ducker;
    ducker.OnEventStart();
    float accumulated_gain = 0.0f;
    CallbackHygieneCounts math_counts{};
    {
        const CallbackHygieneProbe probe;
        for (int step = 0; step < 64; ++step) {
            if (step == 16) {
                ducker.OnEventEnd();
            }
            ducker.Advance(1.0f / 60.0f);
            accumulated_gain += Luminumbra::Client::MiniaudioManager::ComputeFinalVolume(
                0.8f, ducker.AmbientGain(), 0.9f, 0.25f);
        }
        math_counts = probe.counts();
    }
    EXPECT_GT(accumulated_gain, 0.0f);
    EXPECT_EQ(math_counts.allocations, 0u);
    EXPECT_EQ(math_counts.lock_acquisitions, 0u);
}

TEST_F(NullBackendAudioFixture, DiffuseRoomSweepRunsOneMinuteWithoutAllocationsOrLocks) {
    manager_.PlayAmbientLoop("ambient_bed", glm::vec3(1.0f, 0.0f, -1.0f), 16.0f);
    constexpr unsigned blocks = 60u * kSampleRate / kPeriodFrames;
    static_assert(blocks * kPeriodFrames == 60u * kSampleRate);
    double energy = 0.0;
    for (unsigned block = 0; block < blocks; ++block) {
        const float t = static_cast<float>(block % 200u) / 199.0f;
        const float seconds = 0.3f + 3.7f * t;
        manager_.SetGlobalReverb({.wet = t,
                                  .dry = 1.0f - t,
                                  .size = t,
                                  .damping = 1.0f - t,
                                  .rt60 = {seconds, 4.3f - seconds, seconds},
                                  .bypass = block % 500u < 10u});
        const auto result = RenderCallback(false, false);
        ASSERT_EQ(result.hygiene.allocations, 0u) << block;
        ASSERT_EQ(result.hygiene.lock_acquisitions, 0u) << block;
        energy += StereoEnergy(result.samples);
    }
    EXPECT_GT(energy, 0.0);

    // Silence the source while fully wet. A disconnected or bypassed effect
    // cannot supply the residual energy after the input buffers have drained.
    manager_.SetGlobalReverb(1.0f, 0.0f, 2.0f);
    for (int i = 0; i < 50; ++i)
        RenderCallback(false, false);
    manager_.StopAmbientLoop("ambient_bed");
    for (int i = 0; i < 4; ++i)
        RenderCallback(false, false);
    EXPECT_GT(StereoEnergy(RenderCallback(false, false).samples), 1.0e-10f);
}

TEST_F(NullBackendAudioFixture, ProbeFailsRedAgainstAllocatingCallbackTestDouble) {
    manager_.PlayAmbientLoop("ambient_bed", glm::vec3(1.0f, 0.0f, -1.0f), 16.0f);

    const CallbackResult red = RenderCallback(true, false);
    EXPECT_EQ(red.hygiene.allocations, 2u)
        << "probe must catch both miniaudio and C++ operator new allocations";
    EXPECT_EQ(red.hygiene.lock_acquisitions, 0u);

    const CallbackResult green = RenderCallback(false, false);
    EXPECT_EQ(green.hygiene.allocations, 0u);
    EXPECT_EQ(green.hygiene.lock_acquisitions, 0u);
}

TEST_F(NullBackendAudioFixture, ProbeFailsRedAgainstLockingCallbackTestDouble) {
    manager_.PlayAmbientLoop("ambient_bed", glm::vec3(1.0f, 0.0f, -1.0f), 16.0f);

    const CallbackResult red = RenderCallback(false, true);
    EXPECT_EQ(red.hygiene.allocations, 0u);
    EXPECT_EQ(red.hygiene.lock_acquisitions, 1u)
        << "probe must catch lock acquisitions inside audio callback";

    const CallbackResult combined_red = RenderCallback(true, true);
    EXPECT_EQ(combined_red.hygiene.allocations, 2u);
    EXPECT_EQ(combined_red.hygiene.lock_acquisitions, 1u);

    const CallbackResult green = RenderCallback(false, false);
    EXPECT_EQ(green.hygiene.allocations, 0u);
    EXPECT_EQ(green.hygiene.lock_acquisitions, 0u);
}

TEST_F(NullBackendAudioFixture, SimulationDigestIsBitIdenticalAcrossEnabledDisabledAndNullAudio) {
    const fs::path source_root(LUMINUMBRA_SOURCE_ROOT);
    const auto biomes =
        Luminumbra::World::BiomeTable::Load(source_root / "data/common/atlas_biomes.json");
    ASSERT_TRUE(biomes.ok());
    const auto& reverb = biomes.reverb_for(1u);
    manager_.SetGlobalReverb(reverb.wet, reverb.dry, reverb.decay);

    SimulationDigestTrace disabled_trace;
    ASSERT_NO_FATAL_FAILURE(RunDeterministicSimulation(nullptr, false, false, disabled_trace));

    Luminumbra::Client::NullAudioManager null_audio(
        {}, Luminumbra::Client::NullAudioActivation::ExplicitNoAudio);
    ASSERT_TRUE(null_audio.Init());
    ASSERT_TRUE(null_audio.LoadBank("synthetic_null.bank.json"));
    ASSERT_FALSE(null_audio.IsPlaybackEnabled());
    SimulationDigestTrace null_trace;
    ASSERT_NO_FATAL_FAILURE(RunDeterministicSimulation(&null_audio, false, false, null_trace));
    EXPECT_EQ(null_audio.RecordedRequestCount(), 0u);
    null_audio.Shutdown();

    ASSERT_TRUE(manager_.IsPlaybackEnabled());
    ASSERT_NO_FATAL_FAILURE(LoadWeatherBank());
    SimulationDigestTrace enabled_trace;
    ASSERT_NO_FATAL_FAILURE(RunDeterministicSimulation(&manager_, true, false, enabled_trace));

    ASSERT_EQ(disabled_trace.authority_composites.size(), 12u);
    EXPECT_NE(disabled_trace.authority_composites.front(),
              disabled_trace.authority_composites.back());
    EXPECT_GT(enabled_trace.rendered_audio_energy, 0.0f)
        << "enabled audio backend must actively render non-zero DSP frames";

    EXPECT_EQ(null_trace.authority_composites, disabled_trace.authority_composites);
    EXPECT_EQ(enabled_trace.authority_composites, disabled_trace.authority_composites);
    EXPECT_EQ(null_trace.world_hashes, disabled_trace.world_hashes);
    EXPECT_EQ(enabled_trace.world_hashes, disabled_trace.world_hashes);
    EXPECT_EQ(null_trace.sub_hashes, disabled_trace.sub_hashes);
    EXPECT_EQ(enabled_trace.sub_hashes, disabled_trace.sub_hashes);

    // Negative control: mutating authoritative simulation state must diverge the digest.
    SimulationDigestTrace mutated_trace;
    ASSERT_NO_FATAL_FAILURE(RunDeterministicSimulation(nullptr, false, true, mutated_trace));
    EXPECT_NE(mutated_trace.authority_composites, disabled_trace.authority_composites);
    EXPECT_NE(mutated_trace.world_hashes, disabled_trace.world_hashes);
}

} // namespace
