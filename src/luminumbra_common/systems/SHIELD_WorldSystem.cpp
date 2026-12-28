#include "SHIELD_WorldSystem.h"
#include "../core/DeterministicRng.h"
#include "../core/Environment.h"
#include "../core/FilesystemPath.h"
#include "../core/IntegerPrimitives.h"
#include "../core/JobWatchdog.h" // opt-in named-phase wedge reporter for unbounded waits
#include "../core/Log.h"
#include "../core/WaterSeedInputs.h"
#include "../persistence/WorkerBoundary.h"
#include "../persistence/WorldSaveService.h"
#include "../world/FarLodStore.h"
#include "../world/FarVolumeMemory.h"
#include "../world/HydraulicErosion.h" //
#include "../world/MarchingCubes.h"
#include "../world/NearTerrainMeshSnapshot.h"
#include "../world/WaterfallSites.h"
#include "FarDensityJobs.h"
#include "FarDensityRow.h"
#include "RegionalWater.h"
#include "WaterSystem.h"
#include "core/Profiler.h"
#include "entt/entity/fwd.hpp"
#include "luminumbra/core/Types.h"
#include "systems/PhysicsSystem.h"
#include "world/SurfaceWorkBudget.h"
#include "world/TerrainCollision.h"
#include <algorithm> // Required for std::max and std::min
#include <array>
#include <atomic>
#include <bit>
#include <cassert>
#include <chrono> // runtime telemetry ( implementation note): per-sub-phase streaming timing
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib> // std::llabs (hydro cache eviction distance)
#include <cstring> // std::memcpy for the deterministic water-state hash
#include <filesystem>
#include <glm/common.hpp>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <set>
#include <shared_mutex>
#include <span>
#include <stdexcept>
#include <thread> // opt-in job-wedge watchdog monitor thread
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Luminumbra::Persistence {
struct SimulationTerrainSource {
    // Parser envelopes and retained source metadata share one hard 64 MiB domain.
    std::shared_ptr<World::FarVolumeMemoryPool> memory =
        std::make_shared<World::FarVolumeMemoryPool>(64u * 1024u * 1024u);
    WorldSaveService::AuthorityReadLimits reads{64,
                                                4096,
                                                8192,
                                                8192,
                                                4u * 1024u * 1024u,
                                                16u * 1024u * 1024u,
                                                16u * 1024u * 1024u,
                                                32u * 1024u * 1024u,
                                                2u * 1024u * 1024u};
    WorldSaveService::AuthorityWindowReader reader{memory};
    world::SimulationTerrain terrain;
    Systems::SHIELD_WorldSystem::SimulationTerrainWork work{};
    std::unique_ptr<Systems::SHIELD_WorldSystem> sampler;
    explicit SimulationTerrainSource(const world::SimulationTerrain::Limits& limits)
        : terrain(limits) {}
};
} // namespace Luminumbra::Persistence

constexpr int BASE_WORK_BUDGET_EQUIVALENT = 320;
const int MAX_CHUNKS_TO_PROCESS_PER_FRAME =
    std::max(1,
             static_cast<int>(BASE_WORK_BUDGET_EQUIVALENT /
                              (static_cast<float>(Luminumbra::CHUNK_VOLUME) / 4096.0f)));
const int MAX_COLLISION_MESHES_PER_FRAME = 16;
// Per dispatch, at most this many sorted-prefix hole-fill candidates ride the
// High job lane. The cap keeps "High" meaning near-field holes the player can
// see: during bulk drains (initial load, fast travel) nearly every candidate
// lacks an active mesh, and routing the whole backlog High starves the Normal
// lane that generation batches ride on, delaying neighbor arrival and
// inflating late-neighbor transition remesh churn.
constexpr std::size_t MAX_HIGH_PRIORITY_MESHING_JOBS_PER_DISPATCH = 32;
constexpr size_t STREAMING_MAX_ACTIVE_CHUNKS_BUDGET = Luminumbra::World::kStreamingMaxActiveChunks;
constexpr int STREAMING_ACTIVATION_INTERVAL_FRAMES = 4;
constexpr int STREAMING_NEAR_VERTICAL_STACK_RADIUS = 4;
constexpr int STREAMING_MID_VERTICAL_STACK_RADIUS = 12;
constexpr int STREAMING_MULTI_ANCHOR_MIN_RADIUS = 6;
constexpr std::size_t STREAMING_APPROX_CHUNKS_PER_SURFACE_COLUMN = 3;

// Full LOD0 SDF lattice size. A chunk whose sdf_data has EXACTLY this size is
// full-resolution sim truth; anything else (empty = surface-band/coarse
// generated, wrong-sized = malformed, ) needs the promotion lane to
// (re)generate the full field before a unit-step polygonise may read it.
constexpr std::size_t kFullSdfLattice = static_cast<std::size_t>(Luminumbra::CHUNK_SIZE_X + 1) *
                                        (Luminumbra::CHUNK_SIZE_Y + 1) *
                                        (Luminumbra::CHUNK_SIZE_Z + 1);
constexpr std::size_t kHeightmapCells =
    static_cast<std::size_t>(Luminumbra::CHUNK_SIZE_X + 1) * (Luminumbra::CHUNK_SIZE_Z + 1);
static_assert(kHeightmapCells * sizeof(float) == Luminumbra::World::kSmallestParkedChunkBytes);
// Fixed lattice/grid bounds make every size calculation safe before allocation.
// Reserving this maximum for stage A guarantees its entire stage-B handoff fits.
constexpr std::size_t kMaxMeshingSnapshotBytes =
    kFullSdfLattice * (sizeof(float) + sizeof(Luminumbra::u8)) + kHeightmapCells * sizeof(float) +
    std::size_t{32} * 32u * (2u * sizeof(float) + sizeof(Luminumbra::Vec2) + sizeof(std::int32_t)) +
    Luminumbra::World::MarchingCubes::WaterRingCellCount(32) *
        (sizeof(float) + sizeof(std::int32_t));
static_assert(kMaxMeshingSnapshotBytes <=
              Luminumbra::Systems::SHIELD_WorldSystem::kMeshingSnapshotByteBudget);

//  (activation queue ): the FIXED activation pipeline latency K, in sim
// ticks. A batch dispatched at tick D becomes sim-visible at D+K — a pure
// function of the dispatch schedule, identical across worker counts and
// machines (never measured/adaptive: that would re-couple availability to
// timing and desync lockstep peers). K=8 (~267 ms at 30 Hz) covers the
// measured whole-drain p99 of ~240 ms with margin; a due-but-unfinished batch
// BLOCKS activation (wall-clock cost), it never slips (schedule change).
constexpr std::int64_t kActivationPipelineLatencyTicks = 8;

//  5b: deterministic dispatch backpressure — FIFO depth budgets
// (main-thread pure state, never job timing). Chosen so steady-state dispatch
// cadence matches the barrier era exactly: generation dispatches at most once
// per activation pass (every 4 ticks) and a batch lives K=8 ticks → depth
// alternates 1-2, so 3 never binds; meshing can dispatch every tick → depth
// reaches K, so K+1 never binds in steady state. The caps exist to bound the
// pipe if cadence assumptions ever break, not to throttle it.
constexpr std::size_t kMaxGenerationBatchesInFlight = 3;
constexpr std::size_t kMaxMeshingBatchesInFlight =
    static_cast<std::size_t>(kActivationPipelineLatencyTicks) + 1;

namespace {
bool HasPublishedFarLodSdf(const Luminumbra::Chunk* chunk) {
    // Loading vectors belong to the generation worker until owner publication.
    return chunk && chunk->get_state() != Luminumbra::ChunkState::Loading &&
           chunk->sdf_data.size() == kFullSdfLattice &&
           (chunk->material_data.empty() || chunk->material_data.size() == kFullSdfLattice);
}

// Persistence may supply a rejected grid; bound before multiplying or indexing.
bool IsBoundedWaterResolution(int resolution) {
    return resolution > 1 && resolution <= 32 && 32 % resolution == 0;
}

// All dispatches nested in one update share the same byte allowance. Explicit
// blocking drains start a fresh bounded pass for each finite request prefix.
class MeshingSnapshotPass {
public:
    MeshingSnapshotPass(std::size_t& bytes, bool& active)
        : m_active(active)
        , m_was_active(active) {
        if (!active) {
            bytes = 0;
        }
        active = true;
    }
    ~MeshingSnapshotPass() {
        m_active = m_was_active;
    }

private:
    bool& m_active;
    bool m_was_active;
};
} // namespace

// SIMD over-read guard for FastNoise2's
// GenPositionArray2D. That entry point's tail does an UNCONDITIONAL full-width
// SIMD load of the input position arrays (FS_Load_f32(&xPosArray[index]) in
// vendor/fastnoise/.../Generator.inl:260) and a masked store of only the valid
// lanes. When the element count is smaller than the SIMD width (AVX512 = 16
// floats) -- e.g. the 5-point column-span footprint -- that load reads up to 15
// floats PAST a count-sized std::vector; if the allocation abuts an unmapped
// page the load faults with 0xC0000005 (the intermittent headless streaming
// crash). Padding every input/output array handed to GenPositionArray2D up to a
// multiple of this width keeps the tail load/store inside mapped memory. 16
// covers AVX512 (and every narrower level); the padding lanes are never read
// back into results, so heights/materials for indices [0,count) are byte-
// identical and the world_hash is unchanged.
constexpr std::size_t kNoiseSimdWidth = 16;
std::size_t PadToNoiseSimd(std::size_t count) {
    // FastNoise narrows to int; every allocation leaves at most 15 tail lanes.
    if (count > static_cast<std::size_t>(std::numeric_limits<int>::max()) ||
        count > std::vector<float>().max_size() - (kNoiseSimdWidth - 1)) {
        throw std::length_error("Noise position array is too large");
    }
    return count + (kNoiseSimdWidth - 1);
}

namespace Luminumbra::Systems {

namespace {

std::shared_ptr<const World::NearTerrainMeshSnapshot> CaptureNearTerrainMeshEvidence(
    const SHIELD_WorldSystem& world, const Chunk& chunk, int step, u32 mesh_version) {
    auto evidence = std::make_shared<World::NearTerrainMeshSnapshot>();
    evidence->mesh_version = mesh_version;
    evidence->sample_step = step;
    evidence->generated_current_params =
        chunk.sdf_provenance() == ChunkSdfProvenance::GeneratedCurrentParams &&
        !chunk.has_terrain_authority() && chunk.voxel_revision() == 0;
    evidence->unedited_halo = true;
    const auto coords = chunk.get_coords();
    std::size_t index = 0;
    // Exactly 27 lookups per mesh job; no world scan or live data read by workers.
    for (int z = -1; z <= 1; ++z) {
        for (int y = -1; y <= 1; ++y) {
            for (int x = -1; x <= 1; ++x, ++index) {
                const IVec3 adjacent = coords + IVec3(x, y, z);
                if (adjacent.x < Chunk::kPackedMinXz || adjacent.x > Chunk::kPackedMaxXz ||
                    adjacent.z < Chunk::kPackedMinXz || adjacent.z > Chunk::kPackedMaxXz ||
                    adjacent.y < Chunk::kPackedMinY || adjacent.y > Chunk::kPackedMaxY) {
                    evidence->unedited_halo = false;
                    continue;
                }
                const auto neighbour = world.find_streamed_chunk(adjacent);
                if (!neighbour || neighbour->get_state() == ChunkState::Loading ||
                    neighbour->get_state() == ChunkState::Unloaded ||
                    neighbour->get_state() == ChunkState::Unloading) {
                    evidence->unedited_halo = false;
                    continue;
                }
                evidence->halo[index] = {
                    neighbour, neighbour->near_terrain_epoch.load(std::memory_order_acquire)};
                if (neighbour->sdf_provenance() != ChunkSdfProvenance::GeneratedCurrentParams ||
                    neighbour->has_terrain_authority() || neighbour->voxel_revision() != 0 ||
                    (neighbour->sdf_data.size() != kFullSdfLattice &&
                     neighbour->heightmap_data.size() != kHeightmapCells)) {
                    evidence->unedited_halo = false;
                }
            }
        }
    }
    return evidence;
}

std::size_t MeshingSnapshotBytes(const Luminumbra::Chunk& chunk,
                                 bool terrain_required,
                                 const Luminumbra::Chunk& water_source) {
    std::size_t bytes = 0;
    if (terrain_required) {
        if (chunk.sdf_data.size() == kFullSdfLattice) {
            bytes += kFullSdfLattice * sizeof(float);
        }
        if (chunk.heightmap_data.size() == kHeightmapCells) {
            bytes += kHeightmapCells * sizeof(float);
        }
        if (chunk.material_data.size() == kFullSdfLattice) {
            bytes += kFullSdfLattice * sizeof(Luminumbra::u8);
        }
    }
    const int resolution = water_source.current_water_resolution.load(std::memory_order_acquire);
    if (resolution > 1 && resolution <= 32) {
        const auto cells =
            static_cast<std::size_t>(resolution) * static_cast<std::size_t>(resolution);
        bytes += std::min(cells, water_source.water_level_data.size()) * sizeof(float);
        bytes += std::min(cells, water_source.water_flow_data.size()) * sizeof(Luminumbra::Vec2);
        bytes += std::min(cells, water_source.water_sim_terrain_height.size()) * sizeof(float);
        if (water_source.water_depth_mm.size() == cells) {
            bytes += cells * sizeof(std::int32_t);
        }
        // Every supported snapshot allocates the entire ring, even with absent neighbours.
        // The checked resolution bounds it to 132 cells before allocation.
        bytes += Luminumbra::World::MarchingCubes::WaterRingCellCount(resolution) *
                 (sizeof(float) + sizeof(std::int32_t));
    }
    return bytes;
}

template<typename T>
FastNoise::SmartNode<T> NewWorldNoise() {
    // Keep world generation on one x86 SIMD implementation. Auto-selection
    // otherwise changes persisted terrain when the same build moves between
    // AVX2 and AVX-512 hosts.
    return FastNoise::New<T>(FastSIMD::Level_AVX2);
}

constexpr float kCaveSurfaceCapDepth = 18.0f;
constexpr float kCaveSurfaceFullDepth = 24.0f;
// surface-break feature width above the cap. The blend ramps from a
// per-column effective_cap to effective_cap + this, so when effective_cap drops
// to 0 inside a feature footprint the cave noise reaches the surface.
constexpr float kCaveSurfaceCapBand = kCaveSurfaceFullDepth - kCaveSurfaceCapDepth;

// distinct placement salt for surface-break dolines/cave-mouths, kept
// separate from every structure/biome stream (StructurePlacement salts).
constexpr u32 kSurfaceBreakSalt = 0xA3CA7E5u;

// Air this far under the generated surface marks a cave, sinkhole or cenote mouth.
constexpr float kOpeningProbeDepth = 0.5f;

// Half the diagonal of a one-metre cell: every cell that a rock touches then has a
// corner within this distance of the rock.
constexpr float kRockCellReach = 0.71f;

// `x` and `z` are relative to the corner of the rocks' column.
bool RockStandsNear(const ::luminumbra::body::ColumnRocks& rocks, float x, float z) {
    return std::ranges::any_of(rocks.poses, [&](const ::luminumbra::body::RockPose& pose) {
        const float dx = x - pose.origin.x;
        const float dz = z - pose.origin.z;
        const float c = std::cos(pose.yaw);
        const float s = std::sin(pose.yaw);
        const float part_x = c * dx - s * dz;
        const float part_z = s * dx + c * dz;
        return std::ranges::any_of((*rocks.shapes)[pose.shape].solids, [&](const auto& solid) {
            const auto box = ::luminumbra::body::BoxOf(solid, pose);
            const auto gap = [](float part, float center, float half_extent) {
                return std::max(std::abs(part - center) - half_extent, 0.0f);
            };
            return std::hypot(gap(part_x, box.center.x, box.half_extents.x),
                              gap(part_z, box.center.z, box.half_extents.z)) <= kRockCellReach;
        });
    });
}

float smoothstep01(float value) {
    const float t = std::clamp(value, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

//  generalized cap blend: the depth at which the cave field starts to win is
// the PER-COLUMN effective_cap (18 everywhere except inside a feature footprint).
// Byte-identical to the original cave_surface_blend(td) when effective_cap == 18.
float cave_surface_blend(float terrain_density, float effective_cap) {
    const float depth_below_surface = std::max(0.0f, -terrain_density);
    return smoothstep01((depth_below_surface - effective_cap) / kCaveSurfaceCapBand);
}

float surface_capped_cave_density(float terrain_density,
                                  float raw_cave_noise,
                                  const TerrainGenParams& params,
                                  float effective_cap) {
    const float cave_val = std::clamp((raw_cave_noise + 1.0f) * 0.5f, 0.0f, 1.0f);
    const float cave_density = (cave_val - params.cave_threshold) * params.cave_carve_value;
    const float cap_blend = cave_surface_blend(terrain_density, effective_cap);
    return terrain_density + (cave_density - terrain_density) * cap_blend;
}

// CSG smooth subtraction via EXPONENTIAL smin (associative + commutative -> order-
// free across SIMD lanes and chunk seams). k <= 0 => hard max (crisp). Subtraction
// of carve C from field F is max(F, -C); the soft form is -smin(-F, C, k) folded
// into max via the exp identity. Implemented directly as the associative
// exp combine so disabling (k<=0) is the exact hard max.
float exp_smax(float a, float b, float k) {
    if (k <= 0.0f) {
        return std::max(a, b);
    }
    // -k * log2(exp2(-a/k) + exp2(-b/k)) is the exp-smin; smax(a,b)=-smin(-a,-b).
    const float res = std::exp2(a / k) + std::exp2(b / k);
    // Keep historical finite results exactly. Extreme smoothing widths may
    // overflow or underflow both exponentials, so factor out the larger term.
    if (!std::isfinite(res) || res == 0.0f)
        return std::max(a, b) + k * std::log2(1.0f + std::exp2(-std::abs(a - b) / k));
    return k * std::log2(res);
}

//  apply: combine caves with the per-column cap, then CSG-subtract the
// analytic sinkhole carve. Revision 3 carries a density delta that can make
// solid ground positive (air). Older worlds retain the negated carve field.
// When effective_cap==18 and feature_carve==0 and carve_smoothness<=0 this is
// byte-identical to the original apply_cave_field.
float apply_cave_field(float terrain_density,
                       float raw_cave_noise,
                       const TerrainGenParams& params,
                       float effective_cap,
                       float feature_carve) {
    const float caves = std::max(
        terrain_density,
        surface_capped_cave_density(terrain_density, raw_cave_noise, params, effective_cap));
    if (feature_carve <= 0.0f) {
        return caves;
    }
    if (params.surface_sampling_revision >= kClimateTerrainRevision)
        return std::max(caves, terrain_density + feature_carve);
    return exp_smax(caves, -feature_carve, params.carve_smoothness);
}

// ----  deterministic placement primitives (mirror StructurePlacement) ----
// All-unsigned; no int*prime UB. Same magic constants as the GLSL port so CPU and
// GPU produce bit-identical placement.
constexpr u64 kSbFnvOffsetBasis = 14695981039346656037ull;
constexpr u64 kSbFnvPrime = 1099511628211ull;

void SbFnvMix32(u64& hash, u32 value) {
    for (int i = 0; i < 4; ++i) {
        hash ^= static_cast<u64>((value >> (i * 8)) & 0xFFu);
        hash *= kSbFnvPrime;
    }
}

// Per-cell stream seed: world seed + salt + signed cell coords (two's-complement
// reinterpreted as u32, matching the GLSL int->uint bit reinterpretation).
u64 SbCellSeed(int world_seed, u32 salt, int cell_x, int cell_z) {
    u64 h = kSbFnvOffsetBasis;
    SbFnvMix32(h, static_cast<u32>(world_seed));
    SbFnvMix32(h, salt);
    SbFnvMix32(h, static_cast<u32>(cell_x));
    SbFnvMix32(h, static_cast<u32>(cell_z));
    return h;
}

struct SbSplitMix64 {
    u64 state;
    explicit SbSplitMix64(u64 seed)
        : state(seed) {}
    u64 next() {
        state += 0x9E3779B97F4A7C15ull;
        u64 z = state;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
        return z ^ (z >> 31);
    }
    float next_unit() {
        return static_cast<float>(next() >> 11) * (1.0f / 9007199254740992.0f);
    }
};

// IQ signed-distance primitives (negative inside). Used to carve sinkholes.
// sdVerticalCapsule: cenote shaft, a vertical capsule of radius r and height h
// rising from p0 = base. Here p is the point relative to the capsule base.
float sdVerticalCapsule(float px, float py, float pz, float h, float r) {
    const float cy = py - std::clamp(py, 0.0f, h);
    return std::sqrt(px * px + cy * cy + pz * pz) - r;
}

// sdCappedCone (IQ): a funnel. h = half-height, r1 = bottom radius, r2 = top
// radius. p is relative to the cone center. We use it inverted (wide at top) for a
// doline funnel by passing r1 < r2.
float sdCappedCone(float px, float py, float pz, float h, float r1, float r2) {
    const float qx = std::sqrt(px * px + pz * pz);
    const float k1x = r2, k1y = h;
    const float k2x = r2 - r1, k2y = 2.0f * h;
    const float cax = qx - std::min(qx, (py < 0.0f) ? r1 : r2);
    const float cay = std::abs(py) - h;
    const float k2dot = k2x * k2x + k2y * k2y;
    const float t =
        std::clamp(((k1x - qx) * k2x + (k1y - py) * k2y) / std::max(1e-6f, k2dot), 0.0f, 1.0f);
    const float cbx = qx - k1x + k2x * t;
    const float cby = py - k1y + k2y * t;
    const float s = (cbx < 0.0f && cay < 0.0f) ? -1.0f : 1.0f;
    return s * std::sqrt(std::min(cax * cax + cay * cay, cbx * cbx + cby * cby));
}

// Decoded surface-break feature (one accepted doline cell).
struct SurfaceBreakFeature {
    bool valid = false;
    float center_x = 0.0f;
    float center_z = 0.0f;
    float radius = 0.0f; // surface footprint radius (m), < max_feature_radius
    float depth = 0.0f;  // funnel depth (m)
    bool shaft = false;  // true => vertical capsule (cenote), false => cone funnel
};

// Decode the feature (if any) authored in doline cell (cx, cz). Pure fn of seed +
// cell coords. The same decode runs on CPU and GPU.
SurfaceBreakFeature
CalculateSurfaceBreakCell(int seed, int cx, int cz, const TerrainGenParams& params) {
    SurfaceBreakFeature f;
    SbSplitMix64 rng(SbCellSeed(seed, kSurfaceBreakSalt, cx, cz));
    const float accept = rng.next_unit();
    if (accept >= params.surface_break_density) {
        return f; // rejected -> no feature in this cell
    }
    const float cs = params.feature_cell_size;
    // Jittered center inside the cell (keep a margin so the footprint stays in the
    // 3x3 scan: center jitter is full-cell but radius < cell guarantees support
    // reaches at most into the immediate neighbor cells).
    const float jx = rng.next_unit();
    const float jz = rng.next_unit();
    f.center_x = (static_cast<float>(cx) + jx) * cs;
    f.center_z = (static_cast<float>(cz) + jz) * cs;
    // Power-law diameter (truncated Pareto, beta ~ 2.5): D = Dmin * (1-u)^(-1/(b-1)).
    const float u = rng.next_unit();
    constexpr float kBeta = 2.5f;
    constexpr float kDmin = 6.0f; // metres
    const float kDmax = std::min(120.0f, 2.0f * params.max_feature_radius);
    float diameter = kDmin * std::pow(std::max(1e-4f, 1.0f - u), -1.0f / (kBeta - 1.0f));
    diameter = std::clamp(diameter, kDmin, kDmax);
    f.radius = std::min(0.5f * diameter, params.max_feature_radius * 0.999f);
    // Depth ~ 0.2..0.5 * D.
    const float depth_frac = 0.2f + 0.3f * rng.next_unit();
    f.depth = depth_frac * diameter;
    f.shaft = rng.next_unit() < 0.25f; // a quarter are deep cenote shafts
    f.valid = true;
    return f;
}

SurfaceBreakFeature
DecodeSurfaceBreakCell(int seed, int cx, int cz, const TerrainGenParams& params) {
    // Scalar density queries revisit the same 3x3 neighborhood at every height.
    // Keep the pure decoder's complete input, including float bits, so reuse is
    // independent of world lifetime, parameter changes and worker scheduling.
    struct Key {
        int seed = 0;
        int x = 0;
        int z = 0;
        u32 density = 0;
        u32 cell_size = 0;
        u32 max_radius = 0;
        bool operator==(const Key&) const = default;
    };
    struct Entry {
        Key key;
        SurfaceBreakFeature feature;
        bool occupied = false;
    };
    static thread_local std::array<Entry, 64> entries{};
    const Key key{seed,
                  cx,
                  cz,
                  std::bit_cast<u32>(params.surface_break_density),
                  std::bit_cast<u32>(params.feature_cell_size),
                  std::bit_cast<u32>(params.max_feature_radius)};
    const auto index = (static_cast<u32>(cx) & 7u) | ((static_cast<u32>(cz) & 7u) << 3u);
    auto& entry = entries[index];
    if (!entry.occupied || entry.key != key) {
        entry.feature = CalculateSurfaceBreakCell(seed, cx, cz, params);
        entry.key = key;
        entry.occupied = true;
    }
    return entry.feature;
}

// Fixed per-call working sets: misses replace FIFO, never grow with vertex count.
template<class Key, class Value, std::size_t Capacity>
class SamplingWorkingSet {
    struct Entry {
        Key key{};
        Value value{};
    };
    std::array<Entry, Capacity> entries{};
    std::size_t used = 0;
    std::size_t next = 0;

public:
    Value* find(const Key& key) {
        for (std::size_t i = 0; i < used; ++i) {
            if (entries[i].key == key)
                return &entries[i].value;
        }
        return nullptr;
    }
    const Value& insert(const Key& key, Value value) {
        entries[next] = {key, std::move(value)};
        const auto index = next;
        next = (next + 1) % Capacity;
        used = std::min(used + 1, Capacity);
        return entries[index].value;
    }
};

SurfaceBreakFeature
CachedSurfaceBreakCell(int seed,
                       int cx,
                       int cz,
                       const TerrainGenParams& params,
                       SamplingWorkingSet<std::pair<int, int>, SurfaceBreakFeature, 16>& features,
                       std::size_t& sampled_cells) {
    const std::pair<int, int> key{cx, cz};
    if (const auto* value = features.find(key))
        return *value;
    ++sampled_cells;
    return features.insert(key, DecodeSurfaceBreakCell(seed, cx, cz, params));
}

// Legacy single-material classifier (biome_id == kNoBiome). Kept as the exact
// float-op sequence the pre-biome implementation used so disabled worlds stay
// byte-zero; SurfaceMaterialForColumn dispatches here when no biome applies.
MaterialType classify_material_legacy(float world_y, float final_height) {
    if (world_y < 34.0f && final_height < 36.0f) {
        return MaterialType::Sand;
    }
    const float depth = final_height - world_y;
    if (depth < 1.0f) {
        return MaterialType::Grass;
    }
    if (depth < 5.0f) {
        return MaterialType::Soil;
    }
    return MaterialType::Stone;
}

// (clear_completed_job_handle removed by  : batch handles
// now live in the lane FIFOs and retire when their batch publishes.)

bool has_active_job(const JobHandle& handle) {
    return handle.counter && handle.counter->load(std::memory_order_acquire) > 0;
}

// Jobs that use the locals of steps have to end before those locals do.
struct JobsGuard {
    JobSystem& jobs;
    const JobHandle& handle;
    ~JobsGuard() {
        jobs.wait(handle);
    }
};

// LOD selection for a surface horizon ring. `lod0_radius` is the ring distance
// (inclusive) that renders at full-SDF LOD0; rings beyond it fall to LOD1 then
// LOD2 by the same 2/3-of-surface_radius threshold as before. Historically the
// LOD0 boundary was tied to the COLLISION radius (rings that get colliders are
// the rings rendered at full detail). The preview decouples them: it wants a
// larger full-detail RENDER slice (caves/overhangs) than its collision radius,
// so it passes an explicit lod0_radius without paying for gameplay collision.
int horizon_lod_for_ring(int ring_distance, int surface_radius, int lod0_radius) {
    if (ring_distance <= lod0_radius) {
        return 0;
    }

    const int mid_lod_ring = std::max(lod0_radius, (surface_radius * 2) / 3);
    return ring_distance <= mid_lod_ring ? 1 : 2;
}

int horizontal_ring_distance(int dx, int dz) {
    return std::max(std::abs(dx), std::abs(dz));
}

int horizontal_distance_sq(int dx, int dz) {
    return dx * dx + dz * dz;
}

u64 horizontal_chunk_key(int x, int z) {
    return (static_cast<u64>(static_cast<u32>(x)) << 32u) | static_cast<u32>(z);
}

int streaming_radius_for_pressure(std::size_t active_chunks,
                                  std::size_t loading_chunks,
                                  std::size_t idle_chunks,
                                  bool generation_active,
                                  bool meshing_active,
                                  std::size_t anchor_count) {
    const std::size_t pending_chunks = loading_chunks + idle_chunks;
    int radius = RENDER_DISTANCE;
    if (active_chunks < 800u && !generation_active) {
        radius = std::min(radius, 24);
    } else if (generation_active || meshing_active ||
               pending_chunks > static_cast<std::size_t>(MAX_CHUNKS_TO_PROCESS_PER_FRAME * 8)) {
        radius = std::min(radius, 20);
    } else if (active_chunks > STREAMING_MAX_ACTIVE_CHUNKS_BUDGET * 3u / 4u) {
        radius = std::min(radius, 24);
    }

    if (anchor_count > 1u) {
        // Server-scale multi-anchor sessions cannot keep a full client render
        // disc around every avatar. Bound each anchor's wanted radius by the
        // global chunk budget so 20+ spread-out players get fair local AOIs
        // instead of an unbounded union backlog.
        constexpr double kPi = 3.14159265358979323846;
        const double columns_per_anchor =
            static_cast<double>(STREAMING_MAX_ACTIVE_CHUNKS_BUDGET) /
            static_cast<double>(anchor_count * STREAMING_APPROX_CHUNKS_PER_SURFACE_COLUMN);
        const int budget_radius =
            static_cast<int>(std::floor(std::sqrt(std::max(1.0, columns_per_anchor / kPi))));
        radius = std::min(
            radius, std::clamp(budget_radius, STREAMING_MULTI_ANCHOR_MIN_RADIUS, RENDER_DISTANCE));
    }

    return radius;
}

void copy_streaming_state_counts(SHIELD_WorldSystem::StreamingBudgetFrameStats& stats,
                                 const World::ActivationResidencyIndex::LifecycleCounts& counts) {
    stats.ready_chunks = counts.ready_chunks;
    stats.renderable_chunks = counts.renderable_chunks;
    stats.idle_chunks = counts.idle_chunks;
    stats.loading_chunks = counts.loading_chunks;
    stats.meshing_chunks = counts.meshing_chunks;
}

bool HasAuthoritativeHeightmapOnly(const Chunk& chunk) {
    return chunk.has_terrain_authority() && chunk.sdf_data.empty() &&
           chunk.heightmap_data.size() == kHeightmapCells;
}

int TerrainMeshLod(const Chunk& chunk, int requested_lod) {
    // Saved heightmaps cannot supply the full lattice required by terrain LOD0.
    return HasAuthoritativeHeightmapOnly(chunk) ? std::max(requested_lod, 1) : requested_lod;
}

u8 RequiredTransitionFaces(const World::ActivationResidencyIndex& index,
                           const Chunk& chunk,
                           int lod_level,
                           int step) {
    // Read indexed neighbor LODs on the owner thread. Descriptors carry the
    // complete mask through bounded dispatch subpasses; later passes detect
    // newly arrived seams without rescanning the world during dispatch.
    const auto& meshed_columns = index.columns();
    if (step <= 1) {
        return Luminumbra::World::MarchingCubes::kNoTransitionFaces;
    }
    const IVec3 coords = chunk.get_coords();
    u8 required = Luminumbra::World::MarchingCubes::kNoTransitionFaces;
    auto require_face_if_neighbor_is_finer =
        [&](int dx, int dz, Luminumbra::World::MarchingCubes::TerrainTransitionFace face) {
            const auto column_it =
                meshed_columns.find(horizontal_chunk_key(coords.x + dx, coords.z + dz));
            if (column_it == meshed_columns.end()) {
                return;
            }
            for (const auto& [neighbor_id, neighbor] : column_it->second.residents) {
                (void)neighbor_id;
                if (neighbor->mesh_vertices.empty() || neighbor->mesh_indices.empty())
                    continue;
                const int neighbor_lod = neighbor->current_lod.load(std::memory_order_acquire);
                if (neighbor_lod < 0)
                    continue;
                if (neighbor_lod < lod_level ||
                    (neighbor_lod != lod_level && neighbor->get_coords().y != coords.y)) {
                    required |=
                        static_cast<Luminumbra::World::MarchingCubes::TerrainTransitionFaceMask>(
                            face);
                    return;
                }
            }
        };
    require_face_if_neighbor_is_finer(-1, 0, Luminumbra::World::MarchingCubes::TransitionFaceMinX);
    require_face_if_neighbor_is_finer(1, 0, Luminumbra::World::MarchingCubes::TransitionFaceMaxX);
    require_face_if_neighbor_is_finer(0, -1, Luminumbra::World::MarchingCubes::TransitionFaceMinZ);
    require_face_if_neighbor_is_finer(0, 1, Luminumbra::World::MarchingCubes::TransitionFaceMaxZ);
    return required;
}

bool HasRenderableGeometry(const Chunk& chunk) {
    return (!chunk.mesh_vertices.empty() && !chunk.mesh_indices.empty()) ||
           (!chunk.water_mesh_vertices.empty() && !chunk.water_mesh_indices.empty());
}

void ClearPublishedWaterMesh(const SHIELD_WorldSystem& world_system, Chunk& chunk) {
    if (!chunk.water_mesh_vertices.empty() || !chunk.water_mesh_indices.empty()) {
        world_system.notify_renderable_chunks_changed();
    }
    chunk.water_mesh_vertices.clear();
    chunk.water_mesh_indices.clear();
    chunk.water_mesh_generated.store(false, std::memory_order_release);
}

template<typename Iterator>
void ClearUnavailableWaterMesh(const SHIELD_WorldSystem& world_system,
                               const Iterator& resident,
                               const Iterator& end) {
    if (resident == end) {
        return;
    }
    // The last source can disappear while a remote owner still holds geometry
    // or a pending snapshot. Retain terrain readiness when rejecting that water.
    Chunk& owner = *resident->second;
    const bool had_geometry =
        !owner.water_mesh_vertices.empty() || !owner.water_mesh_indices.empty();
    ClearPublishedWaterMesh(world_system, owner);
    if (had_geometry) {
        // Publish the empty replacement: upload discovery keys on this version, and a
        // terrain-renderable owner would otherwise keep drawing its old water.
        owner.water_mesh_version.fetch_add(1);
    }
    ++owner.water_mesh_owner_version;
}

bool replace_chunk_collision(PhysicsSystem& physics_system, Luminumbra::Chunk& chunk) {
    if (!physics_system.refresh_chunk_collision(chunk)) {
        return false;
    }
    chunk.has_collision.store(true, std::memory_order_release);
    return true;
}

} // namespace

// Chunk jobs own these snapshots. At shipping cell pitches, four region/cell
// entries cover a chunk crossing both seams; 3x3 feature neighborhoods fit in
// sixteen cells. Smaller pitches and arbitrary batches may evict/recompute,
// with the same fixed storage bound.
struct SHIELD_WorldSystem::SamplingCache {
    SamplingWorkingSet<std::pair<std::int64_t, std::int64_t>,
                       std::shared_ptr<const std::vector<float>>,
                       4>
        hydro;
    SamplingWorkingSet<std::pair<std::int64_t, std::int64_t>,
                       std::shared_ptr<const World::LakeField::Lakes>,
                       4>
        lakes;
    SamplingWorkingSet<std::pair<int, int>, SurfaceBreakFeature, 16> features;
    MaterialSamplingWork work{};
};

struct SHIELD_WorldSystem::WaterfallCrestCache {
    std::once_flag once;
    std::vector<World::WaterfallSite> sites;
    std::vector<ChunkID> columns;
    std::atomic<std::uint64_t> scans{0};
};

const std::vector<ChunkID>& SHIELD_WorldSystem::waterfall_crest_columns() const {
    const auto scope = acquire_worldgen_sample_scope();
    (void)waterfall_sites_for_meshing();
    return m_waterfall_crest_cache->columns;
}

const std::vector<World::WaterfallSite>& SHIELD_WorldSystem::waterfall_sites_for_meshing() const {
    auto& cache = *m_waterfall_crest_cache;
    std::call_once(cache.once, [this, &cache] {
        auto sites = World::DetectWaterfalls(*this);
        // At most 2 * 385 * 385 candidates from the default lattice before clustering.
        std::vector<ChunkID> columns;
        columns.reserve(sites.size());
        for (const auto& site : sites) {
            const auto coords = world_to_chunk_coords({site.crest.x, 0.0f, site.crest.z});
            if (coords.x < Chunk::kPackedMinXz || coords.x > Chunk::kPackedMaxXz ||
                coords.z < Chunk::kPackedMinXz || coords.z > Chunk::kPackedMaxXz) {
                continue;
            }
            columns.push_back(Chunk::calculate_id(coords));
        }
        std::sort(columns.begin(), columns.end());
        columns.erase(std::unique(columns.begin(), columns.end()), columns.end());
        cache.sites = std::move(sites);
        cache.columns = std::move(columns);
        cache.scans.fetch_add(1, std::memory_order_relaxed);
    });
    return cache.sites;
}

std::uint64_t SHIELD_WorldSystem::waterfall_crest_scan_count() const {
    const auto scope = acquire_worldgen_sample_scope();
    return m_waterfall_crest_cache->scans.load(std::memory_order_relaxed);
}

void SHIELD_WorldSystem::debug_set_waterfall_crest_columns(std::vector<ChunkID> columns) {
    auto cache = std::make_unique<WaterfallCrestCache>();
    std::call_once(cache->once, [&] { cache->columns = std::move(columns); });
    m_waterfall_crest_cache = std::move(cache);
}

SHIELD_WorldSystem::SHIELD_WorldSystem(JobSystem* job_system,
                                       WaterSystem* water_system,
                                       const TerrainGenParams& params,
                                       int seed)
    : m_job_system(job_system)
    , m_params(params)
    , m_seed(seed)
    , m_water_system(water_system) {
    m_far_density_jobs = std::make_unique<FarDensityJobs>(*this);
    reinitialize_noise();
}

SHIELD_WorldSystem::SHIELD_WorldSystem(const SHIELD_WorldSystem& source, WaterSeedSamplerTag)
    : m_job_system(nullptr)
    , m_params(source.m_params)
    , m_seed(source.m_seed)
    , m_terrain_generator(source.m_terrain_generator)
    , m_cave_generator(source.m_cave_generator)
    , m_spaghetti_generator(source.m_spaghetti_generator)
    , m_worley_generator(source.m_worley_generator)
    , m_island_mask_generator(source.m_island_mask_generator)
    , m_continentalness_generator(source.m_continentalness_generator)
    , m_erosion_generator(source.m_erosion_generator)
    , m_peaks_generator(source.m_peaks_generator)
    , m_warp_generator(source.m_warp_generator)
    , m_temperature_generator(source.m_temperature_generator)
    , m_humidity_generator(source.m_humidity_generator)
    , m_river_generator(source.m_river_generator)
    , m_water_system(nullptr) {
    m_far_density_jobs = std::make_unique<FarDensityJobs>(*this);
    m_waterfall_crest_cache = std::make_unique<WaterfallCrestCache>();
    // The epoch is held by capture. Nodes are configured before publication and
    // replaced on reset, never mutated. Surface/rest sampling does not consult
    // material or structure tables: no content reload or world-sized data copy.
    // Both worlds bake the same bytes, so they share relief and lake caches.
    m_hydro_cache = source.m_hydro_cache;
    m_lake_field = make_lake_field(source.m_lake_field.get());
    // Same seed and params, so the same start (and a recorded one stays recorded).
    m_chosen_start = source.CachedStartIfKnown();
}

std::shared_ptr<const SHIELD_WorldSystem> SHIELD_WorldSystem::capture_water_seed_sampler() const {
    const auto scope = acquire_worldgen_sample_scope();
    return std::shared_ptr<const SHIELD_WorldSystem>(
        new SHIELD_WorldSystem(*this, WaterSeedSamplerTag{}));
}

std::uint64_t SHIELD_WorldSystem::WaterSeedWork::total_requested() const {
    return std::accumulate(requested.begin(), requested.end(), std::uint64_t{0});
}

std::uint64_t SHIELD_WorldSystem::WaterSeedWork::total_cache_hits() const {
    return std::accumulate(cache_hits.begin(), cache_hits.end(), std::uint64_t{0});
}

std::uint64_t SHIELD_WorldSystem::WaterSeedWork::total_computed() const {
    return std::accumulate(computed.begin(), computed.end(), std::uint64_t{0});
}

SHIELD_WorldSystem::WaterSeedWork SHIELD_WorldSystem::water_seed_work() const {
    WaterSeedWork work;
    for (std::size_t site = 0; site < WaterSeedWork::kSites; ++site) {
        work.requested[site] =
            m_water_seed_counters.requested[site].load(std::memory_order_relaxed);
        work.cache_hits[site] =
            m_water_seed_counters.cache_hits[site].load(std::memory_order_relaxed);
        work.computed[site] = m_water_seed_counters.computed[site].load(std::memory_order_relaxed);
    }
    work.busy_lookups = m_water_seed_columns.busy_lookups();
    work.busy_stores = m_water_seed_columns.busy_stores();
    return work;
}

void SHIELD_WorldSystem::ComputeHighWaterSeedColumn(HighWaterSeedInputs& inputs,
                                                    const IVec3& coords,
                                                    WaterSeedSite site) const {
    // The 256 cell centres, and so both arrays, depend on the column (coords.x, coords.z) and
    // the terrain generation only: GetTerrainHeightAt and WaterLevelAt read the seed, the
    // parameters and the noise nodes (all replaced under the exclusive epoch, which also
    // advances the generation) and nothing a chunk edit, a structure or the y coordinate
    // can change. The sampling scope the callers hold keeps the generation fixed here.
    const auto index = static_cast<std::size_t>(site);
    m_water_seed_counters.requested[index].fetch_add(1, std::memory_order_relaxed);
    const std::uint64_t generation = water_seed_terrain_generation();
    if (m_water_seed_columns.lookup(coords.x, coords.z, generation, inputs)) {
        inputs.resolution = HighWaterSeedInputs::kResolution;
        inputs.ready.store(true, std::memory_order_release);
        m_water_seed_counters.cache_hits[index].fetch_add(1, std::memory_order_relaxed);
        return;
    }
    ComputeHighWaterSeedInputs(inputs, coords, *this);
    m_water_seed_counters.computed[index].fetch_add(1, std::memory_order_relaxed);
    m_water_seed_columns.store(coords.x, coords.z, generation, inputs);
}

std::shared_ptr<const SHIELD_WorldSystem> SHIELD_WorldSystem::capture_save_sampler() const {
    const auto scope = acquire_worldgen_sample_scope();
    auto sampler =
        std::shared_ptr<SHIELD_WorldSystem>(new SHIELD_WorldSystem(*this, WaterSeedSamplerTag{}));
    sampler->m_biome_table = m_biome_table;
    sampler->m_biomes_enabled = m_biomes_enabled;
    return sampler;
}

SHIELD_WorldSystem::~SHIELD_WorldSystem() {
    // Teardown fences every owned callback without publishing or admitting work.
    quiesce_streaming_jobs_for_save();
    for (const auto& [id, chunk] : m_streaming_state.chunks) {
        (void)id;
        chunk->invalidate_near_terrain_snapshot();
    }
    if (m_far_world_changes) {
        m_far_world_changes->clear();
    }
}

void SHIELD_WorldSystem::release_session_services(SessionServicesKey) {
    quiesce_streaming_jobs_for_save();
    m_job_system = nullptr;
    m_water_system = nullptr;
    m_voxelEditObserver = {};
    m_waterAuthorityObserver = {};
    m_durable_chunk_loader = {};
    m_durable_chunk_fault = {};
}
bool SHIELD_WorldSystem::session_services_released() const {
    return !m_job_system && !m_water_system && !m_voxelEditObserver && !m_waterAuthorityObserver &&
           !m_durable_chunk_loader && !m_durable_chunk_fault;
}

void SHIELD_WorldSystem::wait_for_generation_jobs() {
    if (m_job_system) {
        for (auto& batch : m_streaming_state.generation_batches) {
            if (batch.handle.counter) {
                m_job_system->wait(batch.handle);
            }
        }
    }
    // main-thread generation publication (Loading→Idle
    // flips + FIFO pops). Force: an explicit drain is a legal full-publish.
    publish_completed_generation_jobs(/*force=*/true);
}

bool SHIELD_WorldSystem::publish_front_generation_batch(bool force) {
    // Publish EXACTLY the front batch if its jobs have all completed AND (in
    // the non-force regime) its due tick has arrived. Flips are ON THE MAIN
    // THREAD (the gen job only stages data + raises pending_generation_ready
    // the chunk state machine is main-thread-owned). A chunk whose job
    // never completed (crash) keeps Loading and never re-candidates — the
    // same terminal behavior the old in-job flip had on a crash; its batch
    // pops with the rest once the batch counter drains (a crashed job still
    // decrements it).
    if (m_streaming_state.generation_batches.empty()) {
        return false;
    }
    auto& front = m_streaming_state.generation_batches.front();
    if (!force && front.due_tick >= 0) {
        // activation queue: a tick-stamped (server) batch publishes EXCLUSIVELY via
        // activate_due / the explicit force drains — never via a per-frame
        // hook. A hook publishing a due batch at update-start would land the
        // state flips BEFORE the tick's candidate pass while activate_due
        // lands them after, making the scheduler's view depend on whether
        // workers happened to be drained at that instant (wall-clock — the
        // release-moving run!=replay this rule fixed).
        return false;
    }
    if (has_active_job(front.handle)) {
        return false; // FIFO head still running — later batches wait their turn
    }
    for (auto& chunk : front.chunks) {
        if (!chunk) {
            continue;
        }
        if (chunk->pending_generation_ready.load(std::memory_order_acquire)) {
            chunk->pending_generation_ready.store(false, std::memory_order_release);
            invalidate_collision_samples(chunk->get_coords());
            if (chunk->get_state() == Luminumbra::ChunkState::Loading) {
                set_renderable_chunk_state(*chunk, Luminumbra::ChunkState::Idle);
            }
            // Only an owner (e.g. a water-only backfill) can enter the
            // published far source when Loading ends.
            if (m_far_world_changes && chunk->has_simulation_authority()) {
                m_far_world_changes->notify(chunk->get_coords(),
                                            World::FarWorldAuthorityChange::Membership);
            }
            // Publish invalidation with authority, never from the generating job.
            const auto it = m_streaming_state.chunks.find(chunk->get_id());
            if (it != m_streaming_state.chunks.end() && it->second == chunk)
                publish_generated_column_span(*chunk);
        }
    }
    m_streaming_state.generation_batches.pop_front();
    return true;
}

void SHIELD_WorldSystem::publish_completed_generation_jobs(bool force) {
    // Drain every publishable front batch, in FIFO order (publication order
    // == dispatch order — deterministic).
    while (publish_front_generation_batch(force)) {}
}

std::vector<IVec3> SHIELD_WorldSystem::generation_queue_prefix(std::size_t max_count) const {
    // Bound diagnostic storage independently of world size and caller input.
    const auto count = std::min(max_count, std::size_t{1024});
    std::vector<IVec3> result;
    result.reserve(count);
    for (const auto& batch : m_streaming_state.generation_batches) {
        for (const auto& chunk : batch.chunks) {
            if (result.size() == count)
                return result;
            if (chunk)
                result.push_back(chunk->get_coords());
        }
    }
    return result;
}

void SHIELD_WorldSystem::wait_for_meshing_jobs() {
    if (m_job_system) {
        for (auto& batch : m_streaming_state.meshing_batches) {
            if (batch.handle_high.counter) {
                m_job_system->wait(batch.handle_high);
            }
            if (batch.handle.counter) {
                m_job_system->wait(batch.handle);
            }
        }
    }

    process_completed_meshing_jobs(/*force=*/true);
}

bool SHIELD_WorldSystem::meshing_jobs_active() const {
    for (const auto& batch : m_streaming_state.meshing_batches) {
        if (has_active_job(batch.handle) || has_active_job(batch.handle_high)) {
            return true;
        }
    }
    return false;
}

bool SHIELD_WorldSystem::generation_jobs_active() const {
    for (const auto& batch : m_streaming_state.generation_batches) {
        if (has_active_job(batch.handle)) {
            return true;
        }
    }
    return false;
}

bool SHIELD_WorldSystem::meshing_batch_outstanding() const {
    return !m_streaming_state.meshing_batches.empty();
}

bool SHIELD_WorldSystem::generation_batch_outstanding() const {
    return !m_streaming_state.generation_batches.empty();
}

std::size_t SHIELD_WorldSystem::pending_publication_chunks() const {
    std::size_t pending = m_streaming_state.promotion_job_chunks.size() +
                          m_streaming_state.pending_promotion_mesh.size();
    // Streaming updates bound FIFO depths to kMaxGenerationBatchesInFlight (3)
    // and kMaxMeshingBatchesInFlight (9); boot generation callers drain explicitly.
    // No per-chunk scan or worker-counter read.
    for (const auto& batch : m_streaming_state.generation_batches)
        pending += batch.chunks.size();
    for (const auto& batch : m_streaming_state.meshing_batches)
        pending += batch.chunks.size();
    return pending;
}

bool SHIELD_WorldSystem::sim_available_lod0(const ::Luminumbra::Chunk& chunk) {
    // Barrier-era definition: the LOD0 render mesh has published. The
    // activation queue redefines this to tick-keyed availability at the
    // barrier-swap increment (activation queue ) — one function, all consumers.
    return chunk.current_lod.load(std::memory_order_acquire) == 0 && !chunk.mesh_vertices.empty() &&
           !chunk.mesh_indices.empty();
}

bool SHIELD_WorldSystem::promotion_jobs_active() const {
    return has_active_job(m_streaming_state.promotion_job_handle) ||
           has_active_job(m_streaming_state.promotion_job_handle_high);
}

bool SHIELD_WorldSystem::promotion_pipeline_pending() const {
    return promotion_jobs_active() || !m_streaming_state.promotion_job_chunks.empty() ||
           !m_streaming_state.pending_promotion_mesh.empty();
}

// ---  shadow instrumentation (activation queue step 2, ) ---
// Latency shadow for the activation-queue K design: how many SIM TICKS elapse
// between a streaming dispatch and the chunk becoming sim-visible, measured
// under the real barrier. Main-thread only, never hashed, inert at tick -1.

void SHIELD_WorldSystem::shadow_note_generation_dispatch(ChunkID id) {
    if (m_shadow_current_tick < 0) {
        return;
    }
    if (m_shadow_generation_dispatch_tick.emplace(id, m_shadow_current_tick).second) {
        ++m_shadow_gen_dispatches;
    }
}

void SHIELD_WorldSystem::shadow_note_promotion_dispatch(ChunkID id) {
    if (m_shadow_current_tick < 0) {
        return;
    }
    if (m_shadow_promotion_dispatch_tick.emplace(id, m_shadow_current_tick).second) {
        ++m_shadow_promo_dispatches;
    }
}

void SHIELD_WorldSystem::shadow_note_ready(ChunkID id) {
    if (m_shadow_current_tick < 0) {
        return;
    }
    const auto it = m_shadow_generation_dispatch_tick.find(id);
    if (it == m_shadow_generation_dispatch_tick.end()) {
        return; // boot-path / save-adopted chunk, or a re-mesh — not a first activation
    }
    m_shadow_gen_latency_samples.push_back(m_shadow_current_tick - it->second);
    m_shadow_generation_dispatch_tick.erase(it);
}

void SHIELD_WorldSystem::shadow_note_promotion_published(ChunkID id) {
    if (m_shadow_current_tick < 0) {
        return;
    }
    const auto it = m_shadow_promotion_dispatch_tick.find(id);
    if (it == m_shadow_promotion_dispatch_tick.end()) {
        return;
    }
    m_shadow_promo_latency_samples.push_back(m_shadow_current_tick - it->second);
    m_shadow_promotion_dispatch_tick.erase(it);
}

void SHIELD_WorldSystem::shadow_note_evicted(ChunkID id) {
    m_shadow_generation_dispatch_tick.erase(id);
    m_shadow_promotion_dispatch_tick.erase(id);
}

SHIELD_WorldSystem::ActivationShadowReport SHIELD_WorldSystem::activation_shadow_report() const {
    ActivationShadowReport report;
    report.generation_to_ready_ticks = m_shadow_gen_latency_samples;
    report.promotion_to_publish_ticks = m_shadow_promo_latency_samples;
    report.generation_dispatches = m_shadow_gen_dispatches;
    report.promotion_dispatches = m_shadow_promo_dispatches;
    report.still_pending =
        m_shadow_generation_dispatch_tick.size() + m_shadow_promotion_dispatch_tick.size();
    return report;
}

void SHIELD_WorldSystem::quiesce_streaming_jobs_for_save() {
    wait_for_hydro_prefetch_jobs();
    if (!m_job_system) {
        return;
    }
    for (auto& batch : m_streaming_state.generation_batches) {
        if (batch.handle.counter) {
            m_job_system->wait(batch.handle);
        }
    }
    if (m_streaming_state.promotion_job_handle_high.counter) {
        m_job_system->wait(m_streaming_state.promotion_job_handle_high);
    }
    if (m_streaming_state.promotion_job_handle.counter) {
        m_job_system->wait(m_streaming_state.promotion_job_handle);
    }
    for (auto& batch : m_streaming_state.meshing_batches) {
        if (batch.handle_high.counter) {
            m_job_system->wait(batch.handle_high);
        }
        if (batch.handle.counter) {
            m_job_system->wait(batch.handle);
        }
    }
}

void SHIELD_WorldSystem::activate_due(std::int64_t tick) {
    // Publish, in stable due order, exactly the batches due at or
    // before `tick`. A due-but-unfinished batch BLOCKS on its jobs (K
    // under-covering is a wall-clock cost, never a schedule change); a batch
    // with due_tick -1 (no tick source at dispatch) publishes when drained.
    // Until the barrier swap this is exercised only by the
    // ActivationQueueSemantics gtest; the per-tick barrier force-drains
    // everything regardless of due ticks.

    bool dispatched_deferred = false;
    do {
        dispatched_deferred = false;
        // Generation lane.
        while (!m_streaming_state.generation_batches.empty()) {
            auto& front = m_streaming_state.generation_batches.front();
            const bool due =
                front.due_tick < 0 ? !has_active_job(front.handle) : front.due_tick <= tick;
            if (!due) {
                break;
            }
            if (m_job_system && front.handle.counter) {
                m_job_system->wait(front.handle);
            }
            publish_front_generation_batch(/*force=*/true);
        }

        // Promotion lane (depth 1): publish sim truth + dispatch stage B when due.
        if (promotion_pipeline_pending()) {
            const std::int64_t promo_due = m_streaming_state.promotion_due_tick;
            const bool due = promo_due < 0 ? !promotion_jobs_active() : promo_due <= tick;
            if (due) {
                if (m_job_system) {
                    if (m_streaming_state.promotion_job_handle_high.counter) {
                        m_job_system->wait(m_streaming_state.promotion_job_handle_high);
                    }
                    if (m_streaming_state.promotion_job_handle.counter) {
                        m_job_system->wait(m_streaming_state.promotion_job_handle);
                    }
                }
                process_completed_promotion_jobs(/*force=*/true);
                if (!promotion_pipeline_pending()) {
                    m_streaming_state.promotion_due_tick = -1;
                }
            }
        }

        // Meshing lane.
        while (!m_streaming_state.meshing_batches.empty()) {
            auto& front = m_streaming_state.meshing_batches.front();
            const bool due = front.due_tick < 0 ? !(has_active_job(front.handle) ||
                                                    has_active_job(front.handle_high))
                                                : front.due_tick <= tick;
            if (!due) {
                break;
            }
            if (m_job_system) {
                if (front.handle_high.counter) {
                    m_job_system->wait(front.handle_high);
                }
                if (front.handle.counter) {
                    m_job_system->wait(front.handle);
                }
            }
            publish_front_meshing_batch(/*force=*/true);
        }
        // Stage B may have been held behind a full meshing FIFO above. Complete
        // that handoff only after due batches actually freed its lane.
        if (!m_streaming_state.pending_promotion_mesh.empty() &&
            (m_streaming_state.promotion_due_tick < 0 ||
             m_streaming_state.promotion_due_tick <= tick) &&
            m_streaming_state.meshing_batches.size() < kMaxMeshingBatchesInFlight) {
            const auto before = m_streaming_state.pending_promotion_mesh.size();
            process_completed_promotion_jobs(/*force=*/true);
            dispatched_deferred = m_streaming_state.pending_promotion_mesh.size() < before;
        }
        // Deferred descriptors belong to their original dispatch tick. Settle that
        // finite prefix when due, without forcing future batches to publish early.
        if (deferred_meshing_pending() &&
            (m_deferred_meshing_due_tick < 0 || m_deferred_meshing_due_tick <= tick) &&
            !promotion_pipeline_pending() &&
            m_streaming_state.meshing_batches.size() < kMaxMeshingBatchesInFlight) {
            const auto before = m_deferred_meshing_cursor;
            dispatch_deferred_meshing();
            dispatched_deferred = dispatched_deferred || m_deferred_meshing_cursor != before ||
                                  !deferred_meshing_pending();
        }
        // Every continuation consumes a descriptor or completes a stage-B handoff.
        // Tick-stamped jobs block when due; unticked jobs use completion checks.
    } while (dispatched_deferred);
}

void SHIELD_WorldSystem::wait_for_promotion_jobs() {
    if (m_job_system && m_streaming_state.promotion_job_handle_high.counter) {
        m_job_system->wait(m_streaming_state.promotion_job_handle_high);
    }
    if (m_job_system && m_streaming_state.promotion_job_handle.counter) {
        m_job_system->wait(m_streaming_state.promotion_job_handle);
    }
    process_completed_promotion_jobs(/*force=*/true);
}

void SHIELD_WorldSystem::process_completed_promotion_jobs(bool force) {
    // Stage-A publish: only once BOTH promotion batches have fully drained
    // (mirrors process_completed_meshing_jobs' both-lanes gate) AND, in the
    // non-force regime, the lane's due tick has arrived — publication order
    // is the dispatch order, which is the deterministic candidate-sort
    // order, so run == replay.
    // activation queue: a tick-stamped promotion pipeline publishes exclusively via
    // activate_due / force drains (see publish_front_generation_batch).
    const bool promotion_due = force || m_streaming_state.promotion_due_tick < 0;
    if (promotion_due && !m_streaming_state.promotion_job_chunks.empty() &&
        !promotion_jobs_active()) {
        for (auto& job_chunk : m_streaming_state.promotion_job_chunks) {
            auto& chunk = job_chunk.chunk;
            if (!chunk) {
                continue;
            }
            const bool ready = chunk->pending_promotion_ready.load(std::memory_order_acquire);
            const bool failed = chunk->pending_promotion_failed.load(std::memory_order_acquire);
            if (ready && !failed && !chunk->pending_sdf_data.empty() &&
                !chunk->has_terrain_authority()) {
                // The LOD0-promotion publish (, moved here from
                // process_completed_meshing_jobs by ): pure
                // generation output, not an edit — the dirty flag stays
                // clear (matching GenerateChunkData's contract).
                const Persistence::WorldSaveService::LiveSaveOwnership ownership;
                const bool replaced_authority =
                    chunk->sdf_provenance() == ChunkSdfProvenance::LoadedOrEdited;
                chunk->sdf_data = std::move(chunk->pending_sdf_data);
                chunk->heightmap_data = std::move(chunk->pending_heightmap_data);
                // publish the promoted structure material channel
                // alongside the SDF (empty -> empty, lazy alloc preserved).
                chunk->material_data = std::move(chunk->pending_material_data);
                chunk->mark_sdf_generated_current_params();
                chunk->clear_voxel_data_dirty_after_generation();
                invalidate_collision_samples(chunk->get_coords());
                if (replaced_authority) {
                    bump_far_lod_authority_revision(chunk->get_coords());
                }
                const auto resident = m_streaming_state.chunks.find(chunk->get_id());
                if (resident != m_streaming_state.chunks.end() && resident->second == chunk)
                    publish_generated_column_span(*chunk);
                shadow_note_promotion_published(chunk->get_id()); //  shadow
                m_streaming_state.pending_promotion_mesh.push_back(job_chunk);
            } else {
                // Stage-A failure: revert the transient Meshing state (the
                // meshing lane's failure reversion, verbatim) so the chunk
                // re-candidates on a later pass.
                if (!HasRenderableGeometry(*chunk)) {
                    set_renderable_chunk_state(*chunk, Luminumbra::ChunkState::Idle);
                } else {
                    set_renderable_chunk_state(*chunk, Luminumbra::ChunkState::Ready);
                }
                chunk->pending_lod.store(-1, std::memory_order_release);
                m_activation_index.observe_lifecycle(*chunk);
            }
            chunk->pending_sdf_data.clear();
            chunk->pending_heightmap_data.clear();
            chunk->pending_material_data.clear();
            chunk->pending_promotion_ready.store(false, std::memory_order_release);
            chunk->pending_promotion_failed.store(false, std::memory_order_release);
        }
        m_streaming_state.promotion_job_chunks.clear();
        m_streaming_state.promotion_job_handle = {};
        m_streaming_state.promotion_job_handle_high = {};
    }

    // Stage-B dispatch: render meshes for published promotions, down the
    // ordinary meshing lane. The items re-classify as non-promotion there
    // (their live sdf_data is full now), so there is no recursion.
    //  5b: gate by FIFO depth (deterministic), not raw job activity.
    if (!m_streaming_state.pending_promotion_mesh.empty() &&
        m_streaming_state.meshing_batches.size() < kMaxMeshingBatchesInFlight) {
        if (m_meshing_snapshot_pass_active &&
            m_streaming_state.pending_promotion_mesh.size() >
                (kMeshingSnapshotByteBudget - m_last_meshing_snapshot_bytes) /
                    kMaxMeshingSnapshotBytes) {
            return; // Keep every reservation until the entire handoff fits.
        }
        // Stage A reserved kMaxMeshingSnapshotBytes per item. This entire stage-B
        // queue fits kMeshingSnapshotByteBudget even if water grids changed size.
        std::vector<MeshingWorkItem> stage_b;
        stage_b.reserve(m_streaming_state.pending_promotion_mesh.size());
        for (const auto& item : m_streaming_state.pending_promotion_mesh) {
            if (!item.chunk) {
                continue;
            }
            // Deterministic orphan guard: a chunk evicted mid-pipeline must
            // not be resurrected by its render-mesh dispatch (the eviction
            // pass is main-thread deterministic, so this skip is too).
            const auto it = m_streaming_state.chunks.find(item.chunk->get_id());
            if (it == m_streaming_state.chunks.end() || it->second.get() != item.chunk.get()) {
                continue;
            }
            // Stage A reserved this LOD without starting a meshing job. Release
            // that reservation at the main-thread handoff so the ordinary
            // in-flight guard admits exactly one stage-B dispatch.
            item.chunk->pending_lod.store(-1, std::memory_order_release);
            m_activation_index.observe_lifecycle(*item.chunk);
            stage_b.push_back({item.chunk,
                               item.lod_level,
                               /*terrain_mesh_required=*/true,
                               item.high_priority,
                               item.transition_faces});
        }
        m_streaming_state.pending_promotion_mesh.clear();
        if (!stage_b.empty()) {
            dispatch_meshing_jobs(stage_b, m_streaming_state.promotion_due_tick);
        }
    }
}

std::size_t
SHIELD_WorldSystem::dispatch_promotion_jobs(const std::vector<MeshingWorkItem>& chunks_to_promote,
                                            std::int64_t due_tick) {
    process_completed_promotion_jobs(/*force=*/false);
    if (promotion_jobs_active()) {
        // One promotion batch in flight at a time (the meshing lane's
        // semantics); refused items re-candidate on a later pass, exactly as
        // a refused meshing dispatch would.
        return 0;
    }

    std::vector<Luminumbra::Job> high_priority_jobs;
    std::vector<Luminumbra::Job> normal_priority_jobs;
    m_streaming_state.promotion_job_chunks.clear();
    m_streaming_state.promotion_job_chunks.reserve(chunks_to_promote.size());
    for (const MeshingWorkItem& work_item : chunks_to_promote) {
        auto& chunk = work_item.chunk;
        // Same state trajectory as a meshing dispatch: a chunk with an active
        // (coarse) mesh stays Ready so it keeps rendering while the promotion
        // is pending; a meshless chunk flips to Meshing.
        const bool has_active_mesh =
            chunk->get_state() == Luminumbra::ChunkState::Ready && HasRenderableGeometry(*chunk);
        if (!has_active_mesh) {
            set_renderable_chunk_state(*chunk, Luminumbra::ChunkState::Meshing);
        }
        chunk->pending_sdf_data.clear();
        chunk->pending_heightmap_data.clear();
        chunk->pending_material_data.clear();
        chunk->pending_promotion_ready.store(false, std::memory_order_release);
        chunk->pending_promotion_failed.store(false, std::memory_order_release);
        chunk->pending_lod.store(work_item.lod_level, std::memory_order_release);
        m_activation_index.observe_lifecycle(*chunk);
        m_streaming_state.promotion_job_chunks.push_back(
            {chunk, work_item.lod_level, work_item.high_priority, work_item.transition_faces});
        shadow_note_promotion_dispatch(chunk->get_id()); //  shadow

        auto& lane_jobs = work_item.high_priority ? high_priority_jobs : normal_priority_jobs;
        lane_jobs.emplace_back([this, chunk]() {
            try {
                const auto worldgen_scope = acquire_worldgen_sample_scope(); //
                // Build the full LOD0 voxel field into a scratch chunk and
                // stage it — the live chunk's sdf_data is never touched off
                // the main thread (a concurrent far-LOD sampler must never
                // observe a half-written field).
                Luminumbra::Chunk scratch(chunk->get_coords());
                GenerateChunkData(scratch, 1);
                chunk->pending_sdf_data = std::move(scratch.sdf_data);
                chunk->pending_heightmap_data = std::move(scratch.heightmap_data);
                chunk->pending_material_data = std::move(scratch.material_data);
                chunk->pending_promotion_ready.store(true, std::memory_order_release);
            } catch (const std::exception& e) {
                LUMINUMBRA_CORE_ERROR("PROMOTION JOB CRASH: Chunk ({},{},{}) failed: {}",
                                      chunk->get_coords().x,
                                      chunk->get_coords().y,
                                      chunk->get_coords().z,
                                      e.what());
                chunk->pending_promotion_failed.store(true, std::memory_order_release);
            } catch (...) {
                LUMINUMBRA_CORE_ERROR(
                    "PROMOTION JOB CRASH: Chunk ({},{},{}) failed with unknown exception",
                    chunk->get_coords().x,
                    chunk->get_coords().y,
                    chunk->get_coords().z);
                chunk->pending_promotion_failed.store(true, std::memory_order_release);
            }
        });
    }
    m_promotion_batches_dispatched++;
    m_promotion_chunks_dispatched += m_streaming_state.promotion_job_chunks.size();
    // tick-keyed activation stamp (inert until the swap).
    m_streaming_state.promotion_due_tick = due_tick;

    if (m_job_system && (!high_priority_jobs.empty() || !normal_priority_jobs.empty())) {
        if (!high_priority_jobs.empty()) {
            m_streaming_state.promotion_job_handle_high =
                m_job_system->dispatch_batch(high_priority_jobs, JobPriority::High);
        }
        if (!normal_priority_jobs.empty()) {
            m_streaming_state.promotion_job_handle =
                m_job_system->dispatch_batch(normal_priority_jobs);
        }
    } else {
        for (auto& job : high_priority_jobs) {
            job();
        }
        for (auto& job : normal_priority_jobs) {
            job();
        }
        // Inline completion obeys the same activation schedule as worker completion.
        process_completed_promotion_jobs(/*force=*/false);
    }
    return chunks_to_promote.size();
}

void SHIELD_WorldSystem::reinitialize_noise(const TerrainGenParams* params,
                                            std::optional<int> seed) {
    // QUIESCE off-main-thread worldgen samplers for the rebuild.
    // Every sampling job holds the shared side of the epoch gate for its
    // duration; taking the exclusive side here waits out in-flight samplers
    // and blocks new ones until the generator set is consistent again — the
    // proper fix for the worldgen-preview pan crash (the assign-last ordering
    // below stays as belt-and-braces, no longer the correctness mechanism).
    m_worldgen_writer_pending.store(true, std::memory_order_release);
    struct WriterIntentReset {
        std::atomic<bool>& pending;
        ~WriterIntentReset() {
            pending.store(false, std::memory_order_release);
        }
    } writer_intent_reset{m_worldgen_writer_pending};
    LUMIN_PROFILE_LOCK(std::unique_lock<std::shared_mutex>,
                       worldgen_epoch,
                       m_worldgen_epoch_mutex,
                       "Worldgen epoch lock wait");
    // Default detection depends only on this generated identity, never water epochs.
    m_waterfall_crest_cache = std::make_unique<WaterfallCrestCache>();
    // All seed payloads from the previous generator set become unusable. Never
    // wrap the key: at saturation consumers conservatively use inline sampling.
    const auto seed_generation = m_water_seed_terrain_generation.load(std::memory_order_relaxed);
    if (seed_generation != std::numeric_limits<std::uint64_t>::max()) {
        m_water_seed_terrain_generation.store(seed_generation + 1, std::memory_order_release);
    }
    // No column of the old generation can hit again; return the memory now.
    m_water_seed_columns.clear();
    // Publish parameters and seed under the same epoch as their generators.
    // Preview readers must retain the previous complete world until they release it.
    if (params) {
        m_params = *params;
    }
    if (seed) {
        m_seed = *seed;
    }
    {
        const std::lock_guard<std::mutex> lock(m_chosen_start_mutex);
        m_chosen_start.reset();
        ++m_chosen_start_generation;
    }

    // Every bake holds the shared epoch, so none can publish offsets from the old
    // generators into the new cache. Samplers of the old world keep the old one.
    m_hydro_cache = std::make_shared<HydroCache>(m_hydro_cache->capacity());
    // Terrain height is a pure function of seed/params; drop dependent spans too.
    m_activation_index.invalidate_spans();
    m_activation_plan_valid = false;
    m_activation_has_run = false;
    {
        const std::lock_guard<std::mutex> prefetch_lock(m_hydro_prefetch_mutex);
        m_hydro_prefetch_inflight.clear();
        m_ground_bake_failed = false;
    }
    m_lake_field = make_lake_field();

    // FastNoise2 uses a node-based system to build complex generators.

    // 1. Terrain Height Generator (Fractal Simplex Noise)
    auto terrain_noise = NewWorldNoise<FastNoise::Simplex>();
    auto terrain_fractal = NewWorldNoise<FastNoise::FractalFBm>();
    terrain_fractal->SetSource(terrain_noise);
    terrain_fractal->SetOctaveCount(m_params.octaves);
    terrain_fractal->SetLacunarity(m_params.lacunarity);
    terrain_fractal->SetGain(m_params.persistence);
    m_terrain_generator = terrain_fractal;

    // 2. Cave Generator (3D Perlin Noise) — the cheese BODY field.
    auto cave_noise = NewWorldNoise<FastNoise::Perlin>();
    m_cave_generator = cave_noise;
    // 2b.  noise-router SPAGHETTI tunnel field (a second, decorrelated Perlin).
    // The noise router is the sole cave implementation.

    m_spaghetti_generator = NewWorldNoise<FastNoise::Perlin>();
    // 2c. Worley CHEESE caverns: cellular / edge field -> big ROUNDED rooms (vs the
    // Perlin body's blobs). Index0Div1 returns / in [0,1]: small at cell centres
    // (carve = open room), ->1 at cell walls (stone). Used whenever caves are enabled.
    auto worley = NewWorldNoise<FastNoise::CellularDistance>();
    worley->SetDistanceIndex0(0);
    worley->SetDistanceIndex1(2); //  and
    worley->SetReturnType(FastNoise::CellularDistance::ReturnType::Index0Div1);
    m_worley_generator = worley;

    // 3. Island Mask Generator (Low-frequency Simplex)
    auto island_noise = NewWorldNoise<FastNoise::Simplex>();
    m_island_mask_generator = island_noise;

    // 4. Shaping control noises (seed registry: +3 continentalness,
    // +4 erosion, +5 peaks/valleys, +6/+7 domain warp X/Z).
    // The epoch lock above quiesces samplers while rebuilding. Assign each
    // fully configured node last, retaining the defensive old-to-new ordering.

    auto continental_fractal = NewWorldNoise<FastNoise::FractalFBm>();
    continental_fractal->SetSource(NewWorldNoise<FastNoise::Simplex>());
    continental_fractal->SetOctaveCount(3);
    m_continentalness_generator = continental_fractal;

    auto erosion_fractal = NewWorldNoise<FastNoise::FractalFBm>();
    erosion_fractal->SetSource(NewWorldNoise<FastNoise::Simplex>());
    erosion_fractal->SetOctaveCount(3);
    m_erosion_generator = erosion_fractal;

    auto peaks_fractal = NewWorldNoise<FastNoise::FractalRidged>();
    peaks_fractal->SetSource(NewWorldNoise<FastNoise::Simplex>());
    peaks_fractal->SetOctaveCount(2);
    m_peaks_generator = peaks_fractal;

    m_warp_generator = NewWorldNoise<FastNoise::Simplex>();

    // 4b.  river noise (seed registry: +10). A ridged FBm whose folded
    //     PV near-zero band carves the river channels. Built only when the
    //     preset opts in; legacy worlds never construct it. (Same never-null race fix:
    //     assign in the enabled branch, null only in the else.)
    if (m_params.rivers_enabled) {
        auto river_fractal = NewWorldNoise<FastNoise::FractalRidged>();
        river_fractal->SetSource(NewWorldNoise<FastNoise::Simplex>());
        river_fractal->SetOctaveCount(2);
        // A single meander field avoids doubling every course at ridged cusps.
        if (m_params.surface_sampling_revision >= kClimateTerrainRevision)
            m_river_generator = NewWorldNoise<FastNoise::Simplex>();
        else
            m_river_generator = river_fractal;
    } else {
        m_river_generator = {};
    }

    // 5.  biome climate noises (seed registry: +8 temperature,
    //    +9 humidity) and the biome table. Built/loaded only when the preset
    //    opted in (m_params.biomes_enabled); legacy worlds construct nothing
    //    here, so every height and material path stays bit-identical.
    m_temperature_generator = {};
    m_humidity_generator = {};
    m_biome_table = World::BiomeTable{};
    m_biomes_enabled = false;
    // Stamp the table content hash into params (0 unless a table actually
    // loads) so ComputeTerrainParamsHash mixes it into the far-LOD cache key.
    m_params.biome_table_content_hash = 0;
    if (m_params.biomes_enabled) {
        auto temperature_fractal = NewWorldNoise<FastNoise::FractalFBm>();
        temperature_fractal->SetSource(NewWorldNoise<FastNoise::Simplex>());
        temperature_fractal->SetOctaveCount(2);
        m_temperature_generator = temperature_fractal;

        auto humidity_fractal = NewWorldNoise<FastNoise::FractalFBm>();
        humidity_fractal->SetSource(NewWorldNoise<FastNoise::Simplex>());
        humidity_fractal->SetOctaveCount(2);
        m_humidity_generator = humidity_fractal;

        m_biome_table =
            m_params.worldgen_dependencies
                ? m_params.worldgen_dependencies->biome_table
                : World::BiomeTable::Load(Filesystem::PathFromUtf8(m_params.biome_table_path));
        if (!m_biome_table.ok() || m_biome_table.empty()) {
            for (const std::string& error : m_biome_table.errors()) {
                LUMINUMBRA_CORE_WARN("biome table load error: {}", error);
            }
            LUMINUMBRA_CORE_WARN("biomes requested but table '{}' failed to load; falling back to "
                                 "legacy single-material classification",
                                 m_params.biome_table_path);
            // Table failed: disable biomes so the world is still byte-zero
            // (legacy) rather than half-applied.
            m_biomes_enabled = false;
        } else {
            m_biomes_enabled = true;
            m_params.biome_table_content_hash = m_biome_table.content_hash();
        }
    }

    // structure template pools. Loaded only when the preset opts in;
    // disabled worlds load nothing and contribute a zero content hash (byte-zero
    // drift). The combined content hash is stamped into params so far-LOD cache
    // keys track template changes (ComputeTerrainParamsHash mixes it in).
    m_structure_pools.clear();
    m_structures_enabled = false;
    m_params.structures_content_hash = 0;
    if (m_params.structures_enabled && !m_params.structures_data_dir.empty()) {
        std::vector<World::StructureTemplatePool> pools;
        if (m_params.worldgen_dependencies) {
            pools = m_params.worldgen_dependencies->structure_pools;
        } else {
            // Direct generators without a preset retain filesystem loading.
            const auto structures_root = Filesystem::PathFromUtf8(m_params.structures_data_dir);
            std::error_code ec;
            std::vector<std::filesystem::path> type_dirs;
            if (std::filesystem::is_directory(structures_root, ec)) {
                for (const auto& entry : std::filesystem::directory_iterator(structures_root, ec)) {
                    if (entry.is_directory()) {
                        type_dirs.push_back(entry.path());
                    }
                }
            }
            // Match the manifest's UTF-8 order, including non-BMP type names.
            std::sort(type_dirs.begin(), type_dirs.end(), [](const auto& a, const auto& b) {
                return Filesystem::GenericUtf8PathString(a.filename()) <
                       Filesystem::GenericUtf8PathString(b.filename());
            });
            for (const auto& type_dir : type_dirs) {
                pools.push_back(World::LoadStructureTemplatePool(
                    type_dir, Filesystem::GenericUtf8PathString(type_dir.filename())));
            }
        }
        u64 combined = 14695981039346656037ull; // fnv offset basis
        for (auto& pool : pools) {
            const auto& type = pool.type;
            for (const std::string& warn : pool.warnings) {
                LUMINUMBRA_CORE_WARN("structure pool '{}': {}", type, warn);
            }
            if (!pool.ok()) {
                for (const std::string& error : pool.errors) {
                    LUMINUMBRA_CORE_WARN("structure pool '{}' load error: {}", type, error);
                }
                continue;
            }
            const u64 ch = pool.content_hash;
            const auto* bytes = reinterpret_cast<const unsigned char*>(&ch);
            for (std::size_t i = 0; i < sizeof(ch); ++i) {
                combined ^= static_cast<u64>(bytes[i]);
                combined *= 1099511628211ull;
            }
            m_structure_pools.push_back(std::move(pool));
        }
        if (!m_structure_pools.empty()) {
            m_structures_enabled = true;
            m_params.structures_content_hash = combined;
        }
    }
}

std::optional<World::StructureSite> SHIELD_WorldSystem::LocateStructure(
    const std::string& type, int world_x, int world_z, int search_radius_cells) const {
    for (const World::StructureTemplatePool& pool : m_structure_pools) {
        if (pool.type == type) {
            const auto eligible = [&](const World::StructureSite& site) {
                return !m_biome_table.has_cultures() || !AssembleSite(pool, site).empty();
            };
            return World::LocateNearestSite(
                pool, m_seed, world_x, world_z, search_radius_cells, eligible);
        }
    }
    return std::nullopt;
}

float SHIELD_WorldSystem::EvaluateShapingSpline(const std::vector<std::array<float, 2>>& points,
                                                float input,
                                                float fallback) {
    if (points.empty()) {
        return fallback;
    }
    if (input <= points.front()[0]) {
        return points.front()[1];
    }
    if (input >= points.back()[0]) {
        return points.back()[1];
    }
    for (std::size_t i = 1; i < points.size(); ++i) {
        if (input <= points[i][0]) {
            const float span = points[i][0] - points[i - 1][0];
            const float t = span > 0.0f ? (input - points[i - 1][0]) / span : 0.0f;
            return points[i - 1][1] + t * (points[i][1] - points[i - 1][1]);
        }
    }
    return points.back()[1];
}

SHIELD_WorldSystem::ShapedHeightSample
SHIELD_WorldSystem::ComputeShapedHeightSample(float world_x, float world_z) const {
    return ComputeShapedHeightSampleImpl(world_x, world_z, /*apply_hydro=*/true, /*lakes=*/true);
}

SHIELD_WorldSystem::ShapedHeightSample SHIELD_WorldSystem::ComputeShapedHeightSampleImpl(
    float world_x, float world_z, bool apply_hydro, bool lakes) const {
    // Sampling scopes hold the shared epoch while reinitialization takes the
    // exclusive epoch. Shaping nodes are always built; local references pin
    // their lifetimes throughout this sample without an algorithm fallback.
    const auto warp_gen = m_warp_generator;
    const auto continental_gen = m_continentalness_generator;
    const auto erosion_gen = m_erosion_generator;
    const auto peaks_gen = m_peaks_generator;

    // Domain warp (seed +6 / +7) displaces the BASE detail (and pv)
    // sample coordinates; the control channels read the unwarped point so
    // the macro structure stays stable under the warp.
    const float warp_x = m_params.domain_warp_amplitude *
                         warp_gen->GenSingle2D(world_x * m_params.domain_warp_frequency,
                                               world_z * m_params.domain_warp_frequency,
                                               m_seed + 6);
    const float warp_z = m_params.domain_warp_amplitude *
                         warp_gen->GenSingle2D(world_x * m_params.domain_warp_frequency,
                                               world_z * m_params.domain_warp_frequency,
                                               m_seed + 7);
    const float sample_x = world_x + warp_x;
    const float sample_z = world_z + warp_z;

    const float continentalness =
        continental_gen->GenSingle2D(world_x * m_params.continentalness_frequency,
                                     world_z * m_params.continentalness_frequency,
                                     m_seed + 3);
    const float erosion = erosion_gen->GenSingle2D(
        world_x * m_params.erosion_frequency, world_z * m_params.erosion_frequency, m_seed + 4);
    const float peaks_valleys = peaks_gen->GenSingle2D(
        sample_x * m_params.peaks_frequency, sample_z * m_params.peaks_frequency, m_seed + 5);

    const float base_noise = m_terrain_generator->GenSingle2D(
        sample_x * m_params.base_frequency, sample_z * m_params.base_frequency, m_seed);
    const float island_noise =
        m_params.island_mask_enabled
            ? m_island_mask_generator->GenSingle2D(world_x * m_params.island_mask_frequency,
                                                   world_z * m_params.island_mask_frequency,
                                                   m_seed + 2)
            : 0.0f;
    auto sample = CombineShapedHeightSample(world_x,
                                            world_z,
                                            {.continentalness = continentalness,
                                             .erosion = erosion,
                                             .peaks_valleys = peaks_valleys,
                                             .base_noise = base_noise,
                                             .island_noise = island_noise},
                                            /*complete_shaping=*/true);
    if (apply_hydro) {
        sample.final_height = FinishSurfaceHeight(world_x, world_z, sample.final_height, lakes);
    }
    return sample;
}

SHIELD_WorldSystem::ShapedHeightSample
SHIELD_WorldSystem::CombineShapedHeightSample(float world_x,
                                              float world_z,
                                              const ShapingNoiseSample& noise,
                                              bool complete_shaping,
                                              SamplingCache* cache) const {
    ShapedHeightSample sample;

    const float base_level =
        EvaluateShapingSpline(m_params.continental_spline, noise.continentalness, 0.0f);
    float amplitude_multiplier =
        EvaluateShapingSpline(m_params.erosion_spline, noise.erosion, 1.0f);
    // Ridge term: peaks only where erosion is low (eroded land is flat).
    const float erosion_01 = std::clamp((noise.erosion + 1.0f) * 0.5f, 0.0f, 1.0f);
    float ridge = EvaluateShapingSpline(m_params.peaks_spline, noise.peaks_valleys, 0.0f) *
                  m_params.peaks_amplitude * std::max(0.0f, 1.0f - erosion_01);
    // Crown relief above the saturated peaks spline; 0 (no noise taken) unless a preset asks.
    ridge += CrownHeight(world_x, world_z, noise.peaks_valleys, erosion_01);

    const bool climate_terrain = m_params.surface_sampling_revision >= kClimateTerrainRevision;
    float basin = 0.0f;
    //  per-biome morphology: scale the ridge by the (continuous)
    // temperature field — cold ground (alpine) gets taller/rugged peaks, warm
    // lowlands gentler. Only the ridge term; smooth so no seams. Byte-identical
    // to the batched path in ComputeShapedHeightGrid.
    if (complete_shaping && m_params.biome_relief_enabled && m_temperature_generator) {
        const float temp =
            m_temperature_generator->GenSingle2D(world_x * m_params.temperature_frequency,
                                                 world_z * m_params.temperature_frequency,
                                                 m_seed + 8);
        const float cold01 = std::clamp(0.5f - 0.5f * temp, 0.0f, 1.0f);
        ridge *= 1.0f + m_params.biome_relief_strength * (2.0f * cold01 - 1.0f);
        if (climate_terrain) {
            // Continuous climate weights, independent of first-match palette edges.
            // Wet, eroded lowlands settle towards water. Exposed cold uplands
            // retain rock shoulders. Dry ground has subdued detail between benches.
            const float humidity =
                m_humidity_generator->GenSingle2D(world_x * m_params.humidity_frequency,
                                                  world_z * m_params.humidity_frequency,
                                                  m_seed + 9);
            const float wet = smoothstep01(0.5f + humidity);
            const float low = smoothstep01(0.65f - noise.continentalness);
            const float strength = m_params.biome_relief_strength;
            basin = strength * wet * low * erosion_01;
            amplitude_multiplier *=
                std::max(0.0f, 1.0f - strength * (0.45f * (1.0f - wet) + 0.6f * erosion_01));
            ridge *= 1.0f - basin;
        }
    }

    // Limit the gradient contribution of high-amplitude FBM without clipping peaks.
    if (climate_terrain)
        amplitude_multiplier /= 1.0f + m_params.base_amplitude * m_params.base_frequency;
    sample.base_noise = noise.base_noise;
    float terrain_height = m_params.height_offset + base_level +
                           amplitude_multiplier * (sample.base_noise * m_params.base_amplitude) +
                           ridge;
    if (climate_terrain)
        terrain_height -= 14.0f * basin;
    //  cliffs: terrace the shaped height inside cliff zones (byte-identical
    // to ComputeShapedHeightGrid). No-op when cliffs disabled / outside a zone.
    if (complete_shaping) {
        // Crease relief first, so terracing and carving act on the final crest and floor.
        // Adding zero would turn a -0.0 height into +0.0, so a world with the control off
        // (or outside its gate) keeps the exact bits it had before the control existed.
        if (climate_terrain) {
            const float crease = CreaseHeightOffset(world_x, world_z, noise.continentalness);
            if (crease != 0.0f)
                terrain_height += crease;
        }
        terrain_height = CliffTerracedHeight(world_x, world_z, terrain_height);
    }
    sample.pre_island_height = terrain_height;
    sample.final_height = terrain_height;

    if (m_params.island_mask_enabled) {
        sample.island_applied = true;
        sample.island_noise = noise.island_noise;
        sample.island_mask = climate_terrain ? glm::smoothstep(-0.25f, 0.55f, sample.island_noise)
                                             : glm::smoothstep(0.1f, 0.25f, sample.island_noise);
        sample.final_height = glm::mix(m_params.height_offset, terrain_height, sample.island_mask);
    }

    // river carve. Where the +10 PV-band river noise is in the valleys
    // band, lower the final height toward a channel floor below SEA_LEVEL so
    // the existing global water plane (SEA_LEVEL) fills the channel - no
    // WaterSystem changes (regression review). The carve depth scales with river
    // influence (channel center deepest) and is clamped so a high ridge in the
    // band drops a bounded amount. Applied after the island mask so the channel
    // sits in the final surface, and inside this ONE shared height helper so
    // near chunks and far tiles carve identically at the seam. The branch is
    // skipped entirely when rivers are disabled (byte-zero drift).
    sample.pre_carve_height = sample.final_height;
    if (m_params.rivers_enabled) {
        const float influence = RiverInfluenceFromNoise(world_x, world_z);
        sample.final_height -= RiverCarveAmount(sample.final_height, influence);
        // River terraces come after the channel so they shape the bed itself; the water
        // level is read from this height, so each tread holds one level pool.
        sample.final_height = RiverTerracedBed(sample.final_height, influence);
    }

    // sinkhole/cave-mouth RIM depression. Dips the heightfield inside a
    // doline footprint so the feature reads at distance/coarse-LOD (the SDF carve
    // alone is invisible on the SDF-ignoring far path). Folded into ALL THREE
    // height paths byte-identically. No-op (0) when surface_breaks disabled.
    if (complete_shaping) {
        sample.final_height -= SurfaceBreakRimDepression(world_x, world_z, cache);
    }

    // Callers finish the surface with FinishSurfaceHeight. The hydro bake uses the
    // frozen historical substrate without it, so neither step can recurse.
    return sample;
}

namespace {
// hydraulic-relief region geometry. A region is kHydroRegionCells erosion
// cells per side; offsets are indexed by GLOBAL erosion cell so bilinear sampling
// crosses region boundaries seamlessly (each region's interior is, by the hydraulic erosion kernel
// halo-independence proof, byte-identical to a single global bake). The halo
// margin keeps the interior strictly independent of terrain beyond the halo.
constexpr int kHydroRegionCells = 64;
constexpr int kHydroHaloMargin = 8;
static_assert(SHIELD_WorldSystem::kHydroRegionBytes ==
              std::size_t{kHydroRegionCells} * kHydroRegionCells * sizeof(float));
// Far-land bakes that may wait for a worker.
constexpr std::size_t kGroundBakeQueue = 512;

std::int64_t HydroFloorDiv(std::int64_t a, std::int64_t b) {
    const std::int64_t q = a / b;
    const std::int64_t r = a % b;
    return (r != 0 && ((r < 0) != (b < 0))) ? q - 1 : q;
}
} // namespace

// Bake one region's interior offset grid. PURE function of (region, seed,
// params); runs outside every cache lock, so chunk-gen threads only wait for
// the region they need.
std::vector<float> SHIELD_WorldSystem::bake_hydro_region(std::int64_t rx, std::int64_t rz) const {
    const float cs = m_params.hydro_cell_size_m;
    const int halo = m_params.hydro_iterations + kHydroHaloMargin;
    const int m = kHydroRegionCells + 2 * halo;
    const std::size_t cells = static_cast<std::size_t>(m) * static_cast<std::size_t>(m);
    // Build the padded grid's world coords, then sample the NO-hydro base
    // heights in ONE SIMD batch (ApplyHydro=false: no recursion, and the
    // GenPositionArray2D path is ~10x faster than per-cell GenSingle2D --
    // keeps the bake off the far-LOD settle critical path). Freeze the
    // historical substrate: adding the four missing shaping stages here
    // would change generated terrain in existing worlds (issue #453).
    std::vector<float> xs(cells, 0.0f);
    std::vector<float> zs(cells, 0.0f);
    for (int pz = 0; pz < m; ++pz) {
        for (int px = 0; px < m; ++px) {
            const std::size_t idx = static_cast<std::size_t>(pz) * static_cast<std::size_t>(m) +
                                    static_cast<std::size_t>(px);
            xs[idx] = static_cast<float>(rx * kHydroRegionCells + (px - halo)) * cs;
            zs[idx] = static_cast<float>(rz * kHydroRegionCells + (pz - halo)) * cs;
        }
    }
    std::vector<float> heights(cells, 0.0f);
    ComputeShapedHeightsAtPositionsImpl<false>(xs.data(),
                                               zs.data(),
                                               cells,
                                               heights.data(),
                                               m_params.surface_sampling_revision >=
                                                   kClimateTerrainRevision);
    World::HydroErosionParams p;
    p.iterations = m_params.hydro_iterations;
    p.talus_height = m_params.hydro_talus_height;
    p.thermal_rate = m_params.hydro_thermal_rate;
    p.rain_per_sweep = m_params.hydro_rain_per_sweep;
    p.solubility = m_params.hydro_solubility;
    p.deposition = m_params.hydro_deposition;
    p.evaporation = m_params.hydro_evaporation;
    p.sediment_capacity = m_params.hydro_sediment_capacity;
    p.max_offset = m_params.hydro_max_offset;
    std::vector<float> offset;
    World::BakeHydraulicErosion(heights, kHydroRegionCells, halo, p, offset);
    return offset;
}

float SHIELD_WorldSystem::SampleHydroOffsetMeters(float world_x,
                                                  float world_z,
                                                  SamplingCache* cache) const {
    const float cs = m_params.hydro_cell_size_m;
    if (cs <= 0.0f) {
        return 0.0f;
    }
    // World -> fractional GLOBAL erosion-cell coordinates.
    const float gxf = world_x / cs;
    const float gzf = world_z / cs;
    const std::int64_t gx0 = static_cast<std::int64_t>(std::floor(gxf));
    const std::int64_t gz0 = static_cast<std::int64_t>(std::floor(gzf));
    const float fx = gxf - static_cast<float>(gx0);
    const float fz = gzf - static_cast<float>(gz0);

    // Fetch one global cell's baked offset; a cold region is baked here.
    auto offset_at = [this, cache](std::int64_t gx, std::int64_t gz) -> float {
        const std::int64_t rx = HydroFloorDiv(gx, kHydroRegionCells);
        const std::int64_t rz = HydroFloorDiv(gz, kHydroRegionCells);
        const int lx = static_cast<int>(gx - rx * kHydroRegionCells);
        const int lz = static_cast<int>(gz - rz * kHydroRegionCells);
        const HydroCache::Key key(rx, rz);
        const std::size_t local =
            static_cast<std::size_t>(lz) * static_cast<std::size_t>(kHydroRegionCells) +
            static_cast<std::size_t>(lx);
        const auto bake = [this, rx, rz] {
            return bake_hydro_region(rx, rz);
        };
        if (cache) {
            if (const auto* retained = cache->hydro.find(key))
                return (**retained)[local];
            ++cache->work.hydro_regions;
            const auto region = m_hydro_cache->get(key, bake);
            cache->hydro.insert(key, region);
            return (*region)[local];
        }
        float offset = 0.0f;
        if (m_hydro_cache->read(key, [&](const auto& region) { offset = (*region)[local]; }))
            return offset;
        return (*m_hydro_cache->get(key, bake))[local];
    };

    const float o00 = offset_at(gx0, gz0);
    const float o10 = offset_at(gx0 + 1, gz0);
    const float o01 = offset_at(gx0, gz0 + 1);
    const float o11 = offset_at(gx0 + 1, gz0 + 1);
    const float a = o00 + (o10 - o00) * fx;
    const float b = o01 + (o11 - o01) * fx;
    return a + (b - a) * fz;
}

void SHIELD_WorldSystem::PrefetchHydroRegions(float cx, float cz, float radius_m) const {
    LUMIN_PROFILE_ZONE_N("Hydrology prefetch batch");
    // Warm the hydraulic-erosion region cache AHEAD of chunk-gen demand on
    // background jobs, so the (expensive) per-region bake never lands on the
    // gen/main critical path when the camera flies into new terrain. Each region
    // bakes ONCE; the inflight set stops re-dispatching it before its job lands,
    // and the cache check stops re-dispatching baked regions.
    const std::lock_guard<std::mutex> dispatch_lock(m_hydro_prefetch_dispatch_mutex);
    if (has_active_job(m_hydro_prefetch_handle)) {
        return;
    }
    {
        // A drained counter may precede destruction of its last callable copy.
        // Keep the single batch until every callback owner releases its key.
        const std::lock_guard<std::mutex> prefetch_lock(m_hydro_prefetch_mutex);
        if (!m_hydro_prefetch_inflight.empty()) {
            return;
        }
    }
    const float cs = m_params.hydro_cell_size_m;
    const bool hydro = m_params.hydro_enabled && cs > 0.0f;
    if ((!hydro && !m_lake_field) || m_job_system == nullptr) {
        return;
    }
    struct Completion {
        const SHIELD_WorldSystem& world;
        HydroPrefetchKey key;
        bool registered = false;
        ~Completion() {
            if (!registered)
                return;
            const std::lock_guard<std::mutex> lock(world.m_hydro_prefetch_mutex);
            world.m_hydro_prefetch_inflight.erase(key);
            world.m_hydro_prefetch_finished.notify_all();
        }
    };
    std::vector<Job> jobs;
    const auto enqueue = [&](const HydroPrefetchKey& key, auto work) {
        std::shared_ptr<Completion> completion;
        {
            std::lock_guard<std::mutex> g(m_hydro_prefetch_mutex);
            // Allocate before registration so an allocation failure cannot
            // leave a key behind that reset/teardown would wait on forever.
            completion = std::make_shared<Completion>(*this, key);
            m_hydro_prefetch_inflight.insert(key);
            completion->registered = true;
        }
        // The last callable copy releases the inflight key, including when
        // dispatch is rejected or a bake throws. Teardown waits for these
        // owners before releasing the world they reference.
        jobs.emplace_back([this, completion, work]() {
            static_cast<void>(completion);
            const auto worldgen_scope = acquire_worldgen_sample_scope();
            work();
        });
    };
    if (hydro) {
        const float region_m = static_cast<float>(kHydroRegionCells) * cs; // 512 m
        const std::int64_t reach = static_cast<std::int64_t>(std::ceil(radius_m / region_m)) + 1;
        const std::int64_t crx =
            HydroFloorDiv(static_cast<std::int64_t>(std::floor(cx / cs)), kHydroRegionCells);
        const std::int64_t crz =
            HydroFloorDiv(static_cast<std::int64_t>(std::floor(cz / cs)), kHydroRegionCells);
        for (std::int64_t dz = -reach; dz <= reach; ++dz) {
            for (std::int64_t dx = -reach; dx <= reach; ++dx) {
                const std::pair<std::int64_t, std::int64_t> rkey(crx + dx, crz + dz);
                if (m_hydro_cache->contains(rkey))
                    continue; // already baked
                const HydroPrefetchKey key{0, rkey.first, rkey.second};
                enqueue(key, [this, key] { bake_ground(key); });
            }
        }
    }
    // Lakes stand on the relief above, so they follow in the next batch.
    if (m_lake_field && jobs.empty()) {
        const auto first_x = World::LakeField::CellOf(cx - radius_m);
        const auto last_x = World::LakeField::CellOf(cx + radius_m);
        const auto last_z = World::LakeField::CellOf(cz + radius_m);
        for (auto z = World::LakeField::CellOf(cz - radius_m); z <= last_z; ++z) {
            for (auto x = first_x; x <= last_x; ++x) {
                if (!m_lake_field->known(x, z))
                    enqueue({1, x, z}, [this, x, z] { bake_ground({1, x, z}); });
            }
        }
    }
    if (!jobs.empty()) {
        m_hydro_prefetch_handle = m_job_system->dispatch_batch(jobs);
    }
}

// Planning asks again for far-land bakes that are dropped here, if it goes on.
void SHIELD_WorldSystem::drop_waiting_ground_bakes() const {
    for (const auto& key : m_ground_bakes) {
        m_ground_bakes_open.erase(key);
    }
    m_ground_bakes.clear();
}

bool SHIELD_WorldSystem::hydro_prefetch_jobs_stopping() const {
    const bool sampling = !m_far_density_jobs->Stop();
    const std::lock_guard<std::mutex> dispatch_lock(m_hydro_prefetch_dispatch_mutex);
    const std::lock_guard<std::mutex> prefetch_lock(m_hydro_prefetch_mutex);
    drop_waiting_ground_bakes();
    return sampling || has_active_job(m_hydro_prefetch_handle) ||
           !m_hydro_prefetch_inflight.empty() || m_ground_bake_runners != 0;
}

void SHIELD_WorldSystem::wait_for_hydro_prefetch_jobs() const {
    m_far_density_jobs->Drain();
    const std::lock_guard<std::mutex> dispatch_lock(m_hydro_prefetch_dispatch_mutex);
    if (m_job_system && m_hydro_prefetch_handle.counter) {
        m_job_system->wait(m_hydro_prefetch_handle);
    }
    m_hydro_prefetch_handle = {};
    std::unique_lock<std::mutex> prefetch_lock(m_hydro_prefetch_mutex);
    drop_waiting_ground_bakes();
    m_hydro_prefetch_finished.wait(prefetch_lock, [this]() {
        return m_hydro_prefetch_inflight.empty() && m_ground_bake_runners == 0;
    });
}

void SHIELD_WorldSystem::set_hydro_cache_regions(std::size_t regions) {
    wait_for_hydro_prefetch_jobs();
    m_hydro_cache = std::make_shared<HydroCache>(regions);
    m_lake_field = make_lake_field();
}

void SHIELD_WorldSystem::bake_ground(const HydroPrefetchKey& key) const {
    // Plain values: clang-tidy misreads tuple bindings that a lambda captures.
    const auto x = std::get<1>(key);
    const auto z = std::get<2>(key);
    if (std::get<0>(key) == 0) {
        m_hydro_cache->get({x, z}, [&] { return bake_hydro_region(x, z); });
    } else {
        m_lake_field->LakesNear(x, z);
    }
}

// Released with the last copy of its job, whether the job ran, threw or was refused.
struct SHIELD_WorldSystem::GroundBakeRunner {
    explicit GroundBakeRunner(const SHIELD_WorldSystem& baked_world)
        : world(baked_world) {}
    GroundBakeRunner(const GroundBakeRunner&) = delete;
    GroundBakeRunner& operator=(const GroundBakeRunner&) = delete;
    ~GroundBakeRunner() {
        if (!counted)
            return;
        const std::lock_guard<std::mutex> lock(world.m_hydro_prefetch_mutex);
        --world.m_ground_bake_runners;
        world.m_hydro_prefetch_finished.notify_all();
    }
    const SHIELD_WorldSystem& world;
    bool counted = false;
};

template<typename Visit>
void SHIELD_WorldSystem::visit_missing_ground(const GroundArea& area, Visit&& visit) const {
    const float cs = m_params.hydro_cell_size_m;
    if (m_params.hydro_enabled && cs > 0.0f) {
        const auto region = [cs](float world, int cells) {
            return HydroFloorDiv(static_cast<std::int64_t>(std::floor(world / cs)) + cells,
                                 kHydroRegionCells);
        };
        // A sample also reads the next cell over.
        const auto last_x = region(area.max_x, 1), last_z = region(area.max_z, 1);
        for (auto z = region(area.min_z, 0); z <= last_z; ++z) {
            for (auto x = region(area.min_x, 0); x <= last_x; ++x) {
                if (!m_hydro_cache->contains({x, z}) && !visit(HydroPrefetchKey{0, x, z}))
                    return;
            }
        }
    }
    if (m_lake_field) {
        const auto last_x = World::LakeField::CellOf(area.max_x);
        const auto last_z = World::LakeField::CellOf(area.max_z);
        for (auto z = World::LakeField::CellOf(area.min_z); z <= last_z; ++z) {
            for (auto x = World::LakeField::CellOf(area.min_x); x <= last_x; ++x) {
                if (!m_lake_field->known(x, z) && !visit(HydroPrefetchKey{1, x, z}))
                    return;
            }
        }
    }
}

std::size_t SHIELD_WorldSystem::ground_bake_workers() const {
    {
        const std::lock_guard<std::mutex> lock(m_hydro_prefetch_mutex);
        if (m_ground_bake_failed)
            return 0;
    }
    return far_land_workers();
}

void SHIELD_WorldSystem::PlanFarDensity(
    std::span<const std::shared_ptr<FarDensityBlock>> blocks) const {
    m_far_density_jobs->Plan(blocks, m_job_system, far_land_workers());
}

std::size_t SHIELD_WorldSystem::far_land_workers() const {
    if (!m_job_system)
        return 0;
    const auto stats = m_job_system->get_runtime_stats();
    if (!stats.accepting_jobs || stats.stop_requested || stats.worker_count == 0)
        return 0;
    // One worker stays free for everything else.
    return std::max<std::size_t>(1, stats.worker_count - 1);
}

bool SHIELD_WorldSystem::queue_ground_bakes(const GroundArea& area, bool urgent) const {
    const auto workers = ground_bake_workers();
    if (workers == 0)
        return true;
    bool room = true;
    std::size_t starts = 0;
    {
        const std::lock_guard<std::mutex> lock(m_hydro_prefetch_mutex);
        visit_missing_ground(area, [&](const HydroPrefetchKey& key) {
            if (m_ground_bakes_open.contains(key)) {
                const auto queued =
                    urgent ? std::ranges::find(m_ground_bakes, key) : m_ground_bakes.end();
                if (queued != m_ground_bakes.end()) {
                    m_ground_bakes.erase(queued);
                    m_ground_bakes.push_front(key);
                }
                return true;
            }
            if (!urgent && m_ground_bakes.size() >= kGroundBakeQueue) {
                room = false;
                return false;
            }
            m_ground_bakes_open.insert(key);
            if (urgent)
                m_ground_bakes.push_front(key);
            else
                m_ground_bakes.push_back(key);
            return true;
        });
        const auto wanted = std::min(workers, m_ground_bakes.size());
        starts = wanted - std::min(wanted, m_ground_bake_runners);
    }
    for (; starts > 0; --starts) {
        auto runner = std::make_shared<GroundBakeRunner>(*this);
        {
            const std::lock_guard<std::mutex> lock(m_hydro_prefetch_mutex);
            ++m_ground_bake_runners;
            runner->counted = true;
        }
        run_ground_bake(std::move(runner));
    }
    return room;
}

void SHIELD_WorldSystem::run_ground_bake(std::shared_ptr<GroundBakeRunner> runner) const {
    m_job_system->dispatch([this, runner = std::move(runner)]() {
        HydroPrefetchKey key;
        {
            const std::lock_guard<std::mutex> lock(m_hydro_prefetch_mutex);
            if (m_ground_bakes.empty())
                return;
            key = m_ground_bakes.front();
            m_ground_bakes.pop_front();
        }
        bool baked = false;
        try {
            const auto worldgen_scope = acquire_worldgen_sample_scope();
            if (m_ground_bake_hook)
                m_ground_bake_hook();
            bake_ground(key);
            baked = true;
        } catch (...) {
            // Planning bakes for itself from here on and reports what it runs into.
            LUMINUMBRA_CORE_WARN("A far-land terrain bake failed on a worker.");
        }
        bool more = false;
        {
            const std::lock_guard<std::mutex> lock(m_hydro_prefetch_mutex);
            m_ground_bakes_open.erase(key);
            m_ground_bake_failed = m_ground_bake_failed || !baked;
            more = !m_ground_bakes.empty() && !m_ground_bake_failed;
        }
        if (more)
            run_ground_bake(runner);
    });
}

bool SHIELD_WorldSystem::QueueGroundBakes(const GroundArea& area) const {
    return queue_ground_bakes(area, /*urgent=*/false);
}

SHIELD_WorldSystem::GroundState SHIELD_WorldSystem::GroundStateOf(const GroundArea& area) const {
    bool missing = false;
    visit_missing_ground(area, [&](const HydroPrefetchKey&) {
        missing = true;
        return false;
    });
    if (!missing)
        return GroundState::Ready;
    if (ground_bake_workers() == 0)
        return GroundState::Unaided;
    queue_ground_bakes(area, /*urgent=*/true);
    return GroundState::Baking;
}

float SHIELD_WorldSystem::RiverCarveAmount(float final_height, float influence) const {
    // Carve depth at a single column given its river influence [0, 1]. Pure
    // function: lowers the surface toward a per-influence channel floor below
    // SEA_LEVEL, clamped by river_max_carve * influence so a high ridge in the
    // band drops a bounded amount. Zero when not in the river band.
    if (influence <= 0.0f) {
        return 0.0f;
    }
    const float channel_floor = SEA_LEVEL - m_params.river_depth * influence;
    if (final_height <= channel_floor) {
        return 0.0f;
    }
    return std::min(final_height - channel_floor, m_params.river_max_carve * influence);
}

float SHIELD_WorldSystem::RiverTerracedBed(float carved_height, float influence) const {
    const float step = m_params.river_terrace_step_m;
    const float start = m_params.river_terrace_min_influence;
    if (step <= 0.0f || influence <= start) {
        return carved_height;
    }
    // Flat treads joined by risers, on the same bench grid as the cliff terraces, but the
    // riser share of a step is the preset's own so rivers can fall in short cascades.
    const float t = carved_height / step;
    const float base = std::floor(t);
    const float riser_end = 0.95f;
    const float riser_start = riser_end - std::clamp(m_params.river_terrace_riser, 0.02f, 0.9f);
    const float tread = (base + glm::smoothstep(riser_start, riser_end, t - base)) * step;
    // The bed only drops, and never below the plain channel floor, so lowland channels at the
    // sea plane keep their level and only the descending reaches turn into steps.
    const float floor_level = std::min(carved_height, SEA_LEVEL - m_params.river_depth * influence);
    const float bed = std::clamp(tread, floor_level, carved_height);
    // Ramp over a narrow bank band (like CliffTerracedHeight) so the interior of the channel
    // reaches weight 1 and sits on flat treads rather than staying sloped toward the thalweg.
    const float band = std::min(0.15f, std::max(1e-3f, 1.0f - start));
    const float weight = smoothstep01((influence - start) / band);
    return carved_height + (bed - carved_height) * weight;
}

float SHIELD_WorldSystem::CrownHeight(float world_x,
                                      float world_z,
                                      float peaks_valleys,
                                      float erosion_01) const {
    if (m_params.crown_height_m <= 0.0f) {
        return 0.0f;
    }
    const float span = std::max(1e-3f, 1.0f - m_params.crown_start);
    const float rise = smoothstep01((peaks_valleys - m_params.crown_start) / span);
    const float room = std::max(0.0f, 1.0f - erosion_01);
    if (rise <= 0.0f || room <= 0.0f) {
        return 0.0f;
    }
    // Seed +22 is free in the registry. Ridged noise: sharp spires and notched crowns, not a
    // second plateau. Whole-number exponent by multiplication, so every platform agrees.
    const float n = m_peaks_generator->GenSingle2D(
        world_x * m_params.crown_frequency, world_z * m_params.crown_frequency, m_seed + 22);
    const float ridge01 = std::clamp(0.5f + 0.5f * n, 0.0f, 1.0f);
    float shaped = ridge01;
    for (int power = 1; power < std::min(m_params.crown_sharpness, 4); ++power)
        shaped *= ridge01;
    return m_params.crown_height_m * rise * room * shaped;
}

std::unique_ptr<World::LakeField>
SHIELD_WorldSystem::make_lake_field(const World::LakeField* warm) const {
    if (!m_params.lakes_enabled)
        return nullptr;
    // A 768 m lake cell covers just over two 512 m relief regions.
    const World::LakeField::Params params{.depth_m = m_params.lake_depth,
                                          .max_carve_m = m_params.lake_max_carve,
                                          .threshold = m_params.lake_threshold,
                                          .floor_level_m = SEA_LEVEL,
                                          .bank_m = m_params.lake_bank_offset,
                                          .cache_cells = m_hydro_cache->capacity() / 2};
    // The lake noise is the continentalness generator at its own seed.
    auto noise =
        [this](std::span<const float> xs, std::span<const float> zs, std::span<float> out) {
            const std::size_t pad = PadToNoiseSimd(xs.size());
            std::vector<float> px(pad), pz(pad), values(pad);
            for (std::size_t i = 0; i < xs.size(); ++i) {
                px[i] = xs[i] * m_params.lake_frequency;
                pz[i] = zs[i] * m_params.lake_frequency;
            }
            m_continentalness_generator->GenPositionArray2D(values.data(),
                                                            static_cast<int>(xs.size()),
                                                            px.data(),
                                                            pz.data(),
                                                            0.0f,
                                                            0.0f,
                                                            m_seed + 11);
            std::copy_n(values.begin(), xs.size(), out.begin());
        };
    auto ground = [this](std::span<const float> xs,
                         std::span<const float> zs,
                         std::span<float> bed,
                         std::span<float> hold) {
        ComputeShapedHeightsAtPositionsImpl<true>(xs.data(),
                                                  zs.data(),
                                                  xs.size(),
                                                  bed.data(),
                                                  /*complete_shaping=*/true,
                                                  /*lakes=*/false);
        for (std::size_t i = 0; i < xs.size(); ++i) {
            hold[i] = bed[i];
            const float influence = RiverInfluenceFromNoise(xs[i], zs[i]);
            if (influence > 0.0f) {
                const auto shaped = ComputeShapedHeightSampleImpl(
                    xs[i], zs[i], /*apply_hydro=*/true, /*lakes=*/false);
                hold[i] = shaped.final_height + RiverDepth(shaped.pre_carve_height, influence);
            }
        }
    };
    return std::make_unique<World::LakeField>(params, std::move(noise), std::move(ground), warm);
}

std::optional<World::LakeField::Column>
SHIELD_WorldSystem::LakeColumnAt(float world_x, float world_z, SamplingCache* cache) const {
    if (!m_lake_field)
        return std::nullopt;
    const std::pair key{World::LakeField::CellOf(world_x), World::LakeField::CellOf(world_z)};
    if (cache) {
        if (const auto* retained = cache->lakes.find(key))
            return World::LakeField::At(**retained, world_x, world_z);
    }
    const auto lakes = m_lake_field->LakesNear(key.first, key.second);
    if (cache) {
        cache->lakes.insert(key, lakes);
        ++cache->work.lake_cells;
    }
    return World::LakeField::At(*lakes, world_x, world_z);
}

float SHIELD_WorldSystem::FinishSurfaceHeight(
    float world_x, float world_z, float height, bool lakes, SamplingCache* cache) const {
    if (m_params.hydro_enabled)
        height += SampleHydroOffsetMeters(world_x, world_z, cache);
    // Lakes come last: their level is measured against this ground, so nothing may move it later.
    if (lakes) {
        if (const auto lake = LakeColumnAt(world_x, world_z, cache))
            height -= m_lake_field->Carve(*lake, height);
    }
    return height;
}

float SHIELD_WorldSystem::RiverDepth(float pre_carve_height, float influence) const {
    // The generated depth is metres, scaled by the same course influence as
    // the carve. Limit it to the actual carve so a shallow bank cannot spill.
    // Later relief shifts bed and bank together; no terrain or RNG is changed.
    const float bank_depth = std::max(0.0f, RiverCarveAmount(pre_carve_height, influence));
    return std::clamp(m_params.river_depth * influence, 0.0f, bank_depth);
}

SHIELD_WorldSystem::GeneratedWater SHIELD_WorldSystem::GeneratedWaterAt(float world_x,
                                                                        float world_z) const {
    // Initial surfaces only: finite hydrology never restores these levels after
    // seeding. Sea and lake surfaces retain precedence where they are deeper.
    float level = SEA_LEVEL;
    const auto lake = LakeColumnAt(world_x, world_z);
    if (lake) {
        level = std::max(level, lake->level);
    }
    auto source = level > SEA_LEVEL ? WaterSource::Lake : WaterSource::Sea;
    const float influence = RiverInfluenceFromNoise(world_x, world_z);
    if (influence > 0.0f) {
        const auto shaped =
            ComputeShapedHeightSampleImpl(world_x, world_z, /*apply_hydro=*/true, /*lakes=*/false);
        float channel = shaped.final_height + RiverDepth(shaped.pre_carve_height, influence);
        if (lake)
            channel = m_lake_field->RiverSurface(*lake, channel);
        if (channel > level) {
            level = channel;
            source = WaterSource::River;
        }
    }
    return {.source = source, .level = level};
}

bool SHIELD_WorldSystem::LakesReadyAt(float world_x, float world_z) const {
    return !m_lake_field || m_lake_field->known(World::LakeField::CellOf(world_x),
                                                World::LakeField::CellOf(world_z));
}

float SHIELD_WorldSystem::WaterLevelAt(float world_x, float world_z) const {
    return GeneratedWaterAt(world_x, world_z).level;
}

bool SHIELD_WorldSystem::ValidWaterPosition(float x, float z) {
    return std::isfinite(x) && std::isfinite(z) &&
           std::abs(x) < World::kFarVolumeExactCoordinateLimitMeters &&
           std::abs(z) < World::kFarVolumeExactCoordinateLimitMeters;
}

std::optional<SHIELD_WorldSystem::ResidentWater>
SHIELD_WorldSystem::ResidentWaterAt(float world_x, float world_z) const {
    if (!ValidWaterPosition(world_x, world_z))
        return std::nullopt;
    const auto coords = world_to_chunk_coords({world_x, 0, world_z});
    const auto& columns = m_activation_index.columns();
    const auto column = columns.find(horizontal_chunk_key(coords.x, coords.z));
    if (column == columns.end())
        return std::nullopt;

    const auto sample = [&](const Chunk& chunk) -> std::optional<ResidentWater> {
        if (!chunk.has_water_sim.load(std::memory_order_acquire))
            return std::nullopt;
        const int res = chunk.current_water_resolution.load(std::memory_order_acquire);
        if (!IsBoundedWaterResolution(res))
            return std::nullopt;
        const auto cells = static_cast<std::size_t>(res * res);
        if (chunk.water_bed_mm.size() != cells || chunk.water_depth_mm.size() != cells)
            return std::nullopt;
        const auto local = [res](float pos, int block, int size) {
            const float offset = pos - static_cast<float>(block) * static_cast<float>(size);
            const float cell = offset * static_cast<float>(res) / static_cast<float>(size);
            return std::clamp(static_cast<int>(cell), 0, res - 1);
        };
        const int x = local(world_x, coords.x, CHUNK_SIZE_X);
        const int z = local(world_z, coords.z, CHUNK_SIZE_Z);
        const auto cell = static_cast<std::size_t>(z * res + x);
        const std::int64_t bed = chunk.water_bed_mm[cell];
        return ResidentWater{
            .bed_mm = bed,
            .level_mm = bed + chunk.water_depth_mm[cell],
            .flow = chunk.water_flow_data.size() == cells ? chunk.water_flow_data[cell] : Vec2(0),
            .revision = chunk.water_revision()};
    };
    // Match mesh ownership, using complete integer grids even before the float
    // mirror is ready. A stale lower slab must never refill a drained owner.
    const auto& layers = column->second.water_layers;
    if (const auto zero = layers.find(0); zero != layers.end()) {
        if (auto water = sample(*zero->second))
            return water;
    }
    for (const auto& [y, layer] : layers) {
        if (y != 0) {
            if (auto water = sample(*layer))
                return water;
        }
    }
    return std::nullopt;
}

bool SHIELD_WorldSystem::IsUnderwater(const Vec3& world_pos) const {
    if (!ValidWaterPosition(world_pos.x, world_pos.z) || !std::isfinite(world_pos.y))
        return false;
    if (const auto live = ResidentWaterAt(world_pos.x, world_pos.z)) {
        const float bed = static_cast<float>(live->bed_mm) / 1000.0f;
        const float surface = static_cast<float>(live->level_mm - kImmersionMarginMm) / 1000.0f;
        return world_pos.y >= bed && world_pos.y < surface;
    }
    constexpr float margin = static_cast<float>(kImmersionMarginMm) / 1000.0f;
    const float surface = WaterLevelAt(world_pos.x, world_pos.z);
    if (world_pos.y >= surface - margin)
        return false;
    const float bed = GetTerrainHeightAt(world_pos.x, world_pos.z);
    return world_pos.y >= bed && surface > bed + margin;
}

float SHIELD_WorldSystem::CreaseHeightOffset(float world_x,
                                             float world_z,
                                             float continentalness) const {
    const bool ridges = m_params.ridge_amplitude > 0.0f;
    const bool gorges = m_params.gorge_depth > 0.0f;
    if (!ridges && !gorges) {
        return 0.0f;
    }
    const float gate =
        glm::smoothstep(m_params.crease_onset, m_params.crease_onset + 0.3f, continentalness);
    if (gate <= 0.0f) {
        return 0.0f;
    }
    float offset = 0.0f;
    if (ridges) {
        // Crest belts follow the zero-line of one noise field: a sharp crest with
        // concave flanks. A cross-field along the belt lowers stretches of the crest into
        // walkable passes at sub-kilometre spacing so long ridge lines do not form unbroken walls.
        const float f = m_params.ridge_frequency;
        const float line =
            m_continentalness_generator->GenSingle2D(world_x * f, world_z * f, m_seed + 13);
        const float t =
            std::clamp(std::abs(line) / std::max(m_params.ridge_width, 1e-3f), 0.0f, 1.0f);
        float crest = (1.0f - t) * (1.0f - t);
        if (m_params.ridge_variation > 0.0f && crest > 0.0f) {
            const float pass = m_continentalness_generator->GenSingle2D(
                world_x * f * 3.0f, world_z * f * 3.0f, m_seed + 14);
            const float high = glm::smoothstep(-0.45f, 0.45f, pass);
            crest *= 1.0f - m_params.ridge_variation * (1.0f - high);
        }
        offset += m_params.ridge_amplitude * crest * gate;
    }
    if (gorges) {
        // Gorges follow the zero-line of a second field: flat floor, steep walls.
        // A slower field raises stretches of the floor into fords.
        const float f = m_params.gorge_frequency;
        const float line =
            m_continentalness_generator->GenSingle2D(world_x * f, world_z * f, m_seed + 15);
        const float t =
            std::clamp(std::abs(line) / std::max(m_params.gorge_width, 1e-3f), 0.0f, 1.0f);
        float cut = 1.0f - glm::smoothstep(0.3f, 1.0f, t);
        if (m_params.gorge_variation > 0.0f && cut > 0.0f) {
            const float slow = m_continentalness_generator->GenSingle2D(
                world_x * f * 0.3f, world_z * f * 0.3f, m_seed + 16);
            const float ford = glm::smoothstep(0.25f, 0.55f, slow);
            cut *= 1.0f - m_params.gorge_variation * ford;
        }
        offset -= m_params.gorge_depth * cut * gate;
    }
    return offset;
}

float SHIELD_WorldSystem::CliffTerracedHeight(float world_x, float world_z, float height) const {
    if (!m_params.cliffs_enabled) {
        return height;
    }
    const float mask_noise = m_continentalness_generator->GenSingle2D(
        world_x * m_params.cliff_frequency, world_z * m_params.cliff_frequency, m_seed + 12);
    const float mask = std::clamp((mask_noise - m_params.cliff_threshold) / 0.15f, 0.0f, 1.0f);
    if (mask <= 0.0f) {
        return height;
    }
    // Snap toward flat benches (treads) joined by steep risers (cliff faces): the
    // fractional part of height/step is held flat until 0.55 then ramps sharply to
    // the next bench, so the surface reads as terraced mesa/canyon walls.
    const float step = std::max(1.0f, m_params.cliff_step);
    const float t = height / step;
    const float base = std::floor(t);
    const float frac = t - base;
    const float riser = glm::smoothstep(0.55f, 0.95f, frac);
    const float terraced = (base + riser) * step;
    return height + (terraced - height) * mask;
}

namespace {
float CombineCaveDensity(const TerrainGenParams& params,
                         float terrain_density,
                         float effective_cap,
                         float feature_carve,
                         float cheese,
                         float sp,
                         float w) {
    float density = apply_cave_field(terrain_density, cheese, params, effective_cap, feature_carve);

    // SPAGHETTI tunnels: |noise| small => near a tunnel centerline => air. Seed +20 keeps
    // the tunnel field decorrelated from the cheese field (m_seed + 1).
    const float thickness = std::max(1e-4f, params.spaghetti_thickness);
    const float edge = thickness - std::abs(sp); // >0 inside the tunnel, peak at the centerline
    if (edge > 0.0f) {
        const float tunnel_density = (edge / thickness) * params.cave_carve_value;
        // Respect the per-column surface cap exactly like the cheese field (no surface breaches).
        const float cap_blend = cave_surface_blend(terrain_density, effective_cap);
        const float capped = terrain_density + (tunnel_density - terrain_density) * cap_blend;
        density = std::max(density, capped);
    }

    // WORLEY CHEESE caverns: big ROUNDED rooms at cell interiors. / (Index0Div1) is small
    // at a cell centre -> carve an open room; ->1 at the cell wall -> stone. Low frequency =>
    // dramatic chambers. Composed via the same surface cap + max as the cheese/spaghetti terms.

    const float room = params.worley_threshold - w; // >0 inside a room (w below threshold)
    if (room > 0.0f) {
        const float room_density =
            (room / std::max(1e-4f, params.worley_threshold)) * params.cave_carve_value;
        const float cap_blend = cave_surface_blend(terrain_density, effective_cap);
        const float capped = terrain_density + (room_density - terrain_density) * cap_blend;
        density = std::max(density, capped);
    }

    if (params.surface_sampling_revision >= kCaveRoofTerrainRevision && feature_carve > 0) {
        // The noise cap measures depth from the uncut heightmap. A shaft can
        // reach through that cap. Keep two metres of solid on the rock side of
        // the signed opening surface before allowing any noise channel to win.
        constexpr float roof_m = 2.0f;
        const float opening = terrain_density + feature_carve;
        density = std::max(opening, std::min(density, -opening - roof_m));
    }
    return density;
}

void ValidateFarDensityPosition(const Vec3& wp, float surface_h) {
    for (float component : {wp.x, wp.y, wp.z, surface_h})
        if (!std::isfinite(component) ||
            std::abs(component) >= World::kFarVolumeExactCoordinateLimitMeters - 64)
            throw std::invalid_argument("Invalid pristine far density coordinate");
}
} // namespace

//  shared surface-break sampler. Scans the fixed 3x3 doline-cell neighborhood
// around world_pos, decodes each cell deterministically, and combines features with
// order-free ops (min cap, max carve). For each feature it runs an
// interior-proximity probe (one extra cave-noise read at y = surface - capDepth) so
// the cap is only lifted where the cave field is ALREADY carved -> never a blind pit.
// the single cave-carve composition point (MC-1.18 noise-router, on an SDF).
// Compose cheese BODY rooms, Worley caverns, and SPAGHETTI tunnels at
// the zero-crossing EDGE of a second Perlin (abs(noise) < thickness => air), composed via
// the surface cap + a hard max so isolated cheese bubbles become a connected network.
float SHIELD_WorldSystem::EvaluateCaveDensity(const Vec3& wp,
                                              float terrain_density,
                                              float effective_cap,
                                              float feature_carve,
                                              const float* precomputed_cheese) const {
    // All three noise terms are multiplied by zero above the surface cap.
    // Preserve the analytic surface-break carve, but avoid sampling fields that
    // cannot affect this density. This keeps the noise-router result bit-identical.
    if (cave_surface_blend(terrain_density, effective_cap) == 0.0f) {
        if (feature_carve <= 0.0f)
            return terrain_density;
        if (m_params.surface_sampling_revision >= kClimateTerrainRevision)
            return terrain_density + feature_carve;
        return exp_smax(terrain_density, -feature_carve, m_params.carve_smoothness);
    }
    // Cheese BODY field shared by scalar and batch samplers.
    // The hot batched-chunk path passes its precomputed batch value to skip a re-sample.
    const float cheese = precomputed_cheese
                             ? *precomputed_cheese
                             : m_cave_generator->GenSingle3D(wp.x * m_params.cave_frequency,
                                                             wp.y * m_params.cave_frequency,
                                                             wp.z * m_params.cave_frequency,
                                                             m_seed + 1);
    const float sp = m_spaghetti_generator->GenSingle3D(wp.x * m_params.spaghetti_frequency,
                                                        wp.y * m_params.spaghetti_frequency,
                                                        wp.z * m_params.spaghetti_frequency,
                                                        m_seed + 20);
    const float w = m_worley_generator->GenSingle3D(wp.x * m_params.worley_frequency,
                                                    wp.y * m_params.worley_frequency,
                                                    wp.z * m_params.worley_frequency,
                                                    m_seed + 21);
    return CombineCaveDensity(
        m_params, terrain_density, effective_cap, feature_carve, cheese, sp, w);
}

float SHIELD_WorldSystem::AnalyticSurfaceOpeningDensity(const Vec3& wp, float surface_h) const {
    bool inside;
    return AnalyticOpeningAt(wp, surface_h, inside);
}

float SHIELD_WorldSystem::AnalyticOpeningAt(const Vec3& wp, float surface_h, bool& inside) const {
    inside = false;
    for (float component : {wp.x, wp.y, wp.z, surface_h})
        if (!std::isfinite(component) ||
            std::abs(component) >= World::kFarVolumeExactCoordinateLimitMeters - 64)
            throw std::invalid_argument("Invalid coarse analytic coordinate");
    float density = wp.y - surface_h;
    if (!m_params.caves_enabled || !m_params.surface_breaks_enabled ||
        m_params.feature_cell_size <= 0.0f)
        return density;
    const float cs = m_params.feature_cell_size;
    if (!std::isfinite(cs) || std::abs(static_cast<double>(wp.x) / cs) >= 2147483646.0 ||
        std::abs(static_cast<double>(wp.z) / cs) >= 2147483646.0)
        throw std::invalid_argument("Invalid coarse analytic feature cell");
    // Keep the checked division in double through floor; float can round up to INT_MAX+1.
    const int cx = static_cast<int>(std::floor(static_cast<double>(wp.x) / cs));
    const int cz = static_cast<int>(std::floor(static_cast<double>(wp.z) / cs));
    for (int dz = -1; dz <= 1; ++dz) {
        for (int dx = -1; dx <= 1; ++dx) {
            const SurfaceBreakFeature f =
                DecodeSurfaceBreakCell(m_seed, cx + dx, cz + dz, m_params);
            if (!f.valid)
                continue;
            const float x = wp.x - f.center_x, z = wp.z - f.center_z;
            const float distance = std::sqrt(x * x + z * z);
            if (distance >= f.radius)
                continue;
            inside = true;
            const float depth = surface_h - wp.y;
            const float sd =
                f.shaft ? sdVerticalCapsule(distance, depth, 0.0f, f.depth, f.radius * 0.45f)
                        : sdCappedCone(distance,
                                       m_params.surface_sampling_revision >= kClimateTerrainRevision
                                           ? f.depth * 0.5f - depth
                                           : depth - f.depth * 0.5f,
                                       0.0f,
                                       f.depth * 0.5f,
                                       f.radius * 0.15f,
                                       f.radius);
            // A negative feature SDF becomes positive air when subtracted from
            // negative-solid terrain. Do not clamp away the feature's sign.
            density = std::max(density, -sd);
        }
    }
    return density;
}

float SHIELD_WorldSystem::SamplePristineFarDensity(const Vec3& wp,
                                                   float surface_h,
                                                   std::uint32_t spacing,
                                                   World::FarCaveMode mode) const {
    if ((spacing != 4 && spacing != 8 && spacing != 16 && spacing != 32 && spacing != 64) ||
        (mode != World::FarCaveMode::BandLimited && mode != World::FarCaveMode::BoxFiltered))
        throw std::invalid_argument("Invalid pristine far density sampling mode");
    ValidateFarDensityPosition(wp, surface_h);
    if (spacing <= 8)
        return get_density_at_from_precalculated(wp, surface_h);
    const float terrain = wp.y - surface_h;
    if (!m_params.caves_enabled)
        return terrain;
    const float analytic = AnalyticSurfaceOpeningDensity(wp, surface_h);
    if (mode == World::FarCaveMode::BandLimited && spacing > 16)
        return analytic;

    // Fixed 2x2x2 midpoint quadrature of a cell-width box. Filter only the
    // noise carve contribution: terrain and analytic silhouettes stay at the
    // shared lattice position. World coordinates make the kernel independent
    // of tile/brick boundaries. This finite kernel retains residual aliasing;
    // the qualification compares phases, rather than claiming an ideal low-pass.
    const float carve = World::BoxFilterFarVolumeCarve(wp, spacing, [this](const Vec3& p) {
        const float height = GetTerrainHeightAt(p.x, p.z);
        const float base = p.y - height;
        const auto surface_break = sample_surface_breaks(p, height);
        const float carved = EvaluateCaveDensity(p, base, surface_break.effective_cap, 0.0f);
        return std::max(0.0f, carved - base);
    });
    const float filtered = terrain + carve;
    return std::max(filtered, analytic);
}

std::uint8_t
FarDensityRow::SurfaceMaterial(std::size_t index, float x, std::int64_t z, float height) {
    auto& column = taps_[index];
    const auto bits = std::bit_cast<std::uint32_t>(height);
    if (column.material_z != z || column.material_height_bits != bits) {
        column.material = static_cast<std::uint8_t>(
            world_.SurfaceVertexMaterial(x, static_cast<float>(z), height));
        column.material_height_bits = bits;
        column.material_z = z;
        ++material_lookups_;
    }
    return column.material;
}

void FarDensityRow::Sample(const World::FarVolumePosition& first,
                           std::uint32_t spacing,
                           World::FarCaveMode mode,
                           std::size_t x,
                           std::span<const float> heights,
                           std::span<World::FarVolumeSample> output) {
    if (output.size() > kBatch || heights.size() != output.size() ||
        x > taps_.size() - output.size())
        throw std::invalid_argument("Invalid far density row");
    // A saturated generation no longer tells two worlds apart, so it never matches.
    const auto generation = world_.m_water_seed_terrain_generation.load(std::memory_order_acquire);
    const auto origin_x = static_cast<std::int64_t>(static_cast<std::uint64_t>(first.x) -
                                                    static_cast<std::uint64_t>(x) * spacing);
    const Key key{generation, origin_x, spacing, mode};
    if (key_ != key || generation == std::numeric_limits<std::uint64_t>::max()) {
        taps_.fill({});
        key_ = key;
    }
    const auto& params = world_.get_params();
    const bool filtered = spacing > 8;
    const bool noise =
        params.caves_enabled && (spacing <= 16 || mode == World::FarCaveMode::BoxFiltered);
    const auto position = [&](std::size_t i) {
        return Vec3(static_cast<float>(first.x + static_cast<std::int64_t>(i) * spacing),
                    static_cast<float>(first.y),
                    static_cast<float>(first.z));
    };
    for (std::size_t i = 0; i < output.size(); ++i) {
        const auto p = position(i);
        output[i].material = p.y < heights[i] - 4.0f
                                 ? static_cast<std::uint8_t>(MaterialType::Stone)
                                 : SurfaceMaterial(x + i, p.x, first.z, heights[i]);
        ValidateFarDensityPosition(p, heights[i]);
        if (!params.caves_enabled) {
            output[i].density = p.y - heights[i];
        } else if (filtered) {
            auto& column = taps_[x + i];
            // The opening SDF varies with Y. Its finite horizontal footprint
            // does not. Reuse only a proven miss, never a sampled density.
            output[i].density =
                column.z == first.z && !column.inside_footprint
                    ? p.y - heights[i]
                    : world_.AnalyticOpeningAt(p, heights[i], column.inside_footprint);
            if (!noise)
                column.z = first.z;
        }
    }
    if (!noise)
        return;

    // Use the very same scaled inputs and noise nodes as EvaluateCaveDensity.
    // FastNoise may read a full vector at the tail of a partial row.
    constexpr auto capacity = kBatch * 8;
    std::array<Vec3, capacity> positions;
    std::array<float, capacity> base, cap, carve;
    const std::size_t width = filtered ? 8 : 1;
    const auto count = width * output.size();
    const float offset = static_cast<float>(spacing) * 0.25f;
    for (std::size_t i = 0; i < output.size(); ++i) {
        const auto p = position(i);
        auto& column = taps_[x + i];
        if (!filtered) {
            const auto feature =
                column.z == first.z && !column.inside_footprint
                    ? SHIELD_WorldSystem::SurfaceBreakSample{kCaveSurfaceCapDepth, 0.0f}
                    : world_.sample_surface_breaks(p, heights[i]);
            column.z = first.z;
            column.inside_footprint = feature.inside_footprint;
            positions[i] = p;
            base[i] = p.y - heights[i];
            cap[i] = feature.effective_cap;
            carve[i] = feature.carve;
            continue;
        }
        // Match BoxFilterFarVolumeCarve's Z, Y, X loop, including summation order.
        for (std::size_t tap = 0; tap < 8; ++tap) {
            const auto j = i * 8 + tap;
            const auto q = p + Vec3(tap & 1 ? offset : -offset,
                                    tap & 2 ? offset : -offset,
                                    tap & 4 ? offset : -offset);
            auto& sample = column.taps[(tap >> 2) * 2 + (tap & 1)];
            if (column.z != first.z && !(tap & 2)) {
                sample.height = world_.GetTerrainHeightAt(q.x, q.z);
                sample.cap = world_.sample_surface_breaks(q, sample.height).effective_cap;
            }
            positions[j] = q;
            base[j] = q.y - sample.height;
            cap[j] = sample.cap;
            carve[j] = 0.0f;
        }
        column.z = first.z;
    }

    using Buffer = std::array<float, capacity + kNoiseSimdWidth>;
    Buffer xs{}, ys{}, zs{}, cheese, spaghetti, worley;
    const auto generate = [&](const auto& node, float frequency, int seed, Buffer& values) {
        for (std::size_t i = 0; i < count; ++i) {
            xs[i] = positions[i].x * frequency;
            ys[i] = positions[i].y * frequency;
            zs[i] = positions[i].z * frequency;
        }
        node->GenPositionArray3D(values.data(),
                                 static_cast<int>(count),
                                 xs.data(),
                                 ys.data(),
                                 zs.data(),
                                 0.0f,
                                 0.0f,
                                 0.0f,
                                 seed);
    };
    // The same comparison picks the noise-free branch below, so a batch without
    // one deep position never reads these buffers.
    const auto above_caves = [&](std::size_t j) {
        return cave_surface_blend(base[j], cap[j]) == 0.0f;
    };
    bool deep = false;
    for (std::size_t j = 0; j < count && !deep; ++j)
        deep = !above_caves(j);
    ++noise_batches_;
    if (deep) {
        generate(world_.m_cave_generator, params.cave_frequency, world_.m_seed + 1, cheese);
        generate(world_.m_spaghetti_generator,
                 params.spaghetti_frequency,
                 world_.m_seed + 20,
                 spaghetti);
        generate(world_.m_worley_generator, params.worley_frequency, world_.m_seed + 21, worley);
    } else {
        ++skipped_noise_batches_;
    }
    for (std::size_t i = 0; i < output.size(); ++i) {
        double sum = 0;
        for (std::size_t j = i * width; j < (i + 1) * width; ++j) {
            const auto density =
                above_caves(j)
                    ? world_.EvaluateCaveDensity(positions[j], base[j], cap[j], carve[j])
                    : CombineCaveDensity(
                          params, base[j], cap[j], carve[j], cheese[j], spaghetti[j], worley[j]);
            if (filtered) {
                const float value = std::max(0.0f, density - base[j]);
                if (!std::isfinite(value))
                    throw std::invalid_argument("Invalid far-volume carve contribution");
                sum += value;
            } else {
                output[i].density = density;
            }
        }
        if (filtered) {
            const float terrain = position(i).y - heights[i];
            output[i].density =
                std::max(terrain + static_cast<float>(sum * 0.125), output[i].density);
        }
    }
}

float SHIELD_WorldSystem::SurfaceBreakCellSize() const {
    return m_params.surface_breaks_enabled ? m_params.feature_cell_size : 0.0f;
}

float SHIELD_WorldSystem::SurfaceBreakMaxRadius() const {
    return m_params.surface_breaks_enabled ? m_params.max_feature_radius : 0.0f;
}

SHIELD_WorldSystem::SurfaceBreakInfo SHIELD_WorldSystem::SurfaceBreakInCell(int cell_x,
                                                                            int cell_z) const {
    if (!m_params.surface_breaks_enabled || m_params.feature_cell_size <= 0.0f) {
        return {};
    }
    const SurfaceBreakFeature f = DecodeSurfaceBreakCell(m_seed, cell_x, cell_z, m_params);
    return {f.valid, f.center_x, f.center_z, f.radius, f.depth, f.shaft};
}

SHIELD_WorldSystem::SurfaceBreakInfo
SHIELD_WorldSystem::FindLargestSurfaceBreak(float near_x, float near_z, float scan_radius_m) const {
    SurfaceBreakInfo best;
    if (!m_params.surface_breaks_enabled)
        return best;
    const float cs = m_params.feature_cell_size;
    if (cs <= 0.0f)
        return best;
    const int cells = static_cast<int>(std::ceil(scan_radius_m / cs)) + 1;
    const int bcx = static_cast<int>(std::floor(near_x / cs));
    const int bcz = static_cast<int>(std::floor(near_z / cs));
    const float r2 = scan_radius_m * scan_radius_m;
    for (int dz = -cells; dz <= cells; ++dz) {
        for (int dx = -cells; dx <= cells; ++dx) {
            const SurfaceBreakFeature f =
                DecodeSurfaceBreakCell(m_seed, bcx + dx, bcz + dz, m_params);
            if (!f.valid)
                continue;
            const float ddx = f.center_x - near_x, ddz = f.center_z - near_z;
            if (ddx * ddx + ddz * ddz > r2)
                continue;
            if (f.radius > best.radius) { // prefer the biggest (most dramatic) opening
                best.found = true;
                best.x = f.center_x;
                best.z = f.center_z;
                best.radius = f.radius;
                best.depth = f.depth;
                best.shaft = f.shaft;
            }
        }
    }
    return best;
}

SHIELD_WorldSystem::SurfaceBreakSample SHIELD_WorldSystem::sample_surface_breaks(
    const Vec3& world_pos, float surface_h, SamplingCache* cache) const {
    SurfaceBreakSample out{kCaveSurfaceCapDepth, 0.0f};
    if (!m_params.surface_breaks_enabled) {
        return out; // byte-identical disabled path
    }
    const float cs = m_params.feature_cell_size;
    if (cs <= 0.0f) {
        return out;
    }
    const int base_cx = static_cast<int>(std::floor(world_pos.x / cs));
    const int base_cz = static_cast<int>(std::floor(world_pos.z / cs));

    float min_cap = kCaveSurfaceCapDepth; // lower = more exposed
    float max_carve = 0.0f;
    for (int dz = -1; dz <= 1; ++dz) {
        for (int dx = -1; dx <= 1; ++dx) {
            const int cx = base_cx + dx;
            const int cz = base_cz + dz;
            const SurfaceBreakFeature f =
                cache ? CachedSurfaceBreakCell(m_seed,
                                               cx,
                                               cz,
                                               m_params,
                                               cache->features,
                                               cache->work.surface_break_cells)
                      : DecodeSurfaceBreakCell(m_seed, cx, cz, m_params);
            if (!f.valid) {
                continue;
            }
            const float ddx = world_pos.x - f.center_x;
            const float ddz = world_pos.z - f.center_z;
            const float dist2 = ddx * ddx + ddz * ddz;
            if (dist2 >= f.radius * f.radius) {
                continue; // outside this feature's finite support
            }
            out.inside_footprint = true;
            const float dist = std::sqrt(dist2);
            const float t = 1.0f - (dist / f.radius); // 1 at center -> 0 at rim

            // CAVE MOUTH: lift the cap only if the interior-proximity probe shows the
            // cave noise is already carved at depth under this column. The probe is a
            // single extra GenSingle3D at y = surface - capDepth, classified with the
            // same threshold the cave field uses.
            const float probe_y = surface_h - kCaveSurfaceCapDepth;
            const float cave_noise =
                m_cave_generator->GenSingle3D(world_pos.x * m_params.cave_frequency,
                                              probe_y * m_params.cave_frequency,
                                              world_pos.z * m_params.cave_frequency,
                                              m_seed + 1);
            const float cave_val = std::clamp((cave_noise + 1.0f) * 0.5f, 0.0f, 1.0f);
            const bool interior_carved = cave_val > m_params.cave_threshold;
            if (interior_carved) {
                // Smoothly drop the cap from 18 toward entrance_min_cap across the
                // footprint (deeper toward center). Min combine == order-free.
                const float cap_here =
                    kCaveSurfaceCapDepth +
                    (m_params.entrance_min_cap - kCaveSurfaceCapDepth) * smoothstep01(t);
                const float proximity =
                    m_params.surface_sampling_revision >= kClimateTerrainRevision
                        ? smoothstep01((cave_val - m_params.cave_threshold) * 10.0f)
                        : 1.0f;
                min_cap = std::min(min_cap,
                                   proximity == 1.0f
                                       ? cap_here
                                       : glm::mix(kCaveSurfaceCapDepth, cap_here, proximity));
            }

            // SINKHOLE carve (always, gated by footprint): a funnel/shaft whose mouth
            // sits at the surface and reaches `depth` down. We carve in the SDF where
            // the point is within the inverted cone/capsule. The carve magnitude is the
            // negative signed distance (positive inside the funnel), clamped >= 0.
            // Point relative to the funnel: x/z relative to center; y relative to the
            // surface (downward positive => use surface - world_pos.y so the funnel
            // opens at the surface and deepens downward).
            const float ry = surface_h - world_pos.y; // metres below surface
            float sd;
            if (f.shaft) {
                // Vertical capsule from surface (y=0 at surface) to depth.
                sd = sdVerticalCapsule(dist, ry, 0.0f, f.depth, f.radius * 0.45f);
            } else {
                // Inverted capped cone: wide at the surface (top), narrow at the floor.
                // Cone center is at half-depth below the surface.
                const float h = f.depth * 0.5f;
                const float cone_y = m_params.surface_sampling_revision >= kClimateTerrainRevision
                                         ? h - ry
                                         : ry - h; // shift so cone spans [0, depth]
                sd = sdCappedCone(dist, cone_y, 0.0f, h, f.radius * 0.15f, f.radius);
            }
            if (m_params.surface_sampling_revision >= kClimateTerrainRevision) {
                // Positive air, including at a hard (zero smoothing) mouth.
                // Carry the increase over uncut terrain. Fade the signed field
                // at its finite support and round only the intersection lip.
                const float blend = smoothstep01(t * 5.0f);
                const float width = m_params.carve_smoothness;
                const float overlap = std::max(0.0f, width - std::abs(ry - sd));
                const float round = width > 0.0f ? (overlap / width) * overlap * 0.25f : 0.0f;
                max_carve = std::max(max_carve, blend * (std::max(0.0f, ry - sd) + round));
            } else {
                max_carve = std::max(max_carve, std::max(0.0f, -sd));
            }
        }
    }
    out.effective_cap = min_cap;
    out.carve = max_carve;
    return out;
}

//  2D rim depression for the height paths (coarse/far visibility). A shallow
// bowl that DIPS the surface inside a doline footprint so the feature reads even on
// the SDF-ignoring coarse path. Pure 2D (no cave probe) so it is cheap to fold into
// every height consumer; returns metres to subtract from the surface height.
float SHIELD_WorldSystem::SurfaceBreakRimDepression(float world_x,
                                                    float world_z,
                                                    SamplingCache* cache) const {
    if (!m_params.surface_breaks_enabled) {
        return 0.0f;
    }
    const float cs = m_params.feature_cell_size;
    if (cs <= 0.0f) {
        return 0.0f;
    }
    const int base_cx = static_cast<int>(std::floor(world_x / cs));
    const int base_cz = static_cast<int>(std::floor(world_z / cs));
    float dip = 0.0f; // metres to lower the surface (max combine == order-free)
    for (int dz = -1; dz <= 1; ++dz) {
        for (int dx = -1; dx <= 1; ++dx) {
            const SurfaceBreakFeature f =
                cache ? CachedSurfaceBreakCell(m_seed,
                                               base_cx + dx,
                                               base_cz + dz,
                                               m_params,
                                               cache->features,
                                               cache->work.surface_break_cells)
                      : DecodeSurfaceBreakCell(m_seed, base_cx + dx, base_cz + dz, m_params);
            if (!f.valid) {
                continue;
            }
            const float ddx = world_x - f.center_x;
            const float ddz = world_z - f.center_z;
            const float dist2 = ddx * ddx + ddz * ddz;
            if (dist2 >= f.radius * f.radius) {
                continue;
            }
            const float dist = std::sqrt(dist2);
            const float t = 1.0f - (dist / f.radius);
            // A smooth bowl: up to ~0.35*depth at center, 0 at rim. Kept shallower
            // than the SDF carve so the near-field 3D throat still dominates close up.
            const float bowl = 0.35f * f.depth * smoothstep01(t);
            dip = std::max(dip, bowl);
        }
    }
    return dip;
}

float SHIELD_WorldSystem::GetTerrainHeightAtCoarse(float world_x,
                                                   float world_z,
                                                   int sample_step) const {
    // Full-res path is byte-identical to GetTerrainHeightAt (the carve is a
    // single point sample), so near chunks and the worldgen gates are
    // unaffected. The coarse anti-alias only runs for step > 1 river worlds.
    if (sample_step <= 1 || !m_params.rivers_enabled) {
        return GetTerrainHeightAt(world_x, world_z);
    }

    return CoarseHeightFromShaped(
        world_x, world_z, sample_step, ComputeShapedHeightSample(world_x, world_z));
}

float SHIELD_WorldSystem::GetTerrainHeightAtCoarse(float world_x,
                                                   float world_z,
                                                   int sample_step,
                                                   ColumnHeights& column) const {
    column = ColumnHeights{};
    if (sample_step <= 1) {
        return GetTerrainHeightAt(world_x, world_z);
    }
    const ShapedHeightSample shaped = ComputeShapedHeightSample(world_x, world_z);
    column.base_noise = shaped.base_noise;
    column.pre_island_height = shaped.pre_island_height;
    column.island_noise = shaped.island_noise;
    column.island_mask = shaped.island_mask;
    column.final_height = shaped.final_height;
    column.island_applied = shaped.island_applied;
    column.valid = true;
    if (!m_params.rivers_enabled)
        return shaped.final_height;
    return CoarseHeightFromShaped(world_x, world_z, sample_step, shaped);
}

float SHIELD_WorldSystem::CoarseHeightFromShaped(float world_x,
                                                 float world_z,
                                                 int sample_step,
                                                 const ShapedHeightSample& shaped) const {
    const float h = shaped.pre_carve_height;
    // Average the carve over a 3x3 stencil spanning the sample_step cell so a
    // channel narrower than the step contributes only its coverage fraction of
    // the depth: the isolated full-depth notch that aliased into a near-vertical
    // sliver becomes a shallow, resolution-appropriate dip. The carve is
    // evaluated against the shared pre-carve surface (h) so every stencil tap
    // uses the same reference height; border samples of adjacent coarse tiles
    // land on the same world stencil, so a tile's shared border row still agrees
    // with its neighbor (no new tile-boundary seam).
    const float r = static_cast<float>(sample_step) * 0.5f;
    float carve_sum = 0.0f;
    float centre_influence = 0.0f;
    for (int dz = -1; dz <= 1; ++dz) {
        for (int dx = -1; dx <= 1; ++dx) {
            const float sx = world_x + static_cast<float>(dx) * r;
            const float sz = world_z + static_cast<float>(dz) * r;
            const float influence = RiverInfluenceFromNoise(sx, sz);
            carve_sum += RiverCarveAmount(h, influence);
            if (dx == 0 && dz == 0)
                centre_influence = influence;
        }
    }
    float result = RiverTerracedBed(h - carve_sum / 9.0f, centre_influence);
    //  rim depression — same single point-sample the near/grid paths apply, so
    // dolines dip the surface consistently into the far field.
    result -= SurfaceBreakRimDepression(world_x, world_z);
    // Hydraulic relief and lakes are the near path's own last step, so the live and
    // far ground agree at the LOD boundary. PrefetchHydroRegions warms both ahead.
    return FinishSurfaceHeight(world_x, world_z, result, /*lakes=*/true);
}

float SHIELD_WorldSystem::ComputeShapedHeight(float world_x, float world_z) const {
    return ComputeShapedHeightSample(world_x, world_z).final_height;
}

void SHIELD_WorldSystem::ComputeShapedHeightGrid(
    int base_x, int base_z, int size_x, int size_z, float* out) const {
    LUMIN_PROFILE_ZONE_N("Terrain height grid batch");
    // SIMD-batched twin of ComputeShapedHeightSample over an integer-aligned
    // column grid. MUST stay byte-for-byte equal to calling ComputeShapedHeight
    // per column (the batch-vs-scalar parity gtest pins ==), so the per-channel
    // math below mirrors ComputeShapedHeightSample EXACTLY; only the noise reads
    // move from per-point GenSingle2D to the SIMD batch entry points (which
    // produce identical float bits on this build, proven by the parity gate).
    if (size_x <= 0 || size_z <= 0) {
        return;
    }
    // GenUniformGrid2D multiplies its signed dimensions internally.
    if (size_x > std::numeric_limits<int>::max() / size_z) {
        throw std::length_error("Height grid is too large");
    }
    const std::size_t count = static_cast<std::size_t>(size_x) * static_cast<std::size_t>(size_z);
    const std::size_t noise_pad = PadToNoiseSimd(count);

    // --- 1. Unwarped control + warp channels on the integer lattice (SIMD). ---
    std::vector<float> warp_x_grid(count);
    std::vector<float> warp_z_grid(count);
    std::vector<float> continentalness_grid(count);
    std::vector<float> erosion_grid(count);
    m_warp_generator->GenUniformGrid2D(warp_x_grid.data(),
                                       base_x,
                                       base_z,
                                       size_x,
                                       size_z,
                                       m_params.domain_warp_frequency,
                                       m_seed + 6);
    m_warp_generator->GenUniformGrid2D(warp_z_grid.data(),
                                       base_x,
                                       base_z,
                                       size_x,
                                       size_z,
                                       m_params.domain_warp_frequency,
                                       m_seed + 7);
    m_continentalness_generator->GenUniformGrid2D(continentalness_grid.data(),
                                                  base_x,
                                                  base_z,
                                                  size_x,
                                                  size_z,
                                                  m_params.continentalness_frequency,
                                                  m_seed + 3);
    m_erosion_generator->GenUniformGrid2D(erosion_grid.data(),
                                          base_x,
                                          base_z,
                                          size_x,
                                          size_z,
                                          m_params.erosion_frequency,
                                          m_seed + 4);

    // --- 2. Warp-displaced sample coordinates for the base + peaks channels. ---
    // The warped coordinate is (world + amp*warp) * freq, matching the scalar
    // helper's `sample_x * m_params.<freq>`. GenPositionArray2D samples at
    // (xPos[i] + xOffset, yPos[i] + yOffset); we fold freq into the arrays and
    // pass zero offsets.
    // SIMD-pad the GenPositionArray2D input AND
    // output arrays so the full-width tail load/store (which runs even when count
    // is not a multiple of the SIMD width -- count = size_x*size_z is rarely a
    // multiple of 16) cannot over-read/over-write past the count-sized vectors.
    // Padding is never consumed (only [0,count) is read back) -> hash-neutral.
    std::vector<float> base_px(noise_pad);
    std::vector<float> base_py(noise_pad);
    std::vector<float> peaks_px(noise_pad);
    std::vector<float> peaks_py(noise_pad);
    for (int z = 0; z < size_z; ++z) {
        for (int x = 0; x < size_x; ++x) {
            const std::size_t i = static_cast<std::size_t>(x) +
                                  static_cast<std::size_t>(z) * static_cast<std::size_t>(size_x);
            const float world_x = static_cast<float>(base_x + x);
            const float world_z = static_cast<float>(base_z + z);
            const float warp_x = m_params.domain_warp_amplitude * warp_x_grid[i];
            const float warp_z = m_params.domain_warp_amplitude * warp_z_grid[i];
            const float sample_x = world_x + warp_x;
            const float sample_z = world_z + warp_z;
            base_px[i] = sample_x * m_params.base_frequency;
            base_py[i] = sample_z * m_params.base_frequency;
            peaks_px[i] = sample_x * m_params.peaks_frequency;
            peaks_py[i] = sample_z * m_params.peaks_frequency;
        }
    }

    std::vector<float> base_noise(noise_pad);
    std::vector<float> peaks_noise(noise_pad);
    m_terrain_generator->GenPositionArray2D(base_noise.data(),
                                            static_cast<int>(count),
                                            base_px.data(),
                                            base_py.data(),
                                            0.0f,
                                            0.0f,
                                            m_seed);
    m_peaks_generator->GenPositionArray2D(peaks_noise.data(),
                                          static_cast<int>(count),
                                          peaks_px.data(),
                                          peaks_py.data(),
                                          0.0f,
                                          0.0f,
                                          m_seed + 5);

    // --- 3. Optional island mask + river channels (cheap per-column scalar). ---
    std::vector<float> island_noise;
    if (m_params.island_mask_enabled) {
        island_noise.resize(count);
        m_island_mask_generator->GenUniformGrid2D(island_noise.data(),
                                                  base_x,
                                                  base_z,
                                                  size_x,
                                                  size_z,
                                                  m_params.island_mask_frequency,
                                                  m_seed + 2);
    }

    // --- 4. Combine per column, mirroring ComputeShapedHeightSample exactly. ---
    SamplingCache cache;
    for (int z = 0; z < size_z; ++z) {
        for (int x = 0; x < size_x; ++x) {
            const std::size_t i = static_cast<std::size_t>(x) +
                                  static_cast<std::size_t>(z) * static_cast<std::size_t>(size_x);
            out[i] = CombineShapedHeightSample(
                         static_cast<float>(base_x + x),
                         static_cast<float>(base_z + z),
                         {.continentalness = continentalness_grid[i],
                          .erosion = erosion_grid[i],
                          .peaks_valleys = peaks_noise[i],
                          .base_noise = base_noise[i],
                          .island_noise = m_params.island_mask_enabled ? island_noise[i] : 0.0f},
                         /*complete_shaping=*/true,
                         &cache)
                         .final_height;
        }
    }

    // Hydraulic relief and lakes: the same last step as the scalar path (parity gate).
    for (int z = 0; z < size_z; ++z) {
        for (int x = 0; x < size_x; ++x) {
            const std::size_t i = static_cast<std::size_t>(x) +
                                  static_cast<std::size_t>(z) * static_cast<std::size_t>(size_x);
            out[i] = FinishSurfaceHeight(static_cast<float>(base_x + x),
                                         static_cast<float>(base_z + z),
                                         out[i],
                                         /*lakes=*/true,
                                         &cache);
        }
    }
}

World::BiomeClimate SHIELD_WorldSystem::ComputeClimateSample(float world_x, float world_z) const {
    World::BiomeClimate climate{};
    auto& [continentalness, erosion, peaks_valleys, temperature, humidity] = climate;

    // continentalness/erosion REUSE the +3/+4 shaping noises sampled at the
    // unwarped column, and peaks/valleys reuses the +5 ridged noise at the
    // warped coords - byte-identical to how ComputeShapedHeightSample reads
    // them, so biome selection and terrain height agree on the same fields.

    const float warp_x = m_params.domain_warp_amplitude *
                         m_warp_generator->GenSingle2D(world_x * m_params.domain_warp_frequency,
                                                       world_z * m_params.domain_warp_frequency,
                                                       m_seed + 6);
    const float warp_z = m_params.domain_warp_amplitude *
                         m_warp_generator->GenSingle2D(world_x * m_params.domain_warp_frequency,
                                                       world_z * m_params.domain_warp_frequency,
                                                       m_seed + 7);
    const float sample_x = world_x + warp_x;
    const float sample_z = world_z + warp_z;

    continentalness =
        m_continentalness_generator->GenSingle2D(world_x * m_params.continentalness_frequency,
                                                 world_z * m_params.continentalness_frequency,
                                                 m_seed + 3);
    erosion = m_erosion_generator->GenSingle2D(
        world_x * m_params.erosion_frequency, world_z * m_params.erosion_frequency, m_seed + 4);
    peaks_valleys = m_peaks_generator->GenSingle2D(
        sample_x * m_params.peaks_frequency, sample_z * m_params.peaks_frequency, m_seed + 5);

    // Temperature (+8) and humidity (+9) are new 2D climate noises, sampled at
    // the unwarped column so the climate macro-structure is stable.
    temperature = m_temperature_generator->GenSingle2D(world_x * m_params.temperature_frequency,
                                                       world_z * m_params.temperature_frequency,
                                                       m_seed + 8);
    humidity = m_humidity_generator->GenSingle2D(
        world_x * m_params.humidity_frequency, world_z * m_params.humidity_frequency, m_seed + 9);
    return climate;
}

u8 SHIELD_WorldSystem::BiomeIdAt(float world_x, float world_z) const {
    if (!m_biomes_enabled || m_biome_table.empty()) {
        return World::kNoBiome;
    }
    const auto c = ComputeClimateSample(world_x, world_z);
    return m_biome_table.lookup(c[0], c[1], c[2], c[3], c[4]);
}

World::BiomeClimateSample SHIELD_WorldSystem::BiomeClimateAt(float x, float z) const {
    if (!m_biomes_enabled || m_biome_table.empty()) {
        return {};
    }
    World::BiomeClimateSample sample;
    sample.values = ComputeClimateSample(x, z);
    if (m_biome_table.blend_width_m() > 0) {
        const auto east = ComputeClimateSample(x + 1, z);
        const auto north = ComputeClimateSample(x, z + 1);
        for (std::size_t i = 0; i < sample.values.size(); ++i) {
            const float dx = east[i] - sample.values[i];
            const float dz = north[i] - sample.values[i];
            sample.rates[i] = std::sqrt(dx * dx + dz * dz);
        }
    }
    return sample;
}

World::BiomeBlend SHIELD_WorldSystem::BiomeBlendAt(float x, float z) const {
    if (!m_biomes_enabled) {
        return {};
    }
    return m_biome_table.blend(BiomeClimateAt(x, z));
}

u8 SHIELD_WorldSystem::SurfaceBiomeIdAt(float x, float z) const {
    if (m_biome_table.blend_width_m() == 0) {
        return BiomeIdAt(x, z);
    }
    return m_biome_table.surface_biome(BiomeBlendAt(x, z), m_seed, x, z);
}

const World::BiomeReverb& SHIELD_WorldSystem::BiomeReverbAt(float world_x, float world_z) const {
    static const World::BiomeReverb kDefaultReverb{};
    if (!m_biomes_enabled || m_biome_table.empty()) {
        return kDefaultReverb;
    }
    return m_biome_table.reverb_for(BiomeIdAt(world_x, world_z));
}

float SHIELD_WorldSystem::RiverInfluenceFromNoise(float world_x, float world_z) const {
    if (!m_params.rivers_enabled || !m_river_generator) {
        return 0.0f;
    }
    // +10 ridged noise -> Minecraft 1.18 weirdness->PV fold: PV = 1 - |3|r| - 2|.
    // The valleys band [river_pv_min, river_pv_max] selects the river course;
    // the influence ramps from 0 at the band edge to 1 at the band center, so
    // the channel has a soft width/wobble driven by the same noise.
    const float r = m_river_generator->GenSingle2D(
        world_x * m_params.river_frequency, world_z * m_params.river_frequency, m_seed + 10);
    const float pv = 1.0f - std::abs(3.0f * std::abs(r) - 2.0f);
    if (pv < m_params.river_pv_min || pv > m_params.river_pv_max) {
        return 0.0f;
    }
    const float band = m_params.river_pv_max - m_params.river_pv_min;
    if (band <= 0.0f) {
        return 1.0f;
    }
    if (m_params.surface_sampling_revision >= kClimateTerrainRevision) {
        // A band starting at the fold has a single bed. A detached band has two
        // banks. Fade streams across dry divides to leave connected crossings.
        const float t = (pv - m_params.river_pv_min) / band;
        // As the lower bank leaves the fold, widen it continuously from
        // zero to half the band instead of jumping the bed to the midpoint.
        const float center = std::min(0.5f, (m_params.river_pv_min + 1.0f) / band);
        const float course = t < center ? t / center : (1.0f - t) / (1.0f - center);
        const float wet =
            m_humidity_generator && m_params.biome_relief_enabled
                ? m_humidity_generator->GenSingle2D(world_x * m_params.humidity_frequency,
                                                    world_z * m_params.humidity_frequency,
                                                    m_seed + 9)
                : m_erosion_generator->GenSingle2D(world_x * m_params.erosion_frequency,
                                                   world_z * m_params.erosion_frequency,
                                                   m_seed + 4);
        return smoothstep01(course) * smoothstep01((wet + 0.24f) * 4.0f);
    }
    // Triangular ramp peaking at the band center (channel thalweg).
    const float t = (pv - m_params.river_pv_min) / band; // 0..1 across the band
    const float influence = 1.0f - std::abs(2.0f * t - 1.0f);
    return std::clamp(influence, 0.0f, 1.0f);
}

float SHIELD_WorldSystem::RiverInfluenceAt(float world_x, float world_z) const {
    return RiverInfluenceFromNoise(world_x, world_z);
}

MaterialType SHIELD_WorldSystem::SurfaceMaterialForColumn(float world_y,
                                                          float final_height,
                                                          u8 biome_id,
                                                          bool river_bank) const {
    // No biome (disabled / unmatched): the exact legacy classifier. River banks
    // need a palette, so with no biome they keep the legacy classification
    // (rivers only ship on biome-enabled presets; the bank distinction is a
    // no-op for legacy worlds, preserving byte-zero drift).
    if (!m_biomes_enabled || biome_id == World::kNoBiome || m_biome_table.empty()) {
        return classify_material_legacy(world_y, final_height);
    }

    const World::BiomeSurfacePalette& palette = m_biome_table.palette_for(biome_id);
    // Band selection mirrors the legacy classifier exactly (same thresholds,
    // same float-op sequence) but maps each band to the biome palette: the
    // waterline/sand band -> underwater, the surface skin -> top, the shallow
    // subsurface -> filler, the deep interior -> depth.
    if (m_params.surface_sampling_revision >= kClimateTerrainRevision
            ? final_height <= SEA_LEVEL
            : world_y < 34.0f && final_height < 36.0f) {
        return static_cast<MaterialType>(palette.underwater);
    }
    const float depth = final_height - world_y;
    if (depth < 1.0f) {
        // above-water river bank skin uses the filler (muddy bank)
        // rather than the top (grass).
        return static_cast<MaterialType>(river_bank ? palette.filler : palette.top);
    }
    if (depth < 5.0f) {
        return static_cast<MaterialType>(palette.filler);
    }
    return static_cast<MaterialType>(palette.depth);
}

MaterialType SHIELD_WorldSystem::SurfaceVertexMaterial(float world_x,
                                                       float world_z,
                                                       float terrain_height) const {
    // Byte-exact twin of MarchingCubes::GetTerrainMaterialAt for a surface
    // vertex, given the already-known terrain height. GetTerrainMaterialAt:
    //   1. sample = SampleWorldGenLayers(x, terrain_height - 0.35, z);
    //      at depth 0.35 m the surface-capped cave field never carves (cap
    //      blend == 0 below 18 m), so final_density < 0 -> the sample is solid
    //      and sample.material == SurfaceMaterialForColumn(y=terrain_height-0.35,
    //      final_height, SurfaceBiomeIdAt, RiverInfluence>0.25). For !rivers_enabled
    //      final_height == terrain_height (the cached heightmap value).
    //   2. if that material is not Air/Water, return it.
    //   3. otherwise reclassify at depth 0.1 m:
    //      SurfaceMaterialForColumn(y=terrain_height-0.1, final_height,...).
    // Reproducing those two SurfaceMaterialForColumn calls here skips the
    // redundant shaped-height recompute inside SampleWorldGenLayers.
    const u8 biome_id = SurfaceBiomeIdAt(world_x, world_z);
    const bool river_bank = RiverInfluenceFromNoise(world_x, world_z) > 0.25f;
    const MaterialType solid_material =
        SurfaceMaterialForColumn(terrain_height - 0.35f, terrain_height, biome_id, river_bank);
    if (solid_material != MaterialType::Air && solid_material != MaterialType::Water) {
        return solid_material;
    }
    return SurfaceMaterialForColumn(terrain_height - 0.1f, terrain_height, biome_id, river_bank);
}

void SHIELD_WorldSystem::ComputeShapedHeightsAtPositions(
    const float* xs, const float* zs, std::size_t count, float* out, bool apply_hydro) const {
    LUMIN_PROFILE_ZONE_N("Terrain height position batch");
    if (apply_hydro) {
        ComputeShapedHeightsAtPositionsImpl<true>(xs, zs, count, out, /*complete_shaping=*/true);
    } else {
        ComputeShapedHeightsAtPositionsImpl<false>(xs, zs, count, out, /*complete_shaping=*/true);
    }
}

template<bool ApplyHydro>
void SHIELD_WorldSystem::ComputeShapedHeightsAtPositionsImpl(const float* xs,
                                                             const float* zs,
                                                             std::size_t count,
                                                             float* out,
                                                             bool complete_shaping,
                                                             bool lakes) const {
    if (count == 0) {
        return;
    }

    // Warp channels (unwarped lattice), then base/peaks at warped coords, then
    // continentalness/erosion at unwarped coords - all via GenPositionArray2D.
    // every array handed to GenPositionArray2D is
    // SIMD-padded (PadToNoiseSimd) so the entry point's full-width tail load/store
    // stays in mapped memory even when count < SIMD width. Loops still touch only
    // [0,count); padding lanes are never read into results (hash-neutral).
    const std::size_t pad = PadToNoiseSimd(count);
    std::vector<float> wx_in(pad), wz_in(pad);
    for (std::size_t i = 0; i < count; ++i) {
        wx_in[i] = xs[i] * m_params.domain_warp_frequency;
        wz_in[i] = zs[i] * m_params.domain_warp_frequency;
    }
    std::vector<float> warp_x(pad), warp_z(pad);
    m_warp_generator->GenPositionArray2D(
        warp_x.data(), static_cast<int>(count), wx_in.data(), wz_in.data(), 0.0f, 0.0f, m_seed + 6);
    m_warp_generator->GenPositionArray2D(
        warp_z.data(), static_cast<int>(count), wx_in.data(), wz_in.data(), 0.0f, 0.0f, m_seed + 7);

    std::vector<float> cont_x(pad), cont_y(pad), eros_x(pad), eros_y(pad);
    std::vector<float> base_x(pad), base_y(pad), peaks_x(pad), peaks_y(pad);
    for (std::size_t i = 0; i < count; ++i) {
        cont_x[i] = xs[i] * m_params.continentalness_frequency;
        cont_y[i] = zs[i] * m_params.continentalness_frequency;
        eros_x[i] = xs[i] * m_params.erosion_frequency;
        eros_y[i] = zs[i] * m_params.erosion_frequency;
        const float sx = xs[i] + m_params.domain_warp_amplitude * warp_x[i];
        const float sz = zs[i] + m_params.domain_warp_amplitude * warp_z[i];
        base_x[i] = sx * m_params.base_frequency;
        base_y[i] = sz * m_params.base_frequency;
        peaks_x[i] = sx * m_params.peaks_frequency;
        peaks_y[i] = sz * m_params.peaks_frequency;
    }
    std::vector<float> continentalness(pad), erosion(pad), base_noise(pad), peaks_noise(pad);
    m_continentalness_generator->GenPositionArray2D(continentalness.data(),
                                                    static_cast<int>(count),
                                                    cont_x.data(),
                                                    cont_y.data(),
                                                    0.0f,
                                                    0.0f,
                                                    m_seed + 3);
    m_erosion_generator->GenPositionArray2D(erosion.data(),
                                            static_cast<int>(count),
                                            eros_x.data(),
                                            eros_y.data(),
                                            0.0f,
                                            0.0f,
                                            m_seed + 4);
    m_terrain_generator->GenPositionArray2D(base_noise.data(),
                                            static_cast<int>(count),
                                            base_x.data(),
                                            base_y.data(),
                                            0.0f,
                                            0.0f,
                                            m_seed);
    m_peaks_generator->GenPositionArray2D(peaks_noise.data(),
                                          static_cast<int>(count),
                                          peaks_x.data(),
                                          peaks_y.data(),
                                          0.0f,
                                          0.0f,
                                          m_seed + 5);

    SamplingCache cache;
    for (std::size_t i = 0; i < count; ++i) {
        const float island_noise =
            m_params.island_mask_enabled
                ? m_island_mask_generator->GenSingle2D(xs[i] * m_params.island_mask_frequency,
                                                       zs[i] * m_params.island_mask_frequency,
                                                       m_seed + 2)
                : 0.0f;
        const float height = CombineShapedHeightSample(xs[i],
                                                       zs[i],
                                                       {.continentalness = continentalness[i],
                                                        .erosion = erosion[i],
                                                        .peaks_valleys = peaks_noise[i],
                                                        .base_noise = base_noise[i],
                                                        .island_noise = island_noise},
                                                       complete_shaping,
                                                       &cache)
                                 .final_height;
        if constexpr (ApplyHydro) {
            out[i] = FinishSurfaceHeight(xs[i], zs[i], height, lakes && complete_shaping, &cache);
        } else {
            out[i] = height;
        }
    }
}

void SHIELD_WorldSystem::ClassifyVertexMaterials(const Vec3* positions,
                                                 std::size_t count,
                                                 u32* out_materials,
                                                 MaterialSamplingWork* work) const {
    if (work)
        *work = {};
    if (count == 0) {
        return;
    }

    SamplingCache cache;
    // --- Batched shaped height + climate for every vertex (x,z). ---
    // GenPositionArray2D samples at (xPos[i] + xOffset, yPos[i] + yOffset); we
    // fold the per-channel frequency into the coordinate arrays (zero offsets),
    // mirroring the scalar helpers' `coord * frequency`.
    // SIMD-pad every GenPositionArray2D buffer (see
    // PadToNoiseSimd) so the full-width tail load/store cannot over-read past the
    // count-sized vectors. Hash-neutral: only indices [0,count) are consumed.
    const std::size_t pad = PadToNoiseSimd(count);
    std::vector<float> warp_xf(pad), warp_zf(pad); // warp coords (unwarped * warp_freq)
    for (std::size_t i = 0; i < count; ++i) {
        warp_xf[i] = positions[i].x * m_params.domain_warp_frequency;
        warp_zf[i] = positions[i].z * m_params.domain_warp_frequency;
    }
    std::vector<float> warp_x(pad), warp_z(pad);
    m_warp_generator->GenPositionArray2D(warp_x.data(),
                                         static_cast<int>(count),
                                         warp_xf.data(),
                                         warp_zf.data(),
                                         0.0f,
                                         0.0f,
                                         m_seed + 6);
    m_warp_generator->GenPositionArray2D(warp_z.data(),
                                         static_cast<int>(count),
                                         warp_xf.data(),
                                         warp_zf.data(),
                                         0.0f,
                                         0.0f,
                                         m_seed + 7);

    // continentalness/erosion read the UNWARPED column; base/peaks read the
    // warp-displaced column (matching ComputeShapedHeightSample).
    std::vector<float> cont_x(pad), cont_y(pad), eros_x(pad), eros_y(pad);
    std::vector<float> base_x(pad), base_y(pad), peaks_x(pad), peaks_y(pad);
    for (std::size_t i = 0; i < count; ++i) {
        const float wx = positions[i].x;
        const float wz = positions[i].z;
        cont_x[i] = wx * m_params.continentalness_frequency;
        cont_y[i] = wz * m_params.continentalness_frequency;
        eros_x[i] = wx * m_params.erosion_frequency;
        eros_y[i] = wz * m_params.erosion_frequency;
        const float sx = wx + m_params.domain_warp_amplitude * warp_x[i];
        const float sz = wz + m_params.domain_warp_amplitude * warp_z[i];
        base_x[i] = sx * m_params.base_frequency;
        base_y[i] = sz * m_params.base_frequency;
        peaks_x[i] = sx * m_params.peaks_frequency;
        peaks_y[i] = sz * m_params.peaks_frequency;
    }
    std::vector<float> continentalness(pad), erosion(pad), base_noise(pad), peaks_noise(pad);
    m_continentalness_generator->GenPositionArray2D(continentalness.data(),
                                                    static_cast<int>(count),
                                                    cont_x.data(),
                                                    cont_y.data(),
                                                    0.0f,
                                                    0.0f,
                                                    m_seed + 3);
    m_erosion_generator->GenPositionArray2D(erosion.data(),
                                            static_cast<int>(count),
                                            eros_x.data(),
                                            eros_y.data(),
                                            0.0f,
                                            0.0f,
                                            m_seed + 4);
    m_terrain_generator->GenPositionArray2D(base_noise.data(),
                                            static_cast<int>(count),
                                            base_x.data(),
                                            base_y.data(),
                                            0.0f,
                                            0.0f,
                                            m_seed);
    m_peaks_generator->GenPositionArray2D(peaks_noise.data(),
                                          static_cast<int>(count),
                                          peaks_x.data(),
                                          peaks_y.data(),
                                          0.0f,
                                          0.0f,
                                          m_seed + 5);

    // Climate (temperature +8, humidity +9) for the biome lookup, when biomes
    // are enabled. Sampled at the unwarped column.
    std::vector<float> temperature, humidity;
    const bool blend = m_biomes_enabled && m_biome_table.blend_width_m() > 0;
    if (m_biomes_enabled && !m_biome_table.empty() && !blend) {
        temperature.resize(pad);
        humidity.resize(pad);
        std::vector<float> temp_x(pad), temp_y(pad), hum_x(pad), hum_y(pad);
        for (std::size_t i = 0; i < count; ++i) {
            temp_x[i] = positions[i].x * m_params.temperature_frequency;
            temp_y[i] = positions[i].z * m_params.temperature_frequency;
            hum_x[i] = positions[i].x * m_params.humidity_frequency;
            hum_y[i] = positions[i].z * m_params.humidity_frequency;
        }
        m_temperature_generator->GenPositionArray2D(temperature.data(),
                                                    static_cast<int>(count),
                                                    temp_x.data(),
                                                    temp_y.data(),
                                                    0.0f,
                                                    0.0f,
                                                    m_seed + 8);
        m_humidity_generator->GenPositionArray2D(humidity.data(),
                                                 static_cast<int>(count),
                                                 hum_x.data(),
                                                 hum_y.data(),
                                                 0.0f,
                                                 0.0f,
                                                 m_seed + 9);
    }

    // --- Per-vertex combine + classification (mirrors the scalar path). ---
    // A fixed 4 KiB direct-mapped column cache reuses exact horizontal samples
    // across vertices on vertical edges. Collisions only recompute; there is no
    // probing, allocation or scan proportional to the number of vertices.
    struct MaterialColumnSample {
        float x = 0.0f;
        float z = 0.0f;
        float height = 0.0f;
        bool valid = false;
    };
    std::array<MaterialColumnSample, 256> columns{};
    const bool complete_shaping = m_params.surface_sampling_revision >= kSurfaceSamplingRevision;
    for (std::size_t i = 0; i < count; ++i) {
        const Vec3& p = positions[i];

        const u32 coordinate_hash =
            std::bit_cast<u32>(p.x) * 0x9e3779b9u ^ std::rotl(std::bit_cast<u32>(p.z), 16);
        const std::size_t column_index =
            (coordinate_hash ^ (coordinate_hash >> 16)) % columns.size();
        auto& column = columns[column_index];
        float final_height = 0.0f;
        if (column.valid && column.x == p.x && column.z == p.z) {
            final_height = column.height;
        } else {
            const float island_noise =
                m_params.island_mask_enabled
                    ? m_island_mask_generator->GenSingle2D(p.x * m_params.island_mask_frequency,
                                                           p.z * m_params.island_mask_frequency,
                                                           m_seed + 2)
                    : 0.0f;
            final_height = CombineShapedHeightSample(p.x,
                                                     p.z,
                                                     {.continentalness = continentalness[i],
                                                      .erosion = erosion[i],
                                                      .peaks_valleys = peaks_noise[i],
                                                      .base_noise = base_noise[i],
                                                      .island_noise = island_noise},
                                                     complete_shaping,
                                                     &cache)
                               .final_height;
            if (complete_shaping) {
                final_height = FinishSurfaceHeight(p.x, p.z, final_height, /*lakes=*/true, &cache);
            }
            column = {p.x, p.z, final_height, true};
            ++cache.work.shaped_columns;
        }

        // Biome id (batched climate + the reused +3/+4/+5 shaping noises).
        u8 biome_id = World::kNoBiome;
        if (blend) {
            // Share the scalar rate estimate and seeded draw at every mesh resolution.
            biome_id = SurfaceBiomeIdAt(p.x, p.z);
        } else if (m_biomes_enabled && !m_biome_table.empty()) {
            biome_id = m_biome_table.lookup(
                continentalness[i], erosion[i], peaks_noise[i], temperature[i], humidity[i]);
        }
        const bool river_bank = RiverInfluenceFromNoise(p.x, p.z) > 0.25f;

        // Stage 1: solid-branch classification at depth 0.25 m below the vertex
        // (SampleWorldGenLayers samples P - (0,0.25,0)). The surface-capped cave
        // field cannot carve within 18 m of the surface, so a sample within the
        // mesh band is solid; the cave eval only matters deep, where the marching
        // cubes vertex never sits. Reproduce the cave/solid test exactly.
        const float world_y = p.y - 0.25f;
        const float terrain_density = world_y - final_height;
        float final_density = terrain_density;
        if (m_params.caves_enabled) {
            const Vec3 wp(p.x, world_y, p.z);
            const SurfaceBreakSample sb = sample_surface_breaks(wp, final_height, &cache);
            // single composition point (cheese + noise-router spaghetti tunnels).
            final_density = EvaluateCaveDensity(wp, terrain_density, sb.effective_cap, sb.carve);
        }
        MaterialType material = MaterialType::Air;
        if (final_density < 0.0f) {
            material = SurfaceMaterialForColumn(world_y, final_height, biome_id, river_bank);
        }
        if (material != MaterialType::Air && material != MaterialType::Water) {
            out_materials[i] = static_cast<u32>(material);
            continue;
        }
        // Stage 2: GetTerrainMaterialAt fallback at depth 0.1 m below the
        // ORIGINAL vertex y.
        out_materials[i] = static_cast<u32>(
            SurfaceMaterialForColumn(p.y - 0.1f, final_height, biome_id, river_bank));
    }
    if (work)
        *work = cache.work;
}

SHIELD_WorldSystem::ColumnSurfaceSpan
SHIELD_WorldSystem::compute_column_surface_span(int chunk_x, int chunk_z) const {
    const float base_x = static_cast<float>(chunk_x * CHUNK_SIZE_X);
    const float base_z = static_cast<float>(chunk_z * CHUNK_SIZE_Z);
    const float max_x = base_x + static_cast<float>(CHUNK_SIZE_X);
    const float max_z = base_z + static_cast<float>(CHUNK_SIZE_Z);
    const float center_x = base_x + CHUNK_SIZE_X * 0.5f;
    const float center_z = base_z + CHUNK_SIZE_Z * 0.5f;

    // A crest line can pass between the five samples and stand more than a chunk
    // above all of them. Read the finer lattice there; other worlds keep five points.
    if (CreaseReliefActive(m_params)) {
        constexpr std::size_t n = kCreaseSpanLattice;
        constexpr float pitch = static_cast<float>(CHUNK_SIZE_X) / static_cast<float>(n - 1);
        static_assert(CHUNK_SIZE_X == CHUNK_SIZE_Z && n % 2 == 1);
        std::array<float, n * n> lattice_xs{}, lattice_zs{}, lattice_heights{};
        for (std::size_t j = 0; j < n; ++j) {
            for (std::size_t i = 0; i < n; ++i) {
                lattice_xs[j * n + i] = base_x + pitch * static_cast<float>(i);
                lattice_zs[j * n + i] = base_z + pitch * static_cast<float>(j);
            }
        }
        ComputeShapedHeightsAtPositionsImpl<true>(
            lattice_xs.data(), lattice_zs.data(), lattice_xs.size(), lattice_heights.data(), true);
        return column_surface_span_from_lattice(chunk_x, chunk_z, lattice_heights);
    }

    // batch the 5 footprint height samples (center + 4
    // corners) through the SIMD position-array path instead of 5 scalar
    // GenSingle2D sweeps. Revision 2 uses the complete shared shaping; revision 1
    // preserves activation spans and scheduling for existing saved worlds. The
    // per-column span cost - the dominant cold-frame streaming cost on shaped
    // presets - drops ~5x.
    const std::array<float, 5> sample_xs{center_x, base_x, max_x, base_x, max_x};
    const std::array<float, 5> sample_zs{center_z, base_z, base_z, max_z, max_z};
    std::array<float, 5> heights{};
    ComputeShapedHeightsAtPositionsImpl<true>(sample_xs.data(),
                                              sample_zs.data(),
                                              sample_xs.size(),
                                              heights.data(),
                                              m_params.surface_sampling_revision >=
                                                  kSurfaceSamplingRevision);
    return column_surface_span_from_heights(chunk_x, chunk_z, heights);
}

SHIELD_WorldSystem::ColumnSurfaceSpan SHIELD_WorldSystem::column_surface_span_from_heights(
    int chunk_x, int chunk_z, const std::array<float, 5>& heights) const {
    const float center_x = static_cast<float>(chunk_x * CHUNK_SIZE_X) + CHUNK_SIZE_X * 0.5f;
    const float center_z = static_cast<float>(chunk_z * CHUNK_SIZE_Z) + CHUNK_SIZE_Z * 0.5f;
    const float center_height = heights[0];
    float min_height = center_height;
    float max_height = center_height;
    for (std::size_t i = 1; i < heights.size(); ++i) {
        min_height = std::min(min_height, heights[i]);
        max_height = std::max(max_height, heights[i]);
    }

    ColumnSurfaceSpan span;
    span.center_y = world_to_chunk_coords(Vec3(center_x, center_height, center_z)).y;
    span.min_y = world_to_chunk_coords(Vec3(center_x, min_height, center_z)).y;
    span.max_y = world_to_chunk_coords(Vec3(center_x, max_height, center_z)).y;
    // cache the surface biome id for the column (kNoBiome when biomes
    // are disabled). Sampled at the column center, matching center_y.
    span.biome_id = BiomeIdAt(center_x, center_z);
    return span;
}

SHIELD_WorldSystem::ColumnSurfaceSpan SHIELD_WorldSystem::column_surface_span_from_lattice(
    int chunk_x,
    int chunk_z,
    const std::array<float, kCreaseSpanLattice * kCreaseSpanLattice>& heights) const {
    constexpr std::size_t n = kCreaseSpanLattice;
    // Centre and corners keep the five-point meaning for center_y and the biome.
    ColumnSurfaceSpan span = column_surface_span_from_heights(chunk_x,
                                                              chunk_z,
                                                              {heights[(n / 2) * n + n / 2],
                                                               heights[0],
                                                               heights[n - 1],
                                                               heights[(n - 1) * n],
                                                               heights[n * n - 1]});
    const float center_x = static_cast<float>(chunk_x * CHUNK_SIZE_X) + CHUNK_SIZE_X * 0.5f;
    const float center_z = static_cast<float>(chunk_z * CHUNK_SIZE_Z) + CHUNK_SIZE_Z * 0.5f;
    const auto [lowest, highest] = std::minmax_element(heights.begin(), heights.end());
    span.min_y = world_to_chunk_coords(Vec3(center_x, *lowest, center_z)).y;
    span.max_y = world_to_chunk_coords(Vec3(center_x, *highest, center_z)).y;
    return span;
}

void SHIELD_WorldSystem::publish_generated_column_span(const Luminumbra::Chunk& chunk) {
    const auto coords = chunk.get_coords();
    m_activation_index.content_changed(coords);
    // Legacy activation sampling omits these grid/scalar shaping features.
    // Only that policy needs resampling; complete sampling can reuse generated
    // heights. Saved/edited maps never replace the procedural activation span.
    if (m_params.surface_sampling_revision < kSurfaceSamplingRevision &&
        (m_params.biome_relief_enabled || m_params.cliffs_enabled || m_params.lakes_enabled ||
         m_params.surface_breaks_enabled))
        return;
    constexpr std::size_t kWidth = CHUNK_SIZE_X + 1;
    constexpr std::size_t kHeight = CHUNK_SIZE_Z + 1;
    static_assert(CHUNK_SIZE_X % 2 == 0 && CHUNK_SIZE_Z % 2 == 0);
    constexpr std::size_t kSamples = kWidth * kHeight;
    if (chunk.heightmap_data.size() != kSamples)
        return;
    // For this revision, generated maps use the same shaped samples as the
    // five-point sampler. The lattice is exactly 289 heights; check before indexing it.
    // Reuse its center/corners at publication instead of running
    // noise again on the next activation. Loaded/edited maps never take this path.
    (void)m_activation_index.surface_span(coords.x, coords.z, [&](int x, int z) {
        const auto& heights = chunk.heightmap_data;
        if (CreaseReliefActive(m_params)) {
            // The same lattice compute_column_surface_span reads, taken from the
            // one-metre heightmap: pitch four, so every fourth row and column.
            constexpr std::size_t n = kCreaseSpanLattice;
            constexpr std::size_t pitch = CHUNK_SIZE_X / (n - 1);
            static_assert(CHUNK_SIZE_X % (n - 1) == 0 && CHUNK_SIZE_X == CHUNK_SIZE_Z);
            std::array<float, n * n> lattice{};
            for (std::size_t j = 0; j < n; ++j) {
                for (std::size_t i = 0; i < n; ++i) {
                    lattice[j * n + i] = heights[j * pitch * kWidth + i * pitch];
                }
            }
            return column_surface_span_from_lattice(x, z, lattice);
        }
        const std::array<float, 5> samples{heights[(CHUNK_SIZE_Z / 2) * kWidth + CHUNK_SIZE_X / 2],
                                           heights[0],
                                           heights[kWidth - 1],
                                           heights[(kHeight - 1) * kWidth],
                                           heights[kSamples - 1]};
        return column_surface_span_from_heights(x, z, samples);
    });
}

SHIELD_WorldSystem::ColumnSurfaceSpan SHIELD_WorldSystem::column_surface_span(int chunk_x,
                                                                              int chunk_z) {
    return m_activation_index.surface_span(
        chunk_x, chunk_z, [this](int x, int z) { return compute_column_surface_span(x, z); });
}

int SHIELD_WorldSystem::get_lod_level_for_distance(float dist) const {
    for (const auto& lod : m_lod_levels) {
        if (dist <= lod.distance) {
            return lod.level;
        }
    }
    // If it's further than our max LOD distance, use the lowest detail level
    return m_lod_levels.back().level;
}

int SHIELD_WorldSystem::get_required_lod_for_chunk(const IVec3& coords,
                                                   const Vec3& chunk_center,
                                                   const Vec3& camera_position,
                                                   int current_lod) {
    // Chunks in the surface band of their column (the chunks that actually
    // contain the terrain isosurface) select LOD from HORIZONTAL distance
    // only, so the surface never crosses a vertical LOD boundary. With 3D
    // distance, vertically stacked surface chunks straddle LOD rings and the
    // surface crossing the horizontal chunk seam is contoured at two
    // different sample steps, opening void slivers that no X/Z transition
    // skirt can cover. Chunks far above/below the surface produce little or
    // no geometry, cannot open surface seams, and keep the cheaper
    // 3D-distance LOD so deep/air columns do not inflate the meshing load.
    // This mirrors the per-ring LOD already used by EnsureSurfaceReadyNear.
    // The band covers the full column surface SPAN plus the same
    // +-1 margin as before, so an entire cliff face keeps a single LOD per
    // column (preserving the vertical-seam invariant above). On flat terrain
    // span.min_y == span.max_y == center and this is exactly the old band.
    constexpr int kSurfaceLodBandChunks = 1;
    const ColumnSurfaceSpan span = column_surface_span(coords.x, coords.z);
    float dist;
    if (coords.y >= span.min_y - kSurfaceLodBandChunks &&
        coords.y <= span.max_y + kSurfaceLodBandChunks) {
        dist = glm::distance(Vec3(camera_position.x, 0.0f, camera_position.z),
                             Vec3(chunk_center.x, 0.0f, chunk_center.z));
    } else {
        dist = glm::distance(camera_position, chunk_center);
    }

    const int band_lod = get_lod_level_for_distance(dist);

    // Asymmetric hysteresis: a chunk PROMOTES to a finer LOD the
    // moment it enters the finer band (dist <= D, unchanged), but DEMOTES to
    // a coarser LOD only once the camera has receded one full chunk past the
    // band edge it currently occupies (dist > D + margin). Margin = one chunk
    // footprint (CHUNK_SIZE_X = 16 m): chunk centers are quantized to 16 m,
    // so camera dither smaller than a chunk (the oscillation failure mode)
    // can no longer flip a band-edge chunk back and forth, while the margin
    // stays far below the narrowest band width (192 m) so a receding camera
    // demotes after at most one extra chunk of travel. The hysteresis only
    // applies to chunks that already hold a meshed LOD (current_lod >= 0);
    // first-time assignment, the generation/initial-load path and every
    // static-camera (settled) configuration use the raw band thresholds, so
    // steady-state LOD assignment - and therefore settled snapshot/meshing
    // determinism - is byte-identical to the pre-hysteresis behavior.
    if (current_lod >= 0 && band_lod > current_lod) {
        constexpr float kDemoteHysteresisMeters = static_cast<float>(CHUNK_SIZE_X);
        const float hold_distance =
            m_lod_levels[static_cast<std::size_t>(current_lod)].distance + kDemoteHysteresisMeters;
        if (dist <= hold_distance) {
            return current_lod;
        }
    }
    return band_lod;
}

int SHIELD_WorldSystem::get_lod_step_for_level(int lod_level) const {
    for (const auto& lod : m_lod_levels) {
        if (lod.level == lod_level) {
            return std::max(1, lod.step);
        }
    }

    return std::max(1, m_lod_levels.back().step);
}

std::vector<IVec3> SHIELD_WorldSystem::GetInitialChunkLoadList(const Vec3& center_pos) const {
    const IVec3 spawn_chunk_coords = world_to_chunk_coords(center_pos);

    const int INITIAL_LOAD_RADIUS = 12;
    int min_y = std::numeric_limits<int>::max();
    int max_y = std::numeric_limits<int>::min();

    struct InitialChunkCandidate {
        IVec3 coords;
        int vertical_rank = 0;
        int ring_distance = 0;
        int horizontal_distance_sq = 0;
    };

    std::vector<InitialChunkCandidate> candidates;
    candidates.reserve(1875);

    for (int dz = -INITIAL_LOAD_RADIUS; dz <= INITIAL_LOAD_RADIUS; ++dz) {
        for (int dx = -INITIAL_LOAD_RADIUS; dx <= INITIAL_LOAD_RADIUS; ++dx) {
            const int chunk_x = spawn_chunk_coords.x + dx;
            const int chunk_z = spawn_chunk_coords.z + dz;
            // Full column surface span plus the same +-1 margin the
            // fixed {0, -1, 1} offsets provided on flat terrain, so steep
            // spawn neighborhoods preload their cliff-wall chunks too.
            const ColumnSurfaceSpan span = compute_column_surface_span(chunk_x, chunk_z);

            for (int y = span.min_y - 1; y <= span.max_y + 1; ++y) {
                candidates.push_back({IVec3(chunk_x, y, chunk_z),
                                      std::abs(y - span.center_y),
                                      horizontal_ring_distance(dx, dz),
                                      horizontal_distance_sq(dx, dz)});
                min_y = std::min(min_y, y);
                max_y = std::max(max_y, y);
            }
        }
    }

    std::sort(candidates.begin(),
              candidates.end(),
              [](const InitialChunkCandidate& a, const InitialChunkCandidate& b) {
                  if (a.vertical_rank != b.vertical_rank) {
                      return a.vertical_rank < b.vertical_rank;
                  }
                  if (a.ring_distance != b.ring_distance) {
                      return a.ring_distance < b.ring_distance;
                  }
                  if (a.horizontal_distance_sq != b.horizontal_distance_sq) {
                      return a.horizontal_distance_sq < b.horizontal_distance_sq;
                  }
                  if (a.coords.y != b.coords.y) {
                      return a.coords.y < b.coords.y;
                  }
                  if (a.coords.x != b.coords.x) {
                      return a.coords.x < b.coords.x;
                  }
                  return a.coords.z < b.coords.z;
              });

    std::vector<IVec3> initial_chunks;
    initial_chunks.reserve(candidates.size());
    for (const InitialChunkCandidate& candidate : candidates) {
        initial_chunks.push_back(candidate.coords);
    }

    // Debug: Log initial chunk loading
    const float spawn_terrain_height = GetTerrainHeightAt(center_pos.x, center_pos.z);
    LUMINUMBRA_CORE_WARN("Loading {} chunks - Spawn Y={}, Terrain Y={}, Chunk range Y={}..{}",
                         initial_chunks.size(),
                         center_pos.y,
                         spawn_terrain_height,
                         min_y * CHUNK_SIZE_Y,
                         max_y * CHUNK_SIZE_Y);

    return initial_chunks;
}

void SHIELD_WorldSystem::update(entt::registry& registry,
                                const Vec3& camera_position,
                                PhysicsSystem* physics_system,
                                bool advance_simulation) {
    // Single-anchor convenience overload — forwards to the multi-anchor path with one
    // anchor (byte-identical streaming/world_hash to the historical single-anchor code).
    update(registry, std::vector<Vec3>{camera_position}, physics_system, advance_simulation);
}

void SHIELD_WorldSystem::update(entt::registry& registry,
                                const std::vector<Vec3>& anchor_positions,
                                PhysicsSystem* physics_system,
                                bool advance_simulation) {
    LUMIN_PROFILE_ZONE_N("World streaming");
    const MeshingSnapshotPass snapshot_pass(m_last_meshing_snapshot_bytes,
                                            m_meshing_snapshot_pass_active);
    if (m_durable_read_failed)
        return;
    // runtime telemetry ( implementation note): split the 300ms+ streaming spike by sub-phase.
    m_dbg_stream = {};
    auto _dbg_prev = std::chrono::steady_clock::now();
    auto _dbg_split = [&](double& slot) {
        const auto _n = std::chrono::steady_clock::now();
        slot += std::chrono::duration<double, std::milli>(_n - _dbg_prev).count();
        _dbg_prev = _n;
    };
    //  5b: the per-frame publish hooks run in the NON-FORCE regime —
    // on the server (tick source present) a batch publishes only at its due
    // tick, so the per-tick schedule belongs exclusively to activate_due; on
    // the client (due -1) these publish when drained, exactly as before.
    publish_completed_generation_jobs(/*force=*/false);
    process_completed_meshing_jobs(/*force=*/false);
    process_completed_promotion_jobs(/*force=*/false);
    _dbg_split(m_dbg_stream.process_completed);

    // Hydro prefetch: warm the erosion-region cache around each anchor AHEAD of
    // chunk-gen on background jobs, so re-enabled hydro never bakes on the gen/main
    // critical path (the fix for the laggy-while-flying with hydro on). No-op when
    // hydro is disabled. 768 m covers the live ring (~512 m) plus a region of lead.
    for (const Vec3& anchor : anchor_positions) {
        PrefetchHydroRegions(anchor.x, anchor.z, 768.0f);
    }

    // Diagnostic backlog survives between activation passes, even after dispatched
    // batches drain. Only the next activation pass recomputes these deferrals.
    const auto deferred_generation = m_last_streaming_budget_stats.deferred_generation;
    m_last_streaming_budget_stats = {};
    m_last_streaming_budget_stats.deferred_generation = deferred_generation;
    m_last_streaming_budget_stats.update_interval_frames = STREAMING_ACTIVATION_INTERVAL_FRAMES;
    m_last_streaming_budget_stats.requested_render_radius = RENDER_DISTANCE;
    m_last_streaming_budget_stats.max_active_chunks_budget = STREAMING_MAX_ACTIVE_CHUNKS_BUDGET;
    // telemetry mirrors the publication-keyed signals the
    // scheduler now reads (not the wall-clock job counters).
    m_last_streaming_budget_stats.generation_job_active = generation_batch_outstanding();
    m_last_streaming_budget_stats.meshing_job_active = meshing_batch_outstanding();
    m_last_streaming_budget_stats.active_chunks_before = m_streaming_state.chunks.size();
    copy_streaming_state_counts(m_last_streaming_budget_stats, streaming_lifecycle_counts());
    _dbg_split(m_dbg_stream.telemetry); // runtime telemetry: hydro prefetch + lifecycle counters

    // Engine streaming stays fully asynchronous: on a camera discontinuity
    // (teleport, or a per-frame jump forced by a slow renderer driving a
    // wall-clock camera path) the throttled activation pass + async meshing
    // catch the destination near field up over the next few updates. A previous
    // engine-side SYNCHRONOUS catch-up here (ee4f378) pulled the near surface
    // band ready via EnsureSurfaceReadyNear whenever the streaming chunk jumped
    // > 2 chebyshev, but churn workloads (which jump every frame) turned that
    // into a per-frame synchronous meshing spike (chunk_churn p99 8 -> 89 ms,
    // an 11x PerfRegression). It is gone. Capture-driven scenarios that need a
    // guaranteed-renderable near field in the exact frame they screenshot call
    // EnsureSurfaceReadyNear explicitly BEFORE the capture (the API is public
    // and already used by the server boot path and the LodGround/FarLod
    // harness); gameplay teleports stream in normally.

    // Decouple the expensive chunk activation/deactivation logic from the frame rate.
    bool activation_ran_this_tick = false;
    // An update without anchors restores nothing, so the first-update restoration waits for the
    // first anchored update instead of falling back to the four-update cadence.
    const bool initial_durable_activation = m_first_update && m_durable_residency &&
                                            !m_durable_chunks.empty() && !anchor_positions.empty();
    if (!anchor_positions.empty()) {
        m_first_update = false;
    }
    m_update_tick_counter++;
    const bool interval_activation = m_update_tick_counter >= STREAMING_ACTIVATION_INTERVAL_FRAMES;
    if (initial_durable_activation || interval_activation) {
        // activation may elide itself (return false) when the residency set is provably unchanged;
        // only count it as "ran" when it actually did work, so the meshing gate stays accurate.
        // The initial pass restores only authority; generation and eviction retain updates 4, 8,
        // ...
        activation_ran_this_tick =
            update_chunk_activation(anchor_positions, physics_system, !interval_activation);
    }
    if (interval_activation) {
        m_update_tick_counter = 0;
    }
    _dbg_split(m_dbg_stream.activation); // runtime telemetry
    if (m_durable_read_failed)
        return;

    // Step 2: Update the water system using the now-current list of active chunks.
    // This MUST happen before meshing jobs are dispatched.
    if (advance_simulation && m_water_system) {
        m_water_system->update(registry, m_streaming_state.chunks);
    }
    _dbg_split(m_dbg_stream.water); // runtime telemetry

    // Step 3: Schedule meshing jobs for chunks that need it.
    struct MeshingCandidate {
        std::shared_ptr<Luminumbra::Chunk> chunk;
        int required_lod = 0;
        bool has_active_mesh = false;
        bool terrain_mesh_required = true;
        int vertical_surface_distance = 0;
        float distance_sq = 0.0f;
    };

    //  streaming elision GATE. Run the Step-2/3 meshing-candidate pass only when something
    // the pass cares about changed since it last fully drained. RUN signals are deterministic +
    // main-thread-observed (NO job-completion timing — the attempt-#1 trap): a dirty-generation
    // delta (a chunk insert/erase / synchronous rebuild bumped it), an EXACT anchor-vector change
    // (LOD keys on continuous distance, so any sub-chunk anchor motion can flip a band — no
    // threshold, no quantization), a chunk-count delta, an activation tick, or terrain
    // work that did not reach quiescence. Water invalidations have their own work set;
    // a stationary flowing world visits only those chunks, including retries until
    // publication, rather than keeping the full resident scan open every tick.
    // Step 4 (collision) retains its own dirty gate; lifecycle reads are constant-time.
    const bool anchor_changed = (anchor_positions != m_last_anchor_positions);
    const bool count_changed = (m_streaming_state.chunks.size() != m_last_chunk_count);
    const bool generation_dirty = (m_dirty_generation != m_last_serviced_generation);
    const bool full_meshing_scan = generation_dirty || anchor_changed || count_changed ||
                                   activation_ran_this_tick || !m_last_pass_drained;
    propagate_column_water_mesh_invalidations();
    const bool water_mesh_dirty = m_water_system && !m_water_system->mesh_invalidations().empty();
    if (anchor_changed)
        m_last_anchor_positions = anchor_positions;
    m_last_chunk_count = m_streaming_state.chunks.size();
    if (full_meshing_scan || water_mesh_dirty || deferred_meshing_pending()) {
        std::vector<MeshingCandidate> meshing_candidates;
        meshing_candidates.reserve(MAX_CHUNKS_TO_PROCESS_PER_FRAME * 2);
        std::vector<MeshingWorkItem> chunks_to_mesh_jobs;
        const auto required_transition_faces = [this](const Chunk& chunk, int lod_level) {
            return RequiredTransitionFaces(
                m_activation_index, chunk, lod_level, get_lod_step_for_level(lod_level));
        };

        // At most one capped scheduler prefix: map only retained descriptors,
        // then mark membership during the existing candidate scan. Old requests
        // can remain valid even after anchor motion removes them from candidates.
        std::unordered_map<ChunkID, std::size_t> deferred_indices;
        deferred_indices.reserve(m_deferred_meshing.size() - m_deferred_meshing_cursor);
        for (std::size_t index = m_deferred_meshing_cursor; index < m_deferred_meshing.size();
             ++index) {
            m_deferred_meshing[index].current_candidate = false;
            deferred_indices.emplace(m_deferred_meshing[index].chunk->get_id(), index);
        }

        // Project each anchor once per pass. Keep the common single-anchor
        // case allocation-free and defer its distance until the chunk is selected.
        const bool single_anchor = anchor_positions.size() == 1;
        const IVec3 single_chunk =
            single_anchor ? world_to_chunk_coords(anchor_positions.front()) : IVec3(0);
        std::vector<IVec3> anchor_chunks;
        if (anchor_positions.size() > 1) {
            anchor_chunks.reserve(anchor_positions.size());
            for (const auto& anchor : anchor_positions)
                anchor_chunks.push_back(world_to_chunk_coords(anchor));
        }

        bool skipped_pending_lod_recheck = false;
        const auto collect_candidate = [&](const std::shared_ptr<Chunk>& chunk_ptr) {
            const ChunkID id = chunk_ptr->get_id();
            bool needs_meshing = false;
            bool terrain_mesh_required = true;
            int required_lod = -1;
            bool water_lod_requested = false;

            ChunkState state = chunk_ptr->get_state();
            const int pending_lod = chunk_ptr->pending_lod.load(std::memory_order_acquire);
            if (pending_lod >= 0 && !full_meshing_scan) {
                return;
            }

            // LOD and queue priority use the same nearest chunk. Preserve the
            // first exact anchor position on ties for continuous LOD hysteresis.
            const auto distance_to = [&](const IVec3& anchor) {
                const IVec3 d = chunk_ptr->get_coords() - anchor;
                return static_cast<float>(horizontal_distance_sq(d.x, d.z) + d.y * d.y);
            };
            Vec3 closest_anchor = anchor_positions.empty() ? Vec3(0.0f) : anchor_positions.front();
            float distance_sq = 1e30f;
            for (std::size_t i = 0; i < anchor_chunks.size(); ++i) {
                const float distance = distance_to(anchor_chunks[i]);
                if (distance < distance_sq) {
                    distance_sq = distance;
                    closest_anchor = anchor_positions[i];
                }
            }

            if (state == Luminumbra::ChunkState::Idle && pending_lod < 0) {
                needs_meshing = true;
            } else if (state == Luminumbra::ChunkState::Ready || pending_lod >= 0) {
                Vec3 chunk_center = (Vec3(chunk_ptr->get_coords()) + 0.5f) *
                                    Vec3(CHUNK_SIZE_X, CHUNK_SIZE_Y, CHUNK_SIZE_Z);
                // pass the meshed LOD so demotions go through the
                // asymmetric hysteresis band (promote at D, demote at D + margin).
                required_lod = get_required_lod_for_chunk(chunk_ptr->get_coords(),
                                                          chunk_center,
                                                          closest_anchor,
                                                          chunk_ptr->current_lod.load());

                water_lod_requested = required_lod == 0;
                required_lod = TerrainMeshLod(*chunk_ptr, required_lod);
                if (required_lod != chunk_ptr->current_lod.load()) {
                    needs_meshing = true;
                    terrain_mesh_required = true;
                } else if (get_lod_step_for_level(required_lod) > 1 &&
                           !chunk_ptr->mesh_vertices.empty() && !chunk_ptr->mesh_indices.empty() &&
                           (required_transition_faces(*chunk_ptr, required_lod) &
                            static_cast<u8>(~chunk_ptr->applied_transition_faces.load(
                                std::memory_order_acquire))) !=
                               Luminumbra::World::MarchingCubes::kNoTransitionFaces) {
                    // A finer neighbor arrived after this coarse chunk was meshed:
                    // remesh so the now-required boundary transition skirts are
                    // baked in, closing the persistent LOD seam crack.
                    needs_meshing = true;
                    terrain_mesh_required = true;
                } else if (water_lod_requested &&
                           column_water_mesh_source(*chunk_ptr)
                               .has_water_sim.load(std::memory_order_acquire) &&
                           !chunk_ptr->water_mesh_generated.load(std::memory_order_acquire)) {
                    // Check every terrain obligation before selecting water, even
                    // when a previous water publication still owns pending_lod.
                    needs_meshing = true;
                    terrain_mesh_required = false;
                    required_lod = 0;
                }
            }

            if (!water_lod_requested && required_lod >= 0 &&
                HasAuthoritativeHeightmapOnly(*chunk_ptr) &&
                (!chunk_ptr->water_mesh_vertices.empty() ||
                 !chunk_ptr->water_mesh_indices.empty() ||
                 chunk_ptr->water_mesh_generated.load(std::memory_order_acquire) ||
                 pending_lod == 0)) {
                // Heightmap terrain can stay at LOD1 across the water boundary.
                // Publish its water departure independently of terrain LOD. A pending
                // worker owns its staging buffers until completion; supersede only
                // its water version so terrain publication remains eligible.
                ClearPublishedWaterMesh(*this, *chunk_ptr);
                ++chunk_ptr->water_mesh_version;
            }

            if (pending_lod >= 0) {
                // Retain skipped terrain obligations until publication. Healthy
                // water-only jobs must still let a full pass reach quiescence.
                skipped_pending_lod_recheck =
                    skipped_pending_lod_recheck || (needs_meshing && terrain_mesh_required);
                return;
            }

            if (needs_meshing) {
                if (m_water_system &&
                    column_water_mesh_source(*chunk_ptr)
                        .has_water_sim.load(std::memory_order_acquire) &&
                    !chunk_ptr->water_mesh_generated.load(std::memory_order_acquire)) {
                    m_water_system->retain_mesh_invalidation(id);
                }
                const Vec3 chunk_center = (Vec3(chunk_ptr->get_coords()) + 0.5f) *
                                          Vec3(CHUNK_SIZE_X, CHUNK_SIZE_Y, CHUNK_SIZE_Z);
                if (required_lod == -1) {
                    // Never-meshed chunks carry current_lod == -1, so this stays
                    // the raw band assignment; a previously meshed chunk that
                    // re-enters here keeps the same hysteresis as the Ready path.
                    required_lod = get_required_lod_for_chunk(chunk_ptr->get_coords(),
                                                              chunk_center,
                                                              closest_anchor,
                                                              chunk_ptr->current_lod.load());
                    water_lod_requested = required_lod == 0;
                }
                if (terrain_mesh_required) {
                    required_lod = TerrainMeshLod(*chunk_ptr, required_lod);
                }
                // The column-surface cache samples the same chunk positions, so
                // this replaces per-candidate fractal noise evaluations with a
                // hash lookup (terrain height is a pure function of seed/params).
                // Vertical rank is the distance OUTSIDE the column surface span
                // (0 for every chunk the isosurface passes through), so cliff
                // wall chunks drain with the same hole-fill priority as the
                // center surface chunk.
                const ColumnSurfaceSpan span =
                    column_surface_span(chunk_ptr->get_coords().x, chunk_ptr->get_coords().z);
                const int chunk_y = chunk_ptr->get_coords().y;
                const int vertical_surface_distance =
                    chunk_y > span.max_y ? chunk_y - span.max_y
                                         : (chunk_y < span.min_y ? span.min_y - chunk_y : 0);
                if (single_anchor)
                    distance_sq = distance_to(single_chunk);
                meshing_candidates.push_back({chunk_ptr,
                                              required_lod,
                                              state == Luminumbra::ChunkState::Ready &&
                                                  !chunk_ptr->mesh_vertices.empty() &&
                                                  !chunk_ptr->mesh_indices.empty(),
                                              terrain_mesh_required,
                                              vertical_surface_distance,
                                              distance_sq});
            }

            if (m_water_system && state == ChunkState::Ready && !water_lod_requested &&
                HasAuthoritativeHeightmapOnly(*chunk_ptr)) {
                // The terrain fallback can also be outside the water band.
                // Anchor changes reopen it; keep only participating water wakes.
                m_water_system->acknowledge_mesh_invalidation(id);
            }

            const auto retained = deferred_indices.find(chunk_ptr->get_id());
            if (retained != deferred_indices.end() &&
                m_deferred_meshing[retained->second].chunk == chunk_ptr) {
                auto& item = m_deferred_meshing[retained->second];
                // Refresh in the existing scan, without changing prefix ownership
                // or its due tick. Even a satisfied request still owns a remesh,
                // but must use today's LOD and neighbors rather than undo it.
                if (required_lod < 0) {
                    const Vec3 chunk_center = (Vec3(chunk_ptr->get_coords()) + 0.5f) *
                                              Vec3(CHUNK_SIZE_X, CHUNK_SIZE_Y, CHUNK_SIZE_Z);
                    required_lod = get_required_lod_for_chunk(chunk_ptr->get_coords(),
                                                              chunk_center,
                                                              closest_anchor,
                                                              chunk_ptr->current_lod.load());
                    water_lod_requested = required_lod == 0;
                }
                if (needs_meshing) {
                    item.terrain_mesh_required = terrain_mesh_required;
                }
                // A retained water descriptor still uses water LOD0 when its
                // terrain owner uses the heightmap fallback. Anchor motion out
                // of the water band turns that retained obligation into terrain.
                if (!water_lod_requested) {
                    item.terrain_mesh_required = true;
                }
                item.lod_level =
                    item.terrain_mesh_required ? TerrainMeshLod(*chunk_ptr, required_lod) : 0;
                const bool has_active_mesh = state == Luminumbra::ChunkState::Ready &&
                                             !chunk_ptr->mesh_vertices.empty() &&
                                             !chunk_ptr->mesh_indices.empty();
                item.high_priority = !has_active_mesh &&
                                     retained->second < MAX_HIGH_PRIORITY_MESHING_JOBS_PER_DISPATCH;
                item.transition_faces = required_transition_faces(*chunk_ptr, item.lod_level);
                item.current_candidate = needs_meshing;
            }
        };

        if (full_meshing_scan) {
            for (const auto& [id, chunk] : m_streaming_state.chunks) {
                (void)id;
                collect_candidate(chunk);
            }
        } else {
            // Retained requests own their metadata refresh even if their water
            // invalidation was retired. This prefix is capped at four dispatch budgets.
            for (std::size_t index = m_deferred_meshing_cursor; index < m_deferred_meshing.size();
                 ++index) {
                const auto& chunk = m_deferred_meshing[index].chunk;
                const auto resident = m_streaming_state.chunks.find(chunk->get_id());
                if (resident != m_streaming_state.chunks.end() && resident->second == chunk) {
                    collect_candidate(chunk);
                }
            }
        }
        if (m_water_system) {
            const auto& invalidations = m_water_system->mesh_invalidations();
            for (auto it = invalidations.begin(); it != invalidations.end();) {
                const ChunkID id = *it++;
                const auto resident = m_streaming_state.chunks.find(id);
                if (resident == m_streaming_state.chunks.end() ||
                    !column_water_mesh_source(*resident->second)
                         .has_water_sim.load(std::memory_order_acquire)) {
                    ClearUnavailableWaterMesh(*this, resident, m_streaming_state.chunks.end());
                    m_water_system->acknowledge_mesh_invalidation(id);
                    continue;
                }
                const auto& chunk = resident->second;
                const bool generated = chunk->water_mesh_generated.load(std::memory_order_acquire);
                const bool pending = chunk->pending_lod.load(std::memory_order_acquire) >= 0;
                const bool coarse = !pending && chunk->get_state() == ChunkState::Ready &&
                                    chunk->current_lod.load(std::memory_order_acquire) > 0 &&
                                    !(chunk->current_lod.load(std::memory_order_acquire) == 1 &&
                                      HasAuthoritativeHeightmapOnly(*chunk));
                const auto retained = deferred_indices.find(id);
                const bool already_collected =
                    full_meshing_scan || (retained != deferred_indices.end() &&
                                          m_deferred_meshing[retained->second].chunk == chunk);
                if (!already_collected && (!coarse || generated)) {
                    // Publication may satisfy water while a voxel edit still owes
                    // terrain. Check that obligation before retiring its indexed wake.
                    collect_candidate(chunk);
                }
                if (!pending && (generated || coarse)) {
                    // Disabled, absent and coarse grids return via residency/LOD
                    // changes. Pending workers retain ownership until publication.
                    m_water_system->acknowledge_mesh_invalidation(id);
                }
            }
        }

        m_last_streaming_budget_stats.meshing_candidates = meshing_candidates.size();
        std::size_t terrain_meshing_backlog = 0;
        for (const MeshingCandidate& candidate : meshing_candidates) {
            if (candidate.terrain_mesh_required) {
                ++terrain_meshing_backlog;
            }
        }
        //  5b: the meshing dispatch gate is the FIFO DEPTH BUDGET —
        // deterministic main-thread state, never job timing. Promotion
        // backpressure decoupled from meshing (its own pipeline-pending guard in
        // dispatch_meshing_jobs routes promotions; a promotion pipeline in flight
        // must not stall meshing for its whole due window).
        const bool meshing_job_active =
            m_streaming_state.meshing_batches.size() >= kMaxMeshingBatchesInFlight;
        m_last_streaming_budget_stats.meshing_job_active = meshing_job_active;
        // Scale the per-dispatch meshing batch with the standing terrain backlog:
        // deep backlogs (initial load, fast travel) dispatch larger batches so
        // more of the backlog is in flight per dispatch, while shallow
        // steady-state backlogs keep the small batches that preserve LOD/hole-fill
        // responsiveness. The batch is still the sorted-candidate prefix, so the
        // hole-fill-first ordering and per-chunk LOD selection are unchanged -
        // only how quickly the same work drains. Measured on the 20s
        // EnduranceStreamDrain scenario: max_deferred_age_frames 28 -> 12 and
        // cumulative_deferred_meshing ~15k -> ~5k versus a fixed budget.
        // residency push (owner: "parts not loaded" must resolve fast + "up the caps"
        // for the RTX 5070 Ti target): the deep-backlog cap is raised from 2x to 4x
        // and the base budget bumped, so initial-load / fast-travel backlogs drain in
        // far fewer frames (meshing runs on JobSystem workers; the main thread is
        // still bounded by the per-frame upload cap, so worst-case main-thread cost is
        // governed by uploads, not this dispatch batch size). Steady-state shallow
        // backlogs keep the base budget for LOD/hole-fill responsiveness.
        int meshing_budget = MAX_CHUNKS_TO_PROCESS_PER_FRAME;
        if (terrain_meshing_backlog > static_cast<std::size_t>(MAX_CHUNKS_TO_PROCESS_PER_FRAME)) {
            meshing_budget = static_cast<int>(std::min<std::size_t>(
                static_cast<std::size_t>(MAX_CHUNKS_TO_PROCESS_PER_FRAME) * 4u,
                terrain_meshing_backlog / 2u));
            meshing_budget = std::max(meshing_budget, MAX_CHUNKS_TO_PROCESS_PER_FRAME);
        }
        m_last_streaming_budget_stats.meshing_budget = meshing_job_active ? 0 : meshing_budget;

        if (!meshing_candidates.empty() && !meshing_job_active && !deferred_meshing_pending()) {
            std::sort(meshing_candidates.begin(),
                      meshing_candidates.end(),
                      [](const MeshingCandidate& a, const MeshingCandidate& b) {
                          if (a.has_active_mesh != b.has_active_mesh) {
                              return !a.has_active_mesh;
                          }
                          if (a.vertical_surface_distance != b.vertical_surface_distance) {
                              return a.vertical_surface_distance < b.vertical_surface_distance;
                          }
                          if (a.distance_sq != b.distance_sq) {
                              return a.distance_sq < b.distance_sq;
                          }
                          if (a.required_lod != b.required_lod) {
                              return a.required_lod < b.required_lod;
                          }
                          return a.chunk->get_id() < b.chunk->get_id();
                      });

            const std::size_t budget =
                std::min(meshing_candidates.size(),
                         static_cast<std::size_t>(m_last_streaming_budget_stats.meshing_budget));
            chunks_to_mesh_jobs.reserve(budget);
            for (std::size_t i = 0; i < budget; ++i) {
                // The sort places hole-fill candidates (no active mesh) first,
                // nearest surface band first, so the capped High prefix is
                // exactly the near-field holes.
                const bool high_priority = !meshing_candidates[i].has_active_mesh &&
                                           i < MAX_HIGH_PRIORITY_MESHING_JOBS_PER_DISPATCH;
                chunks_to_mesh_jobs.push_back(
                    {meshing_candidates[i].chunk,
                     meshing_candidates[i].required_lod,
                     meshing_candidates[i].terrain_mesh_required,
                     high_priority,
                     required_transition_faces(*meshing_candidates[i].chunk,
                                               meshing_candidates[i].required_lod)});
            }

            m_last_streaming_budget_stats.scheduled_meshing = chunks_to_mesh_jobs.size();
            m_last_streaming_budget_stats.deferred_meshing =
                meshing_candidates.size() - chunks_to_mesh_jobs.size();
        }

        if (!chunks_to_mesh_jobs.empty()) {
            m_deferred_meshing = std::move(chunks_to_mesh_jobs);
            m_deferred_meshing_cursor = 0;
            m_deferred_meshing_due_tick =
                m_current_sim_tick >= 0 ? m_current_sim_tick + kActivationPipelineLatencyTicks : -1;
        }
        if (deferred_meshing_pending() && !meshing_job_active) {
            const auto result = dispatch_deferred_meshing();
            m_last_streaming_budget_stats.scheduled_meshing = result.admitted;
            m_last_streaming_budget_stats.submitted_meshing = result.submitted_candidates;
            m_last_streaming_budget_stats.deferred_meshing =
                meshing_candidates.size() - result.submitted_candidates;
        }

        // Only terrain work, including checks skipped for pending chunks, holds
        // the full resident scan open. Water work remains
        // indexed above until publication. These checks visit only the capped batch
        // and retained dispatch prefixes, never the resident world.
        const bool terrain_batch_pending = std::any_of(
            m_streaming_state.meshing_batches.begin(),
            m_streaming_state.meshing_batches.end(),
            [](const auto& batch) {
                return std::any_of(batch.chunks.begin(), batch.chunks.end(), [](const auto& item) {
                    return item.terrain_mesh_required;
                });
            });
        const bool terrain_deferred = std::any_of(
            m_deferred_meshing.begin() + static_cast<std::ptrdiff_t>(m_deferred_meshing_cursor),
            m_deferred_meshing.end(),
            [](const MeshingWorkItem& item) { return item.terrain_mesh_required; });
        const bool quiescent = !skipped_pending_lod_recheck && terrain_meshing_backlog == 0 &&
                               !terrain_batch_pending && !terrain_deferred &&
                               !promotion_pipeline_pending() && !generation_batch_outstanding();
        m_last_pass_drained = quiescent;
        if (quiescent) {
            m_last_serviced_generation = m_dirty_generation;
        }
    } // streaming_dirty gate
    _dbg_split(
        m_dbg_stream.meshing_pass); // runtime telemetry: Step 3 meshing-candidate pass + dispatch

    // Step 4. Time-slice expensive physics collider creation on the main thread.
    // Lifecycle publication indexes eligible residents in ID order. Unordered
    // residency iteration would assign different body IDs after save/reload.
    // Remesh/LOD0 promotion and synchronous rebuilds set the flag. Keep it set while
    // eligible work hits the attempt cap or the body pool refuses creation, so later ticks retry.
    if (physics_system &&
        (m_collision_pass_dirty || !m_activation_index.collision_candidates().empty())) {
        int collision_meshes_attempted_this_frame = 0;
        bool collision_refused = false;
        const auto& candidates = m_activation_index.collision_candidates();
        std::array<Luminumbra::Chunk*, MAX_COLLISION_MESHES_PER_FRAME> batch_chunks{};
        std::array<Luminumbra::Chunk*, MAX_COLLISION_MESHES_PER_FRAME> observed_chunks{};
        std::size_t batch_count = 0;
        std::size_t observed_count = 0;
        for (auto candidate = candidates.begin();
             candidate != candidates.end() &&
             collision_meshes_attempted_this_frame < MAX_COLLISION_MESHES_PER_FRAME;) {
            const auto id = *candidate;
            ++candidate;
            ++collision_meshes_attempted_this_frame;
            const auto& chunk_ptr = m_streaming_state.chunks.at(id);
            observed_chunks[observed_count++] = chunk_ptr.get();
            if (chunk_ptr->get_state() == ChunkState::Ready && !chunk_ptr->has_collision.load()) {
                // Only create collision once the chunk is sim-available at
                // LOD0 ( : predicate centralized — collision is
                // built from the HEIGHTMAP; sim_available_lod0 is the single
                // place the availability definition lives).
                if (sim_available_lod0(*chunk_ptr)) {
                    batch_chunks[batch_count++] = chunk_ptr.get();
                }
            }
        }
        if (batch_count > 0) {
            collision_refused = !refresh_chunk_collisions_batch(
                *physics_system,
                std::span<Luminumbra::Chunk* const>(batch_chunks.data(), batch_count));
        }
        for (std::size_t i = 0; i < observed_count; ++i) {
            m_activation_index.observe_collision(*observed_chunks[i]);
        }
        // Both refused attempts and successful creations consume the frame budget.
        // Only draining the candidate index without refusals completes this pass.
        m_collision_pass_dirty = !candidates.empty() || collision_refused;
    }
    _dbg_split(m_dbg_stream.collision); // runtime telemetry

    m_last_streaming_budget_stats.active_chunks_after = m_streaming_state.chunks.size();
    const auto& lifecycle = streaming_lifecycle_counts();
    copy_streaming_state_counts(m_last_streaming_budget_stats, lifecycle);
    m_streaming_telemetry_stats.pending_lod_chunks = lifecycle.pending_lod_chunks;

    m_streaming_telemetry_stats.generation_batches = m_streaming_state.generation_batches.size();
    m_streaming_telemetry_stats.meshing_batches = m_streaming_state.meshing_batches.size();
    m_streaming_telemetry_stats.promotion_pending = promotion_pipeline_pending();
    // Pending items leave the candidate set at dispatch, even when their
    // active mesh keeps them Ready. Count them through publication, plus
    // candidates not submitted this frame (including a backpressured lane).
    // Retained requests outside this scan still own future work. The suffix is
    // bounded by the existing scheduler prefix, never by the resident world.
    const auto retained_non_candidates = static_cast<std::size_t>(std::count_if(
        m_deferred_meshing.begin() + static_cast<std::ptrdiff_t>(m_deferred_meshing_cursor),
        m_deferred_meshing.end(),
        [](const MeshingWorkItem& item) { return !item.current_candidate; }));
    const auto retained_candidates =
        m_deferred_meshing.size() - m_deferred_meshing_cursor - retained_non_candidates;
    m_unadmitted_meshing_candidates = m_last_streaming_budget_stats.meshing_candidates -
                                      m_last_streaming_budget_stats.submitted_meshing -
                                      retained_candidates;
    m_last_streaming_budget_stats.deferred_meshing =
        m_last_streaming_budget_stats.meshing_candidates -
        m_last_streaming_budget_stats.submitted_meshing + retained_non_candidates;
    const std::size_t queue_depth = pending_publication_chunks() + retained_non_candidates +
                                    m_deferred_generation_candidates +
                                    (m_last_streaming_budget_stats.meshing_candidates -
                                     m_last_streaming_budget_stats.submitted_meshing);
    ++m_streaming_telemetry_stats.frames_observed;
    m_streaming_telemetry_stats.last_queue_depth = queue_depth;
    m_streaming_telemetry_stats.peak_queue_depth =
        std::max(m_streaming_telemetry_stats.peak_queue_depth, queue_depth);
    //  record this frame's depth into the trailing ring
    // and derive the SETTLED floor (min over the last activation window). Chunk
    // activation runs only every STREAMING_ACTIVATION_INTERVAL_FRAMES frames, so
    // generation/loading arrives in periodic batches; the raw last_queue_depth
    // catches whichever phase of that cycle the snapshot frame falls in. The
    // window minimum is 0 iff the pipeline reaches empty within each cycle
    // (bounded + fully draining) and stays nonzero only for a standing backlog
    // that never empties (genuinely unbounded). Telemetry only; not hashed.
    m_recent_queue_depths[m_recent_queue_depth_cursor] = queue_depth;
    m_recent_queue_depth_cursor = (m_recent_queue_depth_cursor + 1u) % m_recent_queue_depths.size();
    if (m_recent_queue_depth_count < m_recent_queue_depths.size()) {
        ++m_recent_queue_depth_count;
    }
    std::size_t settled_queue_depth = queue_depth;
    for (std::size_t i = 0; i < m_recent_queue_depth_count; ++i) {
        settled_queue_depth = std::min(settled_queue_depth, m_recent_queue_depths[i]);
    }
    m_streaming_telemetry_stats.settled_queue_depth = settled_queue_depth;
    m_streaming_telemetry_stats.peak_meshing_candidates =
        std::max(m_streaming_telemetry_stats.peak_meshing_candidates,
                 m_last_streaming_budget_stats.meshing_candidates);
    m_streaming_telemetry_stats.cumulative_scheduled_meshing +=
        m_last_streaming_budget_stats.scheduled_meshing;
    m_streaming_telemetry_stats.cumulative_deferred_meshing +=
        m_last_streaming_budget_stats.deferred_meshing;
    if (m_last_streaming_budget_stats.meshing_candidates >
        m_last_streaming_budget_stats.scheduled_meshing) {
        ++m_deferred_backlog_age_frames;
    } else {
        m_deferred_backlog_age_frames = 0;
    }
    m_streaming_telemetry_stats.max_deferred_age_frames = std::max(
        m_streaming_telemetry_stats.max_deferred_age_frames, m_deferred_backlog_age_frames);
    // Cache publication-pending work after dispatch. Lane capacity and raw worker
    // completion do not establish that the streaming pipeline has settled.
    m_last_streaming_budget_stats.generation_job_active = generation_batch_outstanding();
    m_last_streaming_budget_stats.meshing_job_active =
        meshing_batch_outstanding() || promotion_pipeline_pending();
}

bool SHIELD_WorldSystem::update_chunk_activation(const std::vector<Vec3>& anchors,
                                                 PhysicsSystem* physics_system,
                                                 bool restorations_only) {
    if (anchors.empty() || m_durable_read_failed) {
        return false; // no anchors -> nothing to stream around (caller guarantees >= 1 in practice)
    }
    // Restorations in one pass share each verified region file.
    const Persistence::WorldSaveService::ChunkReadBatch durable_reads;
    // Per-anchor chunk coordinates (the wanted-set is the UNION of each anchor's disc;
    // eviction below keeps a chunk if it is in range of ANY anchor). One anchor ->
    // identical to the historical single-anchor path.
    std::vector<IVec3> camera_chunks;
    camera_chunks.reserve(anchors.size());
    for (const Vec3& a : anchors) {
        camera_chunks.push_back(world_to_chunk_coords(a));
    }

    //  implementation note (streaming residual): ELIDE the whole pass when the residency set is
    // provably unchanged. The wanted disc is chunk-granular and keyed only on the anchor CHUNK
    // coords, so sub-chunk camera motion never changes it. If the anchor chunks are identical to
    // last activation, no world mutation happened (dirty_generation), and the last activation
    // created NOTHING (scheduled+deferred == 0 -> every wanted chunk was already resident), then
    // re-running would enumerate the same disc (all already resident -> create 0) and evict 0
    // (anchor static). So the pass is a pure no-op and we skip its O(radius^2) enumeration + O(N)
    // eviction scan. Signals are deterministic main-thread state (NEVER job-activity timing), so
    // residency — and world_hash — are byte-identical to running it. This is the dominant per-tick
    // CPU cost while stationary at high render distance.
    if (m_activation_has_run && m_dirty_generation == m_last_activation_dirty_generation &&
        m_last_activation_pending == 0 && camera_chunks == m_last_activation_camera_chunks) {
        return false;
    }
    using GenerationCandidate = World::ActivationResidencyIndex::Candidate;

    int target_radius = streaming_radius_for_pressure(
        m_streaming_state.chunks.size(),
        m_last_streaming_budget_stats.loading_chunks,
        m_last_streaming_budget_stats.idle_chunks,
        // publication-keyed signals — the wanted radius is
        // now a pure function of main-thread events, never job-counter timing.
        generation_batch_outstanding(),
        // promotion work counts as meshing-lane pressure (it was
        // meshing-lane work before the decoupling). Byte-neutral on the
        // per-tick-quiesced server paths — both terms read false there.
        meshing_batch_outstanding() || promotion_pipeline_pending(),
        anchors.size());
    if (m_streaming_radius_cap > 0) {
        // Debug/test cap (see debug_set_streaming_radius_cap): still a pure
        // function of main-thread state, so capped runs stay deterministic.
        target_radius = std::min(target_radius, m_streaming_radius_cap);
    }

    m_last_streaming_budget_stats.target_render_radius = target_radius;
    m_last_streaming_budget_stats.generation_job_active = generation_batch_outstanding();
    int generation_budget = MAX_CHUNKS_TO_PROCESS_PER_FRAME;
    if (anchors.size() > 1u) {
        generation_budget = static_cast<int>(
            std::min<std::size_t>(static_cast<std::size_t>(MAX_CHUNKS_TO_PROCESS_PER_FRAME) * 2u,
                                  static_cast<std::size_t>(MAX_CHUNKS_TO_PROCESS_PER_FRAME) +
                                      static_cast<std::size_t>(MAX_CHUNKS_TO_PROCESS_PER_FRAME) *
                                          (anchors.size() - 1u) / 8u));
    }
    //  5b: generation dispatch backpressure = FIFO depth budget
    // (deterministic; the telemetry field above keeps outstanding semantics).
    m_last_streaming_budget_stats.generation_budget =
        m_streaming_state.generation_batches.size() >= kMaxGenerationBatchesInFlight
            ? 0
            : generation_budget;

    // Priority depends on anchor chunks, while generation LOD depends on exact
    // positions. Resolve LOD only for the dispatched prefix below, allowing
    // sub-chunk motion and residency deltas to reuse the ordered missing set.
    if (!m_activation_plan_valid || camera_chunks != m_activation_plan_camera_chunks ||
        target_radius != m_activation_plan_radius) {
        std::vector<GenerationCandidate> to_create;
        // Radius is bounded by RENDER_DISTANCE. Check the footprint arithmetic
        // before reserving; vertical spans and other anchors grow the vector normally.
        const auto diameter = static_cast<std::size_t>(target_radius) * 2u + 1u;
        if (diameter > std::numeric_limits<std::size_t>::max() / diameter)
            throw std::length_error("Activation footprint exceeds addressable storage");
        const auto footprint = diameter * diameter;
        to_create.reserve(footprint);
        //  map ChunkID -> its index in to_create (was a plain seen-set). A chunk
        // reached from multiple anchors is deduped AND its priority metrics are upgraded
        // to the CLOSEST anchor's (see add_candidate) so per-anchor near-fields are fair.
        std::unordered_map<ChunkID, std::size_t> candidate_index;
        candidate_index.reserve(footprint);

        auto add_candidate = [&](const IVec3& coords,
                                 bool surface,
                                 int ring_distance,
                                 int horizontal_dist2,
                                 int vertical_rank,
                                 bool interior_focus = false) {
            // NOTE: the active-chunk budget is no longer applied here.
            // Enforcing it during enumeration capped candidates in row-major scan
            // order, so when the wanted set exceeded the budget (mountains preset
            // with surface spans) the dropped chunks were a directional bite out
            // of one side of the disc. The budget is applied after the sort below,
            // so the trimmed candidates are always the lowest-priority (farthest
            // ring, deepest vertical rank) ones - a thin rim at the horizon edge.
            const ChunkID id = Chunk::calculate_id(coords);

            // Preserve first-enumerated surface classification and the minimum
            // priority metrics across anchors. Generation LOD is resolved only
            // for the dispatched prefix, using all contributing anchors.
            auto it = candidate_index.find(id);
            if (it != candidate_index.end()) {
                GenerationCandidate& existing = to_create[it->second];
                existing.ring_distance = std::min(existing.ring_distance, ring_distance);
                existing.horizontal_distance_sq =
                    std::min(existing.horizontal_distance_sq, horizontal_dist2);
                existing.vertical_rank = std::min(existing.vertical_rank, vertical_rank);
                existing.interior_focus = existing.interior_focus || interior_focus;
                return;
            }
            candidate_index.emplace(id, to_create.size());
            to_create.push_back(
                {coords, surface, ring_distance, horizontal_dist2, vertical_rank, interior_focus});
        };

        // UNION the wanted-set across every anchor. candidate_index (in add_candidate)
        // dedupes a chunk reached from multiple anchors and upgrades it to the CLOSEST
        // anchor's priority metrics; a chunk wanted by ANY anchor is enumerated.
        // One anchor -> the historical single-disc scan, unchanged.
        std::unordered_set<u64> surface_centres;
        std::size_t columns_per_disc = 0;
        for (std::size_t ai = 0; ai < anchors.size(); ++ai) {
            const IVec3 camera_chunk = camera_chunks[ai];
            // Surface streaming alone never requests deeper cave chunks. Once the
            // anchor leaves that band, keep a bounded full-SDF neighbourhood around
            // its actual Y. Surface travel retains its existing wanted set and order.
            const auto anchor_surface = column_surface_span(camera_chunk.x, camera_chunk.z);
            if (camera_chunk.y < anchor_surface.min_y - 1) {
                // Default caves can expose a wall over 100 m away at the client's
                // wide FOV. A two-chunk cube left those sightlines open to the sky.
                // Bound the interior to 128 m horizontally and 64 m vertically;
                // smaller requested radii retain their existing residency budget.
                const int interior_radius = std::min(target_radius, 8);
                const int interior_height = std::min(interior_radius, 4);
                for (int dz = -interior_radius; dz <= interior_radius; ++dz) {
                    for (int dx = -interior_radius; dx <= interior_radius; ++dx) {
                        for (int dy = -interior_height; dy <= interior_height; ++dy) {
                            add_candidate(camera_chunk + IVec3(dx, dy, dz),
                                          false,
                                          horizontal_ring_distance(dx, dz),
                                          horizontal_distance_sq(dx, dz),
                                          std::abs(dy),
                                          true);
                        }
                    }
                }
            }
            // Surface priority depends only on X/Z. Stacked anchors still
            // contribute their own cave cubes above and exact generation LOD
            // below, but another identical disc cannot change the wanted set.
            const auto centre =
                World::ActivationResidencyIndex::column_key(camera_chunk.x, camera_chunk.z);
            if (anchors.size() > 1 && !surface_centres.insert(centre).second)
                continue;
            for (int dz = -target_radius; dz <= target_radius; ++dz) {
                for (int dx = -target_radius; dx <= target_radius; ++dx) {
                    const int horizontal_dist2 = horizontal_distance_sq(dx, dz);
                    if (horizontal_dist2 > target_radius * target_radius) {
                        continue;
                    }

                    const int chunk_x = camera_chunk.x + dx;
                    const int chunk_z = camera_chunk.z + dz;
                    m_activation_index.note_column_scan();
                    const ColumnSurfaceSpan span = column_surface_span(chunk_x, chunk_z);
                    const int ring_distance = horizontal_ring_distance(dx, dz);

                    if (ai == 0)
                        ++columns_per_disc;
                    // Activate EVERY chunk-Y the column's isosurface passes through,
                    // at every ring. Beyond ring 12 the old code streamed exactly one
                    // chunk per column; any coarse cell whose surface lay in another
                    // chunk-Y had no owner (the coarse mesher's per-cell ownership
                    // test drops it) - a permanent horizon hole. Cliff walls between
                    // columns (>16 m steps) live in the span interior and were never
                    // streamed at any ring. Flat terrain has span size 1, so this
                    // costs nothing where the old behavior was already correct.
                    // When the full wanted set exceeds the active-chunk budget (the
                    // mountains preset at large radii), the post-sort budget
                    // truncation below trims the farthest-ring candidates - never
                    // the near field.
                    for (int y = span.min_y; y <= span.max_y; ++y) {
                        add_candidate(IVec3(chunk_x, y, chunk_z),
                                      true,
                                      ring_distance,
                                      horizontal_dist2,
                                      std::abs(y - span.center_y));
                    }

                    if (ring_distance <= STREAMING_NEAR_VERTICAL_STACK_RADIUS) {
                        add_candidate(IVec3(chunk_x, span.min_y - 1, chunk_z),
                                      false,
                                      ring_distance,
                                      horizontal_dist2,
                                      1);
                        add_candidate(IVec3(chunk_x, span.max_y + 1, chunk_z),
                                      false,
                                      ring_distance,
                                      horizontal_dist2,
                                      1);
                    } else if (ring_distance <= STREAMING_MID_VERTICAL_STACK_RADIUS) {
                        add_candidate(IVec3(chunk_x, span.min_y - 1, chunk_z),
                                      false,
                                      ring_distance,
                                      horizontal_dist2,
                                      2);
                        add_candidate(IVec3(chunk_x, span.max_y + 1, chunk_z),
                                      false,
                                      ring_distance,
                                      horizontal_dist2,
                                      2);
                    }
                }
            }
        }

        m_activation_index.replace_wanted(to_create);
        m_activation_plan_camera_chunks = camera_chunks;
        m_activation_plan_radius = target_radius;
        // Telemetry counts logical per-anchor demand, including overlapping discs.
        m_activation_plan_surface_columns = columns_per_disc * anchors.size();
        m_activation_plan_valid = true;
    }
    const auto& to_create = m_activation_index.pending();
    m_last_streaming_budget_stats.target_surface_columns = m_activation_plan_surface_columns;
    m_last_streaming_budget_stats.generation_candidates = to_create.size();
    m_last_streaming_budget_stats.surface_generation_candidates =
        m_activation_index.surface_pending();
    m_last_streaming_budget_stats.vertical_generation_candidates =
        to_create.size() - m_activation_index.surface_pending();

    // Membership must match enumeration, including cave cubes and overlapping
    // anchors. A nearby anchor outside that wanted set must not change the LOD.
    auto generation_step = [&](const IVec3& coords) {
        const auto span = column_surface_span(coords.x, coords.z);
        int step = m_lod_levels.back().step;
        const Vec3 center = (Vec3(coords) + 0.5f) * Vec3(CHUNK_SIZE_X, CHUNK_SIZE_Y, CHUNK_SIZE_Z);
        for (std::size_t ai = 0; ai < anchors.size(); ++ai) {
            const IVec3 d = coords - camera_chunks[ai];
            const int ring = horizontal_ring_distance(d.x, d.z);
            const bool in_surface = coords.y >= span.min_y && coords.y <= span.max_y;
            const bool in_stack = ring <= STREAMING_MID_VERTICAL_STACK_RADIUS &&
                                  (coords.y == span.min_y - 1 || coords.y == span.max_y + 1);
            // Check the bounded footprint before squaring: other anchors may
            // be separated by the full supported world coordinate range.
            bool wanted = ring <= target_radius &&
                          horizontal_distance_sq(d.x, d.z) <= target_radius * target_radius &&
                          (in_surface || in_stack);
            if (!wanted) {
                const auto anchor_span =
                    column_surface_span(camera_chunks[ai].x, camera_chunks[ai].z);
                const int radius = std::min(target_radius, 8);
                wanted = camera_chunks[ai].y < anchor_span.min_y - 1 && ring <= radius &&
                         std::abs(d.y) <= std::min(radius, 4);
            }
            if (wanted)
                step = std::min(step,
                                get_lod_step_for_level(
                                    get_required_lod_for_chunk(coords, center, anchors[ai])));
        }
        return step;
    };

    std::vector<ChunkGenerationRequest> generate_now;
    const auto generation_limit =
        static_cast<std::size_t>(m_last_streaming_budget_stats.generation_budget);
    generate_now.reserve(generation_limit);
    std::size_t restored = 0;
    if (generation_limit > 0) {
        const auto headroom =
            m_streaming_state.chunks.size() < STREAMING_MAX_ACTIVE_CHUNKS_BUDGET
                ? STREAMING_MAX_ACTIVE_CHUNKS_BUDGET - m_streaming_state.chunks.size()
                : 0u;
        // At most one scheduler prefix per activation; copy coordinates before
        // adoption mutates the indexed pending set. No whole-world restoration scan.
        std::vector<GenerationCandidate> prefix;
        prefix.reserve(std::min(to_create.size(), generation_limit));
        auto candidate = to_create.begin();
        for (std::size_t i = 0; i < generation_limit && candidate != to_create.end();
             ++i, ++candidate)
            prefix.push_back(*candidate);
        for (const auto& item : prefix) {
            if (restored + generate_now.size() >= headroom)
                break;
            if (m_durable_residency && restore_authoritative_chunk(item.coords)) {
                if (m_durable_read_failed)
                    return false;
                ++restored;
            } else {
                if (restorations_only)
                    continue;
                generate_now.push_back({item.coords, generation_step(item.coords)});
            }
            if (item.surface)
                ++m_last_streaming_budget_stats.surface_generation_scheduled;
            else
                ++m_last_streaming_budget_stats.vertical_generation_scheduled;
        }
    }

    m_last_streaming_budget_stats.scheduled_generation = restored + generate_now.size();
    // Restoration removes entries from the pending index during admission.
    // Use the original candidate count so each admitted chunk is charged once.
    m_last_streaming_budget_stats.deferred_generation =
        m_last_streaming_budget_stats.generation_candidates -
        m_last_streaming_budget_stats.scheduled_generation;
    m_deferred_generation_candidates = m_last_streaming_budget_stats.deferred_generation;
    if (restorations_only)
        return restored != 0;
    if (!generate_now.empty()) {
        dispatch_generation_jobs(generate_now);
        if (m_durable_read_failed)
            return false;
        for (const ChunkGenerationRequest& request : generate_now) {
            shadow_note_generation_dispatch(::Luminumbra::Chunk::calculate_id(request.coords));
        }
    }

    // 5. Unload chunks that are now out of range.
    std::set<ChunkID> to_unload;

    // Add a small buffer (hysteresis) to the render distance to prevent rapid
    // loading/unloading of chunks at the very edge of the view distance.
    const int UNLOAD_DISTANCE_XZ = target_radius + 2;
    const int UNLOAD_DISTANCE_UP = RENDER_DISTANCE_UP + 2;
    const int UNLOAD_DISTANCE_DOWN = RENDER_DISTANCE_DOWN + 2;

    const bool eviction_policy_changed =
        camera_chunks != m_last_activation_camera_chunks || target_radius != m_last_eviction_radius;
    const auto& eviction_columns = eviction_policy_changed ? m_activation_index.resident_columns()
                                                           : m_activation_index.dirty_columns();
    for (const u64 key : eviction_columns) {
        const auto column = m_activation_index.columns().find(key);
        if (column == m_activation_index.columns().end() || column->second.residents.empty())
            continue;
        m_activation_index.note_column_scan();
        for (const auto& [id, chunk_ptr] : column->second.residents) {
            const IVec3 coords = chunk_ptr->get_coords();
            // Multi-anchor range test: keep the chunk if it is in full range of ANY anchor
            // (XZ within the hysteresis disc AND vertically within that anchor's band). One
            // anchor -> identical to the historical camera-relative test.
            bool xz_in_range_any = false;
            bool vert_in_band_any = false;
            for (const IVec3& cc : camera_chunks) {
                const IVec3 d = coords - cc;
                if (std::abs(d.x) > UNLOAD_DISTANCE_XZ || std::abs(d.z) > UNLOAD_DISTANCE_XZ) {
                    continue; // outside this anchor's XZ disc
                }
                xz_in_range_any = true;
                if (d.y <= UNLOAD_DISTANCE_UP && d.y >= -UNLOAD_DISTANCE_DOWN) {
                    vert_in_band_any = true;
                    break;
                }
            }
            if (vert_in_band_any) {
                continue; // in full range of some anchor
            }
            if (!xz_in_range_any) {
                to_unload.insert(id); // XZ-far from every anchor
                continue;
            }
            // XZ in range of some anchor but vertically outside all bands -> surface-band test.

            // Vertical-unload exemption: a chunk inside its column's
            // surface span (+-1 stack margin) holds the terrain isosurface the
            // player can see, regardless of how far above/below the CAMERA it
            // sits. The old camera-relative test evicted mountain summits more
            // than 160 m above a valley camera every activation pass, then the
            // surface scan immediately re-added them - a load/unload churn loop
            // that left permanent holes on tall peaks. Only chunks vertically
            // outside their column's surface band may be evicted by the Y test;
            // the XZ test above is unchanged.
            const ColumnSurfaceSpan span = column_surface_span(coords.x, coords.z);
            const bool inside_surface_band =
                coords.y >= span.min_y - 1 && coords.y <= span.max_y + 1;
            if (!inside_surface_band) {
                to_unload.insert(id);
            }
        }
    }
    m_activation_index.clear_dirty_columns();
    m_last_eviction_radius = target_radius;

    m_parking_deferred = 0;
    m_parking_blocked_dirty = 0;
    // Chunks owned by a generation/meshing/promotion job; built lazily, once per pass, and only
    // when an authoritative eviction candidate exists.
    std::unordered_set<ChunkID> in_flight_ids;
    bool in_flight_built = false;
    const auto build_in_flight = [&]() {
        in_flight_built = true;
        for (const auto& batch : m_streaming_state.generation_batches) {
            for (const auto& c : batch.chunks) {
                if (c)
                    in_flight_ids.insert(c->get_id());
            }
        }
        for (const auto& batch : m_streaming_state.meshing_batches) {
            for (const auto& job : batch.chunks) {
                if (job.chunk)
                    in_flight_ids.insert(job.chunk->get_id());
            }
        }
        for (const auto& job : m_streaming_state.promotion_job_chunks) {
            if (job.chunk)
                in_flight_ids.insert(job.chunk->get_id());
        }
        for (const auto& job : m_streaming_state.pending_promotion_mesh) {
            if (job.chunk)
                in_flight_ids.insert(job.chunk->get_id());
        }
    };
    m_last_streaming_budget_stats.unloaded_chunks = to_unload.size();
    if (!to_unload.empty()) {
        // Release only eviction candidates, in ID order. Jolt reuses released
        // body slots in order, so resident hash-table layout cannot choose IDs.
        for (const auto id : to_unload) {
            const auto it = m_streaming_state.chunks.find(id);
            if (it == m_streaming_state.chunks.end())
                continue;
            if (m_durable_residency) {
                const auto found = m_streaming_state.chunks.find(id);
                if (found != m_streaming_state.chunks.end() && found->second &&
                    (found->second->needs_authority() ||
                     found->second->has_pending_water_retirement())) {
                    const std::shared_ptr<::Luminumbra::Chunk> chunk = found->second;
                    if (!in_flight_built) {
                        build_in_flight();
                    }
                    const Luminumbra::ChunkState st = chunk->get_state();
                    const bool quiescent =
                        (st == Luminumbra::ChunkState::Idle ||
                         st == Luminumbra::ChunkState::Ready) &&
                        chunk->pending_lod.load(std::memory_order_acquire) < 0 &&
                        !chunk->pending_generation_ready.load(std::memory_order_acquire) &&
                        !chunk->pending_mesh_ready.load(std::memory_order_acquire) &&
                        !chunk->pending_mesh_failed.load(std::memory_order_acquire) &&
                        !chunk->pending_promotion_ready.load(std::memory_order_acquire) &&
                        !chunk->pending_promotion_failed.load(std::memory_order_acquire) &&
                        in_flight_ids.find(id) == in_flight_ids.end();
                    if (!quiescent) {
                        ++m_parking_deferred;
                        m_activation_index.content_changed(chunk->get_coords());
                        continue;
                    }
                    const bool dirty =
                        chunk->is_voxel_data_dirty() || chunk->is_water_state_dirty();
                    if (!dirty && m_durable_chunks.contains(id) && m_durable_chunk_loader) {
                        if (physics_system)
                            physics_system->remove_chunk_collision(id);
                        m_activation_index.erase(*chunk);
                        invalidate_column_water_mesh(*chunk);
                        note_digest_chunk(it->second, false, false);
                        invalidate_renderable_chunks();
                        chunk->invalidate_near_terrain_snapshot();
                        m_admitted_water_columns.erase(id);
                        m_water_column_reservations.erase(id);
                        m_streaming_state.chunks.erase(it);
                        shadow_note_evicted(id);
                        continue;
                    }
                    if (dirty && m_evictions_suspended) {
                        ++m_parking_deferred;
                        m_activation_index.content_changed(chunk->get_coords());
                        continue;
                    }
                    const std::size_t bytes = chunk->estimated_sim_bytes();
                    if ((!m_parked.contains(id) && m_parked.size() >= World::kMaxParkedChunks) ||
                        (m_parked_bytes_limit > 0 &&
                         (m_parked_bytes > m_parked_bytes_limit ||
                          bytes > m_parked_bytes_limit - m_parked_bytes))) {
                        // A refused chunk is released only after a committed save makes it
                        // durable and the loader can return it. Dirty chunks need that save, and
                        // so do clean authority chunks the durable inventory does not list yet.
                        // Requesting it for both keeps the refused set draining, not waiting on
                        // autosave.
                        if (dirty || !m_durable_chunks.contains(id)) {
                            ++m_parking_blocked_dirty;
                            request_persistence_save();
                        }
                        // Stays resident. Counted as deferred so activation elision cannot hide a
                        // later dirty transition (renewed pressure request) from the next pass.
                        ++m_parking_deferred;
                        m_activation_index.content_changed(chunk->get_coords());
                        continue;
                    }
                    if (physics_system) {
                        physics_system->remove_chunk_collision(id);
                    }
                    chunk->normalize_for_park();
                    m_parked[id] = ParkedChunk{chunk, bytes, m_persistence_tick};
                    note_digest_chunk(chunk, true, true);
                    m_parked_bytes += bytes;
                    m_activation_index.erase(*chunk);
                    invalidate_column_water_mesh(*chunk);
                    note_digest_chunk(it->second, false, false);
                    invalidate_renderable_chunks();
                    m_streaming_state.chunks.erase(it);
                    shadow_note_evicted(id);
                    continue;
                }
            }
            if (physics_system)
                physics_system->remove_chunk_collision(id);
            m_activation_index.erase(*it->second);
            invalidate_column_water_mesh(*it->second);
            note_digest_chunk(it->second, false, false);
            invalidate_renderable_chunks();
            it->second->invalidate_near_terrain_snapshot();
            m_admitted_water_columns.erase(id);
            m_water_column_reservations.erase(id);
            const auto retired_coords = it->second->get_coords();
            m_streaming_state.chunks.erase(it);
            if (!m_durable_chunks.contains(id))
                invalidate_collision_samples(retired_coords);
            shadow_note_evicted(id);
        }
    }

    //  implementation note: record the elision signals for next tick. m_last_activation_pending ==
    //  0
    // next time (with a static anchor + no world mutation) means this pass made the world fully
    // resident, so the next activation can be skipped.
    m_activation_has_run = true;
    m_last_activation_camera_chunks = camera_chunks;
    m_last_activation_dirty_generation = m_dirty_generation;
    m_last_activation_pending = m_last_streaming_budget_stats.scheduled_generation +
                                m_last_streaming_budget_stats.deferred_generation +
                                m_parking_deferred;
    return true;
}

bool SHIELD_WorldSystem::EnsureCollisionReadyNear(const Vec3& world_pos,
                                                  PhysicsSystem* physics_system,
                                                  int horizontal_radius) {
    return EnsureSurfaceReadyNear(world_pos, physics_system, horizontal_radius, horizontal_radius);
}

bool SHIELD_WorldSystem::PrepareInitialWaterPresentationNear(const Vec3& world_pos,
                                                             int surface_radius,
                                                             bool initialize_capture_water,
                                                             const std::function<bool()>& admit) {
    return PresentInitialWaterNear(world_pos, surface_radius, initialize_capture_water, admit)
        .run();
}

Core::Steps SHIELD_WorldSystem::PresentInitialWaterNear(Vec3 world_pos,
                                                        int surface_radius,
                                                        bool initialize_capture_water,
                                                        std::function<bool()> admit) {
    if (!m_water_system || m_durable_read_failed ||
        !World::SurfaceRadiiSupported(surface_radius, 0)) {
        co_return false;
    }
    // Preflight the entire bounded band before publishing any mesh. Never stream here:
    // the host and client must retain the inventory established by surface admission.
    for (const float component : {world_pos.x, world_pos.y, world_pos.z}) {
        if (!std::isfinite(component) ||
            std::abs(component) >= World::kFarVolumeExactCoordinateLimitMeters - 256) {
            co_return false;
        }
    }
    const IVec3 center = world_to_chunk_coords(world_pos);
    // Fixed storage: the checked surface admission bound includes vertical margins. Owned here,
    // so that a pause cannot outlive a chunk.
    std::array<std::shared_ptr<Chunk>, World::kMaxSurfaceChunks> chunks{};
    std::size_t count = 0;
    std::size_t capacity = 0;
    for (int dz = -surface_radius; dz <= surface_radius; ++dz) {
        for (int dx = -surface_radius; dx <= surface_radius; ++dx) {
            co_yield Core::Steps::Pause{};
            const auto span = column_surface_span(center.x + dx, center.z + dz);
            if (!World::AddSurfaceColumnChunks(span.min_y, span.max_y, capacity)) {
                co_return false;
            }
            for (int y = span.min_y - 1; y <= span.max_y + 1; ++y) {
                const auto it = m_streaming_state.chunks.find(
                    Chunk::calculate_id(IVec3(center.x + dx, y, center.z + dz)));
                if (it == m_streaming_state.chunks.end() || !it->second) {
                    co_return false;
                }
                auto& chunk = *it->second;
                if (chunk.get_state() != ChunkState::Ready || chunk.pending_lod.load() >= 0 ||
                    chunk.current_lod.load() < 0 || chunk.current_lod.load() > 2) {
                    co_return false;
                }
                if (chunk.has_water_sim.load()) {
                    const int resolution = chunk.current_water_resolution.load();
                    if (resolution < 4 || resolution > 32) {
                        co_return false;
                    }
                    const auto cells =
                        static_cast<std::size_t>(resolution) * static_cast<std::size_t>(resolution);
                    if (chunk.water_level_data.size() != cells ||
                        chunk.water_depth_mm.size() != cells) {
                        co_return false;
                    }
                }
                // At most 8192 pointers, including the surface band's vertical margins.
                chunks[count++] = it->second;
            }
        }
    }
    // Prepare all grids before refreshing borders or capturing any mesh inputs.
    // Chunks are contiguous by column; retain at most one changed source per column.
    std::array<Chunk*, World::kMaxSurfaceColumns> initialized_columns{};
    std::size_t initialized_column_count = 0;
    std::array<bool, World::kMaxSurfaceChunks> initialized_chunks{};
    if (initialize_capture_water) {
        for (std::size_t index = 0; index < count; ++index) {
            auto* chunk = chunks[index].get();
            if (!chunk->has_water_sim.load()) {
                co_yield Core::Steps::Pause{};
                m_water_system->InitializeGeneratedWater(*chunk);
                initialized_chunks[index] = true;
                chunk->mark_water_state_dirty();
                const auto coords = chunk->get_coords();
                if (initialized_column_count == 0 ||
                    initialized_columns[initialized_column_count - 1]->get_coords().x != coords.x ||
                    initialized_columns[initialized_column_count - 1]->get_coords().z != coords.z) {
                    initialized_columns[initialized_column_count++] = chunk;
                }
            }
        }
    }
    // Also wake owners outside this band that previously captured an absent grid.
    // Own-column layers are presented below, without an additional self wake.
    for (std::size_t index = 0; index < initialized_column_count; ++index) {
        refresh_column_water_mesh_border(*initialized_columns[index]);
    }
    // Initializing a layer can move its column's water source, so every in-band owner of
    // that column captured stale inputs, not only the layers that were just seeded.
    for (std::size_t first = 0; first < count;) {
        const auto coords = chunks[first]->get_coords();
        std::size_t last = first;
        bool initialized = false;
        while (last < count && chunks[last]->get_coords().x == coords.x &&
               chunks[last]->get_coords().z == coords.z) {
            initialized = initialized || initialized_chunks[last];
            ++last;
        }
        for (std::size_t index = initialized ? first : last; index < last; ++index) {
            chunks[index]->water_mesh_generated.store(false, std::memory_order_release);
        }
        first = last;
    }
    // Columns without a grid are presented from their worldgen seed. Publish every seed
    // border before the first mesh, so both sides of a chunk edge read the same cells.
    for (std::size_t index = 0; index < count; ++index) {
        const auto coords = chunks[index]->get_coords();
        if (index != 0 && chunks[index - 1]->get_coords().x == coords.x &&
            chunks[index - 1]->get_coords().z == coords.z) {
            continue;
        }
        const auto key = horizontal_chunk_key(coords.x, coords.z);
        if (m_generated_water_borders.contains(key) ||
            column_water_mesh_source(*chunks[index]).has_water_sim.load()) {
            continue;
        }
        if (admit && !admit())
            co_return false;
        co_yield Core::Steps::Pause{};
        Chunk seed(coords);
        m_water_system->InitializeGeneratedWater(seed);
        m_generated_water_borders.emplace(key, capture_water_mesh_border(seed));
        refresh_column_water_mesh_border(*chunks[index]);
    }
    for (std::size_t index = 0; index < count; ++index) {
        auto* chunk = chunks[index].get();
        if (chunk->water_mesh_generated.load()) {
            continue;
        }
        if (admit && !admit())
            co_return false;
        co_yield Core::Steps::Pause{};
        // Capture inputs exactly like the asynchronous snapshot: the resident's
        // vertical ownership interval and the column's selected water source, so
        // stacked layers never each emit the column's whole surface.
        Chunk presentation(chunk->get_coords());
        const auto& water_source = column_water_mesh_source(*chunk);
        presentation.water_mesh_min_y = chunk->water_mesh_min_y;
        presentation.water_mesh_max_y = chunk->water_mesh_max_y;
        if (water_source.has_water_sim.load()) {
            presentation.current_water_resolution.store(
                water_source.current_water_resolution.load());
            presentation.water_level_data = water_source.water_level_data;
            presentation.water_depth_mm = water_source.water_depth_mm;
            presentation.has_water_sim.store(true);
        } else {
            m_water_system->InitializeGeneratedWater(presentation);
        }
        capture_water_mesh_ring(*chunk,
                                presentation.current_water_resolution.load(),
                                presentation.water_mesh_ring_level,
                                presentation.water_mesh_ring_depth_mm);
        presentation.water_mesh_inputs_captured = true;
        World::MarchingCubes::GenerateWaterMesh(*m_water_system, *this, presentation);
        if (!presentation.water_mesh_generated.load()) {
            co_return false;
        }
        // The scratch chunk is Unloaded, so the mesher did not notify. Water presence
        // selects water-only owners, so a flip must invalidate the cached view.
        const bool had_water =
            !chunk->water_mesh_vertices.empty() && !chunk->water_mesh_indices.empty();
        const bool has_water =
            !presentation.water_mesh_vertices.empty() && !presentation.water_mesh_indices.empty();
        if (had_water != has_water) {
            notify_renderable_chunks_changed();
        }
        chunk->water_mesh_vertices = std::move(presentation.water_mesh_vertices);
        chunk->water_mesh_indices = std::move(presentation.water_mesh_indices);
        chunk->water_mesh_version.fetch_add(1);
        chunk->water_mesh_generated.store(true, std::memory_order_release);
    }
    co_return true;
}

bool SHIELD_WorldSystem::EnsureSurfaceReadyNear(const Vec3& world_pos,
                                                PhysicsSystem* physics_system,
                                                int surface_radius,
                                                int collision_radius,
                                                int render_lod0_radius,
                                                const std::stop_token& stop) {
    return PrepareSurfaceNear(world_pos,
                              physics_system,
                              surface_radius,
                              collision_radius,
                              render_lod0_radius,
                              stop)
        .run();
}

Core::Steps SHIELD_WorldSystem::PrepareSurfaceNear(Vec3 world_pos,
                                                   PhysicsSystem* physics_system,
                                                   int surface_radius,
                                                   int collision_radius,
                                                   int render_lod0_radius,
                                                   std::stop_token stop) {
    const Persistence::WorldSaveService::ChunkReadBatch durable_reads;
    // Preserve the direct API's historical negative-to-zero normalization.
    const int radius = std::max(0, surface_radius);
    const int collision_range = std::max(0, collision_radius);
    const auto column_count = World::SurfaceColumnCount(static_cast<std::uint64_t>(radius));
    if (stop.stop_requested() || m_durable_read_failed)
        co_return false;
    if (!physics_system || !column_count ||
        !World::SurfaceRadiiSupported(radius, collision_range)) {
        co_return false;
    }

    const IVec3 center_chunk = world_to_chunk_coords(world_pos);
    // Preflight the exact vertical work before allocating or changing chunks.
    // At most 625 columns and 8192 chunks, including both vertical margins.
    std::array<ColumnSurfaceSpan, World::kMaxSurfaceColumns> surface_spans{};
    std::size_t surface_capacity = 0;
    std::size_t surface_index = 0;
    for (int dz = -radius; dz <= radius; ++dz) {
        for (int dx = -radius; dx <= radius; ++dx) {
            co_yield Core::Steps::Pause{};
            const auto span = column_surface_span(center_chunk.x + dx, center_chunk.z + dz);
            if (!World::AddSurfaceColumnChunks(span.min_y, span.max_y, surface_capacity))
                co_return false;
            surface_spans[surface_index++] = span;
        }
    }
    //  radius, decoupled from collision (preview fidelity implementation note).
    // render_lod0_radius < 0 (the default, every game caller) preserves the
    // historical behaviour exactly: the full-detail LOD0 ring boundary == the
    // collision radius, so the game's LOD selection — and world_hash — is
    // unchanged. A caller (the create-world preview) may opt into a LARGER
    // full-SDF render slice than its collision radius so the visible near rings
    // render caves/overhangs instead of coarse heightmap LODs, WITHOUT building
    // any extra gameplay collision (collision still gates on collision_range
    // below). Clamped to [0, radius] so it never exceeds the built surface disc.
    const int lod0_range =
        (render_lod0_radius < 0) ? collision_range : std::clamp(render_lod0_radius, 0, radius);
    struct SurfaceHorizonChunk {
        std::shared_ptr<Luminumbra::Chunk> chunk;
        IVec2 offset{0};
        int vertical_rank = 0;
        int lod = 0;
        int step = 1;
        bool requires_generation = false;
    };

    std::vector<SurfaceHorizonChunk> chunks_to_build;
    std::vector<SurfaceHorizonChunk> chunks_to_consider_for_collision;
    std::array<std::size_t, 3> lod_counts{0u, 0u, 0u};
    if (surface_capacity > chunks_to_build.max_size())
        co_return false;
    if (surface_capacity > chunks_to_consider_for_collision.max_size())
        co_return false;

    // Diagnostic breadcrumbs ( implementation note): EnsureSurfaceReadyNear blocks on
    // three unbounded job waits during the interactive "CONSTRUCTING WORLD GEOMETRY"
    // load. If one wedges (the intermittent freeze), the LAST line printed names the
    // exact phase that hung. Render-only logging; no world_hash impact. Cheap: this
    // runs at world-load/teleport, not per-frame.
    const auto _esrn_t0 = std::chrono::steady_clock::now();
    // ALL THREE unbounded waits in this function run under the
    // opt-in LUMINUMBRA_JOB_WATCHDOG named-phase reporter (previously only the
    // collision-build batch below was wrapped, so a generation/meshing wedge still
    // hung silently). Observability only — hash-neutral, OFF in determinism gates.
    const bool job_watchdog = Luminumbra::Core::JobWatchdogEnabled();
    LUMINUMBRA_CORE_INFO("EnsureSurfaceReadyNear: draining streaming jobs (near {:.0f},{:.0f})...",
                         world_pos.x,
                         world_pos.z);
    // Publish staged sim truth and drain the stage-B render meshes too, so the surface band
    // below observes fully settled chunks.
    const auto named_wait = [job_watchdog](std::string phase, const auto& wait) {
        Luminumbra::Core::WaitWithJobWatchdog(job_watchdog, std::move(phase), wait);
    };
    co_yield Core::Steps::Jobs{[this] { return !generation_jobs_active(); },
                               [&] {
                                   named_wait("EnsureSurfaceReadyNear/generation-drain",
                                              [this] { wait_for_generation_jobs(); });
                               }};
    wait_for_generation_jobs();
    LUMINUMBRA_CORE_INFO("EnsureSurfaceReadyNear: draining meshing jobs...");
    co_yield Core::Steps::Jobs{[this] { return !meshing_jobs_active(); },
                               [&] {
                                   named_wait("EnsureSurfaceReadyNear/meshing-drain",
                                              [this] { wait_for_meshing_jobs(); });
                               }};
    wait_for_meshing_jobs();
    co_await SettleStreamingJobs();
    if (stop.stop_requested())
        co_return false;

    chunks_to_build.reserve(surface_capacity);
    chunks_to_consider_for_collision.reserve(surface_capacity);

    surface_index = 0;
    for (int dz = -radius; dz <= radius; ++dz) {
        for (int dx = -radius; dx <= radius; ++dx) {
            co_yield Core::Steps::Pause{};
            const int chunk_x = center_chunk.x + dx;
            const int chunk_z = center_chunk.z + dz;
            // Full column surface span with the same +-1 stack
            // margin the fixed {-1, 0, 1} band provided on flat terrain;
            // steep columns additionally cover every chunk-Y the isosurface
            // passes through so cliff walls are meshed before world enter.
            const ColumnSurfaceSpan& span = surface_spans[surface_index++];
            const int ring_distance = std::max(std::abs(dx), std::abs(dz));
            const int lod = horizon_lod_for_ring(ring_distance, radius, lod0_range);
            const int step = get_lod_step_for_level(lod);
            lod_counts[static_cast<std::size_t>(std::clamp(lod, 0, 2))]++;

            for (int chunk_y = span.min_y - 1; chunk_y <= span.max_y + 1; ++chunk_y) {
                const IVec3 coords(chunk_x, chunk_y, chunk_z);
                const ChunkID id = Chunk::calculate_id(coords);

                auto it = m_streaming_state.chunks.find(id);
                if (it == m_streaming_state.chunks.end() && m_durable_residency &&
                    restore_authoritative_chunk(coords)) {
                    it = m_streaming_state.chunks.find(id);
                }
                if (m_durable_read_failed)
                    co_return false;
                if (it == m_streaming_state.chunks.end()) {
                    auto chunk = std::make_shared<Luminumbra::Chunk>(coords);
                    invalidate_renderable_chunks();
                    it = m_streaming_state.chunks.emplace(id, std::move(chunk)).first;
                    m_activation_index.insert(it->second);
                    invalidate_column_water_mesh(*it->second);
                    note_digest_chunk(it->second, false, true);
                }

                auto& chunk = it->second;
                SurfaceHorizonChunk surface_chunk{
                    chunk, IVec2(dx, dz), std::abs(chunk_y - span.center_y), lod, step, false};
                chunks_to_consider_for_collision.push_back(surface_chunk);
                if (chunk->get_state() != ChunkState::Ready || chunk->current_lod.load() != lod ||
                    chunk->mesh_vertices.empty() || chunk->mesh_indices.empty()) {
                    set_renderable_chunk_state(*chunk, ChunkState::Loading);
                    chunks_to_build.push_back(surface_chunk);
                }
            }
        }
    }

    std::vector<Luminumbra::Job> build_jobs;
    build_jobs.reserve(chunks_to_build.size());
    for (SurfaceHorizonChunk& build_chunk : chunks_to_build) {
        co_yield Core::Steps::Pause{};
        const auto& source = *build_chunk.chunk;
        build_chunk.requires_generation =
            (!source.sdf_data.empty() && source.sdf_data.size() != kFullSdfLattice) ||
            (build_chunk.step <= 1 ? source.sdf_data.empty()
                                   : source.sdf_data.empty() && source.heightmap_data.empty());
        const auto seed_inputs = request_water_seed_inputs(*build_chunk.chunk);
        build_jobs.emplace_back([this, build_chunk, seed_inputs]() {
            const auto worldgen_scope = acquire_worldgen_sample_scope(); //
            const auto& chunk = build_chunk.chunk;
            const bool needs_full_sdf = build_chunk.step <= 1;
            // Validation guard: a non-empty but wrong-sized full SDF (for example,
            // from a malformed or unsupported save) would reach the unit-step
            // PolygoniseTerrain, which assumes a full
            // (CHUNK_SIZE+1)^3 lattice and reads OUT OF BOUNDS -> heap corruption that can
            // clobber job-completion state and wedge the "CONSTRUCTING WORLD GEOMETRY" load.
            // Detect it and clear the buffer so it REGENERATES a correct lattice below
            // (generation is a pure function of seed/params). Hash-neutral for valid worlds:
            // a well-formed full SDF is always exactly kFullSdfLattice, so this never fires.
            {
                const bool has_malformed_sdf =
                    !chunk->sdf_data.empty() && chunk->sdf_data.size() != kFullSdfLattice;
                const bool missing_required_data =
                    needs_full_sdf ? chunk->sdf_data.empty()
                                   : (chunk->sdf_data.empty() && chunk->heightmap_data.empty());
                const bool changes_authority =
                    has_malformed_sdf ||
                    (missing_required_data &&
                     chunk->sdf_provenance() == ChunkSdfProvenance::LoadedOrEdited);
                // Fresh Loading generation is private to owner-thread publication;
                // keep those independent jobs parallel. Replacements own persistence.
                std::optional<Persistence::WorldSaveService::LiveSaveOwnership> ownership;
                if (changes_authority) {
                    ownership.emplace();
                    // Generation can throw after changing buffers; invalidate first.
                    bump_far_lod_authority_revision(chunk->get_coords());
                }
                if (has_malformed_sdf) {
                    const IVec3 cc = chunk->get_coords();
                    LUMINUMBRA_CORE_WARN(
                        "EnsureSurfaceReadyNear: chunk ({},{},{}) has malformed "
                        "SDF (size {} != {}); regenerating a full lattice before meshing",
                        cc.x,
                        cc.y,
                        cc.z,
                        chunk->sdf_data.size(),
                        kFullSdfLattice);
                    chunk->sdf_data.clear();
                }
                if (has_malformed_sdf) {
                    // A malformed non-empty lattice must not fall back to the
                    // coarse heightfield: rebuild exact SDF authority first.
                    GenerateChunkData(*chunk);
                } else if (missing_required_data) {
                    // Chunks restored from a world save arrive with voxel data
                    // already populated (possibly carrying player edits);
                    // regeneration would clobber those edits. Generation is a
                    // pure function of seed/params, so skipping it for any chunk
                    // that already has the data its step needs is also a no-op
                    // for fresh chunks that merely need a LOD rebuild. Coarse
                    // (step > 1) horizon chunks generate the surface band only
                    // the heightfield mesher and seam fallback never
                    // read interior SDF.
                    GenerateChunkData(*chunk, build_chunk.step);
                }
            }
            if (seed_inputs && seed_inputs->generation.terrain == water_seed_terrain_generation()) {
                ComputeHighWaterSeedColumn(
                    *seed_inputs, chunk->get_coords(), WaterSeedSite::MeshingJob);
            }
            set_renderable_chunk_state(*chunk, ChunkState::Meshing);
            Luminumbra::World::MarchingCubes::PolygoniseTerrain(
                *this, *chunk, 0.0f, build_chunk.step);
            chunk->applied_transition_faces.store(0, std::memory_order_release);
            ClearPublishedWaterMesh(*this, *chunk);
            chunk->current_lod.store(build_chunk.lod);
            chunk->near_terrain_snapshot.store({}, std::memory_order_release);
            chunk->mesh_version++;
            chunk->has_collision.store(false);
            set_renderable_chunk_state(*chunk, ChunkState::Ready);
        });
    }

    std::size_t completed_builds = 0;
    if (m_job_system && build_jobs.size() > 128u) {
        //  ( step 3 — the world-load hang ROOT FIX): the
        // load path never waits on one monolithic batch again. The build set
        // is dispatched in BOUNDED sub-batches; each wait is watchdog-named
        // with batch index + running progress, so (a) the worst single wait
        // is one sub-batch (not thousands of jobs), (b) a wedge is localized
        // to a 64-chunk neighbourhood with monotone progress visible in the
        // log, and (c) the load's wall time has a computable per-batch bound
        // the WorldLoadBounded gate asserts. Opt-in wedge watchdog
        // (LUMINUMBRA_JOB_WATCHDOG=1): observability only — hash-neutral, OFF
        // in determinism gates.
        constexpr std::size_t kBootBuildSubBatch = 64u;
        const std::size_t total_jobs = build_jobs.size();
        const std::size_t batch_count = (total_jobs + kBootBuildSubBatch - 1) / kBootBuildSubBatch;
        LUMINUMBRA_CORE_INFO("EnsureSurfaceReadyNear: dispatching {} surface-build jobs in {} "
                             "bounded sub-batches...",
                             total_jobs,
                             batch_count);
        std::vector<Luminumbra::Job> sub_batch;
        sub_batch.reserve(kBootBuildSubBatch);
        std::size_t begin = 0;
        while (const auto end =
                   World::NextStoppableBatchEnd(begin, total_jobs, kBootBuildSubBatch, stop)) {
            sub_batch.assign(
                std::make_move_iterator(build_jobs.begin() + static_cast<std::ptrdiff_t>(begin)),
                std::make_move_iterator(build_jobs.begin() + static_cast<std::ptrdiff_t>(*end)));
            const Luminumbra::JobHandle handle = m_job_system->dispatch_batch(sub_batch);
            const std::string phase =
                "EnsureSurfaceReadyNear/surface-build batch " +
                std::to_string(begin / kBootBuildSubBatch + 1) + "/" + std::to_string(batch_count) +
                " (" + std::to_string(begin) + "/" + std::to_string(total_jobs) +
                " built, near chunk " + std::to_string(center_chunk.x) + "," +
                std::to_string(center_chunk.y) + "," + std::to_string(center_chunk.z) + ")";
            const JobsGuard running{*m_job_system, handle};
            co_yield Core::Steps::Jobs{[&handle] { return !has_active_job(handle); },
                                       [&] {
                                           named_wait(phase, [&] { m_job_system->wait(handle); });
                                       }};
            if (m_debug_surface_build_batch_observer)
                m_debug_surface_build_batch_observer(*end, total_jobs);
            begin = *end;
            completed_builds = begin;
        }
    } else {
        for (auto& job : build_jobs) {
            co_yield Core::Steps::Pause{};
            if (stop.stop_requested())
                break;
            job();
            ++completed_builds;
        }
    }
    for (std::size_t i = 0; i < completed_builds; ++i) {
        co_yield Core::Steps::Pause{};
        if (chunks_to_build[i].requires_generation)
            publish_generated_column_span(*chunks_to_build[i].chunk);
    }
    auto cancel_incomplete = [&](std::size_t reset_end) {
        for (std::size_t i = 0; i < reset_end; ++i) {
            if (chunks_to_build[i].requires_generation)
                invalidate_collision_samples(chunks_to_build[i].chunk->get_coords());
            set_renderable_chunk_state(*chunks_to_build[i].chunk, ChunkState::Loading);
        }
        ++m_dirty_generation;
        m_collision_pass_dirty = true;
        return false;
    };
    if (stop.stop_requested())
        co_return cancel_incomplete(completed_builds);
    LUMINUMBRA_CORE_INFO(
        "EnsureSurfaceReadyNear: surface ready (took {:.0f}ms)",
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - _esrn_t0)
            .count());

    std::unordered_map<u64, const SurfaceHorizonChunk*> surface_by_xz;
    surface_by_xz.reserve(chunks_to_consider_for_collision.size());
    for (const SurfaceHorizonChunk& surface_chunk : chunks_to_consider_for_collision) {
        if (surface_chunk.vertical_rank != 0) {
            continue;
        }
        const IVec3 coords = surface_chunk.chunk->get_coords();
        surface_by_xz[horizontal_chunk_key(coords.x, coords.z)] = &surface_chunk;
    }

    for (const SurfaceHorizonChunk& surface_chunk : chunks_to_consider_for_collision) {
        // Per-cell surface ownership can split a column's coarse mesh across
        // vertically adjacent chunks, so every meshed coarse chunk needs its
        // boundary transition skirts - not just the vertical_rank==0 chunk.
        if (surface_chunk.step <= 1 || surface_chunk.chunk->mesh_vertices.empty()) {
            continue;
        }

        co_yield Core::Steps::Pause{};
        const IVec3 coords = surface_chunk.chunk->get_coords();
        auto transition_faces = Luminumbra::World::MarchingCubes::kNoTransitionFaces;
        auto add_face_if_neighbor_is_finer =
            [&](int dx, int dz, Luminumbra::World::MarchingCubes::TerrainTransitionFace face) {
                const auto neighbor_it =
                    surface_by_xz.find(horizontal_chunk_key(coords.x + dx, coords.z + dz));
                if (neighbor_it == surface_by_xz.end()) {
                    return;
                }

                const SurfaceHorizonChunk& neighbor = *neighbor_it->second;
                const bool neighbor_is_finer = neighbor.lod < surface_chunk.lod;
                const bool vertical_mixed_lod_pair =
                    neighbor.lod != surface_chunk.lod && neighbor.chunk->get_coords().y != coords.y;
                if (neighbor_is_finer || vertical_mixed_lod_pair) {
                    transition_faces |=
                        static_cast<Luminumbra::World::MarchingCubes::TerrainTransitionFaceMask>(
                            face);
                }
            };

        add_face_if_neighbor_is_finer(-1, 0, Luminumbra::World::MarchingCubes::TransitionFaceMinX);
        add_face_if_neighbor_is_finer(1, 0, Luminumbra::World::MarchingCubes::TransitionFaceMaxX);
        add_face_if_neighbor_is_finer(0, -1, Luminumbra::World::MarchingCubes::TransitionFaceMinZ);
        add_face_if_neighbor_is_finer(0, 1, Luminumbra::World::MarchingCubes::TransitionFaceMaxZ);

        if (transition_faces != Luminumbra::World::MarchingCubes::kNoTransitionFaces) {
            Luminumbra::World::MarchingCubes::AddBoundaryTransitionSkirts(
                *surface_chunk.chunk, surface_chunk.step, transition_faces);
            surface_chunk.chunk->applied_transition_faces.fetch_or(transition_faces,
                                                                   std::memory_order_acq_rel);
        }
    }

    if (stop.stop_requested())
        co_return cancel_incomplete(completed_builds);

    // All synchronous mesh and skirt writers have drained. Publish evidence on
    // the owner thread, against the exact version produced by those writers.
    for (const auto& built : chunks_to_build) {
        const auto& chunk = built.chunk;
        co_yield Core::Steps::Pause{};
        if (stop.stop_requested())
            co_return cancel_incomplete(chunks_to_build.size());
        if (built.requires_generation)
            invalidate_collision_samples(chunk->get_coords());
        const auto evidence = CaptureNearTerrainMeshEvidence(
            *this, *chunk, built.step, chunk->mesh_version.load(std::memory_order_acquire));
        std::vector<float> empty_densities;
        auto& densities = built.step == 1 ? chunk->sdf_data : empty_densities;
        chunk->near_terrain_snapshot.store(
            World::CompleteNearTerrainMeshSnapshot(*evidence, densities),
            std::memory_order_release);
    }

    if (stop.stop_requested()) {
        ++m_dirty_generation;
        m_collision_pass_dirty = true;
        co_return false;
    }

    std::vector<Luminumbra::Chunk*> collision_batch;
    collision_batch.reserve(chunks_to_consider_for_collision.size());
    for (const SurfaceHorizonChunk& surface_chunk : chunks_to_consider_for_collision) {
        const auto& chunk = surface_chunk.chunk;
        const IVec2& offset = surface_chunk.offset;
        if (surface_chunk.lod == 0 && surface_chunk.vertical_rank == 0 &&
            std::abs(offset.x) <= collision_range && std::abs(offset.y) <= collision_range &&
            !chunk->has_collision.load()) {
            collision_batch.push_back(chunk.get());
        }
    }
    std::size_t collision_count = 0;
    bool collision_refused = false;
    if (!collision_batch.empty()) {
        collision_refused = !co_await refresh_chunk_collisions(
            physics_system, collision_batch, &collision_count, stop);
        for (Luminumbra::Chunk* chunk : collision_batch) {
            m_activation_index.observe_collision(*chunk);
        }
    }

    LUMINUMBRA_CORE_INFO("Initial surface horizon ready: radius={}, surface_chunks={}, rebuilt={}, "
                         "lod0={}, lod1={}, lod2={}, collision_radius={}, collisions={}",
                         radius,
                         chunks_to_consider_for_collision.size(),
                         chunks_to_build.size(),
                         lod_counts[0],
                         lod_counts[1],
                         lod_counts[2],
                         collision_range,
                         collision_count);
    // This synchronous rebuild can mutate a settled world (carve /
    // teleport / boot) WITHOUT a chunk-count or anchor delta, so re-open the candidate-pass gate
    // explicitly.
    ++m_dirty_generation;
    //  the rebuild reset has_collision=false on its remeshed chunks (some on worker
    // threads, now joined) and synchronously collided only the in-range subset, so re-open the
    // gated collision scan to retry refusals and backfill out-of-range LOD0 chunks. Main-thread
    // store.
    m_collision_pass_dirty = true;
    co_return !collision_refused;
}

float SHIELD_WorldSystem::GetTerrainHeightAt(float world_x, float world_z) const {
    // delegates to the one shared height implementation.
    return ComputeShapedHeightSample(world_x, world_z).final_height;
}

SHIELD_WorldSystem::WaterStateHash SHIELD_WorldSystem::debug_water_state_hash() const {
    // Fold the live water-sim state across resident chunks, sorted by chunk id so the result is
    // order-independent.: FNV-1a over the FIXED-POINT int32 bits of water_depth_mm +
    // water_bed_mm (millimetres) — integers are bit-identical across compilers/CPUs so host==peer
    // holds, and the float water_level/flow arrays are now  and are NO LONGER hashed.
    std::vector<ChunkID> ids;
    ids.reserve(m_streaming_state.chunks.size());
    for (const auto& [id, c] : m_streaming_state.chunks) {
        if (c && c->has_water_sim.load(std::memory_order_acquire))
            ids.push_back(id);
    }
    std::sort(ids.begin(), ids.end());
    WaterStateHash out;
    out.water_chunks = ids.size();
    std::uint64_t h = Luminumbra::Core::kFnv1a64HistoricalBasis;
    auto mix = [&h](std::uint64_t v) {
        h ^= v;
        h *= 1099511628211ull;
    };
    for (ChunkID id : ids) {
        const auto& c = m_streaming_state.chunks.at(id);
        mix(static_cast<std::uint64_t>(id));
        for (const std::int32_t d : c->water_depth_mm)
            mix(static_cast<std::uint64_t>(static_cast<std::uint32_t>(d)));
        for (const std::int32_t b : c->water_bed_mm)
            mix(static_cast<std::uint64_t>(static_cast<std::uint32_t>(b)));
    }
    out.hash = h;
    return out;
}

bool SHIELD_WorldSystem::debug_water_mass_ok() const {
    return m_water_system ? m_water_system->dbg_mass_ok() : true;
}

int SHIELD_WorldSystem::debug_water_seam_wet_pairs() const {
    return m_water_system ? m_water_system->dbg_seam_wet_pairs() : 0;
}

std::int64_t SHIELD_WorldSystem::debug_max_water_depth_mm() const {
    std::int64_t mx = 0;
    for (const auto& [id, c] : m_streaming_state.chunks) {
        if (c && c->has_water_sim.load(std::memory_order_acquire)) {
            for (const std::int32_t d : c->water_depth_mm)
                if (d > mx)
                    mx = d;
        }
    }
    return mx;
}

// Total water VOLUME proxy (sum of depth_mm) over cells within radius_m of a world XZ point —
// the ground-truth measure of whether a region's water is actually draining (falling) or not.
std::int64_t SHIELD_WorldSystem::debug_water_volume_near(const Vec3& center, float radius_m) const {
    const float r2 = radius_m * radius_m;
    std::int64_t sum = 0;
    for (const auto& [id, c] : m_streaming_state.chunks) {
        if (!c || !c->has_water_sim.load(std::memory_order_acquire))
            continue;
        const int res = static_cast<int>(c->current_water_resolution.load());
        if (!IsBoundedWaterResolution(res) ||
            static_cast<int>(c->water_depth_mm.size()) != res * res)
            continue;
        const IVec3 cc = c->get_coords();
        const float cw_x = static_cast<float>(CHUNK_SIZE_X) / static_cast<float>(res);
        const float cw_z = static_cast<float>(CHUNK_SIZE_Z) / static_cast<float>(res);
        for (int z = 0; z < res; ++z) {
            for (int x = 0; x < res; ++x) {
                const float wx =
                    static_cast<float>(cc.x * CHUNK_SIZE_X) + (static_cast<float>(x) + 0.5f) * cw_x;
                const float wz =
                    static_cast<float>(cc.z * CHUNK_SIZE_Z) + (static_cast<float>(z) + 0.5f) * cw_z;
                const float dx = wx - center.x, dz = wz - center.z;
                if (dx * dx + dz * dz <= r2)
                    sum += c->water_depth_mm[static_cast<std::size_t>(z * res + x)];
            }
        }
    }
    return sum;
}

// Total standing water on LAND (cells whose bed sits clearly above sea level) — isolates rain-fed
// puddles/ponds from the sea, which the global max-depth probe is pinned to. Sum of depth_mm.
std::int64_t SHIELD_WorldSystem::debug_land_water_volume_mm() const {
    std::int64_t sum = 0;
    for (const auto& [id, c] : m_streaming_state.chunks) {
        if (!c || !c->has_water_sim.load(std::memory_order_acquire))
            continue;
        const std::size_t nb = c->water_bed_mm.size();
        if (c->water_depth_mm.size() != nb)
            continue;
        for (std::size_t i = 0; i < nb; ++i) {
            if (c->water_bed_mm[i] > 500)
                sum += c->water_depth_mm[i]; // bed > 0.5 m above sea => land
        }
    }
    return sum;
}

// Lowest LAND cell (bed above sea) with carvable bed terrain — the natural valley floor where
// rainfall collects. Returns its world pos (surface = bed) + bed height; false if no land chunk is
// streamed.
namespace {
bool HasCarvableTerrainAt(const SHIELD_WorldSystem& world, const Vec3& position) {
    const auto coords = SHIELD_WorldSystem::world_to_chunk_coords(position);
    if (coords.y < Chunk::kPackedMinY || coords.y > Chunk::kPackedMaxY)
        return false;
    const auto terrain = world.find_streamed_chunk(coords);
    return terrain && terrain->sdf_data.size() == (static_cast<std::size_t>(CHUNK_SIZE_X + 1) *
                                                   (CHUNK_SIZE_Y + 1) * (CHUNK_SIZE_Z + 1));
}
} // namespace

bool SHIELD_WorldSystem::debug_lowest_land_pos(Vec3& pos_out, float& bed_m_out) const {
    std::int32_t lowest = 0x7fffffff;
    bool found = false;
    for (const auto& [id, c] : m_streaming_state.chunks) {
        if (!c || !c->has_water_sim.load(std::memory_order_acquire))
            continue;
        const int res = static_cast<int>(c->current_water_resolution.load());
        if (!IsBoundedWaterResolution(res) || static_cast<int>(c->water_bed_mm.size()) != res * res)
            continue;
        const IVec3 cc = c->get_coords();
        const float cw_x = static_cast<float>(CHUNK_SIZE_X) / static_cast<float>(res);
        const float cw_z = static_cast<float>(CHUNK_SIZE_Z) / static_cast<float>(res);
        for (int z = 0; z < res; ++z)
            for (int x = 0; x < res; ++x) {
                const std::int32_t b = c->water_bed_mm[static_cast<std::size_t>(z * res + x)];
                if (b > 2000 &&
                    b < lowest) { // above sea (valley floor, not coast) and the lowest so far
                    const float wx = static_cast<float>(cc.x * CHUNK_SIZE_X) +
                                     (static_cast<float>(x) + 0.5f) * cw_x;
                    const float wz = static_cast<float>(cc.z * CHUNK_SIZE_Z) +
                                     (static_cast<float>(z) + 0.5f) * cw_z;
                    const Vec3 bed_position(wx, static_cast<float>(b) / 1000.0f, wz);
                    if (!HasCarvableTerrainAt(*this, bed_position))
                        continue;
                    lowest = b;
                    pos_out = bed_position;
                    bed_m_out = static_cast<float>(b) / 1000.0f;
                    found = true;
                }
            }
    }
    return found;
}

// Find a SHORELINE worth filming: a deep-water cell above carvable terrain that sits right
// next to genuinely DRY land (terrain well above the water surface). Returns the water cell as the
// carve start, the unit direction from the water toward the dry bank, the water surface height, and
// the bank height. Picks the tallest dry bank found (most dramatic dry->flooded contrast). False if
// no such shoreline is streamed (e.g. open sea surrounded by sea). This is what makes a convincing
// "carve the bank, water floods the dry side" shot — the naive deepest-water cell is mid-ocean.
bool SHIELD_WorldSystem::debug_find_shoreline(Vec3& water_pos_out,
                                              float& to_land_x,
                                              float& to_land_z,
                                              float& water_surf_out,
                                              float& bank_height_out) const {
    float best_bank = -1e9f;
    bool found = false;
    for (const auto& [id, c] : m_streaming_state.chunks) {
        if (!c || !c->has_water_sim.load(std::memory_order_acquire))
            continue;
        const int res = static_cast<int>(c->current_water_resolution.load());
        if (!IsBoundedWaterResolution(res) ||
            static_cast<int>(c->water_depth_mm.size()) != res * res ||
            static_cast<int>(c->water_bed_mm.size()) != res * res)
            continue;
        const IVec3 cc = c->get_coords();
        const float cw_x = static_cast<float>(CHUNK_SIZE_X) / static_cast<float>(res);
        const float cw_z = static_cast<float>(CHUNK_SIZE_Z) / static_cast<float>(res);
        for (int z = 0; z < res; ++z) {
            for (int x = 0; x < res; ++x) {
                if (c->water_depth_mm[static_cast<std::size_t>(z * res + x)] < 2500)
                    continue; // need real depth (>=2.5 m)
                const float wx =
                    static_cast<float>(cc.x * CHUNK_SIZE_X) + (static_cast<float>(x) + 0.5f) * cw_x;
                const float wz =
                    static_cast<float>(cc.z * CHUNK_SIZE_Z) + (static_cast<float>(z) + 0.5f) * cw_z;
                const float bed_height =
                    static_cast<float>(c->water_bed_mm[static_cast<std::size_t>(z * res + x)]) /
                    1000.0f;
                if (!HasCarvableTerrainAt(*this, Vec3(wx, bed_height, wz)))
                    continue;
                const float surf =
                    static_cast<float>(static_cast<std::int64_t>(
                                           c->water_bed_mm[static_cast<std::size_t>(z * res + x)]) +
                                       c->water_depth_mm[static_cast<std::size_t>(z * res + x)]) /
                    1000.0f;
                for (int a = 0; a < 8; ++a) {
                    const float ang = static_cast<float>(a) * 0.7853981634f;
                    const float ox = std::cos(ang), oz = std::sin(ang);
                    const float th = GetTerrainHeightAt(wx + ox * 8.0f, wz + oz * 8.0f);
                    const float bank = th - surf; // dry bank height above the water
                    if (bank > best_bank && bank > 2.5f) {
                        best_bank = bank;
                        water_pos_out = Vec3(wx, surf, wz);
                        to_land_x = ox;
                        to_land_z = oz;
                        water_surf_out = surf;
                        bank_height_out = bank;
                        found = true;
                    }
                }
            }
        }
    }
    return found;
}

// Render-only: force every simulated water chunk to regenerate its surface mesh next frame.
// Used by capture tooling so a draining body updates its visible surface every frame instead of
// on the coalesced WATER_MESH_DIRTY_TICK_INTERVAL cadence. Does NOT touch the hashed sim state.
void SHIELD_WorldSystem::debug_force_water_remesh() {
    for (const auto& [id, c] : m_streaming_state.chunks) {
        if (c && c->has_water_sim.load(std::memory_order_acquire)) {
            c->water_mesh_generated.store(false);
            c->water_mesh_dirty_ticks = 0;
            m_last_pass_drained = false;
        }
    }
}

// World position (surface_y = bed+depth) of the deepest wet water cell across all simulated
// chunks — used by capture tooling to anchor a camera/dig on a real river or lake. Returns the
// origin and *depth_mm_out=0 if no water is simulated.
Vec3 SHIELD_WorldSystem::debug_deepest_water_pos(std::int64_t* depth_mm_out) const {
    std::int64_t best = 0;
    Vec3 best_pos(0.0f, 0.0f, 0.0f);
    // The bed's terrain chunk must be carvable; the Y=0 water owner can carry only air.
    for (const auto& [id, c] : m_streaming_state.chunks) {
        if (!c || !c->has_water_sim.load(std::memory_order_acquire))
            continue;
        const int res = static_cast<int>(c->current_water_resolution.load());
        if (!IsBoundedWaterResolution(res) ||
            static_cast<int>(c->water_depth_mm.size()) != res * res ||
            static_cast<int>(c->water_bed_mm.size()) != res * res)
            continue;
        const IVec3 cc = c->get_coords();
        const float cw_x = static_cast<float>(CHUNK_SIZE_X) / static_cast<float>(res);
        const float cw_z = static_cast<float>(CHUNK_SIZE_Z) / static_cast<float>(res);
        for (int z = 0; z < res; ++z) {
            for (int x = 0; x < res; ++x) {
                const std::int32_t d = c->water_depth_mm[static_cast<std::size_t>(z * res + x)];
                if (d <= best)
                    continue;
                const float wx =
                    static_cast<float>(cc.x * CHUNK_SIZE_X) + (static_cast<float>(x) + 0.5f) * cw_x;
                const float wz =
                    static_cast<float>(cc.z * CHUNK_SIZE_Z) + (static_cast<float>(z) + 0.5f) * cw_z;
                const float bed_height =
                    static_cast<float>(c->water_bed_mm[static_cast<std::size_t>(z * res + x)]) /
                    1000.0f;
                if (!HasCarvableTerrainAt(*this, Vec3(wx, bed_height, wz)))
                    continue;
                best = d;
                const float surf_y =
                    static_cast<float>(static_cast<std::int64_t>(
                                           c->water_bed_mm[static_cast<std::size_t>(z * res + x)]) +
                                       d) /
                    1000.0f;
                best_pos = Vec3(wx, surf_y, wz);
            }
        }
    }
    if (depth_mm_out)
        *depth_mm_out = best;
    return best_pos;
}

//  terraform the water bed (dig/dam) — delegates to the WaterSystem.
int SHIELD_WorldSystem::EditTerrainBed(const Vec3& world_pos,
                                       std::int32_t delta_mm,
                                       float radius_m) {
    return m_water_system && !m_durable_read_failed
               ? m_water_system->EditTerrainBed(world_pos, delta_mm, radius_m)
               : 0;
}

// configure the finite-hydrology cycle (no perpetual source + rain + evaporation).
void SHIELD_WorldSystem::SetWaterHydrology(bool finite,
                                           std::int32_t rain_mm_per_tick,
                                           std::int32_t evap_mm_per_tick) {
    if (m_water_system)
        m_water_system->SetHydrology(finite, rain_mm_per_tick, evap_mm_per_tick);
}

// weather-driven per-cell rain passthrough (null = OFF).
void SHIELD_WorldSystem::SetWaterWeatherRain(const Systems::WeatherSystem* weather,
                                             std::int32_t scale_mm) {
    if (m_water_system)
        m_water_system->SetWeatherRain(weather, scale_mm);
}

// water-source diagnostics passthrough.
std::int64_t SHIELD_WorldSystem::debug_water_sources_seen() const {
    return m_water_system ? m_water_system->debug_sources_seen() : 0;
}
std::int64_t SHIELD_WorldSystem::debug_water_source_injected_mm() const {
    return m_water_system ? m_water_system->debug_source_injected_mm() : 0;
}
std::vector<IVec3> SHIELD_WorldSystem::debug_water_grid_chunk_coords(std::size_t max_count) const {
    std::vector<std::pair<ChunkID, IVec3>> found;
    for (const auto& [id, c] : m_streaming_state.chunks) {
        if (c && c->has_water_sim.load(std::memory_order_relaxed)) {
            found.emplace_back(id, c->get_coords());
        }
    }
    std::sort(
        found.begin(), found.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<IVec3> out;
    for (std::size_t i = 0; i < found.size() && i < max_count; ++i)
        out.push_back(found[i].second);
    return out;
}

// epoch passthrough (0 when no water system).
std::uint64_t SHIELD_WorldSystem::water_epoch() const {
    return m_water_system ? m_water_system->water_epoch() : 0;
}

// live water surface from the float mirror on the y=0 column chunk.
float SHIELD_WorldSystem::live_water_surface_at(float world_x, float world_z) const {
    const float terrain = GetTerrainHeightAt(world_x, world_z);
    const IVec3 cc = world_to_chunk_coords(Vec3(world_x, 0.5f, world_z));
    const std::shared_ptr<Chunk> c = find_streamed_chunk(cc);
    if (!c || !c->has_water_sim.load(std::memory_order_relaxed))
        return terrain;
    const int res = c->current_water_resolution.load(std::memory_order_relaxed);
    if (!IsBoundedWaterResolution(res) ||
        c->water_level_data.size() < static_cast<std::size_t>(res) * static_cast<std::size_t>(res))
        return terrain;
    const float lx = world_x - static_cast<float>(cc.x * CHUNK_SIZE_X);
    const float lz = world_z - static_cast<float>(cc.z * CHUNK_SIZE_Z);
    const int sx =
        std::clamp(static_cast<int>((lx / CHUNK_SIZE_X) * static_cast<float>(res)), 0, res - 1);
    const int sz =
        std::clamp(static_cast<int>((lz / CHUNK_SIZE_Z) * static_cast<float>(res)), 0, res - 1);
    return c->water_level_data[static_cast<std::size_t>(sz * res + sx)];
}

bool SHIELD_WorldSystem::debug_water_grid_at(float world_x, float world_z) const {
    // Match source injection: an integer pair plus all three float mirrors.
    // Probe the 2.5D column's y=0 chunk regardless of terrain sign.
    const IVec3 cc = world_to_chunk_coords(Vec3(world_x, 0.5f, world_z));
    const std::shared_ptr<Chunk> c = find_streamed_chunk(cc);
    if (!c || !c->has_water_sim.load(std::memory_order_relaxed))
        return false;
    const int res = c->current_water_resolution.load(std::memory_order_relaxed);
    if (!IsBoundedWaterResolution(res))
        return false;
    const auto cells = static_cast<std::size_t>(res) * static_cast<std::size_t>(res);
    return c->water_bed_mm.size() == cells && c->water_depth_mm.size() == cells &&
           c->water_level_data.size() >= cells && c->water_flow_data.size() >= cells &&
           c->water_sim_terrain_height.size() >= cells;
}

// boot-settle mode passthrough (lifts the live-play water caps during Boot only).
void SHIELD_WorldSystem::SetWaterBootSettleMode(bool on) {
    if (m_water_system)
        m_water_system->SetBootSettleMode(on);
}

bool SHIELD_WorldSystem::TryCompleteBootWaterSettle(entt::registry& registry,
                                                    const std::vector<Vec3>& anchors,
                                                    PhysicsSystem* physics_system,
                                                    std::uint64_t skipped) {
    // Test-only control, deliberately absent from configuration/session identity.
    // Only the complete value "1" forces the reference path (including a safe "0").
    const std::optional<std::string> force_full =
        Core::ReadEnvironment("LUMINUMBRA_TEST_FORCE_FULL_BOOT_WATER_SETTLE");
    if ((force_full && *force_full == "1") || skipped == 0 || skipped > 240 || !m_water_system ||
        m_durable_read_failed || anchors != m_last_anchor_positions ||
        m_dirty_generation != m_last_serviced_generation || !m_last_pass_drained ||
        m_streaming_state.chunks.size() != m_last_chunk_count ||
        (physics_system &&
         (m_collision_pass_dirty || !m_activation_index.collision_candidates().empty())) ||
        generation_batch_outstanding() || meshing_batch_outstanding() ||
        promotion_pipeline_pending() || deferred_meshing_pending() ||
        m_deferred_generation_candidates != 0 || m_unadmitted_meshing_candidates != 0 ||
        !m_water_system->mesh_invalidations().empty())
        return false;
    {
        const std::lock_guard<std::mutex> dispatch_lock(m_hydro_prefetch_dispatch_mutex);
        const std::lock_guard<std::mutex> prefetch_lock(m_hydro_prefetch_mutex);
        if (has_active_job(m_hydro_prefetch_handle) || !m_hydro_prefetch_inflight.empty() ||
            m_ground_bake_runners != 0)
            return false;
        if (m_params.hydro_enabled && m_job_system && !anchors.empty()) {
            const float cell_size = m_params.hydro_cell_size_m;
            if (!std::isfinite(cell_size))
                return false;
            if (cell_size > 0.0f) {
                const float region_size = static_cast<float>(kHydroRegionCells) * cell_size;
                if (!std::isfinite(region_size) || region_size <= 0.0f)
                    return false;
                const float reach_value = std::ceil(768.0f / region_size) + 1.0f;
                // At most 45*45 = 2025 lookups per fixed boot anchor, below the
                // smallest cache bound. Larger footprints conservatively run in full.
                if (!std::isfinite(reach_value) || reach_value > 22.0f)
                    return false;
                const auto reach = static_cast<std::int64_t>(reach_value);
                for (const auto& anchor : anchors) {
                    if (!world::ActiveRegionLedger::valid_anchor(anchor))
                        return false;
                    const auto center_x =
                        HydroFloorDiv(static_cast<std::int64_t>(std::floor(anchor.x / cell_size)),
                                      kHydroRegionCells);
                    const auto center_z =
                        HydroFloorDiv(static_cast<std::int64_t>(std::floor(anchor.z / cell_size)),
                                      kHydroRegionCells);
                    for (std::int64_t offset_z = -reach; offset_z <= reach; ++offset_z) {
                        for (std::int64_t offset_x = -reach; offset_x <= reach; ++offset_x) {
                            if (!m_hydro_cache->contains(
                                    {center_x + offset_x, center_z + offset_z}))
                                return false;
                        }
                    }
                }
                // Every future prefetch is a cache hit: no new jobs or eviction can occur.
            }
        }
    }
    if (!anchors.empty()) {
        if (!m_activation_has_run || m_last_activation_pending != 0 ||
            m_dirty_generation != m_last_activation_dirty_generation ||
            anchors.size() != m_last_activation_camera_chunks.size())
            return false;
        // At most the caller's fixed boot anchor vector; no allocation or snapshot observation.
        for (std::size_t index = 0; index < anchors.size(); ++index) {
            if (!world::ActiveRegionLedger::valid_anchor(anchors[index]) ||
                anchors[index].y < static_cast<float>(Chunk::kPackedMinY) * CHUNK_SIZE_Y ||
                anchors[index].y >= (static_cast<float>(Chunk::kPackedMaxY) + 1.0f) * CHUNK_SIZE_Y)
                return false;
            if (world_to_chunk_coords(anchors[index]) != m_last_activation_camera_chunks[index])
                return false;
        }
    }
    const auto& latest = m_last_streaming_budget_stats;
    // A barrier can publish after update's census. Require a pass with no dispatched
    // or retained work so that census, lifecycle notifications and candidates are drained.
    if (latest.generation_job_active || latest.meshing_job_active || latest.scheduled_generation ||
        latest.deferred_generation || latest.meshing_candidates || latest.scheduled_meshing ||
        latest.submitted_meshing || latest.deferred_meshing || latest.unloaded_chunks ||
        !m_streaming_telemetry_stats.quiescent())
        return false;
    // All checks precede the first write, including signed source-counter representability.
    if (!m_water_system->TryContinueSleepingBootPasses(registry, m_streaming_state.chunks, skipped))
        return false;

    const auto& counts = m_activation_index.continue_quiescent_observations(skipped);
    m_last_streaming_budget_stats = {};
    m_last_streaming_budget_stats.update_interval_frames = STREAMING_ACTIVATION_INTERVAL_FRAMES;
    m_last_streaming_budget_stats.requested_render_radius = RENDER_DISTANCE;
    m_last_streaming_budget_stats.max_active_chunks_budget = STREAMING_MAX_ACTIVE_CHUNKS_BUDGET;
    m_last_streaming_budget_stats.active_chunks_before = m_streaming_state.chunks.size();
    m_last_streaming_budget_stats.active_chunks_after = m_streaming_state.chunks.size();
    copy_streaming_state_counts(m_last_streaming_budget_stats, counts);
    m_last_meshing_snapshot_bytes = 0;
    m_streaming_telemetry_stats.frames_observed += skipped;
    m_streaming_telemetry_stats.last_queue_depth = 0;
    m_streaming_telemetry_stats.settled_queue_depth = 0;
    m_deferred_backlog_age_frames = 0;
    // The ring has exactly eight entries. At most eight writes reproduce any suffix
    // of zero-depth observations, including partial rings and cursor wraparound.
    const auto writes = std::min<std::uint64_t>(skipped, m_recent_queue_depths.size());
    for (std::uint64_t index = 0; index < writes; ++index) {
        m_recent_queue_depths[(m_recent_queue_depth_cursor + static_cast<std::size_t>(index)) %
                              m_recent_queue_depths.size()] = 0;
    }
    m_recent_queue_depth_cursor =
        (m_recent_queue_depth_cursor +
         static_cast<std::size_t>(skipped % m_recent_queue_depths.size())) %
        m_recent_queue_depths.size();
    m_recent_queue_depth_count =
        std::min(m_recent_queue_depths.size(),
                 m_recent_queue_depth_count + static_cast<std::size_t>(skipped));
    m_update_tick_counter =
        (m_update_tick_counter + static_cast<int>(skipped % STREAMING_ACTIVATION_INTERVAL_FRAMES)) %
        STREAMING_ACTIVATION_INTERVAL_FRAMES;
    return true;
}

// loaded-boot water pause passthrough (see WaterSystem::SetBootPaused).
void SHIELD_WorldSystem::SetWaterBootPaused(bool on) {
    if (m_water_system)
        m_water_system->SetBootPaused(on);
}

// session water-sim resolution passthrough (sim.water_high_res; set once pre-tick).
void SHIELD_WorldSystem::SetWaterSimResolution(int cells_per_side) {
    if (m_water_system)
        m_water_system->SetSimResolution(cells_per_side);
}

// boot-time save-migration passthrough over the loaded chunk map (see
// WaterSystem::MigrateChunksToSimResolution).
std::size_t SHIELD_WorldSystem::MigrateWaterSimResolution() {
    return m_water_system ? m_water_system->MigrateChunksToSimResolution(m_streaming_state.chunks)
                          : 0u;
}

int SHIELD_WorldSystem::debug_water_sim_resolution() const {
    return m_water_system ? m_water_system->sim_resolution() : 0;
}

std::size_t SHIELD_WorldSystem::debug_water_chunks_off_resolution() const {
    if (!m_water_system)
        return 0u;
    const int session_res = m_water_system->sim_resolution();
    std::size_t off = 0;
    for (const auto& [id, c] : m_streaming_state.chunks) {
        (void)id;
        if (c && c->has_water_sim.load(std::memory_order_relaxed) &&
            c->current_water_resolution.load(std::memory_order_relaxed) != session_res) {
            ++off;
        }
    }
    return off;
}

// rotating sim-window cursor persistence seam (see WaterSystem accessors).
std::size_t SHIELD_WorldSystem::GetWaterSimWindowCursor() const {
    return m_water_system ? m_water_system->GetSimWindowCursor() : 0u;
}
void SHIELD_WorldSystem::SetWaterSimWindowCursor(std::size_t cursor) {
    if (m_water_system)
        m_water_system->SetSimWindowCursor(cursor);
}

namespace {
std::array<std::pair<i32, i32>, 4> FarLodAffectedRegions(const IVec3& coords) {
    constexpr int span = World::kFarLodRegionSizeMeters / CHUNK_SIZE_X;
    const auto region = [](int value) {
        return value / span - (value % span < 0 ? 1 : 0);
    };
    const int home_x = region(coords.x);
    const int home_z = region(coords.z);
    const auto local_x =
        static_cast<std::int64_t>(coords.x) - static_cast<std::int64_t>(home_x) * span;
    const auto local_z =
        static_cast<std::int64_t>(coords.z) - static_cast<std::int64_t>(home_z) * span;
    const int other_x = home_x + (local_x == 0 ? -1 : (local_x == span - 1 ? 1 : 0));
    const int other_z = home_z + (local_z == 0 ? -1 : (local_z == span - 1 ? 1 : 0));
    return {{{home_x, home_z}, {other_x, home_z}, {home_x, other_z}, {other_x, other_z}}};
}

// Bound every copied resolved dependency before constructing the retained sampler. The
// aggregate payload is at most 8 MiB; counts also bound all validation work below.
bool SimulationDependenciesFit(const TerrainGenParams& params,
                               const World::BiomeTable& biomes,
                               const std::vector<World::StructureTemplatePool>& pools) {
    if (params.continental_spline.size() > 256 || params.erosion_spline.size() > 256 ||
        params.peaks_spline.size() > 256 || params.biome_table_path.size() > 32768 ||
        params.structures_data_dir.size() > 32768 || biomes.size() > 256 || pools.size() > 64)
        return false;
    std::size_t remaining = 8u * 1024u * 1024u;
    const auto charge = [&remaining](std::size_t count, std::size_t size) {
        if (count > remaining / size)
            return false;
        remaining -= count * size;
        return true;
    };
    const auto strings = [&charge](const auto& values) {
        if (values.size() > 256 || !charge(values.size(), sizeof(std::string)))
            return false;
        for (const auto& value : values)
            if (value.size() > 4096 || !charge(value.size() + 1, 1))
                return false;
        return true;
    };
    if (!charge(1, sizeof(TerrainGenParams) + sizeof(World::BiomeTable)) ||
        !charge(params.continental_spline.size() + params.erosion_spline.size() +
                    params.peaks_spline.size(),
                sizeof(std::array<float, 2>)) ||
        !charge(params.biome_table_path.size() + params.structures_data_dir.size() + 2, 1) ||
        !charge(pools.size(), sizeof(World::StructureTemplatePool)) || !strings(biomes.errors()) ||
        !strings(biomes.warnings()) || !charge(biomes.size(), sizeof(World::BiomeDefinition)))
        return false;
    for (const auto& biome : biomes.biomes())
        if (biome.name.size() > 1024 || !charge(biome.name.size() + 1, 1) ||
            biome.reverb.preset.size() > 1024 || !charge(biome.reverb.preset.size() + 1, 1) ||
            !strings(biome.vegetation.scatter))
            return false;
    std::uint64_t remaining_work = 4u * World::kMaxStructureVoxels;
    for (const auto& pool : pools) {
        if (pool.type.size() > 1024 || pool.pieces.size() > World::kMaxStructurePieces ||
            !charge(pool.type.size() + 1, 1) || !strings(pool.errors) || !strings(pool.warnings) ||
            !charge(pool.pieces.size(), sizeof(World::StructurePiece)))
            return false;
        std::size_t expanded = 0;
        for (const auto& piece : pool.pieces) {
            if (piece.name.size() > 1024 || !charge(piece.name.size() + 1, 1) ||
                piece.boxes.size() > World::kMaxStructureBoxes ||
                piece.sockets.size() > World::kMaxStructureSockets ||
                !charge(piece.boxes.size(), sizeof(World::StructureBox)) ||
                !charge(piece.sockets.size(), sizeof(World::StructureSocket)))
                return false;
            for (const auto& box : piece.boxes) {
                std::size_t volume = 1;
                for (int axis = 0; axis < 3; ++axis) {
                    if (box.size[axis] <= 0 || static_cast<std::size_t>(box.size[axis]) >
                                                   World::kMaxStructureVoxels / volume)
                        return false;
                    volume *= static_cast<std::size_t>(box.size[axis]);
                }
                if (volume > World::kMaxStructureVoxels - expanded)
                    return false;
                expanded += volume;
            }
            for (const auto& socket : piece.sockets)
                if (socket.name.size() > 1024 || !charge(socket.name.size() + 1, 1))
                    return false;
        }
        // Bound the compound site/assembly work, not merely each outer collection.
        // A full chunk may visit at most this pool's conservative padded cell rectangle.
        if (pool.spacing <= 0 || pool.footprint_radius < 0 ||
            pool.footprint_radius > World::kMaxStructureCoordinate)
            return false;
        const auto side = static_cast<std::uint64_t>(2ll * pool.footprint_radius + 17) /
                              static_cast<unsigned int>(pool.spacing) +
                          2;
        const auto per_site =
            std::max<std::size_t>(1, expanded) * (World::kMaxStructureSockets + 1);
        if (side > World::kMaxStructureSites / side || per_site > remaining_work / side / side)
            return false;
        remaining_work -= per_site * side * side;
    }
    return true;
}
} // namespace

bool SHIELD_WorldSystem::EnableSimulationTerrain(const std::filesystem::path& saved_source,
                                                 const world::SimulationTerrain::Limits& limits,
                                                 std::string& error) {
    using Terrain = world::SimulationTerrain;
    if (m_simulation_terrain ||
        !SimulationDependenciesFit(m_params, m_biome_table, m_structure_pools) ||
        limits.lattices == 0 || limits.lattices > Terrain::kMaxLattices ||
        limits.owned_bytes > Terrain::kMaxOwnedBytes) {
        error = "invalid or already selected simulation terrain";
        return false;
    }
    wait_for_streaming_jobs();
    const auto scope = acquire_worldgen_sample_scope();
    try {
        auto candidate = std::make_unique<Persistence::SimulationTerrainSource>(limits);
        if (!candidate->reader.admit(saved_source, candidate->reads, error))
            return false;
        // Copy already resolved content, including rejected/fallback decisions. Never reload
        // biome or structure paths for this sampler, even when no preset snapshot was supplied.
        candidate->sampler.reset(new SHIELD_WorldSystem(*this, WaterSeedSamplerTag{}));
        candidate->sampler->m_params.worldgen_dependencies.reset();
        candidate->sampler->m_biome_table = m_biome_table;
        candidate->sampler->m_biomes_enabled = m_biomes_enabled;
        candidate->sampler->m_structure_pools = m_structure_pools;
        candidate->sampler->m_structures_enabled = m_structures_enabled;
        m_simulation_terrain = std::move(candidate);
        return true;
    } catch (const std::bad_alloc&) {
        error = "simulation terrain allocation limit";
        return false;
    }
}

const world::SimulationTerrain* SHIELD_WorldSystem::simulation_terrain() const {
    return m_simulation_terrain ? &m_simulation_terrain->terrain : nullptr;
}

SHIELD_WorldSystem::SimulationTerrainWork SHIELD_WorldSystem::simulation_terrain_work() const {
    return m_simulation_terrain ? m_simulation_terrain->work : SimulationTerrainWork{};
}

world::SimulationTerrain::Admission
SHIELD_WorldSystem::AdmitSimulationTerrain(std::span<const world::SimulationTerrain::Key> keys) {
    using Terrain = world::SimulationTerrain;
    using Admission = Terrain::Admission;
    if (!m_simulation_terrain || keys.empty())
        return Admission::Unavailable;
    if (keys.size() > Terrain::kMaxBatch)
        return Admission::WorkLimit;
    for (std::size_t i = 0; i < keys.size(); ++i) {
        const auto key = keys[i];
        if (key.x < -2000 || key.x > 2000 || key.y < -2000 || key.y > 2000 || key.z < -2000 ||
            key.z > 2000)
            return Admission::Unavailable;
        for (std::size_t j = 0; j < i; ++j)
            if (keys[j] == key)
                return Admission::Unavailable;
    }
    auto& source = *m_simulation_terrain;
    if (std::all_of(keys.begin(), keys.end(), [&source](const auto key) {
            return source.terrain.contains(key);
        }))
        return Admission::Accepted;
    try {
        // At most 128 full lattices (2.4 MiB) of temporary sample storage. The bounded
        // reader releases each window before reading the next; no world-sized snapshots.
        std::vector<std::array<float, Terrain::kLatticeSamples>> samples;
        samples.reserve(keys.size());
        std::array<Terrain::Lattice, Terrain::kMaxBatch> staged{};
        std::size_t count = 0;
        for (const auto key : keys) {
            if (source.terrain.contains(key))
                continue;
            ++source.work.source_windows;
            const auto result = source.reader.read({key.x, key.x, key.z, key.z}, source.reads);
            if (result.membership ==
                Persistence::WorldSaveService::AuthorityMembership::Unavailable)
                return Admission::Unavailable;
            const IVec3 coords(key.x, key.y, key.z);
            const auto found =
                std::find_if(result.chunks.begin(),
                             result.chunks.end(),
                             [coords](const auto& chunk) { return chunk->get_coords() == coords; });
            samples.emplace_back();
            auto& lattice = samples.back();
            if (found != result.chunks.end()) {
                if ((*found)->sdf_data.size() != Terrain::kLatticeSamples)
                    return Admission::Unavailable;
                std::copy((*found)->sdf_data.begin(), (*found)->sdf_data.end(), lattice.begin());
            } else {
                // A complete, current committed window proved the identity absent. Partial,
                // stale and corrupt records refuse above; resident/far data never supplies truth.
                Chunk generated(coords);
                ++source.work.generated_lattices;
                source.sampler->GenerateChunkData(generated, 1);
                if (generated.sdf_data.size() != Terrain::kLatticeSamples)
                    return Admission::Unavailable;
                std::copy(generated.sdf_data.begin(), generated.sdf_data.end(), lattice.begin());
            }
            staged[count++] = {key, lattice};
        }
        return count == 0 ? Admission::Accepted
                          : source.terrain.admit(std::span(staged.data(), count));
    } catch (const std::bad_alloc&) {
        return Admission::WorkLimit;
    }
}

world::SimulationTerrain::Admission SHIELD_WorldSystem::PublishTerrainVoxelEdits(
    std::span<const TerrainVoxelReplacement> replacements) {
    using Terrain = world::SimulationTerrain;
    using Admission = Terrain::Admission;
    if (replacements.empty())
        return Admission::Unavailable;
    if (replacements.size() > Terrain::kMaxBatch)
        return Admission::WorkLimit;
    std::array<Terrain::Lattice, Terrain::kMaxBatch> lattices{};
    // Material staging is bounded by 128*4913 bytes; no allocations after canonical admission.
    std::array<std::vector<u8>, Terrain::kMaxBatch> materials;
    std::array<std::vector<float>, Terrain::kMaxBatch> samples;
    try {
        for (std::size_t i = 0; i < replacements.size(); ++i) {
            const auto& replacement = replacements[i];
            const auto& chunk = replacement.chunk;
            if (!chunk || find_streamed_chunk(chunk->get_coords()) != chunk ||
                chunk->sdf_data.size() != Terrain::kLatticeSamples ||
                replacement.samples.size() != Terrain::kLatticeSamples ||
                (!replacement.materials.empty() &&
                 replacement.materials.size() != Terrain::kLatticeSamples) ||
                !std::all_of(replacement.samples.begin(),
                             replacement.samples.end(),
                             [](float value) { return std::isfinite(value); }))
                return Admission::Unavailable;
            const auto coords = chunk->get_coords();
            samples[i].assign(replacement.samples.begin(), replacement.samples.end());
            lattices[i] = {{coords.x, coords.y, coords.z}, samples[i]};
            for (std::size_t j = 0; j < i; ++j)
                if (lattices[j].key == lattices[i].key)
                    return Admission::Unavailable;
            if (m_simulation_terrain &&
                !m_simulation_terrain->terrain.matches(lattices[i].key, chunk->sdf_data))
                return Admission::Unavailable;
            materials[i].assign(replacement.materials.begin(), replacement.materials.end());
        }
    } catch (const std::bad_alloc&) {
        return Admission::WorkLimit;
    }
    const Persistence::WorldSaveService::LiveSaveOwnership ownership;
    // At most 512 region nodes. Allocate missing notification metadata privately so
    // allocation refusal cannot follow canonical/live publication or bump a revision.
    std::map<std::pair<i32, i32>, u64> regions;
    try {
        const std::lock_guard lock(m_far_lod_region_revision_mutex);
        for (const auto& replacement : replacements)
            for (const auto& region : FarLodAffectedRegions(replacement.chunk->get_coords()))
                if (!m_far_lod_region_revisions.contains(region))
                    regions.try_emplace(region, 0);
    } catch (const std::bad_alloc&) {
        return Admission::WorkLimit;
    }
    if (m_simulation_terrain) {
        const auto admission =
            m_simulation_terrain->terrain.admit(std::span(lattices.data(), replacements.size()));
        if (admission != Admission::Accepted)
            return admission;
    }
    {
        const std::lock_guard lock(m_far_lod_region_revision_mutex);
        m_far_lod_region_revisions.merge(regions);
    }
    // Each lattice receives the side effects of one single-chunk edit: the per-column
    // changed-sample mask the collision cache revisits (bounded by 128 * 289 bytes), the
    // collision edit revision and a terrain-changing far authority revision.
    constexpr std::size_t kSideX = CHUNK_SIZE_X + 1;
    constexpr std::size_t kSideY = CHUNK_SIZE_Y + 1;
    std::array<std::array<bool, kCollisionSamples>, Terrain::kMaxBatch> changed_samples{};
    for (std::size_t i = 0; i < replacements.size(); ++i) {
        auto& chunk = *replacements[i].chunk;
        for (std::size_t index = 0; index < samples[i].size(); ++index)
            if (chunk.sdf_data[index] != samples[i][index])
                changed_samples[i][(index / (kSideX * kSideY)) * kSideX + index % kSideX] = true;
        std::copy(samples[i].begin(), samples[i].end(), chunk.sdf_data.begin());
        chunk.material_data.swap(materials[i]);
        chunk.mark_voxel_data_dirty();
        chunk.current_lod.store(-1, std::memory_order_release);
    }
    for (std::size_t i = 0; i < replacements.size(); ++i) {
        const auto coords = replacements[i].chunk->get_coords();
        ++m_collision_edit_revision;
        invalidate_collision_samples(coords, changed_samples[i]);
        bump_far_lod_authority_revision(coords, true);
    }
    return Admission::Accepted;
}

bool SHIELD_WorldSystem::PrepareTerrainVoxelEdit(const Vec3& world_pos, float radius_m) {
    const Persistence::WorldSaveService::ChunkReadBatch durable_reads;
    if (!std::isfinite(radius_m) || radius_m <= 0.0f || radius_m > 16.0f ||
        !std::isfinite(world_pos.x) || !std::isfinite(world_pos.y) || !std::isfinite(world_pos.z) ||
        std::abs(world_pos.x) > 32000.0f || std::abs(world_pos.y) > 32000.0f ||
        std::abs(world_pos.z) > 32000.0f)
        return false;

    if (m_durable_read_failed)
        return false;
    wait_for_streaming_jobs();
    if (promotion_pipeline_pending())
        return false;
    // Include the preceding shared lattice, matching EditTerrainVoxel.
    const IVec3 lo = world_to_chunk_coords(world_pos - Vec3(radius_m + 1.0f));
    const IVec3 hi = world_to_chunk_coords(world_pos + Vec3(radius_m));
    // Resolve every saved member before generating any procedural replacement.
    // The validated footprint, including shared lattices, is at most 64 chunks.
    if (m_durable_residency) {
        for (int cz = lo.z; cz <= hi.z; ++cz)
            for (int cy = lo.y; cy <= hi.y; ++cy)
                for (int cx = lo.x; cx <= hi.x; ++cx) {
                    restore_authoritative_chunk(IVec3(cx, cy, cz));
                    if (m_durable_read_failed)
                        return false;
                }
    }
    const auto worldgen_scope = acquire_worldgen_sample_scope();
    // The validated bounds above cover at most 64 chunks of 17^3 samples.
    // Generate synchronously before editing; never replace saved/edited SDFs.
    for (int cz = lo.z; cz <= hi.z; ++cz)
        for (int cy = lo.y; cy <= hi.y; ++cy)
            for (int cx = lo.x; cx <= hi.x; ++cx) {
                const IVec3 coords(cx, cy, cz);
                const ChunkID id = Chunk::calculate_id(coords);
                auto iterator = m_streaming_state.chunks.find(id);
                if (iterator == m_streaming_state.chunks.end()) {
                    invalidate_renderable_chunks();
                    iterator = m_streaming_state.chunks
                                   .emplace(id, std::make_shared<Luminumbra::Chunk>(coords))
                                   .first;
                    m_activation_index.insert(iterator->second);
                    invalidate_column_water_mesh(*iterator->second);
                    note_digest_chunk(iterator->second, false, true);
                    ++m_dirty_generation;
                }
                auto& chunk = iterator->second;
                if (!chunk)
                    return false;
                if (chunk->sdf_data.empty()) {
                    const Persistence::WorldSaveService::LiveSaveOwnership ownership;
                    bump_far_lod_authority_revision(chunk->get_coords());
                    GenerateChunkData(*chunk, 1);
                    publish_generated_column_span(*chunk);
                    ++m_dirty_generation;
                    invalidate_collision_samples(chunk->get_coords());
                    chunk->current_lod.store(-1, std::memory_order_release);
                    set_renderable_chunk_state(*chunk, ChunkState::Idle);
                }
                if (chunk->sdf_data.size() != kFullSdfLattice)
                    return false;
            }
    return true;
}

// PLAYER-FACING terraform: carve/fill the VOXEL terrain in-world,
// then couple the water to the new bed. Edits the signed density field (sdf_data) of
// every streamed chunk the sphere overlaps. Positive density is air (same convention
// as CarveSphereIntoChunk / MarchingCubes), so a DIG raises each in-range sample to at
// least (radius - distance) [carve to air] and a FILL lowers it to at most -(radius -
// distance) [pack solid]. Boundary (+1) samples are edited identically in every chunk
// that shares them — the world-space sample math is position-only — so a carve spanning
// a chunk seam stays watertight after remesh. Each touched chunk is marked voxel-dirty +
// LOD-invalidated so the existing surface-rebuild path remeshes it (generation is skipped
// for chunks that already carry sdf data, so the edit survives), then EnsureSurfaceReadyNear
// rebuilds the mesh + collider band and the water bed is resampled (dig drains, fill dams).
// Deterministic: the edit is a pure function of (world_pos, radius_m, fill); sdf_data is
// hashed + persisted directly (WorldPersistenceRoundtrip), and sqrt is IEEE-754
// correctly-rounded — the same determinism contract the green persistence carve relies on.
// Returns the number of chunks actually modified.
void SHIELD_WorldSystem::RefreshEditedTerrainCollisions(const Vec3& world_pos,
                                                        float radius_m,
                                                        const IVec3& lo,
                                                        const IVec3& hi,
                                                        PhysicsSystem* physics_system) {
    if (!physics_system)
        return;
    if (!physics_system->simulation_collisions_enabled()) {
        // A fill can live entirely above the original surface slab. Refresh
        // that slab's body even when its render mesh needed no rebuild.
        for (int cz = lo.z; cz <= hi.z; ++cz) {
            for (int cx = lo.x; cx <= hi.x; ++cx) {
                const auto span = column_surface_span(cx, cz);
                const auto owner = find_streamed_chunk({cx, span.center_y, cz});
                if (owner) {
                    (void)replace_chunk_collision(*physics_system, *owner);
                    m_activation_index.observe_collision(*owner);
                }
            }
        }
    } else {
        // Keep the brush queryable even in an anchor-only host. Preparation
        // retains every participating owner and replaces only changed shapes.
        (void)physics_system->refresh_simulation_collisions(world_pos);
    }
    physics_system->wake_terrain_bodies(world_pos, radius_m);
}

int SHIELD_WorldSystem::EditCanonicalTerrainVoxel(const Vec3& world_pos,
                                                  float radius_m,
                                                  bool fill,
                                                  PhysicsSystem* physics_system) {
    if (m_durable_read_failed || !std::isfinite(radius_m) || radius_m <= 0 || radius_m > 16 ||
        !std::isfinite(world_pos.x) || !std::isfinite(world_pos.y) || !std::isfinite(world_pos.z) ||
        std::abs(world_pos.x) > 32000 || std::abs(world_pos.y) > 32000 ||
        std::abs(world_pos.z) > 32000)
        return 0;
    const int rings = static_cast<int>(radius_m / static_cast<float>(CHUNK_SIZE_X)) + 2;
    const auto center = world_to_chunk_coords(world_pos);
    std::size_t remesh_chunks = 0;
    for (int dz = -rings; dz <= rings; ++dz)
        for (int dx = -rings; dx <= rings; ++dx) {
            const auto span = column_surface_span(center.x + dx, center.z + dz);
            if (!World::AddSurfaceColumnChunks(span.min_y, span.max_y, remesh_chunks))
                return 0;
        }
    // The synchronous remesh may restore durable neighbours. Validate that bounded band
    // before publishing any edit, using the same committed batch as the historical path.
    const Persistence::WorldSaveService::ChunkReadBatch durable_reads;
    if (m_durable_residency)
        for (int dz = -rings; dz <= rings; ++dz)
            for (int dx = -rings; dx <= rings; ++dx) {
                const auto span = column_surface_span(center.x + dx, center.z + dz);
                for (int cy = span.min_y - 1; cy <= span.max_y + 1; ++cy) {
                    const IVec3 coords(center.x + dx, cy, center.z + dz);
                    if (!find_streamed_chunk(coords))
                        restore_authoritative_chunk(coords);
                    if (m_durable_read_failed)
                        return 0;
                }
            }
    const Vec3 minimum = world_pos - Vec3(radius_m);
    auto lo = world_to_chunk_coords(minimum);
    // Exact minimum faces also own the shared node on their negative-side neighbour.
    // With radius <=16 this expands to at most 4^3=64 lattices, including edges/corners.
    for (int axis = 0; axis < 3; ++axis)
        if (minimum[axis] == static_cast<float>(lo[axis] * CHUNK_SIZE_X))
            --lo[axis];
    const auto hi = world_to_chunk_coords(world_pos + Vec3(radius_m));
    constexpr int size_x = CHUNK_SIZE_X + 1;
    constexpr int size_y = CHUNK_SIZE_Y + 1;
    constexpr int size_z = CHUNK_SIZE_Z + 1;
    constexpr auto expected = world::SimulationTerrain::kLatticeSamples;
    struct StagedEdit {
        std::shared_ptr<Chunk> chunk;
        std::vector<float> samples;
        std::vector<u8> materials;
        bool changed = false;
    };
    // Only the selected service stages edits: at most 64 lattices and material channels.
    std::vector<StagedEdit> staged;
    {
        try {
            staged.reserve(64);
            for (int cz = lo.z; cz <= hi.z; ++cz)
                for (int cy = lo.y; cy <= hi.y; ++cy)
                    for (int cx = lo.x; cx <= hi.x; ++cx) {
                        auto chunk = find_streamed_chunk({cx, cy, cz});
                        if (!chunk ||
                            !m_simulation_terrain->terrain.matches({cx, cy, cz}, chunk->sdf_data) ||
                            (!chunk->material_data.empty() &&
                             chunk->material_data.size() != expected))
                            return 0;
                        staged.push_back({chunk, chunk->sdf_data, chunk->material_data, false});
                    }
        } catch (const std::bad_alloc&) {
            return 0;
        }
    }
    std::size_t staged_index = 0;
    int edited = 0;
    for (int cz = lo.z; cz <= hi.z; ++cz)
        for (int cy = lo.y; cy <= hi.y; ++cy)
            for (int cx = lo.x; cx <= hi.x; ++cx) {
                const auto chunk = staged[staged_index].chunk;
                {
                    auto& pending = staged[staged_index++];
                    const IVec3 edit_base =
                        chunk->get_coords() * IVec3(CHUNK_SIZE_X, CHUNK_SIZE_Y, CHUNK_SIZE_Z);
                    for (int z = 0; z < size_z; ++z)
                        for (int y = 0; y < size_y; ++y)
                            for (int x = 0; x < size_x; ++x) {
                                const float dx = static_cast<float>(edit_base.x + x) - world_pos.x;
                                const float dy = static_cast<float>(edit_base.y + y) - world_pos.y;
                                const float dz = static_cast<float>(edit_base.z + z) - world_pos.z;
                                const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
                                if (distance > radius_m)
                                    continue;
                                const auto index =
                                    static_cast<std::size_t>(x + size_x * y + size_x * size_y * z);
                                const float magnitude = radius_m - distance;
                                const float value =
                                    fill ? std::min(pending.samples[index], -magnitude)
                                         : std::max(pending.samples[index], magnitude);
                                if (value == pending.samples[index])
                                    continue;
                                pending.samples[index] = value;
                                if (!fill && !pending.materials.empty())
                                    pending.materials[index] = 0u;
                                pending.changed = true;
                            }
                    continue;
                }
            }
    {
        std::array<TerrainVoxelReplacement, 64> replacements{};
        std::size_t count = 0;
        for (const auto& pending : staged)
            if (pending.changed)
                replacements[count++] = {pending.chunk, pending.samples, pending.materials};
        if (count != 0 && PublishTerrainVoxelEdits(std::span(replacements.data(), count)) !=
                              world::SimulationTerrain::Admission::Accepted)
            return 0;
        edited = static_cast<int>(count);
        const Persistence::WorldSaveService::LiveSaveOwnership ownership;
        for (std::size_t i = 0; i < count; ++i) {
            m_activation_index.content_changed(replacements[i].chunk->get_coords());
            ++m_dirty_generation;
            if (m_voxelEditObserver)
                m_voxelEditObserver(replacements[i].chunk->get_coords());
        }
    }
    if (edited > 0) {
        EnsureSurfaceReadyNear(world_pos, physics_system, rings, rings);
        if (m_durable_read_failed)
            return edited;
        // The historical path refreshes the band that includes the preceding shared lattice.
        RefreshEditedTerrainCollisions(world_pos,
                                       radius_m,
                                       world_to_chunk_coords(world_pos - Vec3(radius_m + 1.0f)),
                                       world_to_chunk_coords(world_pos + Vec3(radius_m)),
                                       physics_system);
        EditTerrainBed(world_pos,
                       static_cast<std::int32_t>((fill ? 1.0f : -1.0f) * radius_m * 1000.0f),
                       radius_m);
    }
    return edited;
}

int SHIELD_WorldSystem::EditTerrainVoxel(const Vec3& world_pos,
                                         float radius_m,
                                         bool fill,
                                         PhysicsSystem* physics_system) {
    if (m_simulation_terrain)
        return EditCanonicalTerrainVoxel(world_pos, radius_m, fill, physics_system);
    const Persistence::WorldSaveService::ChunkReadBatch durable_reads;
    // The edit must fit its subsequent synchronous remesh before touching SDF.
    constexpr float max_edit_radius =
        static_cast<float>((World::kMaxSurfaceRadius - 2) * CHUNK_SIZE_X);
    if (m_durable_read_failed)
        return 0;
    if (!std::isfinite(radius_m) || radius_m <= 0.0f || radius_m > max_edit_radius)
        return 0;
    const int rings = static_cast<int>(radius_m / static_cast<float>(CHUNK_SIZE_X)) + 2;
    const IVec3 center = world_to_chunk_coords(world_pos);
    std::size_t remesh_chunks = 0;
    // At most 625 columns. Check the exact remesh work before changing any SDF;
    // the subsequent surface call reuses these cached spans.
    for (int dz = -rings; dz <= rings; ++dz) {
        for (int dx = -rings; dx <= rings; ++dx) {
            const auto span = column_surface_span(center.x + dx, center.z + dz);
            if (!World::AddSurfaceColumnChunks(span.min_y, span.max_y, remesh_chunks))
                return 0;
        }
    }
    constexpr int size_x = CHUNK_SIZE_X + 1;
    constexpr int size_y = CHUNK_SIZE_Y + 1;
    constexpr int size_z = CHUNK_SIZE_Z + 1;
    constexpr std::size_t expected = static_cast<std::size_t>(size_x) *
                                     static_cast<std::size_t>(size_y) *
                                     static_cast<std::size_t>(size_z);

    // Chunk-coord AABB the sphere can touch (carve may span several chunks).
    // Include the preceding shared lattice at an exact chunk boundary.
    const IVec3 lo = world_to_chunk_coords(world_pos - Vec3(radius_m + 1.0f));
    const IVec3 hi = world_to_chunk_coords(world_pos + Vec3(radius_m, radius_m, radius_m));
    // Validate the bounded edit footprint before changing any SDF. A corrupt
    // later member must not leave earlier chunks partially edited.
    if (m_durable_residency) {
        for (int cz = lo.z; cz <= hi.z; ++cz)
            for (int cy = lo.y; cy <= hi.y; ++cy)
                for (int cx = lo.x; cx <= hi.x; ++cx) {
                    restore_authoritative_chunk(IVec3(cx, cy, cz));
                    if (m_durable_read_failed)
                        return 0;
                }
        // The remesh restores every absent member of its band; admit them all first.
        for (int dz = -rings; dz <= rings; ++dz)
            for (int dx = -rings; dx <= rings; ++dx) {
                const auto span = column_surface_span(center.x + dx, center.z + dz);
                for (int cy = span.min_y - 1; cy <= span.max_y + 1; ++cy) {
                    const IVec3 coords(center.x + dx, cy, center.z + dz);
                    if (!m_streaming_state.chunks.contains(Chunk::calculate_id(coords)))
                        restore_authoritative_chunk(coords);
                    if (m_durable_read_failed)
                        return 0;
                }
            }
    }
    int edited = 0;
    for (int cz = lo.z; cz <= hi.z; ++cz)
        for (int cy = lo.y; cy <= hi.y; ++cy)
            for (int cx = lo.x; cx <= hi.x; ++cx) {
                const auto chunk = find_streamed_chunk(IVec3(cx, cy, cz));
                if (!chunk || chunk->sdf_data.size() != expected)
                    continue;
                const IVec3 base =
                    chunk->get_coords() * IVec3(CHUNK_SIZE_X, CHUNK_SIZE_Y, CHUNK_SIZE_Z);
                // Authority mutation owns persistence from the first byte through
                // its revision bump. Never dispatch or wait for jobs under ownership;
                // the lock order is save ownership, then region-revision mutex.
                const Persistence::WorldSaveService::LiveSaveOwnership ownership;
                bool changed = false;
                std::array<bool, kCollisionSamples> changed_samples{};
                for (int z = 0; z < size_z; ++z)
                    for (int y = 0; y < size_y; ++y)
                        for (int x = 0; x < size_x; ++x) {
                            const float dx = static_cast<float>(base.x + x) - world_pos.x;
                            const float dy = static_cast<float>(base.y + y) - world_pos.y;
                            const float dz = static_cast<float>(base.z + z) - world_pos.z;
                            const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
                            if (dist > radius_m)
                                continue;
                            const std::size_t idx =
                                static_cast<std::size_t>(x) +
                                static_cast<std::size_t>(y) * static_cast<std::size_t>(size_x) +
                                static_cast<std::size_t>(z) * static_cast<std::size_t>(size_x) *
                                    static_cast<std::size_t>(size_y);
                            const float mag = radius_m - dist;
                            if (!fill) {
                                // DIG → carve to air (raise toward +mag).
                                if (mag > chunk->sdf_data[idx]) {
                                    chunk->sdf_data[idx] = mag;
                                    if (!chunk->material_data.empty() &&
                                        idx < chunk->material_data.size())
                                        chunk->material_data[idx] = 0u;
                                    changed_samples[static_cast<std::size_t>(z * size_x + x)] =
                                        true;
                                    changed = true;
                                }
                            } else {
                                // FILL → pack solid (lower toward -mag).
                                if (-mag < chunk->sdf_data[idx]) {
                                    chunk->sdf_data[idx] = -mag;
                                    changed_samples[static_cast<std::size_t>(z * size_x + x)] =
                                        true;
                                    changed = true;
                                }
                            }
                        }
                if (changed) {
                    chunk->mark_voxel_data_dirty();
                    ++m_collision_edit_revision;
                    invalidate_collision_samples(chunk->get_coords(), changed_samples);
                    try {
                        m_activation_index.content_changed(chunk->get_coords());
                        ++m_dirty_generation;
                        if (m_voxelEditObserver)
                            m_voxelEditObserver(chunk->get_coords());
                    } catch (...) {
                        bump_far_lod_authority_revision(chunk->get_coords());
                        throw;
                    }
                    bump_far_lod_authority_revision(chunk->get_coords());
                    chunk->current_lod.store(-1, std::memory_order_release);
                    ++edited;
                }
            }
    if (edited > 0) {
        // Remesh + rebuild colliders for the edited band (rings in chunk units).
        EnsureSurfaceReadyNear(world_pos, physics_system, rings, rings);
        if (m_durable_read_failed)
            return edited;
        RefreshEditedTerrainCollisions(world_pos, radius_m, lo, hi, physics_system);
        // Couple the water: a dig lowers the bed (drain), a fill raises it (dam). The bed
        // delta tracks the carve depth at the sphere center (~radius below the surface).
        const std::int32_t delta_mm =
            static_cast<std::int32_t>((fill ? 1.0f : -1.0f) * radius_m * 1000.0f);
        EditTerrainBed(world_pos, delta_mm, radius_m);
    }
    return edited;
}

WorldGenLayerSample SHIELD_WorldSystem::SampleWorldGenLayers(const Vec3& world_pos) const {
    // heights come from the one shared implementation so this sample
    // path stays exactly consistent with GetTerrainHeightAt and both
    // GenerateChunkData batch loops.
    return SampleWorldGenLayersFromHeight(world_pos,
                                          ComputeShapedHeightSample(world_pos.x, world_pos.z));
}

WorldGenLayerSample SHIELD_WorldSystem::SampleWorldGenLayers(const Vec3& world_pos,
                                                             const ColumnHeights& column) const {
    if (!column.valid)
        return SampleWorldGenLayers(world_pos);
    ShapedHeightSample height;
    height.base_noise = column.base_noise;
    height.pre_island_height = column.pre_island_height;
    height.island_noise = column.island_noise;
    height.island_mask = column.island_mask;
    height.final_height = column.final_height;
    height.island_applied = column.island_applied;
    return SampleWorldGenLayersFromHeight(world_pos, height);
}

WorldGenLayerSample
SHIELD_WorldSystem::SampleWorldGenLayersFromHeight(const Vec3& world_pos,
                                                   const ShapedHeightSample& height) const {
    WorldGenLayerSample sample;
    sample.world_pos = world_pos;

    sample.base_noise = height.base_noise;
    sample.base_height = height.pre_island_height;
    sample.final_height = height.final_height;
    sample.island_applied = height.island_applied;
    sample.island_noise = height.island_noise;
    sample.island_mask = height.island_mask;

    sample.terrain_density = world_pos.y - sample.final_height;
    sample.final_density = sample.terrain_density;
    sample.cave_density = sample.terrain_density;

    if (m_params.caves_enabled) {
        sample.caves_applied = true;
        sample.cave_noise = m_cave_generator->GenSingle3D(world_pos.x * m_params.cave_frequency,
                                                          world_pos.y * m_params.cave_frequency,
                                                          world_pos.z * m_params.cave_frequency,
                                                          m_seed + 1);
        sample.cave_value = std::clamp((sample.cave_noise + 1.0f) * 0.5f, 0.0f, 1.0f);
        const SurfaceBreakSample sb = sample_surface_breaks(world_pos, sample.final_height);
        sample.cave_density =
            surface_capped_cave_density(sample.terrain_density,
                                        sample.cave_noise,
                                        m_params,
                                        sb.effective_cap); // cheese component (diagnostic)
        // final density routes through the single composition point so it includes
        // the noise-router spaghetti tunnels and Worley caverns.
        sample.final_density =
            EvaluateCaveDensity(world_pos, sample.terrain_density, sb.effective_cap, sb.carve);
    }

    sample.solid = sample.final_density < 0.0f;
    if (!sample.solid) {
        sample.material = MaterialType::Air;
    } else {
        // biome-aware surface material. When biomes are disabled the
        // biome id is kNoBiome and SurfaceMaterialForColumn reproduces the
        // legacy classifier bit-for-bit. The column biome is resolved from the
        // surface (world_x/world_z), not the sample's depth.
        const u8 biome_id = SurfaceBiomeIdAt(world_pos.x, world_pos.z);
        // River banks: a column under meaningful river influence lays
        // its above-water skin as the biome filler. The threshold keeps the
        // bank a thin rim around the channel rather than the whole valley.
        const bool river_bank = RiverInfluenceFromNoise(world_pos.x, world_pos.z) > 0.25f;
        sample.material =
            SurfaceMaterialForColumn(world_pos.y, sample.final_height, biome_id, river_bank);
    }
    return sample;
}

float SHIELD_WorldSystem::get_density_at_from_precalculated(const Vec3& world_pos,
                                                            float terrain_height) const {
    float terrain_density = world_pos.y - terrain_height;
    if (m_params.caves_enabled) {
        // single composition point (cheese + noise-router spaghetti).
        const SurfaceBreakSample sb = sample_surface_breaks(world_pos, terrain_height);
        terrain_density =
            EvaluateCaveDensity(world_pos, terrain_density, sb.effective_cap, sb.carve);
    }
    return terrain_density;
}

float SHIELD_WorldSystem::get_density_at(const Vec3& world_pos) const {
    return SampleWorldGenLayers(world_pos).final_density;
}

void SHIELD_WorldSystem::invalidate_renderable_chunks() {
    // Owner-thread residency changes clear borrowed pointers before releasing ownership.
    m_renderable_chunks.clear();
    m_renderable_chunks_dirty.store(true, std::memory_order_release);
}

const World::ActivationResidencyIndex::LifecycleCounts&
SHIELD_WorldSystem::streaming_lifecycle_counts() {
    const auto& counts = m_activation_index.lifecycle_counts();
#ifndef NDEBUG
    // Independent oracle at both historical census boundaries. Workers only
    // stage results; these published fields are read on the owner thread.
    // The full walk is O(resident chunks), so it runs on the first call and
    // then once per kLifecycleOracleCadence calls. Each update reads two
    // boundaries, so the checked slot alternates between them per window.
    const std::uint64_t call = m_lifecycle_oracle_calls++;
    if (call % kLifecycleOracleCadence != (call / kLifecycleOracleCadence) % 2u) {
        return counts;
    }
    World::ActivationResidencyIndex::LifecycleCounts expected;
    for (const auto& [id, chunk] : m_streaming_state.chunks) {
        (void)id;
        if (!chunk)
            continue;
        const auto state = chunk->get_state();
        if (state == ChunkState::Ready) {
            ++expected.ready_chunks;
            if (!chunk->mesh_vertices.empty() && !chunk->mesh_indices.empty())
                ++expected.renderable_chunks;
        } else if (state == ChunkState::Idle) {
            ++expected.idle_chunks;
        } else if (state == ChunkState::Loading) {
            ++expected.loading_chunks;
        } else if (state == ChunkState::Meshing) {
            ++expected.meshing_chunks;
        }
        if (chunk->pending_lod.load(std::memory_order_acquire) >= 0)
            ++expected.pending_lod_chunks;
    }
    assert(counts == expected);
#endif
    return counts;
}

void SHIELD_WorldSystem::set_renderable_chunk_state(Chunk& chunk, ChunkState state) {
    const bool was_ready = chunk.get_state() == ChunkState::Ready;
    chunk.set_state(state);
    if (was_ready != (state == ChunkState::Ready)) {
        m_renderable_chunks_dirty.store(true, std::memory_order_release);
    }
}

std::vector<Luminumbra::Chunk*> SHIELD_WorldSystem::get_renderable_chunks() {
    const auto& renderable = renderable_chunks_view();
    std::vector<Luminumbra::Chunk*> snapshot(renderable);
    m_snapshot_copies.fetch_add(snapshot.size(), std::memory_order_relaxed);
    if (!snapshot.empty()) {
        ++m_renderable_view_work.allocations;
    }
    return snapshot;
}

namespace {
// The column's water source: the complete Y=0 grid, else the lowest complete
// resident grid. Null when no resident holds a usable grid.
template<typename Column>
const Chunk* SelectColumnWaterSource(const Column& column) {
    const auto complete = [](const Chunk& layer) {
        const int resolution = layer.current_water_resolution.load(std::memory_order_acquire);
        return resolution > 1 && resolution <= 32 &&
               layer.has_water_sim.load(std::memory_order_acquire) &&
               layer.water_level_data.size() >=
                   static_cast<std::size_t>(resolution) * static_cast<std::size_t>(resolution);
    };
    // Sources in the column simulation target Y=0. Deep seabeds may never
    // contain that layer, so use the lowest complete resident as the fallback.
    const auto zero = column.water_layers.find(0);
    if (zero != column.water_layers.end() && complete(*zero->second)) {
        return zero->second.get();
    }
    // Bounded by the affected resident stack, in increasing Y order. A partial
    // or unsupported grid cannot mask a complete layer. No live grid is modified.
    for (const auto& [y, layer] : column.water_layers) {
        (void)y;
        if (complete(*layer)) {
            return layer.get();
        }
    }
    return nullptr;
}
} // namespace

const Chunk& SHIELD_WorldSystem::column_water_mesh_source(const Chunk& chunk) const {
    const auto coords = chunk.get_coords();
    const auto column = m_activation_index.columns().find(horizontal_chunk_key(coords.x, coords.z));
    if (column == m_activation_index.columns().end()) {
        return chunk;
    }
    const auto resident = column->second.residents.find(chunk.get_id());
    if (resident == column->second.residents.end() || resident->second.get() != &chunk) {
        return chunk;
    }
    const Chunk* source = SelectColumnWaterSource(column->second);
    return source != nullptr ? *source : chunk;
}

SHIELD_WorldSystem::WaterMeshBorder
SHIELD_WorldSystem::capture_water_mesh_border(const Chunk& source) {
    // Called only for a source validated by SelectColumnWaterSource: a complete
    // 2..32 grid. Capture at most 124 perimeter cells, independent of world size.
    WaterMeshBorder border;
    border.resolution = source.current_water_resolution.load(std::memory_order_acquire);
    const auto cells =
        static_cast<std::size_t>(border.resolution) * static_cast<std::size_t>(border.resolution);
    const bool have_depth = source.water_depth_mm.size() == cells;
    std::size_t slot = 0;
    const auto capture_cell = [&](int x, int z) {
        const auto index = static_cast<std::size_t>(z * border.resolution + x);
        const auto depth =
            have_depth ? source.water_depth_mm[index] : std::numeric_limits<std::int32_t>::max();
        border.cells[slot++] =
            static_cast<u64>(std::bit_cast<u32>(source.water_level_data[index])) |
            (static_cast<u64>(std::bit_cast<u32>(depth)) << 32u);
    };
    for (int x = 0; x < border.resolution; ++x) {
        capture_cell(x, 0);
        capture_cell(x, border.resolution - 1);
    }
    for (int z = 1; z < border.resolution - 1; ++z) {
        capture_cell(0, z);
        capture_cell(border.resolution - 1, z);
    }
    return border;
}

std::size_t SHIELD_WorldSystem::WaterMeshBorder::slot(int x, int z) const {
    // The order in which capture_water_mesh_border visits the perimeter.
    if (z == 0 || z == resolution - 1) {
        return static_cast<std::size_t>(2 * x + (z == 0 ? 0 : 1));
    }
    return static_cast<std::size_t>(2 * resolution + 2 * (z - 1) + (x == 0 ? 0 : 1));
}

void SHIELD_WorldSystem::capture_water_mesh_ring(const Chunk& owner,
                                                 int resolution,
                                                 std::vector<float>& ring_level,
                                                 std::vector<std::int32_t>& ring_depth_mm) const {
    ring_level.clear();
    ring_depth_mm.clear();
    if (resolution <= 1 || resolution > 32) {
        return;
    }
    const auto count = World::MarchingCubes::WaterRingCellCount(resolution);
    ring_level.assign(count, std::numeric_limits<float>::quiet_NaN());
    ring_depth_mm.assign(count, 0);
    const auto coords = owner.get_coords();
    const auto cells = static_cast<std::size_t>(resolution) * static_cast<std::size_t>(resolution);
    for (int dz = -1; dz <= 1; ++dz) {
        for (int dx = -1; dx <= 1; ++dx) {
            if (dx == 0 && dz == 0) {
                continue;
            }
            const auto key = horizontal_chunk_key(coords.x + dx, coords.z + dz);
            const auto column = m_activation_index.columns().find(key);
            if (column == m_activation_index.columns().end()) {
                continue;
            }
            const Chunk* source = SelectColumnWaterSource(column->second);
            const auto generated = source == nullptr ? m_generated_water_borders.find(key)
                                                     : m_generated_water_borders.end();
            const bool seeded = generated != m_generated_water_borders.end();
            // Only a same-resolution neighbour shares cell boundaries with this grid.
            if (source == nullptr ? !seeded || generated->second.resolution != resolution
                                  : source->current_water_resolution.load(
                                        std::memory_order_acquire) != resolution) {
                continue;
            }
            // A direct presentation can be the first consumer after initialization.
            // A zero-resolution entry records its presence without acknowledging
            // the first wake owed to other consumers that still hold an absent ring.
            if (source != nullptr) {
                m_water_mesh_borders.try_emplace(key);
            }
            const bool have_depth = source != nullptr && source->water_depth_mm.size() == cells;
            // Ring cell (rx, rz) in [-1, resolution]. The neighbour's cell is the
            // one across the shared border: the last along a negative step, the
            // first along a positive step.
            const int x_begin = dx < 0 ? -1 : (dx > 0 ? resolution : 0);
            const int x_end = dx == 0 ? resolution : x_begin + 1;
            const int z_begin = dz < 0 ? -1 : (dz > 0 ? resolution : 0);
            const int z_end = dz == 0 ? resolution : z_begin + 1;
            for (int rz = z_begin; rz < z_end; ++rz) {
                for (int rx = x_begin; rx < x_end; ++rx) {
                    const int source_x = dx < 0 ? resolution - 1 : (dx > 0 ? 0 : rx);
                    const int source_z = dz < 0 ? resolution - 1 : (dz > 0 ? 0 : rz);
                    const auto source_index =
                        static_cast<std::size_t>(source_z) * static_cast<std::size_t>(resolution) +
                        static_cast<std::size_t>(source_x);
                    const auto ring_index =
                        World::MarchingCubes::WaterRingIndex(resolution, rx, rz);
                    if (source == nullptr) {
                        const auto cell =
                            generated->second.cells[generated->second.slot(source_x, source_z)];
                        ring_level[ring_index] = std::bit_cast<float>(static_cast<u32>(cell));
                        ring_depth_mm[ring_index] =
                            std::bit_cast<std::int32_t>(static_cast<u32>(cell >> 32u));
                        continue;
                    }
                    ring_level[ring_index] = source->water_level_data[source_index];
                    // A neighbour without a depth grid has no wet/dry evidence;
                    // treat its finite cells as standing water like the mesher does.
                    ring_depth_mm[ring_index] = have_depth
                                                    ? source->water_depth_mm[source_index]
                                                    : std::numeric_limits<std::int32_t>::max();
                }
            }
        }
    }
}

void SHIELD_WorldSystem::propagate_column_water_mesh_invalidations() {
    if (!m_water_system) {
        return;
    }
    const auto& invalidations = m_water_system->mesh_invalidations();
    std::unordered_set<u64> columns;
    std::vector<Chunk*> sources;
    // Stage only the pending work set, bounded by its distinct resident IDs.
    // Do not mutate that set until enumeration finishes: inserting owners can rehash it.
    sources.reserve(invalidations.size());
    for (const auto id : invalidations) {
        ++m_water_column_mesh_work.pending_visits;
        const auto resident = m_streaming_state.chunks.find(id);
        if (resident == m_streaming_state.chunks.end()) {
            continue;
        }
        const auto coords = resident->second->get_coords();
        const auto key = horizontal_chunk_key(coords.x, coords.z);
        if (!columns.insert(key).second) {
            continue;
        }
        const auto column = m_activation_index.columns().find(key);
        if (column == m_activation_index.columns().end() || column->second.water_layers.empty()) {
            continue;
        }
        // Match invalidate_column_water_mesh's canonical lowest-Y fallback when the
        // column has no usable water source, so std::unordered_set bucket order
        // across STLs never causes spurious own-column re-invalidations.
        const auto& selected =
            column_water_mesh_source(*column->second.water_layers.begin()->second);
        const auto source = m_streaming_state.chunks.find(selected.get_id());
        if (source == m_streaming_state.chunks.end() || source->second.get() != &selected) {
            continue;
        }
        if (column->second.water_mesh_source_selected &&
            column->second.water_mesh_source_id == selected.get_id() &&
            column->second.water_mesh_invalidation_version ==
                selected.water_mesh_invalidation_version) {
            continue;
        }
        sources.push_back(source->second.get());
    }
    // Each affected resident stack is visited once, for both legacy and regional
    // publication. Retried wakes with unchanged cadence never dirty satisfied owners.
    for (auto* source : sources) {
        invalidate_column_water_mesh(*source);
    }
}

void SHIELD_WorldSystem::refresh_column_water_mesh_border(const Chunk& chunk) {
    const auto coords = chunk.get_coords();
    const auto key = horizontal_chunk_key(coords.x, coords.z);
    const auto column = m_activation_index.columns().find(key);
    const auto has_water = [](const auto& layers) {
        return std::any_of(layers.begin(), layers.end(), [](const auto& entry) {
            return entry.second->has_water_sim.load(std::memory_order_acquire);
        });
    };
    // Initial presentation publishes water for columns that hold no simulation grid.
    // Their meshes captured this border too, so they must be re-captured as well.
    const auto has_presented_water = [](const auto& layers) {
        return std::any_of(layers.begin(), layers.end(), [](const auto& entry) {
            return !entry.second->water_mesh_vertices.empty() &&
                   !entry.second->water_mesh_indices.empty();
        });
    };
    const Chunk* border_source = column == m_activation_index.columns().end()
                                     ? nullptr
                                     : SelectColumnWaterSource(column->second);
    // A real grid, or the loss of the column, retires the border of its worldgen seed.
    if (border_source != nullptr || column == m_activation_index.columns().end()) {
        m_generated_water_borders.erase(key);
    }
    const auto generated = m_generated_water_borders.find(key);
    const auto previous = m_water_mesh_borders.find(key);
    bool border_changed = false;
    if (border_source != nullptr || generated != m_generated_water_borders.end()) {
        const auto border = border_source != nullptr ? capture_water_mesh_border(*border_source)
                                                     : generated->second;
        border_changed = previous == m_water_mesh_borders.end() || previous->second != border;
        if (border_changed) {
            m_water_mesh_borders.insert_or_assign(key, border);
        }
    } else if (previous != m_water_mesh_borders.end()) {
        border_changed = true;
        m_water_mesh_borders.erase(previous);
    }
    // Only changed shared cells wake the eight adjacent resident stacks. Their
    // selection stays unacknowledged: a neighbour wake never propagates onward.
    // The retained border detects source loss even with dry residents remaining.
    if (border_changed) {
        for (int dz = -1; dz <= 1; ++dz) {
            for (int dx = -1; dx <= 1; ++dx) {
                if (dx == 0 && dz == 0) {
                    continue;
                }
                const auto neighbour = m_activation_index.columns().find(
                    horizontal_chunk_key(coords.x + dx, coords.z + dz));
                if (neighbour == m_activation_index.columns().end()) {
                    continue;
                }
                const bool simulated = has_water(neighbour->second.water_layers);
                // A neighbour column with neither a simulation nor a published
                // presentation mesh has no water mesh to change.
                if (!simulated && !has_presented_water(neighbour->second.water_layers)) {
                    continue;
                }
                for (const auto& [y, layer] : neighbour->second.water_layers) {
                    ++m_water_column_mesh_work.owner_visits;
                    (void)y;
                    // Publication compares this captured stamp before retiring a wake.
                    ++layer->water_mesh_ring_version;
                    layer->water_mesh_generated.store(false, std::memory_order_release);
                    // A presentation-only owner is re-captured by the next presentation
                    // pass. The water scheduler would clear its mesh as source-less.
                    if (simulated && m_water_system) {
                        m_water_system->retain_mesh_invalidation(layer->get_id());
                    }
                }
            }
        }
    }
}

void SHIELD_WorldSystem::invalidate_column_water_mesh(const Chunk& chunk) {
    refresh_column_water_mesh_border(chunk);
    const auto coords = chunk.get_coords();
    const auto column = m_activation_index.columns().find(horizontal_chunk_key(coords.x, coords.z));
    if (column == m_activation_index.columns().end()) {
        return;
    }
    // At most this affected column's resident stack, only on residency changes
    // or simulation mesh-invalidation cadence; never a world scan on a tick.
    for (const auto& [y, layer] : column->second.water_layers) {
        ++m_water_column_mesh_work.owner_visits;
        (void)y;
        layer->water_mesh_generated.store(false, std::memory_order_release);
        if (m_water_system) {
            m_water_system->retain_mesh_invalidation(layer->get_id());
        }
    }
    if (!column->second.water_layers.empty()) {
        // Residency already queued every owner. A later direct remesh may
        // satisfy that wake before the scheduler observes the pending IDs.
        const auto& source = column_water_mesh_source(*column->second.water_layers.begin()->second);
        m_activation_index.acknowledge_water_mesh_invalidation(source);
    }
}

const std::vector<Luminumbra::Chunk*>& SHIELD_WorldSystem::renderable_chunks_view() {
    // Client render-path observation: retain publication order and non-force semantics.
    publish_completed_generation_jobs(/*force=*/false);
    process_completed_meshing_jobs(/*force=*/false);

    if (!m_renderable_chunks_dirty.load(std::memory_order_acquire)) {
        return m_renderable_chunks;
    }
    // Reserve before acknowledging invalidation: allocation failure keeps it dirty.
    // Capacity is bounded by peak residency; unchanged frames do no allocation or visits.
    if (m_renderable_chunks.capacity() < m_streaming_state.chunks.size()) {
        m_renderable_chunks.reserve(m_streaming_state.chunks.size());
        ++m_renderable_view_work.allocations;
    }
    m_renderable_chunks_dirty.exchange(false, std::memory_order_acq_rel);
    m_renderable_chunks.clear();
    ++m_renderable_view_work.rebuilds;
    for (const auto& [id, chunk] : m_streaming_state.chunks) {
        ++m_renderable_view_work.chunk_visits;
        if (chunk->get_state() == ChunkState::Ready && HasRenderableGeometry(*chunk)) {
            m_renderable_chunks.push_back(chunk.get());
        }
    }
    m_snapshot_copies.fetch_add(m_renderable_chunks.size(), std::memory_order_relaxed);
    return m_renderable_chunks;
}

SHIELD_WorldSystem::RuntimeChunkStats SHIELD_WorldSystem::get_runtime_chunk_stats() const {
    RuntimeChunkStats stats;
    stats.total_chunks = m_streaming_state.chunks.size();
    stats.generation_job_active = generation_jobs_active();
    stats.meshing_job_active = meshing_jobs_active();

    for (const auto& [id, chunk_ptr] : m_streaming_state.chunks) {
        (void)id;
        if (!chunk_ptr) {
            continue;
        }

        switch (chunk_ptr->get_state()) {
            case ChunkState::Unloaded:
                ++stats.unloaded_chunks;
                break;
            case ChunkState::Loading:
                ++stats.loading_chunks;
                break;
            case ChunkState::Idle:
                ++stats.idle_chunks;
                break;
            case ChunkState::Meshing:
                ++stats.meshing_chunks;
                break;
            case ChunkState::Ready:
                ++stats.ready_chunks;
                break;
            case ChunkState::Unloading:
                ++stats.unloading_chunks;
                break;
        }

        if (!chunk_ptr->mesh_vertices.empty() && !chunk_ptr->mesh_indices.empty()) {
            ++stats.renderable_chunks;
        }
        if (chunk_ptr->has_collision.load(std::memory_order_acquire)) {
            ++stats.collision_chunks;
        }

        stats.terrain_vertex_count += chunk_ptr->mesh_vertices.size();
        stats.terrain_index_count += chunk_ptr->mesh_indices.size();
        stats.water_vertex_count += chunk_ptr->water_mesh_vertices.size();
        stats.water_index_count += chunk_ptr->water_mesh_indices.size();
        stats.terrain_payload_bytes +=
            (chunk_ptr->mesh_vertices.size() + chunk_ptr->water_mesh_vertices.size()) *
                sizeof(VoxelVertex) +
            (chunk_ptr->mesh_indices.size() + chunk_ptr->water_mesh_indices.size()) * sizeof(u32);
        stats.sdf_payload_bytes += chunk_ptr->sdf_data.size() * sizeof(f32);
        stats.heightmap_payload_bytes += chunk_ptr->heightmap_data.size() * sizeof(f32);
        if (chunk_ptr->sdf_data.empty() && !chunk_ptr->heightmap_data.empty()) {
            ++stats.sdf_skipped_chunks;
        }
    }

    return stats;
}

SHIELD_WorldSystem::CameraLocalCoverageStats
SHIELD_WorldSystem::get_camera_local_coverage_stats(const Vec3& camera_position,
                                                    int horizontal_radius) const {
    CameraLocalCoverageStats stats;
    stats.camera_position = camera_position;
    stats.camera_chunk = world_to_chunk_coords(camera_position);
    stats.horizontal_radius = std::max(0, horizontal_radius);
    stats.terrain_height_under_camera = GetTerrainHeightAt(camera_position.x, camera_position.z);
    stats.camera_height_above_terrain = camera_position.y - stats.terrain_height_under_camera;
    stats.surface_chunk_under_camera = world_to_chunk_coords(
        Vec3(camera_position.x, stats.terrain_height_under_camera, camera_position.z));

    const IVec3 center_chunk = stats.camera_chunk;
    for (int dz = -stats.horizontal_radius; dz <= stats.horizontal_radius; ++dz) {
        for (int dx = -stats.horizontal_radius; dx <= stats.horizontal_radius; ++dx) {
            const int chunk_x = center_chunk.x + dx;
            const int chunk_z = center_chunk.z + dz;
            const float sample_x = static_cast<float>(chunk_x * CHUNK_SIZE_X) + CHUNK_SIZE_X * 0.5f;
            const float sample_z = static_cast<float>(chunk_z * CHUNK_SIZE_Z) + CHUNK_SIZE_Z * 0.5f;
            const float terrain_height = GetTerrainHeightAt(sample_x, sample_z);
            const int chunk_y = world_to_chunk_coords(Vec3(sample_x, terrain_height, sample_z)).y;
            const IVec3 coords(chunk_x, chunk_y, chunk_z);
            const bool is_center_surface_chunk = coords.x == stats.surface_chunk_under_camera.x &&
                                                 coords.y == stats.surface_chunk_under_camera.y &&
                                                 coords.z == stats.surface_chunk_under_camera.z;

            ++stats.expected_surface_chunks;
            const auto it = m_streaming_state.chunks.find(Chunk::calculate_id(coords));
            if (it == m_streaming_state.chunks.end() || !it->second) {
                ++stats.missing_surface_chunks;
                continue;
            }

            ++stats.present_surface_chunks;
            const auto& chunk = it->second;
            if (is_center_surface_chunk) {
                stats.center_chunk_present = true;
            }

            switch (chunk->get_state()) {
                case ChunkState::Unloaded:
                    ++stats.unloaded_surface_chunks;
                    break;
                case ChunkState::Loading:
                    ++stats.loading_surface_chunks;
                    break;
                case ChunkState::Idle:
                    ++stats.idle_surface_chunks;
                    break;
                case ChunkState::Meshing:
                    ++stats.meshing_surface_chunks;
                    break;
                case ChunkState::Ready:
                    ++stats.ready_surface_chunks;
                    break;
                case ChunkState::Unloading:
                    break;
            }

            if (!chunk->mesh_vertices.empty() && !chunk->mesh_indices.empty()) {
                ++stats.renderable_surface_chunks;
                if (is_center_surface_chunk) {
                    stats.center_chunk_renderable = true;
                }
            }
            if (chunk->has_collision.load(std::memory_order_acquire)) {
                ++stats.collision_surface_chunks;
            }
            if (chunk->pending_lod.load(std::memory_order_acquire) >= 0) {
                ++stats.pending_lod_chunks;
            }

            const int lod = chunk->current_lod.load(std::memory_order_acquire);
            if (lod >= 0 && lod < static_cast<int>(stats.lod_counts.size())) {
                ++stats.lod_counts[static_cast<std::size_t>(lod)];
            } else {
                ++stats.lod_unknown_chunks;
            }
        }
    }

    stats.near_field_renderable = stats.expected_surface_chunks > 0 &&
                                  stats.missing_surface_chunks == 0 &&
                                  stats.renderable_surface_chunks == stats.expected_surface_chunks;
    return stats;
}

SHIELD_WorldSystem::FrustumSurfaceCoverageStats
SHIELD_WorldSystem::get_frustum_surface_coverage_stats(const Vec3& camera_position,
                                                       const std::array<Vec4, 6>& frustum_planes,
                                                       float max_distance) const {
    FrustumSurfaceCoverageStats stats;

    // Positive-vertex AABB/frustum intersection: the box is outside when its
    // most-positive corner against a plane normal is still behind the plane.
    const auto aabb_intersects_frustum = [&frustum_planes](const Vec3& min_corner,
                                                           const Vec3& max_corner) {
        for (const Vec4& plane : frustum_planes) {
            const Vec3 positive_corner(plane.x >= 0.0f ? max_corner.x : min_corner.x,
                                       plane.y >= 0.0f ? max_corner.y : min_corner.y,
                                       plane.z >= 0.0f ? max_corner.z : min_corner.z);
            if (plane.x * positive_corner.x + plane.y * positive_corner.y +
                    plane.z * positive_corner.z + plane.w <
                0.0f) {
                return false;
            }
        }
        return true;
    };

    const IVec3 camera_chunk = world_to_chunk_coords(camera_position);
    const int radius =
        std::max(0, static_cast<int>(std::ceil(max_distance / static_cast<float>(CHUNK_SIZE_X))));
    const float max_distance_sq = max_distance * max_distance;

    for (int dz = -radius; dz <= radius; ++dz) {
        for (int dx = -radius; dx <= radius; ++dx) {
            const int chunk_x = camera_chunk.x + dx;
            const int chunk_z = camera_chunk.z + dz;
            const float base_x = static_cast<float>(chunk_x * CHUNK_SIZE_X);
            const float base_z = static_cast<float>(chunk_z * CHUNK_SIZE_Z);
            const float center_x = base_x + CHUNK_SIZE_X * 0.5f;
            const float center_z = base_z + CHUNK_SIZE_Z * 0.5f;

            const float horizontal_dx = center_x - camera_position.x;
            const float horizontal_dz = center_z - camera_position.z;
            if (horizontal_dx * horizontal_dx + horizontal_dz * horizontal_dz > max_distance_sq) {
                continue;
            }

            // Inline 5-point span sample (column center + footprint corners);
            // deliberately independent of the streaming span cache so the
            // gate measures the policy from the outside.
            float min_height = std::numeric_limits<float>::max();
            float max_height = std::numeric_limits<float>::lowest();
            const std::array<std::pair<float, float>, 5> sample_points{{
                {center_x, center_z},
                {base_x, base_z},
                {base_x + CHUNK_SIZE_X, base_z},
                {base_x, base_z + CHUNK_SIZE_Z},
                {base_x + CHUNK_SIZE_X, base_z + CHUNK_SIZE_Z},
            }};
            for (const auto& [px, pz] : sample_points) {
                const float h = GetTerrainHeightAt(px, pz);
                min_height = std::min(min_height, h);
                max_height = std::max(max_height, h);
            }
            const int span_min = world_to_chunk_coords(Vec3(center_x, min_height, center_z)).y;
            const int span_max = world_to_chunk_coords(Vec3(center_x, max_height, center_z)).y;

            bool column_considered = false;
            for (int chunk_y = span_min; chunk_y <= span_max; ++chunk_y) {
                const Vec3 min_corner(base_x, static_cast<float>(chunk_y * CHUNK_SIZE_Y), base_z);
                const Vec3 max_corner = min_corner + Vec3(CHUNK_SIZE_X, CHUNK_SIZE_Y, CHUNK_SIZE_Z);
                if (!aabb_intersects_frustum(min_corner, max_corner)) {
                    continue;
                }

                column_considered = true;
                ++stats.expected_chunks;
                const auto it = m_streaming_state.chunks.find(
                    Chunk::calculate_id(IVec3(chunk_x, chunk_y, chunk_z)));
                if (it == m_streaming_state.chunks.end() || !it->second) {
                    ++stats.missing_chunks;
                    continue;
                }
                ++stats.present_chunks;
                if (!it->second->mesh_vertices.empty() && !it->second->mesh_indices.empty()) {
                    ++stats.renderable_chunks;
                }
            }
            if (column_considered) {
                ++stats.columns_considered;
            }
        }
    }

    stats.renderable_ratio = stats.expected_chunks > 0
                                 ? static_cast<double>(stats.renderable_chunks) /
                                       static_cast<double>(stats.expected_chunks)
                                 : 1.0;
    return stats;
}

std::vector<World::StructureVoxel>
SHIELD_WorldSystem::AssembleSite(const World::StructureTemplatePool& pool,
                                 const World::StructureSite& site) const {
    if (!m_biome_table.has_cultures()) {
        return World::AssembleStructure(pool, site);
    }
    const auto at = [&](const IVec3& position) {
        return CultureAt(static_cast<float>(position.x), static_cast<float>(position.z));
    };
    const auto* culture = at(site.origin);
    if (culture && !culture->structures.contains(pool.type)) {
        return {};
    }
    auto voxels = World::AssembleStructure(
        pool, site, culture ? &culture->structures.at(pool.type) : nullptr);
    // Test the complete footprint before clipping to any chunk. Reject a crossing
    // as a unit so a neighbour never receives foreign pieces or a partial building.
    auto previous = site.origin;
    for (const auto& voxel : voxels) {
        if (voxel.position.x != previous.x || voxel.position.z != previous.z) {
            if (at(voxel.position) != culture) {
                return {};
            }
            previous = voxel.position;
        }
    }
    return voxels;
}

std::vector<SHIELD_WorldSystem::StructurePieceView>
SHIELD_WorldSystem::StructurePieces(int min_x, int min_z, int max_x, int max_z) const {
    std::vector<StructurePieceView> result;
    if (!m_structures_enabled)
        return result;
    // True once an edit has opened the voxel. Chunks that are not loaded, and generated
    // ones, still hold what was stamped.
    const auto dug = [&](const IVec3& voxel) {
        const auto coords = world_to_chunk_coords(Vec3(voxel));
        const auto chunk = find_streamed_chunk(coords);
        constexpr std::size_t side_x = CHUNK_SIZE_X + 1;
        constexpr std::size_t side_y = CHUNK_SIZE_Y + 1;
        constexpr std::size_t side_z = CHUNK_SIZE_Z + 1;
        if (!chunk || !chunk->has_terrain_authority() ||
            chunk->sdf_data.size() != side_x * side_y * side_z)
            return false;
        const IVec3 local = voxel - coords * IVec3(CHUNK_SIZE_X, CHUNK_SIZE_Y, CHUNK_SIZE_Z);
        const auto index = static_cast<std::size_t>(local.x) +
                           side_x * (static_cast<std::size_t>(local.y) +
                                     side_y * static_cast<std::size_t>(local.z));
        return chunk->sdf_data[index] >= 0.0f;
    };
    const auto intact = [&](const World::PlacedStructurePiece& placed) {
        for (const auto& box : placed.piece->boxes)
            for (int z = 0; z < box.size.z; ++z)
                for (int y = 0; y < box.size.y; ++y)
                    for (int x = 0; x < box.size.x; ++x)
                        if (dug(placed.origin + box.min + IVec3(x, y, z)))
                            return false;
        return true;
    };
    for (const auto& pool : m_structure_pools) {
        if (!pool.ok())
            continue;
        for (auto site : World::SitesInArea(pool,
                                            m_seed,
                                            min_x - pool.spacing,
                                            min_z - pool.spacing,
                                            max_x + pool.spacing,
                                            max_z + pool.spacing)) {
            // The same site rules as StampStructuresIntoChunk.
            const float surface = GetTerrainHeightAt(static_cast<float>(site.origin.x),
                                                     static_cast<float>(site.origin.z));
            if (surface < SEA_LEVEL)
                continue;
            site.origin.y = static_cast<int>(std::floor(surface));
            if (AssembleSite(pool, site).empty())
                continue;
            const auto* culture = m_biome_table.has_cultures()
                                      ? CultureAt(static_cast<float>(site.origin.x),
                                                  static_cast<float>(site.origin.z))
                                      : nullptr;
            const auto pieces = World::AssembleStructurePieces(
                pool, site, culture ? &culture->structures.at(pool.type) : nullptr);
            for (std::size_t i = 0; i < pieces.size(); ++i)
                result.push_back({&pool,
                                  pieces[i].piece,
                                  pieces[i].origin,
                                  ::luminumbra::core::DeterministicRng::mix(site.site_seed + i),
                                  intact(pieces[i])});
        }
    }
    return result;
}

bool SHIELD_WorldSystem::StructureOccupiesSurfaceCell(int x, int z) const {
    if (!m_structures_enabled)
        return false;
    // Scalar SDF queries precede structure stamping. Use the same padded site
    // enumeration and sea-level exclusion as StampStructuresIntoChunk. The
    // snapped floor only translates Y, so assembly at Y=0 gives the footprint.
    for (const auto& pool : m_structure_pools) {
        const int pad = std::max(0, pool.footprint_radius);
        for (const auto& site :
             World::SitesInArea(pool, m_seed, x - pad, z - pad, x + 2 + pad, z + 2 + pad)) {
            if (GetTerrainHeightAt(static_cast<float>(site.origin.x),
                                   static_cast<float>(site.origin.z)) < SEA_LEVEL)
                continue;
            for (const auto& voxel : AssembleSite(pool, site)) {
                if (voxel.position.x >= x && voxel.position.x <= x + 1 && voxel.position.z >= z &&
                    voxel.position.z <= z + 1)
                    return true;
            }
        }
    }
    return false;
}

void SHIELD_WorldSystem::StampStructuresIntoChunk(Luminumbra::Chunk& chunk,
                                                  const IVec3& base_pos) const {
    // Guard: only the full-res path (sdf_data populated). The step>1 coarse path
    // leaves sdf_data empty and carries no structure material (documented gap).
    if (!m_structures_enabled || m_structure_pools.empty() || chunk.sdf_data.empty()) {
        return;
    }

    const int size_x = CHUNK_SIZE_X + 1;
    const int size_y = CHUNK_SIZE_Y + 1;
    const int size_z = CHUNK_SIZE_Z + 1;
    const size_t padded_volume = static_cast<size_t>(size_x) * size_y * size_z;
    if (chunk.sdf_data.size() != padded_volume) {
        return; // defensive: mismatched lattice, do not stamp
    }

    // Chunk voxel-coordinate bounds (the padded lattice spans [base, base+SIZE]
    // inclusive; voxels owned by this chunk for stamping are [base, base+SIZE]
    // so shared boundary voxels are written consistently by each neighbour).
    const int min_x = base_pos.x;
    const int min_y = base_pos.y;
    const int min_z = base_pos.z;

    for (const World::StructureTemplatePool& pool : m_structure_pools) {
        if (!pool.ok()) {
            continue;
        }
        // Enumerate sites over the chunk X/Z AABB padded by the pool footprint,
        // so a structure whose voxels straddle the chunk border is seen here.
        const int pad = std::max(0, pool.footprint_radius);
        const std::vector<World::StructureSite> sites =
            World::SitesInArea(pool,
                               m_seed,
                               min_x - pad,
                               min_z - pad,
                               base_pos.x + CHUNK_SIZE_X + pad + 1,
                               base_pos.z + CHUNK_SIZE_Z + pad + 1);

        for (const World::StructureSite& enumerated : sites) {
            // Drop the site to a SINGLE integer floor of the surface height,
            // computed once per site so every chunk/path that touches this
            // structure agrees on its Y (determinism: identical across paths).
            const float surface = GetTerrainHeightAt(static_cast<float>(enumerated.origin.x),
                                                     static_cast<float>(enumerated.origin.z));
            if (surface < SEA_LEVEL) {
                continue; // no half-submerged structures (deterministic skip)
            }
            const int floor_y = static_cast<int>(std::floor(surface));

            World::StructureSite site = enumerated;
            site.origin.y = floor_y;
            const std::vector<World::StructureVoxel> voxels = AssembleSite(pool, site);

            for (const World::StructureVoxel& voxel : voxels) {
                // Only write voxels that fall inside this chunk's lattice. The
                // padded enumeration makes neighbouring chunks each own a
                // disjoint subset of a straddling structure (boundary-complete,
                // no double-stamp, order-independent).
                const int lx = voxel.position.x - min_x;
                const int ly = voxel.position.y - min_y;
                const int lz = voxel.position.z - min_z;
                if (lx < 0 || lx >= size_x || ly < 0 || ly >= size_y || lz < 0 || lz >= size_z) {
                    continue;
                }
                const size_t index = static_cast<size_t>(lx) + static_cast<size_t>(ly) * size_x +
                                     static_cast<size_t>(lz) * size_x * size_y;

                // Lazily allocate the material channel on first stamp (0 = Air
                // sentinel). Empty for non-structure chunks => byte-identical.
                if (chunk.material_data.empty()) {
                    chunk.material_data.assign(padded_volume, 0u);
                }
                chunk.sdf_data[index] = -1.0f; // solid
                chunk.material_data[index] = voxel.material;
            }
        }
    }
}

bool SHIELD_WorldSystem::scan_column_surface_breaks(
    i32 base_x,
    i32 base_z,
    std::array<bool, (CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Z + 1)>& column_has_break,
    SamplingCache& cache) const {
    column_has_break.fill(false);
    if (!m_params.caves_enabled || !m_params.surface_breaks_enabled ||
        m_params.feature_cell_size <= 0.0f) {
        return false;
    }
    constexpr int size_x = CHUNK_SIZE_X + 1;
    constexpr int size_z = CHUNK_SIZE_Z + 1;
    const float cs = m_params.feature_cell_size;
    const int min_cx = static_cast<int>(std::floor(static_cast<float>(base_x) / cs)) - 1;
    const int max_cx =
        static_cast<int>(std::floor(static_cast<float>(base_x + CHUNK_SIZE_X) / cs)) + 1;
    const int min_cz = static_cast<int>(std::floor(static_cast<float>(base_z) / cs)) - 1;
    const int max_cz =
        static_cast<int>(std::floor(static_cast<float>(base_z + CHUNK_SIZE_Z) / cs)) + 1;
    bool any_break = false;
    for (int cz = min_cz; cz <= max_cz; ++cz) {
        for (int cx = min_cx; cx <= max_cx; ++cx) {
            const SurfaceBreakFeature f = CachedSurfaceBreakCell(
                m_seed, cx, cz, m_params, cache.features, cache.work.surface_break_cells);
            if (!f.valid) {
                continue;
            }
            const float r2 = f.radius * f.radius;
            for (int z = 0; z < size_z; ++z) {
                const float ddz = static_cast<float>(base_z + z) - f.center_z;
                const float ddz2 = ddz * ddz;
                if (ddz2 >= r2) {
                    continue;
                }
                for (int x = 0; x < size_x; ++x) {
                    const float ddx = static_cast<float>(base_x + x) - f.center_x;
                    if (ddx * ddx + ddz2 < r2) {
                        column_has_break[static_cast<std::size_t>(x) +
                                         static_cast<std::size_t>(z) * size_x] = true;
                        any_break = true;
                    }
                }
            }
        }
    }
    return any_break;
}

void SHIELD_WorldSystem::populate_chunk_sdf(
    Luminumbra::Chunk& chunk,
    std::span<const float> shaped_heights,
    const std::array<bool, (CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Z + 1)>& column_has_break,
    bool any_surface_break,
    float max_terrain_h,
    SamplingCache& cache,
    ChunkSdfScratch& scratch,
    bool stamp_structures,
    bool write_heightmap) const {
    const IVec3 coords = chunk.get_coords();
    const IVec3 base_pos = coords * IVec3(CHUNK_SIZE_X, CHUNK_SIZE_Y, CHUNK_SIZE_Z);
    const int size_x = CHUNK_SIZE_X + 1;
    const int size_y = CHUNK_SIZE_Y + 1;
    const int size_z = CHUNK_SIZE_Z + 1;
    const size_t padded_volume = static_cast<size_t>(size_x) * size_y * size_z;

    chunk.sdf_data.resize(padded_volume);
    if (write_heightmap) {
        chunk.heightmap_data.assign(shaped_heights.begin(), shaped_heights.end());
    }

    int deep_cave_y_count = 0;
    if (m_params.caves_enabled) {
        const float cutoff = max_terrain_h - kCaveSurfaceCapDepth;
        if (static_cast<float>(base_pos.y) < cutoff) {
            const int max_y = static_cast<int>(std::floor(cutoff)) - base_pos.y;
            deep_cave_y_count = std::clamp(max_y + 1, 0, size_y);
        }
    }

    if (deep_cave_y_count > 0) {
        const size_t cave_volume =
            static_cast<size_t>(size_x) * static_cast<size_t>(deep_cave_y_count) * size_z;
        scratch.cave_noise.resize(cave_volume);
        scratch.spaghetti_noise.resize(cave_volume);
        scratch.worley_noise.resize(cave_volume);
        m_cave_generator->GenUniformGrid3D(scratch.cave_noise.data(),
                                           base_pos.x,
                                           base_pos.y,
                                           base_pos.z,
                                           size_x,
                                           deep_cave_y_count,
                                           size_z,
                                           m_params.cave_frequency,
                                           m_seed + 1);
        m_spaghetti_generator->GenUniformGrid3D(scratch.spaghetti_noise.data(),
                                                base_pos.x,
                                                base_pos.y,
                                                base_pos.z,
                                                size_x,
                                                deep_cave_y_count,
                                                size_z,
                                                m_params.spaghetti_frequency,
                                                m_seed + 20);
        m_worley_generator->GenUniformGrid3D(scratch.worley_noise.data(),
                                             base_pos.x,
                                             base_pos.y,
                                             base_pos.z,
                                             size_x,
                                             deep_cave_y_count,
                                             size_z,
                                             m_params.worley_frequency,
                                             m_seed + 21);
    }

    const bool slab_has_any_caves =
        m_params.caves_enabled && (deep_cave_y_count > 0 || any_surface_break);
    if (!slab_has_any_caves) {
        float* sdf_out = chunk.sdf_data.data();
        for (int z = 0; z < size_z; ++z) {
            const size_t z_offset = static_cast<size_t>(z) * size_x;
            for (int y = 0; y < size_y; ++y) {
                const float current_world_y = static_cast<float>(base_pos.y + y);
                for (int x = 0; x < size_x; ++x) {
                    *sdf_out++ =
                        current_world_y - shaped_heights[static_cast<size_t>(x) + z_offset];
                }
            }
        }
    } else {
        for (int z = 0; z < size_z; ++z) {
            const size_t z_offset = static_cast<size_t>(z) * size_x;
            const size_t sdf_z_offset = static_cast<size_t>(z) * size_x * size_y;
            const size_t cave_z_offset =
                static_cast<size_t>(z) * size_x * static_cast<size_t>(deep_cave_y_count);
            for (int y = 0; y < size_y; ++y) {
                const float current_world_y = static_cast<float>(base_pos.y + y);
                const size_t yz_offset = static_cast<size_t>(y) * size_x + sdf_z_offset;
                const bool in_deep_grid = y < deep_cave_y_count;
                const size_t cave_yz_offset = static_cast<size_t>(y) * size_x + cave_z_offset;
                for (int x = 0; x < size_x; ++x) {
                    const size_t index_2d = static_cast<size_t>(x) + z_offset;
                    const size_t sdf_idx = static_cast<size_t>(x) + yz_offset;
                    const float terrain_h = shaped_heights[index_2d];
                    float terrain_density = current_world_y - terrain_h;
                    const bool has_break = column_has_break[index_2d];
                    if (in_deep_grid) {
                        const SurfaceBreakSample sb =
                            has_break
                                ? sample_surface_breaks(Vec3(static_cast<float>(base_pos.x + x),
                                                             current_world_y,
                                                             static_cast<float>(base_pos.z + z)),
                                                        terrain_h,
                                                        &cache)
                                : SurfaceBreakSample{kCaveSurfaceCapDepth, 0.0f};
                        if (cave_surface_blend(terrain_density, sb.effective_cap) == 0.0f) {
                            if (sb.carve > 0.0f) {
                                terrain_density =
                                    m_params.surface_sampling_revision >= kClimateTerrainRevision
                                        ? terrain_density + sb.carve
                                        : exp_smax(terrain_density,
                                                   -sb.carve,
                                                   m_params.carve_smoothness);
                            }
                        } else {
                            const size_t cave_idx = static_cast<size_t>(x) + cave_yz_offset;
                            terrain_density = CombineCaveDensity(m_params,
                                                                 terrain_density,
                                                                 sb.effective_cap,
                                                                 sb.carve,
                                                                 scratch.cave_noise[cave_idx],
                                                                 scratch.spaghetti_noise[cave_idx],
                                                                 scratch.worley_noise[cave_idx]);
                        }
                    } else if (has_break) {
                        const Vec3 wp(static_cast<float>(base_pos.x + x),
                                      current_world_y,
                                      static_cast<float>(base_pos.z + z));
                        const SurfaceBreakSample sb = sample_surface_breaks(wp, terrain_h, &cache);
                        terrain_density =
                            EvaluateCaveDensity(wp, terrain_density, sb.effective_cap, sb.carve);
                    }
                    chunk.sdf_data[sdf_idx] = terrain_density;
                }
            }
        }
    }

    if (stamp_structures) {
        StampStructuresIntoChunk(chunk, base_pos);
    }
    chunk.mark_sdf_generated_current_params();
    chunk.clear_voxel_data_dirty_after_generation();
}

void SHIELD_WorldSystem::GenerateChunkData(Luminumbra::Chunk& chunk, int target_step) const {
    const IVec3 coords = chunk.get_coords();
    const IVec3 base_pos = coords * IVec3(CHUNK_SIZE_X, CHUNK_SIZE_Y, CHUNK_SIZE_Z);
    const int size_x = CHUNK_SIZE_X + 1;
    const int size_z = CHUNK_SIZE_Z + 1;

    //  SDF skip: chunks generated for a coarse meshing step (> 1) are
    // only ever meshed by GenerateCoarseHeightfieldTerrain (which samples
    // GetTerrainHeightAt analytically) and by the seam-fallback face patches
    // (which read terrain density derived from heightmap_data). Neither reads
    // the interior 17^3 SDF, so generate only the 17x17 heightmap: no SDF
    // allocation (19.65 KB/chunk) and no 3D cave-noise grid. Cave carving is
    // surface-capped at 18 m depth (kCaveSurfaceCapDepth), so every face SDF
    // value within the seam fallback's +-0.75 near-surface band equals the
    // pure terrain density (y - heightmap) exactly - the heightmap IS the
    // boundary-face band for seam purposes.
    if (target_step > 1) {
        chunk.sdf_data.clear();
        chunk.sdf_data.shrink_to_fit();

        const size_t heightmap_size = static_cast<size_t>(size_x) * size_z;
        chunk.heightmap_data.resize(heightmap_size);

        // The grid helper uses the same shaped height definition as scalar sampling.
        ComputeShapedHeightGrid(
            base_pos.x, base_pos.z, size_x, size_z, chunk.heightmap_data.data());
        chunk.mark_sdf_generated_current_params();
        chunk.clear_voxel_data_dirty_after_generation();
        return;
    }

    const size_t heightmap_size = static_cast<size_t>(size_x) * size_z;
    std::array<float, (CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Z + 1)> shaped_heights{};
    ComputeShapedHeightGrid(base_pos.x, base_pos.z, size_x, size_z, shaped_heights.data());
    float max_terrain_h = shaped_heights[0];
    for (size_t i = 1; i < heightmap_size; ++i) {
        max_terrain_h = std::max(max_terrain_h, shaped_heights[i]);
    }
    SamplingCache cache;
    ChunkSdfScratch scratch;
    std::array<bool, (CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Z + 1)> column_has_break{};
    const bool any_surface_break =
        scan_column_surface_breaks(base_pos.x, base_pos.z, column_has_break, cache);
    populate_chunk_sdf(
        chunk, shaped_heights, column_has_break, any_surface_break, max_terrain_h, cache, scratch);
}

std::shared_ptr<HighWaterSeedInputs>
SHIELD_WorldSystem::request_water_seed_inputs(Chunk& chunk) const {
    // A staged payload is read only by WaterSystem::update's per-chunk initialization, which
    // returns first whenever regional scheduling owns water (the shipped default). Staging it
    // there is dead work: about two thousand height and water-level samples per column and
    // ~2 KiB kept on every chunk. The payload only ever saved sampling, so skipping it cannot
    // change any generated or simulated value.
    if (!m_water_system || m_water_system->regional_scheduling() || !m_params.lakes_enabled ||
        m_water_system->sim_resolution() != HighWaterSeedInputs::kResolution ||
        chunk.has_water_sim.load(std::memory_order_acquire)) {
        return {};
    }
    const WaterSeedGeneration generation{water_seed_terrain_generation(),
                                         chunk.water_seed_edit_generation()};
    const auto* prepared = chunk.water_seed_inputs();
    if (prepared && prepared->generation == generation &&
        prepared->ready_for(HighWaterSeedInputs::kResolution)) {
        return {}; // A later mesh job must not replace an already prepared payload.
    }
    auto inputs = std::make_shared<HighWaterSeedInputs>();
    inputs->generation = generation;
    chunk.stage_water_seed_inputs(inputs);
    return inputs;
}

JobHandle
SHIELD_WorldSystem::dispatch_generation_jobs(const std::vector<IVec3>& chunks_to_generate) {
    // Coordinate-only callers (initial world load, regeneration, tests,
    // persistence) always want full voxel generation.
    std::vector<ChunkGenerationRequest> requests;
    requests.reserve(chunks_to_generate.size());
    for (const IVec3& coords : chunks_to_generate) {
        requests.push_back({coords, 1});
    }
    return dispatch_generation_jobs(requests);
}

JobHandle SHIELD_WorldSystem::dispatch_generation_jobs(
    const std::vector<ChunkGenerationRequest>& chunks_to_generate) {
    const Persistence::WorldSaveService::ChunkReadBatch durable_reads;
    if (m_durable_read_failed)
        return {};
    // dispatch APPENDS a batch to the lane FIFO (the old
    // refuse-while-active head guard is gone — the scheduler's budget gate
    // already prevents scheduling-path double-dispatch, boot-path callers
    // dispatch-then-wait, and multi-batch flight is the queue's design).
    StreamingState::GenerationBatch batch;
    batch.due_tick =
        m_current_sim_tick >= 0 ? m_current_sim_tick + kActivationPipelineLatencyTicks : -1;
    std::vector<Luminumbra::Job> jobs;
    for (const auto& request : chunks_to_generate) {
        const IVec3 coords = request.coords;
        const auto in_progress = m_streaming_state.chunks.find(Chunk::calculate_id(coords));
        if (in_progress != m_streaming_state.chunks.end() && in_progress->second &&
            (in_progress->second->has_water_authority() ||
             in_progress->second->has_pending_water_retirement()) &&
            in_progress->second->get_state() == ChunkState::Loading) {
            continue; // an in-place backfill already owns these terrain buffers
        }
        if (m_durable_residency) {
            restore_authoritative_chunk(coords);
            if (m_durable_read_failed)
                break; // publish any earlier admitted jobs instead of stranding Loading chunks
            // Restored water-only owners and migration retirements still need
            // terrain. Generate into their existing storage below.
        }
        // Chunks restored from a world save (or already generated) carry
        // populated voxel data, possibly with player edits; regeneration would
        // clobber those edits. Generation is a pure function of seed/params,
        // so skipping any chunk that already has voxel data (full SDF or the
        // surface-band heightmap) is a no-op for untouched chunks and the
        // load/generation contract for saved ones. A surface-band chunk later
        // promoted to LOD0 gets its full SDF via the  promotion lane.
        const auto existing = m_streaming_state.chunks.find(Chunk::calculate_id(coords));
        if (existing != m_streaming_state.chunks.end() && existing->second &&
            (!existing->second->sdf_data.empty() || !existing->second->heightmap_data.empty())) {
            continue;
        }

        auto chunk = existing != m_streaming_state.chunks.end() && existing->second &&
                             (existing->second->has_water_authority() ||
                              existing->second->has_pending_water_retirement())
                         ? existing->second
                         : std::make_shared<Luminumbra::Chunk>(coords);
        set_renderable_chunk_state(*chunk, Luminumbra::ChunkState::Loading);
        invalidate_renderable_chunks();
        m_streaming_state.chunks[chunk->get_id()] = chunk;
        m_activation_index.insert(chunk);
        invalidate_column_water_mesh(*chunk);
        note_digest_chunk(chunk, false, true);

        const int target_step = request.target_step;
        chunk->pending_generation_ready.store(false, std::memory_order_release);
        batch.chunks.push_back(chunk);
        const auto seed_inputs = request_water_seed_inputs(*chunk);
        jobs.emplace_back([this, chunk, target_step, seed_inputs]() {
            const auto worldgen_scope = acquire_worldgen_sample_scope(); //
            GenerateChunkData(*chunk, target_step);
            if (seed_inputs && seed_inputs->generation.terrain == water_seed_terrain_generation()) {
                ComputeHighWaterSeedColumn(
                    *seed_inputs, chunk->get_coords(), WaterSeedSite::GenerationJob);
            }
            // stage completion only — the MAIN thread flips
            // Loading→Idle in publish_completed_generation_jobs, so chunk
            // lifecycle is never a worker-timing side effect.
            chunk->pending_generation_ready.store(true, std::memory_order_release);
        });
    }

    // Both execution backends retain the original dispatch tick until publication.
    batch.due_tick =
        m_current_sim_tick >= 0 ? m_current_sim_tick + kActivationPipelineLatencyTicks : -1;
    if (m_job_system && !jobs.empty()) {
        batch.handle = m_job_system->dispatch_batch(jobs);
        const JobHandle handle = batch.handle;
        m_streaming_state.generation_batches.push_back(std::move(batch));
        return handle;
    }
    if (!jobs.empty()) {
        for (auto& job : jobs) {
            job();
        }
        m_streaming_state.generation_batches.push_back(std::move(batch));
        publish_completed_generation_jobs(/*force=*/false);
    }
    return {}; // inline execution, or every request was already generated
}

bool SHIELD_WorldSystem::deferred_meshing_pending() const {
    return m_deferred_meshing_cursor < m_deferred_meshing.size();
}

SHIELD_WorldSystem::MeshingDispatchResult SHIELD_WorldSystem::dispatch_deferred_meshing() {
    const auto result = dispatch_meshing_jobs(
        std::span<const MeshingWorkItem>(m_deferred_meshing).subspan(m_deferred_meshing_cursor),
        m_deferred_meshing_due_tick);
    m_deferred_meshing_cursor += result.consumed;
    if (!deferred_meshing_pending()) {
        m_deferred_meshing.clear();
        m_deferred_meshing_cursor = 0;
        m_deferred_meshing_due_tick = -1;
    }
    return result;
}

SHIELD_WorldSystem::MeshingDispatchResult
SHIELD_WorldSystem::dispatch_meshing_jobs(std::span<const MeshingWorkItem> chunks_to_mesh,
                                          std::int64_t due_tick) {
    const MeshingSnapshotPass snapshot_pass(m_last_meshing_snapshot_bytes,
                                            m_meshing_snapshot_pass_active);
    process_completed_meshing_jobs(/*force=*/false);
    //  5b: refuse by FIFO depth (deterministic), not by raw job
    // activity. Unconsumed descriptors stay queued for a later bounded pass.
    const auto batch_depth = m_streaming_state.meshing_batches.size();
    // If every ordinary batch is due after a pending promotion, retain one
    // of the nine slots for stage B. Batches due by the promotion tick can
    // fill the lane: activate_due drains them before completing the handoff.
    if (batch_depth >= kMaxMeshingBatchesInFlight ||
        (batch_depth + 1u >= kMaxMeshingBatchesInFlight && promotion_pipeline_pending() &&
         due_tick > m_streaming_state.promotion_due_tick &&
         m_streaming_state.meshing_batches.front().due_tick >
             m_streaming_state.promotion_due_tick)) {
        return {};
    }

    //  ( step 1): LOD0 promotions of chunks without a full
    // voxel field ride the sim-truth PROMOTION lane — stage A generates the
    // field, the main thread publishes it, and only then is the render mesh
    // dispatched back through here (stage B, re-classifying as non-promotion
    // because the live sdf_data is full by then). Meshing never generates.
    // Classification happens HERE on the main thread (sdf_data is main-thread-
    // owned between dispatch and job start, so the value matches what the old
    // in-job test read).: a non-empty but WRONG-SIZED
    // sdf_data (corrupt save / stale coarse producer) must never be copied
    // into the unit-step polygonise — its corner indexing assumes the full
    // (CHUNK+1)^3 lattice and would read out of bounds; it re-routes through
    // the promotion lane to regenerate (mirrors the EnsureSurfaceReadyNear
    // guard; generation is a pure function of seed/params, so this is
    // hash-neutral for valid worlds).
    std::vector<MeshingWorkItem> promotion_items;
    std::vector<MeshingWorkItem> mesh_items;
    mesh_items.reserve(chunks_to_mesh.size());
    std::size_t reserved_bytes = m_last_meshing_snapshot_bytes;
    std::size_t consumed = 0;
    // The existing candidate-count cap bounds classification; this byte budget
    // additionally bounds all bulk copies, including inline promotion re-entry.
    for (const MeshingWorkItem& work_item : chunks_to_mesh) {
        const auto live = m_streaming_state.chunks.find(work_item.chunk->get_id());
        if (live == m_streaming_state.chunks.end() || live->second != work_item.chunk ||
            work_item.chunk->pending_lod.load(std::memory_order_acquire) >= 0) {
            ++consumed;
            continue;
        }
        const int step = get_lod_step_for_level(work_item.lod_level);
        const bool has_malformed_sdf = work_item.terrain_mesh_required &&
                                       !work_item.chunk->sdf_data.empty() &&
                                       work_item.chunk->sdf_data.size() != kFullSdfLattice;
        const bool needs_sim_truth = work_item.terrain_mesh_required && step <= 1 &&
                                     work_item.chunk->sdf_data.size() != kFullSdfLattice;
        const bool terrain_authority = work_item.chunk->has_terrain_authority();
        if (terrain_authority &&
            (has_malformed_sdf || needs_sim_truth ||
             (work_item.terrain_mesh_required && work_item.chunk->sdf_data.empty() &&
              work_item.chunk->heightmap_data.size() != kHeightmapCells))) {
            ++consumed;
            continue;
        }
        const bool promotion_required =
            !terrain_authority && (needs_sim_truth || has_malformed_sdf);
        if (promotion_required && promotion_pipeline_pending()) {
            break;
        }
        const std::size_t snapshot_bytes =
            promotion_required ? kMaxMeshingSnapshotBytes
                               : MeshingSnapshotBytes(*work_item.chunk,
                                                      work_item.terrain_mesh_required,
                                                      column_water_mesh_source(*work_item.chunk));
        if (snapshot_bytes > kMeshingSnapshotByteBudget - reserved_bytes) {
            // Leave the sorted suffix untouched: no flags, versions or pending-LOD
            // reservations change. A fresh pass always fits one maximum-sized item.
            break;
        }
        reserved_bytes += snapshot_bytes;
        ++consumed;
        if (has_malformed_sdf) {
            LUMINUMBRA_CORE_WARN(
                "Meshing promotion: chunk ({},{},{}) has malformed sdf_data "
                "(size {} != full lattice {}) — regenerating instead of meshing it",
                work_item.chunk->get_coords().x,
                work_item.chunk->get_coords().y,
                work_item.chunk->get_coords().z,
                work_item.chunk->sdf_data.size(),
                kFullSdfLattice);
        }
        (promotion_required ? promotion_items : mesh_items).push_back(work_item);
    }
    // Guard: only hand items to the promotion lane when its whole pipeline is
    // idle. This makes the stage-B re-entry into dispatch_meshing_jobs
    // structurally impossible mid-dispatch (the publish inside
    // dispatch_promotion_jobs' head can only ever see empty state from here),
    // rather than relying on the caller-side scheduling gate alone. Refused
    // items re-candidate on a later pass — the meshing lane's semantics.
    std::size_t admitted_promotions = 0;
    if (!promotion_items.empty() && !promotion_pipeline_pending()) {
        admitted_promotions = dispatch_promotion_jobs(promotion_items, due_tick);
    }
    if (mesh_items.empty()) {
        const auto submitted = static_cast<std::size_t>(std::count_if(
            promotion_items.begin(), promotion_items.end(), [](const MeshingWorkItem& item) {
                return item.current_candidate;
            }));
        return {admitted_promotions, consumed, admitted_promotions == 0 ? 0 : submitted};
    }

    // Transition masks travel with the finite scheduler prefix. Subpasses
    // never rescan the world; later scheduler passes detect newly arrived seams.
    // Near-field hole-fill candidates (no active mesh yet, capped prefix of
    // the sorted batch) ride the High job lane so visible gaps close ahead of
    // bulk meshing, generation, and LOD/water remeshes; everything else stays
    // on the Normal lane. The sort in update already places the hole-fill
    // prefix first, so this mirrors the existing priority order.
    std::vector<Luminumbra::Job> high_priority_jobs;
    std::vector<Luminumbra::Job> normal_priority_jobs;
    // Build this dispatch's batch record locally; insert it in stable due
    // order below. Stage B can arrive after ordinary batches due later.
    // The due stamp (5a-3)
    // is inert until the barrier swap; -1 = publish-when-drained (client).
    StreamingState::MeshingBatch mesh_batch;
    mesh_batch.due_tick = due_tick;
    mesh_batch.chunks.reserve(mesh_items.size());
    for (const MeshingWorkItem& work_item : mesh_items) {
        auto& chunk = work_item.chunk;
        const int lod_level = work_item.lod_level;
        const bool terrain_mesh_required = work_item.terrain_mesh_required;
        const int step = get_lod_step_for_level(lod_level);
        const bool has_active_mesh =
            chunk->get_state() == Luminumbra::ChunkState::Ready && HasRenderableGeometry(*chunk);

        // Water-only work preserves terrain readiness even when both published
        // meshes are empty. Dry remeshes must not churn the renderable view.
        if (terrain_mesh_required && !has_active_mesh) {
            set_renderable_chunk_state(*chunk, Luminumbra::ChunkState::Meshing);
        }
        chunk->pending_mesh_vertices.clear();
        chunk->pending_mesh_indices.clear();
        chunk->pending_water_mesh_vertices.clear();
        chunk->pending_water_mesh_indices.clear();
        chunk->pending_mesh_ready.store(false, std::memory_order_release);
        chunk->pending_water_mesh_generated.store(false, std::memory_order_release);
        chunk->pending_mesh_failed.store(false, std::memory_order_release);
        chunk->pending_lod.store(lod_level, std::memory_order_release);
        m_activation_index.observe_lifecycle(*chunk);

        const auto transition_faces = terrain_mesh_required && step > 1
                                          ? work_item.transition_faces
                                          : Luminumbra::World::MarchingCubes::kNoTransitionFaces;
        // Snapshot every mutable chunk input before enqueueing. Water keeps advancing
        // while batches are pending; workers must never read its live vectors.
        auto scratch_owner = std::make_shared<Luminumbra::Chunk>(chunk->get_coords());
        auto& snapshot = *scratch_owner;
        const auto& water_source = column_water_mesh_source(*chunk);
        m_last_meshing_snapshot_bytes +=
            MeshingSnapshotBytes(*chunk, terrain_mesh_required, water_source);
        snapshot.water_mesh_min_y = chunk->water_mesh_min_y;
        snapshot.water_mesh_max_y = chunk->water_mesh_max_y;
        snapshot.water_mesh_inputs_captured = true;
        snapshot.water_mesh_owner_version = chunk->water_mesh_owner_version;
        snapshot.water_mesh_ring_version = chunk->water_mesh_ring_version;
        snapshot.water_mesh_source_id = water_source.get_id();
        const int resolution =
            water_source.current_water_resolution.load(std::memory_order_acquire);
        snapshot.current_water_resolution.store(resolution, std::memory_order_release);
        // Water snapshots are bounded by the maximum 32*32 simulation grid.
        // Validate before multiplying or copying, including corrupt saved metadata.
        if (resolution > 1 && resolution <= 32) {
            const auto cells =
                static_cast<std::size_t>(resolution) * static_cast<std::size_t>(resolution);
            const auto copy_mirror = [cells](const auto& source, auto& destination) {
                destination.assign(source.begin(),
                                   source.begin() +
                                       static_cast<std::ptrdiff_t>(std::min(cells, source.size())));
            };
            copy_mirror(water_source.water_level_data, snapshot.water_level_data);
            copy_mirror(water_source.water_flow_data, snapshot.water_flow_data);
            copy_mirror(water_source.water_sim_terrain_height, snapshot.water_sim_terrain_height);
            // The mesher uses depth only for an exact grid; missing, partial
            // and oversized grids all use the procedural-height fallback.
            if (water_source.water_depth_mm.size() == cells) {
                snapshot.water_depth_mm = water_source.water_depth_mm;
            }
            snapshot.has_water_sim.store(water_source.has_water_sim.load(std::memory_order_acquire),
                                         std::memory_order_release);
            capture_water_mesh_ring(*chunk,
                                    resolution,
                                    snapshot.water_mesh_ring_level,
                                    snapshot.water_mesh_ring_depth_mm);
        }
        const u32 voxel_revision = chunk->voxel_revision();
        if (terrain_mesh_required) {
            // Classification above guarantees an empty or exact full lattice.
            // Each terrain channel is bounded by one chunk's padded lattice.
            snapshot.sdf_data = chunk->sdf_data;
            if (chunk->heightmap_data.size() == kHeightmapCells) {
                snapshot.heightmap_data = chunk->heightmap_data;
            }
            if (chunk->material_data.size() == kFullSdfLattice) {
                snapshot.material_data = chunk->material_data;
            }
            snapshot.near_terrain_snapshot.store(
                CaptureNearTerrainMeshEvidence(
                    *this, *chunk, step, chunk->mesh_version.load(std::memory_order_acquire) + 1u),
                std::memory_order_release);
        }
        mesh_batch.chunks.push_back({chunk,
                                     terrain_mesh_required,
                                     transition_faces,
                                     scratch_owner,
                                     chunk->mesh_version.load(std::memory_order_acquire),
                                     chunk->water_mesh_version.load(std::memory_order_acquire),
                                     chunk->water_seed_edit_generation(),
                                     voxel_revision});

        // Reuse this admitted job for restored/edited chunks that skipped generation.
        // Only the owner touches the staged handle. Workers retain private output,
        // at most two 256-float arrays per already bounded meshing candidate.
        const auto seed_inputs = request_water_seed_inputs(*chunk);
        auto& lane_jobs = work_item.high_priority ? high_priority_jobs : normal_priority_jobs;
        lane_jobs.emplace_back([this,
                                chunk,
                                seed_inputs,
                                scratch_owner = std::move(scratch_owner),
                                step,
                                transition_faces,
                                terrain_mesh_required]() {
            try {
                // World samplers read seed/params/noise only. Their setters drain the
                // streaming lanes before mutation; the epoch scope also protects noise.
                // SetWaterSystem likewise drains meshing before replacing the pointer.
                const auto worldgen_scope = acquire_worldgen_sample_scope();
                auto& scratch = *scratch_owner;
                if (seed_inputs &&
                    seed_inputs->generation.terrain == water_seed_terrain_generation()) {
                    ComputeHighWaterSeedColumn(
                        *seed_inputs, scratch.get_coords(), WaterSeedSite::MeshingScratch);
                }
                if (terrain_mesh_required) {
                    // 1. Generate the terrain mesh from the SDF data into a scratch chunk.
                    Luminumbra::World::MarchingCubes::PolygoniseTerrain(*this, scratch, 0.0f, step);
                    Luminumbra::World::MarchingCubes::AddBoundaryTransitionSkirts(
                        scratch, step, transition_faces);
                }

                // Terrain mesh generation debug logging removed to prevent segfault

                // 2. Generate the water surface mesh if the water system exists
                if (m_water_system) {
                    // Only generate high-detail water mesh for highest LOD terrain
                    if (step <= 1) {
                        Luminumbra::World::MarchingCubes::GenerateWaterMesh(
                            *m_water_system, *this, scratch);
                    } else {
                        scratch.water_mesh_vertices.clear();
                        scratch.water_mesh_indices.clear();
                        scratch.water_mesh_generated.store(false, std::memory_order_release);
                    }
                }

                if (terrain_mesh_required) {
                    const auto evidence =
                        scratch.near_terrain_snapshot.load(std::memory_order_acquire);
                    if (evidence) {
                        scratch.near_terrain_snapshot.store(
                            World::CompleteNearTerrainMeshSnapshot(*evidence, scratch.sdf_data),
                            std::memory_order_release);
                    }
                    chunk->pending_mesh_vertices = std::move(scratch.mesh_vertices);
                    chunk->pending_mesh_indices = std::move(scratch.mesh_indices);
                }
                chunk->pending_water_mesh_vertices = std::move(scratch.water_mesh_vertices);
                chunk->pending_water_mesh_indices = std::move(scratch.water_mesh_indices);
                chunk->pending_water_mesh_generated.store(scratch.water_mesh_generated.load(),
                                                          std::memory_order_release);
                chunk->pending_mesh_ready.store(true, std::memory_order_release);

                // Job completion debug logging removed to prevent segfault
            } catch (const std::exception& e) {
                LUMINUMBRA_CORE_ERROR("MESHING JOB CRASH: Chunk ({},{},{}) failed: {}",
                                      chunk->get_coords().x,
                                      chunk->get_coords().y,
                                      chunk->get_coords().z,
                                      e.what());
                chunk->pending_mesh_failed.store(true, std::memory_order_release);
            } catch (...) {
                LUMINUMBRA_CORE_ERROR(
                    "MESHING JOB CRASH: Chunk ({},{},{}) failed with unknown exception",
                    chunk->get_coords().x,
                    chunk->get_coords().y,
                    chunk->get_coords().z);
                chunk->pending_mesh_failed.store(true, std::memory_order_release);
            }
        });
    }
    if (m_job_system && (!high_priority_jobs.empty() || !normal_priority_jobs.empty())) {
        if (!high_priority_jobs.empty()) {
            mesh_batch.handle_high =
                m_job_system->dispatch_batch(high_priority_jobs, JobPriority::High);
        }
        if (!normal_priority_jobs.empty()) {
            mesh_batch.handle = m_job_system->dispatch_batch(normal_priority_jobs);
        }
    } else {
        for (auto& job : high_priority_jobs) {
            job();
        }
        for (auto& job : normal_priority_jobs) {
            job();
        }
    }
    // At most nine records: insertion moves only bounded batch descriptors,
    // never chunk buffers. upper_bound preserves dispatch order for equal ticks,
    // including unticked (-1) client batches.
    auto& batches = m_streaming_state.meshing_batches;
    const auto position =
        std::upper_bound(batches.begin(),
                         batches.end(),
                         due_tick,
                         [](std::int64_t due, const StreamingState::MeshingBatch& batch) {
                             return due < batch.due_tick;
                         });
    batches.insert(position, std::move(mesh_batch));
    if (!m_job_system) {
        process_completed_meshing_jobs(/*force=*/false);
    }
    const auto candidate_count = [](const std::vector<MeshingWorkItem>& items) {
        return static_cast<std::size_t>(
            std::count_if(items.begin(), items.end(), [](const MeshingWorkItem& item) {
                return item.current_candidate;
            }));
    };
    return {admitted_promotions + mesh_items.size(),
            consumed,
            candidate_count(mesh_items) +
                (admitted_promotions == 0 ? 0 : candidate_count(promotion_items))};
}

bool SHIELD_WorldSystem::publish_front_meshing_batch(bool force) {
    // Publish EXACTLY the front batch once BOTH its job lanes have drained
    // (the pre-priority-lane all-or-nothing semantics, per batch) AND (in the
    // non-force regime) its due tick has arrived.
    if (m_streaming_state.meshing_batches.empty()) {
        return false;
    }
    auto& front_batch = m_streaming_state.meshing_batches.front();
    if (!force && front_batch.due_tick >= 0) {
        // activation queue: tick-stamped batches publish exclusively via activate_due /
        // force drains (see publish_front_generation_batch).
        return false;
    }
    if (has_active_job(front_batch.handle) || has_active_job(front_batch.handle_high)) {
        return false;
    }

    // Results are published only once BOTH lanes of this dispatch finished,
    // keeping the pre-priority-lane all-or-nothing semantics per batch.
    for (const auto& job_chunk : front_batch.chunks) {
        const auto& chunk = job_chunk.chunk;
        if (!chunk) {
            continue;
        }

        const int completed_lod = chunk->pending_lod.load(std::memory_order_acquire);
        const bool mesh_ready = chunk->pending_mesh_ready.load(std::memory_order_acquire);
        const bool mesh_failed = chunk->pending_mesh_failed.load(std::memory_order_acquire);

        const auto resident = m_streaming_state.chunks.find(chunk->get_id());
        const bool current_owner =
            resident != m_streaming_state.chunks.end() && resident->second == chunk;
        const bool terrain_current =
            chunk->mesh_version.load(std::memory_order_acquire) == job_chunk.mesh_version &&
            chunk->voxel_revision() == job_chunk.voxel_revision &&
            chunk->water_seed_edit_generation() == job_chunk.terrain_edit_generation;
        const bool water_owner_current =
            chunk->water_mesh_min_y == job_chunk.scratch->water_mesh_min_y &&
            chunk->water_mesh_max_y == job_chunk.scratch->water_mesh_max_y &&
            chunk->water_mesh_owner_version == job_chunk.scratch->water_mesh_owner_version &&
            column_water_mesh_source(*chunk).get_id() == job_chunk.scratch->water_mesh_source_id;
        const bool water_current = chunk->water_mesh_version.load(std::memory_order_acquire) ==
                                   job_chunk.water_mesh_version;
        if (mesh_ready && !mesh_failed && current_owner) {
            if (job_chunk.terrain_mesh_required && terrain_current) {
                //  ( step 1): the LOD0-promotion backfill
                // publish that used to live here moved to
                // process_completed_promotion_jobs — the meshing lane is
                // render-only and never writes sim truth.
                m_renderable_chunks_dirty.store(true, std::memory_order_release);
                chunk->mesh_vertices = std::move(chunk->pending_mesh_vertices);
                chunk->mesh_indices = std::move(chunk->pending_mesh_indices);
                chunk->current_lod.store(completed_lod, std::memory_order_release);
                chunk->applied_transition_faces.store(job_chunk.transition_faces,
                                                      std::memory_order_release);
                chunk->mesh_version++;
                chunk->near_terrain_snapshot.store(
                    job_chunk.scratch->near_terrain_snapshot.load(std::memory_order_acquire),
                    std::memory_order_release);
                chunk->has_collision.store(false, std::memory_order_release);
                //  a remesh / LOD0 promotion just cleared this chunk's collider, so
                // re-open the gated collision scan (Step 4) to rebuild it. Main-thread store.
                m_collision_pass_dirty = true;
            }
            // A terrain request must retain edit invalidation. Water-only work
            // consumes no voxel input and has its own mesh-version freshness.
            // Coarse heightmap terrain produces no water replacement. Its water
            // departure is published by the scheduler when the raw band changes.
            const bool replaces_water =
                water_owner_current &&
                (completed_lod == 0 || !HasAuthoritativeHeightmapOnly(*chunk));
            if (replaces_water && water_current &&
                (!job_chunk.terrain_mesh_required || terrain_current)) {
                if (chunk->water_mesh_vertices.empty() !=
                        chunk->pending_water_mesh_vertices.empty() ||
                    chunk->water_mesh_indices.empty() !=
                        chunk->pending_water_mesh_indices.empty()) {
                    notify_renderable_chunks_changed();
                }
                chunk->water_mesh_vertices = std::move(chunk->pending_water_mesh_vertices);
                chunk->water_mesh_indices = std::move(chunk->pending_water_mesh_indices);
                chunk->water_mesh_version++;
                // Publish the dispatch state, but retain any invalidation caused by
                // subsequent simulation ticks. Comparison is bounded by 32*32 cells;
                // malformed/oversized live grids cannot trigger an unbounded copy.
                const auto& snapshot = *job_chunk.scratch;
                const int resolution =
                    snapshot.current_water_resolution.load(std::memory_order_acquire);
                const auto cells = resolution > 1 && resolution <= 32
                                       ? static_cast<std::size_t>(resolution) *
                                             static_cast<std::size_t>(resolution)
                                       : 0u;
                const auto& water_source = column_water_mesh_source(*chunk);
                const bool water_unchanged =
                    water_source.current_water_resolution.load(std::memory_order_acquire) ==
                        resolution &&
                    water_source.has_water_sim.load(std::memory_order_acquire) ==
                        snapshot.has_water_sim.load(std::memory_order_acquire) &&
                    cells != 0u && snapshot.water_level_data.size() == cells &&
                    water_source.water_level_data.size() >= cells &&
                    std::equal(snapshot.water_level_data.begin(),
                               snapshot.water_level_data.end(),
                               water_source.water_level_data.begin()) &&
                    // Match depth availability as well as values. Unused tails
                    // and unavailable depth values cannot invalidate the mesh.
                    (water_source.water_depth_mm.size() == cells) ==
                        !snapshot.water_depth_mm.empty() &&
                    std::equal(snapshot.water_depth_mm.begin(),
                               snapshot.water_depth_mm.end(),
                               water_source.water_depth_mm.begin());
                // A neighbour border change after dispatch keeps the wake as well.
                const bool ring_unchanged =
                    chunk->water_mesh_ring_version == snapshot.water_mesh_ring_version;
                chunk->water_mesh_generated.store(
                    water_unchanged && ring_unchanged &&
                        chunk->pending_water_mesh_generated.load(std::memory_order_acquire),
                    std::memory_order_release);
                if (water_unchanged && ring_unchanged) {
                    chunk->water_mesh_dirty_ticks = 0;
                }
            }
        }
        // Water-only publication leaves terrain's invalid LOD untouched. Keep
        // its retry alive even when the water invalidation has been retired.
        if (current_owner && chunk->current_lod.load(std::memory_order_acquire) < 0) {
            m_last_pass_drained = false;
        }
        // A changed water owner already published its empty replacement and
        // advanced the version; the rejected water-only job is still settled.
        const bool published = mesh_ready && !mesh_failed && current_owner &&
                               ((job_chunk.terrain_mesh_required && terrain_current) ||
                                ((water_current || !water_owner_current) &&
                                 (!job_chunk.terrain_mesh_required || terrain_current)));
        if (published || HasRenderableGeometry(*chunk)) {
            set_renderable_chunk_state(*chunk, Luminumbra::ChunkState::Ready);
        } else {
            set_renderable_chunk_state(*chunk, Luminumbra::ChunkState::Idle);
        }
        if (chunk->get_state() == Luminumbra::ChunkState::Ready) {
            shadow_note_ready(chunk->get_id()); //  shadow: first-activation latency
        }

        chunk->pending_mesh_vertices.clear();
        chunk->pending_mesh_indices.clear();
        chunk->pending_water_mesh_vertices.clear();
        chunk->pending_water_mesh_indices.clear();
        // pending_sdf/heightmap/material_data are promotion-lane
        // staging now — the meshing lane neither writes nor clears them.
        chunk->pending_mesh_ready.store(false, std::memory_order_release);
        chunk->pending_water_mesh_generated.store(false, std::memory_order_release);
        chunk->pending_mesh_failed.store(false, std::memory_order_release);
        chunk->pending_lod.store(-1, std::memory_order_release);
        m_activation_index.observe_lifecycle(*chunk);
    }

    m_streaming_state.meshing_batches.pop_front();
    return true;
}

void SHIELD_WorldSystem::process_completed_meshing_jobs(bool force) {
    // Drain publishable front batches in stable due order. Both job lanes must
    // finish before publication; explicit force drains ignore tick stamps.
    while (publish_front_meshing_batch(force)) {}
}

std::shared_ptr<const World::StartChoice> SHIELD_WorldSystem::CachedStart(
    const std::function<std::shared_ptr<const World::StartChoice>()>& compute) const {
    std::uint64_t generation = 0;
    {
        const std::lock_guard<std::mutex> lock(m_chosen_start_mutex);
        if (m_chosen_start)
            return m_chosen_start;
        generation = m_chosen_start_generation;
    }
    // One thread searches; the others wait for its answer instead of each repeating the work. The
    // search itself runs outside the memo's lock, so a reset never waits for it.
    const std::lock_guard<std::mutex> compute_lock(m_chosen_start_compute_mutex);
    {
        const std::lock_guard<std::mutex> lock(m_chosen_start_mutex);
        if (m_chosen_start)
            return m_chosen_start;
        generation = m_chosen_start_generation;
    }
    auto chosen = compute();
    const std::lock_guard<std::mutex> lock(m_chosen_start_mutex);
    // A seed or params change while the search ran makes its answer stale: use it once, keep none.
    if (generation != m_chosen_start_generation)
        return chosen;
    if (!m_chosen_start)
        m_chosen_start = std::move(chosen);
    return m_chosen_start;
}

void SHIELD_WorldSystem::RecordStart(std::shared_ptr<const World::StartChoice> chosen) const {
    const std::lock_guard<std::mutex> lock(m_chosen_start_mutex);
    m_chosen_start = std::move(chosen);
}

void SHIELD_WorldSystem::set_params(const TerrainGenParams& params) {
    if (m_simulation_terrain)
        throw std::logic_error("simulation terrain pins generation dependencies");
    // the full sequenced drain — promotion stage-A jobs run
    // GenerateChunkData concurrently, so generator state must not be mutated
    // until the whole pipeline (including stage B) has settled.
    wait_for_streaming_jobs();

    {
        const Persistence::WorldSaveService::LiveSaveOwnership ownership;
        for (const auto& [id, chunk] : m_streaming_state.chunks) {
            (void)id;
            chunk->invalidate_near_terrain_snapshot();
            bump_far_lod_authority_revision(chunk->get_coords());
        }
    }
    // Owner-thread capture cannot run during this setter. Invalidate first,
    // releasing save ownership before acquiring the generator's exclusive epoch.
    reinitialize_noise(&params);
}

void SHIELD_WorldSystem::set_seed(int seed) {
    if (m_simulation_terrain)
        throw std::logic_error("simulation terrain pins generation dependencies");
    wait_for_streaming_jobs();

    {
        const Persistence::WorldSaveService::LiveSaveOwnership ownership;
        for (const auto& [id, chunk] : m_streaming_state.chunks) {
            (void)id;
            chunk->invalidate_near_terrain_snapshot();
            bump_far_lod_authority_revision(chunk->get_coords());
        }
    }
    // Owner-thread capture cannot run during this setter. Invalidate first,
    // releasing save ownership before acquiring the generator's exclusive epoch.
    reinitialize_noise(nullptr, seed);
}

void SHIELD_WorldSystem::clear_world(PhysicsSystem* physics_system) {
    wait_for_streaming_jobs();
    if (m_far_world_changes) {
        m_far_world_changes->clear();
    }

    // Replacement chunks can have the same count and anchors as the settled world.
    // Invalidate both activation's generation key and meshing's quiescence latch.
    ++m_dirty_generation;
    m_last_pass_drained = false;

    for (const auto& [id, chunk] : m_streaming_state.chunks) {
        (void)id;
        chunk->invalidate_near_terrain_snapshot();
        chunk->bind_water_changes(nullptr);
    }
    for (const auto& [id, parked] : m_parked) {
        (void)id;
        parked.chunk->bind_water_changes(nullptr);
    }
    m_water_changes->take(m_pending_water_changes);
    m_pending_water_changes.clear();

    if (physics_system) {
        physics_system->clear_simulation_collisions();
        // Explicit reset retires every resident; preserve allocator history in
        // ID order just as eviction does, including subsequent world reuse.
        std::vector<ChunkID> collision_ids;
        collision_ids.reserve(m_streaming_state.chunks.size());
        for (const auto& [id, chunk] : m_streaming_state.chunks) {
            (void)chunk;
            collision_ids.push_back(id);
        }
        std::sort(collision_ids.begin(), collision_ids.end());
        for (const auto id : collision_ids) {
            physics_system->remove_chunk_collision(id);
        }
    }
    invalidate_renderable_chunks();
    m_streaming_state.chunks.clear();
    m_parked.clear();
    m_water_column_reservations.clear();
    m_admitted_water_columns.clear();
    m_water_columns_generated = 0;
    m_parked_columns.clear();
    m_durable_chunks.clear();
    m_saved_ground.clear();
    m_collision_columns.clear();
    for (auto& sample : m_collision_samples) {
        sample.valid = false;
    }
    m_digest_members.clear();
    ++m_digest_membership_revision;
    m_durable_read_failed = false;
    m_evictions_suspended = false;
    m_parked_bytes = 0;
    m_parking_blocked_dirty = 0;
    m_parking_deferred = 0;
    m_persistence_save_requested = false;
    m_deferred_generation_candidates = 0;
    m_unadmitted_meshing_candidates = 0;
    m_activation_index.clear();
    m_water_mesh_borders.clear();
    m_generated_water_borders.clear();
    m_activation_plan_valid = false;
    m_activation_has_run = false;
    m_last_eviction_radius = -1;
    m_shadow_generation_dispatch_tick.clear();
    m_shadow_promotion_dispatch_tick.clear();
    LUMINUMBRA_CORE_INFO("World cleared.");
}

void SHIELD_WorldSystem::regenerate_all_chunks(PhysicsSystem* physics_system) {
    if (m_durable_read_failed)
        return;
    wait_for_streaming_jobs();

    LUMINUMBRA_CORE_INFO("Regenerating all active chunks...");
    std::vector<IVec3> coords_to_regenerate;
    coords_to_regenerate.reserve(m_streaming_state.chunks.size());
    for (const auto& [id, chunk] : m_streaming_state.chunks) {
        coords_to_regenerate.push_back(chunk->get_coords());
    }
    {
        const Persistence::WorldSaveService::LiveSaveOwnership ownership;
        for (const auto& coords : coords_to_regenerate)
            bump_far_lod_authority_revision(coords);
    }
    clear_world(physics_system);
    dispatch_generation_jobs(coords_to_regenerate);
}

void SHIELD_WorldSystem::SetWaterSystem(WaterSystem* water_system) {
    wait_for_admitted_streaming_jobs();

    m_water_system = water_system;
}

IVec3 SHIELD_WorldSystem::world_to_chunk_coords(const Vec3& position) {
    // In float, a negative value next to zero divides to -0 and lands in the wrong chunk.
    const auto chunk = [](float value, int size) {
        return static_cast<int>(std::floor(static_cast<double>(value) / size));
    };
    return {chunk(position.x, CHUNK_SIZE_X),
            chunk(position.y, CHUNK_SIZE_Y),
            chunk(position.z, CHUNK_SIZE_Z)};
}

std::span<const SHIELD_WorldSystem::StreamingLane> SHIELD_WorldSystem::streaming_lanes() {
    using World = SHIELD_WorldSystem;
    static constexpr StreamingLane meshing{
        [](const World& world) { return world.meshing_jobs_active(); },
        [](World& world) {
            world.wait_for_meshing_jobs();
        }};
    static constexpr std::array lanes{
        StreamingLane{[](const World& world) { return world.generation_jobs_active(); },
                      [](World& world) {
                          world.wait_for_generation_jobs();
                      }},
        StreamingLane{[](const World& world) { return world.hydro_prefetch_jobs_stopping(); },
                      [](World& world) {
                          world.wait_for_hydro_prefetch_jobs();
                      }},
        meshing, // publish any in-flight render meshes; frees the lanes
        // publish staged sim truth + dispatch stage B
        StreamingLane{[](const World& world) { return world.promotion_jobs_active(); },
                      [](World& world) {
                          world.wait_for_promotion_jobs();
                      }},
        meshing, // publish stage-B render meshes: same call, same tick
    };
    return lanes;
}

void SHIELD_WorldSystem::wait_for_admitted_streaming_jobs() {
    // Fence every admitted lane and publish both promotion stages before a
    // dependency can change. Budget-deferred descriptors hold no worker inputs
    // or dependency pointers; full synchronous observations settle those below.
    for (const auto& lane : streaming_lanes())
        lane.settle(*this);
}

void SHIELD_WorldSystem::wait_for_streaming_jobs() {
    wait_for_admitted_streaming_jobs();
    // The finite scheduler prefix also owns requests not yet admitted under the
    // 256 KiB snapshot bound. Each subpass consumes at least one descriptor;
    // promotion stages settle before the next one. No world rescan or retries.
    while (deferred_meshing_pending()) {
        dispatch_deferred_meshing();
        wait_for_admitted_streaming_jobs();
    }
    observe_settled_streaming();
}

Core::Steps SHIELD_WorldSystem::SettleStreamingJobs() {
    while (true) {
        for (const auto& lane : streaming_lanes()) {
            co_yield Core::Steps::Jobs{[this, &lane] { return !lane.busy(*this); },
                                       [this, &lane] {
                                           Luminumbra::Core::WaitWithJobWatchdog(
                                               Luminumbra::Core::JobWatchdogEnabled(),
                                               "SettleStreamingJobs",
                                               [&] { lane.settle(*this); });
                                       }};
            lane.settle(*this);
        }
        if (!deferred_meshing_pending())
            break;
        dispatch_deferred_meshing();
    }
    observe_settled_streaming();
    co_return true;
}

void SHIELD_WorldSystem::observe_settled_streaming() {
    // Observe publication after the fence, without another streaming/water
    // update or a resident-world scan. Repeated barriers preserve the backlog.
    m_streaming_telemetry_stats.last_queue_depth =
        m_deferred_generation_candidates + m_unadmitted_meshing_candidates;
    m_streaming_telemetry_stats.settled_queue_depth =
        std::min(m_streaming_telemetry_stats.settled_queue_depth,
                 m_streaming_telemetry_stats.last_queue_depth);
    m_streaming_telemetry_stats.generation_batches = m_streaming_state.generation_batches.size();
    m_streaming_telemetry_stats.meshing_batches = m_streaming_state.meshing_batches.size();
    m_streaming_telemetry_stats.promotion_pending = promotion_pipeline_pending();
    m_streaming_telemetry_stats.pending_lod_chunks = 0;
}

namespace {
u64& AuthoritySnapshotResidentVisits() {
    static thread_local u64 visits = 0;
    return visits;
}
} // namespace

u64 SHIELD_WorldSystem::authority_snapshot_resident_visits() const {
    return AuthoritySnapshotResidentVisits();
}

std::vector<std::shared_ptr<Luminumbra::Chunk>>
SHIELD_WorldSystem::snapshot_streamed_chunks() const {
    std::vector<std::shared_ptr<Luminumbra::Chunk>> chunks;
    chunks.reserve(m_streaming_state.chunks.size());
    for (const auto& [id, chunk_ptr] : m_streaming_state.chunks) {
        ++AuthoritySnapshotResidentVisits();
        (void)id;
        if (chunk_ptr) {
            chunks.push_back(chunk_ptr);
        }
    }
    m_snapshot_copies.fetch_add(chunks.size(), std::memory_order_relaxed);
    return chunks;
}

bool SHIELD_WorldSystem::capture_resident_chunk_ids(std::vector<ChunkID>& ids,
                                                    std::size_t maximum) const {
    if (m_streaming_state.chunks.size() > maximum) {
        return false;
    }
    std::vector<ChunkID> candidate;
    candidate.reserve(m_streaming_state.chunks.size());
    for (const auto& [id, chunk] : m_streaming_state.chunks) {
        if (chunk) {
            candidate.push_back(id);
        }
    }
    std::sort(candidate.begin(), candidate.end());
    ids = std::move(candidate);
    return true;
}

bool SHIELD_WorldSystem::saved_ground(const IVec3& coords,
                                      std::shared_ptr<const world::SimulationTerrain>& out) const {
    using Terrain = world::SimulationTerrain;
    const auto id = Chunk::calculate_id(coords);
    if (m_durable_read_failed || !m_durable_chunks.contains(id))
        return false;
    const auto held = std::ranges::find(m_saved_ground, id, &SavedGround::id);
    if (held != m_saved_ground.end()) {
        out = held->terrain;
        return true;
    }
    const auto chunk = read_committed_chunk(coords);
    if (!chunk || !chunk->has_simulation_authority())
        return false;
    out.reset();
    if (chunk->has_terrain_authority()) {
        auto terrain = std::make_shared<Terrain>(Terrain::Limits{.lattices = 1});
        if (terrain->admit({coords.x, coords.y, coords.z}, chunk->sdf_data) !=
            Terrain::Admission::Accepted)
            return false;
        out = std::move(terrain);
    }
    if (m_saved_ground.size() == kSavedGroundLimit)
        m_saved_ground.erase(m_saved_ground.begin());
    m_saved_ground.push_back({id, out});
    return true;
}

world::SimulationTerrain::Result SHIELD_WorldSystem::ground_object_surface(
    std::int64_t x_mm, std::int64_t start_mm, std::int64_t z_mm, double procedural_mm) const {
    using Terrain = world::SimulationTerrain;
    constexpr auto side = Terrain::kChunkCells * 1000;
    const auto column_coord = [](std::int64_t mm) {
        return static_cast<i32>(mm / side - (mm % side < 0 ? 1 : 0));
    };
    const auto x = column_coord(x_mm);
    const auto z = column_coord(z_mm);
    Terrain::Result fallback{.status = Terrain::Status::NoSurface};
    if (procedural_mm <= static_cast<double>(start_mm))
        fallback = {Terrain::Status::Surface, std::llround(procedural_mm)};

    // Merge the owner-published edit index with unresolved durable membership,
    // descending from the supporting cell. Never consult the streaming map.
    const auto found = m_collision_columns.find(World::ActivationResidencyIndex::column_key(x, z));
    if (found == m_collision_columns.end())
        return fallback;
    const auto& column = found->second;
    const auto first = column_coord(start_mm - 1);
    auto live = column.slabs.upper_bound(first);
    auto cold = column.pending.upper_bound(first);
    while (live != column.slabs.begin() || cold != column.pending.begin()) {
        const bool pending =
            cold != column.pending.begin() &&
            (live == column.slabs.begin() || *std::prev(cold) >= std::prev(live)->first);
        const i32 y = pending ? *--cold : std::prev(live)->first;
        const auto bottom = static_cast<std::int64_t>(y) * side;
        const auto top = bottom + side;
        if (fallback.status == Terrain::Status::Surface && procedural_mm > static_cast<double>(top))
            break;

        const CollisionSlab* slab = nullptr;
        if (live != column.slabs.begin() && std::prev(live)->first == y)
            slab = &(--live)->second;
        const Terrain* edit = nullptr;
        if (!pending && slab) {
            if (!slab->valid)
                return {};
            if (!slab->active)
                continue;
            edit = slab->ground_edit.get();
        }
        std::shared_ptr<const Terrain> saved;
        if (!edit) {
            if (!saved_ground({x, y, z}, saved))
                return {};
            if (!saved)
                continue; // A water-only record does not replace the procedural surface.
            edit = saved.get();
        }
        const auto hit = edit->first_surface(x_mm, z_mm, std::min(start_mm, top), bottom);
        if (hit.status != Terrain::Status::NoSurface)
            return hit;
        // A cut can remove the old surface entirely. Do not put it back in the cavity.
        if (procedural_mm >= static_cast<double>(bottom))
            fallback.status = Terrain::Status::NoSurface;
    }
    return fallback;
}

float SHIELD_WorldSystem::CollisionColumn::project(float generated, std::size_t index) const {
    float height = generated;
    const double layer = std::floor(static_cast<double>(height) / CHUNK_SIZE_Y);
    if (layer >= Chunk::kPackedMinY && layer <= static_cast<double>(Chunk::kPackedMaxY) + 1) {
        auto run = runs.upper_bound(static_cast<i32>(layer));
        if (run != runs.begin()) {
            --run;
            if (height <= static_cast<float>((run->second + 1) * CHUNK_SIZE_Y))
                height = static_cast<float>(run->first * CHUNK_SIZE_Y);
        }
    }
    return samples ? std::max(height, samples->highest[index]) : height;
}

std::optional<float> SHIELD_WorldSystem::LoadedSurfaceHeightAt(i32 world_x, i32 world_z) const {
    const i32 chunk_x = Core::FloorDiv(world_x, CHUNK_SIZE_X);
    const i32 chunk_z = Core::FloorDiv(world_z, CHUNK_SIZE_Z);
    const auto found =
        m_collision_columns.find(World::ActivationResidencyIndex::column_key(chunk_x, chunk_z));
    const bool edited = found != m_collision_columns.end();
    if (edited && (!found->second.pending.empty() || found->second.invalid != 0))
        return std::nullopt;
    const float generated =
        GetTerrainHeightAt(static_cast<float>(world_x), static_cast<float>(world_z));
    if (!std::isfinite(generated))
        return std::nullopt;
    // A rock can reach out of the column that it stands in.
    for (i32 z = chunk_z - 1; z <= chunk_z + 1; ++z) {
        for (i32 x = chunk_x - 1; x <= chunk_x + 1; ++x) {
            const auto rocks = collision_rocks(x, z);
            if (rocks && RockStandsNear(*rocks,
                                        static_cast<float>(world_x - x * CHUNK_SIZE_X),
                                        static_cast<float>(world_z - z * CHUNK_SIZE_Z)))
                return std::nullopt;
        }
    }
    float height = generated;
    if (edited && !found->second.runs.empty()) {
        const auto& column = found->second;
        const auto index =
            static_cast<std::size_t>((world_z - chunk_z * CHUNK_SIZE_Z) * (CHUNK_SIZE_X + 1) +
                                     world_x - chunk_x * CHUNK_SIZE_X);
        height = column.project(generated, index);
        // Loaded ground already holds its openings. An all-air slab reports its
        // own floor, so a height on a slab boundary still needs the probe below.
        if (column.samples && column.samples->highest[index] >= height &&
            std::fmod(height, static_cast<float>(CHUNK_SIZE_Y)) != 0.0f)
            return height;
    }
    // Collision roofs generated openings over; nothing should rest on that roof.
    const Vec3 below{
        static_cast<float>(world_x), height - kOpeningProbeDepth, static_cast<float>(world_z)};
    if (get_density_at_from_precalculated(below, generated) >= 0.0f)
        return std::nullopt;
    return height;
}

void SHIELD_WorldSystem::update_collision_slab(const IVec3& coords,
                                               const std::shared_ptr<Chunk>& source,
                                               std::span<const bool> changed) const {
    std::erase_if(m_saved_ground,
                  [id = Chunk::calculate_id(coords)](const auto& held) { return held.id == id; });
    const auto key = World::ActivationResidencyIndex::column_key(coords.x, coords.z);
    if (source && !source->has_terrain_authority()) {
        // Generated SDF cannot affect collision. Only revisit a prior authority
        // slab to retire its aggregate or clear its retryable invalid state.
        const auto existing = m_collision_columns.find(key);
        if (existing == m_collision_columns.end())
            return;
        const auto previous = existing->second.slabs.find(coords.y);
        if (previous == existing->second.slabs.end() ||
            (!previous->second.active && previous->second.valid))
            return;
    }
    auto& column = m_collision_columns[key];
    auto& slab = column.slabs[coords.y];
    auto candidate = slab;
    candidate.revision = ++column.revision;
    constexpr std::size_t kSide = CHUNK_SIZE_X + 1;
    constexpr std::size_t kVertical = CHUNK_SIZE_Y + 1;
    // Generated replacements still retire the slab, but never validate or project SDF.
    const bool has_sdf = source && source->has_terrain_authority() && !source->sdf_data.empty();
    if (has_sdf && !column.samples)
        column.samples = std::make_unique<CollisionColumnSamples>();
    const bool partial = changed.size() == kCollisionSamples && slab.prepared && slab.valid;
    candidate.active = source && source->has_terrain_authority() && has_sdf;
    candidate.valid = !has_sdf || source->sdf_data.size() == kCollisionSamples * kVertical;
    if (has_sdf && candidate.valid) {
        // Admission validates the whole fixed 17^3 lattice; edits revisit only
        // changed vertical sample columns (17 inputs each). Never trust partial SDF.
        for (std::size_t index = 0; index < kCollisionSamples; ++index) {
            if (partial && !changed[index])
                continue;
            const auto x = index % kSide;
            const auto z = index / kSide;
            for (std::size_t y = 0; y < kVertical; ++y) {
                ++m_collision_sdf_samples;
                candidate.valid &=
                    std::isfinite(source->sdf_data[x + y * kSide + z * kSide * kVertical]);
            }
            candidate.surfaces[index] =
                candidate.valid
                    ? World::TerrainCollisionSurface(*source, x, z, &m_collision_sdf_samples)
                    : 0;
        }
    }
    // Only authority can seed partial edits. A generated retirement may be
    // followed by further generated replacements whose projection is skipped.
    const bool prepared = candidate.active && candidate.valid;
    if (source && !source->has_terrain_authority())
        candidate.valid = true;
    // An unsaved edit supersedes any prior committed lattice. Freeze it at
    // publication so later LOD changes and parking cannot change the query.
    // Clean durable records need no second retained copy of the SDF.
    candidate.ground_edit.reset();
    if (candidate.valid && candidate.active &&
        (source->is_voxel_data_dirty() || !m_durable_chunks.contains(source->get_id()))) {
        using Terrain = world::SimulationTerrain;
        auto snapshot = std::make_shared<Terrain>(Terrain::Limits{.lattices = 1});
        if (snapshot->admit({coords.x, coords.y, coords.z}, source->sdf_data) !=
            Terrain::Admission::Accepted)
            candidate.valid = false;
        candidate.ground_edit = std::move(snapshot);
    }
    // Malformed authority blocks publication; keep the last aggregate intact
    // until a complete valid replacement or retirement is supplied.
    column.invalid -= slab.valid ? 0u : 1u;
    column.invalid += candidate.valid ? 0u : 1u;
    if (!candidate.valid) {
        slab.valid = false;
        slab.prepared = false;
        slab.revision = candidate.revision;
        return;
    }
    if (candidate.active != slab.active) {
        if (candidate.active) {
            auto successor = column.runs.upper_bound(coords.y);
            i32 first = coords.y;
            i32 last = coords.y;
            if (successor != column.runs.begin()) {
                const auto predecessor = std::prev(successor);
                if (predecessor->second + 1 == first) {
                    first = predecessor->first;
                    column.runs.erase(predecessor);
                }
            }
            if (successor != column.runs.end() && successor->first == last + 1) {
                last = successor->second;
                column.runs.erase(successor);
            }
            column.runs.emplace(first, last);
        } else {
            auto run = column.runs.upper_bound(coords.y);
            if (run != column.runs.begin()) {
                --run;
                const auto [first, last] = *run;
                column.runs.erase(run);
                if (first < coords.y)
                    column.runs.emplace(first, coords.y - 1);
                if (coords.y < last)
                    column.runs.emplace(coords.y + 1, last);
            }
        }
    }
    const bool activation = candidate.active != slab.active;
    candidate.prepared = prepared;
    slab = candidate;
    const float base = static_cast<float>(coords.y * CHUNK_SIZE_Y);
    for (std::size_t index = 0; column.samples && index < kCollisionSamples; ++index) {
        if (partial && !activation && !changed[index])
            continue;
        if (slab.active && slab.surfaces[index] > base &&
            coords.y >= column.samples->owners[index]) {
            column.samples->highest[index] = slab.surfaces[index];
            column.samples->owners[index] = coords.y;
        } else if (column.samples->owners[index] == coords.y) {
            column.samples->highest[index] = -std::numeric_limits<float>::infinity();
            column.samples->owners[index] = std::numeric_limits<i32>::min();
            // Only losing the top solid sample searches downward. These are
            // cached scalar projections, never SDF reads, bounded by lower slabs.
            auto lower = column.slabs.lower_bound(coords.y);
            while (lower != column.slabs.begin()) {
                --lower;
                const auto& previous = lower->second;
                const float lower_base = static_cast<float>(lower->first * CHUNK_SIZE_Y);
                if (previous.active && previous.surfaces[index] > lower_base) {
                    column.samples->highest[index] = previous.surfaces[index];
                    column.samples->owners[index] = lower->first;
                    break;
                }
            }
        }
    }
    if (!source)
        column.slabs.erase(coords.y);
}

void SHIELD_WorldSystem::invalidate_collision_samples(const IVec3& coords,
                                                      std::span<const bool> changed) {
    // Owner publication only. Generation workers may bump region revisions, but
    // cannot touch this owner-thread cache or its slab membership.
    auto source = find_streamed_chunk(coords);
    if (!source) {
        const auto parked = m_parked.find(Chunk::calculate_id(coords));
        if (parked != m_parked.end())
            source = parked->second.chunk;
    }
    if ((source && source->has_terrain_authority()) ||
        !m_durable_chunks.contains(Chunk::calculate_id(coords))) {
        const auto key = World::ActivationResidencyIndex::column_key(coords.x, coords.z);
        // A pristine render slab neither contributes nor retires authority.
        // Keep the collision cache warm across LOD changes and edit remeshing.
        if (!source || !source->has_terrain_authority()) {
            const auto prior = m_collision_columns.find(key);
            if (prior == m_collision_columns.end() || (!prior->second.slabs.contains(coords.y) &&
                                                       !prior->second.pending.contains(coords.y)))
                return;
        }
        update_collision_slab(coords, source, changed);
        const auto existing = m_collision_columns.find(key);
        if (existing != m_collision_columns.end()) {
            auto& column = existing->second;
            column.pending.erase(coords.y);
            if (column.slabs.empty() && column.pending.empty())
                m_collision_columns.erase(existing);
        }
    } else {
        m_collision_columns[World::ActivationResidencyIndex::column_key(coords.x, coords.z)]
            .pending.insert(coords.y);
    }
    for (auto& sample : m_collision_samples) {
        if (sample.x == coords.x && sample.z == coords.z)
            sample.valid = false;
    }
}

void SHIELD_WorldSystem::bump_far_lod_authority_revision(const IVec3& chunk_coords,
                                                         bool terrain_changed) {
    const auto affected = FarLodAffectedRegions(chunk_coords);

    // Serialize authority changes with the entire tile check/merge/publication.
    // Take ownership before the region mutex, matching the durable-save path.
    // Recursive ownership permits notification inside an existing session save;
    // no jobs are dispatched or awaited while these locks are held.
    const Persistence::WorldSaveService::LiveSaveOwnership ownership;
    const auto terrain_revision = m_terrain_edit_revision.load(std::memory_order_relaxed);
    if (terrain_changed && terrain_revision != std::numeric_limits<u64>::max()) {
        m_terrain_edit_revision.store(terrain_revision + 1u, std::memory_order_release);
    }
    const u64 revision = m_far_lod_authority_revision.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    LUMIN_PROFILE_LOCK(std::lock_guard<std::mutex>,
                       lock,
                       m_far_lod_region_revision_mutex,
                       "Far region revision lock wait");
    for (const auto& region : affected)
        m_far_lod_region_revisions[region] = revision;
}

u64 SHIELD_WorldSystem::far_lod_region_authority_revision(i32 rx, i32 rz) const {
    LUMIN_PROFILE_LOCK(std::lock_guard<std::mutex>,
                       lock,
                       m_far_lod_region_revision_mutex,
                       "Far region revision lock wait");
    const auto found = m_far_lod_region_revisions.find({rx, rz});
    return found == m_far_lod_region_revisions.end() ? 0u : found->second;
}

void SHIELD_WorldSystem::notify_far_lod_authority_changed(const IVec3& chunk_coords) {
    invalidate_collision_samples(chunk_coords);
    ++m_collision_edit_revision;
    if (const auto chunk = find_streamed_chunk(chunk_coords)) {
        chunk->invalidate_near_terrain_snapshot();
    }
    bump_far_lod_authority_revision(chunk_coords);
}

void SHIELD_WorldSystem::notify_far_lod_authority_durable(const IVec3& chunk_coords) {
    // This notification can run on a persistence thread and changes no SDF.
    // Owner-thread inventory publication invalidates collision samples separately.
    bump_far_lod_authority_revision(chunk_coords);
}

std::shared_ptr<const FarLodSdfSnapshot>
SHIELD_WorldSystem::capture_far_lod_sdf_snapshot(i32 rx, i32 rz) const {
    constexpr int kRegionChunkSpan = World::kFarLodRegionSizeMeters / CHUNK_SIZE_X;
    const std::int64_t min_chunk_x64 = static_cast<std::int64_t>(rx) * kRegionChunkSpan - 1;
    const std::int64_t max_chunk_x64 =
        static_cast<std::int64_t>(rx) * kRegionChunkSpan + kRegionChunkSpan;
    const std::int64_t min_chunk_z64 = static_cast<std::int64_t>(rz) * kRegionChunkSpan - 1;
    const std::int64_t max_chunk_z64 =
        static_cast<std::int64_t>(rz) * kRegionChunkSpan + kRegionChunkSpan;
    if (min_chunk_x64 < Chunk::kPackedMinXz || max_chunk_x64 > Chunk::kPackedMaxXz ||
        min_chunk_z64 < Chunk::kPackedMinXz || max_chunk_z64 > Chunk::kPackedMaxXz) {
        return nullptr;
    }
    const int min_chunk_x = static_cast<int>(min_chunk_x64);
    const int max_chunk_x = static_cast<int>(max_chunk_x64);
    const int min_chunk_z = static_cast<int>(min_chunk_z64);
    const int max_chunk_z = static_cast<int>(max_chunk_z64);

    auto snapshot = std::make_shared<FarLodSdfSnapshot>();
    snapshot->capture_epoch = m_far_lod_capture_epoch.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    snapshot->params_hash = World::ComputeTerrainParamsHash(m_params, m_seed);
    snapshot->authority_revision = m_far_lod_authority_revision.load(std::memory_order_acquire);
    snapshot->region_authority_revision = far_lod_region_authority_revision(rx, rz);
    snapshot->min_chunk_coords = IVec2(min_chunk_x, min_chunk_z);

    // Capture after streaming publication. Each chunk retains one immutable
    // payload; overlapping regions and unchanged captures share those bytes.
    const auto capture = [&](const std::shared_ptr<Chunk>& chunk) {
        ++m_far_lod_capture_input_items;
        // Generation writes live vectors while Loading. Only owner-thread
        // publication makes those bytes eligible, even if a worker is finished.
        if (!HasPublishedFarLodSdf(chunk.get())) {
            return;
        }
        FarLodSdfSnapshotEntry entry;
        entry.coords = chunk->get_coords();
        entry.provenance = chunk->sdf_provenance();
        entry.voxel_revision = chunk->voxel_revision();
        // Far tiles consume terrain, not the live water grid. Water-only
        // ownership shares saved provenance, but its generated SDF is already
        // reproducible. Only edited terrain must wait for a durable voxel save.
        entry.authority_durable = !chunk->is_voxel_data_dirty();
        if (!chunk->has_terrain_authority()) {
            entry.authority_durable = true;
        }
        entry.payload = chunk->capture_far_lod_sdf(snapshot->bytes_copied);
        snapshot->entries.push_back(std::move(entry));
    };
    // Fixed bound: 34 x 34 columns, with at most the packed-Y range per column.
    // Visit only this region's participants; never copy or scan the resident maps.
    // The final z/x/y sort preserves the full-scan output order for both sources.
    const auto& columns = m_activation_index.columns();
    for (int z = min_chunk_z; z <= max_chunk_z; ++z) {
        for (int x = min_chunk_x; x <= max_chunk_x; ++x) {
            const auto key = World::ActivationResidencyIndex::column_key(x, z);
            const auto live = columns.find(key);
            if (live != columns.end()) {
                for (const auto& [id, chunk] : live->second.residents) {
                    (void)id;
                    capture(chunk);
                }
            }
            const auto parked = m_parked_columns.find(key);
            if (parked != m_parked_columns.end()) {
                for (const auto& [id, chunk] : parked->second) {
                    (void)id;
                    capture(chunk);
                }
            }
        }
    }

    std::sort(snapshot->entries.begin(),
              snapshot->entries.end(),
              [](const FarLodSdfSnapshotEntry& lhs, const FarLodSdfSnapshotEntry& rhs) {
                  if (lhs.coords.z != rhs.coords.z)
                      return lhs.coords.z < rhs.coords.z;
                  if (lhs.coords.x != rhs.coords.x)
                      return lhs.coords.x < rhs.coords.x;
                  return lhs.coords.y < rhs.coords.y;
              });
    return snapshot;
}

bool SHIELD_WorldSystem::is_far_lod_sdf_snapshot_current(const FarLodSdfSnapshot& snapshot,
                                                         bool region_scoped) const {
    if (m_durable_read_failed)
        return false;
    constexpr int kFootprintSpan = World::kFarLodRegionSizeMeters / CHUNK_SIZE_X + 2;
    if (snapshot.params_hash != World::ComputeTerrainParamsHash(m_params, m_seed) ||
        snapshot.min_chunk_coords.x < Chunk::kPackedMinXz ||
        snapshot.min_chunk_coords.y < Chunk::kPackedMinXz ||
        static_cast<std::int64_t>(snapshot.min_chunk_coords.x) + kFootprintSpan - 1 >
            Chunk::kPackedMaxXz ||
        static_cast<std::int64_t>(snapshot.min_chunk_coords.y) + kFootprintSpan - 1 >
            Chunk::kPackedMaxXz) {
        return false;
    }
    if (region_scoped) {
        constexpr int kRegionSpan = World::kFarLodRegionSizeMeters / CHUNK_SIZE_X;
        const int home_x = snapshot.min_chunk_coords.x + 1;
        const int home_z = snapshot.min_chunk_coords.y + 1;
        if (home_x % kRegionSpan != 0 || home_z % kRegionSpan != 0 ||
            snapshot.region_authority_revision !=
                far_lod_region_authority_revision(home_x / kRegionSpan, home_z / kRegionSpan)) {
            return false;
        }
    } else if (snapshot.authority_revision !=
               m_far_lod_authority_revision.load(std::memory_order_acquire)) {
        return false;
    }

    // Eviction is safe because snapshot owns its bytes. A still-resident
    // chunk with a changed local revision/provenance, however, supersedes it.
    std::size_t captured_resident_sdfs = 0;
    for (const FarLodSdfSnapshotEntry& entry : snapshot.entries) {
        const auto resident = find_streamed_chunk(entry.coords);
        const auto parked = m_parked.find(Chunk::calculate_id(entry.coords));
        const auto current =
            resident ? resident : (parked != m_parked.end() ? parked->second.chunk : nullptr);
        if (current && (!HasPublishedFarLodSdf(current.get()) ||
                        current->voxel_revision() != entry.voxel_revision ||
                        current->sdf_provenance() != entry.provenance)) {
            return false;
        }
        if (resident)
            ++captured_resident_sdfs;
    }

    // Count the complete footprint, including chunks absent or Loading at capture.
    // Every captured resident was checked above, so an additional published SDF
    // makes the counts differ. Evicted captures still own their immutable bytes.
    // Fixed bound: 34 x 34 columns, each containing only packed-Y resident chunks;
    // no allocation or whole-world scan, and constant work per resident item.
    std::size_t published_sdfs = 0;
    const auto& columns = m_activation_index.columns();
    for (int dz = 0; dz < kFootprintSpan; ++dz) {
        for (int dx = 0; dx < kFootprintSpan; ++dx) {
            const auto column = columns.find(World::ActivationResidencyIndex::column_key(
                snapshot.min_chunk_coords.x + dx, snapshot.min_chunk_coords.y + dz));
            if (column == columns.end())
                continue;
            for (const auto& [id, chunk] : column->second.residents) {
                (void)id;
                if (HasPublishedFarLodSdf(chunk.get()))
                    ++published_sdfs;
            }
        }
    }
    return published_sdfs == captured_resident_sdfs;
}

std::size_t SHIELD_WorldSystem::simulation_collision_projection_bytes() const {
    std::size_t bytes = 0;
    for (const auto& [key, column] : m_collision_columns) {
        (void)key;
        if (column.samples)
            bytes += sizeof(CollisionColumnSamples);
        bytes += column.slabs.size() * sizeof(CollisionSlab::surfaces);
    }
    return bytes;
}

namespace {
// The slab that closes the top of the highest voxel, below every slab without voxels.
i32 structure_top_slab(std::span<const World::StructureVoxel> voxels) {
    i32 top = Chunk::kPackedMinY;
    for (const auto& voxel : voxels)
        top = std::max(top,
                       static_cast<i32>(std::floor(static_cast<float>(voxel.position.y + 1) /
                                                   static_cast<float>(CHUNK_SIZE_Y))));
    return top;
}

void stamp_column_structures(std::span<const World::StructureVoxel> voxels, Chunk& chunk) {
    constexpr int kSide = CHUNK_SIZE_X + 1;
    const IVec3 coords = chunk.get_coords();
    for (const auto& voxel : voxels) {
        const int lx = voxel.position.x - coords.x * CHUNK_SIZE_X;
        const int ly = voxel.position.y - coords.y * CHUNK_SIZE_Y;
        const int lz = voxel.position.z - coords.z * CHUNK_SIZE_Z;
        if (ly >= 0 && ly <= CHUNK_SIZE_Y)
            chunk.sdf_data[static_cast<std::size_t>(lx + ly * kSide +
                                                    lz * kSide * (CHUNK_SIZE_Y + 1))] = -1.0f;
    }
}
} // namespace

// The solid voxels of the structures that reach one column, as the drawn chunks stamp them.
std::vector<World::StructureVoxel> SHIELD_WorldSystem::column_structures(i32 x, i32 z) const {
    std::vector<World::StructureVoxel> result;
    if (!m_structures_enabled)
        return result;
    const int min_x = x * CHUNK_SIZE_X;
    const int min_z = z * CHUNK_SIZE_Z;
    for (const World::StructureTemplatePool& pool : m_structure_pools) {
        if (!pool.ok())
            continue;
        const int pad = std::max(0, pool.footprint_radius);
        for (World::StructureSite site : World::SitesInArea(pool,
                                                            m_seed,
                                                            min_x - pad,
                                                            min_z - pad,
                                                            min_x + CHUNK_SIZE_X + pad + 1,
                                                            min_z + CHUNK_SIZE_Z + pad + 1)) {
            const float surface = GetTerrainHeightAt(static_cast<float>(site.origin.x),
                                                     static_cast<float>(site.origin.z));
            if (surface < SEA_LEVEL)
                continue;
            site.origin.y = static_cast<int>(std::floor(surface));
            for (const World::StructureVoxel& voxel : AssembleSite(pool, site)) {
                const int lx = voxel.position.x - min_x;
                const int lz = voxel.position.z - min_z;
                if (lx >= 0 && lx <= CHUNK_SIZE_X && lz >= 0 && lz <= CHUNK_SIZE_Z)
                    result.push_back(voxel);
            }
        }
    }
    return result;
}

// The same bounded column cache serves the body view and Jolt. Build only on
// misses. Generated render residency (including coarse placeholders) is never
// an input, so promotion, eviction and worker order cannot change contacts.
bool SHIELD_WorldSystem::sample_collision_layers(CollisionSamples& cached,
                                                 std::span<const float> heights,
                                                 ::luminumbra::body::TerrainLayerPtr& layers,
                                                 std::span<const std::shared_ptr<Chunk>> resolved,
                                                 bool heights_are_generated) const {
    using Layers = ::luminumbra::body::TerrainLayers;
    if (cached.layers_ready && std::ranges::equal(cached.layer_heights, heights)) {
        layers = cached.layers;
        return true;
    }
    layers.reset();
    if (!cached.structures_ready) {
        cached.structures = column_structures(cached.x, cached.z);
        cached.structures_ready = true;
    }
    if (!m_params.caves_enabled && !cached.sdf && cached.structures.empty())
        return true;

    // Cover at least 64 m below the highest sample, allowing another three
    // slabs for relief. The surface slab is included to capture cave mouths.
    const auto [low, high] = std::minmax_element(heights.begin(), heights.end());
    const auto slab = [](float h) {
        return static_cast<i32>(std::floor(h / CHUNK_SIZE_Y));
    };
    const i32 last = std::max(slab(*high), structure_top_slab(cached.structures));
    const i32 first = std::max(
        {Chunk::kPackedMinY, slab(*low) - 4, last + 1 - static_cast<i32>(Layers::kSlabBudget)});
    std::array<std::shared_ptr<const Chunk>, Layers::kSlabBudget> slabs;
    std::array<bool, Layers::kSlabBudget> generated_slab{};
    std::size_t count = 0;
    const auto key = World::ActivationResidencyIndex::column_key(cached.x, cached.z);
    const auto column = m_collision_columns.find(key);
    bool generated_column_ready = false;
    std::array<float, (CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Z + 1)> generated_heights{};
    std::array<bool, (CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Z + 1)> column_has_break{};
    bool any_surface_break = false;
    float max_generated_h = 0.0f;
    SamplingCache break_cache;
    ChunkSdfScratch sdf_scratch;
    for (i32 y = first; y <= last; ++y) {
        const IVec3 coords(cached.x, y, cached.z);
        bool authoritative = false;
        if (column != m_collision_columns.end()) {
            const auto found = column->second.slabs.find(y);
            authoritative = found != column->second.slabs.end() && found->second.active;
        }
        if (authoritative) {
            auto source = find_streamed_chunk(coords);
            if (!source) {
                const auto parked = m_parked.find(Chunk::calculate_id(coords));
                if (parked != m_parked.end())
                    source = parked->second.chunk;
            }
            if ((!source || !source->has_terrain_authority()) && !resolved.empty()) {
                const auto& slab_source = resolved[static_cast<u32>(y) % resolved.size()];
                if (slab_source && slab_source->get_coords() == coords)
                    source = slab_source;
            }
            if (!source || !source->has_terrain_authority())
                source = read_committed_chunk(coords);
            if (!source || !source->has_terrain_authority() || source->sdf_data.empty())
                return false;
            slabs[count++] = std::move(source);
        } else {
            // A resident record without a lattice (heightmap-only authority)
            // defines its surface through the samples. When the generator's
            // lattice would contradict them, keep the heights.
            auto resident = find_streamed_chunk(coords);
            if (!resident) {
                const auto parked = m_parked.find(Chunk::calculate_id(coords));
                if (parked != m_parked.end())
                    resident = parked->second.chunk;
            }
            if ((!resident || !resident->has_terrain_authority()) && !resolved.empty()) {
                const auto& slab_source = resolved[static_cast<u32>(y) % resolved.size()];
                if (slab_source && slab_source->get_coords() == coords)
                    resident = slab_source;
            }
            const bool heights_only =
                resident && resident->has_terrain_authority() && resident->sdf_data.empty();
            // Pure generated full-resolution slabs are a deterministic function of
            // (m_params, m_seed, coords); reusing an already-ready unmodified slab
            // produces the exact same 17^3 lattice without re-running 3D noise.
            constexpr std::size_t kFullSdfVolume = static_cast<std::size_t>(CHUNK_SIZE_X + 1) *
                                                   (CHUNK_SIZE_Y + 1) * (CHUNK_SIZE_Z + 1);
            if (!heights_only && resident && !resident->has_terrain_authority() &&
                resident->get_state() == ChunkState::Ready &&
                resident->sdf_provenance() == ChunkSdfProvenance::GeneratedCurrentParams &&
                resident->sdf_data.size() == kFullSdfVolume) {
                slabs[count++] = std::move(resident);
                continue;
            }
            if (!generated_column_ready) {
                const i32 base_x = cached.x * CHUNK_SIZE_X;
                const i32 base_z = cached.z * CHUNK_SIZE_Z;
                if (heights_are_generated && !heights_only &&
                    heights.size() == generated_heights.size()) {
                    std::copy(heights.begin(), heights.end(), generated_heights.begin());
                } else {
                    ComputeShapedHeightGrid(base_x,
                                            base_z,
                                            CHUNK_SIZE_X + 1,
                                            CHUNK_SIZE_Z + 1,
                                            generated_heights.data());
                }
                max_generated_h =
                    *std::max_element(generated_heights.begin(), generated_heights.end());
                any_surface_break =
                    scan_column_surface_breaks(base_x, base_z, column_has_break, break_cache);
                generated_column_ready = true;
            }
            if (heights_only && !std::ranges::equal(generated_heights, heights)) {
                cached.layer_heights.assign(heights.begin(), heights.end());
                cached.layers.reset();
                cached.layers_ready = true;
                return true;
            }
            auto generated = std::make_shared<Chunk>(coords);
            populate_chunk_sdf(*generated,
                               generated_heights,
                               column_has_break,
                               any_surface_break,
                               max_generated_h,
                               break_cache,
                               sdf_scratch,
                               /*stamp_structures=*/false,
                               /*write_heightmap=*/false);
            generated_slab[count] = true;
            slabs[count++] = std::move(generated);
        }
    }
    for (std::size_t i = 0; i < count; ++i)
        if (generated_slab[i])
            stamp_column_structures(cached.structures, *const_cast<Chunk*>(slabs[i].get()));
    std::array<const Chunk*, Layers::kSlabBudget> sources;
    for (std::size_t i = 0; i < count; ++i)
        sources[i] = slabs[i].get();
    if (!World::BuildTerrainLayers(std::span(sources).first(count), heights, layers))
        return false;
    cached.layer_heights.assign(heights.begin(), heights.end());
    cached.layers = layers;
    cached.layers_ready = true;
    ++m_collision_layer_rebuilds;
    return true;
}

bool SHIELD_WorldSystem::build_generated_collision_layers(
    i32 chunk_x,
    i32 chunk_z,
    std::span<const float> heights,
    bool heights_are_generated,
    i32 first_y,
    std::size_t slab_count,
    std::array<std::shared_ptr<const Chunk>, ::luminumbra::body::TerrainLayers::kSlabBudget>& slabs,
    ::luminumbra::body::TerrainLayerPtr& layers) const {
    using Layers = ::luminumbra::body::TerrainLayers;
    constexpr int size_x = CHUNK_SIZE_X + 1;
    constexpr int size_y = CHUNK_SIZE_Y + 1;
    constexpr int size_z = CHUNK_SIZE_Z + 1;
    constexpr std::size_t padded_volume = static_cast<std::size_t>(size_x) * size_y * size_z;

    std::array<bool, Layers::kSlabBudget> generated_slab{};
    std::array<std::optional<Chunk>, Layers::kSlabBudget> local_chunks;
    std::array<const Chunk*, Layers::kSlabBudget> sources{};

    int min_missing_slab_y = std::numeric_limits<int>::max();
    int max_missing_slab_y = std::numeric_limits<int>::min();
    bool any_missing = false;
    for (std::size_t i = 0; i < slab_count; ++i) {
        if (slabs[i]) {
            sources[i] = slabs[i].get();
        } else {
            const int sy = first_y + static_cast<int>(i);
            min_missing_slab_y = std::min(min_missing_slab_y, sy);
            max_missing_slab_y = std::max(max_missing_slab_y, sy);
            any_missing = true;
        }
    }

    thread_local ChunkSdfScratch sdf_scratch;
    thread_local std::array<std::vector<float>, Layers::kSlabBudget> scratch_sdfs;

    if (any_missing) {
        const i32 base_x = chunk_x * CHUNK_SIZE_X;
        const i32 base_z = chunk_z * CHUNK_SIZE_Z;
        std::array<float, (CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Z + 1)> generated_heights{};
        if (heights_are_generated && heights.size() == generated_heights.size()) {
            std::copy(heights.begin(), heights.end(), generated_heights.begin());
        } else {
            ComputeShapedHeightGrid(
                base_x, base_z, CHUNK_SIZE_X + 1, CHUNK_SIZE_Z + 1, generated_heights.data());
        }
        const float max_generated_h =
            *std::max_element(generated_heights.begin(), generated_heights.end());
        SamplingCache break_cache;
        std::array<bool, (CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Z + 1)> column_has_break{};
        const bool any_surface_break =
            scan_column_surface_breaks(base_x, base_z, column_has_break, break_cache);

        // Compute 3D cave noise once across the entire column's active cave Y span
        // instead of issuing three separate GenUniformGrid3D calls per missing slab.
        const int col_y_min = min_missing_slab_y * CHUNK_SIZE_Y;
        const int col_y_max = max_missing_slab_y * CHUNK_SIZE_Y + CHUNK_SIZE_Y;
        int deep_y_count = 0;
        if (m_params.caves_enabled) {
            const float cutoff = max_generated_h - kCaveSurfaceCapDepth;
            if (static_cast<float>(col_y_min) < cutoff) {
                const int max_y = std::min(col_y_max, static_cast<int>(std::floor(cutoff)));
                deep_y_count = std::max(0, max_y - col_y_min + 1);
            }
        }
        if (deep_y_count > 0) {
            const std::size_t cave_volume =
                static_cast<std::size_t>(size_x) * static_cast<std::size_t>(deep_y_count) * size_z;
            sdf_scratch.cave_noise.resize(cave_volume);
            sdf_scratch.spaghetti_noise.resize(cave_volume);
            sdf_scratch.worley_noise.resize(cave_volume);
            m_cave_generator->GenUniformGrid3D(sdf_scratch.cave_noise.data(),
                                               base_x,
                                               col_y_min,
                                               base_z,
                                               size_x,
                                               deep_y_count,
                                               size_z,
                                               m_params.cave_frequency,
                                               m_seed + 1);
            m_spaghetti_generator->GenUniformGrid3D(sdf_scratch.spaghetti_noise.data(),
                                                    base_x,
                                                    col_y_min,
                                                    base_z,
                                                    size_x,
                                                    deep_y_count,
                                                    size_z,
                                                    m_params.spaghetti_frequency,
                                                    m_seed + 20);
            m_worley_generator->GenUniformGrid3D(sdf_scratch.worley_noise.data(),
                                                 base_x,
                                                 col_y_min,
                                                 base_z,
                                                 size_x,
                                                 deep_y_count,
                                                 size_z,
                                                 m_params.worley_frequency,
                                                 m_seed + 21);
        }

        const bool col_has_any_caves =
            m_params.caves_enabled && (deep_y_count > 0 || any_surface_break);
        for (std::size_t i = 0; i < slab_count; ++i) {
            if (slabs[i])
                continue;
            const i32 slab_y = first_y + static_cast<i32>(i);
            const int slab_base_y = slab_y * CHUNK_SIZE_Y;
            auto& chunk = local_chunks[i].emplace(IVec3(chunk_x, slab_y, chunk_z));
            chunk.sdf_data = std::move(scratch_sdfs[i]);
            chunk.sdf_data.resize(padded_volume);
            float* sdf_out = chunk.sdf_data.data();

            if (!col_has_any_caves) {
                for (int z = 0; z < size_z; ++z) {
                    const std::size_t z_offset = static_cast<std::size_t>(z) * size_x;
                    for (int y = 0; y < size_y; ++y) {
                        const float current_world_y = static_cast<float>(slab_base_y + y);
                        for (int x = 0; x < size_x; ++x) {
                            *sdf_out++ = current_world_y -
                                         generated_heights[z_offset + static_cast<std::size_t>(x)];
                        }
                    }
                }
            } else {
                const int y_rel_base = slab_base_y - col_y_min;
                for (int z = 0; z < size_z; ++z) {
                    const std::size_t z_offset = static_cast<std::size_t>(z) * size_x;
                    const std::size_t cave_z_offset = static_cast<std::size_t>(z) * size_x *
                                                      static_cast<std::size_t>(deep_y_count);
                    for (int y = 0; y < size_y; ++y) {
                        const float current_world_y = static_cast<float>(slab_base_y + y);
                        const int deep_y = y_rel_base + y;
                        const bool in_deep_grid = deep_y >= 0 && deep_y < deep_y_count;
                        const std::size_t cave_yz_offset =
                            in_deep_grid ? static_cast<std::size_t>(deep_y) * size_x + cave_z_offset
                                         : 0u;
                        for (int x = 0; x < size_x; ++x) {
                            const std::size_t index_2d = static_cast<std::size_t>(x) + z_offset;
                            const float terrain_h = generated_heights[index_2d];
                            float terrain_density = current_world_y - terrain_h;
                            const bool has_break = column_has_break[index_2d];
                            if (in_deep_grid) {
                                const SurfaceBreakSample sb =
                                    has_break ? sample_surface_breaks(
                                                    Vec3(static_cast<float>(base_x + x),
                                                         current_world_y,
                                                         static_cast<float>(base_z + z)),
                                                    terrain_h,
                                                    &break_cache)
                                              : SurfaceBreakSample{kCaveSurfaceCapDepth, 0.0f};
                                if (cave_surface_blend(terrain_density, sb.effective_cap) == 0.0f) {
                                    if (sb.carve > 0.0f) {
                                        terrain_density = m_params.surface_sampling_revision >=
                                                                  kClimateTerrainRevision
                                                              ? terrain_density + sb.carve
                                                              : exp_smax(terrain_density,
                                                                         -sb.carve,
                                                                         m_params.carve_smoothness);
                                    }
                                } else {
                                    const std::size_t cave_idx =
                                        static_cast<std::size_t>(x) + cave_yz_offset;
                                    terrain_density =
                                        CombineCaveDensity(m_params,
                                                           terrain_density,
                                                           sb.effective_cap,
                                                           sb.carve,
                                                           sdf_scratch.cave_noise[cave_idx],
                                                           sdf_scratch.spaghetti_noise[cave_idx],
                                                           sdf_scratch.worley_noise[cave_idx]);
                                }
                            } else if (has_break) {
                                const Vec3 wp(static_cast<float>(base_x + x),
                                              current_world_y,
                                              static_cast<float>(base_z + z));
                                const SurfaceBreakSample sb =
                                    sample_surface_breaks(wp, terrain_h, &break_cache);
                                terrain_density = EvaluateCaveDensity(
                                    wp, terrain_density, sb.effective_cap, sb.carve);
                            }
                            *sdf_out++ = terrain_density;
                        }
                    }
                }
            }
            generated_slab[i] = true;
            sources[i] = &chunk;
        }

        const auto structures = column_structures(chunk_x, chunk_z);
        for (std::size_t i = 0; i < slab_count; ++i)
            if (generated_slab[i])
                stamp_column_structures(structures, *local_chunks[i]);
    }

    const bool built =
        World::BuildTerrainLayers(std::span(sources).first(slab_count), heights, layers);
    for (std::size_t i = 0; i < slab_count; ++i) {
        if (generated_slab[i]) {
            scratch_sdfs[i] = std::move(local_chunks[i]->sdf_data);
        }
    }
    return built;
}

bool SHIELD_WorldSystem::refresh_chunk_collisions_batch(PhysicsSystem& physics_system,
                                                        std::span<Luminumbra::Chunk* const> chunks,
                                                        std::size_t* succeeded_count,
                                                        const std::stop_token& stop) {
    return refresh_chunk_collisions(
               &physics_system, {chunks.begin(), chunks.end()}, succeeded_count, stop)
        .run();
}

Core::Steps SHIELD_WorldSystem::refresh_chunk_collisions(PhysicsSystem* physics,
                                                         std::vector<Luminumbra::Chunk*> chunks,
                                                         std::size_t* succeeded_count,
                                                         std::stop_token stop) {
    auto& physics_system = *physics;
    if (stop.stop_requested())
        co_return false;
    if (chunks.size() <= 1u || !m_job_system || physics_system.simulation_collisions_enabled() ||
        !physics_system.has_body_interface()) {
        bool all_ok = true;
        for (Luminumbra::Chunk* chunk : chunks) {
            if (stop.stop_requested())
                co_return false;
            if (replace_chunk_collision(physics_system, *chunk)) {
                if (succeeded_count)
                    ++(*succeeded_count);
            } else {
                all_ok = false;
            }
        }
        co_return all_ok;
    }

    using Layers = ::luminumbra::body::TerrainLayers;
    constexpr std::size_t kHeightmapSide = CHUNK_SIZE_X + 1;
    constexpr std::size_t kFullSdfVolume =
        static_cast<std::size_t>(CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Y + 1) * (CHUNK_SIZE_Z + 1);
    constexpr std::size_t kMaxSubBatch = 64u;

    struct BatchItem {
        Luminumbra::Chunk* chunk = nullptr;
        ::luminumbra::body::ViewColumn column{};
        std::array<std::shared_ptr<const Chunk>, Layers::kSlabBudget> slabs{};
        i32 first_y = 0;
        std::size_t slab_count = 0;
        bool fallback = false;
        bool out_of_band = false;
        bool needs_layers = false;
        bool heights_are_generated = false;
        bool layers_ok = true;
        JPH::ShapeSettings::ShapeResult shape_result;
        JPH::RefConst<JPH::Shape> ground;
    };

    bool all_ok = true;
    std::vector<BatchItem> items;
    std::vector<Luminumbra::Job> jobs;
    for (std::size_t offset = 0; offset < chunks.size(); offset += kMaxSubBatch) {
        if (stop.stop_requested())
            co_return false;
        const auto sub = std::span<Luminumbra::Chunk* const>(chunks).subspan(
            offset, std::min(kMaxSubBatch, chunks.size() - offset));
        items.clear();
        items.resize(sub.size());
        jobs.clear();
        jobs.reserve(sub.size());

        // Main thread: validate chunks, sample metadata/cache, and capture
        // read-only resident slabs for parallel layer and shape preparation.
        for (std::size_t i = 0; i < sub.size(); ++i) {
            auto& item = items[i];
            item.chunk = sub[i];
            Luminumbra::Chunk& chunk = *item.chunk;
            if (chunk.heightmap_data.size() != kHeightmapSide * kHeightmapSide) {
                item.fallback = true;
                continue;
            }
            const IVec3 cc = chunk.get_coords();
            const float chunk_min_y = static_cast<float>(cc.y) * static_cast<float>(CHUNK_SIZE_Y);
            const float chunk_max_y =
                static_cast<float>(cc.y + 1) * static_cast<float>(CHUNK_SIZE_Y);
            const int center_index =
                (CHUNK_SIZE_Z / 2) * static_cast<int>(kHeightmapSide) + (CHUNK_SIZE_X / 2);
            const float center_height =
                chunk.heightmap_data[static_cast<std::size_t>(center_index)];
            if (center_height < chunk_min_y || center_height >= chunk_max_y) {
                item.out_of_band = true;
                continue;
            }
            const auto col_key = World::ActivationResidencyIndex::column_key(cc.x, cc.z);
            if (m_durable_residency || m_collision_columns.contains(col_key) ||
                find_streamed_chunk(cc).get() != &chunk) {
                item.fallback = true;
                continue;
            }
            item.column.x = cc.x;
            item.column.z = cc.z;
            item.column.rocks = collision_rocks(cc.x, cc.z);
            if (!sample_simulation_collision(
                    cc.x, cc.z, item.column.heights, chunk.heightmap_data, nullptr)) {
                item.layers_ok = false;
                continue;
            }
            const CollisionSamples* cached = nullptr;
            for (const auto& entry : m_collision_samples) {
                if (entry.valid && entry.x == cc.x && entry.z == cc.z) {
                    cached = &entry;
                    break;
                }
            }
            if (cached && cached->layers_ready &&
                std::ranges::equal(cached->layer_heights, item.column.heights)) {
                item.column.layers = cached->layers;
                item.needs_layers = false;
            } else if (const auto structures = column_structures(cc.x, cc.z);
                       !m_params.caves_enabled && (!cached || !cached->sdf) && structures.empty()) {
                item.column.layers.reset();
                item.needs_layers = false;
            } else {
                const auto [low, high] =
                    std::minmax_element(item.column.heights.begin(), item.column.heights.end());
                const auto slab_of = [](float h) {
                    return static_cast<i32>(std::floor(h / CHUNK_SIZE_Y));
                };
                const i32 last = std::max(slab_of(*high), structure_top_slab(structures));
                const i32 first = std::max({Chunk::kPackedMinY,
                                            slab_of(*low) - 4,
                                            last + 1 - static_cast<i32>(Layers::kSlabBudget)});
                bool any_special = false;
                std::size_t count = 0;
                for (i32 y = first; y <= last; ++y) {
                    const IVec3 slab_coords(cc.x, y, cc.z);
                    auto resident = find_streamed_chunk(slab_coords);
                    if (!resident) {
                        const auto parked = m_parked.find(Chunk::calculate_id(slab_coords));
                        if (parked != m_parked.end())
                            resident = parked->second.chunk;
                    }
                    if (resident && resident->has_terrain_authority()) {
                        any_special = true;
                        break;
                    }
                    if (resident && resident->get_state() == ChunkState::Ready &&
                        resident->sdf_provenance() == ChunkSdfProvenance::GeneratedCurrentParams &&
                        resident->sdf_data.size() == kFullSdfVolume) {
                        item.slabs[count] = std::move(resident);
                    }
                    ++count;
                }
                if (any_special) {
                    item.fallback = true;
                    continue;
                }
                item.first_y = first;
                item.slab_count = count;
                item.needs_layers = true;
                item.heights_are_generated =
                    !chunk.has_terrain_authority() &&
                    chunk.sdf_provenance() == ChunkSdfProvenance::GeneratedCurrentParams &&
                    chunk.get_state() == ChunkState::Ready && (!cached || !cached->sdf) &&
                    std::ranges::equal(chunk.heightmap_data, item.column.heights);
            }

            jobs.emplace_back([this, &item]() {
                const auto worldgen_scope = acquire_worldgen_sample_scope();
                if (item.needs_layers) {
                    item.layers_ok = build_generated_collision_layers(item.column.x,
                                                                      item.column.z,
                                                                      item.column.heights,
                                                                      item.heights_are_generated,
                                                                      item.first_y,
                                                                      item.slab_count,
                                                                      item.slabs,
                                                                      item.column.layers);
                    if (!item.layers_ok)
                        return;
                }
                item.shape_result = PhysicsSystem::build_terrain_shape(item.column, &item.ground);
            });
        }

        // Worker threads: generate missing slabs, build TerrainLayers, and
        // construct Jolt shapes in parallel.
        if (!jobs.empty()) {
            const JobHandle handle = m_job_system->dispatch_batch(jobs, JobPriority::High);
            const JobsGuard running{*m_job_system, handle};
            co_yield Core::Steps::Jobs{[&handle] { return !has_active_job(handle); },
                                       [&] {
                                           m_job_system->wait(handle);
                                       }};
        }
        if (stop.stop_requested())
            co_return false;

        // Main thread in exact input order: update layer cache and publish
        // Jolt bodies so BodyID allocation order stays identical to serial builds.
        for (auto& item : items) {
            if (item.fallback) {
                if (replace_chunk_collision(physics_system, *item.chunk)) {
                    if (succeeded_count)
                        ++(*succeeded_count);
                } else {
                    all_ok = false;
                }
                continue;
            }
            if (item.out_of_band) {
                physics_system.remove_chunk_collision(item.chunk->get_id());
                item.chunk->has_collision.store(true, std::memory_order_release);
                if (succeeded_count)
                    ++(*succeeded_count);
                continue;
            }
            if (!item.layers_ok) {
                all_ok = false;
                continue;
            }
            if (item.needs_layers) {
                for (auto& entry : m_collision_samples) {
                    if (entry.valid && entry.x == item.column.x && entry.z == item.column.z) {
                        entry.layer_heights.assign(item.column.heights.begin(),
                                                   item.column.heights.end());
                        entry.layers = item.column.layers;
                        entry.layers_ready = true;
                        break;
                    }
                }
                ++m_collision_layer_rebuilds;
            }
            if (item.shape_result.HasError() || !item.shape_result.Get()) {
                const IVec3 cc = item.chunk->get_coords();
                LUMINUMBRA_CORE_ERROR(
                    "Terrain shape creation failed for chunk ({},{},{})", cc.x, cc.y, cc.z);
                all_ok = false;
                continue;
            }
            if (physics_system.publish_chunk_collision(*item.chunk,
                                                       item.shape_result.Get(),
                                                       true,
                                                       std::move(item.ground),
                                                       std::move(item.column.rocks))) {
                item.chunk->has_collision.store(true, std::memory_order_release);
                if (succeeded_count)
                    ++(*succeeded_count);
            } else {
                all_ok = false;
            }
        }
    }
    co_return all_ok;
}

bool SHIELD_WorldSystem::sample_simulation_collision(
    i32 chunk_x,
    i32 chunk_z,
    std::span<float> heights,
    std::span<const float> baseline,
    ::luminumbra::body::TerrainLayerPtr* layers) const {
    constexpr std::size_t kSide = CHUNK_SIZE_X + 1;
    static_assert(CHUNK_SIZE_X == CHUNK_SIZE_Z);
    if (m_durable_read_failed || heights.size() != kSide * kSide ||
        (!baseline.empty() && baseline.size() != heights.size()) || chunk_x < Chunk::kPackedMinXz ||
        chunk_x > Chunk::kPackedMaxXz || chunk_z < Chunk::kPackedMinXz ||
        chunk_z > Chunk::kPackedMaxXz) {
        return false;
    }
    const auto aggregate =
        m_collision_columns.find(World::ActivationResidencyIndex::column_key(chunk_x, chunk_z));
    const u64 column_revision =
        aggregate == m_collision_columns.end() ? 0 : aggregate->second.revision;
    const auto generation = m_water_seed_terrain_generation.load(std::memory_order_acquire);
    const auto slot = (static_cast<u32>(chunk_x) * 31u + static_cast<u32>(chunk_z) * 17u) %
                      m_collision_samples.size();
    // Probe the fixed 128 slots: colliding keys coexist while capacity allows.
    // LRU replacement retains any stationary admitted working set of <=128 columns.
    auto selected = slot;
    for (std::size_t probe = 0; probe < m_collision_samples.size(); ++probe) {
        const auto index = (slot + probe) % m_collision_samples.size();
        const auto& entry = m_collision_samples[index];
        if (entry.initialized && entry.x == chunk_x && entry.z == chunk_z) {
            selected = index;
            break;
        }
        const auto& oldest = m_collision_samples[selected];
        if ((!entry.valid && oldest.valid) ||
            (entry.valid == oldest.valid && entry.last_use < oldest.last_use)) {
            selected = index;
        }
    }
    if (m_collision_sample_clock == std::numeric_limits<u64>::max()) {
        // Saturation changes replacement preference only, never sample validity.
        for (auto& entry : m_collision_samples) {
            entry.last_use = 0;
        }
        m_collision_sample_clock = 0;
    }
    auto& cached = m_collision_samples[selected];
    cached.last_use = ++m_collision_sample_clock;
    const bool reset_baseline = !cached.initialized || cached.x != chunk_x || cached.z != chunk_z ||
                                cached.generation != generation ||
                                generation == std::numeric_limits<u64>::max();
    if (!cached.valid || cached.x != chunk_x || cached.z != chunk_z ||
        cached.generation != generation || cached.column_revision != column_revision ||
        generation == std::numeric_limits<u64>::max()) {
        cached.valid = false;
        cached.complete = false;
        cached.saved = false;
        cached.sdf = false;
        cached.projected = false;
        cached.layers_ready = false;
        cached.structures_ready = false;
        cached.layers.reset();
        cached.x = chunk_x;
        cached.z = chunk_z;
        cached.generation = generation;
        cached.column_revision = column_revision;
    }
    if (reset_baseline) {
        cached.initialized = true;
        // Only the centre is needed to locate committed authority's vertical layer.
        ++m_collision_terrain_evaluations;
        cached.centre =
            GetTerrainHeightAt(static_cast<float>(chunk_x * CHUNK_SIZE_X + CHUNK_SIZE_X / 2),
                               static_cast<float>(chunk_z * CHUNK_SIZE_Z + CHUNK_SIZE_Z / 2));
    }
    const float centre = cached.centre;
    const double layer = std::floor(static_cast<double>(centre) / CHUNK_SIZE_Y);
    if (!std::isfinite(layer) || layer < Chunk::kPackedMinY || layer > Chunk::kPackedMaxY) {
        return false;
    }
    const IVec3 coords(chunk_x, static_cast<i32>(layer), chunk_z);
    // Inspect live/parked authority without triggering synchronous saved reads.
    auto chunk = find_streamed_chunk(coords);
    if (!chunk) {
        const auto parked = m_parked.find(Chunk::calculate_id(coords));
        if (parked != m_parked.end()) {
            chunk = parked->second.chunk;
        }
    }
    const bool expected = m_durable_chunks.contains(Chunk::calculate_id(coords));
    const bool resident_terrain = chunk && chunk->has_terrain_authority();
    if (expected && !resident_terrain) {
        if (cached.valid && cached.complete && cached.saved) {
            std::copy(cached.heights.begin(), cached.heights.end(), heights.begin());
            if (layers && !sample_collision_layers(cached, heights, *layers))
                return false;
            return true;
        }
        // A render or water-only placeholder cannot mask committed terrain.
        chunk = read_committed_chunk(coords);
    }
    if (m_durable_read_failed || (expected && (!chunk || !chunk->has_simulation_authority()))) {
        // A required committed record needs known authority metadata.
        return false;
    }
    bool heights_are_generated = false;
    if (!baseline.empty()) {
        std::copy(baseline.begin(), baseline.end(), heights.begin());
        if (chunk && !chunk->has_terrain_authority() &&
            chunk->sdf_provenance() == ChunkSdfProvenance::GeneratedCurrentParams &&
            chunk->get_state() == ChunkState::Ready &&
            std::ranges::equal(chunk->heightmap_data, baseline)) {
            heights_are_generated = true;
        }
    } else if (chunk && chunk->has_terrain_authority()) {
        if (chunk->heightmap_data.size() != heights.size()) {
            return false;
        }
        std::copy(chunk->heightmap_data.begin(), chunk->heightmap_data.end(), heights.begin());
    } else {
        if (!cached.complete) {
            // Scalar/grid parity is pinned by terrain tests. ComputeShapedHeightGrid
            // produces bit-identical heights to 289 scalar calls with shared noise caching.
            ComputeShapedHeightGrid(chunk_x * CHUNK_SIZE_X,
                                    chunk_z * CHUNK_SIZE_Z,
                                    CHUNK_SIZE_X + 1,
                                    CHUNK_SIZE_Z + 1,
                                    cached.heights.data());
            m_collision_terrain_evaluations += kSide * kSide - 1u;
        }
        std::copy(cached.heights.begin(), cached.heights.end(), heights.begin());
        heights_are_generated = !cached.sdf;
    }
    // Reuse cold reads from the scalar projection while constructing the mesh.
    // A contiguous band of eight slabs has distinct slots even across Y = 0.
    // Never retain full disk records in the long-lived projection cache.
    std::array<std::shared_ptr<Chunk>, ::luminumbra::body::TerrainLayers::kSlabBudget> resolved;
    if (layers && chunk && chunk->has_terrain_authority())
        resolved[static_cast<u32>(coords.y) % resolved.size()] = chunk;
    if (cached.valid && cached.complete && cached.sdf) {
        std::copy(cached.heights.begin(), cached.heights.end(), heights.begin());
    } else if (!cached.projected) {
        const auto column_key = World::ActivationResidencyIndex::column_key(chunk_x, chunk_z);
        const auto found_column = m_collision_columns.find(column_key);
        if (found_column != m_collision_columns.end()) {
            auto& column = found_column->second;
            // Only newly inventoried or replaced saved slabs need resolution.
            // Admission and edits already maintain resident scalar projections.
            while (!column.pending.empty()) {
                const i32 slab_y = *column.pending.begin();
                const IVec3 layer_coords(chunk_x, slab_y, chunk_z);
                // The baseline read already resolved this slab, including a
                // validated water-only fallback. Never ask the loader twice.
                auto authority = slab_y == coords.y ? chunk : find_streamed_chunk(layer_coords);
                if (!authority) {
                    const auto parked = m_parked.find(Chunk::calculate_id(layer_coords));
                    if (parked != m_parked.end())
                        authority = parked->second.chunk;
                }
                const bool layer_expected =
                    m_durable_chunks.contains(Chunk::calculate_id(layer_coords));
                if (slab_y != coords.y && layer_expected &&
                    (!authority || !authority->has_terrain_authority()))
                    authority = read_committed_chunk(layer_coords);
                if (m_durable_read_failed ||
                    (layer_expected && (!authority || !authority->has_simulation_authority())))
                    return false;
                update_collision_slab(layer_coords, authority);
                if (layers && authority && authority->has_terrain_authority())
                    resolved[static_cast<u32>(slab_y) % resolved.size()] = authority;
                // A partial/nonfinite SDF is retryable authority. Keep its
                // membership pending so a corrected record can replace it.
                const auto projected = column.slabs.find(slab_y);
                if (projected != column.slabs.end() && !projected->second.valid)
                    return false;
                column.pending.erase(slab_y);
            }
            if (column.invalid != 0)
                return false;
            cached.sdf = !column.runs.empty();
            // At most 289 samples and one logarithmic run lookup per sample.
            // Contiguous slabs clear a baseline down to their lowest base; the
            // highest solid sample then overlays it, exactly as descending slabs.
            for (std::size_t index = 0; index < heights.size(); ++index) {
                auto& height = heights[index];
                if (!std::isfinite(height))
                    return false;
                height = column.project(height, index);
            }
        }
        if (cached.sdf) {
            std::copy(heights.begin(), heights.end(), cached.heights.begin());
            cached.complete = true;
        }
        // Water-only and legacy empty-SDF inventories also finish this scan once.
        cached.projected = true;
    }
    const bool valid = std::all_of(heights.begin(), heights.end(), [](float height) {
        constexpr float kMinHeight = static_cast<float>(Chunk::kPackedMinY) * CHUNK_SIZE_Y;
        constexpr float kMaxHeight = (static_cast<float>(Chunk::kPackedMaxY) + 1) * CHUNK_SIZE_Y;
        return std::isfinite(height) && height >= kMinHeight && height < kMaxHeight;
    });
    cached.valid = valid;
    if (aggregate != m_collision_columns.end())
        cached.column_revision = aggregate->second.revision;
    if (valid && expected && !resident_terrain) {
        std::copy(heights.begin(), heights.end(), cached.heights.begin());
        cached.saved = true;
        cached.complete = true;
    } else if (valid && !(chunk && chunk->has_terrain_authority())) {
        if (heights_are_generated) {
            std::copy(heights.begin(), heights.end(), cached.heights.begin());
            cached.complete = true;
        } else if (baseline.empty()) {
            cached.complete = true;
        }
    }
    return valid && (!layers ||
                     sample_collision_layers(
                         cached, heights, *layers, resolved, heights_are_generated && !cached.sdf));
}

std::shared_ptr<Luminumbra::Chunk>
SHIELD_WorldSystem::find_streamed_chunk(const IVec3& coords) const {
    const auto it = m_streaming_state.chunks.find(Chunk::calculate_id(coords));
    return it != m_streaming_state.chunks.end() ? it->second : nullptr;
}

SHIELD_WorldSystem::ParkingStatus SHIELD_WorldSystem::parking_status() const {
    ParkingStatus status;
    status.parked_count = m_parked.size();
    status.parked_bytes = m_parked_bytes;
    status.blocked_dirty = m_parking_blocked_dirty;
    status.save_requested = m_persistence_save_requested;
    for (const auto& [id, parked] : m_parked) {
        (void)id;
        if (status.oldest_parked_tick < 0 ||
            (parked.tick >= 0 && parked.tick < status.oldest_parked_tick)) {
            status.oldest_parked_tick = parked.tick;
        }
    }
    return status;
}

std::shared_ptr<Luminumbra::Chunk>
SHIELD_WorldSystem::find_authoritative_chunk(const IVec3& coords) const {
    const ChunkID id = Chunk::calculate_id(coords);
    const auto it = m_streaming_state.chunks.find(id);
    if (it != m_streaming_state.chunks.end()) {
        return it->second;
    }
    const auto parked = m_parked.find(id);
    return parked != m_parked.end() ? parked->second.chunk : read_committed_chunk(coords);
}

std::shared_ptr<Chunk> SHIELD_WorldSystem::inspect_water_column(const IVec3& coords) const {
    if (!m_durable_residency || !m_water_system || coords.y != 0 ||
        coords.x < Chunk::kPackedMinXz || coords.x > Chunk::kPackedMaxXz ||
        coords.z < Chunk::kPackedMinXz || coords.z > Chunk::kPackedMaxXz || m_durable_read_failed) {
        throw std::invalid_argument("Regional water column inspection refused");
    }
    const auto id = Chunk::calculate_id(coords);
    const auto live = m_streaming_state.chunks.find(id);
    const auto parked = m_parked.find(id);
    const auto chunk = live != m_streaming_state.chunks.end() ? live->second
                       : parked != m_parked.end()             ? parked->second.chunk
                                                              : nullptr;
    // Loading arrays belong to a worker. An admitted or authority-bearing owner
    // refuses before its storage is read or replaced. A bare generation
    // placeholder has no simulation meaning: committed authority, else regional
    // generation, supersedes it, so streaming readiness never changes the result.
    if (chunk && chunk->get_state() == ChunkState::Loading) {
        if (m_admitted_water_columns.contains(id) || chunk->needs_authority()) {
            throw std::invalid_argument("Regional water column is still loading");
        }
    } else if (chunk && (m_admitted_water_columns.contains(id) || chunk->needs_authority())) {
        return chunk;
    }
    std::shared_ptr<Chunk> committed;
    if (!JobSystem::is_worker_thread()) {
        committed = read_committed_chunk(coords);
    } else if (m_durable_chunks.contains(id)) {
        // Regional admission can hold live save ownership while every I/O worker
        // in the world's pool waits for it. Load on the calling worker instead.
        try {
            if (!m_durable_chunk_loader) {
                throw std::runtime_error("durable chunk loader unavailable");
            }
            committed = m_durable_chunk_loader(coords);
            // Match read_committed_chunk for the Y=0 column checked above.
            if (!committed || committed->get_id() != id || committed->get_coords() != coords ||
                (committed->sdf_data.empty() && committed->heightmap_data.empty() &&
                 !(committed->has_water_authority() &&
                   Persistence::HasValidWaterColumnState(*committed)))) {
                throw std::runtime_error(
                    "expected durable chunk is missing, empty or has wrong identity");
            }
        } catch (const std::exception& error) {
            record_durable_read_failure(error.what());
            return nullptr;
        }
    }
    // The loader has completed and its populated storage belongs to the owner.
    // Match streamed adoption: saved generation output must not remain Loading.
    if (committed && committed->get_state() == ChunkState::Loading) {
        committed->set_state(ChunkState::Idle);
    }
    return committed;
}

void SHIELD_WorldSystem::migrate_restored_water_column(const std::shared_ptr<Chunk>& chunk) {
    if (m_water_system) {
        // Owner-thread, exactly one restored column (at most a 32x32 water grid).
        // Migration preserves sleep and never seeds a column without water sim.
        const std::unordered_map<ChunkID, std::shared_ptr<Chunk>> restored{
            {chunk->get_id(), chunk}};
        m_water_system->MigrateChunksToSimResolution(restored);
    }
}

std::size_t SHIELD_WorldSystem::water_column_capacity() const {
    return m_parked_bytes_limit == 0
               ? kMaxWaterReservations
               : std::min(kMaxWaterReservations,
                          m_parked_bytes_limit / kWaterColumnReservationBytes);
}

std::size_t
SHIELD_WorldSystem::water_column_reservation_headroom(std::span<const ChunkID> required) const {
    if (required.size() > RegionalWater::kMaxSimulationColumns ||
        !std::is_sorted(required.begin(), required.end()) ||
        std::adjacent_find(required.begin(), required.end()) != required.end()) {
        throw std::invalid_argument("Regional water required reservation set refused");
    }
    const auto capacity = water_column_capacity();
    auto remaining = capacity - std::min(capacity, m_water_column_reservations.size());
    for (const auto id : required) {
        if (!has_water_column_reservation(id) && remaining > 0) {
            --remaining;
        }
    }
    return remaining;
}

bool SHIELD_WorldSystem::has_water_column_reservation(ChunkID id) const {
    return m_water_column_reservations.contains(id);
}

bool SHIELD_WorldSystem::reserve_water_columns(std::span<const ChunkID> ids) {
    static_assert(kMaxWaterReservations >= RegionalWater::kMaxSimulationColumns);
    if (ids.size() > RegionalWater::kMaxSimulationColumns) {
        throw std::invalid_argument("Regional water reservation cap exceeded");
    }
    if (ids.empty()) {
        return true;
    }
    const auto limit = water_column_capacity();
    std::set<ChunkID> additions;
    for (const auto id : ids) {
        const auto coords = Chunk::decode_id(id);
        if (coords.y != 0 || Chunk::calculate_id(coords) != id) {
            throw std::invalid_argument("Invalid regional water reservation identity");
        }
        if (!m_water_column_reservations.contains(id)) {
            additions.insert(id);
        }
    }
    // Lowering the limit cannot revoke existing owners. Only new reservations
    // compete for capacity, equally on resident and absent paths.
    if (additions.empty()) {
        return true;
    }
    if (m_water_column_reservations.size() > limit ||
        additions.size() > limit - m_water_column_reservations.size()) {
        request_persistence_save();
        return false;
    }
    // Nodes are allocated privately before publishing any reservation.
    m_water_column_reservations.merge(additions);
    return true;
}

void SHIELD_WorldSystem::note_persistence_outcome(bool ok) {
    if (m_evictions_suspended != !ok) {
        m_evictions_suspended = !ok;
        ++m_dirty_generation;
    }
    if (!ok) {
        return;
    }
    // A save boundary may release only clean, committed reservations. A chunk
    // modified during serialization retains its reservation on both residency paths.
    for (auto it = m_water_column_reservations.begin(); it != m_water_column_reservations.end();) {
        const auto live = m_streaming_state.chunks.find(*it);
        const auto parked = m_parked.find(*it);
        const auto chunk = live != m_streaming_state.chunks.end() ? live->second
                           : parked != m_parked.end()             ? parked->second.chunk
                                                                  : nullptr;
        if (m_durable_chunks.contains(*it) &&
            (!chunk || (chunk->get_state() != ChunkState::Loading &&
                        !chunk->is_voxel_data_dirty() && !chunk->is_water_state_dirty()))) {
            it = m_water_column_reservations.erase(it);
        } else {
            ++it;
        }
    }
}

std::shared_ptr<Chunk> SHIELD_WorldSystem::resolve_water_column(const IVec3& coords) {
    // Validate identity without inspecting residency or committed payloads.
    if (coords.y != 0 || coords.x < Chunk::kPackedMinXz || coords.x > Chunk::kPackedMaxXz ||
        coords.z < Chunk::kPackedMinXz || coords.z > Chunk::kPackedMaxXz) {
        throw std::invalid_argument("Regional water column identity refused");
    }
    const auto id = Chunk::calculate_id(coords);
    const bool previously_reserved = m_water_column_reservations.contains(id);
    const std::array ids{id};
    if (!reserve_water_columns(ids)) {
        return nullptr;
    }
    struct ReservationRollback {
        std::set<ChunkID>& reservations;
        ChunkID id;
        bool keep;
        ~ReservationRollback() {
            if (!keep) {
                reservations.erase(id);
            }
        }
    } reservation{m_water_column_reservations, id, previously_reserved};
    auto chunk = inspect_water_column(coords);
    if (m_durable_read_failed) {
        throw std::invalid_argument("Regional water committed column unavailable");
    }
    const auto live = m_streaming_state.chunks.find(id);
    const auto parked = m_parked.find(id);
    const auto cached = live != m_streaming_state.chunks.end() ? live->second
                        : parked != m_parked.end()             ? parked->second.chunk
                                                               : nullptr;
    if (!chunk && cached && cached->get_state() != ChunkState::Loading) {
        chunk = cached;
    }
    if (chunk && chunk->has_water_authority()) {
        if (!Persistence::HasValidWaterColumnState(*chunk)) {
            throw std::invalid_argument("Incomplete regional water column authority");
        }
    }
    if (chunk && !chunk->has_water_authority() &&
        (chunk->sdf_provenance() == ChunkSdfProvenance::LoadedOrEdited ||
         chunk->is_water_state_dirty() || chunk->water_revision() != 0)) {
        throw std::invalid_argument("Regional water column requires legacy migration");
    }
    // Revalidate claimed state, but never replace a handle already admitted to
    // the executor, even before its first simulation step publishes authority.
    if (chunk && chunk == cached &&
        (m_admitted_water_columns.contains(id) || chunk->has_water_authority())) {
        reservation.keep = true;
        return chunk;
    }
    const bool saved_without_water =
        chunk && m_durable_chunks.contains(id) && !chunk->has_water_sim.load();
    const bool restored = chunk && (chunk->has_water_authority() || saved_without_water);
    const bool pristine =
        chunk && chunk == cached && !chunk->has_water_sim.load() && chunk->water_revision() == 0 &&
        chunk->current_water_resolution.load() == 8 && !chunk->is_water_sleeping.load() &&
        chunk->ticks_below_threshold == 0 && chunk->water_mesh_dirty_ticks == 0 &&
        std::bit_cast<u32>(chunk->max_water_delta_last_tick) == 0 &&
        chunk->sdf_data.size() == kFullSdfLattice &&
        chunk->heightmap_data.size() == kHeightmapCells && chunk->water_depth_mm.empty() &&
        chunk->water_bed_mm.empty() && chunk->water_edge_flux.empty() &&
        chunk->water_level_data.empty() && chunk->water_flow_data.empty() &&
        chunk->water_sim_terrain_height.empty() && chunk->water_rest_level.empty() &&
        chunk->water_src_mm.empty();
    const bool generate = !restored && !pristine;
    if (m_admitted_water_columns.size() >= RegionalWater::kMaxSimulationColumns) {
        throw std::invalid_argument("Regional water admission cap exceeded");
    }

    const Persistence::WorldSaveService::LiveSaveOwnership ownership;
    const auto previous_bytes = parked == m_parked.end() ? 0 : parked->second.bytes;
    const auto retained_bytes = m_parked_bytes - previous_bytes;
    // Reserve the largest 32x32 grid and source scratch (40 KiB), plus full
    // terrain including optional structure materials, BEFORE terrain generation.
    constexpr std::size_t water_bytes =
        std::size_t{32} * 32 * (5 * sizeof(std::int32_t) + 3 * sizeof(float) + sizeof(Vec2));
    constexpr std::size_t terrain_bytes =
        kFullSdfLattice * (sizeof(float) + sizeof(u8)) + kHeightmapCells * sizeof(float);
    const auto present_bytes = generate ? terrain_bytes : chunk->estimated_sim_bytes();
    if (present_bytes > std::numeric_limits<std::size_t>::max() - water_bytes) {
        throw std::length_error("Regional water column storage size overflow");
    }
    auto bytes = present_bytes + water_bytes;
    if (bytes > std::numeric_limits<std::size_t>::max() - retained_bytes) {
        throw std::length_error("Regional water column storage size overflow");
    }
    if (live == m_streaming_state.chunks.end() &&
        ((parked == m_parked.end() && m_parked.size() >= World::kMaxParkedChunks) ||
         (m_parked_bytes_limit > 0 && (retained_bytes > m_parked_bytes_limit ||
                                       bytes > m_parked_bytes_limit - retained_bytes)))) {
        request_persistence_save();
        return nullptr;
    }
    if (generate) {
        chunk = std::make_shared<Chunk>(coords);
        const auto scope = acquire_worldgen_sample_scope();
        GenerateChunkData(*chunk);
        ++m_water_columns_generated;
        chunk->set_state(ChunkState::Idle);
        // The preflight includes optional materials; charge only generated
        // storage plus the bounded future water grid when parking the result.
        const auto generated_bytes = chunk->estimated_sim_bytes();
        if (generated_bytes > std::numeric_limits<std::size_t>::max() - water_bytes) {
            throw std::length_error("Regional water column storage size overflow");
        }
        bytes = generated_bytes + water_bytes;
        // Admission leaves water unseeded and unclaimed for the regional executor.
    } else if (restored) {
        migrate_restored_water_column(chunk);
    }
    m_admitted_water_columns.insert(id);
    if (chunk == cached && live != m_streaming_state.chunks.end()) {
        reservation.keep = true;
        return chunk;
    }
    if (live != m_streaming_state.chunks.end()) {
        live->second->invalidate_near_terrain_snapshot();
        m_activation_index.erase(*live->second);
        invalidate_column_water_mesh(*live->second);
        note_digest_chunk(live->second, false, false);
        live->second = chunk;
        // The replacement can change the column's water source for every owner.
        m_activation_index.insert(chunk);
        invalidate_column_water_mesh(*chunk);
        m_activation_index.content_changed(coords);
        note_digest_chunk(chunk, false, true);
        invalidate_renderable_chunks();
        ++m_dirty_generation;
    } else {
        chunk->normalize_for_park();
        if (parked != m_parked.end()) {
            note_digest_chunk(parked->second.chunk, true, false);
        }
        m_parked.insert_or_assign(id, ParkedChunk{chunk, bytes, m_persistence_tick});
        note_digest_chunk(chunk, true, true);
        m_parked_bytes = retained_bytes + bytes;
    }
    invalidate_collision_samples(coords);
    reservation.keep = true;
    return chunk;
}

void SHIELD_WorldSystem::discard_unclaimed_water_columns(
    std::span<const std::shared_ptr<Chunk>> candidates, std::span<const ChunkID> reservations) {
    if (candidates.size() > RegionalWater::kMaxSimulationColumns ||
        reservations.size() > RegionalWater::kMaxSimulationColumns) {
        throw std::invalid_argument("Regional water candidate cleanup cap exceeded");
    }
    const Persistence::WorldSaveService::LiveSaveOwnership ownership;
    for (const auto& chunk : candidates) {
        const auto parked = chunk ? m_parked.find(chunk->get_id()) : m_parked.end();
        const auto live =
            chunk ? m_streaming_state.chunks.find(chunk->get_id()) : m_streaming_state.chunks.end();
        // Verify retained identity before touching storage that a worker may own.
        const bool retained =
            chunk && ((parked != m_parked.end() && parked->second.chunk == chunk) ||
                      (live != m_streaming_state.chunks.end() && live->second == chunk));
        if (!retained || chunk->get_state() == ChunkState::Loading) {
            continue;
        }
        if (chunk->needs_authority()) {
            // Published authority retains identity without this marker.
            m_admitted_water_columns.erase(chunk->get_id());
        }
        // Never erase a claimed owner. An initialized but not yet published
        // candidate still needs admission.
        if (chunk->needs_authority() || chunk->has_water_sim.load() ||
            chunk->water_revision() != 0) {
            continue;
        }
        // A live unclaimed admission keeps its marker until the chunk leaves
        // residency, so a later inspection cannot decode a committed record over
        // the canonical live handle.
        if (parked == m_parked.end() || parked->second.chunk != chunk) {
            continue;
        }
        m_water_column_reservations.erase(chunk->get_id());
        m_admitted_water_columns.erase(chunk->get_id());
        m_parked_bytes -= parked->second.bytes;
        note_digest_chunk(chunk, true, false);
        m_parked.erase(parked);
        invalidate_collision_samples(chunk->get_coords());
    }
    // Resolution can fail before returning a handle. Inspect only retained owners,
    // never worker arrays, disk records or terrain, for at most
    // RegionalWater::kMaxSimulationColumns reservations.
    for (const auto id : reservations) {
        const auto live = m_streaming_state.chunks.find(id);
        const auto parked = m_parked.find(id);
        const auto chunk = live != m_streaming_state.chunks.end() ? live->second
                           : parked != m_parked.end()             ? parked->second.chunk
                                                                  : nullptr;
        // A retained live, loading or unclaimed owner still consumes capacity.
        // Only retirement or a clean committed save may release its reservation.
        if (!chunk) {
            m_water_column_reservations.erase(id);
        }
    }
}

std::shared_ptr<Chunk> SHIELD_WorldSystem::read_committed_chunk(const IVec3& coords,
                                                                bool prepare_water) const {
    if (!m_durable_residency || !m_durable_chunks.contains(Chunk::calculate_id(coords)) ||
        m_durable_read_failed)
        return nullptr;
    try {
        if (!m_durable_chunk_loader)
            throw std::runtime_error("durable chunk loader unavailable");
        std::shared_ptr<Chunk> chunk;
        // Admission and fault reporting stay on the owner. The worker finishes
        // loading and any seed preparation before simulation can edit the chunk.
        RunWorkerBoundary(m_job_system, "committed-chunk-read", [&] {
            chunk = m_durable_chunk_loader(coords);
            if (!chunk || chunk->get_id() != Chunk::calculate_id(coords) ||
                chunk->get_coords() != coords ||
                (chunk->sdf_data.empty() && chunk->heightmap_data.empty() &&
                 !(coords.y == 0 && chunk->has_water_authority() &&
                   Persistence::HasValidWaterColumnState(*chunk))))
                throw std::runtime_error(
                    "expected durable chunk is missing, empty or has wrong identity");
            if (prepare_water) {
                // The loader's result is private until this boundary returns. Never
                // trust an external payload, even if world-local generation keys match.
                chunk->stage_water_seed_inputs({});
                const auto scope = acquire_worldgen_sample_scope();
                if (const auto inputs = request_water_seed_inputs(*chunk)) {
                    ComputeHighWaterSeedColumn(*inputs, coords, WaterSeedSite::DurableLoad);
                }
            }
        });
        return chunk;
    } catch (const std::exception& error) {
        record_durable_read_failure(error.what());
        return nullptr;
    }
}

void SHIELD_WorldSystem::record_durable_read_failure(const char* message) const {
    m_durable_read_failed = true;
    if (m_durable_chunk_fault) {
        m_durable_chunk_fault(message);
    }
}

std::vector<std::shared_ptr<Luminumbra::Chunk>> SHIELD_WorldSystem::snapshot_parked_chunks() const {
    std::vector<std::pair<ChunkID, std::shared_ptr<Luminumbra::Chunk>>> ordered;
    ordered.reserve(m_parked.size());
    for (const auto& [id, parked] : m_parked) {
        if (parked.chunk) {
            ordered.emplace_back(id, parked.chunk);
        }
    }
    std::sort(ordered.begin(), ordered.end(), [](const auto& lhs, const auto& rhs) {
        return lhs.first < rhs.first;
    });
    std::vector<std::shared_ptr<Luminumbra::Chunk>> chunks;
    chunks.reserve(ordered.size());
    for (auto& entry : ordered) {
        chunks.push_back(std::move(entry.second));
    }
    return chunks;
}

std::vector<std::shared_ptr<Luminumbra::Chunk>>
SHIELD_WorldSystem::snapshot_authoritative_chunks() const {
    std::vector<std::shared_ptr<Luminumbra::Chunk>> chunks = snapshot_streamed_chunks();
    if (!m_parked.empty()) {
        std::vector<std::shared_ptr<Luminumbra::Chunk>> parked = snapshot_parked_chunks();
        chunks.insert(chunks.end(), parked.begin(), parked.end());
    }
    return chunks;
}

void SHIELD_WorldSystem::set_durable_chunk_loader(
    std::function<std::shared_ptr<Chunk>(const IVec3&)> loader,
    std::function<void(std::string)> fault) {
    m_saved_ground.clear();
    for (auto& sample : m_collision_samples) {
        sample.valid = false;
    }
    for (const auto& [id, coords] : m_durable_chunks) {
        auto source = find_streamed_chunk(coords);
        if (!source) {
            const auto parked = m_parked.find(id);
            if (parked != m_parked.end())
                source = parked->second.chunk;
        }
        const auto key = World::ActivationResidencyIndex::column_key(coords.x, coords.z);
        if (source && source->has_terrain_authority() &&
            source->get_state() != ChunkState::Loading) {
            update_collision_slab(coords, source);
            m_collision_columns.at(key).pending.erase(coords.y);
        } else {
            m_collision_columns[key].pending.insert(coords.y);
        }
    }
    m_durable_chunk_loader = std::move(loader);
    m_durable_chunk_fault = std::move(fault);
}

u64 SHIELD_WorldSystem::digest_region_id(i32 rx, i32 rz) {
    return (static_cast<u64>(static_cast<u32>(rx)) << 32u) | static_cast<u32>(rz);
}

void SHIELD_WorldSystem::set_durable_residency(bool on) {
    if (m_durable_residency == on)
        return;
    wait_for_streaming_jobs();
    m_durable_residency = on;
    for (auto& sample : m_collision_samples) {
        sample.valid = false;
    }
    m_digest_members.clear();
    ++m_digest_membership_revision;
    // A mode transition inventories each existing item once. Ordinary flag-off
    // streaming never allocates or maintains the regional membership index.
    for (const auto& [id, chunk] : m_streaming_state.chunks) {
        (void)id;
        chunk->bind_water_changes(m_water_changes);
        note_digest_chunk(chunk, false, true);
    }
    for (const auto& [id, parked] : m_parked) {
        (void)id;
        parked.chunk->bind_water_changes(m_water_changes);
        note_digest_chunk(parked.chunk, true, true);
    }
    if (!on)
        return;
    for (const auto& [id, coords] : m_durable_chunks) {
        int rx = 0, rz = 0;
        Persistence::WorldSaveService::region_coords_for_chunk(coords, rx, rz);
        m_digest_members[digest_region_id(rx, rz)].durable.emplace(id, coords);
    }
}

bool SHIELD_WorldSystem::set_far_world_authority_changes(
    std::shared_ptr<World::FarWorldAuthorityChanges> changes) {
    wait_for_streaming_jobs();
    if (changes == m_far_world_changes) {
        return true;
    }
    if (changes) {
        const auto limit = changes->record_limit();
        if (m_streaming_state.chunks.size() > limit ||
            m_parked.size() > limit - m_streaming_state.chunks.size()) {
            return false;
        }
    }
    if (m_far_world_changes) {
        m_far_world_changes->clear();
    }
    m_far_world_changes = std::move(changes);
    if (!m_far_world_changes) {
        return true;
    }
    // One bounded inventory at attachment; ticks consume only typed changes.
    for (const auto& [id, chunk] : m_streaming_state.chunks) {
        (void)id;
        m_far_world_changes->membership(chunk, false, true);
    }
    for (const auto& [id, parked] : m_parked) {
        (void)id;
        m_far_world_changes->membership(parked.chunk, true, true);
    }
    return true;
}

void SHIELD_WorldSystem::note_digest_chunk(const std::shared_ptr<Chunk>& chunk,
                                           bool parked,
                                           bool present) {
    if (!chunk)
        return;
    if (parked) {
        const auto coords = chunk->get_coords();
        const auto key = World::ActivationResidencyIndex::column_key(coords.x, coords.z);
        if (present) {
            m_parked_columns[key].insert_or_assign(chunk->get_id(), chunk);
        } else {
            const auto column = m_parked_columns.find(key);
            if (column != m_parked_columns.end()) {
                column->second.erase(chunk->get_id());
                if (column->second.empty()) {
                    m_parked_columns.erase(column);
                }
            }
        }
    }
    if (m_far_world_changes) {
        m_far_world_changes->membership(chunk, parked, present);
    }
    // Every resident chunk reports water changes, so ownership promotion visits only the chunks
    // that changed. The regional membership index below stays durable-residency only.
    if (present)
        chunk->bind_water_changes(m_water_changes);
    if (!m_durable_residency)
        return;
    int rx = 0, rz = 0;
    Persistence::WorldSaveService::region_coords_for_chunk(chunk->get_coords(), rx, rz);
    const auto key = digest_region_id(rx, rz);
    auto region = m_digest_members.find(key);
    if (present) {
        auto& members = m_digest_members[key];
        auto& chunks = parked ? members.parked : members.live;
        const auto existing = chunks.find(chunk->get_id());
        if (existing != chunks.end() && existing->second == chunk)
            return;
        chunks.insert_or_assign(chunk->get_id(), chunk);
    } else if (region != m_digest_members.end()) {
        auto& chunks = parked ? region->second.parked : region->second.live;
        if (chunks.erase(chunk->get_id()) == 0)
            return;
        const auto live = region->second.live.find(chunk->get_id());
        const auto parked_chunk = region->second.parked.find(chunk->get_id());
        if ((live == region->second.live.end() || live->second != chunk) &&
            (parked_chunk == region->second.parked.end() || parked_chunk->second != chunk))
            chunk->bind_water_changes(nullptr);
        if (region->second.live.empty() && region->second.parked.empty() &&
            region->second.durable.empty())
            m_digest_members.erase(region);
    } else {
        return;
    }
    ++m_digest_membership_revision;
}

Persistence::RegionDigestInputs SHIELD_WorldSystem::region_digest_inputs(i32 rx, i32 rz) const {
    Persistence::RegionDigestInputs result;
    const auto region = m_digest_members.find(digest_region_id(rx, rz));
    if (region == m_digest_members.end())
        return result;
    for (const auto& [id, chunk] : region->second.live) {
        (void)id;
        result.live.push_back(chunk);
    }
    for (const auto& [id, chunk] : region->second.parked) {
        (void)id;
        result.parked.push_back(chunk);
    }
    for (const auto& [id, coords] : region->second.durable) {
        (void)id;
        result.durable.push_back(coords);
    }
    m_region_digest_input_items +=
        result.live.size() + result.parked.size() + result.durable.size();
    return result;
}

bool SHIELD_WorldSystem::has_region_members(i32 rx, i32 rz) const {
    return m_digest_members.contains(digest_region_id(rx, rz));
}

std::vector<std::pair<i32, i32>> SHIELD_WorldSystem::authority_region_keys() const {
    std::set<std::pair<i32, i32>> keys;
    for (const auto& [id, region] : m_digest_members) {
        (void)id;
        std::optional<IVec3> coordinates;
        if (!region.durable.empty()) {
            coordinates = region.durable.begin()->second;
        } else {
            const auto qualifies = [](const auto& member) {
                const auto& chunk = member.second;
                return chunk && chunk->needs_authority() &&
                       (chunk->get_state() != ChunkState::Loading ||
                        (chunk->has_water_authority() && !chunk->has_terrain_authority()));
            };
            const auto live = std::find_if(region.live.begin(), region.live.end(), qualifies);
            if (live != region.live.end()) {
                coordinates = live->second->get_coords();
            } else {
                const auto parked = std::find_if(
                    region.parked.begin(), region.parked.end(), [](const auto& member) {
                        return member.second && member.second->needs_authority();
                    });
                if (parked != region.parked.end())
                    coordinates = parked->second->get_coords();
            }
        }
        if (coordinates.has_value()) {
            int rx = 0, rz = 0;
            Persistence::WorldSaveService::region_coords_for_chunk(coordinates.value(), rx, rz);
            keys.emplace(rx, rz);
        }
    }
    return {keys.begin(), keys.end()};
}

void SHIELD_WorldSystem::remember_durable_chunks(const std::vector<IVec3>& coords) {
    // Called after each committed save generation, even for already known ids.
    m_saved_ground.clear();
    for (auto& sample : m_collision_samples) {
        sample.valid = false;
    }
    for (const auto& coord : coords) {
        const auto id = Chunk::calculate_id(coord);
        const bool inserted = m_durable_chunks.emplace(id, coord).second;
        auto source = find_streamed_chunk(coord);
        if (!source) {
            const auto parked = m_parked.find(id);
            if (parked != m_parked.end())
                source = parked->second.chunk;
        }
        const auto key = World::ActivationResidencyIndex::column_key(coord.x, coord.z);
        if (source && source->has_terrain_authority() &&
            source->get_state() != ChunkState::Loading) {
            // Resident inventory publication finishes admission now, so a cold
            // query after an edit never reprojects the other saved slabs.
            update_collision_slab(coord, source);
            m_collision_columns.at(key).pending.erase(coord.y);
        } else {
            // Metadata alone has no SDF to project. Resolve each new committed
            // input once, at its first owner-thread collision admission.
            m_collision_columns[key].pending.insert(coord.y);
        }
        if (!inserted || !m_durable_residency)
            continue;
        int rx = 0, rz = 0;
        Persistence::WorldSaveService::region_coords_for_chunk(coord, rx, rz);
        m_digest_members[digest_region_id(rx, rz)].durable.insert_or_assign(id, coord);
        ++m_digest_membership_revision;
    }
}

void SHIELD_WorldSystem::forget_durable_chunks(const std::vector<IVec3>& coords) {
    for (const auto& coord : coords) {
        const auto id = Chunk::calculate_id(coord);
        if (m_durable_chunks.erase(id) == 0)
            continue;
        if (!m_streaming_state.chunks.contains(id) && !m_parked.contains(id)) {
            update_collision_slab(coord, nullptr);
            const auto key = World::ActivationResidencyIndex::column_key(coord.x, coord.z);
            auto& column = m_collision_columns.at(key);
            column.pending.erase(coord.y);
            if (column.slabs.empty() && column.pending.empty())
                m_collision_columns.erase(key);
        }
        for (auto& sample : m_collision_samples) {
            if (sample.x == coord.x && sample.z == coord.z)
                sample.valid = false;
        }
        if (!m_durable_residency)
            continue;
        int rx = 0, rz = 0;
        Persistence::WorldSaveService::region_coords_for_chunk(coord, rx, rz);
        const auto region = m_digest_members.find(digest_region_id(rx, rz));
        if (region != m_digest_members.end()) {
            region->second.durable.erase(id);
            if (region->second.live.empty() && region->second.parked.empty() &&
                region->second.durable.empty())
                m_digest_members.erase(region);
        }
        ++m_digest_membership_revision;
    }
}

void SHIELD_WorldSystem::replace_durable_chunks(const std::vector<IVec3>& coords) {
    if (!m_durable_chunks.empty() && m_durable_residency) {
        for (auto region = m_digest_members.begin(); region != m_digest_members.end();) {
            region->second.durable.clear();
            if (region->second.live.empty() && region->second.parked.empty())
                region = m_digest_members.erase(region);
            else
                ++region;
        }
        ++m_digest_membership_revision;
    }
    // Inventory replacement is an explicit load boundary, never a tick traversal.
    for (const auto& [id, coord] : m_durable_chunks) {
        if (!m_streaming_state.chunks.contains(id) && !m_parked.contains(id)) {
            update_collision_slab(coord, nullptr);
            const auto key = World::ActivationResidencyIndex::column_key(coord.x, coord.z);
            auto& column = m_collision_columns.at(key);
            column.pending.erase(coord.y);
            if (column.slabs.empty() && column.pending.empty())
                m_collision_columns.erase(key);
        }
    }
    m_durable_chunks.clear();
    m_saved_ground.clear();
    remember_durable_chunks(coords);
    // The inventory now comes from a validated snapshot; a read fault against the
    // replaced inventory no longer blocks reads, edits or generation.
    m_durable_read_failed = false;
}

std::vector<IVec3> SHIELD_WorldSystem::durable_chunk_inventory() const {
    std::vector<IVec3> result;
    result.reserve(m_durable_chunks.size());
    for (const auto& [id, coords] : m_durable_chunks) {
        (void)id;
        result.push_back(coords);
    }
    return result;
}

bool SHIELD_WorldSystem::restore_authoritative_chunk(const IVec3& coords) {
    if (!m_durable_residency)
        return false;
    if (m_durable_read_failed)
        return true; // fail-stop: suppress generation even on subsequent requests
    const auto id = Chunk::calculate_id(coords);
    const auto resident = m_streaming_state.chunks.find(id);
    if (resident != m_streaming_state.chunks.end() && resident->second &&
        (resident->second->has_water_authority() ||
         resident->second->has_pending_water_retirement() || !resident->second->sdf_data.empty() ||
         !resident->second->heightmap_data.empty()))
        return true;
    const auto discard_placeholder = [&] {
        if (resident == m_streaming_state.chunks.end())
            return;
        if (resident->second) {
            resident->second->invalidate_near_terrain_snapshot();
            m_activation_index.erase(*resident->second);
            invalidate_column_water_mesh(*resident->second);
            note_digest_chunk(resident->second, false, false);
        }
        invalidate_renderable_chunks();
        m_streaming_state.chunks.erase(resident);
    };
    if (m_parked.contains(id)) {
        discard_placeholder();
        return unpark_chunk(id);
    }
    if (!m_durable_chunks.contains(id))
        return false;
    try {
        const auto chunk = read_committed_chunk(coords, true);
        if (!chunk)
            return true; // the shared loader has already recorded the fail-stop refusal
        chunk->normalize_for_park();
        discard_placeholder();
        // Public adoption retires foreign-world inputs. This exact loader just
        // prepared the private result in this world, under the sampling epoch.
        auto seed_inputs = chunk->take_water_seed_inputs();
        if (!adopt_streamed_chunk(chunk))
            throw std::runtime_error("duplicate durable chunk adoption");
        chunk->stage_water_seed_inputs(std::move(seed_inputs));
        migrate_restored_water_column(chunk);
        ++m_dirty_generation;
    } catch (const std::exception& error) {
        record_durable_read_failure(error.what());
    }
    return true;
}

void SHIELD_WorldSystem::release_clean_parked_chunks() {
    if (!m_durable_residency || !m_durable_chunk_loader)
        return;
    const auto parked_count = m_parked.size();
    for (auto it = m_parked.begin(); it != m_parked.end();) {
        const auto& chunk = it->second.chunk;
        if (chunk && (m_durable_chunks.contains(it->first) || !chunk->needs_authority()) &&
            !chunk->is_voxel_data_dirty() && !chunk->is_water_state_dirty()) {
            m_parked_bytes -= it->second.bytes;
            note_digest_chunk(it->second.chunk, true, false);
            m_admitted_water_columns.erase(it->first);
            m_water_column_reservations.erase(it->first);
            const auto retired_coords = chunk->get_coords();
            const bool durable = m_durable_chunks.contains(it->first);
            it = m_parked.erase(it);
            if (!durable)
                invalidate_collision_samples(retired_coords);
        } else {
            ++it;
        }
    }
    if (m_parked.size() != parked_count) {
        ++m_dirty_generation; // freed capacity can unblock deferred evictions
    }
}

bool SHIELD_WorldSystem::unpark_chunk(ChunkID id) {
    const auto it = m_parked.find(id);
    if (it == m_parked.end()) {
        return false;
    }
    std::shared_ptr<Luminumbra::Chunk> chunk = std::move(it->second.chunk);
    m_parked_bytes = m_parked_bytes >= it->second.bytes ? m_parked_bytes - it->second.bytes : 0u;
    if (m_streaming_state.chunks.find(id) != m_streaming_state.chunks.end()) {
        note_digest_chunk(chunk, true, false);
        m_parked.erase(it);
        LUMINUMBRA_CORE_ERROR("unpark_chunk: id {} is both parked and resident; keeping resident",
                              id);
        return true;
    }
    if (chunk) {
        chunk->current_lod.store(-1, std::memory_order_release);
        set_renderable_chunk_state(*chunk, Luminumbra::ChunkState::Idle);
        m_activation_index.insert(chunk);
        invalidate_column_water_mesh(*chunk);
        note_digest_chunk(chunk, false, true);
        invalidate_renderable_chunks();
        m_streaming_state.chunks.emplace(id, chunk);
        ++m_dirty_generation;
    }
    note_digest_chunk(chunk, true, false);
    m_parked.erase(it);
    return true;
}

SHIELD_WorldSystem::WaterAuthorityPublication
SHIELD_WorldSystem::prepare_water_authority_publication(std::span<Chunk* const> chunks) {
    if (chunks.size() > (std::size_t{1} << 20)) {
        throw std::invalid_argument("Water authority participant cap exceeded");
    }
    WaterAuthorityPublication publication;
    publication.lock = std::unique_lock<std::mutex>(m_far_lod_region_revision_mutex);
    publication.revision = m_far_lod_authority_revision.load(std::memory_order_acquire);
    constexpr int per_region = World::kFarLodRegionSizeMeters / CHUNK_SIZE_X;
    for (const auto* chunk : chunks) {
        if (!chunk) {
            throw std::invalid_argument("Missing water authority participant");
        }
        if (chunk->sdf_provenance() == ChunkSdfProvenance::LoadedOrEdited) {
            continue;
        }
        if (publication.revision == std::numeric_limits<u64>::max()) {
            throw std::invalid_argument("Water authority revision overflow");
        }
        ++publication.revision;
        const auto coords = chunk->get_coords();
        const int rx = static_cast<int>(std::floor(static_cast<double>(coords.x) / per_region));
        const int rz = static_cast<int>(std::floor(static_cast<double>(coords.z) / per_region));
        const auto local_x =
            static_cast<std::int64_t>(coords.x) - static_cast<std::int64_t>(rx) * per_region;
        const auto local_z =
            static_cast<std::int64_t>(coords.z) - static_cast<std::int64_t>(rz) * per_region;
        const int adjacent_x = local_x == 0 ? rx - 1 : local_x == per_region - 1 ? rx + 1 : rx;
        const int adjacent_z = local_z == 0 ? rz - 1 : local_z == per_region - 1 ? rz + 1 : rz;
        for (const int x : {rx, adjacent_x}) {
            for (const int z : {rz, adjacent_z}) {
                publication.revisions[{x, z}] = publication.revision;
            }
        }
    }
    return publication;
}

void SHIELD_WorldSystem::publish_water_authority(WaterAuthorityPublication&& publication) noexcept {
    for (const auto& [key, revision] : publication.revisions) {
        const auto found = m_far_lod_region_revisions.find(key);
        if (found != m_far_lod_region_revisions.end()) {
            found->second = revision;
        }
    }
    m_far_lod_region_revisions.merge(publication.revisions);
    m_far_lod_authority_revision.store(publication.revision, std::memory_order_release);
}

void SHIELD_WorldSystem::sync_water_authority() {
    const auto promote = [this](const std::shared_ptr<Luminumbra::Chunk>& chunk) {
        if (chunk)
            chunk->acknowledge_water_change();
        if (!chunk || !chunk->is_water_state_dirty()) {
            return;
        }
        if (chunk->sdf_provenance() != ChunkSdfProvenance::LoadedOrEdited) {
            bump_far_lod_authority_revision(chunk->get_coords(), false);
        }
        chunk->set_water_authority();
        chunk->mark_water_data_dirty();
        chunk->clear_water_state_dirty();
        if (m_waterAuthorityObserver)
            m_waterAuthorityObserver(chunk->get_coords());
    };
    m_water_changes->take(m_pending_water_changes);
    for (const auto id : m_pending_water_changes) {
        ++m_water_authority_input_items;
        const auto live = m_streaming_state.chunks.find(id);
        if (live != m_streaming_state.chunks.end()) {
            promote(live->second);
            continue;
        }
        const auto parked = m_parked.find(id);
        if (parked != m_parked.end())
            promote(parked->second.chunk);
    }
    m_pending_water_changes.clear();
}

bool SHIELD_WorldSystem::adopt_streamed_chunk(const std::shared_ptr<Luminumbra::Chunk>& chunk) {
    if (!chunk) {
        return false;
    }
    const Persistence::WorldSaveService::LiveSaveOwnership ownership;
    //   lifecycle rule (streaming-owned, NOT the persistence
    // codec's business): a save captured between generation-job completion and
    // the main-thread Loading→Idle publish (the save quiesce is deliberately
    // non-publishing) carries Loading WITH populated voxel data. The data is
    // complete generation output, so the adoptee enters as Idle. Water ownership
    // or retirement alone cannot prove that a Loading chunk is quiescent.
    // Persisted water-only chunks settle at world adoption or normalize_for_park().
    if (chunk->get_state() == Luminumbra::ChunkState::Loading &&
        (!chunk->sdf_data.empty() || !chunk->heightmap_data.empty())) {
        set_renderable_chunk_state(*chunk, Luminumbra::ChunkState::Idle);
    }
    if (!m_parked.empty()) {
        const auto parked = m_parked.find(chunk->get_id());
        if (parked != m_parked.end()) {
            // The loaded record explicitly retires parked session state for the same id.
            m_admitted_water_columns.erase(chunk->get_id());
            m_parked_bytes =
                m_parked_bytes >= parked->second.bytes ? m_parked_bytes - parked->second.bytes : 0u;
            note_digest_chunk(parked->second.chunk, true, false);
            m_parked.erase(parked);
        }
    }
    if (m_durable_residency && chunk->has_water_sim.load(std::memory_order_acquire) &&
        chunk->sdf_provenance() == ChunkSdfProvenance::LoadedOrEdited) {
        // Saved terrain authority that also carries water remains sticky across backfills.
        // Water-only records already restore their separate authority from water_state.
        chunk->set_water_authority();
    }
    // Even an insertion that rehashes changes the reference scan's iteration order.
    if (!m_streaming_state.chunks.contains(chunk->get_id())) {
        invalidate_renderable_chunks();
    }
    const bool adopted = m_streaming_state.chunks.emplace(chunk->get_id(), chunk).second;
    if (adopted && chunk->sdf_provenance() == ChunkSdfProvenance::LoadedOrEdited) {
        bump_far_lod_authority_revision(chunk->get_coords());
    }
    if (adopted) {
        invalidate_collision_samples(chunk->get_coords());
        chunk->invalidate_near_terrain_snapshot();
        note_digest_chunk(chunk, false, true);
        // Derived payloads belong to the producing world, never to a saved or
        // externally adopted chunk (world-local generation numbers can coincide).
        chunk->stage_water_seed_inputs({});
        m_activation_index.insert(chunk);
        invalidate_column_water_mesh(*chunk);
        m_activation_index.content_changed(chunk->get_coords());
        ++m_dirty_generation;
    }
    return adopted;
}

} // namespace Luminumbra::Systems
