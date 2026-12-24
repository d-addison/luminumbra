#include "audio/AcousticEnvironmentEstimator.h"

#include "luminumbra_common/systems/PhysicsSystem.h"

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace Luminumbra::Client::Audio {
namespace {

constexpr float kGoldenAngleRad = 2.39996322972865332f;
constexpr float kSpeedOfSoundMs = 343.0f;
constexpr float kSabineConstant = 0.161f;
constexpr float kMinAbsorption = 0.01f;
constexpr float kMaxAbsorption = 0.99f;

float ClampAbsorption(float value) {
    if (std::isnan(value)) {
        return 0.20f;
    }
    return std::clamp(value, kMinAbsorption, kMaxAbsorption);
}

Materials::BandValues ClampBandAbsorption(const Materials::BandValues& bands) {
    Materials::BandValues result{};
    for (std::size_t band = 0; band < Materials::kAcousticBandCount; ++band) {
        result[band] = ClampAbsorption(bands[band]);
    }
    return result;
}

EstimatorConfig SanitizeConfig(EstimatorConfig config) {
    config.probe_count = std::clamp(config.probe_count, kMinProbeCount, kMaxProbeCount);
    config.rays_per_frame = std::clamp(config.rays_per_frame, 1u, config.probe_count);
    config.max_ray_distance_m = std::max(1.0f, config.max_ray_distance_m);
    config.reference_large_room_m = std::max(1.0f, config.reference_large_room_m);
    config.min_rt60_seconds = std::clamp(config.min_rt60_seconds, 0.05f, 2.0f);
    config.max_rt60_seconds = std::max(config.min_rt60_seconds, config.max_rt60_seconds);
    config.position_deadband_m = std::max(0.0f, config.position_deadband_m);
    config.smoothing_tau_seconds = std::max(0.0f, config.smoothing_tau_seconds);
    config.wet_hysteresis = std::clamp(config.wet_hysteresis, 0.0f, 0.5f);
    config.decay_hysteresis = std::max(0.0f, config.decay_hysteresis);
    config.pre_delay_hysteresis_ms = std::max(0.0f, config.pre_delay_hysteresis_ms);
    config.fallback_absorption = ClampBandAbsorption(config.fallback_absorption);
    return config;
}

bool ExceedsThreshold(float delta, float threshold) {
    return delta > 1e-6f && delta >= threshold;
}

bool ExceedsHysteresis(const AcousticReverbParameters& candidate,
                       const AcousticReverbParameters& committed,
                       const EstimatorConfig& config) {
    if (ExceedsThreshold(std::fabs(candidate.wet - committed.wet), config.wet_hysteresis)) {
        return true;
    }
    if (ExceedsThreshold(std::fabs(candidate.decay - committed.decay), config.decay_hysteresis)) {
        return true;
    }
    if (ExceedsThreshold(std::fabs(candidate.pre_delay_ms - committed.pre_delay_ms),
                         config.pre_delay_hysteresis_ms)) {
        return true;
    }
    if (ExceedsThreshold(std::fabs(candidate.hf_damping - committed.hf_damping),
                         config.wet_hysteresis)) {
        return true;
    }
    for (std::size_t band = 0; band < Materials::kAcousticBandCount; ++band) {
        if (ExceedsThreshold(std::fabs(candidate.rt60_bands[band] - committed.rt60_bands[band]),
                             config.decay_hysteresis)) {
            return true;
        }
    }
    return false;
}

float Lerp(float current, float target, float alpha) {
    return current + (target - current) * alpha;
}

std::string_view TerrainMaterialTableId(MaterialType material) {
    switch (material) {
        case MaterialType::Stone:
        case MaterialType::Deepslate:
            return "stone";
        case MaterialType::Soil:
            return "soil";
        case MaterialType::Sand:
            return "sand";
        case MaterialType::Grass:
            return "thatch";
        case MaterialType::LuminCrystal:
            return "glass";
        default:
            return {};
    }
}

} // namespace

Materials::BandValues ResolveMaterialAbsorption(std::string_view material_id,
                                                const Materials::PhysicalMaterialRegistry* registry,
                                                const Materials::BandValues& fallback) {
    if (registry != nullptr && !material_id.empty()) {
        if (const auto* entry = registry->Find(material_id)) {
            return ClampBandAbsorption(entry->absorption);
        }
    }
    return ClampBandAbsorption(fallback);
}

Materials::BandValues
ResolveTerrainMaterialAbsorption(MaterialType material,
                                 float fallback_scalar_absorption,
                                 const Materials::PhysicalMaterialRegistry* registry) {
    const float scalar = ClampAbsorption(fallback_scalar_absorption);
    const Materials::BandValues fallback{scalar, scalar, scalar};
    const std::string_view id = TerrainMaterialTableId(material);
    return ResolveMaterialAbsorption(id, registry, fallback);
}

AcousticReverbParameters ReverbParametersFromEstimate(const AcousticEnvironmentEstimate& estimate,
                                                      const EstimatorConfig& raw_config) {
    const EstimatorConfig config = SanitizeConfig(raw_config);
    const float openness = std::clamp(estimate.openness, 0.0f, 1.0f);
    const float enclosure = 1.0f - openness;
    const float room_size_m = std::max(0.0f, estimate.room_size_m);
    const float room_size01 = std::clamp(room_size_m / config.reference_large_room_m, 0.0f, 1.0f);

    Materials::BandValues effective_absorption{};
    float effective_absorption_sum = 0.0f;
    for (std::size_t band = 0; band < Materials::kAcousticBandCount; ++band) {
        const float surface_absorption = ClampAbsorption(estimate.band_absorption[band]);
        // Open boundaries absorb 100% of escaping acoustic energy.
        effective_absorption[band] =
            std::clamp(enclosure * surface_absorption + openness, kMinAbsorption, 0.995f);
        effective_absorption_sum += effective_absorption[band];
    }

    AcousticReverbParameters params;
    // Norris-Eyring RT60 per band using sphere-equivalent V/S = room_size_m / 3.
    const float volume_over_surface = room_size_m / 3.0f;
    for (std::size_t band = 0; band < Materials::kAcousticBandCount; ++band) {
        const float denom = -std::log(1.0f - effective_absorption[band]);
        const float rt60 = denom > 1e-4f ? (kSabineConstant * volume_over_surface) / denom
                                         : config.max_rt60_seconds;
        params.rt60_bands[band] =
            std::clamp(rt60, config.min_rt60_seconds, config.max_rt60_seconds);
    }

    params.decay =
        0.25f * params.rt60_bands[0] + 0.50f * params.rt60_bands[1] + 0.25f * params.rt60_bands[2];

    const float avg_effective_absorption =
        effective_absorption_sum / static_cast<float>(Materials::kAcousticBandCount);
    const float reflectivity = 1.0f - avg_effective_absorption;
    const float size_wet_term = 0.35f + 0.65f * room_size01;
    params.wet = std::clamp(0.05f + 0.65f * enclosure * reflectivity * size_wet_term, 0.05f, 0.75f);
    params.dry = std::clamp(1.0f - params.wet, 0.25f, 0.95f);
    params.pre_delay_ms = std::clamp((room_size_m / kSpeedOfSoundMs) * 1000.0f, 2.0f, 80.0f);

    const float low_absorption = ClampAbsorption(estimate.band_absorption[0]);
    const float high_absorption = ClampAbsorption(estimate.band_absorption[2]);
    const float hf_slope = std::clamp(high_absorption - low_absorption, 0.0f, 1.0f);
    params.hf_damping =
        std::clamp(0.15f + 0.55f * high_absorption + 0.30f * hf_slope, 0.05f, 0.95f);
    params.diffusion =
        std::clamp(0.15f + 0.75f * enclosure * (0.40f + 0.60f * room_size01), 0.15f, 0.90f);
    params.from_override = false;
    params.override_label.clear();
    return params;
}

AcousticReverbParameters
ReverbParametersFromOverride(const AcousticReverbOverride& authored_override) {
    AcousticReverbParameters params;
    params.wet = std::clamp(authored_override.wet, 0.0f, 1.0f);
    params.dry = std::clamp(authored_override.dry, 0.0f, 1.0f);
    params.decay = std::max(0.0f, authored_override.decay);
    if (authored_override.rt60_bands.has_value()) {
        const auto& bands = *authored_override.rt60_bands;
        for (std::size_t band = 0; band < Materials::kAcousticBandCount; ++band) {
            params.rt60_bands[band] = std::max(0.0f, bands[band]);
        }
    } else {
        params.rt60_bands = {params.decay, params.decay, params.decay};
    }
    if (authored_override.pre_delay_ms.has_value()) {
        params.pre_delay_ms = std::max(0.0f, *authored_override.pre_delay_ms);
    } else {
        params.pre_delay_ms = std::clamp(params.decay * 12.0f, 2.0f, 80.0f);
    }
    if (authored_override.hf_damping.has_value()) {
        params.hf_damping = std::clamp(*authored_override.hf_damping, 0.0f, 1.0f);
    } else {
        params.hf_damping = 0.30f;
    }
    if (authored_override.diffusion.has_value()) {
        params.diffusion = std::clamp(*authored_override.diffusion, 0.0f, 1.0f);
    } else {
        params.diffusion = std::clamp(0.20f + 0.70f * params.wet, 0.15f, 0.90f);
    }
    params.from_override = true;
    params.override_label = authored_override.label;
    return params;
}

AcousticProbeFn MakePhysicsProbe(const Systems::PhysicsSystem& physics_system,
                                 const Materials::PhysicalMaterialRegistry* registry) {
    return [&physics_system, registry](const glm::vec3& origin,
                                       const glm::vec3& unit_direction,
                                       float max_distance) -> AcousticProbeHit {
        AcousticProbeHit hit_info;
        const glm::vec3 target = origin + unit_direction * max_distance;
        const auto ray = physics_system.audio_raycast(origin, target);
        if (!ray.hit) {
            return hit_info;
        }
        hit_info.hit = true;
        hit_info.distance = std::clamp(ray.distance, 0.0f, max_distance);
        // World-attached physics fills material_absorption from
        // get_material_audio_absorption(MaterialType); legacy Y-band fallback
        // uses distinct codes, so match before mapping through MaterialType.
        const float expected_terrain_absorption =
            physics_system.get_material_audio_absorption(ray.material_type);
        const bool is_terrain_material_code =
            std::fabs(ray.material_absorption - expected_terrain_absorption) < 1e-4f;
        if (registry != nullptr && is_terrain_material_code) {
            hit_info.absorption = ResolveTerrainMaterialAbsorption(
                static_cast<MaterialType>(ray.material_type), ray.material_absorption, registry);
        } else {
            const float scalar = ClampAbsorption(ray.material_absorption);
            hit_info.absorption = {scalar, scalar, scalar};
        }
        return hit_info;
    };
}

AcousticEnvironmentEstimator::AcousticEnvironmentEstimator(
    EstimatorConfig config, const Materials::PhysicalMaterialRegistry* registry)
    : m_config(SanitizeConfig(config))
    , m_registry(registry) {
    RebuildProbeRing();
    m_committed_params = ReverbParametersFromEstimate(m_smoothed_estimate, m_config);
    m_effective_params = m_committed_params;
}

void AcousticEnvironmentEstimator::RebuildProbeRing() {
    const std::uint32_t count = m_config.probe_count;
    std::vector<glm::vec3> fibonacci(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        const float y = 1.0f - (2.0f * static_cast<float>(i) + 1.0f) / static_cast<float>(count);
        const float radius_xz = std::sqrt(std::max(0.0f, 1.0f - y * y));
        const float theta = static_cast<float>(i) * kGoldenAngleRad;
        fibonacci[i] = glm::vec3(radius_xz * std::cos(theta), y, radius_xz * std::sin(theta));
    }
    // Interleave batches so each frame's slice samples both upper and lower
    // hemispheres instead of clustering near a single pole.
    const std::uint32_t batches = (count + m_config.rays_per_frame - 1u) / m_config.rays_per_frame;
    m_directions.clear();
    m_directions.reserve(count);
    for (std::uint32_t batch = 0; batch < batches; ++batch) {
        for (std::uint32_t idx = batch; idx < count; idx += batches) {
            m_directions.push_back(fibonacci[idx]);
        }
    }
    m_slots.assign(count, ProbeSlot{});
    m_next_probe_index = 0u;
}

void AcousticEnvironmentEstimator::SetBiomeOverride(
    const std::optional<AcousticReverbOverride>& biome_override) {
    m_biome_override = biome_override;
}

void AcousticEnvironmentEstimator::RegisterOverrideZone(const AcousticOverrideZone& zone) {
    if (zone.id.empty() || zone.radius <= 0.0f) {
        return;
    }
    for (auto& existing : m_override_zones) {
        if (existing.id == zone.id) {
            existing = zone;
            return;
        }
    }
    m_override_zones.push_back(zone);
}

void AcousticEnvironmentEstimator::UnregisterOverrideZone(const std::string& zone_id) {
    const auto it =
        std::remove_if(m_override_zones.begin(),
                       m_override_zones.end(),
                       [&zone_id](const AcousticOverrideZone& zone) { return zone.id == zone_id; });
    m_override_zones.erase(it, m_override_zones.end());
}

void AcousticEnvironmentEstimator::ClearOverrideZones() {
    m_override_zones.clear();
}

void AcousticEnvironmentEstimator::Reset() {
    for (auto& slot : m_slots) {
        slot = ProbeSlot{};
    }
    m_next_probe_index = 0u;
    m_has_anchor = false;
    m_probe_anchor = glm::vec3(0.0f);
    m_has_smoothed = false;
    m_raw_estimate = {};
    m_smoothed_estimate = {};
    m_committed_params = ReverbParametersFromEstimate(m_smoothed_estimate, m_config);
    m_effective_params = m_committed_params;
    m_telemetry = {};
}

AcousticEnvironmentEstimate AcousticEnvironmentEstimator::ComputeRawEstimate() const {
    AcousticEnvironmentEstimate estimate;
    std::uint32_t valid_count = 0u;
    std::uint32_t hit_count = 0u;
    std::uint32_t upper_valid_count = 0u;
    std::uint32_t upper_hit_count = 0u;
    float hit_distance_sum = 0.0f;
    Materials::BandValues absorption_sum{0.0f, 0.0f, 0.0f};
    glm::vec3 open_sum{0.0f};

    for (std::size_t i = 0; i < m_slots.size(); ++i) {
        const ProbeSlot& slot = m_slots[i];
        if (!slot.valid) {
            continue;
        }
        ++valid_count;
        const bool is_upper = m_directions[i].y >= 0.0f;
        if (is_upper) {
            ++upper_valid_count;
        }
        if (slot.hit) {
            ++hit_count;
            if (is_upper) {
                ++upper_hit_count;
            }
            hit_distance_sum += slot.distance;
            for (std::size_t band = 0; band < Materials::kAcousticBandCount; ++band) {
                absorption_sum[band] += slot.absorption[band];
            }
        } else {
            open_sum += m_directions[i];
        }
    }

    estimate.valid_samples = valid_count;
    estimate.hit_samples = hit_count;
    if (valid_count == 0u) {
        estimate.band_absorption = m_config.fallback_absorption;
        estimate.avg_absorption = (estimate.band_absorption[0] + estimate.band_absorption[1] +
                                   estimate.band_absorption[2]) /
                                  static_cast<float>(Materials::kAcousticBandCount);
        return estimate;
    }

    if (hit_count > 0u && hit_count < valid_count)
        estimate.open_direction = open_sum / static_cast<float>(valid_count - hit_count);

    const float raw_miss = 1.0f - static_cast<float>(hit_count) / static_cast<float>(valid_count);
    const float upper_miss =
        upper_valid_count > 0u
            ? (1.0f - static_cast<float>(upper_hit_count) / static_cast<float>(upper_valid_count))
            : raw_miss;
    estimate.openness = std::clamp(0.35f * raw_miss + 0.65f * upper_miss, 0.0f, 1.0f);
    const float enclosure = 1.0f - estimate.openness;

    float mean_hit_distance = 0.0f;
    if (hit_count > 0u) {
        mean_hit_distance = hit_distance_sum / static_cast<float>(hit_count);
        for (std::size_t band = 0; band < Materials::kAcousticBandCount; ++band) {
            estimate.band_absorption[band] =
                ClampAbsorption(absorption_sum[band] / static_cast<float>(hit_count));
        }
    } else {
        estimate.band_absorption = m_config.fallback_absorption;
    }

    estimate.avg_absorption =
        (estimate.band_absorption[0] + estimate.band_absorption[1] + estimate.band_absorption[2]) /
        static_cast<float>(Materials::kAcousticBandCount);
    estimate.room_size_m = enclosure * mean_hit_distance;
    estimate.room_size01 =
        std::clamp(estimate.room_size_m / m_config.reference_large_room_m, 0.0f, 1.0f);
    return estimate;
}

const AcousticOverrideZone*
AcousticEnvironmentEstimator::FindActiveZone(const glm::vec3& listener_position) const {
    const AcousticOverrideZone* best = nullptr;
    float best_distance = 0.0f;
    for (const auto& zone : m_override_zones) {
        if (zone.radius <= 0.0f) {
            continue;
        }
        const float distance = glm::distance(listener_position, zone.center);
        if (distance > zone.radius) {
            continue;
        }
        if (best == nullptr || zone.priority > best->priority ||
            (zone.priority == best->priority &&
             (distance < best_distance || (distance == best_distance && zone.id < best->id)))) {
            best = &zone;
            best_distance = distance;
        }
    }
    return best;
}

AcousticReverbParameters
AcousticEnvironmentEstimator::EffectiveReverbParameters(const glm::vec3& listener_position) const {
    if (const AcousticOverrideZone* zone = FindActiveZone(listener_position)) {
        AcousticReverbOverride zone_override = zone->reverb;
        if (zone_override.label.empty()) {
            zone_override.label = zone->id;
        }
        return ReverbParametersFromOverride(zone_override);
    }
    if (m_biome_override.has_value()) {
        return ReverbParametersFromOverride(*m_biome_override);
    }
    return m_committed_params;
}

AcousticReverbParameters AcousticEnvironmentEstimator::Update(const glm::vec3& listener_position,
                                                              float dt_seconds,
                                                              const AcousticProbeFn& probe) {
    ++m_telemetry.frames_updated;

    // Spatial hysteresis: only re-anchor the probe origin once the listener
    // moves at least position_deadband_m from the current anchor.
    if (!m_has_anchor ||
        glm::distance(listener_position, m_probe_anchor) >= m_config.position_deadband_m) {
        m_probe_anchor = listener_position;
        m_has_anchor = true;
    }

    std::uint32_t rays_cast = 0u;
    if (probe) {
        const std::uint32_t budget = m_config.rays_per_frame;
        for (std::uint32_t ray = 0; ray < budget; ++ray) {
            const std::uint32_t slot_index = m_next_probe_index;
            m_next_probe_index = (m_next_probe_index + 1u) % m_config.probe_count;

            const AcousticProbeHit hit =
                probe(m_probe_anchor, m_directions[slot_index], m_config.max_ray_distance_m);
            ++rays_cast;

            ProbeSlot& slot = m_slots[slot_index];
            slot.valid = true;
            slot.hit = hit.hit;
            if (hit.hit) {
                slot.distance = std::clamp(hit.distance, 0.0f, m_config.max_ray_distance_m);
                slot.absorption =
                    ResolveMaterialAbsorption(hit.material_id, m_registry, hit.absorption);
            } else {
                slot.distance = m_config.max_ray_distance_m;
                slot.absorption = m_config.fallback_absorption;
            }
        }
    }

    m_telemetry.last_frame_rays_cast = rays_cast;
    m_telemetry.max_rays_in_single_frame =
        std::max(m_telemetry.max_rays_in_single_frame, rays_cast);
    m_telemetry.total_rays_cast += rays_cast;

    m_raw_estimate = ComputeRawEstimate();
    if (!m_has_smoothed) {
        m_smoothed_estimate = m_raw_estimate;
        m_has_smoothed = true;
        m_committed_params = ReverbParametersFromEstimate(m_smoothed_estimate, m_config);
        ++m_telemetry.commit_count;
    } else {
        float alpha = 1.0f;
        if (m_config.smoothing_tau_seconds > 0.0f && dt_seconds >= 0.0f) {
            alpha = dt_seconds > 0.0f
                        ? (1.0f - std::exp(-dt_seconds / m_config.smoothing_tau_seconds))
                        : 0.0f;
        }
        m_smoothed_estimate.room_size_m =
            Lerp(m_smoothed_estimate.room_size_m, m_raw_estimate.room_size_m, alpha);
        m_smoothed_estimate.room_size01 = std::clamp(
            m_smoothed_estimate.room_size_m / m_config.reference_large_room_m, 0.0f, 1.0f);
        m_smoothed_estimate.openness = std::clamp(
            Lerp(m_smoothed_estimate.openness, m_raw_estimate.openness, alpha), 0.0f, 1.0f);
        m_smoothed_estimate.open_direction =
            glm::mix(m_smoothed_estimate.open_direction, m_raw_estimate.open_direction, alpha);
        for (std::size_t band = 0; band < Materials::kAcousticBandCount; ++band) {
            m_smoothed_estimate.band_absorption[band] =
                ClampAbsorption(Lerp(m_smoothed_estimate.band_absorption[band],
                                     m_raw_estimate.band_absorption[band],
                                     alpha));
        }
        m_smoothed_estimate.avg_absorption =
            (m_smoothed_estimate.band_absorption[0] + m_smoothed_estimate.band_absorption[1] +
             m_smoothed_estimate.band_absorption[2]) /
            static_cast<float>(Materials::kAcousticBandCount);
        m_smoothed_estimate.valid_samples = m_raw_estimate.valid_samples;
        m_smoothed_estimate.hit_samples = m_raw_estimate.hit_samples;

        const AcousticReverbParameters candidate =
            ReverbParametersFromEstimate(m_smoothed_estimate, m_config);
        if (ExceedsHysteresis(candidate, m_committed_params, m_config)) {
            m_committed_params = candidate;
            ++m_telemetry.commit_count;
        }
    }

    m_effective_params = EffectiveReverbParameters(listener_position);
    return m_effective_params;
}

} // namespace Luminumbra::Client::Audio
