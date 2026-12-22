#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <glm/vec3.hpp>
#include <span>
#include <vector>

namespace Luminumbra::Client::Audio {

enum class SpatializerMode : std::uint8_t {
    HeadphonesHrtf = 0,
    SpeakersPan = 1,
};

struct SpatialListener {
    glm::vec3 position{0.0f, 0.0f, 0.0f};
    glm::vec3 forward{0.0f, 0.0f, -1.0f};
    glm::vec3 up{0.0f, 1.0f, 0.0f};
    glm::vec3 velocity{0.0f, 0.0f, 0.0f};
    float doppler_scale = 1.0f;
    float sample_rate = 48000.0f;
};

struct SpatialSource {
    std::uint64_t id = 0;
    glm::vec3 position{0.0f, 0.0f, 0.0f};
    glm::vec3 velocity{0.0f, 0.0f, 0.0f};
    float gain = 1.0f;
    float min_distance = 1.0f;
    float max_distance = 100.0f;
    bool mono_centered = false;
    bool enabled = true;
};

struct SpatialSourceBlock {
    SpatialSource source{};
    std::span<const float> mono_samples{};
};

struct HrtfSpatializerConfig {
    SpatializerMode mode = SpatializerMode::HeadphonesHrtf;
    std::size_t max_active_sources = 32;
    float head_radius_m = 0.0875f;
    float speed_of_sound_mps = 343.0f;
    bool hrtf_bypass_for_testing = false;
};

struct BlockRenderStats {
    std::size_t rendered_sources = 0;
    std::size_t dropped_sources = 0;
    SpatializerMode effective_mode = SpatializerMode::HeadphonesHrtf;
    bool hrtf_bypassed = false;
};

struct BinauralCues {
    float azimuth_rad = 0.0f;
    float elevation_rad = 0.0f;
    float lateral_angle_rad = 0.0f;
    // Positive when left ear is delayed relative to right ear (source on listener's right).
    float itd_seconds = 0.0f;
    // Positive when right ear is louder than left ear (broadband spherical-head impulse ILD).
    float expected_ild_db = 0.0f;
    float left_head_shadow_alpha = 1.0f;
    float right_head_shadow_alpha = 1.0f;
    float distance_attenuation = 1.0f;
    float doppler_ratio = 1.0f;
};

// Deterministic offline and real-time binaural spatializer supporting:
//   - HeadphonesHrtf: spherical-head Woodworth ITD via fractional all-pass delay lines
//     and frequency-dependent Brown-Duda head-shadow/pinna ILD filtering.
//   - SpeakersPan: constant-power stereo panning with zero ITD and no pinna filtering.
//
// Once constructed or reconfigured via configure(), render_block() performs zero heap
// allocations regardless of how many sources are submitted.
class HrtfSpatializer {
public:
    static constexpr std::size_t kDelayBufferSize = 512;

    explicit HrtfSpatializer(const HrtfSpatializerConfig& config = {});

    void configure(const HrtfSpatializerConfig& config);
    void set_mode(SpatializerMode mode) noexcept;
    void reset() noexcept;

    [[nodiscard]] const HrtfSpatializerConfig& config() const noexcept {
        return m_config;
    }

    // Pure analytical evaluation of the spherical-head binaural cues for a listener/source pair.
    [[nodiscard]] static BinauralCues compute_binaural_cues(const SpatialListener& listener,
                                                            const SpatialSource& source,
                                                            const HrtfSpatializerConfig& config);

    // Compute Woodworth spherical-head ITD (seconds) for a lateral angle in [-pi/2, +pi/2].
    [[nodiscard]] static float woodworth_itd_seconds(float lateral_angle_rad,
                                                     float head_radius_m,
                                                     float speed_of_sound_mps) noexcept;

    // Render submitted mono source blocks into planar stereo buffers (cleared before mixing).
    BlockRenderStats render_block(const SpatialListener& listener,
                                  std::span<const SpatialSourceBlock> sources,
                                  std::span<float> out_left,
                                  std::span<float> out_right);

    // Render submitted mono source blocks into an interleaved L/R stereo buffer (cleared first).
    BlockRenderStats render_block(const SpatialListener& listener,
                                  std::span<const SpatialSourceBlock> sources,
                                  std::span<float> out_interleaved_stereo);

    // Single-source convenience overloads for planar and interleaved stereo rendering.
    BlockRenderStats render_block(const SpatialListener& listener,
                                  const SpatialSource& source,
                                  std::span<const float> mono_samples,
                                  std::span<float> out_left,
                                  std::span<float> out_right);

    BlockRenderStats render_block(const SpatialListener& listener,
                                  const SpatialSource& source,
                                  std::span<const float> mono_samples,
                                  std::span<float> out_interleaved_stereo);

private:
    struct AllpassState {
        float prev_in = 0.0f;
        float prev_out = 0.0f;
    };

    struct FirstOrderFilterState {
        float prev_in = 0.0f;
        float prev_out = 0.0f;
    };

    struct SourceSlot {
        std::uint64_t source_id = 0;
        std::uint64_t last_used_block = 0;
        bool occupied = false;
        std::size_t write_pos = 0;
        std::array<float, kDelayBufferSize> delay_line{};
        AllpassState left_allpass{};
        AllpassState right_allpass{};
        FirstOrderFilterState left_filter{};
        FirstOrderFilterState right_filter{};

        void clear_dsp() noexcept;
    };

    struct SelectedCandidate {
        std::size_t input_index = 0;
        std::uint64_t source_id = 0;
        float effective_gain = 0.0f;
        float distance_attenuation = 1.0f;
        bool mono_centered = false;
    };

    template<typename StereoWriter>
    BlockRenderStats render_block_impl(const SpatialListener& listener,
                                       std::span<const SpatialSourceBlock> sources,
                                       const StereoWriter& writer);

    std::size_t select_sources(const SpatialListener& listener,
                               std::span<const SpatialSourceBlock> sources,
                               std::size_t& out_dropped) noexcept;

    SourceSlot& acquire_slot(std::uint64_t source_id) noexcept;

    HrtfSpatializerConfig m_config{};
    std::vector<SourceSlot> m_slots{};
    std::vector<SelectedCandidate> m_selected{};
    std::uint64_t m_block_counter = 0;
};

} // namespace Luminumbra::Client::Audio
