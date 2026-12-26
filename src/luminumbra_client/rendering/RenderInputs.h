#pragma once

// the NON-RenderContext per-pass inputs (callbacks, std::function
// lookups, draw-item lists) that do not belong in the shared RenderContext
// field-union because they are pass-specific behavior/data, not frame state.
//
// Everything a converted pass reads that IS frame state (camera, screen, time,
// sun, terrain arrays, gbuffer handles, frustum_planes, taau jitter, prev view-
// proj, isolation) travels through RenderContext. These structs carry the rest.

#include "DrawHistory.h"
#include "FarWorldSelection.h"
#include "GBufferInstanceData.h"
#include "HeldItemBudget.h"
#include "InstanceSubmissionStats.h"
#include "ModelDetail.h"
#include "RenderResourceHandles.h"
#include "StaticModelTex.h" // namespace-scope StaticModelTex (the lookup return)
#include "StaticTemporalView.h"
#include "TerrainSubmit.h" // SubmitTerrainChunksFn + TerrainSubmitStats
#include "TexturePool.h"
#include "luminumbra/core/Types.h" // u32

#include <cstddef>     // std::size_t
#include <cstdint>     // std::uint64_t
#include <filesystem>  // std::filesystem::path (LOD mesh root)
#include <functional>  // std::function (static_model_tex lookup)
#include <glm/glm.hpp> // glm::mat4 (WaterDrawItem model)
#include <memory>
#include <optional>
#include <span>
#include <string> // mesh-path lookup key
#include <vector> // WaterDrawItem list

namespace Luminumbra::Rendering {

struct StaticDrawSnapshot;
class GBufferPass;
class RenderView;
class FarLodSystem; // far-LOD region meshes drawn with the GBuffer pass's own shader
class SubmittedLiveTerrain;
class FarWorldTerrainCoverage;

// ----------------------------------------------------------------------------
// GBuffer (T11) — non-ctx inputs for the deferred geometry pass.
// ----------------------------------------------------------------------------
// All of GBuffer's frame state (camera/screen/time_seconds/taau_jitter_ndc/
// prev_view_proj/prev_time/material_lut/terrain_*/skinned_*/isolation/
// frustum_planes) comes from RenderContext. These are the remaining reaches.
struct GBufferPassInput {
    std::shared_ptr<const StaticDrawSnapshot> authored_draws;
    const RenderView* authored_view = nullptr;
    bool authored_temporal_enabled = false; // Refused: such a host has no history camera.
    std::optional<StaticTemporalView> authored_temporal;
    bool authored_frustum_cull = false;
    TexturePoolConfig texture_pool{};
    // Live-terrain submit seam: wraps CullHierarchical + draw_chunks_mdi and
    // returns counts (NOT mutated inside the seam). The pass copies
    // ctx.frustum_planes into a local glm::vec4 fp[6] before calling this
    // (ctx.frustum_planes is a pointer; the callback takes an array reference).
    SubmitTerrainChunksFn submit_terrain_chunks;
    // Filled by this frame's live submit; null means no submitted live support.
    const SubmittedLiveTerrain* submitted_live_terrain = nullptr;
    // Resident nonempty live GPU chunks, including chunks outside the frustum.
    const SubmittedLiveTerrain* resident_live_terrain = nullptr;

    // Exclusive selected far submission. Legacy uses the pass-owned shader;
    // ladder consumes value commands synchronously through its owned backend.
    FarWorldSelection far_selection;
    FarLodSystem* legacy_far = nullptr; // effective Legacy compatibility only
    FarWorldSubmitFn submit_ladder;
    bool session_visibility = false;
    // Render-thread owner storage, refreshed by submit_ladder before trees collect.
    const FarWorldTerrainCoverage* ladder_terrain_coverage = nullptr;

    // Root path for resolving on-disk LOD mesh variants (procgen tree palette).
    std::filesystem::path root_path;

    //  static-model UV texture lane (bark/leaf plates). Array handles +
    // per-meshPath layer/alpha lookup (returns nullptr when the mesh has none).
    Rhi::TextureHandle static_model_texture_array{};
    Rhi::TextureHandle static_model_normal_array{};
    Rhi::TextureHandle static_model_surface_array{};
    std::function<const StaticModelTex*(const std::string&)> static_model_tex;

    //  far-field tree impostors (opt-in; all 0/false when disabled).
    bool tree_impostor_enabled = false;
    Rhi::ImpostorImages tree_impostor_images;
    // The primary pair above is variant zero. Additional pairs follow manifest order.
    std::span<const Rhi::ImpostorImages> tree_variant_images{};
    int tree_impostor_grid = 0;
    bool shared_tree_impostors = false;
    float tree_impostor_range = 3000.f;
    bool gpu_instances = true;
    bool capture_instance_counts = false; // synchronous diagnostic capture only
    float tree_impostor_radius = 0.0f;
    glm::vec3 tree_impostor_center{0.0f};

    // Standalone hosts complete a frame in execute. The pipeline commits
    // alongside the camera, and diagnostic redispatches only read history.
    enum class MotionPublication {
        Immediate,
        FrameEnd,
        Replay
    };
    MotionPublication motion = MotionPublication::Immediate;
    bool replay_motion() const {
        return motion == MotionPublication::Replay;
    }
};

// Returned by GBufferPass::execute so the call site applies the EXACT current
// stats policy: terrain_visible_chunks assigned with '=', every other counter
// accumulated with '+=' (mirrors GBufferPass.cpp geometry_pass_chunks /
// geometry_pass_skinned_meshes today).
struct GBufferDrawStats {
    FarWorldRefusal refusal = FarWorldRefusal::None;
    std::size_t invalid_program_refusals = 0;
    std::size_t terrain_visible_chunks = 0; // call site: '=' (terrain_visible_chunks)
    std::size_t terrain_draws = 0;          // call site: '+=' (terrain_draws)
    std::size_t terrain_indices = 0;        // call site: '+=' (terrain_indices_drawn)
    std::size_t far_region_draws = 0;       // call site: '+=' (far_region_draws)
    std::size_t far_indices = 0;            // call site: '+=' (far_indices_drawn)
    std::size_t skinned_draws = 0;          // call site: '+=' (skinned_draws)
    std::size_t skinned_indices = 0;        // call site: '+=' (skinned_indices_drawn)
    std::uint64_t far_water_indices = 0;    // actual combined G-buffer submission
    std::size_t static_prop_draws = 0;
    std::uint64_t static_prop_triangles = 0;
    std::size_t authored_draws = 0;
    std::size_t authored_culled = 0;
    std::size_t authored_indices = 0;
    HeldItemStats held_items{};
    InstanceSubmissionStats instances{};
    ModelDetailStats model_detail;
};

// ----------------------------------------------------------------------------
// Water (T16) — non-ctx inputs for the forward water pass.
// ----------------------------------------------------------------------------
// One captured geometry generation per visible chunk, in snapshot order.
struct WaterDrawItem {
    static constexpr HistoryClass history_class = HistoryClass::Water;

    glm::mat4 model = glm::mat4(1.0f); // translate(chunk.coords * CHUNK_SIZE_{X,Y,Z})
    Rhi::GeometryHandle geometry{};
    u32 element_count = 0;
};

// Water reads sun direction/color/intensity from ctx.sun (RenderContext Group H,
// DirectionalLight by value) -- the same source make_particle_context /
// make_foliage_context already populate. The pass also reads ctx.time_seconds
// (the per-frame wall-clock snapshot) in place of the two live glfwGetTime
// calls, ctx.fullscreen.quad for the caustics quad, ctx.fullscreen.scene.opaque +
// ctx.fullscreen.sampled_depth for the SSR/refraction reads, and ctx.fullscreen.scene.target
// for the draw target. So WaterPassInput carries ONLY the draw-item list.
constexpr bool LadderWaterPassEligible(u32 snapshot_version,
                                       u32 uploaded_version,
                                       u32 indices,
                                       bool valid_allocation,
                                       bool enabled) noexcept {
    return enabled && valid_allocation && indices != 0 && snapshot_version == uploaded_version;
}
struct WaterPassInput {
    std::vector<WaterDrawItem> draw_items;
    bool emit_motion_vectors = true;
    bool surface_servable = true;
    float wave_scale = 1.0f;
    float flow_scale = 0.35f;
    glm::vec2 flow_velocity{0.0f};
    Rhi::TextureHandle flow_map{};
};

// Returned by WaterPass::execute so the call site applies '+=' for both counters
// (mirrors WaterPass.cpp: water_draws++ / water_indices_drawn += element_count).
struct WaterDrawStats {
    std::size_t water_draws = 0;   // call site: '+=' (water_draws)
    std::size_t water_indices = 0; // call site: '+=' (water_indices_drawn)
};

// ----------------------------------------------------------------------------
// Shadow (T10) — non-ctx inputs for the cascaded shadow pass.
// ----------------------------------------------------------------------------
// light_space_matrices are PRECOMPUTED at the call site (get_light_space_matrices,
// a pipeline-private the terrain-submit callback does not cover). submit_terrain is
// make_terrain_submitter; the pass calls it ONCE PER CASCADE and returns the
// per-cascade TerrainSubmitStats so the call site applies the exact =/+= policy.
// one translucent occluder for the shadow TINT cascade —
// a unit quad under `model` carrying the GlassTintModel unit-thickness tint.
struct GlassPaneItem {
    static constexpr HistoryClass history_class = HistoryClass::Transparent;

    glm::mat4 model{1.0f};
    glm::vec3 tint{1.0f};
    float thickness = 1.0f;
    float opacity = 0.85f;
};

struct ShadowPassInput {
    std::vector<glm::mat4> light_space_matrices;
    SubmitTerrainChunksFn submit_terrain;
    // Clears every layer and draws no caster, so all readers see full light.
    bool unshadowed = false;
    //  translucent occluders drawn into the tint cascades after the
    // opaque depth sub-pass (empty -> the tint stays init-cleared white = identity).
    const std::vector<GlassPaneItem>* glass_items = nullptr;
    Rhi::GeometryHandle pane{};
    // Inputs of the amortised cascade schedule (ShadowCascadeSchedule.h). With every
    // cascade interval at one they are ignored and all cascades render every frame.
    std::uint64_t frame_index = 0;
    glm::vec3 camera_position{0.0f};
    glm::vec3 camera_forward{0.0f, 0.0f, -1.0f};
    glm::vec3 light_direction{0.0f, -1.0f, 0.0f};
    std::uint64_t resize_generation = 0;
    bool force_full_refresh = false;
    // Callers without a complete caster revision cannot opt into reuse.
    std::optional<std::uint64_t> terrain_revision;
    // Prepared for this camera, shared with the following G-buffer submission.
    GBufferPass* held_items = nullptr;
    // Selected skinned animals for this camera. Null leaves every layer to terrain and trees.
    GBufferPass* creature_casters = nullptr;
    // Shares the prepared static cache, but selects independently in each sun view.
    GBufferPass* bush_casters = nullptr;
    std::span<ModelDetailStats> cascade_detail{};
    Rhi::TextureHandle static_model_texture_array{};
    decltype(GBufferPassInput::static_model_tex) static_model_tex;
};

} // namespace Luminumbra::Rendering
