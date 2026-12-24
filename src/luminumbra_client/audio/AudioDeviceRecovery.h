#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Client::Audio {

enum class SpatialOutputMode : std::uint8_t {
    HeadphonesHrtf = 0,
    Speakers = 1,
};

[[nodiscard]] const char* SpatialOutputModeName(SpatialOutputMode mode) noexcept;

struct SavedAudioSettings {
    float master = 1.0f;
    float music = 1.0f;
    float sfx = 1.0f;
    float ambient = 1.0f;
    SpatialOutputMode spatial_mode = SpatialOutputMode::Speakers;

    bool operator==(const SavedAudioSettings&) const = default;
};

[[nodiscard]] float SanitizeAudioLevel(float level) noexcept;
[[nodiscard]] SavedAudioSettings SanitizeAudioSettings(const SavedAudioSettings& settings) noexcept;

struct BackendOperationResult {
    bool ok = false;
    std::string device_id{};
    std::uint32_t sample_rate = 0;
    std::string refusal_reason{};
};

struct BackendActiveSnapshot {
    bool device_open = false;
    std::string device_id;
    std::uint32_t sample_rate = 0;
    float applied_master = 0.0f;
    float applied_music = 0.0f;
    float applied_sfx = 0.0f;
    float applied_ambient = 0.0f;
    SpatialOutputMode applied_spatial_mode = SpatialOutputMode::Speakers;
};

// Hardware-free seam between the audio recovery controller and an output device
// implementation (production miniaudio backend or scripted test backend).
class IAudioDeviceBackend {
public:
    virtual ~IAudioDeviceBackend() = default;

    virtual BackendOperationResult open_default_device() = 0;
    virtual BackendOperationResult open_device(const std::string& device_id,
                                               std::uint32_t sample_rate) = 0;
    virtual BackendOperationResult reconfigure_sample_rate(std::uint32_t new_sample_rate) = 0;
    virtual void close_device() = 0;
    virtual bool apply_mix_settings(const SavedAudioSettings& settings) = 0;
    [[nodiscard]] virtual BackendActiveSnapshot active_snapshot() const = 0;
};

struct EffectiveAudioState {
    bool output_active = false;
    bool controls_enabled = false;
    float effective_master = 0.0f;
    float effective_music = 0.0f;
    float effective_sfx = 0.0f;
    float effective_ambient = 0.0f;
    SpatialOutputMode effective_spatial_mode = SpatialOutputMode::Speakers;
    std::string active_device_id;
    std::uint32_t active_sample_rate = 0;
    std::string refusal_reason = "audio output not started";
    std::uint32_t recovery_count = 0;
    std::uint32_t reconfig_count = 0;
};

// Judged by the device's name. An unknown name counts as speakers: headphone sound played
// on loudspeakers is worse than the reverse.
[[nodiscard]] bool LooksLikeHeadphones(std::string_view device_name);

struct AudioTruthfulnessReport {
    bool truthful = true;
    std::vector<std::string> mismatches;
};

// Verifies that the reported EffectiveAudioState matches both the live backend
// snapshot and the authoritative saved settings without false-positive status
// or missing refusal reasons.
[[nodiscard]] AudioTruthfulnessReport
ValidateAudioTruthfulness(const BackendActiveSnapshot& backend,
                          const SavedAudioSettings& saved,
                          const EffectiveAudioState& reported);

// Manages truthful audio control reporting and automatic recovery across
// no-device start, device loss, hot-plug arrival, and live sample-rate changes.
// Authoritative saved settings are never overwritten to zero when a device is
// absent or disconnects.
class AudioDeviceRecoveryController {
public:
    explicit AudioDeviceRecoveryController(IAudioDeviceBackend* backend = nullptr);

    bool start(const SavedAudioSettings& settings);
    void on_device_lost(std::string_view reason = {});
    bool on_device_hotplugged(const std::string& device_id, std::uint32_t sample_rate);
    bool on_sample_rate_changed(std::uint32_t new_sample_rate);
    bool apply_settings(const SavedAudioSettings& settings);

    [[nodiscard]] const SavedAudioSettings& saved_settings() const noexcept {
        return m_saved_settings;
    }

    [[nodiscard]] const EffectiveAudioState& effective_state() const noexcept {
        return m_state;
    }

    [[nodiscard]] nlohmann::json headless_settings_snapshot() const;

private:
    void enter_inactive_state(const std::string& refusal_reason);
    void enter_active_state(std::string device_id, std::uint32_t sample_rate);
    [[nodiscard]] static std::string fallback_reason(const std::string& candidate,
                                                     std::string_view default_reason);

    IAudioDeviceBackend* m_backend = nullptr;
    SavedAudioSettings m_saved_settings{};
    EffectiveAudioState m_state{};
};

} // namespace Luminumbra::Client::Audio
