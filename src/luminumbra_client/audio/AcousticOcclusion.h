#pragma once

#include "luminumbra_common/components/audio/AudioTypes.h"
#include "luminumbra_common/materials/PhysicalMaterial.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <glm/vec3.hpp>
#include <map>
#include <optional>
#include <string>
#include <string_view>

namespace Luminumbra::Systems {
class PhysicsSystem;
}

namespace Luminumbra::Client::Audio {

inline constexpr std::size_t kAcousticBandCount = Materials::kAcousticBandCount;
inline constexpr float kMinLowPassHz = 250.0f;
inline constexpr float kMaxLowPassHz = 20000.0f;
inline constexpr float kLowPassBypassHz = 19500.0f;
inline constexpr float kMinBandTransmission = 1.0e-4f;
inline constexpr float kMinAudibleGain = 0.02f;

using AcousticOcclusionBands = std::array<float, kAcousticBandCount>;

// Three-band acoustic material properties matching physical_materials.json
// (low <800 Hz, mid 800-8000 Hz, high >8000 Hz).
struct AcousticOcclusionMaterial {
    std::string id = "stone";
    AcousticOcclusionBands absorption = {0.13f, 0.20f, 0.24f};
    AcousticOcclusionBands scattering = {0.15f, 0.20f, 0.25f};
    AcousticOcclusionBands transmission = {0.015f, 0.002f, 0.001f};
};

// Engine-side acoustic material lookup table populated from PhysicalMaterialRegistry.
// Built-in defaults match data/common/physical_materials.json so device-free tests
// and minimal fixtures remain consistent even before disk loading.
class AcousticOcclusionMaterialTable {
public:
    AcousticOcclusionMaterialTable();

    [[nodiscard]] static AcousticOcclusionMaterialTable WithDefaults();
    [[nodiscard]] static AcousticOcclusionMaterialTable
    FromRegistry(const Materials::PhysicalMaterialRegistry& registry);

    void Insert(AcousticOcclusionMaterial material);

    [[nodiscard]] const AcousticOcclusionMaterial* Find(std::string_view id) const;
    [[nodiscard]] const AcousticOcclusionMaterial& ResolveOrDefault(std::string_view id) const;
    [[nodiscard]] const AcousticOcclusionMaterial&
    ResolvePhysicsHit(int material_type, float material_absorption) const;

    [[nodiscard]] std::size_t Size() const {
        return m_materials.size();
    }

private:
    struct EmptyTag {};
    explicit AcousticOcclusionMaterialTable(EmptyTag) {}

    std::map<std::string, AcousticOcclusionMaterial, std::less<>> m_materials;
    AcousticOcclusionMaterial m_default_material{};
};

// Bounded geometry + material ray hit supplied by the engine to the occlusion library.
struct AcousticRayHit {
    bool hit = false;
    float distance = 0.0f;
    glm::vec3 point{0.0f};
    glm::vec3 normal{0.0f, 1.0f, 0.0f};
    AcousticOcclusionMaterial material{};
    // Optional non-zero solid/surface identity so thick solids are never double-counted.
    std::uint64_t surface_id = 0;
};

using AcousticRaycastFn = std::function<AcousticRayHit(const glm::vec3& from, const glm::vec3& to)>;

// Adapts PhysicsSystem::audio_raycast + AcousticOcclusionMaterialTable into the bounded query seam.
[[nodiscard]] AcousticRaycastFn
MakePhysicsAcousticRaycast(const Systems::PhysicsSystem& physics,
                           const AcousticOcclusionMaterialTable& materials);

struct AcousticTransmissionResponse {
    float occlusion = 0.0f;
    float level_gain = 1.0f;
    float low_pass_hz = kMaxLowPassHz;
};

// Pure mapping from 3-band transmission [low, mid, high] in [0, 1] to audible
// occlusion scalar, linear level multiplier, and low-pass filter cutoff (Hz).
[[nodiscard]] AcousticTransmissionResponse
EvaluateTransmissionResponse(const AcousticOcclusionBands& transmission);

struct AcousticOcclusionConfig {
    bool enabled = true;
    std::uint32_t ray_budget_per_frame = 32;
    std::uint32_t max_wall_crossings = 4;
    std::uint32_t max_diffraction_probes = 6;
    std::uint64_t seed = 0x51A0C10Du;
    // Schmitt-trigger hysteresis thresholds and consecutive-evaluation confirmation count.
    float enter_occluded_threshold = 0.05f;
    float exit_occluded_threshold = 0.02f;
    std::uint32_t hysteresis_confirm_frames = 2;
    float smoothing_tau_seconds = 0.08f;
};

struct AcousticOcclusionState {
    float occlusion = 0.0f;
    float level_gain = 1.0f;
    float low_pass_hz = kMaxLowPassHz;
    AcousticOcclusionBands transmission = {1.0f, 1.0f, 1.0f};
    std::uint32_t wall_count = 0;
    bool occluded = false;
    bool diffracted = false;
    bool evaluated = false;
    std::uint64_t state_transitions = 0;
};

// Budgeted, frame-amortised occlusion, multi-wall transmission, and doorway
// diffraction solver with Schmitt-trigger hysteresis and deterministic seeded probing.
class AcousticOcclusionSolver {
public:
    explicit AcousticOcclusionSolver(AcousticOcclusionConfig config = {});

    void SetConfig(const AcousticOcclusionConfig& config);
    [[nodiscard]] const AcousticOcclusionConfig& Config() const {
        return m_config;
    }

    void SetEnabled(bool enabled);
    [[nodiscard]] bool IsEnabled() const {
        return m_config.enabled;
    }

    void UpsertSource(Common::AudioEventHandle handle, const glm::vec3& position);
    void RemoveSource(Common::AudioEventHandle handle);
    void Clear();

    // Advance one frame: casts at most config.ray_budget_per_frame rays across
    // active sources, amortising multi-ray traces and multiple sources across frames.
    void Update(const glm::vec3& listener_pos,
                float delta_time_seconds,
                const AcousticRaycastFn& raycast);

    [[nodiscard]] std::optional<AcousticOcclusionState>
    GetSourceState(Common::AudioEventHandle handle) const;

    [[nodiscard]] std::size_t ActiveSourceCount() const {
        return m_sources.size();
    }
    [[nodiscard]] std::uint32_t LastFrameRayCount() const {
        return m_last_frame_rays;
    }
    [[nodiscard]] std::uint64_t TotalRayCount() const {
        return m_total_rays;
    }
    [[nodiscard]] std::uint64_t FrameCount() const {
        return m_frame_count;
    }

private:
    enum class TraceStage : std::uint8_t {
        Idle = 0,
        DirectMarch,
        DiffractionProbes
    };

    static constexpr std::size_t kMaxProbeWaypoints = 9;

    struct TraceProgress {
        TraceStage stage = TraceStage::Idle;
        glm::vec3 source_origin{0.0f};
        glm::vec3 listener_origin{0.0f};
        glm::vec3 dir{0.0f, 0.0f, -1.0f};
        glm::vec3 cursor{0.0f};
        glm::vec3 first_hit_point{0.0f};
        glm::vec3 first_hit_normal{0.0f, 1.0f, 0.0f};
        float direct_distance = 0.0f;
        AcousticOcclusionBands direct_transmission = {1.0f, 1.0f, 1.0f};
        AcousticOcclusionBands diffraction_transmission = {0.0f, 0.0f, 0.0f};
        std::uint32_t wall_count = 0;
        std::uint32_t direct_steps = 0;
        std::uint64_t last_surface_id = 0;
        bool has_diffracted_path = false;
        std::array<glm::vec3, kMaxProbeWaypoints> probe_waypoints{};
        std::uint32_t probe_count = 0;
        std::uint32_t probe_index = 0;
        bool probe_awaiting_second_leg = false;
    };

    struct SourceEntry {
        glm::vec3 position{0.0f};
        AcousticOcclusionState state{};
        AcousticOcclusionState target{};
        std::uint32_t pending_state_streak = 0;
        std::uint64_t last_evaluated_epoch = 0;
        TraceProgress trace{};
    };

    void ResetToOpen(SourceEntry& entry) const;
    void PrepareDiffractionProbes(Common::AudioEventHandle handle, TraceProgress& trace) const;
    void CommitTraceSample(SourceEntry& entry,
                           const AcousticOcclusionBands& combined_transmission,
                           std::uint32_t wall_count,
                           bool diffracted);
    void SmoothSource(SourceEntry& entry, float delta_time_seconds) const;
    [[nodiscard]] std::optional<Common::AudioEventHandle>
    SelectNextSource(const glm::vec3& listener_pos) const;
    bool StepDirectMarch(Common::AudioEventHandle handle,
                         SourceEntry& entry,
                         const AcousticRaycastFn& raycast,
                         std::uint32_t& rays_used);
    bool StepDiffractionProbe(SourceEntry& entry,
                              const AcousticRaycastFn& raycast,
                              std::uint32_t& rays_used);

    AcousticOcclusionConfig m_config{};
    std::map<Common::AudioEventHandle, SourceEntry> m_sources;
    std::optional<Common::AudioEventHandle> m_active_trace_handle;
    std::uint64_t m_evaluation_epoch = 0;
    std::uint64_t m_frame_count = 0;
    std::uint32_t m_last_frame_rays = 0;
    std::uint64_t m_total_rays = 0;
};

} // namespace Luminumbra::Client::Audio
