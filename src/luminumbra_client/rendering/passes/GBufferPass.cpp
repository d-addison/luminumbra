#include "GBufferPass.h"
#include "../Canopy.h"
#include "../DiagnosticDrawTable.h"
#include "../FarTileVisibility.h"
#include "../FarWorldReplay.h"
#include "../GBufferTargets.h"
#include "../GroundPatch.h"
#include "../ImpostorCoverage.h"
#include "../KitLods.h"
#include "../SurfaceWeatherFrame.h"
#include "../kit/CreatureCoat.h"
#include "../rhi/DrawResources.h"
#include "../rhi/GBufferDraw.h"
#include "../rhi/ReadPixels.h"
#include "../rhi/SceneTextures.h"
#include "DebugViewPass.h"
#include "InstanceCullPass.h"
#include "ShadowPass.h"
#include "StaticDrawPass.h"
#include "core/Profiler.h"
#include "rendering/PerfLeverEnvironment.h"
#include <luminumbra/rendering/RenderView.h>
#include <luminumbra/rendering/StaticScene.h>
#include <stdexcept>

#include "../FarLodSystem.h"
#include "../FarWorldRenderer.h"
#include "../PassShaderLayouts.h" // enumerable ExpectedLayout registry
#include "../PropFireState.h"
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
#include <iterator>
#include <limits>
#include <mutex>
#include <numeric>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <utility> // std::pair for the LOD-resolve helper return

#include "luminumbra_common/animation/AnimationRuntime.h"
#include "luminumbra_common/animation/SkinLod.h"

namespace Luminumbra::Rendering {

// Render-only point BVH per prop region. Keys must describe content, independently of
// insertion order. Equal keys describe interchangeable instances. No GL or registry
// access in queries.
class TreeShadowCasterIndex {
public:
    struct Item {
        std::array<float, 2> position{};
        std::size_t key = 0;
        std::size_t prop = 0;
    };

private:
    struct Node {
        std::array<double, 2> low{INFINITY, INFINITY};
        std::array<double, 2> high{-INFINITY, -INFINITY};
        std::size_t key = std::numeric_limits<std::size_t>::max();
        std::size_t begin = 0, end = 0, left = 0, right = 0;
    };
    struct Part {
        std::vector<Item> items;
        std::vector<Node> nodes;
        std::uint64_t generation = 0;

        std::size_t BuildNode(std::size_t begin, std::size_t end) {
            const auto index = nodes.size();
            nodes.push_back({});
            nodes[index].begin = begin;
            nodes[index].end = end;
            for (std::size_t i = begin; i < end; ++i) {
                const auto& item = items[i];
                nodes[index].key = std::min(nodes[index].key, item.key);
                for (std::size_t axis = 0; axis < 2; ++axis) {
                    nodes[index].low[axis] =
                        std::min(nodes[index].low[axis], double{item.position[axis]});
                    nodes[index].high[axis] =
                        std::max(nodes[index].high[axis], double{item.position[axis]});
                }
            }
            if (end - begin > 1) {
                const auto& node = nodes[index];
                const std::size_t axis =
                    node.high[0] - node.low[0] >= node.high[1] - node.low[1] ? 0 : 1;
                const auto middle = begin + (end - begin) / 2;
                std::nth_element(items.begin() + static_cast<std::ptrdiff_t>(begin),
                                 items.begin() + static_cast<std::ptrdiff_t>(middle),
                                 items.begin() + static_cast<std::ptrdiff_t>(end),
                                 [axis](const Item& a, const Item& b) {
                                     return a.position[axis] != b.position[axis]
                                                ? a.position[axis] < b.position[axis]
                                                : a.key < b.key;
                                 });
                const auto left = BuildNode(begin, middle);
                const auto right = BuildNode(middle, end);
                nodes[index].left = left;
                nodes[index].right = right;
            }
            return index;
        }
    };
    using Parts = std::map<StaticPropRegionKey, Part>;
    using PartEntry = Parts::value_type;
    struct Entry {
        double squared = 0;
        const PartEntry* part = nullptr;
        std::size_t key = 0, node = 0;
    };
    static bool Later(const Entry& a, const Entry& b) {
        if (a.squared != b.squared)
            return a.squared > b.squared;
        return std::tie(a.part->first, a.key) > std::tie(b.part->first, b.key);
    }

public:
    struct Search {
        void Reset() {
            frontier.clear();
            offset = 0;
            windowed = false;
        }
        bool References(StaticPropRegionKey key) const {
            if (!windowed || frontier.empty()) {
                return false;
            }
            const auto dx = std::int64_t{key.first} - std::int64_t{origin.first};
            const auto dz = std::int64_t{key.second} - std::int64_t{origin.second};
            return dx >= -1 && dx <= 1 && dz >= -1 && dz <= 1;
        }

    private:
        friend class TreeShadowCasterIndex;
        std::vector<Entry> frontier;
        std::size_t offset = 0;
        bool windowed = false;
        StaticPropRegionKey origin{};
        std::uint64_t clearGeneration = 0;
        std::uint64_t indexGeneration = 0;
        std::array<std::uint64_t, 9> regionGenerations{};
    };

    void Clear() {
        ++m_clearGeneration;
        ++m_generation;
        m_search.Reset();
        m_parts.clear();
    }
    void Build(StaticPropRegionKey region, std::vector<Item> items) {
        const auto existing = m_parts.find(region);
        if (items.empty()) {
            if (existing != m_parts.end()) {
                ++m_generation;
                m_search.Reset();
                m_parts.erase(existing);
            }
            return;
        }
        Part replacement;
        if (items.size() > replacement.nodes.max_size() / 2)
            throw std::length_error("Tree caster index too large");
        replacement.items = std::move(items);
        replacement.BuildNode(0, replacement.items.size());
        replacement.generation = ++m_generation;
        if (existing != m_parts.end()) {
            // std::map keeps unrelated node addresses stable; per-part generations let
            // paused windowed walks invalidate only when their 3x3 neighborhood changes.
            m_search.Reset();
            existing->second = std::move(replacement);
        } else {
            m_parts.emplace(region, std::move(replacement));
        }
    }

    // Every popped node, including internal nodes and rejected leaves, consumes one
    // work unit. At most budget nodes are popped and at most 2*budget entries are pushed
    // beyond one root per region in range, regardless of the population of a region.
    // Nodes sort by horizontal distance lower bound, then region, then minimum content
    // key. The initial walk therefore visits an exact prefix up to the work cutoff.
    template<class Visitor>
    std::size_t Visit(const std::array<float, 2>& camera,
                      float distance,
                      std::size_t budget,
                      Visitor&& visitor) {
        return Visit(camera, distance, budget, std::forward<Visitor>(visitor), nullptr, m_search);
    }

    template<class Visitor, class PrepareAdjacent>
    std::size_t Visit(const std::array<float, 2>& camera,
                      float distance,
                      std::size_t budget,
                      Visitor&& visitor,
                      PrepareAdjacent prepareAdjacent,
                      Search& search) {
        if (!std::isfinite(camera[0]) || !std::isfinite(camera[1]) || !std::isfinite(distance) ||
            distance < 0 || budget == 0)
            return 0;
        const double limit = double{distance} * distance;
        const auto enqueue = [&](const PartEntry& part, std::size_t node) {
            const auto& bounds = part.second.nodes[node];
            double squared = 0;
            for (std::size_t axis = 0; axis < 2; ++axis) {
                const double delta = std::max({0.0,
                                               bounds.low[axis] - camera[axis],
                                               double{camera[axis]} - bounds.high[axis]});
                squared += delta * delta;
            }
            if (squared <= limit) {
                search.frontier.push_back({squared, &part, bounds.key, node});
                std::push_heap(search.frontier.begin(), search.frontier.end(), Later);
            }
        };
        if constexpr (!std::is_same_v<PrepareAdjacent, std::nullptr_t>) {
            // A search within one region width touches at most nine roots, regardless
            // of how much of the distant world is resident.
            const auto origin = StaticPropRegionOf(camera[0], camera[1]);
            if (origin.first == std::numeric_limits<int>::min()) {
                search.Reset();
                return 0;
            }
            if (!search.frontier.empty()) {
                if (!search.windowed || search.clearGeneration != m_clearGeneration ||
                    search.origin != origin) {
                    search.Reset();
                } else if (search.indexGeneration != m_generation) {
                    if (RegionGenerations(origin) != search.regionGenerations) {
                        search.Reset();
                    } else {
                        search.indexGeneration = m_generation;
                    }
                }
            }
            // After a cutoff the queued subtrees partition all remaining leaves.
            // Scan their contiguous runs without growing the heap across frames.
            // A distance rejection here applies only to the individual leaf.
            if (!search.frontier.empty()) {
                std::size_t scanned = 0;
                while (!search.frontier.empty() && scanned < budget) {
                    const auto& entry = search.frontier.front();
                    const auto& part = entry.part->second;
                    const auto& node = part.nodes[entry.node];
                    (void)visitor(part.items[node.begin + search.offset].prop);
                    ++scanned;
                    if (++search.offset == node.end - node.begin) {
                        std::pop_heap(search.frontier.begin(), search.frontier.end(), Later);
                        search.frontier.pop_back();
                        search.offset = 0;
                    }
                }
                return scanned;
            }
            // Finish any rebuilds before retaining pointers to the new parts.
            for (int dx = -1; dx <= 1; ++dx) {
                for (int dz = -1; dz <= 1; ++dz) {
                    prepareAdjacent(StaticPropRegionKey{origin.first + dx, origin.second + dz});
                }
            }
            search.windowed = true;
            search.origin = origin;
            search.clearGeneration = m_clearGeneration;
            search.indexGeneration = m_generation;
            search.regionGenerations = RegionGenerations(origin);
            for (int dx = -1; dx <= 1; ++dx) {
                for (int dz = -1; dz <= 1; ++dz) {
                    const StaticPropRegionKey key{origin.first + dx, origin.second + dz};
                    const auto part = m_parts.find(key);
                    if (part != m_parts.end()) {
                        enqueue(*part, 0);
                    }
                }
            }
        } else {
            (void)prepareAdjacent;
            search.Reset();
            for (const auto& part : m_parts) {
                enqueue(part, 0);
            }
        }
        std::size_t visits = 0;
        while (!search.frontier.empty() && visits < budget) {
            std::pop_heap(search.frontier.begin(), search.frontier.end(), Later);
            const auto entry = search.frontier.back();
            search.frontier.pop_back();
            ++visits;
            const auto& node = entry.part->second.nodes[entry.node];
            if (node.end - node.begin == 1) {
                if (!visitor(entry.part->second.items[node.begin].prop)) {
                    search.Reset();
                    break;
                }
            } else {
                enqueue(*entry.part, node.left);
                enqueue(*entry.part, node.right);
            }
        }
        return visits;
    }

private:
    std::array<std::uint64_t, 9> RegionGenerations(StaticPropRegionKey origin) const {
        std::array<std::uint64_t, 9> result{};
        std::size_t slot = 0;
        for (int dx = -1; dx <= 1; ++dx) {
            for (int dz = -1; dz <= 1; ++dz) {
                const auto part =
                    m_parts.find(StaticPropRegionKey{origin.first + dx, origin.second + dz});
                result[slot++] = part == m_parts.end() ? 0 : part->second.generation;
            }
        }
        return result;
    }

    Parts m_parts;
    Search m_search;
    std::uint64_t m_clearGeneration = 1;
    std::uint64_t m_generation = 1;
};

struct GBufferPass::BushCasters {
    // Only draw inputs participate in depth reuse. No surface colours or ECS IDs.
    struct Batch {
        Rhi::GeometryHandle mesh;
        std::uint32_t indices = 0;
        ShadowCasterMaterial material;
        int fade = 0;
        std::vector<glm::mat4> models;
        bool operator==(const Batch&) const = default;
    };
    struct Candidate {
        std::size_t slot;
        const Mesh* mesh;
        float score;
        std::size_t order;
        float coverage;
        float independent;
        float range;
        bool shared;   // Eligible in both light volumes.
        float handoff; // This layer's previous coverage before the distance taper.
    };
    // Keep slot ownership separate from spatial coverage. A caster moving back
    // from a split must recover its coverage even with a stationary clock.
    struct Reservation {
        entt::entity entity;
        float coverage;
        std::size_t candidate;
        float handoff;
        bool retiring;
    };
    struct ViewKey {
        std::uint64_t frame = 0;
        float time = 0.f;
        glm::vec3 camera{0.f};
        glm::vec3 forward{0.f};
        glm::vec3 light{0.f};
        glm::vec2 splits{0.f};
        std::array<glm::mat4, kTreeCasterCascades> matrices{{glm::mat4{1.f}, glm::mat4{1.f}}};

        bool operator==(const ViewKey&) const = default;

        bool jumpedFrom(const ViewKey& previous) const {
            return glm::distance(camera, previous.camera) > ShadowCascadeSchedule::kJumpDistanceM;
        }
        bool searchMovedFrom(const ViewKey& previous) const {
            constexpr float bucket = ShadowCascadeSchedule::kLightDriftChord;
            return glm::floor(camera) != glm::floor(previous.camera) || splits != previous.splits ||
                   glm::floor(light / bucket) != glm::floor(previous.light / bucket) ||
                   glm::dot(forward, previous.forward) < ShadowCascadeSchedule::kSnapTurnCosine;
        }
    };
    struct CasterHistory {
        std::array<std::vector<Reservation>, kTreeCasterCascades> layers;

        void clear() {
            for (auto& layer : layers) {
                layer.clear();
            }
        }
        void beginFrame() {
            for (auto& layer : layers) {
                for (auto& reservation : layer) {
                    reservation.candidate = 0;
                }
            }
        }
        void erase(const std::unordered_set<entt::entity>& entities) {
            const auto removed = [&](const Reservation& item) {
                return entities.contains(item.entity);
            };
            for (auto& layer : layers) {
                std::erase_if(layer, removed);
            }
        }
    };
    struct FadeClock {
        struct Step {
            bool reset = false;
            bool resetSearch = false;
            float elapsed = 0.f;
            bool changed = false;

            float fadeStep(bool regionChanged) const {
                return elapsed == 0.f && (changed || regionChanged)
                           ? .125f
                           : std::clamp(elapsed / .16f, 0.f, .25f);
            }
        };

        bool valid = false;
        ViewKey last;
        // Highest consecutive offscreen frame index observed after last.frame.
        std::uint64_t offscreenEnd = 0;
        std::uint64_t regionRevision = 0;

        void reset() {
            *this = {};
        }

        void noteOffscreenFrame(std::uint64_t frame) {
            if (valid && offscreenEnd != std::numeric_limits<std::uint64_t>::max() &&
                frame == offscreenEnd + 1) {
                offscreenEnd = frame;
            }
        }

        bool continues(std::uint64_t frame) const {
            if (!valid) {
                return false;
            }
            constexpr auto maxFrame = std::numeric_limits<std::uint64_t>::max();
            return frame == last.frame || (last.frame != maxFrame && frame == last.frame + 1) ||
                   frame == offscreenEnd || (offscreenEnd != maxFrame && frame == offscreenEnd + 1);
        }

        bool compatibleWith(std::uint64_t frame, const glm::vec3& camera) const {
            return valid && continues(frame) &&
                   glm::distance(camera, last.camera) <= ShadowCascadeSchedule::kJumpDistanceM;
        }

        Step advance(const ViewKey& next) {
            const bool gap = !continues(next.frame);
            const bool resetHistory =
                !valid || gap || next.time < last.time || next.jumpedFrom(last);
            const bool resetSearch = resetHistory || next.searchMovedFrom(last);
            const float elapsed = valid ? next.time - last.time : 0.f;
            const bool changed = !valid || next != last;
            valid = true;
            last = next;
            offscreenEnd = next.frame;
            return {.reset = resetHistory,
                    .resetSearch = resetSearch,
                    .elapsed = elapsed,
                    .changed = changed};
        }
    };
    struct LiveState {
        CasterHistory history;
        TreeShadowCasterIndex::Search search;
        FadeClock clock;

        void clear() {
            history.clear();
            search.Reset();
            clock.reset();
        }
    };
    struct CaptureDispatchKey {
        ViewKey view;
        std::uint64_t sceneRevision = 0;
        Rhi::TextureHandle staticModelTextureArray{};
        bool hasStaticModelTex = false;
        const void* worldSystem = nullptr;

        bool operator==(const CaptureDispatchKey&) const = default;
    };
    struct CaptureState {
        bool active = false;
        CasterHistory history;
        TreeShadowCasterIndex::Search search;
        ViewKey lastView;
        std::optional<CaptureDispatchKey> prepared;

        void clear() {
            active = false;
            history.clear();
            search.Reset();
            lastView = {};
            prepared.reset();
        }

        bool canReuse(const CaptureDispatchKey& key) const {
            return active && prepared && *prepared == key;
        }

        void enterOrAdvance(const ViewKey& next, const LiveState& live) {
            constexpr auto maxFrame = std::numeric_limits<std::uint64_t>::max();
            const bool entering = !active;
            const bool gap = !entering && next.frame != lastView.frame &&
                             (lastView.frame == maxFrame || next.frame != lastView.frame + 1);
            const bool resetHistory =
                entering || gap || next.time < lastView.time || next.jumpedFrom(lastView);
            const bool resetSearch = resetHistory || next.searchMovedFrom(lastView);
            if (resetSearch) {
                search.Reset();
            }
            if (resetHistory) {
                history.clear();
                if (live.clock.compatibleWith(next.frame, next.camera)) {
                    history = live.history;
                }
            }
            active = true;
            lastView = next;
            prepared.reset();
        }
    };
    struct Layer {
        glm::vec4 planes[6]{};
        std::vector<BushCaster> selected;
        std::vector<Candidate> candidates;
        std::vector<Batch> batches, next;
        std::uint64_t revision = 0;
        float stopDistance = 0;

        void begin(const glm::mat4& lightSpace) {
            PassGl::ExtractFrustumPlanes(lightSpace, planes, PassGl::ClipDepth::NegativeOneToOne);
            candidates.clear();
            selected.clear();
            stopDistance = 0;
        }

        void consider(std::vector<Reservation>& history,
                      std::size_t slot,
                      entt::entity entity,
                      const Mesh* mesh,
                      float distance,
                      float independent,
                      float range,
                      bool shared) {
            const auto old = std::ranges::lower_bound(history, entity, {}, &Reservation::entity);
            float coverage = 0;
            float handoff = 0.f;
            if (old != history.end() && old->entity == entity) {
                old->candidate = SIZE_MAX; // Already reached by the walk.
                coverage = old->coverage;
                handoff = old->handoff;
            }
            // A challenger must get appreciably closer before an incumbent retires.
            constexpr float hysteresis = .75f;
            const float score = distance + (coverage > 0 ? 0.f : hysteresis);
            if (candidates.size() < kBushCasterBudget) {
                stopDistance = std::max(stopDistance, score);
            }
            candidates.push_back({slot,
                                  mesh,
                                  score,
                                  candidates.size(),
                                  coverage,
                                  independent,
                                  range,
                                  shared,
                                  handoff});
        }

        bool fullBefore(float horizontal) const {
            return candidates.size() >= kBushCasterBudget && horizontal > stopDistance;
        }

        void select(const GBufferPass& pass, std::vector<Reservation>& history, float step);
        void batch(const GBufferPass& pass,
                   std::vector<Reservation>& history,
                   const std::vector<Reservation>& other,
                   const ShadowCasterView& view,
                   float step);
    };
    struct Region {
        std::size_t count = 0;
        std::size_t treeNames = 0;
        std::uint64_t generation = 0;
        std::uint64_t revision = 0;
    };
    std::map<StaticPropRegionKey, Region> regions;
    std::uint64_t meshGeneration = 1;
    std::uint64_t regionRevision = 0;
    std::uint64_t sceneRevision = 1;
    bool enabled = true;
    TreeShadowCasterIndex index;
    std::array<Layer, kTreeCasterCascades> layers;
    LiveState live;
    CaptureState capture;
    std::size_t visits = 0;

    void resetSearches() {
        live.search.Reset();
        capture.search.Reset();
        capture.prepared.reset();
    }

    void invalidateRegion(StaticPropRegionKey key) {
        ++sceneRevision;
        capture.prepared.reset();
        if (live.search.References(key)) {
            live.search.Reset();
        }
        if (capture.search.References(key)) {
            capture.search.Reset();
        }
    }

    void clearHistories() {
        live.clear();
        capture.clear();
        ++sceneRevision;
    }

    bool tree_owns(const CachedStaticProp& prop) const {
        return prop.impostorTree && (!enabled || !prop.bush);
    }
};

GBufferPass::ShadowCasterMaterial
GBufferPass::classify_shadow_caster(const std::string& basePath,
                                    const Mesh& mesh,
                                    float windStrength,
                                    const ShadowCasterView& view) {
    const auto* texture = view.static_model_tex ? view.static_model_tex(basePath) : nullptr;
    if (texture && view.static_model_texture_array) {
        return {.albedo = texture->maps[0] ? texture->maps[0] : view.static_model_texture_array,
                .alpha_test = texture->alphaTest ? 3 : 0,
                .albedo_layer = texture->albedoLayer,
                .two_sided = texture->doubleSided,
                .wind_strength = windStrength};
    }
    // Match geometry_pass_static_meshes, including its procedural fallback when no array exists.
    const bool isLeaf = basePath.ends_with("_leaf");
    const bool isBush = basePath.starts_with("procgen://bush_");
    const bool leafCards = isLeaf || isBush;
    return {.albedo = view.static_model_texture_array,
            .alpha_test = leafCards ? 2 : 0,
            .albedo_layer = -1,
            .two_sided = leafCards,
            .wind_strength = mesh.hasWind ? windStrength : (leafCards ? 0.85f : 0.0f)};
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
    m_creatureCastersReady = false;
    m_bodyFrame = std::move(frame);
    m_bodyOwner = owner;
    m_bodyPass = pass;
}

namespace {
glm::vec4 DrawMorphWeights(const Mesh& mesh,
                           const luminumbra::animation::AnimationPlayerComponent* player) {
    glm::vec4 result(0.0f);
    const auto& binding = mesh.morph;
    const bool matched = player && player->skeleton &&
                         player->skeleton->morph.count == binding.count &&
                         player->skeleton->morph.signature == binding.signature;
    const auto& weights = matched ? player->pose.morphWeights : binding.defaults;
    for (uint32_t i = 0; i < binding.count; ++i) {
        result[static_cast<int>(i)] = static_cast<float>(weights[i]) / 255.0f;
    }
    return result;
}

// The camera and the shadow of one actor must agree on where it stands.
glm::mat4 SkinnedModel(const Components::TransformComponent& transform,
                       const Components::SkinnedMeshComponent& mesh) {
    glm::mat4 model = glm::translate(glm::mat4(1.0f), transform.position);
    model *= glm::mat4_cast(transform.rotation) * mesh.drawOffset;
    return glm::scale(model, transform.scale);
}

// The local eye hides an interior range authored against the full mesh. An observer
// uses ordinary camera distance even though this actor still owns the first slot.
struct SkinView {
    glm::mat4 model;
    float distance;
    bool first_person;

    std::size_t level(const Mesh& mesh) const {
        return first_person ? 0
                            : luminumbra::animation::SelectSkinLod(distance, mesh.skinLods.size());
    }
};

SkinView PlaceBody(const glm::vec3& camera, const BodyViewFrame& frame, BodyPass pass) {
    return {frame.model,
            glm::distance(camera, glm::vec3(frame.model[3])),
            pass == BodyPass::Local && !frame.third_person};
}

SkinView PlaceSkin(const glm::vec3& camera,
                   const BodyViewFrame* frame,
                   BodyPass pass,
                   const Components::TransformComponent& transform,
                   const Components::SkinnedMeshComponent& mesh) {
    if (frame) {
        return PlaceBody(camera, *frame, pass);
    }
    const auto model = SkinnedModel(transform, mesh);
    return {model, glm::distance(camera, glm::vec3(model[3])), false};
}

BodyDrawPlan SkinPlan(const Mesh& mesh,
                      const BodyViewFrame* frame,
                      BodyPass pass,
                      const luminumbra::animation::AnimationPlayerComponent& player) {
    if (frame) {
        return PlanBodyDraw(*frame, pass, mesh.jointCount, mesh.indexCount);
    }
    BodyDrawPlan plan;
    plan.palette = player.palette;
    plan.ranges.front() = {0, mesh.indexCount};
    return plan;
}
} // namespace

bool GBufferPass::aiming_down_sights() const {
    return m_bodyFrame && m_bodyPass == BodyPass::Local && m_bodyFrame->aiming_down_sights;
}

void GBufferPass::prepare_shadow_casters(const RenderContext& ctx,
                                         entt::registry& registry,
                                         bool impostors,
                                         const std::shared_ptr<const StaticDrawSnapshot>& authored,
                                         const TexturePoolConfig& pool) {
    RecycleStaticCasters(m_authoredCasters, m_authoredCasterScratch, kTreeCasterGroupBudget);
    prepare_static_props(registry, ctx.frozen_replay);
    m_shadowCasterGroups.clear();
    m_shadowCasterPositions.clear();
    m_shadowCasterPreparedVisits = 0;
    m_bodyCaster = nullptr;
    if (m_bodyFrame && !ctx.frozen_replay && registry.valid(m_bodyOwner) && m_palette.handle() &&
        m_bodyShader) {
        const auto* info = registry.try_get<Components::SkinnedMeshComponent>(m_bodyOwner);
        const auto found =
            info ? m_skinnedMeshCache.find(info->meshPath) : m_skinnedMeshCache.end();
        const Mesh* mesh = found != m_skinnedMeshCache.end() ? found->second.get() : nullptr;
        if (mesh &&
            !PlanBodyDraw(*m_bodyFrame, BodyPass::Shadow, mesh->jointCount, mesh->indexCount)
                 .palette.empty() &&
            m_bodyFrame->palette.size() * sizeof(float) <= m_palette.capacity_bytes()) {
            if (m_bodyShader->IsValid()) {
                m_bodyCaster = mesh;
                m_bodyMorphWeights = DrawMorphWeights(
                    *mesh,
                    registry.try_get<luminumbra::animation::AnimationPlayerComponent>(m_bodyOwner));
                const auto eye =
                    ctx.camera ? ctx.camera->Position : glm::vec3(m_bodyFrame->model[3]);
                m_bodyCasterLevel = PlaceBody(eye, *m_bodyFrame, m_bodyPass).level(*mesh);
            }
        }
    }
    if (!ctx.camera || ctx.frozen_replay)
        return;
    const auto& camera = ctx.camera->Position;
    constexpr auto instances = kTreeCasterInstanceBudget / kTreeCasterCascades;
    // Leave at most eight complete four-part outfits and eight material groups.
    // With no eligible equipment the forest retains its full budget.
    std::size_t reserve = 0;
    if (authored && m_authored_pass && authored->equipment_count <= authored->draws.size()) {
        for (const auto& draw : std::span(authored->draws).last(authored->equipment_count)) {
            if (StaticCasterDistanceSquared(draw, camera) <=
                    kTreeCasterMaxDistance * kTreeCasterMaxDistance &&
                ++reserve == 32)
                break;
        }
    }
    const auto treeGroups = kTreeCasterGroupBudget - (std::min)(reserve, std::size_t{8});
    std::size_t selected = 0;
    m_shadowCasterPreparedVisits = m_treeCasterIndex->Visit(
        {camera.x, camera.z},
        kTreeCasterMaxDistance,
        kTreeCasterCandidateBudget,
        [&](std::size_t index) {
            const auto& cp = m_staticPropCache[index];
            if (!static_prop_supported(ctx, cp))
                return true;
            const auto& basePath = m_propMeshPaths[cp.materialPathIndex];
            // Atlas billboards have no caster mesh; use mesh LOD2 for that band,
            // as the camera's mesh fallback does. Other procedural trees clamp to LOD2.
            const auto choice =
                prop_level(cp, glm::length(cp.position - camera), impostors, ctx.lod_view);
            const int lod = std::min(2, choice.level);
            // Match the camera's resident fallback chain, then try the closest resident
            // LOD (lower detail index wins ties). Never request or load a missing mesh.
            Mesh* mesh = nullptr;
            const std::string* drawPath = nullptr;
            int residentLevel = 0;
            const auto probe = [&](int level) {
                if (mesh)
                    return;
                const auto& path = m_propLodPaths[cp.pathIndex][static_cast<std::size_t>(level)];
                const auto found = m_meshCache.find(path);
                if (found != m_meshCache.end() && found->second) {
                    mesh = found->second.get();
                    drawPath = &path;
                    residentLevel = level;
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
                mesh->indexCount >
                    static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max()))
                return true;
            auto batch = std::find_if(
                m_shadowCasterGroups.begin(), m_shadowCasterGroups.end(), [&](const auto& group) {
                    return group.mesh == mesh && group.basePath == basePath &&
                           group.materialId == cp.materialId;
                });
            if (batch == m_shadowCasterGroups.end()) {
                // Stop at the first new group over the draw cap: retained instances
                // remain a distance-ordered prefix, rather than admitting later trees.
                if (m_shadowCasterGroups.size() == treeGroups)
                    return false;
                m_shadowCasterGroups.push_back({.mesh = mesh,
                                                .drawPath = *drawPath,
                                                .basePath = basePath,
                                                .materialId = cp.materialId,
                                                .mats = {},
                                                .surfaces = {},
                                                .selection = {},
                                                .active = true,
                                                .residentLevel = residentLevel});
                batch = std::prev(m_shadowCasterGroups.end());
                if (cp.canopy)
                    batch->windStrength = cp.canopy->windStrength;
            }
            batch->mats.push_back(cp.model);
            m_shadowCasterPositions.push_back(cp.position);
            return ++selected < instances - reserve;
        });
    release_anchor_chunks();
    if (authored && m_authored_pass) {
        SelectStaticCasters(*authored,
                            camera,
                            {kTreeCasterMaxDistance,
                             instances - m_shadowCasterPositions.size(),
                             kTreeCasterGroupBudget - m_shadowCasterGroups.size()},
                            m_authoredCasterScratch,
                            m_authoredCasters);
        const auto equipment = m_authoredCasterScratch.equipment_groups;
        if (equipment && ctx.render_view) {
            try {
                m_authored_pass->PrepareCasters(*ctx.render_view, authored, pool);
            } catch (...) {
                m_authoredCasters.clear();
                throw;
            }
        }
    }
}

const Mesh* GBufferPass::bush_caster_mesh(const CachedStaticProp& prop) const {
    const auto& path = m_propLodPaths[prop.pathIndex][kBushCasterLevel];
    const auto found = m_meshCache.find(path);
    const auto* mesh = found == m_meshCache.end() ? nullptr : found->second.get();
    if (!mesh || !mesh->indexCount || mesh->indexCount % 3u != 0 ||
        mesh->indexCount > 3u * kBushCasterTriangles) {
        return nullptr;
    }
    return mesh;
}

namespace {
// Lighting chooses a cascade at the receiver. Sweep the wind-expanded bounds
// along the light ray, limiting grazing rays to the split range.
float BushSplitClearance(const glm::vec4& sphere,
                         float height,
                         const ShadowPassInput& input,
                         float split,
                         bool bothSides) {
    const auto& light = input.light_direction;
    const float length = std::min(split, height / std::max(-light.y, .0001f));
    const float depth = glm::dot(glm::vec3(sphere) - input.camera_position, input.camera_forward);
    const float end = depth + length * glm::dot(light, input.camera_forward);
    const float before = split - std::max(depth, end);
    return (bothSides ? std::max(before, std::min(depth, end) - split) : before) - sphere.w;
}
} // namespace

void GBufferPass::note_offscreen_bush_frame(std::uint64_t frame) {
    if (m_bushCasters && m_bushCasters->enabled) {
        m_bushCasters->live.clock.noteOffscreenFrame(frame);
    }
}

void GBufferPass::prepare_bush_casters(const RenderContext& ctx,
                                       const ShadowPassInput& input,
                                       glm::vec2 splits,
                                       std::span<const glm::mat4> matrices) {
    auto& bushes = *m_bushCasters;
    if (!bushes.enabled) {
        return;
    }
    const auto& camera = input.camera_position;
    BushCasters::ViewKey viewKey{
        .frame = input.frame_index,
        .time = ctx.time_seconds,
        .camera = camera,
        .forward = input.camera_forward,
        .light = input.light_direction,
        .splits = splits,
        .matrices = {},
    };
    for (std::size_t i = 0; i < bushes.layers.size(); ++i) {
        viewKey.matrices[i] = i < matrices.size() ? matrices[i] : input.light_space_matrices.at(i);
    }
    // Captures use their own state, seed from compatible live incumbents, reuse
    // identical dispatches of one prepared frame, and never mutate live state.
    const bool isCapture = input.force_full_refresh;
    BushCasters::CaptureDispatchKey dispatchKey;
    BushCasters::FadeClock::Step liveTick;
    if (isCapture) {
        bushes.live.clock.noteOffscreenFrame(viewKey.frame);
        dispatchKey = {.view = viewKey,
                       .sceneRevision = bushes.sceneRevision,
                       .staticModelTextureArray = input.static_model_texture_array,
                       .hasStaticModelTex = static_cast<bool>(input.static_model_tex),
                       .worldSystem = ctx.world_system};
        if (bushes.capture.canReuse(dispatchKey)) {
            bushes.visits = 0;
            return;
        }
        bushes.capture.enterOrAdvance(viewKey, bushes.live);
    } else {
        bushes.capture.clear();
        liveTick = bushes.live.clock.advance(viewKey);
        if (liveTick.resetSearch) {
            bushes.live.search.Reset();
        }
        if (liveTick.reset) {
            bushes.live.history.clear();
        }
    }

    auto& history = isCapture ? bushes.capture.history : bushes.live.history;
    auto& search = isCapture ? bushes.capture.search : bushes.live.search;
    history.beginFrame();
    for (std::size_t i = 0; i < bushes.layers.size(); ++i) {
        bushes.layers[i].begin(viewKey.matrices[i]);
    }

    bool regionChanged = false;
    std::uint64_t seenRegionRevision = bushes.live.clock.regionRevision;
    const auto prepareRegion = [&](StaticPropRegionKey key) {
        auto region = bushes.regions.find(key);
        if (region != bushes.regions.end()) {
            if (region->second.generation != bushes.meshGeneration) {
                index_caster_region(key, true);
                region->second.generation = bushes.meshGeneration;
                region->second.revision = ++bushes.regionRevision;
            }
            if (!isCapture && region->second.revision > bushes.live.clock.regionRevision) {
                regionChanged = true;
                seenRegionRevision = std::max(seenRegionRevision, region->second.revision);
            }
        }
    };
    const auto consider = [&](std::size_t slot, int only) {
        const auto& prop = m_staticPropCache[slot];
        const auto offset = prop.position - camera;
        const float horizontal = glm::length(glm::vec2(offset.x, offset.z));
        if (only < 0 && std::ranges::all_of(bushes.layers, [&](const auto& layer) {
                return layer.fullBefore(horizontal);
            })) {
            return false; // The horizontal BVH distance bounds every remaining 3D score.
        }
        if (horizontal > kStaticPropRegionSize || !prop.bush) {
            return true;
        }
        const auto* mesh = bush_caster_mesh(prop);
        if (!mesh) {
            return true;
        }
        auto sphere = TransformInstanceSphere(prop.model, mesh->boundingSphere, 1.f);
        const float height = std::max(0.f, sphere.y + sphere.w - prop.position.y);
        // windSway displaces in (1, 0, .6) by at most .085 per unit of local height.
        const float localHeight = mesh->boundingSphere.y + mesh->boundingSphere.w;
        sphere.w += .10f * std::max(1.f, localHeight);
        const float range =
            glm::smoothstep(0.f, 4.f, BushSplitClearance(sphere, height, input, splits.y, false));
        if (range == 0.f) {
            return true;
        }
        // Blend from the shared coverage to each layer's own coverage over two
        // metres. Keep the frustum test tight so clipped bushes cannot take slots.
        const float clearance = BushSplitClearance(sphere, height, input, splits.x, true);
        const float independent = glm::smoothstep(0.f, 2.f, clearance);
        auto& [first, second] = bushes.layers;
        const bool inFirst = !InstanceSphereCulled(sphere, first.planes);
        const bool inSecond = !InstanceSphereCulled(sphere, second.planes);
        if ((inFirst || inSecond) && static_prop_supported(ctx, prop)) {
            const float distance = glm::length(offset);
            if (inFirst && (only < 0 || only == 0)) {
                first.consider(history.layers[0],
                               slot,
                               prop.entity,
                               mesh,
                               distance,
                               independent,
                               range,
                               inSecond);
            }
            if (inSecond && (only < 0 || only == 1)) {
                second.consider(history.layers[1],
                                slot,
                                prop.entity,
                                mesh,
                                distance,
                                independent,
                                range,
                                inFirst);
            }
        }
        return true;
    };
    bushes.visits = bushes.index.Visit(
        {camera.x, camera.z},
        kStaticPropRegionSize,
        kBushCasterCandidateBudget,
        [&](std::size_t slot) { return consider(slot, -1); },
        prepareRegion,
        search);
    if (!isCapture) {
        bushes.live.clock.regionRevision = seenRegionRevision;
    }
    // Fade over 160 ms, or one eighth per changed view with a fixed clock.
    // A still must finish both retirement and admission in its only submission.
    const float step = isCapture ? 1.f : liveTick.fadeStep(regionChanged);
    for (std::size_t i = 0; i < bushes.layers.size(); ++i) {
        // Recheck the incumbents and at most one waiting challenger per slot.
        for (const auto& old : history.layers[i]) {
            if (old.candidate != SIZE_MAX) {
                const auto slot = m_staticPropSlots.find(old.entity);
                if (slot != m_staticPropSlots.end()) {
                    consider(slot->second, static_cast<int>(i));
                }
            }
        }
        bushes.layers[i].select(*this, history.layers[i], step);
    }
    release_anchor_chunks();
    const ShadowCasterView view{.camera_position = camera,
                                .time_seconds = ctx.time_seconds,
                                .static_model_texture_array = input.static_model_texture_array,
                                .static_model_tex = input.static_model_tex};
    static_assert(kTreeCasterCascades == 2);
    auto& [first, second] = bushes.layers;
    first.batch(*this, history.layers[0], history.layers[1], view, step);
    second.batch(*this, history.layers[1], history.layers[0], view, step);
    if (isCapture) {
        bushes.capture.prepared = dispatchKey;
    }
}

void GBufferPass::BushCasters::Layer::select(const GBufferPass& pass,
                                             std::vector<Reservation>& history,
                                             float step) {
    const auto count = std::min(kBushCasterBudget, candidates.size());
    if (count < candidates.size()) {
        // A resumed search can encounter equal incumbents in a different order.
        // Keep retiring the same one until its slot is free.
        std::partial_sort(candidates.begin(),
                          candidates.begin() + static_cast<std::ptrdiff_t>(count),
                          candidates.end(),
                          [](const Candidate& a, const Candidate& b) {
                              if (a.score == b.score && a.coverage != b.coverage) {
                                  return a.coverage > b.coverage;
                              }
                              return std::tie(a.score, a.order) < std::tie(b.score, b.order);
                          });
    }
    history.clear();
    const auto reserve = [&](std::size_t i, float coverage) {
        const auto& item = candidates[i];
        history.push_back(
            {pass.m_staticPropCache[item.slot].entity, coverage, i, item.handoff, i >= count});
    };
    // A retiring caster still owns its slot until the last stipple disappears.
    // Give the vacancies to the nearest challengers, fading them in as well.
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        const auto& item = candidates[i];
        if (item.coverage > 0) {
            const float amount =
                i < count ? std::min(1.f, item.coverage + step) : item.coverage - step;
            if (amount > 0) {
                reserve(i, amount);
            }
        }
    }
    for (std::size_t i = 0; i < count; ++i) {
        if (candidates[i].coverage == 0) {
            // Remember waiting winners at zero. Any vacancy starts the same fade,
            // with one stipple sample even if the clock has not advanced.
            const float start = step > 0.f ? step : 1.f / 16.f;
            reserve(i, history.size() < kBushCasterBudget ? start : 0.f);
        }
    }
    std::ranges::sort(history, {}, &Reservation::entity);
}

void GBufferPass::BushCasters::Layer::batch(const GBufferPass& pass,
                                            std::vector<Reservation>& history,
                                            const std::vector<Reservation>& other,
                                            const ShadowCasterView& view,
                                            float step) {
    std::size_t groups = 0;
    for (auto& slot : history) {
        if (slot.coverage == 0.f) {
            continue;
        }
        const auto& item = candidates[slot.candidate];
        float target = slot.coverage;
        if (item.shared && item.independent < 1.f) {
            // A missing or retiring reservation limits both sides of the split.
            // An admitted neighbour fades in without dimming this layer.
            const auto match =
                std::ranges::lower_bound(other, slot.entity, {}, &Reservation::entity);
            if (match == other.end() || match->entity != slot.entity || match->coverage == 0.f) {
                target *= item.independent;
            } else if (match->retiring) {
                target = glm::mix(std::min(target, match->coverage), target, item.independent);
            }
        }
        slot.handoff = item.coverage == 0.f
                           ? target
                           : std::clamp(target, item.handoff - step, item.handoff + step);
        const float coverage = slot.handoff * item.range;
        if (coverage <= 0.f) {
            continue;
        }
        selected.push_back({slot.entity, coverage});
        const int fade = std::clamp(static_cast<int>((1.f - coverage) * 16.f), 0, 15);
        const auto handle = item.mesh->geometry();
        std::size_t group = 0;
        while (group < groups && (next[group].mesh != handle || next[group].fade != fade)) {
            ++group;
        }
        const auto& prop = pass.m_staticPropCache[item.slot];
        if (group == groups) {
            if (groups == next.size()) {
                next.emplace_back();
            }
            ++groups;
            auto& draw = next[group];
            draw.models.clear();
            draw.mesh = handle;
            draw.indices = item.mesh->indexCount;
            draw.fade = fade;
            draw.material = classify_shadow_caster(
                pass.m_propMeshPaths[prop.materialPathIndex], *item.mesh, 1.f, view);
        }
        next[group].models.push_back(prop.model);
    }
    next.resize(groups);
    if (next != batches) {
        ++revision;
    }
    next.swap(batches);
}

std::size_t GBufferPass::bush_caster_visits() const {
    return m_bushCasters->visits;
}

std::span<const GBufferPass::BushCaster> GBufferPass::bush_casters(std::size_t layer) const {
    return m_bushCasters->layers.at(layer).selected;
}

std::uint64_t GBufferPass::bush_caster_revision(std::size_t layer) const {
    const auto& state = m_bushCasters->layers.at(layer);
    return state.batches.empty() ? 0 : state.revision;
}

bool GBufferPass::draw_bush_casters(Shader& caster, const ShadowCasterView& view) {
    static_assert(kBushCasterBudget <= kStaticInstanceCapacity);
    if (view.planes || view.cascade < 0 || view.cascade >= kTreeCasterCascades ||
        !Rhi::bind_casters(caster.handle(),
                           m_instances.handle(),
                           view.time_seconds,
                           m_gbuffer.owner,
                           view.static_model_texture_array)) {
        return false;
    }
    auto& encoder = Rhi::current_device().graphics();
    const auto& layer = m_bushCasters->layers[static_cast<std::size_t>(view.cascade)];
    bool complete = true;
    for (const auto& batch : layer.batches) {
        const auto& material = batch.material;
        caster.setInt("u_bushFade", batch.fade);
        if (encoder.draw_casters({caster.handle(),
                                  m_gbuffer.owner,
                                  material.albedo,
                                  {m_instances.handle(), batch.mesh, batch.indices, batch.models},
                                  material.alpha_test,
                                  material.albedo_layer,
                                  material.wind_strength,
                                  material.two_sided})) {
            if (view.detail) {
                view.detail->submit(kBushCasterLevel, batch.indices / 3u, batch.models.size());
            }
        } else {
            complete = false;
        }
    }
    caster.setInt("u_bushFade", 0);
    Rhi::finish_casters();
    return complete;
}

void GBufferPass::draw_shadow_casters(Shader& caster, const ShadowCasterView& view) {
    ShadowCasterWork work;
    if (!view.planes)
        m_shadowCasterWork = {};
    if ((!view.planes && (view.cascade < 0 || view.cascade >= kTreeCasterCascades)) ||
        !caster.IsValid())
        return;
    const auto albedo = view.static_model_texture_array;
    if (!Rhi::bind_casters(
            caster.handle(), m_instances.handle(), view.time_seconds, m_gbuffer.owner, albedo))
        return;
    static_assert(kTreeCasterInstanceBudget / kTreeCasterCascades <= kStaticInstanceCapacity);
    work.candidate_visits = m_shadowCasterPreparedVisits;
    // The padding covers wind, as for animals.
    const auto inside = [&](const std::vector<glm::mat4>& models,
                            const glm::vec4& sphere) -> const std::vector<glm::mat4>& {
        if (!view.planes)
            return models;
        m_litCasters.clear();
        std::ranges::copy_if(models, std::back_inserter(m_litCasters), [&](const auto& model) {
            return !InstanceSphereCulled(TransformInstanceSphere(model, sphere, 1.5f),
                                         *view.planes);
        });
        return m_litCasters;
    };
    auto& encoder = Rhi::current_device().graphics();
    for (const auto& batch : m_shadowCasterGroups) {
        const auto& models = inside(batch.mats, batch.mesh->boundingSphere);
        if (models.empty())
            continue;
        const auto material =
            classify_shadow_caster(batch.basePath, *batch.mesh, batch.windStrength, view);
        const Rhi::InstanceBatch instances{
            m_instances.handle(), batch.mesh->geometry(), batch.mesh->indexCount, models};
        if (encoder.draw_casters({caster.handle(),
                                  m_gbuffer.owner,
                                  material.albedo,
                                  instances,
                                  material.alpha_test,
                                  material.albedo_layer,
                                  material.wind_strength,
                                  material.two_sided})) {
            work.submitted_instances += models.size();
            if (view.detail)
                view.detail->submit(
                    batch.residentLevel, batch.mesh->indexCount / 3u, models.size());
        }
    }
    StaticCasterGroup lit;
    for (const auto& group : m_authoredCasters) {
        const auto* drawn = &group;
        if (view.planes) {
            const auto& low = group.mesh->bounds.minimum;
            const auto& high = group.mesh->bounds.maximum;
            const glm::vec3 minimum(low[0], low[1], low[2]), maximum(high[0], high[1], high[2]);
            lit = {.mesh = group.mesh,
                   .material = group.material,
                   .reversed = group.reversed,
                   .lod_level = group.lod_level,
                   .models = inside(
                       group.models,
                       {(minimum + maximum) * 0.5f, glm::distance(minimum, maximum) * 0.5f})};
            drawn = &lit;
        }
        if (drawn->models.empty() || !m_authored_pass ||
            !m_authored_pass->DrawCasters(caster.handle(), *drawn))
            continue;
        work.submitted_instances += drawn->models.size();
        if (view.detail)
            view.detail->submit(
                group.lod_level, group.mesh->indices.size() / 3u, drawn->models.size());
    }
    if (!view.planes)
        m_shadowCasterWork = work;
    // ShadowPass restores its known caller enable state after this callback.
    Rhi::finish_casters();
}

namespace {
// Registry-owned signal state survives either registry/pass destruction order.
// No per-frame transform scan and no callback into a destroyed pass is needed.
// Each pass drains its own bounded list; past the bound it rebuilds everything.
struct StaticPropChanges {
    static constexpr std::size_t kMaxEntities = 16384;
    std::vector<entt::entity> entities;
    // Entities whose mesh component was removed. A pool may give the same entity
    // to another prop at once; that prop must not inherit motion or LOD history.
    std::unordered_set<entt::entity> replaced;
    bool all = false;
    void add(entt::entity entity) {
        if (all || (!entities.empty() && entities.back() == entity))
            return;
        if (entities.size() == kMaxEntities) {
            all = true;
            entities.clear();
            return;
        }
        entities.push_back(entity);
    }
    void clear() {
        entities.clear();
        replaced.clear();
        all = false;
    }
};
struct StaticPropCacheEvents {
    std::uint64_t revision = 1;
    bool connected = false;
    std::vector<std::weak_ptr<StaticPropChanges>> observers;
    static void Changed(entt::registry& registry, entt::entity entity) {
        auto& events = *registry.ctx().get<std::shared_ptr<StaticPropCacheEvents>>();
        ++events.revision;
        std::erase_if(events.observers, [entity](const auto& observer) {
            const auto changes = observer.lock();
            if (changes)
                changes->add(entity);
            return !changes;
        });
    }
    static void Removed(entt::registry& registry, entt::entity entity) {
        Changed(registry, entity);
        for (const auto& observer :
             registry.ctx().get<std::shared_ptr<StaticPropCacheEvents>>()->observers)
            if (const auto changes = observer.lock())
                changes->replaced.insert(entity);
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
    std::filesystem::path path;
    bool skinned = false;
    bool started = false; // owner-thread only
    std::unique_ptr<MeshPayload> payload;
    std::shared_ptr<KitLods> catalog;
    std::optional<MeshLodChain> chain;
    std::exception_ptr failure;
    std::mutex mutex;
    std::condition_variable completion;
    std::atomic<bool> ready{false};

    static void Run(void* state) {
        auto& task = *static_cast<MeshReadTask*>(state);
        try {
            task.payload = task.skinned ? MeshLoader::ReadSkinned(task.path)
                                        : MeshLoader::Read(task.path, true);
            if (task.payload && !task.skinned)
                task.chain = task.catalog->find(task.payload->resolvedPath);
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
        std::filesystem::path path;
        std::shared_ptr<MeshReadTask> task;
    };
    JobSystem* jobs = nullptr;
    std::weak_ptr<MeshInventoryEvents> inventory;
    std::shared_ptr<MeshInventoryChanges> changes;
    // One metadata entry per distinct requested asset/LOD. Only the head can
    // own a CPU payload or a dispatched job, bounding decoded backlog to one.
    std::deque<Pending> pending;
    std::shared_ptr<KitLods> catalog = std::make_shared<KitLods>();
    // Stable slots allow an asynchronous base mesh to arrive after cache construction.
    std::map<std::string, std::optional<MeshLodChain>> chains;
    std::uint64_t generation = 1;
    bool needsEmission = false;

    void note_material(const Mesh& mesh) {
        if (mesh.material.alpha_mode != Authoring::LMeshAlphaMode::Blend &&
            mesh.material.emission_intensity > 0)
            needsEmission = true;
    }
    std::weak_ptr<StaticPropCacheEvents> staticProps;
    std::uint64_t staticPropsRevision = 0;
    std::shared_ptr<StaticPropChanges> staticPropChanges;
    FarTileVisibility::Roots roots; // union of regionRoots
    std::map<StaticPropRegionKey, FarTileVisibility::Roots> regionRoots;
};

struct GBufferPass::IndirectProps {
    InstanceCullPass pass;
    Hiz::Pyramid cpu_depth;
    glm::mat4 cpu_view{1.f};
    u64 cpu_frame = 0;
    std::vector<CullInstance> items;
    std::vector<CullGroup> groups;
    std::vector<CullBin> bins;
    std::vector<InstanceBatchCached> batches;
    std::vector<int> history;
    std::vector<bool> selected, owned;
    std::uint64_t generation = 0;
    bool resident = false;
    bool measured = false;

    std::span<int> snapshot() {
        return measured ? std::span<int>(history) : std::span<int>{};
    }
};

GBufferPass::GBufferPass()
    : m_mesh_preparation(std::make_unique<MeshPreparation>())
    , m_treeCasterIndex(std::make_unique<TreeShadowCasterIndex>())
    , m_bushCasters(std::make_unique<BushCasters>()) {}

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
// Match the shared tree keys and procedural tree keys without treating a static kit
// name such as street_lamp.lmesh as a tree. Use the same bands for prefetch and draw.
bool IsTreeMesh(std::string_view path) {
    return path.starts_with(TreeMeshPrefix()) ||
           path.find("models/trees/") != std::string_view::npos ||
           (path.starts_with("procgen://") && path.find("tree") != std::string_view::npos);
}

bool ValidDrawProgram(const Shader* shader, GBufferDrawStats& stats) {
    if (!shader || !shader->IsValid()) {
        stats.refusal = FarWorldRefusal::ShaderProgramUnavailable;
        ++stats.invalid_program_refusals;
        return false;
    }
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

void SetSpecularAntialiasing(const Shader& shader, const SpecularAntialiasing& settings) {
    shader.setFloat("u_specularAaVariance", settings.variance);
    shader.setFloat("u_specularAaThreshold", settings.threshold);
}

} // namespace

void GBufferPass::bind_canopy(std::shared_ptr<const Canopy> tree) {
    bind_canopies({std::move(tree)});
}

void GBufferPass::bind_canopies(std::vector<std::shared_ptr<const Canopy>> trees) {
    if (trees.empty() || trees.size() == 2 || trees.size() > 5)
        throw std::invalid_argument("invalid canopy variant count");
    std::unordered_set<std::string> parts;
    for (const auto& tree : trees) {
        if (!tree || !parts.insert(tree->part).second)
            throw std::invalid_argument("missing or duplicate canopy variant");
    }
    // Invalidate all references before replacing a generation, including the audio index.
    m_staticPropCachePopulation = SIZE_MAX;
    clear_static_prop_cache();
    m_canopies = std::move(trees);
    m_canopyPaths.clear();
    m_canopyVariantKeys.clear();
    for (const auto& tree : m_canopies) {
        auto& paths = m_canopyPaths.emplace_back();
        for (std::size_t role = 0; role < Canopy::roles.size(); ++role) {
            const auto key = CanopyVariantPrefix(tree->part) + Canopy::roles[role] + ".lmesh";
            m_canopyVariantKeys.emplace(key, std::pair{m_canopyPaths.size() - 1, role});
            paths[role] = tree == m_canopies.front() ? Canopy::Key(role) : key;
            if (!tree->has(role))
                continue;
            for (std::size_t level = 0; level < tree->meshes.size(); ++level) {
                auto mesh = MeshLoader::Adopt(tree->meshes[level][role]);
                if (!mesh)
                    throw std::runtime_error("cannot upload canopy mesh");
                register_cached_mesh(LodMeshPath(paths[role], static_cast<int>(level)),
                                     std::move(mesh));
            }
        }
    }
}

LodChoice GBufferPass::prop_level(const CachedStaticProp& prop,
                                  float distance,
                                  bool atlas,
                                  const LodView& view) const {
    if (prop.canopy) {
        const auto& tree = *prop.canopy;
        if (!tree.lod.enabled)
            return {0, -1};
        const auto levels = atlas ? tree.deviation.size() : tree.meshes.size();
        return SelectMeshLod(view,
                             distance,
                             prop.maxScale,
                             std::span(tree.deviation).first(levels),
                             tree.select(distance, prop.maxScale, atlas),
                             prop.previousLod);
    }
    if (prop.authoredTree)
        return {SelectTreeLod(distance, AuthoredTreeLodConfig(atlas)), -1};
    const auto legacy = SelectStaticPropLod(distance);
    if (prop.bush)
        return SelectMeshLod(
            view, distance, prop.maxScale, BushLodChain(view).deviation, legacy, prop.previousLod);
    if (!prop.lodChain || !prop.lodChain->has_value()) {
        return {legacy, -1};
    }
    const auto& chain = prop.lodChain->value();
    return SelectMeshLod(view,
                         distance,
                         prop.maxScale,
                         chain.deviation,
                         legacy,
                         prop.previousLod,
                         chain.held,
                         chain.hero);
}

void GBufferPass::shelter_ground(LocalPrecipitation& local, glm::vec4 fallbackSphere) const {
    const float mid = 1.5f * LocalPrecipitation::step;
    m_treeCasterIndex->Visit({local.roof.x + mid, local.roof.y + mid},
                             32.f,
                             kTreeCasterCandidateBudget,
                             [&](std::size_t index) {
                                 const auto& cp = m_staticPropCache[index];
                                 if (!cp.impostorLeaf)
                                     return true;
                                 glm::vec4 sphere = fallbackSphere;
                                 if (cp.canopy) {
                                     sphere = {cp.canopy->center, cp.canopy->radius};
                                 } else {
                                     const auto mesh =
                                         m_meshCache.find(m_propLodPaths[cp.pathIndex].front());
                                     if (mesh != m_meshCache.end() && mesh->second)
                                         sphere = mesh->second->boundingSphere;
                                 }
                                 const glm::vec3 center(cp.model * glm::vec4(glm::vec3(sphere), 1));
                                 local.Shelter(center, sphere.w * cp.maxScale);
                                 return true;
                             });
}

CanopySource GBufferPass::canopy_source(const glm::vec3& camera, bool atlas) const {
    CanopySource result;
    if (m_canopies.empty())
        return result;
    // One listener-local loop. Reuse the bounded, content-ordered tree index,
    // independent of visibility and changes to the current mesh batches.
    m_treeCasterIndex->Visit(
        {camera.x, camera.z}, 128.f, kTreeCasterCandidateBudget, [&](std::size_t index) {
            const auto& cp = m_staticPropCache[index];
            if (!cp.authoredTree || !cp.impostorLeaf)
                return true;
            const auto site = Core::Fnv1a64(&cp.model, sizeof(cp.model), 0x43414e4f505901ULL);
            result = cp.canopy->source(
                site, cp.position, glm::length(camera - cp.position), atlas, cp.maxScale);
            if (cp.previousLod >= 0)
                result.level = static_cast<std::size_t>(std::min(cp.previousLod, atlas ? 3 : 2));
            return false;
        });
    return result;
}

void GBufferPass::register_cached_mesh(const std::string& key, std::unique_ptr<Mesh> mesh) {
    if (mesh) {
        m_mesh_preparation->note_material(*mesh);
        if (m_meshCache.contains(key)) {
            const auto path = Core::Fnv1a64(key.data(), key.size(), Core::kFnv1a64HistoricalBasis);
            for (auto& prop : m_staticPropCache) {
                if (prop.baseMeshHash == path)
                    prop.motion = {};
            }
        }
        m_meshCache[key] = std::move(mesh);
        // Procedural meshes arrive here, never through the file upload queue.
        // A previously empty region can now have searchable casters (or vice versa).
        if (key.starts_with("procgen://bush_") &&
            (key.ends_with(".lod2") || key.ends_with(".lod2.lmesh"))) {
            ++m_bushCasters->meshGeneration;
            ++m_bushCasters->sceneRevision;
            m_bushCasters->resetSearches();
        }
        if (const auto it = m_mesh_preparation->chains.find(key);
            it != m_mesh_preparation->chains.end()) {
            const auto& chain = it->second;
            if (chain.has_value() && chain->held) {
                m_heldDirty = true;
            }
            it->second.reset();
        }
        m_heldPlanned = false;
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

std::optional<GBufferPass::MeshResidency> GBufferPass::cached_mesh(const std::string& key,
                                                                   bool skinned) const {
    const auto& cache = skinned ? m_skinnedMeshCache : m_meshCache;
    const auto found = cache.find(key);
    if (found == cache.end() || !found->second)
        return std::nullopt;
    return MeshResidency{found->second->geometry(), found->second->jointCount};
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
    if (key.starts_with("procgen://") ||
        (!skinned && !m_canopies.empty() &&
         (key.starts_with(TreeMeshPrefix()) || key.starts_with("canopy/")))) {
        // These meshes live only in memory; never probe the filesystem for missing LODs. Bound
        // trees supply three levels, so their fourth has no mesh.
        cache.emplace(key, nullptr);
        return;
    }
    auto& preparation = *m_mesh_preparation;
    preparation.pending.push_back({key, skinned, ResolveMeshKeyPath(key, root_path), {}});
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
        // bind_canopies already uploaded every level of a named canopy.
        if (const auto* mesh = registry.try_get<Components::StaticMeshComponent>(entity);
            mesh && !m_canopyVariantKeys.contains(mesh->meshPath) &&
            (m_canopyPaths.empty() || std::ranges::find(m_canopyPaths.front(), mesh->meshPath) ==
                                          m_canopyPaths.front().end())) {
            const int levels = IsTreeMesh(mesh->meshPath) ? kTreeLodCount : kStaticPropLodCount;
            for (int lod = 0; lod < levels; ++lod)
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
            pending.task->catalog = preparation.catalog;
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
            if (resident) {
                preparation.note_material(*resident);
                if (task.chain.has_value()) {
                    preparation.chains[pending.key] = task.chain;
                    m_heldDirty = m_heldDirty || task.chain->held;
                }
                m_heldPlanned = false;
                ++preparation.generation;
            }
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
    if (PerformanceLevers().Enabled(PerfLever::FarMultiDraw) &&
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
            m_geometry_ladder_uniforms.Cache(nullptr);
            m_geometry_ladder_shader.reset();
        }
    }
    // validate g_buffer.frag's sampler bindings against the registry.
    if (m_geometry_shader && m_geometry_shader->IsValid()) {
        if (const ExpectedLayout* layout = FindPassExpectedLayout("gbuffer_geometry");
            layout && !m_geometry_shader->ValidateLayout(*layout)) {
            m_geometry_far_uniforms.Cache(nullptr);
            m_geometry_shader.reset();
        }
    }
}

void GBufferPass::prewarm_instance_culling(const std::filesystem::path& root) {
    if (!m_indirect)
        m_indirect = std::make_unique<IndirectProps>();
    m_indirect->pass.prewarm(root);
}

void GBufferPass::prewarm_world_draws(const std::filesystem::path& root) {
    m_keep_authored_pass = true;
    if (!m_authored_pass)
        m_authored_pass = std::make_unique<StaticDrawPass>(root);
}

void GBufferPass::init_instanced_static_mesh(const std::filesystem::path& root_path) {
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
            m_static_ladder_uniforms.Cache(nullptr);
            m_instanced_static_mesh_ladder_shader.reset();
        }
    }
    // Real mesh UVs retain the authored normal-map sampler.
    if (m_instanced_static_mesh_shader && m_instanced_static_mesh_shader->IsValid()) {
        if (const ExpectedLayout* layout = FindPassExpectedLayout("gbuffer_static");
            layout && !m_instanced_static_mesh_shader->ValidateLayout(*layout)) {
            m_static_far_uniforms.Cache(nullptr);
            m_instanced_static_mesh_shader.reset();
        }
    }
    m_tree_impostor_shader =
        std::make_unique<Shader>((root_path / "res/shaders/tree_impostor.vert").string().c_str(),
                                 (root_path / "res/shaders/tree_impostor.frag").string().c_str());
    if (m_tree_impostor_shader && m_tree_impostor_shader->IsValid()) {
        if (const ExpectedLayout* layout = FindPassExpectedLayout("gbuffer_impostor");
            layout && !m_tree_impostor_shader->ValidateLayout(*layout)) {
            m_tree_impostor_shader.reset();
        }
    }
    m_instances.create();
}

void GBufferPass::init_skinned_mesh(const std::filesystem::path& root_path, bool body_caster) {
    m_creatureCastersReady = false;
    m_bodyCaster = nullptr;
    m_bodyShader.reset();
    if (body_caster) {
        m_bodyShader = std::make_unique<Shader>(
            (root_path / "res/shaders/shadow_map.vert").string().c_str(),
            (root_path / "res/shaders/shadow_map.frag").string().c_str(),
            std::vector<std::string>{},
            std::vector<std::string>{"LUMIN_SHADOW_CASTER 1", "LUMIN_BODY_CASTER 1"});
    }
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
            m_skinned_ladder_uniforms.Cache(nullptr);
            m_skinned_mesh_ladder_shader.reset();
        }
    }
    // Shares g_buffer.frag with the chunk geometry program -> same sampler layout.
    if (m_skinned_mesh_shader && m_skinned_mesh_shader->IsValid()) {
        if (const ExpectedLayout* layout = FindPassExpectedLayout("gbuffer_skinned");
            layout && !m_skinned_mesh_shader->ValidateLayout(*layout)) {
            m_skinned_far_uniforms.Cache(nullptr);
            m_skinned_mesh_shader.reset();
        }
    }
    m_palette.create();
    m_reducedPalette.reserve(kHistoryPaletteBytes / sizeof(float));
}

void GBufferPass::init_gbuffer(RenderResourceRegistry& registry, u32 width, u32 height) {
    CreateGBufferTargets(m_gbuffer, registry, width, height, m_mesh_preparation->needsEmission);
}

void GBufferPass::destroy_gbuffer(RenderResourceRegistry& registry) {
    DestroyGBufferTargets(m_gbuffer, registry);
}

void GBufferPass::destroy_instanced_static_mesh() {
    m_runtime_glass.clear();
    recover_instance_history();
    m_indirect.reset();
    m_instances.reset();
}

void GBufferPass::destroy_skinned_mesh() {
    m_palette.reset();
    m_bodyCaster = nullptr;
    m_creatureCastersReady = false;
    m_creatureOrder.clear();
    m_creatureCasters = {};
    m_bodyFrame.reset();
    m_bodyOwner = entt::null;
    std::erase_if(m_mesh_preparation->pending, [](const auto& pending) { return pending.skinned; });
    m_mesh_preparation->inventory.reset();
    m_mesh_preparation->changes.reset();
    m_skinFades.clear();
    m_skinnedMeshCache.clear();
}

void GBufferPass::reset_shaders() {
    m_bodyCaster = nullptr;
    m_creatureCastersReady = false;
    m_bodyShader.reset();
    m_static_glass = {};
    m_runtime_glass.clear();
    m_authored_pass.reset();
    m_texture_residency = {};
    // Detach the generation observers before destroying their Shader owners.
    m_geometry_far_uniforms.Cache(nullptr);
    m_static_far_uniforms.Cache(nullptr);
    m_skinned_far_uniforms.Cache(nullptr);
    m_geometry_ladder_uniforms.Cache(nullptr);
    m_static_ladder_uniforms.Cache(nullptr);
    m_skinned_ladder_uniforms.Cache(nullptr);
    m_geometry_shader.reset();
    m_instanced_static_mesh_shader.reset();
    m_tree_impostor_shader.reset();
    m_skinned_mesh_shader.reset();
    m_geometry_ladder_shader.reset();
    m_instanced_static_mesh_ladder_shader.reset();
    m_skinned_mesh_ladder_shader.reset();
}

GBufferPass::CallerState GBufferPass::CallerState::QueryExternal() {
    return {.cull_enabled = Rhi::culling_enabled()};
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
    Rhi::GBufferCaller previous;
    if (diagnostic_capture) {
        previous.save(m_gbuffer, caller.cull_enabled);
    }
    ReplayRollback restore_gl([=, this]() noexcept {
        if (diagnostic_capture)
            previous.restore(m_gbuffer);
    });
    // ON already populated persistent mesh caches. Keep reused per-dispatch
    // scratch exactly as ON left it, including when a later stage throws.
    auto restore = [this,
                    groups = ctx.frozen_replay ? m_visibleGroups : decltype(m_visibleGroups){},
                    memo = ctx.frozen_replay ? m_resolveMemo : decltype(m_resolveMemo){},
                    impostors =
                        ctx.frozen_replay ? m_impostorBatches : decltype(m_impostorBatches){},
                    replay = ctx.frozen_replay]() mutable noexcept {
        if (replay) {
            m_visibleGroups.swap(groups);
            m_resolveMemo.swap(memo);
            m_impostorBatches.swap(impostors);
        }
    };
    ReplayRollback rollback(std::move(restore));
    // An isolated or refused frame must not redraw either source of glass.
    m_static_glass = {};
    m_runtime_glass.clear();
    m_propGlassDraws = 0;
    m_propGlassTriangles = 0;
    m_heldGlassTriangles = 0;
    m_glassDetail = {};
    GBufferDrawStats stats;
    if (!ctx.frozen_replay) {
        ++m_lodFrame;
        std::erase_if(m_skinFades, [&](const auto& entry) {
            return !ctx.temporal_resolve || !ctx.lod_crossfade_all ||
                   entry.second.fade.frame + 1 != m_lodFrame;
        });
    }
    const bool heldPlanned = std::exchange(m_heldPlanned, false);
    if (heldPlanned) {
        stats.held_items = m_heldStats;
    }
    // Direct pass hosts need not populate ctx.registry. Never let a missing
    // or retired offscreen target fall through to a window draw.
    auto* resources = ctx.registry ? ctx.registry : m_gbuffer.owner;
    const auto refuse_target = [&] {
        stats.refusal = FarWorldRefusal::HostAttachFailed;
        if (auto* capture = GBufferDiagnosticCapture::Current())
            capture->abort();
        return stats;
    };
    if (!resources || (ctx.gbuffer_fbo && ctx.gbuffer_fbo != m_gbuffer.target) ||
        (m_gbuffer.owner && m_gbuffer.owner != resources) ||
        (m_gbuffer.target && !resources->valid(m_gbuffer.target)))
        return refuse_target();
    const bool authored = input.authored_draws && !input.authored_draws->draws.empty();
    if (authored) {
        if (!input.authored_view || input.authored_temporal_enabled ||
            input.authored_view->description().width != ctx.internal_w() ||
            input.authored_view->description().height != ctx.internal_h())
            throw std::invalid_argument(
                "Authored static draws require a view of the exact render extent, and a "
                "temporal caller must supply its history camera");
        if (ctx.frozen_replay && (!m_authored_pass || !m_gbuffer.authored()))
            throw std::logic_error("Replay cannot allocate authored resources");
        if (!m_authored_pass)
            m_authored_pass = std::make_unique<StaticDrawPass>(input.root_path);
    } else if (!ctx.frozen_replay) {
        // Closing the kit browser must release the last snapshot and its GPU resources.
        // World kits keep theirs: a placement can come back into reach on any frame.
        if (!m_keep_authored_pass)
            m_authored_pass.reset();
        m_texture_residency = {};
    }
    // Instanced LMS4 draws use the same linear HDR plane as prefab draws
    // without requiring an inspection camera or disabling temporal rendering.
    // Leaves that pass light write their finish to the same plane, near and far.
    const auto leafLight = [&input] {
        for (std::size_t role = 0; role < Canopy::roles.size(); ++role) {
            const auto* page =
                input.static_model_tex ? input.static_model_tex(Canopy::Key(role)) : nullptr;
            if (page && page->leafLight.a > 0.0f)
                return true;
        }
        return false;
    };
    if (!m_gbuffer.authored() && (authored || m_mesh_preparation->needsEmission || leafLight())) {
        if (ctx.frozen_replay || (!authored && !m_gbuffer.target))
            return refuse_target();
        DestroyGBufferTargets(m_gbuffer, *resources);
        CreateGBufferTargets(m_gbuffer, *resources, ctx.internal_w(), ctx.internal_h(), true);
    }
    // An authored view can create the first target on entry.
    if (!m_gbuffer.target)
        return refuse_target();
    const Camera& camera = *ctx.camera;

    const Rhi::GBufferBegin stage{*resources,
                                  m_gbuffer.target,
                                  {ctx.internal_w(), ctx.internal_h()},
                                  static_cast<bool>(m_gbuffer.authored()),
                                  ctx.gbuffer_samples(*resources)};
    if (!Rhi::current_device().graphics().begin_gbuffer(stage))
        return refuse_target();

    auto* history = ctx.frozen_replay || input.replay_motion() ? nullptr : resources;
    if (history) {
        if (m_motionOwner != &registry) {
            history->clear_palette_history(HistoryReset::Reuse);
            m_motionOwner = &registry;
        }
        history->begin_motion();
    }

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
        geometry_pass_chunks(ctx, input, stage, camera, fp, stats);

        // Direct hosts without shadows still share the main cap. A frozen
        // comparison reuses exactly the production view's admitted levels.
        if (!heldPlanned && !ctx.frozen_replay) {
            prepare_held_items(ctx, registry);
            stats.held_items = TrimHeldItems({}, m_heldMain, m_heldAiming);
        }
        // Pass 2: Render all instanced static meshes
        geometry_pass_static_meshes(ctx, input, stage, registry, camera, fp, stats, caller);
        if (authored) {
            DebugViewPass::unsupported_surface();
            // Established above; mesh subpasses only change bindings/culling.
            auto authored_caller = Rhi::authored_caller(m_gbuffer);
            authored_caller.surface_weather = ctx.surface_weather;
            authored_caller.world_tick = ctx.world_tick;
            authored_caller.specular_aa = m_specular_aa;
            authored_caller.texture_pool = input.texture_pool;
            authored_caller.replay = ctx.frozen_replay || input.replay_motion();
            if (history) {
                authored_caller.prior_motion = history->motion_history().previous(false);
                authored_caller.pending_motion = history->motion_history().next_write();
            }
            authored_caller.temporal = input.authored_temporal;
            authored_caller.wind = StaticWind{ctx.time_seconds, ctx.prev_time};
            authored_caller.frustum_cull = input.authored_frustum_cull;
            const auto authored_stats = m_authored_pass->Render(
                *input.authored_view, input.authored_draws, m_gbuffer, false, &authored_caller);
            m_static_glass = authored_stats.glass;
            m_texture_residency = authored_stats.residency;
            stats.authored_draws += authored_stats.draws;
            stats.authored_culled += authored_stats.culled;
            stats.authored_indices += authored_stats.indices;
            stats.model_detail.merge(authored_stats.model_detail);
            m_glassDetail.merge(authored_stats.glass_detail);
        }
    }

    // Pass 3: non-instanced skinned meshes (CPU-sampled joint
    // palettes from the fixed-tick animation runtime, GPU skinning).
    if (iso.renders(SH::IsolationLayer::Skinned)) {
        geometry_pass_skinned_meshes(ctx, input, stage, registry, camera, fp, stats, history);
    }

    if (DebugViewPass::geometry_requested() &&
        DebugViewPass::replay_mode(DebugViewPass::geometry_view()) && !diagnostic_capture &&
        !ctx.frozen_replay) {
        // One opt-in replay of participating deferred draws, no clear, no production writes.
        // Keep the normal draw statistics; diagnostics never count as scene geometry.
        const double production_static_cpu_ms = m_last_static_prop_cpu_ms;
        ReplayRollback restore_timing(
            [this, production_static_cpu_ms, glass = m_glassDetail]() noexcept {
                m_last_static_prop_cpu_ms = production_static_cpu_ms;
                m_glassDetail = glass;
            });
        DebugViewPass::SurfaceFrame replay(ctx, m_gbuffer, true);
        if (replay.ready()) {
            GBufferDrawStats replay_stats;
            if (iso.renders(SH::IsolationLayer::Terrain)) {
                geometry_pass_chunks(ctx, input, stage, camera, fp, replay_stats);
                geometry_pass_static_meshes(
                    ctx, input, stage, registry, camera, fp, replay_stats, caller);
                if (authored) {
                    DebugViewPass::unsupported_surface();
                }
            }
            if (iso.renders(SH::IsolationLayer::Skinned)) {
                geometry_pass_skinned_meshes(ctx, input, stage, registry, camera, fp, replay_stats);
            }
        }
    }

    if (!diagnostic_capture) {
        Rhi::finish_gbuffer();
    }
    if (history) {
        if (stats.refusal != FarWorldRefusal::None)
            history->clear_palette_history(HistoryReset::FirstVisibility);
        else if (input.motion == GBufferPassInput::MotionPublication::Immediate)
            history->publish_motion();
    }
    return stats;
}

namespace {
void UploadMotionCamera(Shader& shader, const RenderContext& ctx) {
    const auto& camera = *ctx.camera;
    const auto projection = camera.GetProjectionMatrix(static_cast<int>(ctx.screen_width),
                                                       static_cast<int>(ctx.screen_height));
    shader.setMat4("u_current_view_proj", projection * camera.GetViewMatrix());
    shader.setMat4("u_prev_view_proj", ctx.prev_view_proj);
    shader.setVec2("u_inv_screen_size",
                   glm::vec2(1.0f) / glm::vec2(ctx.internal_w(), ctx.internal_h()));
    shader.setVec2("u_jitter_ndc", ctx.taau_jitter_ndc);
}
} // namespace

void GBufferPass::geometry_pass_chunks(const RenderContext& ctx,
                                       const GBufferPassInput& input,
                                       const Rhi::GBufferBegin& stage,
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

    if (!ValidDrawProgram(shader, stats))
        return;
    if (!Rhi::current_device().graphics().bind_gbuffer(
            {stage, shader->handle(), capture || surface})) {
        stats.refusal = FarWorldRefusal::HostAttachFailed;
        if (capture)
            capture->abort();
        return;
    }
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
    UploadMotionCamera(*shader, ctx);
    // LOD mip bias = log2(render_scale) so material textures stay sharp when
    // the scene renders at a reduced internal resolution. internal_w==screen_width at
    // render_scale 1.0 -> exactly log2(1.0)==0.0 -> the shader takes its unbiased path.
    shader->setBool("u_mipDebug", input.texture_pool.debug);
    shader->setFloat("u_lodBias",
                     ctx.screen_width > 0u
                         ? std::log2((float)ctx.internal_w() / (float)ctx.screen_width)
                         : 0.0f);
    // View rotation: triplanar normal mapping perturbs the normal in
    // world space then rotates it into view space for the octahedral G-buffer.
    shader->setMat3("u_normalViewMatrix", glm::mat3(view));
    UploadSurfaceWeather(*shader, ctx.surface_weather, "stone");
    // live terrain is now submitted via glMultiDrawElementsIndirect
    // from the shared geometry pool; the per-draw chunk origin arrives through
    // the instanced aOrigin attribute, so the per-chunk model uniform path is
    // disabled (u_useInstanceOrigin == 1). Far-LOD draws below re-enable the
    // model-uniform path (u_useInstanceOrigin == 0).
    uniforms.Reset();
    uniforms.UseInstanceOrigin(true);
    // Reset above makes the clip band inert for live chunks.

    shader->setInt("u_skinnedAlbedoLayer", -1);
    shader->setInt("u_skinnedNormalLayer", -1);
    shader->setInt("u_terrainRoughnessValid", ctx.terrain_roughness_valid);
    SetSpecularAntialiasing(*shader, m_specular_aa);
    shader->setInt("u_macroRockOverlay", 1); // terrain keeps the macro rock overlay

    // Live-terrain submit via the shared callback (wraps
    // CullHierarchical + draw_chunks_mdi exactly, byte-identical). It returns the
    // cull/draw/index counts; we fold them into the returned stats with the EXACT
    // current policy (terrain_visible_chunks '=', draws/indices '+=').
    const TerrainSubmitStats ts = input.submit_terrain_chunks(frustum_planes);
    stats.terrain_visible_chunks = ts.visible_chunks;
    stats.terrain_draws += ts.draws;
    stats.terrain_indices += ts.indices;

    // Far terrain follows live chunks inside the G-buffer timer. The ladder
    // program decodes packed tile vertices and biases them behind live terrain.
    // Production shadow cascades exclude far terrain.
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
    // Terrain and water share the ladder program. Capture consumes an identity
    // per tile, so it must keep the immediate uniform path.
    prepare_far.allow_records = !capture && PerformanceLevers().Enabled(PerfLever::FarMultiDraw) &&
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

    Rhi::finish_terrain();
}

namespace {
template<class Props, class ResolveLod>
StaticPropSpatialIndex BuildStaticPropSpatialIndex(const Props& cache,
                                                   const std::vector<std::size_t>& props,
                                                   const ResolveLod& resolveLod,
                                                   const glm::vec3& impostorCenter,
                                                   float impostorRadius,
                                                   bool allLodBounds) {
    std::vector<StaticPropSpatialIndex::Item> items;
    if (props.size() > items.max_size())
        throw std::length_error("Static prop bounds too large");
    items.reserve(props.size());
    for (const auto slot : props) {
        const auto& cp = cache[slot];
        StaticPropSpatialIndex::Item item;
        item.position = {cp.position.x, cp.position.y, cp.position.z};
        const int levels = cp.impostorTree ? kTreeLodCount : kStaticPropLodCount;
        for (int lod = 0; lod < levels; ++lod) {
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
        if (allLodBounds || cp.authoredTree || cp.bush || (cp.lodChain && *cp.lodChain)) {
            // Zoom, hysteresis and outgoing levels can cross legacy band bounds.
            StaticPropBounds all;
            for (const auto& bounds : item.lodBounds)
                all.Include(bounds);
            item.lodBounds.fill(all);
        }
        if (const auto* canopy = cp.canopy) {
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
            .connect<&StaticPropCacheEvents::Removed>();
        registry.on_construct<PropAppearance>().connect<&StaticPropCacheEvents::Changed>();
        registry.on_update<PropAppearance>().connect<&StaticPropCacheEvents::Changed>();
        registry.on_destroy<PropAppearance>().connect<&StaticPropCacheEvents::Changed>();
        registry.on_construct<Components::PropCombustionComponent>()
            .connect<&StaticPropCacheEvents::Changed>();
        registry.on_destroy<Components::PropCombustionComponent>()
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
    auto& bushes = *m_bushCasters;
    const bool enabled = PerformanceLevers().Enabled(PerfLever::BushShadows);
    if (!frozen && bushes.enabled != enabled) {
        // A timing probe can switch ownership without any ECS changes. Only
        // names accepted by both classifiers affect the legacy tree index.
        bushes.enabled = enabled;
        ++bushes.sceneRevision;
        if (!enabled) {
            bushes.clearHistories();
            bushes.visits = 0;
            for (auto& layer : bushes.layers) {
                layer.selected.clear();
                layer.batches.clear();
            }
        }
        for (const auto& [key, region] : bushes.regions) {
            if (region.treeNames != 0) {
                index_caster_region(key, false);
            }
        }
    }
    const auto population = registry.view<const Components::StaticMeshComponent>().size();
    if (preparation.staticProps.lock() == *events &&
        preparation.staticPropsRevision == (*events)->revision &&
        population == m_staticPropCachePopulation)
        return 0;
    if (frozen)
        throw std::logic_error("Replay cannot rebuild static residency");
    const bool sameRegistry = preparation.staticProps.lock() == *events;
    const bool rebuildAll = !sameRegistry || m_staticPropCachePopulation == SIZE_MAX ||
                            !preparation.staticPropChanges || preparation.staticPropChanges->all;
    // Publish the acknowledgement last. A partial rebuild must be retried even
    // when the component population and event revision have not changed again.
    m_staticPropCachePopulation = SIZE_MAX;
    recover_instance_history();
    if (!sameRegistry) {
        clear_static_prop_cache();
        bushes.clearHistories();
        for (auto& layer : bushes.layers) {
            layer.selected.clear();
        }
        m_skinFades.clear();
        auto observer = std::make_shared<StaticPropChanges>();
        (*events)->observers.push_back(observer);
        preparation.staticPropChanges = std::move(observer);
    }
    std::size_t cached = 0;
    auto& changes = *preparation.staticPropChanges;
    if (rebuildAll) {
        build_static_prop_cache(registry, nullptr, cached);
    } else {
        std::sort(changes.entities.begin(), changes.entities.end());
        changes.entities.erase(std::unique(changes.entities.begin(), changes.entities.end()),
                               changes.entities.end());
        build_static_prop_cache(registry, &changes.entities, cached);
    }
    if (!changes.replaced.empty()) {
        const auto replaced = [&](const auto& item) {
            return changes.replaced.contains(item.entity);
        };
        bushes.live.history.erase(changes.replaced);
        bushes.capture.history.erase(changes.replaced);
        for (auto& layer : bushes.layers) {
            std::erase_if(layer.selected, replaced);
        }
        ++bushes.sceneRevision;
        bushes.capture.prepared.reset();
    }
    changes.clear();
    preparation.staticProps = *events;
    preparation.staticPropsRevision = (*events)->revision;
    return cached;
}

// Fire advances in place every tick without a component signal, so read the few
// combustible props here instead of rebuilding the cache.
void GBufferPass::refresh_prop_fire(const entt::registry& registry) {
    for (const auto slot : m_fireProps) {
        auto& cp = m_staticPropCache[slot];
        ApplyPropFire(cp.surface, registry, cp.entity, cp.authored_state);
    }
}

const glm::mat4* GBufferPass::cached_static_prop_model(entt::entity entity) const {
    const auto entry = m_staticPropSlots.find(entity);
    return entry == m_staticPropSlots.end() ? nullptr : &m_staticPropCache[entry->second].model;
}

void GBufferPass::clear_static_prop_cache() {
    m_staticPropCache.clear();
    m_fireProps.clear();
    m_staticPropFreeSlots.clear();
    m_staticPropSlots.clear();
    m_staticPropAllCandidates.clear();
    m_staticPropIndex.Clear();
    m_treeCasterIndex->Clear();
    m_bushCasters->index.Clear();
    m_bushCasters->resetSearches();
    m_bushCasters->regions.clear();
    ++m_bushCasters->sceneRevision;
    m_mesh_preparation->roots = {};
    m_mesh_preparation->regionRoots.clear();
    m_anchorChunks.clear();
    m_resolvedAnchorSlots.clear();
    m_freeAnchorSlots.clear();
    m_anchorSlots.clear();
}

void GBufferPass::remove_static_prop(std::size_t slot) {
    auto& cp = m_staticPropCache[slot];
    m_staticPropIndex.Remove(cp.region, slot);
    if (cp.anchorSlot < m_anchorChunks.size()) {
        auto& anchor = m_anchorChunks[cp.anchorSlot];
        if (--anchor.users == 0) {
            m_anchorSlots.erase({anchor.coords.x, anchor.coords.y, anchor.coords.z});
            anchor = {};
            m_freeAnchorSlots.push_back(cp.anchorSlot);
        }
    }
    if (cp.lodChain)
        m_heldDirty = true;
    m_staticPropSlots.erase(cp.entity);
    if (cp.live_fire)
        std::erase(m_fireProps, slot);
    cp = {};
    m_staticPropFreeSlots.push_back(slot);
}

// Rebuild only after relevant ECS changes; all dependent bounds and retained
// streams are invalidated together before any instance indices can be reused.
void GBufferPass::build_static_prop_cache(entt::registry& registry,
                                          const std::vector<entt::entity>* changed,
                                          std::size_t& cached) {
    // Unrelated spawns or transform edits must not reset a stationary prop's band.
    struct History {
        std::uint64_t path;
        int band;
        LodFade fade;
        RigidMotion motion;
    };
    std::unordered_map<entt::entity, History> history;
    const auto remember = [&](const CachedStaticProp& cp) {
        // A pooled entity that got a new mesh component is a different prop.
        if (m_mesh_preparation->staticPropChanges->replaced.contains(cp.entity) ||
            (cp.previousLod < 0 && cp.fade.target < 0 && !cp.motion.submitted.rendered_frame))
            return;
        auto motion = cp.motion;
        if (motion.submitted != motion.changed_after) {
            motion.previous = cp.model;
            motion.changed_after = motion.submitted;
        }
        history.emplace(cp.entity, History{cp.baseMeshHash, cp.previousLod, cp.fade, motion});
    };
    auto& bushes = *m_bushCasters;
    std::set<StaticPropRegionKey> treeRegions;
    const auto invalidate = [&](const CachedStaticProp& cp, bool adding) {
        if (bushes.tree_owns(cp)) {
            treeRegions.insert(cp.region);
        }
        if (!cp.bush) {
            return;
        }
        bushes.invalidateRegion(cp.region);
        auto& region = bushes.regions[cp.region];
        region.generation = 0;
        if (adding) {
            ++region.count;
            if (cp.impostorTree) {
                ++region.treeNames;
            }
        } else {
            if (cp.impostorTree) {
                --region.treeNames;
            }
            if (--region.count == 0) {
                bushes.index.Build(cp.region, {});
                bushes.regions.erase(cp.region);
            }
        }
    };
    if (changed) {
        release_anchor_chunks();
        for (const auto entity : *changed) {
            const auto found = m_staticPropSlots.find(entity);
            if (found == m_staticPropSlots.end())
                continue;
            const auto slot = found->second;
            const auto& cp = m_staticPropCache[slot];
            remember(cp);
            invalidate(cp, false);
            remove_static_prop(slot);
        }
        // A reused slot must never match the bytes its last owner left in a stream.
        // Keep the buffers and metadata: only the visible instances are collected again.
        for (auto& [key, batch] : m_visibleGroups) {
            batch.selection = {};
            batch.mats.clear();
            batch.surfaces.clear();
        }
        for (auto& atlas : m_impostorBatches) {
            atlas.selection = {};
            atlas.instances.clear();
        }
    } else {
        for (const auto& cp : m_staticPropCache)
            remember(cp);
        clear_static_prop_cache();
        m_heldDirty = true;
        m_staticPropIndexValid = false;
        m_impostorBatches.clear();
        m_impostorBatches.resize(std::max(std::size_t{1}, m_canopies.size()) *
                                 static_cast<std::size_t>(LodFade::steps));
        m_propMeshPaths.clear();
        m_propLodPaths.clear();
        m_propPathSlots.clear();
        m_resolveMemo.clear();
        m_visibleGroups.clear();
    }
    m_staticPropAllCandidates.clear();
    m_heldPlanned = false;
    auto intern = [&](const std::string& p) -> std::uint32_t {
        auto it = m_propPathSlots.find(p);
        if (it != m_propPathSlots.end())
            return it->second;
        const std::uint32_t idx = static_cast<std::uint32_t>(m_propMeshPaths.size());
        m_propMeshPaths.push_back(p);
        std::array<std::string, kStaticPropLodCount> lodPaths;
        for (int lod = 0; lod < kStaticPropLodCount; ++lod)
            lodPaths[static_cast<std::size_t>(lod)] = LodMeshPath(p, lod);
        m_propLodPaths.push_back(std::move(lodPaths));
        m_propPathSlots.emplace(p, idx);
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
    const auto cacheProp = [&](entt::entity entity) {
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
        // Bushes wear the tree leaves' texture, so they need the trees' colours as well.
        if (endsWith("_leaf", 5) || bp.starts_with("procgen://bush_")) {
            const float h = hash01(transform.position, 0.0f);
            const float b = 0.70f + 0.30f * hash01(transform.position, 11.3f);
            tint =
                glm::mix(glm::vec3(0.62f, 0.90f, 0.48f), glm::vec3(1.05f, 0.82f, 0.42f), h * h) * b;
        } else if (endsWith("_bark", 5)) {
            const float h = hash01(transform.position, 5.1f);
            tint = glm::vec3(0.82f + 0.32f * h, 0.78f + 0.22f * h, 0.72f + 0.20f * h);
        }
        cp.surface.tint = tint;
        if (const auto* appearance = registry.try_get<PropAppearance>(entity)) {
            cp.surface.variation = appearance->Sample();
            cp.surface.story = appearance->story.base;
            cp.placement_tick = appearance->story.placement_tick;
            cp.authored_state = appearance->surface;
            cp.surface.variation.dirt =
                std::max(cp.surface.variation.dirt, appearance->surface.grime);
        }
        cp.live_fire = ApplyPropFire(cp.surface, registry, entity, cp.authored_state);
        // Embers need the emission target before the first one glows.
        if (cp.live_fire || cp.authored_state.ember_glow > 0)
            m_mesh_preparation->needsEmission = true;
        //  impostor classification (once here; the per-frame loop must not string-search the far
        //  field).
        cp.authoredTree = bp.starts_with(TreeMeshPrefix());
        cp.impostorTree = IsTreeMesh(bp);
        cp.leafPart = cp.impostorTree && (bp.find("leaf") != std::string::npos ||
                                          bp.find("leaves") != std::string::npos);
        cp.materialPathIndex = intern(bp);
        cp.pathIndex = cp.materialPathIndex;
        if (!m_canopies.empty()) {
            const auto& canopyKeys = m_canopyPaths.front();
            auto role = static_cast<std::size_t>(
                std::find(canopyKeys.begin(), canopyKeys.end(), bp) - canopyKeys.begin());
            const auto named = m_canopyVariantKeys.find(bp);
            if (named != m_canopyVariantKeys.end()) {
                // The placement names its canopy. Materials stay under the shared key.
                std::tie(cp.variant, role) = named->second;
                cp.impostorTree = true;
                cp.materialPathIndex = intern(canopyKeys[role]);
            } else if (role < canopyKeys.size()) {
                // The horizontal site is shared by all three roles and survives terrain settling.
                const auto seed =
                    (std::uint64_t{std::bit_cast<std::uint32_t>(cp.position.x)} << 32) |
                    std::bit_cast<std::uint32_t>(cp.position.z);
                cp.variant = Client::App::SpeciesVariantIndex(seed, m_canopies.size());
            }
            cp.authoredTree = role < canopyKeys.size();
            cp.leafPart = role + 1 == canopyKeys.size();
            if (cp.authoredTree) {
                cp.canopy = m_canopies[cp.variant].get();
                if (!cp.canopy->has(role))
                    return; // Joined to the trunk mesh.
                cp.pathIndex = intern(m_canopyPaths[cp.variant][role]);
            }
        }
        cp.terrainAnchored = bp.starts_with("procgen://rock_") || bp.starts_with("procgen://bush_");
        cp.bush = bp.starts_with("procgen://bush_");
        IVec3 anchor_coords{};
        if (cp.terrainAnchored && AnchorChunkCoords(cp.position, anchor_coords)) {
            const auto [slot, inserted] =
                m_anchorSlots.try_emplace({anchor_coords.x, anchor_coords.y, anchor_coords.z},
                                          static_cast<std::uint32_t>(m_anchorChunks.size()));
            if (inserted && !m_freeAnchorSlots.empty()) {
                slot->second = m_freeAnchorSlots.back();
                m_freeAnchorSlots.pop_back();
            } else if (inserted) {
                m_anchorChunks.emplace_back();
            }
            auto& anchor = m_anchorChunks[slot->second];
            anchor.coords = anchor_coords;
            ++anchor.users;
            cp.anchorSlot = slot->second;
        }
        const auto& meshPath = m_propMeshPaths[cp.pathIndex];
        cp.baseMeshHash =
            Core::Fnv1a64(meshPath.data(), meshPath.size(), Core::kFnv1a64HistoricalBasis);
        if (!cp.impostorTree && !bp.starts_with("procgen://"))
            cp.lodChain = &m_mesh_preparation->chains[bp];
        if (const auto it = history.find(entity);
            it != history.end() && it->second.path == cp.baseMeshHash) {
            cp.previousLod = it->second.band;
            cp.fade = it->second.fade;
            cp.motion = it->second.motion;
        }
        cp.materialId = mesh_info.materialId;
        cp.region = StaticPropRegionOf(cp.position.x, cp.position.z);
        if (cp.lodChain)
            m_heldDirty = true;
        invalidate(cp, true);
        std::size_t index = m_staticPropCache.size();
        if (m_staticPropFreeSlots.empty()) {
            m_staticPropCache.push_back(cp);
        } else {
            index = m_staticPropFreeSlots.back();
            m_staticPropFreeSlots.pop_back();
            m_staticPropCache[index] = cp;
        }
        m_staticPropSlots.emplace(entity, index);
        if (cp.live_fire)
            m_fireProps.push_back(index);
        m_staticPropIndex.Insert(cp.region, index);
        ++cached;
    };
    if (changed) {
        for (const auto entity : *changed)
            if (registry.valid(entity) && view.contains(entity))
                cacheProp(entity);
    } else {
        m_staticPropCache.reserve(view.size_hint());
        m_staticPropSlots.reserve(view.size_hint());
        for (const auto entity : view)
            cacheProp(entity);
    }
    if (m_heldDirty) {
        for (const auto& draw : m_heldMain)
            if (draw.prop < m_staticPropCache.size())
                m_staticPropCache[draw.prop].heldSlot = SIZE_MAX;
        m_heldMain.clear();
        m_heldShadows.clear();
    }
    for (const auto& region : treeRegions) {
        index_caster_region(region, false);
    }
    m_mesh_preparation->roots = {};
    for (const auto& [region, roots] : m_mesh_preparation->regionRoots) {
        m_mesh_preparation->roots.lo = glm::min(m_mesh_preparation->roots.lo, roots.lo);
        m_mesh_preparation->roots.hi = glm::max(m_mesh_preparation->roots.hi, roots.hi);
    }
    m_shadowCasterGroups.clear();
    m_shadowCasterPositions.clear();
    m_shadowCasterPreparedVisits = 0;
    // The per-frame loop records each resolved slot once, so this never grows there.
    m_resolvedAnchorSlots.reserve(m_anchorChunks.size());
    m_previousModels.reserve(m_staticPropCache.size());
    m_staticPropCachePopulation = registry.view<const Components::StaticMeshComponent>().size();
}

void GBufferPass::index_caster_region(StaticPropRegionKey key, bool bushes) {
    // Canonical content order: matrix components, base path, then material. This is
    // independent of registry ids, insertion order, hashes and mesh arrival timing.
    // Exact duplicates are interchangeable: every draw-affecting property is equal.
    std::vector<std::size_t> order;
    FarTileVisibility::Roots roots;
    bool rooted = false;
    for (const auto i : m_staticPropIndex.Slots(key)) {
        auto& cp = m_staticPropCache[i];
        if (bushes) {
            if (!cp.bush || !bush_caster_mesh(cp)) {
                continue;
            }
        } else {
            if (!m_bushCasters->tree_owns(cp)) {
                continue;
            }
            cp.impostorLeaf = cp.leafPart;
            if (cp.authoredTree) {
                roots.Include(cp.position);
                rooted = true;
            }
        }
        bool finite = true;
        for (int column = 0; column < 4; ++column)
            for (int row = 0; row < 4; ++row)
                finite = finite && std::isfinite(cp.model[column][row]);
        if (finite) {
            order.push_back(i);
        }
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
        if (!bushes && cp.authoredTree && cp.impostorLeaf) {
            if (representative && representative->model == cp.model)
                cp.impostorLeaf = false;
            else
                representative = &cp;
        }
        items.push_back({.position = {cp.position.x, cp.position.z}, .key = rank, .prop = index});
    }
    if (auto* probe = PerfLeverProbe::current) {
        ++(bushes ? probe->bush_caster_regions : probe->tree_caster_regions);
    }
    if (bushes) {
        m_bushCasters->index.Build(key, std::move(items));
        return;
    }
    m_treeCasterIndex->Build(key, std::move(items));
    if (rooted)
        m_mesh_preparation->regionRoots.insert_or_assign(key, roots);
    else
        m_mesh_preparation->regionRoots.erase(key);
}

const Mesh* GBufferPass::held_mesh(const CachedStaticProp& prop, int level) const {
    const auto& path = m_propLodPaths[prop.pathIndex][static_cast<std::size_t>(level)];
    const auto found = m_meshCache.find(path);
    return found == m_meshCache.end() ? nullptr : found->second.get();
}

bool GBufferPass::held_visible(const HeldItemDraw& draw, const glm::vec4* planes) const {
    if (draw.level < 0) {
        return false;
    }
    const auto& prop = m_staticPropCache[draw.prop];
    const auto* mesh = held_mesh(prop, draw.level);
    if (!mesh) {
        return false;
    }
    const auto center = prop.model * glm::vec4(glm::vec3(mesh->boundingSphere), 1.f);
    const float radius = mesh->boundingSphere.w * prop.maxScale + (mesh->hasWind ? .1f : 0.f);
    for (int i = 0; i < 6; ++i) {
        if (glm::dot(center, planes[i]) < -radius) {
            return false;
        }
    }
    return true;
}

bool GBufferPass::prepare_held_items(const RenderContext& ctx, entt::registry& registry) {
    prepare_static_props(registry, ctx.frozen_replay);
    m_heldPlanned = false;
    auto view = ctx.lod_view;
    view.aimingDownSights = view.aimingDownSights || aiming_down_sights();
    m_heldAiming = view.aimingDownSights;
    m_heldShadows.clear();
    // Role metadata can arrive after the instance cache. Reindex only on a
    // role or population change, never scan the world for each shadow layer.
    if (m_heldDirty) {
        m_heldMain.clear();
        for (std::size_t i = 0; i < m_staticPropCache.size(); ++i) {
            auto& prop = m_staticPropCache[i];
            prop.heldSlot = SIZE_MAX;
            if (prop.lodChain && prop.lodChain->has_value() && prop.lodChain->value().held) {
                m_heldMain.push_back({.prop = i});
            }
        }
        // Stable across registry storage compaction and cache rebuilds.
        std::sort(m_heldMain.begin(), m_heldMain.end(), [&](const auto& a, const auto& b) {
            return m_staticPropCache[a.prop].entity < m_staticPropCache[b.prop].entity;
        });
        for (std::size_t i = 0; i < m_heldMain.size(); ++i) {
            m_staticPropCache[m_heldMain[i].prop].heldSlot = i;
        }
        m_heldDirty = false;
    }
    for (auto& draw : m_heldMain) {
        const auto& prop = m_staticPropCache[draw.prop];
        for (int level = 0; level < kStaticPropLodCount; ++level) {
            const auto* mesh = held_mesh(prop, level);
            draw.triangles[static_cast<std::size_t>(level)] = mesh ? mesh->indexCount / 3u : 0;
        }
        const auto distance = glm::length(prop.position - ctx.camera->Position);
        draw.select(prop_level(prop, distance, false, view).level);
        if (!held_visible(draw, ctx.frustum_planes)) {
            draw.level = -1;
        }
    }
    return has_held_items();
}

void GBufferPass::plan_held_shadows(std::span<const bool> active,
                                    std::span<const glm::mat4> matrices) {
    m_heldShadows.clear();
    for (std::size_t layer = std::min(active.size(), matrices.size()); layer > 0; --layer) {
        const auto index = layer - 1;
        if (!active[index]) {
            continue;
        }
        glm::vec4 planes[6];
        PassGl::ExtractFrustumPlanes(matrices[index], planes, PassGl::ClipDepth::NegativeOneToOne);
        for (auto draw : m_heldMain) {
            draw.cascade = static_cast<int>(index);
            draw.select_shadow();
            if (held_visible(draw, planes)) {
                m_heldShadows.push_back(draw);
            }
        }
    }
    m_heldStats = TrimHeldItems(m_heldShadows, m_heldMain, m_heldAiming);
    m_heldPlanned = true;
}

void GBufferPass::draw_held_casters(Shader& caster, const ShadowCasterView& view) {
    const auto albedo = view.static_model_texture_array;
    if (!Rhi::bind_casters(
            caster.handle(), m_instances.handle(), view.time_seconds, m_gbuffer.owner, albedo)) {
        return;
    }
    std::vector<HeldItemDraw> lit;
    if (view.planes) {
        for (auto draw : m_heldMain) {
            draw.cascade = view.cascade;
            draw.select_shadow();
            if (held_visible(draw, *view.planes)) {
                lit.push_back(draw);
            }
        }
    }
    auto& encoder = Rhi::current_device().graphics();
    // The read-only table always gives the same material for equal paths. Any other
    // callback could replace an import, so submit its draw before the next lookup.
    const bool group =
        PerformanceLevers().Enabled(PerfLever::DrawSubmissionReuse) &&
        (!albedo || !view.static_model_tex || view.static_model_tex.target<StaticModelTexLookup>());
    std::span<const HeldItemDraw> remaining(view.planes ? lit : m_heldShadows);
    while (!remaining.empty()) {
        const auto& draw = remaining.front();
        remaining = remaining.subspan(1);
        if (draw.cascade != view.cascade || draw.level < 0) {
            continue;
        }
        const auto& prop = m_staticPropCache[draw.prop];
        const auto* mesh = held_mesh(prop, draw.level);
        if (!mesh) {
            continue;
        }
        std::span<const glm::mat4> models(&prop.model, 1);
        if (group) {
            m_litCasters.clear();
            while (!remaining.empty() && m_litCasters.size() < kStaticInstanceCapacity) {
                const auto& next = remaining.front();
                if (next.cascade != draw.cascade || next.level != draw.level) {
                    break;
                }
                const auto& candidate = m_staticPropCache[next.prop];
                if (candidate.pathIndex != prop.pathIndex ||
                    candidate.materialPathIndex != prop.materialPathIndex ||
                    candidate.materialId != prop.materialId) {
                    break;
                }
                if (m_litCasters.empty()) {
                    m_litCasters.push_back(prop.model);
                }
                m_litCasters.push_back(candidate.model);
                remaining = remaining.subspan(1);
            }
            if (!m_litCasters.empty()) {
                models = m_litCasters;
            }
        }
        const auto* texture = albedo && view.static_model_tex
                                  ? view.static_model_tex(m_propMeshPaths[prop.materialPathIndex])
                                  : nullptr;
        const Rhi::InstanceBatch batch{
            m_instances.handle(), mesh->geometry(), mesh->indexCount, models};
        const Rhi::CasterDraw command{caster.handle(),
                                      m_gbuffer.owner,
                                      texture && texture->maps[0] ? texture->maps[0] : albedo,
                                      batch,
                                      texture && texture->alphaTest ? 3 : 0,
                                      texture ? texture->albedoLayer : -1,
                                      mesh->hasWind ? 1.f : 0.f,
                                      texture && texture->doubleSided};
        if (encoder.draw_casters(command)) {
            if (auto* probe = PerfLeverProbe::current; probe && probe->held_caster_submitted) {
                probe->held_caster_submitted(draw.cascade, command);
            }
            if (!view.planes) {
                m_heldStats.shadow_triangles += draw.cost() * models.size();
            }
            if (view.detail) {
                view.detail->submit(draw.level, draw.cost(), models.size());
            }
        }
    }
    Rhi::finish_casters();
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
        int residentLevel = lod;
        // A missing far mesh should fall back to LOD3 before trying finer levels.
        // Cache failed loads too so steady frames do no new probing or allocation.
        if (cp.authoredTree || lod == 4) {
            for (int mesh_lod = lod - 1; !resolved.first && mesh_lod >= 0; --mesh_lod) {
                const std::string fallbackPath = LodMeshPath(basePath, mesh_lod);
                resolved = resolve_mesh(fallbackPath, fallbackPath);
                residentLevel = mesh_lod;
            }
        } else if (!resolved.first) {
            resolved = resolve_mesh(basePath, basePath);
            residentLevel = 0;
        }
        rit = m_resolveMemo
                  .insert_or_assign(rkey,
                                    ResolvedMesh{resolved.first,
                                                 std::move(resolved.second),
                                                 m_mesh_preparation->generation,
                                                 residentLevel})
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
        // Bound: one index per cached prop, rebuilt only when the cache changes.
        if (m_staticPropAllCandidates.empty()) {
            for (std::size_t i = 0; i < m_staticPropCache.size(); ++i)
                if (m_staticPropCache[i].entity != entt::null)
                    m_staticPropAllCandidates.push_back(i);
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
    const bool allLodBounds = ctx.temporal_resolve && ctx.lod_crossfade_all;
    const bool staleBounds = !m_staticPropIndexValid ||
                             m_staticPropImpostorBounds != impostorBounds ||
                             m_allLodBounds != allLodBounds ||
                             m_staticPropIndexGeneration != m_mesh_preparation->generation;
    if (staleBounds || m_staticPropIndex.dirty()) {
        if (ctx.frozen_replay)
            throw std::logic_error("Replay cannot rebuild static spatial bounds");
        if (staleBounds)
            m_staticPropIndex.InvalidateAll();
        m_staticPropIndexValid = false;
        m_staticPropIndex.RebuildDirty([&](const std::vector<std::size_t>& slots) {
            return BuildStaticPropSpatialIndex(
                m_staticPropCache,
                slots,
                [&](const auto& cp, int lod) {
                    return resolve_static_prop_lod(ctx, input, cp, lod)->second.first;
                },
                input.tree_impostor_center,
                input.tree_impostor_radius,
                allLodBounds);
        });
        m_allLodBounds = allLodBounds;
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

namespace {
bool sphere_culled_by_frustum(const glm::vec3& center, float radius, const glm::vec4 (&planes)[6]) {
    for (const auto& plane : planes) {
        if (glm::dot(glm::vec4(center, 1.0f), plane) < -radius) {
            return true;
        }
    }
    return false;
}

void UploadStaticSeasonAndWeather(Shader& shader,
                                  const RenderContext& ctx,
                                  const GBufferPassInput& input,
                                  const StaticModelTex* material,
                                  const StaticModelTex* texture,
                                  const std::string& base_path,
                                  bool leaf) {
    // Procedural leaves can share the tree leaf material's palette without changing
    // their existing texture bindings or cutout policy.
    const auto* seasonal = material;
    if (!seasonal && leaf && base_path.starts_with("procgen://tree") && input.static_model_tex) {
        seasonal = input.static_model_tex(Canopy::Key(2));
    }
    shader.setMat4("u_leafRamp",
                   seasonal && seasonal->seasonRamp ? seasonal->seasonRamp->keys : glm::mat4(0));
    if (const auto* frame = ctx.surface_weather) {
        const std::string_view fallback = leaf ? "fibre" : "matte_dielectric";
        shader.setVec4(
            "u_surfaceResponse",
            frame->Profile(material ? std::string_view(material->physicalMaterial) : fallback));
        shader.setInt("u_retentionMask", texture && texture->retentionMask ? 1 : 0);
    }
}

void UploadImpostorParameters(Shader& impostor_program,
                              const RenderContext& ctx,
                              const GBufferPassInput& input,
                              const Canopy* canopy,
                              const glm::mat4& static_view,
                              const glm::vec3& camera_pos,
                              int grid,
                              int material) {
    impostor_program.setMat4("u_view", static_view);
    UploadSurfaceWeather(impostor_program, ctx.surface_weather, "fibre");
    const auto* leaves = input.static_model_tex ? input.static_model_tex(Canopy::Key(2)) : nullptr;
    impostor_program.setFloat("u_seasonPhase", ctx.season_phase);
    impostor_program.setMat4(
        "u_leafRamp", leaves && leaves->seasonRamp ? leaves->seasonRamp->keys : glm::mat4(0));
    // The far picture keeps one tint: the leaves', or that of the first page that passes light.
    glm::vec4 light(1, 1, 1, 0);
    glm::vec2 roughness(1);
    for (std::size_t role = Canopy::roles.size(); role-- > 0;) {
        const auto* page =
            input.static_model_tex ? input.static_model_tex(Canopy::Key(role)) : nullptr;
        if (!page)
            continue;
        if (page->leafLight.a > 0.0f && light.a == 0.0f) {
            light = glm::vec4(glm::vec3(page->leafLight), 1);
            roughness.x = page->meanRoughness;
        } else if (page->leafLight.a == 0.0f) {
            roughness.y = page->meanRoughness;
        }
    }
    impostor_program.setVec4("u_farLeafLight", light);
    impostor_program.setVec2("u_farRoughness", roughness);
    impostor_program.setMat4("u_prev_view_proj", ctx.prev_view_proj);
    const auto projection = ctx.camera->GetProjectionMatrix(static_cast<int>(ctx.screen_width),
                                                            static_cast<int>(ctx.screen_height));
    impostor_program.setMat4("u_current_view_proj", projection * static_view);
    impostor_program.setVec2("u_render_size", glm::vec2(ctx.internal_w(), ctx.internal_h()));
    // A producer crop only covers its own reference directions.
    const bool sameViews = canopy && canopy->grid.gridResolution == grid;
    impostor_program.setVec2("u_quadExtent", sameViews ? canopy->quadExtent : glm::vec2(1));
    impostor_program.setVec3("u_cameraPos", camera_pos);
    impostor_program.setVec3("u_prevCameraPos", ctx.prev_eye.value_or(camera_pos));
    impostor_program.setFloat("u_radius", canopy ? canopy->radius : input.tree_impostor_radius);
    impostor_program.setVec3("u_center", canopy ? canopy->center : input.tree_impostor_center);
    impostor_program.setFloat("u_grid", static_cast<float>(grid));
    impostor_program.setFloat("u_materialId", static_cast<float>(material) / 255.0f);
    impostor_program.setInt("u_albedo", 0);
    impostor_program.setInt("u_normal", 1);
}

template<class Draws>
std::uint64_t SumHeldDrawCosts(const Draws& draws) {
    std::uint64_t total = 0;
    for (const auto& draw : draws) {
        total += draw.cost();
    }
    return total;
}

void UploadStaticFrameUniforms(Shader* shader,
                               const RenderContext& ctx,
                               const GBufferPassInput& input,
                               const glm::mat4& static_proj,
                               const glm::mat4& static_view,
                               const SpecularAntialiasing& specular_aa) {
    shader->setMat4("projection", static_proj);
    shader->setMat4("view", static_view);
    UploadMotionCamera(*shader, ctx);
    shader->setBool("u_mipDebug", input.texture_pool.debug);
    shader->setFloat("u_lodBias", //  render-scale mip bias
                     ctx.screen_width > 0u
                         ? std::log2((float)ctx.internal_w() / (float)ctx.screen_width)
                         : 0.0f);
    shader->setMat3("u_normalViewMatrix", glm::mat3(static_view));
    UploadSurfaceWeather(*shader, ctx.surface_weather, "matte_dielectric");
    UploadGroundContact(*shader, ctx.surface_weather, kInstancedContactBand);
    shader->setFloat("u_seasonPhase", ctx.season_phase);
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
    shader->setInt("u_terrainRoughnessValid", ctx.terrain_roughness_valid);
    SetSpecularAntialiasing(*shader, specular_aa);
}

template<class CachedProp, class ResolveMesh>
LodFade ResolveStaticPropFade(const RenderContext& ctx,
                              const CachedProp& cp,
                              std::uint64_t lod_frame,
                              bool held_aiming,
                              bool tree_atlas,
                              bool leaving_atlas,
                              bool atlas_available,
                              int lod,
                              std::uint64_t& held_cost,
                              ResolveMesh&& resolve_mesh) {
    const bool hero = cp.lodChain && cp.lodChain->has_value() && cp.lodChain->value().hero;
    const bool eligible =
        ctx.temporal_resolve && (ctx.lod_crossfade_all || hero || atlas_available) &&
        (!leaving_atlas || atlas_available) && !(cp.heldSlot != SIZE_MAX && held_aiming);
    auto fade = cp.fade;
    fade.select(lod_frame, lod, eligible);
    if (fade.step) {
        // A missing variant can resolve to the exact same resident mesh.
        // Never mask a lone draw or submit that fallback twice.
        const bool atlas_pair = tree_atlas && (lod == 3 || fade.source == 3);
        const auto* from = atlas_pair && fade.source == 3 ? nullptr : resolve_mesh(fade.source);
        const auto* to = atlas_pair && lod == 3 ? nullptr : resolve_mesh(lod);
        if (from == to || (!atlas_pair && (!from || !to))) {
            fade.select(lod_frame, lod, false);
        } else if (cp.heldSlot != SIZE_MAX && from) {
            const auto extra = from->indexCount / 3u;
            if (held_cost + extra > kHeldItemTriangleBudget)
                fade.select(lod_frame, lod, false);
            else
                held_cost += extra;
        }
    }
    // Avoid retaining ordinary prop history across cache rebuilds when
    // temporal resolve is off. A new temporal sequence starts fully covered.
    if (!ctx.frozen_replay)
        cp.fade = ctx.temporal_resolve ? fade : LodFade{};
    return fade;
}

template<class CachedProp>
bool ImpostorLeafVisible(const CachedProp& cp,
                         const GBufferPassInput& input,
                         const glm::vec4 (&frustum_planes)[6]) {
    if (!cp.impostorLeaf) {
        return false;
    }
    const auto* tree = input.shared_tree_impostors ? nullptr : cp.canopy;
    const auto center = tree ? tree->center : input.tree_impostor_center;
    const glm::vec3 c(cp.model * glm::vec4(center, 1.0f));
    const float r = (tree ? tree->radius : input.tree_impostor_radius) * cp.maxScale;
    return !sphere_culled_by_frustum(c, r, frustum_planes);
}

template<class CachedProp>
float PropMeshCullRadius(const CachedProp& cp, const Mesh& mesh) {
    const float wind_pad = cp.canopy ? cp.canopy->windBound : (mesh.hasWind ? .1f : 0.f);
    return mesh.boundingSphere.w * cp.maxScale + wind_pad;
}

template<class Batch, class CachedProp>
void SyncStaticPropBatchMeta(Batch& batch,
                             Mesh* mesh,
                             const std::string& draw_path,
                             int resident_level,
                             const std::string& base_path,
                             const CachedProp& cp,
                             int lod,
                             int mask) {
    if (batch.mesh != mesh) { // adoption can replace a temporary LOD fallback
        batch.drawPath = draw_path;
        batch.residentLevel = resident_level;
        batch.basePath = base_path;
        batch.materialId = cp.materialId;
        batch.windStrength = cp.canopy ? cp.canopy->windStrength : 1.f;
        batch.canopyLevel = cp.canopy ? lod : 0;
        batch.mesh = mesh; // acknowledge only after the allocating string assignments
    }
    batch.fade = mask;
    batch.held = cp.heldSlot != SIZE_MAX;
    batch.active = true;
}

template<class Batch, class CachedProp>
void ApplyPropCosmeticDecay(Batch& batch, const CachedProp& cp, std::uint64_t world_tick) {
    // Selection can reuse an unchanged prefix. Resolve from the cached base
    // even then, so advancing or rewinding the clock never compounds wear.
    if (cp.live_fire)
        batch.surfaces[batch.selection.size() - 1].story = cp.surface.story;
    if (cp.surface.story.flags & Props::StoryState::decay) {
        batch.surfaces[batch.selection.size() - 1].story =
            Props::CosmeticDecay(cp.placement_tick, world_tick, cp.surface.story);
    }
}

void RecordDirectStaticBatchStats(GBufferDrawStats& stats,
                                  std::size_t index_count,
                                  std::size_t instance_count,
                                  bool capture,
                                  bool held,
                                  bool moving) {
    const auto triangles = (index_count / 3u) * instance_count;
    const auto capacity = StaticInstanceBatchCapacity(moving);
    const auto batches = (instance_count + capacity - 1) / capacity;
    const auto calls = capture ? instance_count : batches;
    stats.static_prop_triangles += triangles;
    stats.static_prop_draws += calls;
    stats.instances.direct_calls += calls;
    if (held)
        stats.held_items.main_triangles += triangles;
}

template<class Groups, class Submit>
void SubmitVisibleStaticGroups(const Groups& visible_groups, int bands, Submit&& submit) {
    // Draw nearer canopy bands first so their depth occludes the more
    // distant crowns. Visit only the batches, preserving instance order
    // and the retained streams. The unbound path stays a single pass.
    for (int band = 0; band < bands; ++band) {
        for (const auto& kv : visible_groups) {
            const auto& batch = kv.second;
            if (batch.active && batch.canopyLevel == band)
                submit(batch);
        }
    }
}
} // namespace

// Transfer history only when the cache changes ownership or the CPU takes
// over. Steady-state submission never waits for a count or a level readback.
void GBufferPass::recover_instance_history() {
    if (!m_indirect || !m_indirect->resident)
        return;
    auto& gpu = *m_indirect;
    gpu.resident = false;
    // If the newest copy is still in flight use the last completed bands.
    InstanceSubmissionStats ignored;
    gpu.pass.collect(gpu.snapshot(), ignored);
    if (gpu.history.size() == m_staticPropCache.size()) {
        for (std::size_t i = 0; i < gpu.history.size(); ++i) {
            if (gpu.owned[i])
                m_staticPropCache[i].previousLod = gpu.history[i];
        }
    }
}

bool GBufferPass::prepare_instance_bins(const RenderContext& ctx,
                                        const GBufferPassInput& input,
                                        const Rhi::GBufferBegin& stage,
                                        std::span<const std::size_t> candidates,
                                        CullView view,
                                        InstanceSubmissionStats& stats) {
    // Amortize the pyramid and compute setup over at least one workgroup.
    if (candidates.size() < 64 || candidates.size() > kStaticInstanceCapacity ||
        m_staticPropCache.size() > std::numeric_limits<u32>::max())
        return false;
    if (!m_indirect)
        m_indirect = std::make_unique<IndirectProps>();
    auto& gpu = *m_indirect;
    if (!input.gpu_instances || gpu.generation != m_mesh_preparation->generation)
        recover_instance_history();
    gpu.generation = m_mesh_preparation->generation;
    if (!gpu.resident) {
        gpu.measured = false;
        gpu.selected.assign(m_staticPropCache.size(), false);
    } else {
        for (const auto& item : gpu.items)
            gpu.selected[item.slot] = false;
    }
    gpu.items.clear();
    gpu.groups.clear();
    gpu.bins.clear();
    gpu.batches.clear();

    // Resolve each mesh/material family once. Missing levels can alias the
    // same physical mesh, in which case all of them append into one bin.
    const auto family = [&](const CachedStaticProp& cp) -> u32 {
        std::array<Mesh*, kStaticPropLodCount> meshes{};
        std::array<std::string, kStaticPropLodCount> paths;
        std::array<int, kStaticPropLodCount> resident_levels{};
        for (int level = 0; level < kStaticPropLodCount; ++level) {
            const auto& resolved = resolve_static_prop_lod(ctx, input, cp, level)->second;
            if (!resolved.first || !resolved.first->indexCount ||
                resolved.first->material.alpha_mode == Authoring::LMeshAlphaMode::Blend)
                return UINT32_MAX;
            const auto i = static_cast<std::size_t>(level);
            meshes[i] = resolved.first;
            paths[i] = resolved.second;
            resident_levels[i] = resolved.level;
        }
        const auto id = static_cast<u32>(gpu.groups.size());
        auto& group = gpu.groups.emplace_back();
        for (std::size_t i = 0; i < meshes.size(); ++i) {
            auto& level = group.levels[i];
            const auto* mesh = meshes[i];
            level.sphere = mesh->boundingSphere;
            level.indices = mesh->indexCount;
            level.wind = mesh->hasWind ? .1f : 0.f;
            if (cp.lodChain && cp.lodChain->has_value()) {
                const auto& chain = cp.lodChain->value();
                group.hero = chain.hero;
                level.deviation = chain.deviation[i];
                gpu.measured = true;
            } else if (cp.bush) {
                level.deviation = BushLodChain(ctx.lod_view).deviation[i];
                gpu.measured = true;
            }
            // Unweighted foliage can sway by up to a tenth of its local
            // height. Include this in the occlusion envelope even at low scale.
            const float height = std::abs(level.sphere.y) + level.sphere.w;
            const float sway = mesh->hasWind ? level.wind : .1f * height;
            group.wind = std::max(group.wind, sway);
            group.radius =
                std::max(group.radius, glm::length(glm::vec3(level.sphere)) + level.sphere.w);
            const auto first = std::find(meshes.begin(), meshes.end(), mesh);
            const auto earlier = static_cast<std::size_t>(first - meshes.begin());
            if (earlier < i) {
                level.bin = group.levels[earlier].bin;
                continue;
            }
            level.bin = static_cast<u32>(gpu.bins.size());
            gpu.bins.emplace_back();
            auto& batch = gpu.batches.emplace_back();
            batch.mesh = meshes[i];
            batch.drawPath = std::move(paths[i]);
            batch.residentLevel = resident_levels[i];
            batch.basePath = m_propMeshPaths[cp.materialPathIndex];
            batch.materialId = cp.materialId;
        }
        return id;
    };
    std::unordered_map<u64, u32> families;
    std::vector<u32> sizes;
    const auto prior = stage.resources.motion_history().previous(input.replay_motion());
    for (const auto slot : candidates) {
        const auto& cp = m_staticPropCache[slot];
        // Atlas/coverage decisions, held budgets and glass ordering remain
        // under their existing owners.
        if (cp.authoredTree || cp.impostorTree || cp.heldSlot != SIZE_MAX ||
            cp.motion.moved(prior, cp.model) || !static_prop_supported(ctx, cp))
            continue;
        const auto key = (u64{cp.pathIndex} << 32) | cp.materialId;
        auto [it, inserted] = families.try_emplace(key);
        if (inserted) {
            it->second = family(cp);
            sizes.resize(gpu.groups.size());
        }
        const auto id = it->second;
        if (id == UINT32_MAX)
            continue;
        ++sizes[id];
        auto surface = cp.surface;
        if (surface.story.flags & Props::StoryState::decay)
            surface.story =
                Props::CosmeticDecay(cp.placement_tick, ctx.world_tick, cp.surface.story);
        gpu.items.push_back({cp.model, surface, cp.maxScale, id, static_cast<u32>(slot)});
        gpu.selected[slot] = true;
    }
    if (gpu.items.empty())
        return false;
    const auto depth = stage.resources.texture("gbuffer_depth");
    if (!input.gpu_instances) {
        // Only explicit counter captures read the terrain back. Ordinary CPU
        // fallback lets the depth test reject covered fragments without a stall.
        const auto width = ctx.internal_w();
        const auto height = ctx.internal_h();
        std::vector<float> pixels(static_cast<std::size_t>(width) * height);
        if (!Rhi::read_pixels(Rhi::TextureSlice{stage.resources, depth},
                              {0, 0, {width, height}},
                              Rhi::PixelFormat::Depth32F,
                              std::as_writable_bytes(std::span(pixels))))
            return false;
        auto current = Hiz::BuildReference(pixels, width, height);
        view.use_hiz = ctx.frame_index == gpu.cpu_frame + 1 && !gpu.cpu_depth.extents.empty() &&
                       gpu.cpu_depth.extents.front() == Hiz::Extent{width, height};
        view.previous = gpu.cpu_view;
        for (const auto& item : gpu.items) {
            const auto& group = gpu.groups[item.group];
            auto& previous = m_staticPropCache[item.slot].previousLod;
            const auto choice = CullInstanceCpu(
                view, group, item, previous, stats.completed, &gpu.cpu_depth, &current);
            previous = choice.history;
            if (choice.level >= 0) {
                const auto level = static_cast<std::size_t>(choice.level);
                auto& batch = gpu.batches[group.levels[level].bin];
                batch.mats.push_back(item.model);
                batch.surfaces.push_back(item.surface);
            }
        }
        gpu.cpu_depth = std::move(current);
        gpu.cpu_view = view.current;
        gpu.cpu_frame = ctx.frame_index;
        stats.candidates = gpu.items.size();
        stats.has_readback = true;
        stats.source_frame = ctx.frame_index;
        return true;
    }
    if (!gpu.resident) {
        gpu.history.clear();
        for (const auto& prop : m_staticPropCache)
            gpu.history.push_back(prop.previousLod);
        gpu.owned.assign(gpu.history.size(), false);
    }
    for (std::size_t i = 0; i < sizes.size(); ++i) {
        for (const auto& level : gpu.groups[i].levels)
            gpu.bins[level.bin].capacity = sizes[i];
    }
    u32 first = 0;
    for (auto& bin : gpu.bins) {
        bin.first = first;
        first += bin.capacity;
    }
    gpu.pass.terrain(view,
                     {depth, ctx.internal_w(), ctx.internal_h(), &stage.resources},
                     input.root_path,
                     ctx.frame_index);
    const auto seed = gpu.resident ? std::span<const int>{} : std::span<const int>(gpu.history);
    if (!gpu.pass.dispatch(input.root_path,
                           view,
                           gpu.items,
                           gpu.groups,
                           gpu.bins,
                           seed,
                           gpu.pass.prior_depth(),
                           gpu.pass.current_depth()))
        return false;
    for (const auto& item : gpu.items)
        gpu.owned[item.slot] = true;
    gpu.resident = true;
    stats.candidates = gpu.items.size();
    gpu.pass.observe(ctx.frame_index, stats, gpu.snapshot(), input.capture_instance_counts);
    return true;
}

void GBufferPass::collect_previous_models(const InstanceBatchCached& batch,
                                          const std::optional<HistoryKey>& prior) {
    // Selection order is also the order of the retained matrix stream.
    // Only changed batches need a second upload.
    const auto indices = batch.selection.indices();
    m_previousModels.clear();
    for (std::size_t i = 0; i < indices.size(); ++i) {
        const auto& prop = m_staticPropCache[indices[i]];
        if (prop.motion.moved(prior, prop.model)) {
            if (m_previousModels.empty())
                m_previousModels.assign(batch.mats.begin(), batch.mats.end());
            m_previousModels[i] = prop.motion.previous;
        }
    }
}

void GBufferPass::count_glass(const InstanceBatchCached& batch) {
    // Mirror the forward encoder's rejection of singular normal transforms.
    const auto count = std::ranges::count_if(batch.mats, [](const glm::mat4& model) {
        const auto determinant = glm::determinant(glm::mat3(model));
        return std::isfinite(determinant) && determinant != 0;
    });
    const auto instances = static_cast<std::uint64_t>(count);
    const auto triangles = static_cast<std::uint64_t>(batch.mesh->indexCount / 3u);
    m_propGlassDraws += static_cast<std::size_t>(instances);
    m_propGlassTriangles += triangles * instances;
    m_glassDetail.submit(batch.residentLevel, triangles, instances);
    if (batch.held)
        m_heldGlassTriangles += triangles * instances;
}

void GBufferPass::geometry_pass_static_meshes(const RenderContext& ctx,
                                              const GBufferPassInput& input,
                                              const Rhi::GBufferBegin& stage,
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
    if (!ValidDrawProgram(shader, stats))
        return;
    const auto refuse = [&] {
        stats.refusal = FarWorldRefusal::HostAttachFailed;
        if (capture)
            capture->abort();
    };
    const Rhi::GBufferProgram pipeline{stage,
                                       shader->handle(),
                                       capture || surface,
                                       Rhi::GBufferProducer::Static,
                                       Rhi::static_samples(input)};
    const glm::mat4 static_view = camera.GetViewMatrix();
    const glm::vec2 static_taau_jit = ctx.taau_jitter_ndc; //  TAAU (0 when off)
    glm::mat4 static_proj =
        ctx.far_world_ladder
            ? ctx.gbuffer_projection
            : ReversedZPerspective(glm::radians(camera.Zoom),
                                   (float)ctx.screen_width / (float)ctx.screen_height,
                                   camera.GetNearPlane(),
                                   camera.GetFarPlane());
    if (!ctx.far_world_ladder) {
        static_proj[2][0] += static_taau_jit.x;
        static_proj[2][1] += static_taau_jit.y;
    }
    prepare_static_props(registry, ctx.frozen_replay);
    if (!ctx.frozen_replay)
        refresh_prop_fire(registry);
    // Group by the resolved mesh after per-instance selection. Keep material
    // lookup on the base path so every level retains its bark/leaf textures.
    const glm::vec3 cameraPos = camera.Position;
    const bool impostorsOn = input.tree_impostor_enabled;
    const auto& candidates = static_prop_candidates(ctx, input, cameraPos, frustum_planes);
    CullView cull;
    std::copy_n(frustum_planes, cull.planes.size(), cull.planes.begin());
    cull.camera = cameraPos;
    cull.current = static_proj * static_view;
    cull.focal = ctx.lod_view.focalPixels;
    cull.bias = ctx.lod_view.policy.bias;
    cull.coarse_heroes = ctx.lod_view.policy.coarsePlacedHeroes;
    const bool binned = (input.gpu_instances || input.capture_instance_counts) && !capture &&
                        !surface && !ctx.frozen_replay &&
                        prepare_instance_bins(ctx, input, stage, candidates, cull, stats.instances);
    if (!binned && !ctx.frozen_replay)
        recover_instance_history();
    auto& encoder = Rhi::current_device().graphics();
    if (!encoder.bind_gbuffer(pipeline)) {
        release_anchor_chunks();
        refuse();
        return;
    }
    uniforms.Reset();
    UploadStaticFrameUniforms(shader, ctx, input, static_proj, static_view, m_specular_aa);
    if (auto* probe = PerfLeverProbe::current) {
        probe->prop_population = m_staticPropSlots.size();
        probe->prop_candidates = candidates.size();
        probe->prop_cells = m_staticPropWork.cells;
    }
    for (auto& kv : m_visibleGroups) {
        kv.second.selection.Begin();
        kv.second.active = false;
    }
    for (auto& atlas : m_impostorBatches)
        atlas.selection.Begin();
    // Held shadow draws and the selected main levels have first claim on the cap.
    std::uint64_t heldCost = SumHeldDrawCosts(m_heldMain) + SumHeldDrawCosts(m_heldShadows);
    for (const std::size_t propIndex : candidates) {
        if (binned && m_indirect->selected[propIndex])
            continue;
        const CachedStaticProp& cp = m_staticPropCache[propIndex];
        const float dist = glm::length(cp.position - cameraPos);
        const bool authoredTree = cp.authoredTree;
        const auto choice = prop_level(cp, dist, impostorsOn, ctx.lod_view);
        if (!ctx.frozen_replay)
            cp.previousLod = choice.history;
        int lod = choice.level;
        if (cp.heldSlot != SIZE_MAX) {
            lod = m_heldMain[cp.heldSlot].level;
            if (lod < 0) {
                continue;
            }
        }
        // This atlas covers only the authored species. All other trees retain mesh LOD2;
        // never fall back to the old LOD3 cross-card when no usable atlas covers them.
        if (cp.impostorTree && !authoredTree) {
            lod = std::min(lod, 2);
        }
        // An outgoing atlas must still have terrain support at this camera.
        const bool treeAtlas = authoredTree && cp.impostorTree;
        if (treeAtlas && impostorsOn && lod == 3 && dist > input.tree_impostor_range)
            continue;
        const bool leavingAtlas =
            ctx.temporal_resolve && treeAtlas &&
            (cp.fade.target == 3 || (cp.fade.source == 3 && cp.fade.target == lod));
        bool impostor_candidate = impostorsOn && leavingAtlas && dist <= input.tree_impostor_range;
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
        const bool atlasAvailable = submission == StaticPropSubmission::Impostor;
        if (submission == StaticPropSubmission::Refused) {
            // Refusing the billboard must not remove its leaf, bark or trunk parts.
            // Rejoin ordinary mesh batching with the same transform/material/attribution.
            if (lod == 3)
                lod = 2;
        }
        const auto fade = ResolveStaticPropFade(
            ctx,
            cp,
            m_lodFrame,
            m_heldAiming,
            treeAtlas,
            leavingAtlas,
            atlasAvailable,
            lod,
            heldCost,
            [&](int level) -> Mesh* {
                return resolve_static_prop_lod(ctx, input, cp, level)->second.first;
            });
        for (int side = 0; side < (fade.step ? 2 : 1); ++side) {
            lod = side ? fade.source : fade.target;
            const int mask = side ? -fade.mask() : fade.mask();
            if (atlasAvailable && lod == 3) {
                // A single leaf representative draws the entire tree.
                if (ImpostorLeafVisible(cp, input, frustum_planes)) {
                    const auto variant = input.shared_tree_impostors ? 0u : cp.variant;
                    const auto slot = variant * static_cast<std::size_t>(LodFade::steps) +
                                      static_cast<std::size_t>(mask);
                    auto& atlas = m_impostorBatches[slot];
                    atlas.fade = mask;
                    auto& impostorInstances = atlas.instances;
                    if (atlas.selection.Select(propIndex)) {
                        impostorInstances.resize(atlas.selection.size() - 1);
                        impostorInstances.push_back({cp.model, glm::vec4(cp.surface.tint, 1.0f)});
                    }
                    atlas.material = static_cast<int>(cp.materialId);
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
            const float radius = PropMeshCullRadius(cp, *mesh);
            const bool culled =
                sphere_culled_by_frustum(world_sphere_center, radius, frustum_planes);
            if (culled)
                continue;
            if (!static_prop_supported(ctx, cp))
                continue;
            // Group by a cheap uint64 (no per-instance string alloc/copy/compare).
            const std::uint64_t gkey =
                rkey ^ (static_cast<std::uint64_t>(cp.materialId) * std::uint64_t{0x100000001B3}) ^
                (static_cast<std::uint64_t>(static_cast<std::uint32_t>(mask)) *
                 std::uint64_t{0xD6E8FEB86659FD93});
            auto& batch = BeginStaticPropBatch(m_visibleGroups, gkey);
            SyncStaticPropBatchMeta(batch,
                                    mesh,
                                    rit->second.second,
                                    rit->second.level,
                                    m_propMeshPaths[cp.materialPathIndex],
                                    cp,
                                    lod,
                                    mask);
            batch.materialId = cp.materialId;
            if (batch.selection.Select(propIndex)) {
                batch.mats.resize(batch.selection.size() - 1);
                batch.surfaces.resize(batch.selection.size() - 1);
                batch.mats.push_back(cp.model);
                batch.surfaces.push_back(cp.surface);
            }
            ApplyPropCosmeticDecay(batch, cp, ctx.world_tick);
        }
    }
    release_anchor_chunks();
    for (auto& kv : m_visibleGroups) {
        if (kv.second.selection.Finish()) {
            kv.second.mats.resize(kv.second.selection.size());
            kv.second.surfaces.resize(kv.second.selection.size());
        }
    }
    for (auto& atlas : m_impostorBatches)
        if (atlas.selection.Finish())
            atlas.instances.resize(atlas.selection.size());
    const bool cull_was_enabled = caller.cull_enabled;
    // A debug surface replay traverses the same batches again.
    m_runtime_glass.clear();
    m_propGlassDraws = 0;
    m_propGlassTriangles = 0;
    m_heldGlassTriangles = 0;
    int lastMask = LodFade::steps;
    const auto& motion = stage.resources.motion_history();
    const bool replayMotion = ctx.frozen_replay || input.replay_motion();
    const auto prior = motion.previous(replayMotion);
    const auto pending = motion.next_write();
    const auto submitBatch = [&](const InstanceBatchCached& batch,
                                 const Rhi::InstanceIndirect* args = nullptr) {
        const std::vector<glm::mat4>& matrices = batch.mats;
        Mesh* mesh = batch.mesh;
        if (!mesh || (!args && matrices.empty()))
            return;
        // Set when the mesh identity cannot be recorded: the draw is still submitted,
        // carrying an unsupported (path-less) identity so the scene is unchanged.
        bool identity_path_unrecordable = false;
        if (capture) {
            if (mesh->indexCount >
                static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max())) {
                capture->unsupported("diagnostic_static_mesh_index_count");
                return;
            }
            // Bound temporary LOD-path copies to the registry's 1,024-byte UTF-8 limit.
            identity_path_unrecordable =
                batch.basePath.size() > 1024 || batch.drawPath.size() > 1024;
        }
        // Look up the base material even on a coarser mesh. A bush is leaf sprays at
        // every distance, so its cutout, light and wind never change with the mesh.
        const auto* material =
            input.static_model_tex ? input.static_model_tex(batch.basePath) : nullptr;
        const auto* texture = pipeline.models.albedo ? material : nullptr;
        const bool leaf = batch.basePath.ends_with("_leaf");
        UploadStaticSeasonAndWeather(*shader, ctx, input, material, texture, batch.basePath, leaf);
        const bool bush = batch.basePath.starts_with("procgen://bush_");
        const bool distant = batch.drawPath.find(".lod") != std::string::npos;
        const bool cards = leaf || bush;
        const bool two_sided = texture ? texture->doubleSided : cards;
        const float wind = texture || mesh->hasWind ? batch.windStrength : (cards ? .85f : 0.f);
        const int alpha = texture ? (texture->alphaTest ? 3 : 0) : (cards ? 2 : 0);

        DiagnosticSubmission submission{};
        std::string generated_key;
        if (capture) {
            std::uint32_t resolved_lod = static_cast<std::uint32_t>(batch.canopyLevel);
            for (int level = 1; !identity_path_unrecordable && level < kStaticPropLodCount;
                 ++level) {
                if (batch.drawPath == LodMeshPath(batch.basePath, level)) {
                    resolved_lod = static_cast<std::uint32_t>(level);
                    break;
                }
            }
            const bool generated = batch.drawPath.starts_with("procgen://");
            const bool unattributed = identity_path_unrecordable;
            generated_key = generated && !identity_path_unrecordable
                                ? "procedural/" + batch.drawPath.substr(10)
                                : std::string{};
            const std::string_view variant = identity_path_unrecordable
                                                 ? "static_mesh_identity_path_limit"
                                             : input.far_selection.effective == FarWorldMode::Ladder
                                                 ? "instanced_static_mesh_ladder"
                                                 : "instanced_static_mesh";
            submission = {.mesh_path =
                              unattributed || generated ? std::string_view{} : batch.drawPath,
                          .shader_variant = variant,
                          .chunk = {},
                          .lod = resolved_lod,
                          .ownership = DiagnosticOwnership::Live,
                          .pass = DiagnosticPass::GBuffer,
                          .provenance = unattributed ? DiagnosticProvenance::Unsupported
                                                     : DiagnosticProvenance::Mesh,
                          .generated_mesh = generated_key};
        }
        if (mesh->material.alpha_mode == Authoring::LMeshAlphaMode::Blend) {
            // Forward glass samples the opaque snapshot. Writing its depth here
            // would both hide the background and reject the later glass draw.
            count_glass(batch);
            m_runtime_glass.push_back({mesh->geometry(),
                                       mesh->indexCount,
                                       mesh->material,
                                       mesh->glass,
                                       matrices,
                                       std::string(submission.mesh_path),
                                       std::move(generated_key),
                                       submission.lod,
                                       batch.fade});
            return;
        }
        const auto join = [&](Rhi::ProgramHandle) {
            if (capture)
                capture->write(*shader, submission);
        };
        const Rhi::InstanceBatch instances{
            m_instances.handle(), mesh->geometry(), mesh->indexCount, matrices};
        if (lastMask != batch.fade) {
            shader->setInt("u_lodFade", batch.fade);
            lastMask = batch.fade;
        }
        collect_previous_models(batch, prior);
        if (!encoder.draw_instances({.pipeline = pipeline,
                                     .batch = instances,
                                     .surfaces = batch.surfaces,
                                     .material = static_cast<int>(batch.materialId),
                                     .texture = texture,
                                     .wind = wind,
                                     .alpha_test = alpha,
                                     .flat = !texture && (bush || (leaf && distant)),
                                     .leaf_surface = !texture && bush,
                                     .cull = cull_was_enabled && !two_sided,
                                     .split_ids = capture != nullptr,
                                     .identity = Rhi::ParameterWriter(join),
                                     .indirect = args,
                                     .compiled_material = mesh->material,
                                     .previous_models = m_previousModels})) {
            refuse();
            return;
        }
        if (!replayMotion) {
            for (const auto index : batch.selection.indices())
                m_staticPropCache[index].motion.submitted = pending;
        }
        if (args) {
            ++stats.instances.indirect_calls;
        } else {
            RecordDirectStaticBatchStats(stats,
                                         mesh->indexCount,
                                         matrices.size(),
                                         capture != nullptr,
                                         batch.held,
                                         !m_previousModels.empty());
            stats.model_detail.submit(batch.residentLevel, mesh->indexCount / 3u, matrices.size());
        }
    };
    if (binned) {
        // GPU candidates have immutable models. Changes take the direct path
        // above for one frame, without a visibility readback.
        if (!replayMotion) {
            for (const auto& item : m_indirect->items)
                m_staticPropCache[item.slot].motion.submitted = pending;
        }
        for (u32 bin = 0; bin < m_indirect->batches.size(); ++bin) {
            const auto args = m_indirect->pass.indirect(bin);
            submitBatch(m_indirect->batches[bin], input.gpu_instances ? &args : nullptr);
        }
    }
    SubmitVisibleStaticGroups(m_visibleGroups, m_canopies.empty() ? 1 : 3, submitBatch);
    Rhi::finish_instances(cull_was_enabled);

    // The atlas is always the coarser side. Keep one retained stream for
    // each coverage threshold, including the ordinary unmasked draw.
    for (std::size_t slot = 0; slot < m_impostorBatches.size(); ++slot) {
        const auto& atlas = m_impostorBatches[slot];
        const auto i = slot / static_cast<std::size_t>(LodFade::steps);
        const auto& impostorInstances = atlas.instances;
        if (impostorsOn && !impostorInstances.empty()) {
            PassGl::ScopedDebugGroup impostor_group("tree_impostors");
            Shader* impostor_program =
                RefusedImpostorProgram(m_tree_impostor_shader.get(), capture);
            DebugViewPass::unsupported_surface();
            if (!ValidDrawProgram(impostor_program, stats)) {
                return;
            }
            if (i > input.tree_variant_images.size()) {
                refuse();
                return;
            }
            const auto* canopy = m_canopies.empty() ? nullptr : m_canopies[i].get();
            const auto grid = input.tree_impostor_grid;
            const auto images = i ? input.tree_variant_images[i - 1] : input.tree_impostor_images;
            const auto parameters = [&](Rhi::ProgramHandle) {
                impostor_program->setInt("u_lodFade", atlas.fade);
                impostor_program->setMat4("u_proj", static_proj);
                SetSpecularAntialiasing(*impostor_program, m_specular_aa);
                UploadImpostorParameters(*impostor_program,
                                         ctx,
                                         input,
                                         canopy,
                                         static_view,
                                         cameraPos,
                                         grid,
                                         atlas.material);
            };
            if (!encoder.draw_impostors({stage,
                                         impostor_program->handle(),
                                         capture != nullptr,
                                         m_instances.handle(),
                                         images,
                                         grid,
                                         impostorInstances,
                                         Rhi::ParameterWriter(parameters)})) {
                refuse();
                return;
            }
            stats.static_prop_triangles += 2 * impostorInstances.size();
            stats.static_prop_draws += 1 + (impostorInstances.size() - 1) / kStaticInstanceCapacity;
            // Each admitted atlas instance is a four-vertex triangle strip.
            stats.model_detail.submit(3, 2, impostorInstances.size());
            Rhi::finish_instances(cull_was_enabled);
        }
    }

    if (!ctx.frozen_replay)
        m_last_static_prop_cpu_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - _sp_t0)
                .count();
}

namespace {

// Only full-mesh draws may change topology. The first-person interior range is
// authored against LOD0 and stays on that mesh.
const Mesh*
SkinDrawMesh(const Mesh* base, size_t level, BodyDrawPlan& plan, std::vector<float>& reduced) {
    if (level > base->skinLods.size() ||
        plan.palette.size() != static_cast<size_t>(base->jointCount) * 16) {
        return nullptr;
    }
    if (!level) {
        return base;
    }
    const auto* lod = base->skinLods[level - 1].get();
    if (!luminumbra::animation::GatherSkinPalette(plan.palette, lod->jointSlots, reduced)) {
        return nullptr;
    }
    plan.palette = reduced;
    plan.ranges = {};
    plan.ranges.front() = {0, lod->indexCount};
    return lod;
}

} // namespace

void GBufferPass::draw_shadow_casters(const glm::mat4& light_space) {
    if (!m_bodyCaster || !m_bodyShader) {
        return;
    }
    auto plan = PlanBodyDraw(
        *m_bodyFrame, BodyPass::Shadow, m_bodyCaster->jointCount, m_bodyCaster->indexCount);
    auto& reduced = m_reducedPalette;
    const auto* caster = SkinDrawMesh(m_bodyCaster, m_bodyCasterLevel, plan, reduced);
    if (!caster) {
        return;
    }
    std::array<Rhi::IndexRange, plan.ranges.size()> ranges;
    std::ranges::transform(plan.ranges, ranges.begin(), [](const BodyIndexRange& range) {
        return Rhi::IndexRange{range.first, range.count};
    });
    m_bodyShader->use();
    m_bodyShader->setVec4("u_morphWeights", m_bodyMorphWeights);
    // prepare_shadow_casters admitted this caster outside replay with a
    // palette that already fits, so the shared upload never grows here.
    const auto& model = m_bodyFrame->model;
    (void)Rhi::current_device().graphics().draw_skinned_caster({m_bodyShader->handle(),
                                                                caster->geometry(),
                                                                m_palette.handle(),
                                                                caster->indexCount,
                                                                caster->jointCount,
                                                                plan.palette,
                                                                light_space,
                                                                model,
                                                                ranges});
}

bool GBufferPass::prepare_creature_casters(const RenderContext& ctx,
                                           entt::registry& registry,
                                           bool enabled) {
    LUMIN_PROFILE_ZONE_N("GL GBufferPass.prepare_creature_casters");
    namespace anim = luminumbra::animation;
    m_creatureCastersReady = false;
    if (!enabled || !ctx.camera || ctx.frozen_replay || !m_palette.handle() || !m_bodyShader ||
        !m_bodyShader->IsValid()) {
        return false;
    }

    const auto view = registry.view<const Components::TransformComponent,
                                    const Components::SkinnedMeshComponent,
                                    const anim::AnimationPlayerComponent>();
    const auto capacity = view.begin() == view.end() ? 0 : m_palette.capacity_bytes();
    const auto body = [&](entt::entity entity) {
        return entity == m_bodyOwner ? m_bodyFrame.get() : nullptr;
    };
    const auto placement = [&](entt::entity entity) {
        return PlaceSkin(ctx.camera->Position,
                         body(entity),
                         m_bodyPass,
                         view.get<const Components::TransformComponent>(entity),
                         view.get<const Components::SkinnedMeshComponent>(entity));
    };
    const auto plan = [&](entt::entity entity, const Mesh& mesh) {
        return SkinPlan(mesh,
                        body(entity),
                        BodyPass::Shadow,
                        view.get<const anim::AnimationPlayerComponent>(entity));
    };

    // Transform, draw offset and pose can all change without a registry signal. Check
    // membership against the last sorted prefix, ignoring everything beyond its cutoff.
    // An entity id includes the generation, so storage swaps cannot break a distance tie.
    auto& order = m_creatureOrder;
    const auto visit = [&](auto accept) {
        for (const auto entity : view) {
            const auto distance = placement(entity).distance;
            const bool owner = body(entity) != nullptr;
            if (!std::isfinite(distance) || (!owner && distance > kTreeCasterMaxDistance)) {
                continue;
            }
            const CreatureRank rank{owner ? -1.f : distance, entity};
            if (order.size() == kCreatureCasterBudget && rank > order.back()) {
                continue;
            }
            const auto& info = view.get<const Components::SkinnedMeshComponent>(entity);
            const auto found = m_skinnedMeshCache.find(info.meshPath);
            if (found == m_skinnedMeshCache.end() || !found->second) {
                continue;
            }
            const auto& mesh = *found->second;
            const auto palette = plan(entity, mesh).palette;
            if (!mesh.jointCount || !mesh.indexCount || palette.size_bytes() > capacity ||
                palette.size() != static_cast<std::size_t>(mesh.jointCount) * 16) {
                continue;
            }
            if (!accept(rank)) {
                return false;
            }
        }
        return true;
    };
    const auto previous_count = order.size();
    std::size_t matched = 0;
    const bool unchanged = visit([&](const CreatureRank& rank) {
                               ++matched;
                               return std::ranges::binary_search(order, rank);
                           }) &&
                           matched == order.size();
    if (!unchanged) {
        // A departure may expose a previously rejected actor. Reconsider the whole
        // view, keeping at most the budget even in a dense crowd.
        order.clear();
        order.reserve(kCreatureCasterBudget);
        visit([&](const CreatureRank& rank) {
            if (order.size() == kCreatureCasterBudget) {
                order.pop_back();
            }
            order.insert(std::ranges::lower_bound(order, rank), rank);
            return true;
        });
    }

    // Only the camera crossfades. Shadows use its target level, with one full draw
    // and one gather of the retained joints shared by all cascades and fire faces.
    bool changed = previous_count != order.size();
    for (std::size_t i = 0; i < order.size(); ++i) {
        const auto entity = order[i].second;
        const auto& info = view.get<const Components::SkinnedMeshComponent>(entity);
        const auto* base = m_skinnedMeshCache.at(info.meshPath).get();
        const auto placed = placement(entity);
        const auto level = placed.level(*base);
        auto draw = plan(entity, *base);
        auto& caster = m_creatureCasters[i];
        if (caster.base != base || caster.model != placed.model) {
            changed = true;
            caster.model = placed.model;
            caster.sphere = TransformInstanceSphere(placed.model, base->boundingSphere, 1.5f);
        }
        if (!caster.mesh || caster.base != base || caster.level != level ||
            !std::ranges::equal(caster.full, draw.palette)) {
            changed = true;
            caster.base = base;
            caster.level = level;
            caster.full.assign(draw.palette.begin(), draw.palette.end());
            caster.mesh = SkinDrawMesh(base, level, draw, caster.reduced);
            if (!caster.mesh) {
                continue;
            }
        }
        const auto morph =
            DrawMorphWeights(*caster.mesh, &view.get<const anim::AnimationPlayerComponent>(entity));
        if (caster.morph != morph) {
            changed = true;
            caster.morph = morph;
        }
    }
    if (changed) {
        ++m_creatureRevision;
    }
    m_creatureCastersReady = true;
    return !unchanged;
}

TerrainSubmitStats GBufferPass::draw_creature_casters(const glm::mat4& light_space,
                                                      const glm::vec4 (&planes)[6],
                                                      const PointLight* light) {
    LUMIN_PROFILE_ZONE_N("GL GBufferPass.draw_creature_casters");
    TerrainSubmitStats submitted;
    if (!has_creature_casters() || !m_bodyShader) {
        return submitted;
    }
    PassGl::ScopedDebugMarker group("skinned_casters");
    m_bodyShader->use();
    auto& encoder = Rhi::current_device().graphics();
    for (const auto& caster : std::span(m_creatureCasters).first(creature_caster_count())) {
        const auto* mesh = caster.mesh;
        if (!mesh || InstanceSphereCulled(caster.sphere, planes)) {
            continue;
        }
        if (light && glm::distance(light->position, glm::vec3(caster.sphere)) >
                         light->radius + caster.sphere.w) {
            continue;
        }
        m_bodyShader->setVec4("u_morphWeights", caster.morph);
        if (encoder.draw_skinned_caster({m_bodyShader->handle(),
                                         mesh->geometry(),
                                         m_palette.handle(),
                                         mesh->indexCount,
                                         mesh->jointCount,
                                         caster.palette(),
                                         light_space,
                                         caster.model})) {
            ++submitted.draws;
            submitted.indices += mesh->indexCount;
        }
    }
    return submitted;
}

void GBufferPass::geometry_pass_skinned_meshes(const RenderContext& ctx,
                                               const GBufferPassInput& input,
                                               const Rhi::GBufferBegin& stage,
                                               entt::registry& registry,
                                               const Camera& camera,
                                               const glm::vec4 (&frustum_planes)[6],
                                               GBufferDrawStats& stats,
                                               RenderResourceRegistry* history) {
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
    if (!ValidDrawProgram(shader, stats))
        return;
    const Rhi::GBufferProgram pipeline{
        stage, shader->handle(), capture || surface, Rhi::GBufferProducer::Skinned};
    auto& encoder = Rhi::current_device().graphics();
    if (!encoder.bind_gbuffer(pipeline)) {
        stats.refusal = FarWorldRefusal::HostAttachFailed;
        if (capture)
            capture->abort();
        return;
    }
    uniforms.Reset();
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
    UploadMotionCamera(*shader, ctx);
    shader->setBool("u_mipDebug", input.texture_pool.debug);
    shader->setFloat("u_lodBias", //  render-scale mip bias
                     ctx.screen_width > 0u
                         ? std::log2((float)ctx.internal_w() / (float)ctx.screen_width)
                         : 0.0f);
    shader->setMat3("u_normalViewMatrix", glm::mat3(skinned_view));
    // Unit 3 falls back to terrain to keep the sampler type valid. Only
    // a real skin array may select UV layers.
    shader->setInt("u_skinnedAlbedoLayer", stage.samples.skin ? ctx.skinned_albedo_layer : -1);
    shader->setInt("u_skinnedNormalLayer", stage.samples.skin ? ctx.skinned_normal_layer : -1);
    shader->setInt("u_terrainRoughnessValid", ctx.terrain_roughness_valid);
    SetSpecularAntialiasing(*shader, m_specular_aa);

    int lastMask = LodFade::steps;
    auto& reduced = m_reducedPalette;
    std::optional<std::int32_t> previous_set;
    const Rhi::SkinnedPageView* page = nullptr;
    // Shared plates use the same separate normal sampler as a private page. A caller
    // supplying a single linear array can still select its own interleaved layers.
    const bool split = stage.samples.skin && ctx.skinned_normals;
    std::array<Rhi::TextureHandle, 3> shared{};
    if (stage.samples.skin) {
        shared[0] = stage.samples.skin;
        if (ctx.skinned_normal_layer >= 0) {
            // Both backends validate the normal binding, including a single linear array.
            shared[1] = split ? ctx.skinned_normals : stage.samples.skin;
        }
    }
    auto* textures = ctx.scene_textures;
    const float pixels_per_slope = std::abs(skinned_proj[1][1]) * float(ctx.internal_h()) * 0.5f;
    for (auto entity : view) {
        auto const& transform = view.get<const Components::TransformComponent>(entity);
        auto const& mesh_info = view.get<const Components::SkinnedMeshComponent>(entity);
        auto const& player = view.get<const anim::AnimationPlayerComponent>(entity);

        const Mesh* base =
            lookup_mesh(mesh_info.meshPath, true, ctx.frozen_replay, input.root_path);
        if (!base || base->jointCount == 0) {
            continue;
        }

        const auto* body = entity == m_bodyOwner ? m_bodyFrame.get() : nullptr;
        const auto placement = PlaceSkin(camera.Position, body, m_bodyPass, transform, mesh_info);
        const auto basePlan = SkinPlan(*base, body, m_bodyPass, player);
        const auto& model = placement.model;
        // Bind-pose bounds share the draw's complete model transform, with
        // the existing animation-sway padding applied to the world radius.
        if (!body &&
            InstanceSphereCulled(TransformInstanceSphere(model, base->boundingSphere, 1.5f),
                                 frustum_planes)) {
            continue;
        }
        const bool local = placement.first_person;
        if (textures && !ctx.frozen_replay) {
            // How tall the model is on screen decides how large its textures are.
            const auto sphere = TransformInstanceSphere(model, base->boundingSphere, 1.0f);
            const float away = glm::distance(camera.Position, glm::vec3(sphere)) - sphere.w;
            const float tall = 2.0f * float(ctx.internal_h()); // Close enough to touch.
            textures->skinned_pages().request(
                static_cast<u32>(mesh_info.textureSet),
                local || away <= 0.0f ? tall
                                      : std::min(tall, 2.0f * sphere.w * pixels_per_slope / away));
        }
        const auto requested = placement.level(*base);
        const bool enabled =
            ctx.temporal_resolve && ctx.lod_crossfade_all && !local && !base->skinLods.empty();
        LodFade fade;
        if (enabled) {
            const auto prev = m_skinFades.find(entity);
            if (prev != m_skinFades.end() && prev->second.mesh == base)
                fade = prev->second.fade;
        }
        fade.select(m_lodFrame, static_cast<int>(requested), enabled);
        if (enabled && !ctx.frozen_replay)
            m_skinFades[entity] = {base, fade};
        bool palette_stored = false;
        for (int side = 0; side < (fade.step ? 2 : 1); ++side) {
            const auto level = static_cast<std::size_t>(side ? fade.source : fade.target);
            const int mask = side ? -fade.mask() : fade.mask();
            auto plan = basePlan;
            const auto* mesh = SkinDrawMesh(base, level, plan, reduced);
            if (!mesh) {
                continue;
            }
            if (lastMask != mask) {
                shader->setInt("u_lodFade", mask);
                lastMask = mask;
            }
            const auto identity = [&](Rhi::ProgramHandle) {
                if (capture) {
                    capture->write(
                        *shader,
                        {.mesh_path = mesh_info.meshPath,
                         .shader_variant = input.far_selection.effective == FarWorldMode::Ladder
                                               ? "skinned_mesh_ladder"
                                               : "skinned_mesh",
                         .chunk = {},
                         .lod = static_cast<uint32_t>(level),
                         .ownership = DiagnosticOwnership::Live,
                         .pass = DiagnosticPass::GBuffer,
                         .provenance = DiagnosticProvenance::Mesh});
                }
            };
            std::array<Rhi::IndexRange, plan.ranges.size()> ranges;
            std::ranges::transform(plan.ranges, ranges.begin(), [](const BodyIndexRange& range) {
                return Rhi::IndexRange{range.first, range.count};
            });
            // Reset every lane on every draw, including ordinary LMS2 after a morph mesh.
            const auto morph = DrawMorphWeights(*mesh, &player);
            const auto skeleton = reinterpret_cast<std::uintptr_t>(player.skeleton);
            shader->setVec4("u_morphWeights", morph);
            const auto texture_set = mesh_info.textureSet;
            if (texture_set != previous_set) {
                previous_set = texture_set;
                const auto set = static_cast<u32>(texture_set);
                page = textures ? textures->skinned_pages().view(set) : nullptr;
                // A negative layer means none is loaded.
                int albedo = -1, normal = -1;
                if (page) {
                    albedo = 0;
                    normal = page->maps[1] ? 0 : -1;
                } else if (stage.samples.skin && ctx.skinned_albedo_layer >= 0) {
                    const int first = textures ? textures->skinned_set_layer(set)
                                               : (split ? texture_set : 2 * texture_set);
                    albedo = first < 0 ? -1 : ctx.skinned_albedo_layer + first;
                    if (first >= 0 && ctx.skinned_normal_layer >= 0) {
                        normal = ctx.skinned_normal_layer + first;
                    }
                }
                shader->setInt("u_skinnedAlbedoLayer", albedo);
                shader->setInt("u_skinnedNormalLayer", normal);
                shader->setInt("u_staticNormalsBound", page != nullptr || shared[1]);
                shader->setInt("u_staticSurfaceLayer", page && page->maps[2] ? 0 : -1);
            }
            const SurfaceStateModel::SurfaceView coat_view{placement.distance,
                                                           static_cast<unsigned>(level)};
            // Every draw sets the coat, so bare skin never keeps the last one.
            shader->setVec4("u_coat",
                            SurfaceStateModel::CoatUniform(
                                {mesh_info.coatStrength, mesh_info.coatLay}, model, coat_view));
            if (!encoder.draw_skinned({pipeline,
                                       mesh->geometry(),
                                       m_palette.handle(),
                                       mesh->indexCount,
                                       mesh->jointCount,
                                       plan.palette,
                                       model,
                                       static_cast<int>(mesh_info.materialId),
                                       {mesh_info.tintR, mesh_info.tintG, mesh_info.tintB},
                                       ctx.frozen_replay || input.replay_motion(),
                                       Rhi::ParameterWriter(identity),
                                       ranges,
                                       entity,
                                       skeleton,
                                       page ? page->maps : shared})) {
                stats.refusal = FarWorldRefusal::HostAttachFailed;
                if (capture)
                    capture->abort();
                continue;
            }
            if (history && !palette_stored) {
                history->store_palette(static_cast<u32>(entity),
                                       plan.palette,
                                       {mesh->geometry(), skeleton, model, morph});
                palette_stored = true;
            }
            for (const auto& range : ranges) {
                if (!range.count)
                    continue;
                stats.skinned_draws++;
                stats.skinned_indices += range.count;
            }
        }
    }
    Rhi::finish_skinned();
}

} // namespace Luminumbra::Rendering
