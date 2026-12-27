#pragma once

#include "../AsyncReadbackRing.h"
#include "../BenchmarkGpuQueries.h"
#include "../FoliageCountObservation.h"
#include "../FoliageEvidence.h"
#include "../FoliageGroundWork.h"
#include "../FoliageSurfaceSlots.h"
#include "../RenderContext.h"
#include "../rhi/Compute.h"
#include "../rhi/DecalDraw.h"
#include "../rhi/FoliageDraw.h"
#include "../rhi/Program.h"
#include "app/FrameAttribution.h"
#include "app/RenderMeasurement.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <glm/glm.hpp>

namespace Luminumbra {
class JobSystem;
}

namespace Luminumbra::Rendering {

// Borrowed query ids and issued flag belong to the pipeline's current ring slot.
// The benchmark ring retains its own originating-frame bookkeeping.
struct GpuPassTimer {
    Rhi::TimestampHandle begin_query;
    Rhi::TimestampHandle end_query;
    bool* issued = nullptr;
    BenchmarkGpuQueries* benchmark = nullptr;
    std::size_t pass = 0;

    void begin() const;
    void end() const;
};

namespace detail {

inline constexpr std::uint64_t pack_foliage_chunk_key(std::int32_t chunk_x, std::int32_t chunk_z) {
    return static_cast<std::uint64_t>(static_cast<std::uint32_t>(chunk_x)) |
           (static_cast<std::uint64_t>(static_cast<std::uint32_t>(chunk_z)) << 32);
}

template<typename Cache, typename Chunks, typename KeyFn>
void prune_foliage_cache(Cache& cache, const Chunks& chunks, KeyFn key_fn) {
    std::unordered_set<std::uint64_t> live_keys;
    live_keys.reserve(chunks.size());
    for (const auto& chunk : chunks) {
        live_keys.insert(key_fn(chunk));
    }

    for (auto it = cache.begin(); it != cache.end();) {
        if (live_keys.find(it->first) == live_keys.end()) {
            it = cache.erase(it);
        } else {
            ++it;
        }
    }
}

} // namespace detail

class Camera;
class Shader;

// ===========================================================================
// instanced foliage scatter + wind response..
//
// One instanced scatter system covering grass/tufts, pebbles/gravel, clutter
// (twigs/shells) and canopy, drawn per visible chunk from a fixed-capacity,
// persistent-mapped instance pool (the SAME glBufferStorage +
// GL_MAP_PERSISTENT|COHERENT pattern as the  ParticlePass /  chunk
// pool). GPU scatter uses stable bounded compaction; CPU scatter is the fallback.
// Transform feedback is enabled only for the opt-in qualification draws.
//
// PLACEMENT: each candidate uses the local climate blend, ordered kit keys
// and signed, seeded coordinates to choose a palette index at the terrain hit.
// The CPU fallback and compute compaction consume the same candidate format.
//
// WIND (documented design): each instance carries a per-instance wind
// displacement sampled CPU-side from the  WindFieldSystem (the one-way
// replicated render bridge — same pattern  clouds used). The vertex shader
// bends the card tip by that displacement scaled by a per-ARCHETYPE sway flag
// (grass/canopy wave; pebbles/clutter do not). Distance-faded against the
// far-LOD horizon (no foliage in far tiles).
//
// ONE-WAY RULE (regression review): this subsystem READS sim/world state (biome,
// height, wind) but NEVER writes back into any sim/world_hash input. The
// scatter is regenerated per frame from the deterministic hash; nothing here is
// snapshotted into world_hash. The placement hash IS the determinism surface
// the FoliageInstancing gate asserts.
// ===========================================================================
class FoliagePass {
public:
    struct CallerState {
        // GLboolean storage; this header stays GL-free for non-GL test hosts.
        unsigned char cull_enabled = 0;
        static CallerState QueryExternal();
    };

    // Render-thread diagnostics; handles are refreshed before their ring slot is reused.
    void set_scatter_gpu_timers(const std::array<GpuPassTimer, 3>& timers) {
        m_scatter_gpu_timers = timers;
    }

    // --- Pinned capacities. ---
    static constexpr std::size_t kMaxInstances =
        Rhi::FoliageBuffers::capacity; // global scatter pool
    // Instance stride: pos(12) + size(8) + color(4) + sway(8) + phase(2) + facing(2) + ramp(4).
    static constexpr std::size_t kInstanceStride = 40;
    // Double-buffer the persistent mapping (CPU writes frame N+1 while the GPU
    // may still read frame N).
    static constexpr std::size_t kRingFrames = Rhi::FoliageBuffers::rings;
    // Each immutable surface slot holds one column of candidate roots.
    // Biome density and terrain choose viable roots before radial thinning.
    static constexpr std::size_t kMaxCandidatesPerChunk = 8192;
    static_assert(kMaxCandidatesPerChunk == FoliageGroundBuild::kCandidates);

    using InstanceRecord = Rhi::FoliageInstance;
    static_assert(sizeof(InstanceRecord) == kInstanceStride, "foliage instance must be 40 bytes");

    using ArchetypeData = CoverCard;

    FoliagePass();
    ~FoliagePass();

    void init_shader(const std::filesystem::path& root_path);
    void init_buffers();
    void destroy_buffers();
    void use_rendered_ground() {
        if (!m_use_rendered_ground) {
            m_use_rendered_ground = true;
            invalidate_placement();
        }
    }
    void update_ground_mesh(ChunkID id,
                            const glm::ivec3& coords,
                            const std::vector<VoxelVertex>& vertices,
                            const std::vector<u32>& indices);
    void remove_ground_mesh(ChunkID id);
    void clear_ground_meshes();
    // Optional existing executor; nullptr retains synchronous preparation.
    // The executor outlives submissions. Detaching never waits for worker work.
    void attach_job_system(JobSystem* jobs) {
        m_ground_jobs = jobs;
        m_scatter_built = false;
    }
    // Pipeline construction opens the first admission interval; render_frame
    // opens the next after drawing. All rebuilds before a draw share one budget,
    // including nested capture loops. Standalone callers may drive this explicitly;
    // otherwise each rebuild is treated as a frame.
    void begin_ground_frame() {
        m_ground_frame_driven = true;
        m_ground_queue.begin_frame();
    }
    void reset_shader();

    //  #4: GPU grass scatter (compute). Compiles res/shaders/grass_scatter.comp
    // and allocates the SSBOs. On any failure m_gpu_scatter stays false and the
    // pass transparently uses the CPU rebuild loop (graceful degradation -- the
    // working path is never lost)..
    void init_compute(const std::filesystem::path& root_path);
    void destroy_compute();
    bool gpu_scatter_active() const {
        return m_gpu_scatter;
    }

    // --- GPU scatter tuning (mirrors the CPU placement constants). ---
    static constexpr std::size_t kWordsPerBlade = kInstanceStride / sizeof(u32);
    // m_count_ssbo stores one append counter followed by a DrawArraysIndirectCommand.
    static constexpr std::size_t kGrassDrawCommandOffsetBytes = sizeof(u32);

    const std::unique_ptr<Shader>& shader() const {
        return m_shader;
    }
    u32 vao() const {
        return m_draw.vao();
    }
    u32 instance_buffer(std::size_t ring) const {
        return m_draw.instance_buffer(ring);
    }
    // Borrowed until the next palette load. Audio owns the playing voice.
    struct RustleSource {
        const Client::App::PartSound* sound = nullptr;
        std::uint64_t site = 0;
        glm::vec3 position{0};
    };
    RustleSource rustle_source() const {
        return m_enabled ? m_rustle : RustleSource{};
    }
    bool enabled() const {
        return m_enabled;
    }
    void set_enabled(bool on) {
        m_enabled = on;
    }
    // A GPU indirect draw has no CPU-known count until readback completes.
    bool frame_instance_count_known() const {
        return Client::Attribution::generated_instance_count(
                   m_gpu_active,
                   m_readback_enabled,
                   m_gpu_generated_count.has_value(),
                   m_gpu_active ? m_gpu_generated_count.value_or(0) : m_draw_instance_limit)
            .has_value();
    }
    std::size_t frame_instance_count() const {
        return Client::Attribution::generated_instance_count(
                   m_gpu_active,
                   m_readback_enabled,
                   m_gpu_generated_count.has_value(),
                   m_gpu_active ? m_gpu_generated_count.value_or(0) : m_draw_instance_limit)
            .value_or(0);
    }
    std::uint64_t frame_instance_count_generation() const {
        return m_gpu_active ? m_gpu_count_generation : m_instance_generation;
    }
    std::size_t instance_capacity() const {
        return kMaxInstances;
    }
    // Last collected invocation; timings measure CPU submission, not GPU completion.
    const Client::Attribution::FoliageRebuild& rebuild_attribution() const {
        return m_rebuild_attribution;
    }
    // Cumulative growth of synchronous surface-build scratch, independent of
    // attribution collection. Worker results own their separate snapshot storage.
    std::uint64_t surface_scratch_allocations() const {
        return m_surface_scratch_allocations;
    }
    using CountObservation = FoliageCountObservation;
    // One snapshot per benchmark window. Capture the command before the
    // next rebuild can replace it. Only publish a completed snapshot.
    class CountReadback {
    public:
        std::optional<CountObservation> consume();

    private:
        friend class FoliagePass;
        CountObservation m_counts{};
        AsyncReadbackRing m_ring;
        bool m_pending = false;
    };
    void observe_counts(CountReadback& snapshot) const;
    bool build_pending() const {
        return m_foliage_build_backlog;
    }

    // For grass only: trees, rocks and bushes follow the landmarks of the world system. An empty
    // snapshot restores ordinary scatter on the next rebuild, including previously resident slots.
    void set_landmark_volumes(LandmarkVolumes volumes);
    std::shared_ptr<const LandmarkVolumes> landmark_volumes() const {
        return m_landmarks;
    }

    // Compile once per world. Only callers without a biome table use the standalone palette.
    // On failure the pass stays empty (no foliage). Returns true on success.
    bool load_scatter_set(const std::filesystem::path& json_path,
                          const World::BiomeTable* biomes = nullptr,
                          int seed = 0,
                          std::optional<glm::vec2> spawn = std::nullopt,
                          const Client::App::WorldContentKit* kit = nullptr,
                          const World::EcotopeResult* ecotopes = nullptr,
                          const std::filesystem::path& bindings_path = {});
    const GroundCover* cover() const {
        return m_cover.get();
    }
    // The kit's cover surface: three layered images and the page vectors of u_coverPage. Left
    // empty, every cover card is drawn as the plain blade.
    void set_cover_surface(const std::array<Rhi::TextureHandle, 3>& maps, std::vector<Vec4> pages) {
        m_cover_maps = maps;
        m_cover_pages = std::move(pages);
    }
    // True when this column already has a finished ground grid matching current terrain support.
    bool has_finished_ground_samples(const FoliageScatterInput& chunk) const;
    // Published worker or GPU samples, refreshed against the caller's current water mask.
    // A positive fourth word identifies a visible root. Null without a finished grid.
    const std::vector<glm::vec4>* finished_ground_samples(const FoliageScatterInput& chunk,
                                                          FoliageGroundVersion& version);
    bool contributes_to_scatter(const FoliageScatterInput& chunk,
                                const glm::vec3& camera_pos) const;
    std::size_t archetype_count() const {
        return m_cover ? m_cover->cards.size() : 0;
    }
    const ArchetypeData& archetype(std::size_t i) const {
        return m_cover->cards[i];
    }

    // --- Distance fade (gate: no foliage beyond the live ring). ---
    // Store the configured range for settings round trips. Precompute the
    // biased range once for CPU culling, GPU compaction and the draw shader.
    void set_fade_distances(float start_m, float end_m, LodPolicy policy = {}) {
        m_configured_start_m = start_m;
        m_configured_end_m = end_m;
        const float start = policy.distance(start_m);
        const float end = policy.distance(end_m);
        if (m_fade_start_m == start && m_fade_end_m == end)
            return;
        m_fade_start_m = start;
        m_fade_end_m = end;
        m_scatter_built = false;
    }
    float effective_fade_start_m() const {
        return m_fade_start_m;
    }
    float effective_fade_end_m() const {
        return m_fade_end_m;
    }
    float fade_start_m() const {
        return m_configured_start_m;
    }
    float fade_end_m() const {
        return m_configured_end_m;
    }

    //  #1b-lush: render-only density multiplier for SHOWCASE/photo scenes (owner:
    // lush-per-preset, default untouched). Scales both the candidate count and the
    // accept fraction, so a scene can reach near-continuous turf WITHOUT raising the
    // biome's vegetation density (which folds into the biome content-hash / params
    // marker — determinism-adjacent). Default 1.0 == byte-identical to the biome-tracked
    // density; the FoliageInstancing gate (which runs the default) is unaffected.
    void set_density_scale(float scale) {
        const float effective = scale > 0.0f ? scale : 1.0f;
        if (m_density_scale != effective) {
            m_density_scale = effective;
            invalidate_placement();
        }
    }
    float density_scale() const {
        return m_density_scale;
    }

    // Traces invalidate compaction only. Surface slots and placement stay cached.
    void set_traces(Rhi::TraceView traces);

    // --- Per-frame wind bridge (one-way). The caller pushes the camera-region
    // wind vector sampled from the  wind field; per-instance sway is the wind
    // projected at the instance (cheap distance-attenuated copy).. ---
    void set_wind(const glm::vec2& wind_xz) {
        m_wind_xz = wind_xz;
    }
    glm::vec2 wind() const {
        return m_wind_xz;
    }
    // the GPU scatter path reads the generated blades back to the CPU
    // (m_instances) ONLY so the FoliageInstancing gate's instance_hash works.
    // Async copies carry their originating build generation. execute draws
    // straight from the SSBO via glDrawArraysIndirect,
    // so normal play / the budget benchmark disable the readback (default ON keeps
    // the gate exact)..
    void set_readback_enabled(bool e) {
        m_readback_enabled = e;
        if (!e) {
            m_gpu_generated_count.reset();
            // Re-enabling must request a fresh snapshot even when the build
            // and its previously consumed readback had the same generation.
            m_readback_submitted_generation = 0;
        }
    }
    // Gate readback provides generated counts; normal indirect draws expose capacity
    // separately and leave the generated count unknown.
    bool readback_enabled() const {
        return m_readback_enabled;
    }
    // Explicitly opt in before building qualification/benchmark evidence. This
    // does not change placement, readback, wind, or rebuild admission policy.
    void set_evidence_enabled(bool enabled) {
        m_evidence_enabled = enabled;
        if (!enabled)
            m_uploaded_input_hash.reset();
    }
    // Identity of the current uploaded inputs, absent when not collected.
    // A const diagnostic for evidence consumers; it never triggers hashing.
    std::optional<std::uint64_t> uploaded_input_hash() const {
        return m_uploaded_input_hash;
    }
    void set_sway_strength(float amplitude, float speed) {
        m_sway_amplitude = amplitude;
        m_sway_speed = speed;
    }
    void set_sway_motion_enabled(bool enabled) {
        m_sway_motion_enabled = enabled;
    }
    bool sway_motion_enabled() const {
        return m_sway_motion_enabled;
    }

    // One visible chunk's placement input, including an immutable climate
    // grid when the biome table enables border blending.
    using ChunkScatter = FoliageScatterInput;

    // Surface query callback: returns the terrain surface world Y + a slope
    // estimate [0,1] (0 flat.. 1 steep) + moisture [0,1] at a world (x,z).
    // Supplied by the caller so the pass never depends on the world system.
    using SurfaceSample = FoliageGroundSample;
    using SurfaceQuery = SurfaceSample (*)(void* ctx, float world_x, float world_z);

    enum class Preparation {
        Deferred,
        Complete
    };
    // Rebuilds the instance set deterministically from chunk inputs and ground.
    // Complete prepares all contributing columns synchronously for one-shot
    // preview/capture callers, without joining or dispatching worker jobs.
    void rebuild_instances(const std::vector<ChunkScatter>& chunks,
                           SurfaceQuery query,
                           void* query_ctx,
                           const glm::vec3& camera_pos,
                           Preparation preparation = Preparation::Deferred);

    // Draws the live foliage instances into the lit HDR target (ctx.fullscreen.scene.target).
    // Reads scene depth for occlusion. No-op (returns 0) when no instances or
    // disabled. -T17: reads frame state from the RenderContext seam
    // (sun/ambient/moon/cloud/time/lit_scene) instead of RenderPipeline; RETURNS
    // the known instance count drawn (0 if unknown); last_draw_calls reports submission.
    // Shipping dispatch supplies known enable state; direct hosts preserve arbitrary state.
    std::size_t execute(const RenderContext& ctx, const Camera& camera, const CallerState& caller);
    std::size_t execute_external(const RenderContext& ctx, const Camera& camera);
    // Preserve the existing direct-call boundary for previews and pass consumers.
    std::size_t execute(const RenderContext& ctx, const Camera& camera) {
        return execute_external(ctx, camera);
    }

    // Opt-in, same-device qualification. Freezes uploaded public scatter/surface
    // inputs; the output is cleared and independently dispatched before capture.
    bool begin_qualification();
    // Nonblocking diagnostic of the same admission gates; nullptr means ready
    // or already started. Does not turn CPU fallback into GPU evidence.
    const char* qualification_blocker() const;
    bool qualification_started() const {
        return m_qualification.frozen_inputs;
    }
    bool qualification_rebuild_complete() const {
        return m_qualification.rebuild.completed;
    }
    std::uint64_t vertex_submission_frame(std::uint32_t phase) const {
        return phase >= 1 && phase <= 2 ? m_qualification.vertices[phase - 1].source_frame : 0;
    }
    bool vertex_evidence_ready() const {
        return m_qualification.vertices[0].available_frame != 0 &&
               m_qualification.vertices[1].available_frame != 0;
    }
    FoliageQualificationEvidence qualification_evidence();
    std::size_t last_draw_calls() const {
        return m_last_draw_calls;
    }

    // --- Gate hooks (FoliageInstancing). ---
    // The deterministic placement hash, exposed so the gate can assert the
    // scatter is reproducible (same inputs -> same hash) independently.
    static uint64_t placement_hash(int chunk_x, int chunk_z, u8 biome_id, uint32_t instance_index);
    // FNV-1a over the live instance record bytes (stable, order-preserving):
    // the determinism surface for the gate.
    uint64_t instance_hash() const;
    // Count of instances whose anchor lies within `radius_m` of `center` — the
    // gate's coverage-density probe (instances within the live ring).
    std::size_t instances_within(const glm::vec3& center, float radius_m) const;
    // Raw wind magnitude baked in the completed instance snapshot. This is NOT
    // geometric displacement; the shader applies bend, oscillation and a height cap.
    float max_instance_wind_magnitude() const;
    void set_evidence_frame(std::uint64_t frame, std::uint32_t phase) {
        m_evidence_frame = frame;
        m_evidence_phase = phase;
    }
    std::uint64_t build_generation() const {
        return m_build_generation;
    }
    std::uint64_t instance_generation() const {
        return m_instance_generation;
    }
    std::uint64_t build_frame() const {
        return m_build_frame;
    }
    std::uint64_t instance_available_frame() const {
        return m_instance_available_frame;
    }
    bool instances_from_gpu_readback() const {
        return m_instances_from_gpu_readback;
    }
    std::uint32_t build_phase() const {
        return m_build_phase;
    }
    const glm::vec2& wind_input() const {
        return m_wind_xz;
    }
    float last_draw_shader_time() const {
        return m_last_draw_shader_time;
    }
    // Count of live instances beyond `radius_m` (the gate asserts this is 0 once
    // the fade end is inside the live ring).
    std::size_t instances_beyond(const glm::vec3& center, float radius_m) const;
    // Read-back of the CPU-side instance set (for the gate density/fade probes).
    const std::vector<InstanceRecord>& instances() const {
        return m_instances;
    }

private:
    Client::Attribution::FoliageRebuild m_rebuild_attribution{};
    Client::Attribution::ScatterSignature m_attributed_signature{};
    // Cache invalidation by live settings must retain diagnostic build history.
    bool m_attributed_signature_valid = false;
    Client::Attribution::FallbackReason m_last_fallback =
        Client::Attribution::FallbackReason::GpuDisabled;
    //  #4: GPU scatter rebuild (dispatch compute -> SSBO, read back into
    // m_instances for the gate/cache surface). Returns false if it could not run
    // (caller then falls back to the CPU loop).
    bool rebuild_instances_gpu(const std::vector<ChunkScatter>& chunks,
                               SurfaceQuery query,
                               void* query_ctx,
                               const glm::vec3& camera_pos,
                               Preparation preparation);
    // drain the most-recent COMPLETED async blade readback
    // into m_instances (stale-safe). Called every frame from rebuild_instances so
    // the gate's instance_hash/coverage probes stay populated independent of the
    // scatter-cache elision..
    void poll_foliage_readback();
    void submit_foliage_readback();
    SurfaceSample
    sample_ground(const ChunkScatter& chunk, SurfaceQuery query, void* query_ctx, float x, float z);
    void poll_ground_builds(const std::vector<ChunkScatter>& chunks, const glm::vec3& camera_pos);
    const std::vector<glm::vec4>* prepare_ground_samples(const ChunkScatter& chunk);
    FoliageGroundVersion ground_version(const ChunkScatter& chunk) const;
    // Foliage never joins a shared executor with 64 or more queued jobs.
    static constexpr std::size_t kGroundJobQueueLimit = 64;
    JobSystem* m_ground_jobs = nullptr;
    FoliageGroundQueue m_ground_queue;
    bool m_worker_ground_active = false;
    bool m_ground_queue_available = false;
    bool m_ground_frame_driven = false;
    bool m_use_rendered_ground = false;
    // Render-only revision allocator. Only a contributing column's stored token
    // enters the scatter signature; absent columns have revision zero. Storage
    // follows resident columns, with no history retained for unloaded terrain.
    std::uint64_t m_next_ground_revision = 0;
    std::uint64_t m_ground_epoch = 0;
    struct GroundMesh {
        // Retained only until query publication; in-flight requests own snapshots.
        std::shared_ptr<const FoliageMeshPayload> payload;
        std::shared_ptr<const FoliageGroundMesh> query;
    };
    struct GroundColumn {
        std::uint64_t revision = 0;
        std::unordered_map<ChunkID, GroundMesh> meshes;
    };
    std::unordered_map<ChunkID, std::uint64_t> m_ground_columns;
    std::unordered_map<std::uint64_t, GroundColumn> m_ground_meshes;

    std::unique_ptr<Shader> m_shader;
    Rhi::FoliageBuffers m_draw;
    RenderResourceRegistry m_external;

    // GPU scatter resources ( #4). m_gpu_scatter gates the whole path; when
    // false the CPU loop runs. m_gpu_active is true once a GPU build populated
    // m_blade_ssbo this session (execute then draws from it directly through
    // the command stored in m_count_ssbo).
    std::array<GpuPassTimer, 3> m_scatter_gpu_timers{};
    [[nodiscard]] bool dispatch_scatter();
    void collect_input_hash();
    void poll_vertex_evidence();
    void destroy_qualification();
    bool select_feedback_range(const glm::mat4& view_projection);
    void record_feedback(const glm::mat4& view_projection);
    void rebuild_frozen_inputs();
    FoliageQualificationEvidence m_qualification;
    std::vector<InstanceRecord> m_rebuild_reference;
    bool m_evidence_enabled = false;
    std::optional<std::uint64_t> m_uploaded_input_hash;
    glm::vec2 m_uploaded_wind{0.0f};
    glm::vec3 m_uploaded_camera{0.0f};
    std::array<float, 5> m_uploaded_hash_settings{};
    AsyncReadbackRing m_vertex_readback;
    std::uint32_t m_vertex_first_instance = 0;
    bool m_vertex_selection_ready = false;
    struct EvidenceQueries;
    std::unique_ptr<EvidenceQueries> m_evidence_queries;
    std::array<std::size_t, 2> m_phase_query_counts{};
    std::size_t m_last_draw_calls = 0;
    Rhi::Program m_compute_prog{};
    Rhi::Program m_prefix_prog{};
    Rhi::StorageBuffer m_group_counts_ssbo;
    Rhi::StorageBuffer m_group_offsets_ssbo;
    Rhi::StorageBuffer m_block_scan_ssbo;
    int m_uploaded_chunk_count = 0;
    static constexpr std::size_t kMaxGpuChunks = FoliageSurfaceSlots::kCapacity;
    // Rebuild scratch retains its high-water capacity. GPU input scratch is
    // bounded by 512 columns, each with 8192 vec4 samples (64 MiB total).
    struct GpuChunk {
        std::uint32_t hash_low, hash_high;
        // Low/high 16-bit pairs. Keep the column coordinates in their original
        // words for slot ownership readback without widening each upload.
        std::uint32_t count_step, quota_middle;
        float column_x, column_z;
        std::uint32_t biome_last;
        float density;
    };
    static_assert(kMaxCandidatesPerChunk <= 0xffffu);
    static_assert(sizeof(GpuChunk) == 8 * sizeof(float));
    std::vector<ChunkScatter> m_ordered_chunks;
    struct ContributingWater {
        std::uint64_t key = 0;
        std::uint64_t placement = 0;
        const ChunkScatter* chunk = nullptr;
    };
    std::vector<ContributingWater> m_contributing_water;
    std::vector<const ChunkScatter*> m_admitted_chunks;
    std::vector<GpuChunk> m_chunk_params;
    FoliageSurfaceSlots m_surface_slots;
    std::size_t m_surface_storage_slots = 0;
    std::array<std::uint64_t, kMaxGpuChunks> m_slot_revisions{};
    std::vector<std::uint32_t> m_slot_order;
    std::vector<FoliageSurfaceSlots::Key> m_surface_keys;
    struct DirtySurface {
        std::size_t slot;
        const std::vector<glm::vec4>* samples;
        std::uint64_t revision;
    };
    std::vector<DirtySurface> m_dirty_surfaces;
    // One bounded 18 KiB transfer holds both metadata streams.
    struct GpuMetadata {
        std::array<GpuChunk, kMaxGpuChunks> params{};
        std::array<std::uint32_t, kMaxGpuChunks> slots{};
    };
    GpuMetadata m_uploaded_metadata{};
    // Only adjacent dirty runs are concatenated; at most 512 * 8192 vec4s.
    std::vector<glm::vec4> m_dirty_surface_scratch;
    // One additional 8192-vec4 (128 KiB) buffer is swapped with cache entries
    // only after sampling completes, retaining storage across terrain rebuilds.
    std::vector<glm::vec4> m_surface_build_scratch;
    std::uint64_t m_surface_scratch_allocations = 0;
    std::size_t m_metadata_count = 0;
    bool m_metadata_valid = false;
    // Palette storage is checked against element, GL byte, and uniform limits.
    std::vector<float> m_palette;
    float m_palette_total_weight = 1.0f;
    bool m_palette_dirty = true;
    bool m_palette_uploaded = false;
    std::size_t m_group_storage_bytes = 0;
    Rhi::StorageBuffer m_chunk_ssbo;
    Rhi::StorageBuffer m_surf_ssbo;
    Rhi::StorageBuffer m_blade_ssbo;
    Rhi::StorageBuffer m_count_ssbo;
    Rhi::StorageBuffer m_arch_ssbo;
    bool m_gpu_scatter = false;
    bool m_gpu_active = false;
    bool m_readback_enabled = true; // gate needs CPU readback; play/benchmark disable it
    // the gate-only blade readback routes through this async
    // ring instead of a synchronous glGetBufferSubData, so it never blocks the
    // frame. m_instances holds the LAST-COMPLETED result (replaced only when the
    // ring delivers a newer one) -> it is never re-emptied, keeping instance_hash
    // stable + non-empty once primed (an empty hash would break the gate). Lazily
    // allocated on first readback use, so the play path (readback disabled) pays
    // nothing..
    AsyncReadbackRing m_readback_ring;
    std::uint64_t m_evidence_frame = 0;
    std::uint32_t m_evidence_phase = 0;
    std::uint64_t m_build_generation = 0;
    std::uint64_t m_instance_generation = 0;
    std::uint64_t m_readback_submitted_generation = 0;
    std::uint64_t m_build_frame = 0;
    std::uint64_t m_instance_available_frame = 0;
    std::uint32_t m_build_phase = 0;
    float m_last_draw_shader_time = 0.0f;
    bool m_instances_from_gpu_readback = false;

    std::shared_ptr<const GroundCover> m_cover;
    std::array<Rhi::TextureHandle, 3> m_cover_maps{};
    std::vector<Vec4> m_cover_pages;
    std::shared_ptr<const LandmarkVolumes> m_landmarks;
    RustleSource m_rustle;
    std::uint64_t m_rustle_column = 0;
    void consider_rustle(std::uint64_t column, const glm::vec4& sample, const glm::vec3& camera);
    void invalidate_placement() {
        m_rustle = {};
        m_ground_queue.invalidate();
        m_surf_grid_cache.clear();
        m_chunk_cache.clear();
        m_scatter_built = false;
    }
    // CPU-side mirror of the instances built this frame (gate read-back source).
    std::vector<InstanceRecord> m_instances;
    // Private indirect draw guard may hold capacity; diagnostics use the separate
    // completed readback snapshot so toggling readback cannot publish the marker.
    std::size_t m_draw_instance_limit = 0;
    std::optional<std::size_t> m_gpu_generated_count;
    std::uint64_t m_gpu_count_generation = 0;
    std::uint64_t m_candidate_slots = 0;
    std::uint64_t m_candidate_count = 0;

    bool m_enabled = false;
    glm::vec2 m_wind_xz{0.0f, 0.0f};
    float m_sway_amplitude = 0.25f;
    float m_sway_speed = 1.6f;
    bool m_sway_motion_enabled = true;
    float m_configured_start_m = 96.0f;
    float m_configured_end_m = 160.0f;
    float m_fade_start_m = m_configured_start_m;
    float m_fade_end_m = m_configured_end_m;

    //  scatter cache: rebuild_instances is called EVERY frame, but the instance set
    // only changes when the visible chunk-set, the camera chunk (the coarse per-chunk
    // fade cull), or the wind changes. Skip the per-frame CPU rebuild + GPU upload when
    // the signature is unchanged — the ring buffer + frame_instance_count from the last
    // build are reused (execute redraws the same VBO). This removes the per-frame CPU
    // cost that capped scatter density. Determinism-neutral (render-only).
    std::uint64_t m_last_scatter_sig = 0;
    Rhi::TraceView m_traces;
    bool m_scatter_built = false;
    // denser default foliage (owner: fuller ground cover). GPU-scattered
    // blades are cheap, so a modest lift fills the dusk/low-sun fields without a
    // meaningful perf cost. Deeper grass work (moonlit grass, dusk brightness,
    // -grove shading) is the  foliage substrate.
    float m_density_scale = 1.35f; // #1b-lush: showcase density multiplier (1.0 = baseline)

    // Cleared on palette/scale changes. Remeshing drops only the affected column.
    struct CachedRoot {
        InstanceRecord blade;
        float choice; // Same signed word as the surface slot.
    };
    struct CachedChunkRecords {
        glm::vec4 first_sample{0};
        std::uint64_t placement = 0;
        std::uint64_t surface_revision = 0; // Zero for records built without a grid.
        std::vector<CachedRoot> records;
        std::shared_ptr<const FoliageWaterGrid> water;
    };
    const CachedChunkRecords& build_chunk_records(std::uint64_t key,
                                                  const ChunkScatter& chunk,
                                                  SurfaceQuery query,
                                                  void* query_ctx);
    std::unordered_map<std::uint64_t, CachedChunkRecords> m_chunk_cache;
    // Exact mesh hits keyed by column and candidate footprint. Support revisions
    // invalidate every footprint of an edited column without walking the cache.
    struct CachedSurfaceSamples {
        std::uint64_t support_revision = 0;
        std::uint64_t revision = 0;
        std::vector<glm::vec4> samples;
        glm::vec4 first_sample{0};
        std::shared_ptr<const FoliageWaterGrid> water{};
        bool visibility_dirty = false;
    };
    bool refresh_water_mask(const ChunkScatter& chunk, FoliageSurfaceSlots::Key key);
    std::unordered_map<FoliageSurfaceSlots::Key, CachedSurfaceSamples, FoliageSurfaceSlots::KeyHash>
        m_surf_grid_cache;
    std::uint64_t m_next_surface_revision = 0;
    //  implementation note: when MOVING fast, many chunks stream into the renderable set in one
    //  frame,
    // and building their (uncached) records all at once re-ran hundreds of SurfaceQuery calls -> a
    // ~960ms hitch. Budget the per-frame chunk-record BUILDS; chunks over budget contribute no
    // foliage this frame and build over the next few frames (the foliage fades in —, so
    // no determinism impact). While a build backlog exists the scatter-cache elision is suppressed
    // so the rebuild keeps draining it even when the camera is still.
    bool m_foliage_build_backlog = false;
};

} // namespace Luminumbra::Rendering
