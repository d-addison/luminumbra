#include "luminumbra_client/audio/HrtfSpatializer.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <glm/vec3.hpp>
#include <span>
#include <vector>

namespace {

using Luminumbra::Client::Audio::BinauralCues;
using Luminumbra::Client::Audio::BlockRenderStats;
using Luminumbra::Client::Audio::HrtfSpatializer;
using Luminumbra::Client::Audio::HrtfSpatializerConfig;
using Luminumbra::Client::Audio::SpatializerMode;
using Luminumbra::Client::Audio::SpatialListener;
using Luminumbra::Client::Audio::SpatialSource;
using Luminumbra::Client::Audio::SpatialSourceBlock;

constexpr float kPi = 3.14159265358979323846f;
constexpr float kSampleRateHz = 48000.0f;
constexpr std::size_t kImpulseBlockFrames = 256;

float deg_to_rad(float degrees) {
    return degrees * (kPi / 180.0f);
}

SpatialListener default_listener() {
    SpatialListener listener{};
    listener.position = glm::vec3{0.0f, 0.0f, 0.0f};
    listener.forward = glm::vec3{0.0f, 0.0f, -1.0f};
    listener.up = glm::vec3{0.0f, 1.0f, 0.0f};
    listener.velocity = glm::vec3{0.0f, 0.0f, 0.0f};
    listener.doppler_scale = 1.0f;
    listener.sample_rate = kSampleRateHz;
    return listener;
}

// Position on a sphere of `radius` around the origin for horizontal azimuth (+right)
// and elevation (+up) relative to forward = (0, 0, -1).
glm::vec3 source_position_from_angles(float azimuth_deg, float elevation_deg, float radius) {
    const float az = deg_to_rad(azimuth_deg);
    const float el = deg_to_rad(elevation_deg);
    const float cos_el = std::cos(el);
    return glm::vec3{
        radius * std::sin(az) * cos_el,
        radius * std::sin(el),
        -radius * std::cos(az) * cos_el,
    };
}

std::vector<float> make_unit_impulse(std::size_t frame_count, std::size_t impulse_frame = 0) {
    std::vector<float> mono(frame_count, 0.0f);
    if (impulse_frame < frame_count) {
        mono[impulse_frame] = 1.0f;
    }
    return mono;
}

std::vector<float> make_deterministic_burst(std::size_t frame_count) {
    std::vector<float> mono(frame_count, 0.0f);
    for (std::size_t i = 0; i < frame_count; ++i) {
        if (i < 48U) {
            const float t = static_cast<float>(i) / kSampleRateHz;
            const float env = 1.0f - (static_cast<float>(i) / 48.0f);
            mono[i] = env * (0.6f * std::sin(2.0f * kPi * 600.0f * t) +
                             0.4f * std::cos(2.0f * kPi * 3200.0f * t));
        }
    }
    return mono;
}

// Estimate interaural time difference (t_left - t_right) in milliseconds using
// cross-correlation peak detection with parabolic sub-sample refinement.
float measure_itd_ms(std::span<const float> left,
                     std::span<const float> right,
                     float sample_rate_hz) {
    const std::size_t count = std::min(left.size(), right.size());
    constexpr int kMaxLag = 64;
    const auto compute_corr = [&](int lag) -> double {
        double sum = 0.0;
        for (std::size_t i = 0; i < count; ++i) {
            const int j = static_cast<int>(i) + lag;
            if (j >= 0 && j < static_cast<int>(count)) {
                sum += static_cast<double>(left[static_cast<std::size_t>(j)]) *
                       static_cast<double>(right[i]);
            }
        }
        return sum;
    };

    int best_lag = 0;
    double best_corr = -1e30;
    for (int lag = -kMaxLag; lag <= kMaxLag; ++lag) {
        const double corr = compute_corr(lag);
        if (corr > best_corr) {
            best_corr = corr;
            best_lag = lag;
        }
    }

    double refined_lag = static_cast<double>(best_lag);
    if (best_lag > -kMaxLag && best_lag < kMaxLag) {
        const double prev = compute_corr(best_lag - 1);
        const double curr = best_corr;
        const double next = compute_corr(best_lag + 1);
        const double denom = prev - 2.0 * curr + next;
        if (std::fabs(denom) > 1e-12) {
            const double offset = 0.5 * (prev - next) / denom;
            refined_lag += std::clamp(offset, -0.5, 0.5);
        }
    }
    return static_cast<float>((refined_lag / static_cast<double>(sample_rate_hz)) * 1000.0);
}

// Broadband interaural level difference in dB: positive when right ear is louder than left ear.
float measure_ild_db(std::span<const float> left, std::span<const float> right) {
    const std::size_t count = std::min(left.size(), right.size());
    double energy_left = 0.0;
    double energy_right = 0.0;
    for (std::size_t i = 0; i < count; ++i) {
        energy_left += static_cast<double>(left[i]) * static_cast<double>(left[i]);
        energy_right += static_cast<double>(right[i]) * static_cast<double>(right[i]);
    }
    const double safe_left = std::max(energy_left, 1e-30);
    const double safe_right = std::max(energy_right, 1e-30);
    return static_cast<float>(10.0 * std::log10(safe_right / safe_left));
}

float dft_magnitude_db(std::span<const float> samples, float frequency_hz, float sample_rate_hz) {
    double real_part = 0.0;
    double imag_part = 0.0;
    const double omega = 2.0 * static_cast<double>(kPi) * static_cast<double>(frequency_hz) /
                         static_cast<double>(sample_rate_hz);
    for (std::size_t i = 0; i < samples.size(); ++i) {
        const double angle = omega * static_cast<double>(i);
        const double value = static_cast<double>(samples[i]);
        real_part += value * std::cos(angle);
        imag_part -= value * std::sin(angle);
    }
    const double mag_sq = std::max(real_part * real_part + imag_part * imag_part, 1e-30);
    return static_cast<float>(10.0 * std::log10(mag_sq));
}

struct ImpulseMeasurement {
    float itd_ms = 0.0f;
    float ild_db = 0.0f;
    float expected_itd_ms = 0.0f;
    float expected_ild_db = 0.0f;
    BlockRenderStats stats{};
};

ImpulseMeasurement render_azimuth_impulse(const HrtfSpatializerConfig& config, float azimuth_deg) {
    HrtfSpatializer spatializer(config);
    const SpatialListener listener = default_listener();
    SpatialSource source{};
    source.id = 1;
    source.position = source_position_from_angles(azimuth_deg, 0.0f, 2.0f);
    source.gain = 1.0f;
    source.min_distance = 1.0f;
    source.max_distance = 100.0f;

    const std::vector<float> impulse = make_unit_impulse(kImpulseBlockFrames);
    std::vector<float> out_left(kImpulseBlockFrames, 0.0f);
    std::vector<float> out_right(kImpulseBlockFrames, 0.0f);

    const BlockRenderStats stats =
        spatializer.render_block(listener, source, impulse, out_left, out_right);
    const BinauralCues cues = HrtfSpatializer::compute_binaural_cues(listener, source, config);

    ImpulseMeasurement result{};
    result.itd_ms = measure_itd_ms(out_left, out_right, listener.sample_rate);
    result.ild_db = measure_ild_db(out_left, out_right);
    result.expected_itd_ms = cues.itd_seconds * 1000.0f;
    result.expected_ild_db = cues.expected_ild_db;
    result.stats = stats;
    return result;
}

bool passes_hrtf_itd_ild_contract(const ImpulseMeasurement& measurement) {
    const bool itd_matches = std::fabs(measurement.itd_ms - measurement.expected_itd_ms) <= 0.025f;
    const bool itd_significant = measurement.itd_ms > 0.50f;
    const bool ild_matches = std::fabs(measurement.ild_db - measurement.expected_ild_db) <= 0.25f;
    const bool ild_significant = measurement.ild_db > 8.0f;
    return itd_matches && itd_significant && ild_matches && ild_significant;
}

TEST(HrtfSpatializerTest, ImpulseRenderMatchesWoodworthItdAndSphericalHeadIld) {
    const HrtfSpatializerConfig config{};

    struct AzimuthExpectation {
        float azimuth_deg = 0.0f;
        float min_abs_ild_db = 0.0f;
        float itd_tolerance_ms = 0.025f;
    };

    const std::array<AzimuthExpectation, 4> cases{{
        {0.0f, 0.0f, 0.01f},
        {45.0f, 4.0f, 0.025f},
        {90.0f, 8.0f, 0.025f},
        {-90.0f, 8.0f, 0.025f},
    }};

    float ild_45_db = 0.0f;
    float ild_90_db = 0.0f;

    for (const AzimuthExpectation& test_case : cases) {
        const ImpulseMeasurement m = render_azimuth_impulse(config, test_case.azimuth_deg);
        EXPECT_EQ(m.stats.rendered_sources, 1U);
        EXPECT_EQ(m.stats.dropped_sources, 0U);
        EXPECT_EQ(m.stats.effective_mode, SpatializerMode::HeadphonesHrtf);
        EXPECT_FALSE(m.stats.hrtf_bypassed);

        const float woodworth_ms =
            HrtfSpatializer::woodworth_itd_seconds(deg_to_rad(test_case.azimuth_deg),
                                                   config.head_radius_m,
                                                   config.speed_of_sound_mps) *
            1000.0f;
        EXPECT_NEAR(m.expected_itd_ms, woodworth_ms, 1e-4f);
        EXPECT_NEAR(m.itd_ms, woodworth_ms, test_case.itd_tolerance_ms)
            << "azimuth_deg=" << test_case.azimuth_deg;
        EXPECT_NEAR(m.ild_db, m.expected_ild_db, 0.25f) << "azimuth_deg=" << test_case.azimuth_deg;

        if (test_case.azimuth_deg == 0.0f) {
            EXPECT_NEAR(m.itd_ms, 0.0f, 0.005f);
            EXPECT_NEAR(m.ild_db, 0.0f, 0.05f);
        } else if (test_case.azimuth_deg > 0.0f) {
            EXPECT_GT(m.itd_ms, 0.0f);
            EXPECT_GT(m.ild_db, test_case.min_abs_ild_db);
        } else {
            EXPECT_LT(m.itd_ms, 0.0f);
            EXPECT_LT(m.ild_db, -test_case.min_abs_ild_db);
        }

        if (test_case.azimuth_deg == 45.0f) {
            ild_45_db = m.ild_db;
        }
        if (test_case.azimuth_deg == 90.0f) {
            ild_90_db = m.ild_db;
            EXPECT_GE(m.itd_ms, 0.63f);
            EXPECT_LE(m.itd_ms, 0.68f);
        }
        if (test_case.azimuth_deg == -90.0f) {
            EXPECT_LE(m.itd_ms, -0.63f);
            EXPECT_GE(m.itd_ms, -0.68f);
        }
    }

    EXPECT_GT(ild_90_db, ild_45_db);
}

TEST(HrtfSpatializerTest, ContralateralHeadShadowLowPassesHighFrequencies) {
    const HrtfSpatializerConfig config{};
    HrtfSpatializer spatializer(config);
    const SpatialListener listener = default_listener();

    SpatialSource source{};
    source.id = 7;
    source.position = source_position_from_angles(90.0f, 0.0f, 2.0f);

    const std::vector<float> impulse = make_unit_impulse(kImpulseBlockFrames);
    std::vector<float> out_left(kImpulseBlockFrames, 0.0f);
    std::vector<float> out_right(kImpulseBlockFrames, 0.0f);
    spatializer.render_block(listener, source, impulse, out_left, out_right);

    const float ild_500_hz = dft_magnitude_db(out_right, 500.0f, listener.sample_rate) -
                             dft_magnitude_db(out_left, 500.0f, listener.sample_rate);
    const float ild_4000_hz = dft_magnitude_db(out_right, 4000.0f, listener.sample_rate) -
                              dft_magnitude_db(out_left, 4000.0f, listener.sample_rate);

    EXPECT_GT(ild_500_hz, 0.5f);
    EXPECT_LT(ild_500_hz, 3.0f);
    EXPECT_GT(ild_4000_hz, 9.0f);
    EXPECT_GT(ild_4000_hz - ild_500_hz, 6.0f);
}

TEST(HrtfSpatializerTest, ExactLeftRightMirrorSymmetryAcrossAnglesAndModes) {
    const SpatialListener listener = default_listener();
    const std::vector<float> burst = make_deterministic_burst(kImpulseBlockFrames);
    const std::array<float, 4> azimuths_deg{15.0f, 45.0f, 90.0f, 135.0f};
    const std::array<float, 3> elevations_deg{0.0f, 30.0f, -20.0f};
    const std::array<SpatializerMode, 2> modes{
        SpatializerMode::HeadphonesHrtf,
        SpatializerMode::SpeakersPan,
    };

    for (const SpatializerMode mode : modes) {
        HrtfSpatializerConfig config{};
        config.mode = mode;
        HrtfSpatializer pos_spatializer(config);
        HrtfSpatializer neg_spatializer(config);

        for (const float elevation_deg : elevations_deg) {
            for (const float azimuth_deg : azimuths_deg) {
                pos_spatializer.reset();
                neg_spatializer.reset();

                SpatialSource pos_source{};
                pos_source.id = 11;
                pos_source.position = source_position_from_angles(azimuth_deg, elevation_deg, 3.0f);

                SpatialSource neg_source{};
                neg_source.id = 11;
                neg_source.position =
                    source_position_from_angles(-azimuth_deg, elevation_deg, 3.0f);

                std::vector<float> pos_left(kImpulseBlockFrames, 0.0f);
                std::vector<float> pos_right(kImpulseBlockFrames, 0.0f);
                std::vector<float> neg_left(kImpulseBlockFrames, 0.0f);
                std::vector<float> neg_right(kImpulseBlockFrames, 0.0f);

                pos_spatializer.render_block(listener, pos_source, burst, pos_left, pos_right);
                neg_spatializer.render_block(listener, neg_source, burst, neg_left, neg_right);

                for (std::size_t i = 0; i < kImpulseBlockFrames; ++i) {
                    EXPECT_NEAR(pos_left[i], neg_right[i], 1e-5f)
                        << "sample=" << i << " az=" << azimuth_deg << " el=" << elevation_deg;
                    EXPECT_NEAR(pos_right[i], neg_left[i], 1e-5f)
                        << "sample=" << i << " az=" << azimuth_deg << " el=" << elevation_deg;
                }
            }
        }
    }
}

TEST(HrtfSpatializerTest, BoundedPerBlockSourceCountAndDeterministicPriorityTruncation) {
    HrtfSpatializerConfig config{};
    config.max_active_sources = 8;
    HrtfSpatializer spatializer_a(config);
    HrtfSpatializer spatializer_b(config);

    const SpatialListener listener = default_listener();
    const std::vector<float> impulse = make_unit_impulse(128);

    std::vector<SpatialSourceBlock> submitted{};
    submitted.reserve(26);

    // Two mono-centered UI/music sources at distant coordinates must survive priority truncation.
    for (std::uint64_t i = 0; i < 2U; ++i) {
        SpatialSource ui_source{};
        ui_source.id = 100U + i;
        ui_source.position = glm::vec3{500.0f, 0.0f, 0.0f};
        ui_source.gain = 0.25f;
        ui_source.mono_centered = true;
        ui_source.enabled = true;
        submitted.push_back(SpatialSourceBlock{ui_source, impulse});
    }

    // Twenty-two enabled spatial sources spanning close to distant radii.
    for (std::uint64_t i = 0; i < 22U; ++i) {
        SpatialSource spatial{};
        spatial.id = 10U + i;
        const float distance = 1.5f + static_cast<float>(i) * 3.0f;
        const float az_deg = (i % 2U == 0U) ? 45.0f : -45.0f;
        spatial.position = source_position_from_angles(az_deg, 0.0f, distance);
        spatial.gain = 1.0f;
        spatial.min_distance = 1.0f;
        spatial.max_distance = 120.0f;
        spatial.enabled = true;
        submitted.push_back(SpatialSourceBlock{spatial, impulse});
    }

    // Two disabled sources must not consume active slots or count as dropped.
    for (std::uint64_t i = 0; i < 2U; ++i) {
        SpatialSource disabled{};
        disabled.id = 200U + i;
        disabled.position = glm::vec3{0.0f, 0.0f, -1.0f};
        disabled.gain = 10.0f;
        disabled.enabled = false;
        submitted.push_back(SpatialSourceBlock{disabled, impulse});
    }

    std::vector<float> left_a(128, 0.0f);
    std::vector<float> right_a(128, 0.0f);
    const BlockRenderStats stats_a =
        spatializer_a.render_block(listener, submitted, left_a, right_a);

    EXPECT_LE(stats_a.rendered_sources, config.max_active_sources);
    EXPECT_EQ(stats_a.rendered_sources, 8U);
    EXPECT_EQ(stats_a.dropped_sources, 16U);
    EXPECT_EQ(stats_a.effective_mode, SpatializerMode::HeadphonesHrtf);

    // Reversing submission order must yield bit-identical output and identical stats.
    std::vector<SpatialSourceBlock> reversed(submitted.rbegin(), submitted.rend());
    std::vector<float> left_b(128, 0.0f);
    std::vector<float> right_b(128, 0.0f);
    const BlockRenderStats stats_b =
        spatializer_b.render_block(listener, reversed, left_b, right_b);

    EXPECT_EQ(stats_b.rendered_sources, stats_a.rendered_sources);
    EXPECT_EQ(stats_b.dropped_sources, stats_a.dropped_sources);
    for (std::size_t i = 0; i < left_a.size(); ++i) {
        EXPECT_FLOAT_EQ(left_a[i], left_b[i]);
        EXPECT_FLOAT_EQ(right_a[i], right_b[i]);
    }

    // Verify both mono_centered sources survived at frame 0 (spatial HRTF has 1-sample base delay).
    const float expected_ui_frame0 = 2.0f * 0.25f * 0.70710678118654752440f;
    EXPECT_NEAR(left_a[0], expected_ui_frame0, 1e-6f);
    EXPECT_NEAR(right_a[0], expected_ui_frame0, 1e-6f);

    // Also verify default config cap (32) bounds larger submissions.
    HrtfSpatializer default_spatializer{};
    std::vector<SpatialSourceBlock> large_batch{};
    large_batch.reserve(48);
    for (std::uint64_t i = 0; i < 48U; ++i) {
        SpatialSource src{};
        src.id = i + 1U;
        src.position = glm::vec3{static_cast<float>(i + 1U), 0.0f, -2.0f};
        src.enabled = true;
        large_batch.push_back(SpatialSourceBlock{src, impulse});
    }
    std::vector<float> left_large(128, 0.0f);
    std::vector<float> right_large(128, 0.0f);
    const BlockRenderStats large_stats =
        default_spatializer.render_block(listener, large_batch, left_large, right_large);
    EXPECT_EQ(large_stats.rendered_sources, 32U);
    EXPECT_EQ(large_stats.dropped_sources, 16U);
}

SpatialListener
make_listener(const glm::vec3& position, const glm::vec3& forward, const glm::vec3& up) {
    SpatialListener listener = default_listener();
    listener.position = position;
    listener.forward = forward;
    listener.up = up;
    return listener;
}

TEST(HrtfSpatializerTest, MonoCenteredSourcesStayStrictlyCenteredRegardlessOfListenerOrientation) {
    const std::vector<float> burst = make_deterministic_burst(128);
    SpatialSource music{};
    music.id = 42;
    music.position = glm::vec3{37.0f, -12.0f, 19.0f};
    music.velocity = glm::vec3{15.0f, 0.0f, -8.0f};
    music.gain = 0.8f;
    music.mono_centered = true;
    music.enabled = true;

    const std::array<SpatialListener, 4> orientations{{
        make_listener(
            glm::vec3{0.0f, 0.0f, 0.0f}, glm::vec3{0.0f, 0.0f, -1.0f}, glm::vec3{0.0f, 1.0f, 0.0f}),
        make_listener(
            glm::vec3{5.0f, 2.0f, -3.0f}, glm::vec3{1.0f, 0.0f, 0.0f}, glm::vec3{0.0f, 1.0f, 0.0f}),
        make_listener(glm::vec3{-10.0f, 4.0f, 8.0f},
                      glm::vec3{0.0f, 0.0f, 1.0f},
                      glm::vec3{0.0f, 1.0f, 0.0f}),
        make_listener(glm::vec3{1.0f, -6.0f, 2.0f},
                      glm::vec3{-0.6f, 0.5f, 0.6245f},
                      glm::vec3{0.2f, 0.9f, -0.38f}),
    }};

    const std::array<SpatializerMode, 2> modes{
        SpatializerMode::HeadphonesHrtf,
        SpatializerMode::SpeakersPan,
    };

    for (const SpatializerMode mode : modes) {
        HrtfSpatializerConfig config{};
        config.mode = mode;
        HrtfSpatializer spatializer(config);

        std::vector<float> reference_left{};
        for (std::size_t idx = 0; idx < orientations.size(); ++idx) {
            spatializer.reset();
            std::vector<float> out_left(128, 0.0f);
            std::vector<float> out_right(128, 0.0f);

            const BlockRenderStats stats =
                spatializer.render_block(orientations[idx], music, burst, out_left, out_right);
            EXPECT_EQ(stats.rendered_sources, 1U);
            EXPECT_EQ(stats.effective_mode, mode);

            for (std::size_t i = 0; i < out_left.size(); ++i) {
                EXPECT_FLOAT_EQ(out_left[i], out_right[i]);
            }
            EXPECT_NEAR(
                measure_itd_ms(out_left, out_right, orientations[idx].sample_rate), 0.0f, 1e-5f);

            if (idx == 0U) {
                reference_left = out_left;
            } else {
                ASSERT_EQ(reference_left.size(), out_left.size());
                for (std::size_t i = 0; i < out_left.size(); ++i) {
                    EXPECT_FLOAT_EQ(out_left[i], reference_left[i]);
                }
            }
        }
    }
}

TEST(HrtfSpatializerTest, SpeakersPanModeProducesConstantPowerPanningWithoutHrtfItd) {
    HrtfSpatializerConfig config{};
    config.mode = SpatializerMode::SpeakersPan;
    HrtfSpatializer spatializer(config);

    const SpatialListener listener = default_listener();
    const std::vector<float> impulse = make_unit_impulse(kImpulseBlockFrames);

    const std::array<float, 4> azimuths_deg{0.0f, 45.0f, 90.0f, -90.0f};
    for (const float azimuth_deg : azimuths_deg) {
        spatializer.reset();
        SpatialSource source{};
        source.id = 5;
        source.position = source_position_from_angles(azimuth_deg, 0.0f, 1.0f);
        source.gain = 0.9f;
        source.min_distance = 2.0f;
        source.max_distance = 100.0f;

        std::vector<float> out_left(kImpulseBlockFrames, 0.0f);
        std::vector<float> out_right(kImpulseBlockFrames, 0.0f);
        const BlockRenderStats stats =
            spatializer.render_block(listener, source, impulse, out_left, out_right);

        EXPECT_EQ(stats.rendered_sources, 1U);
        EXPECT_EQ(stats.effective_mode, SpatializerMode::SpeakersPan);

        // No fractional delay line and no IIR pinna/head-shadow filter tail.
        for (std::size_t i = 1; i < kImpulseBlockFrames; ++i) {
            EXPECT_FLOAT_EQ(out_left[i], 0.0f);
            EXPECT_FLOAT_EQ(out_right[i], 0.0f);
        }

        // Constant-power pan law: L^2 + R^2 == gain^2.
        const float power = out_left[0] * out_left[0] + out_right[0] * out_right[0];
        EXPECT_NEAR(power, source.gain * source.gain, 1e-5f);

        if (azimuth_deg == 0.0f) {
            EXPECT_FLOAT_EQ(out_left[0], out_right[0]);
            EXPECT_NEAR(measure_itd_ms(out_left, out_right, listener.sample_rate), 0.0f, 1e-5f);
        } else if (azimuth_deg == 45.0f) {
            EXPECT_GT(out_right[0], out_left[0]);
            EXPECT_GT(out_left[0], 0.0f);
            EXPECT_NEAR(measure_itd_ms(out_left, out_right, listener.sample_rate), 0.0f, 1e-5f);
        } else if (azimuth_deg == 90.0f) {
            EXPECT_NEAR(out_left[0], 0.0f, 1e-6f);
            EXPECT_NEAR(out_right[0], source.gain, 1e-6f);
        } else if (azimuth_deg == -90.0f) {
            EXPECT_NEAR(out_left[0], source.gain, 1e-6f);
            EXPECT_NEAR(out_right[0], 0.0f, 1e-6f);
        }
    }
}

TEST(HrtfSpatializerTest, BypassNegativeControlFailsItdIldCheckAndEnabledPasses) {
    // Red-before negative control: bypassing the HRTF stage removes ITD and head-shadow ILD.
    HrtfSpatializerConfig bypassed_config{};
    bypassed_config.mode = SpatializerMode::HeadphonesHrtf;
    bypassed_config.hrtf_bypass_for_testing = true;

    const ImpulseMeasurement bypassed = render_azimuth_impulse(bypassed_config, 90.0f);
    EXPECT_TRUE(bypassed.stats.hrtf_bypassed);
    EXPECT_NEAR(bypassed.itd_ms, 0.0f, 1e-4f);
    EXPECT_NEAR(bypassed.ild_db, 0.0f, 1e-4f);
    EXPECT_FALSE(passes_hrtf_itd_ild_contract(bypassed));

    // Green-after: with HRTF enabled, the exact same +90 deg source passes the ITD/ILD contract.
    HrtfSpatializerConfig enabled_config{};
    enabled_config.mode = SpatializerMode::HeadphonesHrtf;
    enabled_config.hrtf_bypass_for_testing = false;

    const ImpulseMeasurement enabled = render_azimuth_impulse(enabled_config, 90.0f);
    EXPECT_FALSE(enabled.stats.hrtf_bypassed);
    EXPECT_TRUE(passes_hrtf_itd_ild_contract(enabled));
}

TEST(HrtfSpatializerTest, PlanarAndInterleavedOutputsAreBitIdentical) {
    const HrtfSpatializerConfig config{};
    HrtfSpatializer planar_spatializer(config);
    HrtfSpatializer interleaved_spatializer(config);
    const SpatialListener listener = default_listener();
    const std::vector<float> burst = make_deterministic_burst(128);

    SpatialSource right_src{};
    right_src.id = 1;
    right_src.position = source_position_from_angles(60.0f, 10.0f, 2.5f);
    right_src.gain = 0.75f;

    SpatialSource ui_src{};
    ui_src.id = 2;
    ui_src.gain = 0.35f;
    ui_src.mono_centered = true;

    const std::array<SpatialSourceBlock, 2> batch{{
        {right_src, burst},
        {ui_src, burst},
    }};

    std::vector<float> out_left(128, 0.0f);
    std::vector<float> out_right(128, 0.0f);
    std::vector<float> out_interleaved(256, 0.0f);

    const BlockRenderStats planar_stats =
        planar_spatializer.render_block(listener, batch, out_left, out_right);
    const BlockRenderStats interleaved_stats =
        interleaved_spatializer.render_block(listener, batch, out_interleaved);

    EXPECT_EQ(planar_stats.rendered_sources, 2U);
    EXPECT_EQ(interleaved_stats.rendered_sources, 2U);
    for (std::size_t i = 0; i < 128U; ++i) {
        EXPECT_FLOAT_EQ(out_interleaved[i * 2U], out_left[i]);
        EXPECT_FLOAT_EQ(out_interleaved[i * 2U + 1U], out_right[i]);
    }
}

TEST(HrtfSpatializerTest, MultiBlockDelayLinePreservesItdAcrossBlockBoundary) {
    const HrtfSpatializerConfig config{};
    HrtfSpatializer spatializer(config);
    const SpatialListener listener = default_listener();

    SpatialSource source{};
    source.id = 99;
    source.position = source_position_from_angles(90.0f, 0.0f, 2.0f);

    const std::vector<float> block1_in = make_unit_impulse(128, 120);
    const std::vector<float> block2_in(128, 0.0f);

    std::vector<float> combined_left(256, 0.0f);
    std::vector<float> combined_right(256, 0.0f);

    spatializer.render_block(listener,
                             source,
                             block1_in,
                             std::span<float>{combined_left}.subspan(0, 128),
                             std::span<float>{combined_right}.subspan(0, 128));
    spatializer.render_block(listener,
                             source,
                             block2_in,
                             std::span<float>{combined_left}.subspan(128, 128),
                             std::span<float>{combined_right}.subspan(128, 128));

    const float expected_itd_ms =
        HrtfSpatializer::woodworth_itd_seconds(
            deg_to_rad(90.0f), config.head_radius_m, config.speed_of_sound_mps) *
        1000.0f;
    const float measured_itd_ms =
        measure_itd_ms(combined_left, combined_right, listener.sample_rate);
    EXPECT_NEAR(measured_itd_ms, expected_itd_ms, 0.025f);
}

} // namespace
