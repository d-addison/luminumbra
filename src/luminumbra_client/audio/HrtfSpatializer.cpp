#include "HrtfSpatializer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <glm/geometric.hpp>
#include <glm/vec3.hpp>
#include <span>

namespace Luminumbra::Client::Audio {

namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kInvSqrt2 = 0.70710678118654752440f;
constexpr float kHeadShadowDepth = 0.65f;
constexpr float kMinHeadShadowAlpha = 0.15f;
constexpr float kMaxHeadShadowAlpha = 1.85f;
constexpr float kMinHeadRadiusMeters = 1e-4f;
constexpr float kMinSpeedOfSoundMps = 1.0f;
constexpr float kMinSampleRateHz = 1000.0f;
constexpr float kEpsilon = 1e-6f;
constexpr std::size_t kDelayBufferMask = HrtfSpatializer::kDelayBufferSize - 1U;

static_assert((HrtfSpatializer::kDelayBufferSize & kDelayBufferMask) == 0U,
              "Delay buffer size must be a power of two");

struct ListenerBasis {
    glm::vec3 right{1.0f, 0.0f, 0.0f};
    glm::vec3 up{0.0f, 1.0f, 0.0f};
    glm::vec3 forward{0.0f, 0.0f, -1.0f};
};

struct LocalDirection {
    float x = 0.0f;
    float y = 0.0f;
    float z = 1.0f;
    float distance = 0.0f;
    glm::vec3 world_dir{0.0f, 0.0f, -1.0f};
};

struct FractionalDelayParams {
    std::size_t integer_delay = 0;
    float allpass_coeff = 0.0f;
};

struct HeadShadowCoeffs {
    float b0 = 1.0f;
    float b1 = 0.0f;
    float a1 = 0.0f;
};

struct StereoGains {
    float left = kInvSqrt2;
    float right = kInvSqrt2;
};

struct PlanarStereoWriter {
    std::span<float> left{};
    std::span<float> right{};

    void clear() const noexcept {
        std::fill(left.begin(), left.end(), 0.0f);
        std::fill(right.begin(), right.end(), 0.0f);
    }

    [[nodiscard]] std::size_t frame_count() const noexcept {
        return std::min(left.size(), right.size());
    }

    void accumulate(std::size_t frame, float sample_left, float sample_right) const noexcept {
        left[frame] += sample_left;
        right[frame] += sample_right;
    }
};

struct InterleavedStereoWriter {
    std::span<float> interleaved{};

    void clear() const noexcept {
        std::fill(interleaved.begin(), interleaved.end(), 0.0f);
    }

    [[nodiscard]] std::size_t frame_count() const noexcept {
        return interleaved.size() / 2U;
    }

    void accumulate(std::size_t frame, float sample_left, float sample_right) const noexcept {
        const std::size_t base = frame * 2U;
        interleaved[base] += sample_left;
        interleaved[base + 1U] += sample_right;
    }
};

bool is_finite_vec3(const glm::vec3& v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

glm::vec3 safe_normalize(const glm::vec3& v, const glm::vec3& fallback) noexcept {
    if (!is_finite_vec3(v)) {
        return fallback;
    }
    const float len = glm::length(v);
    if (!std::isfinite(len) || len <= kEpsilon) {
        return fallback;
    }
    return v / len;
}

float sanitize_positive(float value, float floor_value, float fallback) noexcept {
    if (!std::isfinite(value) || value <= 0.0f) {
        return fallback;
    }
    return std::max(value, floor_value);
}

float sanitize_gain(float gain) noexcept {
    if (!std::isfinite(gain) || gain <= 0.0f) {
        return 0.0f;
    }
    return gain;
}

ListenerBasis build_listener_basis(const SpatialListener& listener) noexcept {
    const glm::vec3 fwd = safe_normalize(listener.forward, glm::vec3{0.0f, 0.0f, -1.0f});
    glm::vec3 up_hint = safe_normalize(listener.up, glm::vec3{0.0f, 1.0f, 0.0f});
    glm::vec3 right_raw = glm::cross(fwd, up_hint);
    if (glm::length(right_raw) <= kEpsilon) {
        up_hint =
            (std::fabs(fwd.x) < 0.9f) ? glm::vec3{1.0f, 0.0f, 0.0f} : glm::vec3{0.0f, 0.0f, 1.0f};
        right_raw = glm::cross(fwd, up_hint);
    }
    const glm::vec3 right = safe_normalize(right_raw, glm::vec3{1.0f, 0.0f, 0.0f});
    const glm::vec3 true_up = safe_normalize(glm::cross(right, fwd), glm::vec3{0.0f, 1.0f, 0.0f});
    return ListenerBasis{right, true_up, fwd};
}

LocalDirection compute_local_direction(const SpatialListener& listener,
                                       const SpatialSource& source,
                                       const ListenerBasis& basis) noexcept {
    LocalDirection result{};
    if (!is_finite_vec3(listener.position) || !is_finite_vec3(source.position)) {
        result.world_dir = basis.forward;
        return result;
    }
    const glm::vec3 delta = source.position - listener.position;
    const float dist = glm::length(delta);
    if (!std::isfinite(dist) || dist <= kEpsilon) {
        result.distance = 0.0f;
        result.world_dir = basis.forward;
        return result;
    }
    const glm::vec3 dir = delta / dist;
    result.distance = dist;
    result.world_dir = dir;
    result.x = std::clamp(glm::dot(dir, basis.right), -1.0f, 1.0f);
    result.y = std::clamp(glm::dot(dir, basis.up), -1.0f, 1.0f);
    result.z = std::clamp(glm::dot(dir, basis.forward), -1.0f, 1.0f);
    return result;
}

float compute_distance_attenuation(const SpatialSource& source, float distance) noexcept {
    if (source.mono_centered) {
        return 1.0f;
    }
    if (!std::isfinite(distance)) {
        return 0.0f;
    }
    const float d_min = sanitize_positive(source.min_distance, 1e-4f, 1.0f);
    const float d_max = std::max(sanitize_positive(source.max_distance, d_min, d_min), d_min);
    if (distance <= d_min) {
        return 1.0f;
    }
    if (distance >= d_max) {
        return 0.0f;
    }
    if (d_max - d_min <= kEpsilon) {
        return 0.0f;
    }
    const float inverse_falloff = d_min / distance;
    const float edge_taper = (d_max - distance) / (d_max - d_min);
    return std::clamp(inverse_falloff * edge_taper, 0.0f, 1.0f);
}

float compute_doppler_ratio(const SpatialListener& listener,
                            const SpatialSource& source,
                            const glm::vec3& unit_dir_to_source,
                            float speed_of_sound_mps) noexcept {
    if (source.mono_centered) {
        return 1.0f;
    }
    if (!std::isfinite(listener.doppler_scale) || listener.doppler_scale <= 0.0f) {
        return 1.0f;
    }
    if (!is_finite_vec3(listener.velocity) || !is_finite_vec3(source.velocity)) {
        return 1.0f;
    }
    const float c = sanitize_positive(speed_of_sound_mps, kMinSpeedOfSoundMps, 343.0f);
    const float scale = std::clamp(listener.doppler_scale, 0.0f, 4.0f);
    const float v_listener =
        std::clamp(glm::dot(listener.velocity, unit_dir_to_source) * scale, -0.5f * c, 0.5f * c);
    const float v_source =
        std::clamp(glm::dot(source.velocity, unit_dir_to_source) * scale, -0.5f * c, 0.5f * c);
    return std::clamp((c + v_listener) / (c + v_source), 0.5f, 2.0f);
}

float compute_head_shadow_warp_k(float head_radius_m,
                                 float speed_of_sound_mps,
                                 float sample_rate_hz) noexcept {
    const float f0 = speed_of_sound_mps / (kPi * head_radius_m);
    const float omega_norm = std::clamp(kPi * f0 / sample_rate_hz, 1e-4f, 0.49f * kPi);
    return std::tan(omega_norm);
}

HeadShadowCoeffs compute_head_shadow_coeffs(float alpha, float warp_k) noexcept {
    const float inv_denom = 1.0f / (1.0f + warp_k);
    HeadShadowCoeffs coeffs{};
    coeffs.b0 = (alpha + warp_k) * inv_denom;
    coeffs.b1 = (warp_k - alpha) * inv_denom;
    coeffs.a1 = (warp_k - 1.0f) * inv_denom;
    return coeffs;
}

float broadband_filter_energy(const HeadShadowCoeffs& coeffs) noexcept {
    const float h0 = coeffs.b0;
    const float h1 = coeffs.b1 - coeffs.a1 * coeffs.b0;
    const float denom = std::max(1.0f - coeffs.a1 * coeffs.a1, 1e-6f);
    return h0 * h0 + (h1 * h1) / denom;
}

FractionalDelayParams compute_fractional_delay(float delay_samples) noexcept {
    const float max_delay = static_cast<float>(HrtfSpatializer::kDelayBufferSize - 4U);
    const float clamped = std::clamp(delay_samples, 0.0f, max_delay);
    // 1-sample base delay keeps the Thiran 1st-order all-pass fractional delay in [0.5, 1.5),
    // giving exact unity magnitude across all frequencies and zero-ripple integer alignment.
    const float total_delay = clamped + 1.0f;
    const float floored = std::floor(total_delay - 0.5f);
    const auto integer_delay = static_cast<std::size_t>(std::max(0.0f, floored));
    const float frac = total_delay - static_cast<float>(integer_delay);
    const float coeff = (1.0f - frac) / (1.0f + frac);
    return FractionalDelayParams{integer_delay, coeff};
}

StereoGains compute_speaker_pan_gains(float local_x) noexcept {
    const float pan = std::clamp(local_x, -1.0f, 1.0f);
    if (pan == 0.0f) {
        return StereoGains{kInvSqrt2, kInvSqrt2};
    }
    const float abs_pan = std::fabs(pan);
    const float pan_angle = (1.0f - abs_pan) * (0.25f * kPi);
    const float strong = std::cos(pan_angle);
    const float weak = std::sin(pan_angle);
    if (pan > 0.0f) {
        return StereoGains{weak, strong};
    }
    return StereoGains{strong, weak};
}

float sample_mono_input(std::span<const float> mono_samples,
                        std::size_t frame,
                        float doppler_ratio) noexcept {
    if (mono_samples.empty()) {
        return 0.0f;
    }
    if (std::fabs(doppler_ratio - 1.0f) <= kEpsilon) {
        return (frame < mono_samples.size()) ? mono_samples[frame] : 0.0f;
    }
    const float pos = static_cast<float>(frame) * doppler_ratio;
    if (!std::isfinite(pos) || pos < 0.0f) {
        return 0.0f;
    }
    const auto index0 = static_cast<std::size_t>(pos);
    if (index0 >= mono_samples.size()) {
        return 0.0f;
    }
    const float frac = pos - static_cast<float>(index0);
    const float s0 = mono_samples[index0];
    const float s1 = (index0 + 1U < mono_samples.size()) ? mono_samples[index0 + 1U] : 0.0f;
    return s0 + (s1 - s0) * frac;
}

BinauralCues evaluate_cues_with_local(const SpatialListener& listener,
                                      const SpatialSource& source,
                                      const HrtfSpatializerConfig& config,
                                      const LocalDirection& local) noexcept {
    const float head_radius =
        sanitize_positive(config.head_radius_m, kMinHeadRadiusMeters, 0.0875f);
    const float speed_of_sound =
        sanitize_positive(config.speed_of_sound_mps, kMinSpeedOfSoundMps, 343.0f);
    const float sample_rate = sanitize_positive(listener.sample_rate, kMinSampleRateHz, 48000.0f);

    BinauralCues cues{};
    cues.distance_attenuation = compute_distance_attenuation(source, local.distance);
    cues.doppler_ratio = compute_doppler_ratio(listener, source, local.world_dir, speed_of_sound);

    if (source.mono_centered) {
        return cues;
    }

    cues.azimuth_rad = std::atan2(local.x, local.z);
    cues.elevation_rad = std::asin(local.y);
    cues.lateral_angle_rad = std::asin(local.x);
    cues.itd_seconds =
        HrtfSpatializer::woodworth_itd_seconds(cues.lateral_angle_rad, head_radius, speed_of_sound);

    const float rear_amount = std::max(0.0f, -local.z);
    const float pinna_scale =
        std::clamp(1.0f + 0.10f * local.y - 0.15f * rear_amount, 0.70f, 1.15f);
    cues.right_head_shadow_alpha = std::clamp((1.0f + kHeadShadowDepth * local.x) * pinna_scale,
                                              kMinHeadShadowAlpha,
                                              kMaxHeadShadowAlpha);
    cues.left_head_shadow_alpha = std::clamp((1.0f - kHeadShadowDepth * local.x) * pinna_scale,
                                             kMinHeadShadowAlpha,
                                             kMaxHeadShadowAlpha);

    const float warp_k = compute_head_shadow_warp_k(head_radius, speed_of_sound, sample_rate);
    const HeadShadowCoeffs left_coeffs =
        compute_head_shadow_coeffs(cues.left_head_shadow_alpha, warp_k);
    const HeadShadowCoeffs right_coeffs =
        compute_head_shadow_coeffs(cues.right_head_shadow_alpha, warp_k);
    const float left_energy = std::max(broadband_filter_energy(left_coeffs), 1e-12f);
    const float right_energy = std::max(broadband_filter_energy(right_coeffs), 1e-12f);
    cues.expected_ild_db = 10.0f * std::log10(right_energy / left_energy);
    return cues;
}

} // namespace

void HrtfSpatializer::SourceSlot::clear_dsp() noexcept {
    write_pos = 0;
    delay_line.fill(0.0f);
    left_allpass = AllpassState{};
    right_allpass = AllpassState{};
    left_filter = FirstOrderFilterState{};
    right_filter = FirstOrderFilterState{};
}

HrtfSpatializer::HrtfSpatializer(const HrtfSpatializerConfig& config) {
    configure(config);
}

void HrtfSpatializer::configure(const HrtfSpatializerConfig& config) {
    m_config = config;
    m_slots.assign(m_config.max_active_sources, SourceSlot{});
    m_selected.clear();
    m_selected.reserve(m_config.max_active_sources);
    m_block_counter = 0;
}

void HrtfSpatializer::set_mode(SpatializerMode mode) noexcept {
    m_config.mode = mode;
}

void HrtfSpatializer::reset() noexcept {
    for (SourceSlot& slot : m_slots) {
        slot.source_id = 0;
        slot.last_used_block = 0;
        slot.occupied = false;
        slot.clear_dsp();
    }
    m_block_counter = 0;
}

float HrtfSpatializer::woodworth_itd_seconds(float lateral_angle_rad,
                                             float head_radius_m,
                                             float speed_of_sound_mps) noexcept {
    if (!std::isfinite(lateral_angle_rad)) {
        return 0.0f;
    }
    const float head_radius = sanitize_positive(head_radius_m, kMinHeadRadiusMeters, 0.0875f);
    const float speed_of_sound = sanitize_positive(speed_of_sound_mps, kMinSpeedOfSoundMps, 343.0f);
    const float clamped_theta = std::clamp(lateral_angle_rad, -0.5f * kPi, 0.5f * kPi);
    return (head_radius / speed_of_sound) * (clamped_theta + std::sin(clamped_theta));
}

BinauralCues HrtfSpatializer::compute_binaural_cues(const SpatialListener& listener,
                                                    const SpatialSource& source,
                                                    const HrtfSpatializerConfig& config) {
    const ListenerBasis basis = build_listener_basis(listener);
    const LocalDirection local = compute_local_direction(listener, source, basis);
    return evaluate_cues_with_local(listener, source, config, local);
}

std::size_t HrtfSpatializer::select_sources(const SpatialListener& listener,
                                            std::span<const SpatialSourceBlock> sources,
                                            std::size_t& out_dropped) noexcept {
    out_dropped = 0;
    m_selected.clear();

    const ListenerBasis basis = build_listener_basis(listener);
    const std::size_t limit = m_config.max_active_sources;

    const auto is_higher_priority = [](const SelectedCandidate& a,
                                       const SelectedCandidate& b) noexcept -> bool {
        if (a.mono_centered != b.mono_centered) {
            return a.mono_centered;
        }
        if (a.effective_gain != b.effective_gain) {
            return a.effective_gain > b.effective_gain;
        }
        if (a.source_id != b.source_id) {
            return a.source_id < b.source_id;
        }
        return a.input_index < b.input_index;
    };

    for (std::size_t index = 0; index < sources.size(); ++index) {
        const SpatialSource& source = sources[index].source;
        if (!source.enabled) {
            continue;
        }
        if (limit == 0U) {
            ++out_dropped;
            continue;
        }

        const LocalDirection local = compute_local_direction(listener, source, basis);
        const float attenuation = compute_distance_attenuation(source, local.distance);
        const float effective_gain = sanitize_gain(source.gain) * attenuation;

        SelectedCandidate candidate{};
        candidate.input_index = index;
        candidate.source_id = source.id;
        candidate.effective_gain = effective_gain;
        candidate.distance_attenuation = attenuation;
        candidate.mono_centered = source.mono_centered;

        if (m_selected.size() < limit) {
            m_selected.push_back(candidate);
        } else {
            ++out_dropped;
            std::size_t worst_index = 0;
            for (std::size_t slot_index = 1; slot_index < m_selected.size(); ++slot_index) {
                if (is_higher_priority(m_selected[worst_index], m_selected[slot_index])) {
                    worst_index = slot_index;
                }
            }
            if (is_higher_priority(candidate, m_selected[worst_index])) {
                m_selected[worst_index] = candidate;
            }
        }
    }

    // Deterministic accumulation order independent of input permutation.
    std::sort(m_selected.begin(),
              m_selected.end(),
              [](const SelectedCandidate& a, const SelectedCandidate& b) noexcept -> bool {
                  if (a.source_id != b.source_id) {
                      return a.source_id < b.source_id;
                  }
                  return a.input_index < b.input_index;
              });

    return m_selected.size();
}

HrtfSpatializer::SourceSlot& HrtfSpatializer::acquire_slot(std::uint64_t source_id) noexcept {
    // Reuse an existing slot for this source ID if not already claimed this block.
    for (SourceSlot& slot : m_slots) {
        if (slot.occupied && slot.source_id == source_id &&
            slot.last_used_block != m_block_counter) {
            slot.last_used_block = m_block_counter;
            return slot;
        }
    }

    // Otherwise prefer the first unoccupied slot.
    for (SourceSlot& slot : m_slots) {
        if (!slot.occupied) {
            slot.occupied = true;
            slot.source_id = source_id;
            slot.last_used_block = m_block_counter;
            slot.clear_dsp();
            return slot;
        }
    }

    // Evict the least-recently-used slot from a previous block.
    std::size_t victim = 0;
    bool found_previous = false;
    for (std::size_t index = 0; index < m_slots.size(); ++index) {
        if (m_slots[index].last_used_block == m_block_counter) {
            continue;
        }
        if (!found_previous || m_slots[index].last_used_block < m_slots[victim].last_used_block) {
            victim = index;
            found_previous = true;
        }
    }

    SourceSlot& slot = m_slots[victim];
    slot.occupied = true;
    slot.source_id = source_id;
    slot.last_used_block = m_block_counter;
    slot.clear_dsp();
    return slot;
}

template<typename StereoWriter>
BlockRenderStats HrtfSpatializer::render_block_impl(const SpatialListener& listener,
                                                    std::span<const SpatialSourceBlock> sources,
                                                    const StereoWriter& writer) {
    writer.clear();

    BlockRenderStats stats{};
    stats.effective_mode = m_config.mode;
    stats.hrtf_bypassed = m_config.hrtf_bypass_for_testing;

    ++m_block_counter;

    std::size_t dropped = 0;
    const std::size_t selected_count = select_sources(listener, sources, dropped);
    stats.rendered_sources = selected_count;
    stats.dropped_sources = dropped;

    const std::size_t frame_count = writer.frame_count();
    if (frame_count == 0U || selected_count == 0U) {
        return stats;
    }

    const ListenerBasis basis = build_listener_basis(listener);
    const float head_radius =
        sanitize_positive(m_config.head_radius_m, kMinHeadRadiusMeters, 0.0875f);
    const float speed_of_sound =
        sanitize_positive(m_config.speed_of_sound_mps, kMinSpeedOfSoundMps, 343.0f);
    const float sample_rate = sanitize_positive(listener.sample_rate, kMinSampleRateHz, 48000.0f);
    const float warp_k = compute_head_shadow_warp_k(head_radius, speed_of_sound, sample_rate);

    for (std::size_t sel_index = 0; sel_index < selected_count; ++sel_index) {
        const SelectedCandidate& selected = m_selected[sel_index];
        const SpatialSourceBlock& input_block = sources[selected.input_index];
        const SpatialSource& source = input_block.source;
        const std::span<const float> mono = input_block.mono_samples;

        // UI/music centered path: strictly L == R, zero ITD, unaffected by listener orientation.
        if (source.mono_centered) {
            const float center_gain = sanitize_gain(source.gain) * kInvSqrt2;
            for (std::size_t frame = 0; frame < frame_count; ++frame) {
                const float sample = (frame < mono.size()) ? mono[frame] * center_gain : 0.0f;
                writer.accumulate(frame, sample, sample);
            }
            continue;
        }

        const LocalDirection local = compute_local_direction(listener, source, basis);
        const BinauralCues cues = evaluate_cues_with_local(listener, source, m_config, local);
        const float combined_gain = sanitize_gain(source.gain) * cues.distance_attenuation;

        // Test bypass path: skips HRTF ITD and head-shadow ILD filtering for negative controls.
        if (m_config.hrtf_bypass_for_testing) {
            const float bypass_gain = combined_gain * kInvSqrt2;
            for (std::size_t frame = 0; frame < frame_count; ++frame) {
                const float sample =
                    sample_mono_input(mono, frame, cues.doppler_ratio) * bypass_gain;
                writer.accumulate(frame, sample, sample);
            }
            continue;
        }

        // Speakers mode: constant-power stereo panning with zero ITD and no pinna filtering.
        if (m_config.mode == SpatializerMode::SpeakersPan) {
            const StereoGains pan = compute_speaker_pan_gains(local.x);
            const float gain_left = combined_gain * pan.left;
            const float gain_right = combined_gain * pan.right;
            for (std::size_t frame = 0; frame < frame_count; ++frame) {
                const float sample = sample_mono_input(mono, frame, cues.doppler_ratio);
                writer.accumulate(frame, sample * gain_left, sample * gain_right);
            }
            continue;
        }

        // HeadphonesHrtf mode: fractional all-pass Woodworth ITD + Brown-Duda head-shadow filter.
        SourceSlot& slot = acquire_slot(source.id);
        const float itd_samples = std::fabs(cues.itd_seconds) * sample_rate;
        const float delay_left_samples = (cues.itd_seconds >= 0.0f) ? itd_samples : 0.0f;
        const float delay_right_samples = (cues.itd_seconds < 0.0f) ? itd_samples : 0.0f;

        const FractionalDelayParams delay_left = compute_fractional_delay(delay_left_samples);
        const FractionalDelayParams delay_right = compute_fractional_delay(delay_right_samples);
        const HeadShadowCoeffs left_coeffs =
            compute_head_shadow_coeffs(cues.left_head_shadow_alpha, warp_k);
        const HeadShadowCoeffs right_coeffs =
            compute_head_shadow_coeffs(cues.right_head_shadow_alpha, warp_k);
        const float scale_gain = combined_gain * kInvSqrt2;

        for (std::size_t frame = 0; frame < frame_count; ++frame) {
            const float dry = sample_mono_input(mono, frame, cues.doppler_ratio) * scale_gain;
            const std::size_t write_index = slot.write_pos & kDelayBufferMask;
            slot.delay_line[write_index] = dry;

            const std::size_t left_read_index =
                (write_index + kDelayBufferSize - delay_left.integer_delay) & kDelayBufferMask;
            const std::size_t right_read_index =
                (write_index + kDelayBufferSize - delay_right.integer_delay) & kDelayBufferMask;

            const float left_tap = slot.delay_line[left_read_index];
            const float left_delayed = delay_left.allpass_coeff * left_tap +
                                       slot.left_allpass.prev_in -
                                       delay_left.allpass_coeff * slot.left_allpass.prev_out;
            slot.left_allpass.prev_in = left_tap;
            slot.left_allpass.prev_out = left_delayed;

            const float right_tap = slot.delay_line[right_read_index];
            const float right_delayed = delay_right.allpass_coeff * right_tap +
                                        slot.right_allpass.prev_in -
                                        delay_right.allpass_coeff * slot.right_allpass.prev_out;
            slot.right_allpass.prev_in = right_tap;
            slot.right_allpass.prev_out = right_delayed;

            const float left_out = left_coeffs.b0 * left_delayed +
                                   left_coeffs.b1 * slot.left_filter.prev_in -
                                   left_coeffs.a1 * slot.left_filter.prev_out;
            slot.left_filter.prev_in = left_delayed;
            slot.left_filter.prev_out = left_out;

            const float right_out = right_coeffs.b0 * right_delayed +
                                    right_coeffs.b1 * slot.right_filter.prev_in -
                                    right_coeffs.a1 * slot.right_filter.prev_out;
            slot.right_filter.prev_in = right_delayed;
            slot.right_filter.prev_out = right_out;

            slot.write_pos = (write_index + 1U) & kDelayBufferMask;
            writer.accumulate(frame, left_out, right_out);
        }
    }

    return stats;
}

BlockRenderStats HrtfSpatializer::render_block(const SpatialListener& listener,
                                               std::span<const SpatialSourceBlock> sources,
                                               std::span<float> out_left,
                                               std::span<float> out_right) {
    return render_block_impl(listener, sources, PlanarStereoWriter{out_left, out_right});
}

BlockRenderStats HrtfSpatializer::render_block(const SpatialListener& listener,
                                               std::span<const SpatialSourceBlock> sources,
                                               std::span<float> out_interleaved_stereo) {
    return render_block_impl(listener, sources, InterleavedStereoWriter{out_interleaved_stereo});
}

BlockRenderStats HrtfSpatializer::render_block(const SpatialListener& listener,
                                               const SpatialSource& source,
                                               std::span<const float> mono_samples,
                                               std::span<float> out_left,
                                               std::span<float> out_right) {
    const std::array<SpatialSourceBlock, 1> single{SpatialSourceBlock{source, mono_samples}};
    return render_block(listener, std::span<const SpatialSourceBlock>{single}, out_left, out_right);
}

BlockRenderStats HrtfSpatializer::render_block(const SpatialListener& listener,
                                               const SpatialSource& source,
                                               std::span<const float> mono_samples,
                                               std::span<float> out_interleaved_stereo) {
    const std::array<SpatialSourceBlock, 1> single{SpatialSourceBlock{source, mono_samples}};
    return render_block(
        listener, std::span<const SpatialSourceBlock>{single}, out_interleaved_stereo);
}

} // namespace Luminumbra::Client::Audio
