#include "audio/AudioDeviceRecovery.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

namespace Luminumbra::Client::Audio {
namespace {

constexpr float kLevelEpsilon = 1e-5f;

[[nodiscard]] bool LevelsMatch(float lhs, float rhs) noexcept {
    return std::fabs(lhs - rhs) <= kLevelEpsilon;
}

[[nodiscard]] SpatialOutputMode SanitizeSpatialMode(SpatialOutputMode mode) noexcept {
    if (mode == SpatialOutputMode::HeadphonesHrtf) {
        return SpatialOutputMode::HeadphonesHrtf;
    }
    return SpatialOutputMode::Speakers;
}

void RecordMismatch(AudioTruthfulnessReport& report, std::string message) {
    report.truthful = false;
    report.mismatches.push_back(std::move(message));
}

void ValidateActiveLevels(const BackendActiveSnapshot& backend,
                          const SavedAudioSettings& sanitized_saved,
                          const EffectiveAudioState& reported,
                          AudioTruthfulnessReport& report) {
    if (!LevelsMatch(reported.effective_master, sanitized_saved.master) ||
        !LevelsMatch(reported.effective_music, sanitized_saved.music) ||
        !LevelsMatch(reported.effective_sfx, sanitized_saved.sfx) ||
        !LevelsMatch(reported.effective_ambient, sanitized_saved.ambient)) {
        RecordMismatch(report, "active effective volumes disagree with saved audio settings");
    }
    if (!LevelsMatch(reported.effective_master, backend.applied_master) ||
        !LevelsMatch(reported.effective_music, backend.applied_music) ||
        !LevelsMatch(reported.effective_sfx, backend.applied_sfx) ||
        !LevelsMatch(reported.effective_ambient, backend.applied_ambient)) {
        RecordMismatch(report, "active effective volumes disagree with backend applied volumes");
    }
    if (reported.effective_spatial_mode != sanitized_saved.spatial_mode) {
        RecordMismatch(report, "active effective spatial mode disagrees with saved spatial mode");
    }
    if (reported.effective_spatial_mode != backend.applied_spatial_mode) {
        RecordMismatch(report, "active effective spatial mode disagrees with backend spatial mode");
    }
}

} // namespace

bool LooksLikeHeadphones(std::string_view device_name) {
    std::string name(device_name);
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) {
        return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c);
    });
    const auto has = [&](const char* word) {
        return name.find(word) != std::string::npos;
    };
    // Windows calls many headsets "Speakers (... Headset)".
    if (has("headset") || has("earbud") || has("earphone") || has("airpods"))
        return true;
    // One jack for both, "Speakers/Headphones", does not say which is plugged in.
    return has("headphone") && !has("speaker");
}

const char* SpatialOutputModeName(SpatialOutputMode mode) noexcept {
    switch (mode) {
        case SpatialOutputMode::HeadphonesHrtf:
            return "headphones_hrtf";
        case SpatialOutputMode::Speakers:
            return "speakers";
    }
    return "speakers";
}

float SanitizeAudioLevel(float level) noexcept {
    if (!std::isfinite(level)) {
        return 0.0f;
    }
    return std::clamp(level, 0.0f, 1.0f);
}

SavedAudioSettings SanitizeAudioSettings(const SavedAudioSettings& settings) noexcept {
    SavedAudioSettings sanitized{};
    sanitized.master = SanitizeAudioLevel(settings.master);
    sanitized.music = SanitizeAudioLevel(settings.music);
    sanitized.sfx = SanitizeAudioLevel(settings.sfx);
    sanitized.ambient = SanitizeAudioLevel(settings.ambient);
    sanitized.spatial_mode = SanitizeSpatialMode(settings.spatial_mode);
    return sanitized;
}

AudioTruthfulnessReport ValidateAudioTruthfulness(const BackendActiveSnapshot& backend,
                                                  const SavedAudioSettings& saved,
                                                  const EffectiveAudioState& reported) {
    AudioTruthfulnessReport report{};
    const SavedAudioSettings sanitized_saved = SanitizeAudioSettings(saved);

    if (reported.output_active != backend.device_open) {
        RecordMismatch(report, "output_active disagrees with backend device_open");
    }
    if (reported.controls_enabled != reported.output_active) {
        RecordMismatch(report, "controls_enabled disagrees with output_active");
    }

    if (!reported.output_active || !reported.controls_enabled) {
        if (reported.refusal_reason.empty()) {
            RecordMismatch(report, "inactive or disabled audio state has empty refusal_reason");
        }
    } else if (!reported.refusal_reason.empty()) {
        RecordMismatch(report, "healthy active audio state has non-empty refusal_reason");
    }

    if (!backend.device_open) {
        if (!LevelsMatch(reported.effective_master, 0.0f) ||
            !LevelsMatch(reported.effective_music, 0.0f) ||
            !LevelsMatch(reported.effective_sfx, 0.0f) ||
            !LevelsMatch(reported.effective_ambient, 0.0f)) {
            RecordMismatch(report, "inactive audio state reports non-zero effective volume");
        }
        if (!reported.active_device_id.empty()) {
            RecordMismatch(report, "inactive audio state reports non-empty active_device_id");
        }
        if (reported.active_sample_rate != 0u) {
            RecordMismatch(report, "inactive audio state reports non-zero active_sample_rate");
        }
        return report;
    }

    if (reported.active_device_id.empty() || reported.active_device_id != backend.device_id) {
        RecordMismatch(report, "active_device_id disagrees with backend device_id");
    }
    if (reported.active_sample_rate == 0u || reported.active_sample_rate != backend.sample_rate) {
        RecordMismatch(report, "active_sample_rate disagrees with backend sample_rate");
    }
    ValidateActiveLevels(backend, sanitized_saved, reported, report);
    return report;
}

AudioDeviceRecoveryController::AudioDeviceRecoveryController(IAudioDeviceBackend* backend)
    : m_backend(backend) {}

bool AudioDeviceRecoveryController::start(const SavedAudioSettings& settings) {
    m_saved_settings = SanitizeAudioSettings(settings);
    m_state.effective_spatial_mode = m_saved_settings.spatial_mode;

    if (m_backend == nullptr) {
        enter_inactive_state("no audio output device available");
        return false;
    }

    if (m_state.output_active) {
        m_backend->close_device();
    }

    const BackendOperationResult opened = m_backend->open_default_device();
    if (!opened.ok) {
        enter_inactive_state(
            fallback_reason(opened.refusal_reason, "no audio output device available"));
        return false;
    }

    if (opened.device_id.empty() || opened.sample_rate == 0u) {
        m_backend->close_device();
        enter_inactive_state("audio output device returned invalid stream metadata");
        return false;
    }

    if (!m_backend->apply_mix_settings(m_saved_settings)) {
        m_backend->close_device();
        enter_inactive_state("failed to apply saved audio settings to output device");
        return false;
    }

    enter_active_state(opened.device_id, opened.sample_rate);
    return true;
}

void AudioDeviceRecoveryController::on_device_lost(std::string_view reason) {
    if (m_backend != nullptr) {
        m_backend->close_device();
    }
    if (reason.empty()) {
        enter_inactive_state("audio output device lost");
    } else {
        enter_inactive_state(std::string(reason));
    }
}

bool AudioDeviceRecoveryController::on_device_hotplugged(const std::string& device_id,
                                                         std::uint32_t sample_rate) {
    if (m_backend == nullptr) {
        enter_inactive_state("no audio output device available");
        return false;
    }

    if (device_id.empty() || sample_rate == 0u) {
        if (!m_state.output_active) {
            enter_inactive_state("invalid audio output device configuration");
        }
        return false;
    }

    if (m_state.output_active) {
        m_backend->close_device();
    }

    const BackendOperationResult opened = m_backend->open_device(device_id, sample_rate);
    if (!opened.ok) {
        enter_inactive_state(
            fallback_reason(opened.refusal_reason, "failed to open hot-plugged audio device"));
        return false;
    }

    const std::string resolved_id = opened.device_id.empty() ? device_id : opened.device_id;
    const std::uint32_t resolved_rate =
        (opened.sample_rate != 0u) ? opened.sample_rate : sample_rate;

    if (!m_backend->apply_mix_settings(m_saved_settings)) {
        m_backend->close_device();
        enter_inactive_state("failed to restore saved audio settings after device hot-plug");
        return false;
    }

    enter_active_state(resolved_id, resolved_rate);
    ++m_state.recovery_count;
    return true;
}

bool AudioDeviceRecoveryController::on_sample_rate_changed(std::uint32_t new_sample_rate) {
    if (m_backend == nullptr || !m_state.output_active) {
        if (m_state.refusal_reason.empty()) {
            m_state.refusal_reason = "no active audio output device to reconfigure";
        }
        return false;
    }

    if (new_sample_rate == 0u) {
        return false;
    }

    const BackendOperationResult reconfigured = m_backend->reconfigure_sample_rate(new_sample_rate);
    if (!reconfigured.ok) {
        m_backend->close_device();
        enter_inactive_state(fallback_reason(reconfigured.refusal_reason,
                                             "audio sample rate reconfiguration failed"));
        return false;
    }

    if (!m_backend->apply_mix_settings(m_saved_settings)) {
        m_backend->close_device();
        enter_inactive_state("failed to restore saved audio settings after sample rate change");
        return false;
    }

    const std::string resolved_id =
        reconfigured.device_id.empty() ? m_state.active_device_id : reconfigured.device_id;
    const std::uint32_t resolved_rate =
        reconfigured.sample_rate != 0u ? reconfigured.sample_rate : new_sample_rate;

    enter_active_state(resolved_id, resolved_rate);
    ++m_state.reconfig_count;
    return true;
}

bool AudioDeviceRecoveryController::apply_settings(const SavedAudioSettings& settings) {
    m_saved_settings = SanitizeAudioSettings(settings);
    m_state.effective_spatial_mode = m_saved_settings.spatial_mode;

    if (m_state.output_active && m_backend != nullptr) {
        if (m_backend->apply_mix_settings(m_saved_settings)) {
            m_state.effective_master = m_saved_settings.master;
            m_state.effective_music = m_saved_settings.music;
            m_state.effective_sfx = m_saved_settings.sfx;
            m_state.effective_ambient = m_saved_settings.ambient;
            return true;
        }
        m_backend->close_device();
        enter_inactive_state("audio output device failed while applying settings");
        return false;
    }

    m_state.output_active = false;
    m_state.controls_enabled = false;
    m_state.effective_master = 0.0f;
    m_state.effective_music = 0.0f;
    m_state.effective_sfx = 0.0f;
    m_state.effective_ambient = 0.0f;
    if (m_state.refusal_reason.empty()) {
        m_state.refusal_reason = "no audio output device available";
    }
    return false;
}

nlohmann::json AudioDeviceRecoveryController::headless_settings_snapshot() const {
    return {
        {"schema", "luminumbra.audio_settings_snapshot.v1"},
        {"output_active", m_state.output_active},
        {"controls_enabled", m_state.controls_enabled},
        {"refusal_reason", m_state.refusal_reason},
        {"device", {{"id", m_state.active_device_id}, {"sample_rate", m_state.active_sample_rate}}},
        {"saved",
         {{"master", m_saved_settings.master},
          {"music", m_saved_settings.music},
          {"sfx", m_saved_settings.sfx},
          {"ambient", m_saved_settings.ambient},
          {"spatial_mode", SpatialOutputModeName(m_saved_settings.spatial_mode)}}},
        {"effective",
         {{"master", m_state.effective_master},
          {"music", m_state.effective_music},
          {"sfx", m_state.effective_sfx},
          {"ambient", m_state.effective_ambient},
          {"spatial_mode", SpatialOutputModeName(m_state.effective_spatial_mode)}}},
        {"counters",
         {{"recovery_count", m_state.recovery_count}, {"reconfig_count", m_state.reconfig_count}}},
    };
}

void AudioDeviceRecoveryController::enter_inactive_state(const std::string& refusal_reason) {
    m_state.output_active = false;
    m_state.controls_enabled = false;
    m_state.effective_master = 0.0f;
    m_state.effective_music = 0.0f;
    m_state.effective_sfx = 0.0f;
    m_state.effective_ambient = 0.0f;
    m_state.effective_spatial_mode = m_saved_settings.spatial_mode;
    m_state.active_device_id.clear();
    m_state.active_sample_rate = 0u;
    m_state.refusal_reason = fallback_reason(refusal_reason, "no audio output device available");
}

void AudioDeviceRecoveryController::enter_active_state(std::string device_id,
                                                       std::uint32_t sample_rate) {
    m_state.output_active = true;
    m_state.controls_enabled = true;
    m_state.effective_master = m_saved_settings.master;
    m_state.effective_music = m_saved_settings.music;
    m_state.effective_sfx = m_saved_settings.sfx;
    m_state.effective_ambient = m_saved_settings.ambient;
    m_state.effective_spatial_mode = m_saved_settings.spatial_mode;
    m_state.active_device_id = std::move(device_id);
    m_state.active_sample_rate = sample_rate;
    m_state.refusal_reason.clear();
}

std::string AudioDeviceRecoveryController::fallback_reason(const std::string& candidate,
                                                           std::string_view default_reason) {
    if (!candidate.empty()) {
        return candidate;
    }
    return std::string(default_reason);
}

} // namespace Luminumbra::Client::Audio
