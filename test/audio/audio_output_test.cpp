// The output worker: truthful state, reopening after loss, and a mix clock that
// keeps running without a device. Devices here are scripted, or miniaudio's own
// null backend; no test needs sound hardware.
#include "audio/AudioOutput.h"
#include "audio/MiniaudioOutputDevice.h"
#include "audio/SoundFileDecoder.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <mutex>
#include <thread>

using namespace Luminumbra::Client::Audio;
using namespace std::chrono_literals;

namespace {

// What the test and the scripted device share.
struct Script {
    std::mutex mutex;
    std::optional<OutputDeviceName> present;
    OutputDeviceEvent event = OutputDeviceEvent::None;
    std::string refuse; // Non-empty: opening fails with this reason.
    bool running = true;
    int opens = 0;
    SavedAudioSettings applied;
    std::atomic<bool> open{false};
};

class ScriptedDevice final : public IAudioOutputDevice {
public:
    explicit ScriptedDevice(Script& script)
        : m_script(script) {}

    std::optional<OutputDeviceName> DefaultDevice() override {
        const std::lock_guard lock(m_script.mutex);
        return m_script.present;
    }
    OutputDeviceEvent TakeEvent() override {
        const std::lock_guard lock(m_script.mutex);
        return std::exchange(m_script.event, OutputDeviceEvent::None);
    }
    std::uint64_t BuffersRequested() const override {
        const std::lock_guard lock(m_script.mutex);
        return m_script.running ? ++m_buffers : m_buffers;
    }
    BackendOperationResult open_default_device() override {
        const std::lock_guard lock(m_script.mutex);
        if (!m_script.present)
            return {.refusal_reason = "No audio output device found"};
        if (!m_script.refuse.empty())
            return {.refusal_reason = m_script.refuse};
        ++m_script.opens;
        m_script.open = true;
        return {.ok = true,
                .device_id = m_script.present->id,
                .sample_rate = m_script.present->sample_rate};
    }
    BackendOperationResult open_device(const std::string&, std::uint32_t) override {
        return open_default_device();
    }
    BackendOperationResult reconfigure_sample_rate(std::uint32_t) override {
        const std::lock_guard lock(m_script.mutex);
        return {.ok = true,
                .device_id = m_script.present->id,
                .sample_rate = m_script.present->sample_rate};
    }
    void close_device() override {
        m_script.open = false;
    }
    bool apply_mix_settings(const SavedAudioSettings& settings) override {
        const std::lock_guard lock(m_script.mutex);
        m_script.applied = settings;
        return true;
    }
    BackendActiveSnapshot active_snapshot() const override {
        const std::lock_guard lock(m_script.mutex);
        BackendActiveSnapshot state;
        state.device_open = m_script.open;
        if (m_script.present) {
            state.device_id = m_script.present->id;
            state.sample_rate = m_script.present->sample_rate;
        }
        return state;
    }

private:
    Script& m_script;
    mutable std::uint64_t m_buffers = 0;
};

constexpr AudioOutputTimings kFast{
    .tick = 1ms, .first_retry = 5ms, .longest_retry = 20ms, .stalled = 200ms};
constexpr SavedAudioSettings kSaved{.master = 0.75f, .music = 0.5f, .sfx = 0.25f, .ambient = 1.0f};

template<class Condition>
bool Eventually(Condition condition) {
    for (int i = 0; i < 5000; ++i) {
        if (condition())
            return true;
        std::this_thread::sleep_for(1ms);
    }
    return false;
}

struct Rig {
    Script script;
    std::atomic<std::uint64_t> silent_frames{0};
    std::atomic<bool> overlapped{false};
    std::unique_ptr<AudioOutput> output;

    void Start() {
        output = std::make_unique<AudioOutput>(
            std::make_unique<ScriptedDevice>(script),
            [this](float*, std::uint32_t frames) {
                if (script.open)
                    overlapped = true;
                silent_frames += frames;
            },
            kSaved,
            kFast);
        ASSERT_TRUE(output->WaitForFirstAttempt(5s));
    }
    void Set(std::optional<OutputDeviceName> device, OutputDeviceEvent event) {
        const std::lock_guard lock(script.mutex);
        script.present = std::move(device);
        script.event = event;
    }
};

} // namespace

TEST(AudioOutput, StartsWithoutADeviceSaysWhyAndPicksUpTheFirstOne) {
    Rig rig;
    rig.Start();
    auto state = rig.output->State();
    EXPECT_FALSE(state.output_active);
    EXPECT_FALSE(state.controls_enabled);
    EXPECT_EQ(state.effective_master, 0.0f);
    EXPECT_EQ(state.refusal_reason, "No audio output device found");
    // Sounds keep ageing meanwhile.
    EXPECT_TRUE(Eventually([&] { return rig.silent_frames > 480u * 5u; }));

    rig.Set(OutputDeviceName{"Headset", 44100}, OutputDeviceEvent::None);
    ASSERT_TRUE(Eventually([&] { return rig.output->State().output_active; }));
    state = rig.output->State();
    EXPECT_EQ(state.active_device_id, "Headset");
    EXPECT_EQ(state.active_sample_rate, 44100u);
    EXPECT_EQ(state.effective_master, 0.75f); // The saved levels, not zero.
    EXPECT_EQ(state.recovery_count, 1u);
    EXPECT_TRUE(state.refusal_reason.empty());
    EXPECT_FALSE(rig.overlapped);
}

TEST(AudioOutput, LossMovesToTheNextDeviceWithTheSameLevels) {
    Rig rig;
    rig.script.present = OutputDeviceName{"Headset", 48000};
    rig.Start();
    ASSERT_TRUE(rig.output->State().output_active);

    rig.Set(std::nullopt, OutputDeviceEvent::Lost);
    ASSERT_TRUE(Eventually([&] { return !rig.output->State().output_active; }));
    EXPECT_FALSE(rig.output->State().refusal_reason.empty());
    const auto silent = rig.silent_frames.load();
    EXPECT_TRUE(Eventually([&] { return rig.silent_frames > silent; }));

    rig.Set(OutputDeviceName{"Speakers", 96000}, OutputDeviceEvent::None);
    ASSERT_TRUE(Eventually([&] { return rig.output->State().output_active; }));
    const auto state = rig.output->State();
    EXPECT_EQ(state.active_device_id, "Speakers");
    EXPECT_EQ(state.effective_sfx, 0.25f);
    const std::lock_guard lock(rig.script.mutex);
    EXPECT_EQ(rig.script.applied, kSaved);
}

TEST(AudioOutput, RateChangeIsReportedWithoutReopening) {
    Rig rig;
    rig.script.present = OutputDeviceName{"Speakers", 48000};
    rig.Start();
    rig.Set(OutputDeviceName{"Speakers", 96000}, OutputDeviceEvent::Rerouted);
    ASSERT_TRUE(Eventually([&] { return rig.output->State().active_sample_rate == 96000u; }));
    EXPECT_EQ(rig.output->State().reconfig_count, 1u);
    const std::lock_guard lock(rig.script.mutex);
    EXPECT_EQ(rig.script.opens, 1);
}

TEST(AudioOutput, SilentDeviceCountsAsLostAndIsReopened) {
    Rig rig;
    rig.script.present = OutputDeviceName{"Speakers", 48000};
    rig.Start();
    {
        const std::lock_guard lock(rig.script.mutex);
        rig.script.running = false;
    }
    EXPECT_TRUE(Eventually([&] {
        const std::lock_guard lock(rig.script.mutex);
        return rig.script.opens > 1;
    }));
}

TEST(AudioOutput, RefusalReasonComesFromTheDeviceAndSettingsWait) {
    Rig rig;
    rig.script.present = OutputDeviceName{"Speakers", 48000};
    rig.script.refuse = "Audio device could not be opened: Device busy";
    rig.Start();
    EXPECT_EQ(rig.output->State().refusal_reason, rig.script.refuse);

    SavedAudioSettings changed = kSaved;
    changed.master = 0.1f;
    changed.spatial_mode = SpatialOutputMode::HeadphonesHrtf;
    rig.output->ApplySettings(changed);
    std::this_thread::sleep_for(20ms);
    EXPECT_EQ(rig.output->State().effective_master, 0.0f); // Nothing plays yet.
    {
        const std::lock_guard lock(rig.script.mutex);
        rig.script.refuse.clear();
    }
    ASSERT_TRUE(Eventually([&] { return rig.output->State().output_active; }));
    EXPECT_EQ(rig.output->State().effective_master, 0.1f);
    EXPECT_EQ(rig.output->State().effective_spatial_mode, SpatialOutputMode::HeadphonesHrtf);
}

TEST(MiniaudioOutputDevice, NullBackendPlaysClosesAndReopens) {
    std::atomic<std::uint64_t> frames{0};
    const std::array backends{ma_backend_null};
    MiniaudioOutputDevice device(
        [](void* user, float*, ma_uint32 count) {
            *static_cast<std::atomic<std::uint64_t>*>(user) += count;
        },
        &frames,
        backends);
    for (int round = 0; round < 2; ++round) {
        const auto opened = device.open_default_device();
        ASSERT_TRUE(opened.ok) << opened.refusal_reason;
        EXPECT_FALSE(opened.device_id.empty());
        EXPECT_NE(opened.sample_rate, 0u);
        const auto before = frames.load();
        EXPECT_TRUE(Eventually([&] { return frames > before + 960; }));
        EXPECT_EQ(device.TakeEvent(), OutputDeviceEvent::None);
        device.close_device();
        EXPECT_FALSE(device.active_snapshot().device_open);
        EXPECT_EQ(device.TakeEvent(), OutputDeviceEvent::None); // Closing is not a loss.
        const auto after = frames.load();
        std::this_thread::sleep_for(30ms);
        EXPECT_EQ(frames, after);
    }
}

TEST(SoundFileDecoder, ReadsAFileAt48kHzAndRefusesWhatItCannotRead) {
    const auto folder = std::filesystem::path(::testing::TempDir()) / "sound_file_decoder";
    std::filesystem::create_directories(folder);
    const auto file = (folder / "tone.wav").string();
    std::vector<float> tone(24000);
    for (std::size_t i = 0; i < tone.size(); ++i)
        tone[i] = 0.5f * std::sin(static_cast<float>(i) * 0.05f);
    const auto config = ma_encoder_config_init(ma_encoding_format_wav, ma_format_f32, 1, 24000);
    ma_encoder encoder;
    ASSERT_EQ(ma_encoder_init_file(file.c_str(), &config, &encoder), MA_SUCCESS);
    ma_encoder_write_pcm_frames(&encoder, tone.data(), tone.size(), nullptr);
    ma_encoder_uninit(&encoder);

    const auto decode = MakeSoundFileDecoder(folder.string() + "/");
    SoundClip clip;
    ASSERT_TRUE(decode("tone.wav", clip));
    EXPECT_EQ(clip.channels, 1u);
    EXPECT_NEAR(static_cast<double>(clip.Frames()), 48000.0, 64.0);
    EXPECT_FALSE(decode("missing.wav", clip));
    std::filesystem::remove_all(folder);
}
