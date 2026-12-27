#pragma once

#include "../LodFade.h"
#include "../RenderHistory.h"
#include "../StaticCasters.h"
#include "../StaticPropRegions.h"
#include "../UploadBudget.h"
#include "../rhi/GBufferDraw.h"
#include "../rhi/GlassDraw.h"
#include "FarWorldPassUniforms.h"
#include "StaticDrawPass.h" // SpecularAntialiasing settings (value member)

#include "../GBuffer.h"       // GBuffer attachments (value member)
#include "../RenderContext.h" // per-frame pass contract (RenderContext)
#include "../RenderInputs.h"  // GBufferPassInput / GBufferDrawStats

#include <entt/entity/registry.hpp> // entt::registry& execute param
#include <glm/glm.hpp>              // glm::vec3/vec4/mat4 in the cached-prop structs

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Luminumbra {
class Chunk;
class JobSystem;
} // namespace Luminumbra

namespace Luminumbra::Rendering {

struct CullView;
class Camera;
enum class BodyPass;
struct BodyViewFrame;
class StaticDrawPass;
class Shader;
struct Mesh;
class TreeShadowCasterIndex;
struct Canopy;
struct CanopySource;
struct LocalPrecipitation;

class RenderResourceRegistry;

// Deferred geometry (G-Buffer) render pass extracted from RenderPipeline
//. Owns the G-Buffer FBO/attachments, the terrain geometry
// shader, the instanced static-mesh shader, the static-mesh cache, and the
// instance matrix VBO. The pipeline keeps orchestration order, the shared
// chunk GPU slots, the culling hierarchy, the material LUT, stats
// collection, and the GPU timer issue/collect calls.
//
// converted to the RenderContext seam. Frame state
// (camera/screen/time/taau jitter/prev-view-proj/prev-time/material+terrain+
// skinned arrays/isolation/frustum planes) arrives via RenderContext; the
// live-terrain submit callback, far-LOD system, root path, static-model UV
// texture lane and tree-impostor bundle arrive via GBufferPassInput. No
// RenderPipeline& and no `friend` reach. entt::registry& is a separate param
// (the official entity/fwd.hpp header declares the registry alias).
class GBufferPass {
public:
    Rhi::GlassMeshes static_glass() const {
        return {m_static_glass, m_runtime_glass};
    }
    // Two cascade submissions share a hard frame budget; no world traversal or LOD requests.
    static constexpr std::size_t kTreeCasterInstanceBudget = 2048;
    static constexpr float kTreeCasterMaxDistance = 40.0f;
    static constexpr std::size_t kTreeCasterCandidateBudget = 8192;
    static constexpr std::size_t kTreeCasterGroupBudget = 256;
    struct ShadowCasterView {
        glm::vec3 camera_position{0.0f};
        float time_seconds = 0.0f;
        int cascade = 0;
        Rhi::TextureHandle static_model_texture_array{};
        const decltype(GBufferPassInput::static_model_tex)& static_model_tex;
        ModelDetailStats* detail = nullptr;
        // Set for a view of a point light: only casters inside are drawn, the cascade is
        // not used, and the statistics of the sun's cascades stay as they are.
        const glm::vec4 (*planes)[6] = nullptr;
    };
    // Prepare once before ShadowPass using this frame's camera, then share both cascades.
    // Bounded cache selection and support checks; resident meshes only, independent of frustum.
    void prepare_shadow_casters(const RenderContext& ctx,
                                entt::registry& registry,
                                bool impostors,
                                const std::shared_ptr<const StaticDrawSnapshot>& authored = {},
                                const TexturePoolConfig& pool = {});
    void draw_shadow_casters(Shader& caster, const ShadowCasterView& view);
    static constexpr std::size_t kBushCasterBudget = 512;
    static constexpr std::size_t kBushCasterCandidateBudget = 8192;
    static constexpr int kBushCasterLevel = 2;
    static constexpr std::uint32_t kBushCasterTriangles = 120;
    struct BushCaster {
        entt::entity entity;
        float coverage;
    };
    // Call after prepare_shadow_casters, once the two light volumes are known.
    // Scheduled passes supply the matrices paired with the retained depth.
    void prepare_bush_casters(const RenderContext& ctx,
                              const ShadowPassInput& input,
                              glm::vec2 splits = {15.f, 40.f},
                              std::span<const glm::mat4> matrices = {});
    // Account for an offscreen frame attempt that advanced the shared frame counter
    // (including held upload waits or terrain-isolated previews) without altering live state.
    void note_offscreen_bush_frame(std::uint64_t frame);
    std::size_t bush_caster_visits() const;
    std::span<const BushCaster> bush_casters(std::size_t layer) const;
    std::uint64_t bush_caster_revision(std::size_t layer) const;
    bool draw_bush_casters(Shader& caster, const ShadowCasterView& view);
    // Reserve main-view detail before the shadow schedule commits any draws.
    bool prepare_held_items(const RenderContext& ctx, entt::registry& registry);
    bool has_held_items() const {
        return !m_heldMain.empty();
    }
    void plan_held_shadows(std::span<const bool> active, std::span<const glm::mat4> matrices);
    void draw_held_casters(Shader& caster, const ShadowCasterView& view);
    std::size_t prop_glass_draws() const {
        return m_propGlassDraws;
    }
    std::uint64_t prop_glass_triangles() const {
        return m_propGlassTriangles;
    }
    const ModelDetailStats& glass_detail() const {
        return m_glassDetail;
    }
    std::uint64_t held_glass_triangles() const {
        return m_heldGlassTriangles;
    }
    // The selected owner uses the presented frame in place of its entity pose.
    void
    select_body_view(entt::entity owner, std::shared_ptr<const BodyViewFrame> frame, BodyPass pass);
    [[nodiscard]] entt::entity selected_body_view() const {
        return m_bodyFrame ? m_bodyOwner : entt::null;
    }
    bool aiming_down_sights() const;
    bool has_body_caster() const {
        return m_bodyCaster != nullptr;
    }
    void draw_shadow_casters(const glm::mat4& light_space);
    // One draw per actor per light view. The owner gets the first slot, then the
    // closest players and animals share the remaining slots in the two near cascades.
    static constexpr std::size_t kCreatureCasterBudget = 32;
    // Returns true if the selection was rebuilt. Check for pose changes even on a
    // hit. Never request meshes from a shadow pass.
    bool prepare_creature_casters(const RenderContext& ctx, entt::registry& registry, bool enabled);
    bool has_creature_casters() const {
        return creature_caster_count() != 0;
    }
    std::size_t creature_caster_count() const {
        return m_creatureCastersReady ? m_creatureOrder.size() : 0;
    }
    std::uint64_t creature_caster_revision() const {
        return has_creature_casters() ? m_creatureRevision : 0;
    }
    TerrainSubmitStats draw_creature_casters(const glm::mat4& light_space,
                                             const glm::vec4 (&planes)[6],
                                             const PointLight* light = nullptr);
    const std::unique_ptr<Shader>& skinned_caster_shader() const {
        return m_bodyShader;
    }
    struct ShadowCasterWork {
        std::size_t candidate_visits = 0; // BVH nodes, including internal nodes and refused leaves
        std::size_t submitted_instances = 0;
    };
    // Last prepared selection in distance/content order; clock-free render diagnostics.
    bool has_authored_casters() const noexcept {
        return !m_authoredCasters.empty();
    }
    const std::vector<glm::vec3>& shadow_caster_positions() const noexcept {
        return m_shadowCasterPositions;
    }
    std::size_t shadow_caster_prepared_visits() const noexcept {
        return m_shadowCasterPreparedVisits;
    }
    // Draws examined by authored selection, separate from tree BVH visits.
    std::size_t authored_caster_visits() const noexcept {
        return m_authoredCasterScratch.candidate_visits;
    }
    // Last cascade submission, including empty/refused submissions; no GL queries.
    const ShadowCasterWork& shadow_caster_work() const noexcept {
        return m_shadowCasterWork;
    }

    struct CallerState {
        u8 cull_enabled = 0;
        static CallerState QueryExternal();
    };
    GBufferPass();
    ~GBufferPass();

    void prewarm_instance_culling(const std::filesystem::path& root);
    // Worlds with kit placements build the authored program before the first frame and
    // keep it while nothing is in reach, so no frame compiles it.
    void prewarm_world_draws(const std::filesystem::path& root);
    void init_geometry_shader(const std::filesystem::path& root_path);
    void init_instanced_static_mesh(const std::filesystem::path& root_path);
    // non-instanced skinned draw stage (skinned_mesh.vert +
    // g_buffer.frag) with a joint-palette SSBO fed by the  runtime.
    void init_skinned_mesh(const std::filesystem::path& root_path, bool body_caster = false);
    // the G-buffer FBO + attachments are REGISTRY-OWNED
    // (allocated/resized/destroyed by the registry, the rendering pilot-gate
    // ownership leg). The GBuffer struct caches the owned GL ids so every
    // downstream reader is unchanged.
    void init_gbuffer(RenderResourceRegistry& registry, u32 width, u32 height);
    void destroy_gbuffer(RenderResourceRegistry& registry);
    void destroy_instanced_static_mesh();
    void destroy_skinned_mesh();
    void reset_shaders();

    // Validate every required variant before the frame selects its scheduler,
    // camera plane and pass programs. A failed reload retains its valid program.
    FarWorldSelection SelectFarWorldRenderer(FarWorldSelection selection) const;

    // RenderContext seam. Returns the draw stats the
    // call site folds into RenderPassFrameStats with the exact =/+= policy
    // (terrain_visible_chunks '=', all other counters '+=').
    // Shipping dispatch supplies known enable state; direct hosts preserve arbitrary state.
    GBufferDrawStats execute(const RenderContext& ctx,
                             entt::registry& registry,
                             const GBufferPassInput& input,
                             const CallerState& caller);
    GBufferDrawStats execute_external(const RenderContext& ctx,
                                      entt::registry& registry,
                                      const GBufferPassInput& input);
    // Preserve the existing direct-call boundary for previews and pass consumers.
    GBufferDrawStats
    execute(const RenderContext& ctx, entt::registry& registry, const GBufferPassInput& input) {
        return execute_external(ctx, registry, input);
    }

    GBuffer& gbuffer() {
        return m_gbuffer;
    }
    const GBuffer& gbuffer() const {
        return m_gbuffer;
    }
    const std::unique_ptr<Shader>& geometry_shader(FarWorldMode mode = FarWorldMode::Legacy) const {
        return mode == FarWorldMode::Ladder ? m_geometry_ladder_shader : m_geometry_shader;
    }
    const std::unique_ptr<Shader>&
    instanced_static_mesh_shader(FarWorldMode mode = FarWorldMode::Legacy) const {
        return mode == FarWorldMode::Ladder ? m_instanced_static_mesh_ladder_shader
                                            : m_instanced_static_mesh_shader;
    }
    const std::unique_ptr<Shader>&
    skinned_mesh_shader(FarWorldMode mode = FarWorldMode::Legacy) const {
        return mode == FarWorldMode::Ladder ? m_skinned_mesh_ladder_shader : m_skinned_mesh_shader;
    }
    u32 instance_matrix_vbo() const {
        return m_instances.inventory_name();
    }
    // Const diagnostics for conservative spatial traversal on the last frame.
    const StaticPropSpatialIndex::Work& static_prop_work() const {
        return m_staticPropWork;
    }
    // CPU submit cost of the static-prop pass on the last frame (ms).
    double last_static_prop_cpu_ms() const {
        return m_last_static_prop_cpu_ms;
    }
    u32 joint_palette_ssbo() const {
        return m_palette.inventory_name();
    }

    // Register a runtime-built mesh under a synthetic key (e.g. "procgen://tree_3_leaf") so the
    // instanced static-mesh path + tree rendering LOD can draw it -- the vast procedural-tree
    // palette.
    void bind_canopy(std::shared_ptr<const Canopy> tree);
    void bind_canopies(std::vector<std::shared_ptr<const Canopy>> trees);
    void shelter_ground(LocalPrecipitation& local, glm::vec4 fallbackSphere) const;
    CanopySource canopy_source(const glm::vec3& camera, bool atlas) const;
    void register_cached_mesh(const std::string& key, std::unique_ptr<Mesh> mesh);
    [[nodiscard]] bool has_cached_mesh(const std::string& key) const;
    // A snapshot can outlive a cache replacement. Only the encoder resolves the generation.
    struct MeshResidency {
        Rhi::GeometryHandle geometry;
        u32 joint_count;
    };
    [[nodiscard]] std::optional<MeshResidency> cached_mesh(const std::string& key,
                                                           bool skinned = false) const;
    struct MeshPreparationStats {
        UploadWorkStats work{};
        std::size_t pending = 0;
        std::size_t inventory_visits = 0;
    };
    // Called by frame preparation, including the existing entry preload draw.
    // Settled waits for CPU jobs, but retains the same per-frame GL budget.
    MeshPreparationStats prepare_meshes(entt::registry& registry,
                                        const std::filesystem::path& root_path,
                                        UploadPresentation presentation);
    void attach_mesh_jobs(JobSystem* jobs);
    static constexpr UploadLimits kMeshUploadLimits{4 * 1024 * 1024, 2, 1, 3.0};

    // CPU preparation shared by direct hosts and the draw path. Runtime edits
    // must use registry.patch/replace so EnTT emits its component update signal.
    // Returns the number of instances rebuilt (zero for an unchanged registry). Only
    // changed entities are rebuilt, except on the first call and after a large change.
    std::size_t prepare_static_props(entt::registry& registry, bool frozen = false);
    void refresh_prop_fire(const entt::registry& registry);
    // Read-only diagnostic; the pointer remains valid until the next cache rebuild.
    const glm::mat4* cached_static_prop_model(entt::entity entity) const;

    const TextureResidency& texture_residency() const {
        return m_texture_residency;
    }

    // Graphics settings for every G-buffer program that filters roughness,
    // including the authored static pass.
    void set_specular_antialiasing(const SpecularAntialiasing& settings) {
        m_specular_aa = settings;
    }
    [[nodiscard]] const SpecularAntialiasing& specular_antialiasing() const {
        return m_specular_aa;
    }

private:
    struct MeshPreparation;
    std::unique_ptr<MeshPreparation> m_mesh_preparation;
    Mesh* lookup_mesh(const std::string& key,
                      bool skinned,
                      bool frozen,
                      const std::filesystem::path& root_path);
    void request_mesh(const std::string& key, bool skinned, const std::filesystem::path& root_path);
    void geometry_pass_chunks(const RenderContext& ctx,
                              const GBufferPassInput& input,
                              const Rhi::GBufferBegin& stage,
                              const Camera& camera,
                              const glm::vec4 (&frustum_planes)[6],
                              GBufferDrawStats& stats);
    void geometry_pass_static_meshes(const RenderContext& ctx,
                                     const GBufferPassInput& input,
                                     const Rhi::GBufferBegin& stage,
                                     entt::registry& registry,
                                     const Camera& camera,
                                     const glm::vec4 (&frustum_planes)[6],
                                     GBufferDrawStats& stats,
                                     const CallerState& caller);
    void geometry_pass_skinned_meshes(const RenderContext& ctx,
                                      const GBufferPassInput& input,
                                      const Rhi::GBufferBegin& stage,
                                      entt::registry& registry,
                                      const Camera& camera,
                                      const glm::vec4 (&frustum_planes)[6],
                                      GBufferDrawStats& stats,
                                      RenderResourceRegistry* history = nullptr);

    FarWorldPassUniforms m_geometry_far_uniforms, m_static_far_uniforms, m_skinned_far_uniforms;
    FarWorldPassUniforms m_geometry_ladder_uniforms, m_static_ladder_uniforms,
        m_skinned_ladder_uniforms;
    GBuffer m_gbuffer;
    std::unique_ptr<StaticDrawPass> m_authored_pass;
    bool m_keep_authored_pass = false;
    TextureResidency m_texture_residency;
    Rhi::StaticGlass m_static_glass;
    std::vector<Rhi::RuntimeGlassBatch> m_runtime_glass;
    SpecularAntialiasing m_specular_aa{};
    std::unique_ptr<Shader> m_geometry_shader;
    std::unique_ptr<Shader> m_geometry_ladder_shader;
    std::unique_ptr<Shader> m_instanced_static_mesh_shader;
    std::unique_ptr<Shader> m_instanced_static_mesh_ladder_shader;
    std::unique_ptr<Shader> m_skinned_mesh_shader;
    std::unique_ptr<Shader> m_skinned_mesh_ladder_shader;
    std::map<std::string, std::unique_ptr<Mesh>> m_meshCache;
    std::map<std::string, std::unique_ptr<Mesh>> m_skinnedMeshCache;
    Rhi::InstanceStreams m_instances;
    struct IndirectProps;
    std::unique_ptr<IndirectProps> m_indirect;
    void recover_instance_history();
    bool prepare_instance_bins(const RenderContext& ctx,
                               const GBufferPassInput& input,
                               const Rhi::GBufferBegin& stage,
                               std::span<const std::size_t> candidates,
                               CullView view,
                               InstanceSubmissionStats& stats);
    std::unique_ptr<Shader> m_tree_impostor_shader;
    struct ImpostorBatch {
        std::vector<ImpostorInstance> instances;
        StaticPropStreamSelection selection;
        int material = 0;
        int fade = 0;
    };
    struct SkinHistory {
        const Mesh* mesh = nullptr;
        LodFade fade;
    };
    std::unordered_map<entt::entity, SkinHistory> m_skinFades;
    std::uint64_t m_lodFrame = 0;
    std::vector<ImpostorBatch> m_impostorBatches{1};
    const entt::registry* m_motionOwner = nullptr;
    Rhi::JointPalette m_palette;
    std::vector<float> m_reducedPalette;
    entt::entity m_bodyOwner = entt::null;
    std::shared_ptr<const BodyViewFrame> m_bodyFrame;
    BodyPass m_bodyPass{};
    const Mesh* m_bodyCaster = nullptr;
    glm::vec4 m_bodyMorphWeights{0.0f};
    std::size_t m_bodyCasterLevel = 0;
    std::unique_ptr<Shader> m_bodyShader;
    using CreatureRank = std::pair<float, entt::entity>;
    std::vector<CreatureRank> m_creatureOrder;
    struct CreatureCaster {
        const Mesh* base = nullptr;
        const Mesh* mesh = nullptr;
        std::size_t level = 0;
        glm::mat4 model{1.0f};
        glm::vec4 sphere{0.0f};
        glm::vec4 morph{0.0f};
        // Keep the source pose for comparison. Frames and ECS storage can be replaced.
        std::vector<float> full;
        std::vector<float> reduced;
        std::span<const float> palette() const {
            return level ? reduced : full;
        }
    };
    std::array<CreatureCaster, kCreatureCasterBudget> m_creatureCasters{};
    bool m_creatureCastersReady = false;
    std::uint64_t m_creatureRevision = 0;

    // Cached static-prop instance data. Model matrix, surface and base-mesh hash
    // are rebuilt on relevant component signals instead of for ALL ~84k instances every frame
    // (the measured CPU-submit bottleneck: lines that built translate*rotate*scale
    // + the leaf/bark tint hash per instance per frame). Per frame we only do
    // distance->LOD + frustum cull (still using the per-LOD resolved mesh sphere,
    // so the visible set is identical) + append into the reused per-group buffers.
    // This flat array
    // is also the upload-once source 's GPU compute cull will consume.
    // Only a cache rebuild can change a rigid model. Keep the submitted model
    // across any number of intervening rebuilds, including shadow preparation.
    struct RigidMotion {
        HistoryKey submitted{};
        HistoryKey changed_after{};
        glm::mat4 previous{1};

        bool moved(const std::optional<HistoryKey>& frame, const glm::mat4& model) const {
            return frame == changed_after && model != previous;
        }
    };
    struct CachedStaticProp {
        RigidMotion motion;
        entt::entity entity = entt::null;
        glm::mat4 model;    // precomputed translate * rotate * scale
        glm::vec3 position; // transform.position (distance + sphere center)
        StaticInstanceSurface surface;
        std::uint64_t placement_tick = 0;
        PropSurfaceState authored_state; // floor under the live fire below
        bool live_fire = false;          // read the fire simulation every frame
        float maxScale = 1.0f;           // largest model basis length for the cull radius
        std::uint64_t baseMeshHash = 0;  // fnv64(meshPath) — resolve memo / group key seed
        std::uint32_t pathIndex = 0;     // index into m_propMeshPaths (stable storage)
        std::uint32_t materialId = 0;
        //  impostors: classified ONCE at cache build (not per-frame string search). 1 = this prop
        // is a tree part replaced by the LOD3 impostor; impostorLeaf = the per-tree representative.
        std::uint32_t materialPathIndex = 0;
        std::size_t variant = 0;
        const Canopy* canopy = nullptr; // Owned by m_canopies for the lifetime of the cache.
        const std::optional<MeshLodChain>* lodChain = nullptr;
        mutable int previousLod = -1;
        mutable LodFade fade{};
        std::size_t heldSlot = SIZE_MAX;
        bool authoredTree = false;
        bool impostorTree = false;
        bool impostorLeaf = false;
        bool leafPart = false;        // a leaf mesh, before one is chosen to represent its tree
        bool terrainAnchored = false; // procedural rocks/shrubs retain their generated support
        bool bush = false;            // changes its mesh by kBushLodDistance
        // Index into m_anchorChunks for terrain-anchored props, resolved at cache build.
        std::uint32_t anchorSlot = std::numeric_limits<std::uint32_t>::max();
        StaticPropRegionKey region{};
        // Draw-time memo of the support answer for the slot generation it was
        // evaluated at (0 = never); it never changes what the prop is.
        mutable std::uint32_t supportGeneration = 0;
        mutable bool supportRemoved = false;
    };
    std::vector<std::shared_ptr<const Canopy>> m_canopies;
    std::vector<std::array<std::string, 3>> m_canopyPaths;
    // Keys that name one canopy (CanopyVariantPrefix) -> its variant and role.
    std::unordered_map<std::string, std::pair<std::size_t, std::size_t>> m_canopyVariantKeys;
    LodChoice
    prop_level(const CachedStaticProp& prop, float distance, bool atlas, const LodView& view) const;
    // Slots are stable while a prop is cached. A vacated slot holds a default prop
    // (null entity) until reused, so a streamed cell never renumbers its neighbours.
    std::vector<CachedStaticProp> m_staticPropCache;
    std::vector<std::size_t> m_staticPropFreeSlots;
    std::unordered_map<entt::entity, std::size_t> m_staticPropSlots;
    std::vector<glm::mat4> m_previousModels;
    std::vector<HeldItemDraw> m_heldMain;
    std::vector<HeldItemDraw> m_heldShadows;
    HeldItemStats m_heldStats;
    std::size_t m_propGlassDraws = 0;
    std::uint64_t m_propGlassTriangles = 0;
    std::uint64_t m_heldGlassTriangles = 0;
    ModelDetailStats m_glassDetail;
    bool m_heldDirty = true;
    bool m_heldPlanned = false;
    bool m_heldAiming = false;
    const Mesh* held_mesh(const CachedStaticProp& prop, int level) const;
    bool held_visible(const HeldItemDraw& draw, const glm::vec4* planes) const;
    StaticPropRegionIndex m_staticPropIndex;
    std::vector<std::size_t> m_staticPropAllCandidates;
    StaticPropSpatialIndex::Work m_staticPropWork{};
    bool m_staticPropIndexValid = false;
    // Mesh arrivals change resolved bounds, so the index records their generation.
    std::uint64_t m_staticPropIndexGeneration = 0;
    // Compare bits so a repeated unknown (NaN) atlas bound does not rebuild every frame.
    std::array<std::uint32_t, 4> m_staticPropImpostorBounds{};
    bool m_allLodBounds = false;
    // One streamed-chunk lookup per anchor chunk per frame, shared by every prop in
    // it. Chunks without terrain authority resolve to null and skip the SDF read.
    // References are dropped after the prop loop, so no chunk outlives a frame here.
    struct AnchorChunkSlot {
        glm::ivec3 coords{0};
        std::shared_ptr<const ::Luminumbra::Chunk> chunk;
        bool resolved = false;
        // Identity of the chunk the cached prop answers came from. A weak owner
        // never extends a chunk's lifetime and cannot alias a later allocation.
        std::weak_ptr<const ::Luminumbra::Chunk> supportOwner;
        std::uint32_t supportRevision = 0;
        const float* supportSdf = nullptr;
        std::uint32_t supportGeneration = 1; // never 0, so new props evaluate once
        std::size_t users = 0;               // cached props; an unused slot is recycled
    };
    std::vector<AnchorChunkSlot> m_anchorChunks;
    std::vector<std::uint32_t> m_resolvedAnchorSlots; // capacity reserved at cache build
    std::vector<std::uint32_t> m_freeAnchorSlots;
    std::map<std::tuple<int, int, int>, std::uint32_t> m_anchorSlots;
    // Resident-cache lookup paths per distinct base path, prepared only on cache rebuild.
    std::vector<std::array<std::string, kStaticPropLodCount>> m_propLodPaths;
    std::vector<std::string> m_propMeshPaths; // interned unique mesh paths
    std::unordered_map<std::string, std::uint32_t> m_propPathSlots;
    std::size_t m_staticPropCachePopulation = SIZE_MAX; // invalidation signal
    // Caches every prop, or replaces only `changed` when given.
    void build_static_prop_cache(entt::registry& registry,
                                 const std::vector<entt::entity>* changed,
                                 std::size_t& cached);
    void clear_static_prop_cache();
    void remove_static_prop(std::size_t slot);
    void index_caster_region(StaticPropRegionKey key, bool bushes);
    const Mesh* bush_caster_mesh(const CachedStaticProp& prop) const;
    std::vector<std::size_t> m_fireProps; // cache slots with live fire

    // Reused across frames (avoid per-frame unordered_map / vector reallocation).
    // A group's mesh / drawPath / basePath / material are fixed by its key, so we
    // keep the metadata and only clear the per-frame matrix and surface vectors.
    struct InstanceBatchCached {
        Mesh* mesh = nullptr;
        std::string drawPath;
        std::string basePath;
        std::uint32_t materialId = 0;
        std::vector<glm::mat4> mats;
        std::vector<StaticInstanceSurface> surfaces;
        StaticPropStreamSelection selection;
        bool active = false;    // appeared this frame
        float windStrength = 1; // authored material lane, shared with shadows
        int canopyLevel = 0;
        int residentLevel = 0;
        int fade = 0;
        bool held = false;
    };
    void collect_previous_models(const InstanceBatchCached& batch,
                                 const std::optional<HistoryKey>& prior);
    void count_glass(const InstanceBatchCached& batch);
    std::unordered_map<std::uint64_t, InstanceBatchCached> m_visibleGroups;
    struct ShadowCasterMaterial {
        Rhi::TextureHandle albedo;
        int alpha_test = 0;
        int albedo_layer = -1;
        bool two_sided = false;
        float wind_strength = 0.0f;
        bool operator==(const ShadowCasterMaterial&) const = default;
    };
    static ShadowCasterMaterial classify_shadow_caster(const std::string& basePath,
                                                       const Mesh& mesh,
                                                       float windStrength,
                                                       const ShadowCasterView& view);
    // At most 256 batches and 1,024 selected matrices total; query pops are capped at 8,192 nodes.
    std::unique_ptr<TreeShadowCasterIndex> m_treeCasterIndex;
    struct BushCasters;
    std::unique_ptr<BushCasters> m_bushCasters;
    std::vector<InstanceBatchCached> m_shadowCasterGroups;
    std::size_t m_shadowCasterPreparedVisits = 0;
    std::vector<StaticCasterGroup> m_authoredCasters;
    StaticCasterScratch m_authoredCasterScratch;
    std::vector<glm::mat4> m_litCasters; // Scratch for one group in one view of a light.
    std::vector<glm::vec3> m_shadowCasterPositions;
    bool static_prop_supported(const RenderContext& ctx, const CachedStaticProp& cp);
    void release_anchor_chunks();
    ShadowCasterWork m_shadowCasterWork;
    struct ResolvedMesh {
        Mesh* first = nullptr;
        std::string second;
        std::uint64_t generation = 0;
        int level = 0;
    };
    using ResolvedStaticProps = std::unordered_map<std::uint64_t, ResolvedMesh>;
    ResolvedStaticProps m_resolveMemo; // persistent
    ResolvedStaticProps::iterator resolve_static_prop_lod(const RenderContext& ctx,
                                                          const GBufferPassInput& input,
                                                          const CachedStaticProp& cp,
                                                          int lod);
    const std::vector<std::size_t>& static_prop_candidates(const RenderContext& ctx,
                                                           const GBufferPassInput& input,
                                                           const glm::vec3& cameraPos,
                                                           const glm::vec4 (&frustum_planes)[6]);
    double m_last_static_prop_cpu_ms = 0.0; // CPU submit cost, last frame
};

} // namespace Luminumbra::Rendering
