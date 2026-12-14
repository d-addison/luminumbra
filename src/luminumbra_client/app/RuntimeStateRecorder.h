#pragma once

// Runtime scenario state/telemetry recorders for the client app, extracted
// verbatim from main_client.cpp: the last-known-runtime / shutdown / memory
// watermark artifact writer (RuntimeStateRecorder), the readiness evaluation
// the timed scenario gates poll, and the per-frame / boot-window metrics
// recorders that feed the runtime-frames and runtime-boot artifacts.

#include "audio/AudioAcceptance.h"
#include "core/RuntimeScenarioConfig.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h" // nested RuntimeChunkStats / coverage stats
#include "rendering/RenderPipeline.h" // nested MeshUpload/RenderPass/RuntimeRender stats

#include "nlohmann/json.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace Luminumbra::Rendering {
class Camera;
}

namespace Luminumbra::world {
class GameSession;
}

namespace Luminumbra::Client {
class IAudioManager;
class RmlUiManager;
} // namespace Luminumbra::Client

namespace Luminumbra::Client::App {

// The moved code names the scenario-harness vocabulary unqualified, exactly as
// it did inside main_client.cpp (which has a file-level using-directive).
using ScenarioHarness::GLDebugRuntimeStats;
using ScenarioHarness::RuntimeScenarioConfig;

struct ProcessMemoryStats {
    uint64_t working_set_bytes = 0;
    uint64_t peak_working_set_bytes = 0;
    uint64_t private_bytes = 0;
    uint64_t pagefile_bytes = 0;
    uint64_t total_physical_bytes = 0;
    uint64_t available_physical_bytes = 0;
};

ProcessMemoryStats QueryProcessMemoryStats();

struct RuntimeReadinessReport {
    bool ready = false;
    std::vector<std::string> reasons;
};

RuntimeReadinessReport EvaluateReadiness(const RuntimeScenarioConfig& config,
                                         Luminumbra::world::GameSession* game_session);

bool MemoryWatermarkExceeded(const RuntimeScenarioConfig& config,
                             ProcessMemoryStats* out_memory,
                             uint64_t* out_measured_bytes);

class RuntimeStateRecorder {
public:
    RuntimeStateRecorder(RuntimeScenarioConfig config,
                         std::unique_ptr<Luminumbra::Rendering::Camera>& camera_ref);

    // Owners and settings must outlive captures. Observe owners rather than raw
    // pointees so teardown/reset is represented as unavailable, never a stale pointer.
    void bind_audio_acceptance(const std::unique_ptr<IAudioManager>& audio,
                               const luminumbra::core::SystemConfig& settings,
                               const std::unique_ptr<RmlUiManager>& ui,
                               bool enable_audio_requested);

    // O(1) on unchanged frames. Inspect the three controls only after document replacement.
    bool audio_controls_changed();

    const std::filesystem::path& artifact_dir() const;
    const std::filesystem::path& crash_dir() const;

    // The writers below return false when the artifact could not be written completely (they
    // also log the failure), so callers can tell a truncated record from a written one.
    bool capture(const std::string& phase,
                 const Luminumbra::JobSystem* job_system,
                 Luminumbra::world::GameSession* game_session,
                 const Luminumbra::Rendering::RenderPipeline* render_pipeline,
                 uint64_t frame_count,
                 const RuntimeReadinessReport& readiness);

    bool write_memory_watermark(const std::string& phase,
                                const ProcessMemoryStats& memory,
                                uint64_t measured_bytes);

    bool write_shutdown(const std::vector<std::string>& milestones,
                        const Luminumbra::JobSystem::RuntimeStats& job_stats);

    bool mark_unhandled_exception(uint32_t exception_code);

    // Incremental shutdown record: rewrites shutdown.json after every milestone with
    // "complete": false so a hang during teardown localizes to the last stage reached.
    bool write_shutdown_progress(const std::vector<std::string>& milestones);

private:
    static nlohmann::json MemoryToJson(const ProcessMemoryStats& memory);
    static nlohmann::json JobStatsToJson(const Luminumbra::JobSystem::RuntimeStats& stats);
    static nlohmann::json
    ChunkStatsToJson(const Luminumbra::Systems::SHIELD_WorldSystem::RuntimeChunkStats& stats);
    static nlohmann::json
    UploadStatsToJson(const Luminumbra::Rendering::RenderPipeline::MeshUploadFrameStats& stats);
    static nlohmann::json
    RenderPassStatsToJson(const Luminumbra::Rendering::RenderPipeline::RenderPassFrameStats& stats);
    static nlohmann::json RenderRuntimeStatsToJson(
        const Luminumbra::Rendering::RenderPipeline::RuntimeRenderStats& stats);
    static nlohmann::json CoverageStatsToJson(
        const Luminumbra::Systems::SHIELD_WorldSystem::CameraLocalCoverageStats& stats);
    static nlohmann::json GLDebugStatsToJson(const GLDebugRuntimeStats& stats);

    nlohmann::json build_state_json(const std::string& phase,
                                    const Luminumbra::JobSystem* job_system,
                                    Luminumbra::world::GameSession* game_session,
                                    const Luminumbra::Rendering::RenderPipeline* render_pipeline,
                                    uint64_t frame_count,
                                    const RuntimeReadinessReport& readiness) const;

    nlohmann::json audio_acceptance_json() const;
    bool write_last_known() const;

    const std::unique_ptr<IAudioManager>* m_audio = nullptr;
    const luminumbra::core::SystemConfig* m_audio_settings = nullptr;
    const std::unique_ptr<RmlUiManager>* m_audio_ui = nullptr;
    std::optional<AudioVolumes> m_loaded_audio_volumes;
    bool m_enable_audio_requested = false;
    std::uint64_t m_audio_document_generation = 0;

    // True once an incremental shutdown record has been written (watchdog armed), so
    // the final record adds "complete" only in that mode and is otherwise unchanged.
    bool m_wrote_shutdown_progress = false;

    RuntimeScenarioConfig m_config;
    std::unique_ptr<Luminumbra::Rendering::Camera>& g_camera;
    std::chrono::steady_clock::time_point m_started_at{};
    nlohmann::json m_last_known = {{"schema", "luminumbra.runtime_state.v1"},
                                   {"phase", "not_started"},
                                   {"timestamp_utc", ScenarioHarness::TimestampUtc()}};
};

struct RuntimeScenarioFrameSample {
    uint64_t frame = 0;
    double elapsed_seconds = 0.0;
    double delta_ms = 0.0;
    Luminumbra::Vec3 camera_position{0.0f};
    float terrain_height = 0.0f;
    float height_above_terrain = 0.0f;
    std::size_t expected_surface_chunks = 0;
    std::size_t missing_surface_chunks = 0;
    std::size_t renderable_surface_chunks = 0;
    std::size_t pending_lod_chunks = 0;
    bool near_field_renderable = false;
    std::size_t terrain_visible_chunks = 0;
    std::size_t terrain_upload_candidates = 0;
    std::size_t terrain_uploads = 0;
    std::size_t terrain_uploads_deferred = 0;
    std::size_t terrain_stale_upload_candidates = 0;
    std::size_t terrain_stale_uploads_deferred = 0;
    std::size_t terrain_deferred_nearer_than_selected = 0;
    std::size_t water_upload_candidates = 0;
    std::size_t water_uploads = 0;
    std::size_t water_uploads_deferred = 0;
    std::size_t water_stale_upload_candidates = 0;
    std::size_t water_stale_uploads_deferred = 0;
    std::size_t water_deferred_nearer_than_selected = 0;
    uint64_t far_tiles_saved_async = 0;
    std::size_t far_pending_saves = 0;
    std::size_t far_snapshot_bytes_copied = 0;
    std::size_t far_integration_uploads_deferred = 0;
    uint64_t gl_debug_errors = 0;
};

class RuntimeScenarioFrameRecorder {
public:
    RuntimeScenarioFrameRecorder(bool enabled,
                                 int coverage_radius,
                                 std::filesystem::path output_dir,
                                 std::unique_ptr<Luminumbra::Rendering::Camera>& camera_ref);

    bool enabled() const;

    void record_frame(float delta_time,
                      Luminumbra::world::GameSession* game_session,
                      const Luminumbra::Rendering::RenderPipeline& render_pipeline,
                      uint64_t frame_count);

    bool write_artifacts() const;

private:
    bool write_json(const std::filesystem::path& path) const;
    bool write_csv(const std::filesystem::path& path) const;

    bool m_enabled = false;
    int m_coverage_radius = 0;
    std::filesystem::path m_output_dir;
    std::unique_ptr<Luminumbra::Rendering::Camera>& g_camera;
    std::chrono::steady_clock::time_point m_started_at{};
    std::vector<RuntimeScenarioFrameSample> m_samples;
};

struct RuntimeBootFrameMetrics {
    int frame = 0;
    double delta_ms = 0.0;
    size_t snapshots = 0;
    size_t terrain_visible_chunks = 0;
    size_t terrain_draws = 0;
    size_t terrain_indices_drawn = 0;
    size_t shadow_draws = 0;
    size_t shadow_indices_drawn = 0;
    size_t culling_hierarchy_rebuilds = 0;
    size_t terrain_upload_candidates = 0;
    size_t terrain_uploads = 0;
    size_t terrain_uploads_deferred = 0;
    size_t terrain_payload_bytes = 0;
    size_t terrain_slots_created = 0;
    size_t terrain_slots_reused = 0;
    size_t terrain_slots_grown = 0;
    size_t terrain_upload_failures = 0;
    size_t water_upload_candidates = 0;
    size_t water_uploads = 0;
    size_t water_uploads_deferred = 0;
    size_t water_payload_bytes = 0;
    size_t water_slots_created = 0;
    size_t water_slots_reused = 0;
    size_t water_slots_grown = 0;
    size_t water_upload_failures = 0;
};

class RuntimeBootMetricsRecorder {
public:
    RuntimeBootMetricsRecorder(bool enabled, int target_frames, std::filesystem::path output_dir);

    bool enabled() const;
    bool complete() const;
    void set_gl_renderer(const nlohmann::json& renderer) {
        m_gl_renderer = renderer;
    }

    void record_frame(float delta_time,
                      const Luminumbra::Rendering::RenderPipeline& render_pipeline);

    bool write_artifacts() const;

private:
    static double percentile_sorted(const std::vector<double>& sorted_values, double pct);

    std::vector<double> frame_times_ms() const;

    bool write_json(const std::filesystem::path& path) const;
    bool write_csv(const std::filesystem::path& path) const;

    bool m_enabled = false;
    int m_target_frames = 300;
    nlohmann::json m_gl_renderer;
    std::filesystem::path m_output_dir;
    std::chrono::steady_clock::time_point m_started_at{};
    std::vector<RuntimeBootFrameMetrics> m_frames;
};

} // namespace Luminumbra::Client::App
