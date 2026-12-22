#pragma once
// Pure C++20 offline audio loudness and per-band spectral regression engine.
//
// Deliberately dependency-free beyond the standard library and the pure math
// headers (EnvironmentalAudioModel.h, MixerModel.h) so the regression harness
// renders deterministic 48 kHz stereo audio with zero audio device, zero
// miniaudio runtime, and zero GL context.
//
// Historical reference signal chain (keeps the reviewed loudness fixture reproducible):
//   ambient stems -> environment low-pass -> ambient bus gain * MixerDucker
//                 -> feedback delay-line ReverbNode (StepReverbProxySample)
//                 -> (+) <- thunder event stem (ThunderCueGain) * events bus
//                 -> sfx bus gain -> master gain -> stereo PCM output
//
// Metrics (ITU-R BS.1770-4 K-weighting at 48 kHz, deterministic 400 ms blocks):
//   - integrated_lufs:   gated K-weighted integrated loudness (LUFS).
//   - short_term_lra_lu: P95 - P10 of gated 400 ms block loudness (LU).
//   - band_low_db:       2nd-order Butterworth low-pass (< 250 Hz) energy (dBFS).
//   - band_mid_db:       2nd-order Butterworth band-pass (250-4000 Hz) energy (dBFS).
//   - band_high_db:      2nd-order Butterworth high-pass (> 4000 Hz) energy (dBFS).
//   - sample_peak_dbfs:  max absolute sample across stereo output (dBFS).

#include "LegacyReverbProxy.h"
#include "audio/EnvironmentalAudioModel.h"
#include "audio/MixerModel.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace Luminumbra::Client::AudioRegression {

inline constexpr std::uint32_t kSampleRate = 48000U;
inline constexpr std::size_t kChannels = 2U;
inline constexpr double kScenarioDurationSeconds = 2.4;
inline constexpr std::size_t kScenarioFrames =
    static_cast<std::size_t>(kScenarioDurationSeconds * static_cast<double>(kSampleRate));
inline constexpr std::uint64_t kFixedSeed = 0x4C554D415544494FULL;

// Constants mirrored from EnvironmentalAudioSystem.h / IAudioManager.h /
// AudioPropagationSystem.h so this module stays free of miniaudio/glm headers.
inline constexpr float kWindRefSpeedMps = 12.0f;
inline constexpr float kWindFloor = 0.04f;
inline constexpr float kReverbWetBoost = 0.25f;
inline constexpr float kReverbDecayBoost = 0.60f;
inline constexpr float kSpeedOfSoundMps = 343.0f;
inline constexpr float kThunderRefDistanceM = 600.0f;

// Original delay length used to record the fixture.
inline constexpr std::size_t kReverbDelayFrames = static_cast<std::size_t>(
    AudioModel::kReverbProxyDelayMs * static_cast<float>(kSampleRate) / 1000.0f);

// Loudness gating and spectral crossover constants.
inline constexpr std::size_t kLoudnessBlockFrames = 19200U; // 400 ms at 48 kHz
inline constexpr std::size_t kLoudnessHopFrames = 4800U;    // 100 ms at 48 kHz
inline constexpr double kAbsoluteGateLufs = -70.0;
inline constexpr double kIntegratedRelativeGateLu = -10.0;
inline constexpr double kLraRelativeGateLu = -20.0;
inline constexpr double kLowBandCutoffHz = 250.0;
inline constexpr double kHighBandCutoffHz = 4000.0;
inline constexpr double kMinEnergyFloor = 1.0e-12;
inline constexpr double kMinPeakFloor = 1.0e-6;
inline constexpr double kMinLoudnessFloorLufs = -120.0;

struct ScenarioParams {
    std::string_view name{};
    std::string_view distance_label{};
    std::uint64_t seed_salt = 0U;

    // Base biome/environment reverb parameters.
    float reverb_wet = 0.1f;
    float reverb_dry = 0.9f;
    float reverb_decay = 0.3f;
    float ambient_volume = 1.0f;

    // Weather sweep (start -> end interpolated linearly across the render window).
    float wind_start_mps = 0.0f;
    float wind_end_mps = 0.0f;
    float precip_start = 0.0f;
    float precip_end = 0.0f;
    float storm_start = 0.0f;
    float storm_end = 0.0f;
    bool apply_weather_reverb_shift = false;
    bool enclosed_no_wind = false;

    // Ambience layer synthesis weights.
    float bed_level = 0.18f;
    float cave_resonance_level = 0.0f;
    float forest_harmonic_level = 0.0f;
    float indoor_hum_level = 0.0f;

    // Environment / atmospheric low-pass filter cutoff (Hz).
    double filter_cutoff_hz = 6500.0;

    // Mix bus gains (matching MiniaudioManager bus tree).
    float ambient_bus_gain = 1.0f;
    float events_bus_gain = 1.0f;
    float sfx_bus_gain = 1.0f;
    float master_gain = 1.0f;

    // Optional thunder cue on the Events bus (sidechain-ducks ambient).
    bool has_thunder = false;
    float thunder_magnitude = 1.0f;
    float thunder_distance_m = 0.0f;
    float thunder_onset_seconds = 0.20f;
    float thunder_active_seconds = 0.65f;
};

struct ScenarioMetrics {
    double integrated_lufs = kMinLoudnessFloorLufs;
    double short_term_lra_lu = 0.0;
    double band_low_db = kMinLoudnessFloorLufs;
    double band_mid_db = kMinLoudnessFloorLufs;
    double band_high_db = kMinLoudnessFloorLufs;
    double sample_peak_dbfs = kMinLoudnessFloorLufs;
};

struct RenderedScenario {
    ScenarioParams params{};
    std::vector<float> interleaved_stereo{};
    ScenarioMetrics metrics{};
    float thunder_cue_gain = 0.0f;
    float flash_to_bang_s = 0.0f;
};

// Pure presentation gain mirroring IAudioManager::ThunderCueGain.
float ComputeThunderCueGain(float magnitude, float distance_m);

// Physical speed-of-sound delay for a strike at `distance_m`.
float ComputeFlashToBangDelaySeconds(float distance_m);

// Returns the 5 standalone scenario definitions plus the 3 distance cases for
// `thunder_three_distances` (distance labels: "near", "mid", "far").
std::array<ScenarioParams, 8> BuildDefaultScenarios();

// Looks up a scenario by exact name (and optional distance_label for
// `thunder_three_distances`). Returns false if not found.
bool FindDefaultScenario(std::string_view name,
                         std::string_view distance_label,
                         ScenarioParams& out_params);

// Renders a stereo 48 kHz buffer for `params` without any hardware audio device.
std::vector<float> RenderScenarioStereo(const ScenarioParams& params);

// Computes loudness, short-term LRA, per-band spectral energy, and sample peak.
ScenarioMetrics AnalyzeStereoMetrics(const std::vector<float>& interleaved_stereo);

// Renders and analyzes a scenario in one call.
RenderedScenario RunScenario(const ScenarioParams& params);

} // namespace Luminumbra::Client::AudioRegression
