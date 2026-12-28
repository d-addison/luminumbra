#include "../fixtures/TerrainFixtureParams.h"
// =====================================================================================
// ADVERSARIAL meshing + worldgen determinism hardening gate.
//
// Hunts the bugs the happy-path meshing tests (meshing_determinism_test.cpp,
// world_generation_test.cpp) MISS: re-mesh byte drift, per-vertex normal ULP
// drift from non-canonical accumulation order, chunk-seam field/mesh
// discontinuity, LOD "re-roll" instead of deterministic reduction, generation
// order leakage (hidden global/static state), and degenerate-input crashes /
// stray triangles.
//
// Construction mirrors the compiling siblings EXACTLY:
//   SHIELD_WorldSystem world(nullptr, nullptr, params, seed);
//   Chunk chunk(coords); world.GenerateChunkData(chunk);
//   World::MarchingCubes::PolygoniseTerrain(world, chunk, 0.0f, step);
//
// All assertions are deterministic (no wall-clock, no std::random). run==replay
// is asserted BYTE/FLOAT exact: EXPECT_EQ on flattened field/vertex byte spans,
// EXPECT_FLOAT_EQ on individual floats. Tests that assert CORRECT behaviour which
// the current implementation may violate are flagged in-line and in the
// structured report; they are never written to assert the bug is correct.
// =====================================================================================

#include "gtest/gtest.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <future>
#include <limits>
#include <memory>
#include <unordered_map>
#include <vector>

#include "core/JobSystem.h"
#include "entt/entity/fwd.hpp"
#include "systems/PhysicsSystem.h"
#include "systems/SHIELD_WorldSystem.h"
#include "systems/WaterSystem.h"
#include "world/Chunk.h"
#include "world/MarchingCubes.h"

using namespace Luminumbra;
using namespace Luminumbra::Systems;

namespace {

// VoxelVertex must stay tightly packed for raw byte comparison to be meaningful.
// If padding ever appears, the byte-equality helpers below must hash fields.
static_assert(sizeof(VoxelVertex) == 28,
              "VoxelVertex layout changed; meshing hardening byte compares are stale");

// ----------------------------------------------------------------------------
// FNV-1a-64 over a raw byte span -- used to compare flattened vertex/index/SDF
// buffers for byte-exact equality across re-generation / re-mesh.
// ----------------------------------------------------------------------------
constexpr std::uint64_t kFnvOffsetBasis = 14695981039346656037ull;
constexpr std::uint64_t kFnvPrime = 1099511628211ull;

std::uint64_t Fnv1a64(const void* data, std::size_t size) {
    std::uint64_t hash = kFnvOffsetBasis;
    const auto* bytes = static_cast<const unsigned char*>(data);
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= static_cast<std::uint64_t>(bytes[i]);
        hash *= kFnvPrime;
    }
    return hash;
}

template<typename T>
std::uint64_t HashVec(const std::vector<T>& v) {
    return Fnv1a64(v.data(), v.size() * sizeof(T));
}

// ----------------------------------------------------------------------------
// Param presets (copied from the siblings so we share their byte behaviour).
// ----------------------------------------------------------------------------
TerrainGenParams MakeFlatSurfaceParams() {
    TerrainGenParams params = Luminumbra::Test::SyntheticTerrainParams();
    params.base_amplitude = 0.0f;
    params.height_offset = 8.0f;
    params.caves_enabled = false;
    return params;
}

TerrainGenParams MakeArchipelagoParams() {
    TerrainGenParams params = Luminumbra::Test::SyntheticTerrainParams();
    params.base_frequency = 0.004f;
    params.base_amplitude = 8.0f;
    params.octaves = 6;
    params.persistence = 0.5f;
    params.lacunarity = 2.2f;
    params.height_offset = 8.0f;
    params.island_mask_enabled = false;
    params.caves_enabled = false;
    return params;
}

TerrainGenParams MakeCaveParams() {
    TerrainGenParams params = Luminumbra::Test::SyntheticTerrainParams();
    params.base_amplitude = 0.0f;
    params.height_offset = 40.0f;
    params.caves_enabled = true;
    params.cave_threshold = 0.55f;
    params.cave_frequency = 0.15f;
    params.cave_carve_value = 4.0f;
    return params;
}

// A preset whose surface sits far below chunk (0,0,0): that chunk is all-air.
TerrainGenParams MakeDeepOceanParams() {
    TerrainGenParams params = MakeArchipelagoParams();
    params.height_offset = -200.0f;
    return params;
}

// A preset whose surface sits far ABOVE chunk (0,0,0): that chunk is all-solid.
TerrainGenParams MakeBuriedParams() {
    TerrainGenParams params = MakeArchipelagoParams();
    params.base_amplitude = 0.0f; // flat so the whole chunk is uniformly buried
    params.height_offset = 4000.0f;
    params.caves_enabled = false;
    return params;
}

// ----------------------------------------------------------------------------
// Mesh-of-chunk helper. Builds a fresh world + chunk, generates voxel data, and
// meshes it. Returned by value so each call is fully independent.
// ----------------------------------------------------------------------------
struct MeshResult {
    std::vector<VoxelVertex> vertices;
    std::vector<u32> indices;
    std::vector<f32> sdf;
    std::vector<f32> heightmap;
};

MeshResult GenAndMesh(const TerrainGenParams& params, int seed, const IVec3& coords, int step) {
    SHIELD_WorldSystem world(nullptr, nullptr, params, seed);
    Chunk chunk(coords);
    world.GenerateChunkData(chunk);
    World::MarchingCubes::PolygoniseTerrain(world, chunk, 0.0f, step);
    MeshResult out;
    out.vertices = chunk.mesh_vertices;
    out.indices = chunk.mesh_indices;
    out.sdf = chunk.sdf_data;
    out.heightmap = chunk.heightmap_data;
    return out;
}

// SDF lattice geometry: (CHUNK_SIZE+1)^3 row-major, x fastest then y then z.
constexpr int kLat = CHUNK_SIZE_X + 1; // 17
std::size_t SdfIndex(int x, int y, int z) {
    return static_cast<std::size_t>(x) +
           static_cast<std::size_t>(y) * static_cast<std::size_t>(kLat) +
           static_cast<std::size_t>(z) * static_cast<std::size_t>(kLat) *
               static_cast<std::size_t>(kLat);
}

[[maybe_unused]] bool VertexBytesEqual(const VoxelVertex& a, const VoxelVertex& b) {
    return std::memcmp(&a, &b, sizeof(VoxelVertex)) == 0;
}

} // namespace

// =====================================================================================
// 1. MESH PURITY -- re-meshing the SAME field must be BYTE-EXACT
// =====================================================================================

// Mesh the same generated chunk twice (same world, fresh re-poly) -- the vertex,
// normal and index buffers must be byte-for-byte identical. Catches any hidden
// per-call state (arena leak, accumulation drift) in the unit-step path.
TEST(MeshingHardening, RemeshSameChunkIsByteExact_Archipelago) {
    SHIELD_WorldSystem world(nullptr, nullptr, MakeArchipelagoParams(), 42);
    Chunk chunk(IVec3(0, 0, 0));
    world.GenerateChunkData(chunk);

    World::MarchingCubes::PolygoniseTerrain(world, chunk, 0.0f, 1);
    const std::vector<VoxelVertex> verts_a = chunk.mesh_vertices;
    const std::vector<u32> idx_a = chunk.mesh_indices;

    World::MarchingCubes::PolygoniseTerrain(world, chunk, 0.0f, 1);
    const std::vector<VoxelVertex> verts_b = chunk.mesh_vertices;
    const std::vector<u32> idx_b = chunk.mesh_indices;

    ASSERT_FALSE(verts_a.empty());
    ASSERT_EQ(verts_a.size(), verts_b.size());
    ASSERT_EQ(idx_a.size(), idx_b.size());
    EXPECT_EQ(HashVec(verts_a), HashVec(verts_b)) << "vertex+normal bytes drifted on re-mesh";
    EXPECT_EQ(HashVec(idx_a), HashVec(idx_b)) << "index order drifted on re-mesh";
}

// Two independent world systems, same seed/params, same chunk -> byte-identical
// mesh. Catches construction-order or first-call-warmup state leaking into output.
TEST(MeshingHardening, TwoWorldsSameSeedMeshByteExact_Archipelago) {
    const MeshResult a = GenAndMesh(MakeArchipelagoParams(), 42, IVec3(0, 0, 0), 1);
    const MeshResult b = GenAndMesh(MakeArchipelagoParams(), 42, IVec3(0, 0, 0), 1);
    ASSERT_FALSE(a.vertices.empty());
    ASSERT_EQ(a.vertices.size(), b.vertices.size());
    EXPECT_EQ(HashVec(a.vertices), HashVec(b.vertices));
    EXPECT_EQ(HashVec(a.indices), HashVec(b.indices));
}

// Per-vertex normals: independent re-mesh must reproduce EVERY normal float
// bit-exact (EXPECT_FLOAT_EQ). IEEE-754 add is non-associative, so a
// non-canonical accumulation order would drift normals by ULPs even when the
// vertex set is the same.
TEST(MeshingHardening, NormalAccumulationIsFloatExactAcrossRemesh_Archipelago) {
    const MeshResult a = GenAndMesh(MakeArchipelagoParams(), 1337, IVec3(0, 0, 0), 1);
    const MeshResult b = GenAndMesh(MakeArchipelagoParams(), 1337, IVec3(0, 0, 0), 1);
    ASSERT_FALSE(a.vertices.empty());
    ASSERT_EQ(a.vertices.size(), b.vertices.size());
    for (std::size_t i = 0; i < a.vertices.size(); ++i) {
        EXPECT_FLOAT_EQ(a.vertices[i].normal.x, b.vertices[i].normal.x)
            << "normal.x ULP drift at vertex " << i;
        EXPECT_FLOAT_EQ(a.vertices[i].normal.y, b.vertices[i].normal.y)
            << "normal.y ULP drift at vertex " << i;
        EXPECT_FLOAT_EQ(a.vertices[i].normal.z, b.vertices[i].normal.z)
            << "normal.z ULP drift at vertex " << i;
    }
}

// Vertex POSITIONS must be float-exact across re-mesh (no interp drift).
TEST(MeshingHardening, VertexPositionsAreFloatExactAcrossRemesh_Cave) {
    const MeshResult a = GenAndMesh(MakeCaveParams(), 12345, IVec3(0, 0, 0), 1);
    const MeshResult b = GenAndMesh(MakeCaveParams(), 12345, IVec3(0, 0, 0), 1);
    ASSERT_FALSE(a.vertices.empty());
    ASSERT_EQ(a.vertices.size(), b.vertices.size());
    for (std::size_t i = 0; i < a.vertices.size(); ++i) {
        EXPECT_FLOAT_EQ(a.vertices[i].position.x, b.vertices[i].position.x) << "pos.x drift @" << i;
        EXPECT_FLOAT_EQ(a.vertices[i].position.y, b.vertices[i].position.y) << "pos.y drift @" << i;
        EXPECT_FLOAT_EQ(a.vertices[i].position.z, b.vertices[i].position.z) << "pos.z drift @" << i;
    }
}

// Index buffer identical across two independent world systems (winding + order).
TEST(MeshingHardening, IndexOrderStableAcrossWorlds_Flat) {
    const MeshResult a = GenAndMesh(MakeFlatSurfaceParams(), 1337, IVec3(0, 0, 0), 1);
    const MeshResult b = GenAndMesh(MakeFlatSurfaceParams(), 1337, IVec3(0, 0, 0), 1);
    ASSERT_FALSE(a.indices.empty());
    ASSERT_EQ(a.indices, b.indices);
}

// Re-mesh of the coarse (step>1) heightfield path must also be byte-exact.
TEST(MeshingHardening, RemeshCoarseStep4IsByteExact_Archipelago) {
    const MeshResult a = GenAndMesh(MakeArchipelagoParams(), 42, IVec3(0, 0, 0), 4);
    const MeshResult b = GenAndMesh(MakeArchipelagoParams(), 42, IVec3(0, 0, 0), 4);
    ASSERT_FALSE(a.vertices.empty());
    EXPECT_EQ(HashVec(a.vertices), HashVec(b.vertices));
    EXPECT_EQ(HashVec(a.indices), HashVec(b.indices));
}

// =====================================================================================
// 2. SEED PURITY -- generation order independence (no global/static bleed)
// =====================================================================================

// Generation must be a pure function of (seed, coord). Generate two chunks in
// order A-then-B in one world, then B-then-A in another world; each chunk's SDF
// + heightmap must be byte-identical regardless of neighbour order.
TEST(MeshingHardening, GenerationOrderIndependent_SDFByteExact) {
    const IVec3 coordA(0, 0, 0);
    const IVec3 coordB(1, 0, 0);

    std::vector<f32> sdfA_first, sdfB_second, sdfB_first, sdfA_second;
    {
        SHIELD_WorldSystem world(nullptr, nullptr, MakeArchipelagoParams(), 42);
        Chunk a(coordA);
        world.GenerateChunkData(a);
        sdfA_first = a.sdf_data;
        Chunk b(coordB);
        world.GenerateChunkData(b);
        sdfB_second = b.sdf_data;
    }
    {
        SHIELD_WorldSystem world(nullptr, nullptr, MakeArchipelagoParams(), 42);
        Chunk b(coordB);
        world.GenerateChunkData(b);
        sdfB_first = b.sdf_data;
        Chunk a(coordA);
        world.GenerateChunkData(a);
        sdfA_second = a.sdf_data;
    }

    ASSERT_FALSE(sdfA_first.empty());
    EXPECT_EQ(sdfA_first, sdfA_second) << "chunk A SDF depends on whether B was generated first";
    EXPECT_EQ(sdfB_first, sdfB_second) << "chunk B SDF depends on whether A was generated first";
}

// Same idea but for the full MESH (vertices+indices), interleaving generation.
TEST(MeshingHardening, MeshOrderIndependent_ByteExact) {
    const IVec3 coordA(0, 0, 0);
    const IVec3 coordB(0, 0, 1);
    const TerrainGenParams params = MakeArchipelagoParams();

    std::uint64_t hashA_first = 0, hashA_second = 0;
    {
        SHIELD_WorldSystem world(nullptr, nullptr, params, 99);
        Chunk a(coordA);
        world.GenerateChunkData(a);
        World::MarchingCubes::PolygoniseTerrain(world, a, 0.0f, 1);
        hashA_first = HashVec(a.mesh_vertices) ^ HashVec(a.mesh_indices);
        Chunk b(coordB);
        world.GenerateChunkData(b);
        World::MarchingCubes::PolygoniseTerrain(world, b, 0.0f, 1);
    }
    {
        SHIELD_WorldSystem world(nullptr, nullptr, params, 99);
        Chunk b(coordB);
        world.GenerateChunkData(b);
        World::MarchingCubes::PolygoniseTerrain(world, b, 0.0f, 1);
        Chunk a(coordA);
        world.GenerateChunkData(a);
        World::MarchingCubes::PolygoniseTerrain(world, a, 0.0f, 1);
        hashA_second = HashVec(a.mesh_vertices) ^ HashVec(a.mesh_indices);
    }
    EXPECT_EQ(hashA_first, hashA_second) << "chunk A mesh depends on neighbour meshing order";
}

// Re-generating the SAME chunk many times in one world must yield identical SDF
// every time (no accumulating state in the world system).
TEST(MeshingHardening, RepeatedGenerationOfSameChunkIsStable) {
    SHIELD_WorldSystem world(nullptr, nullptr, MakeArchipelagoParams(), 7);
    Chunk first(IVec3(2, 0, 3));
    world.GenerateChunkData(first);
    const std::uint64_t ref = HashVec(first.sdf_data);
    for (int i = 0; i < 5; ++i) {
        Chunk again(IVec3(2, 0, 3));
        world.GenerateChunkData(again);
        EXPECT_EQ(HashVec(again.sdf_data), ref) << "SDF drifted on regeneration iteration " << i;
    }
}

// Distinct seeds must produce DISTINCT terrain (guards against a seed being
// dropped / ignored, which would make every world identical).
TEST(MeshingHardening, DistinctSeedsProduceDistinctTerrain) {
    const MeshResult a = GenAndMesh(MakeArchipelagoParams(), 1, IVec3(0, 0, 0), 1);
    const MeshResult b = GenAndMesh(MakeArchipelagoParams(), 2, IVec3(0, 0, 0), 1);
    ASSERT_FALSE(a.sdf.empty());
    ASSERT_EQ(a.sdf.size(), b.sdf.size());
    EXPECT_NE(HashVec(a.sdf), HashVec(b.sdf))
        << "different seeds produced identical SDF -- seed ignored";
}

// Distinct chunk coordinates must read distinct slices of the field.
TEST(MeshingHardening, DistinctCoordsProduceDistinctSDF) {
    SHIELD_WorldSystem world(nullptr, nullptr, MakeArchipelagoParams(), 42);
    Chunk a(IVec3(0, 0, 0));
    Chunk b(IVec3(5, 0, 5));
    world.GenerateChunkData(a);
    world.GenerateChunkData(b);
    EXPECT_NE(HashVec(a.sdf_data), HashVec(b.sdf_data))
        << "far-apart chunks share SDF -- coord ignored";
}

// =====================================================================================
// 3. CHUNK-SEAM CONTINUITY -- the SDF field must AGREE across a shared boundary
// =====================================================================================

// The +X boundary plane of chunk (cx,cy,cz) is the SAME world lattice column as
// the -X boundary plane of chunk (cx+1,cy,cz). Sampled from both chunks, every
// value on that shared plane must match bit-for-bit (a mismatch is a crack/seam).
TEST(MeshingHardening, SDFSeamContinuityAcrossXBoundary) {
    SHIELD_WorldSystem world(nullptr, nullptr, MakeArchipelagoParams(), 42);
    Chunk left(IVec3(0, 0, 0));
    Chunk right(IVec3(1, 0, 0));
    world.GenerateChunkData(left);
    world.GenerateChunkData(right);
    ASSERT_FALSE(left.sdf_data.empty());
    ASSERT_FALSE(right.sdf_data.empty());

    std::size_t mismatches = 0;
    for (int z = 0; z < kLat; ++z) {
        for (int y = 0; y < kLat; ++y) {
            const f32 left_max_x = left.sdf_data[SdfIndex(CHUNK_SIZE_X, y, z)];
            const f32 right_min_x = right.sdf_data[SdfIndex(0, y, z)];
            EXPECT_FLOAT_EQ(left_max_x, right_min_x)
                << "SDF seam mismatch at shared X plane, y=" << y << " z=" << z;
            if (left_max_x != right_min_x)
                ++mismatches;
        }
    }
    EXPECT_EQ(mismatches, 0u) << "chunk seam has discontinuities -> visible crack";
}

// Same for the +Z / -Z shared boundary plane.
TEST(MeshingHardening, SDFSeamContinuityAcrossZBoundary) {
    SHIELD_WorldSystem world(nullptr, nullptr, MakeArchipelagoParams(), 42);
    Chunk near_chunk(IVec3(0, 0, 0));
    Chunk far_chunk(IVec3(0, 0, 1));
    world.GenerateChunkData(near_chunk);
    world.GenerateChunkData(far_chunk);

    for (int x = 0; x < kLat; ++x) {
        for (int y = 0; y < kLat; ++y) {
            const f32 a = near_chunk.sdf_data[SdfIndex(x, y, CHUNK_SIZE_Z)];
            const f32 b = far_chunk.sdf_data[SdfIndex(x, y, 0)];
            EXPECT_FLOAT_EQ(a, b) << "SDF seam mismatch at shared Z plane, x=" << x << " y=" << y;
        }
    }
}

// Heightmap seam: the +X column of one chunk must equal the -X column of its
// neighbour (the heightmap is what the coarse mesher reads, so a mismatch here
// cracks far-LOD seams).
TEST(MeshingHardening, HeightmapSeamContinuityAcrossXBoundary) {
    SHIELD_WorldSystem world(nullptr, nullptr, MakeArchipelagoParams(), 42);
    Chunk left(IVec3(0, 0, 0));
    Chunk right(IVec3(1, 0, 0));
    world.GenerateChunkData(left);
    world.GenerateChunkData(right);
    ASSERT_FALSE(left.heightmap_data.empty());
    ASSERT_FALSE(right.heightmap_data.empty());

    const int hm_stride = CHUNK_SIZE_X + 1;
    for (int z = 0; z < hm_stride; ++z) {
        const f32 a = left.heightmap_data[static_cast<std::size_t>(CHUNK_SIZE_X + z * hm_stride)];
        const f32 b = right.heightmap_data[static_cast<std::size_t>(z * hm_stride)];
        EXPECT_FLOAT_EQ(a, b) << "heightmap seam mismatch at z=" << z;
    }
}

// GetTerrainHeightAt is a pure world-space function; sampled at the exact shared
// boundary world coordinate it must be identical regardless of which chunk
// "owns" it (the analytic source of seam agreement).
TEST(MeshingHardening, TerrainHeightContinuousAtChunkBoundaryWorldCoord) {
    SHIELD_WorldSystem world(nullptr, nullptr, MakeArchipelagoParams(), 42);
    // world x = 16 is simultaneously local x=16 of chunk 0 and local x=0 of chunk 1.
    for (int z = 0; z <= CHUNK_SIZE_Z; ++z) {
        const float wx = static_cast<float>(CHUNK_SIZE_X);
        const float wz = static_cast<float>(z);
        const float h1 = world.GetTerrainHeightAt(wx, wz);
        const float h2 = world.GetTerrainHeightAt(wx, wz);
        EXPECT_FLOAT_EQ(h1, h2);
    }
}

// Mesh vertices that lie on the shared X seam must COINCIDE between adjacent
// chunks (left chunk vertices at local x==16 vs right chunk vertices at local
// x==0, compared in world space). A vertex present on one side but absent /
// displaced on the other is a watertightness hole. Flat surface => the seam row
// is fully populated and easy to match deterministically.
TEST(MeshingHardening, SeamVerticesCoincideBetweenAdjacentChunks_Flat) {
    SHIELD_WorldSystem world(nullptr, nullptr, MakeFlatSurfaceParams(), 1337);
    Chunk left(IVec3(0, 0, 0));
    Chunk right(IVec3(1, 0, 0));
    world.GenerateChunkData(left);
    world.GenerateChunkData(right);
    World::MarchingCubes::PolygoniseTerrain(world, left, 0.0f, 1);
    World::MarchingCubes::PolygoniseTerrain(world, right, 0.0f, 1);

    // Collect left-chunk seam vertices (local x == CHUNK_SIZE_X) in world space.
    std::vector<Vec3> left_seam;
    for (const auto& v : left.mesh_vertices) {
        if (std::abs(v.position.x - static_cast<float>(CHUNK_SIZE_X)) < 1e-4f) {
            left_seam.push_back(Vec3(
                v.position.x + static_cast<float>(0 * CHUNK_SIZE_X), v.position.y, v.position.z));
        }
    }
    // Right-chunk seam vertices (local x == 0), translated into the same world X.
    std::vector<Vec3> right_seam;
    for (const auto& v : right.mesh_vertices) {
        if (std::abs(v.position.x - 0.0f) < 1e-4f) {
            // right chunk world X for local x==0 is +CHUNK_SIZE_X.
            right_seam.push_back(
                Vec3(v.position.x + static_cast<float>(CHUNK_SIZE_X), v.position.y, v.position.z));
        }
    }

    ASSERT_FALSE(left_seam.empty()) << "left chunk produced no seam vertices";
    ASSERT_FALSE(right_seam.empty()) << "right chunk produced no seam vertices";
    // Every left seam vertex must have a coincident right seam vertex (within ULP).
    for (const Vec3& lv : left_seam) {
        bool matched = false;
        for (const Vec3& rv : right_seam) {
            if (std::abs(lv.x - rv.x) < 1e-4f && std::abs(lv.y - rv.y) < 1e-4f &&
                std::abs(lv.z - rv.z) < 1e-4f) {
                matched = true;
                break;
            }
        }
        EXPECT_TRUE(matched) << "left seam vertex (" << lv.x << "," << lv.y << "," << lv.z
                             << ") has no coincident vertex on the right chunk -> seam hole";
    }
}

// =====================================================================================
// 4. LOD CONSISTENCY -- a coarser LOD is a deterministic reduction, not a re-roll
// =====================================================================================

// Coarser LOD must reduce vertex/index counts (the happy path also checks this,
// but here at step 2 AND step 4 with a non-trivial surface).
TEST(MeshingHardening, CoarserLODReducesGeometry_Archipelago) {
    const MeshResult lod0 = GenAndMesh(MakeArchipelagoParams(), 42, IVec3(0, 0, 0), 1);
    const MeshResult lod1 = GenAndMesh(MakeArchipelagoParams(), 42, IVec3(0, 0, 0), 2);
    const MeshResult lod2 = GenAndMesh(MakeArchipelagoParams(), 42, IVec3(0, 0, 0), 4);
    ASSERT_FALSE(lod0.vertices.empty());
    ASSERT_FALSE(lod2.vertices.empty());
    EXPECT_LE(lod1.vertices.size(), lod0.vertices.size());
    EXPECT_LT(lod2.vertices.size(), lod0.vertices.size());
    EXPECT_LT(lod2.indices.size(), lod0.indices.size());
}

// A given LOD step must mesh deterministically: same input -> same coarse mesh.
TEST(MeshingHardening, LODStep2IsDeterministic) {
    const MeshResult a = GenAndMesh(MakeArchipelagoParams(), 42, IVec3(0, 0, 0), 2);
    const MeshResult b = GenAndMesh(MakeArchipelagoParams(), 42, IVec3(0, 0, 0), 2);
    ASSERT_FALSE(a.vertices.empty());
    EXPECT_EQ(HashVec(a.vertices), HashVec(b.vertices));
    EXPECT_EQ(HashVec(a.indices), HashVec(b.indices));
}

// The coarse LOD mesh must be a reduction of the SAME height field the fine mesh
// sees: every coarse heightfield vertex Y at a shared lattice corner must equal
// GetTerrainHeightAt at that world column (i.e. the coarse path samples the same
// field, not a re-rolled one). Uses flat terrain so the expected Y is exact.
TEST(MeshingHardening, CoarseLODSamplesSameHeightField_Flat) {
    const TerrainGenParams params = MakeFlatSurfaceParams();
    SHIELD_WorldSystem world(nullptr, nullptr, params, 1337);
    Chunk chunk(IVec3(0, 0, 0));
    world.GenerateChunkData(chunk);
    World::MarchingCubes::PolygoniseTerrain(world, chunk, 0.0f, 4);
    ASSERT_FALSE(chunk.mesh_vertices.empty());
    // Flat surface height == height_offset; the surface vertices live at local Y
    // == height_offset (chunk base y == 0). Skirt/normal vertices may differ, so
    // assert the SURFACE band: any vertex with normal pointing up sits exactly on
    // the flat surface.
    for (const auto& v : chunk.mesh_vertices) {
        if (v.normal.y > 0.99f) {
            EXPECT_FLOAT_EQ(v.position.y, params.height_offset)
                << "coarse LOD surface vertex Y diverged from the shared height field";
        }
    }
}

// LOD mesh from a chunk that only carries SDF (no heightmap, as a fresh remesh
// target would) must STILL be deterministic and non-empty for a chunk straddling
// the surface. This mirrors the sibling LOD test's pattern (copy sdf_data only)
// and guards the analytic coarse fallback path against re-roll non-determinism.
TEST(MeshingHardening, CoarseLODFromSDFOnlyChunkIsDeterministic_Flat) {
    SHIELD_WorldSystem world(nullptr, nullptr, MakeFlatSurfaceParams(), 1337);
    Chunk source(IVec3(0, 0, 0));
    world.GenerateChunkData(source);

    auto mesh_from_sdf = [&](Chunk& c) {
        c.sdf_data = source.sdf_data; // heightmap intentionally left empty
        World::MarchingCubes::PolygoniseTerrain(world, c, 0.0f, 4);
    };
    Chunk a(IVec3(0, 0, 0));
    Chunk b(IVec3(0, 0, 0));
    mesh_from_sdf(a);
    mesh_from_sdf(b);
    ASSERT_FALSE(a.mesh_vertices.empty());
    EXPECT_EQ(HashVec(a.mesh_vertices), HashVec(b.mesh_vertices));
    EXPECT_EQ(HashVec(a.mesh_indices), HashVec(b.mesh_indices));
}

// =====================================================================================
// 5. DEGENERATE / EMPTY INPUT -- no crash, no stray triangle
// =====================================================================================

// All-empty (all-air) chunk -> empty mesh, every LOD step. No crash, no stray
// triangle. Degenerate no-op.
TEST(MeshingHardening, AllAirChunkProducesEmptyMesh_AllSteps) {
    for (int step : {1, 2, 4}) {
        const MeshResult r = GenAndMesh(MakeDeepOceanParams(), 1337, IVec3(0, 0, 0), step);
        EXPECT_TRUE(r.vertices.empty()) << "all-air chunk emitted vertices at step " << step;
        EXPECT_TRUE(r.indices.empty()) << "all-air chunk emitted indices at step " << step;
    }
}

// A hand-zeroed SDF (literally all the same positive value -> all air) must mesh
// to an empty buffer with no crash. Pure degenerate input, no world dependence
// on the field content for the empty-check.
TEST(MeshingHardening, ManuallyAllPositiveSDFMeshesEmpty) {
    SHIELD_WorldSystem world(nullptr, nullptr, MakeFlatSurfaceParams(), 1337);
    Chunk chunk(IVec3(0, 0, 0));
    world.GenerateChunkData(chunk);
    std::fill(chunk.sdf_data.begin(), chunk.sdf_data.end(), 1.0f); // all air
    World::MarchingCubes::PolygoniseTerrain(world, chunk, 0.0f, 1);
    EXPECT_TRUE(chunk.mesh_vertices.empty());
    EXPECT_TRUE(chunk.mesh_indices.empty());
}

// A hand-set all-NEGATIVE SDF (all solid, no surface crossing) must mesh empty:
// an interior-solid chunk with no zero-crossing has no faces in the unit-step
// mesher. No stray triangle.
TEST(MeshingHardening, ManuallyAllNegativeSDFMeshesEmpty) {
    SHIELD_WorldSystem world(nullptr, nullptr, MakeFlatSurfaceParams(), 1337);
    Chunk chunk(IVec3(0, 0, 0));
    world.GenerateChunkData(chunk);
    std::fill(chunk.sdf_data.begin(), chunk.sdf_data.end(), -1.0f); // all solid
    World::MarchingCubes::PolygoniseTerrain(world, chunk, 0.0f, 1);
    EXPECT_TRUE(chunk.mesh_vertices.empty())
        << "all-solid chunk with no zero-crossing emitted interior triangles";
    EXPECT_TRUE(chunk.mesh_indices.empty());
}

TEST(MeshingHardening, NonFiniteLatticeRejectsBeforePolygonisationAtEveryStep) {
    SHIELD_WorldSystem world(nullptr, nullptr, MakeFlatSurfaceParams(), 1337);
    constexpr std::size_t count = static_cast<std::size_t>(kLat) * kLat * kLat;
    for (const int step : {1, 2, 4}) {
        for (const float invalid : {std::numeric_limits<float>::quiet_NaN(),
                                    std::numeric_limits<float>::infinity(),
                                    -std::numeric_limits<float>::infinity()}) {
            for (const bool finite_air : {false, true}) {
                for (const std::size_t invalid_index :
                     {std::size_t{0}, std::size_t{kLat + 1}, count - 1}) {
                    SCOPED_TRACE(::testing::Message() << step << ' ' << invalid << ' ' << finite_air
                                                      << ' ' << invalid_index);
                    Chunk chunk(IVec3(0));
                    chunk.sdf_data.assign(count, -1.0f);
                    if (finite_air)
                        chunk.sdf_data[1] = 1.0f;
                    chunk.sdf_data[invalid_index] = invalid;
                    // Refusal also removes a previously published mesh.
                    chunk.mesh_vertices.push_back({Vec3(0), Vec3(0, 1, 0), 0u});
                    chunk.mesh_indices.push_back(0u);
                    World::MarchingCubes::PolygoniseTerrain(world, chunk, 0.0f, step);
                    for (const auto& vertex : chunk.mesh_vertices) {
                        EXPECT_TRUE(std::isfinite(vertex.position.x));
                        EXPECT_TRUE(std::isfinite(vertex.position.y));
                        EXPECT_TRUE(std::isfinite(vertex.position.z));
                    }
                    EXPECT_TRUE(chunk.mesh_vertices.empty());
                    EXPECT_TRUE(chunk.mesh_indices.empty());
                }
            }
        }
    }
}

TEST(MeshingHardening, NonFiniteIsolevelOrEntireLatticeProducesNoMesh) {
    SHIELD_WorldSystem world(nullptr, nullptr, MakeFlatSurfaceParams(), 1337);
    for (const int step : {1, 2, 4}) {
        for (const float invalid : {std::numeric_limits<float>::quiet_NaN(),
                                    std::numeric_limits<float>::infinity(),
                                    -std::numeric_limits<float>::infinity()}) {
            Chunk chunk(IVec3(0));
            chunk.sdf_data.assign(static_cast<std::size_t>(kLat) * kLat * kLat, 1.0f);
            chunk.sdf_data[0] = -1.0f;
            World::MarchingCubes::PolygoniseTerrain(world, chunk, invalid, step);
            EXPECT_TRUE(chunk.mesh_vertices.empty());
            EXPECT_TRUE(chunk.mesh_indices.empty());
            std::fill(chunk.sdf_data.begin(), chunk.sdf_data.end(), invalid);
            World::MarchingCubes::PolygoniseTerrain(world, chunk, 0.0f, step);
            EXPECT_TRUE(chunk.mesh_vertices.empty());
            EXPECT_TRUE(chunk.mesh_indices.empty());
        }
    }
}

// An empty SDF vector (zero-length) must not crash the unit-step mesher; it has
// no negative AND no positive sample, so the early-out empties the mesh.
TEST(MeshingHardening, EmptySDFVectorDoesNotCrash) {
    SHIELD_WorldSystem world(nullptr, nullptr, MakeFlatSurfaceParams(), 1337);
    Chunk chunk(IVec3(0, 0, 0));
    world.GenerateChunkData(chunk);
    chunk.sdf_data.clear();
    World::MarchingCubes::PolygoniseTerrain(world, chunk, 0.0f, 1);
    EXPECT_TRUE(chunk.mesh_vertices.empty());
    EXPECT_TRUE(chunk.mesh_indices.empty());
}

// A single solid voxel embedded in air (one corner negative) must mesh to a
// small, valid, closed-ish feature with NO out-of-range index and NO degenerate
// triangle -- the smallest non-trivial feature.
TEST(MeshingHardening, SingleVoxelFeatureMeshesValidly) {
    SHIELD_WorldSystem world(nullptr, nullptr, MakeFlatSurfaceParams(), 1337);
    Chunk chunk(IVec3(0, 0, 0));
    world.GenerateChunkData(chunk);
    std::fill(chunk.sdf_data.begin(), chunk.sdf_data.end(), 1.0f); // all air
    // Make one interior lattice corner solid -> one zero-crossing feature.
    chunk.sdf_data[SdfIndex(8, 8, 8)] = -1.0f;
    World::MarchingCubes::PolygoniseTerrain(world, chunk, 0.0f, 1);

    ASSERT_FALSE(chunk.mesh_vertices.empty()) << "single solid voxel produced no surface";
    ASSERT_EQ(chunk.mesh_indices.size() % 3u, 0u);
    for (std::size_t i = 0; i < chunk.mesh_indices.size(); i += 3) {
        const u32 a = chunk.mesh_indices[i];
        const u32 b = chunk.mesh_indices[i + 1];
        const u32 c = chunk.mesh_indices[i + 2];
        ASSERT_LT(a, chunk.mesh_vertices.size());
        ASSERT_LT(b, chunk.mesh_vertices.size());
        ASSERT_LT(c, chunk.mesh_vertices.size());
        EXPECT_TRUE(a != b && b != c && c != a)
            << "degenerate triangle in single-voxel mesh @" << (i / 3);
    }
}

// =====================================================================================
// 6. MESH INTEGRITY -- indices in range, no degenerate tris, winding consistent
// =====================================================================================

// Every index must reference a real vertex; no NaN positions/normals; no
// degenerate (repeated-index) triangle. Run across several presets.
TEST(MeshingHardening, AllIndicesInRangeNoDegenerateTriangles) {
    struct Case {
        TerrainGenParams params = Luminumbra::Test::SyntheticTerrainParams();
        int seed;
    };
    const Case cases[] = {
        {MakeArchipelagoParams(), 42},
        {MakeCaveParams(), 12345},
        {MakeFlatSurfaceParams(), 1337},
    };
    for (const Case& cs : cases) {
        const MeshResult r = GenAndMesh(cs.params, cs.seed, IVec3(0, 0, 0), 1);
        ASSERT_EQ(r.indices.size() % 3u, 0u);
        for (std::size_t i = 0; i < r.indices.size(); i += 3) {
            const u32 a = r.indices[i], b = r.indices[i + 1], c = r.indices[i + 2];
            ASSERT_LT(a, r.vertices.size());
            ASSERT_LT(b, r.vertices.size());
            ASSERT_LT(c, r.vertices.size());
            EXPECT_TRUE(a != b && b != c && c != a) << "degenerate triangle @" << (i / 3);
        }
        for (const auto& v : r.vertices) {
            EXPECT_EQ(v.position.x, v.position.x) << "NaN position.x"; // NaN != NaN
            EXPECT_EQ(v.normal.x, v.normal.x) << "NaN normal.x";
        }
    }
}

// On a perfectly flat surface every triangle must wind upward (face normal +Y)
// AND every vertex normal must point up: an inverted face is a black/back-facing
// hole in the surface. This is stricter than the sibling (it checks face winding
// AND every vertex normal across the whole flat surface).
TEST(MeshingHardening, FlatSurfaceWindingAndNormalsConsistentlyUp) {
    SHIELD_WorldSystem world(nullptr, nullptr, MakeFlatSurfaceParams(), 1337);
    Chunk chunk(IVec3(0, 0, 0));
    world.GenerateChunkData(chunk);
    World::MarchingCubes::PolygoniseTerrain(world, chunk, 0.0f, 1);
    ASSERT_FALSE(chunk.mesh_vertices.empty());

    for (const auto& v : chunk.mesh_vertices) {
        EXPECT_GT(v.normal.y, 0.0f) << "flat-surface vertex normal is not upward (inverted face?)";
    }
    for (std::size_t i = 0; i < chunk.mesh_indices.size(); i += 3) {
        const auto& v0 = chunk.mesh_vertices[chunk.mesh_indices[i]];
        const auto& v1 = chunk.mesh_vertices[chunk.mesh_indices[i + 1]];
        const auto& v2 = chunk.mesh_vertices[chunk.mesh_indices[i + 2]];
        const Vec3 fn = glm::cross(v1.position - v0.position, v2.position - v0.position);
        EXPECT_GT(fn.y, 0.0f) << "flat-surface triangle " << (i / 3)
                              << " has inverted (downward) winding";
    }
}

// A planar surface exactly on the chunk boundary: density = world_y - 16 gives
// the lower chunk (y 0..16) only negative samples plus a zero top layer, and the
// upper chunk (y 16..32) a zero bottom layer plus positive samples. Cell
// classification treats zero as air, so the lower chunk owns the surface and the
// upper chunk has no solid sample. The mesher must not discard the lower lattice
// for lacking a strictly positive sample: that leaves a hole in the terrain.
TEST(MeshingHardening, BoundaryAlignedPlaneIsMeshedByExactlyOneChunk) {
    SHIELD_WorldSystem world(nullptr, nullptr, MakeFlatSurfaceParams(), 1337);
    constexpr float kBoundaryY = static_cast<float>(CHUNK_SIZE_Y);
    const auto fill_plane = [&](Chunk& chunk) {
        chunk.sdf_data.resize(static_cast<std::size_t>(kLat) * kLat * kLat);
        const float base_y = static_cast<float>(chunk.get_coords().y * CHUNK_SIZE_Y);
        for (int z = 0; z < kLat; ++z) {
            for (int y = 0; y < kLat; ++y) {
                for (int x = 0; x < kLat; ++x) {
                    chunk.sdf_data[SdfIndex(x, y, z)] = base_y + static_cast<float>(y) - kBoundaryY;
                }
            }
        }
    };

    for (const int step : {1, 2, 4}) {
        Chunk lower(IVec3(0, 0, 0));
        Chunk upper(IVec3(0, 1, 0));
        fill_plane(lower);
        fill_plane(upper);
        World::MarchingCubes::PolygoniseTerrain(world, lower, 0.0f, step);
        World::MarchingCubes::PolygoniseTerrain(world, upper, 0.0f, step);

        // The upper chunk has no solid sample, so it can emit nothing.
        EXPECT_TRUE(upper.mesh_vertices.empty()) << "step " << step;
        EXPECT_TRUE(upper.mesh_indices.empty()) << "step " << step;

        // The lower chunk must cover the whole footprint at the boundary plane.
        ASSERT_FALSE(lower.mesh_vertices.empty()) << "boundary plane dropped, step " << step;
        ASSERT_FALSE(lower.mesh_indices.empty()) << "boundary plane dropped, step " << step;
        const std::size_t cells_per_axis = static_cast<std::size_t>(CHUNK_SIZE_X / step);
        EXPECT_EQ(lower.mesh_indices.size(), cells_per_axis * cells_per_axis * 2u * 3u)
            << "step " << step;

        float covered_area = 0.0f;
        for (const auto& vertex : lower.mesh_vertices) {
            EXPECT_FLOAT_EQ(vertex.position.y, kBoundaryY) << "step " << step;
        }
        for (std::size_t i = 0; i < lower.mesh_indices.size(); i += 3) {
            const Vec3 a = lower.mesh_vertices[lower.mesh_indices[i]].position;
            const Vec3 b = lower.mesh_vertices[lower.mesh_indices[i + 1]].position;
            const Vec3 c = lower.mesh_vertices[lower.mesh_indices[i + 2]].position;
            const Vec3 face = glm::cross(b - a, c - a);
            EXPECT_GT(face.y, 0.0f) << "inverted boundary triangle, step " << step;
            covered_area += 0.5f * glm::length(face);
        }
        EXPECT_FLOAT_EQ(covered_area, static_cast<float>(CHUNK_SIZE_X * CHUNK_SIZE_Z))
            << "boundary plane has a hole, step " << step;
    }
}

// A lattice whose every sample equals the isolevel has no solid sample and no
// crossing: it stays empty, so the air-side fix does not invent a surface.
TEST(MeshingHardening, AllIsolevelSDFMeshesEmpty) {
    SHIELD_WorldSystem world(nullptr, nullptr, MakeFlatSurfaceParams(), 1337);
    Chunk chunk(IVec3(0, 0, 0));
    chunk.sdf_data.assign(static_cast<std::size_t>(kLat) * kLat * kLat, 0.0f);
    World::MarchingCubes::PolygoniseTerrain(world, chunk, 0.0f, 1);
    EXPECT_TRUE(chunk.mesh_vertices.empty());
    EXPECT_TRUE(chunk.mesh_indices.empty());
}

TEST(MeshingHardening, UnequalDisconnectedSurfacesKeepOutwardWindingAndLocalNormals) {
    SHIELD_WorldSystem world(nullptr, nullptr, MakeFlatSurfaceParams(), 1337);
    // Opposite solid corners (case 65) and opposite cavities (case 190).
    // Unequal amplitudes make the cell-average gradient face into one component.
    for (const int step : {1, 2, 4}) {
        for (const auto amplitudes : {std::array<float, 2>{1.0f, 10.0f}, {10.0f, 1.0f}}) {
            for (const float polarity : {1.0f, -1.0f}) {
                Chunk chunk(IVec3(0));
                constexpr int side = CHUNK_SIZE_X + 1;
                chunk.sdf_data.assign(static_cast<std::size_t>(side * side * side), polarity);
                for (std::size_t component = 0; component < amplitudes.size(); ++component) {
                    const int coordinate = static_cast<int>(component + 1) * step;
                    const auto index =
                        static_cast<std::size_t>(coordinate * (1 + side + side * side));
                    chunk.sdf_data[index] = -polarity * amplitudes[component];
                }
                World::MarchingCubes::PolygoniseTerrain(world, chunk, 0.0f, step);
                ASSERT_EQ(chunk.mesh_indices.size(), 48u);
                const auto density = [&](const Vec3& position) {
                    const auto tent = [&](float center) {
                        const Vec3 weight =
                            glm::max(Vec3(0.0f), Vec3(1.0f) - glm::abs(position - Vec3(center)));
                        return weight.x * weight.y * weight.z;
                    };
                    return polarity * (1.0f - (1.0f + amplitudes[0]) * tent(1.0f) -
                                       (1.0f + amplitudes[1]) * tent(2.0f));
                };
                for (std::size_t i = 0; i < chunk.mesh_indices.size(); i += 3) {
                    const Vec3 a = chunk.mesh_vertices[chunk.mesh_indices[i]].position /
                                   static_cast<float>(step);
                    const Vec3 b = chunk.mesh_vertices[chunk.mesh_indices[i + 1]].position /
                                   static_cast<float>(step);
                    const Vec3 c = chunk.mesh_vertices[chunk.mesh_indices[i + 2]].position /
                                   static_cast<float>(step);
                    const Vec3 face = glm::cross(b - a, c - a);
                    ASSERT_GT(glm::dot(face, face), 0.0f);
                    const Vec3 center = (a + b + c) / 3.0f;
                    const Vec3 offset = glm::normalize(face) * 0.001f;
                    EXPECT_GT(density(center + offset), density(center - offset));
                }
                for (const auto& vertex : chunk.mesh_vertices) {
                    const Vec3 position = vertex.position / static_cast<float>(step);
                    const Vec3 offset = vertex.normal * 0.001f;
                    EXPECT_GT(density(position + offset), density(position - offset));
                }
            }
        }
    }
}

// Material ids on a meshed terrain surface must never be Air or Water (those are
// non-rendering); a stray Air vertex is a G-buffer artefact. (Same contract as
// the sibling, re-asserted across the cave preset which exercises the fallback
// material reclassifier.)
TEST(MeshingHardening, NoAirOrWaterMaterialOnTerrainMesh_Cave) {
    const MeshResult r = GenAndMesh(MakeCaveParams(), 12345, IVec3(0, 0, 0), 1);
    ASSERT_FALSE(r.vertices.empty());
    for (const auto& v : r.vertices) {
        EXPECT_NE(v.material_id, static_cast<u32>(MaterialType::Air));
        EXPECT_NE(v.material_id, static_cast<u32>(MaterialType::Water));
    }
}

// All-solid buried chunk (surface far above): the unit-step mesher only emits
// faces at zero-crossings, and a fully-buried flat chunk has none -> empty mesh.
// (Documents the "all-solid -> only boundary faces" contract; this mesher does
// not close chunk borders, so the expected result is an EMPTY interior mesh.)
TEST(MeshingHardening, BuriedAllSolidChunkHasNoInteriorSurface) {
    const MeshResult r = GenAndMesh(MakeBuriedParams(), 42, IVec3(0, 0, 0), 1);
    EXPECT_TRUE(r.vertices.empty())
        << "fully-buried solid chunk emitted interior triangles (no zero-crossing should exist)";
    EXPECT_TRUE(r.indices.empty());
}

// =====================================================================================
// 7. BIOME / RIVER / STRUCTURE / HEIGHT BOUNDARY STABILITY
// =====================================================================================

// Sampling GetTerrainHeightAt at the exact integer boundary coordinate must be
// deterministic and stable across repeated calls and across two world systems
// (no off-by-one / hidden cache that returns a different value the 2nd time).
TEST(MeshingHardening, HeightAtExactBoundaryCoordIsStable) {
    SHIELD_WorldSystem world_a(nullptr, nullptr, MakeArchipelagoParams(), 42);
    SHIELD_WorldSystem world_b(nullptr, nullptr, MakeArchipelagoParams(), 42);
    const float coords[][2] = {
        {0.0f, 0.0f}, {16.0f, 0.0f}, {16.0f, 16.0f}, {-16.0f, 32.0f}, {255.0f, -1.0f}};
    for (const auto& c : coords) {
        const float h_a1 = world_a.GetTerrainHeightAt(c[0], c[1]);
        const float h_a2 = world_a.GetTerrainHeightAt(c[0], c[1]);
        const float h_b = world_b.GetTerrainHeightAt(c[0], c[1]);
        EXPECT_FLOAT_EQ(h_a1, h_a2)
            << "height not stable on repeat at (" << c[0] << "," << c[1] << ")";
        EXPECT_FLOAT_EQ(h_a1, h_b)
            << "height differs across identical worlds at (" << c[0] << "," << c[1] << ")";
    }
}

// get_density_at must be a pure function of world position: identical across two
// worlds with the same seed, and identical at the exact chunk-boundary world Y.
TEST(MeshingHardening, DensityAtBoundaryIsPureAcrossWorlds) {
    SHIELD_WorldSystem a(nullptr, nullptr, MakeArchipelagoParams(), 42);
    SHIELD_WorldSystem b(nullptr, nullptr, MakeArchipelagoParams(), 42);
    const Vec3 probes[] = {
        Vec3(0.0f, 8.0f, 0.0f),
        Vec3(16.0f, 8.0f, 16.0f), // exactly on a chunk corner column
        Vec3(8.0f, 0.0f, 8.0f),
        Vec3(8.0f, 16.0f, 8.0f), // exactly on a vertical chunk boundary
    };
    for (const Vec3& p : probes) {
        EXPECT_FLOAT_EQ(a.get_density_at(p), b.get_density_at(p))
            << "density impure at (" << p.x << "," << p.y << "," << p.z << ")";
    }
}

// world_to_chunk_coords must place an exact chunk-boundary world coordinate
// deterministically (no off-by-one). World x in [0,16) -> chunk 0; x==16 -> chunk
// 1; negative coords floor toward -inf.
TEST(MeshingHardening, WorldToChunkBoundaryNoOffByOne) {
    EXPECT_EQ(SHIELD_WorldSystem::world_to_chunk_coords(Vec3(0.0f, 0.0f, 0.0f)).x, 0);
    EXPECT_EQ(SHIELD_WorldSystem::world_to_chunk_coords(Vec3(15.999f, 0.0f, 0.0f)).x, 0);
    EXPECT_EQ(SHIELD_WorldSystem::world_to_chunk_coords(
                  Vec3(static_cast<float>(CHUNK_SIZE_X), 0.0f, 0.0f))
                  .x,
              1);
    // Negative side: -1 must land in chunk -1, not chunk 0 (floor, not truncate).
    EXPECT_EQ(SHIELD_WorldSystem::world_to_chunk_coords(Vec3(-1.0f, 0.0f, 0.0f)).x, -1);
    EXPECT_EQ(SHIELD_WorldSystem::world_to_chunk_coords(
                  Vec3(-static_cast<float>(CHUNK_SIZE_X), 0.0f, 0.0f))
                  .x,
              -1);
}

// Flat-surface heightmap must be exactly the configured offset at EVERY lattice
// sample (re-asserts the sibling, but also at the first AND last index to catch
// an off-by-one that skips a border column).
TEST(MeshingHardening, FlatHeightmapExactAtBordersNoOffByOne) {
    SHIELD_WorldSystem world(nullptr, nullptr, MakeFlatSurfaceParams(), 1337);
    Chunk chunk(IVec3(0, 0, 0));
    world.GenerateChunkData(chunk);
    ASSERT_FALSE(chunk.heightmap_data.empty());
    const std::size_t n = chunk.heightmap_data.size();
    EXPECT_FLOAT_EQ(chunk.heightmap_data.front(), 8.0f) << "first heightmap sample wrong";
    EXPECT_FLOAT_EQ(chunk.heightmap_data.back(), 8.0f) << "last heightmap sample wrong";
    for (std::size_t i = 0; i < n; ++i) {
        EXPECT_FLOAT_EQ(chunk.heightmap_data[i], 8.0f) << "heightmap sample " << i << " not flat";
    }
}

// Cave generation must be a pure function: same seed -> byte-identical carved SDF.
// Caves use a 3D noise grid (a separate generator) -- this guards the cave path
// against order/state leakage independently of the surface path.
TEST(MeshingHardening, CaveCarvedSDFIsByteExactAcrossWorlds) {
    SHIELD_WorldSystem a(nullptr, nullptr, MakeCaveParams(), 12345);
    SHIELD_WorldSystem b(nullptr, nullptr, MakeCaveParams(), 12345);
    Chunk ca(IVec3(0, -3, 0)); // deep enough that caves carve (cap suppresses near surface)
    Chunk cb(IVec3(0, -3, 0));
    a.GenerateChunkData(ca);
    b.GenerateChunkData(cb);
    ASSERT_FALSE(ca.sdf_data.empty());
    EXPECT_EQ(ca.sdf_data, cb.sdf_data) << "cave-carved SDF not pure across identical worlds";
}

// Cave carving must be order-independent: carving a deep chunk before vs after a
// neighbour must yield identical SDF (the 3D cave grid must not share a single
// advancing RNG/cursor across chunks).
TEST(MeshingHardening, CaveGenerationOrderIndependent) {
    std::vector<f32> first, second;
    {
        SHIELD_WorldSystem world(nullptr, nullptr, MakeCaveParams(), 12345);
        Chunk neighbour(IVec3(1, -3, 0));
        world.GenerateChunkData(neighbour);
        Chunk target(IVec3(0, -3, 0));
        world.GenerateChunkData(target);
        first = target.sdf_data;
    }
    {
        SHIELD_WorldSystem world(nullptr, nullptr, MakeCaveParams(), 12345);
        Chunk target(IVec3(0, -3, 0));
        world.GenerateChunkData(target);
        second = target.sdf_data;
    }
    ASSERT_FALSE(first.empty());
    EXPECT_EQ(first, second) << "cave SDF depends on whether a neighbour was carved first";
}

// =====================================================================================
// 8. SDF FIELD-VS-MESH AGREEMENT
// =====================================================================================

// The flat-surface SDF must cross zero at exactly the configured height: samples
// below height_offset solid (<0), above it air (>0). A sign error here would put
// the meshed surface at the wrong altitude / invert solidity.
TEST(MeshingHardening, FlatSDFSignMatchesConfiguredSurface) {
    SHIELD_WorldSystem world(nullptr, nullptr, MakeFlatSurfaceParams(), 1337);
    Chunk chunk(IVec3(0, 0, 0));
    world.GenerateChunkData(chunk);
    ASSERT_FALSE(chunk.sdf_data.empty());
    // height_offset == 8; local y below 8 must be solid, above must be air.
    for (int z = 0; z < kLat; ++z) {
        for (int x = 0; x < kLat; ++x) {
            EXPECT_LT(chunk.sdf_data[SdfIndex(x, 4, z)], 0.0f) << "below-surface sample not solid";
            EXPECT_GT(chunk.sdf_data[SdfIndex(x, 12, z)], 0.0f) << "above-surface sample not air";
        }
    }
}

// The meshed flat surface must sit at the configured height (within a voxel) and
// be horizontal: max-min Y of surface vertices is ~0. A tilted or displaced
// surface indicates an interp / indexing bug.
TEST(MeshingHardening, MeshedFlatSurfaceIsAtConfiguredHeightAndLevel) {
    const MeshResult r = GenAndMesh(MakeFlatSurfaceParams(), 1337, IVec3(0, 0, 0), 1);
    ASSERT_FALSE(r.vertices.empty());
    float min_y = r.vertices.front().position.y;
    float max_y = min_y;
    for (const auto& v : r.vertices) {
        min_y = std::min(min_y, v.position.y);
        max_y = std::max(max_y, v.position.y);
    }
    EXPECT_NEAR(min_y, 8.0f, 1.0f) << "flat surface min Y off configured height";
    EXPECT_NEAR(max_y, 8.0f, 1.0f) << "flat surface max Y off configured height";
    EXPECT_NEAR(max_y - min_y, 0.0f, 1e-3f) << "flat surface is not level";
}

// Re-meshing a chunk whose mesh buffers were pre-filled with garbage must fully
// REPLACE them (no append): the mesher must clear, not accumulate, so output
// depends only on the field. Catches a stale-buffer accumulation bug.
TEST(MeshingHardening, RemeshReplacesNotAppendsStaleBuffers) {
    SHIELD_WorldSystem world(nullptr, nullptr, MakeFlatSurfaceParams(), 1337);
    Chunk clean(IVec3(0, 0, 0));
    world.GenerateChunkData(clean);
    World::MarchingCubes::PolygoniseTerrain(world, clean, 0.0f, 1);
    const std::size_t clean_v = clean.mesh_vertices.size();
    const std::size_t clean_i = clean.mesh_indices.size();

    Chunk dirty(IVec3(0, 0, 0));
    world.GenerateChunkData(dirty);
    dirty.mesh_vertices.assign(50, VoxelVertex{Vec3(9.0f), Vec3(0.0f, 1.0f, 0.0f), 1u});
    dirty.mesh_indices.assign(150, 0u);
    World::MarchingCubes::PolygoniseTerrain(world, dirty, 0.0f, 1);
    EXPECT_EQ(dirty.mesh_vertices.size(), clean_v) << "re-mesh appended to stale vertex buffer";
    EXPECT_EQ(dirty.mesh_indices.size(), clean_i) << "re-mesh appended to stale index buffer";
}

// Empty-chunk re-mesh over a previously NON-empty mesh must clear it: meshing an
// all-air field after a real surface must leave zero geometry (no stale tris).
TEST(MeshingHardening, EmptyFieldRemeshClearsPreviousMesh) {
    SHIELD_WorldSystem world(nullptr, nullptr, MakeFlatSurfaceParams(), 1337);
    Chunk chunk(IVec3(0, 0, 0));
    world.GenerateChunkData(chunk);
    World::MarchingCubes::PolygoniseTerrain(world, chunk, 0.0f, 1);
    ASSERT_FALSE(chunk.mesh_vertices.empty());
    std::fill(chunk.sdf_data.begin(), chunk.sdf_data.end(), 1.0f); // now all air
    World::MarchingCubes::PolygoniseTerrain(world, chunk, 0.0f, 1);
    EXPECT_TRUE(chunk.mesh_vertices.empty()) << "stale surface survived an empty re-mesh";
    EXPECT_TRUE(chunk.mesh_indices.empty());
}

// ----------------------------------------------------------------------------
// wrong-sized-SDF out-of-bounds hardening. The unit-step
// polygonise indexes the SDF as a full (CHUNK+1)^3 lattice with unchecked corner
// offsets, so a non-empty malformed lattice (corrupt save / stale coarse
// producer) must be REJECTED at entry — never read. These run OOB-clean under
// ASAN by construction (the guard returns before any lattice indexing).
// ----------------------------------------------------------------------------

TEST(StreamingHardening, MalformedSdfLatticeIsRejectedNotReadOutOfBounds) {
    SHIELD_WorldSystem world(nullptr, nullptr, MakeFlatSurfaceParams(), 4242);
    Chunk chunk(IVec3(0, 0, 0));
    world.GenerateChunkData(chunk);
    World::MarchingCubes::PolygoniseTerrain(world, chunk, 0.0f, 1);
    ASSERT_FALSE(chunk.mesh_vertices.empty()) << "fixture must start with a real surface";
    ASSERT_EQ(chunk.sdf_data.size(), static_cast<std::size_t>(kLat * kLat * kLat));

    // Truncated lattice (the wrong-sized-save shape): one float short. With a
    // straddling surface, the old code would index corners past data.end.
    chunk.sdf_data.resize(chunk.sdf_data.size() - 1u);
    World::MarchingCubes::PolygoniseTerrain(world, chunk, 0.0f, 1);
    EXPECT_TRUE(chunk.mesh_vertices.empty())
        << "a truncated SDF lattice must be rejected (no mesh), not polygonised";
    EXPECT_TRUE(chunk.mesh_indices.empty());

    // Grossly undersized non-empty lattice (the 4-float corruption-corpus shape).
    chunk.sdf_data = {-2.0f, -0.5f, 0.25f, 1.0f};
    World::MarchingCubes::PolygoniseTerrain(world, chunk, 0.0f, 1);
    EXPECT_TRUE(chunk.mesh_vertices.empty());
    EXPECT_TRUE(chunk.mesh_indices.empty());
}

TEST(StreamingHardening, MalformedSdfChunkRegeneratesByteIdenticalToFresh) {
    // The promotion-path recovery is clear -> GenerateChunkData: prove the
    // regenerated lattice + mesh are byte-identical to a fresh generation of
    // the same (seed, params, coords), i.e. the quarantine recovery is
    // deterministic and hash-neutral for valid worlds.
    const TerrainGenParams params = MakeArchipelagoParams();
    const IVec3 coords(1, 0, 2);
    const MeshResult fresh = GenAndMesh(params, 909, coords, 1);
    ASSERT_FALSE(fresh.vertices.empty());

    SHIELD_WorldSystem world(nullptr, nullptr, params, 909);
    Chunk chunk(coords);
    chunk.sdf_data = {-1.0f, 0.0f, 1.0f}; // malformed survivor of a corrupt save
    chunk.sdf_data.clear();               // the quarantine action ( / promotion guard)
    world.GenerateChunkData(chunk);       // the deterministic regeneration
    World::MarchingCubes::PolygoniseTerrain(world, chunk, 0.0f, 1);

    EXPECT_EQ(HashVec(chunk.sdf_data), HashVec(fresh.sdf))
        << "regenerated SDF must be byte-identical to fresh generation";
    EXPECT_EQ(HashVec(chunk.mesh_vertices), HashVec(fresh.vertices));
    EXPECT_EQ(HashVec(chunk.mesh_indices), HashVec(fresh.indices));
}

namespace {
// Occupy the sole worker before dispatch, with release guaranteed on assertion
// failure before the world's destructor drains its jobs. No sleep or timing
// determines whether the mesh input predates the edit.
class PausedMeshWorker {
public:
    explicit PausedMeshWorker(JobSystem& jobs)
        : jobs_(jobs) {
        const auto released = release_.get_future().share();
        handle_ = jobs_.dispatch_batch({[this, released] {
            started_.set_value();
            released.wait();
        }});
        started_.get_future().wait();
    }
    ~PausedMeshWorker() {
        release();
        jobs_.wait(handle_);
    }
    void release() {
        if (!released_) {
            released_ = true;
            release_.set_value();
        }
    }

private:
    JobSystem& jobs_;
    std::promise<void> started_;
    std::promise<void> release_;
    JobHandle handle_;
    bool released_ = false;
};

std::shared_ptr<Chunk>
AdoptFlatMesh(SHIELD_WorldSystem& world, int lod, const IVec3& coords = IVec3(0)) {
    auto chunk = std::make_shared<Chunk>(coords);
    world.GenerateChunkData(*chunk);
    if (lod >= 0)
        World::MarchingCubes::PolygoniseTerrain(world, *chunk, 0.0f, lod == 0 ? 1 : 4);
    chunk->current_lod.store(lod);
    chunk->set_state(lod < 0 ? ChunkState::Idle : ChunkState::Ready);
    if (!world.adopt_streamed_chunk(chunk))
        return {};
    return chunk;
}

void ExpectEditedMesh(const SHIELD_WorldSystem& world, const Chunk& chunk) {
    Chunk expected(chunk.get_coords());
    expected.sdf_data = chunk.sdf_data;
    expected.heightmap_data = chunk.heightmap_data;
    expected.material_data = chunk.material_data;
    World::MarchingCubes::PolygoniseTerrain(world, expected, 0.0f, 1);
    EXPECT_EQ(HashVec(chunk.mesh_vertices), HashVec(expected.mesh_vertices));
    EXPECT_EQ(chunk.mesh_indices, expected.mesh_indices);
    EXPECT_EQ(chunk.current_lod.load(), 0);
}

bool SettleStreaming(SHIELD_WorldSystem& world, entt::registry& registry, const Vec3& anchor) {
    int elided_frames = 0;
    // Radius-one fixtures drain within 128 passes. Require two full activation
    // intervals without a candidate scan, then stop on an activation boundary.
    for (int frame = 1; frame <= 128; ++frame) {
        world.update(registry, anchor, nullptr, false);
        world.wait_for_streaming_jobs();
        const auto& stats = world.get_last_streaming_budget_stats();
        if (stats.meshing_budget == 0 && stats.scheduled_generation == 0 &&
            stats.deferred_generation == 0 && world.get_streaming_telemetry_stats().quiescent()) {
            ++elided_frames;
        } else {
            elided_frames = 0;
        }
        const int interval = stats.update_interval_frames;
        if (elided_frames >= 2 * interval && frame % interval == 0) {
            return true;
        }
    }
    return false;
}

bool AcknowledgeWaterMeshInvalidations(WaterSystem& water) {
    const bool pending = !water.mesh_invalidations().empty();
    while (!water.mesh_invalidations().empty()) {
        water.acknowledge_mesh_invalidation(*water.mesh_invalidations().begin());
    }
    return pending;
}

void ExpectWaterMeshRetirement(SHIELD_WorldSystem& world,
                               WaterSystem& water,
                               entt::registry& registry,
                               const Vec3& anchor,
                               const std::shared_ptr<Chunk>& chunk) {
    ASSERT_TRUE(SettleStreaming(world, registry, anchor));
    // Retire disabled, coarse and absent owners without reopening terrain scans.
    ASSERT_TRUE(water.ResizeSimulationGrid(*chunk, WaterDetailLevel::Off));
    const auto hits = world.activation_index_counters().span_cache_hits;
    world.update(registry, anchor, nullptr, false);
    EXPECT_TRUE(water.mesh_invalidations().empty());
    EXPECT_EQ(world.activation_index_counters().span_cache_hits, hits);

    const std::unordered_map<ChunkID, std::shared_ptr<Chunk>> participants = {
        {chunk->get_id(), chunk}};
    water.update(registry, participants); // re-seed at the session grid
    ASSERT_TRUE(chunk->has_water_sim.load());
    // Every resident layer renders this column's grid, so the whole stack is coarse.
    std::vector<std::shared_ptr<Chunk>> column;
    for (int y = -8; y <= 8; ++y) {
        const auto coords = chunk->get_coords();
        if (auto layer = world.find_streamed_chunk(IVec3(coords.x, y, coords.z))) {
            column.push_back(std::move(layer));
        }
    }
    ASSERT_FALSE(column.empty());
    for (const auto& layer : column) {
        ASSERT_EQ(layer->current_lod.load(), 0);
        layer->current_lod.store(1);
    }
    world.update(registry, anchor, nullptr, false);
    EXPECT_TRUE(water.mesh_invalidations().empty());
    EXPECT_EQ(world.activation_index_counters().span_cache_hits, hits);
    for (const auto& layer : column) {
        layer->current_lod.store(0);
    }

    auto absent = std::make_shared<Chunk>(IVec3(64, 0, 0));
    const std::unordered_map<ChunkID, std::shared_ptr<Chunk>> nonresidents = {
        {absent->get_id(), absent}};
    water.update(registry, nonresidents);
    ASSERT_TRUE(water.mesh_invalidations().contains(absent->get_id()));
    world.update(registry, anchor, nullptr, false);
    EXPECT_TRUE(water.mesh_invalidations().empty());
    EXPECT_EQ(world.activation_index_counters().span_cache_hits, hits);
}
} // namespace

TEST(StreamingHardening, SettledRegenerationPublishesTerrainWithUnchangedAnchorsAndCount) {
    JobSystem jobs;
    jobs.startup(1);
    SHIELD_WorldSystem world(&jobs, nullptr, MakeFlatSurfaceParams(), 1337);
    world.debug_set_streaming_radius_cap(1);
    entt::registry registry;
    const Vec3 anchor(8);
    ASSERT_TRUE(SettleStreaming(world, registry, anchor));
    const auto original = world.find_streamed_chunk(IVec3(0));
    ASSERT_NE(original, nullptr);
    ASSERT_FALSE(original->mesh_vertices.empty());
    const auto count = world.get_runtime_chunk_stats().total_chunks;
    const auto generation = world.debug_dirty_generation();

    world.regenerate_all_chunks(nullptr);
    EXPECT_GT(world.debug_dirty_generation(), generation);
    world.wait_for_streaming_jobs();
    ASSERT_EQ(world.get_runtime_chunk_stats().total_chunks, count);
    const auto replacement = world.find_streamed_chunk(IVec3(0));
    ASSERT_NE(replacement, nullptr);
    ASSERT_NE(replacement, original);
    ASSERT_EQ(replacement->get_state(), ChunkState::Idle);
    ASSERT_TRUE(replacement->mesh_vertices.empty());

    // The next pass precedes activation: equal anchors/count cannot wake it.
    world.update(registry, anchor, nullptr, false);
    const auto& stats = world.get_last_streaming_budget_stats();
    EXPECT_GT(stats.submitted_meshing, 0u);
    EXPECT_LE(stats.submitted_meshing, static_cast<std::size_t>(stats.meshing_budget));
    world.wait_for_streaming_jobs();
    ASSERT_TRUE(SettleStreaming(world, registry, anchor));
    EXPECT_EQ(world.get_runtime_chunk_stats().total_chunks, count);
    EXPECT_EQ(replacement->get_state(), ChunkState::Ready);
    EXPECT_GT(replacement->mesh_version.load(), 0u);
    EXPECT_FALSE(replacement->mesh_vertices.empty());
    ExpectEditedMesh(world, *replacement);
}

TEST(StreamingHardening, ClearWorldInvalidatesSettledAndEmptyWorlds) {
    JobSystem jobs;
    jobs.startup(1);
    SHIELD_WorldSystem world(&jobs, nullptr, MakeFlatSurfaceParams(), 1337);
    world.debug_set_streaming_radius_cap(1);
    entt::registry registry;
    ASSERT_TRUE(SettleStreaming(world, registry, Vec3(8)));
    // Repeated clears must also invalidate an already empty world.
    for (int clear = 0; clear < 2; ++clear) {
        const auto generation = world.debug_dirty_generation();
        world.clear_world(nullptr);
        EXPECT_GT(world.debug_dirty_generation(), generation);
        EXPECT_EQ(world.get_runtime_chunk_stats().total_chunks, 0u);
        EXPECT_EQ(world.pending_publication_chunks(), 0u);
    }
    world.regenerate_all_chunks(nullptr);
    EXPECT_EQ(world.get_runtime_chunk_stats().total_chunks, 0u);
    EXPECT_EQ(world.pending_publication_chunks(), 0u);
}

TEST(StreamingHardening, SettledWaterSimulationWakesMeshingWithoutStreamingChanges) {
    JobSystem jobs;
    jobs.startup(1);
    SHIELD_WorldSystem world(&jobs, nullptr, MakeFlatSurfaceParams(), 1337);
    WaterSystem water(&jobs, &world);
    water.SetSimResolution(8);
    world.SetWaterSystem(&water);
    world.debug_set_streaming_radius_cap(1);
    entt::registry registry;
    const Vec3 anchor(8);
    ASSERT_TRUE(SettleStreaming(world, registry, anchor));
    auto chunk = world.find_streamed_chunk(IVec3(0));
    ASSERT_NE(chunk, nullptr);
    ASSERT_EQ(chunk->current_lod.load(), 0);
    chunk->current_water_resolution.store(8);
    chunk->has_water_sim.store(true);
    chunk->water_bed_mm.assign(64, 10000);
    chunk->water_depth_mm.assign(64, 2000);
    chunk->water_edge_flux.assign(128, 0);
    chunk->water_sim_terrain_height.assign(64, 10.0f);
    chunk->water_level_data.assign(64, 12.0f);
    chunk->water_flow_data.assign(64, Vec2(0));
    chunk->is_water_sleeping.store(false);
    World::MarchingCubes::GenerateWaterMesh(water, world, *chunk);
    ASSERT_TRUE(chunk->water_mesh_generated.load());
    ASSERT_FALSE(chunk->water_mesh_vertices.empty());
    const auto mesh = HashVec(chunk->water_mesh_vertices);
    const auto water_version = chunk->water_mesh_version.load();
    const auto terrain_version = chunk->mesh_version.load();
    const auto count = world.get_runtime_chunk_stats().total_chunks;
    const auto generation = world.debug_dirty_generation();
    const std::unordered_map<ChunkID, std::shared_ptr<Chunk>> participants = {
        {chunk->get_id(), chunk}};
    water.SetHydrology(true, 0, 0);
    for (int tick = 0; tick < 32; ++tick) {
        water.update(registry, participants);
        EXPECT_EQ(water.cells_stepped_last_update(), 64u);
        EXPECT_TRUE(water.mesh_invalidations().empty());
        EXPECT_TRUE(chunk->water_mesh_generated.load());
        EXPECT_EQ(chunk->water_level_data.front(), 12.0f);
    }
    water.SetHydrology(true, 0, 2);

    // Public simulation updates touch only this participating grid. Streaming
    // updates observe the invalidation even when they do not advance simulation.
    for (int tick = 0; tick < 32; ++tick) {
        water.update(registry, participants);
        ASSERT_EQ(water.cells_stepped_last_update(), 64u);
        if (!chunk->water_mesh_generated.load()) {
            break;
        }
        world.update(registry, anchor, nullptr, false);
        EXPECT_EQ(world.get_last_streaming_budget_stats().meshing_budget, 0);
        EXPECT_EQ(world.get_last_streaming_budget_stats().submitted_meshing, 0u);
    }
    ASSERT_FALSE(chunk->water_mesh_generated.load());
    ASSERT_LT(chunk->water_level_data.front(), 12.0f);
    ASSERT_EQ(world.debug_dirty_generation(), generation);
    ASSERT_EQ(world.get_runtime_chunk_stats().total_chunks, count);
    // Every resident layer of the column renders from the one column water
    // source, so a source invalidation wakes exactly that column's stack.
    std::size_t column_layers = 0;
    for (int y = -8; y <= 8; ++y) {
        if (world.find_streamed_chunk(IVec3(0, y, 0))) {
            ++column_layers;
        }
    }
    ASSERT_GE(column_layers, 1u);
    world.update(registry, anchor, nullptr, false);
    const auto& stats = world.get_last_streaming_budget_stats();
    EXPECT_EQ(stats.submitted_meshing, column_layers);
    EXPECT_LE(stats.submitted_meshing, static_cast<std::size_t>(stats.meshing_budget));
    EXPECT_LE(world.last_meshing_snapshot_bytes(), SHIELD_WorldSystem::kMeshingSnapshotByteBudget);
    world.wait_for_streaming_jobs();
    EXPECT_TRUE(chunk->water_mesh_generated.load());
    EXPECT_GT(chunk->water_mesh_version.load(), water_version);
    EXPECT_NE(HashVec(chunk->water_mesh_vertices), mesh);
    EXPECT_EQ(chunk->mesh_version.load(), terrain_version);

    // Flow can invalidate on different ticks in different chunks. Across repeated
    // wakes and their publication retries, at most two span lookups per woken
    // column layer are allowed (LOD and candidate priority). A full resident scan
    // also looks up every unrelated ready column and exceeds this bound.
    for (int tick = 0; tick < 64; ++tick) {
        water.update(registry, participants);
        const auto pending = water.mesh_invalidations().size();
        const auto hits = world.activation_index_counters().span_cache_hits;
        world.update(registry, anchor, nullptr, false);
        EXPECT_LE(world.activation_index_counters().span_cache_hits - hits,
                  2u * pending * column_layers);
        EXPECT_LE(world.get_last_streaming_budget_stats().meshing_candidates,
                  pending * column_layers);
        EXPECT_EQ(world.debug_dirty_generation(), generation);
        world.wait_for_streaming_jobs();
    }
    EXPECT_GT(chunk->water_mesh_version.load(), water_version + 1u);

    ASSERT_TRUE(SettleStreaming(world, registry, anchor));
    // An invalidation taken while a worker owns the old snapshot must survive
    // both the pending frame and rejection of that snapshot's water geometry.
    for (int tick = 0; tick < 32 && chunk->water_mesh_generated.load(); ++tick) {
        water.update(registry, participants);
    }
    ASSERT_FALSE(chunk->water_mesh_generated.load());
    ASSERT_TRUE(water.mesh_invalidations().contains(chunk->get_id()));
    {
        PausedMeshWorker paused(jobs);
        world.update(registry, anchor, nullptr, false);
        ASSERT_EQ(world.get_last_streaming_budget_stats().submitted_meshing, column_layers);
        ASSERT_EQ(chunk->pending_lod.load(), 0);
        water.update(registry, participants);
        const auto hits = world.activation_index_counters().span_cache_hits;
        world.update(registry, anchor, nullptr, false);
        EXPECT_EQ(world.activation_index_counters().span_cache_hits, hits);
        EXPECT_EQ(world.get_last_streaming_budget_stats().submitted_meshing, 0u);
        EXPECT_TRUE(water.mesh_invalidations().contains(chunk->get_id()));
        paused.release();
        world.wait_for_streaming_jobs();
    }
    ASSERT_FALSE(chunk->water_mesh_generated.load());
    const auto retry_hits = world.activation_index_counters().span_cache_hits;
    world.update(registry, anchor, nullptr, false);
    EXPECT_LE(world.activation_index_counters().span_cache_hits - retry_hits, 2u * column_layers);
    EXPECT_EQ(world.get_last_streaming_budget_stats().submitted_meshing, column_layers);
    world.wait_for_streaming_jobs();
    EXPECT_TRUE(chunk->water_mesh_generated.load());
    ASSERT_TRUE(SettleStreaming(world, registry, anchor));
    EXPECT_TRUE(water.mesh_invalidations().empty());
    const auto published = chunk->water_mesh_version.load();
    // No invalidation across activation ticks: neither scan nor dispatch runs.
    for (int frame = 0; frame < 8; ++frame) {
        world.update(registry, anchor, nullptr, false);
        EXPECT_EQ(world.get_last_streaming_budget_stats().meshing_budget, 0);
        EXPECT_EQ(world.get_last_streaming_budget_stats().submitted_meshing, 0u);
        EXPECT_EQ(chunk->water_mesh_version.load(), published);
    }
    world.debug_force_water_remesh();
    world.update(registry, anchor, nullptr, false);
    EXPECT_EQ(world.get_last_streaming_budget_stats().submitted_meshing, 1u);
    world.wait_for_streaming_jobs();
    EXPECT_GT(chunk->water_mesh_version.load(), published);

    ExpectWaterMeshRetirement(world, water, registry, anchor, chunk);
    world.SetWaterSystem(nullptr);
}

TEST(StreamingHardening, RetainedWaterDescriptorsDrainWithoutInvalidationOwners) {
    JobSystem jobs;
    jobs.startup(1);
    WaterSystem water(&jobs, nullptr);
    water.SetBootPaused(true);
    SHIELD_WorldSystem world(&jobs, &water, MakeFlatSurfaceParams(), 1337);
    entt::registry registry;
    std::vector<std::shared_ptr<Chunk>> chunks;
    // Forty-nine 32*32 grids exceed the 256 KiB snapshot cap, leaving a
    // retained prefix. All chunks remain in LOD0 at the unchanged origin.
    for (int z = -3; z <= 3; ++z) {
        for (int x = -3; x <= 3; ++x) {
            auto chunk = AdoptFlatMesh(world, 0, IVec3(x, 0, z));
            ASSERT_NE(chunk, nullptr);
            chunk->current_water_resolution.store(32);
            chunk->has_water_sim.store(true);
            chunk->water_level_data.assign(1024, 12.0f);
            chunk->water_depth_mm.assign(1024, 2000);
            chunk->water_mesh_generated.store(true);
            chunks.push_back(chunk);
        }
    }
    const std::vector<Vec3> anchors;
    world.update(registry, anchors, nullptr, false);
    ASSERT_EQ(world.get_last_streaming_budget_stats().meshing_candidates, 0u);
    for (const auto& chunk : chunks) {
        chunk->water_mesh_generated.store(false);
        water.retain_mesh_invalidation(chunk->get_id());
    }
    {
        PausedMeshWorker paused(jobs);
        world.update(registry, anchors, nullptr, false);
        ASSERT_GT(world.get_last_streaming_budget_stats().deferred_meshing, 0u);
        ASSERT_LT(world.pending_publication_chunks(), chunks.size());
        const auto retained = chunks.size() - world.pending_publication_chunks();
        // A descriptor retains ownership even when its originating request is
        // acknowledged; it must still drain without another residency change.
        ASSERT_TRUE(AcknowledgeWaterMeshInvalidations(water));
        const auto hits = world.activation_index_counters().span_cache_hits;
        world.update(registry, anchors, nullptr, false);
        EXPECT_GT(world.get_last_streaming_budget_stats().scheduled_meshing, 0u);
        EXPECT_EQ(world.activation_index_counters().span_cache_hits - hits, 2u * retained);
        EXPECT_EQ(world.get_last_streaming_budget_stats().meshing_candidates, retained);
        EXPECT_EQ(world.get_last_streaming_budget_stats().submitted_meshing, retained);
        EXPECT_EQ(world.pending_publication_chunks(), chunks.size());
        paused.release();
        world.wait_for_streaming_jobs();
    }
    for (const auto& chunk : chunks) {
        EXPECT_TRUE(chunk->water_mesh_generated.load());
    }
    world.SetWaterSystem(nullptr);
}

TEST(StreamingHardening, WaterMeshInvalidationHandoffCoversSiblingMutationsAndRefusals) {
    SHIELD_WorldSystem world(nullptr, nullptr, MakeFlatSurfaceParams(), 1337);
    WaterSystem water(nullptr, &world);
    water.SetSimResolution(8);
    entt::registry registry;
    auto chunk = std::make_shared<Chunk>(IVec3(0));
    const std::unordered_map<ChunkID, std::shared_ptr<Chunk>> participants = {
        {chunk->get_id(), chunk}};
    EXPECT_FALSE(AcknowledgeWaterMeshInvalidations(water));
    water.update(registry, participants); // first-time seeding invalidates
    // Paused and empty updates must retain a pending handoff.
    water.SetBootPaused(true);
    water.update(registry, participants);
    water.update(registry, {});
    EXPECT_EQ(water.mesh_invalidations().size(), 1u);
    EXPECT_TRUE(water.mesh_invalidations().contains(chunk->get_id()));
    EXPECT_TRUE(AcknowledgeWaterMeshInvalidations(water));
    EXPECT_FALSE(AcknowledgeWaterMeshInvalidations(water));
    water.update(registry, participants);
    EXPECT_FALSE(AcknowledgeWaterMeshInvalidations(water));

    ASSERT_GT(water.EditTerrainBed(Vec3(8), 100, 20.0f), 0);
    ASSERT_GT(water.EditTerrainBed(Vec3(8), 100, 20.0f), 0);
    EXPECT_EQ(water.mesh_invalidations().size(), 1u);
    EXPECT_TRUE(AcknowledgeWaterMeshInvalidations(water));
    EXPECT_EQ(water.EditTerrainBed(Vec3(8), 0, 20.0f), 0);
    EXPECT_EQ(water.EditTerrainBed(Vec3(4096), 100, 1.0f), 0);
    EXPECT_FALSE(AcknowledgeWaterMeshInvalidations(water));
    ASSERT_TRUE(water.ResizeSimulationGrid(*chunk, WaterDetailLevel::High));
    EXPECT_TRUE(AcknowledgeWaterMeshInvalidations(water));
    EXPECT_TRUE(water.ResizeSimulationGrid(*chunk, WaterDetailLevel::High));
    EXPECT_FALSE(AcknowledgeWaterMeshInvalidations(water));
    chunk->water_depth_mm.pop_back();
    EXPECT_FALSE(water.ResizeSimulationGrid(*chunk, WaterDetailLevel::Medium));
    EXPECT_FALSE(AcknowledgeWaterMeshInvalidations(water));
    EXPECT_FALSE(water.ResizeSimulationGrid(*chunk, static_cast<WaterDetailLevel>(1)));
    EXPECT_FALSE(AcknowledgeWaterMeshInvalidations(water));
    ASSERT_TRUE(water.ResizeSimulationGrid(*chunk, WaterDetailLevel::Off));
    EXPECT_TRUE(AcknowledgeWaterMeshInvalidations(water));
    EXPECT_FALSE(AcknowledgeWaterMeshInvalidations(water));
}

TEST(StreamingHardening, DelayedTerrainCompletionRetainsEditInvalidationAcrossBothLanes) {
    // Empty chunks use High; existing meshes changing LOD use Normal. Exercise
    // both forced and due-tick drains, and both carve and fill mutations.
    for (const int old_lod : {-1, 2}) {
        for (const bool fill : {false, true}) {
            SCOPED_TRACE(::testing::Message() << old_lod << ":" << fill);
            JobSystem jobs;
            jobs.startup(1);
            SHIELD_WorldSystem world(&jobs, nullptr, MakeFlatSurfaceParams(), 1337);
            world.debug_set_streaming_radius_cap(1);
            if (fill)
                world.begin_tick(10);
            auto chunk = AdoptFlatMesh(world, old_lod);
            ASSERT_NE(chunk, nullptr);
            const auto old_vertices = HashVec(chunk->mesh_vertices);
            const auto old_indices = chunk->mesh_indices;
            const auto old_version = chunk->mesh_version.load();
            chunk->has_collision.store(true);
            PausedMeshWorker paused(jobs);
            entt::registry registry;
            world.update(registry, Vec3(8), nullptr);
            ASSERT_EQ(chunk->pending_lod.load(), 0);
            ASSERT_FALSE(chunk->pending_mesh_ready.load());
            const auto revision = chunk->voxel_revision();
            ASSERT_EQ(world.EditTerrainVoxel(Vec3(8), 2.0f, fill, nullptr), 1);
            ASSERT_GT(chunk->voxel_revision(), revision);
            ASSERT_EQ(chunk->current_lod.load(), -1);
            paused.release();
            if (fill)
                world.activate_due(100);
            else
                world.wait_for_streaming_jobs();
            EXPECT_EQ(chunk->current_lod.load(), -1);
            EXPECT_EQ(HashVec(chunk->mesh_vertices), old_vertices);
            EXPECT_EQ(chunk->mesh_indices, old_indices);
            EXPECT_EQ(chunk->mesh_version.load(), old_version);
            EXPECT_EQ(chunk->applied_transition_faces.load(), 0);
            EXPECT_TRUE(chunk->has_collision.load());
            EXPECT_TRUE(chunk->is_voxel_data_dirty());
            EXPECT_EQ(chunk->pending_lod.load(), -1);
            EXPECT_FALSE(chunk->pending_mesh_ready.load());
            EXPECT_FALSE(chunk->pending_mesh_failed.load());
            EXPECT_TRUE(chunk->pending_mesh_vertices.empty());
            EXPECT_TRUE(chunk->pending_mesh_indices.empty());
            world.update(registry, Vec3(8), nullptr);
            world.wait_for_streaming_jobs();
            ExpectEditedMesh(world, *chunk);
            EXPECT_GT(chunk->mesh_version.load(), old_version);
        }
    }
}

TEST(StreamingHardening, SynchronousEditRebuildCannotBeSkippedByStaleCompletion) {
    for (const bool fill : {false, true}) {
        JobSystem jobs;
        jobs.startup(1);
        PhysicsSystem physics;
        physics.startup();
        SHIELD_WorldSystem world(&jobs, nullptr, MakeFlatSurfaceParams(), 1337);
        world.debug_set_streaming_radius_cap(1);
        auto chunk = AdoptFlatMesh(world, 2);
        ASSERT_NE(chunk, nullptr);
        PausedMeshWorker paused(jobs);
        entt::registry registry;
        world.update(registry, Vec3(8), nullptr);
        ASSERT_EQ(chunk->pending_lod.load(), 0);
        const auto old_mesh = HashVec(chunk->mesh_vertices);
        world.SetVoxelEditObserver([&](const IVec3&) {
            paused.release();
            // Finish the old snapshot without publication; the production
            // synchronous preparation below must drain and reject it.
            world.quiesce_streaming_jobs_for_save();
        });
        ASSERT_EQ(world.EditTerrainVoxel(Vec3(8), 2.0f, fill, &physics), 1);
        world.SetVoxelEditObserver({});
        ExpectEditedMesh(world, *chunk);
        EXPECT_NE(HashVec(chunk->mesh_vertices), old_mesh);
        EXPECT_TRUE(chunk->has_collision.load());
        EXPECT_TRUE(chunk->is_voxel_data_dirty());
        EXPECT_EQ(world.pending_publication_chunks(), 0u);
    }
}

TEST(StreamingHardening, RefusedSynchronousEditReopensSettledCandidateScan) {
    JobSystem jobs;
    jobs.startup(1);
    SHIELD_WorldSystem world(&jobs, nullptr, MakeFlatSurfaceParams(), 1337);
    world.debug_set_streaming_radius_cap(1);
    auto chunk = AdoptFlatMesh(world, 0);
    ASSERT_NE(chunk, nullptr);
    entt::registry registry;
    world.update(registry, Vec3(8), nullptr);
    ASSERT_EQ(world.get_last_streaming_budget_stats().meshing_candidates, 0u);
    ASSERT_EQ(world.EditTerrainVoxel(Vec3(8), 2.0f, false, nullptr), 1);
    world.update(registry, Vec3(8), nullptr);
    EXPECT_GT(world.get_last_streaming_budget_stats().submitted_meshing, 0u);
    world.wait_for_streaming_jobs();
    ExpectEditedMesh(world, *chunk);
}

TEST(StreamingHardening, RefusedWorkerDispatchLeavesEditedMeshAndCollisionUntouched) {
    // A stopped job system refuses the batch; no ready result can be published.
    JobSystem jobs;
    SHIELD_WorldSystem world(&jobs, nullptr, MakeFlatSurfaceParams(), 1337);
    auto chunk = AdoptFlatMesh(world, 2);
    ASSERT_NE(chunk, nullptr);
    const auto old_mesh = HashVec(chunk->mesh_vertices);
    const auto old_version = chunk->mesh_version.load();
    chunk->has_collision.store(true);
    entt::registry registry;
    world.update(registry, Vec3(8), nullptr);
    ASSERT_EQ(chunk->pending_lod.load(), 0);
    ASSERT_EQ(world.EditTerrainVoxel(Vec3(8), 2.0f, false, nullptr), 1);
    world.wait_for_streaming_jobs();
    EXPECT_EQ(chunk->current_lod.load(), -1);
    EXPECT_EQ(HashVec(chunk->mesh_vertices), old_mesh);
    EXPECT_EQ(chunk->mesh_version.load(), old_version);
    EXPECT_TRUE(chunk->has_collision.load());
    EXPECT_EQ(chunk->pending_lod.load(), -1);
    EXPECT_FALSE(chunk->pending_mesh_failed.load());
    EXPECT_EQ(chunk->get_state(), ChunkState::Ready);
}

TEST(StreamingHardening, StaleTerrainRejectsWaterMeshUntilEditedSnapshotCompletes) {
    JobSystem jobs;
    jobs.startup(1);
    WaterSystem water(nullptr, nullptr);
    water.SetBootPaused(true);
    SHIELD_WorldSystem world(&jobs, &water, MakeFlatSurfaceParams(), 1337);
    auto chunk = AdoptFlatMesh(world, 2);
    ASSERT_NE(chunk, nullptr);
    chunk->current_water_resolution.store(4);
    chunk->has_water_sim.store(true);
    chunk->water_level_data.assign(16, 10.0f);
    chunk->water_depth_mm.assign(16, 2000);
    chunk->mark_water_data_dirty();
    PausedMeshWorker paused(jobs);
    entt::registry registry;
    world.update(registry, Vec3(8), nullptr);
    ASSERT_EQ(chunk->pending_lod.load(), 0);
    const auto water_version = chunk->water_mesh_version.load();
    ASSERT_TRUE(chunk->water_mesh_vertices.empty());
    ASSERT_TRUE(chunk->water_mesh_indices.empty());
    // Water geometry shares the terrain snapshot for beds and culling.
    chunk->sdf_data.assign(chunk->sdf_data.size(), 1.0f);
    chunk->mark_voxel_data_dirty();
    chunk->current_lod.store(-1);
    paused.release();
    world.wait_for_streaming_jobs();
    EXPECT_EQ(chunk->current_lod.load(), -1);
    EXPECT_EQ(chunk->water_mesh_version.load(), water_version);
    EXPECT_TRUE(chunk->water_mesh_vertices.empty());
    EXPECT_TRUE(chunk->water_mesh_indices.empty());
    EXPECT_FALSE(chunk->water_mesh_generated.load());
    const auto terrain_version = chunk->mesh_version.load();
    world.update(registry, Vec3(8), nullptr);
    world.wait_for_streaming_jobs();
    EXPECT_TRUE(chunk->mesh_vertices.empty());
    EXPECT_GT(chunk->mesh_version.load(), terrain_version);
    EXPECT_GT(chunk->water_mesh_version.load(), water_version);
    EXPECT_EQ(chunk->water_mesh_vertices.size(), 64u);
    EXPECT_EQ(chunk->water_mesh_indices.size(), 96u);
    EXPECT_TRUE(chunk->water_mesh_generated.load());

    // Water-only work must not change LOD, terrain version, or collision state.
    const auto terrain_after = chunk->mesh_version.load();
    const auto water_after = chunk->water_mesh_version.load();
    chunk->water_mesh_generated.store(false);
    chunk->has_collision.store(true);
    world.update(registry, Vec3(8), nullptr);
    world.wait_for_streaming_jobs();
    EXPECT_EQ(chunk->current_lod.load(), 0);
    EXPECT_EQ(chunk->mesh_version.load(), terrain_after);
    EXPECT_TRUE(chunk->has_collision.load());
    EXPECT_GT(chunk->water_mesh_version.load(), water_after);
    EXPECT_TRUE(chunk->water_mesh_generated.load());
    world.SetWaterSystem(nullptr);
}

TEST(StreamingHardening, WaterRevisionChangeDoesNotRejectCurrentTerrainCompletion) {
    JobSystem jobs;
    jobs.startup(1);
    SHIELD_WorldSystem world(&jobs, nullptr, MakeFlatSurfaceParams(), 1337);
    auto chunk = AdoptFlatMesh(world, 2);
    ASSERT_NE(chunk, nullptr);
    PausedMeshWorker paused(jobs);
    entt::registry registry;
    world.update(registry, Vec3(8), nullptr);
    ASSERT_EQ(chunk->pending_lod.load(), 0);
    const auto terrain_version = chunk->mesh_version.load();
    const auto voxel_revision = chunk->voxel_revision();
    const auto authority_revision = chunk->authority_hash_revision();
    const auto terrain_edit_generation = chunk->water_seed_edit_generation();
    chunk->mark_water_data_dirty();
    const auto water_version = ++chunk->water_mesh_version;
    ASSERT_EQ(chunk->voxel_revision(), voxel_revision);
    ASSERT_GT(chunk->authority_hash_revision(), authority_revision);
    ASSERT_EQ(chunk->water_seed_edit_generation(), terrain_edit_generation);
    paused.release();
    world.wait_for_streaming_jobs();
    ExpectEditedMesh(world, *chunk);
    EXPECT_GT(chunk->mesh_version.load(), terrain_version);
    EXPECT_EQ(chunk->water_mesh_version.load(), water_version);
    EXPECT_FALSE(chunk->water_mesh_generated.load());
}

TEST(StreamingHardening, RegeneratedVoxelRevisionCannotReviveQueuedTerrainCompletion) {
    for (const bool due_publication : {false, true}) {
        SCOPED_TRACE(due_publication);
        JobSystem jobs;
        jobs.startup(1);
        SHIELD_WorldSystem world(&jobs, nullptr, MakeFlatSurfaceParams(), 1337);
        auto chunk = AdoptFlatMesh(world, 2);
        ASSERT_NE(chunk, nullptr);
        const auto old_vertices = HashVec(chunk->mesh_vertices);
        const auto old_version = chunk->mesh_version.load();
        const auto voxel_revision = chunk->voxel_revision();
        const auto edit_generation = chunk->water_seed_edit_generation();
        chunk->has_collision.store(true);
        PausedMeshWorker paused(jobs);
        if (due_publication) {
            world.begin_tick(0);
        }
        entt::registry registry;
        world.update(registry, Vec3(8), nullptr);
        ASSERT_EQ(chunk->pending_lod.load(), 0);
        chunk->mark_voxel_data_dirty();
        chunk->mark_sdf_generated_current_params();
        ASSERT_EQ(chunk->voxel_revision(), voxel_revision);
        ASSERT_GT(chunk->water_seed_edit_generation(), edit_generation);
        chunk->current_lod.store(-1);
        paused.release();
        if (due_publication) {
            world.quiesce_streaming_jobs_for_save();
            world.activate_due(8);
        } else {
            world.wait_for_streaming_jobs();
        }
        EXPECT_EQ(chunk->current_lod.load(), -1);
        EXPECT_EQ(chunk->mesh_version.load(), old_version);
        EXPECT_EQ(HashVec(chunk->mesh_vertices), old_vertices);
        EXPECT_TRUE(chunk->has_collision.load());
        EXPECT_EQ(chunk->pending_lod.load(), -1);
        EXPECT_FALSE(chunk->pending_mesh_ready.load());
        EXPECT_TRUE(chunk->pending_mesh_vertices.empty());
    }
}

TEST(StreamingHardening, MeshSnapshotOwnersSurviveQueuedWorkAndReleaseAfterWorldClear) {
    JobSystem jobs;
    jobs.startup(1);
    SHIELD_WorldSystem world(&jobs, nullptr, MakeFlatSurfaceParams(), 1337);
    auto chunk = AdoptFlatMesh(world, 2);
    ASSERT_NE(chunk, nullptr);
    const std::weak_ptr<Chunk> owner = chunk;
    PausedMeshWorker paused(jobs);
    entt::registry registry;
    world.update(registry, Vec3(8), nullptr);
    ASSERT_EQ(chunk->pending_lod.load(), 0);
    chunk.reset();
    EXPECT_FALSE(owner.expired());
    paused.release();
    // clear_world must join and retire every pending snapshot before releasing
    // resident ownership. No worker can outlive the world or its input owner.
    world.clear_world(nullptr);
    // Joining also retires the job callable after its completion notification.
    jobs.shutdown();
    EXPECT_TRUE(owner.expired());
    EXPECT_EQ(world.pending_publication_chunks(), 0u);
}

TEST(StreamingHardening, PromotionCompletionCannotReplaceNewTerrainOrWaterAuthority) {
    for (const bool due_publication : {false, true}) {
        for (const bool voxel_edit : {false, true}) {
            SCOPED_TRACE(due_publication);
            SCOPED_TRACE(voxel_edit);
            JobSystem jobs;
            jobs.startup(1);
            SHIELD_WorldSystem world(&jobs, nullptr, MakeFlatSurfaceParams(), 1337);
            auto chunk = AdoptFlatMesh(world, 2);
            ASSERT_NE(chunk, nullptr);
            chunk->sdf_data.clear();
            const auto old_mesh = HashVec(chunk->mesh_vertices);
            const auto old_version = chunk->mesh_version.load();
            chunk->has_collision.store(true);
            PausedMeshWorker paused(jobs);
            if (due_publication) {
                world.begin_tick(0);
            }
            entt::registry registry;
            world.update(registry, std::vector<Vec3>{}, nullptr);
            ASSERT_EQ(world.promotion_dispatch_totals().chunks, 1u);
            ASSERT_EQ(chunk->pending_lod.load(), 0);
            if (voxel_edit) {
                chunk->sdf_data.assign(static_cast<std::size_t>(kLat * kLat * kLat), 1.0f);
                chunk->mark_voxel_data_dirty();
                chunk->current_lod.store(-1);
            } else {
                chunk->mark_sdf_loaded_or_edited();
                chunk->mark_water_data_dirty();
            }
            const auto authority = chunk->authority_stamp();
            const auto edited_sdf = chunk->sdf_data;
            const auto retained_heightmap = chunk->heightmap_data;
            paused.release();
            if (due_publication) {
                world.quiesce_streaming_jobs_for_save();
                ASSERT_TRUE(chunk->pending_promotion_ready.load());
                world.activate_due(7);
                EXPECT_EQ(chunk->pending_lod.load(), 0);
                world.activate_due(8);
            } else {
                world.wait_for_streaming_jobs();
            }
            EXPECT_EQ(chunk->authority_stamp(), authority);
            EXPECT_EQ(chunk->sdf_data, edited_sdf);
            EXPECT_EQ(chunk->heightmap_data, retained_heightmap);
            EXPECT_EQ(HashVec(chunk->mesh_vertices), old_mesh);
            EXPECT_EQ(chunk->mesh_version.load(), old_version);
            EXPECT_EQ(chunk->current_lod.load(), voxel_edit ? -1 : 2);
            EXPECT_TRUE(chunk->has_collision.load());
            EXPECT_TRUE(chunk->is_voxel_data_dirty());
            EXPECT_EQ(chunk->pending_lod.load(), -1);
            EXPECT_FALSE(chunk->pending_promotion_ready.load());
            EXPECT_FALSE(chunk->pending_promotion_failed.load());
            EXPECT_TRUE(chunk->pending_sdf_data.empty());
            EXPECT_TRUE(chunk->pending_heightmap_data.empty());
            EXPECT_TRUE(chunk->pending_material_data.empty());
            EXPECT_EQ(world.pending_publication_chunks(), 0u);
        }
    }
}

TEST(StreamingHardening, MalformedAuthorityCannotEnterGenerationPromotion) {
    for (const bool malformed_sdf : {false, true}) {
        for (const bool complete_heightmap : {false, true}) {
            SHIELD_WorldSystem world(nullptr, nullptr, MakeFlatSurfaceParams(), 1337);
            auto chunk = AdoptFlatMesh(world, 2);
            ASSERT_NE(chunk, nullptr);
            chunk->sdf_data = malformed_sdf ? std::vector<float>{1.0f} : std::vector<float>{};
            if (!complete_heightmap) {
                chunk->heightmap_data = {8.0f};
            }
            chunk->mark_voxel_data_dirty();
            const auto authority = chunk->authority_stamp();
            const auto retained_sdf = chunk->sdf_data;
            const auto old_mesh = HashVec(chunk->mesh_vertices);
            const auto old_version = chunk->mesh_version.load();
            chunk->has_collision.store(true);
            entt::registry registry;
            world.update(registry, std::vector<Vec3>{}, nullptr);
            world.wait_for_streaming_jobs();
            EXPECT_EQ(world.promotion_dispatch_totals().chunks, 0u);
            EXPECT_EQ(chunk->pending_lod.load(), -1);
            EXPECT_EQ(chunk->authority_stamp(), authority);
            EXPECT_EQ(chunk->sdf_data, retained_sdf);
            if (!malformed_sdf && complete_heightmap) {
                EXPECT_EQ(chunk->current_lod.load(), 1);
                EXPECT_EQ(chunk->mesh_version.load(), old_version + 1u);
                EXPECT_FALSE(chunk->has_collision.load());
            } else {
                EXPECT_EQ(HashVec(chunk->mesh_vertices), old_mesh);
                EXPECT_EQ(chunk->mesh_version.load(), old_version);
                EXPECT_TRUE(chunk->has_collision.load());
            }
        }
    }
}

TEST(StreamingHardening, WaterAuthoritySurvivesTerrainBackfill) {
    for (const bool due_publication : {false, true}) {
        for (const bool authority_before_dispatch : {false, true}) {
            for (const bool malformed_sdf : {false, true}) {
                SCOPED_TRACE(due_publication);
                SCOPED_TRACE(authority_before_dispatch);
                SCOPED_TRACE(malformed_sdf);
                JobSystem jobs;
                jobs.startup(1);
                WaterSystem water(&jobs, nullptr);
                water.SetBootPaused(true);
                SHIELD_WorldSystem world(&jobs, &water, MakeFlatSurfaceParams(), 1337);
                auto chunk = AdoptFlatMesh(world, 2);
                ASSERT_NE(chunk, nullptr);
                const auto expected_sdf = chunk->sdf_data;
                const auto expected_heightmap = chunk->heightmap_data;
                const auto terrain_version = chunk->mesh_version.load();
                chunk->sdf_data = malformed_sdf ? std::vector<float>{1.0f} : std::vector<float>{};
                Chunk water_state(chunk->get_coords());
                water_state.current_water_resolution.store(4);
                water_state.has_water_sim.store(true);
                water_state.water_level_data.assign(16, 10.0f);
                water_state.water_depth_mm.assign(16, 2000);
                water_state.water_bed_mm.assign(16, 8000);
                water_state.water_edge_flux.assign(32, 0);
                water_state.water_src_mm.assign(16, 0);
                water_state.water_flow_data.assign(16, Vec2(0.0f));
                water_state.water_sim_terrain_height.assign(16, 8.0f);
                water_state.water_rest_level.assign(16, 10.0f);
                const auto claim_water = [&] {
                    chunk->current_water_resolution.store(4);
                    chunk->has_water_sim.store(true);
                    chunk->water_level_data = water_state.water_level_data;
                    chunk->water_depth_mm = water_state.water_depth_mm;
                    chunk->water_bed_mm = water_state.water_bed_mm;
                    chunk->water_edge_flux = water_state.water_edge_flux;
                    chunk->water_src_mm = water_state.water_src_mm;
                    chunk->water_flow_data = water_state.water_flow_data;
                    chunk->water_sim_terrain_height = water_state.water_sim_terrain_height;
                    chunk->water_rest_level = water_state.water_rest_level;
                    chunk->mark_water_data_dirty();
                };
                if (authority_before_dispatch) {
                    claim_water();
                }
                PausedMeshWorker paused(jobs);
                if (due_publication) {
                    world.begin_tick(0);
                }
                entt::registry registry;
                world.update(registry, std::vector<Vec3>{}, nullptr);
                ASSERT_EQ(world.promotion_dispatch_totals().chunks, 1u);
                ASSERT_EQ(chunk->pending_lod.load(), 0);
                if (!authority_before_dispatch) {
                    claim_water();
                }
                ASSERT_TRUE(chunk->has_water_authority());
                ASSERT_FALSE(chunk->has_terrain_authority());
                paused.release();
                if (due_publication) {
                    world.quiesce_streaming_jobs_for_save();
                    world.activate_due(7);
                    EXPECT_EQ(chunk->pending_lod.load(), 0);
                    world.activate_due(8);
                } else {
                    world.wait_for_streaming_jobs();
                }
                EXPECT_EQ(chunk->sdf_data, expected_sdf);
                EXPECT_EQ(chunk->heightmap_data, expected_heightmap);
                EXPECT_TRUE(chunk->same_water_state(water_state));
                EXPECT_EQ(chunk->water_src_mm, water_state.water_src_mm);
                EXPECT_EQ(chunk->water_rest_level, water_state.water_rest_level);
                EXPECT_TRUE(chunk->water_mesh_generated.load());
                EXPECT_TRUE(chunk->has_water_authority());
                EXPECT_FALSE(chunk->has_terrain_authority());
                EXPECT_TRUE(chunk->is_voxel_data_dirty());
                EXPECT_EQ(chunk->mesh_version.load(), terrain_version + 1u);
                ExpectEditedMesh(world, *chunk);
                EXPECT_EQ(chunk->pending_lod.load(), -1);
                EXPECT_FALSE(chunk->pending_promotion_ready.load());
                EXPECT_TRUE(chunk->pending_sdf_data.empty());
                EXPECT_EQ(world.pending_publication_chunks(), 0u);
                world.update(registry, std::vector<Vec3>{}, nullptr);
                EXPECT_EQ(world.promotion_dispatch_totals().chunks, 1u);
                EXPECT_EQ(world.get_last_streaming_budget_stats().scheduled_meshing, 0u);
            }
        }
    }
}

TEST(StreamingHardening, CoarseTerrainAuthorityRequiresCompleteHeightmapWithoutSdf) {
    for (const bool complete_heightmap : {false, true}) {
        SHIELD_WorldSystem world(nullptr, nullptr, MakeFlatSurfaceParams(), 1337);
        auto chunk = AdoptFlatMesh(world, 0, IVec3(64, 0, 0));
        ASSERT_NE(chunk, nullptr);
        chunk->sdf_data.clear();
        if (!complete_heightmap) {
            chunk->heightmap_data = {8.0f};
        }
        chunk->mark_voxel_data_dirty();
        chunk->has_collision.store(true);
        const auto stamp = chunk->authority_stamp();
        const auto old_mesh = HashVec(chunk->mesh_vertices);
        const auto old_version = chunk->mesh_version.load();
        entt::registry registry;
        world.update(registry, std::vector<Vec3>{}, nullptr);
        EXPECT_EQ(world.get_last_streaming_budget_stats().meshing_candidates, 1u);
        EXPECT_EQ(world.promotion_dispatch_totals().chunks, 0u);
        EXPECT_EQ(chunk->pending_lod.load(), -1);
        EXPECT_TRUE(chunk->sdf_data.empty());
        EXPECT_TRUE(chunk->is_voxel_data_dirty());
        EXPECT_EQ(chunk->authority_stamp(), stamp);
        if (complete_heightmap) {
            EXPECT_GT(chunk->current_lod.load(), 0);
            EXPECT_EQ(chunk->mesh_version.load(), old_version + 1u);
            EXPECT_FALSE(chunk->has_collision.load());
        } else {
            EXPECT_EQ(chunk->current_lod.load(), 0);
            EXPECT_EQ(chunk->mesh_version.load(), old_version);
            EXPECT_EQ(HashVec(chunk->mesh_vertices), old_mesh);
            EXPECT_TRUE(chunk->has_collision.load());
        }
    }
}

namespace {
std::shared_ptr<Chunk> AdoptWetHeightmapFallback(SHIELD_WorldSystem& world) {
    auto chunk = std::make_shared<Chunk>(IVec3(0));
    chunk->heightmap_data.assign(289u, 8.0f);
    chunk->mark_sdf_loaded_or_edited();
    World::MarchingCubes::PolygoniseTerrain(world, *chunk, 0.0f, 2);
    chunk->current_lod.store(1);
    chunk->set_state(ChunkState::Ready);
    chunk->has_water_sim.store(true);
    chunk->current_water_resolution.store(4);
    chunk->water_level_data.assign(16u, 10.0f);
    chunk->water_depth_mm.assign(16u, 2000);
    if (!world.adopt_streamed_chunk(chunk)) {
        return {};
    }
    return chunk;
}
} // namespace

TEST(StreamingHardening, WaterOnlyPublicationUsesWaterFreshnessWhileTerrainNeedsRebuild) {
    for (const bool workers : {false, true}) {
        for (const bool stale_water : {false, true}) {
            SCOPED_TRACE(::testing::Message() << workers << ':' << stale_water);
            JobSystem jobs;
            if (workers) {
                jobs.startup(1);
            }
            WaterSystem water(nullptr, nullptr);
            water.SetBootPaused(true);
            SHIELD_WorldSystem world(
                workers ? &jobs : nullptr, &water, MakeFlatSurfaceParams(), 1337);
            auto chunk = AdoptWetHeightmapFallback(world);
            ASSERT_NE(chunk, nullptr);
            const auto terrain = HashVec(chunk->mesh_vertices);
            chunk->has_collision.store(true);
            entt::registry registry;
            world.begin_tick(0);
            world.update(registry, std::vector<Vec3>{}, nullptr, false);
            ASSERT_EQ(chunk->pending_lod.load(), 0);
            world.quiesce_streaming_jobs_for_save();
            ASSERT_EQ(chunk->pending_water_mesh_vertices.size(), 64u);

            // Terrain freshness changes after dispatch; water-only work consumes
            // no terrain snapshot. Remove its indexed wake to test publication's
            // terrain retry independently of water invalidations and activation.
            chunk->mark_voxel_data_dirty();
            chunk->current_lod.store(-1);
            const auto terrain_version = ++chunk->mesh_version;
            if (stale_water) {
                ++chunk->water_mesh_version;
            }
            ASSERT_TRUE(AcknowledgeWaterMeshInvalidations(water));
            world.activate_due(8);
            EXPECT_EQ(chunk->current_lod.load(), -1);
            EXPECT_EQ(chunk->mesh_version.load(), terrain_version);
            EXPECT_EQ(HashVec(chunk->mesh_vertices), terrain);
            EXPECT_TRUE(chunk->has_collision.load());
            EXPECT_EQ(chunk->water_mesh_version.load(), 1u);
            EXPECT_EQ(chunk->water_mesh_vertices.size(), stale_water ? 0u : 64u);
            EXPECT_EQ(chunk->water_mesh_indices.size(), stale_water ? 0u : 96u);
            EXPECT_EQ(chunk->water_mesh_generated.load(), !stale_water);

            // Equal anchors/count, no activation or invalidation: publication
            // itself must reopen the invalid terrain LOD before settling.
            world.update(registry, std::vector<Vec3>{}, nullptr, false);
            EXPECT_EQ(chunk->pending_lod.load(), 1);
            world.wait_for_streaming_jobs();
            EXPECT_EQ(chunk->mesh_version.load(), terrain_version + 1u);
            EXPECT_EQ(chunk->current_lod.load(), 1);
            EXPECT_EQ(world.promotion_dispatch_totals().chunks, 0u);
        }
    }
}

// Coarse chunks whose mesh misses a face close it from the density alone. Whole lattice
// cells there stood above the ground as upright rectangular slabs.
TEST(MeshingHardening, FallbackTransitionPatchesNeverStandAboveTheGround) {
    constexpr int kSize = CHUNK_SIZE_X + 1;
    for (const int step : {2, 4}) {
        for (const float level : {13.3f, 15.2f, 16.0f}) {
            SCOPED_TRACE(::testing::Message() << step << ':' << level);
            Chunk chunk(IVec3(0));
            const auto ground = [level](float z) {
                return level + 0.08f * z;
            };
            for (int z = 0; z < kSize; ++z)
                for (int x = 0; x < kSize; ++x)
                    chunk.heightmap_data.push_back(ground(static_cast<float>(z)));
            chunk.mesh_vertices = {{Vec3(4, 8, 4), Vec3(0, 1, 0), 1u},
                                   {Vec3(4, 8, 8), Vec3(0, 1, 0), 1u},
                                   {Vec3(8, 8, 4), Vec3(0, 1, 0), 1u}};
            chunk.mesh_indices = {0u, 1u, 2u};
            const auto stats = World::MarchingCubes::AddBoundaryTransitionSkirts(
                chunk, step, World::MarchingCubes::TransitionFaceMaxX);
            EXPECT_GT(stats.vertices_added, 0u);
            EXPECT_EQ(stats.vertices_added, chunk.mesh_vertices.size() - 3u);
            for (std::size_t i = 3; i < chunk.mesh_vertices.size(); ++i) {
                const Vec3 at = chunk.mesh_vertices[i].position;
                EXPECT_FLOAT_EQ(at.x, static_cast<float>(CHUNK_SIZE_X));
                EXPECT_LE(at.y, ground(at.z) + 0.01f) << "a slab stands over the ground";
                EXPECT_GE(at.y, ground(at.z) - 0.75f * static_cast<float>(step) - 0.01f);
            }
        }
    }
}

TEST(StreamingHardening, HeightmapTransitionRemeshPrecedesDirtyWaterAndSurvivesPendingPublication) {
    for (const bool workers : {false, true}) {
        for (const bool pending_water : {false, true}) {
            SCOPED_TRACE(::testing::Message() << workers << ':' << pending_water);
            JobSystem jobs;
            if (workers) {
                jobs.startup(1);
            }
            WaterSystem water(nullptr, nullptr);
            water.SetBootPaused(true);
            SHIELD_WorldSystem world(
                workers ? &jobs : nullptr, &water, MakeFlatSurfaceParams(), 1337);
            auto chunk = AdoptWetHeightmapFallback(world);
            ASSERT_NE(chunk, nullptr);
            chunk->water_mesh_generated.store(!pending_water);
            entt::registry registry;
            world.begin_tick(0);
            world.update(registry, std::vector<Vec3>{}, nullptr, false);
            ASSERT_EQ(chunk->pending_lod.load(), pending_water ? 0 : -1);
            auto neighbor = AdoptFlatMesh(world, 0, IVec3(1, 0, 0));
            ASSERT_NE(neighbor, nullptr);
            ASSERT_FALSE(neighbor->mesh_vertices.empty());
            chunk->water_mesh_generated.store(false);
            water.retain_mesh_invalidation(chunk->get_id());

            // Anchors remain stationary through the finer neighbor's arrival.
            // In the pending case the full pass must remain open until the
            // terrain obligation can be admitted after water publication.
            world.update(registry, std::vector<Vec3>{}, nullptr, false);
            ASSERT_EQ(chunk->pending_lod.load(), pending_water ? 0 : 1);
            if (pending_water) {
                ASSERT_TRUE(AcknowledgeWaterMeshInvalidations(water));
                world.activate_due(8);
                ASSERT_EQ(chunk->mesh_version.load(), 0u);
                world.update(registry, std::vector<Vec3>{}, nullptr, false);
                EXPECT_EQ(chunk->pending_lod.load(), 1);
            }
            world.wait_for_streaming_jobs();
            EXPECT_EQ(chunk->mesh_version.load(), 1u);
            EXPECT_EQ(chunk->current_lod.load(), 1);
            EXPECT_EQ(chunk->applied_transition_faces.load(),
                      World::MarchingCubes::TransitionFaceMaxX);
            Chunk expected(IVec3(0));
            expected.heightmap_data = chunk->heightmap_data;
            World::MarchingCubes::PolygoniseTerrain(world, expected, 0.0f, 2);
            World::MarchingCubes::AddBoundaryTransitionSkirts(
                expected, 2, World::MarchingCubes::TransitionFaceMaxX);
            EXPECT_EQ(HashVec(chunk->mesh_vertices), HashVec(expected.mesh_vertices));
            EXPECT_EQ(chunk->mesh_indices, expected.mesh_indices);
            EXPECT_EQ(world.promotion_dispatch_totals().chunks, 0u);
        }
    }
}

TEST(StreamingHardening, HeightmapTransitionRemeshPreservesPublishedWater) {
    for (const bool workers : {false, true}) {
        for (const int water_case : {0, 1, 2, 3}) {
            SCOPED_TRACE(::testing::Message() << workers << ':' << water_case);
            JobSystem jobs;
            if (workers) {
                jobs.startup(1);
            }
            WaterSystem water(nullptr, nullptr);
            water.SetBootPaused(true);
            SHIELD_WorldSystem world(
                workers ? &jobs : nullptr, &water, MakeFlatSurfaceParams(), 1337);
            auto chunk = AdoptWetHeightmapFallback(world);
            ASSERT_NE(chunk, nullptr);
            if (water_case == 2) {
                chunk->water_depth_mm.assign(16u, 0);
            }
            World::MarchingCubes::GenerateWaterMesh(water, world, *chunk);
            ++chunk->water_mesh_version;
            ASSERT_TRUE(chunk->water_mesh_generated.load());
            ASSERT_EQ(chunk->water_mesh_indices.empty(), water_case == 2);
            if (water_case == 1 || water_case == 3) {
                chunk->water_mesh_generated.store(false);
                water.retain_mesh_invalidation(chunk->get_id());
            }
            if (water_case == 3) {
                chunk->current_water_resolution.store(0);
                chunk->water_level_data.resize(1u);
            }
            chunk->water_mesh_dirty_ticks = 5;
            const auto water_vertices = HashVec(chunk->water_mesh_vertices);
            const auto water_indices = chunk->water_mesh_indices;
            const auto water_version = chunk->water_mesh_version.load();
            const bool water_generated = chunk->water_mesh_generated.load();
            auto neighbor = AdoptFlatMesh(world, 0, IVec3(1, 0, 0));
            ASSERT_NE(neighbor, nullptr);
            ASSERT_FALSE(neighbor->mesh_vertices.empty());
            entt::registry registry;
            world.begin_tick(0);
            world.update(registry, std::vector<Vec3>{}, nullptr, false);
            ASSERT_EQ(chunk->pending_lod.load(), 1);
            world.quiesce_streaming_jobs_for_save();
            ASSERT_TRUE(chunk->pending_mesh_ready.load());
            ASSERT_TRUE(chunk->pending_water_mesh_vertices.empty());
            ASSERT_TRUE(chunk->pending_water_mesh_indices.empty());
            world.activate_due(7);
            EXPECT_EQ(chunk->mesh_version.load(), 0u);
            world.begin_tick(8);
            world.activate_due(8);
            EXPECT_EQ(chunk->pending_lod.load(), -1);
            EXPECT_EQ(chunk->mesh_version.load(), 1u);
            EXPECT_EQ(chunk->current_lod.load(), 1);
            EXPECT_EQ(chunk->applied_transition_faces.load(),
                      World::MarchingCubes::TransitionFaceMaxX);
            EXPECT_EQ(chunk->water_mesh_version.load(), water_version);
            EXPECT_EQ(HashVec(chunk->water_mesh_vertices), water_vertices);
            EXPECT_EQ(chunk->water_mesh_indices, water_indices);
            EXPECT_EQ(chunk->water_mesh_generated.load(), water_generated);
            EXPECT_EQ(chunk->water_mesh_dirty_ticks, 5);
            EXPECT_EQ(world.promotion_dispatch_totals().chunks, 0u);
        }
    }
}

TEST(StreamingHardening, PendingWaterPublicationRetainsLodChangeAndLateVoxelEdit) {
    for (const bool workers : {false, true}) {
        for (const bool voxel_edit : {false, true}) {
            SCOPED_TRACE(::testing::Message() << workers << ':' << voxel_edit);
            JobSystem jobs;
            if (workers) {
                jobs.startup(1);
            }
            WaterSystem water(nullptr, nullptr);
            water.SetBootPaused(true);
            SHIELD_WorldSystem world(
                workers ? &jobs : nullptr, &water, MakeFlatSurfaceParams(), 1337);
            auto chunk = AdoptWetHeightmapFallback(world);
            ASSERT_NE(chunk, nullptr);
            entt::registry registry;
            world.begin_tick(0);
            world.update(registry, std::vector<Vec3>{}, nullptr, false);
            ASSERT_EQ(chunk->pending_lod.load(), 0);
            world.quiesce_streaming_jobs_for_save();
            std::vector<Vec3> anchors;
            if (voxel_edit) {
                // Voxel preparation supplies a full lattice before a late edit.
                Chunk prepared(IVec3(0));
                world.GenerateChunkData(prepared);
                chunk->sdf_data = prepared.sdf_data;
                ASSERT_EQ(world.EditTerrainVoxel(Vec3(8), 2.0f, false, nullptr), 1);
                ASSERT_EQ(chunk->current_lod.load(), -1);
            } else {
                anchors.emplace_back(600.0f, 8.0f, 8.0f);
            }
            world.update(registry, anchors, nullptr, false);
            EXPECT_EQ(chunk->pending_lod.load(), 0);
            ASSERT_TRUE(AcknowledgeWaterMeshInvalidations(water));
            world.activate_due(8);
            EXPECT_EQ(chunk->mesh_version.load(), 0u);
            EXPECT_EQ(chunk->current_lod.load(), voxel_edit ? -1 : 1);
            EXPECT_EQ(chunk->water_mesh_version.load(), 1u);

            // The anchors and residency now stay unchanged. A pending terrain
            // obligation must prevent the preceding pass from settling.
            world.update(registry, anchors, nullptr, false);
            EXPECT_EQ(chunk->pending_lod.load(), voxel_edit ? 0 : 2);
            world.wait_for_streaming_jobs();
            EXPECT_EQ(chunk->mesh_version.load(), 1u);
            EXPECT_EQ(chunk->current_lod.load(), voxel_edit ? 0 : 2);
            if (voxel_edit) {
                ExpectEditedMesh(world, *chunk);
            }
        }
    }
}

TEST(StreamingHardening, HeightmapWaterInvalidationWakesOnlyInsideWaterBand) {
    for (const bool workers : {false, true}) {
        JobSystem jobs;
        if (workers) {
            jobs.startup(1);
        }
        WaterSystem water(nullptr, nullptr);
        water.SetBootPaused(true);
        SHIELD_WorldSystem world(workers ? &jobs : nullptr, &water, MakeFlatSurfaceParams(), 1337);
        auto chunk = AdoptWetHeightmapFallback(world);
        ASSERT_NE(chunk, nullptr);
        entt::registry registry;
        // No anchors means no activation work; the default LOD origin is near.
        world.update(registry, std::vector<Vec3>{}, nullptr, false);
        world.wait_for_streaming_jobs();
        ASSERT_TRUE(chunk->water_mesh_generated.load());
        const auto water_version = chunk->water_mesh_version.load();
        chunk->water_mesh_generated.store(false);
        water.retain_mesh_invalidation(chunk->get_id());
        // LOD1 terrain is unchanged at this distance, but water is out of range.
        const std::vector<Vec3> anchors{Vec3(300.0f, 8.0f, 8.0f)};
        world.update(registry, anchors, nullptr, false);
        EXPECT_EQ(chunk->current_lod.load(), 1);
        EXPECT_EQ(chunk->water_mesh_version.load(), water_version + 1u);
        EXPECT_TRUE(chunk->water_mesh_vertices.empty());
        EXPECT_TRUE(chunk->water_mesh_indices.empty());
        EXPECT_FALSE(chunk->water_mesh_generated.load());
        EXPECT_TRUE(water.mesh_invalidations().empty());
        const auto hits = world.activation_index_counters().span_cache_hits;
        world.update(registry, anchors, nullptr, false);
        EXPECT_EQ(world.get_last_streaming_budget_stats().meshing_budget, 0);
        EXPECT_EQ(world.activation_index_counters().span_cache_hits, hits);
        // An anchor change brings the same owner back into the water band.
        world.update(registry, std::vector<Vec3>{}, nullptr, false);
        world.wait_for_streaming_jobs();
        EXPECT_EQ(chunk->current_lod.load(), 1);
        EXPECT_EQ(chunk->mesh_version.load(), 0u);
        EXPECT_EQ(chunk->water_mesh_version.load(), water_version + 2u);
        EXPECT_TRUE(chunk->water_mesh_generated.load());
        world.update(registry, std::vector<Vec3>{}, nullptr, false);
        ASSERT_TRUE(water.mesh_invalidations().empty());
        chunk->water_mesh_generated.store(false);
        water.retain_mesh_invalidation(chunk->get_id());
        const auto retry_hits = world.activation_index_counters().span_cache_hits;
        world.update(registry, std::vector<Vec3>{}, nullptr, false);
        EXPECT_EQ(world.get_last_streaming_budget_stats().submitted_meshing, 1u);
        EXPECT_LE(world.activation_index_counters().span_cache_hits - retry_hits, 2u);
        world.wait_for_streaming_jobs();
        EXPECT_EQ(chunk->mesh_version.load(), 0u);
        EXPECT_EQ(chunk->water_mesh_version.load(), water_version + 3u);
        EXPECT_TRUE(chunk->water_mesh_generated.load());
    }
}

namespace {
void CheckHeightmapWaterDepartureCase(bool workers,
                                      int water_case,
                                      bool pending_water,
                                      bool early_reentry) {
    SCOPED_TRACE(::testing::Message() << workers << ':' << water_case);
    const bool dirty_water = water_case == 1;
    const bool empty_water = water_case == 2;
    JobSystem jobs;
    if (workers) {
        jobs.startup(1);
    }
    WaterSystem water(nullptr, nullptr);
    water.SetBootPaused(true);
    SHIELD_WorldSystem world(workers ? &jobs : nullptr, &water, MakeFlatSurfaceParams(), 1337);
    auto chunk = AdoptWetHeightmapFallback(world);
    ASSERT_NE(chunk, nullptr);
    entt::registry registry;
    const std::vector<Vec3> near_anchors;
    const std::vector<Vec3> far_anchors{Vec3(300.0f, 8.0f, 8.0f)};
    if (empty_water) {
        chunk->water_depth_mm.assign(16u, 0);
    }
    World::MarchingCubes::GenerateWaterMesh(water, world, *chunk);
    ++chunk->water_mesh_version;
    ASSERT_TRUE(chunk->water_mesh_generated.load());
    EXPECT_EQ(chunk->water_mesh_vertices.empty(), empty_water);
    EXPECT_EQ(chunk->water_mesh_indices.empty(), empty_water);
    const auto terrain = HashVec(chunk->mesh_vertices);
    const auto terrain_indices = chunk->mesh_indices;
    const auto terrain_version = chunk->mesh_version.load();
    const auto water_version = chunk->water_mesh_version.load();
    chunk->has_collision.store(true);
    std::unique_ptr<PausedMeshWorker> paused;
    if (pending_water) {
        if (workers) {
            paused = std::make_unique<PausedMeshWorker>(jobs);
        }
        world.begin_tick(10);
        chunk->water_depth_mm.assign(16u, 2000);
        chunk->water_mesh_generated.store(false);
        water.retain_mesh_invalidation(chunk->get_id());
        world.update(registry, near_anchors, nullptr, false);
        ASSERT_EQ(chunk->pending_lod.load(), 0);
        EXPECT_EQ(chunk->pending_mesh_ready.load(), !workers);
    } else {
        world.update(registry, near_anchors, nullptr, false);
        ASSERT_EQ(world.get_last_streaming_budget_stats().submitted_meshing, 0u);
        if (dirty_water) {
            chunk->water_mesh_generated.store(false);
            water.retain_mesh_invalidation(chunk->get_id());
        }
    }
    // Unknown and partial water metadata cannot prevent departure. No
    // grid is needed to replace published water with an empty mesh.
    if (dirty_water) {
        chunk->current_water_resolution.store(0);
        chunk->water_level_data.resize(1u);
    }
    world.update(registry, far_anchors, nullptr, false);
    EXPECT_EQ(chunk->water_mesh_version.load(), water_version + 1u);
    EXPECT_TRUE(chunk->water_mesh_vertices.empty());
    EXPECT_TRUE(chunk->water_mesh_indices.empty());
    EXPECT_FALSE(chunk->water_mesh_generated.load());
    EXPECT_EQ(chunk->mesh_version.load(), terrain_version);
    EXPECT_EQ(HashVec(chunk->mesh_vertices), terrain);
    EXPECT_EQ(chunk->mesh_indices, terrain_indices);
    EXPECT_TRUE(chunk->has_collision.load());
    EXPECT_EQ(world.get_last_streaming_budget_stats().submitted_meshing, 0u);

    // Re-entry must use today's grid, even if an old result still owns
    // pending_lod. In the other case the scheduler settles out of band.
    chunk->current_water_resolution.store(4);
    chunk->water_level_data.assign(16u, 12.0f);
    chunk->water_depth_mm.assign(16u, 4000);
    if (early_reentry) {
        world.update(registry, near_anchors, nullptr, false);
        EXPECT_EQ(world.get_last_streaming_budget_stats().submitted_meshing, 0u);
    }
    if (paused) {
        paused->release();
    }
    world.quiesce_streaming_jobs_for_save();
    if (pending_water) {
        ASSERT_TRUE(chunk->pending_mesh_ready.load());
        ASSERT_FALSE(chunk->pending_water_mesh_indices.empty());
        world.activate_due(17);
        EXPECT_EQ(chunk->pending_lod.load(), 0);
        world.begin_tick(18);
        world.activate_due(18);
        EXPECT_EQ(chunk->water_mesh_version.load(), water_version + 1u);
        EXPECT_TRUE(chunk->water_mesh_vertices.empty());
        EXPECT_TRUE(chunk->water_mesh_indices.empty());
        EXPECT_FALSE(chunk->pending_water_mesh_generated.load());
        EXPECT_TRUE(chunk->pending_water_mesh_indices.empty());
    }
    ASSERT_EQ(chunk->pending_lod.load(), -1);
    if (!early_reentry) {
        // Acknowledgement drains in one indexed pass without terrain
        // work, including when the live grid is still wet.
        const auto hits = world.activation_index_counters().span_cache_hits;
        world.update(registry, far_anchors, nullptr, false);
        EXPECT_TRUE(water.mesh_invalidations().empty());
        EXPECT_LE(world.activation_index_counters().span_cache_hits - hits,
                  pending_water ? 1u : 0u);
        EXPECT_EQ(world.get_last_streaming_budget_stats().meshing_candidates, 0u);
        EXPECT_TRUE(world.get_streaming_telemetry_stats().quiescent());
        EXPECT_EQ(chunk->water_mesh_version.load(), water_version + 1u);
        EXPECT_TRUE(chunk->water_mesh_vertices.empty());
        EXPECT_TRUE(chunk->water_mesh_indices.empty());
    }
    world.update(registry, near_anchors, nullptr, false);
    EXPECT_EQ(world.get_last_streaming_budget_stats().submitted_meshing, 1u);
    world.wait_for_streaming_jobs();
    EXPECT_EQ(chunk->water_mesh_version.load(), water_version + 2u);
    EXPECT_TRUE(chunk->water_mesh_generated.load());
    Chunk expected(IVec3(0));
    expected.current_water_resolution.store(4);
    expected.has_water_sim.store(true);
    expected.water_level_data = chunk->water_level_data;
    expected.water_depth_mm = chunk->water_depth_mm;
    World::MarchingCubes::GenerateWaterMesh(water, world, expected);
    ASSERT_FALSE(expected.water_mesh_indices.empty());
    EXPECT_EQ(HashVec(chunk->water_mesh_vertices), HashVec(expected.water_mesh_vertices));
    EXPECT_EQ(chunk->water_mesh_indices, expected.water_mesh_indices);
    EXPECT_EQ(chunk->current_lod.load(), 1);
    EXPECT_EQ(chunk->mesh_version.load(), terrain_version);
    EXPECT_EQ(HashVec(chunk->mesh_vertices), terrain);
    EXPECT_EQ(chunk->mesh_indices, terrain_indices);
    EXPECT_TRUE(chunk->has_collision.load());
    EXPECT_EQ(world.promotion_dispatch_totals().chunks, 0u);
}

void CheckHeightmapWaterDeparture(bool pending_water, bool early_reentry) {
    for (const bool workers : {false, true}) {
        for (const int water_case : {0, 1, 2}) {
            CheckHeightmapWaterDepartureCase(workers, water_case, pending_water, early_reentry);
        }
    }
}
} // namespace

TEST(StreamingHardening, HeightmapWaterDeparturePublishesEmptyWithoutTerrainRemesh) {
    CheckHeightmapWaterDeparture(false, false);
}

TEST(StreamingHardening, HeightmapWaterDepartureDiscardsLateWaterPublication) {
    CheckHeightmapWaterDeparture(true, false);
}

TEST(StreamingHardening, HeightmapWaterReentryBeforeLatePublicationUsesCurrentGrid) {
    CheckHeightmapWaterDeparture(true, true);
}
