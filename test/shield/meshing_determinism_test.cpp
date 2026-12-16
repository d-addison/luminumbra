#include "../fixtures/TerrainFixtureParams.h"
// Marching cubes meshing determinism gate.
//
// Locks the bit-exact bytes of PolygoniseTerrain output (mesh_vertices +
// mesh_indices) for a set of fixture chunks at LOD steps 1, 2 and 4 via
// FNV-1a-64 hashes captured from the reference implementation. Any hot-path
// optimization of the mesher must keep these hashes UNCHANGED.
//
// Also contains a small steady_clock benchmark of the step-1 hot path so
// before/after optimization timings can be read from test output.

#include "gtest/gtest.h"

#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string_view>
#include <vector>

#include <FastNoise/FastNoise.h>
#include <nlohmann/json.hpp>

#include "systems/SHIELD_WorldSystem.h"
#include "world/Chunk.h"
#include "world/MarchingCubes.h"

using namespace Luminumbra;
using namespace Luminumbra::Systems;

namespace {

// VoxelVertex must stay tightly packed (Vec3 + Vec3 + u32 = 28 bytes) for raw
// byte hashing to be meaningful. If padding ever appears, this gate must be
// rewritten to hash fields explicitly.
static_assert(sizeof(VoxelVertex) == 28,
              "VoxelVertex layout changed; meshing determinism hashes are stale");

constexpr std::uint64_t kFnvOffsetBasis = 14695981039346656037ull;
constexpr std::uint64_t kFnvPrime = 1099511628211ull;

::testing::AssertionResult UsesCanonicalWorldBackend(FastSIMD::eLevel selected) {
    // NewWorldNoise caps dispatch at AVX2. These bit goldens require that exact
    // backend, rather than FastSIMD's supported fallback on a less capable host.
    const auto host = FastSIMD::CPUMaxSIMDLevel();
    return ::testing::AssertionResult(selected == FastSIMD::Level_AVX2)
           << "Canonical terrain goldens require AVX2 (level " << FastSIMD::Level_AVX2
           << "); selected level=" << selected << ", host maximum FastSIMD level=" << host
           << ", host AVX2 capability="
           << (host >= FastSIMD::Level_AVX2 && host != FastSIMD::Level_NEON);
}

std::uint64_t Fnv1a64(const void* data, std::size_t size) {
    std::uint64_t hash = kFnvOffsetBasis;
    const auto* bytes = static_cast<const unsigned char*>(data);
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= static_cast<std::uint64_t>(bytes[i]);
        hash *= kFnvPrime;
    }
    return hash;
}

struct MeshHashes {
    std::uint64_t vertex_hash = 0;
    std::uint64_t index_hash = 0;
    std::size_t vertex_count = 0;
    std::size_t index_count = 0;
};

// Retain the inputs and individual vertex fields alongside the hash oracle.
// CI uploads test-artifacts, allowing the first field divergence to be located
// across compilers and CPUs without replacing a failed baseline.
void WriteMeshEvidence(const TerrainGenParams& params, int seed, const Chunk& chunk, int step) {
    const auto bits = [](float value) {
        return std::bit_cast<std::uint32_t>(value);
    };
    auto perlin = FastNoise::New<FastNoise::Perlin>(FastSIMD::Level_AVX2);
    ASSERT_TRUE(UsesCanonicalWorldBackend(perlin->GetSIMDLevel()));
    auto worley = FastNoise::New<FastNoise::CellularDistance>(FastSIMD::Level_AVX2);
    ASSERT_TRUE(UsesCanonicalWorldBackend(worley->GetSIMDLevel()));
    worley->SetDistanceIndex0(0);
    worley->SetDistanceIndex1(2);
    worley->SetReturnType(FastNoise::CellularDistance::ReturnType::Index0Div1);
    nlohmann::json evidence;
#ifdef _MSC_VER
    evidence["compiler"] = _MSC_FULL_VER;
#else
    evidence["compiler"] = __VERSION__;
#endif
    evidence["cpu_max_simd"] = static_cast<unsigned>(FastSIMD::CPUMaxSIMDLevel());
    evidence["noise_simd"] = static_cast<unsigned>(perlin->GetSIMDLevel());
    evidence["seed"] = seed;
    evidence["step"] = step;
    evidence["float_encoding"] = "IEEE754 binary32 bits";
    evidence["sdf"] = nlohmann::json::array();
    for (float value : chunk.sdf_data)
        evidence["sdf"].push_back(bits(value));
    evidence["heights"] = nlohmann::json::array();
    for (float value : chunk.heightmap_data)
        evidence["heights"].push_back(bits(value));
    evidence["noise_fields"] = nlohmann::json::array();
    const IVec3 base = chunk.get_coords() * IVec3(CHUNK_SIZE_X, CHUNK_SIZE_Y, CHUNK_SIZE_Z);
    if (params.caves_enabled) {
        for (int z = 0; z <= CHUNK_SIZE_Z; ++z)
            for (int y = 0; y <= CHUNK_SIZE_Y; ++y)
                for (int x = 0; x <= CHUNK_SIZE_X; ++x) {
                    const Vec3 p(base + IVec3(x, y, z));
                    const auto sample = [&](float frequency, int offset) {
                        return bits(perlin->GenSingle3D(
                            p.x * frequency, p.y * frequency, p.z * frequency, seed + offset));
                    };
                    evidence["noise_fields"].push_back(
                        {sample(params.cave_frequency, 1),
                         sample(params.spaghetti_frequency, 20),
                         bits(worley->GenSingle3D(p.x * params.worley_frequency,
                                                  p.y * params.worley_frequency,
                                                  p.z * params.worley_frequency,
                                                  seed + 21))});
                }
    }
    evidence["vertices"] = nlohmann::json::array();
    for (const auto& vertex : chunk.mesh_vertices)
        evidence["vertices"].push_back({bits(vertex.position.x),
                                        bits(vertex.position.y),
                                        bits(vertex.position.z),
                                        bits(vertex.normal.x),
                                        bits(vertex.normal.y),
                                        bits(vertex.normal.z),
                                        vertex.material_id});
    evidence["indices"] = chunk.mesh_indices;
    const std::filesystem::path directory =
        std::filesystem::path(LUMINUMBRA_TEST_ARTIFACT_DIR) / "meshing-determinism";
    std::filesystem::create_directories(directory);
    const auto path = directory / (std::to_string(seed) + "-" + std::to_string(step) + ".json");
    std::ofstream output(path);
    ASSERT_TRUE(output) << path.string();
    output << evidence.dump() << '\n';
    ASSERT_TRUE(output.good()) << path.string();
}

MeshHashes HashChunkMesh(const TerrainGenParams& params, int seed, const IVec3& coords, int step) {
    SHIELD_WorldSystem world_system(nullptr, nullptr, params, seed);
    Chunk chunk(coords);
    world_system.GenerateChunkData(chunk);
    World::MarchingCubes::PolygoniseTerrain(world_system, chunk, 0.0f, step);
    WriteMeshEvidence(params, seed, chunk, step);

    MeshHashes hashes;
    hashes.vertex_count = chunk.mesh_vertices.size();
    hashes.index_count = chunk.mesh_indices.size();
    hashes.vertex_hash =
        Fnv1a64(chunk.mesh_vertices.data(), chunk.mesh_vertices.size() * sizeof(VoxelVertex));
    hashes.index_hash = Fnv1a64(chunk.mesh_indices.data(), chunk.mesh_indices.size() * sizeof(u32));
    return hashes;
}

void PrintHashes(const char* combo, int step, const MeshHashes& hashes) {
    std::cout << "[ MESHHASH ] " << combo << " step " << step << " vertices=" << hashes.vertex_count
              << " indices=" << hashes.index_count << " vertex_hash=0x" << std::hex
              << std::setfill('0') << std::setw(16) << hashes.vertex_hash << " index_hash=0x"
              << std::setw(16) << hashes.index_hash << std::dec << std::setfill(' ') << std::endl;
}

struct ExpectedMeshHashes {
    int step;
    std::uint64_t vertex_hash;
    std::uint64_t index_hash;
};

void VerifyCombo(const char* combo,
                 const TerrainGenParams& params,
                 int seed,
                 const IVec3& coords,
                 const ExpectedMeshHashes (&expected)[3]) {
    for (const ExpectedMeshHashes& exp : expected) {
        const MeshHashes hashes = HashChunkMesh(params, seed, coords, exp.step);
        PrintHashes(combo, exp.step, hashes);
        EXPECT_EQ(hashes.vertex_hash, exp.vertex_hash)
            << combo << " step " << exp.step << " mesh_vertices bytes changed";
        EXPECT_EQ(hashes.index_hash, exp.index_hash)
            << combo << " step " << exp.step << " mesh_indices bytes changed";
    }
}

// Retirement of cave_style/shaping_enabled moves the synthetic terrain hashes.
// Pin vertex bytes for each compiler family and topology on every compiler.
// Independent-world replay additionally proves current determinism.
void VerifyCurrentCombo(const char* combo,
                        const TerrainGenParams& params,
                        int seed,
                        const IVec3& coords,
                        const ExpectedMeshHashes (&expected)[3]) {
    for (const auto& exp : expected) {
        const auto first = HashChunkMesh(params, seed, coords, exp.step);
        const auto replay = HashChunkMesh(params, seed, coords, exp.step);
        PrintHashes(combo, exp.step, first);
        EXPECT_EQ(first.vertex_count, replay.vertex_count);
        EXPECT_EQ(first.index_count, replay.index_count);
        EXPECT_EQ(first.vertex_hash, replay.vertex_hash);
        EXPECT_EQ(first.index_hash, replay.index_hash);
        EXPECT_EQ(first.vertex_hash, exp.vertex_hash) << combo << " step " << exp.step;
        EXPECT_EQ(first.index_hash, exp.index_hash) << combo << " step " << exp.step;
    }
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

TerrainGenParams MakeFlatSurfaceParams() {
    TerrainGenParams params = Luminumbra::Test::SyntheticTerrainParams();
    params.base_amplitude = 0.0f;
    params.height_offset = 8.0f;
    params.caves_enabled = false;
    return params;
}

} // namespace

// =====================================================================================
// DETERMINISM HASH GATES
// =====================================================================================

// Vertex bytes and index topology share one baseline across toolchains, with
// additional independent-world determinism checks.
TEST(MeshingDeterminism, ArchipelagoChunkHashesAreStable) {
    // Re-pinned for cave_style/shaping_enabled retirement, then for #867's per-vertex
    // density-gradient normals (#1047). Index hashes are unchanged: table winding was
    // already outward on these chunks.
    const ExpectedMeshHashes expected[3] = {
        {1, 0x49a0a9efecf9febaull, 0x7a014cd2e589b3a1ull},
        {2, 0x35eeff6dd38bb83dull, 0x9177a54dc6654457ull},
        {4, 0xbcb5985a162b22edull, 0x7257517ea6a6be50ull},
    };
    VerifyCurrentCombo(
        "archipelago seed=42 chunk=(0,0,0)", MakeArchipelagoParams(), 42, IVec3(0, 0, 0), expected);
}

TEST(MeshingDeterminism, CanonicalWorldBackendRequiresExactAvx2) {
    EXPECT_TRUE(UsesCanonicalWorldBackend(FastSIMD::Level_AVX2));
    for (const auto fallback : {FastSIMD::Level_Null,
                                FastSIMD::Level_Scalar,
                                FastSIMD::Level_SSE,
                                FastSIMD::Level_SSE2,
                                FastSIMD::Level_SSE3,
                                FastSIMD::Level_SSSE3,
                                FastSIMD::Level_SSE41,
                                FastSIMD::Level_SSE42,
                                FastSIMD::Level_AVX,
                                FastSIMD::Level_AVX512,
                                FastSIMD::Level_NEON}) {
        const auto result = UsesCanonicalWorldBackend(fallback);
        EXPECT_FALSE(result) << fallback;
        EXPECT_NE(std::string_view(result.message()).find("host maximum FastSIMD level="),
                  std::string_view::npos);
        EXPECT_NE(std::string_view(result.message()).find("host AVX2 capability="),
                  std::string_view::npos);
    }
}

TEST(MeshingDeterminism, SimplexTwoDimensionalSamplesUseCanonicalUnskew) {
    auto simplex = FastNoise::New<FastNoise::Simplex>(FastSIMD::Level_AVX2);
    ASSERT_TRUE(UsesCanonicalWorldBackend(simplex->GetSIMDLevel()));
    struct Sample {
        float x, z;
        std::uint32_t expected;
    };
    // Binary32 reference: fuse G2 * (cell_x + cell_z) + (position - cell).
    // Fusing cell - G2 * sum first changes the last two samples' low bits.
    constexpr std::array<Sample, 8> samples{{{0.004f, 0.0f, 0xbc1cca38u},
                                             {0.016f, 0.0f, 0xbd1c7d35u},
                                             {0.004f, 0.008f, 0xbd6457bdu},
                                             {0.2f, 0.1f, 0xbf35c2d1u},
                                             {-0.004f, 0.008f, 0xbd15fce2u},
                                             {1.125f, -0.875f, 0xbea8246du},
                                             {3.25f, 7.5f, 0x3ed6ef9cu},
                                             {-12.25f, -3.5f, 0xbf07d248u}}};
    // Sixteen lanes bound every supported SIMD tail load, even though this
    // generator is asserted to use AVX2. Only the first eight are consumed.
    std::array<float, 16> xs{}, zs{}, output{};
    for (std::size_t i = 0; i < samples.size(); ++i) {
        xs[i] = samples[i].x;
        zs[i] = samples[i].z;
    }
    simplex->GenPositionArray2D(
        output.data(), static_cast<int>(samples.size()), xs.data(), zs.data(), 0.0f, 0.0f, 42);
    for (std::size_t i = 0; i < samples.size(); ++i) {
        SCOPED_TRACE(i);
        EXPECT_EQ(std::bit_cast<std::uint32_t>(output[i]), samples[i].expected);
        EXPECT_EQ(std::bit_cast<std::uint32_t>(simplex->GenSingle2D(xs[i], zs[i], 42)),
                  samples[i].expected);
    }
}

TEST(MeshingDeterminism, FractalOctavesUseFusedAccumulation) {
    auto source = FastNoise::New<FastNoise::Constant>(FastSIMD::Level_AVX2);
    ASSERT_TRUE(UsesCanonicalWorldBackend(source->GetSIMDLevel()));
    source->SetValue(0.1f);
    auto fbm = FastNoise::New<FastNoise::FractalFBm>(FastSIMD::Level_AVX2);
    ASSERT_TRUE(UsesCanonicalWorldBackend(fbm->GetSIMDLevel()));
    auto ridged = FastNoise::New<FastNoise::FractalRidged>(FastSIMD::Level_AVX2);
    ASSERT_TRUE(UsesCanonicalWorldBackend(ridged->GetSIMDLevel()));
    auto ping_pong = FastNoise::New<FastNoise::FractalPingPong>(FastSIMD::Level_AVX2);
    ASSERT_TRUE(UsesCanonicalWorldBackend(ping_pong->GetSIMDLevel()));
    fbm->SetSource(source);
    ridged->SetSource(source);
    ping_pong->SetSource(source);
    ping_pong->SetPingPongStrength(0.5f);
    const auto verify = [](const auto& node, std::uint32_t expected) {
        // Constant input isolates octave accumulation from the source kernel.
        // Three octaves use amplitudes (4/7, 2/7, 1/7), rounded to binary32.
        EXPECT_EQ(std::bit_cast<std::uint32_t>(node->GenSingle2D(0.0f, 0.0f, 42)), expected);
        EXPECT_EQ(std::bit_cast<std::uint32_t>(node->GenSingle3D(0.0f, 0.0f, 0.0f, 42)), expected);
        EXPECT_EQ(std::bit_cast<std::uint32_t>(node->GenSingle4D(0.0f, 0.0f, 0.0f, 0.0f, 42)),
                  expected);
    };
    // Separate multiply/add gives 0x3dccccce and 0x3f4cccce respectively.
    verify(fbm, 0x3dcccccdu);
    verify(ridged, 0x3f4ccccdu);
    source->SetValue(0.525f);
    // Separate multiply/add gives 0x3f433334 for this folded source.
    verify(ping_pong, 0x3f433333u);
    fbm->SetOctaveCount(1);
    verify(fbm, std::bit_cast<std::uint32_t>(0.525f));
    fbm->SetOctaveCount(3);
    fbm->SetGain(0.0f);
    verify(fbm, std::bit_cast<std::uint32_t>(0.525f));
    source->SetValue(-0.1f);
    fbm->SetGain(-0.5f);
    verify(fbm, 0xbd2f8af9u);
    fbm->SetGain(0.5f);
    fbm->SetOctaveCount(16);
    verify(fbm, 0xbdcccccdu);
}

TEST(MeshingDeterminism, BootRiverPerlinFingerprints) {
    const auto perlin = FastNoise::New<FastNoise::Perlin>(FastSIMD::Level_AVX2);
    ASSERT_TRUE(UsesCanonicalWorldBackend(perlin->GetSIMDLevel()));

    // BootRiverPreset uses the revision 8 default's cave body (+1) and tunnel (+20)
    // fields. Hash binary32 samples before density thresholds can hide rounding drift.
    const auto fingerprint = [&](float frequency, int seed_offset) {
        constexpr int side = 16;
        std::array<float, side * side * side> samples{};
        perlin->GenUniformGrid3D(
            samples.data(), -8, -8, -8, side, side, side, frequency, 1337 + seed_offset);
        return Fnv1a64(samples.data(), samples.size() * sizeof(float));
    };
    EXPECT_EQ(fingerprint(0.02f, 1), 0xa20c1850463c4006ULL);
    EXPECT_EQ(fingerprint(0.04f, 20), 0x78318eec870d8c3dULL);
}

TEST(MeshingDeterminism, CaveChunkHashesAreStable) {
    // Precise AVX reciprocal/sqrt operations preserve the reference topology.
    // CPU-specific estimates previously crossed the Worley carve threshold at
    // (0,10,15), changing 52 vertices / 174 indices into 51 / 168. Vertex bytes
    // below follow the corrected field; all three index hashes remain unchanged.
    // #1047 re-pinned vertex bytes for per-vertex gradient normals; indices unchanged.
    const ExpectedMeshHashes expected[3] = {
        {1, 0x51effc905e71d99cull, 0x501667b909047bbcull},
        {2, 0xb9d140230f2fcaeeull, 0xc026220b072ee6ddull},
        {4, 0xf2e6efce8f867a5full, 0x7298410a91b6706full},
    };
    VerifyCurrentCombo(
        "caves seed=12345 chunk=(0,0,0)", MakeCaveParams(), 12345, IVec3(0, 0, 0), expected);
}

TEST(MeshingDeterminism, WorleyCarveThresholdUsesPreciseNoise) {
    auto worley = FastNoise::New<FastNoise::CellularDistance>(FastSIMD::Level_AVX2);
    ASSERT_TRUE(UsesCanonicalWorldBackend(worley->GetSIMDLevel()));
    worley->SetDistanceIndex0(0);
    worley->SetDistanceIndex1(2);
    worley->SetReturnType(FastNoise::CellularDistance::ReturnType::Index0Div1);
    const auto params = MakeCaveParams();
    // The first differing noise sample and the sole occupancy flip from the
    // failing CI trace, respectively. Compare bits before meshing/interpolation.
    const auto sample = [&](const Vec3& p) {
        return worley->GenSingle3D(p.x * params.worley_frequency,
                                   p.y * params.worley_frequency,
                                   p.z * params.worley_frequency,
                                   12345 + 21);
    };
    EXPECT_EQ(std::bit_cast<std::uint32_t>(sample(Vec3(3, 0, 0))), 0x3e83ea99u);
    EXPECT_EQ(std::bit_cast<std::uint32_t>(sample(Vec3(0, 10, 15))), 0x3f1ebe77u);
    SHIELD_WorldSystem world(nullptr, nullptr, params, 12345);
    EXPECT_LT(world.get_density_at(Vec3(0, 10, 15)), 0.0f);
}

TEST(MeshingDeterminism, FlatSurfaceChunkHashesAreStable) {
    const ExpectedMeshHashes expected[3] = {
        {1, 0x8108751b0ed03207ull, 0xcbacacb06ef692e3ull},
        {2, 0x440ca86c8e7feb2full, 0x84202cee8631b65full},
        {4, 0xbc6a9e9e583d2347ull, 0x08953fb8355470d3ull},
    };
    VerifyCombo(
        "flat seed=1337 chunk=(0,0,0)", MakeFlatSurfaceParams(), 1337, IVec3(0, 0, 0), expected);
}

TEST(MeshingDeterminism, CoarseStepUsesAuthoritativeSdfLattice) {
    TerrainGenParams params = MakeFlatSurfaceParams();
    params.height_offset = 0.0f;

    SHIELD_WorldSystem world_system(nullptr, nullptr, params, 9001);
    Chunk chunk(IVec3(0, 0, 0));

    constexpr std::size_t lattice_width = static_cast<std::size_t>(CHUNK_SIZE_X + 1);
    constexpr std::size_t lattice_height = static_cast<std::size_t>(CHUNK_SIZE_Y + 1);
    chunk.sdf_data.resize(lattice_width * lattice_height *
                          static_cast<std::size_t>(CHUNK_SIZE_Z + 1));

    // This authoritative lattice describes a horizontal surface at y=12. It
    // deliberately disagrees with the flat analytic terrain (y=0), so using
    // GetTerrainHeightAtCoarse instead of the resident SDF cannot pass.
    for (int z = 0; z <= CHUNK_SIZE_Z; ++z) {
        for (int y = 0; y <= CHUNK_SIZE_Y; ++y) {
            for (int x = 0; x <= CHUNK_SIZE_X; ++x) {
                const std::size_t index =
                    static_cast<std::size_t>(x) + static_cast<std::size_t>(y) * lattice_width +
                    static_cast<std::size_t>(z) * lattice_width * lattice_height;
                chunk.sdf_data[index] = static_cast<float>(y) - 12.0f;
            }
        }
    }

    World::MarchingCubes::PolygoniseTerrain(world_system, chunk, 0.0f, 4);

    ASSERT_FALSE(chunk.mesh_vertices.empty());
    ASSERT_FALSE(chunk.mesh_indices.empty());
    for (const VoxelVertex& vertex : chunk.mesh_vertices) {
        EXPECT_FLOAT_EQ(vertex.position.y, 12.0f);
    }
}

// =====================================================================================
// HOT-PATH BENCHMARK (informational; prints before/after optimization timings)
// =====================================================================================

TEST(MeshingDeterminism, Benchmark_PolygoniseTerrainStep1) {
    struct Fixture {
        const char* name;
        TerrainGenParams params = Luminumbra::Test::SyntheticTerrainParams();
        int seed;
        IVec3 coords;
    };
    const Fixture fixtures[] = {
        {"archipelago", MakeArchipelagoParams(), 42, IVec3(0, 0, 0)},
        {"caves", MakeCaveParams(), 12345, IVec3(0, 0, 0)},
        {"flat", MakeFlatSurfaceParams(), 1337, IVec3(0, 0, 0)},
    };

    constexpr int kIterations = 200;
    for (const Fixture& fixture : fixtures) {
        SHIELD_WorldSystem world_system(nullptr, nullptr, fixture.params, fixture.seed);
        Chunk chunk(fixture.coords);
        world_system.GenerateChunkData(chunk);

        // Warm-up run (also validates the fixture produces a mesh).
        World::MarchingCubes::PolygoniseTerrain(world_system, chunk, 0.0f, 1);
        ASSERT_FALSE(chunk.mesh_vertices.empty())
            << fixture.name << " fixture produced an empty mesh";

        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < kIterations; ++i) {
            World::MarchingCubes::PolygoniseTerrain(world_system, chunk, 0.0f, 1);
        }
        const auto end = std::chrono::steady_clock::now();
        const auto total_us =
            std::chrono::duration_cast<std::chrono::microseconds>(end - start).count();
        std::cout << "[ MESHPERF ] " << fixture.name << " PolygoniseTerrain step=1 x" << kIterations
                  << ": total " << total_us << " us, avg "
                  << (static_cast<double>(total_us) / kIterations) << " us/chunk" << std::endl;
    }
}
