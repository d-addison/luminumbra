#include "rendering/rhi/AccelerationStructure.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <utility>
#include <vector>

#include <glm/common.hpp>
#include <glm/geometric.hpp>
#include <glm/vec4.hpp>

namespace Luminumbra::Rendering::Rhi {
namespace {

constexpr std::uint64_t TierBudget(LightingTier tier) {
    switch (tier) {
        case LightingTier::Low:
        case LightingTier::High:
            return 0;
        case LightingTier::UltraRt:
            return 256ULL * 1024 * 1024;
    }
    return 0;
}

// Fixed GPU layout estimates, independent of host padding or GLM alignment. Each binary
// tree reserves a header and two 32-byte nodes per leaf, plus its packed input records.
constexpr std::uint64_t kHeaderBytes = 64;
constexpr std::uint64_t kVertexBytes = 12;
constexpr std::uint64_t kTriangleBytes = 16 + 64;
constexpr std::uint64_t kInstanceBytes = 64 + 64;

std::uint64_t SceneBytes(std::size_t count) {
    return kHeaderBytes + count * kInstanceBytes;
}

bool Finite(const glm::dvec3& value) {
    return std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
}

bool ValidTransform(const glm::mat4& matrix) {
    for (int column = 0; column < 4; ++column) {
        if (!Finite(glm::dvec3(matrix[column])) ||
            matrix[column].w != (column == 3 ? 1.0F : 0.0F)) {
            return false;
        }
    }
    return true;
}

struct Bounds {
    glm::dvec3 low{std::numeric_limits<double>::infinity()};
    glm::dvec3 high{-std::numeric_limits<double>::infinity()};

    void Include(const Bounds& other) {
        low = glm::min(low, other.low);
        high = glm::max(high, other.high);
    }

    // Transform intervals instead of inverting the instance matrix. This also covers
    // mirrored and singular transforms without renormalizing the ray parameter.
    Bounds Transformed(const glm::dmat4& matrix) const {
        if (low.x > high.x) {
            return {};
        }
        Bounds result{glm::dvec3(0.0), glm::dvec3(0.0)};
        for (int axis = 0; axis < 3; ++axis) {
            const glm::dvec3 column(matrix[axis]);
            const auto a = column * low[axis];
            const auto b = column * high[axis];
            result.low += glm::min(a, b);
            result.high += glm::max(a, b);
        }
        result.low += glm::dvec3(matrix[3]);
        result.high += glm::dvec3(matrix[3]);
        return result;
    }

    bool Intersects(const ReferenceRay& ray) const {
        if (low.x > high.x) {
            return false;
        }
        double start = ray.t_min;
        double end = ray.t_max;
        for (int axis = 0; axis < 3; ++axis) {
            const double direction = ray.direction[axis];
            const double origin = ray.origin[axis];
            if (direction == 0.0) {
                if (origin < low[axis] || origin > high[axis]) {
                    return false;
                }
                continue;
            }
            const double a = (low[axis] - origin) / direction;
            const double b = (high[axis] - origin) / direction;
            start = std::max(start, std::min(a, b));
            end = std::min(end, std::max(a, b));
            if (start > end) {
                return false;
            }
        }
        return true;
    }
};

// Preorder layout. The end of a subtree is also the index to jump to on a miss.
// Each subtree with n leaves has exactly 2*n-1 nodes, so builds and walks need no stack.
class ReferenceBvh {
    struct Node {
        Bounds bounds;
        std::size_t first = 0;
        std::size_t end = 0;
    };
    struct Leaf {
        Bounds bounds;
        std::size_t source;
    };
    std::vector<Node> m_nodes;

    static void Partition(std::span<Leaf> leaves, const Bounds& bounds) {
        const auto extent = bounds.high - bounds.low;
        int axis = extent.x >= extent.y ? 0 : 1;
        if (extent.z > extent[axis]) {
            axis = 2;
        }
        const auto middle = leaves.begin() + static_cast<std::ptrdiff_t>(leaves.size() / 2);
        std::nth_element(
            leaves.begin(), middle, leaves.end(), [axis](const Leaf& a, const Leaf& b) {
                const auto center = [axis](const Bounds& box) {
                    return box.low.x > box.high.x ? 0.0 : box.low[axis] + box.high[axis];
                };
                const double left = center(a.bounds);
                const double right = center(b.bounds);
                return left == right ? a.source < b.source : left < right;
            });
    }

public:
    Bounds Root() const {
        return m_nodes.empty() ? Bounds{} : m_nodes.front().bounds;
    }

    template<class GetBounds>
    void Build(std::size_t count, GetBounds get_bounds) {
        if (count == 0) {
            m_nodes.clear();
            return;
        }
        std::vector<Leaf> leaves;
        leaves.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            leaves.push_back({get_bounds(i), i});
        }
        m_nodes.resize(count * 2 - 1);
        m_nodes.front() = {{}, 0, m_nodes.size()};
        for (std::size_t i = 0; i < m_nodes.size(); ++i) {
            auto& node = m_nodes.at(i);
            const auto size = (node.end - i + 1) / 2;
            auto range = std::span(leaves).subspan(node.first, size);
            for (const auto& leaf : range) {
                node.bounds.Include(leaf.bounds);
            }
            if (size == 1) {
                node.first = range.front().source;
                continue;
            }
            Partition(range, node.bounds);
            const auto right = i + 2 * (size / 2);
            m_nodes.at(i + 1) = {{}, node.first, right};
            m_nodes.at(right) = {{}, node.first + size / 2, node.end};
        }
    }

    template<class GetBounds>
    void Refit(GetBounds get_bounds) {
        for (std::size_t end = m_nodes.size(); end > 0; --end) {
            auto& node = m_nodes.at(end - 1);
            if (node.end == end) {
                node.bounds = get_bounds(node.first);
            } else {
                const auto& left = m_nodes.at(end);
                node.bounds = left.bounds;
                node.bounds.Include(m_nodes.at(left.end).bounds);
            }
        }
    }

    template<class Visitor>
    void Visit(const ReferenceRay& ray, const glm::dmat4* transform, Visitor visit) const {
        for (std::size_t i = 0; i < m_nodes.size();) {
            const auto& node = m_nodes.at(i);
            const auto box = transform ? node.bounds.Transformed(*transform) : node.bounds;
            if (!box.Intersects(ray)) {
                i = node.end;
                continue;
            }
            ++i;
            if (i == node.end) {
                visit(node.first);
            }
        }
    }
};

struct Mesh {
    AccelerationGeometry kind = AccelerationGeometry::StaticProp;
    std::vector<glm::vec3> vertices;
    std::vector<AccelerationTriangle> triangles;
    ReferenceBvh tree;

    Bounds TriangleBounds(std::size_t index) const {
        const auto& face = triangles.at(index).indices;
        const glm::dvec3 a(vertices.at(face.x));
        const glm::dvec3 b(vertices.at(face.y));
        const glm::dvec3 c(vertices.at(face.z));
        return {glm::min(a, glm::min(b, c)), glm::max(a, glm::max(b, c))};
    }

    AccelerationUpdate Policy(const BlasGeometry& input) const {
        if (kind != input.kind || vertices.size() != input.vertices.size() ||
            !std::ranges::equal(triangles, input.triangles)) {
            return AccelerationUpdate::FullRebuild;
        }
        if (std::ranges::equal(vertices, input.vertices)) {
            return AccelerationUpdate::SkipUnchanged;
        }
        return kind == AccelerationGeometry::SkinnedMesh ? AccelerationUpdate::Refit
                                                         : AccelerationUpdate::FullRebuild;
    }
};

struct Scene {
    std::vector<TlasInstance> instances;
    ReferenceBvh tree;

    AccelerationUpdate Policy(std::span<const TlasInstance> input) const {
        if (!std::ranges::equal(instances, input, {}, &TlasInstance::blas, &TlasInstance::blas)) {
            return AccelerationUpdate::FullRebuild;
        }
        return std::ranges::equal(instances, input) ? AccelerationUpdate::SkipUnchanged
                                                    : AccelerationUpdate::Refit;
    }
};

bool ValidMesh(const BlasGeometry& input) {
    const auto valid_vertex = [](const glm::vec3& vertex) {
        return Finite(glm::dvec3(vertex));
    };
    const auto valid_triangle = [&](const AccelerationTriangle& face) {
        const auto count = input.vertices.size();
        return face.indices.x < count && face.indices.y < count && face.indices.z < count;
    };
    return std::ranges::all_of(input.vertices, valid_vertex) &&
           std::ranges::all_of(input.triangles, valid_triangle);
}

// Two-sided Moller-Trumbore intersection. Keep the original ray parameter even when
// the caller passes a non-unit direction.
std::optional<double> Intersect(const ReferenceRay& ray,
                                const Mesh& mesh,
                                const glm::dmat4& transform,
                                std::size_t index) {
    const auto& face = mesh.triangles.at(index);
    if (!face.opaque) {
        return std::nullopt;
    }
    const auto point = [&](std::uint32_t vertex) {
        return glm::dvec3(transform * glm::dvec4(mesh.vertices.at(vertex), 1.0));
    };
    const auto a = point(face.indices.x);
    const auto ab = point(face.indices.y) - a;
    const auto ac = point(face.indices.z) - a;
    const auto p = glm::cross(ray.direction, ac);
    const double det = glm::dot(ab, p);
    if (det == 0.0) {
        return std::nullopt;
    }
    const auto offset = ray.origin - a;
    const double u = glm::dot(offset, p) / det;
    const auto q = glm::cross(offset, ab);
    const double v = glm::dot(ray.direction, q) / det;
    const double t = glm::dot(ac, q) / det;
    if (u >= 0.0 && v >= 0.0 && u + v <= 1.0 && std::isfinite(t) && t >= ray.t_min &&
        t <= ray.t_max) {
        return t;
    }
    return std::nullopt;
}

template<class Data>
struct Slot {
    std::uint64_t generation = 0;
    std::uint64_t bytes = 0;
    Data data;
};

// Generations are unique across managers, even when a manager's address is reused.
std::uint64_t NextGeneration() {
    static std::atomic<std::uint64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}

} // namespace

struct AccelerationStructureManager::Storage {
    std::vector<Slot<Mesh>> meshes;
    std::vector<Slot<Scene>> scenes;

    template<class Data, class Handle>
    static Slot<Data>* Find(std::vector<Slot<Data>>& slots, Handle handle) noexcept {
        if (!handle || handle.m_slot >= slots.size()) {
            return nullptr;
        }
        auto& slot = slots.at(handle.m_slot);
        return slot.generation == handle.m_generation ? &slot : nullptr;
    }

    template<class Data, class Handle>
    static Slot<Data>& Create(std::vector<Slot<Data>>& slots, Handle& handle) {
        const auto free_slot = std::ranges::find(slots, 0ULL, &Slot<Data>::generation);
        const auto index = static_cast<std::size_t>(free_slot - slots.begin());
        if (free_slot == slots.end()) {
            slots.emplace_back();
        }
        auto& slot = slots.at(index);
        slot.generation = NextGeneration();
        handle.m_slot = index;
        handle.m_generation = slot.generation;
        return slot;
    }

    Bounds InstanceBounds(const TlasInstance& instance) const {
        const auto& mesh = meshes.at(instance.blas.m_slot).data;
        return mesh.tree.Root().Transformed(glm::dmat4(instance.world_from_local));
    }

    void UpdateTree(Scene& scene, AccelerationUpdate policy) const {
        const auto bounds = [&](std::size_t i) {
            return InstanceBounds(scene.instances.at(i));
        };
        if (policy == AccelerationUpdate::Refit) {
            scene.tree.Refit(bounds);
        } else {
            scene.tree.Build(scene.instances.size(), bounds);
        }
    }

    void RefreshDependents(BlasHandle handle) {
        for (auto& slot : scenes) {
            auto& scene = slot.data;
            const auto found = std::ranges::find(scene.instances, handle, &TlasInstance::blas);
            if (found != scene.instances.end()) {
                UpdateTree(scene, AccelerationUpdate::Refit);
            }
        }
    }
};

AccelerationStructureManager::AccelerationStructureManager(const LightingTierPlan& plan,
                                                           std::uint64_t device_limit_bytes) {
    const auto budget = TierBudget(plan.effective_tier);
    if (!plan.capabilities.has_acceleration_structures) {
        m_refusal = LightingRefusalCode::MissingAccelerationStructures;
    } else if (!IsHardwareRtEligible(plan.capabilities, plan.force_rt_off)) {
        // Resolved plans already carry the hardware refusal for all traced effects.
        // Recompute only if the supplied capability snapshot contradicts the plan.
        m_refusal = plan.rt_shadows.refusal_code;
        if (m_refusal == LightingRefusalCode::None) {
            m_refusal = ResolveAutoLightingTier(plan.capabilities, plan.force_rt_off)
                            .rt_shadows.refusal_code;
        }
    } else if (budget == 0) {
        m_refusal = LightingRefusalCode::TierDoesNotRequestEffect;
    } else {
        m_memory.budget_bytes = std::min(device_limit_bytes, budget);
        m_storage = std::make_unique<Storage>();
    }
}

AccelerationStructureManager::~AccelerationStructureManager() = default;

LightingRefusalCode AccelerationStructureManager::RefusalCode() const noexcept {
    return m_refusal;
}

AccelerationMemory AccelerationStructureManager::Memory() const noexcept {
    return m_memory;
}

bool AccelerationStructureManager::IsLive(BlasHandle handle) const noexcept {
    return m_storage && Storage::Find(m_storage->meshes, handle);
}

bool AccelerationStructureManager::IsLive(TlasHandle handle) const noexcept {
    return m_storage && Storage::Find(m_storage->scenes, handle);
}

AccelerationUpdate AccelerationStructureManager::CommitBlas(BlasHandle& handle,
                                                            const BlasGeometry& geometry) {
    if (!m_storage) {
        return AccelerationUpdate::Unsupported;
    }
    auto* slot = Storage::Find(m_storage->meshes, handle);
    if (handle && !slot) {
        return AccelerationUpdate::InvalidInput;
    }
    // Bound the counts before multiplication. Only the replacement delta consumes headroom.
    const auto resident = m_memory.used_bytes - (slot ? slot->bytes : 0);
    const auto available = m_memory.budget_bytes - resident;
    if (geometry.vertices.size() > available / kVertexBytes ||
        geometry.triangles.size() > available / kTriangleBytes) {
        ++m_memory.rejected_allocations;
        return AccelerationUpdate::BudgetExceeded;
    }
    const auto bytes = kHeaderBytes + geometry.vertices.size() * kVertexBytes +
                       geometry.triangles.size() * kTriangleBytes;
    if (bytes > available) {
        ++m_memory.rejected_allocations;
        return AccelerationUpdate::BudgetExceeded;
    }
    if (!ValidMesh(geometry)) {
        return AccelerationUpdate::InvalidInput;
    }

    const bool replacing = slot != nullptr;
    const auto policy = slot ? slot->data.Policy(geometry) : AccelerationUpdate::FullRebuild;
    if (policy == AccelerationUpdate::SkipUnchanged) {
        return policy;
    }
    if (policy == AccelerationUpdate::Refit) {
        auto& mesh = slot->data;
        std::ranges::copy(geometry.vertices, mesh.vertices.begin());
        mesh.tree.Refit([&](std::size_t i) { return mesh.TriangleBounds(i); });
    } else {
        Mesh mesh;
        mesh.kind = geometry.kind;
        mesh.vertices.assign(geometry.vertices.begin(), geometry.vertices.end());
        mesh.triangles.assign(geometry.triangles.begin(), geometry.triangles.end());
        mesh.tree.Build(mesh.triangles.size(),
                        [&](std::size_t i) { return mesh.TriangleBounds(i); });
        if (!slot) {
            slot = &Storage::Create(m_storage->meshes, handle);
        }
        slot->data = std::move(mesh);
    }
    slot->bytes = bytes;
    m_memory.used_bytes = resident + bytes;
    m_memory.peak_bytes = std::max(m_memory.peak_bytes, m_memory.used_bytes);
    if (replacing) {
        m_storage->RefreshDependents(handle);
    }
    return policy;
}

AccelerationUpdate
AccelerationStructureManager::CommitTlas(TlasHandle& handle,
                                         std::span<const TlasInstance> instances) {
    if (!m_storage) {
        return AccelerationUpdate::Unsupported;
    }
    auto* slot = Storage::Find(m_storage->scenes, handle);
    if (handle && !slot) {
        return AccelerationUpdate::InvalidInput;
    }
    const auto resident = m_memory.used_bytes - (slot ? slot->bytes : 0);
    const auto available = m_memory.budget_bytes - resident;
    if (instances.size() > available / kInstanceBytes || SceneBytes(instances.size()) > available) {
        ++m_memory.rejected_allocations;
        return AccelerationUpdate::BudgetExceeded;
    }
    for (const auto& instance : instances) {
        if (!IsLive(instance.blas) || !ValidTransform(instance.world_from_local)) {
            return AccelerationUpdate::InvalidInput;
        }
    }

    const auto policy = slot ? slot->data.Policy(instances) : AccelerationUpdate::FullRebuild;
    if (policy == AccelerationUpdate::SkipUnchanged) {
        return policy;
    }
    if (policy == AccelerationUpdate::Refit) {
        std::ranges::copy(instances, slot->data.instances.begin());
        m_storage->UpdateTree(slot->data, policy);
    } else {
        Scene scene;
        scene.instances.assign(instances.begin(), instances.end());
        m_storage->UpdateTree(scene, policy);
        if (!slot) {
            slot = &Storage::Create(m_storage->scenes, handle);
        }
        slot->data = std::move(scene);
    }
    slot->bytes = SceneBytes(instances.size());
    m_memory.used_bytes = resident + slot->bytes;
    m_memory.peak_bytes = std::max(m_memory.peak_bytes, m_memory.used_bytes);
    return policy;
}

AccelerationUpdate AccelerationStructureManager::Unload(BlasHandle handle) {
    if (!m_storage) {
        return AccelerationUpdate::Unsupported;
    }
    auto* mesh = Storage::Find(m_storage->meshes, handle);
    if (!mesh) {
        return AccelerationUpdate::InvalidInput;
    }
    for (auto& slot : m_storage->scenes) {
        auto& instances = slot.data.instances;
        const auto removed = std::erase_if(
            instances, [handle](const TlasInstance& instance) { return instance.blas == handle; });
        if (removed != 0) {
            m_storage->UpdateTree(slot.data, AccelerationUpdate::FullRebuild);
            m_memory.used_bytes -= removed * kInstanceBytes;
            slot.bytes = SceneBytes(instances.size());
        }
    }
    m_memory.used_bytes -= mesh->bytes;
    *mesh = {};
    return AccelerationUpdate::EvictOnUnload;
}

AccelerationUpdate AccelerationStructureManager::Unload(TlasHandle handle) {
    if (!m_storage) {
        return AccelerationUpdate::Unsupported;
    }
    auto* scene = Storage::Find(m_storage->scenes, handle);
    if (!scene) {
        return AccelerationUpdate::InvalidInput;
    }
    m_memory.used_bytes -= scene->bytes;
    *scene = {};
    return AccelerationUpdate::EvictOnUnload;
}

std::optional<ReferenceRayHit>
AccelerationStructureManager::TraceReferenceRay(TlasHandle handle, const ReferenceRay& ray) const {
    if (!IsLive(handle) || !Finite(ray.origin) || !Finite(ray.direction) ||
        !(ray.t_min >= 0.0 && ray.t_min <= ray.t_max)) {
        return std::nullopt;
    }
    const auto& scene = m_storage->scenes.at(handle.m_slot).data;
    ReferenceRay clipped = ray;
    std::optional<ReferenceRayHit> hit;
    scene.tree.Visit(clipped, nullptr, [&](std::size_t i) {
        const auto& instance = scene.instances.at(i);
        const auto& mesh = m_storage->meshes.at(instance.blas.m_slot).data;
        const glm::dmat4 transform(instance.world_from_local);
        mesh.tree.Visit(clipped, &transform, [&](std::size_t j) {
            const auto t = Intersect(clipped, mesh, transform, j);
            if (!t) {
                return;
            }
            if (hit && *t == hit->t && std::pair{i, j} >= std::pair{hit->instance, hit->triangle}) {
                return;
            }
            clipped.t_max = *t;
            hit = ReferenceRayHit{instance.blas, i, j, *t};
        });
    });
    return hit;
}

} // namespace Luminumbra::Rendering::Rhi
