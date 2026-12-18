#include "GBufferPass.h"
#include "../Canopy.h"
#include "../DiagnosticDrawTable.h"
#include "../FarTileVisibility.h"
#include "../FarWorldReplay.h"
#include "../GBufferInstanceData.h"
#include "../GBufferTargets.h"
#include "DebugViewPass.h"
#include "ShadowPass.h"
#include "StaticDrawPass.h"
#include "core/Profiler.h"
#include "rendering/AttributedGl.h"
#include "rendering/PerfLeverEnvironment.h"
#include <luminumbra/rendering/StaticScene.h>
#include <stdexcept>

#include "../FarLodSystem.h"
#include "../FarWorldRenderer.h"
#include "../PassShaderLayouts.h"      // enumerable ExpectedLayout registry
#include "../RenderResourceRegistry.h" // /: registry-owned G-buffer
#include "../TerrainAnchor.h"
#include "../TreeLod.h" // tree rendering: per-instance distance LOD mesh selection (render-only)
#include "PassGlHelpers.h"
#include "core/IsolationConfig.h" // ctx.isolation->renders(...) needs the full type
#include "core/Log.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/core/IntegerPrimitives.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/world/Chunk.h"
#include "player/BodyView.h"
#include "rendering/Camera.h"
#include "rendering/Mesh.h"
#include "rendering/Shader.h"

#include <cmath> // std::sin/std::floor for the render-only per-instance tint hash
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono> // CPU submit cost of the static-prop pass
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <exception>
#include <filesystem>
#include <limits>
#include <mutex>
#include <numeric>
#include <string>
#include <system_error>
#include <tuple>
#include <unordered_set>
#include <utility> // std::pair for the LOD-resolve helper return

#include "luminumbra_common/animation/AnimationRuntime.h"

namespace Luminumbra::Rendering {

// Render-only point BVH. Keys must describe content, independently of insertion order.
// Equal keys describe interchangeable instances. No GL or registry access in queries.
class TreeShadowCasterIndex {
public:
    struct Item {
        std::array<float, 2> position{};
        std::size_t key = 0;
        std::size_t prop = 0;
    };
    void Build(std::vector<Item> items) {
        if (items.size() > m_nodes.max_size() / 2)
            throw std::length_error("Tree caster index too large");
        TreeShadowCasterIndex replacement;
        replacement.m_items = std::move(items);
        if (!replacement.m_items.empty())
            replacement.BuildNode(0, replacement.m_items.size());
        m_items.swap(replacement.m_items);
        m_nodes.swap(replacement.m_nodes);
    }

    // Every popped node, including internal nodes and rejected leaves, consumes one
    // work unit. At most budget nodes are popped and at most 2*budget+1 entries are
    // pushed; the frontier holds at most budget+1 entries, regardless of population.
    // Nodes sort by horizontal distance lower bound then minimum content key. Leaves
    // therefore reach the visitor in exact distance/key order, even at a work cutoff.
    template<class Visitor>
    std::size_t Visit(const std::array<float, 2>& camera,
                      float distance,
                      std::size_t budget,
                      Visitor&& visitor) {
        m_frontier.clear();
        if (m_nodes.empty() || !std::isfinite(camera[0]) || !std::isfinite(camera[1]) ||
            !std::isfinite(distance) || distance < 0 || budget == 0)
            return 0;
        const double limit = double{distance} * distance;
        const auto enqueue = [&](std::size_t node) {
            const auto& bounds = m_nodes[node];
            double squared = 0;
            for (std::size_t axis = 0; axis < 2; ++axis) {
                const double delta = std::max({0.0,
                                               bounds.low[axis] - camera[axis],
                                               double{camera[axis]} - bounds.high[axis]});
                squared += delta * delta;
            }
            if (squared <= limit) {
                m_frontier.push_back({squared, bounds.key, node});
                std::push_heap(m_frontier.begin(), m_frontier.end(), Later);
            }
        };
        enqueue(0);
        std::size_t visits = 0;
        while (!m_frontier.empty() && visits < budget) {
            std::pop_heap(m_frontier.begin(), m_frontier.end(), Later);
            const auto entry = m_frontier.back();
            m_frontier.pop_back();
            ++visits;
            const auto& node = m_nodes[entry.node];
            if (node.end - node.begin == 1) {
                if (!visitor(m_items[node.begin].prop))
                    break;
            } else {
                enqueue(node.left);
                enqueue(node.right);
            }
        }
        return visits;
    }

private:
    struct Node {
        std::array<double, 2> low{INFINITY, INFINITY};
        std::array<double, 2> high{-INFINITY, -INFINITY};
        std::size_t key = std::numeric_limits<std::size_t>::max();
        std::size_t begin = 0, end = 0, left = 0, right = 0;
    };
    struct Entry {
        double squared = 0;
        std::size_t key = 0, node = 0;
    };
    static bool Later(const Entry& a, const Entry& b) {
        return a.squared != b.squared ? a.squared > b.squared : a.key > b.key;
    }
    std::size_t BuildNode(std::size_t begin, std::size_t end) {
        const auto index = m_nodes.size();
        m_nodes.push_back({});
        m_nodes[index].begin = begin;
        m_nodes[index].end = end;
        for (std::size_t i = begin; i < end; ++i) {
            const auto& item = m_items[i];
            m_nodes[index].key = std::min(m_nodes[index].key, item.key);
            for (std::size_t axis = 0; axis < 2; ++axis) {
                m_nodes[index].low[axis] =
                    std::min(m_nodes[index].low[axis], double{item.position[axis]});
                m_nodes[index].high[axis] =
                    std::max(m_nodes[index].high[axis], double{item.position[axis]});
            }
        }
        if (end - begin > 1) {
            const auto& node = m_nodes[index];
            const std::size_t axis =
                node.high[0] - node.low[0] >= node.high[1] - node.low[1] ? 0 : 1;
            const auto middle = begin + (end - begin) / 2;
            std::nth_element(m_items.begin() + static_cast<std::ptrdiff_t>(begin),
                             m_items.begin() + static_cast<std::ptrdiff_t>(middle),
                             m_items.begin() + static_cast<std::ptrdiff_t>(end),
                             [axis](const Item& a, const Item& b) {
                                 return a.position[axis] != b.position[axis]
                                            ? a.position[axis] < b.position[axis]
                                            : a.key < b.key;
                             });
            const auto left = BuildNode(begin, middle);
            const auto right = BuildNode(middle, end);
            m_nodes[index].left = left;
            m_nodes[index].right = right;
        }
        return index;
    }
    std::vector<Item> m_items;
    std::vector<Node> m_nodes;
    std::vector<Entry> m_frontier;
};

// capacity of the shared per-(mesh,material) instance-matrix VBO. The draw
// path clamps uploads + draw counts to this so a group larger than capacity can
// never run glBufferSubData past the buffer end (GL_INVALID_VALUE -> garbage /
// dropped instances). Must exceed the largest single instance group.
//
// the old 16384 cap SILENTLY CLAMPED below the dense forest's
// per-group visible count (~28k tree parts / ~40k bushes -> dropped props on the
// budget-dense pose). Sized to cover the full scattered set in a single group
// (worst case ~84k); the GPU-driven path replaces this with a
// per-instance SSBO sized for the total set + growth.
static constexpr GLsizei kStaticInstanceCapacity = 131072;

GBufferPass::ShadowCasterMaterial
GBufferPass::classify_shadow_caster(const InstanceBatchCached& batch,
                                    const ShadowCasterView& view) {
    const auto* texture = view.static_model_tex ? view.static_model_tex(batch.basePath) : nullptr;
    if (texture && view.static_model_texture_array != 0) {
        return {.alpha_test = texture->alphaTest ? 3 : 0,
                .albedo_layer = texture->albedoLayer,
                .two_sided = texture->doubleSided,
                .wind_strength = batch.windStrength};
    }
    // Match geometry_pass_static_meshes, including its procedural fallback when no array exists.
    const bool isLeaf = batch.basePath.ends_with("_leaf");
    const bool isBush = batch.basePath.starts_with("procgen://bush_");
    const bool isFarLod = batch.drawPath.find(".lod") != std::string::npos;
    const bool leafCards = isLeaf || (isBush && !isFarLod);
    return {.alpha_test = leafCards ? 2 : 0,
            .albedo_layer = -1,
            .two_sided = leafCards,
            .wind_strength = leafCards ? 0.85f : 0.0f};
}

bool GBufferPass::static_prop_supported(const RenderContext& ctx, const CachedStaticProp& cp) {
    if (cp.anchorSlot < m_anchorChunks.size() && ctx.world_system) {
        AnchorChunkSlot& slot = m_anchorChunks[cp.anchorSlot];
        if (!slot.resolved) {
            slot.resolved = true;
            m_resolvedAnchorSlots.push_back(cp.anchorSlot);
            auto chunk = ctx.world_system->find_streamed_chunk(slot.coords);
            if (chunk && chunk->has_terrain_authority()) {
                slot.chunk = std::move(chunk);
                // Support answers stay valid while the same resident chunk keeps
                // its voxel revision and SDF storage; any change re-evaluates.
                const bool same_owner = !slot.supportOwner.owner_before(slot.chunk) &&
                                        !slot.chunk.owner_before(slot.supportOwner);
                const auto revision = slot.chunk->voxel_revision();
                const float* const sdf = slot.chunk->sdf_data.data();
                if (!same_owner || slot.supportRevision != revision || slot.supportSdf != sdf) {
                    slot.supportOwner = slot.chunk;
                    slot.supportRevision = revision;
                    slot.supportSdf = sdf;
                    slot.supportGeneration =
                        slot.supportGeneration == std::numeric_limits<std::uint32_t>::max()
                            ? 1u
                            : slot.supportGeneration + 1u;
                }
            }
        }
        if (slot.chunk) {
            // At most eight lattice reads per prop per support change, not per frame.
            if (cp.supportGeneration != slot.supportGeneration) {
                cp.supportRemoved = EditedTerrainRemovesAnchor(slot.chunk.get(), cp.position);
                cp.supportGeneration = slot.supportGeneration;
            }
            if (cp.supportRemoved) {
                return false;
            }
        }
    }
    return true;
}

void GBufferPass::release_anchor_chunks() {
    for (const std::uint32_t index : m_resolvedAnchorSlots) {
        m_anchorChunks[index].chunk.reset();
        m_anchorChunks[index].resolved = false;
    }
    m_resolvedAnchorSlots.clear();
}

void GBufferPass::select_body_view(entt::entity owner,
                                   std::shared_ptr<const BodyViewFrame> frame,
                                   BodyPass pass) {
    m_bodyCaster = nullptr;
    m_bodyFrame = std::move(frame);
    m_bodyOwner = owner;
    m_bodyPass = pass;
}

void GBufferPass::prepare_shadow_casters(const RenderContext& ctx,
                                         entt::registry& registry,
                                         bool impostors) {
    prepare_static_props(registry, ctx.frozen_replay);
    m_shadowCasterGroups.clear();
    m_shadowCasterPositions.clear();
    m_shadowCasterPreparedVisits = 0;
    m_bodyCaster = nullptr;
    if (m_bodyFrame && !ctx.frozen_replay && registry.valid(m_bodyOwner) && m_jointPaletteSSBO &&
        m_bodyShader) {
        const auto* info = registry.try_get<Components::SkinnedMeshComponent>(m_bodyOwner);
        const auto* mesh = info ? cached_mesh(info->meshPath, true) : nullptr;
        if (mesh &&
            !PlanBodyDraw(*m_bodyFrame, BodyPass::Shadow, mesh->jointCount, mesh->indexCount)
                 .palette.empty() &&
            m_bodyFrame->palette.size() * sizeof(float) <= m_jointPaletteSSBOCapacityBytes) {
            if (m_bodyShader->IsValid())
                m_bodyCaster = mesh;
        }
    }
    if (!ctx.camera || ctx.frozen_replay)
        return;
    const auto& camera = ctx.camera->Position;
    std::size_t selected = 0;
    m_shadowCasterPreparedVisits = m_treeCasterIndex->Visit(
        {camera.x, camera.z},
        kTreeCasterMaxDistance,
        kTreeCasterCandidateBudget,
        [&](std::size_t index) {
            const auto& cp = m_staticPropCache[index];
            if (!static_prop_supported(ctx, cp))
                return true;
            const auto& basePath = m_propMeshPaths[cp.pathIndex];
            // Atlas billboards have no caster mesh; use mesh LOD2 for that band,
            // as the camera's mesh fallback does. Other procedural trees clamp to LOD2.
            const int lod =
                std::min(2, tree_level(cp, glm::length(cp.position - camera), impostors));
            // Match the camera's resident fallback chain, then try the closest resident
            // LOD (lower detail index wins ties). Never request or load a missing mesh.
            Mesh* mesh = nullptr;
            const std::string* drawPath = nullptr;
            const auto probe = [&](int level) {
                if (mesh)
                    return;
                const auto& path = m_propLodPaths[cp.pathIndex][static_cast<std::size_t>(level)];
                const auto found = m_meshCache.find(path);
                if (found != m_meshCache.end() && found->second) {
                    mesh = found->second.get();
                    drawPath = &path;
                }
            };
            probe(lod);
            if (cp.authoredTree) {
                for (int level = lod - 1; level >= 0; --level)
                    probe(level);
            } else {
                probe(0);
            }
            for (int offset = 1; offset < kTreeLodCount; ++offset) {
                if (lod - offset >= 0)
                    probe(lod - offset);
                if (lod + offset < kTreeLodCount)
                    probe(lod + offset);
            }
            if (!mesh || !drawPath ||
                mesh->indexCount > static_cast<std::uint32_t>(std::numeric_limits<GLsizei>::max()))
                return true;
            auto batch = std::find_if(
                m_shadowCasterGroups.begin(), m_shadowCasterGroups.end(), [&](const auto& group) {
                    return group.mesh == mesh && group.basePath == basePath &&
                           group.materialId == cp.materialId;
                });
            if (batch == m_shadowCasterGroups.end()) {
                // Stop at the first new group over the draw cap: retained instances
                // remain a distance-ordered prefix, rather than admitting later trees.
                if (m_shadowCasterGroups.size() == kTreeCasterGroupBudget)
                    return false;
                m_shadowCasterGroups.push_back({.mesh = mesh,
                                                .drawPath = *drawPath,
                                                .basePath = basePath,
                                                .materialId = cp.materialId,
                                                .mats = {},
                                                .tints = {},
                                                .selection = {},
                                                .active = true});
                batch = std::prev(m_shadowCasterGroups.end());
                if (m_canopy && cp.authoredTree)
                    batch->windStrength = m_canopy->windStrength;
            }
            batch->mats.push_back(cp.model);
            m_shadowCasterPositions.push_back(cp.position);
            return ++selected < kTreeCasterInstanceBudget / kTreeCasterCascades;
        });
    release_anchor_chunks();
}

void GBufferPass::draw_shadow_casters(Shader& caster, const ShadowCasterView& view) {
    m_shadowCasterWork = {};
    if (view.cascade < 0 || view.cascade >= kTreeCasterCascades || !caster.IsValid() ||
        m_instanceMatrixVBO == 0)
        return;
    constexpr std::size_t kCascadeInstanceBudget = kTreeCasterInstanceBudget / kTreeCasterCascades;
    static_assert(kCascadeInstanceBudget <= static_cast<std::size_t>(kStaticInstanceCapacity));
    static_assert(kCascadeInstanceBudget <=
                  static_cast<std::size_t>(std::numeric_limits<GLsizeiptr>::max()) /
                      sizeof(glm::mat4));
    caster.setFloat("u_time", view.time_seconds);
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D_ARRAY, view.static_model_texture_array);
    m_shadowCasterWork.candidate_visits = m_shadowCasterPreparedVisits;
    for (const auto& batchValue : m_shadowCasterGroups) {
        const auto* batch = &batchValue;
        const auto material = classify_shadow_caster(*batch, view);
        caster.setInt("u_alphaTest", material.alpha_test);
        caster.setInt("u_albedoLayer", material.albedo_layer);
        caster.setFloat("u_windStrength", material.wind_strength);
        if (material.two_sided)
            glDisable(GL_CULL_FACE);
        else
            glEnable(GL_CULL_FACE);
        glCullFace(GL_FRONT);
        glBindVertexArray(batch->mesh->vao);
        glBindBuffer(GL_ARRAY_BUFFER, m_instanceMatrixVBO);
        glBufferSubData(GL_ARRAY_BUFFER,
                        0,
                        static_cast<GLsizeiptr>(batch->mats.size() * sizeof(glm::mat4)),
                        batch->mats.data());
        for (GLuint column = 0; column < 4; ++column) {
            glEnableVertexAttribArray(3 + column);
            glVertexAttribPointer(3 + column,
                                  4,
                                  GL_FLOAT,
                                  GL_FALSE,
                                  sizeof(glm::mat4),
                                  reinterpret_cast<void*>(sizeof(glm::vec4) * column));
            glVertexAttribDivisor(3 + column, 1);
        }
        AttributedGl::Submit(glDrawElementsInstanced,
                             GLenum{GL_TRIANGLES},
                             static_cast<GLsizei>(batch->mesh->indexCount),
                             GLenum{GL_UNSIGNED_INT},
                             nullptr,
                             static_cast<GLsizei>(batch->mats.size()));
        m_shadowCasterWork.submitted_instances += batch->mats.size();
    }
    glBindVertexArray(0);
    // ShadowPass restores its known caller enable state after this callback.
    glEnable(GL_CULL_FACE);
}

namespace {
// Registry-owned signal state survives either registry/pass destruction order.
// No per-frame transform scan and no callback into a destroyed pass is needed.
struct StaticPropCacheEvents {
    std::uint64_t revision = 1;
    bool connected = false;
    static void Changed(entt::registry& registry, entt::entity) {
        ++registry.ctx().get<std::shared_ptr<StaticPropCacheEvents>>()->revision;
    }
    static void TransformChanged(entt::registry& registry, entt::entity entity) {
        if (registry.all_of<Components::StaticMeshComponent>(entity))
            Changed(registry, entity);
    }
};

// Registry-owned signal targets outlive the pass and contain only weak observers.
// Each queue holds at most one record per changed entity between preparations.
struct MeshInventoryChanges {
    std::vector<entt::entity> entities;
    std::unordered_set<entt::entity> queued;
    void add(entt::entity entity) {
        if (queued.insert(entity).second)
            entities.push_back(entity);
    }
};
struct MeshInventoryEvents {
    std::vector<std::weak_ptr<MeshInventoryChanges>> observers;
    static void Changed(entt::registry& registry, entt::entity entity) {
        auto& subscribers = registry.ctx().get<std::shared_ptr<MeshInventoryEvents>>()->observers;
        for (std::size_t index = 0; index < subscribers.size();) {
            if (auto observer = subscribers[index].lock()) {
                observer->add(entity);
                ++index;
            } else {
                subscribers[index] = subscribers.back();
                subscribers.pop_back();
            }
        }
    }
};
struct MeshReadTask {
    std::string path;
    bool skinned = false;
    bool started = false; // owner-thread only
    std::unique_ptr<MeshPayload> payload;
    std::exception_ptr failure;
    std::mutex mutex;
    std::condition_variable completion;
    std::atomic<bool> ready{false};

    static void Run(void* state) {
        auto& task = *static_cast<MeshReadTask*>(state);
        try {
            task.payload = task.skinned ? MeshLoader::ReadSkinned(task.path)
                                        : MeshLoader::Read(task.path, true);
        } catch (...) {
            task.failure = std::current_exception();
        }
        {
            const std::lock_guard lock(task.mutex);
            task.ready.store(true, std::memory_order_release);
        }
        task.completion.notify_all();
    }
    void wait() {
        std::unique_lock lock(mutex);
        completion.wait(lock, [this] { return ready.load(std::memory_order_acquire); });
    }
};
} // namespace

struct GBufferPass::MeshPreparation {
    struct Pending {
        std::string key;
        bool skinned;
        std::string path;
        std::shared_ptr<MeshReadTask> task;
    };
    JobSystem* jobs = nullptr;
    std::weak_ptr<MeshInventoryEvents> inventory;
    std::shared_ptr<MeshInventoryChanges> changes;
    // One metadata entry per distinct requested asset/LOD. Only the head can
    // own a CPU payload or a dispatched job, bounding decoded backlog to one.
    std::deque<Pending> pending;
    std::uint64_t generation = 1;
    std::weak_ptr<StaticPropCacheEvents> staticProps;
    std::uint64_t staticPropsRevision = 0;
    FarTileVisibility::Roots roots;
};

GBufferPass::GBufferPass()
    : m_mesh_preparation(std::make_unique<MeshPreparation>())
    , m_treeCasterIndex(std::make_unique<TreeShadowCasterIndex>()) {}

GBufferPass::~GBufferPass() = default;

FarWorldSelection GBufferPass::SelectFarWorldRenderer(FarWorldSelection selection) const {
    if (selection.effective == FarWorldMode::Ladder) {
        for (const auto* shader : {m_geometry_ladder_shader.get(),
                                   m_instanced_static_mesh_ladder_shader.get(),
                                   m_skinned_mesh_ladder_shader.get()}) {
            // IsValid means nonzero and successfully linked/adopted by Shader.
            if (!shader || !shader->IsValid()) {
                selection.effective = FarWorldMode::Legacy;
                selection.refusal = FarWorldRefusal::ShaderProgramUnavailable;
                break;
            }
        }
    }
    return selection;
}

namespace {
bool UseDrawProgram(const Shader* shader, GBufferDrawStats& stats) {
    if (!shader || !shader->IsValid()) {
        stats.refusal = FarWorldRefusal::ShaderProgramUnavailable;
        ++stats.invalid_program_refusals;
        return false;
    }
    shader->use();
    return true;
}

// Queued impostor geometry is unsupported even when its program prevents submission.
// An unavailable base stays the refused program, so it records no second draw.
Shader* RefusedImpostorProgram(Shader* base, GBufferDiagnosticCapture* capture) {
    if (!capture) {
        return base;
    }
    capture->unsupported("tree_impostor_fragment_output_unavailable", 3);
    if (base && base->IsValid()) {
        return capture->variant(base, false, {}, true);
    }
    return base;
}

// Uniforms written for every static-prop batch. Order matches the name table.
enum StaticBatchUniform : std::size_t {
    kBatchMaterialId,
    kBatchAlbedoLayer,
    kBatchNormalLayer,
    kBatchAlphaTest,
    kBatchNormalsBound,
    kBatchSurfaceLayer,
    kBatchDoubleSided,
    kBatchMetallicFactor,
    kBatchWindStrength,
    kBatchForceFlat,
    kBatchLeafSurface,
};
constexpr std::array<const char*, kStaticBatchUniformCount> kStaticBatchUniformNames{
    "u_materialId",
    "u_skinnedAlbedoLayer",
    "u_skinnedNormalLayer",
    "u_alphaTest",
    "u_staticNormalsBound",
    "u_staticSurfaceLayer",
    "u_staticDoubleSided",
    "u_staticMetallicFactor",
    "u_windStrength",
    "u_forceFlat",
    "u_leafSurface",
};
static_assert(kBatchLeafSurface + 1 == kStaticBatchUniformNames.size());

// Uniforms written for every skinned creature draw. Order matches the name table.
enum SkinnedDrawUniform : std::size_t {
    kSkinnedModel,
    kSkinnedMaterialId,
    kSkinnedAlbedoTint,
};
constexpr std::array<const char*, kSkinnedDrawUniformCount> kSkinnedDrawUniformNames{
    "model",
    "u_materialId",
    "u_albedo_tint",
};
static_assert(kSkinnedAlbedoTint + 1 == kSkinnedDrawUniformNames.size());

// Resolves the uniform locations of the program that will draw. glGetUniformLocation
// runs only when the Shader object, program name or program generation changes.
template<std::size_t Count>
const std::array<std::int32_t, Count>&
ResolveUniformLocations(PassUniformLocations<Count>& cache,
                        const Shader& shader,
                        const std::array<const char*, Count>& names) {
    const GLuint program = shader.Id();
    return cache.Get(&shader, program, shader.ProgramGeneration(), [&](std::size_t index) {
        return static_cast<std::int32_t>(glGetUniformLocation(program, names[index]));
    });
}
} // namespace

void GBufferPass::bind_canopy(std::shared_ptr<const Canopy> tree) {
    // Install the same in-memory snapshots used for qualification under the
    // existing placement/material keys. Do this before any residency requests.
    for (std::size_t role = 0; role < Canopy::roles.size(); ++role) {
        for (std::size_t level = 0; level < tree->meshes.size(); ++level) {
            auto mesh = MeshLoader::Adopt(tree->meshes[level][role]);
            if (!mesh)
                throw std::runtime_error("cannot upload canopy mesh");
            register_cached_mesh(LodMeshPath(Canopy::Key(role), static_cast<int>(level)),
                                 std::move(mesh));
        }
    }
    m_canopy = std::move(tree);
    m_staticPropCachePopulation = SIZE_MAX;
}

int GBufferPass::tree_level(const CachedStaticProp& prop, float distance, bool atlas) const {
    if (prop.authoredTree && m_canopy)
        return m_canopy->select(distance, prop.maxScale, atlas);
    return SelectTreeLod(distance,
                         prop.authoredTree ? AuthoredTreeLodConfig(atlas) : TreeLodConfig{});
}

CanopySource GBufferPass::canopy_source(const glm::vec3& camera, bool atlas) const {
    CanopySource result;
    if (!m_canopy)
        return result;
    // One listener-local loop. Reuse the bounded, content-ordered tree index,
    // independent of visibility and changes to the current mesh batches.
    m_treeCasterIndex->Visit(
        {camera.x, camera.z}, 128.f, kTreeCasterCandidateBudget, [&](std::size_t index) {
            const auto& cp = m_staticPropCache[index];
            if (!cp.authoredTree || !cp.impostorLeaf)
                return true;
            const auto site = Core::Fnv1a64(&cp.model, sizeof(cp.model), 0x43414e4f505901ULL);
            result = m_canopy->source(
                site, cp.position, glm::length(camera - cp.position), atlas, cp.maxScale);
            return false;
        });
    return result;
}

void GBufferPass::register_cached_mesh(const std::string& key, std::unique_ptr<Mesh> mesh) {
    if (mesh) {
        m_meshCache[key] = std::move(mesh);
        ++m_mesh_preparation->generation;
        m_staticPropIndexValid = false;
        m_resolveMemo.clear();
        m_visibleGroups.clear();
        m_shadowCasterGroups.clear();
        m_shadowCasterPositions.clear();
        m_shadowCasterPreparedVisits = 0;
    }
}
bool GBufferPass::has_cached_mesh(const std::string& key) const {
    return m_meshCache.find(key) != m_meshCache.end();
}

const Mesh* GBufferPass::cached_mesh(const std::string& key, bool skinned) const {
    const auto& cache = skinned ? m_skinnedMeshCache : m_meshCache;
    const auto found = cache.find(key);
    return found == cache.end() ? nullptr : found->second.get();
}

void GBufferPass::attach_mesh_jobs(JobSystem* jobs) {
    m_mesh_preparation->jobs = jobs;
}

void GBufferPass::request_mesh(const std::string& key,
                               bool skinned,
                               const std::filesystem::path& root_path) {
    auto& cache = skinned ? m_skinnedMeshCache : m_meshCache;
    if (cache.contains(key))
        return;
    auto& preparation = *m_mesh_preparation;
    preparation.pending.push_back({key, skinned, (root_path / key).string(), {}});
    cache.emplace(key, nullptr);
}

Mesh* GBufferPass::lookup_mesh(const std::string& key,
                               bool skinned,
                               bool frozen,
                               const std::filesystem::path& root_path) {
    auto& cache = skinned ? m_skinnedMeshCache : m_meshCache;
    const auto found = cache.find(key);
    if (found != cache.end())
        return found->second.get();
    if (frozen)
        throw std::logic_error(skinned ? "Replay cannot change skinned residency"
                                       : "Replay cannot change mesh residency");
    // Dynamic arrivals can request metadata, but drawing never reads or uploads.
    request_mesh(key, skinned, root_path);
    return nullptr;
}

GBufferPass::MeshPreparationStats
GBufferPass::prepare_meshes(entt::registry& registry,
                            const std::filesystem::path& root_path,
                            UploadPresentation presentation) {
    auto& preparation = *m_mesh_preparation;
    using Inventory = std::shared_ptr<MeshInventoryEvents>;
    auto* inventory = registry.ctx().find<Inventory>();
    if (!inventory) {
        inventory = &registry.ctx().emplace<Inventory>(std::make_shared<MeshInventoryEvents>());
        // Free signal targets use registry-owned state, never a pass/worker pointer.
        registry.on_construct<Components::StaticMeshComponent>()
            .connect<&MeshInventoryEvents::Changed>();
        registry.on_update<Components::StaticMeshComponent>()
            .connect<&MeshInventoryEvents::Changed>();
        registry.on_construct<Components::SkinnedMeshComponent>()
            .connect<&MeshInventoryEvents::Changed>();
        registry.on_update<Components::SkinnedMeshComponent>()
            .connect<&MeshInventoryEvents::Changed>();
    }
    if (preparation.inventory.lock() != *inventory) {
        preparation.changes = std::make_shared<MeshInventoryChanges>();
        preparation.inventory = *inventory;
        auto& observers = (*inventory)->observers;
        std::erase_if(observers, [](const auto& observer) { return observer.expired(); });
        observers.push_back(preparation.changes);
        // Initial entry inventory only. Later preparations visit changed entities.
        for (auto entity : registry.view<const Components::StaticMeshComponent>())
            preparation.changes->add(entity);
        for (auto entity : registry.view<const Components::SkinnedMeshComponent>())
            preparation.changes->add(entity);
    }
    const auto inventory_visits = preparation.changes->entities.size();
    for (auto entity : preparation.changes->entities) {
        if (!registry.valid(entity))
            continue;
        if (const auto* mesh = registry.try_get<Components::StaticMeshComponent>(entity)) {
            for (int lod = 0; lod < kTreeLodCount; ++lod)
                request_mesh(LodMeshPath(mesh->meshPath, lod), false, root_path);
        }
        if (const auto* mesh = registry.try_get<Components::SkinnedMeshComponent>(entity))
            request_mesh(mesh->meshPath, true, root_path);
    }
    preparation.changes->entities.clear();
    preparation.changes->queued.clear();
    UploadBudget budget(kMeshUploadLimits);
    const auto started = std::chrono::steady_clock::now();
    const auto elapsed = [&] {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started)
            .count();
    };
    // At most two attempts/frame, including absent or malformed assets. The
    // shared upload policy admits one indivisible oversized payload for progress.
    for (std::size_t attempt = 0; attempt < kMeshUploadLimits.count && !preparation.pending.empty();
         ++attempt) {
        auto& pending = preparation.pending.front();
        // A runtime registration may satisfy an earlier request while its CPU
        // job is queued. Discard only our ownership; the worker owns its task.
        if (cached_mesh(pending.key, pending.skinned)) {
            if (pending.task && pending.task->started) {
                if (presentation == UploadPresentation::Settled)
                    pending.task->wait();
                if (!pending.task->ready.load(std::memory_order_acquire))
                    break;
            }
            if (!budget.admits(0, elapsed()))
                break;
            budget.charge(0, true);
            preparation.pending.pop_front();
            continue;
        }
        if (!pending.task) {
            pending.task = std::make_shared<MeshReadTask>();
            pending.task->path = pending.path;
            pending.task->skinned = pending.skinned;
        }
        auto& task = *pending.task;
        if (!task.started) {
            if (preparation.jobs) {
                // Bound admission into the shared Normal lane. Rejection retries
                // next frame; explicit settled preparation can prepare inline.
                task.started = preparation.jobs->try_dispatch(&MeshReadTask::Run, pending.task, 64);
            }
            if (!task.started &&
                (!preparation.jobs || presentation == UploadPresentation::Settled)) {
                task.started = true;
                MeshReadTask::Run(&task);
            }
        }
        if (presentation == UploadPresentation::Settled && task.started)
            task.wait();
        if (!task.ready.load(std::memory_order_acquire))
            break;
        if (task.failure)
            std::rethrow_exception(task.failure);
        const auto bytes = task.payload ? task.payload->upload_bytes() : 0;
        if (!budget.admits(bytes, elapsed()))
            break;
        auto& cache = pending.skinned ? m_skinnedMeshCache : m_meshCache;
        auto& resident = cache.at(pending.key);
        // Runtime registration wins over a previously queued file candidate.
        if (!resident && task.payload) {
            resident = MeshLoader::Adopt(*task.payload);
            if (resident)
                ++preparation.generation;
        }
        budget.charge(bytes, true); // resolved absence is completed work too
        preparation.pending.pop_front();
    }
    return {.work = budget.finish(elapsed()),
            .pending = preparation.pending.size(),
            .inventory_visits = inventory_visits};
}

void GBufferPass::init_geometry_shader(const std::filesystem::path& root_path) {
    m_geometry_shader =
        std::make_unique<Shader>((root_path / "res/shaders/g_buffer.vert").string().c_str(),
                                 (root_path / "res/shaders/g_buffer.frag").string().c_str());
    std::vector<std::string> ladder_defines{"LUMINUMBRA_FAR_WORLD_LADDER 1"};
    if (!PerformanceLevers().Enabled(PerfLever::FarUniformDraws) &&
        PerformanceLevers().Enabled(PerfLever::FarFlatRecords))
        ladder_defines.emplace_back("LUMIN_FAR_FLAT_RECORDS 1");
    m_geometry_ladder_shader =
        std::make_unique<Shader>((root_path / "res/shaders/g_buffer.vert").string().c_str(),
                                 (root_path / "res/shaders/g_buffer.frag").string().c_str(),
                                 std::vector<std::string>{},
                                 std::move(ladder_defines));
    m_geometry_far_uniforms.Cache(*m_geometry_shader);
    m_geometry_ladder_uniforms.Cache(*m_geometry_ladder_shader);
    if (m_geometry_ladder_shader->IsValid()) {
        if (const ExpectedLayout* layout = FindPassExpectedLayout("gbuffer_geometry");
            layout && !m_geometry_ladder_shader->ValidateLayout(*layout)) {
            m_geometry_ladder_uniforms.Cache(0);
            m_geometry_ladder_shader.reset();
        }
    }
    // validate g_buffer.frag's sampler bindings against the registry.
    if (m_geometry_shader && m_geometry_shader->IsValid()) {
        if (const ExpectedLayout* layout = FindPassExpectedLayout("gbuffer_geometry");
            layout && !m_geometry_shader->ValidateLayout(*layout)) {
            m_geometry_far_uniforms.Cache(0);
            m_geometry_shader.reset();
        }
    }
}

void GBufferPass::init_instanced_static_mesh(const std::filesystem::path& root_path) {
    m_static_batch_locations.Reset();
    std::string instanced_vert_path = (root_path / "res/shaders/instanced_mesh.vert").string();
    std::string gbuffer_frag_path = (root_path / "res/shaders/g_buffer.frag").string();
    m_instanced_static_mesh_shader =
        std::make_unique<Shader>(instanced_vert_path.c_str(), gbuffer_frag_path.c_str());
    m_instanced_static_mesh_ladder_shader =
        std::make_unique<Shader>((root_path / "res/shaders/instanced_mesh.vert").string().c_str(),
                                 (root_path / "res/shaders/g_buffer.frag").string().c_str(),
                                 std::vector<std::string>{},
                                 std::vector<std::string>{"LUMINUMBRA_FAR_WORLD_LADDER 1"});
    m_static_far_uniforms.Cache(*m_instanced_static_mesh_shader);
    m_static_ladder_uniforms.Cache(*m_instanced_static_mesh_ladder_shader);
    if (m_instanced_static_mesh_ladder_shader->IsValid()) {
        if (const ExpectedLayout* layout = FindPassExpectedLayout("gbuffer_static");
            layout && !m_instanced_static_mesh_ladder_shader->ValidateLayout(*layout)) {
            m_static_ladder_uniforms.Cache(0);
            m_instanced_static_mesh_ladder_shader.reset();
        }
    }
    // Real mesh UVs retain the authored normal-map sampler.
    if (m_instanced_static_mesh_shader && m_instanced_static_mesh_shader->IsValid()) {
        if (const ExpectedLayout* layout = FindPassExpectedLayout("gbuffer_static");
            layout && !m_instanced_static_mesh_shader->ValidateLayout(*layout)) {
            m_static_far_uniforms.Cache(0);
            m_instanced_static_mesh_shader.reset();
        }
    }
    glGenBuffers(1, &m_instanceMatrixVBO);

    glBindBuffer(GL_ARRAY_BUFFER, m_instanceMatrixVBO);
    PassGl::label_gl_object(GL_BUFFER, m_instanceMatrixVBO, "static_mesh.instance_matrices");
    // capacity must cover the largest single (mesh, material) instance group
    // after frustum culling; glBufferSubData does NOT resize, so the draw path
    // also clamps to kStaticInstanceCapacity.
    glBufferData(
        GL_ARRAY_BUFFER, kStaticInstanceCapacity * sizeof(glm::mat4), nullptr, GL_DYNAMIC_DRAW);
    // Per-instance albedo tint VBO (vast-forest genetic/seasonal leaf+bark colour variation).
    glGenBuffers(1, &m_instanceTintVBO);

    glBindBuffer(GL_ARRAY_BUFFER, m_instanceTintVBO);
    PassGl::label_gl_object(GL_BUFFER, m_instanceTintVBO, "static_mesh.instance_tints");
    glBufferData(
        GL_ARRAY_BUFFER, kStaticInstanceCapacity * sizeof(glm::vec3), nullptr, GL_DYNAMIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, 0);

    //  far-field tree impostors: a camera-facing billboard (quad corners from gl_VertexID) with a
    // single per-instance vec4 (xyz=tree base pos, w=scale) at location 0, divisor 1. Writes the
    // same G-buffer attachments as g_buffer.frag so impostors light + depth-sort like real tree
    // geometry.
    m_tree_impostor_shader =
        std::make_unique<Shader>((root_path / "res/shaders/tree_impostor.vert").string().c_str(),
                                 (root_path / "res/shaders/tree_impostor.frag").string().c_str());
    if (m_tree_impostor_shader && m_tree_impostor_shader->IsValid()) {
        if (const ExpectedLayout* layout = FindPassExpectedLayout("gbuffer_impostor");
            layout && !m_tree_impostor_shader->ValidateLayout(*layout)) {
            m_tree_impostor_shader.reset();
        }
    }
    glGenBuffers(1, &m_impostorInstanceVBO);
    glBindBuffer(GL_ARRAY_BUFFER, m_impostorInstanceVBO);
    Luminumbra::Rendering::PassGl::label_gl_object(
        GL_BUFFER, m_impostorInstanceVBO, "tree_impostors.instances");
    glBufferData(GL_ARRAY_BUFFER,
                 kStaticInstanceCapacity * sizeof(ImpostorInstance),
                 nullptr,
                 GL_DYNAMIC_DRAW);
    glGenVertexArrays(1, &m_impostorVAO);
    glBindVertexArray(m_impostorVAO);
    Luminumbra::Rendering::PassGl::label_gl_object(
        GL_VERTEX_ARRAY, m_impostorVAO, "tree_impostors.vao");
    glBindBuffer(GL_ARRAY_BUFFER, m_impostorInstanceVBO);
    for (GLuint column = 0; column < 5; ++column) {
        glEnableVertexAttribArray(column);
        glVertexAttribPointer(
            column,
            4,
            GL_FLOAT,
            GL_FALSE,
            sizeof(ImpostorInstance),
            reinterpret_cast<void*>(static_cast<size_t>(column) * sizeof(glm::vec4)));
        glVertexAttribDivisor(column, 1);
    }
    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
}

void GBufferPass::init_skinned_mesh(const std::filesystem::path& root_path, bool body_caster) {
    m_bodyShader.reset();
    if (body_caster) {
        m_bodyShader = std::make_unique<Shader>(
            (root_path / "res/shaders/shadow_map.vert").string().c_str(),
            (root_path / "res/shaders/shadow_map.frag").string().c_str(),
            std::vector<std::string>{},
            std::vector<std::string>{"LUMIN_SHADOW_CASTER 1", "LUMIN_BODY_CASTER 1"});
    }
    m_skinned_draw_locations.Reset();
    std::string skinned_vert_path = (root_path / "res/shaders/skinned_mesh.vert").string();
    std::string gbuffer_frag_path = (root_path / "res/shaders/g_buffer.frag").string();
    m_skinned_mesh_shader =
        std::make_unique<Shader>(skinned_vert_path.c_str(), gbuffer_frag_path.c_str());
    m_skinned_mesh_ladder_shader =
        std::make_unique<Shader>((root_path / "res/shaders/skinned_mesh.vert").string().c_str(),
                                 (root_path / "res/shaders/g_buffer.frag").string().c_str(),
                                 std::vector<std::string>{},
                                 std::vector<std::string>{"LUMINUMBRA_FAR_WORLD_LADDER 1"});
    m_skinned_far_uniforms.Cache(*m_skinned_mesh_shader);
    m_skinned_ladder_uniforms.Cache(*m_skinned_mesh_ladder_shader);
    if (m_skinned_mesh_ladder_shader->IsValid()) {
        if (const ExpectedLayout* layout = FindPassExpectedLayout("gbuffer_skinned");
            layout && !m_skinned_mesh_ladder_shader->ValidateLayout(*layout)) {
            m_skinned_ladder_uniforms.Cache(0);
            m_skinned_mesh_ladder_shader.reset();
        }
    }
    // Shares g_buffer.frag with the chunk geometry program -> same sampler layout.
    if (m_skinned_mesh_shader && m_skinned_mesh_shader->IsValid()) {
        if (const ExpectedLayout* layout = FindPassExpectedLayout("gbuffer_skinned");
            layout && !m_skinned_mesh_shader->ValidateLayout(*layout)) {
            m_skinned_far_uniforms.Cache(0);
            m_skinned_mesh_shader.reset();
        }
    }
    glGenBuffers(1, &m_jointPaletteSSBO);

    // 256 joints (the LMS2 skeleton cap) of column-major mat4.
    m_jointPaletteSSBOCapacityBytes = 256u * sizeof(glm::mat4);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, m_jointPaletteSSBO);
    PassGl::label_gl_object(GL_BUFFER, m_jointPaletteSSBO, "skinned_mesh.joint_palette");
    glBufferData(GL_SHADER_STORAGE_BUFFER,
                 static_cast<GLsizeiptr>(m_jointPaletteSSBOCapacityBytes),
                 nullptr,
                 GL_DYNAMIC_DRAW);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

void GBufferPass::init_gbuffer(RenderResourceRegistry& registry, u32 width, u32 height) {
    CreateGBufferTargets(m_gbuffer, registry, width, height);
}

void GBufferPass::destroy_gbuffer(RenderResourceRegistry& registry) {
    DestroyGBufferTargets(m_gbuffer, registry);
}

void GBufferPass::destroy_instanced_static_mesh() {
    if (m_instanceMatrixVBO) {
        glDeleteBuffers(1, &m_instanceMatrixVBO);
        m_instanceMatrixVBO = 0;
    }
    if (m_instanceTintVBO) {
        glDeleteBuffers(1, &m_instanceTintVBO);
        m_instanceTintVBO = 0;
    }
}

void GBufferPass::destroy_skinned_mesh() {
    m_bodyCaster = nullptr;
    m_bodyFrame.reset();
    if (m_jointPaletteSSBO) {
        glDeleteBuffers(1, &m_jointPaletteSSBO);
        m_jointPaletteSSBO = 0;
    }
    m_jointPaletteSSBOCapacityBytes = 0;
    std::erase_if(m_mesh_preparation->pending, [](const auto& pending) { return pending.skinned; });
    m_mesh_preparation->inventory.reset();
    m_mesh_preparation->changes.reset();
    m_skinnedMeshCache.clear();
}

void GBufferPass::reset_shaders() {
    m_bodyCaster = nullptr;
    m_bodyShader.reset();
    m_authored_pass.reset();
    // Detach the generation observers before destroying their Shader owners.
    m_geometry_far_uniforms.Cache(0);
    m_static_far_uniforms.Cache(0);
    m_skinned_far_uniforms.Cache(0);
    m_geometry_ladder_uniforms.Cache(0);
    m_static_ladder_uniforms.Cache(0);
    m_skinned_ladder_uniforms.Cache(0);
    m_static_batch_locations.Reset();
    m_skinned_draw_locations.Reset();
    m_geometry_shader.reset();
    m_instanced_static_mesh_shader.reset();
    m_skinned_mesh_shader.reset();
    m_geometry_ladder_shader.reset();
    m_instanced_static_mesh_ladder_shader.reset();
    m_skinned_mesh_ladder_shader.reset();
}

GBufferPass::CallerState GBufferPass::CallerState::QueryExternal() {
    return {.cull_enabled = glIsEnabled(GL_CULL_FACE)};
}

GBufferDrawStats GBufferPass::execute_external(const RenderContext& ctx,
                                               entt::registry& registry,
                                               const GBufferPassInput& input) {
    LUMIN_PROFILE_ZONE_N("GL GBufferPass.execute_external");
    PassGl::ScopedDebugMarker group("gbuffer");
    return execute(ctx, registry, input, CallerState::QueryExternal());
}

GBufferDrawStats GBufferPass::execute(const RenderContext& ctx,
                                      entt::registry& registry,
                                      const GBufferPassInput& input,
                                      const CallerState& caller) {
    LUMIN_PROFILE_ZONE_N("GL GBufferPass.execute");
    // Only diagnostic captures save caller state. Ordinary frames retain the
    // normal pass bindings without capture-only driver queries or restore binds.
    const bool diagnostic_capture = GBufferDiagnosticCapture::Current() != nullptr;
    GLint previous_vao = 0, previous_draw_fbo = 0, previous_read_fbo = 0;
    GLuint previous_gbuffer_fbo = 0;
    const GLboolean previous_cull = caller.cull_enabled;
    if (diagnostic_capture) {
        previous_gbuffer_fbo = m_gbuffer.fbo_id;
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &previous_vao);
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previous_draw_fbo);
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previous_read_fbo);
    }
    ReplayRollback restore_gl([=, this]() noexcept {
        if (!diagnostic_capture) {
            return;
        }
        glBindVertexArray(static_cast<GLuint>(previous_vao));
        // Authored submissions can recreate the targets. Restore the caller's
        // logical G-buffer binding rather than its deleted framebuffer name.
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER,
                          previous_gbuffer_fbo != 0 &&
                                  static_cast<GLuint>(previous_draw_fbo) == previous_gbuffer_fbo
                              ? m_gbuffer.fbo_id
                              : static_cast<GLuint>(previous_draw_fbo));
        glBindFramebuffer(GL_READ_FRAMEBUFFER,
                          previous_gbuffer_fbo != 0 &&
                                  static_cast<GLuint>(previous_read_fbo) == previous_gbuffer_fbo
                              ? m_gbuffer.fbo_id
                              : static_cast<GLuint>(previous_read_fbo));
        if (previous_cull) {
            glEnable(GL_CULL_FACE);
        } else {
            glDisable(GL_CULL_FACE);
        }
    });
    // ON already populated persistent mesh caches. Keep reused per-dispatch
    // scratch exactly as ON left it, including when a later stage throws.
    auto restore =
        [this,
         groups = ctx.frozen_replay ? m_visibleGroups : decltype(m_visibleGroups){},
         memo = ctx.frozen_replay ? m_resolveMemo : decltype(m_resolveMemo){},
         impostors = ctx.frozen_replay ? m_impostorInstances : decltype(m_impostorInstances){},
         impostor_selection = ctx.frozen_replay ? m_impostorSelection : StaticPropStreamSelection{},
         replay = ctx.frozen_replay]() mutable noexcept {
            if (replay) {
                m_visibleGroups.swap(groups);
                m_resolveMemo.swap(memo);
                m_impostorInstances.swap(impostors);
                std::swap(m_impostorSelection, impostor_selection);
            }
        };
    ReplayRollback rollback(std::move(restore));
    GBufferDrawStats stats;
    const bool authored = input.authored_draws && !input.authored_draws->draws.empty();
    if (authored) {
        if (!input.authored_view || input.authored_temporal_enabled ||
            ctx.internal_w() != ctx.screen_width || ctx.internal_h() != ctx.screen_height)
            throw std::invalid_argument(
                "Authored static draws require exact view, scale 1 and TAAU disabled");
        if (ctx.frozen_replay && (!m_authored_pass || !m_gbuffer.authored_texture))
            throw std::logic_error("Replay cannot allocate authored resources");
        if (!m_authored_pass)
            m_authored_pass = std::make_unique<StaticDrawPass>(input.root_path);
        if (!m_gbuffer.authored_texture) {
            DestroyGBufferTargets(m_gbuffer, *ctx.registry);
            CreateGBufferTargets(
                m_gbuffer, *ctx.registry, ctx.internal_w(), ctx.internal_h(), true);
        }
    } else if (!ctx.frozen_replay) {
        // Closing the kit browser must release the last snapshot and its GPU resources.
        m_authored_pass.reset();
    }
    const Camera& camera = *ctx.camera;

    glBindFramebuffer(GL_FRAMEBUFFER, m_gbuffer.fbo_id);
    PreserveReplayObject(ReplayObjectKind::Framebuffer, m_gbuffer.fbo_id);
    {
        GLenum buffers[6] = {GL_COLOR_ATTACHMENT0,
                             GL_COLOR_ATTACHMENT1,
                             GL_COLOR_ATTACHMENT2,
                             GL_COLOR_ATTACHMENT3,
                             GL_COLOR_ATTACHMENT4,
                             GL_COLOR_ATTACHMENT5};
        // Plant/decal stages narrow the draw buffers; restore the full set before the clear so
        // attachments 4 (motion) and 5 (authored surface) are cleared and written every frame.
        glDrawBuffers(m_gbuffer.authored_texture ? 6 : 5, buffers);
    }
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_GREATER);
    glDepthMask(GL_TRUE);
    glClearDepth(0.0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    GBufferDiagnosticAttachment diagnostic_attachment(m_gbuffer,
                                                      {ctx.internal_w(), ctx.internal_h()});

    DebugViewPass::SurfaceFrame surface_frame(ctx, m_gbuffer);

    //  isolation/layer mode: skip the draws whose layer bit is cleared so an
    // isolated subsystem reads ALONE against the SkyboxPass backdrop. The gbuffer
    // is ALWAYS cleared first, so suppressing a sub-pass just leaves cleared pixels
    // (depth = far plane); the late additive passes still depth-test correctly and
    // the skybox fills the empty pixels with the backdrop. NOT the deferred
    // clear-before-lighting masking the critique rejected — this only OMITS draws.
    // Default config renders == true for every bit, so this is byte-stable off.
    namespace SH = Luminumbra::Client::ScenarioHarness;
    const SH::IsolationConfig& iso = *ctx.isolation;
    // A filtered deferred producer leaves its pixels unattributed whether or not it
    // has scene content, so isolation never certifies complete coverage.
    if (diagnostic_capture &&
        (!iso.renders(SH::IsolationLayer::Terrain) || !iso.renders(SH::IsolationLayer::Skinned))) {
        GBufferDiagnosticCapture::Current()->unsupported("isolation_filtered_deferred_producer");
    }

    // copy ctx.frustum_planes (a const glm::vec4* pointer) into a local
    // array so the terrain-submit callback (which takes a const glm::vec4(&)[6]
    // array reference) and the per-instance cull loops see a real array. Byte-
    // identical to the frustum_planes[6] that render_frame previously passed by value.
    glm::vec4 fp[6];
    for (int i = 0; i < 6; ++i)
        fp[i] = ctx.frustum_planes[i];

    // Pass 1: Render all the terrain chunks (+ far-LOD region meshes). Static
    // props/structures are part of the solid world, so they follow the Terrain bit.
    if (iso.renders(SH::IsolationLayer::Terrain)) {
        if (input.session_visibility && input.tree_impostor_enabled && ctx.far_world_ladder &&
            PerformanceLevers().Enabled(PerfLever::FarVisibility))
            prepare_static_props(registry, ctx.frozen_replay);
        geometry_pass_chunks(ctx, input, camera, fp, stats);

        // Pass 2: Render all instanced static meshes
        geometry_pass_static_meshes(ctx, input, registry, camera, fp, stats, caller);
        if (authored) {
            DebugViewPass::unsupported_surface();
            // Established above; mesh subpasses only change bindings/culling.
            const StaticDrawPass::CallerState authored_caller{
                .depth = {.function = GL_GREATER, .write_mask = GL_TRUE, .test_enabled = GL_TRUE},
                .draw_framebuffer = m_gbuffer.fbo_id};
            const auto authored_stats = m_authored_pass->Render(
                *input.authored_view, input.authored_draws, m_gbuffer, false, &authored_caller);
            stats.authored_draws += authored_stats.draws;
            stats.authored_indices += authored_stats.indices;
        }
    }

    // Pass 3: non-instanced skinned meshes (CPU-sampled joint
    // palettes from the fixed-tick animation runtime, GPU skinning).
    if (iso.renders(SH::IsolationLayer::Skinned)) {
        geometry_pass_skinned_meshes(ctx, input, registry, camera, fp, stats);
    }

    if (DebugViewPass::geometry_requested() &&
        DebugViewPass::replay_mode(DebugViewPass::geometry_view()) && !diagnostic_capture &&
        !ctx.frozen_replay) {
        // One opt-in replay of participating deferred draws, no clear, no production writes.
        // Keep the normal draw statistics; diagnostics never count as scene geometry.
        const double production_static_cpu_ms = m_last_static_prop_cpu_ms;
        ReplayRollback restore_timing([this, production_static_cpu_ms]() noexcept {
            m_last_static_prop_cpu_ms = production_static_cpu_ms;
        });
        DebugViewPass::SurfaceFrame replay(ctx, m_gbuffer, true);
        if (replay.ready()) {
            GBufferDrawStats replay_stats;
            if (iso.renders(SH::IsolationLayer::Terrain)) {
                geometry_pass_chunks(ctx, input, camera, fp, replay_stats);
                geometry_pass_static_meshes(ctx, input, registry, camera, fp, replay_stats, caller);
                if (authored) {
                    DebugViewPass::unsupported_surface();
                }
            }
            if (iso.renders(SH::IsolationLayer::Skinned)) {
                geometry_pass_skinned_meshes(ctx, input, registry, camera, fp, replay_stats);
            }
        }
    }

    if (!diagnostic_capture) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }
    return stats;
}

void GBufferPass::geometry_pass_chunks(const RenderContext& ctx,
                                       const GBufferPassInput& input,
                                       const Camera& camera,
                                       const glm::vec4 (&frustum_planes)[6],
                                       GBufferDrawStats& stats) {
    PassGl::ScopedDebugGroup group("terrain");
    Shader* shader = geometry_shader(input.far_selection.effective).get();
    auto* capture = GBufferDiagnosticCapture::Current();
    FarWorldPassUniforms diagnostic_uniforms;
    const bool surface = DebugViewPass::geometry_requested();
    if (surface && !capture) {
        shader = DebugViewPass::surface_variant(
            shader, input.far_selection.effective == FarWorldMode::Ladder);
    }
    if (capture) {
        shader = capture->variant(shader, input.far_selection.effective == FarWorldMode::Ladder);
    }
    if (capture || surface) {
        if (shader) {
            diagnostic_uniforms.Cache(*shader);
        }
    }
    auto& uniforms = (capture || surface) ? diagnostic_uniforms
                     : input.far_selection.effective == FarWorldMode::Ladder
                         ? m_geometry_ladder_uniforms
                         : m_geometry_far_uniforms;

    if (!UseDrawProgram(shader, stats))
        return;
    glm::mat4 projection = ctx.gbuffer_projection;
    glm::mat4 view = camera.GetViewMatrix();
    // Ladder writers share the exact projection inverted by the depth readers.
    // Preserve the original projection/jitter arithmetic for compatibility paths.
    const glm::vec2 taau_jit = ctx.taau_jitter_ndc;
    if (!ctx.far_world_ladder) {
        projection = ReversedZPerspective(glm::radians(camera.Zoom),
                                          (float)ctx.screen_width / (float)ctx.screen_height,
                                          camera.GetNearPlane(),
                                          camera.GetFarPlane());
        projection[2][0] += taau_jit.x;
        projection[2][1] += taau_jit.y;
    }

    shader->setMat4("projection", projection);
    shader->setMat4("view", view);
    //  TAAU: previous-frame view-proj + inverse screen size so the fragment shader writes
    // screen-space motion vectors (curr screen pos - reprojected prev pos). Identity prev (frame 0)
    // -> the shader's w<=0 guard yields zero motion. u_jitter_ndc lets the frag remove this frame's
    // jitter from the current position so motion vectors stay jitter-free.
    shader->setMat4("u_prev_view_proj", ctx.prev_view_proj);
    shader->setVec2("u_inv_screen_size",
                    glm::vec2(1.0f / (float)ctx.screen_width, 1.0f / (float)ctx.screen_height));
    shader->setVec2("u_jitter_ndc", taau_jit);
    // LOD mip bias = log2(render_scale) so material textures stay sharp when
    // the scene renders at a reduced internal resolution. internal_w==screen_width at
    // render_scale 1.0 -> exactly log2(1.0)==0.0 -> the shader takes its unbiased path.
    shader->setFloat("u_lodBias",
                     ctx.screen_width > 0u
                         ? std::log2((float)ctx.internal_w() / (float)ctx.screen_width)
                         : 0.0f);
    // View rotation: triplanar normal mapping perturbs the normal in
    // world space then rotates it into view space for the octahedral G-buffer.
    shader->setMat3("u_normalViewMatrix", glm::mat3(view));
    // live terrain is now submitted via glMultiDrawElementsIndirect
    // from the shared geometry pool; the per-draw chunk origin arrives through
    // the instanced aOrigin attribute, so the per-chunk model uniform path is
    // disabled (u_useInstanceOrigin == 1). Far-LOD draws below re-enable the
    // model-uniform path (u_useInstanceOrigin == 0).
    uniforms.Reset();
    uniforms.UseInstanceOrigin(true);
    // Reset above makes the clip band inert for live chunks.

    // Bind material LUT + triplanar terrain arrays for the G-Buffer pass.
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, ctx.material_lut.id);
    shader->setInt("u_materialLUT", 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D_ARRAY, ctx.terrain_textures.id);
    shader->setInt("u_terrainTextures", 1);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D_ARRAY, ctx.terrain_normals.id);
    shader->setInt("u_terrainNormals", 2);
    // u_skinnedTextures must point at a distinct unit (3) even though terrain
    // never samples it: a sampler2DArray sharing unit 0 with the sampler2D LUT is
    // undefined (black draws on some drivers). Bind a valid 2D array there.
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D_ARRAY,
                  ctx.skinned_textures.id ? ctx.skinned_textures.id : ctx.terrain_textures.id);
    shader->setInt("u_skinnedTextures", 3);
    shader->setInt("u_skinnedAlbedoLayer", -1); // terrain uses triplanar, not UV
    shader->setInt("u_skinnedNormalLayer", -1);
    // terrain PBR roughness-map: per-texel terrain roughness map (unit 4).
    glActiveTexture(GL_TEXTURE4);
    glBindTexture(GL_TEXTURE_2D_ARRAY,
                  ctx.terrain_roughness.id ? ctx.terrain_roughness.id : ctx.terrain_textures.id);
    shader->setInt("u_terrainRoughness", 4);
    shader->setInt("u_terrainRoughnessValid", ctx.terrain_roughness_valid);
    shader->setInt("u_macroRockOverlay", 1); // terrain keeps the macro rock overlay

    // Live-terrain submit via the shared callback (wraps
    // CullHierarchical + draw_chunks_mdi exactly, byte-identical). It returns the
    // cull/draw/index counts; we fold them into the returned stats with the EXACT
    // current policy (terrain_visible_chunks '=', draws/indices '+=').
    const TerrainSubmitStats ts = input.submit_terrain_chunks(frustum_planes);
    stats.terrain_visible_chunks = ts.visible_chunks;
    stats.terrain_draws += ts.draws;
    stats.terrain_indices += ts.indices;

    // Far-LOD region meshes AFTER the live chunks: same geometry
    // shader/material LUT (VoxelVertex layout is identical), region-AABB
    // frustum culling, depth-biased so overlapping live terrain wins. Far
    // draws stay inside the gbuffer GPU timer window; they are excluded from
    // the shadow cascades (ShadowPass never sees them).
    // Scope resets the shared program after refusal, draw errors or exceptions.
    // Live terrain can switch programs. Rebind the selected capture variant once
    // so assigning each ladder identity requires no current-program query.
    if (capture && input.far_selection.effective == FarWorldMode::Ladder)
        shader->use();
    FarWorldDiagnosticDraw diagnostic_draw(capture, shader);
    FarWorldPassUniformScope ladder_uniform_reset(uniforms);
    FarWorldPrepareDraw prepare_far(
        [&uniforms, capture, &diagnostic_draw](const FarWorldDrawCommand& command) {
            if (!uniforms.Prepare(command)) {
                return false;
            }
            // The ladder installs GREATER + writable depth before visiting draws.
            // Reapply the diagnostic depth policy after that installation.
            DebugViewPass::replay_depth_policy();
            if (capture) {
                diagnostic_draw.prepare(command);
            }
            return true;
        });
    // Keep per-tile uniforms until the ladder traversal demonstrates an MDI win.
    prepare_far.allow_records = !capture &&
                                !PerformanceLevers().Enabled(PerfLever::FarUniformDraws) &&
                                uniforms.SupportsRecords();
    FarTileVisibility visibility{projection, glm::mat3(view)};
    if (input.session_visibility && ctx.far_world_ladder && !capture &&
        PerformanceLevers().Enabled(PerfLever::FarVisibility)) {
        if (input.tree_impostor_enabled)
            visibility.roots = m_mesh_preparation->roots;
        prepare_far.visibility = &visibility;
    }
    const auto far_stats = SubmitSelectedFarWorld(
        input.far_selection,
        [&] {
            FarWorldSubmitStats result;
            if (input.legacy_far)
                input.legacy_far->draw_gbuffer(
                    *shader, view, frustum_planes, result.draws, result.indices);
            return result;
        },
        input.submit_ladder,
        prepare_far);
    if (capture && far_stats.refused) {
        capture->abort();
    }
    stats.far_region_draws += far_stats.draws;
    stats.far_indices += far_stats.indices;
    stats.far_water_indices += far_stats.water_indices;

    glBindVertexArray(0);
}

namespace {
template<class Props, class ResolveLod>
StaticPropSpatialIndex BuildStaticPropSpatialIndex(const Props& props,
                                                   const ResolveLod& resolveLod,
                                                   const glm::vec3& impostorCenter,
                                                   float impostorRadius,
                                                   const Canopy* canopy) {
    std::vector<StaticPropSpatialIndex::Item> items;
    if (props.size() > items.max_size())
        throw std::length_error("Static prop bounds too large");
    items.reserve(props.size());
    for (const auto& cp : props) {
        StaticPropSpatialIndex::Item item;
        item.position = {cp.position.x, cp.position.y, cp.position.z};
        for (int lod = 0; lod < kTreeLodCount; ++lod) {
            Mesh* mesh = resolveLod(cp, lod);
            if (mesh) {
                const glm::vec3 center =
                    glm::vec3(cp.model * glm::vec4(glm::vec3(mesh->boundingSphere), 1.0f));
                item.lodBounds[static_cast<std::size_t>(lod)].Include(
                    {center.x, center.y, center.z}, mesh->boundingSphere.w * cp.maxScale);
            }
        }
        if (cp.authoredTree && cp.impostorTree) {
            // Refused LOD3 billboards rejoin mesh LOD2. Include this even
            // while the atlas is off, for paired frozen diagnostic replays.
            item.lodBounds[3].Include(item.lodBounds[2]);
            if (cp.impostorLeaf) {
                const glm::vec3 center = glm::vec3(cp.model * glm::vec4(impostorCenter, 1.0f));
                item.lodBounds[3].Include({center.x, center.y, center.z},
                                          impostorRadius * cp.maxScale);
            }
        }
        if (canopy && cp.authoredTree) {
            // The spatial index uses legacy distance bands. Bound every
            // custom band by the admitted sphere, including wind and scale.
            const glm::vec3 center(cp.model * glm::vec4(canopy->center, 1));
            for (auto& bounds : item.lodBounds)
                bounds.Include({center.x, center.y, center.z},
                               canopy->radius * cp.maxScale + canopy->windBound);
        }
        items.push_back(item);
    }
    StaticPropSpatialIndex index;
    index.Build(items);
    return index;
}
} // namespace

std::size_t GBufferPass::prepare_static_props(entt::registry& registry, bool frozen) {
    using Events = std::shared_ptr<StaticPropCacheEvents>;
    auto* events = registry.ctx().find<Events>();
    if (!events)
        events = &registry.ctx().emplace<Events>(std::make_shared<StaticPropCacheEvents>());
    if (!(*events)->connected) {
        // EnTT reconnects a matching target rather than duplicating it. Retry
        // the whole set if allocation interrupted an earlier installation.
        registry.on_construct<Components::StaticMeshComponent>()
            .connect<&StaticPropCacheEvents::Changed>();
        registry.on_update<Components::StaticMeshComponent>()
            .connect<&StaticPropCacheEvents::Changed>();
        registry.on_destroy<Components::StaticMeshComponent>()
            .connect<&StaticPropCacheEvents::Changed>();
        registry.on_construct<Components::TransformComponent>()
            .connect<&StaticPropCacheEvents::TransformChanged>();
        registry.on_update<Components::TransformComponent>()
            .connect<&StaticPropCacheEvents::TransformChanged>();
        registry.on_destroy<Components::TransformComponent>()
            .connect<&StaticPropCacheEvents::TransformChanged>();
        (*events)->connected = true;
    }
    auto& preparation = *m_mesh_preparation;
    const auto population = registry.view<const Components::StaticMeshComponent>().size();
    if (preparation.staticProps.lock() == *events &&
        preparation.staticPropsRevision == (*events)->revision &&
        population == m_staticPropCachePopulation)
        return 0;
    if (frozen)
        throw std::logic_error("Replay cannot rebuild static residency");
    // Publish the acknowledgement last. A partial rebuild must be retried even
    // when the component population and event revision have not changed again.
    m_staticPropCachePopulation = SIZE_MAX;
    build_static_prop_cache(registry);
    preparation.staticProps = *events;
    preparation.staticPropsRevision = (*events)->revision;
    return m_staticPropCache.size();
}

const glm::mat4* GBufferPass::cached_static_prop_model(entt::entity entity) const {
    const auto entry = std::find_if(m_staticPropCache.begin(),
                                    m_staticPropCache.end(),
                                    [entity](const auto& prop) { return prop.entity == entity; });
    return entry == m_staticPropCache.end() ? nullptr : &entry->model;
}

// Rebuild only after relevant ECS changes; all dependent bounds and retained
// streams are invalidated together before any instance indices can be reused.
void GBufferPass::build_static_prop_cache(entt::registry& registry) {
    m_staticPropCache.clear();
    m_mesh_preparation->roots = {};
    m_staticPropIndexValid = false;
    m_impostorSelection = {};
    m_impostorInstances.clear();
    m_propMeshPaths.clear();
    m_propLodPaths.clear();
    m_resolveMemo.clear();
    m_visibleGroups.clear();
    m_anchorChunks.clear();
    m_resolvedAnchorSlots.clear();
    std::unordered_map<std::string, std::uint32_t> pathIntern;
    std::map<std::tuple<int, int, int>, std::uint32_t> anchorSlots;
    auto intern = [&](const std::string& p) -> std::uint32_t {
        auto it = pathIntern.find(p);
        if (it != pathIntern.end())
            return it->second;
        const std::uint32_t idx = static_cast<std::uint32_t>(m_propMeshPaths.size());
        m_propMeshPaths.push_back(p);
        std::array<std::string, kTreeLodCount> lodPaths;
        for (int lod = 0; lod < kTreeLodCount; ++lod)
            lodPaths[static_cast<std::size_t>(lod)] = LodMeshPath(p, lod);
        m_propLodPaths.push_back(std::move(lodPaths));
        pathIntern.emplace(p, idx);
        return idx;
    };
    // Render-only deterministic position hash -> [0,1] (never feeds sim/world_hash).
    auto hash01 = [](const glm::vec3& p, float salt) {
        float s = std::sin(glm::dot(p, glm::vec3(12.9898f, 78.233f, 37.719f)) + salt) * 43758.5453f;
        return s - std::floor(s);
    };
    auto view =
        registry
            .view<const Components::TransformComponent, const Components::StaticMeshComponent>();
    m_staticPropCache.reserve(view.size_hint());
    const std::array canopyKeys{Canopy::Key(0), Canopy::Key(1), Canopy::Key(2)};
    for (auto entity : view) {
        auto const& transform = view.get<const Components::TransformComponent>(entity);
        auto const& mesh_info = view.get<const Components::StaticMeshComponent>(entity);
        CachedStaticProp cp;
        cp.entity = entity;
        cp.position = transform.position;
        glm::mat4 model = glm::translate(glm::mat4(1.0f), transform.position);
        model *= glm::mat4_cast(transform.rotation);
        model = glm::scale(model, transform.scale);
        cp.model = model;
        cp.maxScale = InstanceAxisScale(model);
        // Per-instance tint — IDENTICAL to the legacy per-frame computation so the
        // rendered colour is unchanged. LEAF: green->autumn-gold genetic variation;
        // BARK: subtle warm-brown; everything else white (no-op).
        glm::vec3 tint(1.0f);
        const std::string& bp = mesh_info.meshPath;
        auto endsWith = [&](const char* suf, std::size_t n) {
            return bp.size() >= n && bp.compare(bp.size() - n, n, suf) == 0;
        };
        if (endsWith("_leaf", 5)) {
            const float h = hash01(transform.position, 0.0f);
            const float b = 0.70f + 0.30f * hash01(transform.position, 11.3f);
            tint =
                glm::mix(glm::vec3(0.62f, 0.90f, 0.48f), glm::vec3(1.05f, 0.82f, 0.42f), h * h) * b;
        } else if (endsWith("_bark", 5)) {
            const float h = hash01(transform.position, 5.1f);
            tint = glm::vec3(0.82f + 0.32f * h, 0.78f + 0.22f * h, 0.72f + 0.20f * h);
        }
        cp.tint = tint;
        //  impostor classification (once here; the per-frame loop must not string-search the far
        //  field).
        cp.authoredTree = bp.starts_with("game-assets/tree-small-02/");
        cp.impostorTree = bp.find("tree") != std::string::npos;
        cp.impostorLeaf = cp.impostorTree && (bp.find("leaf") != std::string::npos ||
                                              bp.find("leaves") != std::string::npos);
        if (m_canopy) {
            cp.authoredTree =
                std::find(canopyKeys.begin(), canopyKeys.end(), bp) != canopyKeys.end();
            cp.impostorLeaf = bp == canopyKeys.back();
        }
        cp.terrainAnchored = bp.starts_with("procgen://rock_") || bp.starts_with("procgen://bush_");
        IVec3 anchor_coords{};
        if (cp.terrainAnchored && AnchorChunkCoords(cp.position, anchor_coords)) {
            const auto [slot, inserted] =
                anchorSlots.try_emplace({anchor_coords.x, anchor_coords.y, anchor_coords.z},
                                        static_cast<std::uint32_t>(m_anchorChunks.size()));
            if (inserted) {
                m_anchorChunks.push_back({.coords = anchor_coords,
                                          .chunk = nullptr,
                                          .resolved = false,
                                          .supportOwner = {}});
            }
            cp.anchorSlot = slot->second;
        }
        cp.baseMeshHash = Core::Fnv1a64(
            mesh_info.meshPath.data(), mesh_info.meshPath.size(), Core::kFnv1a64HistoricalBasis);
        cp.pathIndex = intern(mesh_info.meshPath);
        cp.materialId = mesh_info.materialId;
        if (cp.impostorTree && cp.authoredTree)
            m_mesh_preparation->roots.Include(cp.position);
        m_staticPropCache.push_back(cp);
    }
    // Canonical content order: matrix components, base path, then material. This is
    // independent of registry ids, insertion order, hashes and mesh arrival timing.
    // Exact duplicates are interchangeable: every draw-affecting property is equal.
    std::vector<std::size_t> order;
    order.reserve(m_staticPropCache.size());
    for (std::size_t i = 0; i < m_staticPropCache.size(); ++i) {
        const auto& cp = m_staticPropCache[i];
        bool finite = cp.impostorTree;
        for (int column = 0; column < 4; ++column)
            for (int row = 0; row < 4; ++row)
                finite = finite && std::isfinite(cp.model[column][row]);
        if (finite)
            order.push_back(i);
    }
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        const auto& lhs = m_staticPropCache[a];
        const auto& rhs = m_staticPropCache[b];
        for (int column = 0; column < 4; ++column)
            for (int row = 0; row < 4; ++row)
                if (lhs.model[column][row] != rhs.model[column][row])
                    return lhs.model[column][row] < rhs.model[column][row];
        return std::tie(m_propMeshPaths[lhs.pathIndex], lhs.materialId) <
               std::tie(m_propMeshPaths[rhs.pathIndex], rhs.materialId);
    });
    std::vector<TreeShadowCasterIndex::Item> items;
    items.reserve(order.size());
    const CachedStaticProp* representative = nullptr;
    for (std::size_t rank = 0; rank < order.size(); ++rank) {
        const auto index = order[rank];
        auto& cp = m_staticPropCache[index];
        // The authored tree has one atlas and all its parts share a model.
        // A second leaf submesh must never enqueue another far quad.
        if (cp.authoredTree && cp.impostorLeaf) {
            if (representative && representative->model == cp.model)
                cp.impostorLeaf = false;
            else
                representative = &cp;
        }
        items.push_back({.position = {cp.position.x, cp.position.z}, .key = rank, .prop = index});
    }
    m_treeCasterIndex->Build(std::move(items));
    m_shadowCasterGroups.clear();
    m_shadowCasterPositions.clear();
    m_shadowCasterPreparedVisits = 0;
    // The per-frame loop records each resolved slot once, so this never grows there.
    m_resolvedAnchorSlots.reserve(m_anchorChunks.size());
    m_staticPropCachePopulation = registry.view<const Components::StaticMeshComponent>().size();
}

GBufferPass::ResolvedStaticProps::iterator GBufferPass::resolve_static_prop_lod(
    const RenderContext& ctx, const GBufferPassInput& input, const CachedStaticProp& cp, int lod) {
    // Cache-only selection retains the same candidate/base fallback chain.
    auto resolve_mesh = [&](const std::string& candidatePath,
                            const std::string& basePath) -> std::pair<Mesh*, std::string> {
        if (Mesh* mesh = lookup_mesh(candidatePath, false, ctx.frozen_replay, input.root_path))
            return {mesh, candidatePath};
        if (candidatePath != basePath) {
            if (Mesh* base = lookup_mesh(basePath, false, ctx.frozen_replay, input.root_path))
                return {base, basePath};
        }
        return {nullptr, basePath};
    };
    const std::uint64_t rkey =
        cp.baseMeshHash ^ (static_cast<std::uint64_t>(lod) * std::uint64_t{0x9E3779B97F4A7C15ull});
    auto rit = m_resolveMemo.find(rkey);
    if (rit != m_resolveMemo.end() && rit->second.generation != m_mesh_preparation->generation)
        rit = m_resolveMemo.end();
    if (rit == m_resolveMemo.end()) {
        const std::string& basePath = m_propMeshPaths[cp.pathIndex];
        const std::string candidatePath = LodMeshPath(basePath, lod);
        auto resolved = resolve_mesh(candidatePath, candidatePath);
        // At most kTreeLodCount probes for authored trees, only on a memo miss.
        // Cache failed loads too; steady frames do no new probing or allocation.
        if (cp.authoredTree) {
            for (int mesh_lod = lod - 1; !resolved.first && mesh_lod >= 0; --mesh_lod) {
                const std::string fallbackPath = LodMeshPath(basePath, mesh_lod);
                resolved = resolve_mesh(fallbackPath, fallbackPath);
            }
        } else if (!resolved.first) {
            resolved = resolve_mesh(basePath, basePath);
        }
        rit = m_resolveMemo
                  .insert_or_assign(rkey,
                                    ResolvedMesh{resolved.first,
                                                 std::move(resolved.second),
                                                 m_mesh_preparation->generation})
                  .first;
    }
    return rit;
}

const std::vector<std::size_t>&
GBufferPass::static_prop_candidates(const RenderContext& ctx,
                                    const GBufferPassInput& input,
                                    const glm::vec3& cameraPos,
                                    const glm::vec4 (&frustum_planes)[6]) {
    if (!PerformanceLevers().Enabled(PerfLever::StaticPropSpatial)) {
        // Bound: one index per cached prop, rebuilt only when the population size changes.
        if (m_staticPropAllCandidates.size() != m_staticPropCache.size()) {
            m_staticPropAllCandidates.resize(m_staticPropCache.size());
            std::iota(
                m_staticPropAllCandidates.begin(), m_staticPropAllCandidates.end(), std::size_t{0});
        }
        m_staticPropWork = {.cells = 0, .instances = m_staticPropAllCandidates.size()};
        return m_staticPropAllCandidates;
    }
    // Resolve each distinct path/LOD once before bounding the population. The
    // bounds include every fallback, plus both atlas submission and refusal, so
    // camera, terrain coverage and preset changes need no population rescan.
    const auto impostorBounds =
        std::bit_cast<std::array<std::uint32_t, 4>>(std::array{input.tree_impostor_center.x,
                                                               input.tree_impostor_center.y,
                                                               input.tree_impostor_center.z,
                                                               input.tree_impostor_radius});
    if (!m_staticPropIndexValid || m_staticPropImpostorBounds != impostorBounds ||
        m_staticPropIndexGeneration != m_mesh_preparation->generation) {
        if (ctx.frozen_replay)
            throw std::logic_error("Replay cannot rebuild static spatial bounds");
        m_staticPropIndex = BuildStaticPropSpatialIndex(
            m_staticPropCache,
            [&](const auto& cp, int lod) {
                return resolve_static_prop_lod(ctx, input, cp, lod)->second.first;
            },
            input.tree_impostor_center,
            input.tree_impostor_radius,
            m_canopy.get());
        m_staticPropImpostorBounds = impostorBounds;
        m_staticPropIndexGeneration = m_mesh_preparation->generation;
        m_staticPropIndexValid = true;
    }
    std::array<std::array<float, 4>, 6> planes{};
    for (std::size_t plane = 0; plane < planes.size(); ++plane) {
        const auto& p = frustum_planes[plane];
        planes[plane] = {p.x, p.y, p.z, p.w};
    }
    const auto& candidates = m_staticPropIndex.Query(
        {cameraPos.x, cameraPos.y, cameraPos.z}, planes, input.tree_impostor_enabled);
    m_staticPropWork = m_staticPropIndex.work();
    return candidates;
}

void GBufferPass::geometry_pass_static_meshes(const RenderContext& ctx,
                                              const GBufferPassInput& input,
                                              entt::registry& registry,
                                              const Camera& camera,
                                              const glm::vec4 (&frustum_planes)[6],
                                              GBufferDrawStats& stats,
                                              const CallerState& caller) {
    PassGl::ScopedDebugGroup group("instanced_static_mesh");
    Shader* shader = instanced_static_mesh_shader(input.far_selection.effective).get();
    auto* capture = GBufferDiagnosticCapture::Current();
    FarWorldPassUniforms diagnostic_uniforms;
    const bool surface = DebugViewPass::geometry_requested();
    if (surface && !capture) {
        shader = DebugViewPass::surface_variant(
            shader, input.far_selection.effective == FarWorldMode::Ladder);
    }
    if (capture) {
        shader = capture->variant(shader, input.far_selection.effective == FarWorldMode::Ladder);
    }
    if (capture || surface) {
        if (shader) {
            diagnostic_uniforms.Cache(*shader);
        }
    }
    auto& uniforms = (capture || surface) ? diagnostic_uniforms
                     : input.far_selection.effective == FarWorldMode::Ladder
                         ? m_static_ladder_uniforms
                         : m_static_far_uniforms;

    const auto _sp_t0 = std::chrono::steady_clock::now(); // CPU submit cost
    if (!ctx.frozen_replay)
        m_last_static_prop_cpu_ms = 0.0;
    if (!UseDrawProgram(shader, stats))
        return;
    uniforms.Reset();
    // Per-batch locations: cached on the pass for the shipping shader, call-local for
    // diagnostic variants. A reload bumps the generation and re-resolves them.
    PassUniformLocations<kStaticBatchUniformCount> diagnostic_batch_locations;
    const auto& batch_loc = ResolveUniformLocations(
        (capture || surface) ? diagnostic_batch_locations : m_static_batch_locations,
        *shader,
        kStaticBatchUniformNames);
    const glm::mat4 static_view = camera.GetViewMatrix();
    const glm::vec2 static_taau_jit = ctx.taau_jitter_ndc; //  TAAU (0 when off)
    glm::mat4 static_proj = ctx.gbuffer_projection;
    if (!ctx.far_world_ladder) {
        static_proj = ReversedZPerspective(glm::radians(camera.Zoom),
                                           (float)ctx.screen_width / (float)ctx.screen_height,
                                           camera.GetNearPlane(),
                                           camera.GetFarPlane());
        static_proj[2][0] += static_taau_jit.x;
        static_proj[2][1] += static_taau_jit.y;
    }
    shader->setMat4("projection", static_proj);
    shader->setMat4("view", static_view);
    shader->setMat4("u_prev_view_proj",
                    ctx.prev_view_proj); //  TAAU motion vectors
    shader->setVec2("u_inv_screen_size",
                    glm::vec2(1.0f / (float)ctx.screen_width, 1.0f / (float)ctx.screen_height));
    shader->setVec2("u_jitter_ndc", static_taau_jit);
    shader->setFloat("u_lodBias", //  render-scale mip bias
                     ctx.screen_width > 0u
                         ? std::log2((float)ctx.internal_w() / (float)ctx.screen_width)
                         : 0.0f);
    shader->setMat3("u_normalViewMatrix", glm::mat3(static_view));
    // Triplanar terrain arrays + LUT: a static mesh tagged with a
    // textured material id (e.g. grass props) reuses the terrain triplanar path.
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, ctx.material_lut.id);
    shader->setInt("u_materialLUT", 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D_ARRAY, ctx.terrain_textures.id);
    shader->setInt("u_terrainTextures", 1);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D_ARRAY, ctx.terrain_normals.id);
    shader->setInt("u_terrainNormals", 2);
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D_ARRAY,
                  ctx.skinned_textures.id ? ctx.skinned_textures.id : ctx.terrain_textures.id);
    shader->setInt("u_skinnedTextures", 3);
    glActiveTexture(GL_TEXTURE5);
    glBindTexture(GL_TEXTURE_2D_ARRAY,
                  input.static_model_normal_array ? input.static_model_normal_array
                                                  : ctx.terrain_normals.id);
    glActiveTexture(GL_TEXTURE6);
    glBindTexture(GL_TEXTURE_2D_ARRAY,
                  input.static_model_surface_array ? input.static_model_surface_array
                                                   : ctx.terrain_textures.id);
    shader->setInt("u_skinnedAlbedoLayer", -1);
    shader->setInt("u_skinnedNormalLayer", -1);
    shader->setInt("u_alphaTest", 0); // Overridden per group below.
    // instanced foliage/props skip the terrain-only macro rock overlay (a per-fragment
    // vnoise + up to 3 triplanar samples) — a leaf/bark/bush card never wants rock texturing,
    // and the forest's heavy overdraw made this branch a top G-buffer cost. Terrain keeps it.
    shader->setInt("u_macroRockOverlay", 0);
    shader->setFloat("u_time",
                     ctx.time_seconds); //  wind (per-frame snapshot)
    //  TAAU: prev-frame wind clock so the vert reconstructs each swayed vertex's PREVIOUS world
    // position -> the G-buffer motion vector tracks wind sway, not just camera motion (no tree-top
    // ghost).
    shader->setFloat("u_prevTime", ctx.prev_time);
    shader->setFloat("u_windStrength", 0.0f); // per-group override below
    // terrain PBR roughness-map: per-texel terrain roughness map (unit 4) — g_buffer.frag is
    // shared, so every program using it must bind a valid array to unit 4.
    glActiveTexture(GL_TEXTURE4);
    glBindTexture(GL_TEXTURE_2D_ARRAY,
                  ctx.terrain_roughness.id ? ctx.terrain_roughness.id : ctx.terrain_textures.id);
    shader->setInt("u_terrainRoughness", 4);
    shader->setInt("u_terrainRoughnessValid", ctx.terrain_roughness_valid);
    prepare_static_props(registry, ctx.frozen_replay);
    // groups carry the material id (per-group uniform). tree rendering: each
    // instance picks a LOD bucket from its camera distance (SelectTreeLod) and the
    // group is keyed by the RESOLVED LOD mesh path so distant trees draw a coarser
    // variant; texture/material lookup uses the BASE path so LOD never loses the
    // bark/leaf textures. Authored trees try lower mesh LODs in descending order;
    // other props retain the LOD0 fallback when their selected variant is missing.
    const glm::vec3 cameraPos = camera.Position;
    const bool impostorsOn = input.tree_impostor_enabled;
    const auto& candidates = static_prop_candidates(ctx, input, cameraPos, frustum_planes);
    if (auto* probe = PerfLeverProbe::current) {
        probe->prop_population = m_staticPropCache.size();
        probe->prop_candidates = candidates.size();
        probe->prop_cells = m_staticPropWork.cells;
    }
    for (auto& kv : m_visibleGroups) {
        kv.second.selection.Begin();
        kv.second.active = false;
    }
    std::vector<ImpostorInstance>& impostorInstances = m_impostorInstances;
    m_impostorSelection.Begin();
    int impostorMatId = 0;
    for (const std::size_t propIndex : candidates) {
        const CachedStaticProp& cp = m_staticPropCache[propIndex];
        const float dist = glm::length(cp.position - cameraPos);
        const bool authoredTree = cp.authoredTree;
        int lod = tree_level(cp, dist, impostorsOn);
        // This atlas covers only the authored species. All other trees retain mesh LOD2;
        // never fall back to the old LOD3 cross-card when no usable atlas covers them.
        if (cp.impostorTree && !authoredTree) {
            lod = std::min(lod, 2);
        }
        bool impostor_candidate = false;
        if (impostorsOn && authoredTree && lod == 3 && cp.impostorTree) {
            impostor_candidate = true; // a tree part -> impostor replaces it at LOD3
        }
        // A paired far-OFF replay may need meshes even when this frame uses an
        // impostor. Resolve every eligible part before freezing, including failed
        // probes, so replay only consumes the same memoized fallback chain.
        if (impostor_candidate && !ctx.frozen_replay) {
            (void)resolve_static_prop_lod(ctx, input, cp, 2);
        }
        // Submitted chunks are resident too; culling the ground must not remove
        // support while its canopy is still visible (including the authored LOD3 band).
        const bool live_terrain_owned =
            impostor_candidate &&
            ((input.submitted_live_terrain && input.submitted_live_terrain->covers(cp.position)) ||
             (input.resident_live_terrain && input.resident_live_terrain->covers(cp.position)));
        // Query only the selected owner's confirmed terrain submissions. Unknown
        // Ladder support must never borrow coverage from the inactive Legacy owner.
        const bool far_terrain_resident =
            impostor_candidate && !live_terrain_owned && input.far_selection.submit &&
            (input.far_selection.effective == FarWorldMode::Legacy
                 ? input.legacy_far && input.legacy_far->terrain_resident_at(cp.position)
                 : input.ladder_terrain_coverage &&
                       input.ladder_terrain_coverage->Covers(
                           {cp.position.x, cp.position.y, cp.position.z}));
        const auto submission = SelectStaticPropSubmission(
            input.far_selection, impostor_candidate, live_terrain_owned, far_terrain_resident);
        if (submission == StaticPropSubmission::Refused) {
            // Refusing the billboard must not remove its leaf, bark or trunk parts.
            // Rejoin ordinary mesh batching with the same transform/material/attribution.
            lod = 2;
        }
        if (submission == StaticPropSubmission::Impostor) {
            if (cp.impostorLeaf) { // the per-tree representative; bark/trunk are folded into the
                                   // billboard
                const glm::vec3 c =
                    glm::vec3(cp.model * glm::vec4(input.tree_impostor_center, 1.0f));
                const float r = input.tree_impostor_radius * cp.maxScale;
                bool culled = false;
                for (int i = 0; i < 6; i++) {
                    if (glm::dot(glm::vec4(c, 1.0f), frustum_planes[i]) < -r) {
                        culled = true;
                        break;
                    }
                }
                if (!culled) {
                    if (m_impostorSelection.Select(propIndex)) {
                        impostorInstances.resize(m_impostorSelection.size() - 1);
                        impostorInstances.push_back({cp.model, glm::vec4(cp.tint, 1.0f)});
                    }
                    impostorMatId = static_cast<int>(cp.materialId);
                }
            }
            continue; // all LOD3 tree parts are folded into the billboard
        }
        const auto rit = resolve_static_prop_lod(ctx, input, cp, lod);
        const std::uint64_t rkey = rit->first;
        Mesh* mesh = rit->second.first;
        if (!mesh)
            continue;
        const glm::vec3 world_sphere_center =
            glm::vec3(cp.model * glm::vec4(glm::vec3(mesh->boundingSphere), 1.0f));
        const float radius = mesh->boundingSphere.w * cp.maxScale +
                             (authoredTree && m_canopy ? m_canopy->windBound : 0.f);
        bool culled = false;
        for (int i = 0; i < 6; i++) {
            if (glm::dot(glm::vec4(world_sphere_center, 1.0f), frustum_planes[i]) < -radius) {
                culled = true;
                break;
            }
        }
        if (culled)
            continue;
        if (!static_prop_supported(ctx, cp))
            continue;
        // Group by a cheap uint64 (no per-instance string alloc/copy/compare).
        const std::uint64_t gkey =
            rkey ^ (static_cast<std::uint64_t>(cp.materialId) * std::uint64_t{0x100000001B3ull});
        auto& batch = BeginStaticPropBatch(m_visibleGroups, gkey);
        if (batch.mesh != mesh) { // adoption can replace a temporary LOD fallback
            batch.drawPath = rit->second.second;
            batch.basePath = m_propMeshPaths[cp.pathIndex];
            batch.materialId = cp.materialId;
            batch.windStrength = authoredTree && m_canopy ? m_canopy->windStrength : 1.f;
            batch.canopyLevel = authoredTree && m_canopy ? lod : 0;
            batch.mesh = mesh; // acknowledge only after the allocating string assignments
        }
        batch.active = true;
        if (batch.selection.Select(propIndex)) {
            batch.mats.resize(batch.selection.size() - 1);
            batch.tints.resize(batch.selection.size() - 1);
            batch.mats.push_back(cp.model);
            batch.tints.push_back(cp.tint);
        }
    }
    release_anchor_chunks();
    for (auto& kv : m_visibleGroups) {
        if (kv.second.selection.Finish()) {
            kv.second.mats.resize(kv.second.selection.size());
            kv.second.tints.resize(kv.second.selection.size());
        }
    }
    if (m_impostorSelection.Finish())
        impostorInstances.resize(m_impostorSelection.size());
    const GLboolean cull_was_enabled = caller.cull_enabled;
    const auto submitBatch = [&](const InstanceBatchCached& batch) {
        const std::vector<glm::mat4>& matrices = batch.mats;
        Mesh* mesh = batch.mesh;
        if (!mesh || matrices.empty())
            return;
        // Set when the mesh identity cannot be recorded: the draw is still submitted,
        // carrying an unsupported (path-less) identity so the scene is unchanged.
        bool identity_path_unrecordable = false;
        if (capture) {
            if (mesh->indexCount >
                static_cast<std::uint32_t>(std::numeric_limits<GLsizei>::max())) {
                capture->unsupported("diagnostic_static_mesh_index_count");
                return;
            }
            // Bound temporary LOD-path copies to the registry's 1,024-byte UTF-8 limit.
            identity_path_unrecordable =
                batch.basePath.size() > 1024 || batch.drawPath.size() > 1024;
        }
        glUniform1i(batch_loc[kBatchMaterialId], static_cast<int>(batch.materialId));
        bool two_sided = false;
        //  static-model UV texture lane: if this mesh has registered bark/leaf
        // textures, bind the static-model array to unit 3 and set its albedo/normal
        // layers (+ alpha-test) so g_buffer.frag's UV branch samples the model's own
        // texture by mesh UV instead of the world-projected terrain triplanar.
        // tree rendering: texture lookup uses the BASE path so LOD variants keep textures.
        {
            const auto* smt = input.static_model_tex(batch.basePath);
            glActiveTexture(GL_TEXTURE3);
            if (smt && input.static_model_texture_array != 0) {
                glBindTexture(GL_TEXTURE_2D_ARRAY, input.static_model_texture_array);
                glUniform1i(batch_loc[kBatchAlbedoLayer], smt->albedoLayer);
                glUniform1i(batch_loc[kBatchNormalLayer], smt->normalLayer);
                glUniform1i(batch_loc[kBatchAlphaTest], smt->alphaTest ? 3 : 0);
                glUniform1i(batch_loc[kBatchNormalsBound], 1);
                glUniform1i(batch_loc[kBatchSurfaceLayer], smt->surfaceLayer);
                two_sided = smt->doubleSided;
                glUniform1i(batch_loc[kBatchDoubleSided], two_sided ? 1 : 0);
                glUniform1f(batch_loc[kBatchMetallicFactor], smt->metallicFactor);
                // textured tree parts sway in the wind (rigid props stay at 0).
                glUniform1f(batch_loc[kBatchWindStrength], batch.windStrength);
                glUniform1i(batch_loc[kBatchForceFlat], 0);
                glUniform1i(batch_loc[kBatchLeafSurface], 0);
            } else {
                glBindTexture(GL_TEXTURE_2D_ARRAY,
                              ctx.skinned_textures.id ? ctx.skinned_textures.id
                                                      : ctx.terrain_textures.id);
                glUniform1i(batch_loc[kBatchAlbedoLayer], -1);
                glUniform1i(batch_loc[kBatchNormalLayer], -1);
                glUniform1i(batch_loc[kBatchNormalsBound], 0);
                glUniform1i(batch_loc[kBatchDoubleSided], 0);
                glUniform1i(batch_loc[kBatchSurfaceLayer], -1);
                glUniform1i(batch_loc[kBatchAlphaTest], 0);
                // VAST-FOREST: the procedural LEAF submeshes (no texture lane) still sway in the
                // wind (height-scaled); bark/trunk + rigid props stay at 0. Keyed on the palette
                // key suffix so only procgen leaves flutter.
                const bool isLeaf = batch.basePath.size() >= 5 &&
                                    batch.basePath.rfind("_leaf") == batch.basePath.size() - 5;
                const bool isBush = batch.basePath.starts_with("procgen://bush_");
                const bool isFarLod = batch.drawPath.find(".lod") != std::string::npos;
                const bool leafCards = isLeaf || (isBush && !isFarLod);
                glUniform1i(batch_loc[kBatchAlphaTest], leafCards ? 2 : 0);
                two_sided = leafCards;
                // Near bush leaf cards sway like procgen leaves; far hulls and bark stay rigid.
                glUniform1f(batch_loc[kBatchWindStrength], leafCards ? 0.85f : 0.0f);
                // Shrubs are foliage at every distance, never opaque grass-textured stone.
                // Distant shrubs keep the closed hull; only their near mesh uses leaf cards.
                glUniform1i(batch_loc[kBatchForceFlat], (isBush || (isLeaf && isFarLod)) ? 1 : 0);
                // Near cards and distant hulls share the leaf reflectance, not grass.
                glUniform1i(batch_loc[kBatchLeafSurface], isBush ? 1 : 0);
            }
        }
        if (two_sided || !cull_was_enabled)
            glDisable(GL_CULL_FACE);
        else
            glEnable(GL_CULL_FACE);
        // Submit every instance in bounded batches; large stands can exceed one VBO.
        for (size_t offset = 0; offset < matrices.size(); offset += kStaticInstanceCapacity) {
            const GLsizei instance_count = static_cast<GLsizei>(std::min<std::size_t>(
                matrices.size() - offset, static_cast<std::size_t>(kStaticInstanceCapacity)));
            glBindVertexArray(mesh->vao);
            PreserveReplayObject(ReplayObjectKind::VertexArray, mesh->vao);
            glBindBuffer(GL_ARRAY_BUFFER, m_instanceMatrixVBO);
            glBufferSubData(GL_ARRAY_BUFFER,
                            0,
                            static_cast<GLsizeiptr>(static_cast<std::size_t>(instance_count) *
                                                    sizeof(glm::mat4)),
                            matrices.data() + offset);
            for (GLuint i = 0; i < 4; ++i) {
                glEnableVertexAttribArray(3 + i);
                glVertexAttribPointer(3 + i,
                                      4,
                                      GL_FLOAT,
                                      GL_FALSE,
                                      sizeof(glm::mat4),
                                      (void*)(sizeof(glm::vec4) * i));
                glVertexAttribDivisor(3 + i, 1);
            }
            // Per-instance albedo tint at location 7 (divisor 1).
            glBindBuffer(GL_ARRAY_BUFFER, m_instanceTintVBO);
            glBufferSubData(GL_ARRAY_BUFFER,
                            0,
                            static_cast<GLsizeiptr>(static_cast<std::size_t>(instance_count) *
                                                    sizeof(glm::vec3)),
                            batch.tints.data() + offset);
            glEnableVertexAttribArray(7);
            glVertexAttribPointer(7, 3, GL_FLOAT, GL_FALSE, sizeof(glm::vec3), (void*)nullptr);
            glVertexAttribDivisor(7, 1);
            if (capture) {
                std::uint32_t resolved_lod = 0;
                for (int level = 1; !identity_path_unrecordable && level < kTreeLodCount; ++level) {
                    if (batch.drawPath == LodMeshPath(batch.basePath, level)) {
                        resolved_lod = static_cast<std::uint32_t>(level);
                        break;
                    }
                }
                const bool generated = batch.drawPath.starts_with("procgen://");
                const bool unattributed = identity_path_unrecordable;
                const std::string generated_key = generated && !identity_path_unrecordable
                                                      ? "procedural/" + batch.drawPath.substr(10)
                                                      : std::string{};
                const std::string_view variant =
                    identity_path_unrecordable ? "static_mesh_identity_path_limit"
                    : input.far_selection.effective == FarWorldMode::Ladder
                        ? "instanced_static_mesh_ladder"
                        : "instanced_static_mesh";
                for (GLsizei instance = 0; instance < instance_count; ++instance) {
                    capture->write(*shader,
                                   {.mesh_path = unattributed || generated ? std::string_view{}
                                                                           : batch.drawPath,
                                    .shader_variant = variant,
                                    .chunk = {},
                                    .lod = resolved_lod,
                                    .ownership = DiagnosticOwnership::Live,
                                    .pass = DiagnosticPass::GBuffer,
                                    .provenance = unattributed ? DiagnosticProvenance::Unsupported
                                                               : DiagnosticProvenance::Mesh,
                                    .generated_mesh = generated_key});
                    Luminumbra::Rendering::AttributedGl::Submit(
                        glDrawElementsInstancedBaseInstance,
                        GLenum{GL_TRIANGLES},
                        static_cast<GLsizei>(mesh->indexCount),
                        GLenum{GL_UNSIGNED_INT},
                        nullptr,
                        1,
                        static_cast<GLuint>(instance));
                }
            } else {
                Luminumbra::Rendering::AttributedGl::Submit(glDrawElementsInstanced,
                                                            GLenum{GL_TRIANGLES},
                                                            static_cast<GLsizei>(mesh->indexCount),
                                                            GLenum{GL_UNSIGNED_INT},
                                                            nullptr,
                                                            instance_count);
            }
            glBindVertexArray(0);
        }
    };
    // Draw nearer canopy bands first so their depth occludes the more
    // distant crowns. Visit only the batches, preserving instance order
    // and the retained streams. The unbound path stays a single pass.
    const int bands = m_canopy ? 3 : 1;
    for (int band = 0; band < bands; ++band) {
        for (const auto& kv : m_visibleGroups) {
            const auto& batch = kv.second;
            if (batch.active && batch.canopyLevel == band)
                submitBatch(batch);
        }
    }
    if (cull_was_enabled)
        glEnable(GL_CULL_FACE);
    else
        glDisable(GL_CULL_FACE);

    //  far-field tree impostors: one camera-facing billboard per collected far tree, sampling the
    // octahedral atlas into the same G-buffer attachments. ONE instanced draw + one shared atlas
    // for the whole far field (the draw-call/triangle collapse the forest_perf_budget gate
    // targets).
    if (impostorsOn && !impostorInstances.empty()) {
        PassGl::ScopedDebugGroup impostor_group("tree_impostors");
        Shader* impostor_program = RefusedImpostorProgram(m_tree_impostor_shader.get(), capture);
        DebugViewPass::unsupported_surface();
        if (!UseDrawProgram(impostor_program, stats)) {
            return;
        }
        impostor_program->setMat4("u_view", static_view);
        impostor_program->setMat4("u_proj", static_proj);
        impostor_program->setMat4("u_prev_view_proj", ctx.prev_view_proj);
        impostor_program->setVec2("u_jitter_ndc",
                                  ctx.far_world_ladder ? -static_taau_jit : static_taau_jit);
        impostor_program->setVec2("u_quadExtent", m_canopy ? m_canopy->quadExtent : glm::vec2(1));
        impostor_program->setVec3("u_cameraPos", cameraPos);
        impostor_program->setFloat("u_radius", input.tree_impostor_radius);
        impostor_program->setVec3("u_center", input.tree_impostor_center);
        impostor_program->setFloat("u_grid", static_cast<float>(input.tree_impostor_grid));
        impostor_program->setFloat("u_materialId", static_cast<float>(impostorMatId) / 255.0f);
        impostor_program->setInt("u_albedo", 0);
        impostor_program->setInt("u_normal", 1);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, input.tree_impostor_albedo);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, input.tree_impostor_normal);
        for (size_t offset = 0; offset < impostorInstances.size();
             offset += kStaticInstanceCapacity) {
            const GLsizei count = static_cast<GLsizei>(
                std::min<size_t>(impostorInstances.size() - offset, kStaticInstanceCapacity));
            glBindBuffer(GL_ARRAY_BUFFER, m_impostorInstanceVBO);
            glBufferSubData(
                GL_ARRAY_BUFFER,
                0,
                static_cast<GLsizeiptr>(static_cast<std::size_t>(count) * sizeof(ImpostorInstance)),
                impostorInstances.data() + offset);
            glBindVertexArray(m_impostorVAO);
            glDisable(GL_CULL_FACE);
            Luminumbra::Rendering::AttributedGl::Submit(
                glDrawArraysInstanced, GLenum{GL_TRIANGLE_STRIP}, 0, 4, count);
            glBindVertexArray(0);
        }
        if (cull_was_enabled)
            glEnable(GL_CULL_FACE);
    }

    if (!ctx.frozen_replay)
        m_last_static_prop_cpu_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - _sp_t0)
                .count();
}

namespace {
// Shared by the colour and shadow skinned submissions: upload the joint
// palette, submit every non-empty range from the mesh VAO, then unbind.
// Only the colour pass can grow the storage, and replay never grows it.
void SubmitSkinned(GLuint ssbo,
                   std::size_t& capacity_bytes,
                   const BodyDrawPlan& plan,
                   GLuint vao,
                   bool frozen_replay,
                   GBufferDrawStats* stats) {
    const std::size_t palette_bytes = plan.palette.size_bytes();
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo);
    if (palette_bytes > capacity_bytes) {
        if (frozen_replay)
            throw std::logic_error("Replay cannot grow joint storage");
        capacity_bytes = palette_bytes;
        glBufferData(GL_SHADER_STORAGE_BUFFER,
                     static_cast<GLsizeiptr>(palette_bytes),
                     plan.palette.data(),
                     GL_DYNAMIC_DRAW);
    } else {
        glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                        0,
                        static_cast<GLsizeiptr>(palette_bytes),
                        plan.palette.data());
    }
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssbo);
    glBindVertexArray(vao);
    for (const auto range : plan.ranges) {
        if (!range.count)
            continue;
        const auto offset = static_cast<std::uintptr_t>(range.first) * sizeof(std::uint32_t);
        AttributedGl::Submit(glDrawElements,
                             GLenum{GL_TRIANGLES},
                             static_cast<GLsizei>(range.count),
                             GLenum{GL_UNSIGNED_INT},
                             reinterpret_cast<const void*>(offset));
        if (stats) {
            stats->skinned_draws++;
            stats->skinned_indices += range.count;
        }
    }
    glBindVertexArray(0);
    glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}
} // namespace

void GBufferPass::draw_shadow_casters(const glm::mat4& light_space) {
    if (!m_bodyCaster)
        return;
    const auto plan = PlanBodyDraw(
        *m_bodyFrame, BodyPass::Shadow, m_bodyCaster->jointCount, m_bodyCaster->indexCount);
    m_bodyShader->use();
    m_bodyShader->setMat4("u_lightSpaceMatrix", light_space);
    m_bodyShader->setMat4("u_model", m_bodyFrame->model);
    m_bodyShader->setInt("u_alphaTest", 0);
    // prepare_shadow_casters admitted this caster outside replay with a
    // palette that already fits, so the shared upload never grows here.
    SubmitSkinned(m_jointPaletteSSBO,
                  m_jointPaletteSSBOCapacityBytes,
                  plan,
                  m_bodyCaster->vao,
                  false,
                  nullptr);
}

void GBufferPass::geometry_pass_skinned_meshes(const RenderContext& ctx,
                                               const GBufferPassInput& input,
                                               entt::registry& registry,
                                               const Camera& camera,
                                               const glm::vec4 (&frustum_planes)[6],
                                               GBufferDrawStats& stats) {
    PassGl::ScopedDebugGroup group("skinned_mesh");
    Shader* shader = skinned_mesh_shader(input.far_selection.effective).get();
    auto* capture = GBufferDiagnosticCapture::Current();
    FarWorldPassUniforms diagnostic_uniforms;
    const bool surface = DebugViewPass::geometry_requested();
    if (surface && !capture) {
        shader = DebugViewPass::surface_variant(
            shader, input.far_selection.effective == FarWorldMode::Ladder);
    }
    if (capture) {
        shader = capture->variant(shader, input.far_selection.effective == FarWorldMode::Ladder);
    }
    if (capture || surface) {
        if (shader) {
            diagnostic_uniforms.Cache(*shader);
        }
    }
    auto& uniforms = (capture || surface) ? diagnostic_uniforms
                     : input.far_selection.effective == FarWorldMode::Ladder
                         ? m_skinned_ladder_uniforms
                         : m_skinned_far_uniforms;

    namespace anim = luminumbra::animation;
    auto view = registry.view<const Components::TransformComponent,
                              const Components::SkinnedMeshComponent,
                              const anim::AnimationPlayerComponent>();
    if (view.begin() == view.end()) {
        return;
    }
    if (!UseDrawProgram(shader, stats)) {
        return;
    }
    uniforms.Reset();
    // Per-creature locations: cached on the pass for the shipping shader, call-local for
    // diagnostic variants. A reload bumps the generation and re-resolves them.
    PassUniformLocations<kSkinnedDrawUniformCount> diagnostic_draw_locations;
    const auto& draw_loc = ResolveUniformLocations((capture || surface) ? diagnostic_draw_locations
                                                                        : m_skinned_draw_locations,
                                                   *shader,
                                                   kSkinnedDrawUniformNames);
    const glm::mat4 skinned_view = camera.GetViewMatrix();
    const glm::vec2 skinned_taau_jit = ctx.taau_jitter_ndc; //  TAAU (0 when off)
    glm::mat4 skinned_proj = ctx.gbuffer_projection;
    if (!ctx.far_world_ladder) {
        skinned_proj = ReversedZPerspective(glm::radians(camera.Zoom),
                                            (float)ctx.screen_width / (float)ctx.screen_height,
                                            camera.GetNearPlane(),
                                            camera.GetFarPlane());
        skinned_proj[2][0] += skinned_taau_jit.x;
        skinned_proj[2][1] += skinned_taau_jit.y;
    }
    shader->setMat4("projection", skinned_proj);
    shader->setMat4("view", skinned_view);
    shader->setMat4("u_prev_view_proj", ctx.prev_view_proj); //  TAAU motion vectors
    shader->setVec2("u_inv_screen_size",
                    glm::vec2(1.0f / (float)ctx.screen_width, 1.0f / (float)ctx.screen_height));
    shader->setVec2("u_jitter_ndc", skinned_taau_jit);
    shader->setFloat("u_lodBias", //  render-scale mip bias
                     ctx.screen_width > 0u
                         ? std::log2((float)ctx.internal_w() / (float)ctx.screen_width)
                         : 0.0f);
    shader->setMat3("u_normalViewMatrix", glm::mat3(skinned_view));
    // Triplanar terrain arrays + LUT.
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, ctx.material_lut.id);
    shader->setInt("u_materialLUT", 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D_ARRAY, ctx.terrain_textures.id);
    shader->setInt("u_terrainTextures", 1);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D_ARRAY, ctx.terrain_normals.id);
    shader->setInt("u_terrainNormals", 2);
    // UV-mapped skinned-mesh texture array on unit 3. Skinned creatures
    // take the UV-sampled path (precedence over the terrain LUT triplanar path).
    glActiveTexture(GL_TEXTURE3);
    // Match the terrain/static paths: when no skinned texture array is loaded,
    // bind the terrain array as a valid fallback so unit 3's sampler2DArray is
    // never left referencing an empty unit (GL_INVALID_OPERATION "program
    // texture usage" otherwise — fires once per skinned draw). The albedo/normal
    // layers below resolve to -1 in that case, so the fallback is never sampled.
    glBindTexture(GL_TEXTURE_2D_ARRAY,
                  ctx.skinned_textures.id ? ctx.skinned_textures.id : ctx.terrain_textures.id);
    shader->setInt("u_skinnedTextures", 3);
    shader->setInt("u_skinnedAlbedoLayer", ctx.skinned_textures.id ? ctx.skinned_albedo_layer : -1);
    shader->setInt("u_skinnedNormalLayer", ctx.skinned_textures.id ? ctx.skinned_normal_layer : -1);
    // terrain PBR roughness-map: per-texel terrain roughness map (unit 4) — shared g_buffer.frag.
    glActiveTexture(GL_TEXTURE4);
    glBindTexture(GL_TEXTURE_2D_ARRAY,
                  ctx.terrain_roughness.id ? ctx.terrain_roughness.id : ctx.terrain_textures.id);
    shader->setInt("u_terrainRoughness", 4);
    shader->setInt("u_terrainRoughnessValid", ctx.terrain_roughness_valid);

    for (auto entity : view) {
        auto const& transform = view.get<const Components::TransformComponent>(entity);
        auto const& mesh_info = view.get<const Components::SkinnedMeshComponent>(entity);
        auto const& player = view.get<const anim::AnimationPlayerComponent>(entity);

        Mesh* mesh = lookup_mesh(mesh_info.meshPath, true, ctx.frozen_replay, input.root_path);
        if (!mesh || mesh->jointCount == 0)
            continue;

        // The  runtime emits 16 floats per joint; a palette that does
        // not match the mesh skeleton is a wiring bug, skip the draw.
        const std::size_t expected_floats = static_cast<std::size_t>(mesh->jointCount) * 16u;
        const bool body = m_bodyFrame && entity == m_bodyOwner;
        BodyDrawPlan plan;
        if (body) {
            plan = PlanBodyDraw(*m_bodyFrame, m_bodyPass, mesh->jointCount, mesh->indexCount);
        } else {
            plan.palette = player.palette;
            plan.ranges.front() = {0, mesh->indexCount};
        }
        if (plan.palette.size() != expected_floats)
            continue;

        glm::mat4 model = glm::translate(glm::mat4(1.0f), transform.position);
        model *= glm::mat4_cast(transform.rotation);
        model = glm::scale(model, transform.scale);
        if (body)
            model = m_bodyFrame->model;
        // Bind-pose bounds share the draw's complete model transform, with
        // the existing animation-sway padding applied to the world radius.
        if (!body &&
            InstanceSphereCulled(TransformInstanceSphere(model, mesh->boundingSphere, 1.5f),
                                 frustum_planes))
            continue;
        glUniformMatrix4fv(draw_loc[kSkinnedModel], 1, GL_FALSE, &model[0][0]);
        glUniform1i(draw_loc[kSkinnedMaterialId], static_cast<int>(mesh_info.materialId));
        //  per-creature albedo tint from the species base_color (white = no-op).
        glUniform3f(
            draw_loc[kSkinnedAlbedoTint], mesh_info.tintR, mesh_info.tintG, mesh_info.tintB);

        if (capture) {
            capture->write(*shader,
                           {.mesh_path = mesh_info.meshPath,
                            .shader_variant = input.far_selection.effective == FarWorldMode::Ladder
                                                  ? "skinned_mesh_ladder"
                                                  : "skinned_mesh",
                            .chunk = {},
                            .lod = 0,
                            .ownership = DiagnosticOwnership::Live,
                            .pass = DiagnosticPass::GBuffer,
                            .provenance = DiagnosticProvenance::Mesh});
        }
        SubmitSkinned(m_jointPaletteSSBO,
                      m_jointPaletteSSBOCapacityBytes,
                      plan,
                      mesh->vao,
                      ctx.frozen_replay,
                      &stats);
    }
}

} // namespace Luminumbra::Rendering
