#pragma once

// Bounded, immutable collision view for the body controller.
//
// Engine values only: no Jolt, ECS or client types appear here. The physics
// wrapper fills a PreparedCollisionView at the preparation barrier (columns,
// owner coverage, counters) and freezes the explicit solids at the read point
// (after the rigid step). Everything below the data types is a pure function of
// that frozen view, so two peers holding the same view derive the same ordered
// triangles, solid faces, traversal descriptors and support samples regardless
// of registration order, duplicate registration or storage order.
//
// Owner tokens and group spans are opaque integers supplied by the caller; this
// header deliberately knows nothing about typed actor identities.

#include "RockSolids.h"
#include "TerrainLayers.h"

#include <glm/glm.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

namespace luminumbra::body {

// Hard limits. PhysicsSystem.cpp pins the first two against its own constants.
inline constexpr std::size_t kViewOwnerBudget = 64;
inline constexpr std::size_t kViewColumnBudget = 128;
inline constexpr std::size_t kViewSolidBudget = 64;
inline constexpr std::size_t kColumnCells = 16;
inline constexpr std::size_t kColumnSide = kColumnCells + 1;
inline constexpr std::size_t kColumnSamples = kColumnSide * kColumnSide;
inline constexpr std::size_t kGatherTriangleBudget = 4096;
// Conservative quantization margin applied to every gather box, in metres.
inline constexpr float kGatherMargin = 1.0f / 256.0f;
// Host anchors that the session reserves for the scheduler carry this bit.
inline constexpr std::uint64_t kHostAnchorTokenBit = std::uint64_t{1} << 63;
// Provider bit reserved for kit rocks. The game's own solids may not carry it.
inline constexpr std::uint32_t kRockProvider = std::uint32_t{1} << 31;
// Provider of the heavy loose props that block a body (world/LooseProps.h).
inline constexpr std::uint32_t kPropProvider = std::uint32_t{1} << 30;
// Provider of the containers that stand in the world (world/WorldContainers.h).
inline constexpr std::uint32_t kContainerProvider = std::uint32_t{1} << 29;

using OwnerToken = std::uint64_t;

struct OwnerRequest {
    OwnerToken token = 0;
    glm::vec3 anchor{0.0f};
};

// A group is reserved as a unit: [first, first + count) over the ordered owner
// list. Owners outside every span are singleton groups.
struct OwnerGroupSpan {
    std::uint32_t first = 0;
    std::uint32_t count = 0;
};

enum class Refusal : std::uint8_t {
    None,
    NoCollisionContract, // no world or physics body interface to prepare against
    MissingProvider,     // a mandatory provider is absent in this host
    OwnerBudget,         // more than kViewOwnerBudget owners
    InvalidOwner,        // non-finite or out-of-range anchor
    DuplicateOwner,      // repeated owner token
    BadGroups,           // overlapping, empty or out-of-range group spans
    OwnerSetChanged,     // a different owner set within an already prepared tick
    SamplingFailed,      // the canonical grid provider refused a column
    ShapeFailed,         // shape construction failed
    BodyPoolRefused,     // the preallocated terrain slots could not be reserved
    Stale,               // the lease no longer names the live view
    NotFrozen,           // geometry requested before the read-point freeze
};

enum class OwnerState : std::uint8_t {
    Covered, // the owner's complete 3x3 column ring is in the view
    Waiting, // distant or straddling group: stays intact, buys no motion
};

// Bit set of ring sides that miss a column for a waiting owner.
enum BlockedEdge : std::uint8_t {
    kEdgeMinX = 1,
    kEdgeMaxX = 2,
    kEdgeMinZ = 4,
    kEdgeMaxZ = 8,
};

struct OwnerCoverage {
    OwnerToken token = 0;
    glm::vec3 anchor{0.0f};
    OwnerState state = OwnerState::Waiting;
    // Sides of a waiting owner's ring that lack collision. A waiting owner whose own
    // ring is complete is held by its group and reports every side.
    std::uint8_t blocked_edges = 0;
    std::uint32_t group_first = 0; // index of the first owner in this owner's group
    std::uint32_t group_count = 1;
};

// Per-preparation accounting. Nothing here depends on duration.
struct ViewCounters {
    std::uint32_t owners_attempted = 0;
    std::uint32_t owners_covered = 0;
    std::uint32_t owners_waiting = 0;
    std::uint32_t columns_admitted = 0;
    std::uint32_t samples_taken = 0; // grid columns sampled for this preparation
};

// Cumulative across preparations; a refusal increments only `refusals`.
struct ViewTotals {
    std::uint64_t prepares = 0; // preparations that built a new generation
    std::uint64_t reuses = 0;   // same tick, edit and owner set: the same view
    std::uint64_t refusals = 0;
    std::uint32_t peak_columns = 0;
    std::uint32_t peak_owners = 0;
};

struct ViewColumn {
    std::uint64_t id = 0;
    std::int32_t x = 0; // chunk coordinates
    std::int32_t z = 0;
    std::array<float, kColumnSamples> heights{}; // [z * 17 + x], absolute Y
    TerrainLayerPtr layers;
    ColumnRocksPtr rocks; // null unless a kit places rocks here
};

enum class TraversalTag : std::uint8_t {
    None = 0,
    Ladder = 1,
    Ledge = 2
};

struct SolidKey {
    std::uint32_t provider = 0;
    std::uint32_t generation = 0;
    std::uint32_t subshape = 0;
    friend constexpr auto operator<=>(const SolidKey&, const SolidKey&) = default;
};

// A box supplied by the game, yawed about +Y. Moves by whole-state updates.
struct SolidDescriptor {
    SolidKey key{};
    glm::vec3 center{0.0f};
    glm::vec3 half_extents{0.5f};
    float yaw = 0.0f; // radians, right-handed about +Y
    TraversalTag tag = TraversalTag::None;
    glm::vec3 velocity{0.0f};
    float yaw_rate = 0.0f; // radians per second
};

enum class GeometryKind : std::uint8_t {
    TerrainFace = 1,
    SolidFace = 2
};

// Reserve a distinct generation for SDF faces. Subshape holds the signed
// voxel Y encoded as u32. The ordinary grid uses generation and subshape zero.
inline constexpr std::uint32_t kLayerGeneration = 2;

// Stable across registration, storage and allocation order. Terrain faces are
// named by column, cell and face; explicit solids by provider, generation,
// subshape and triangle.
struct GeometryId {
    GeometryKind kind = GeometryKind::TerrainFace;
    std::uint8_t face = 0;  // terrain: grid 0..1 or SDF 0..4, solid: 0..11
    std::uint16_t cell = 0; // terrain: z * 16 + x within the column
    std::uint32_t generation = 0;
    std::uint32_t subshape = 0;
    std::uint64_t primary = 0; // terrain: column id; solid: provider
    friend constexpr auto operator<=>(const GeometryId&, const GeometryId&) = default;
};

struct Triangle {
    GeometryId id{};
    glm::vec3 a{0.0f};
    glm::vec3 b{0.0f};
    glm::vec3 c{0.0f};
};

struct SolidFace {
    GeometryId id{}; // solid kind, face = 0..5 (+X -X +Y -Y +Z -Z)
    glm::vec3 center{0.0f};
    glm::vec3 normal{0.0f};
};

struct TraversalDescriptor {
    GeometryId id{};
    TraversalTag tag = TraversalTag::None;
    glm::vec3 point{0.0f};
    glm::vec3 normal{0.0f};
};

struct PreparedCollisionView {
    PreparedCollisionView() = default;
    PreparedCollisionView(const PreparedCollisionView&) = delete;
    PreparedCollisionView& operator=(const PreparedCollisionView&) = delete;

    bool valid = false;
    bool frozen = false;
    std::uint64_t generation = 0;
    std::uint64_t tick = 0;
    std::uint64_t edit_revision = 0;
    std::uint64_t content_hash = 0; // the published heights and any SDF geometry
    std::uint64_t owner_set_id = 0; // ordered tokens, anchors and group spans
    std::uint64_t solid_tick = 0;   // tick of the read-point freeze
    ViewCounters counters{};
    std::size_t owner_count = 0;
    std::array<OwnerCoverage, kViewOwnerBudget> owners{};
    std::size_t column_count = 0;
    std::array<ViewColumn, kViewColumnBudget> columns{}; // ascending column id
    std::size_t solid_count = 0;
    std::array<SolidDescriptor, kViewSolidBudget> solids{}; // ascending key
};

// Names one prepared generation; cheap to copy and to compare.
struct CollisionLease {
    std::uint64_t generation = 0;
    std::uint64_t tick = 0;
    std::uint64_t edit_revision = 0;
    std::uint64_t owner_set_id = 0;
    [[nodiscard]] bool named() const {
        return generation != 0;
    }
    friend constexpr bool operator==(const CollisionLease&, const CollisionLease&) = default;
};

struct PrepareOutcome {
    Refusal refusal = Refusal::None;
    CollisionLease lease{};
    [[nodiscard]] bool ok() const {
        return refusal == Refusal::None && lease.named();
    }
};

namespace detail {

inline constexpr std::uint64_t kFnvOffset = 14695981039346656037ull;
inline constexpr std::uint64_t kFnvPrime = 1099511628211ull;

inline void fold(std::uint64_t& hash, std::uint64_t word) {
    for (int byte = 0; byte < 8; ++byte) {
        hash ^= (word >> (byte * 8)) & 255u;
        hash *= kFnvPrime;
    }
}

inline void fold_float(std::uint64_t& hash, float value) {
    fold(hash, std::bit_cast<std::uint32_t>(value));
}

} // namespace detail

// FNV-1a over the published columns in ascending id order. This is the same
// word sequence as PhysicsSystem::simulation_collision_hash, so one world yields
// one hash in regional and nonregional hosts.
[[nodiscard]] inline std::uint64_t HashColumns(std::span<const ViewColumn> columns) {
    std::uint64_t hash = detail::kFnvOffset;
    detail::fold(hash, columns.size());
    for (const auto& column : columns) {
        detail::fold(hash, column.id);
        for (const float height : column.heights) {
            detail::fold(hash, std::bit_cast<std::uint32_t>(height));
        }
        if (column.layers)
            detail::fold(hash, column.layers->digest);
        if (column.rocks)
            detail::fold(hash, column.rocks->digest);
    }
    return hash;
}

// Identity of the ordered owner request: tokens, anchors and group layout.
[[nodiscard]] inline std::uint64_t OwnerSetId(std::span<const OwnerRequest> owners,
                                              std::span<const OwnerGroupSpan> groups) {
    std::uint64_t hash = detail::kFnvOffset;
    detail::fold(hash, owners.size());
    for (const auto& owner : owners) {
        detail::fold(hash, owner.token);
        detail::fold_float(hash, owner.anchor.x);
        detail::fold_float(hash, owner.anchor.y);
        detail::fold_float(hash, owner.anchor.z);
    }
    detail::fold(hash, groups.size());
    for (const auto& group : groups) {
        detail::fold(hash, group.first);
        detail::fold(hash, group.count);
    }
    return hash;
}

// Validates group spans against the owner count. On success `group_len[i]` is
// the length of the group that starts at owner i, 1 for an ungrouped owner and
// 0 for a non-leading member.
[[nodiscard]] inline bool LayoutGroups(std::size_t owner_count,
                                       std::span<const OwnerGroupSpan> groups,
                                       std::array<std::uint8_t, kViewOwnerBudget>& group_len) {
    if (owner_count > kViewOwnerBudget) {
        return false;
    }
    group_len.fill(1);
    std::size_t next_free = 0;
    for (const auto& group : groups) {
        if (group.count == 0 || group.first < next_free ||
            static_cast<std::size_t>(group.first) + group.count > owner_count) {
            return false;
        }
        group_len[group.first] = static_cast<std::uint8_t>(group.count);
        for (std::uint32_t i = 1; i < group.count; ++i) {
            group_len[group.first + i] = 0;
        }
        next_free = static_cast<std::size_t>(group.first) + group.count;
    }
    return true;
}

// ----- geometry -------------------------------------------------------------

struct GatherBox {
    glm::vec3 min{0.0f};
    glm::vec3 max{0.0f};
};

struct GeometryGather {
    Refusal refusal = Refusal::None;
    bool unknown_blocked = false;       // part of the box lies outside the admitted columns
    bool truncated = false;             // the work limit stopped the gather: treat as blocked
    std::vector<Triangle> triangles;    // ascending GeometryId
    std::vector<SolidFace> solid_faces; // ascending GeometryId
    std::vector<TraversalDescriptor> descriptors; // ascending GeometryId
    [[nodiscard]] bool blocked() const {
        return refusal != Refusal::None || unknown_blocked || truncated;
    }
};

enum class SupportStatus : std::uint8_t {
    Supported,
    None,    // known space with nothing at or below the probe
    Unknown, // the probe column is not in the view: blocks
};

struct SupportSample {
    SupportStatus status = SupportStatus::Unknown;
    GeometryId id{};
    glm::vec3 point{0.0f};
    glm::vec3 normal{0.0f, 1.0f, 0.0f};
    glm::vec3 local_anchor{0.0f}; // solid frame, or column-relative for terrain
    glm::vec3 velocity{0.0f};     // world velocity of the support at `point`
};

namespace detail {

struct SolidFrame {
    glm::vec3 axis[3]; // local X, Y, Z in world
};

[[nodiscard]] inline SolidFrame FrameOf(const SolidDescriptor& solid) {
    const float s = std::sin(solid.yaw);
    const float c = std::cos(solid.yaw);
    return {{{c, 0.0f, -s}, {0.0f, 1.0f, 0.0f}, {s, 0.0f, c}}};
}

[[nodiscard]] inline glm::vec3 Rotate(const SolidFrame& frame, const glm::vec3& local) {
    return frame.axis[0] * local.x + frame.axis[1] * local.y + frame.axis[2] * local.z;
}

// Faces in the order +X -X +Y -Y +Z -Z. Each (normal axis, u axis, v axis) has
// u x v = outward normal, so the corner loop below winds counter-clockwise
// seen from outside.
struct FaceAxes {
    int normal;
    float sign;
    int u;
    float usign;
    int v;
    float vsign;
};
inline constexpr std::array<FaceAxes, 6> kFaces{{
    {0, +1.0f, 1, +1.0f, 2, +1.0f},
    {0, -1.0f, 2, +1.0f, 1, +1.0f},
    {1, +1.0f, 2, +1.0f, 0, +1.0f},
    {1, -1.0f, 0, +1.0f, 2, +1.0f},
    {2, +1.0f, 0, +1.0f, 1, +1.0f},
    {2, -1.0f, 1, +1.0f, 0, +1.0f},
}};

[[nodiscard]] inline glm::vec3 FaceNormal(const SolidDescriptor& solid, std::size_t face) {
    const auto frame = FrameOf(solid);
    return frame.axis[kFaces[face].normal] * kFaces[face].sign;
}

[[nodiscard]] inline glm::vec3 FaceCenter(const SolidDescriptor& solid, std::size_t face) {
    const auto frame = FrameOf(solid);
    const auto& axes = kFaces[face];
    return solid.center + frame.axis[axes.normal] * (axes.sign * solid.half_extents[axes.normal]);
}

// `triangle` is a triangle index 0..11 for triangle lists and a face index 0..5
// for faces, descriptors and support samples; the lists never mix the two.
[[nodiscard]] inline GeometryId SolidId(const SolidKey& key, std::size_t triangle) {
    return {.kind = GeometryKind::SolidFace,
            .face = static_cast<std::uint8_t>(triangle),
            .cell = 0,
            .generation = key.generation,
            .subshape = key.subshape,
            .primary = key.provider};
}

inline void SolidAabb(const SolidDescriptor& solid, glm::vec3& lo, glm::vec3& hi) {
    const auto frame = FrameOf(solid);
    lo = glm::vec3(std::numeric_limits<float>::max());
    hi = glm::vec3(std::numeric_limits<float>::lowest());
    for (int corner = 0; corner < 8; ++corner) {
        const glm::vec3 local((corner & 1) ? solid.half_extents.x : -solid.half_extents.x,
                              (corner & 2) ? solid.half_extents.y : -solid.half_extents.y,
                              (corner & 4) ? solid.half_extents.z : -solid.half_extents.z);
        const auto world = solid.center + Rotate(frame, local);
        lo = glm::min(lo, world);
        hi = glm::max(hi, world);
    }
}

[[nodiscard]] inline bool Overlaps(const glm::vec3& lo,
                                   const glm::vec3& hi,
                                   const glm::vec3& box_min,
                                   const glm::vec3& box_max) {
    return lo.x <= box_max.x && hi.x >= box_min.x && lo.y <= box_max.y && hi.y >= box_min.y &&
           lo.z <= box_max.z && hi.z >= box_min.z;
}

[[nodiscard]] inline const ViewColumn*
FindColumn(const PreparedCollisionView& view, std::int32_t x, std::int32_t z) {
    for (std::size_t i = 0; i < view.column_count; ++i) {
        if (view.columns[i].x == x && view.columns[i].z == z) {
            return &view.columns[i];
        }
    }
    return nullptr;
}

[[nodiscard]] inline float Height(const ViewColumn& column, int x, int z) {
    return column.heights[static_cast<std::size_t>(z) * kColumnSide + static_cast<std::size_t>(x)];
}

// Cell split pinned against the Jolt heightfield: the diagonal runs from sample
// (x, z) to (x + 1, z + 1). Face 0 is (x,z) (x,z+1) (x+1,z+1); face 1 is
// (x,z) (x+1,z+1) (x+1,z).
[[nodiscard]] inline Triangle
TerrainTriangle(const ViewColumn& column, int cell_x, int cell_z, int face) {
    const float base_x = static_cast<float>(column.x) * static_cast<float>(kColumnCells);
    const float base_z = static_cast<float>(column.z) * static_cast<float>(kColumnCells);
    const auto vertex = [&](int dx, int dz) {
        return glm::vec3(base_x + static_cast<float>(cell_x + dx),
                         Height(column, cell_x + dx, cell_z + dz),
                         base_z + static_cast<float>(cell_z + dz));
    };
    Triangle triangle;
    triangle.id = {.kind = GeometryKind::TerrainFace,
                   .face = static_cast<std::uint8_t>(face),
                   .cell =
                       static_cast<std::uint16_t>(cell_z * static_cast<int>(kColumnCells) + cell_x),
                   .generation = 0,
                   .subshape = 0,
                   .primary = column.id};
    if (face == 0) {
        triangle.a = vertex(0, 0);
        triangle.b = vertex(0, 1);
        triangle.c = vertex(1, 1);
    } else {
        triangle.a = vertex(0, 0);
        triangle.b = vertex(1, 1);
        triangle.c = vertex(1, 0);
    }
    return triangle;
}

// Emit a complete cell, either the historical pair or the ordered SDF
// crossings. A nonzero generation separates layer faces from the upper grid.
template<class Visitor>
inline bool VisitTerrain(const ViewColumn& column, int x, int z, Visitor visit) {
    const auto cell = static_cast<std::size_t>(z) * kColumnCells + static_cast<std::size_t>(x);
    const auto& layers = column.layers;
    if (!layers || !layers->replaced[cell])
        return visit(TerrainTriangle(column, x, z, 0)) && visit(TerrainTriangle(column, x, z, 1));
    for (auto i = layers->offsets[cell]; i < layers->offsets[cell + 1]; ++i) {
        const auto& f = layers->facets[i];
        const auto point = [&](const auto& p) {
            return glm::vec3(static_cast<float>(column.x * 16 + x) + p[0] / 1000.0f,
                             static_cast<float>(f.y) + p[1] / 1000.0f,
                             static_cast<float>(column.z * 16 + z) + p[2] / 1000.0f);
        };
        const Triangle tri{{GeometryKind::TerrainFace,
                            f.face,
                            f.cell,
                            kLayerGeneration,
                            static_cast<std::uint32_t>(f.y),
                            column.id},
                           point(f.vertices[0]),
                           point(f.vertices[1]),
                           point(f.vertices[2])};
        if (!visit(tri))
            return false;
    }
    return true;
}

[[nodiscard]] inline std::int32_t ChunkOf(float world) {
    return static_cast<std::int32_t>(std::floor(static_cast<double>(world) / kColumnCells));
}

} // namespace detail

// The triangle list of one explicit solid: 12 triangles, two per face, the
// underside included.
[[nodiscard]] inline std::array<Triangle, 12> SolidTriangles(const SolidDescriptor& solid) {
    std::array<Triangle, 12> out{};
    const auto frame = detail::FrameOf(solid);
    for (std::size_t face = 0; face < 6; ++face) {
        const auto& axes = detail::kFaces[face];
        const auto n = frame.axis[axes.normal] * (axes.sign * solid.half_extents[axes.normal]);
        const auto u = frame.axis[axes.u] * (axes.usign * solid.half_extents[axes.u]);
        const auto v = frame.axis[axes.v] * (axes.vsign * solid.half_extents[axes.v]);
        const std::array<glm::vec3, 4> corner{solid.center + n - u - v,
                                              solid.center + n + u - v,
                                              solid.center + n + u + v,
                                              solid.center + n - u + v};
        for (std::size_t t = 0; t < 2; ++t) {
            auto& triangle = out[face * 2 + t];
            triangle.id = detail::SolidId(solid.key, face * 2 + t);
            triangle.a = corner[0];
            triangle.b = corner[t == 0 ? 1 : 2];
            triangle.c = corner[t == 0 ? 2 : 3];
        }
    }
    return out;
}

// Collects every triangle, solid face and traversal descriptor that can touch
// `box` (expanded by kGatherMargin). Output is sorted by stable GeometryId and
// deduplicated. Space outside the admitted columns sets unknown_blocked.
inline void
GatherGeometry(const PreparedCollisionView& view, const GatherBox& box, GeometryGather& out) {
    out = {};
    if (!view.valid) {
        out.refusal = Refusal::Stale;
        return;
    }
    if (!view.frozen) {
        out.refusal = Refusal::NotFrozen;
        return;
    }
    const glm::vec3 lo = box.min - glm::vec3(kGatherMargin);
    const glm::vec3 hi = box.max + glm::vec3(kGatherMargin);
    if (!(lo.x <= hi.x && lo.y <= hi.y && lo.z <= hi.z) || !std::isfinite(lo.x + lo.y + lo.z) ||
        !std::isfinite(hi.x + hi.y + hi.z)) {
        out.refusal = Refusal::InvalidOwner;
        return;
    }
    const auto cx0 = detail::ChunkOf(lo.x);
    const auto cx1 = detail::ChunkOf(hi.x);
    const auto cz0 = detail::ChunkOf(lo.z);
    const auto cz1 = detail::ChunkOf(hi.z);
    if (static_cast<std::int64_t>(cx1 - cx0 + 1) * static_cast<std::int64_t>(cz1 - cz0 + 1) >
        static_cast<std::int64_t>(kViewColumnBudget)) {
        out.truncated = true;
        return;
    }
    for (std::int32_t cz = cz0; cz <= cz1; ++cz) {
        for (std::int32_t cx = cx0; cx <= cx1; ++cx) {
            const auto* column = detail::FindColumn(view, cx, cz);
            if (!column) {
                out.unknown_blocked = true;
                continue;
            }
            const float base_x = static_cast<float>(cx) * static_cast<float>(kColumnCells);
            const float base_z = static_cast<float>(cz) * static_cast<float>(kColumnCells);
            const int x0 = std::max(0, static_cast<int>(std::floor(lo.x - base_x)) - 1);
            const int x1 = std::min(static_cast<int>(kColumnCells) - 1,
                                    static_cast<int>(std::floor(hi.x - base_x)) + 1);
            const int z0 = std::max(0, static_cast<int>(std::floor(lo.z - base_z)) - 1);
            const int z1 = std::min(static_cast<int>(kColumnCells) - 1,
                                    static_cast<int>(std::floor(hi.z - base_z)) + 1);
            for (int z = z0; z <= z1; ++z) {
                for (int x = x0; x <= x1; ++x) {
                    if (!detail::VisitTerrain(*column, x, z, [&](const Triangle& triangle) {
                            const auto tri_lo =
                                glm::min(triangle.a, glm::min(triangle.b, triangle.c));
                            const auto tri_hi =
                                glm::max(triangle.a, glm::max(triangle.b, triangle.c));
                            if (!detail::Overlaps(tri_lo, tri_hi, lo, hi))
                                return true;
                            if (out.triangles.size() >= kGatherTriangleBudget) {
                                out.truncated = true;
                                return false;
                            }
                            out.triangles.push_back(triangle);
                            return true;
                        }))
                        return;
                }
            }
        }
    }
    for (std::size_t i = 0; i < view.solid_count; ++i) {
        const auto& solid = view.solids[i];
        glm::vec3 solid_lo;
        glm::vec3 solid_hi;
        detail::SolidAabb(solid, solid_lo, solid_hi);
        if (!detail::Overlaps(solid_lo, solid_hi, lo, hi)) {
            continue;
        }
        const auto triangles = SolidTriangles(solid);
        if (out.triangles.size() + triangles.size() > kGatherTriangleBudget) {
            out.truncated = true;
            return;
        }
        out.triangles.insert(out.triangles.end(), triangles.begin(), triangles.end());
        for (std::size_t face = 0; face < 6; ++face) {
            out.solid_faces.push_back({.id = detail::SolidId(solid.key, face),
                                       .center = detail::FaceCenter(solid, face),
                                       .normal = detail::FaceNormal(solid, face)});
        }
        if (solid.tag == TraversalTag::Ladder) {
            // The climbable face is local +Z.
            out.descriptors.push_back({.id = detail::SolidId(solid.key, 4),
                                       .tag = solid.tag,
                                       .point = detail::FaceCenter(solid, 4),
                                       .normal = detail::FaceNormal(solid, 4)});
        } else if (solid.tag == TraversalTag::Ledge) {
            // The grab point is the middle of the top face's local +Z edge.
            const auto frame = detail::FrameOf(solid);
            out.descriptors.push_back(
                {.id = detail::SolidId(solid.key, 2),
                 .tag = solid.tag,
                 .point = detail::FaceCenter(solid, 2) + frame.axis[2] * solid.half_extents.z,
                 .normal = frame.axis[2]});
        }
    }
    const auto by_id = [](const auto& left, const auto& right) {
        return left.id < right.id;
    };
    const auto same_id = [](const auto& left, const auto& right) {
        return left.id == right.id;
    };
    std::sort(out.triangles.begin(), out.triangles.end(), by_id);
    out.triangles.erase(std::unique(out.triangles.begin(), out.triangles.end(), same_id),
                        out.triangles.end());
    std::sort(out.solid_faces.begin(), out.solid_faces.end(), by_id);
    out.solid_faces.erase(std::unique(out.solid_faces.begin(), out.solid_faces.end(), same_id),
                          out.solid_faces.end());
    std::sort(out.descriptors.begin(), out.descriptors.end(), by_id);
    out.descriptors.erase(std::unique(out.descriptors.begin(), out.descriptors.end(), same_id),
                          out.descriptors.end());
}

namespace detail {
// All terrain crossings on one vertical line, including cave ceilings. A known
// open shaft can have no crossings at all.
template<class Visitor>
bool VisitCrossings(const PreparedCollisionView& view, const glm::vec3& probe, Visitor visit) {
    if (!view.valid || !view.frozen || !std::isfinite(probe.x + probe.y + probe.z)) {
        return false;
    }
    const auto cx = detail::ChunkOf(probe.x);
    const auto cz = detail::ChunkOf(probe.z);
    const auto* column = detail::FindColumn(view, cx, cz);
    if (!column) {
        return false;
    }
    const float base_x = static_cast<float>(cx) * static_cast<float>(kColumnCells);
    const float base_z = static_cast<float>(cz) * static_cast<float>(kColumnCells);
    const float lx = probe.x - base_x;
    const float lz = probe.z - base_z;
    const int cell_x = std::min(static_cast<int>(kColumnCells) - 1, static_cast<int>(lx));
    const int cell_z = std::min(static_cast<int>(kColumnCells) - 1, static_cast<int>(lz));
    const float fx = lx - static_cast<float>(cell_x);
    const float fz = lz - static_cast<float>(cell_z);
    const int face = fz >= fx ? 0 : 1; // the diagonal belongs to face 0
    return detail::VisitTerrain(*column, cell_x, cell_z, [&](const Triangle& triangle) {
        const auto ab = triangle.b - triangle.a;
        const auto ac = triangle.c - triangle.a;
        const auto normal = glm::cross(ab, ac);
        if (normal.y == 0.0f)
            return true;
        const auto n = glm::normalize(normal);
        float y = 0;
        if (triangle.id.generation == 0) {
            if (triangle.id.face != face)
                return true;
            // Keep the original plane evaluation order for unlayered cells.
            y = (glm::dot(n, triangle.a) - n.x * probe.x - n.z * probe.z) / n.y;
        } else {
            const auto rel = probe - triangle.a;
            const float u = rel.z * ac.x - rel.x * ac.z;
            const float v = ab.z * rel.x - ab.x * rel.z;
            if (normal.y > 0 ? (u < 0 || v < 0 || u + v > normal.y)
                             : (u > 0 || v > 0 || u + v < normal.y))
                return true;
            y = triangle.a.y + (u * ab.y + v * ac.y) / normal.y;
        }
        visit(triangle.id, glm::vec3(lx, y, lz), n);
        return true;
    });
}
} // namespace detail

// The first face overhead is a ceiling in air and a floor inside terrain.
// A local collision gather alone misses a floor far above buried feet.
[[nodiscard]] inline bool OutsideTerrain(const PreparedCollisionView& view, const glm::vec3& feet) {
    float next = std::numeric_limits<float>::infinity();
    bool outside = true;
    const auto crossing = [&](GeometryId, glm::vec3 point, glm::vec3 normal) {
        if (point.y > feet.y && point.y < next) {
            next = point.y;
            outside = normal.y < 0;
        }
    };
    return detail::VisitCrossings(view, feet, crossing) && outside;
}

// Highest support at or below `probe.y + max_rise` under the probe's XZ. A
// height sample alone never implies a free corridor: this reports the contact
// only. An unadmitted column answers Unknown, which callers treat as blocked.
[[nodiscard]] inline SupportSample
SampleSupport(const PreparedCollisionView& view, const glm::vec3& probe, float max_rise = 0.0f) {
    SupportSample best;
    best.status = SupportStatus::None;
    const float limit = probe.y + max_rise;
    const auto support = [&](GeometryId id, glm::vec3 point, glm::vec3 normal) {
        const float y = point.y;
        if (normal.y > 0 && y <= limit &&
            (best.status != SupportStatus::Supported || y > best.point.y ||
             (y == best.point.y && id < best.id))) {
            best.status = SupportStatus::Supported;
            best.id = id;
            best.point = {probe.x, y, probe.z};
            best.normal = normal;
            best.local_anchor = point;
        }
    };
    if (!detail::VisitCrossings(view, probe, support))
        return {};
    for (std::size_t i = 0; i < view.solid_count; ++i) {
        const auto& solid = view.solids[i];
        const auto frame = detail::FrameOf(solid);
        const glm::vec3 rel = glm::vec3(probe.x, solid.center.y, probe.z) - solid.center;
        const float u = glm::dot(rel, frame.axis[0]);
        const float w = glm::dot(rel, frame.axis[2]);
        if (std::abs(u) > solid.half_extents.x || std::abs(w) > solid.half_extents.z) {
            continue;
        }
        const float top = solid.center.y + solid.half_extents.y;
        if (top > limit) {
            continue;
        }
        const auto id = detail::SolidId(solid.key, 2); // the +Y face
        const bool higher = best.status != SupportStatus::Supported || top > best.point.y ||
                            (top == best.point.y && id < best.id);
        if (!higher) {
            continue;
        }
        const glm::vec3 point(probe.x, top, probe.z);
        const glm::vec3 r = point - solid.center;
        best.status = SupportStatus::Supported;
        best.id = id;
        best.point = point;
        best.normal = frame.axis[1];
        best.local_anchor = {
            glm::dot(r, frame.axis[0]), glm::dot(r, frame.axis[1]), glm::dot(r, frame.axis[2])};
        // omega x r for a rotation about +Y.
        best.velocity =
            solid.velocity + glm::vec3(solid.yaw_rate * r.z, 0.0f, -solid.yaw_rate * r.x);
    }
    return best;
}

} // namespace luminumbra::body
