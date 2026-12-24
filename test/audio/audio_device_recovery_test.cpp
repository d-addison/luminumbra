#include "audio/AudioDeviceRecovery.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace {

using Luminumbra::Client::Audio::AudioDeviceRecoveryController;
using Luminumbra::Client::Audio::AudioTruthfulnessReport;
using Luminumbra::Client::Audio::BackendActiveSnapshot;
using Luminumbra::Client::Audio::BackendOperationResult;
using Luminumbra::Client::Audio::EffectiveAudioState;
using Luminumbra::Client::Audio::IAudioDeviceBackend;
using Luminumbra::Client::Audio::SavedAudioSettings;
using Luminumbra::Client::Audio::SpatialOutputMode;
using Luminumbra::Client::Audio::ValidateAudioTruthfulness;

class FakeAudioDeviceBackend final : public IAudioDeviceBackend {
public:
    bool has_default_device = false;
    std::string default_device_id = "default-output";
    std::uint32_t default_sample_rate = 48000u;
    std::string default_open_error;

    bool fail_next_open_device = false;
    std::string open_device_error;

    bool fail_next_reconfigure = false;
    std::string reconfigure_error;

    bool fail_next_apply = false;

    std::uint32_t open_default_calls = 0u;
    std::uint32_t open_device_calls = 0u;
    std::uint32_t reconfigure_calls = 0u;
    std::uint32_t close_calls = 0u;
    std::uint32_t apply_calls = 0u;
    std::vector<SavedAudioSettings> applied_history;

    BackendOperationResult open_default_device() override {
        ++open_default_calls;
        if (!has_default_device) {
            return BackendOperationResult{
                .ok = false,
                .device_id = {},
                .sample_rate = 0u,
                .refusal_reason = default_open_error,
            };
        }
        m_snapshot.device_open = true;
        m_snapshot.device_id = default_device_id;
        m_snapshot.sample_rate = default_sample_rate;
        return BackendOperationResult{
            .ok = true,
            .device_id = m_snapshot.device_id,
            .sample_rate = m_snapshot.sample_rate,
            .refusal_reason = {},
        };
    }

    BackendOperationResult open_device(const std::string& device_id,
                                       std::uint32_t sample_rate) override {
        ++open_device_calls;
        if (fail_next_open_device) {
            fail_next_open_device = false;
            return BackendOperationResult{
                .ok = false,
                .device_id = {},
                .sample_rate = 0u,
                .refusal_reason = open_device_error,
            };
        }
        m_snapshot.device_open = true;
        m_snapshot.device_id = device_id;
        m_snapshot.sample_rate = sample_rate;
        return BackendOperationResult{
            .ok = true,
            .device_id = m_snapshot.device_id,
            .sample_rate = m_snapshot.sample_rate,
            .refusal_reason = {},
        };
    }

    BackendOperationResult reconfigure_sample_rate(std::uint32_t new_sample_rate) override {
        ++reconfigure_calls;
        if (!m_snapshot.device_open || fail_next_reconfigure) {
            fail_next_reconfigure = false;
            return BackendOperationResult{
                .ok = false,
                .device_id = {},
                .sample_rate = 0u,
                .refusal_reason = reconfigure_error,
            };
        }
        m_snapshot.sample_rate = new_sample_rate;
        return BackendOperationResult{
            .ok = true,
            .device_id = m_snapshot.device_id,
            .sample_rate = m_snapshot.sample_rate,
            .refusal_reason = {},
        };
    }

    void close_device() override {
        ++close_calls;
        m_snapshot = BackendActiveSnapshot{};
    }

    bool apply_mix_settings(const SavedAudioSettings& settings) override {
        ++apply_calls;
        if (!m_snapshot.device_open || fail_next_apply) {
            fail_next_apply = false;
            return false;
        }
        m_snapshot.applied_master = settings.master;
        m_snapshot.applied_music = settings.music;
        m_snapshot.applied_sfx = settings.sfx;
        m_snapshot.applied_ambient = settings.ambient;
        m_snapshot.applied_spatial_mode = settings.spatial_mode;
        applied_history.push_back(settings);
        return true;
    }

    [[nodiscard]] BackendActiveSnapshot active_snapshot() const override {
        return m_snapshot;
    }

private:
    BackendActiveSnapshot m_snapshot{};
};

void ExpectControllerTruthful(const FakeAudioDeviceBackend& backend,
                              const AudioDeviceRecoveryController& controller) {
    const AudioTruthfulnessReport report = ValidateAudioTruthfulness(
        backend.active_snapshot(), controller.saved_settings(), controller.effective_state());
    EXPECT_TRUE(report.truthful) << (report.mismatches.empty() ? "" : report.mismatches.front());
    EXPECT_TRUE(report.mismatches.empty());
}

TEST(AudioDeviceRecoveryTest, NoDeviceStartPreservesSavedSettingsAndReportsTruthfulSnapshot) {
    FakeAudioDeviceBackend backend;
    backend.has_default_device = false;

    const SavedAudioSettings saved{
        .master = 0.82f,
        .music = 0.45f,
        .sfx = 0.73f,
        .ambient = 0.61f,
        .spatial_mode = SpatialOutputMode::HeadphonesHrtf,
    };

    AudioDeviceRecoveryController controller(&backend);
    EXPECT_FALSE(controller.start(saved));

    const EffectiveAudioState& state = controller.effective_state();
    EXPECT_FALSE(state.output_active);
    EXPECT_FALSE(state.controls_enabled);
    EXPECT_FALSE(state.refusal_reason.empty());
    EXPECT_FLOAT_EQ(state.effective_master, 0.0f);
    EXPECT_FLOAT_EQ(state.effective_music, 0.0f);
    EXPECT_FLOAT_EQ(state.effective_sfx, 0.0f);
    EXPECT_FLOAT_EQ(state.effective_ambient, 0.0f);
    EXPECT_TRUE(state.active_device_id.empty());
    EXPECT_EQ(state.active_sample_rate, 0u);
    EXPECT_EQ(controller.saved_settings(), saved);

    const nlohmann::json snapshot = controller.headless_settings_snapshot();
    EXPECT_EQ(snapshot.at("schema").get<std::string>(), "luminumbra.audio_settings_snapshot.v1");
    EXPECT_FALSE(snapshot.at("output_active").get<bool>());
    EXPECT_FALSE(snapshot.at("controls_enabled").get<bool>());
    EXPECT_FALSE(snapshot.at("refusal_reason").get<std::string>().empty());
    EXPECT_EQ(snapshot.at("refusal_reason").get<std::string>(), state.refusal_reason);
    EXPECT_TRUE(snapshot.at("device").at("id").get<std::string>().empty());
    EXPECT_EQ(snapshot.at("device").at("sample_rate").get<std::uint32_t>(), 0u);
    EXPECT_FLOAT_EQ(snapshot.at("saved").at("master").get<float>(), saved.master);
    EXPECT_FLOAT_EQ(snapshot.at("saved").at("music").get<float>(), saved.music);
    EXPECT_FLOAT_EQ(snapshot.at("saved").at("sfx").get<float>(), saved.sfx);
    EXPECT_FLOAT_EQ(snapshot.at("saved").at("ambient").get<float>(), saved.ambient);
    EXPECT_EQ(snapshot.at("saved").at("spatial_mode").get<std::string>(), "headphones_hrtf");
    EXPECT_FLOAT_EQ(snapshot.at("effective").at("master").get<float>(), 0.0f);
    EXPECT_FLOAT_EQ(snapshot.at("effective").at("music").get<float>(), 0.0f);
    EXPECT_FLOAT_EQ(snapshot.at("effective").at("sfx").get<float>(), 0.0f);
    EXPECT_FLOAT_EQ(snapshot.at("effective").at("ambient").get<float>(), 0.0f);
    EXPECT_EQ(snapshot.at("effective").at("spatial_mode").get<std::string>(), "headphones_hrtf");

    ExpectControllerTruthful(backend, controller);
}

TEST(AudioDeviceRecoveryTest, NullBackendStartIsTruthfulAndPreservesSavedSettings) {
    const SavedAudioSettings saved{
        .master = 0.65f,
        .music = 0.55f,
        .sfx = 0.90f,
        .ambient = 0.40f,
        .spatial_mode = SpatialOutputMode::Speakers,
    };

    AudioDeviceRecoveryController controller(nullptr);
    EXPECT_FALSE(controller.start(saved));
    EXPECT_FALSE(controller.effective_state().output_active);
    EXPECT_FALSE(controller.effective_state().controls_enabled);
    EXPECT_FALSE(controller.effective_state().refusal_reason.empty());
    EXPECT_EQ(controller.saved_settings(), saved);

    const BackendActiveSnapshot closed_backend{};
    const AudioTruthfulnessReport report = ValidateAudioTruthfulness(
        closed_backend, controller.saved_settings(), controller.effective_state());
    EXPECT_TRUE(report.truthful);
}

TEST(AudioDeviceRecoveryTest, DeviceLossAndHotplugRecoverWithoutRestartPreservingSettings) {
    FakeAudioDeviceBackend backend;
    backend.has_default_device = true;
    backend.default_device_id = "speakers-built-in";
    backend.default_sample_rate = 48000u;

    const SavedAudioSettings headphone_settings{
        .master = 0.75f,
        .music = 0.35f,
        .sfx = 0.90f,
        .ambient = 0.50f,
        .spatial_mode = SpatialOutputMode::HeadphonesHrtf,
    };

    AudioDeviceRecoveryController controller(&backend);
    ASSERT_TRUE(controller.start(headphone_settings));
    EXPECT_TRUE(controller.effective_state().output_active);
    EXPECT_TRUE(controller.effective_state().controls_enabled);
    EXPECT_TRUE(controller.effective_state().refusal_reason.empty());
    ExpectControllerTruthful(backend, controller);

    controller.on_device_lost();
    EXPECT_FALSE(controller.effective_state().output_active);
    EXPECT_FALSE(controller.effective_state().controls_enabled);
    EXPECT_FALSE(controller.effective_state().refusal_reason.empty());
    EXPECT_FLOAT_EQ(controller.effective_state().effective_master, 0.0f);
    EXPECT_FLOAT_EQ(controller.effective_state().effective_music, 0.0f);
    EXPECT_FLOAT_EQ(controller.effective_state().effective_sfx, 0.0f);
    EXPECT_FLOAT_EQ(controller.effective_state().effective_ambient, 0.0f);
    EXPECT_EQ(controller.saved_settings(), headphone_settings);
    ExpectControllerTruthful(backend, controller);

    ASSERT_TRUE(controller.on_device_hotplugged("usb-headphones-dac", 48000u));
    const EffectiveAudioState& recovered = controller.effective_state();
    EXPECT_TRUE(recovered.output_active);
    EXPECT_TRUE(recovered.controls_enabled);
    EXPECT_TRUE(recovered.refusal_reason.empty());
    EXPECT_EQ(recovered.active_device_id, "usb-headphones-dac");
    EXPECT_EQ(recovered.active_sample_rate, 48000u);
    EXPECT_EQ(recovered.recovery_count, 1u);
    EXPECT_EQ(recovered.reconfig_count, 0u);
    EXPECT_FLOAT_EQ(recovered.effective_master, headphone_settings.master);
    EXPECT_FLOAT_EQ(recovered.effective_music, headphone_settings.music);
    EXPECT_FLOAT_EQ(recovered.effective_sfx, headphone_settings.sfx);
    EXPECT_FLOAT_EQ(recovered.effective_ambient, headphone_settings.ambient);
    EXPECT_EQ(recovered.effective_spatial_mode, SpatialOutputMode::HeadphonesHrtf);
    EXPECT_EQ(controller.saved_settings(), headphone_settings);
    EXPECT_EQ(backend.open_default_calls, 1u);
    ExpectControllerTruthful(backend, controller);

    const SavedAudioSettings speaker_settings{
        .master = 0.60f,
        .music = 0.80f,
        .sfx = 0.70f,
        .ambient = 0.25f,
        .spatial_mode = SpatialOutputMode::Speakers,
    };
    ASSERT_TRUE(controller.apply_settings(speaker_settings));
    ExpectControllerTruthful(backend, controller);

    controller.on_device_lost("usb dac unplugged");
    EXPECT_EQ(controller.effective_state().refusal_reason, "usb dac unplugged");
    EXPECT_EQ(controller.saved_settings(), speaker_settings);
    ExpectControllerTruthful(backend, controller);

    ASSERT_TRUE(controller.on_device_hotplugged("hdmi-speakers", 44100u));
    EXPECT_TRUE(controller.effective_state().output_active);
    EXPECT_TRUE(controller.effective_state().controls_enabled);
    EXPECT_TRUE(controller.effective_state().refusal_reason.empty());
    EXPECT_EQ(controller.effective_state().active_device_id, "hdmi-speakers");
    EXPECT_EQ(controller.effective_state().active_sample_rate, 44100u);
    EXPECT_EQ(controller.effective_state().recovery_count, 2u);
    EXPECT_EQ(controller.effective_state().effective_spatial_mode, SpatialOutputMode::Speakers);
    EXPECT_EQ(controller.saved_settings(), speaker_settings);
    ExpectControllerTruthful(backend, controller);
}

TEST(AudioDeviceRecoveryTest, SettingsUpdatedWhileDisconnectedApplyOnHotplugRecovery) {
    FakeAudioDeviceBackend backend;
    backend.has_default_device = false;

    AudioDeviceRecoveryController controller(&backend);
    EXPECT_FALSE(controller.start(SavedAudioSettings{}));

    const SavedAudioSettings queued{
        .master = 0.52f,
        .music = 0.41f,
        .sfx = 0.88f,
        .ambient = 0.33f,
        .spatial_mode = SpatialOutputMode::HeadphonesHrtf,
    };
    EXPECT_FALSE(controller.apply_settings(queued));
    EXPECT_EQ(controller.saved_settings(), queued);
    EXPECT_FALSE(controller.effective_state().output_active);
    EXPECT_FALSE(controller.effective_state().controls_enabled);
    EXPECT_FALSE(controller.effective_state().refusal_reason.empty());
    EXPECT_FLOAT_EQ(controller.effective_state().effective_master, 0.0f);
    ExpectControllerTruthful(backend, controller);

    ASSERT_TRUE(controller.on_device_hotplugged("bluetooth-headset", 48000u));
    EXPECT_TRUE(controller.effective_state().output_active);
    EXPECT_TRUE(controller.effective_state().controls_enabled);
    EXPECT_TRUE(controller.effective_state().refusal_reason.empty());
    EXPECT_EQ(controller.effective_state().recovery_count, 1u);
    EXPECT_FLOAT_EQ(controller.effective_state().effective_master, queued.master);
    EXPECT_FLOAT_EQ(controller.effective_state().effective_music, queued.music);
    EXPECT_FLOAT_EQ(controller.effective_state().effective_sfx, queued.sfx);
    EXPECT_FLOAT_EQ(controller.effective_state().effective_ambient, queued.ambient);
    EXPECT_EQ(controller.effective_state().effective_spatial_mode,
              SpatialOutputMode::HeadphonesHrtf);
    ExpectControllerTruthful(backend, controller);
}

TEST(AudioDeviceRecoveryTest, LiveSampleRateChangesReconfigureWithoutRestartAndPreserveSettings) {
    FakeAudioDeviceBackend backend;
    backend.has_default_device = true;
    backend.default_device_id = "studio-interface";
    backend.default_sample_rate = 48000u;

    const SavedAudioSettings saved{
        .master = 0.91f,
        .music = 0.44f,
        .sfx = 0.77f,
        .ambient = 0.63f,
        .spatial_mode = SpatialOutputMode::HeadphonesHrtf,
    };

    AudioDeviceRecoveryController controller(&backend);
    ASSERT_TRUE(controller.start(saved));
    ExpectControllerTruthful(backend, controller);

    ASSERT_TRUE(controller.on_sample_rate_changed(44100u));
    EXPECT_EQ(controller.effective_state().active_sample_rate, 44100u);
    EXPECT_EQ(controller.effective_state().reconfig_count, 1u);
    EXPECT_EQ(controller.effective_state().recovery_count, 0u);
    EXPECT_EQ(backend.close_calls, 0u);
    EXPECT_EQ(backend.open_default_calls, 1u);
    EXPECT_EQ(backend.open_device_calls, 0u);
    EXPECT_EQ(controller.saved_settings(), saved);
    EXPECT_EQ(controller.effective_state().effective_spatial_mode,
              SpatialOutputMode::HeadphonesHrtf);
    ExpectControllerTruthful(backend, controller);

    ASSERT_TRUE(controller.on_sample_rate_changed(96000u));
    EXPECT_EQ(controller.effective_state().active_sample_rate, 96000u);
    EXPECT_EQ(controller.effective_state().reconfig_count, 2u);
    EXPECT_EQ(controller.effective_state().recovery_count, 0u);
    EXPECT_EQ(backend.close_calls, 0u);
    EXPECT_EQ(controller.saved_settings(), saved);
    EXPECT_FLOAT_EQ(controller.effective_state().effective_master, saved.master);
    EXPECT_FLOAT_EQ(controller.effective_state().effective_music, saved.music);
    EXPECT_FLOAT_EQ(controller.effective_state().effective_sfx, saved.sfx);
    EXPECT_FLOAT_EQ(controller.effective_state().effective_ambient, saved.ambient);
    EXPECT_EQ(controller.effective_state().effective_spatial_mode,
              SpatialOutputMode::HeadphonesHrtf);
    ExpectControllerTruthful(backend, controller);

    const nlohmann::json snapshot = controller.headless_settings_snapshot();
    EXPECT_TRUE(snapshot.at("output_active").get<bool>());
    EXPECT_TRUE(snapshot.at("controls_enabled").get<bool>());
    EXPECT_TRUE(snapshot.at("refusal_reason").get<std::string>().empty());
    EXPECT_EQ(snapshot.at("device").at("id").get<std::string>(), "studio-interface");
    EXPECT_EQ(snapshot.at("device").at("sample_rate").get<std::uint32_t>(), 96000u);
    EXPECT_EQ(snapshot.at("counters").at("reconfig_count").get<std::uint32_t>(), 2u);
}

TEST(AudioDeviceRecoveryTest, FailedReconfigurationTransitionsCleanlyWithoutLosingSavedSettings) {
    FakeAudioDeviceBackend backend;
    backend.has_default_device = true;
    backend.default_device_id = "desk-dac";
    backend.default_sample_rate = 48000u;

    const SavedAudioSettings saved{
        .master = 0.70f,
        .music = 0.50f,
        .sfx = 0.85f,
        .ambient = 0.40f,
        .spatial_mode = SpatialOutputMode::Speakers,
    };

    AudioDeviceRecoveryController controller(&backend);
    ASSERT_TRUE(controller.start(saved));

    backend.fail_next_reconfigure = true;
    backend.reconfigure_error = "unsupported device sample rate";
    EXPECT_FALSE(controller.on_sample_rate_changed(192000u));
    EXPECT_FALSE(controller.effective_state().output_active);
    EXPECT_FALSE(controller.effective_state().controls_enabled);
    EXPECT_EQ(controller.effective_state().refusal_reason, "unsupported device sample rate");
    EXPECT_EQ(controller.effective_state().reconfig_count, 0u);
    EXPECT_EQ(controller.saved_settings(), saved);
    ExpectControllerTruthful(backend, controller);

    ASSERT_TRUE(controller.on_device_hotplugged("desk-dac", 48000u));
    EXPECT_TRUE(controller.effective_state().output_active);
    EXPECT_TRUE(controller.effective_state().refusal_reason.empty());
    EXPECT_EQ(controller.effective_state().recovery_count, 1u);
    EXPECT_EQ(controller.saved_settings(), saved);
    ExpectControllerTruthful(backend, controller);
}

TEST(AudioDeviceRecoveryTest, SanitizesOutOfRangeAndNonFiniteLevels) {
    FakeAudioDeviceBackend backend;
    backend.has_default_device = true;

    const SavedAudioSettings raw{
        .master = 1.75f,
        .music = -0.50f,
        .sfx = std::numeric_limits<float>::quiet_NaN(),
        .ambient = std::numeric_limits<float>::infinity(),
        .spatial_mode = SpatialOutputMode::HeadphonesHrtf,
    };

    AudioDeviceRecoveryController controller(&backend);
    ASSERT_TRUE(controller.start(raw));
    EXPECT_FLOAT_EQ(controller.saved_settings().master, 1.0f);
    EXPECT_FLOAT_EQ(controller.saved_settings().music, 0.0f);
    EXPECT_FLOAT_EQ(controller.saved_settings().sfx, 0.0f);
    EXPECT_FLOAT_EQ(controller.saved_settings().ambient, 0.0f);
    EXPECT_FLOAT_EQ(controller.effective_state().effective_master, 1.0f);
    EXPECT_FLOAT_EQ(controller.effective_state().effective_music, 0.0f);
    EXPECT_FLOAT_EQ(controller.effective_state().effective_sfx, 0.0f);
    EXPECT_FLOAT_EQ(controller.effective_state().effective_ambient, 0.0f);
    ExpectControllerTruthful(backend, controller);
}

// --- Independent red-before / green-after truthfulness detector tests --------

TEST(AudioTruthfulnessDetectorTest, RejectsClaimingActiveAndEnabledWithNoDevice) {
    FakeAudioDeviceBackend backend;
    backend.has_default_device = false;
    const SavedAudioSettings saved{
        .master = 0.8f,
        .music = 0.6f,
        .sfx = 0.7f,
        .ambient = 0.5f,
        .spatial_mode = SpatialOutputMode::Speakers,
    };

    // Red-before: simulated untruthful report claims active/enabled despite no device.
    EffectiveAudioState untruthful{};
    untruthful.output_active = true;
    untruthful.controls_enabled = true;
    untruthful.effective_master = saved.master;
    untruthful.effective_music = saved.music;
    untruthful.effective_sfx = saved.sfx;
    untruthful.effective_ambient = saved.ambient;
    untruthful.refusal_reason.clear();

    const AudioTruthfulnessReport red =
        ValidateAudioTruthfulness(backend.active_snapshot(), saved, untruthful);
    EXPECT_FALSE(red.truthful);
    EXPECT_FALSE(red.mismatches.empty());

    // Green-after: controller truthfully reports disabled state with no device.
    AudioDeviceRecoveryController controller(&backend);
    EXPECT_FALSE(controller.start(saved));
    ExpectControllerTruthful(backend, controller);
}

TEST(AudioTruthfulnessDetectorTest, RejectsControlsEnabledWhileOutputInactive) {
    FakeAudioDeviceBackend backend;
    backend.has_default_device = false;
    const SavedAudioSettings saved{
        .master = 0.8f,
        .music = 0.6f,
        .sfx = 0.7f,
        .ambient = 0.5f,
        .spatial_mode = SpatialOutputMode::Speakers,
    };

    EffectiveAudioState untruthful{};
    untruthful.output_active = false;
    untruthful.controls_enabled = true;
    untruthful.refusal_reason = "no audio output device available";

    const AudioTruthfulnessReport red =
        ValidateAudioTruthfulness(backend.active_snapshot(), saved, untruthful);
    EXPECT_FALSE(red.truthful);
    EXPECT_FALSE(red.mismatches.empty());

    AudioDeviceRecoveryController controller(&backend);
    EXPECT_FALSE(controller.start(saved));
    ExpectControllerTruthful(backend, controller);
}

TEST(AudioTruthfulnessDetectorTest, RejectsEmptyRefusalReasonWhenInactive) {
    FakeAudioDeviceBackend backend;
    backend.has_default_device = false;
    const SavedAudioSettings saved{
        .master = 0.8f,
        .music = 0.6f,
        .sfx = 0.7f,
        .ambient = 0.5f,
        .spatial_mode = SpatialOutputMode::Speakers,
    };

    EffectiveAudioState untruthful{};
    untruthful.output_active = false;
    untruthful.controls_enabled = false;
    untruthful.refusal_reason.clear();

    const AudioTruthfulnessReport red =
        ValidateAudioTruthfulness(backend.active_snapshot(), saved, untruthful);
    EXPECT_FALSE(red.truthful);
    EXPECT_FALSE(red.mismatches.empty());

    AudioDeviceRecoveryController controller(&backend);
    EXPECT_FALSE(controller.start(saved));
    ExpectControllerTruthful(backend, controller);
}

TEST(AudioTruthfulnessDetectorTest, RejectsLingeringRefusalReasonWhenHealthy) {
    FakeAudioDeviceBackend backend;
    backend.has_default_device = true;
    const SavedAudioSettings saved{
        .master = 0.8f,
        .music = 0.6f,
        .sfx = 0.7f,
        .ambient = 0.5f,
        .spatial_mode = SpatialOutputMode::Speakers,
    };

    AudioDeviceRecoveryController controller(&backend);
    ASSERT_TRUE(controller.start(saved));

    EffectiveAudioState untruthful = controller.effective_state();
    untruthful.refusal_reason = "stale disconnect reason";
    const AudioTruthfulnessReport red =
        ValidateAudioTruthfulness(backend.active_snapshot(), saved, untruthful);
    EXPECT_FALSE(red.truthful);
    EXPECT_FALSE(red.mismatches.empty());

    ExpectControllerTruthful(backend, controller);
}

TEST(AudioTruthfulnessDetectorTest, RejectsNonZeroEffectiveVolumeWhenDisconnected) {
    FakeAudioDeviceBackend backend;
    backend.has_default_device = false;
    const SavedAudioSettings saved{
        .master = 0.8f,
        .music = 0.6f,
        .sfx = 0.7f,
        .ambient = 0.5f,
        .spatial_mode = SpatialOutputMode::Speakers,
    };

    EffectiveAudioState untruthful{};
    untruthful.output_active = false;
    untruthful.controls_enabled = false;
    untruthful.effective_master = 0.8f;
    untruthful.refusal_reason = "no audio output device available";

    const AudioTruthfulnessReport red =
        ValidateAudioTruthfulness(backend.active_snapshot(), saved, untruthful);
    EXPECT_FALSE(red.truthful);
    EXPECT_FALSE(red.mismatches.empty());

    AudioDeviceRecoveryController controller(&backend);
    EXPECT_FALSE(controller.start(saved));
    ExpectControllerTruthful(backend, controller);
}

TEST(AudioTruthfulnessDetectorTest, RejectsEffectiveVolumeAndSpatialModeDriftFromBackend) {
    FakeAudioDeviceBackend backend;
    backend.has_default_device = true;
    const SavedAudioSettings saved{
        .master = 0.8f,
        .music = 0.6f,
        .sfx = 0.7f,
        .ambient = 0.5f,
        .spatial_mode = SpatialOutputMode::HeadphonesHrtf,
    };

    AudioDeviceRecoveryController controller(&backend);
    ASSERT_TRUE(controller.start(saved));

    EffectiveAudioState drifted_volume = controller.effective_state();
    drifted_volume.effective_sfx = 0.2f;
    EXPECT_FALSE(
        ValidateAudioTruthfulness(backend.active_snapshot(), saved, drifted_volume).truthful);

    EffectiveAudioState drifted_spatial = controller.effective_state();
    drifted_spatial.effective_spatial_mode = SpatialOutputMode::Speakers;
    EXPECT_FALSE(
        ValidateAudioTruthfulness(backend.active_snapshot(), saved, drifted_spatial).truthful);

    ExpectControllerTruthful(backend, controller);
}

TEST(ListeningDeviceTest, OnlyAClearNameCountsAsHeadphones) {
    for (const char* name : {"Headphones (Realtek Audio)",
                             "WIRELESS HEADSET",
                             "AirPods Pro",
                             "Speakers (USB Gaming Headset)",
                             "Studio Earbuds"})
        EXPECT_TRUE(Luminumbra::Client::Audio::LooksLikeHeadphones(name)) << name;
    for (const char* name : {"",
                             "Speakers (Realtek Audio)",
                             "Speakers/Headphones (Realtek)",
                             "Living Room TV",
                             "Built-in Audio Analog Stereo"})
        EXPECT_FALSE(Luminumbra::Client::Audio::LooksLikeHeadphones(name)) << name;
}

TEST(AudioTruthfulnessDetectorTest, RejectsMismatchedActiveDeviceMetadata) {
    FakeAudioDeviceBackend backend;
    backend.has_default_device = true;
    backend.default_device_id = "headphones-pro";
    backend.default_sample_rate = 48000u;
    const SavedAudioSettings saved{
        .master = 0.8f,
        .music = 0.6f,
        .sfx = 0.7f,
        .ambient = 0.5f,
        .spatial_mode = SpatialOutputMode::Speakers,
    };

    AudioDeviceRecoveryController controller(&backend);
    ASSERT_TRUE(controller.start(saved));

    EffectiveAudioState wrong_device = controller.effective_state();
    wrong_device.active_device_id = "stale-device";
    EXPECT_FALSE(
        ValidateAudioTruthfulness(backend.active_snapshot(), saved, wrong_device).truthful);

    EffectiveAudioState wrong_rate = controller.effective_state();
    wrong_rate.active_sample_rate = 44100u;
    EXPECT_FALSE(ValidateAudioTruthfulness(backend.active_snapshot(), saved, wrong_rate).truthful);

    ExpectControllerTruthful(backend, controller);
}

} // namespace
