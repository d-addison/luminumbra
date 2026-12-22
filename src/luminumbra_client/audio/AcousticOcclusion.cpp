#include "audio/AcousticOcclusion.h"

#include "luminumbra_common/core/DeterministicRng.h"
#include "luminumbra_common/systems/PhysicsSystem.h"

#include <algorithm>
#include <cmath>
#include <glm/geometric.hpp>
#include <limits>
#include <utility>

namespace Luminumbra::Client::Audio {
namespace {

constexpr float kWallAdvanceMeters = 0.05f;
constexpr float kSolidEscapeStepMeters = 0.25f;
constexpr float kPositionResetThresholdMeters = 0.25f;
constexpr float kDiffractionBandCap = 0.85f;
constexpr float kCombinedBandCap = 0.95f;
constexpr float kOpenTransmissionEpsilon = 0.9999f;
constexpr float kSmoothingGainSnap = 1.0e-4f;
constexpr float kSmoothingHzSnap = 0.5f;

constexpr std::array<float, kAcousticBandCount> kDiffractionDetourWeight = {0.30f, 0.65f, 1.35f};
constexpr std::array<float, kAcousticBandCount> kDiffractionAngleWeight = {0.25f, 0.50f, 0.90f};

constexpr auto kProbeBaseOffsets = std::to_array<std::pair<float, float>>({
    {1.2f, 0.0f},
    {-1.2f, 0.0f},
    {2.4f, 0.0f},
    {-2.4f, 0.0f},
    {3.6f, 0.0f},
    {-3.6f, 0.0f},
    {0.0f, 1.8f},
    {1.8f, 1.4f},
    {-1.8f, 1.4f},
});

float SanitizeUnit(float value) {
    if (!std::isfinite(value)) {
        return 0.0f;
    }
    return std::clamp(value, 0.0f, 1.0f);
}

AcousticOcclusionBands ComputeDiffractionBands(float detour_meters, float bend_radians) {
    const float detour = std::max(0.0f, detour_meters);
    const float angle = std::max(0.0f, bend_radians);
    AcousticOcclusionBands bands{};
    for (std::size_t band = 0; band < kAcousticBandCount; ++band) {
        const float denom =
            1.0f + kDiffractionDetourWeight[band] * detour + kDiffractionAngleWeight[band] * angle;
        bands[band] = std::clamp(kDiffractionBandCap / denom, 0.0f, kDiffractionBandCap);
    }
    return bands;
}

std::string_view MapPhysicsMaterialId(int material_type, float material_absorption) {
    switch (material_type) {
        case 0:
            return "stone";
        case 1:
            // MaterialType::Stone (absorption 0.15) vs legacy Y-band Dirt (absorption 0.25).
            return material_absorption >= 0.20f ? "soil" : "stone";
        case 2:
            // MaterialType::Soil (absorption 0.25) vs legacy Y-band Grass (absorption 0.40).
            return material_absorption >= 0.32f ? "thatch" : "soil";
        case 3: // MaterialType::Grass
            return "thatch";
        case 4: // MaterialType::Sand
            return "sand";
        case 5: // MaterialType::Deepslate
            return "stone";
        case 6: // MaterialType::LuminCrystal
            return "glass";
        case 7: // MaterialType::Water
            return "water";
        default:
            return "stone";
    }
}

AcousticOcclusionMaterial MakeWaterMaterial() {
    return AcousticOcclusionMaterial{
        .id = "water",
        .absorption = {0.50f, 0.70f, 0.85f},
        .scattering = {0.10f, 0.10f, 0.10f},
        .transmission = {0.020f, 0.005f, 0.002f},
    };
}

} // namespace

AcousticOcclusionMaterialTable::AcousticOcclusionMaterialTable() {
    // Matches data/common/physical_materials.json for the core acoustic classes.
    Insert({"cloth", {0.15f, 0.45f, 0.60f}, {0.20f, 0.25f, 0.30f}, {0.40f, 0.30f, 0.20f}});
    Insert({"glass", {0.06f, 0.03f, 0.02f}, {0.02f, 0.02f, 0.02f}, {0.06f, 0.044f, 0.011f}});
    Insert({"sand", {0.20f, 0.50f, 0.65f}, {0.35f, 0.45f, 0.55f}, {0.031f, 0.012f, 0.008f}});
    Insert({"soil", {0.15f, 0.40f, 0.55f}, {0.30f, 0.40f, 0.50f}, {0.031f, 0.012f, 0.008f}});
    Insert({"steel", {0.02f, 0.02f, 0.02f}, {0.05f, 0.05f, 0.05f}, {0.20f, 0.025f, 0.01f}});
    Insert({"stone", {0.13f, 0.20f, 0.24f}, {0.15f, 0.20f, 0.25f}, {0.015f, 0.002f, 0.001f}});
    Insert({"thatch", {0.25f, 0.60f, 0.75f}, {0.30f, 0.40f, 0.50f}, {0.25f, 0.15f, 0.08f}});
    Insert({"wood_dry", {0.11f, 0.07f, 0.06f}, {0.10f, 0.10f, 0.10f}, {0.07f, 0.014f, 0.005f}});
    Insert(MakeWaterMaterial());
    if (const auto* stone = Find("stone")) {
        m_default_material = *stone;
    }
}

AcousticOcclusionMaterialTable AcousticOcclusionMaterialTable::WithDefaults() {
    return AcousticOcclusionMaterialTable{};
}

AcousticOcclusionMaterialTable
AcousticOcclusionMaterialTable::FromRegistry(const Materials::PhysicalMaterialRegistry& registry) {
    AcousticOcclusionMaterialTable table(EmptyTag{});
    for (const auto& entry : registry.Materials()) {
        table.Insert(AcousticOcclusionMaterial{
            .id = entry.id,
            .absorption = entry.absorption,
            .scattering = entry.scattering,
            .transmission = entry.transmission,
        });
    }
    if (!table.Find("water")) {
        table.Insert(MakeWaterMaterial());
    }
    if (const auto* stone = table.Find("stone")) {
        table.m_default_material = *stone;
    }
    return table;
}

void AcousticOcclusionMaterialTable::Insert(AcousticOcclusionMaterial material) {
    for (std::size_t band = 0; band < kAcousticBandCount; ++band) {
        material.absorption[band] = SanitizeUnit(material.absorption[band]);
        material.scattering[band] = SanitizeUnit(material.scattering[band]);
        material.transmission[band] = SanitizeUnit(material.transmission[band]);
    }
    std::string key = material.id;
    m_materials.insert_or_assign(std::move(key), std::move(material));
}

const AcousticOcclusionMaterial* AcousticOcclusionMaterialTable::Find(std::string_view id) const {
    const auto it = m_materials.find(id);
    return it != m_materials.end() ? &it->second : nullptr;
}

const AcousticOcclusionMaterial&
AcousticOcclusionMaterialTable::ResolveOrDefault(std::string_view id) const {
    if (const auto* found = Find(id)) {
        return *found;
    }
    return m_default_material;
}

const AcousticOcclusionMaterial&
AcousticOcclusionMaterialTable::ResolvePhysicsHit(int material_type,
                                                  float material_absorption) const {
    return ResolveOrDefault(MapPhysicsMaterialId(material_type, material_absorption));
}

AcousticRaycastFn MakePhysicsAcousticRaycast(const Systems::PhysicsSystem& physics,
                                             const AcousticOcclusionMaterialTable& materials) {
    return [&physics, &materials](const glm::vec3& from, const glm::vec3& to) -> AcousticRayHit {
        const auto raw = physics.audio_raycast(from, to);
        AcousticRayHit result;
        if (!raw.hit) {
            return result;
        }
        result.hit = true;
        result.distance = raw.distance;
        result.point = raw.hit_point;
        result.normal = raw.surface_normal;
        result.material = materials.ResolvePhysicsHit(raw.material_type, raw.material_absorption);
        return result;
    };
}

AcousticTransmissionResponse
EvaluateTransmissionResponse(const AcousticOcclusionBands& transmission) {
    const float t_low = SanitizeUnit(transmission[0]);
    const float t_mid = SanitizeUnit(transmission[1]);
    const float t_high = SanitizeUnit(transmission[2]);

    if (t_low >= kOpenTransmissionEpsilon && t_mid >= kOpenTransmissionEpsilon &&
        t_high >= kOpenTransmissionEpsilon) {
        return AcousticTransmissionResponse{
            .occlusion = 0.0f,
            .level_gain = 1.0f,
            .low_pass_hz = kMaxLowPassHz,
        };
    }

    const float t_broad = std::clamp(0.50f * t_low + 0.35f * t_mid + 0.15f * t_high, 0.0f, 1.0f);
    const float level_gain =
        std::clamp(kMinAudibleGain + (1.0f - kMinAudibleGain) * std::pow(t_broad, 0.35f),
                   kMinAudibleGain,
                   1.0f);
    const float occlusion = std::clamp(1.0f - level_gain, 0.0f, 1.0f);

    const float hf_pass = std::clamp(0.35f * t_mid + 0.65f * t_high, 0.0f, 1.0f);
    const float freq_factor = std::pow(hf_pass, 0.25f);
    const float low_pass_hz =
        std::clamp(kMinLowPassHz * std::pow(kMaxLowPassHz / kMinLowPassHz, freq_factor),
                   kMinLowPassHz,
                   kMaxLowPassHz);

    return AcousticTransmissionResponse{
        .occlusion = occlusion,
        .level_gain = level_gain,
        .low_pass_hz = low_pass_hz,
    };
}

AcousticOcclusionSolver::AcousticOcclusionSolver(AcousticOcclusionConfig config)
    : m_config(config) {
    if (m_config.exit_occluded_threshold > m_config.enter_occluded_threshold) {
        m_config.exit_occluded_threshold = m_config.enter_occluded_threshold;
    }
    if (m_config.hysteresis_confirm_frames == 0) {
        m_config.hysteresis_confirm_frames = 1;
    }
}

void AcousticOcclusionSolver::SetConfig(const AcousticOcclusionConfig& config) {
    const bool was_enabled = m_config.enabled;
    m_config = config;
    if (m_config.exit_occluded_threshold > m_config.enter_occluded_threshold) {
        m_config.exit_occluded_threshold = m_config.enter_occluded_threshold;
    }
    if (m_config.hysteresis_confirm_frames == 0) {
        m_config.hysteresis_confirm_frames = 1;
    }
    if (was_enabled && !m_config.enabled) {
        m_active_trace_handle.reset();
        for (auto& kv : m_sources) {
            ResetToOpen(kv.second);
        }
    }
}

void AcousticOcclusionSolver::SetEnabled(bool enabled) {
    if (m_config.enabled == enabled) {
        return;
    }
    m_config.enabled = enabled;
    if (!enabled) {
        m_active_trace_handle.reset();
        for (auto& kv : m_sources) {
            ResetToOpen(kv.second);
        }
    }
}

void AcousticOcclusionSolver::UpsertSource(Common::AudioEventHandle handle,
                                           const glm::vec3& position) {
    auto it = m_sources.find(handle);
    if (it == m_sources.end()) {
        SourceEntry entry;
        entry.position = position;
        m_sources.emplace(handle, entry);
        return;
    }
    auto& entry = it->second;
    if (entry.trace.stage != TraceStage::Idle &&
        glm::distance(entry.trace.source_origin, position) > kPositionResetThresholdMeters) {
        entry.trace.stage = TraceStage::Idle;
        if (m_active_trace_handle && *m_active_trace_handle == handle) {
            m_active_trace_handle.reset();
        }
    }
    entry.position = position;
}

void AcousticOcclusionSolver::RemoveSource(Common::AudioEventHandle handle) {
    m_sources.erase(handle);
    if (m_active_trace_handle && *m_active_trace_handle == handle) {
        m_active_trace_handle.reset();
    }
}

void AcousticOcclusionSolver::Clear() {
    m_sources.clear();
    m_active_trace_handle.reset();
    m_last_frame_rays = 0;
}

void AcousticOcclusionSolver::ResetToOpen(SourceEntry& entry) const {
    entry.state.occlusion = 0.0f;
    entry.state.level_gain = 1.0f;
    entry.state.low_pass_hz = kMaxLowPassHz;
    entry.state.transmission = {1.0f, 1.0f, 1.0f};
    entry.state.wall_count = 0;
    entry.state.occluded = false;
    entry.state.diffracted = false;
    entry.target = entry.state;
    entry.pending_state_streak = 0;
    entry.trace.stage = TraceStage::Idle;
}

void AcousticOcclusionSolver::PrepareDiffractionProbes(Common::AudioEventHandle handle,
                                                       TraceProgress& trace) const {
    const glm::vec3 ref_up =
        std::abs(trace.dir.y) < 0.95f ? glm::vec3(0.0f, 1.0f, 0.0f) : glm::vec3(1.0f, 0.0f, 0.0f);
    const glm::vec3 right_axis = glm::normalize(glm::cross(trace.dir, ref_up));
    const glm::vec3 up_axis = glm::normalize(glm::cross(right_axis, trace.dir));

    const std::size_t count = std::min(static_cast<std::size_t>(m_config.max_diffraction_probes),
                                       kProbeBaseOffsets.size());
    trace.probe_count = static_cast<std::uint32_t>(count);
    trace.probe_index = 0;
    trace.probe_awaiting_second_leg = false;
    trace.diffraction_transmission = {0.0f, 0.0f, 0.0f};
    trace.has_diffracted_path = false;

    for (std::size_t i = 0; i < count; ++i) {
        auto rng = luminumbra::core::DeterministicRng::for_module(
            m_config.seed, "audio", "occlusion", handle, static_cast<std::uint64_t>(i));
        const float jitter_right = (rng.next_unit() * 2.0f - 1.0f) * 0.08f;
        const float jitter_up = (rng.next_unit() * 2.0f - 1.0f) * 0.08f;
        const auto [offset_right, offset_up] = kProbeBaseOffsets[i];
        trace.probe_waypoints[i] = trace.first_hit_point + trace.first_hit_normal * 0.05f +
                                   right_axis * (offset_right + jitter_right) +
                                   up_axis * (offset_up + jitter_up);
    }
    trace.stage = count > 0 ? TraceStage::DiffractionProbes : TraceStage::Idle;
}

void AcousticOcclusionSolver::CommitTraceSample(SourceEntry& entry,
                                                const AcousticOcclusionBands& combined_transmission,
                                                std::uint32_t wall_count,
                                                bool diffracted) {
    const auto response = EvaluateTransmissionResponse(combined_transmission);
    entry.state.evaluated = true;

    const auto apply_open_target = [&]() {
        entry.target.occlusion = 0.0f;
        entry.target.level_gain = 1.0f;
        entry.target.low_pass_hz = kMaxLowPassHz;
        entry.target.transmission = {1.0f, 1.0f, 1.0f};
        entry.target.wall_count = 0;
        entry.target.occluded = false;
        entry.target.diffracted = false;
    };

    const auto apply_occluded_target = [&]() {
        entry.target.occlusion = response.occlusion;
        entry.target.level_gain = response.level_gain;
        entry.target.low_pass_hz = response.low_pass_hz;
        entry.target.transmission = combined_transmission;
        entry.target.wall_count = wall_count;
        entry.target.occluded = true;
        entry.target.diffracted = diffracted;
    };

    if (!entry.state.occluded) {
        if (response.occlusion >= m_config.enter_occluded_threshold) {
            ++entry.pending_state_streak;
            if (entry.pending_state_streak >= m_config.hysteresis_confirm_frames) {
                entry.state.occluded = true;
                entry.pending_state_streak = 0;
                ++entry.state.state_transitions;
                apply_occluded_target();
            }
        } else {
            entry.pending_state_streak = 0;
            apply_open_target();
        }
    } else {
        if (response.occlusion <= m_config.exit_occluded_threshold) {
            ++entry.pending_state_streak;
            if (entry.pending_state_streak >= m_config.hysteresis_confirm_frames) {
                entry.state.occluded = false;
                entry.pending_state_streak = 0;
                ++entry.state.state_transitions;
                apply_open_target();
            }
        } else {
            entry.pending_state_streak = 0;
            apply_occluded_target();
        }
    }

    entry.state.transmission = entry.target.transmission;
    entry.state.wall_count = entry.target.wall_count;
    entry.state.diffracted = entry.target.diffracted;
    entry.last_evaluated_epoch = ++m_evaluation_epoch;
}

void AcousticOcclusionSolver::SmoothSource(SourceEntry& entry, float delta_time_seconds) const {
    const float tau = m_config.smoothing_tau_seconds;
    float alpha = 1.0f;
    if (tau > 0.0f && delta_time_seconds > 0.0f) {
        alpha = 1.0f - std::exp(-delta_time_seconds / tau);
    } else if (delta_time_seconds <= 0.0f && tau > 0.0f) {
        alpha = 0.0f;
    }

    auto approach = [alpha](float current, float target, float snap) {
        const float next = current + (target - current) * alpha;
        return std::abs(next - target) <= snap ? target : next;
    };

    entry.state.occlusion =
        approach(entry.state.occlusion, entry.target.occlusion, kSmoothingGainSnap);
    entry.state.level_gain =
        approach(entry.state.level_gain, entry.target.level_gain, kSmoothingGainSnap);

    // Smooth cutoff frequency in log-frequency space for perceptually linear sweeps.
    const float cur_hz = std::clamp(entry.state.low_pass_hz, kMinLowPassHz, kMaxLowPassHz);
    const float tgt_hz = std::clamp(entry.target.low_pass_hz, kMinLowPassHz, kMaxLowPassHz);
    const float log_next = std::log(cur_hz) + (std::log(tgt_hz) - std::log(cur_hz)) * alpha;
    const float next_hz = std::exp(log_next);
    entry.state.low_pass_hz = std::abs(next_hz - tgt_hz) <= kSmoothingHzSnap
                                  ? tgt_hz
                                  : std::clamp(next_hz, kMinLowPassHz, kMaxLowPassHz);
}

std::optional<Common::AudioEventHandle>
AcousticOcclusionSolver::SelectNextSource(const glm::vec3& listener_pos) const {
    if (m_active_trace_handle && m_sources.contains(*m_active_trace_handle)) {
        return m_active_trace_handle;
    }
    std::optional<Common::AudioEventHandle> best_handle;
    std::uint64_t best_epoch = std::numeric_limits<std::uint64_t>::max();
    float best_dist_sq = std::numeric_limits<float>::infinity();

    for (const auto& [handle, entry] : m_sources) {
        const glm::vec3 diff = entry.position - listener_pos;
        const float dist_sq = glm::dot(diff, diff);
        if (!best_handle || entry.last_evaluated_epoch < best_epoch ||
            (entry.last_evaluated_epoch == best_epoch && dist_sq < best_dist_sq)) {
            best_epoch = entry.last_evaluated_epoch;
            best_dist_sq = dist_sq;
            best_handle = handle;
        }
    }
    return best_handle;
}

bool AcousticOcclusionSolver::StepDirectMarch(Common::AudioEventHandle handle,
                                              SourceEntry& entry,
                                              const AcousticRaycastFn& raycast,
                                              std::uint32_t& rays_used) {
    if (rays_used >= m_config.ray_budget_per_frame) {
        return false;
    }

    auto& trace = entry.trace;
    ++rays_used;
    const AcousticRayHit hit = raycast(trace.cursor, trace.listener_origin);
    if (!hit.hit) {
        if (trace.wall_count == 0) {
            CommitTraceSample(entry, {1.0f, 1.0f, 1.0f}, 0, false);
            trace.stage = TraceStage::Idle;
            return true;
        }
        PrepareDiffractionProbes(handle, trace);
        if (trace.stage == TraceStage::Idle) {
            CommitTraceSample(entry, trace.direct_transmission, trace.wall_count, false);
            return true;
        }
        return false;
    }

    const bool same_surface = (hit.surface_id != 0 && hit.surface_id == trace.last_surface_id);
    if (!same_surface) {
        if (trace.wall_count == 0) {
            trace.first_hit_point = hit.point;
            trace.first_hit_normal = hit.normal;
        }
        for (std::size_t band = 0; band < kAcousticBandCount; ++band) {
            const float factor = std::clamp(
                SanitizeUnit(hit.material.transmission[band]), kMinBandTransmission, 1.0f);
            trace.direct_transmission[band] *= factor;
        }
        ++trace.wall_count;
        trace.last_surface_id = hit.surface_id;
    }

    const float hit_dist = std::max(0.0f, hit.distance);
    if (same_surface) {
        const float advance = std::max(hit_dist + kWallAdvanceMeters, kSolidEscapeStepMeters);
        trace.cursor += trace.dir * advance;
    } else {
        trace.cursor = hit.point + trace.dir * kWallAdvanceMeters;
    }
    ++trace.direct_steps;

    const float remaining = glm::dot(trace.listener_origin - trace.cursor, trace.dir);
    const std::uint32_t max_steps = std::max<std::uint32_t>(1u, m_config.max_wall_crossings) * 2u;
    if (trace.wall_count >= m_config.max_wall_crossings || trace.direct_steps >= max_steps ||
        remaining <= kWallAdvanceMeters) {
        PrepareDiffractionProbes(handle, trace);
        if (trace.stage == TraceStage::Idle) {
            CommitTraceSample(entry, trace.direct_transmission, trace.wall_count, false);
            return true;
        }
    }
    return false;
}

bool AcousticOcclusionSolver::StepDiffractionProbe(SourceEntry& entry,
                                                   const AcousticRaycastFn& raycast,
                                                   std::uint32_t& rays_used) {
    if (rays_used >= m_config.ray_budget_per_frame) {
        return false;
    }

    auto& trace = entry.trace;
    if (trace.probe_index >= trace.probe_count) {
        AcousticOcclusionBands combined = trace.direct_transmission;
        if (trace.has_diffracted_path) {
            for (std::size_t band = 0; band < kAcousticBandCount; ++band) {
                combined[band] = std::min(kCombinedBandCap,
                                          std::hypot(trace.direct_transmission[band],
                                                     trace.diffraction_transmission[band]));
            }
        }
        CommitTraceSample(entry, combined, trace.wall_count, trace.has_diffracted_path);
        trace.stage = TraceStage::Idle;
        return true;
    }

    const glm::vec3& waypoint = trace.probe_waypoints[trace.probe_index];
    ++rays_used;
    if (!trace.probe_awaiting_second_leg) {
        const AcousticRayHit leg1 = raycast(trace.source_origin, waypoint);
        if (leg1.hit) {
            ++trace.probe_index;
        } else {
            trace.probe_awaiting_second_leg = true;
        }
    } else {
        const AcousticRayHit leg2 = raycast(waypoint, trace.listener_origin);
        trace.probe_awaiting_second_leg = false;
        if (!leg2.hit) {
            const glm::vec3 v1 = waypoint - trace.source_origin;
            const glm::vec3 v2 = trace.listener_origin - waypoint;
            const float len1 = glm::length(v1);
            const float len2 = glm::length(v2);
            if (len1 > 1.0e-4f && len2 > 1.0e-4f) {
                const float detour = std::max(0.0f, (len1 + len2) - trace.direct_distance);
                const float cos_angle = std::clamp(glm::dot(v1 / len1, v2 / len2), -1.0f, 1.0f);
                const float bend_angle = std::acos(cos_angle);
                const AcousticOcclusionBands diff = ComputeDiffractionBands(detour, bend_angle);
                if (!trace.has_diffracted_path || diff[0] > trace.diffraction_transmission[0]) {
                    trace.diffraction_transmission = diff;
                    trace.has_diffracted_path = true;
                }
            }
        }
        ++trace.probe_index;
    }

    if (trace.probe_index >= trace.probe_count) {
        AcousticOcclusionBands combined = trace.direct_transmission;
        if (trace.has_diffracted_path) {
            for (std::size_t band = 0; band < kAcousticBandCount; ++band) {
                combined[band] = std::min(kCombinedBandCap,
                                          std::hypot(trace.direct_transmission[band],
                                                     trace.diffraction_transmission[band]));
            }
        }
        CommitTraceSample(entry, combined, trace.wall_count, trace.has_diffracted_path);
        trace.stage = TraceStage::Idle;
        return true;
    }
    return false;
}

void AcousticOcclusionSolver::Update(const glm::vec3& listener_pos,
                                     float delta_time_seconds,
                                     const AcousticRaycastFn& raycast) {
    ++m_frame_count;
    m_last_frame_rays = 0;

    if (!m_config.enabled) {
        m_active_trace_handle.reset();
        for (auto& kv : m_sources) {
            ResetToOpen(kv.second);
        }
        return;
    }

    if (!raycast) {
        m_active_trace_handle.reset();
        for (auto& kv : m_sources) {
            CommitTraceSample(kv.second, {1.0f, 1.0f, 1.0f}, 0, false);
            SmoothSource(kv.second, delta_time_seconds);
        }
        return;
    }

    std::uint32_t rays_used = 0;
    std::size_t completed_this_frame = 0;
    const std::size_t max_completions = m_sources.size();

    while (rays_used < m_config.ray_budget_per_frame && completed_this_frame < max_completions &&
           !m_sources.empty()) {
        const auto selected = SelectNextSource(listener_pos);
        if (!selected) {
            break;
        }
        const Common::AudioEventHandle handle = *selected;
        auto it = m_sources.find(handle);
        if (it == m_sources.end()) {
            m_active_trace_handle.reset();
            break;
        }
        auto& entry = it->second;
        auto& trace = entry.trace;

        if (trace.stage != TraceStage::Idle &&
            glm::distance(trace.listener_origin, listener_pos) > kPositionResetThresholdMeters) {
            trace.stage = TraceStage::Idle;
        }

        if (trace.stage == TraceStage::Idle) {
            const glm::vec3 delta = listener_pos - entry.position;
            const float distance = glm::length(delta);
            if (distance < 1.0e-4f) {
                CommitTraceSample(entry, {1.0f, 1.0f, 1.0f}, 0, false);
                m_active_trace_handle.reset();
                ++completed_this_frame;
                continue;
            }
            trace = TraceProgress{};
            trace.stage = TraceStage::DirectMarch;
            trace.source_origin = entry.position;
            trace.listener_origin = listener_pos;
            trace.direct_distance = distance;
            trace.dir = delta / distance;
            trace.cursor = entry.position;
            m_active_trace_handle = handle;
        }

        bool finished = false;
        if (trace.stage == TraceStage::DirectMarch) {
            finished = StepDirectMarch(handle, entry, raycast, rays_used);
        } else if (trace.stage == TraceStage::DiffractionProbes) {
            finished = StepDiffractionProbe(entry, raycast, rays_used);
        }

        if (finished) {
            m_active_trace_handle.reset();
            ++completed_this_frame;
        }
    }

    m_last_frame_rays = rays_used;
    m_total_rays += rays_used;

    for (auto& kv : m_sources) {
        SmoothSource(kv.second, delta_time_seconds);
    }
}

std::optional<AcousticOcclusionState>
AcousticOcclusionSolver::GetSourceState(Common::AudioEventHandle handle) const {
    const auto it = m_sources.find(handle);
    if (it == m_sources.end()) {
        return std::nullopt;
    }
    return it->second.state;
}

} // namespace Luminumbra::Client::Audio
