#pragma once

#include "rendering/LightingCapabilities.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>

#include <glm/mat4x4.hpp>
#include <glm/vec3.hpp>

namespace Luminumbra::Rendering::Rhi {

enum class AccelerationLevel : std::uint8_t {
    Bottom,
    Top
};

template<AccelerationLevel Level>
class AccelerationHandle {
public:
    constexpr explicit operator bool() const noexcept {
        return m_generation != 0;
    }
    bool operator==(const AccelerationHandle&) const = default;

private:
    friend class AccelerationStructureManager;
    std::size_t m_slot = 0;
    std::uint64_t m_generation = 0;
};

using BlasHandle = AccelerationHandle<AccelerationLevel::Bottom>;
using TlasHandle = AccelerationHandle<AccelerationLevel::Top>;

enum class AccelerationGeometry : std::uint8_t {
    StreamedTerrain,
    EditedTerrain,
    StaticProp,
    SkinnedMesh,
    AlphaTestedFoliage
};

struct AccelerationTriangle {
    glm::uvec3 indices{0};
    // Binary coverage after alpha testing. A cutout lets the ray continue to later hits.
    bool opaque = true;
    bool operator==(const AccelerationTriangle&) const = default;
};

struct BlasGeometry {
    AccelerationGeometry kind = AccelerationGeometry::StaticProp;
    std::span<const glm::vec3> vertices;
    std::span<const AccelerationTriangle> triangles;
};

struct TlasInstance {
    BlasHandle blas;
    glm::mat4 world_from_local{1.0F};
    bool operator==(const TlasInstance&) const = default;
};

enum class AccelerationUpdate : std::uint8_t {
    FullRebuild,
    Refit,
    SkipUnchanged,
    EvictOnUnload,
    Unsupported,
    BudgetExceeded,
    InvalidInput
};

struct AccelerationMemory {
    std::uint64_t used_bytes = 0;
    std::uint64_t peak_bytes = 0;
    std::uint64_t budget_bytes = 0;
    std::uint64_t rejected_allocations = 0;
};

struct ReferenceRay {
    glm::dvec3 origin{0.0};
    glm::dvec3 direction{0.0, 0.0, -1.0};
    double t_min = 0.0;
    double t_max = std::numeric_limits<double>::infinity();
};

struct ReferenceRayHit {
    BlasHandle blas;
    std::size_t instance = 0;
    std::size_t triangle = 0;
    double t = 0.0;
};

// Single-owner, synchronous commits. Null handles create resources. Live handles update them
// in place. Rejected submissions leave both the handle and the entire committed scene intact.
// Low and High are raster-only (zero bytes). UltraRt reserves at most 256 MiB. The optional
// device limit can only reduce that cap. Counters model resident GPU data, excluding CPU scratch.
class AccelerationStructureManager {
public:
    explicit AccelerationStructureManager(
        const LightingTierPlan& plan,
        std::uint64_t device_limit_bytes = std::numeric_limits<std::uint64_t>::max());
    ~AccelerationStructureManager();
    AccelerationStructureManager(const AccelerationStructureManager&) = delete;
    AccelerationStructureManager& operator=(const AccelerationStructureManager&) = delete;

    [[nodiscard]] LightingRefusalCode RefusalCode() const noexcept;
    [[nodiscard]] AccelerationMemory Memory() const noexcept;
    [[nodiscard]] bool IsLive(BlasHandle handle) const noexcept;
    [[nodiscard]] bool IsLive(TlasHandle handle) const noexcept;

    // Compare owned snapshots to detect dirtiness, including edits made in the same input buffer.
    // Stream-in and terrain edits rebuild. Skinned vertex changes refit only with unchanged
    // topology and coverage. Every affected TLAS is refitted before returning. Empty meshes
    // remain addressable so a completely excavated chunk can acquire geometry again.
    [[nodiscard]] AccelerationUpdate CommitBlas(BlasHandle& handle, const BlasGeometry& geometry);

    // Placement or membership changes rebuild. Transform-only changes refit. Identical
    // submissions to either level return SkipUnchanged without allocating.
    [[nodiscard]] AccelerationUpdate CommitTlas(TlasHandle& handle,
                                                std::span<const TlasInstance> instances);

    // EvictOnUnload invalidates the generation. Removing a BLAS also removes all its
    // placements from every TLAS, preserving relative order and the remaining handles.
    [[nodiscard]] AccelerationUpdate Unload(BlasHandle handle);
    [[nodiscard]] AccelerationUpdate Unload(TlasHandle handle);

    // Closest two-sided hit on origin + t * direction, inclusive of both limits.
    // Ties resolve by submitted instance index, then triangle index.
    [[nodiscard]] std::optional<ReferenceRayHit> TraceReferenceRay(TlasHandle handle,
                                                                   const ReferenceRay& ray) const;

private:
    struct Storage;
    std::unique_ptr<Storage> m_storage;
    LightingRefusalCode m_refusal = LightingRefusalCode::None;
    AccelerationMemory m_memory;
};

} // namespace Luminumbra::Rendering::Rhi
