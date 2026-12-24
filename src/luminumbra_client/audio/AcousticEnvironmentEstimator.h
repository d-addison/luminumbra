#pragma once

// Bounded ray-probe acoustic environment estimator.
//
// Samples surrounding geometry with a deterministic spherical probe ring under a
// fixed per-frame ray budget amortised over frames, computes enclosure openness,
// characteristic room size, and three-band surface absorption from the physical
// material table, and maps those metrics to diffuse reverb parameters with
// spatial and output hysteresis so small listener motion never causes parameter
// oscillation. Authored biome or zone overrides win over the estimate so a
// stylised mix remains possible alongside plausible estimated defaults.
//
// Client/presentation-only: reads geometry/material data and drives audio
// reverb parameters; never mutates simulation state or world_hash.

#include "luminumbra/core/Types.h"
#include "luminumbra_common/materials/PhysicalMaterial.h"

#include <glm/glm.hpp>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Systems {
class PhysicsSystem;
}

namespace Luminumbra::Client::Audio {

inline constexpr std::uint32_t kMinProbeCount = 6u;
inline constexpr std::uint32_t kMaxProbeCount = 64u;
inline constexpr std::uint32_t kDefaultProbeCount = 24u;
inline constexpr std::uint32_t kDefaultRaysPerFrame = 4u;

struct AcousticProbeHit {
    bool hit = false;
    float distance = 0.0f; // Metres along ray in [0, max_ray_distance_m].
    // Three-band absorption [low, mid, high] in [0, 1]. Used directly when
    // material_id is empty or not found in a PhysicalMaterialRegistry.
    Materials::BandValues absorption{0.20f, 0.20f, 0.20f};
    // Optional material ID from PhysicalMaterialRegistry (e.g. "stone", "thatch").
    // When non-empty and resolved, its band absorption overrides `absorption`.
    std::string_view material_id;
};

using AcousticProbeFn = std::function<AcousticProbeHit(
    const glm::vec3& origin, const glm::vec3& unit_direction, float max_distance)>;

struct EstimatorConfig {
    std::uint32_t probe_count = kDefaultProbeCount;
    std::uint32_t rays_per_frame = kDefaultRaysPerFrame;
    float max_ray_distance_m = 40.0f;
    float reference_large_room_m = 20.0f;
    float min_rt60_seconds = 0.15f;
    float max_rt60_seconds = 4.50f;
    // Spatial deadband: listener motion within this radius of the probe anchor
    // keeps the probe origin anchored so small fidgets do not flicker rays.
    float position_deadband_m = 0.35f;
    // Exponential smoothing time constant (seconds) applied to raw estimates.
    float smoothing_tau_seconds = 0.45f;
    // Output hysteresis thresholds: smoothed parameters are committed only when
    // at least one tracked axis moves by at least its deadband.
    float wet_hysteresis = 0.03f;
    float decay_hysteresis = 0.08f;
    float pre_delay_hysteresis_ms = 2.0f;
    Materials::BandValues fallback_absorption{0.20f, 0.20f, 0.20f};
};

struct AcousticEnvironmentEstimate {
    float room_size_m = 0.0f; // Effective characteristic enclosed radius (m).
    float room_size01 = 0.0f; // Normalized room size in [0, 1].
    float openness = 1.0f;    // [0, 1]: 0 = fully enclosed, 1 = fully open.
    float avg_absorption = 0.20f;
    Materials::BandValues band_absorption{0.20f, 0.20f, 0.20f};
    std::uint32_t valid_samples = 0u;
    std::uint32_t hit_samples = 0u;
    // Mean direction of the probes that met nothing. Zero when all or none did; its
    // length says how much the openings lie on one side.
    glm::vec3 open_direction{0.0f};
};

struct AcousticReverbParameters {
    float wet = 0.10f;                                     // [0, 1] diffuse reverb send/mix.
    float dry = 0.90f;                                     // [0, 1] direct dry path gain.
    float decay = 0.30f;                                   // Broadband RT60 in seconds.
    Materials::BandValues rt60_bands{0.30f, 0.30f, 0.30f}; // [low, mid, high] RT60 (s).
    float pre_delay_ms = 5.0f;                             // Early-reflection onset delay (ms).
    float hf_damping = 0.30f;                              // [0, 1] high-frequency tail damping.
    float diffusion = 0.25f;                               // [0, 1] diffuse tail density.
    bool from_override = false;
    std::string override_label;
};

struct AcousticReverbOverride {
    std::string label;
    float wet = 0.20f;
    float dry = 0.80f;
    float decay = 1.0f;
    std::optional<Materials::BandValues> rt60_bands = std::nullopt;
    std::optional<float> pre_delay_ms = std::nullopt;
    std::optional<float> hf_damping = std::nullopt;
    std::optional<float> diffusion = std::nullopt;
};

struct AcousticOverrideZone {
    std::string id;
    glm::vec3 center{0.0f};
    float radius = 0.0f;
    int priority = 0; // Higher priority wins on overlap; ties break by distance then id.
    AcousticReverbOverride reverb;
};

struct EstimatorTelemetry {
    std::uint32_t last_frame_rays_cast = 0u;
    std::uint32_t max_rays_in_single_frame = 0u;
    std::uint64_t total_rays_cast = 0u;
    std::uint64_t frames_updated = 0u;
    std::uint64_t commit_count = 0u;
};

// Look up three-band absorption from a PhysicalMaterialRegistry by material ID,
// falling back to `fallback` when the registry is null or the ID is absent.
[[nodiscard]] Materials::BandValues
ResolveMaterialAbsorption(std::string_view material_id,
                          const Materials::PhysicalMaterialRegistry* registry,
                          const Materials::BandValues& fallback);

// Resolve three-band absorption for a terrain MaterialType code, preferring the
// physical material table when available and falling back to a broadcast scalar.
[[nodiscard]] Materials::BandValues
ResolveTerrainMaterialAbsorption(MaterialType material,
                                 float fallback_scalar_absorption,
                                 const Materials::PhysicalMaterialRegistry* registry);

// Pure mapping from an enclosure estimate to reverb stage parameters.
[[nodiscard]] AcousticReverbParameters
ReverbParametersFromEstimate(const AcousticEnvironmentEstimate& estimate,
                             const EstimatorConfig& config = {});

// Pure conversion of an authored override into deterministic reverb parameters.
[[nodiscard]] AcousticReverbParameters
ReverbParametersFromOverride(const AcousticReverbOverride& authored_override);

// Adapter that probes a live Jolt PhysicsSystem using PhysicsSystem::audio_raycast
// and resolves hit absorption against an optional PhysicalMaterialRegistry.
[[nodiscard]] AcousticProbeFn
MakePhysicsProbe(const Systems::PhysicsSystem& physics_system,
                 const Materials::PhysicalMaterialRegistry* registry = nullptr);

class AcousticEnvironmentEstimator {
public:
    explicit AcousticEnvironmentEstimator(
        EstimatorConfig config = {}, const Materials::PhysicalMaterialRegistry* registry = nullptr);

    void SetMaterialRegistry(const Materials::PhysicalMaterialRegistry* registry) {
        m_registry = registry;
    }

    void SetBiomeOverride(const std::optional<AcousticReverbOverride>& biome_override);
    void RegisterOverrideZone(const AcousticOverrideZone& zone);
    void UnregisterOverrideZone(const std::string& zone_id);
    void ClearOverrideZones();

    // Advance the probe ring by at most config().rays_per_frame rays, apply
    // smoothing and hysteresis, and return the active reverb parameters (with
    // zone/biome overrides taking precedence over the estimate).
    AcousticReverbParameters
    Update(const glm::vec3& listener_position, float dt_seconds, const AcousticProbeFn& probe);

    // Resolve active parameters without casting additional rays.
    [[nodiscard]] AcousticReverbParameters
    EffectiveReverbParameters(const glm::vec3& listener_position) const;

    // Clear all cached probe samples, anchor, smoothing, and telemetry counters.
    // Authored overrides and configuration are preserved.
    void Reset();

    [[nodiscard]] const EstimatorConfig& Config() const {
        return m_config;
    }
    [[nodiscard]] const AcousticEnvironmentEstimate& RawEstimate() const {
        return m_raw_estimate;
    }
    [[nodiscard]] const AcousticEnvironmentEstimate& SmoothedEstimate() const {
        return m_smoothed_estimate;
    }
    [[nodiscard]] const AcousticReverbParameters& EstimatedReverb() const {
        return m_committed_params;
    }
    [[nodiscard]] const AcousticReverbParameters& EffectiveReverb() const {
        return m_effective_params;
    }
    [[nodiscard]] const EstimatorTelemetry& Telemetry() const {
        return m_telemetry;
    }

private:
    struct ProbeSlot {
        bool valid = false;
        bool hit = false;
        float distance = 0.0f;
        Materials::BandValues absorption{0.20f, 0.20f, 0.20f};
    };

    void RebuildProbeRing();
    [[nodiscard]] AcousticEnvironmentEstimate ComputeRawEstimate() const;
    [[nodiscard]] const AcousticOverrideZone*
    FindActiveZone(const glm::vec3& listener_position) const;

    EstimatorConfig m_config;
    const Materials::PhysicalMaterialRegistry* m_registry = nullptr;
    std::vector<glm::vec3> m_directions;
    std::vector<ProbeSlot> m_slots;
    std::uint32_t m_next_probe_index = 0u;

    bool m_has_anchor = false;
    glm::vec3 m_probe_anchor{0.0f};

    bool m_has_smoothed = false;
    AcousticEnvironmentEstimate m_raw_estimate{};
    AcousticEnvironmentEstimate m_smoothed_estimate{};
    AcousticReverbParameters m_committed_params{};
    AcousticReverbParameters m_effective_params{};

    std::optional<AcousticReverbOverride> m_biome_override;
    std::vector<AcousticOverrideZone> m_override_zones;
    EstimatorTelemetry m_telemetry{};
};

} // namespace Luminumbra::Client::Audio
