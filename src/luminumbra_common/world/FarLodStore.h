#pragma once

// Far-LOD region tile store (, the deterministic runtime contract sections 3/4).
//
// The legacy two-tier path extends the horizon with packed per-region
// heightfield tiles (horizontal camera-to-nearest-region distance):
//   F1: 4 m samples, selected inside 768 m, including beneath the live ring
//   F2: 8 m samples, selected from 768 through 3000 m
// FarTierTable.h declares the volumetric ladder that supersedes these ranges
// when implemented; the F1/F2 store and its payload remain unchanged here.
// Region = 32x32 chunks = 512 m, addressed like the persistence container
// (rx = floor(chunk_x/32), rz = floor(chunk_z/32)). A tile spans its full
// region INCLUDING a shared border row/column (samples_per_side =
// 512/step + 1), so adjacent region meshes share edge vertex positions and
// stitch without cracks.
//
// Pristine tiles are built analytically from GetTerrainHeightAt + the same
// surface material classification the coarse chunk mesher uses - a pure
// function of (seed, params) with a deterministic fnv1a64 tile hash. They are
// a regenerable cache keyed (seed, params_hash, tier, region). Authoritative
// far data is stored as aligned, decimated full-SDF bricks.
//
// Persistence: tiles ride the LMR1 region container alongside chunk records
// (<save_dir>/chunks/region/r.<rx>.<rz>.lmr) as lod_level 1/2 records; the
// chunk writer preserves them verbatim (merge keyed (lod_level, id)).

#include "Chunk.h"
#include "FarDensityQuantization.h"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace Luminumbra::Systems {
class SHIELD_WorldSystem;
struct TerrainGenParams;
} // namespace Luminumbra::Systems

namespace Luminumbra::World {

enum class FarLodTier : u8 {
    F1 = 1, // Legacy heightfield: 4 m samples, inside 768 m
    F2 = 2, // Legacy heightfield: 8 m samples, 768-3000 m; see FarTierTable.h
};

// Region edge length in meters (32 chunks x 16 m).
constexpr i32 kFarLodRegionSizeMeters = 512;

// Legacy two-tier admission, shared by the renderer and the CPU anomaly sweep so the
// sweep probes the ownership the renderer actually applies. A region is F1 when the
// horizontal distance from the camera to its nearest footprint point is under the F1
// range, otherwise F2 (the 512 m region is the unit; there is no per-sample tier).
constexpr float kFarLodF1OuterRangeMeters = 768.0f;
// Fragment-level live/far handoff: far fragments closer than this to the camera are
// discarded in favour of live terrain (the guaranteed-renderable ring minus one chunk
// of overlap). It, not the F1 range, is where live meshes hand over to F1 geometry.
constexpr float kFarLodLiveInnerClipMeters = 176.0f;

// Point-to-rectangle horizontal distance from a position to the region footprint.
inline float FarLodRegionNearestDistance(int rx, int rz, float position_x, float position_z) {
    const float size = static_cast<float>(kFarLodRegionSizeMeters);
    const float min_x = static_cast<float>(rx) * size;
    const float min_z = static_cast<float>(rz) * size;
    const float dx = std::max({min_x - position_x, 0.0f, position_x - (min_x + size)});
    const float dz = std::max({min_z - position_z, 0.0f, position_z - (min_z + size)});
    return std::sqrt(dx * dx + dz * dz);
}

constexpr FarLodTier FarLodTierForNearestDistance(float nearest_distance_m) {
    return nearest_distance_m < kFarLodF1OuterRangeMeters ? FarLodTier::F1 : FarLodTier::F2;
}

constexpr i32 FarLodSampleStepMeters(FarLodTier tier) {
    return tier == FarLodTier::F1 ? 4 : 8;
}

// Both far region mesh paths drop a vertical skirt from each pristine edge.
constexpr float FarLodSkirtDepthMeters(FarLodTier tier) {
    return static_cast<float>(FarLodSampleStepMeters(tier));
}

// Includes the shared border row/column: 512/step + 1.
constexpr u32 FarLodSamplesPerSide(FarLodTier tier) {
    return static_cast<u32>(kFarLodRegionSizeMeters / FarLodSampleStepMeters(tier)) + 1u;
}

// Height quantization: u16 height_q in 1/16 m steps biased by -2048 m, i.e.
// representable world heights are [-2048, +2047.9375] m.
constexpr float kFarLodHeightQuantMin = -2048.0f;
constexpr float kFarLodHeightQuantScale = 16.0f;

u16 QuantizeFarLodHeight(float world_height);
float DequantizeFarLodHeight(u16 height_q);

// Per-sample flag bits.
constexpr u8 kFarLodSampleFlagWater = 0x01;  // water at or above the sample
constexpr u8 kFarLodSampleFlagEdited = 0x02; // sample rebuilt from edited chunk data

enum class FarLodBrickSourceKind : u8 {
    RegenerableCache = 0,
    Authoritative = 1,
};

// Wire fields are intentionally represented separately so persistence never
// depends on native struct padding. Descriptors are sorted by (z, x, y).
struct FarLodSdfBrickDescriptor {
    u8 local_chunk_x = 0;
    u8 local_chunk_z = 0;
    FarLodBrickSourceKind source_kind = FarLodBrickSourceKind::Authoritative;
    u8 reserved = 0;
    i32 chunk_y = 0;
    u32 revision = 0;
    u32 payload_crc32 = 0;
};

// Worker-only descriptor for an assembled mesh input.  Unlike the persisted
// FSD2 descriptor it is expressed in absolute chunk coordinates and therefore
// can describe the one-chunk halo that crosses a home-region boundary.
struct FarLodWorldSdfBrickDescriptor {
    i32 chunk_x = 0;
    i32 chunk_z = 0;
    i32 chunk_y = 0;
    FarLodBrickSourceKind source_kind = FarLodBrickSourceKind::Authoritative;
    u32 revision = 0;
    u32 payload_crc32 = 0;
};

// An owned, transient world-coordinate SDF view passed from a far worker to
// the mesher.  It is deliberately separate from FarLodTile: neighbours and
// generated halo support are mesh inputs only and can never be persisted in
// the requested region record.
struct FarLodRegionSdfAssembly {
    FarLodTier tier = FarLodTier::F1;
    i32 rx = 0;
    i32 rz = 0;
    u64 params_hash = 0;
    // Canonically sorted (chunk_z, chunk_x) absolute columns.
    std::vector<std::pair<i32, i32>> authority_columns;
    std::vector<std::pair<i32, i32>> owned_columns;
    // Canonically sorted by (chunk_z, chunk_x, chunk_y).  Each descriptor owns
    // FarLodSdfBrickSampleCount(tier) consecutive density/material samples.
    std::vector<FarLodWorldSdfBrickDescriptor> bricks;
    std::vector<i16> density_q;
    std::vector<u8> material;
};

// An owned full-lattice snapshot. Far workers consume this value instead of a
// mutable Chunk, so reduction cannot race an edit or eviction.
struct FarLodSdfSnapshot {
    IVec3 coords{};
    u32 revision = 0;
    FarLodBrickSourceKind source_kind = FarLodBrickSourceKind::Authoritative;
    std::vector<f32> sdf_data;
    std::vector<u8> material_data;
};

enum class FarLodSdfReduceResult : u8 {
    Inserted,
    Replaced,
    Unchanged,
    Error,
};

// One far-LOD region tile. Sample arrays are row-major
// (index = x + z * samples_per_side), x/z in sample-grid units; world
// position of sample (x, z) is (rx*512 + x*step, rz*512 + z*step).
struct FarLodTile {
    FarLodTier tier = FarLodTier::F1;
    i32 rx = 0;
    i32 rz = 0;
    u32 samples_per_side = 0;
    // fnv1a64 of (seed, TerrainGenParams) the tile was generated against;
    // a mismatch invalidates PRISTINE tiles only (edited tiles are
    // authoritative and never regenerated).
    u64 params_hash = 0;
    bool edited = false;
    std::vector<u16> height_q;
    std::vector<u8> material;
    std::vector<u8> flags;

    // Flat, sorted streams. Every descriptor owns exactly
    // FarLodSdfBrickSampleCount(tier) consecutive density/material samples.
    std::vector<FarLodSdfBrickDescriptor> sdf_bricks;
    std::vector<i16> sdf_density_q;
    std::vector<u8> sdf_material;

    std::size_t sample_count() const {
        return static_cast<std::size_t>(samples_per_side) * samples_per_side;
    }
};

constexpr u32 FarLodSdfBrickSamplesPerSide(FarLodTier tier) {
    return static_cast<u32>(CHUNK_SIZE_X / FarLodSampleStepMeters(tier)) + 1u;
}

constexpr std::size_t FarLodSdfBrickSampleCount(FarLodTier tier) {
    const std::size_t side = FarLodSdfBrickSamplesPerSide(tier);
    return side * side * side;
}

// Decimates a full 17^3 lattice at the aligned far-tier stride and upserts the
// corresponding brick. Material data is optional; an absent full material
// lattice is encoded as 0xff. Heightmap-only input is never accepted.
FarLodSdfReduceResult ReduceChunkSdfIntoFarTile(FarLodTile& tile,
                                                const FarLodSdfSnapshot& snapshot,
                                                std::string* error = nullptr);

// As ReduceChunkSdfIntoFarTile, minus the whole-tile stream validation. Only
// for a tile that already passed ReduceChunkSdfIntoFarTile and has changed
// since only through these two functions, which keep a valid tile valid.
FarLodSdfReduceResult ReduceChunkSdfIntoValidatedFarTile(FarLodTile& tile,
                                                         const FarLodSdfSnapshot& snapshot,
                                                         std::string* error = nullptr);

// Region mesh output (consumed by MarchingCubes::GenerateFarLodRegionMesh and
// the far render path). Vertex positions are region-local in X/Z (relative to
// the region origin rx*512, rz*512) and absolute in Y, VoxelVertex layout
// untouched (28 bytes).
struct FarLodRegionMesh {
    std::vector<VoxelVertex> vertices;
    std::vector<u32> indices;
};

// Deterministic fnv1a64 over (seed, params) - the pristine-tile cache key
// component shared with worldgen.
u64 ComputeTerrainParamsHash(const Systems::TerrainGenParams& params, int seed);

// Deterministic fnv1a64 over all current tile metadata and payload streams.
u64 ComputeFarLodTileHash(const FarLodTile& tile);

// Builds a pristine tile analytically (batch-friendly row-major loops over
// GetTerrainHeightAt + the chunk mesher's surface material classification).
// Pure function of (seed, params, tier, region). params_hash is the cache key
// component recorded into the tile (ComputeTerrainParamsHash of the world's
// params and seed - passed in because the world system does not expose its
// seed).
FarLodTile BuildPristineFarLodTile(const Systems::SHIELD_WorldSystem& world_system,
                                   FarLodTier tier,
                                   i32 rx,
                                   i32 rz,
                                   u64 params_hash);

// Persists far-LOD tiles through the LMR1 container beside the chunk records.
class FarLodStore {
public:
    explicit FarLodStore(std::filesystem::path save_dir);

    const std::filesystem::path& save_dir() const {
        return m_save_dir;
    }

    // Record id for a tile inside its region file (the (lod_level, id) pair
    // keys the record; lod_level carries the tier).
    static u64 tile_record_id(FarLodTier tier, i32 rx, i32 rz);

    // Process-wide count of tile stream validations that CRC-checked SDF bricks.
    static u64 brick_validation_count_for_testing();

    // Strict current payload decoder shared with whole-world validation.
    static bool decode_payload(const std::string& payload,
                               FarLodTier tier,
                               i32 rx,
                               i32 rz,
                               u8 record_flags,
                               FarLodTile& out_tile,
                               std::vector<std::string>* errors = nullptr);

    // A supplied authority is checked after taking persistence ownership, which
    // is retained through publication. Null admits an unconditional tile.
    bool save_tile(const FarLodTile& tile,
                   std::vector<std::string>* errors = nullptr,
                   const Systems::SHIELD_WorldSystem* authority = nullptr,
                   u64 authority_revision = 0) const;

    // Loads the (tier, region) tile. Pristine tiles are regenerable cache: a
    // params_hash mismatch is a clean miss (returns false, no error) so the
    // caller rebuilds. Edited tiles are authoritative and load regardless of
    // the params hash. A missing record/file is a clean miss.
    bool load_tile(FarLodTier tier,
                   i32 rx,
                   i32 rz,
                   u64 expected_params_hash,
                   FarLodTile& out_tile,
                   std::vector<std::string>* errors = nullptr) const;

private:
    std::filesystem::path m_save_dir;
};

// Single consumer preserves submission order, including repeated writes to one
// tile. Accepted work owns its world path and is drained before close returns.
// A full queue refuses admission without moving the caller's tile.
class AsyncFarLodStore {
public:
    static constexpr std::size_t kMaxPendingSaves = 64; // queued + active tiles
    struct Diagnostics {
        std::size_t pending = 0;
        u64 saved = 0;
        u64 failed = 0;
        bool closed = false;
    };

    AsyncFarLodStore();
    ~AsyncFarLodStore();
    AsyncFarLodStore(const AsyncFarLodStore&) = delete;
    AsyncFarLodStore& operator=(const AsyncFarLodStore&) = delete;
    // Derived runtime tiles carry their captured world's authority revision.
    // The caller must drain before destroying/rebinding that world. Only its
    // atomic revision is read by the worker, never owner-thread containers.
    // A null authority admits an explicitly supplied, unconditional tile.
    bool enqueue(const std::filesystem::path& save_dir,
                 FarLodTile&& tile,
                 const Systems::SHIELD_WorldSystem* authority = nullptr,
                 u64 authority_revision = 0);
    // Owner-thread lifecycle operations; close drains, reports closed, then
    // joins. Concurrent producers are rejected once closing begins.
    void flush();
    void close();
    Diagnostics diagnostics() const;

private:
    struct Save {
        std::filesystem::path save_dir;
        FarLodTile tile;
        const Systems::SHIELD_WorldSystem* authority = nullptr;
        u64 authority_revision = 0;
    };
    void run();
    mutable std::mutex m_mutex;
    std::condition_variable m_ready;
    std::condition_variable m_drained;
    std::deque<Save> m_queue;
    Diagnostics m_diagnostics;
    bool m_closing = false;
    std::thread m_worker;
};

} // namespace Luminumbra::World
