#include "MarchingCubes.h"
#include "../../../include/luminumbra/core/Types.h"
#include "../core/Log.h"
#include "FarLodStore.h"
#include "core/Crc32.h"
#include "systems/SHIELD_WorldSystem.h"
#include "systems/WaterCascade.h"
#include "systems/WaterSystem.h"
#include "world/Chunk.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <glm/glm.hpp>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <set>
#include <span>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Luminumbra {
namespace World::MarchingCubes {

// ===================== CORE MARCHING CUBES HELPERS (REFACTORED) =====================
namespace { // Anonymous namespace for internal implementation details

// =====================  RESET-PER-JOB MESHING ARENA =====================
// Reset-per-job linear (bump) allocator for the meshing hot path. This is a
// pure ALLOCATION-STRATEGY change: it replaces the repeated malloc/free of
// the per-job PURE-SCRATCH buffers (the index-addressed temporaries that are
// NEVER moved into the chunk - edge_vertex_cache, world_positions, materials,
// remap) with bump allocations from a thread_local arena that is RESET (not
// freed) at the start of each meshing job and reused across jobs, growing
// only to a per-worker high-water mark.
//
// Thread-safety: the arena is thread_local, so each JobSystem worker owns its
// own arena. Meshing runs inside Job lambdas on worker threads (see
// SHIELD_WorldSystem chunk-build / remesh job loops), so an arena is never
// shared across concurrently running jobs - no locks, no atomics, no sharing.
//
// Byte-identical guarantee: the arena only backs index-addressed, FIXED-SIZE
// scratch buffers. None of them GROW (no push_back / reallocation) and none
// ESCAPE the meshing function (the buffers that ARE moved into the chunk -
// mesh_vertices / mesh_indices / compact_vertices / water meshes - stay real
// owning std::vectors, because the Chunk takes ownership and outlives the
// job). Each arena buffer is value-initialized to the SAME init value the old
// std::vector ctor used (kNoCachedVertex, 0xFFFFFFFF remap sentinel, or
// default), so every byte the mesher reads/writes is identical. The arena
// therefore changes WHERE scratch memory comes from, never the geometry.
//
// Skirt by-value invariant: UNAFFECTED. The
// dangling-reference hazard lives in the skirt generators, which read/grow
// `vertices` / `out_mesh.vertices` - those remain real std::vectors that can
// still reallocate on push_back, so the existing by-value source-vertex
// copies are still required and are left exactly in place. The arena never
// backs any vertex buffer that a skirt generator pushes into.
class MeshArena {
public:
    // Reset to empty without releasing the backing storage (reused next job).
    void Reset() noexcept {
        m_offset = 0;
    }

    unsigned char* base() const noexcept {
        return m_storage.get();
    }

    // Bump-allocate `count` objects of trivially-copyable T, value-set to
    // `init`. Returns the BYTE OFFSET of the allocation within the arena
    // block (NOT a raw pointer). Callers resolve the pointer lazily against
    // base on every access (see ArenaSpan), which keeps outstanding
    // allocations valid across a mid-job grow: a grow that needs more space
    // while earlier allocations are still live copies the existing
    // [0, m_offset) bytes into the larger block, so resolving the offset
    // against the NEW base yields the same logical data. This is the
    // determinism-critical property - an earlier raw-pointer design dangled
    // world_positions when the subsequent materials allocation reallocated
    // the block, leaking job-order-dependent garbage and breaking the
    // canonical world_hash.
    template<typename T>
    std::size_t Allocate(std::size_t count, const T& init) {
        static_assert(std::is_trivially_copyable<T>::value,
                      " arena only backs trivially-copyable scratch");
        static_assert(std::is_trivially_destructible<T>::value, " arena never runs destructors");
        if (count == 0) {
            return 0;
        }
        constexpr std::size_t align = alignof(T);
        const std::size_t aligned_offset = (m_offset + (align - 1)) & ~(align - 1);
        const std::size_t bytes = count * sizeof(T);
        EnsureCapacity(aligned_offset + bytes);
        T* const ptr = reinterpret_cast<T*>(m_storage.get() + aligned_offset);
        m_offset = aligned_offset + bytes;
        for (std::size_t i = 0; i < count; ++i) {
            // Placement-construct each element with the requested init value;
            // matches the std::vector(count, init) the arena replaces.
            ::new (static_cast<void*>(ptr + i)) T(init);
        }
        return aligned_offset;
    }

private:
    void EnsureCapacity(std::size_t required_bytes) {
        if (required_bytes <= m_capacity) {
            return;
        }
        // Grow geometrically to amortize. A grow may fire mid-job while
        // earlier allocations are still live, so preserve their bytes by
        // copying [0, m_offset) into the new block. Offset-based ArenaSpans
        // (which resolve against base lazily) then keep pointing at the
        // same logical scratch after the block moves.
        std::size_t new_capacity = m_capacity == 0 ? 4096 : m_capacity;
        while (new_capacity < required_bytes) {
            new_capacity *= 2;
        }
        // Over-aligned to the strictest scratch type we hand out so every
        // typed sub-allocation's alignment math stays in-bounds.
        constexpr std::size_t kBlockAlign = alignof(std::max_align_t);
        auto* raw = static_cast<unsigned char*>(
            ::operator new(new_capacity, std::align_val_t{kBlockAlign}));
        if (m_storage && m_offset > 0) {
            std::memcpy(raw, m_storage.get(), m_offset);
        }
        m_storage = std::unique_ptr<unsigned char[], BlockDeleter>(raw);
        m_capacity = new_capacity;
    }

    struct BlockDeleter {
        void operator()(unsigned char* p) const noexcept {
            ::operator delete(p, std::align_val_t{alignof(std::max_align_t)});
        }
    };

    std::unique_ptr<unsigned char[], BlockDeleter> m_storage;
    std::size_t m_capacity = 0; // high-water mark in bytes (never shrinks)
    std::size_t m_offset = 0;   // bump cursor; Reset() rewinds to 0
};

// Per-worker meshing arena: one arena per JobSystem worker, never shared across
// concurrently running meshing jobs.
MeshArena& ThreadMeshArena() {
    thread_local MeshArena arena;
    return arena;
}

// RAII guard: reset the worker arena at job entry so each meshing job starts
// from a clean bump cursor while reusing the high-water-mark storage.
struct MeshArenaScope {
    MeshArenaScope() noexcept {
        ThreadMeshArena().Reset();
    }
    ~MeshArenaScope() noexcept {
        ThreadMeshArena().Reset();
    }
    MeshArenaScope(const MeshArenaScope&) = delete;
    MeshArenaScope& operator=(const MeshArenaScope&) = delete;
};

// Lightweight typed view over an arena allocation. Index-addressed only (the
// arena never backs a growing buffer), so it deliberately exposes no
// push_back: that keeps the no-reallocation / stable-address guarantee that
// makes the scratch byte-identical to the std::vectors it replaces. The view
// holds a BYTE OFFSET, not a pointer, and resolves data against the current
// arena base on every access, so it survives a mid-job arena grow (the grow
// copies existing bytes forward; see MeshArena::EnsureCapacity).
template<typename T>
struct ArenaSpan {
    std::size_t offset = 0;
    std::size_t count = 0;
    T* data() const noexcept {
        return count == 0 ? nullptr : reinterpret_cast<T*>(ThreadMeshArena().base() + offset);
    }
    std::size_t size() const noexcept {
        return count;
    }
    T& operator[](std::size_t i) const noexcept {
        return data()[i];
    }
};

template<typename T>
ArenaSpan<T> ArenaAlloc(std::size_t count, const T& init) {
    return ArenaSpan<T>{ThreadMeshArena().Allocate<T>(count, init), count};
}
// ===================== END  MESHING ARENA =====================

// These tables are the core of the Marching Cubes algorithm
#include "MarchingCubesTables.inl"

struct GridCell {
    Vec3 p[8];  // Position of the 8 corners of the cube
    f32 val[8]; // SDF value at each of the 8 corners
};

// Linearly interpolates to find the point on an edge where the surface crosses
Vec3 VertexInterp(f32 isolevel, Vec3 p1, Vec3 p2, f32 valp1, f32 valp2) {
    if (std::abs(valp1 - valp2) < 0.00001f)
        return p1;
    f32 mu = (isolevel - valp1) / (valp2 - valp1);
    return p1 + mu * (p2 - p1);
}

// Corner and edge numbering match PolygoniseTerrain: corner bits (x, y, z) are
// 0 (000), 1 (100), 2 (101), 3 (001), 4 (010), 5 (110), 6 (111), 7 (011).
struct EdgeGradientStencil {
    u8 axis;          // the coordinate that varies along the edge
    u8 lo, hi;        // edge corners, low to high along `axis`
    u8 across[2];     // the other two coordinates, ascending
    u8 pair[2][2][2]; // [across][edge end][low, high corner along `across`]
};

// Namespace scope, not locals of the initializer lambda: MSVC 14.52 refuses
// to read a constexpr local of an enclosing lambda from a nested lambda.
constexpr u8 kStencilEdgeAxis[12] = {0u, 2u, 0u, 2u, 0u, 2u, 0u, 2u, 1u, 1u, 1u, 1u};
constexpr u8 kStencilEdgeLowCorner[12] = {0u, 1u, 3u, 0u, 4u, 5u, 7u, 4u, 0u, 1u, 2u, 3u};
constexpr u8 kStencilCornerBits[8][3] = {
    {0, 0, 0}, {1, 0, 0}, {1, 0, 1}, {0, 0, 1}, {0, 1, 0}, {1, 1, 0}, {1, 1, 1}, {0, 1, 1}};

constexpr std::array<EdgeGradientStencil, 12> kEdgeGradientStencils = [] {
    std::array<EdgeGradientStencil, 12> stencils{};
    for (int e = 0; e < 12; ++e) {
        auto& stencil = stencils[static_cast<std::size_t>(e)];
        stencil.axis = kStencilEdgeAxis[e];
        const auto& low = kStencilCornerBits[kStencilEdgeLowCorner[e]];
        const auto corner = [&](int along, int other, int side) {
            u8 b[3] = {low[0], low[1], low[2]};
            b[stencil.axis] = static_cast<u8>(along);
            if (other >= 0) {
                b[other] = static_cast<u8>(side);
            }
            return static_cast<u8>(b[1] * 4 + (b[2] != 0 ? (b[0] != 0 ? 2 : 3) : b[0]));
        };
        stencil.lo = corner(0, -1, 0);
        stencil.hi = corner(1, -1, 0);
        int k = 0;
        for (int d = 0; d < 3; ++d) {
            if (d == stencil.axis) {
                continue;
            }
            stencil.across[k] = static_cast<u8>(d);
            for (int end = 0; end < 2; ++end) {
                stencil.pair[k][end][0] = corner(end, d, 0);
                stencil.pair[k][end][1] = corner(end, d, 1);
            }
            ++k;
        }
    }
    return stencils;
}();

// Different surface components in one cell can face opposite directions, so
// each vertex takes the trilinear field's gradient at its own position rather
// than the cell-centre gradient. On an edge both cross coordinates are exactly
// 0 or 1: the derivative along the edge is that edge's difference, and each
// cross derivative interpolates two parallel differences along the edge. That
// equals the full trilinear derivative for one division and two mixes. Cells
// have positive, equal axis extents at every supported stride; normalization
// removes that scale.
Vec3 EdgeDensityGradient(const GridCell& gridcell, int edge, const Vec3& position) {
    const auto& stencil = kEdgeGradientStencils[static_cast<std::size_t>(edge)];
    const auto& v = gridcell.val;
    const int axis = stencil.axis;
    const f32 t =
        (position[axis] - gridcell.p[0][axis]) / (gridcell.p[6][axis] - gridcell.p[0][axis]);
    Vec3 gradient;
    gradient[axis] = v[stencil.hi] - v[stencil.lo];
    for (int k = 0; k < 2; ++k) {
        const auto& pair = stencil.pair[k];
        gradient[stencil.across[k]] =
            glm::mix(v[pair[0][1]] - v[pair[0][0]], v[pair[1][1]] - v[pair[1][0]], t);
    }
    return gradient;
}

// Determines terrain material based on world position and height.
// Meshable terrain must never carry the non-rendering Air material into the
// G-buffer; isosurface interpolation can land just outside the solid side.
//
// `column`, when given and valid, holds the shaped-height fields of the column at
// (world_pos.x, world_pos.z) that the caller already evaluated; the layer sample then reuses them
// instead of evaluating the same column again (same bytes, one evaluation less).
MaterialType
GetTerrainMaterialAt(const Systems::SHIELD_WorldSystem& world_system,
                     const Vec3& world_pos,
                     const Systems::SHIELD_WorldSystem::ColumnHeights* column = nullptr) {
    const Vec3 sample_pos = world_pos - Vec3(0.0f, 0.25f, 0.0f);
    const auto sample = column ? world_system.SampleWorldGenLayers(sample_pos, *column)
                               : world_system.SampleWorldGenLayers(sample_pos);
    if (sample.material != MaterialType::Air && sample.material != MaterialType::Water) {
        return sample.material;
    }

    // Fallback when isosurface interpolation landed just outside the solid
    // side (sample classified Air/Water): reclassify from the column height
    // through the SAME biome-aware band selector. With biomes
    // disabled this reproduces the legacy Sand/Grass/Soil/Stone bands
    // bit-for-bit.
    const float terrain_height = world_system.GetTerrainHeightAt(world_pos.x, world_pos.z);
    const u8 biome_id = world_system.SurfaceBiomeIdAt(world_pos.x, world_pos.z);
    const bool river_bank = world_system.RiverInfluenceAt(world_pos.x, world_pos.z) > 0.25f;
    return world_system.SurfaceMaterialForColumn(world_pos.y, terrain_height, biome_id, river_bank);
}

struct AtomicTerrainMeshBuildStats {
    std::atomic<std::size_t> jobs{0};
    std::atomic<std::size_t> step1_jobs{0};
    std::atomic<std::size_t> step2_jobs{0};
    std::atomic<std::size_t> step4_jobs{0};
    std::atomic<std::size_t> cells_visited{0};
    std::atomic<std::size_t> active_cells{0};
    std::atomic<std::size_t> vertices{0};
    std::atomic<std::size_t> indices{0};
    std::atomic<std::size_t> triangles{0};
    std::atomic<std::uint64_t> elapsed_us{0};
};

AtomicTerrainMeshBuildStats& TerrainMeshBuildStatsStorage() {
    static AtomicTerrainMeshBuildStats stats;
    return stats;
}

void RecordTerrainMeshBuildStats(int step,
                                 std::size_t cells_visited,
                                 std::size_t active_cells,
                                 std::size_t vertices,
                                 std::size_t indices,
                                 std::uint64_t elapsed_us) {
    auto& stats = TerrainMeshBuildStatsStorage();
    stats.jobs.fetch_add(1, std::memory_order_relaxed);
    if (step <= 1) {
        stats.step1_jobs.fetch_add(1, std::memory_order_relaxed);
    } else if (step == 2) {
        stats.step2_jobs.fetch_add(1, std::memory_order_relaxed);
    } else {
        stats.step4_jobs.fetch_add(1, std::memory_order_relaxed);
    }
    stats.cells_visited.fetch_add(cells_visited, std::memory_order_relaxed);
    stats.active_cells.fetch_add(active_cells, std::memory_order_relaxed);
    stats.vertices.fetch_add(vertices, std::memory_order_relaxed);
    stats.indices.fetch_add(indices, std::memory_order_relaxed);
    stats.triangles.fetch_add(indices / 3u, std::memory_order_relaxed);
    stats.elapsed_us.fetch_add(elapsed_us, std::memory_order_relaxed);
}

constexpr float kBoundaryEpsilon = 1.0e-4f;

bool Near(float value, float target) {
    return std::abs(value - target) <= kBoundaryEpsilon;
}

bool HasFace(TerrainTransitionFaceMask mask, TerrainTransitionFace face) {
    return (mask & static_cast<TerrainTransitionFaceMask>(face)) != 0u;
}

Vec3 TransitionFaceNormal(TerrainTransitionFace face) {
    switch (face) {
        case TransitionFaceMinX:
            return Vec3(-1.0f, 0.0f, 0.0f);
        case TransitionFaceMaxX:
            return Vec3(1.0f, 0.0f, 0.0f);
        case TransitionFaceMinZ:
            return Vec3(0.0f, 0.0f, -1.0f);
        case TransitionFaceMaxZ:
            return Vec3(0.0f, 0.0f, 1.0f);
    }
    return Vec3(0.0f, 0.0f, 0.0f);
}

int TransitionFaceSlot(TerrainTransitionFace face) {
    switch (face) {
        case TransitionFaceMinX:
            return 0;
        case TransitionFaceMaxX:
            return 1;
        case TransitionFaceMinZ:
            return 2;
        case TransitionFaceMaxZ:
            return 3;
    }
    return 0;
}

bool VertexOnTransitionFace(const VoxelVertex& vertex, TerrainTransitionFace face) {
    switch (face) {
        case TransitionFaceMinX:
            return Near(vertex.position.x, 0.0f);
        case TransitionFaceMaxX:
            return Near(vertex.position.x, static_cast<float>(CHUNK_SIZE_X));
        case TransitionFaceMinZ:
            return Near(vertex.position.z, 0.0f);
        case TransitionFaceMaxZ:
            return Near(vertex.position.z, static_cast<float>(CHUNK_SIZE_Z));
    }
    return false;
}

bool EdgeOnTransitionFace(const VoxelVertex& a, const VoxelVertex& b, TerrainTransitionFace face) {
    return VertexOnTransitionFace(a, face) && VertexOnTransitionFace(b, face);
}

u64 TransitionEdgeKey(u32 a, u32 b, TerrainTransitionFace face) {
    const u64 lo = static_cast<u64>(std::min(a, b));
    const u64 hi = static_cast<u64>(std::max(a, b));
    return (static_cast<u64>(face) << 56u) ^ (lo << 28u) ^ hi;
}

bool ExistingTransitionSkirtOnFace(const Chunk& chunk, TerrainTransitionFace face) {
    const Vec3 face_normal = TransitionFaceNormal(face);
    std::size_t stamped_vertices = 0;
    for (const VoxelVertex& vertex : chunk.mesh_vertices) {
        if (VertexOnTransitionFace(vertex, face) &&
            std::abs(vertex.normal.x - face_normal.x) <= kBoundaryEpsilon &&
            std::abs(vertex.normal.y - face_normal.y) <= kBoundaryEpsilon &&
            std::abs(vertex.normal.z - face_normal.z) <= kBoundaryEpsilon) {
            ++stamped_vertices;
        }
    }
    return stamped_vertices >= 2u;
}

bool AppendOrientedTriangle(std::vector<u32>& indices,
                            const std::vector<VoxelVertex>& vertices,
                            u32 a,
                            u32 b,
                            u32 c,
                            const Vec3& desired_normal) {
    if (a == b || b == c || c == a) {
        return false;
    }

    Vec3 face_normal = glm::cross(vertices[b].position - vertices[a].position,
                                  vertices[c].position - vertices[a].position);
    if (glm::dot(face_normal, face_normal) <= 1.0e-10f) {
        return false;
    }

    if (glm::dot(face_normal, desired_normal) < 0.0f) {
        std::swap(b, c);
    }

    indices.push_back(a);
    indices.push_back(b);
    indices.push_back(c);
    return true;
}

Vec3 TransitionFacePosition(TerrainTransitionFace face, int major, int y) {
    switch (face) {
        case TransitionFaceMinX:
            return Vec3(0.0f, static_cast<float>(y), static_cast<float>(major));
        case TransitionFaceMaxX:
            return Vec3(
                static_cast<float>(CHUNK_SIZE_X), static_cast<float>(y), static_cast<float>(major));
        case TransitionFaceMinZ:
            return Vec3(static_cast<float>(major), static_cast<float>(y), 0.0f);
        case TransitionFaceMaxZ:
            return Vec3(
                static_cast<float>(major), static_cast<float>(y), static_cast<float>(CHUNK_SIZE_Z));
    }
    return Vec3(0.0f);
}

// Terrain density at a lattice point on a horizontal chunk face. A resident
// full SDF is authoritative, including its cave/edit crossings, so use it
// first. Empty-SDF coarse chunks retain the heightmap-derived fallback.
bool ReadTransitionFaceTerrainDensity(
    const Chunk& chunk, TerrainTransitionFace face, int major, int y, float& value) {
    if (major < 0 || major > CHUNK_SIZE_X || y < 0 || y > CHUNK_SIZE_Y) {
        return false;
    }
    int x = 0;
    int z = 0;
    switch (face) {
        case TransitionFaceMinX:
            x = 0;
            z = major;
            break;
        case TransitionFaceMaxX:
            x = CHUNK_SIZE_X;
            z = major;
            break;
        case TransitionFaceMinZ:
            x = major;
            z = 0;
            break;
        case TransitionFaceMaxZ:
            x = major;
            z = CHUNK_SIZE_Z;
            break;
    }
    constexpr std::size_t kSdfSizeX = CHUNK_SIZE_X + 1;
    constexpr std::size_t kFullLatticeCount = kSdfSizeX *
                                              static_cast<std::size_t>(CHUNK_SIZE_Y + 1) *
                                              static_cast<std::size_t>(CHUNK_SIZE_Z + 1);
    const std::size_t sdf_index =
        static_cast<std::size_t>(x) + static_cast<std::size_t>(y) * kSdfSizeX +
        static_cast<std::size_t>(z) * kSdfSizeX * static_cast<std::size_t>(CHUNK_SIZE_Y + 1);
    if (chunk.sdf_data.size() == kFullLatticeCount) {
        value = chunk.sdf_data[sdf_index];
        return true;
    }

    const std::size_t heightmap_index =
        static_cast<std::size_t>(x) + static_cast<std::size_t>(z) * kSdfSizeX;
    if (heightmap_index >= chunk.heightmap_data.size()) {
        return false;
    }
    const float world_y = static_cast<float>(chunk.get_coords().y * CHUNK_SIZE_Y + y);
    value = world_y - chunk.heightmap_data[heightmap_index];
    return true;
}

bool HasCompleteWaterGrid(const Chunk& chunk, int resolution) {
    if (!chunk.has_water_sim.load(std::memory_order_relaxed) || resolution <= 1) {
        return false;
    }
    const std::size_t cell_count =
        static_cast<std::size_t>(resolution) * static_cast<std::size_t>(resolution);
    return chunk.water_level_data.size() >= cell_count;
}

constexpr std::int32_t kMinRenderableWaterDepthMm = 50; // 5 cm, shared by sampling and culling
// Every blended corner stays within this band of each contributing surface.
constexpr float kMaxWaterCornerBandM = 0.5f;
// Wet cells up to this far apart still share one corner height, so a river
// stepping down a slope stays one watertight sheet. Unshared steps leave open
// risers between flat treads, and the bed shows through them as a sawtooth.
// A corner then sits at most half this step from its own cell's surface, so
// on the finest grid (1 m cells) every triangle keeps a normal Y of at least
// 1/sqrt(1 + 2 * 3^2), above the 0.2 near-vertical water audit bound. Taller
// steps (real falls) stay hard steps and are drawn by the waterfall pass.
constexpr float kMaxWaterWeldStepM = 3.0f;

// The captured ring of cells around a chunk's water grid (see WaterRingIndex).
// A ring of the wrong size is ignored.
struct WaterCellRing {
    const std::vector<float>* level = nullptr;
    const std::vector<std::int32_t>* depth_mm = nullptr;
};

struct WaterGridView {
    std::span<const float> water_level_data;
    std::span<const std::int32_t> water_depth_mm;
};

struct CascadeGrid {
    std::vector<float> levels;
    std::vector<std::int32_t> depths;
    std::vector<float> ring_levels;
    std::vector<std::int32_t> ring_depths;

    // Project each sample once, before interpolation. The same cell centre
    // and edit-aware bed are available on either side of a column seam.
    void project(const Systems::WaterCascade& cascade,
                 glm::vec2 origin,
                 glm::vec2 pitch,
                 int resolution,
                 WaterGridView& grid,
                 WaterCellRing& ring) {
        const auto cells = static_cast<std::size_t>(resolution * resolution);
        if (grid.water_depth_mm.size() == cells) {
            const auto local = grid.water_level_data.first(cells);
            levels.assign(local.begin(), local.end());
            depths.assign(grid.water_depth_mm.begin(), grid.water_depth_mm.end());
            grid = {levels, depths};
        }
        if (ring.level->size() == WaterRingCellCount(resolution) &&
            ring.depth_mm->size() == WaterRingCellCount(resolution)) {
            ring_levels = *ring.level;
            ring_depths = *ring.depth_mm;
            ring = {&ring_levels, &ring_depths};
        }
        for (int z = -1; z <= resolution; ++z) {
            for (int x = -1; x <= resolution; ++x) {
                const auto slot = WaterRingIndex(resolution, x, z);
                const auto centre = origin + (glm::vec2(x, z) + 0.5f) * pitch;
                if (slot == kNoWaterRingCell) {
                    if (!levels.empty()) {
                        const auto i = static_cast<std::size_t>(z * resolution + x);
                        cascade.project(centre, levels[i], depths[i], pitch.x);
                    }
                } else if (!ring_levels.empty()) {
                    cascade.project(centre, ring_levels[slot], ring_depths[slot], pitch.x);
                }
            }
        }
    }
};

void ProjectWaterGrid(const Systems::SHIELD_WorldSystem& world,
                      const Chunk& source,
                      int resolution,
                      WaterGridView& grid,
                      WaterCellRing& ring,
                      CascadeGrid& projected) {
    if (!world.get_params().rivers_enabled)
        return;
    const auto coords = source.get_coords();
    const glm::vec2 origin(coords.x * CHUNK_SIZE_X, coords.z * CHUNK_SIZE_Z);
    const glm::vec2 extent(CHUNK_SIZE_X, CHUNK_SIZE_Z);
    const glm::vec2 pitch = extent / static_cast<float>(resolution);
    const Systems::WaterCascade cascade(
        world.waterfall_sites_for_meshing(), origin - pitch, origin + extent + pitch);
    if (!cascade.empty())
        projected.project(cascade, origin, pitch, resolution, grid, ring);
}

// Surface height at grid corner (corner_x, corner_z), 0..resolution on each
// axis. The corner is shared by the four cells around it, in this fixed
// footprint order: (-1,-1), (0,-1), (-1,0), (0,0). Cells beyond this chunk's
// grid come from the ring. Footprint, weights and ordering depend only on
// the cells' world positions, so the chunk across a shared edge computes the
// identical value from the same cells.
float SampleChunkWaterLevel(const WaterGridView& chunk,
                            int corner_x,
                            int corner_z,
                            int resolution,
                            float reference_surface,
                            const WaterCellRing& ring = {}) {
    const auto cells = static_cast<std::size_t>(resolution) * static_cast<std::size_t>(resolution);
    const bool have_depth = chunk.water_depth_mm.size() == cells;
    const bool have_ring = ring.level != nullptr && ring.depth_mm != nullptr &&
                           ring.level->size() == WaterRingCellCount(resolution) &&
                           ring.depth_mm->size() == WaterRingCellCount(resolution);

    // A dry cell's level is its BED height, not a water surface. Interpolating
    // that height into a wet cell stretches the surface up a dry bank (or down
    // an empty excavation), producing translucent triangles over land. Keep the
    // bilinear footprint, but use only finite surfaces with positive weights
    // that hold standing water when the depth grid is complete. Corners on the
    // chunk border also read the adjacent chunk's cells from the ring; absent
    // neighbours contribute nothing, which leaves this chunk's own cells.
    struct Contributor {
        float level;
        float weight;
    };
    // At most four footprint cells; all sorting and clustering stay on the stack.
    std::array<Contributor, 4> contributors{};
    std::size_t contributor_count = 0;
    for (int offset_z = -1; offset_z <= 0; ++offset_z) {
        for (int offset_x = -1; offset_x <= 0; ++offset_x) {
            const int cell_x = corner_x + offset_x;
            const int cell_z = corner_z + offset_z;
            float level = std::numeric_limits<float>::quiet_NaN();
            bool standing = false;
            if (cell_x >= 0 && cell_x < resolution && cell_z >= 0 && cell_z < resolution) {
                const auto index =
                    static_cast<std::size_t>(cell_z) * static_cast<std::size_t>(resolution) +
                    static_cast<std::size_t>(cell_x);
                level = chunk.water_level_data[index];
                standing = !have_depth || chunk.water_depth_mm[index] > kMinRenderableWaterDepthMm;
            } else if (const auto slot = WaterRingIndex(resolution, cell_x, cell_z);
                       have_ring && slot != kNoWaterRingCell) {
                level = (*ring.level)[slot];
                standing = (*ring.depth_mm)[slot] > kMinRenderableWaterDepthMm;
            }
            if (std::isfinite(level) && standing) {
                contributors[contributor_count++] = {level, 1.0f};
            }
        }
    }

    // Stable insertion sort breaks level ties by the original footprint order.
    for (std::size_t index = 1; index < contributor_count; ++index) {
        const auto candidate = contributors[index];
        std::size_t position = index;
        while (position > 0 && contributors[position - 1].level > candidate.level) {
            contributors[position] = contributors[position - 1];
            --position;
        }
        contributors[position] = candidate;
    }

    std::size_t reference_index = contributor_count;
    for (std::size_t index = 0; index < contributor_count; ++index) {
        if (contributors[index].level == reference_surface) {
            reference_index = index;
            break;
        }
    }
    if (reference_index == contributor_count) {
        return reference_surface;
    }

    // Cluster by footprint alone so all quads touching a corner within a
    // cluster share its height. Cells farther apart than the weld step stay
    // hard steps; comparing to the lowest member prevents transitive blending.
    for (std::size_t begin = 0; begin < contributor_count;) {
        std::size_t end = begin + 1;
        const float cluster_min = contributors[begin].level;
        while (end < contributor_count &&
               contributors[end].level - cluster_min <= kMaxWaterWeldStepM) {
            ++end;
        }
        if (reference_index >= begin && reference_index < end) {
            if (end == begin + 1) {
                return cluster_min;
            }
            float surface_sum = 0.0f;
            float weight_sum = 0.0f;
            for (std::size_t index = begin; index < end; ++index) {
                surface_sum += contributors[index].level * contributors[index].weight;
                weight_sum += contributors[index].weight;
            }
            const float height = surface_sum / weight_sum;
            const float lower = contributors[end - 1].level - kMaxWaterCornerBandM;
            const float upper = cluster_min + kMaxWaterCornerBandM;
            // Within two bands the clamp keeps every contributor's band. A
            // wider (welded) cluster, or rounding, inverts the interval; its
            // midpoint is the one height every member's quad can share.
            return lower <= upper ? std::clamp(height, lower, upper) : 0.5f * (lower + upper);
        }
        begin = end;
    }
    return reference_surface;
}

// Round a right-angle turn toward the midpoints of its two exposed edges.
// Stay below a quarter cell so the tip of a one-cell-wide spit keeps
// positive triangle area. The four cells around the corner determine
// the same offset for every incident quad, independent of traversal order.
// Leave chunk boundaries fixed so missing neighbours cannot open a seam.
constexpr float kShorelineShift = 0.20f;

Vec3 ShorelineOffset(const WaterGridView& grid, int x, int z, int resolution, Vec3 pitch) {
    if (x == 0 || z == 0 || x == resolution || z == resolution)
        return Vec3(0);

    int wet = 0;
    Vec3 toward_wet(0);
    float low = std::numeric_limits<float>::max();
    float high = std::numeric_limits<float>::lowest();
    for (int dz = -1; dz <= 0; ++dz) {
        for (int dx = -1; dx <= 0; ++dx) {
            const auto i = static_cast<std::size_t>((z + dz) * resolution + x + dx);
            const float level = grid.water_level_data[i];
            if (grid.water_depth_mm[i] <= kMinRenderableWaterDepthMm || !std::isfinite(level))
                continue;
            low = std::min(low, level);
            high = std::max(high, level);
            ++wet;
            toward_wet += Vec3(2 * dx + 1, 0, 2 * dz + 1);
        }
    }
    // Keep straight edges, diagonal contacts and river steps on the grid.
    // A convex tip moves toward the wet cell, a notch toward the dry cell.
    if ((wet != 1 && wet != 3) || high - low > kMaxWaterCornerBandM)
        return Vec3(0);
    return pitch * toward_wet * (wet == 1 ? kShorelineShift : -kShorelineShift);
}

// How much of a thin film the water at a grid corner is: 0 on open water, rising
// to 1 as the mean standing depth of the cells around the corner falls to zero. A
// dry neighbour counts as zero depth, so a small puddle thins toward its rim. A
// cell that is not loaded is left out; both sides of a chunk edge read the same
// cells and agree. Water surfaces are always level, so the client reads this from
// the otherwise unused X of the vertex normal; every other water mesh leaves it 0.
float WaterFilmAtCorner(const WaterGridView& grid,
                        int corner_x,
                        int corner_z,
                        int resolution,
                        const WaterCellRing& ring) {
    constexpr float kOpenWaterDepthMm = 200.0f;
    const bool have_ring = ring.level != nullptr && ring.depth_mm != nullptr &&
                           ring.level->size() == WaterRingCellCount(resolution) &&
                           ring.depth_mm->size() == WaterRingCellCount(resolution);
    float depth_sum = 0.0f;
    float cells = 0.0f;
    for (int z = corner_z - 1; z <= corner_z; ++z) {
        for (int x = corner_x - 1; x <= corner_x; ++x) {
            float level = std::numeric_limits<float>::quiet_NaN();
            std::int32_t depth_mm = 0;
            if (x >= 0 && x < resolution && z >= 0 && z < resolution) {
                const auto index = static_cast<std::size_t>(z * resolution + x);
                level = grid.water_level_data[index];
                depth_mm = grid.water_depth_mm[index];
            } else if (const auto slot = WaterRingIndex(resolution, x, z);
                       have_ring && slot != kNoWaterRingCell) {
                level = (*ring.level)[slot];
                depth_mm = (*ring.depth_mm)[slot];
            }
            if (std::isfinite(level)) {
                depth_sum += static_cast<float>(std::max(depth_mm, 0));
                cells += 1.0f;
            }
        }
    }
    return cells > 0.0f ? 1.0f - std::min(depth_sum / (cells * kOpenWaterDepthMm), 1.0f) : 0.0f;
}

// Older columns without a depth grid use the first corner against generated terrain.
bool LegacyWaterVisible(const Systems::SHIELD_WorldSystem& world,
                        const Chunk& source,
                        int x,
                        int z,
                        int resolution,
                        float corner) {
    const auto coords = source.get_coords();
    const float side = static_cast<float>(resolution);
    const float wx =
        static_cast<float>(coords.x * CHUNK_SIZE_X) + static_cast<float>(x) * (CHUNK_SIZE_X / side);
    const float wz =
        static_cast<float>(coords.z * CHUNK_SIZE_Z) + static_cast<float>(z) * (CHUNK_SIZE_Z / side);
    return corner - world.GetTerrainHeightAt(wx, wz) > 0.05f;
}

struct StandingWater {
    float level = 0.0f; // surface after the cascade projection
    float owner = 0.0f; // surface that selects the owning vertical chunk
};

// The standing water in one cell of the grid or its ring, if any.
std::optional<StandingWater> StandingWaterAt(const WaterGridView& grid,
                                             const WaterGridView& unprojected,
                                             int x,
                                             int z,
                                             int resolution,
                                             const WaterCellRing& ring) {
    float level = std::numeric_limits<float>::quiet_NaN();
    float owner = level;
    std::int32_t depth_mm = 0;
    if (x >= 0 && x < resolution && z >= 0 && z < resolution) {
        const auto index = static_cast<std::size_t>(z * resolution + x);
        level = grid.water_level_data[index];
        owner = unprojected.water_level_data[index];
        depth_mm = grid.water_depth_mm[index];
    } else if (const auto slot = WaterRingIndex(resolution, x, z);
               slot != kNoWaterRingCell && ring.level != nullptr && ring.depth_mm != nullptr &&
               ring.level->size() == WaterRingCellCount(resolution) &&
               ring.depth_mm->size() == WaterRingCellCount(resolution)) {
        level = owner = (*ring.level)[slot];
        depth_mm = (*ring.depth_mm)[slot];
    }
    if (!std::isfinite(level) || depth_mm <= kMinRenderableWaterDepthMm)
        return std::nullopt;
    return StandingWater{level, owner};
}

// The water a dry bank cell continues: the neighbour whose surface is nearest the
// bank's own ground. A river surface is a sheet of 2 m cells, so without this it
// stops at a cell edge while it still has depth, and the bank reads as torn steps.
// Ground well below the water is a hole or a drop, not a bank, and stays open.
std::optional<StandingWater> BankWaterAt(const WaterGridView& grid,
                                         const WaterGridView& unprojected,
                                         int x,
                                         int z,
                                         int resolution,
                                         const WaterCellRing& ring) {
    constexpr float kBankDropM = 0.25f;
    const auto index = static_cast<std::size_t>(z * resolution + x);
    const float ground = unprojected.water_level_data[index];
    if (!std::isfinite(ground) || unprojected.water_depth_mm[index] > kMinRenderableWaterDepthMm)
        return std::nullopt;
    std::optional<StandingWater> best;
    for (int dz = -1; dz <= 1; ++dz)
        for (int dx = -1; dx <= 1; ++dx) {
            const auto water = StandingWaterAt(grid, unprojected, x + dx, z + dz, resolution, ring);
            if (water && ground >= water->level - kBankDropM &&
                (!best || std::abs(water->level - ground) < std::abs(best->level - ground)))
                best = water;
        }
    return best;
}

// Corner height of a bank quad. A corner shared with standing water takes the exact
// height the wet quad uses there; the outer corners continue the water level.
float BankCornerLevel(const WaterGridView& grid,
                      int corner_x,
                      int corner_z,
                      int resolution,
                      float bank_level,
                      const WaterCellRing& ring) {
    std::optional<float> nearest;
    for (int z = corner_z - 1; z <= corner_z; ++z)
        for (int x = corner_x - 1; x <= corner_x; ++x) {
            const auto water = StandingWaterAt(grid, grid, x, z, resolution, ring);
            if (water &&
                (!nearest || std::abs(water->level - bank_level) < std::abs(*nearest - bank_level)))
                nearest = water->level;
        }
    return nearest ? SampleChunkWaterLevel(grid, corner_x, corner_z, resolution, *nearest, ring)
                   : bank_level;
}

u32 FallbackTransitionMaterial(const Chunk& chunk, TerrainTransitionFace face) {
    for (const VoxelVertex& vertex : chunk.mesh_vertices) {
        if (VertexOnTransitionFace(vertex, face)) {
            return vertex.material_id;
        }
    }
    return static_cast<u32>(MaterialType::Stone);
}

struct FaceSurface {
    float height = 0.0f; // chunk-local
    bool crosses = false;
};

// The highest place where solid ground ends below air in one column of a chunk face.
// A column without one continues the surface of the chunk above or below.
std::optional<FaceSurface>
FaceSurfaceAt(const Chunk& chunk, TerrainTransitionFace face, int major, int step) {
    float above = 0.0f;
    if (!ReadTransitionFaceTerrainDensity(chunk, face, major, CHUNK_SIZE_Y, above))
        return std::nullopt;
    const auto reach = static_cast<float>(step);
    if (above < 0.0f)
        return FaceSurface{static_cast<float>(CHUNK_SIZE_Y) + std::min(-above, reach), false};
    for (int y = CHUNK_SIZE_Y - 1; y >= 0; --y) {
        float below = 0.0f;
        if (!ReadTransitionFaceTerrainDensity(chunk, face, major, y, below))
            return std::nullopt;
        if (below < 0.0f) {
            const float part = -below / (above - below);
            return FaceSurface{static_cast<float>(y) + part, true};
        }
        above = below;
    }
    return FaceSurface{-std::min(above, reach), false};
}

// A face the mesh does not reach still needs its seam closed where the ground passes
// through it. The strip hangs from the ground like an edge skirt does: whole lattice
// cells stood up to a step above the surface as upright slabs.
void AppendFallbackFacePatches(Chunk& chunk,
                               int step,
                               float skirt_depth,
                               TerrainTransitionFace face,
                               TerrainTransitionSkirtStats& stats) {
    constexpr std::size_t kFullLatticeCount =
        static_cast<std::size_t>(CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Y + 1) * (CHUNK_SIZE_Z + 1);
    if (chunk.heightmap_data.empty() && chunk.sdf_data.size() != kFullLatticeCount) {
        return;
    }

    const int sample_step = std::max(1, step);
    // Patch vertices carry the outward face normal for the same reason as
    // edge skirts: idempotency detection and wall-correct lighting.
    const Vec3 face_normal = TransitionFaceNormal(face);
    const u32 material_id = FallbackTransitionMaterial(chunk, face);
    for (int major = 0; major + sample_step <= CHUNK_SIZE_X; major += sample_step) {
        const auto left = FaceSurfaceAt(chunk, face, major, sample_step);
        const auto right = FaceSurfaceAt(chunk, face, major + sample_step, sample_step);
        if (!left || !right || (!left->crosses && !right->crosses)) {
            continue;
        }

        Vec3 a = TransitionFacePosition(face, major, 0);
        Vec3 b = TransitionFacePosition(face, major + sample_step, 0);
        a.y = left->height;
        b.y = right->height;
        const Vec3 drop(0.0f, -skirt_depth, 0.0f);
        const u32 base = static_cast<u32>(chunk.mesh_vertices.size());
        for (const Vec3& position : {a + drop, b + drop, b, a})
            chunk.mesh_vertices.push_back({position, face_normal, material_id});

        // The strip is skirt_depth tall and a step wide, so neither triangle is degenerate.
        const std::size_t index_count_before = chunk.mesh_indices.size();
        AppendOrientedTriangle(
            chunk.mesh_indices, chunk.mesh_vertices, base, base + 1u, base + 2u, face_normal);
        AppendOrientedTriangle(
            chunk.mesh_indices, chunk.mesh_vertices, base, base + 2u, base + 3u, face_normal);
        const std::size_t added = chunk.mesh_indices.size() - index_count_before;
        ++stats.boundary_edges;
        stats.vertices_added += 4u;
        stats.indices_added += added;
        stats.triangles_added += added / 3u;
    }
}

void GenerateCoarseHeightfieldTerrain(const Systems::SHIELD_WorldSystem& world_system,
                                      Chunk& chunk,
                                      int sample_step,
                                      const std::chrono::steady_clock::time_point& build_start) {
    const IVec3 chunk_base_pos =
        chunk.get_coords() * IVec3(CHUNK_SIZE_X, CHUNK_SIZE_Y, CHUNK_SIZE_Z);
    const int cells_x = CHUNK_SIZE_X / sample_step;
    const int cells_z = CHUNK_SIZE_Z / sample_step;
    const int vertices_x = cells_x + 1;
    const int vertices_z = cells_z + 1;

    std::vector<VoxelVertex> vertices;
    std::vector<u32> indices;
    vertices.reserve(static_cast<std::size_t>(vertices_x * vertices_z));
    indices.reserve(static_cast<std::size_t>(cells_x * cells_z * 6));

    // when the chunk already carries its surface-band
    // heightmap (generated by GenerateChunkData for this same step) AND the
    // world has no rivers, the per-vertex height is BYTE-IDENTICAL to
    // GetTerrainHeightAtCoarse - the coarse grid points (local = g*step) are
    // exactly the heightmap lattice, and for !rivers_enabled the coarse
    // carve anti-alias is a no-op (GetTerrainHeightAtCoarse just forwards to
    // GetTerrainHeightAt, whose bytes the heightmap already holds, proven by
    // the batch-vs-scalar parity gtest). Reading the cached heightmap then
    // skips one full per-column shaped-noise re-evaluation per vertex (the
    // dominant meshing cost on shaped presets). River worlds and chunks with
    // no heightmap keep the analytic coarse sampler unchanged.
    const int hm_size_x = CHUNK_SIZE_X + 1;
    const bool use_cached_heightmap =
        !world_system.get_params().rivers_enabled &&
        chunk.heightmap_data.size() ==
            static_cast<std::size_t>(hm_size_x) * static_cast<std::size_t>(CHUNK_SIZE_Z + 1);

    for (int gz = 0; gz < vertices_z; ++gz) {
        const int local_z = std::min(CHUNK_SIZE_Z, gz * sample_step);
        const float world_z = static_cast<float>(chunk_base_pos.z + local_z);
        for (int gx = 0; gx < vertices_x; ++gx) {
            const int local_x = std::min(CHUNK_SIZE_X, gx * sample_step);
            const float world_x = static_cast<float>(chunk_base_pos.x + local_x);
            // coarse-LOD river-carve anti-alias
            // (matches the far tile sampler) so the live coarse ring does
            // not aliased-notch a narrow channel into a sliver triangle.
            Systems::SHIELD_WorldSystem::ColumnHeights column;
            const float terrain_height =
                use_cached_heightmap
                    ? chunk.heightmap_data[static_cast<std::size_t>(local_x) +
                                           static_cast<std::size_t>(local_z) *
                                               static_cast<std::size_t>(hm_size_x)]
                    : world_system.GetTerrainHeightAtCoarse(world_x, world_z, sample_step, column);
            const float local_y = terrain_height - static_cast<float>(chunk_base_pos.y);
            // on the cached-heightmap (non-river) path
            // the surface height is already known, so classify the skin
            // material WITHOUT a second shaped-height re-evaluation. Returns
            // bytes identical to GetTerrainMaterialAt for a surface vertex
            // (proven equivalent in SurfaceVertexMaterial). The analytic
            // fallback keeps the exact prior call for river / no-heightmap
            // chunks.
            const MaterialType material =
                use_cached_heightmap
                    ? world_system.SurfaceVertexMaterial(world_x, world_z, terrain_height)
                    : GetTerrainMaterialAt(
                          world_system, Vec3(world_x, terrain_height - 0.1f, world_z), &column);
            vertices.push_back(
                {Vec3(static_cast<float>(local_x), local_y, static_cast<float>(local_z)),
                 Vec3(0.0f),
                 static_cast<u32>(material)});
        }
    }

    auto vertex_index = [vertices_x](int gx, int gz) {
        return static_cast<u32>(gz * vertices_x + gx);
    };

    std::size_t cells_visited = 0;
    std::size_t active_cells = 0;
    for (int gz = 0; gz < cells_z; ++gz) {
        for (int gx = 0; gx < cells_x; ++gx) {
            ++cells_visited;
            const u32 i00 = vertex_index(gx, gz);
            const u32 i10 = vertex_index(gx + 1, gz);
            const u32 i01 = vertex_index(gx, gz + 1);
            const u32 i11 = vertex_index(gx + 1, gz + 1);
            const float cell_surface_y = (vertices[i00].position.y + vertices[i10].position.y +
                                          vertices[i01].position.y + vertices[i11].position.y) *
                                         0.25f;

            if (cell_surface_y < 0.0f || cell_surface_y > static_cast<float>(CHUNK_SIZE_Y)) {
                continue;
            }

            indices.push_back(i00);
            indices.push_back(i11);
            indices.push_back(i10);
            indices.push_back(i00);
            indices.push_back(i01);
            indices.push_back(i11);
            ++active_cells;
        }
    }

    for (std::size_t i = 0; i + 2u < indices.size(); i += 3u) {
        VoxelVertex& v0 = vertices[indices[i]];
        VoxelVertex& v1 = vertices[indices[i + 1u]];
        VoxelVertex& v2 = vertices[indices[i + 2u]];
        const Vec3 face_normal = glm::cross(v1.position - v0.position, v2.position - v0.position);
        v0.normal += face_normal;
        v1.normal += face_normal;
        v2.normal += face_normal;
    }

    for (VoxelVertex& vertex : vertices) {
        if (glm::dot(vertex.normal, vertex.normal) > 0.0f) {
            vertex.normal = glm::normalize(vertex.normal);
        } else {
            vertex.normal = Vec3(0.0f, 1.0f, 0.0f);
        }
    }

    // remap is pure index-addressed scratch (never escapes), so it
    // comes from the reset-per-job arena. Value-set to 0xFFFFFFFF, the exact
    // sentinel the prior std::vector(count, -1) used - byte-identical compaction.
    ArenaSpan<u32> remap = ArenaAlloc<u32>(vertices.size(), static_cast<u32>(-1));
    std::vector<VoxelVertex> compact_vertices;
    compact_vertices.reserve(vertices.size());
    for (u32& index : indices) {
        if (remap[index] == static_cast<u32>(-1)) {
            remap[index] = static_cast<u32>(compact_vertices.size());
            compact_vertices.push_back(vertices[index]);
        }
        index = remap[index];
    }

    chunk.mesh_vertices = std::move(compact_vertices);
    chunk.mesh_indices = std::move(indices);
    const auto elapsed_us =
        static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                       std::chrono::steady_clock::now() - build_start)
                                       .count());
    RecordTerrainMeshBuildStats(sample_step,
                                cells_visited,
                                active_cells,
                                chunk.mesh_vertices.size(),
                                chunk.mesh_indices.size(),
                                elapsed_us);
}

} // anonymous namespace

MaterialType TerrainSurfaceMaterialAt(const Systems::SHIELD_WorldSystem& world_system,
                                      float world_x,
                                      float world_z,
                                      float terrain_height) {
    // Identical sampling to GenerateCoarseHeightfieldTerrain: just below the
    // surface so the classifier never lands on Air/Water.
    return GetTerrainMaterialAt(world_system, Vec3(world_x, terrain_height - 0.1f, world_z));
}

FarLodRegionMeshStats GenerateFarLodRegionMesh(const World::FarLodTile& tile,
                                               World::FarLodRegionMesh& out_mesh) {
    FarLodRegionMeshStats stats;
    out_mesh.vertices.clear();
    out_mesh.indices.clear();

    const u32 n = tile.samples_per_side;
    if ((tile.tier != World::FarLodTier::F1 && tile.tier != World::FarLodTier::F2) ||
        n != World::FarLodSamplesPerSide(tile.tier) ||
        tile.height_q.size() != tile.sample_count() ||
        tile.material.size() != tile.sample_count() || tile.flags.size() != tile.sample_count()) {
        return stats;
    }

    const float step = static_cast<float>(World::FarLodSampleStepMeters(tile.tier));
    std::vector<VoxelVertex>& vertices = out_mesh.vertices;
    std::vector<u32>& indices = out_mesh.indices;
    const std::size_t surface_vertex_count = tile.sample_count();
    vertices.reserve(surface_vertex_count + static_cast<std::size_t>(4u * (n - 1u)) * 4u);
    indices.reserve(static_cast<std::size_t>(n - 1u) * (n - 1u) * 6u +
                    static_cast<std::size_t>(4u * (n - 1u)) * 6u);

    // The no-brick path below deliberately remains byte-for-byte the original
    // heightfield mesher. Once a tile carries an SDF brick, the brick's chunk
    // column and a one-column halo are owned by the 3D path so the two meshers
    // never emit the same horizontal cells.
    const bool has_sdf_bricks = !tile.sdf_bricks.empty();
    std::vector<bool> sdf_owned_columns(32u * 32u, false);
    struct SdfSampleKey {
        int x;
        int y;
        int z;

        bool operator==(const SdfSampleKey& other) const {
            return x == other.x && y == other.y && z == other.z;
        }
    };
    struct SdfSampleKeyHash {
        std::size_t operator()(const SdfSampleKey& key) const {
            std::size_t hash = std::hash<int>{}(key.x);
            hash ^= std::hash<int>{}(key.y) + 0x9e3779b9u + (hash << 6u) + (hash >> 2u);
            hash ^= std::hash<int>{}(key.z) + 0x9e3779b9u + (hash << 6u) + (hash >> 2u);
            return hash;
        }
    };
    struct SdfSample {
        float density;
        u8 material;
    };
    std::unordered_map<SdfSampleKey, SdfSample, SdfSampleKeyHash> sdf_samples;
    struct SdfColumnStack {
        bool present = false;
        bool authoritative = false;
        int min_y = 0;
        int max_y = 0;
        int authority_min_y = 0;
        int authority_max_y = 0;
    };
    std::array<SdfColumnStack, 32u * 32u> sdf_column_stacks{};

    if (has_sdf_bricks) {
        const std::size_t brick_samples = World::FarLodSdfBrickSampleCount(tile.tier);
        if (tile.sdf_density_q.size() != tile.sdf_bricks.size() * brick_samples ||
            tile.sdf_material.size() != tile.sdf_bricks.size() * brick_samples) {
            // A malformed authoritative stream must not fall back to a surface
            // reconstruction. Persistence validates this too; this guard keeps
            // direct mesher callers from producing a misleading mesh.
            return stats;
        }

        sdf_samples.reserve(tile.sdf_bricks.size() * brick_samples);
        const int sdf_step = World::FarLodSampleStepMeters(tile.tier);
        bool have_previous_descriptor = false;
        World::FarLodSdfBrickDescriptor previous_descriptor{};
        for (std::size_t brick_index = 0; brick_index < tile.sdf_bricks.size(); ++brick_index) {
            const World::FarLodSdfBrickDescriptor& brick = tile.sdf_bricks[brick_index];
            if (brick.local_chunk_x >= 32u || brick.local_chunk_z >= 32u || brick.reserved != 0u ||
                (brick.source_kind != World::FarLodBrickSourceKind::RegenerableCache &&
                 brick.source_kind != World::FarLodBrickSourceKind::Authoritative) ||
                brick.chunk_y < std::numeric_limits<int>::min() / CHUNK_SIZE_Y ||
                brick.chunk_y > std::numeric_limits<int>::max() / CHUNK_SIZE_Y) {
                return stats;
            }

            if (have_previous_descriptor &&
                (brick.local_chunk_z < previous_descriptor.local_chunk_z ||
                 (brick.local_chunk_z == previous_descriptor.local_chunk_z &&
                  (brick.local_chunk_x < previous_descriptor.local_chunk_x ||
                   (brick.local_chunk_x == previous_descriptor.local_chunk_x &&
                    brick.chunk_y <= previous_descriptor.chunk_y))))) {
                // Descriptor order is part of the payload contract.  Rejecting a
                // duplicate here also prevents a second brick from owning the
                // same half-open cell range.
                return stats;
            }
            previous_descriptor = brick;
            have_previous_descriptor = true;

            const int base_x = static_cast<int>(brick.local_chunk_x) * CHUNK_SIZE_X;
            const int base_y = brick.chunk_y * CHUNK_SIZE_Y;
            const int base_z = static_cast<int>(brick.local_chunk_z) * CHUNK_SIZE_Z;
            SdfColumnStack& stack =
                sdf_column_stacks[static_cast<std::size_t>(brick.local_chunk_x) +
                                  static_cast<std::size_t>(brick.local_chunk_z) * 32u];
            if (!stack.present) {
                stack.present = true;
                stack.authoritative =
                    brick.source_kind == World::FarLodBrickSourceKind::Authoritative;
                stack.min_y = base_y;
                stack.max_y = base_y;
                if (stack.authoritative) {
                    stack.authority_min_y = base_y;
                    stack.authority_max_y = base_y;
                }
            } else {
                // A stack is only complete when every chunk-Y slab is present.
                // The descriptor stream is sorted by (z, x, y), so a gap is
                // unambiguous and cannot safely be filled from a heightfield.
                if (stack.max_y > std::numeric_limits<int>::max() - CHUNK_SIZE_Y ||
                    base_y != stack.max_y + CHUNK_SIZE_Y) {
                    return stats;
                }
                stack.max_y = base_y;
                if (brick.source_kind == World::FarLodBrickSourceKind::Authoritative) {
                    if (!stack.authoritative) {
                        stack.authority_min_y = base_y;
                        stack.authority_max_y = base_y;
                    } else {
                        stack.authority_min_y = std::min(stack.authority_min_y, base_y);
                        stack.authority_max_y = std::max(stack.authority_max_y, base_y);
                    }
                    stack.authoritative = true;
                }
            }

            const std::size_t payload_base = brick_index * brick_samples;
            Core::Crc32Accumulator payload_crc;
            payload_crc.Update(tile.sdf_density_q.data() + payload_base,
                               brick_samples * sizeof(i16));
            payload_crc.Update(tile.sdf_material.data() + payload_base, brick_samples);
            if (brick.payload_crc32 != payload_crc.Value()) {
                return stats;
            }
            const u32 side = World::FarLodSdfBrickSamplesPerSide(tile.tier);
            for (u32 local_z = 0; local_z < side; ++local_z) {
                for (u32 local_y = 0; local_y < side; ++local_y) {
                    for (u32 local_x = 0; local_x < side; ++local_x) {
                        const std::size_t sample_index =
                            payload_base + static_cast<std::size_t>(local_x) +
                            static_cast<std::size_t>(local_y) * side +
                            static_cast<std::size_t>(local_z) * side * side;
                        const i16 density_q = tile.sdf_density_q[sample_index];
                        if (density_q == World::kFarLodSdfInvalid) {
                            return stats;
                        }
                        const SdfSampleKey key{base_x + static_cast<int>(local_x) * sdf_step,
                                               base_y + static_cast<int>(local_y) * sdf_step,
                                               base_z + static_cast<int>(local_z) * sdf_step};
                        const SdfSample sample{World::DequantizeFarLodSdf(density_q),
                                               tile.sdf_material[sample_index]};
                        const auto [it, inserted] = sdf_samples.emplace(key, sample);
                        if (!inserted && (it->second.density != sample.density ||
                                          it->second.material != sample.material)) {
                            // Shared brick faces are a single world-aligned
                            // lattice. Unequal duplicates are corrupt authority,
                            // never an invitation to choose one side.
                            return stats;
                        }
                    }
                }
            }
        }

        bool have_authoritative_column = false;
        for (int column_z = 0; column_z < 32; ++column_z) {
            for (int column_x = 0; column_x < 32; ++column_x) {
                const SdfColumnStack& source =
                    sdf_column_stacks[static_cast<std::size_t>(column_x) +
                                      static_cast<std::size_t>(column_z) * 32u];
                if (!source.authoritative) {
                    continue;
                }
                have_authoritative_column = true;

                // A real SDF column is surrounded by already-reduced analytic
                // bricks.  We never manufacture that halo in this mesher: every
                // one of its stacks must be present and cover the same vertical
                // interval before it can take ownership from the heightfield.
                if (column_x == 0 || column_x == 31 || column_z == 0 || column_z == 31) {
                    return stats;
                }
                int required_min_chunk_y = source.authority_min_y / CHUNK_SIZE_Y - 1;
                int required_max_chunk_y = source.authority_max_y / CHUNK_SIZE_Y + 1;
                for (int halo_z = column_z - 1; halo_z <= column_z + 1; ++halo_z) {
                    for (int halo_x = column_x - 1; halo_x <= column_x + 1; ++halo_x) {
                        const int base_x = halo_x * CHUNK_SIZE_X;
                        const int base_z = halo_z * CHUNK_SIZE_Z;
                        for (int local_z = 0; local_z <= CHUNK_SIZE_Z; local_z += sdf_step) {
                            for (int local_x = 0; local_x <= CHUNK_SIZE_X; local_x += sdf_step) {
                                const std::size_t sample_x =
                                    static_cast<std::size_t>((base_x + local_x) / sdf_step);
                                const std::size_t sample_z =
                                    static_cast<std::size_t>((base_z + local_z) / sdf_step);
                                const float height = World::DequantizeFarLodHeight(
                                    tile.height_q[sample_x + sample_z * n]);
                                const int surface_chunk_y = static_cast<int>(
                                    std::floor(height / static_cast<float>(CHUNK_SIZE_Y)));
                                required_min_chunk_y =
                                    std::min(required_min_chunk_y, surface_chunk_y - 1);
                                required_max_chunk_y =
                                    std::max(required_max_chunk_y, surface_chunk_y + 1);
                            }
                        }
                    }
                }
                const int required_min_y = required_min_chunk_y * CHUNK_SIZE_Y;
                const int required_max_y = required_max_chunk_y * CHUNK_SIZE_Y;
                for (int halo_z = column_z - 1; halo_z <= column_z + 1; ++halo_z) {
                    for (int halo_x = column_x - 1; halo_x <= column_x + 1; ++halo_x) {
                        const SdfColumnStack& halo =
                            sdf_column_stacks[static_cast<std::size_t>(halo_x) +
                                              static_cast<std::size_t>(halo_z) * 32u];
                        if (!halo.present || halo.min_y > required_min_y ||
                            halo.max_y < required_max_y) {
                            return stats;
                        }
                        sdf_owned_columns[static_cast<std::size_t>(halo_x) +
                                          static_cast<std::size_t>(halo_z) * 32u] = true;
                    }
                }
            }
        }
        if (!have_authoritative_column) {
            return stats;
        }
    }

    const int sample_step_i = World::FarLodSampleStepMeters(tile.tier);
    const auto sdf_owned_cell = [&](u32 sample_x, u32 sample_z) {
        if (!has_sdf_bricks) {
            return false;
        }
        const std::size_t column_x =
            (static_cast<std::size_t>(sample_x) * static_cast<std::size_t>(sample_step_i)) /
            CHUNK_SIZE_X;
        const std::size_t column_z =
            (static_cast<std::size_t>(sample_z) * static_cast<std::size_t>(sample_step_i)) /
            CHUNK_SIZE_Z;
        return column_x < 32u && column_z < 32u && sdf_owned_columns[column_x + column_z * 32u];
    };

    // Surface lattice: region-local X/Z, absolute (dequantized) world Y.
    std::size_t sample_index = 0;
    for (u32 z = 0; z < n; ++z) {
        for (u32 x = 0; x < n; ++x, ++sample_index) {
            vertices.push_back({Vec3(static_cast<float>(x) * step,
                                     World::DequantizeFarLodHeight(tile.height_q[sample_index]),
                                     static_cast<float>(z) * step),
                                Vec3(0.0f),
                                static_cast<u32>(tile.material[sample_index])});
        }
    }

    const auto vertex_index = [n](u32 x, u32 z) {
        return z * n + x;
    };

    // Whole-tile heightfield: every cell is emitted (a region tile owns its
    // full vertical extent - no chunk-Y ownership test, no ownership holes).
    for (u32 z = 0; z + 1u < n; ++z) {
        for (u32 x = 0; x + 1u < n; ++x) {
            if (sdf_owned_cell(x, z)) {
                continue;
            }
            const u32 i00 = vertex_index(x, z);
            const u32 i10 = vertex_index(x + 1u, z);
            const u32 i01 = vertex_index(x, z + 1u);
            const u32 i11 = vertex_index(x + 1u, z + 1u);
            indices.push_back(i00);
            indices.push_back(i11);
            indices.push_back(i10);
            indices.push_back(i00);
            indices.push_back(i01);
            indices.push_back(i11);
        }
    }

    if (has_sdf_bricks) {
        const IVec3 far_corner_offsets[8] = {
            {0, 0, 0}, {1, 0, 0}, {1, 0, 1}, {0, 0, 1}, {0, 1, 0}, {1, 1, 0}, {1, 1, 1}, {0, 1, 1}};
        const int far_edge_connections[12][2] = {{0, 1},
                                                 {1, 2},
                                                 {2, 3},
                                                 {3, 0},
                                                 {4, 5},
                                                 {5, 6},
                                                 {6, 7},
                                                 {7, 4},
                                                 {0, 4},
                                                 {1, 5},
                                                 {2, 6},
                                                 {3, 7}};
        const auto background_material = [&](const IVec3& position) {
            const std::size_t sample_x = static_cast<std::size_t>(position.x / sample_step_i);
            const std::size_t sample_z = static_cast<std::size_t>(position.z / sample_step_i);
            return tile.material[sample_x + sample_z * n];
        };
        const std::size_t brick_samples = World::FarLodSdfBrickSampleCount(tile.tier);
        const u32 brick_side = World::FarLodSdfBrickSamplesPerSide(tile.tier);

        // Descriptor order is canonical and every brick owns only its half-open
        // local cell range. Missing cells are never reconstructed from heights.
        for (std::size_t brick_index = 0; brick_index < tile.sdf_bricks.size(); ++brick_index) {
            const World::FarLodSdfBrickDescriptor& brick = tile.sdf_bricks[brick_index];
            if (!sdf_owned_columns[static_cast<std::size_t>(brick.local_chunk_x) +
                                   static_cast<std::size_t>(brick.local_chunk_z) * 32u]) {
                continue;
            }
            const int base_x = static_cast<int>(brick.local_chunk_x) * CHUNK_SIZE_X;
            const int base_y = brick.chunk_y * CHUNK_SIZE_Y;
            const int base_z = static_cast<int>(brick.local_chunk_z) * CHUNK_SIZE_Z;
            const std::size_t payload_base = brick_index * brick_samples;
            for (u32 local_z = 0; local_z + 1u < brick_side; ++local_z) {
                for (u32 local_y = 0; local_y + 1u < brick_side; ++local_y) {
                    for (u32 local_x = 0; local_x + 1u < brick_side; ++local_x) {
                        GridCell cell;
                        SdfSample corner_samples[8];
                        int cube_index = 0;
                        for (int corner = 0; corner < 8; ++corner) {
                            const IVec3 local = IVec3(static_cast<int>(local_x),
                                                      static_cast<int>(local_y),
                                                      static_cast<int>(local_z)) +
                                                far_corner_offsets[corner];
                            const std::size_t brick_sample_index =
                                payload_base + static_cast<std::size_t>(local.x) +
                                static_cast<std::size_t>(local.y) * brick_side +
                                static_cast<std::size_t>(local.z) * brick_side * brick_side;
                            corner_samples[corner] = {
                                World::DequantizeFarLodSdf(tile.sdf_density_q[brick_sample_index]),
                                tile.sdf_material[brick_sample_index]};
                            const IVec3 position(base_x + local.x * sample_step_i,
                                                 base_y + local.y * sample_step_i,
                                                 base_z + local.z * sample_step_i);
                            cell.p[corner] = Vec3(position);
                            cell.val[corner] = corner_samples[corner].density;
                            if (cell.val[corner] < 0.0f) {
                                cube_index |= 1 << corner;
                            }
                        }

                        const unsigned int edge_mask = edgeTable[cube_index];
                        if (edge_mask == 0u) {
                            continue;
                        }
                        u32 edge_vertices[12]{};
                        for (int edge = 0; edge < 12; ++edge) {
                            if ((edge_mask & (1u << edge)) == 0u) {
                                continue;
                            }
                            const int corner_a = far_edge_connections[edge][0];
                            const int corner_b = far_edge_connections[edge][1];
                            const int solid_corner =
                                cell.val[corner_a] < 0.0f ? corner_a : corner_b;
                            const u8 authored_material = corner_samples[solid_corner].material;
                            const IVec3 solid_position(static_cast<int>(cell.p[solid_corner].x),
                                                       static_cast<int>(cell.p[solid_corner].y),
                                                       static_cast<int>(cell.p[solid_corner].z));
                            const u8 material = authored_material == 0xffu
                                                    ? background_material(solid_position)
                                                    : authored_material;
                            edge_vertices[edge] = static_cast<u32>(vertices.size());
                            vertices.push_back({VertexInterp(0.0f,
                                                             cell.p[corner_a],
                                                             cell.p[corner_b],
                                                             cell.val[corner_a],
                                                             cell.val[corner_b]),
                                                Vec3(0.0f),
                                                static_cast<u32>(material)});
                        }

                        // Table winding already points from negative density
                        // (solid) to air with this corner order. A cell-average
                        // gradient must not reverse individual surface pieces.
                        const auto& triangle_row = triTable[cube_index];
                        for (int triangle = 0; triangle_row[triangle] != -1; triangle += 3) {
                            u32 i0 = edge_vertices[triangle_row[triangle]];
                            u32 i1 = edge_vertices[triangle_row[triangle + 1]];
                            u32 i2 = edge_vertices[triangle_row[triangle + 2]];
                            const Vec3 face_normal =
                                glm::cross(vertices[i1].position - vertices[i0].position,
                                           vertices[i2].position - vertices[i0].position);
                            if (glm::dot(face_normal, face_normal) <= 1.0e-10f) {
                                continue;
                            }
                            indices.push_back(i0);
                            indices.push_back(i1);
                            indices.push_back(i2);
                        }
                    }
                }
            }
        }
    }

    // Accumulated face normals over the surface lattice (same smoothing the
    // coarse chunk mesher uses).
    for (std::size_t i = 0; i + 2u < indices.size(); i += 3u) {
        VoxelVertex& v0 = vertices[indices[i]];
        VoxelVertex& v1 = vertices[indices[i + 1u]];
        VoxelVertex& v2 = vertices[indices[i + 2u]];
        const Vec3 face_normal = glm::cross(v1.position - v0.position, v2.position - v0.position);
        v0.normal += face_normal;
        v1.normal += face_normal;
        v2.normal += face_normal;
    }
    for (VoxelVertex& vertex : vertices) {
        if (glm::dot(vertex.normal, vertex.normal) > 0.0f) {
            vertex.normal = glm::normalize(vertex.normal);
        } else {
            vertex.normal = Vec3(0.0f, 1.0f, 0.0f);
        }
    }

    // Perimeter skirts dropped one sample-step deep: tile borders share
    // sample positions with the neighboring region (no crack on same-tier
    // boundaries), and the skirt masks the residual mismatch on tier
    // boundaries (F1 vs F2 sample density, live ring vs F1).
    const float drop = World::FarLodSkirtDepthMeters(tile.tier);
    const auto add_skirt_edge = [&](u32 top_a, u32 top_b, const Vec3& outward) {
        // copy the two source vertices BY VALUE.
        // The four push_back calls below can reallocate `vertices`, and the
        // reads of b.position on the 2nd/3rd push (and a.position on the 4th)
        // would otherwise dereference dangling references (UB: garbage skirt
        // vertices, or a crash when the stale storage is reclaimed).
        const VoxelVertex a = vertices[top_a];
        const VoxelVertex b = vertices[top_b];
        const u32 base = static_cast<u32>(vertices.size());
        vertices.push_back({a.position, outward, a.material_id});
        vertices.push_back({b.position, outward, b.material_id});
        vertices.push_back({b.position - Vec3(0.0f, drop, 0.0f), outward, b.material_id});
        vertices.push_back({a.position - Vec3(0.0f, drop, 0.0f), outward, a.material_id});
        const bool first =
            AppendOrientedTriangle(indices, vertices, base, base + 1u, base + 2u, outward);
        const bool second =
            AppendOrientedTriangle(indices, vertices, base, base + 2u, base + 3u, outward);
        if (!first && !second) {
            vertices.pop_back();
            vertices.pop_back();
            vertices.pop_back();
            vertices.pop_back();
            return;
        }
        ++stats.skirt_quads;
    };
    for (u32 x = 0; x + 1u < n; ++x) {
        if (!sdf_owned_cell(x, 0)) {
            add_skirt_edge(vertex_index(x, 0), vertex_index(x + 1u, 0), Vec3(0.0f, 0.0f, -1.0f));
        }
        if (!sdf_owned_cell(x, n - 2u)) {
            add_skirt_edge(
                vertex_index(x, n - 1u), vertex_index(x + 1u, n - 1u), Vec3(0.0f, 0.0f, 1.0f));
        }
    }
    for (u32 z = 0; z + 1u < n; ++z) {
        if (!sdf_owned_cell(0, z)) {
            add_skirt_edge(vertex_index(0, z), vertex_index(0, z + 1u), Vec3(-1.0f, 0.0f, 0.0f));
        }
        if (!sdf_owned_cell(n - 2u, z)) {
            add_skirt_edge(
                vertex_index(n - 1u, z), vertex_index(n - 1u, z + 1u), Vec3(1.0f, 0.0f, 0.0f));
        }
    }

    stats.vertices = vertices.size();
    stats.indices = indices.size();
    stats.triangles = indices.size() / 3u;
    return stats;
}

FarLodRegionMeshStats GenerateFarLodRegionMesh(const World::FarLodTile& tile,
                                               const World::FarLodRegionSdfAssembly& assembly,
                                               World::FarLodRegionMesh& out_mesh) {
    // Preserve the original zero-authority path (including its mesh-byte pin),
    // but only for a genuinely empty assembly bound to this tile. Metadata
    // that claims authority without payload is malformed and must fail closed.
    if (assembly.bricks.empty()) {
        if (assembly.tier != tile.tier || assembly.rx != tile.rx || assembly.rz != tile.rz ||
            assembly.params_hash != tile.params_hash || !assembly.authority_columns.empty() ||
            !assembly.owned_columns.empty() || !assembly.density_q.empty() ||
            !assembly.material.empty()) {
            out_mesh.vertices.clear();
            out_mesh.indices.clear();
            return {};
        }
        return GenerateFarLodRegionMesh(tile, out_mesh);
    }

    FarLodRegionMeshStats stats;
    out_mesh.vertices.clear();
    out_mesh.indices.clear();
    const auto valid_region_coordinate = [](int region) {
        const std::int64_t minimum =
            static_cast<std::int64_t>(region) * World::kFarLodRegionSizeMeters;
        const std::int64_t maximum = minimum + World::kFarLodRegionSizeMeters;
        const std::int64_t min_chunk = static_cast<std::int64_t>(region) * 32 - 1;
        const std::int64_t max_chunk = min_chunk + 33;
        return minimum >= std::numeric_limits<int>::min() &&
               maximum <= std::numeric_limits<int>::max() && min_chunk >= Chunk::kPackedMinXz &&
               max_chunk <= Chunk::kPackedMaxXz;
    };
    const auto valid_chunk_coordinate = [](int chunk, int extent) {
        const std::int64_t minimum = static_cast<std::int64_t>(chunk) * extent;
        const std::int64_t maximum = minimum + extent;
        return minimum >= std::numeric_limits<int>::min() &&
               maximum <= std::numeric_limits<int>::max();
    };
    const u32 n = tile.samples_per_side;
    const int step_i = World::FarLodSampleStepMeters(tile.tier);
    if (assembly.tier != tile.tier || assembly.rx != tile.rx || assembly.rz != tile.rz ||
        assembly.params_hash != tile.params_hash || !valid_region_coordinate(tile.rx) ||
        !valid_region_coordinate(tile.rz) || n != World::FarLodSamplesPerSide(tile.tier) ||
        tile.height_q.size() != tile.sample_count() ||
        tile.material.size() != tile.sample_count() || tile.flags.size() != tile.sample_count())
        return stats;
    const std::size_t count = World::FarLodSdfBrickSampleCount(tile.tier);
    if (assembly.density_q.size() != assembly.bricks.size() * count ||
        assembly.material.size() != assembly.density_q.size())
        return stats;

    const auto fail = [&]() -> FarLodRegionMeshStats {
        out_mesh.vertices.clear();
        out_mesh.indices.clear();
        return {};
    };
    if (!std::is_sorted(assembly.authority_columns.begin(), assembly.authority_columns.end()) ||
        std::adjacent_find(assembly.authority_columns.begin(), assembly.authority_columns.end()) !=
            assembly.authority_columns.end() ||
        !std::is_sorted(assembly.owned_columns.begin(), assembly.owned_columns.end()) ||
        std::adjacent_find(assembly.owned_columns.begin(), assembly.owned_columns.end()) !=
            assembly.owned_columns.end()) {
        return fail();
    }
    const std::set<std::pair<i32, i32>> authority_columns(assembly.authority_columns.begin(),
                                                          assembly.authority_columns.end());
    if (authority_columns.empty())
        return fail();
    std::set<std::pair<i32, i32>> expected_owned;
    for (const auto& [chunk_z, chunk_x] : authority_columns) {
        if (chunk_x < Chunk::kPackedMinXz || chunk_x > Chunk::kPackedMaxXz ||
            chunk_z < Chunk::kPackedMinXz || chunk_z > Chunk::kPackedMaxXz ||
            !valid_chunk_coordinate(chunk_x, CHUNK_SIZE_X) ||
            !valid_chunk_coordinate(chunk_z, CHUNK_SIZE_Z))
            return fail();
        for (int dz = -1; dz <= 1; ++dz) {
            for (int dx = -1; dx <= 1; ++dx) {
                const std::int64_t owned_z = static_cast<std::int64_t>(chunk_z) + dz;
                const std::int64_t owned_x = static_cast<std::int64_t>(chunk_x) + dx;
                if (owned_z < std::numeric_limits<int>::min() ||
                    owned_z > std::numeric_limits<int>::max() ||
                    owned_x < std::numeric_limits<int>::min() ||
                    owned_x > std::numeric_limits<int>::max() || owned_z < Chunk::kPackedMinXz ||
                    owned_z > Chunk::kPackedMaxXz || owned_x < Chunk::kPackedMinXz ||
                    owned_x > Chunk::kPackedMaxXz ||
                    !valid_chunk_coordinate(static_cast<int>(owned_z), CHUNK_SIZE_Z) ||
                    !valid_chunk_coordinate(static_cast<int>(owned_x), CHUNK_SIZE_X))
                    return fail();
                expected_owned.emplace(static_cast<int>(owned_z), static_cast<int>(owned_x));
            }
        }
    }
    const std::set<std::pair<i32, i32>> owned(assembly.owned_columns.begin(),
                                              assembly.owned_columns.end());
    if (owned != expected_owned)
        return fail();
    const auto floor_div = [](int value, int divisor) {
        const int quotient = value / divisor;
        const int remainder = value % divisor;
        return remainder < 0 ? quotient - 1 : quotient;
    };
    struct Sample {
        i16 density;
        u8 material;
    };
    std::map<std::tuple<int, int, int>, Sample> samples;
    const u32 brick_side = World::FarLodSdfBrickSamplesPerSide(tile.tier);
    std::set<std::pair<i32, i32>> seen_authority_columns;
    std::map<std::pair<i32, i32>, std::vector<i32>> stack_levels;
    std::vector<World::FarLodWorldSdfBrickDescriptor> authority_bricks;
    bool have_previous_brick = false;
    std::tuple<i32, i32, i32> previous_brick{};
    for (std::size_t brick_index = 0; brick_index < assembly.bricks.size(); ++brick_index) {
        const auto& brick = assembly.bricks[brick_index];
        if (brick.source_kind != World::FarLodBrickSourceKind::Authoritative &&
            brick.source_kind != World::FarLodBrickSourceKind::RegenerableCache)
            return fail();
        if (brick.chunk_x < Chunk::kPackedMinXz || brick.chunk_x > Chunk::kPackedMaxXz ||
            brick.chunk_y < Chunk::kPackedMinY || brick.chunk_y > Chunk::kPackedMaxY ||
            brick.chunk_z < Chunk::kPackedMinXz || brick.chunk_z > Chunk::kPackedMaxXz ||
            !valid_chunk_coordinate(brick.chunk_x, CHUNK_SIZE_X) ||
            !valid_chunk_coordinate(brick.chunk_y, CHUNK_SIZE_Y) ||
            !valid_chunk_coordinate(brick.chunk_z, CHUNK_SIZE_Z))
            return fail();
        const auto brick_key = std::make_tuple(brick.chunk_z, brick.chunk_x, brick.chunk_y);
        if (have_previous_brick && !(previous_brick < brick_key))
            return fail();
        previous_brick = brick_key;
        have_previous_brick = true;
        stack_levels[{brick.chunk_z, brick.chunk_x}].push_back(brick.chunk_y);
        if (brick.source_kind == World::FarLodBrickSourceKind::Authoritative) {
            seen_authority_columns.emplace(brick.chunk_z, brick.chunk_x);
            authority_bricks.push_back(brick);
        }
        const std::size_t base = brick_index * count;
        Core::Crc32Accumulator crc;
        crc.Update(assembly.density_q.data() + base, count * sizeof(i16));
        crc.Update(assembly.material.data() + base, count);
        if (brick.payload_crc32 != crc.Value())
            return fail();
        for (u32 z = 0; z < brick_side; ++z)
            for (u32 y = 0; y < brick_side; ++y)
                for (u32 x = 0; x < brick_side; ++x) {
                    const std::size_t offset =
                        base + static_cast<std::size_t>(x) +
                        static_cast<std::size_t>(y) * brick_side +
                        static_cast<std::size_t>(z) * brick_side * brick_side;
                    if (assembly.density_q[offset] == World::kFarLodSdfInvalid)
                        return fail();
                    const int world_x = brick.chunk_x * CHUNK_SIZE_X + static_cast<int>(x) * step_i;
                    const int world_y = brick.chunk_y * CHUNK_SIZE_Y + static_cast<int>(y) * step_i;
                    const int world_z = brick.chunk_z * CHUNK_SIZE_Z + static_cast<int>(z) * step_i;
                    const Sample value{assembly.density_q[offset], assembly.material[offset]};
                    const auto key = std::make_tuple(world_x, world_y, world_z);
                    const auto inserted = samples.emplace(key, value);
                    if (!inserted.second && (inserted.first->second.density != value.density ||
                                             inserted.first->second.material != value.material))
                        return fail();
                }
    }
    if (seen_authority_columns != authority_columns)
        return fail();
    for (const auto& column : owned) {
        const auto stack = stack_levels.find(column);
        if (stack == stack_levels.end() || stack->second.empty())
            return fail();
        for (std::size_t i = 1; i < stack->second.size(); ++i) {
            if (static_cast<std::int64_t>(stack->second[i - 1]) + 1 != stack->second[i])
                return fail();
        }
    }
    // Every authoritative brick requires one vertical support brick above and
    // below in its complete 3x3 horizontal influence. Without this invariant
    // an assembly can suppress background cells while providing no canonical
    // corners for the replacement SDF cells.
    for (const auto& authority : authority_bricks) {
        for (int dz = -1; dz <= 1; ++dz) {
            for (int dx = -1; dx <= 1; ++dx) {
                const auto stack = stack_levels.find(
                    {static_cast<int>(static_cast<std::int64_t>(authority.chunk_z) + dz),
                     static_cast<int>(static_cast<std::int64_t>(authority.chunk_x) + dx)});
                if (stack == stack_levels.end())
                    return fail();
                for (int dy = -1; dy <= 1; ++dy) {
                    const std::int64_t required_y =
                        static_cast<std::int64_t>(authority.chunk_y) + dy;
                    if (required_y < std::numeric_limits<int>::min() ||
                        required_y > std::numeric_limits<int>::max() ||
                        !std::binary_search(stack->second.begin(),
                                            stack->second.end(),
                                            static_cast<int>(required_y)))
                        return fail();
                }
            }
        }
    }
    const int min_x = tile.rx * World::kFarLodRegionSizeMeters;
    const int min_z = tile.rz * World::kFarLodRegionSizeMeters;
    const auto owned_cell = [&](u32 x, u32 z) {
        const int wx = min_x + static_cast<int>(x) * step_i,
                  wz = min_z + static_cast<int>(z) * step_i;
        return owned.count({floor_div(wz, CHUNK_SIZE_Z), floor_div(wx, CHUNK_SIZE_X)}) != 0u;
    };

    std::vector<VoxelVertex>& vertices = out_mesh.vertices;
    std::vector<u32>& indices = out_mesh.indices;
    vertices.reserve(tile.sample_count());
    for (u32 z = 0; z < n; ++z)
        for (u32 x = 0; x < n; ++x) {
            const std::size_t index = static_cast<std::size_t>(x) + static_cast<std::size_t>(z) * n;
            vertices.push_back({Vec3(static_cast<float>(x * static_cast<u32>(step_i)),
                                     World::DequantizeFarLodHeight(tile.height_q[index]),
                                     static_cast<float>(z * static_cast<u32>(step_i))),
                                Vec3(0.0f),
                                static_cast<u32>(tile.material[index])});
        }
    const auto vertex_index = [n](u32 x, u32 z) {
        return z * n + x;
    };
    for (u32 z = 0; z + 1 < n; ++z)
        for (u32 x = 0; x + 1 < n; ++x) {
            if (owned_cell(x, z))
                continue;
            const u32 a = vertex_index(x, z), b = vertex_index(x + 1, z),
                      c = vertex_index(x, z + 1), d = vertex_index(x + 1, z + 1);
            indices.insert(indices.end(), {a, d, b, a, c, d});
        }

    const IVec3 corners[8] = {
        {0, 0, 0}, {1, 0, 0}, {1, 0, 1}, {0, 0, 1}, {0, 1, 0}, {1, 1, 0}, {1, 1, 1}, {0, 1, 1}};
    const int edges[12][2] = {{0, 1},
                              {1, 2},
                              {2, 3},
                              {3, 0},
                              {4, 5},
                              {5, 6},
                              {6, 7},
                              {7, 4},
                              {0, 4},
                              {1, 5},
                              {2, 6},
                              {3, 7}};
    for (const auto& brick : assembly.bricks) {
        if (owned.count({brick.chunk_z, brick.chunk_x}) == 0u)
            continue;
        for (u32 z = 0; z + 1 < brick_side; ++z)
            for (u32 y = 0; y + 1 < brick_side; ++y)
                for (u32 x = 0; x + 1 < brick_side; ++x) {
                    const int wx0 = brick.chunk_x * CHUNK_SIZE_X + static_cast<int>(x) * step_i;
                    const int wz0 = brick.chunk_z * CHUNK_SIZE_Z + static_cast<int>(z) * step_i;
                    if (wx0 < min_x || wx0 >= min_x + World::kFarLodRegionSizeMeters ||
                        wz0 < min_z || wz0 >= min_z + World::kFarLodRegionSizeMeters)
                        continue;
                    GridCell cell;
                    Sample values[8];
                    int cube = 0;
                    for (int c = 0; c < 8; ++c) {
                        const int wx = wx0 + corners[c].x * step_i,
                                  wy = brick.chunk_y * CHUNK_SIZE_Y +
                                       (static_cast<int>(y) + corners[c].y) * step_i,
                                  wz = wz0 + corners[c].z * step_i;
                        const auto found = samples.find(std::make_tuple(wx, wy, wz));
                        if (found == samples.end())
                            return fail();
                        values[c] = found->second;
                        cell.p[c] = Vec3(static_cast<float>(wx - min_x),
                                         static_cast<float>(wy),
                                         static_cast<float>(wz - min_z));
                        cell.val[c] = World::DequantizeFarLodSdf(values[c].density);
                        if (cell.val[c] < 0.0f)
                            cube |= 1 << c;
                    }
                    const unsigned int mask = edgeTable[cube];
                    if (mask == 0u)
                        continue;
                    u32 edge_vertices[12]{};
                    for (int edge = 0; edge < 12; ++edge)
                        if ((mask & (1u << edge)) != 0u) {
                            const int a = edges[edge][0], b = edges[edge][1],
                                      solid = cell.val[a] < 0.0f ? a : b;
                            const int local_x = static_cast<int>(cell.p[solid].x) / step_i,
                                      local_z = static_cast<int>(cell.p[solid].z) / step_i;
                            if (local_x < 0 || local_z < 0 || local_x >= static_cast<int>(n) ||
                                local_z >= static_cast<int>(n))
                                return fail();
                            u8 fallback_material =
                                tile.material[static_cast<std::size_t>(local_x) +
                                              static_cast<std::size_t>(local_z) * n];
                            const u8 material = values[solid].material == 0xffu
                                                    ? fallback_material
                                                    : values[solid].material;
                            edge_vertices[edge] = static_cast<u32>(vertices.size());
                            vertices.push_back(
                                {VertexInterp(0.0f, cell.p[a], cell.p[b], cell.val[a], cell.val[b]),
                                 Vec3(0.0f),
                                 static_cast<u32>(material)});
                        }
                    // Preserve the same solid-to-air table winding as live SDFs.
                    for (int t = 0; triTable[cube][t] != -1; t += 3) {
                        u32 a = edge_vertices[triTable[cube][t]],
                            b = edge_vertices[triTable[cube][t + 1]],
                            c = edge_vertices[triTable[cube][t + 2]];
                        const Vec3 normal = glm::cross(vertices[b].position - vertices[a].position,
                                                       vertices[c].position - vertices[a].position);
                        if (glm::dot(normal, normal) <= 1.0e-10f)
                            continue;
                        indices.insert(indices.end(), {a, b, c});
                    }
                }
    }

    const float drop = World::FarLodSkirtDepthMeters(tile.tier);
    const auto skirt = [&](u32 a_index, u32 b_index, const Vec3& out) {
        const VoxelVertex a = vertices[a_index], b = vertices[b_index];
        const u32 base = static_cast<u32>(vertices.size());
        vertices.push_back({a.position, out, a.material_id});
        vertices.push_back({b.position, out, b.material_id});
        vertices.push_back({b.position - Vec3(0.0f, drop, 0.0f), out, b.material_id});
        vertices.push_back({a.position - Vec3(0.0f, drop, 0.0f), out, a.material_id});
        AppendOrientedTriangle(indices, vertices, base, base + 1u, base + 2u, out);
        AppendOrientedTriangle(indices, vertices, base, base + 2u, base + 3u, out);
        ++stats.skirt_quads;
    };
    for (u32 x = 0; x + 1 < n; ++x) {
        if (!owned_cell(x, 0))
            skirt(vertex_index(x, 0), vertex_index(x + 1, 0), Vec3(0, 0, -1));
        if (!owned_cell(x, n - 2))
            skirt(vertex_index(x, n - 1), vertex_index(x + 1, n - 1), Vec3(0, 0, 1));
    }
    for (u32 z = 0; z + 1 < n; ++z) {
        if (!owned_cell(0, z))
            skirt(vertex_index(0, z), vertex_index(0, z + 1), Vec3(-1, 0, 0));
        if (!owned_cell(n - 2, z))
            skirt(vertex_index(n - 1, z), vertex_index(n - 1, z + 1), Vec3(1, 0, 0));
    }
    for (std::size_t i = 0; i + 2 < indices.size(); i += 3) {
        VoxelVertex &a = vertices[indices[i]], &b = vertices[indices[i + 1]],
                    &c = vertices[indices[i + 2]];
        const Vec3 normal = glm::cross(b.position - a.position, c.position - a.position);
        a.normal += normal;
        b.normal += normal;
        c.normal += normal;
    }
    for (VoxelVertex& vertex : vertices)
        vertex.normal = glm::dot(vertex.normal, vertex.normal) > 0.0f
                            ? glm::normalize(vertex.normal)
                            : Vec3(0, 1, 0);
    stats.vertices = vertices.size();
    stats.indices = indices.size();
    stats.triangles = indices.size() / 3u;
    return stats;
}

void ResetTerrainMeshBuildStats() {
    auto& atomic_stats = TerrainMeshBuildStatsStorage();
    atomic_stats.jobs.store(0, std::memory_order_relaxed);
    atomic_stats.step1_jobs.store(0, std::memory_order_relaxed);
    atomic_stats.step2_jobs.store(0, std::memory_order_relaxed);
    atomic_stats.step4_jobs.store(0, std::memory_order_relaxed);
    atomic_stats.cells_visited.store(0, std::memory_order_relaxed);
    atomic_stats.active_cells.store(0, std::memory_order_relaxed);
    atomic_stats.vertices.store(0, std::memory_order_relaxed);
    atomic_stats.indices.store(0, std::memory_order_relaxed);
    atomic_stats.triangles.store(0, std::memory_order_relaxed);
    atomic_stats.elapsed_us.store(0, std::memory_order_relaxed);
}

TerrainMeshBuildStats GetTerrainMeshBuildStats() {
    const auto& atomic_stats = TerrainMeshBuildStatsStorage();
    TerrainMeshBuildStats stats;
    stats.jobs = atomic_stats.jobs.load(std::memory_order_relaxed);
    stats.step1_jobs = atomic_stats.step1_jobs.load(std::memory_order_relaxed);
    stats.step2_jobs = atomic_stats.step2_jobs.load(std::memory_order_relaxed);
    stats.step4_jobs = atomic_stats.step4_jobs.load(std::memory_order_relaxed);
    stats.cells_visited = atomic_stats.cells_visited.load(std::memory_order_relaxed);
    stats.active_cells = atomic_stats.active_cells.load(std::memory_order_relaxed);
    stats.vertices = atomic_stats.vertices.load(std::memory_order_relaxed);
    stats.indices = atomic_stats.indices.load(std::memory_order_relaxed);
    stats.triangles = atomic_stats.triangles.load(std::memory_order_relaxed);
    stats.elapsed_us = atomic_stats.elapsed_us.load(std::memory_order_relaxed);
    return stats;
}

// ===================== TERRAIN MESH GENERATION =====================

void PolygoniseTerrain(const Systems::SHIELD_WorldSystem& world_system,
                       Chunk& chunk,
                       float isolevel,
                       int step) {
    // Direct remeshing of a Ready chunk can remove its final vertex. Streaming
    // scratch chunks are Unloaded and become visible only at owner publication.
    if (chunk.get_state() == ChunkState::Ready) {
        world_system.notify_renderable_chunks_changed();
    }
    const auto build_start = std::chrono::steady_clock::now();
    // reset the per-worker meshing arena at job entry. Covers BOTH the
    // coarse heightfield path (remap) and the unit-step path below (edge cache,
    // world positions, materials, remap). Reset is an offset rewind - negligible
    // vs. the elapsed_us this build is timed against.
    MeshArenaScope mesh_arena_scope;
    const int sample_step = std::max(1, step);

    constexpr std::size_t kFullLatticeCount =
        static_cast<std::size_t>(CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Y + 1) * (CHUNK_SIZE_Z + 1);
    const bool has_full_sdf = chunk.sdf_data.size() == kFullLatticeCount;
    if (!chunk.sdf_data.empty() && !has_full_sdf) {
        // A non-empty partial/oversized field must never silently degrade to
        // the coarse heightfield. The world-system routes this state through
        // full-lattice regeneration; this last-line guard keeps direct callers
        // safe until that happens.
        LUMINUMBRA_CORE_WARN(
            "PolygoniseTerrain: chunk ({},{},{}) sdf_data size {} != full lattice {} — "
            "rejecting (no mesh) instead of falling back to heightfield data",
            chunk.get_coords().x,
            chunk.get_coords().y,
            chunk.get_coords().z,
            chunk.sdf_data.size(),
            kFullLatticeCount);
        chunk.mesh_vertices.clear();
        chunk.mesh_indices.clear();
        return;
    }

    // Coarse chunks with no resident lattice preserve the established analytic
    // heightfield path. Every exact full lattice, including coarse LODs, is
    // polygonised from its authoritative 3D densities below.
    if (!has_full_sdf && sample_step > 1) {
        GenerateCoarseHeightfieldTerrain(world_system, chunk, sample_step, build_start);
        return;
    }

    // A surface needs at least one solid and one air sample. Cell classification
    // below treats val < isolevel as solid and val >= isolevel as air, so this
    // precheck must use the same split: a lattice whose air samples all equal the
    // isolevel (a surface lying exactly on the chunk boundary) still has a surface
    // that only this chunk can emit.
    bool has_solid = false;
    bool has_air = false;
    bool has_non_finite = !std::isfinite(isolevel);

    // Validate the entire fixed-size lattice (at most kFullLatticeCount samples),
    // including samples after the first crossing and those skipped at coarse LODs.
    for (float val : chunk.sdf_data) {
        if (!std::isfinite(val)) {
            has_non_finite = true;
            break;
        }
        if (val < isolevel) {
            has_solid = true;
        } else {
            has_air = true;
        }
    }

    if (has_non_finite || !has_solid || !has_air) {
        // Invalid input or a chunk entirely above or below the surface.
        chunk.mesh_vertices.clear();
        chunk.mesh_indices.clear();
        const auto elapsed_us =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                           std::chrono::steady_clock::now() - build_start)
                                           .count());
        RecordTerrainMeshBuildStats(sample_step, 0, 0, 0, 0, elapsed_us);
        return;
    }

    // Exact full lattices share this one Marching Cubes path at every supported
    // stride. Coarse cells start at 0,step,...,16-step and interpolate from
    // the original float densities, retaining caves and edits representable at
    // that stride.
    std::vector<VoxelVertex> vertices;
    std::vector<u32> indices;
    vertices.reserve(CHUNK_VOLUME / 4);
    indices.reserve(CHUNK_VOLUME);

    const IVec3 chunk_base_pos =
        chunk.get_coords() * IVec3(CHUNK_SIZE_X, CHUNK_SIZE_Y, CHUNK_SIZE_Z);
    constexpr u32 kYStride = CHUNK_SIZE_X + 1;
    constexpr u32 kZStride = (CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Y + 1);
    constexpr u32 kLatticeCount = (CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Y + 1) * (CHUNK_SIZE_Z + 1);

    const IVec3 corner_offsets[8] = {
        {0, 0, 0}, {1, 0, 0}, {1, 0, 1}, {0, 0, 1}, {0, 1, 0}, {1, 1, 0}, {1, 1, 1}, {0, 1, 1}};

    const int edge_connections[12][2] = {{0, 1},
                                         {1, 2},
                                         {2, 3},
                                         {3, 0},
                                         {4, 5},
                                         {5, 6},
                                         {6, 7},
                                         {7, 4},
                                         {0, 4},
                                         {1, 5},
                                         {2, 6},
                                         {3, 7}};

    // Flat per-edge vertex cache replacing the previous unordered_map keyed
    // by corner-index pairs. Every unique cell edge is one of three canonical
    // axis edges (+X, +Y, +Z) anchored at an SDF lattice point, so the cache
    // is lattice_point * 3 + axis: O(1) lookups, no hashing, no node
    // allocations. First-writer-wins semantics are identical to the map
    // because the cell scan order and the per-cell edge order are unchanged.
    constexpr u32 kNoCachedVertex = 0xFFFFFFFFu;
    constexpr u8 kEdgeAnchorCorner[12] = {0u, 1u, 3u, 0u, 4u, 5u, 7u, 4u, 0u, 1u, 2u, 3u};
    constexpr u8 kEdgeAxis[12] = {0u, 2u, 0u, 2u, 0u, 2u, 0u, 2u, 1u, 1u, 1u, 1u};
    // the per-edge vertex cache is the dominant per-job scratch alloc
    // (kLatticeCount*3 u32 ~= 59 KB at 17^3). It is pure scratch (index-addressed,
    // never escapes), so it comes from the reset-per-job arena, value-set to
    // kNoCachedVertex exactly as the prior std::vector(count, kNoCachedVertex) did.
    // The cache stores vertex INDICES into `vertices` (a real std::vector), never
    // pointers, so the arena gives it stable storage with no aliasing hazard.
    ArenaSpan<u32> edge_vertex_cache =
        ArenaAlloc<u32>(static_cast<std::size_t>(kLatticeCount) * 3u, kNoCachedVertex);

    const float* const sdf = chunk.sdf_data.data();

    // per-voxel structure material channel (parallel to sdf, same index
    // formula). Empty for chunks with no authored structure voxels => the stored
    // material is never consulted and PASS 1b stays byte-identical to today.
    const bool has_material = chunk.material_data.size() == chunk.sdf_data.size();
    const u8* const material = has_material ? chunk.material_data.data() : nullptr;
    // Stored override material captured per emitted vertex during PASS 1 (0 = no
    // override; classify analytically). Re-applied after PASS 1b only where != 0.
    std::vector<u8> vertex_material_override;
    if (has_material) {
        vertex_material_override.reserve(CHUNK_VOLUME / 4);
    }

    // --- PASS 1: Generate unique vertices and triangle indices ---
    std::size_t cells_visited = 0;
    std::size_t active_cells = 0;
    for (int z = 0; z < CHUNK_SIZE_Z; z += sample_step) {
        for (int y = 0; y < CHUNK_SIZE_Y; y += sample_step) {
            for (int x = 0; x < CHUNK_SIZE_X; x += sample_step) {
                GridCell gridcell;
                int cube_index = 0;
                u32 corner_lattice_indices[8];
                ++cells_visited;

                for (int i = 0; i < 8; ++i) {
                    const IVec3 lattice_corner = IVec3(x, y, z) + corner_offsets[i] * sample_step;
                    const u32 lattice_index = static_cast<u32>(lattice_corner.x) +
                                              static_cast<u32>(lattice_corner.y) * kYStride +
                                              static_cast<u32>(lattice_corner.z) * kZStride;
                    corner_lattice_indices[i] = lattice_index;
                    gridcell.val[i] = sdf[lattice_index];
                    if (gridcell.val[i] < isolevel) {
                        cube_index |= (1 << i);
                    }
                }

                const unsigned int edge_mask = edgeTable[cube_index];
                if (edge_mask == 0)
                    continue;
                ++active_cells;

                for (int i = 0; i < 8; ++i) {
                    gridcell.p[i] = Vec3(IVec3(x, y, z) + corner_offsets[i] * sample_step);
                }

                u32 vert_indices[12];
                for (int i = 0; i < 12; ++i) {
                    if (edge_mask & (1u << i)) {
                        const u32 cache_slot =
                            corner_lattice_indices[kEdgeAnchorCorner[i]] * 3u + kEdgeAxis[i];
                        u32& cached_index = edge_vertex_cache[cache_slot];
                        if (cached_index != kNoCachedVertex) {
                            vert_indices[i] = cached_index;
                        } else {
                            const int corner_a = edge_connections[i][0];
                            const int corner_b = edge_connections[i][1];
                            Vec3 p1 = gridcell.p[corner_a];
                            Vec3 p2 = gridcell.p[corner_b];
                            f32 v1 = gridcell.val[corner_a];
                            f32 v2 = gridcell.val[corner_b];
                            Vec3 new_pos = VertexInterp(isolevel, p1, p2, v1, v2);

                            // material is classified in a
                            // single SIMD-batched pass after all vertices are
                            // emitted (ClassifyVertexMaterials below) instead of
                            // a per-vertex GetTerrainMaterialAt - byte-identical
                            // result, but the shaped-height + climate noise reads
                            // ride FastNoise's GenPositionArray2D batch path. The
                            // Sentinel material_id is overwritten by that pass.
                            vertices.push_back({new_pos, Vec3(0.0f), 0u});
                            u32 new_idx = static_cast<u32>(vertices.size() - 1);
                            vert_indices[i] = new_idx;
                            cached_index = new_idx;

                            // capture the authored material of this edge's
                            // SOLID corner (val < isolevel). First-writer-wins on
                            // the shared edge cache => stamped per edge exactly
                            // once, fixed scan order => deterministic. 0 = no
                            // authored material (classify analytically in 1b).
                            if (has_material) {
                                const int solid_corner = (v1 < isolevel) ? corner_a : corner_b;
                                vertex_material_override.push_back(
                                    material[corner_lattice_indices[solid_corner]]);
                            }
                        }
                    }
                }

                // The table fixes outward winding per surface component. A
                // cell-centre gradient can point into a smaller component and
                // would turn its triangles into culled holes after an edit.
                const auto& tri_row = triTable[cube_index];
                for (int i = 0; tri_row[i] != -1; i += 3) {
                    u32 i0 = vert_indices[tri_row[i]];
                    u32 i1 = vert_indices[tri_row[i + 1]];
                    u32 i2 = vert_indices[tri_row[i + 2]];

                    if (i0 == i1 || i1 == i2 || i2 == i0) {
                        continue;
                    }

                    const Vec3 face_normal =
                        glm::cross(vertices[i1].position - vertices[i0].position,
                                   vertices[i2].position - vertices[i0].position);

                    if (glm::dot(face_normal, face_normal) <= 1.0e-10f) {
                        continue;
                    }

                    indices.push_back(i0);
                    indices.push_back(i1);
                    indices.push_back(i2);
                }
                // Seed the local analytic gradient onto every vertex this cell emitted (valid
                // edges only; vert_indices is set under the same edge_mask gate above).
                // Shared edge-cache vertices accumulate each adjacent cell's gradient ->
                // smooth cross-cell averaging before PASS 2 adds the face normals.
                for (int e = 0; e < 12; ++e) {
                    if (edge_mask & (1u << e)) {
                        const Vec3 density_gradient =
                            EdgeDensityGradient(gridcell, e, vertices[vert_indices[e]].position);
                        const Vec3 grad_n =
                            (glm::dot(density_gradient, density_gradient) > 1.0e-12f)
                                ? glm::normalize(density_gradient)
                                : Vec3(0.0f);
                        vertices[vert_indices[e]].normal += grad_n;
                    }
                }
            }
        }
    }

    // --- PASS 1b: SIMD-batched material classification.
    // One pass over every emitted vertex world position; ClassifyVertexMaterials
    // returns the exact GetTerrainMaterialAt material per vertex but evaluates
    // the shaped-height/climate noise through FastNoise's batch entry points.
    if (!vertices.empty()) {
        // both scratch arrays are index-filled then consumed in-place
        // (ClassifyVertexMaterials reads positions, writes materials) and never
        // escape, so they are arena-backed. world_positions is overwritten for
        // every element below before use; materials is fully written by the batch
        // classifier. Init values match the prior std::vector default-init.
        ArenaSpan<Vec3> world_positions = ArenaAlloc<Vec3>(vertices.size(), Vec3(0.0f));
        ArenaSpan<u32> materials = ArenaAlloc<u32>(vertices.size(), 0u);
        const Vec3 base = Vec3(chunk_base_pos);
        for (size_t i = 0; i < vertices.size(); ++i) {
            world_positions[i] = base + vertices[i].position;
        }
        world_system.ClassifyVertexMaterials(
            world_positions.data(), world_positions.size(), materials.data());
        for (size_t i = 0; i < vertices.size(); ++i) {
            vertices[i].material_id = materials[i];
        }
        // override the analytic classification with the authored structure
        // material on vertices created on a structure edge-corner (override != 0).
        // Empty material_data => vertex_material_override is empty => no-op =>
        // PASS 1b byte-identical to today.
        if (has_material && vertex_material_override.size() == vertices.size()) {
            for (size_t i = 0; i < vertices.size(); ++i) {
                if (vertex_material_override[i] != 0) {
                    vertices[i].material_id = static_cast<u32>(vertex_material_override[i]);
                }
            }
        }
    }

    // --- PASS 2: Calculate smoothed normals ---
    for (size_t i = 0; i < indices.size(); i += 3) {
        VoxelVertex& v1 = vertices[indices[i]];
        VoxelVertex& v2 = vertices[indices[i + 1]];
        VoxelVertex& v3 = vertices[indices[i + 2]];

        Vec3 face_normal = glm::cross(v2.position - v1.position, v3.position - v1.position);

        v1.normal += face_normal;
        v2.normal += face_normal;
        v3.normal += face_normal;
    }

    // --- PASS 3: Normalize all vertex normals ---
    for (auto& vertex : vertices) {
        if (glm::dot(vertex.normal, vertex.normal) > 0.0f) {
            vertex.normal = glm::normalize(vertex.normal);
        }
    }

    // remap is pure index-addressed scratch (never escapes) -> arena.
    // Value-set to 0xFFFFFFFF, identical to the prior std::vector(count, -1).
    ArenaSpan<u32> remap = ArenaAlloc<u32>(vertices.size(), static_cast<u32>(-1));
    std::vector<VoxelVertex> compact_vertices;
    compact_vertices.reserve(vertices.size());
    for (u32& index : indices) {
        if (remap[index] == static_cast<u32>(-1)) {
            remap[index] = static_cast<u32>(compact_vertices.size());
            compact_vertices.push_back(vertices[index]);
        }
        index = remap[index];
    }

    chunk.mesh_vertices = std::move(compact_vertices);
    chunk.mesh_indices = std::move(indices);
    const auto elapsed_us =
        static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                                       std::chrono::steady_clock::now() - build_start)
                                       .count());
    RecordTerrainMeshBuildStats(sample_step,
                                cells_visited,
                                active_cells,
                                chunk.mesh_vertices.size(),
                                chunk.mesh_indices.size(),
                                elapsed_us);

    // Mesh generation complete
}

TerrainTransitionSkirtStats
AddBoundaryTransitionSkirts(Chunk& chunk, int step, TerrainTransitionFaceMask faces) {
    TerrainTransitionSkirtStats stats;
    if (step <= 1 || faces == kNoTransitionFaces || chunk.mesh_vertices.empty() ||
        chunk.mesh_indices.empty()) {
        return stats;
    }

    TerrainTransitionFaceMask active_faces = faces;
    constexpr TerrainTransitionFace kFaces[] = {
        TransitionFaceMinX,
        TransitionFaceMaxX,
        TransitionFaceMinZ,
        TransitionFaceMaxZ,
    };
    for (const TerrainTransitionFace face : kFaces) {
        if (HasFace(active_faces, face) && ExistingTransitionSkirtOnFace(chunk, face)) {
            active_faces &= ~static_cast<TerrainTransitionFaceMask>(face);
        }
    }
    if (active_faces == kNoTransitionFaces) {
        return stats;
    }

    const float skirt_depth = std::max(0.75f, static_cast<float>(step) * 0.75f);
    const Vec3 drop(0.0f, -skirt_depth, 0.0f);
    const std::size_t original_index_count = chunk.mesh_indices.size();
    std::size_t face_edges_added[4] = {};
    std::unordered_set<u64> visited_edges;
    visited_edges.reserve(original_index_count);

    auto append_edge_skirt = [&](u32 a, u32 b, TerrainTransitionFace face) {
        if (a >= chunk.mesh_vertices.size() || b >= chunk.mesh_vertices.size()) {
            return;
        }
        // copy the two top vertices BY VALUE before
        // any push_back below. They previously aliased chunk.mesh_vertices via
        // reference; the first push_back can reallocate the vector, leaving
        // later reads dereferencing dangling references (UB: garbage skirt
        // vertices, or a crash when the stale storage is reclaimed - observed
        // as an AV in offline skirt scans). Holding values makes the reads
        // reallocation-proof.
        const VoxelVertex top_a = chunk.mesh_vertices[a];
        const VoxelVertex top_b = chunk.mesh_vertices[b];
        if (!EdgeOnTransitionFace(top_a, top_b, face)) {
            return;
        }

        const Vec3 edge = top_b.position - top_a.position;
        const Vec3 area = glm::cross(edge, drop);
        if (glm::dot(area, area) <= 1.0e-10f) {
            return;
        }

        const u64 edge_key = TransitionEdgeKey(a, b, face);
        if (!visited_edges.insert(edge_key).second) {
            return;
        }

        // Stamp dropped vertices with the outward face normal: this is what
        // ExistingTransitionSkirtOnFace keys on for idempotency, and it lights
        // the skirt as the vertical wall it is.
        const Vec3 face_normal = TransitionFaceNormal(face);
        const u32 down_a = static_cast<u32>(chunk.mesh_vertices.size());
        VoxelVertex skirt_a = top_a;
        skirt_a.position += drop;
        skirt_a.normal = face_normal;
        chunk.mesh_vertices.push_back(skirt_a);

        const u32 down_b = static_cast<u32>(chunk.mesh_vertices.size());
        VoxelVertex skirt_b = top_b;
        skirt_b.position += drop;
        skirt_b.normal = face_normal;
        chunk.mesh_vertices.push_back(skirt_b);

        const std::size_t index_count_before = chunk.mesh_indices.size();
        const bool first = AppendOrientedTriangle(
            chunk.mesh_indices, chunk.mesh_vertices, a, b, down_b, face_normal);
        const bool second = AppendOrientedTriangle(
            chunk.mesh_indices, chunk.mesh_vertices, a, down_b, down_a, face_normal);
        if (!first && !second) {
            chunk.mesh_vertices.pop_back();
            chunk.mesh_vertices.pop_back();
            return;
        }

        ++stats.boundary_edges;
        ++face_edges_added[TransitionFaceSlot(face)];
        stats.vertices_added += 2u;
        stats.indices_added += chunk.mesh_indices.size() - index_count_before;
        stats.triangles_added += (first ? 1u : 0u) + (second ? 1u : 0u);
    };

    for (std::size_t i = 0; i + 2u < original_index_count; i += 3u) {
        const u32 i0 = chunk.mesh_indices[i];
        const u32 i1 = chunk.mesh_indices[i + 1u];
        const u32 i2 = chunk.mesh_indices[i + 2u];

        for (const TerrainTransitionFace face : kFaces) {
            if (!HasFace(active_faces, face)) {
                continue;
            }

            append_edge_skirt(i0, i1, face);
            append_edge_skirt(i1, i2, face);
            append_edge_skirt(i2, i0, face);
        }
    }

    for (const TerrainTransitionFace face : kFaces) {
        if (HasFace(active_faces, face) && face_edges_added[TransitionFaceSlot(face)] == 0u) {
            AppendFallbackFacePatches(chunk, step, skirt_depth, face, stats);
        }
    }

    return stats;
}

// ===================== NEW WATER MESH GENERATION =====================

namespace {
// The renderer and the placement snapshot consume the same vertices. Only
// mesh emission partitions a sheet by vertical owner and needs the film data.
template<typename Emit>
void VisitWaterQuads(const Systems::SHIELD_WorldSystem& world_system,
                     const Chunk& chunk,
                     const Chunk& source,
                     int resolution,
                     double lower,
                     double upper,
                     Emit emit) {
    // Depth includes runtime digs that can put a pond below the generated terrain.
    const bool have_depth =
        (source.water_depth_mm.size() ==
         static_cast<std::size_t>(resolution) * static_cast<std::size_t>(resolution));

    // Direct meshing reads the adjacent columns now; scratch meshing was handed the
    // ring captured on the owner thread with its other inputs.
    std::vector<float> direct_ring_level;
    std::vector<std::int32_t> direct_ring_depth_mm;
    if (!chunk.water_mesh_inputs_captured) {
        world_system.capture_water_mesh_ring(
            chunk, resolution, direct_ring_level, direct_ring_depth_mm);
    }
    WaterCellRing ring =
        chunk.water_mesh_inputs_captured
            ? WaterCellRing{&chunk.water_mesh_ring_level, &chunk.water_mesh_ring_depth_mm}
            : WaterCellRing{&direct_ring_level, &direct_ring_depth_mm};

    const float cell_width_x = static_cast<float>(CHUNK_SIZE_X) / static_cast<float>(resolution);
    const float cell_width_z = static_cast<float>(CHUNK_SIZE_Z) / static_cast<float>(resolution);

    WaterGridView water_source{source.water_level_data, source.water_depth_mm};
    const WaterGridView unprojected = water_source;
    // Still ponds keep their level rim; only river sheets run out across a bank.
    const bool draw_banks = have_depth && world_system.get_params().rivers_enabled;
    CascadeGrid projected;
    ProjectWaterGrid(world_system, source, resolution, water_source, ring, projected);

    const auto add_quad =
        [&](int x, int z, float water_h00, float water_h10, float water_h01, float water_h11) {
            const auto point = [&](int cx, int cz, float level) {
                Vec3 position{static_cast<float>(cx) * cell_width_x,
                              level,
                              static_cast<float>(cz) * cell_width_z};
                if (have_depth) {
                    const Vec3 pitch(cell_width_x, 0, cell_width_z);
                    position += ShorelineOffset(water_source, cx, cz, resolution, pitch);
                }
                return position;
            };
            const WaterSurface::Quad quad{point(x, z, water_h00),
                                          point(x, z + 1, water_h01),
                                          point(x + 1, z + 1, water_h11),
                                          point(x + 1, z, water_h10)};
            emit(x, z, quad, [&](int cx, int cz) {
                return have_depth ? WaterFilmAtCorner(water_source, cx, cz, resolution, ring)
                                  : 0.0f;
            });
        };

    for (int z = 0; z < resolution; ++z) {
        for (int x = 0; x < resolution; ++x) {
            const auto cell_index =
                static_cast<std::size_t>(z) * static_cast<std::size_t>(resolution) +
                static_cast<std::size_t>(x);
            const auto standing =
                have_depth ? StandingWaterAt(water_source, unprojected, x, z, resolution, ring)
                           : std::nullopt;
            if (have_depth && !standing) {
                if (!draw_banks)
                    continue;
                const auto bank = BankWaterAt(water_source, unprojected, x, z, resolution, ring);
                if (bank && bank->owner >= lower && bank->owner < upper) {
                    const auto corner = [&](int corner_x, int corner_z) {
                        return BankCornerLevel(
                            water_source, corner_x, corner_z, resolution, bank->level, ring);
                    };
                    add_quad(x,
                             z,
                             corner(x, z),
                             corner(x + 1, z),
                             corner(x, z + 1),
                             corner(x + 1, z + 1));
                }
                continue;
            }
            // Retain the original column owner even where a cascade crosses a Y seam.
            const float surface = water_source.water_level_data[cell_index];
            if (!std::isfinite(surface) || source.water_level_data[cell_index] < lower ||
                source.water_level_data[cell_index] >= upper) {
                continue;
            }
            // Get the water surface heights at the four corners of this water grid cell
            float water_h00 = SampleChunkWaterLevel(water_source, x, z, resolution, surface, ring);
            float water_h10 =
                SampleChunkWaterLevel(water_source, x + 1, z, resolution, surface, ring);
            float water_h01 =
                SampleChunkWaterLevel(water_source, x, z + 1, resolution, surface, ring);
            float water_h11 =
                SampleChunkWaterLevel(water_source, x + 1, z + 1, resolution, surface, ring);

            if (!std::isfinite(water_h00) || !std::isfinite(water_h10) ||
                !std::isfinite(water_h01) || !std::isfinite(water_h11)) {
                continue;
            }

            // Render a quad where this cell holds standing water (edit-aware depth). Fall back to
            // the legacy worldgen-height test only if the depth array is unavailable.
            const bool renderable =
                standing || LegacyWaterVisible(world_system, source, x, z, resolution, water_h00);
            if (renderable) {
                add_quad(x, z, water_h00, water_h10, water_h01, water_h11);
            }
        }
    }
}

} // namespace

WaterSurface CaptureWaterSurface(const Systems::SHIELD_WorldSystem& world, const Chunk& source) {
    const int side = source.current_water_resolution.load(std::memory_order_acquire);
    if (side > 32 || !HasCompleteWaterGrid(source, side))
        return {};
    WaterSurface sheet;
    const auto capture = [&](int x, int z, const WaterSurface::Quad& quad, const auto&) {
        // Sea level is implicit in the placement mask.
        const float highest = std::max({quad[0].y, quad[1].y, quad[2].y, quad[3].y});
        if (highest <= SEA_LEVEL)
            return;
        sheet.maximum = std::max(sheet.maximum, highest);
        if (sheet.quads.empty()) {
            sheet.side = side;
            const WaterSurface::Quad empty{Vec3(0), Vec3(0), Vec3(0), Vec3(0)};
            sheet.quads.resize(static_cast<std::size_t>(side * side), empty);
        }
        sheet.quads[static_cast<std::size_t>(z * side + x)] = quad;
    };
    constexpr double infinity = std::numeric_limits<double>::infinity();
    VisitWaterQuads(world, source, source, side, -infinity, infinity, capture);
    return sheet;
}

float WaterSurface::at(float u, float v) const {
    if (side < 2 || side > 32 || quads.size() != static_cast<std::size_t>(side * side) ||
        !(u >= 0 && u <= 1 && v >= 0 && v <= 1))
        return SEA_LEVEL;
    // A displaced corner can move a triangle into a neighbouring cell. Search
    // at most two cells per axis and take the higher face on a shared edge.
    const auto cell = [this](float t, float offset) {
        return std::clamp(static_cast<int>(t * static_cast<float>(side) + offset), 0, side - 1);
    };
    constexpr float reach = kShorelineShift + 1e-5f; // Include the displaced edge itself.
    const int first_x = cell(u, -reach);
    const int last_x = cell(u, reach);
    const int last_z = cell(v, reach);
    float level = SEA_LEVEL;
    for (int z = cell(v, -reach); z <= last_z; ++z) {
        for (int x = first_x; x <= last_x; ++x) {
            const auto& q = quads[static_cast<std::size_t>(z * side + x)];
            if (q[0] == q[2])
                continue; // Dry cell.
            for (std::size_t i = 0; i < indices.size(); i += 3) {
                const auto& a = q[indices[i]];
                const Vec3 ab = q[indices[i + 1]] - a;
                const Vec3 ac = q[indices[i + 2]] - a;
                const float det = ab.x * ac.z - ab.z * ac.x;
                if (det == 0)
                    continue;
                const float dx = u * CHUNK_SIZE_X - a.x;
                const float dz = v * CHUNK_SIZE_Z - a.z;
                const float inverse = 1.f / det;
                const float b = (dx * ac.z - dz * ac.x) * inverse;
                const float c = (ab.x * dz - ab.z * dx) * inverse;
                if (b >= -1e-6f && c >= -1e-6f && b + c <= 1.000001f)
                    level = std::max(level, a.y + b * ab.y + c * ac.y);
            }
        }
    }
    return level;
}

void GenerateWaterMesh(const Systems::WaterSystem& water_system,
                       const Systems::SHIELD_WorldSystem& world_system,
                       Chunk& chunk) {
    (void)water_system;
    // Direct water remeshing can change selection without a Ready state transition, so
    // notify only when published water presence flips. Worker scratch chunks stay
    // Unloaded until owner-thread publication.
    const auto has_water = [&chunk] {
        return !chunk.water_mesh_vertices.empty() && !chunk.water_mesh_indices.empty();
    };
    const bool had_water = has_water();
    const auto notify_if_presence_changed = [&] {
        if (chunk.get_state() == ChunkState::Ready && has_water() != had_water) {
            world_system.notify_renderable_chunks_changed();
        }
    };
    // Scratch inputs were captured on the owner thread; workers never consult
    // the mutable residency index. Direct meshing uses the same column source.
    const auto& source =
        chunk.water_mesh_inputs_captured ? chunk : world_system.column_water_mesh_source(chunk);
    const int resolution = source.current_water_resolution.load(std::memory_order_acquire);
    // Supported water detail levels bound each mesh to 32*32 quads.
    if (resolution <= 1 || resolution > 32 || !HasCompleteWaterGrid(source, resolution)) {
        chunk.water_mesh_vertices.clear();
        chunk.water_mesh_indices.clear();
        chunk.water_mesh_generated.store(false, std::memory_order_release);
        notify_if_presence_changed();
        return;
    }

    // Resolution is validated before multiplication/allocation: at most 32*32
    // quads, four vertices and six indices per quad.
    const auto cells = static_cast<std::size_t>(resolution) * static_cast<std::size_t>(resolution);
    std::vector<VoxelVertex> water_vertices;
    std::vector<u32> water_indices;
    water_vertices.reserve(cells * 4u);
    water_indices.reserve(cells * 6u);

    const float base_y = static_cast<float>(chunk.get_coords().y * CHUNK_SIZE_Y);
    const auto emit = [&](int x, int z, const WaterSurface::Quad& quad, const auto& film) {
        const auto base = static_cast<u32>(water_vertices.size());
        const auto vertex = [&](Vec3 point, float thin) {
            point.y -= base_y;
            water_vertices.push_back({point, {thin, 1, 0}, static_cast<u32>(MaterialType::Water)});
        };
        vertex(quad[0], film(x, z));
        vertex(quad[1], film(x, z + 1));
        vertex(quad[2], film(x + 1, z + 1));
        vertex(quad[3], film(x + 1, z));
        for (const auto index : WaterSurface::indices)
            water_indices.push_back(base + index);
    };
    VisitWaterQuads(world_system,
                    chunk,
                    source,
                    resolution,
                    chunk.water_mesh_min_y,
                    chunk.water_mesh_max_y,
                    emit);

    chunk.water_mesh_vertices = std::move(water_vertices);
    chunk.water_mesh_indices = std::move(water_indices);
    chunk.water_mesh_generated.store(true, std::memory_order_release);
    notify_if_presence_changed();
}

} // namespace World::MarchingCubes
} // namespace Luminumbra
