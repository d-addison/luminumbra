#pragma once

// Far-LOD region scheduler + render residency.
//
// Extends the visible horizon past the live chunk ring by streaming far-LOD
// region tiles (FarLodStore, ) and drawing one merged heightfield mesh
// per (tier, region) inside the G-buffer pass AFTER the live chunks:
// - Ring-diff wanted set: tiles within 3000 m of the camera footprint;
//   tier F1 (4 m) inside 768 m, F2 (8 m) beyond. Far coverage remains
//   beneath the live ring; depth bias lets live geometry win in overlaps.
// - Tiles build on the JobSystem Normal lane. Edited tiles use captured
//   authoritative SDF and the LMR1 store when a save directory is attached.
// - Residency is bounded by 384 MiB. Regions leaving the wanted set are
//   freed immediately; over-budget residency evicts the farthest regions.

#include "FarLodIntegrationBudget.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/world/FarLodStore.h"

#include "rhi/FarUpload.h"
#include <glm/glm.hpp>

#include <array>
#include <cstddef>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Luminumbra::Systems {
class SHIELD_WorldSystem;
struct FarLodSdfSnapshot;
} // namespace Luminumbra::Systems

namespace Luminumbra::Rendering {

class Shader;
struct FarWorldSelection;

// Coverage of nonempty live chunks submitted to GPU storage or a draw pass.
// The caller owns the lifetime: resident chunks survive frame visibility changes.
// Storage is bounded by the largest live GPU chunk set or submitted pass seen.
class SubmittedLiveTerrain {
public:
    void clear();
    void add_origin(const glm::vec3& origin);
    // Bulk frame replacement: sort once, retain capacity, then O(log n) queries.
    // Incremental resident updates use add_origin/remove_chunk instead.
    void assign_origins(std::span<const glm::vec4> origins);
    // Const diagnostic for verifying bulk-frame storage reuse.
    std::size_t submission_capacity() const {
        return m_submitted_chunks.capacity();
    }
    void remove_chunk(u64 chunk_id);
    bool covers(const glm::vec3& position) const;

private:
    std::unordered_set<u64> m_chunks;
    // Bounded by the successful live draw commands in the largest submitted frame.
    // Sorted key/active pairs let retirement invalidate in place without shifting entries.
    std::vector<std::pair<u64, bool>> m_submitted_chunks;
    std::size_t submitted_index(u64 chunk_id) const;
};

enum class StaticPropSubmission {
    Mesh,
    Impostor,
    Refused
};

// Live geometry keeps its existing representation regardless of far availability.
// Impostor candidates without live support require confirmed resident far terrain
// for either selection. Unknown coverage must be passed as false.
StaticPropSubmission SelectStaticPropSubmission(const FarWorldSelection& selection,
                                                bool impostor_candidate,
                                                bool live_terrain_owned,
                                                bool far_terrain_resident) noexcept;

struct FarLodWorkerBuildOutcome {
    bool ok = false;
    bool changed = false;
    bool terrain_has_sdf = false;
    std::string error;
    World::FarLodTile tile;
    World::FarLodRegionMesh mesh;
};

// Pure CPU worker seam used by the asynchronous scheduler and focused tests.
// All streamed voxel bytes arrive through the immutable owner-thread snapshot.
FarLodWorkerBuildOutcome BuildFarLodWorkerTile(const Systems::SHIELD_WorldSystem& world,
                                               const Systems::FarLodSdfSnapshot& snapshot,
                                               World::FarLodTier tier,
                                               int rx,
                                               int rz,
                                               const std::filesystem::path& save_dir);

// Sea coverage comes exclusively from the tile's water flags.
void BuildFarLodWaterSheet(const World::FarLodTile& tile, World::FarLodRegionMesh& out);

// Metres the far river sheet sits below the generated level. The far tile overlaps
// the outer live chunks; the live water must stay in front there.
inline constexpr float kFarInlandWaterDrop = 0.35f;

// Appends the generated river and lake surfaces that lie above sea level. Tile
// samples flag only seabeds, so without this a river stops where live water stops
// and shows its bare bed beyond. Pure and worker safe; the tile is not changed.
// Optional diagnostic flags describe only this sheet, before extending it into dry banks.
void AppendFarLodInlandWater(const Systems::SHIELD_WorldSystem& world,
                             const World::FarLodTile& tile,
                             World::FarLodRegionMesh& out,
                             std::vector<u8>* inland_flags = nullptr);

class FarLodSystem {
public:
    // Legacy two-tier heightfield ranges, held unchanged until volumetric
    // streaming adopts the ladder declared in world/FarTierTable.h.
    static constexpr float kF1OuterRangeMeters = World::kFarLodF1OuterRangeMeters;
    // F2 streams to 3000 m; the camera FAR_PLANE (3200 m) clears it + margin.
    static constexpr float kF2OuterRangeMeters = 3000.0f;
    static constexpr std::size_t kResidentBudgetBytes = 384ull * 1024ull * 1024ull;
    // Legacy fragment-level live/far handoff: far-mesh fragments closer than this
    // (the guaranteed-renderable LOD0 ring minus one chunk of overlap) are
    // discarded in the G-buffer shader so the under-terrain far fill cannot
    // show through live LOD seam cracks at close range, while everything
    // beyond the live ring keeps far coverage (no gap band: the overlap chunk
    // is drawn by BOTH paths and depth resolves it).
    static constexpr float kFarClipInnerRadiusMeters = World::kFarLodLiveInnerClipMeters;
    // Bound legacy distant geometry inside the 3200 m camera far plane. This is
    // a finite horizon; elevated views can still see its outer edge.
    static constexpr float kFarClipOuterRadiusMeters = 3050.0f;
    // Only derived far presentation changes. Wanted-set admission and outer
    // clipping move together; live residency and authority are untouched.
    void set_horizon(float radius_m, float outer_clip_m);
    float wanted_radius_m() const {
        return m_wanted_radius_m;
    }
    float outer_clip_m() const {
        return m_outer_clip_m;
    }
    struct RegionAdmission {
        float nearest_m;
        World::FarLodTier tier;
        bool wanted;
    };
    // Const diagnostic shared with scheduling, including boundary regions and
    // regions carrying edits. Authority freshness is checked separately.
    RegionAdmission region_admission(int rx, int rz, const glm::vec3& anchor) const;
    // Far meshes sit slightly below the live surface so live geometry always
    // wins where the two coincide (quantization can lift far samples at most
    // 1/32 m above the analytic surface).
    static constexpr float kFarDepthBiasMeters = 0.125f;
    // a flat far-water sheet is drawn at the global
    // waterline over far regions whose tiles carry water-present samples (river
    // channels + seabeds beyond the live ring). The sheet uses a dedicated
    // material id so the G-buffer pass tints it with the deep-water albedo
    // family WITHOUT the live water.frag pipeline (no reflections/caustics far
    // out). It sits a hair below the waterline so coincident far terrain at the
    // shoreline keeps winning the depth test, matching the terrain depth bias.
    static constexpr u32 kFarWaterMaterialId = 200u;
    static constexpr float kFarWaterDepthBiasMeters = 0.0625f;
    // Per-frame integration caps keep upload hitches bounded. NOTE (  implementation note):
    // raising the upload cap to 16 was tried to force the dense mountains far-ring to converge
    // before the debug horizon-gate capture, but (a) it did NOT fix debug (the real limit there
    // is worker build-COMPLETION throughput, ~8/frame, not the upload cap), (b) the ring already
    // converges at 6 in the RELEASE lane, and (c) 16 main-thread far-tile uploads/frame caused a
    // visible hitch when flying through fill-in. So it stays at 6 — the deliberate smoothness
    // value. Mountains residency is a release-lane property; the gate fix + diagnostics stand.
    static constexpr std::size_t kMaxBuildDispatchesPerFrame = 8;
    static constexpr std::size_t kMaxUploadsPerFrame = FarLodIntegrationBudget::kMaxUploads;

    struct FrameStats {
        bool enabled = false;
        std::size_t regions_wanted = 0;
        std::size_t regions_resident = 0;
        // Wanted regions with no resident mesh yet. The FarLodHorizon gate
        // checks this count settles to 0 for the legacy runtime wanted set
        // (kF2OuterRangeMeters); it does not independently verify a radius.
        std::size_t regions_missing = 0;
        std::size_t regions_building = 0;
        std::size_t resident_bytes = 0; // tile payload + GPU mesh bytes
        std::size_t region_draws = 0;
        std::size_t indices_drawn = 0;
        // far water sheet draw/index counts (subset of
        // the far draws; surfaced so the horizon gate can assert continuity).
        std::size_t water_sheet_draws = 0;
        std::size_t water_sheet_indices = 0;
        std::size_t builds_completed_total = 0;
        std::size_t evictions_total = 0;
        //   diagnostics (per-frame, reset each update): distinguish a
        // build-throttle/evict-thrash bottleneck from BuildPristineFarLodTile empty-mesh
        // failures when the mountains-preset horizon gate reports persistent missing regions.
        std::size_t builds_dispatched =
            0; // build jobs dispatched this frame (<= kMaxBuildDispatchesPerFrame)
        std::size_t builds_integrated_ok = 0; // completed builds integrated to resident this frame
        std::size_t builds_integrated_failed =
            0; // completed builds rejected this frame (empty mesh / epoch mismatch)
        std::size_t stale_results_rejected = 0;
        std::size_t authority_build_failures = 0;
        std::size_t builds_failed_total =
            0; // cumulative rejected builds (nonzero => empty-mesh failures, hypothesis b)
        std::size_t evictions_this_frame = 0; // regions evicted this frame (wanted-set + budget)
        u64 tiles_saved_async = 0;            // worker completions observed this frame
        std::size_t pending_saves = 0;
        u64 tile_save_failures = 0;
        std::size_t snapshot_bytes_copied = 0;
        std::size_t integration_uploads_deferred = 0;
        std::size_t pending_depth = 0; // build jobs in flight at end of update()
    };

    // Opt-in capture diagnostics. No region walk or allocation while disabled.
    // Readiness is recomputed AFTER eviction; legacy FrameStats::regions_missing
    // is an earlier scheduler observation and is not a complete readiness test.
    struct RegionCoverage {
        int rx = 0, rz = 0;
        World::FarLodTier wanted_tier = World::FarLodTier::F1;
        World::FarLodTier resident_tier = World::FarLodTier::F1;
        bool wanted = false, pending = false, resident = false, current = false;
        bool persistence_pending = false, has_edited_samples = false;
        bool edited_samples_observed = false;
        u64 authority_revision = 0, resident_authority_revision = 0;
        glm::vec3 aabb_min{0.0f}, aabb_max{0.0f};
        u32 terrain_indices = 0, water_indices = 0;
        const char* terrain_decision = "not_drawn";
        const char* water_decision = "not_drawn";
    };
    struct CoverageDiagnostics {
        bool enabled = false, draw_observed = false;
        bool camera_region_guard_bypassed = false;
        u64 update_frame = 0;
        glm::vec3 camera{0.0f};
        bool preview_anchored = false;
        glm::vec3 preview_anchor{0.0f};
        float preview_inner_radius = 0.0f;
        std::size_t wanted = 0, resident = 0, missing = 0, stale = 0, pending = 0;
        std::vector<RegionCoverage> neighbourhood;
    };
    void set_coverage_diagnostics_enabled(bool enabled) {
        m_coverage_enabled = enabled;
        if (!enabled)
            m_coverage = {};
    }
    // Compatibility with historical capture commands. Region-wide suppression
    // was replaced by fragment ownership; there is no region guard to bypass.
    void set_coverage_camera_region_guard_bypass(bool /*bypass*/) {}
    const CoverageDiagnostics& coverage_diagnostics() const {
        return m_coverage;
    }

    FarLodSystem();
    ~FarLodSystem();

    void attach_job_system(JobSystem* job_system) {
        m_job_system = job_system;
    }
    // Optional persistence root: when set, edited (authoritative) far tiles
    // load from the LMR1 store before falling back to pristine generation.
    // Drains the old path before accepting any work for a replacement world.
    void set_save_dir(std::filesystem::path save_dir);
    void set_enabled(bool enabled) {
        m_enabled = enabled;
    }
    bool enabled() const {
        return m_enabled;
    }

    // Worldgen-preview far-field anchor (render-only). The preview is an external
    // orbit camera looking at a FIXED diorama centre over a small bounded near
    // slice. In normal (first-person) mode the wanted region set, the camera-
    // region cull, and the inner fragment discard are all CAMERA-relative — for
    // an orbiting camera that produces continuous tile churn and a moving void
    // disc. set_preview_anchor pins all of that to the diorama centre instead:
    //   * update streams the wanted set around `center` (a FIXED tile set, no
    //     orbit churn) while eviction stays relative to the same anchor;
    //   * draw_gbuffer drops the camera-region skip + the camera-relative
    //     radial clips and instead discards far fragments whose world XZ is
    //     within `inner_radius_m` of the centre (the live slice owns that space),
    //     so the coarse far mesh cannot poke through the fine live slice.
    // Wait for world readers before freeing the bound world, then retire its binding.
    // clear_preview_anchor returns to first-person streaming.
    void set_preview_anchor(const glm::vec3& center, float inner_radius_m) {
        m_preview_mode = true;
        m_preview_anchor = center;
        m_preview_inner_radius = inner_radius_m;
    }
    void clear_preview_anchor() {
        m_preview_mode = false;
    }
    bool preview_anchored() const {
        return m_preview_mode;
    }

    // Wait only for writes already accepted by the bounded cache writer.
    // Retains the world binding, pending builds and ready uploads.
    void wait_for_accepted_cache_writes();
    // Finish builds and accepted writers before a fallible replacement; retain results/binding.
    void wait_for_world_readers();

    // Waits for in-flight tile builds and drops the world binding. A fallible
    // replacement first waits for readers, then retires the binding after adoption.
    void prepare_world_swap();
    // prepare_world_swap + frees every GL resource.
    void shutdown();

    // Ring-diff scheduling + finished-build integration + eviction. Called
    // once per rendered frame from RenderPipeline::render_frame.
    void update(const Systems::SHIELD_WorldSystem& world_system, const glm::vec3& camera_position);

    SubmittedLiveTerrain& submitted_live_terrain() {
        return m_submitted_live_terrain;
    }

    // Updated only on successful live uploads and resource retirement, even when
    // far rendering is disabled. Never cleared by frustum or distance culling.
    SubmittedLiveTerrain& resident_live_terrain() {
        return m_resident_live_terrain;
    }

    // Render-thread residency query for far props. One region lookup; excludes
    // the clipped live slice, empty terrain and positions outside the draw band.
    bool terrain_resident_at(const glm::vec3& position) const;

    // Draws resident far-region meshes with the ALREADY BOUND terrain
    // geometry shader (VoxelVertex layout is identical). Region-AABB frustum
    // culling; depth-biased so overlapping live chunks win. Returns draw and
    // index counts for RenderPassFrameStats.
    void draw_gbuffer(Shader& geometry_shader,
                      const glm::mat4& view,
                      const glm::vec4 frustum_planes[6],
                      std::size_t& draws_out,
                      std::size_t& indices_out);

    const FrameStats& stats() const {
        return m_stats;
    }
    std::size_t resident_gpu_buffer_count() const {
        return m_residents.size() * 3u;
    }
    std::size_t resident_vertex_array_count() const {
        return m_residents.size();
    }

private:
    SubmittedLiveTerrain m_submitted_live_terrain;
    SubmittedLiveTerrain m_resident_live_terrain;
    struct ResidentRegion {
        std::array<u64, 4> diagnostic_generation{};
        bool terrain_has_sdf = false;
        World::FarLodTier tier = World::FarLodTier::F1;
        int rx = 0;
        int rz = 0;
        Rhi::FarRegionMesh terrain;
        u32 element_count = 0;
        // optional flat water sheet for this region
        // (present only when the tile carries water-flagged samples).
        Rhi::FarRegionMesh water;
        u32 water_element_count = 0;
        glm::vec3 aabb_min{0.0f};
        glm::vec3 aabb_max{0.0f};
        std::size_t resident_bytes = 0;
        u64 last_wanted_frame = 0;
        u64 region_authority_revision = 0;
        bool persistence_pending = false;
        bool has_edited_samples = false;
        bool edited_samples_observed = false;
    };

    struct BuildResult {
        bool terrain_has_sdf = false;
        u64 queued_frame = 0;
        std::size_t upload_bytes = 0;
        bool has_edited_samples = false;
        u64 epoch = 0;
        // Immutable owner-thread capture used by this build.  Keeping the
        // shared value through completion lets integration reject results from
        // a changed SDF authority without ever exposing mutable Chunk data to a
        // worker.
        std::shared_ptr<const Systems::FarLodSdfSnapshot> sdf_snapshot;
        u64 capture_epoch = 0;
        u64 params_hash = 0;
        u64 authority_revision = 0;
        u64 region_authority_revision = 0;
        bool authority_build_failed = false;
        bool tile_changed = false;
        bool persistence_allowed = true;
        std::filesystem::path save_dir;
        World::FarLodTile tile;
        World::FarLodTier tier = World::FarLodTier::F1;
        int rx = 0;
        int rz = 0;
        float min_height = 0.0f;
        float max_height = 0.0f;
        std::size_t tile_bytes = 0;
        World::FarLodRegionMesh mesh;
        // flat water sheet geometry (VoxelVertex
        // layout, material id kFarWaterMaterialId, normals up) covering the
        // water-flagged samples at the global waterline. Empty when the tile
        // is fully dry.
        World::FarLodRegionMesh water_mesh;
    };

    struct SharedBuildState {
        std::mutex mutex;
        std::deque<BuildResult> completed;
    };

    static u64 region_key(int rx, int rz);
    void bind_world(const Systems::SHIELD_WorldSystem& world_system);
    void wait_for_builds();
    void release_region(ResidentRegion& region);
    bool build_result_current(const BuildResult& result) const;
    void queue_completed_saves();
    void integrate_completed_builds();
    std::size_t total_resident_bytes() const;

    JobSystem* m_job_system = nullptr;
    bool m_enabled = true;
    float m_wanted_radius_m = kF2OuterRangeMeters;
    float m_outer_clip_m = kFarClipOuterRadiusMeters;
    std::filesystem::path m_save_dir;

    const Systems::SHIELD_WorldSystem* m_world = nullptr;
    // camera position from the last update,
    // used by draw_gbuffer to skip the far region the camera sits inside (its
    // near triangles straddle the camera and rasterize into the horizon
    // sky-sliver; the live ring + neighbor regions cover its footprint).
    glm::vec3 m_last_camera_position{0.0f};
    // Worldgen-preview far-field anchor (see set_preview_anchor). When
    // m_preview_mode is set, streaming + the inner discard pin to m_preview_anchor
    // (the fixed diorama centre) instead of the orbiting camera.
    bool m_preview_mode = false;
    glm::vec3 m_preview_anchor{0.0f};
    float m_preview_inner_radius = 0.0f;
    u64 m_params_hash = 0;
    // Build-result generation: results from a previous world binding are
    // discarded on integration.
    u64 m_epoch = 0;
    u64 m_frame = 0;

    std::shared_ptr<SharedBuildState> m_shared = std::make_shared<SharedBuildState>();
    std::deque<BuildResult> m_ready_builds;
    World::AsyncFarLodStore m_tile_saves;
    u64 m_saved_observed = 0;
    std::vector<JobHandle> m_inflight_handles;
    std::unordered_map<u64, World::FarLodTier> m_pending;
    std::unordered_map<u64, ResidentRegion> m_residents;

    bool m_coverage_enabled = false;
    CoverageDiagnostics m_coverage;
    FrameStats m_stats;
};

} // namespace Luminumbra::Rendering
