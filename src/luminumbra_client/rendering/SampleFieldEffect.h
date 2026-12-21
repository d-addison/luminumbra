#pragma once

// Pure, deterministic, GL-free, game-free sample effect driven strictly by a
// generic scalar field channel. Models a convective heat-shimmer visual layer
// (refractive haze wisps rising over warm cells) with strict compile-time and
// runtime particle/work caps.
//
// ONE-WAY BOUNDARY: evaluation reads a const snapshot view of the scalar field
// and emits transient presentation samples plus telemetry counters. It never
// mutates simulation state, never touches global RNG or wall-clock time, and
// cannot affect simulation, replay, or lockstep hashes.

#include "luminumbra_common/core/FieldService.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

namespace Luminumbra::Rendering {

struct GenericScalarFieldView {
    std::span<const std::uint16_t> cells{};
    std::size_t width = 0;
    std::size_t height = 0;
    float cell_size_m = 1.0f;
    float origin_x = 0.0f;
    float origin_z = 0.0f;

    [[nodiscard]] bool valid() const noexcept {
        return width > 0 && height > 0 &&
               height <= std::numeric_limits<std::size_t>::max() / width &&
               cells.size() == width * height && std::isfinite(cell_size_m) && cell_size_m > 0.0f &&
               std::isfinite(origin_x) && std::isfinite(origin_z);
    }
};

[[nodiscard]] inline GenericScalarFieldView
MakeScalarFieldView(const luminumbra::core::FieldChannel& channel,
                    std::size_t width,
                    std::size_t height,
                    float cell_size_m = 1.0f,
                    float origin_x = 0.0f,
                    float origin_z = 0.0f) noexcept {
    return GenericScalarFieldView{
        .cells = channel.cells(),
        .width = width,
        .height = height,
        .cell_size_m = cell_size_m,
        .origin_x = origin_x,
        .origin_z = origin_z,
    };
}

struct HeatShimmerConfig {
    bool enabled = true;
    std::size_t max_particles = 256;
    std::size_t max_cells_visited = 512;
    std::size_t max_work_units = 768;
    std::uint16_t threshold = 64;
    float max_particles_per_active_cell = 4.0f;
    float distortion_scale = 0.035f;
    float rise_speed_mps = 1.25f;
    float base_size_m = 0.45f;
    float max_size_m = 1.35f;
    std::uint32_t seed = 0x54484D4Cu;
};

struct HeatShimmerSample {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float size_m = 0.0f;
    float distortion = 0.0f;
    float opacity = 0.0f;
    float intensity = 0.0f;
    std::uint32_t cell_x = 0;
    std::uint32_t cell_z = 0;
    std::uint32_t ordinal = 0;
};

struct HeatShimmerStats {
    std::size_t cells_visited = 0;
    std::size_t active_cells = 0;
    std::size_t particles_emitted = 0;
    std::size_t work_units = 0;
    std::size_t max_particles_cap = 0;
    std::size_t max_cells_cap = 0;
    std::size_t max_work_cap = 0;
    bool capped = false;
    float total_intensity = 0.0f;
    float max_cell_intensity = 0.0f;
    float max_distortion = 0.0f;
};

struct HeatShimmerOutput {
    std::vector<HeatShimmerSample> samples;
    HeatShimmerStats stats{};
};

namespace detail {

[[nodiscard]] constexpr std::uint32_t MixHash(std::uint32_t value) noexcept {
    value ^= value >> 16u;
    value *= 0x7feb352du;
    value ^= value >> 15u;
    value *= 0x846ca68bu;
    value ^= value >> 16u;
    return value;
}

[[nodiscard]] constexpr float HashToUnit(std::uint32_t hash) noexcept {
    return static_cast<float>(hash >> 8u) * (1.0f / 16777216.0f);
}

[[nodiscard]] constexpr float SanitizeNonNegative(float value, float ceiling) noexcept {
    if (!std::isfinite(value) || value <= 0.0f) {
        return 0.0f;
    }
    return std::min(value, ceiling);
}

[[nodiscard]] inline float WrapUnit(float value) noexcept {
    if (!std::isfinite(value)) {
        return 0.0f;
    }
    float wrapped = std::fmod(value, 1.0f);
    if (wrapped < 0.0f) {
        wrapped += 1.0f;
    }
    return wrapped;
}

[[nodiscard]] inline float NormalizeAboveThreshold(std::uint16_t raw,
                                                   std::uint16_t threshold) noexcept {
    if (raw <= threshold) {
        return 0.0f;
    }
    const std::uint32_t range =
        static_cast<std::uint32_t>(std::numeric_limits<std::uint16_t>::max()) -
        static_cast<std::uint32_t>(threshold);
    const std::uint32_t above =
        static_cast<std::uint32_t>(raw) - static_cast<std::uint32_t>(threshold);
    return std::clamp(static_cast<float>(above) / static_cast<float>(range), 0.0f, 1.0f);
}

[[nodiscard]] inline std::size_t
DesiredParticlesForIntensity(float intensity, float max_per_cell, std::size_t max_total) noexcept {
    if (intensity <= 0.0f || max_per_cell <= 0.0f || max_total == 0) {
        return 0;
    }
    const float scaled = intensity * max_per_cell;
    const auto rounded = static_cast<std::size_t>(std::ceil(scaled));
    const std::size_t desired = rounded == 0 ? 1u : rounded;
    return std::min(desired, max_total);
}

struct SanitizedShimmerParams {
    float max_per_cell = 0.0f;
    float distortion_scale = 0.0f;
    float rise_speed_mps = 0.0f;
    float base_size_m = 0.0f;
    float max_size_m = 0.0f;
    float safe_time_s = 0.0f;
};

[[nodiscard]] inline HeatShimmerSample BuildShimmerSample(const GenericScalarFieldView& field,
                                                          const SanitizedShimmerParams& params,
                                                          std::uint32_t seed,
                                                          std::uint32_t cell_x,
                                                          std::uint32_t cell_z,
                                                          std::uint32_t ordinal,
                                                          float intensity) noexcept {
    const std::uint32_t base =
        MixHash(seed ^ MixHash(cell_x * 0x9e3779b9u) ^ MixHash(cell_z * 0x85ebca6bu) ^
                MixHash(ordinal * 0xc2b2ae35u));
    const float offset_x = HashToUnit(MixHash(base ^ 0x1u));
    const float offset_z = HashToUnit(MixHash(base ^ 0x2u));
    const float phase = HashToUnit(MixHash(base ^ 0x3u));
    const float drift = WrapUnit(phase + params.safe_time_s * params.rise_speed_mps * 0.25f);
    const float bell = 4.0f * drift * (1.0f - drift);

    return HeatShimmerSample{
        .x = field.origin_x + (static_cast<float>(cell_x) + offset_x) * field.cell_size_m,
        .y = drift * params.rise_speed_mps * 2.0f,
        .z = field.origin_z + (static_cast<float>(cell_z) + offset_z) * field.cell_size_m,
        .size_m = params.base_size_m +
                  (params.max_size_m - params.base_size_m) * intensity * (0.65f + 0.35f * drift),
        .distortion = params.distortion_scale * intensity * (1.0f - 0.5f * drift),
        .opacity = std::clamp(intensity * bell, 0.0f, 1.0f),
        .intensity = intensity,
        .cell_x = cell_x,
        .cell_z = cell_z,
        .ordinal = ordinal,
    };
}

} // namespace detail

class HeatShimmerEffect {
public:
    static constexpr std::size_t kMaxGridCells = 256u * 256u;
    static constexpr std::size_t kMaxParticles = 512u;
    static constexpr std::size_t kMaxWorkUnits = 1024u;

    [[nodiscard]] static HeatShimmerOutput evaluate(const GenericScalarFieldView& field,
                                                    float time_s,
                                                    const HeatShimmerConfig& config = {}) {
        HeatShimmerOutput output;
        output.stats.max_particles_cap = std::min(config.max_particles, kMaxParticles);
        output.stats.max_cells_cap = std::min(config.max_cells_visited, kMaxGridCells);
        output.stats.max_work_cap = std::min(config.max_work_units, kMaxWorkUnits);

        if (!config.enabled || !field.valid()) {
            return output;
        }

        const detail::SanitizedShimmerParams params = sanitize_params(time_s, config);
        output.samples.reserve(std::min(output.stats.max_particles_cap, output.stats.max_work_cap));

        for (std::size_t z = 0; z < field.height; ++z) {
            for (std::size_t x = 0; x < field.width; ++x) {
                if (output.stats.cells_visited >= output.stats.max_cells_cap ||
                    output.stats.work_units >= output.stats.max_work_cap) {
                    output.stats.capped = true;
                    return output;
                }
                if (!visit_cell(field, params, config, x, z, output)) {
                    output.stats.capped = true;
                    return output;
                }
            }
        }
        return output;
    }

private:
    [[nodiscard]] static detail::SanitizedShimmerParams
    sanitize_params(float time_s, const HeatShimmerConfig& config) noexcept {
        const float base_size = detail::SanitizeNonNegative(config.base_size_m, 16.0f);
        const float max_size =
            std::max(base_size, detail::SanitizeNonNegative(config.max_size_m, 16.0f));
        return detail::SanitizedShimmerParams{
            .max_per_cell = detail::SanitizeNonNegative(config.max_particles_per_active_cell,
                                                        static_cast<float>(kMaxParticles)),
            .distortion_scale = detail::SanitizeNonNegative(config.distortion_scale, 1.0f),
            .rise_speed_mps = detail::SanitizeNonNegative(config.rise_speed_mps, 32.0f),
            .base_size_m = base_size,
            .max_size_m = max_size,
            .safe_time_s = std::isfinite(time_s) ? time_s : 0.0f,
        };
    }

    // Returns false when emission stopped early due to a particle or work cap.
    [[nodiscard]] static bool visit_cell(const GenericScalarFieldView& field,
                                         const detail::SanitizedShimmerParams& params,
                                         const HeatShimmerConfig& config,
                                         std::size_t x,
                                         std::size_t z,
                                         HeatShimmerOutput& output) {
        const std::uint16_t raw = field.cells[z * field.width + x];
        ++output.stats.cells_visited;
        ++output.stats.work_units;

        const float intensity = detail::NormalizeAboveThreshold(raw, config.threshold);
        if (intensity <= 0.0f) {
            return true;
        }
        ++output.stats.active_cells;
        output.stats.total_intensity += intensity;
        output.stats.max_cell_intensity = std::max(output.stats.max_cell_intensity, intensity);

        const std::size_t desired =
            detail::DesiredParticlesForIntensity(intensity, params.max_per_cell, kMaxParticles);
        for (std::size_t ordinal = 0; ordinal < desired; ++ordinal) {
            if (output.stats.particles_emitted >= output.stats.max_particles_cap ||
                output.stats.work_units >= output.stats.max_work_cap) {
                return false;
            }
            const HeatShimmerSample sample =
                detail::BuildShimmerSample(field,
                                           params,
                                           config.seed,
                                           static_cast<std::uint32_t>(x),
                                           static_cast<std::uint32_t>(z),
                                           static_cast<std::uint32_t>(ordinal),
                                           intensity);
            output.samples.push_back(sample);
            output.stats.max_distortion = std::max(output.stats.max_distortion, sample.distortion);
            ++output.stats.particles_emitted;
            ++output.stats.work_units;
        }
        return true;
    }
};

} // namespace Luminumbra::Rendering
