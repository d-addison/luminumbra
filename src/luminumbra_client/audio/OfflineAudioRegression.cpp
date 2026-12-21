#include "audio/OfflineAudioRegression.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace Luminumbra::Client::AudioRegression {
namespace {

class SplitMix64 {
public:
    explicit SplitMix64(std::uint64_t seed)
        : m_state(seed) {}

    std::uint64_t NextU64() {
        m_state += 0x9E3779B97F4A7C15ULL;
        std::uint64_t z = m_state;
        z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31U);
    }

    double NextSignedUnit() {
        const std::uint64_t bits = NextU64() >> 11U;
        constexpr double kInvTwoPow53 = 1.0 / 9007199254740992.0;
        return (static_cast<double>(bits) * kInvTwoPow53) * 2.0 - 1.0;
    }

private:
    std::uint64_t m_state = 0U;
};

struct BiquadCoeffs {
    double b0 = 1.0;
    double b1 = 0.0;
    double b2 = 0.0;
    double a1 = 0.0;
    double a2 = 0.0;
};

struct BiquadState {
    double z1 = 0.0;
    double z2 = 0.0;

    double Process(double input, const BiquadCoeffs& c) {
        const double output = c.b0 * input + z1;
        z1 = c.b1 * input - c.a1 * output + z2;
        z2 = c.b2 * input - c.a2 * output;
        return output;
    }
};

struct PinkNoiseState {
    double b0 = 0.0;
    double b1 = 0.0;
    double b2 = 0.0;

    double Next(double white) {
        b0 = 0.99765 * b0 + white * 0.0990460;
        b1 = 0.96300 * b1 + white * 0.2965164;
        b2 = 0.57000 * b2 + white * 1.0526913;
        return (b0 + b1 + b2 + white * 0.1848) * 0.22;
    }
};

BiquadCoeffs MakeLowPass(double cutoff_hz, double sample_rate) {
    constexpr double kButterworthQ = 0.7071067811865476;
    const double clamped = std::clamp(cutoff_hz, 20.0, 0.45 * sample_rate);
    const double omega = 2.0 * std::numbers::pi * clamped / sample_rate;
    const double cs = std::cos(omega);
    const double sn = std::sin(omega);
    const double alpha = sn / (2.0 * kButterworthQ);
    const double a0 = 1.0 + alpha;
    const double b0 = (1.0 - cs) * 0.5 / a0;
    return BiquadCoeffs{
        .b0 = b0,
        .b1 = (1.0 - cs) / a0,
        .b2 = b0,
        .a1 = (-2.0 * cs) / a0,
        .a2 = (1.0 - alpha) / a0,
    };
}

BiquadCoeffs MakeHighPass(double cutoff_hz, double sample_rate) {
    constexpr double kButterworthQ = 0.7071067811865476;
    const double clamped = std::clamp(cutoff_hz, 20.0, 0.45 * sample_rate);
    const double omega = 2.0 * std::numbers::pi * clamped / sample_rate;
    const double cs = std::cos(omega);
    const double sn = std::sin(omega);
    const double alpha = sn / (2.0 * kButterworthQ);
    const double a0 = 1.0 + alpha;
    const double b0 = (1.0 + cs) * 0.5 / a0;
    return BiquadCoeffs{
        .b0 = b0,
        .b1 = -(1.0 + cs) / a0,
        .b2 = b0,
        .a1 = (-2.0 * cs) / a0,
        .a2 = (1.0 - alpha) / a0,
    };
}

// ITU-R BS.1770-4 K-weighting coefficients for 48 kHz.
constexpr BiquadCoeffs kKWeightPreFilter{
    .b0 = 1.53512485958697,
    .b1 = -2.69169618940638,
    .b2 = 1.19839281085285,
    .a1 = -1.69065929318241,
    .a2 = 0.73248077421585,
};

constexpr BiquadCoeffs kKWeightRlbFilter{
    .b0 = 1.0,
    .b1 = -2.0,
    .b2 = 1.0,
    .a1 = -1.99004745483398,
    .a2 = 0.99007225036621,
};

double EnergyToLufs(double mean_square_sum) {
    if (mean_square_sum <= kMinEnergyFloor) {
        return kMinLoudnessFloorLufs;
    }
    return -0.691 + 10.0 * std::log10(mean_square_sum);
}

double EnergyToDb(double mean_square) {
    const double clamped = std::max(mean_square, kMinEnergyFloor);
    return 10.0 * std::log10(clamped);
}

double PercentileLinear(const std::vector<double>& sorted_values, double fraction) {
    if (sorted_values.empty()) {
        return kMinLoudnessFloorLufs;
    }
    if (sorted_values.size() == 1U) {
        return sorted_values.front();
    }
    const double clamped = std::clamp(fraction, 0.0, 1.0);
    const double position = clamped * static_cast<double>(sorted_values.size() - 1U);
    const auto lower = static_cast<std::size_t>(std::floor(position));
    const auto upper = std::min(lower + 1U, sorted_values.size() - 1U);
    const double weight = position - static_cast<double>(lower);
    return sorted_values[lower] + (sorted_values[upper] - sorted_values[lower]) * weight;
}

double SynthesizeAmbientLayer(const ScenarioParams& params,
                              double time_s,
                              float wind_vol,
                              float rain_vol,
                              SplitMix64& bed_rng,
                              SplitMix64& wind_rng,
                              SplitMix64& rain_rng,
                              PinkNoiseState& pink,
                              BiquadState& wind_lp,
                              const BiquadCoeffs& wind_coeffs,
                              std::size_t channel) {
    const double ch_phase = channel == 0U ? 0.0 : 0.7;
    double bed = pink.Next(bed_rng.NextSignedUnit()) * static_cast<double>(params.bed_level);
    if (params.cave_resonance_level > 0.0f) {
        const double drip = 0.6 * std::sin(2.0 * std::numbers::pi * 92.0 * time_s + ch_phase) +
                            0.4 * std::sin(2.0 * std::numbers::pi * 184.0 * time_s + ch_phase);
        bed += drip * static_cast<double>(params.cave_resonance_level);
    }
    if (params.forest_harmonic_level > 0.0f) {
        const double env = 0.5 + 0.5 * std::sin(2.0 * std::numbers::pi * 1.4 * time_s + ch_phase);
        const double canopy = std::sin(2.0 * std::numbers::pi * 620.0 * time_s + ch_phase) * env;
        bed += canopy * static_cast<double>(params.forest_harmonic_level);
    }
    if (params.indoor_hum_level > 0.0f) {
        const double room = std::sin(2.0 * std::numbers::pi * 60.0 * time_s + ch_phase);
        bed += room * static_cast<double>(params.indoor_hum_level);
    }
    const double wind_sample = wind_lp.Process(wind_rng.NextSignedUnit(), wind_coeffs);
    const double wind_sig = wind_sample * static_cast<double>(wind_vol) * 0.35;
    const double rain_sig = rain_rng.NextSignedUnit() * static_cast<double>(rain_vol) * 0.32;
    return (bed + wind_sig + rain_sig) * static_cast<double>(params.ambient_volume);
}

double SynthesizeThunderSample(const ScenarioParams& params,
                               double time_s,
                               float cue_gain,
                               SplitMix64& crack_rng,
                               SplitMix64& rumble_rng,
                               BiquadState& rumble_lp,
                               const BiquadCoeffs& rumble_coeffs,
                               std::size_t channel) {
    if (!params.has_thunder) {
        return 0.0;
    }
    const double dt = time_s - static_cast<double>(params.thunder_onset_seconds);
    if (dt < 0.0) {
        return 0.0;
    }
    const double ch_phase = channel == 0U ? 0.0 : 0.4;
    const double crack = std::exp(-dt / 0.06) * crack_rng.NextSignedUnit() * 0.55;
    const double rumble_tone = std::sin(2.0 * std::numbers::pi * 58.0 * dt + ch_phase) * 0.65;
    const double rumble_sample = rumble_lp.Process(rumble_rng.NextSignedUnit(), rumble_coeffs);
    const double rumble_noise = rumble_sample * 0.35;
    const double rumble = std::exp(-dt / 0.55) * (rumble_tone + rumble_noise);
    return (crack + rumble) * static_cast<double>(cue_gain) * 0.70;
}

float LerpWeather(float start_val, float end_val, double fraction) {
    return start_val + (end_val - start_val) * static_cast<float>(fraction);
}

void ComputeAtmosphereFrame(const ScenarioParams& params,
                            double fraction,
                            float& out_wind_vol,
                            float& out_rain_vol,
                            AudioModel::ReverbProxyParams& out_reverb) {
    const float wind_speed = LerpWeather(params.wind_start_mps, params.wind_end_mps, fraction);
    const float precip =
        AudioModel::Clamp01(LerpWeather(params.precip_start, params.precip_end, fraction));
    const float storm =
        AudioModel::Clamp01(LerpWeather(params.storm_start, params.storm_end, fraction));
    const float wind01 = AudioModel::Clamp01(wind_speed / kWindRefSpeedMps);
    out_wind_vol = params.enclosed_no_wind ? 0.0f : std::max(kWindFloor, wind01);
    out_rain_vol = std::max(precip, storm);

    float wet = params.reverb_wet;
    float dry = params.reverb_dry;
    float decay = params.reverb_decay;
    if (params.apply_weather_reverb_shift) {
        wet = AudioModel::Clamp01(wet + out_rain_vol * kReverbWetBoost);
        dry = AudioModel::Clamp01(dry - out_rain_vol * kReverbWetBoost);
        decay = std::max(0.0f, decay + out_rain_vol * kReverbDecayBoost);
    }
    out_reverb = AudioModel::ReverbProxyFromParams(wet, dry, decay);
}

std::vector<double> ComputeBlockEnergies(const std::vector<double>& prefix_sum,
                                         std::size_t frame_count) {
    std::vector<double> energies;
    if (frame_count < kLoudnessBlockFrames) {
        return energies;
    }
    const std::size_t count = (frame_count - kLoudnessBlockFrames) / kLoudnessHopFrames + 1U;
    energies.reserve(count);
    for (std::size_t idx = 0U; idx < count; ++idx) {
        const std::size_t start = idx * kLoudnessHopFrames;
        const std::size_t finish = start + kLoudnessBlockFrames;
        const double sum = prefix_sum[finish] - prefix_sum[start];
        energies.push_back(sum / static_cast<double>(kLoudnessBlockFrames));
    }
    return energies;
}

double ComputeIntegratedLufs(const std::vector<double>& block_energies) {
    double abs_sum = 0.0;
    std::size_t abs_count = 0U;
    for (const double energy : block_energies) {
        if (EnergyToLufs(energy) > kAbsoluteGateLufs) {
            abs_sum += energy;
            ++abs_count;
        }
    }
    if (abs_count == 0U) {
        return kMinLoudnessFloorLufs;
    }
    const double relative_gate =
        EnergyToLufs(abs_sum / static_cast<double>(abs_count)) + kIntegratedRelativeGateLu;
    double rel_sum = 0.0;
    std::size_t rel_count = 0U;
    for (const double energy : block_energies) {
        if (EnergyToLufs(energy) > relative_gate) {
            rel_sum += energy;
            ++rel_count;
        }
    }
    if (rel_count == 0U) {
        return kMinLoudnessFloorLufs;
    }
    return EnergyToLufs(rel_sum / static_cast<double>(rel_count));
}

double ComputeShortTermLra(const std::vector<double>& block_energies) {
    double abs_sum = 0.0;
    std::size_t abs_count = 0U;
    for (const double energy : block_energies) {
        if (EnergyToLufs(energy) > kAbsoluteGateLufs) {
            abs_sum += energy;
            ++abs_count;
        }
    }
    if (abs_count < 2U) {
        return 0.0;
    }
    const double relative_gate =
        EnergyToLufs(abs_sum / static_cast<double>(abs_count)) + kLraRelativeGateLu;
    std::vector<double> gated_lufs;
    gated_lufs.reserve(abs_count);
    for (const double energy : block_energies) {
        const double lufs = EnergyToLufs(energy);
        if (lufs > kAbsoluteGateLufs && lufs > relative_gate) {
            gated_lufs.push_back(lufs);
        }
    }
    if (gated_lufs.size() < 2U) {
        return 0.0;
    }
    std::sort(gated_lufs.begin(), gated_lufs.end());
    return PercentileLinear(gated_lufs, 0.95) - PercentileLinear(gated_lufs, 0.10);
}

ScenarioParams MakeThunderScenario(std::string_view label,
                                   std::uint64_t salt,
                                   float distance_m,
                                   double cutoff_hz) {
    ScenarioParams p;
    p.name = "thunder_three_distances";
    p.distance_label = label;
    p.seed_salt = salt;
    p.reverb_wet = 0.15f;
    p.reverb_dry = 0.85f;
    p.reverb_decay = 0.45f;
    p.ambient_volume = 1.0f;
    p.wind_start_mps = 3.0f;
    p.wind_end_mps = 3.0f;
    p.precip_start = 0.20f;
    p.precip_end = 0.20f;
    p.storm_start = 0.20f;
    p.storm_end = 0.20f;
    p.apply_weather_reverb_shift = true;
    p.bed_level = 0.06f;
    p.filter_cutoff_hz = cutoff_hz;
    p.has_thunder = true;
    p.thunder_magnitude = 1.0f;
    p.thunder_distance_m = distance_m;
    p.thunder_onset_seconds = 0.20f;
    p.thunder_active_seconds = 0.65f;
    return p;
}

} // namespace

float ComputeThunderCueGain(float magnitude, float distance_m) {
    if (std::isnan(magnitude) || std::isnan(distance_m)) {
        return 0.0f;
    }
    return AudioModel::Clamp01(magnitude) /
           (1.0f + std::max(distance_m, 0.0f) / kThunderRefDistanceM);
}

float ComputeFlashToBangDelaySeconds(float distance_m) {
    if (std::isnan(distance_m) || distance_m <= 0.0f) {
        return 0.0f;
    }
    return distance_m / kSpeedOfSoundMps;
}

std::array<ScenarioParams, 8> BuildDefaultScenarios() {
    ScenarioParams cave;
    cave.name = "cave";
    cave.seed_salt = 101U;
    cave.reverb_wet = 0.60f;
    cave.reverb_dry = 0.40f;
    cave.reverb_decay = 2.50f;
    cave.ambient_volume = 1.20f;
    cave.enclosed_no_wind = true;
    cave.bed_level = 0.16f;
    cave.cave_resonance_level = 0.12f;
    cave.filter_cutoff_hz = 1400.0;

    ScenarioParams forest;
    forest.name = "forest";
    forest.seed_salt = 202U;
    forest.reverb_wet = 0.20f;
    forest.reverb_dry = 0.80f;
    forest.reverb_decay = 0.80f;
    forest.ambient_volume = 1.00f;
    forest.wind_start_mps = 3.5f;
    forest.wind_end_mps = 3.5f;
    forest.bed_level = 0.16f;
    forest.forest_harmonic_level = 0.08f;
    forest.filter_cutoff_hz = 3200.0;

    ScenarioParams open_field;
    open_field.name = "open";
    open_field.seed_salt = 303U;
    open_field.reverb_wet = 0.10f;
    open_field.reverb_dry = 0.90f;
    open_field.reverb_decay = 0.30f;
    open_field.ambient_volume = 1.00f;
    open_field.wind_start_mps = 2.0f;
    open_field.wind_end_mps = 2.0f;
    open_field.bed_level = 0.18f;
    open_field.filter_cutoff_hz = 6500.0;

    ScenarioParams indoor;
    indoor.name = "indoor";
    indoor.seed_salt = 404U;
    indoor.reverb_wet = 0.30f;
    indoor.reverb_dry = 0.70f;
    indoor.reverb_decay = 1.00f;
    indoor.ambient_volume = 1.00f;
    indoor.wind_start_mps = 3.0f;
    indoor.wind_end_mps = 3.0f;
    indoor.precip_start = 0.15f;
    indoor.precip_end = 0.15f;
    indoor.bed_level = 0.14f;
    indoor.indoor_hum_level = 0.07f;
    indoor.filter_cutoff_hz = 900.0;

    ScenarioParams rain_to_storm;
    rain_to_storm.name = "rain_to_storm";
    rain_to_storm.seed_salt = 505U;
    rain_to_storm.reverb_wet = 0.10f;
    rain_to_storm.reverb_dry = 0.90f;
    rain_to_storm.reverb_decay = 0.30f;
    rain_to_storm.ambient_volume = 1.00f;
    rain_to_storm.wind_start_mps = 0.6f;
    rain_to_storm.wind_end_mps = 11.0f;
    rain_to_storm.precip_start = 0.0f;
    rain_to_storm.precip_end = 0.85f;
    rain_to_storm.storm_start = 0.0f;
    rain_to_storm.storm_end = 0.95f;
    rain_to_storm.apply_weather_reverb_shift = true;
    rain_to_storm.bed_level = 0.04f;
    rain_to_storm.filter_cutoff_hz = 5200.0;

    return {
        cave,
        forest,
        open_field,
        indoor,
        rain_to_storm,
        MakeThunderScenario("near", 601U, 50.0f, 4800.0),
        MakeThunderScenario("mid", 602U, 600.0f, 1800.0),
        MakeThunderScenario("far", 603U, 1800.0f, 700.0),
    };
}

bool FindDefaultScenario(std::string_view name,
                         std::string_view distance_label,
                         ScenarioParams& out_params) {
    const auto scenarios = BuildDefaultScenarios();
    for (const auto& scenario : scenarios) {
        if (scenario.name == name && scenario.distance_label == distance_label) {
            out_params = scenario;
            return true;
        }
    }
    return false;
}

std::vector<float> RenderScenarioStereo(const ScenarioParams& params) {
    const double sample_rate = static_cast<double>(kSampleRate);
    const BiquadCoeffs env_lp_coeffs = MakeLowPass(params.filter_cutoff_hz, sample_rate);
    const BiquadCoeffs wind_lp_coeffs = MakeLowPass(520.0, sample_rate);
    const BiquadCoeffs rumble_lp_coeffs = MakeLowPass(220.0, sample_rate);

    std::array<SplitMix64, kChannels> bed_rng{
        SplitMix64(kFixedSeed ^ (params.seed_salt * 1009ULL + 1ULL)),
        SplitMix64(kFixedSeed ^ (params.seed_salt * 1009ULL + 2ULL)),
    };
    std::array<SplitMix64, kChannels> wind_rng{
        SplitMix64(kFixedSeed ^ (params.seed_salt * 2017ULL + 11ULL)),
        SplitMix64(kFixedSeed ^ (params.seed_salt * 2017ULL + 12ULL)),
    };
    std::array<SplitMix64, kChannels> rain_rng{
        SplitMix64(kFixedSeed ^ (params.seed_salt * 3001ULL + 21ULL)),
        SplitMix64(kFixedSeed ^ (params.seed_salt * 3001ULL + 22ULL)),
    };
    std::array<SplitMix64, kChannels> crack_rng{
        SplitMix64(kFixedSeed ^ (params.seed_salt * 4003ULL + 31ULL)),
        SplitMix64(kFixedSeed ^ (params.seed_salt * 4003ULL + 32ULL)),
    };
    std::array<SplitMix64, kChannels> rumble_rng{
        SplitMix64(kFixedSeed ^ (params.seed_salt * 5009ULL + 41ULL)),
        SplitMix64(kFixedSeed ^ (params.seed_salt * 5009ULL + 42ULL)),
    };

    std::array<PinkNoiseState, kChannels> pink{};
    std::array<BiquadState, kChannels> env_lp_ambient{};
    std::array<BiquadState, kChannels> env_lp_thunder{};
    std::array<BiquadState, kChannels> wind_lp{};
    std::array<BiquadState, kChannels> rumble_lp{};

    std::vector<std::array<float, kChannels>> reverb_history(kReverbDelayFrames);
    std::size_t reverb_cursor = 0U;

    Audio::DuckParams duck_params;
    duck_params.attack_seconds = 0.05f;
    duck_params.release_seconds = 0.80f;
    duck_params.floor_gain = 0.50f;
    duck_params.music_floor_gain = 1.0f;
    Audio::MixerDucker ducker(duck_params);

    const float cue_gain = params.has_thunder ? ComputeThunderCueGain(params.thunder_magnitude,
                                                                      params.thunder_distance_m)
                                              : 0.0f;
    const auto onset_frame = static_cast<std::size_t>(std::max(0.0f, params.thunder_onset_seconds) *
                                                      static_cast<float>(kSampleRate));
    const auto end_frame =
        onset_frame + static_cast<std::size_t>(std::max(0.0f, params.thunder_active_seconds) *
                                               static_cast<float>(kSampleRate));
    const float frame_dt = 1.0f / static_cast<float>(kSampleRate);

    std::vector<float> stereo(kScenarioFrames * kChannels, 0.0f);
    for (std::size_t frame = 0U; frame < kScenarioFrames; ++frame) {
        if (params.has_thunder) {
            if (frame == onset_frame) {
                ducker.OnEventStart();
            }
            if (frame == end_frame) {
                ducker.OnEventEnd();
            }
            ducker.Advance(frame_dt);
        }

        const double fraction =
            static_cast<double>(frame) / static_cast<double>(kScenarioFrames - 1U);
        const double time_s = static_cast<double>(frame) / sample_rate;
        float wind_vol = 0.0f;
        float rain_vol = 0.0f;
        AudioModel::ReverbProxyParams proxy_params{};
        ComputeAtmosphereFrame(params, fraction, wind_vol, rain_vol, proxy_params);

        auto& echo = reverb_history[reverb_cursor];
        const float ambient_gain = params.ambient_bus_gain * ducker.AmbientGain();
        for (std::size_t ch = 0U; ch < kChannels; ++ch) {
            const double ambient_raw = SynthesizeAmbientLayer(params,
                                                              time_s,
                                                              wind_vol,
                                                              rain_vol,
                                                              bed_rng[ch],
                                                              wind_rng[ch],
                                                              rain_rng[ch],
                                                              pink[ch],
                                                              wind_lp[ch],
                                                              wind_lp_coeffs,
                                                              ch);
            const double ambient_filtered = env_lp_ambient[ch].Process(ambient_raw, env_lp_coeffs);
            const float ambient_bus = static_cast<float>(ambient_filtered * ambient_gain);
            const float reverbed =
                AudioModel::StepReverbProxySample(ambient_bus, echo[ch], proxy_params);

            const double thunder_raw = SynthesizeThunderSample(params,
                                                               time_s,
                                                               cue_gain,
                                                               crack_rng[ch],
                                                               rumble_rng[ch],
                                                               rumble_lp[ch],
                                                               rumble_lp_coeffs,
                                                               ch);
            const double thunder_filtered = env_lp_thunder[ch].Process(thunder_raw, env_lp_coeffs);
            const double events_bus =
                thunder_filtered * static_cast<double>(params.events_bus_gain);
            const double mixed = (static_cast<double>(reverbed) + events_bus) *
                                 static_cast<double>(params.sfx_bus_gain) *
                                 static_cast<double>(params.master_gain);
            stereo[frame * kChannels + ch] = static_cast<float>(std::clamp(mixed, -4.0, 4.0));
        }
        reverb_cursor = (reverb_cursor + 1U) % kReverbDelayFrames;
    }
    return stereo;
}

ScenarioMetrics AnalyzeStereoMetrics(const std::vector<float>& interleaved_stereo) {
    ScenarioMetrics metrics{};
    const std::size_t frame_count = interleaved_stereo.size() / kChannels;
    if (frame_count == 0U) {
        return metrics;
    }

    const double sample_rate = static_cast<double>(kSampleRate);
    const BiquadCoeffs low_lp_coeffs = MakeLowPass(kLowBandCutoffHz, sample_rate);
    const BiquadCoeffs mid_hp_coeffs = MakeHighPass(kLowBandCutoffHz, sample_rate);
    const BiquadCoeffs mid_lp_coeffs = MakeLowPass(kHighBandCutoffHz, sample_rate);
    const BiquadCoeffs high_hp_coeffs = MakeHighPass(kHighBandCutoffHz, sample_rate);

    std::array<BiquadState, kChannels> k_pre{};
    std::array<BiquadState, kChannels> k_rlb{};
    std::array<BiquadState, kChannels> low_lp{};
    std::array<BiquadState, kChannels> mid_hp{};
    std::array<BiquadState, kChannels> mid_lp{};
    std::array<BiquadState, kChannels> high_hp{};

    std::vector<double> k_prefix(frame_count + 1U, 0.0);
    double low_energy_sum = 0.0;
    double mid_energy_sum = 0.0;
    double high_energy_sum = 0.0;
    double max_abs = 0.0;

    for (std::size_t frame = 0U; frame < frame_count; ++frame) {
        double k_frame_sum = 0.0;
        for (std::size_t ch = 0U; ch < kChannels; ++ch) {
            const double sample = static_cast<double>(interleaved_stereo[frame * kChannels + ch]);
            max_abs = std::max(max_abs, std::fabs(sample));

            const double k_stage1 = k_pre[ch].Process(sample, kKWeightPreFilter);
            const double k_weighted = k_rlb[ch].Process(k_stage1, kKWeightRlbFilter);
            k_frame_sum += k_weighted * k_weighted;

            const double low = low_lp[ch].Process(sample, low_lp_coeffs);
            const double mid_stage1 = mid_hp[ch].Process(sample, mid_hp_coeffs);
            const double mid = mid_lp[ch].Process(mid_stage1, mid_lp_coeffs);
            const double high = high_hp[ch].Process(sample, high_hp_coeffs);

            low_energy_sum += low * low;
            mid_energy_sum += mid * mid;
            high_energy_sum += high * high;
        }
        k_prefix[frame + 1U] = k_prefix[frame] + k_frame_sum;
    }

    const std::vector<double> block_energies = ComputeBlockEnergies(k_prefix, frame_count);
    metrics.integrated_lufs = ComputeIntegratedLufs(block_energies);
    metrics.short_term_lra_lu = ComputeShortTermLra(block_energies);

    const double sample_count = static_cast<double>(frame_count * kChannels);
    metrics.band_low_db = EnergyToDb(low_energy_sum / sample_count);
    metrics.band_mid_db = EnergyToDb(mid_energy_sum / sample_count);
    metrics.band_high_db = EnergyToDb(high_energy_sum / sample_count);
    metrics.sample_peak_dbfs = 20.0 * std::log10(std::max(max_abs, kMinPeakFloor));
    return metrics;
}

RenderedScenario RunScenario(const ScenarioParams& params) {
    RenderedScenario rendered;
    rendered.params = params;
    rendered.interleaved_stereo = RenderScenarioStereo(params);
    rendered.metrics = AnalyzeStereoMetrics(rendered.interleaved_stereo);
    if (params.has_thunder) {
        rendered.thunder_cue_gain =
            ComputeThunderCueGain(params.thunder_magnitude, params.thunder_distance_m);
        rendered.flash_to_bang_s = ComputeFlashToBangDelaySeconds(params.thunder_distance_m);
    }
    return rendered;
}

} // namespace Luminumbra::Client::AudioRegression
