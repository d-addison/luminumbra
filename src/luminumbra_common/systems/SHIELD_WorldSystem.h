#pragma once

#include "body/TerrainLayers.h"
#include "world/StreamingBounds.h"

#include "../../../include/luminumbra/core/Types.h"
#include "../core/JobSystem.h"
#include "../core/Steps.h"
#include "../world/ActivationResidencyIndex.h"
#include "../world/BiomeTable.h"
#include "../world/Chunk.h"
#include "../world/FarLodStore.h"
#include "../world/FarVolume.h"
#include "../world/LakeField.h"
#include "../world/RegionCache.h"
#include "../world/RockField.h"
#include "../world/SceneSolids.h"
#include "../world/SimulationTerrain.h"
#include "../world/StructurePlacement.h"
#include "../world/WorldgenDependencySnapshot.h"
#include "FastNoise/FastNoise.h"
#include "core/Profiler.h"
#include "core/WaterSeedColumnCache.h"
#include "entt/entity/registry.hpp"
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <span>
#include <stop_token>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Luminumbra::Persistence {
struct RegionDigestInputs;
struct SimulationTerrainSource;
} // namespace Luminumbra::Persistence

namespace Luminumbra::World {
class LandmarkVolumes;
struct WaterfallSite;
} // namespace Luminumbra::World

namespace Luminumbra::world {
class GameSession;
}

namespace Luminumbra::World {
struct StartChoice;
}

namespace Luminumbra::Systems {

class FarDensityBlock;
class FarDensityJobs;
class PhysicsSystem;
class WaterSystem;
class WeatherSystem;                               // Weather-driven rain passthrough.
inline constexpr int kSurfaceSamplingRevision = 2; // Complete material and activation sampling.
inline constexpr int kClimateTerrainRevision = 3;
inline constexpr int kCaveRoofTerrainRevision = 4;
// Opt-in rule for where a new world's player begins (generation_params.start). Absent, the start
// is the ring search of World::TerrainSpawn, bit for bit. Present, the start is the first place
// outward from the origin that has dry ground to walk away from and a landmark in sight a walk
// of min_walk_s to max_walk_s away (see world/LandmarkStart.h). It does not shape terrain.
struct StartLandmarkRule {
    bool enabled = false;
    float min_relief_m = 100.0f;
    float min_walk_s = 300.0f;
    float max_walk_s = 600.0f;
    float search_radius_m = 1024.0f; // candidates lie within this distance of the origin
    int max_candidates = 64;         // hard cap on candidates judged
};

struct TerrainGenParams {
    // The preset load result carries its immutable inputs through parameter
    // adoption (including GameSession create/open). Null retains direct loading.
    std::shared_ptr<const World::WorldgenDependencySnapshot> worldgen_dependencies;
    // Saved presets without this selector retain historical activation spans and
    // vertex materials. Revision 2 adds complete sampling. Revision 3 changes
    // generated terrain and the hydraulic-erosion substrate for new worlds.
    int surface_sampling_revision = 1;
    float base_frequency = 0.01f;
    float base_amplitude = 50.0f;
    int octaves = 4;
    float persistence = 0.5f;
    float lacunarity = 2.0f;
    float height_offset = 0.0f;

    bool caves_enabled = true;
    float cave_frequency = 0.02f;
    float cave_threshold = 0.7f;
    float cave_carve_value = 2.0f;
    // Noise-router caves combine cheese rooms, spaghetti tunnels and Worley caverns.
    float spaghetti_frequency = 0.04f; // tunnel noise scale (higher = tighter winding)
    float spaghetti_thickness = 0.08f; // |noise| < this carves a tunnel (wider = fatter)
    float worley_frequency = 0.016f;   // CHEESE cavern cell scale (lower = bigger rooms)
    float worley_threshold =
        0.62f; // / < this => open room (cell interior); higher = more/bigger caverns

    // ---  surface-breaking caves / sinkholes / cave-mouths (enabled by default) ---
    // Makes the 18 m surface cap (kCaveSurfaceCapDepth) a PER-COLUMN field so the
    // EXISTING cave noise reaches the surface ONLY inside hashed feature
    // footprints, plus a bounded analytic sinkhole carve. Placement is a pure
    // unsigned fn of integer doline-cell coords + seed (SplitMix64 + CellSeed with
    // a distinct salt), combined with caves via commutative+associative ops only
    // (hard max / exp-smin) so chunk seams and the SIMD/scalar paths cannot
    // diverge. The carve is VISUAL/terrain-field only (the integer sim reads the
    // resulting density classification, never the float carve math), same rule as
    // procedural trees. When surface_breaks_enabled == false every path takes the
    // ORIGINAL float-op sequence (sample_surface_breaks returns {18,0} and the
    // helpers fall through), so the output is byte-identical -> world_hash
    // unchanged. World_hash-affecting when enabled -> deliberate re-pin.
    //   feature_cell_size  -- doline cell grid pitch (~128 m); a 3x3 neighbor scan
    //                         suffices because max_feature_radius < feature_cell_size.
    //   max_feature_radius -- finite support clamp on a feature's surface footprint.
    //   carve_smoothness   -- exp-smin k for the cone/capsule lip (0 => hard max).
    //   entrance_min_cap   -- floor the per-column cap drops to inside a feature
    //                         (0 => cave noise fully exposed; small positive keeps a thin lip).
    bool surface_breaks_enabled = true;
    float surface_break_density = 0.0f; // Bernoulli accept prob per doline cell
    float feature_cell_size = 128.0f;   // doline cell pitch (m)
    float max_feature_radius = 60.0f;   // MUST be < feature_cell_size (asserted)
    float carve_smoothness = 0.0f;      // exp-smin k (0 => hard max)
    float entrance_min_cap = 0.0f;      // metres the cap floors to inside a feature

    bool island_mask_enabled = true;
    float island_mask_frequency = 0.004f;

    // --- terrain shaping (unconditional) ---
    // Three 2D control channels modulate the base FBM detail channel:
    //   continentalness (m_seed + 3) -> continental_spline -> base elevation
    //   erosion         (m_seed + 4) -> erosion_spline     -> amplitude mult
    //   peaks/valleys   (m_seed + 5) -> peaks_spline       -> ridge term
    // plus a 2-channel simplex domain warp (m_seed + 6 / + 7) applied to the
    // BASE noise (and pv) sample coordinates. Seed offsets are pinned by the
    //  seed registry (the deterministic runtime contract section 2).
    // Splines are monotone piecewise-linear [input, output] control points
    // evaluated with plain lerp + endpoint clamping (no smoothstep, so the
    // scalar and batch paths cannot diverge).
    float continentalness_frequency = 0.0008f;
    float erosion_frequency = 0.0015f;
    float peaks_frequency = 0.004f;
    float peaks_amplitude = 90.0f;
    float domain_warp_amplitude = 30.0f;
    float domain_warp_frequency = 0.006f;
    // Crease relief: long crest belts and gorges cut from zero-lines of two
    // noise fields (seeds +13 / +15). Metres of crest rise / floor depth; zero
    // disables the term, which then costs nothing and leaves every height
    // bit-identical. Honoured only from the climate-terrain revision on.
    float ridge_amplitude = 0.0f;
    float ridge_frequency = 0.0012f;
    float ridge_width = 0.5f;     // |noise| at which a belt flank reaches the ground
    float ridge_variation = 0.0f; // 0..1, share of crest rise lost at saddles
    float gorge_depth = 0.0f;
    float gorge_frequency = 0.0010f;
    float gorge_width = 0.4f;     // |noise| at which a gorge wall meets the plateau
    float gorge_variation = 0.0f; // 0..1, share of depth lost at fords
    float crease_onset = -0.2f;   // continentalness above which creases fade in
    std::vector<std::array<float, 2>> continental_spline;
    std::vector<std::array<float, 2>> erosion_spline;
    std::vector<std::array<float, 2>> peaks_spline;
    // Crowns: relief above the peaks spline. The spline output is capped at 1 so every
    // column past its last rising point is one flat shelf; a crown adds a ridged
    // second layer over the columns whose peaks/valleys value passes crown_start, so
    // towers end in spires and notches. Off when crown_height_m is 0, which takes no
    // extra noise sample and changes nothing (byte-zero drift).
    float crown_height_m = 0.0f;    // metres at full peaks/valleys, no erosion
    float crown_start = 0.62f;      // peaks/valleys value where the crown begins
    float crown_frequency = 0.006f; // crown feature scale, per metre
    int crown_sharpness = 2; // whole exponent on the ridged value: higher is sparser, sharper

    // ---  biome selection (enabled by default) ---
    // Biomes are opt-in via the preset block "biomes": {"table": "..."}. When
    // biomes_enabled is false the world system never builds the temperature
    // (+8) / humidity (+9) climate noises and never loads a biome table, so
    // every height AND material path is bit-identical to the pre-biome
    // implementation (the worldgen snapshot/hash fixtures prove byte-zero
    // drift). biome_table_path is relative to data/ (e.g. "common/biomes.json").
    //  mixes the loaded table's content hash into ComputeTerrainParamsHash
    // so pristine far-LOD tiles self-invalidate on a table content change.
    bool biomes_enabled = true;
    // UTF-8; decode explicitly before filesystem access.
    std::string biome_table_path = "data/common/biomes.json";
    float temperature_frequency = 0.005f;
    float humidity_frequency = 0.005f;
    // Per-biome morphology: when enabled, the peaks/ridge term is scaled
    // by the (continuous) temperature field — cold/alpine ground gets taller, more
    // rugged peaks; warm lowlands stay gentler — so biomes differ in SHAPE, not
    // just material. Smooth (climate noise is continuous) so there are no seams,
    // and it only touches the ridge term (base relief unchanged) to keep the
    // hypsometric/spectral realism gate in band. Disabled -> byte-zero drift.
    bool biome_relief_enabled = true;
    float biome_relief_strength = 0.45f; // ridge scale span: warm *(1-s).. cold *(1+s)

    // Cliffs / escarpments: in cliff-zones (a smooth noise mask, seed
    // +12) the shaped height snaps toward flat benches with steep risers, so the
    // marching-cubes surface forms mesa/canyon cliff faces. Pure heightfield ->
    // no holes / floating geometry, fully deterministic. Blended by the mask so
    // cliff zones sit naturally amid normal foothills. Disabled -> byte-zero drift.
    bool cliffs_enabled = true;
    float cliff_frequency = 0.0011f; // cliff-zone mask feature scale
    float cliff_threshold = 0.4f; // mask value above which terracing engages (matches default.json)
    float cliff_step = 11.0f;     // metres per bench (cliff face height)

    // ---  PV-band rivers (enabled by default) ---
    // Chunk-local river carve on the +10 ridged noise (seed registry). The
    // folded PV value PV = 1 - |3*|r| - 2| (Minecraft 1.18 weirdness->PV) of
    // the +10 noise selects the rivers where it falls in the VALLEYS band
    // [river_pv_min, river_pv_max] = [-1.0, -0.85] (research Area 1); the same
    // +10 noise modulates width/wobble. Carving lowers the terrain floor below
    // SEA_LEVEL where the carve cap permits; perched courses start with finite
    // generated water bounded by the carved bank. Bank material is the biome filler.
    // Applied inside ComputeShapedHeight so near chunks AND far tiles agree at
    // the seam. With rivers_enabled false the height path is bit-identical to
    // pre-river generation (byte-zero drift).
    bool rivers_enabled = true;
    float river_frequency = 0.0016f;
    float river_pv_min = -1.0f;    // valleys band lower edge (folded PV)
    float river_pv_max = -0.85f;   // valleys band upper edge (folded PV)
    float river_depth = 8.0f;      // metres of generated depth at full river influence
    float river_max_carve = 60.0f; // clamp on terrain lowered into the channel
    // River terraces: after the channel is carved, the bed is lowered onto flat treads
    // joined by short falls, spaced river_terrace_step_m apart in height. The generated
    // water level follows the bed, so every tread holds a level pool. Weighted by river
    // influence above river_terrace_min_influence so the banks blend into the plain
    // channel. Off when the step is 0 or rivers are off (byte-zero drift).
    float river_terrace_step_m = 0.0f;
    float river_terrace_min_influence = 0.1f;
    float river_terrace_riser = 0.4f; // share of each step spent falling (rest is tread)
    // Lakes: World::LakeField lays one flat lake inside a closed contour of the lake
    // noise (smooth FBM, seed +11) above lake_threshold. Its level stands lake_bank_offset
    // below the lowest finished ground along its shore, so the ground always holds it.
    // The basin is carved below that level. WaterLevelAt returns the level for the water
    // mesh and the WaterSystem's initial rest level. Finite hydrology can drain it.
    bool lakes_enabled = true;
    float lake_frequency = 0.0009f; // ~1100 m feature scale
    float lake_threshold = 0.52f;   // lake field value above which a lake forms (moderate)
    float lake_depth = 5.0f;        // metres the basin floor sits below the lake surface
    float lake_max_carve = 16.0f;   // clamp on terrain lowered into the basin
    float lake_bank_offset = 2.0f;  // lake surface sits this far below the local land level (banks)
    // fnv1a64 of the canonicalized biome table content, stamped by the world
    // system when it loads the table (0 when biomes are disabled or the table
    // failed to load). ComputeTerrainParamsHash mixes this in so pristine
    // far-LOD tiles self-invalidate when the table content changes even though
    // the path is unchanged.
    u64 biome_table_content_hash = 0;
    // structures. When enabled, the world system places jigsaw
    // structures (data/common/structures/<type>/) through the normal edit path
    // during chunk generation. structures_content_hash is the fnv1a64 of the
    // loaded template pools' content; ComputeTerrainParamsHash mixes it in (only
    // when enabled) so pristine far tiles self-invalidate on a template change.
    // Disabled (the default preset) => byte-zero drift, identical hashes.
    bool structures_enabled = true;
    u64 structures_content_hash = 0;
    // Absolute path to data/common/structures (resolved by the preset loader,
    // mirrors biome_table_path). The world system loads every <type>/ pool here
    // when structures_enabled.
    // UTF-8; decode explicitly before filesystem access.
    std::string structures_data_dir = "data/common/structures";

    // hydraulic/thermal RELIEF. When enabled, a deterministic per-region
    // erosion bake (HydraulicErosion) carves drainage/talus into the analytic
    // surface; ComputeShapedHeightSample adds the baked offset so EVERY height
    // consumer (collision/spawn/water/far-LOD/mesh) sees the eroded surface
    // (decision a). Distinct from the analytic `erosion` CONTROL noise (seed +4,
    // erosion_spline) which only modulates amplitude -- this is an absolute
    // height offset in metres. Disabled (the default preset) => byte-zero drift,
    // identical hashes (ComputeShapedHeightSample/Grid skip the lookup, marker
    // 0x06 is not mixed). World_hash-affecting when enabled -> deliberate bump.
    bool hydro_enabled = true;
    int hydro_iterations = 24;       // erosion sweeps (also the halo cell radius)
    float hydro_cell_size_m = 8.0f;  // erosion grid resolution (coarse macro relief)
    float hydro_talus_height = 1.2f; // thermal stable per-cell delta (m, at cell size)
    float hydro_thermal_rate = 0.5f;
    float hydro_rain_per_sweep = 0.02f;
    float hydro_solubility = 0.10f;
    float hydro_deposition = 0.10f;
    float hydro_evaporation = 0.20f;
    float hydro_sediment_capacity = 0.40f;
    float hydro_max_offset = 24.0f; // clamp |offset| (m)
    StartLandmarkRule start;        // not terrain: where the player begins
};

// True when crease relief shapes the heights: from the climate-terrain revision on,
// with a ridge or gorge term set. Crest tops can then fall between the five column
// samples, so activation spans read a finer lattice (see compute_column_surface_span).
// Every other world keeps the five-point policy bit for bit.
inline bool CreaseReliefActive(const TerrainGenParams& params) {
    return params.surface_sampling_revision >= kClimateTerrainRevision &&
           (params.ridge_amplitude > 0.0f || params.gorge_depth > 0.0f);
}
// Samples per axis of that finer lattice: four metre pitch across a 16 m column.
inline constexpr std::size_t kCreaseSpanLattice = 5;

// Immutable value data handed to far-LOD workers.  The capture owns these
// payloads and never exposes a mutable streamed Chunk beyond the owner thread.
struct FarLodSdfSnapshotEntry {
    IVec3 coords{};
    ChunkSdfProvenance provenance = ChunkSdfProvenance::GeneratedCurrentParams;
    u32 voxel_revision = 0;
    bool authority_durable = true;
    std::shared_ptr<const World::FarLodSdfSnapshot> payload;

    const World::FarLodSdfSnapshot& as_reduction_snapshot() const {
        return *payload;
    }
};

struct FarLodSdfSnapshot {
    std::size_t bytes_copied = 0; // this capture only; render diagnostic, never hashed
    u64 capture_epoch = 0;
    u64 params_hash = 0;
    u64 authority_revision = 0;
    u64 region_authority_revision = 0;
    // Validated lower corner of the fixed region-plus-halo capture footprint.
    // Transient owner-thread validation metadata; never serialized or hashed.
    IVec2 min_chunk_coords{0};
    std::vector<FarLodSdfSnapshotEntry> entries;
};

struct WorldGenLayerSample {
    Vec3 world_pos{0.0f};

    float base_noise = 0.0f;
    float base_height = 0.0f;

    float island_noise = 0.0f;
    float island_mask = 1.0f;
    float final_height = 0.0f;

    float terrain_density = 0.0f;
    float cave_noise = 0.0f;
    float cave_value = 0.0f;
    float cave_density = 0.0f;
    float final_density = 0.0f;

    bool island_applied = false;
    bool caves_applied = false;
    bool solid = false;
    MaterialType material = MaterialType::Air;
};

struct ChunkLOD {
    int level;      // The LOD identifier (0 = highest detail)
    int step;       // The step size for Marching Cubes (1, 2, 4, etc.)
    float distance; // The maximum camera distance at which this LOD is used
};

class WaterSystem;

// A rectangle of ground in metres, edges included.
struct GroundArea {
    float min_x = 0.0f;
    float min_z = 0.0f;
    float max_x = 0.0f;
    float max_z = 0.0f;
};

class SHIELD_WorldSystem {
    friend class FarDensityRow;

public:
    // Explicit preparation seam; no session selects it. Pins the current resolved generation
    // dependencies and one bounded committed source. Failed/repeated attachment changes nothing.
    // Generation setters throw while selected; canonical edits survive live eviction.
    // Resolved dependencies: 64 pools, 256 biomes/knots, 8 MiB copied payload.
    // Source admission/read: 64 members, 4096 records, 8192 probes/headers, 64 MiB pool;
    // payloads: 4 MiB/member and 16 MiB total compressed, 16/32 MiB decoded, 2 MiB controls.
    bool EnableSimulationTerrain(const std::filesystem::path& saved_source,
                                 const world::SimulationTerrain::Limits& limits,
                                 std::string& error);
    // At most 128 unique keys per call, each in +/-2000 on every axis. Existing canonical
    // records are retained without source reads. Only proven absent full lattices regenerate.
    // Refusal never changes retained records; no residency or render source is consulted.
    [[nodiscard]] world::SimulationTerrain::Admission
    AdmitSimulationTerrain(std::span<const world::SimulationTerrain::Key> keys);
    [[nodiscard]] const world::SimulationTerrain* simulation_terrain() const;

    // Ground objects use the procedural surface outside full edited slabs. An
    // unavailable durable edit must refuse settlement, even in a streamed column.
    [[nodiscard]] world::SimulationTerrain::Result ground_object_surface(
        std::int64_t x_mm, std::int64_t start_mm, std::int64_t z_mm, double procedural_mm) const;
    struct SimulationTerrainWork {
        std::size_t source_windows = 0;
        std::size_t generated_lattices = 0;
        bool operator==(const SimulationTerrainWork&) const = default;
    };
    // Lifetime preparation work only. Queries and retained-key admission do neither operation.
    [[nodiscard]] SimulationTerrainWork simulation_terrain_work() const;
    struct TerrainVoxelReplacement {
        std::shared_ptr<Chunk> chunk;
        std::span<const float> samples;
        std::span<const u8> materials;
    };
    // Owner-thread atomic data publication, at most 128 full live lattices plus optional
    // full material channels. Validates identity, finiteness, sizes, shared nodes and canonical
    // capacity before either copy. Callers notify other observers after publication,
    // under LiveSaveOwnership.
    // Without the service this preserves the historical live-only edit behavior.
    [[nodiscard]] world::SimulationTerrain::Admission
    PublishTerrainVoxelEdits(std::span<const TerrainVoxelReplacement> replacements);
    struct StreamingBudgetFrameStats {
        int update_interval_frames = 0;
        int requested_render_radius = 0;
        int target_render_radius = 0;
        int generation_budget = 0;
        int meshing_budget = 0;
        std::size_t max_active_chunks_budget = 0;
        std::size_t active_chunks_before = 0;
        std::size_t active_chunks_after = 0;
        std::size_t ready_chunks = 0;
        std::size_t renderable_chunks = 0;
        std::size_t idle_chunks = 0;
        std::size_t loading_chunks = 0;
        std::size_t meshing_chunks = 0;
        std::size_t target_surface_columns = 0;
        std::size_t generation_candidates = 0;
        std::size_t surface_generation_candidates = 0;
        std::size_t vertical_generation_candidates = 0;
        // Admission work includes durable restorations and new terrain generation.
        std::size_t scheduled_generation = 0;
        std::size_t surface_generation_scheduled = 0;
        std::size_t vertical_generation_scheduled = 0;
        std::size_t deferred_generation = 0;
        std::size_t meshing_candidates = 0;
        std::size_t scheduled_meshing = 0;
        // Accepted items matching this update's current candidates, excluding
        // promotion refusals and stage-B dispatches from earlier selections.
        std::size_t submitted_meshing = 0;
        std::size_t deferred_meshing = 0;
        std::size_t unloaded_chunks = 0;
        bool generation_job_active = false;
        bool meshing_job_active = false;
    };

    struct RuntimeChunkStats {
        std::size_t total_chunks = 0;
        std::size_t unloaded_chunks = 0;
        std::size_t loading_chunks = 0;
        std::size_t idle_chunks = 0;
        std::size_t meshing_chunks = 0;
        std::size_t ready_chunks = 0;
        std::size_t unloading_chunks = 0;
        std::size_t renderable_chunks = 0;
        std::size_t collision_chunks = 0;
        std::size_t terrain_vertex_count = 0;
        std::size_t terrain_index_count = 0;
        std::size_t water_vertex_count = 0;
        std::size_t water_index_count = 0;
        std::size_t terrain_payload_bytes = 0;
        // Voxel-field storage telemetry: resident SDF/heightmap
        // bytes plus the count of chunks generated surface-band-only (empty
        // SDF), proving the step>1 SDF skip is active and sizing its savings.
        std::size_t sdf_payload_bytes = 0;
        std::size_t heightmap_payload_bytes = 0;
        std::size_t sdf_skipped_chunks = 0;
        bool generation_job_active = false;
        bool meshing_job_active = false;
    };

    struct StreamingTelemetryStats {
        // Queue depths include all unpublished generation/promotion/mesh items
        // and unsubmitted candidates, including retained scheduler descriptors
        // outside the current candidate scan.
        std::size_t peak_queue_depth = 0;
        std::size_t peak_meshing_candidates = 0;
        std::size_t cumulative_scheduled_meshing = 0;
        std::size_t cumulative_deferred_meshing = 0;
        uint64_t max_deferred_age_frames = 0;
        std::size_t last_queue_depth = 0;
        // Latest post-dispatch snapshot, including completed but unpublished work.
        // A zero candidate backlog alone does not imply streaming quiescence.
        std::size_t generation_batches = 0;
        std::size_t meshing_batches = 0;
        std::size_t pending_lod_chunks = 0;
        bool promotion_pending = false;

        bool quiescent() const {
            return last_queue_depth == 0 && generation_batches == 0 && meshing_batches == 0 &&
                   pending_lod_chunks == 0 && !promotion_pending;
        }

        //  the SETTLED backlog floor — the minimum
        // queue depth observed across the trailing activation window
        // (STREAMING_ACTIVATION_INTERVAL_FRAMES). Chunk activation runs only
        // every Nth frame (decoupled from the frame rate), so generation/loading
        // arrives in periodic batches that drain over the next few frames. The
        // raw last_queue_depth is a single mid-cycle snapshot: it reads the
        // in-flight generation batch (~one ring of loading chunks) whenever the
        // run's final frame happens to land on or just after an activation tick,
        // even though the pipeline reaches EMPTY every cycle. settled_queue_depth
        // is the trailing-window minimum, so it is 0 iff the backlog genuinely
        // drains to empty within each activation period (bounded + draining) and
        // is nonzero only if a standing backlog never empties (truly unbounded).
        // Pure telemetry: never fed into world_hash.
        std::size_t settled_queue_depth = 0;
        uint64_t frames_observed = 0;
    };

    struct CameraLocalCoverageStats {
        Vec3 camera_position{0.0f};
        IVec3 camera_chunk{0};
        IVec3 surface_chunk_under_camera{0};
        int horizontal_radius = 0;
        float terrain_height_under_camera = 0.0f;
        float camera_height_above_terrain = 0.0f;
        std::size_t expected_surface_chunks = 0;
        std::size_t present_surface_chunks = 0;
        std::size_t missing_surface_chunks = 0;
        std::size_t unloaded_surface_chunks = 0;
        std::size_t loading_surface_chunks = 0;
        std::size_t idle_surface_chunks = 0;
        std::size_t meshing_surface_chunks = 0;
        std::size_t ready_surface_chunks = 0;
        std::size_t renderable_surface_chunks = 0;
        std::size_t collision_surface_chunks = 0;
        std::size_t pending_lod_chunks = 0;
        std::array<std::size_t, 3> lod_counts{0u, 0u, 0u};
        std::size_t lod_unknown_chunks = 0;
        bool center_chunk_present = false;
        bool center_chunk_renderable = false;
        bool near_field_renderable = false;
    };

    // Sim-side frustum surface coverage (, player_view_smoke gate):
    // for every horizontal column within max_distance of the camera whose
    // 5-point surface span (column center + 4 footprint corners) intersects
    // the view frustum, is the owning chunk streamed and renderable? The
    // span is sampled directly from GetTerrainHeightAt (pure function of
    // seed/params), so the metric is independent of the streaming policy it
    // measures. frustum_planes are inward-facing (ax+by+cz+d >= 0 inside),
    // e.g. Gribb-Hartmann extraction from the camera view-projection.
    struct FrustumSurfaceCoverageStats {
        std::size_t columns_considered = 0;
        std::size_t expected_chunks = 0;
        std::size_t present_chunks = 0;
        std::size_t missing_chunks = 0;
        std::size_t renderable_chunks = 0;
        double renderable_ratio = 1.0;
    };
    FrustumSurfaceCoverageStats
    get_frustum_surface_coverage_stats(const Vec3& camera_position,
                                       const std::array<Vec4, 6>& frustum_planes,
                                       float max_distance) const;

    SHIELD_WorldSystem(JobSystem* job_system,
                       WaterSystem* water_system,
                       const TerrainGenParams& params,
                       int seed);
    ~SHIELD_WorldSystem();
    // Only the session owner can authorize final service detachment.
    class SessionServicesKey {
        friend class Luminumbra::world::GameSession;
        SessionServicesKey() = default;
    };
    // Final owner-thread teardown after capture retirement and registry cleanup.
    // Drain without publication, then detach borrowed services so retained const
    // capture owners may be destroyed after the session and its job system.
    void release_session_services(SessionServicesKey);
    // Const teardown diagnostic: no borrowed services or session callbacks remain.
    bool session_services_released() const;

    // Generates voxel data for a chunk. target_step is the meshing step this
    // generation must support: step <= 1 (default) generates the full 17^3
    // SDF + heightmap (LOD0 marching cubes, collision, edits, persistence);
    // step > 1 generates ONLY the 17x17 heightmap, leaving sdf_data empty and
    // skipping the 3D cave-noise grid. Such newly generated coarse chunks use
    // the heightfield fallback; a resident exact full SDF is instead meshed at
    // its requested coarse stride. All existing callers default to full
    // generation.
    void GenerateChunkData(::Luminumbra::Chunk& chunk, int target_step = 1) const;
    // stamp authored structure voxels into a freshly generated FULL-RES
    // chunk (sdf_data populated, step <= 1). Enumerates every structure site
    // whose footprint can reach this chunk (chunk AABB padded by each pool's
    // footprint_radius), drops each site to a single integer floor of the
    // surface (computed once per site, identical across all chunks/paths), skips
    // sub-SEA_LEVEL sites, then for each in-bounds assembled voxel sets
    // sdf_data = -1 (solid) and lazily-allocated material_data = voxel.material.
    // No-op (and no allocation) when structures are disabled or sdf_data is empty
    // (coarse step>1 path), so pristine/structures-off worlds stay byte-identical.
    // base_pos is the chunk's world-voxel origin (chunk.get_coords * CHUNK_SIZE).
    void StampStructuresIntoChunk(::Luminumbra::Chunk& chunk, const IVec3& base_pos) const;
    // stream around MULTIPLE anchors (multi-player / multi-camera). The
    // wanted-set is the UNION of each anchor's disc; the shared active-chunk budget and
    // eviction use distance-to-CLOSEST-anchor. The single-anchor overload below forwards
    // to this, so existing callers + single-anchor behaviour are byte-identical (one
    // anchor -> one disc, identical eviction). Streaming sets RESIDENCY only, not chunk
    // content, so world_hash is unaffected for a given anchor set.
    // Disabling simulation preserves water state while streaming, meshing and
    // collision preparation continue. Existing callers retain live stepping.
    void update(entt::registry& registry,
                const std::vector<Vec3>& anchor_positions,
                PhysicsSystem* physics_system,
                bool advance_simulation = true);
    void update(entt::registry& registry,
                const Vec3& camera_position,
                PhysicsSystem* physics_system,
                bool advance_simulation = true);
    std::vector<::Luminumbra::Chunk*> get_renderable_chunks();
    // Owner-thread view, valid until the next renderability/residency mutation.
    // Publishes completed generation then meshing jobs, just like the snapshot API.
    const std::vector<::Luminumbra::Chunk*>& renderable_chunks_view();
    // External mesh/state writers notify when changing resident renderability.
    // May be called by workers; mesh bytes still require the existing publication fence.
    void notify_renderable_chunks_changed() const {
        m_renderable_chunks_dirty.store(true, std::memory_order_release);
    }
    struct RenderableViewWork {
        std::uint64_t rebuilds = 0;
        std::uint64_t chunk_visits = 0;
        std::uint64_t allocations = 0;
    };
    // Owner-thread lifetime work counters for the cache and compatibility copies.
    RenderableViewWork renderable_view_work() const {
        return m_renderable_view_work;
    }
    float get_density_at(const Vec3& world_pos) const;
    float GetTerrainHeightAt(float world_x, float world_z) const;

    // Owner-thread capture for bounded boot input jobs. No streamed chunks,
    // callbacks or live-world pointers escape; exact immutable noise nodes,
    // parameters and warm hydro regions are retained. Only derived caches mutate.
    [[nodiscard]] std::shared_ptr<const SHIELD_WorldSystem> capture_water_seed_sampler() const;
    // Includes the resolved surface palettes used by the saved far overlay.
    [[nodiscard]] std::shared_ptr<const SHIELD_WorldSystem> capture_save_sampler() const;

    // Changes with seed/terrain parameters, independently of worker completion.
    [[nodiscard]] std::uint64_t water_seed_terrain_generation() const {
        return m_water_seed_terrain_generation.load(std::memory_order_acquire);
    }

    // Which path asked for a column's water seed inputs. Used only to count work.
    enum class WaterSeedSite : std::uint8_t {
        GenerationJob,
        MeshingJob,
        MeshingScratch,
        DurableLoad,
        kCount
    };
    // Deterministic work counts of the water seed inputs, per site. A column is one
    // 16 x 16 grid: computing one costs 256 height and 256 water-level samples, a hit
    // costs none. Diagnostic only: never hashed, persisted or read by simulation.
    struct WaterSeedWork {
        static constexpr std::size_t kSites = static_cast<std::size_t>(WaterSeedSite::kCount);
        std::array<std::uint64_t, kSites> requested{};
        std::array<std::uint64_t, kSites> cache_hits{};
        std::array<std::uint64_t, kSites> computed{};
        // Cache accesses that gave up because another thread held the same stripe.
        std::uint64_t busy_lookups = 0;
        std::uint64_t busy_stores = 0;
        static constexpr std::uint64_t kSamplesPerColumn = HighWaterSeedInputs::kCells;
        [[nodiscard]] std::uint64_t total_requested() const;
        [[nodiscard]] std::uint64_t total_cache_hits() const;
        [[nodiscard]] std::uint64_t total_computed() const;
        // Height samples taken (the water-level samples are the same number).
        [[nodiscard]] std::uint64_t height_samples() const {
            return total_computed() * kSamplesPerColumn;
        }
    };
    [[nodiscard]] WaterSeedWork water_seed_work() const;
    // Fills the High grid for `coords`, once per column. Call under the world's sampling
    // scope, like ComputeHighWaterSeedInputs. Bit-identical to that function.
    void ComputeHighWaterSeedColumn(HighWaterSeedInputs& inputs,
                                    const IVec3& coords,
                                    WaterSeedSite site) const;
    [[nodiscard]] std::size_t water_seed_cache_resident_bytes() const {
        return m_water_seed_columns.resident_bytes();
    }
    // the single cave-carve composition point. Samples the cheese BODY noise
    // and adds spaghetti EDGE tunnels and Worley caverns via order-free max. Called identically
    // by every density site (mesh / collision / query) so they cannot disagree.
    float EvaluateCaveDensity(const Vec3& world_pos,
                              float terrain_density,
                              float effective_cap,
                              float feature_carve,
                              const float* precomputed_cheese = nullptr) const;
    // Pristine-volume experiment only. Spacings 4/8 dispatch to the live router
    // without altering a float operation; coarser samples use the selected
    // bounded noise kernel and signed analytic openings. No live caller uses it.
    float SamplePristineFarDensity(const Vec3& world_pos,
                                   float surface_height,
                                   std::uint32_t spacing_meters,
                                   World::FarCaveMode mode) const;
    // Signed coarse analytic CSG: negative solid, positive inside an opening.
    // Kept separate because the historical live carve loses its signed distance.
    float AnalyticSurfaceOpeningDensity(const Vec3& world_pos, float surface_height) const;
    //  locate the LARGEST doline / surface-break (cave mouth) within
    // `scan_radius_m` of a point. Pure read of the deterministic placement; used to aim a
    // camera at a dramatic cave opening (dolines follow a power-law, so most are small).
    // found=false when surface breaks are disabled or none in range.
    struct SurfaceBreakInfo {
        bool found = false;
        float x = 0.0f, z = 0.0f; // world centre of the doline
        float radius = 0.0f;      // surface footprint radius (m)
        float depth = 0.0f;       // funnel depth (m)
        bool shaft = false;       // true => vertical cenote shaft
    };
    SurfaceBreakInfo FindLargestSurfaceBreak(float near_x, float near_z, float scan_radius_m) const;
    // Read-only station discovery catalogue; shares the live placement decoder.
    SurfaceBreakInfo SurfaceBreakInCell(int cell_x, int cell_z) const;
    float SurfaceBreakCellSize() const;
    float SurfaceBreakMaxRadius() const;
    // Generated initial surface: sea, lake, or river bed plus generated river
    // depth, bounded by its carved bank. Pure; finite hydrology seeds this once
    // and subsequently evolves saved integer volumes without restoring the surface.
    enum class WaterSource {
        Sea,
        Lake,
        River,
        Resident
    };
    struct GeneratedWater {
        WaterSource source;
        float level;
    };
    GeneratedWater GeneratedWaterAt(float world_x, float world_z) const;
    // Whether a lake lookup here is already computed and will not wait. True without lakes.
    bool LakesReadyAt(float world_x, float world_z) const;
    float WaterLevelAt(float world_x, float world_z) const;

    static constexpr std::int64_t kImmersionMarginMm = 50;
    static bool ValidWaterPosition(float x, float z);
    struct ResidentWater {
        std::int64_t bed_mm, level_mm;
        Vec2 flow;
        u32 revision;

        bool wet() const {
            return level_mm > bed_mm;
        }
    };
    // Copy one fixed-point cell on the owner thread. A dry cell is a valid observation.
    std::optional<ResidentWater> ResidentWaterAt(float world_x, float world_z) const;
    // Owner-thread presentation query: highest solid terrain at a whole-metre
    // corner, including edits. Reads memory only; empty while the column has
    // saved edits that are not loaded or an incomplete lattice, and over the
    // mouth of a generated cave, sinkhole or cenote (collision still covers it).
    // Also empty in every one-metre cell that a kit rock touches: the grid is too
    // coarse for the rock's own surface.
    std::optional<float> LoadedSurfaceHeightAt(i32 world_x, i32 world_z) const;
    // Owner-thread, read-only volume query for presentation. Uses resident water
    // beds/depths (including edits and rainfall), with worldgen fallback before
    // a column's water grid is ready. A dry cave below a lake bed is not water.
    bool IsUnderwater(const Vec3& world_pos) const;
    // Owner-thread capture in signed slab order. A dry live grid still overrides
    // generated water. Never lend a loading worker's arrays to the visitor.
    template<class Visitor>
    void visit_resident_water(int x, int z, Visitor visit) const {
        const auto& columns = m_activation_index.columns();
        const auto it = columns.find(World::ActivationResidencyIndex::column_key(x, z));
        if (it == columns.end())
            return;
        for (const auto& [y, chunk] : it->second.water_layers) {
            (void)y;
            if (chunk && chunk->get_state() != ChunkState::Loading && chunk->has_water_sim.load())
                visit(*chunk);
        }
    }

    // coarse-LOD height. Identical to
    // GetTerrainHeightAt for step <= 1 (full-res byte-identical). For step > 1
    // the river carve - and ONLY the carve - is anti-aliased over the
    // sample_step footprint so a sub-step-width channel produces a shallow dip
    // proportional to its coverage instead of an isolated full-depth notch. A
    // point-sampled narrow channel otherwise aliases into a one-sample pit at
    // 4 m / 8 m far-LOD steps, and the far/coarse heightfield mesher then emits
    // a tall near-vertical sliver triangle across it (the FarLodHorizon defect).
    // The base (un-carved) terrain is low-frequency and already band-limited, so
    // only the high-frequency carve needs this; the perimeter skirts mask the
    // residual full-res-ring vs coarse-tile seam, as documented in the mesher.
    float GetTerrainHeightAtCoarse(float world_x, float world_z, int sample_step) const;

    // The shaped-height fields of one column. A caller that needs both the coarse height and the
    // layer sample of the SAME column (the coarse mesher: height first, then the vertex material)
    // evaluates the shaped height once and hands the result to both. Only a step of one or
    // smaller takes the full-resolution path without retaining the fields.
    struct ColumnHeights {
        float base_noise = 0.0f;
        float pre_island_height = 0.0f;
        float island_noise = 0.0f;
        float island_mask = 1.0f;
        float final_height = 0.0f;
        bool island_applied = false;
        bool valid = false;
    };
    // Same value as the three-argument form, and fills `column` with the shaped-height fields the
    // call evaluated on the way (valid == false when it evaluated none).
    float GetTerrainHeightAtCoarse(float world_x,
                                   float world_z,
                                   int sample_step,
                                   ColumnHeights& column) const;
    WorldGenLayerSample SampleWorldGenLayers(const Vec3& world_pos) const;
    // Same value as SampleWorldGenLayers(world_pos) when `column` came from the column at
    // (world_pos.x, world_pos.z); an invalid `column` evaluates the height itself.
    WorldGenLayerSample SampleWorldGenLayers(const Vec3& world_pos,
                                             const ColumnHeights& column) const;

    // ---  biome selection ---
    // Whether biomes are active (preset opted in AND the table loaded).
    bool biomes_enabled() const {
        return m_biomes_enabled;
    }
    const World::BiomeTable& biome_table() const {
        return m_biome_table;
    }

    // ---  structures ---
    // True if a generated structure stamps any corner of this one-metre XZ cell.
    bool StructureOccupiesSurfaceCell(int x, int z) const;
    bool structures_enabled() const {
        return m_structures_enabled;
    }
    const std::vector<World::StructureTemplatePool>& structure_pools() const {
        return m_structure_pools;
    }
    // Assemble at the supplied Y, applying the same culture and footprint checks
    // used by stamping, occupancy and collision sampling.
    std::vector<World::StructureVoxel> AssembleSite(const World::StructureTemplatePool& pool,
                                                    const World::StructureSite& site) const;
    // The stamped pieces of every structure whose site lies in [min, max) on X/Z, padded by
    // one grid cell, for drawing authored models over them. A piece that somebody has dug
    // into is not `intact`. Main thread only.
    struct StructurePieceView {
        const World::StructureTemplatePool* pool = nullptr;
        const World::StructurePiece* piece = nullptr;
        IVec3 origin{0};
        u64 id = 0; // stable for the life of the world
        bool intact = true;
    };
    std::vector<StructurePieceView>
    StructurePieces(int min_x, int min_z, int max_x, int max_z) const;
    // Nearest structure site of the given type to (world_x, world_z) within the
    // search radius (cells), or nullopt. Deterministic; pure function of the
    // world seed, biome culture and the type's grid. Used by gates and locate(type, near).
    std::optional<World::StructureSite> LocateStructure(const std::string& type,
                                                        int world_x,
                                                        int world_z,
                                                        int search_radius_cells = 2) const;
    // Per-column biome id at the surface (u8, 255 = none). Pure function of
    // (seed, params): samples the five climate dimensions (continentalness,
    // erosion, peaks/valleys reuse the +3/+4/+5 shaping noises; temperature
    // +8, humidity +9) and resolves the first matching biome row. Returns
    // kNoBiome (255) when biomes are disabled or no row matches, so callers
    // fall back to the legacy single-material classifier.
    u8 BiomeIdAt(float world_x, float world_z) const;
    const World::CultureKit* CultureAt(float world_x, float world_z) const {
        return m_biome_table.culture_for(BiomeIdAt(world_x, world_z));
    }
    bool AllowsItemAt(float world_x, float world_z, const std::string& item) const {
        return m_biome_table.allows_item(BiomeIdAt(world_x, world_z), item);
    }

    // Ground cover snapshots the same local climate margins used for surface palettes.
    World::BiomeClimateSample BiomeClimateAt(float world_x, float world_z) const;
    World::BiomeBlend BiomeBlendAt(float world_x, float world_z) const;
    World::BiomeAtmosphere BiomeAtmosphereAt(float world_x, float world_z) const {
        if (!m_biomes_enabled || !m_biome_table.has_environment())
            return {};
        return m_biome_table.atmosphere(BiomeBlendAt(world_x, world_z));
    }
    u8 SurfaceBiomeIdAt(float world_x, float world_z) const;

    // environmental-audio reverb profile for the biome at a column.
    // Returns the active biome's reverb when biomes are enabled, else the
    // default profile. Pure function of (seed, params, table).
    const World::BiomeReverb& BiomeReverbAt(float world_x, float world_z) const;

    //  biome-aware surface material. Given a solid surface sample (its
    // world Y, the column's final terrain height, and the column biome id from
    // SurfaceBiomeIdAt), returns the palette material for the band the sample sits in:
    //   below the waterline -> palette.underwater
    //   depth < 1 m (top)   -> palette.top
    //   depth < 5 m (filler)-> palette.filler
    //   deeper (depth)      -> palette.depth
    // With biome_id == kNoBiome (biomes disabled or unmatched) this reproduces
    // the legacy Sand/Grass/Soil/Stone classifier BIT-FOR-BIT, so disabled
    // worlds keep byte-zero drift. The plains palette maps to exactly the
    // legacy materials, so a plains column is also unchanged.
    // river_bank: when true, an above-water surface skin that would be
    // the biome `top` is laid as the biome `filler` instead - the exposed muddy
    // bank along a carved river channel.
    MaterialType SurfaceMaterialForColumn(float world_y,
                                          float final_height,
                                          u8 biome_id,
                                          bool river_bank = false) const;

    // surface-skin material for a column whose final
    // terrain height is already known (e.g. the coarse heightfield mesher just
    // read it from the cached heightmap). Returns BYTE-IDENTICAL results to
    // GetTerrainMaterialAt(Vec3(world_x, terrain_height - 0.1, world_z)) for a
    // surface vertex, but WITHOUT re-evaluating the shaped height (which the
    // caller already has) - it reproduces that helper's exact two-stage band
    // selection (solid-branch classification at depth 0.35 m, then the
    // Air/Water reclassification at depth 0.1 m) using the supplied height.
    // Valid for the live coarse mesher's surface samples, where caves never
    // carve (the 18 m surface cap makes the 0.35 m-deep sample always solid).
    MaterialType SurfaceVertexMaterial(float world_x, float world_z, float terrain_height) const;

    // SIMD-batched material classification for a list of
    // isosurface vertex world positions (the LOD0 marching-cubes mesher emits
    // hundreds per chunk). At surface_sampling_revision 2, out[i] receives the SAME material id as
    // MarchingCubes::GetTerrainMaterialAt(positions[i]) would return - the
    // shaped height and the climate channels are evaluated through FastNoise's
    // SIMD GenPositionArray2D batch entry points (bit-identical to the per-point
    // GenSingle2D scalar helper on this build, proven by the parity gate),
    // collapsing the per-vertex ComputeShapedHeightSample + ComputeClimateSample
    // cost (~30 us each scalar) into one batched pass. The cave channel and the
    // final band selection stay per-vertex (cheap). positions are in WORLD
    // space. Revision 1 keeps the historical incomplete height definition so
    // persisted mesh materials in existing worlds remain byte-unchanged.
    // Optional per-call work diagnostic; no counters or state are retained in the world.
    struct MaterialSamplingWork {
        std::size_t hydro_regions = 0;
        std::size_t lake_cells = 0;
        std::size_t surface_break_cells = 0;
        std::size_t shaped_columns = 0;
    };
    void ClassifyVertexMaterials(const Vec3* positions,
                                 std::size_t count,
                                 u32* out_materials,
                                 MaterialSamplingWork* work = nullptr) const;

    // SIMD-batched shaped final heights at an arbitrary
    // list of world (x,z) positions. out[i] == ComputeShapedHeight(xs[i], zs[i])
    // byte-for-byte (uses GenPositionArray2D, proven bit-identical to GenSingle2D
    // on this build). Used to batch the per-column surface-span corner samples
    // and exercised directly by the position-array parity gate.
    // apply_hydro: when true (default) and hydro is enabled, the baked
    // erosion offset is added so this matches GetTerrainHeightAt at every position
    // (keeps the surface-span corners consistent with collision/SDF).
    // Passing false returns the complete analytic surface without hydro. The
    // erosion bake uses a private historical substrate for save compatibility.
    void ComputeShapedHeightsAtPositions(const float* xs,
                                         const float* zs,
                                         std::size_t count,
                                         float* out,
                                         bool apply_hydro = true) const;

    // river influence [0, 1] at a column - how strongly the +10 PV-band
    // river carve applies (0 = no river, 1 = channel center). 0 when rivers are
    // disabled. Pure function of (seed, params); used by the RiverPresence gate.
    float RiverInfluenceAt(float world_x, float world_z) const;

    static IVec3 world_to_chunk_coords(const Vec3& position);

    // Generated crest columns, sorted and unique by packed Y=0 id. First use
    // synchronously surveys the default fixed lattice, once per generated identity.
    // Concurrent readers are safe; as with get_params(), returned references must
    // not outlive an owner-thread seed/parameter reset. Chunk clearing and water
    // edits preserve this cache because neither changes generated-world queries.
    [[nodiscard]] const std::vector<ChunkID>& waterfall_crest_columns() const;
    // Same survey, including the profiles for the standing-water surface.
    // Called on the owner thread or under the mesh job's worldgen sample scope.
    [[nodiscard]] const std::vector<World::WaterfallSite>& waterfall_sites_for_meshing() const;
    // Const diagnostic: completed default scans in the current generated identity.
    [[nodiscard]] std::uint64_t waterfall_crest_scan_count() const;
    // Test seam: installs a sorted, unique crest list in place of the detected one
    // until the next generated-identity reset. Call it on the owner thread before
    // simulation reads the list, and do not hold references from the accessor across it.
    void debug_set_waterfall_crest_columns(std::vector<ChunkID> columns);

    // --- API for WorldGenViewer ---
    // The start chosen for this seed and these params (World::ChooseStart), computed once.
    // `compute` runs outside every world lock; two racing callers both compute and keep the first
    // result, which is the same value. Cleared when the seed or params change.
    std::shared_ptr<const World::StartChoice>
    CachedStart(const std::function<std::shared_ptr<const World::StartChoice>()>& compute) const;

    // Pins the start of a world whose start is already recorded: a saved world's spawn point, or
    // the answer creation just computed. Every later query, and so every site rule, reads it
    // instead of searching again, which is what keeps an existing world's start where it was
    // saved when the search or its constants are tuned. Cleared with the memo when the seed or
    // params change.
    void RecordStart(std::shared_ptr<const World::StartChoice> chosen) const;
    std::shared_ptr<const World::StartChoice> CachedStartIfKnown() const {
        const std::lock_guard<std::mutex> lock(m_chosen_start_mutex);
        return m_chosen_start;
    }

    const TerrainGenParams& get_params() const {
        return m_params;
    }
    //  (far-LOD): read-only seed accessor so the far-LOD scheduler can
    // key its pristine tile cache (seed, params_hash) without re-deriving the
    // seed. Minimal insertion - no height/noise path is touched.
    int get_seed() const {
        return m_seed;
    }
    // Views that wild plants keep clear of. They decide which trees can be tended, so every peer
    // must publish the same ones, before the world is shown or simulated.
    void set_landmarks(std::shared_ptr<const World::LandmarkVolumes> landmarks) {
        m_landmarks = std::move(landmarks);
    }
    const std::shared_ptr<const World::LandmarkVolumes>& landmarks() const {
        return m_landmarks;
    }
    void set_params(const TerrainGenParams& params);
    void set_seed(int seed);
    void regenerate_all_chunks(PhysicsSystem* physics_system);
    void clear_world(PhysicsSystem* physics_system);
    void SetWaterSystem(WaterSystem* water_system);
    std::vector<IVec3> GetInitialChunkLoadList(const Vec3& center_pos) const; // <<< NEW
    JobHandle dispatch_generation_jobs(const std::vector<IVec3>& chunks_to_generate);
    // Generation request carrying the meshing step the chunk is being
    // generated for, so far-ring (step > 1) chunks can skip the interior SDF
    // and 3D cave-noise grid (see GenerateChunkData target_step).
    struct ChunkGenerationRequest {
        IVec3 coords{0};
        int target_step = 1;
    };
    JobHandle
    dispatch_generation_jobs(const std::vector<ChunkGenerationRequest>& chunks_to_generate);
    bool EnsureCollisionReadyNear(const Vec3& world_pos,
                                  PhysicsSystem* physics_system,
                                  int horizontal_radius = 1);
    // Synchronous admission: surface/collision radii <= 12, at most 625 columns
    // and 8192 chunks including vertical margins; budget refusal precedes chunk changes.
    // Body-pool refusal returns false with collision work retained for retry.
    // Negative direct-API radii retain their historical zero normalization.
    // render_lod0_radius (default -1): the ring distance that renders at full-SDF
    // LOD0, decoupled from collision_radius. -1 keeps the historical behaviour
    // (LOD0 boundary == collision_radius) so the GAME path and world_hash are
    // unchanged. A caller may pass a larger value than collision_radius to render
    // a wider full-detail near slice (caves/overhangs) without building collision
    // for it — used by the create-world preview.
    bool EnsureSurfaceReadyNear(const Vec3& world_pos,
                                PhysicsSystem* physics_system,
                                int surface_radius,
                                int collision_radius,
                                int render_lod0_radius = -1,
                                const std::stop_token& stop = {});
    // The same in parts, for a caller that must not wait. Paused, it relies on this world and the
    // physics system staying alive, on this thread, and on nobody streaming or digging: it owns
    // its chunks, so doing so is safe, but the surface would not be settled at the end. Until the
    // end a chunk may lack skirts or collision, so do not draw. Drop unfinished steps before
    // clear_world. A stop request ends it early, as it does the blocking call.
    Core::Steps PrepareSurfaceNear(Vec3 world_pos,
                                   PhysicsSystem* physics_system,
                                   int surface_radius,
                                   int collision_radius,
                                   int render_lod0_radius = -1,
                                   std::stop_token stop = {});
    // Entry/capture only, after terrain publication: mesh water in the existing surface band.
    // Fresh grids are temporary presentation inputs; authority, inventory and tick stay intact.
    // Refuses missing/unfinished terrain or partial saved grids. Bounded as surface admission.
    // Offline time-lapse modes may also seed live grids for their rain/drain setup;
    // this opt-in never steps water and must not be used for lockstep presentation.
    // An optional admission callback bounds seed borders and scratch meshes per frame.
    // On a yield, the next call revalidates the band and skips already published work.
    bool PrepareInitialWaterPresentationNear(const Vec3& world_pos,
                                             int surface_radius,
                                             bool initialize_capture_water = false,
                                             const std::function<bool()>& admit = {});
    // The same in parts, under the same rule as PrepareSurfaceNear.
    Core::Steps PresentInitialWaterNear(Vec3 world_pos,
                                        int surface_radius,
                                        bool initialize_capture_water = false,
                                        std::function<bool()> admit = {});
    const StreamingBudgetFrameStats& get_last_streaming_budget_stats() const {
        return m_last_streaming_budget_stats;
    }

    // Each update or blocking-drain subpass copies at most 256 KiB across all channels.
    static constexpr std::size_t kMeshingSnapshotByteBudget = 256u * 1024u;
    // Main-thread diagnostic for the latest update/subpass; excluded from world identity.
    std::size_t last_meshing_snapshot_bytes() const {
        return m_last_meshing_snapshot_bytes;
    }

    // Per-sub-phase timing from the latest update, retained as runtime telemetry
    // for localizing streaming stalls.
    struct DbgStreamTimings {
        double process_completed = 0.0;
        double telemetry = 0.0;
        double activation = 0.0;
        double water = 0.0;
        double meshing_pass = 0.0;
        double collision = 0.0;
    };
    const DbgStreamTimings& dbg_stream_timings() const {
        return m_dbg_stream;
    }
    const StreamingTelemetryStats& get_streaming_telemetry_stats() const {
        return m_streaming_telemetry_stats;
    }
    // Owner-thread diagnostic: dispatched chunk items awaiting publication,
    // including Ready remeshes and either promotion stage. Worker completion
    // does not reduce this count; only publication or pipeline retirement does.
    [[nodiscard]] std::size_t pending_publication_chunks() const;
    const std::vector<ChunkLOD>& get_lod_levels() const {
        return m_lod_levels;
    }
    RuntimeChunkStats get_runtime_chunk_stats() const;
    CameraLocalCoverageStats get_camera_local_coverage_stats(const Vec3& camera_position,
                                                             int horizontal_radius) const;
    float get_density_at_from_precalculated(const Vec3& world_pos, float terrain_height) const;

    //  implementation note: a deterministic, order-independent hash of the LIVE water-sim state
    // (water_level_data + water_flow_data folded across resident chunks, sorted by chunk id) plus
    // the count of chunks carrying a water sim. Test/telemetry hook for the live-water determinism
    // gate — the existing fixture gates never tick live water, so they cannot catch a non-determ-
    // inistic water-sim change (e.g. an async integration). Two independent sessions ticked with
    // the same seed+anchors must produce identical hash sequences.
    struct WaterStateHash {
        std::uint64_t hash = 0;
        std::size_t water_chunks = 0;
    };
    WaterStateHash debug_water_state_hash() const;
    //  gate hooks:  mass invariant held last tick;  the max live water depth (mm)
    // across resident chunks (> 0 once a river has filled). Debug/test only.
    [[nodiscard]] bool debug_water_mass_ok() const;
    [[nodiscard]] std::int64_t debug_max_water_depth_mm() const;
    [[nodiscard]] Vec3 debug_deepest_water_pos(
        std::int64_t* depth_mm_out = nullptr) const; // anchor capture on real water
    void debug_force_water_remesh(); // render-only: refresh all water surfaces next frame (capture
                                     // tooling)
    [[nodiscard]] std::int64_t debug_water_volume_near(const Vec3& center,
                                                       float radius_m) const; // drain ground-truth
    [[nodiscard]] std::int64_t
    debug_land_water_volume_mm() const; // rain-fed water on land (excludes the sea)
    [[nodiscard]] bool
    debug_lowest_land_pos(Vec3& pos_out,
                          float& bed_m_out) const; // valley floor where rain collects
    [[nodiscard]] bool debug_find_shoreline(Vec3& water_pos_out,
                                            float& to_land_x,
                                            float& to_land_z,
                                            float& water_surf_out,
                                            float& bank_height_out) const; // filmable shoreline
    [[nodiscard]] int debug_water_seam_wet_pairs() const; //   cross-chunk continuity

    // terraform the water bed (dig delta<0 / dam delta>0) within radius_m of
    // world_pos; the fixed-point solver then drains/pools. Returns cells edited.
    int EditTerrainBed(const Vec3& world_pos, std::int32_t delta_mm, float radius_m);

    // Finite hydrology removes the perpetual river source (drainable
    // water), rain_mm_per_tick adds rainfall (caller scales by weather precip), evap_mm_per_tick
    // recedes ponds.
    void
    SetWaterHydrology(bool finite, std::int32_t rain_mm_per_tick, std::int32_t evap_mm_per_tick);

    // wire weather-driven per-cell rain into the water solver
    // (precipitation integer-quantized at the boundary). null = OFF, byte-identical.
    // The session owner gates this on sim.hydrology_weather (enabled by default).
    void SetWaterWeatherRain(const Systems::WeatherSystem* weather, std::int32_t scale_mm);

    // water-source diagnostics passthrough (never hashed): source entities seen by the
    // injection loop / total mm injected — localizes a do-nothing spring.
    std::int64_t debug_water_sources_seen() const;
    std::int64_t debug_water_source_injected_mm() const;
    // water-source diagnostics: does the chunk containing this world position carry a
    // complete live water grid (the injection precondition)?
    bool debug_water_grid_at(float world_x, float world_z) const;
    // water-source diagnostics: the coords of the first N gridded chunks (id-sorted) —
    // ground truth for where the water grids actually live.
    std::vector<IVec3> debug_water_grid_chunk_coords(std::size_t max_count) const;

    // Debug/test only: cap the streaming wanted-set radius (chunks). 0 = uncapped
    // (production default, byte-identical). Deterministic: main-thread state read
    // only inside chunk activation; set once before the first update(). Shrinks
    // the resident disc — and with it the water-sim region and the eviction
    // hysteresis, which derives from the same radius — so the live-water
    // determinism gates pay a bounded fill instead of the full RENDER_DISTANCE
    // fill on every tick.
    void debug_set_streaming_radius_cap(int cap_chunks) {
        m_streaming_radius_cap = cap_chunks;
    }
    // Test-only hook invoked on the owner thread after each joined surface-build
    // sub-batch (completed, total). Unset in production.
    void
    debug_set_surface_build_batch_observer(std::function<void(std::size_t, std::size_t)> observer) {
        m_debug_surface_build_batch_observer = std::move(observer);
    }

    // Owner-thread rendering only. All residents prefer the complete Y=0
    // grid, then the lowest complete resident grid. Worker scratch captures it
    // before dispatch.
    // Unindexed chunks retain their own inputs. No simulation authority is changed.
    const Chunk& column_water_mesh_source(const Chunk& chunk) const;
    // Owner-thread rendering only. Fills the ring of water cells (see
    // MarchingCubes::WaterRingIndex) around the owner column's grid, copied from the eight
    // XZ-adjacent columns' water sources, so neighbouring chunks derive
    // bit-identical corner heights along their shared edge. Cells whose column
    // is absent, incomplete or of a different resolution stay NaN and are
    // ignored by the mesher, which then keeps the owner-only corner. A column
    // presented without a grid supplies the border of its worldgen seed.
    void capture_water_mesh_ring(const Chunk& owner,
                                 int resolution,
                                 std::vector<float>& ring_level,
                                 std::vector<std::int32_t>& ring_depth_mm) const;
    void invalidate_column_water_mesh(const Chunk& chunk);

private:
    // Refresh the shared perimeter and wake adjacent owners only, on the owner thread.
    void refresh_column_water_mesh_border(const Chunk& chunk);

public:
    struct WaterColumnMeshWork {
        std::uint64_t pending_visits = 0;
        std::uint64_t owner_visits = 0;
    };
    // Const owner-thread diagnostic for pending-ID and affected-stack bounds.
    const WaterColumnMeshWork& water_column_mesh_work() const {
        return m_water_column_mesh_work;
    }

    // Owner-thread cumulative diagnostics; derived indexes never enter world_hash.
    const World::ActivationResidencyIndex::Counters& activation_index_counters() const {
        return m_activation_index.counters();
    }
    std::uint64_t debug_dirty_generation() const {
        return m_dirty_generation;
    }
    // Owner-thread diagnostic in dispatch/publication order. Returns at most
    // 1024 coordinates, including unpublished batches whose workers finished.
    std::vector<IVec3> generation_queue_prefix(std::size_t max_count) const;

    //  ( T.1): the water epoch (terraform bed edits increment it) —
    // folded into the waterfall site-cache key for bounded re-surveys.
    std::uint64_t water_epoch() const;
    // the LIVE water surface at a world position from the render float
    // mirror (one-way derived from the mm truth — legal after derived-state reclassification), read
    // off the 2.5D column's y=0 chunk. Returns terrain height when no grid/cell is live (i.e. "no
    // standing live water here").
    float live_water_surface_at(float world_x, float world_z) const;

    // boot-settle mode: lifts the live-play per-tick water init/sim caps for the
    // duration of the server BOOT water settle so the settle can complete its init work and
    // drain the flood transient. Boot-only; live play is untouched. See
    // WaterSystem::SetBootSettleMode for the full rationale.
    void SetWaterBootSettleMode(bool on);

    // Owner-thread boot only, immediately after update + wait_for_streaming_jobs.
    // The caller keeps registry, anchors and configuration fixed across omitted passes.
    // Refusal changes nothing; successful continuation preserves all non-timing observations.
    bool TryCompleteBootWaterSettle(entt::registry& registry,
                                    const std::vector<Vec3>& anchors,
                                    PhysicsSystem* physics_system,
                                    std::uint64_t skipped);
    // Const owner-thread diagnostic: queue-history slots, cursor, count, activation phase.
    [[nodiscard]] std::array<std::size_t, 11> boot_settle_bookkeeping() const {
        return {m_recent_queue_depths[0],
                m_recent_queue_depths[1],
                m_recent_queue_depths[2],
                m_recent_queue_depths[3],
                m_recent_queue_depths[4],
                m_recent_queue_depths[5],
                m_recent_queue_depths[6],
                m_recent_queue_depths[7],
                m_recent_queue_depth_cursor,
                m_recent_queue_depth_count,
                static_cast<std::size_t>(m_update_tick_counter)};
    }

    // loaded-boot water pause: a session booted from a save must not advance
    // water during Boot (the restored mid-flow state is authoritative). See
    // WaterSystem::SetBootPaused.
    void SetWaterBootPaused(bool on);

    // session water-sim resolution passthrough (sim.water_high_res): the owner sets it
    // ONCE, before the first update — see WaterSystem::SetSimResolution.
    void SetWaterSimResolution(int cells_per_side);
    // boot-time save migration: resize every loaded water chunk to the session
    // resolution in ONE pass, before the first live tick (see
    // WaterSystem::MigrateChunksToSimResolution). Returns chunks resized.
    std::size_t MigrateWaterSimResolution();
    // debug/test: the session water-sim resolution (0 when no water system), and the
    // count of loaded water chunks whose stored resolution differs from the session's
    // (0 after a converged migration — mixed resolutions wall off the seam pass).
    [[nodiscard]] int debug_water_sim_resolution() const;
    [[nodiscard]] std::size_t debug_water_chunks_off_resolution() const;

    // the rotating water sim-window cursor: evolution-relevant sim state,
    // persisted with the world and restored on load. See WaterSystem::GetSimWindowCursor.
    [[nodiscard]] std::size_t GetWaterSimWindowCursor() const;
    // Authority must distinguish a detached or replaced scheduler from the fresh cursor.
    [[nodiscard]] std::optional<std::size_t>
    CheckedWaterSimWindowCursor(const WaterSystem* owner) const {
        if (!owner || owner != m_water_system) {
            return std::nullopt;
        }
        return GetWaterSimWindowCursor();
    }
    void SetWaterSimWindowCursor(std::size_t cursor);

    // PLAYER-FACING terraform: carve (fill=false) or fill (fill=true) a
    // sphere of radius_m into the voxel terrain at world_pos, remesh + rebuild colliders, and
    // couple the water bed (dig drains, fill dams). Deterministic + persisted (edits sdf_data).
    // Returns the number of chunks modified.
    // Observers run under LiveSaveOwnership and must not dispatch or wait for jobs.
    // Owner-boundary render source binding; independent of durable residency.
    bool set_far_world_authority_changes(std::shared_ptr<World::FarWorldAuthorityChanges> changes);
    void SetVoxelEditObserver(std::function<void(const IVec3&)> observer) {
        m_voxelEditObserver = std::move(observer);
    }
    // Runs for each chunk whose water change sync_water_authority() promotes.
    void SetWaterAuthorityObserver(std::function<void(const IVec3&)> observer) {
        m_waterAuthorityObserver = std::move(observer);
    }
    // Host-thread preparation for bounded scripted edits (radius <= 16 m,
    // coordinates within +/-32000 m). Drains streaming, then supplies full SDF
    // lattices throughout the edit AABB, including chunks below the surface.
    // False means unavailable/malformed terrain, never an already-air no-op.
    bool PrepareTerrainVoxelEdit(const Vec3& world_pos, float radius_m);
    int EditTerrainVoxel(const Vec3& world_pos,
                         float radius_m,
                         bool fill,
                         PhysicsSystem* physics_system);

    // --- Persistence integration (runtime save/load, ) ---
    // Settles the capped scheduler prefix, including budget-deferred requests,
    // promotion stages and hydro callbacks, for synchronous observations.
    void wait_for_streaming_jobs();
    // The same in parts: stops wherever that function would wait for jobs.
    Core::Steps SettleStreamingJobs();
    // Fence and publish admitted work, including both promotion stages, without
    // admitting budget-deferred requests. Used when replacing a worker dependency.
    void wait_for_admitted_streaming_jobs();
    //  ( step 1): drains the sim-truth promotion lane ONLY —
    // waits any in-flight promotion generation jobs, publishes their staged
    // voxel fields on this (main) thread, and dispatches the render-mesh
    // stage-B batch WITHOUT waiting for it. Lets callers (and tests) observe
    // sim truth going live independently of any render-mesh publish.
    void wait_for_promotion_jobs();
    //   (activation queue): stability WITHOUT publication. Drains every
    // streaming lane (generation, promotion, meshing) with RAW handle waits —
    // no pending→live movement, no stage-B dispatch, no state flips — so the
    // caller (the SAVE path) serializes stable bytes without becoming an
    // accidental activation event. Publication stays exclusively owned by the
    // per-tick barrier today and by the activation queue after the swap
    // (smoke autosaves at ticks 30/60/90 must not activate ahead of D+K).
    // Handles and outstanding flags are left intact: the next legitimate
    // publish point observes and publishes exactly as it would have.
    void quiesce_streaming_jobs_for_save();
    //  ( implementation note): the worldgen-epoch gate. Every
    // OFF-MAIN-THREAD worldgen sampling job (generation, promotion, meshing,
    // boot surface builds, and the client's far-LOD tile builds) holds the
    // SHARED side for the duration of one job; reinitialize_noise (set_params
    // / set_seed — the create-world preview's knob path) holds the EXCLUSIVE
    // side. A generator rebuild therefore QUIESCES in-flight samplers and
    // blocks new ones instead of racing them — replacing the assign-last
    // point-guard as the correctness mechanism (the ordering stays as
    // belt-and-braces). Per-JOB granularity: one lock per chunk/tile job,
    // negligible. Sampling jobs never take the exclusive side, so there is no
    // ordering inversion.
    [[nodiscard]] std::shared_lock<std::shared_mutex> acquire_worldgen_sample_scope() const {
        LUMIN_PROFILE_ZONE_N("Worldgen epoch lock wait");
        for (;;) {
            while (m_worldgen_writer_pending.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            std::shared_lock<std::shared_mutex> scope(m_worldgen_epoch_mutex);
            if (!m_worldgen_writer_pending.load(std::memory_order_acquire)) {
                return scope;
            }
        }
    }
    //  telemetry: lifetime totals of promotion-lane dispatches
    // (batches, chunks). Static smoke runs are expected to record ZERO (the
    // resident set is constant post-boot); moving runs exercise the lane.
    struct PromotionDispatchTotals {
        std::uint64_t batches = 0;
        std::uint64_t chunks = 0;
    };
    PromotionDispatchTotals promotion_dispatch_totals() const {
        return {m_promotion_batches_dispatched, m_promotion_chunks_dispatched};
    }

    //  shadow instrumentation (activation queue step 2, ): measures
    // the ACTUAL streaming-pipeline latencies in SIM TICKS that the activation
    // queue's fixed pipeline-latency K must cover. Observability only — never
    // hashed, inert unless the host drives the tick (the headless server
    // runner does under --avail-trace; the client never calls this, so
    // m_shadow_current_tick stays -1 and every recording site early-outs).
    //   (activation queue): the sim-tick entry point. The server runner
    // calls this EVERY tick; the tick stamps batch due_ticks at dispatch
    // (due = dispatch + kActivationPipelineLatencyTicks) and drives
    // activate_due after the swap. The client never calls it (tick stays -1:
    // batches carry due_tick -1 = publish-when-drained, today's semantics).
    void begin_tick(std::int64_t sim_tick, bool continuation = false) {
        m_current_sim_tick = sim_tick;
        if (continuation) {
            // Continuations count one anchored update per positive simulation tick.
            // Rebase the existing four-update activation cadence, excluding boot
            // updates and process-local update history. No scheduler state is saved.
            m_update_tick_counter = static_cast<int>((sim_tick % 4 + 3) % 4);
        }
    }
    std::int64_t current_sim_tick() const {
        return m_current_sim_tick;
    }
    // Tick-keyed activation. Publishes, in stable due order,
    // exactly the batches whose due_tick is at or before `tick` —
    // BLOCKING on a due-but-unfinished batch's jobs (K under-covering is a
    // wall-clock cost, never a schedule change) — plus the promotion lane
    // when due. Batches with due_tick -1 (dispatched with no tick, i.e. the
    // client) publish when drained, exactly as today. Replaces the per-tick
    // wait_for_streaming_jobs barrier at the 5b swap; until then it is
    // exercised by the ActivationQueueSemantics gtest only.
    void activate_due(std::int64_t tick);
    void begin_tick_shadow(std::int64_t sim_tick) {
        m_shadow_current_tick = sim_tick;
    }
    struct ActivationShadowReport {
        // gen-dispatch tick -> first Ready tick, one sample per activated chunk
        std::vector<std::int64_t> generation_to_ready_ticks;
        // promotion-dispatch tick -> sim-truth publish tick
        std::vector<std::int64_t> promotion_to_publish_ticks;
        std::uint64_t generation_dispatches = 0; // chunks entered the shadow
        std::uint64_t promotion_dispatches = 0;
        std::uint64_t still_pending = 0; // dispatched, never activated by report time
    };
    ActivationShadowReport activation_shadow_report() const;
    // Shared-ownership snapshot of every streamed chunk (save path).
    std::vector<std::shared_ptr<::Luminumbra::Chunk>> snapshot_streamed_chunks() const;
    // Quiesced owner-thread save only. Refuses before allocating if over the bound.
    bool capture_resident_chunk_ids(std::vector<ChunkID>& ids, std::size_t maximum) const;
    // Lifetime pointer entries written by snapshots and renderable-view rebuilds.
    // Const diagnostic only; relaxed atomic supports concurrent diagnostic reads.
    [[nodiscard]] std::uint64_t snapshot_copies() const {
        return m_snapshot_copies.load(std::memory_order_relaxed);
    }
    // Calling-thread lifetime resident-map visits for complete authority snapshots,
    // including rejected entries across worlds. Tick preparation must use footprints/queues.
    [[nodiscard]] u64 authority_snapshot_resident_visits() const;
    // Owner-thread capture for a 32x32 chunk far region plus a one-chunk X/Z
    // halo. Only exact full SDF lattices enter the shared immutable result.
    std::shared_ptr<const FarLodSdfSnapshot> capture_far_lod_sdf_snapshot(i32 rx, i32 rz) const;
    // Owner-thread diagnostic: candidate chunks visited by captures, including rejected payloads.
    u64 far_lod_capture_input_items() const {
        return m_far_lod_capture_input_items;
    }
    // Eviction does not stale a copied snapshot; changed SDF authority or
    // worldgen parameters do.
    // Render integration may validate only the captured region and its halo;
    // unrelated authority changes must not starve its immutable tile builds.
    // Persistence retains the default whole-world revision check.
    bool is_far_lod_sdf_snapshot_current(const FarLodSdfSnapshot& snapshot,
                                         bool region_scoped = false) const;
    u64 far_lod_authority_revision() const {
        return m_far_lod_authority_revision.load(std::memory_order_acquire);
    }
    // Terrain authority changes only; ordinary water simulation does not invalidate terrain
    // samples.
    [[nodiscard]] u64 terrain_edit_revision() const {
        return m_terrain_edit_revision.load(std::memory_order_acquire);
    }
    u64 far_lod_region_authority_revision(i32 rx, i32 rz) const;
    // External owner-thread edits hold SaveOwnership before changing any bytes
    // and through this notification, exactly like EditTerrainVoxel.
    void notify_far_lod_authority_changed(const IVec3& chunk_coords);
    // Phase-A persistence transition: a successful authoritative chunk rewrite
    // changes the durable source observed by far workers even when voxel bytes
    // themselves were edited earlier. Bump the generation so any worker that
    // read the pre-commit LMR1 image is rejected at owner-thread integration.
    void notify_far_lod_authority_durable(const IVec3& chunk_coords);
    std::shared_ptr<::Luminumbra::Chunk> find_streamed_chunk(const IVec3& coords) const;
    // Adopts an externally loaded chunk when its slot is empty. Returns false
    // (without clobbering the streamed chunk) when a chunk with the same id
    // is already active.
    bool adopt_streamed_chunk(const std::shared_ptr<::Luminumbra::Chunk>& chunk);
    // Continuation adoption supplies the exact saved residents, including an empty set.
    // Cold authority must wait for the normal activation cadence instead of a fresh-open pass.
    void finish_continuation_adoption() {
        m_first_update = false;
    }

    // --- Durable residency (S3). All of it is inert unless set_durable_residency(true). ---
    struct ParkingStatus {
        std::size_t parked_count = 0;
        std::size_t parked_bytes = 0;
        std::int64_t oldest_parked_tick = -1; // m_current_sim_tick at parking time; -1 when empty
        std::size_t blocked_dirty = 0; // unsaved chunks kept resident by the byte or count limit
        bool save_requested = false;
    };
    void set_durable_residency(bool on);
    // Canonical collision lattice, independent of render LOD/residency. Uses committed or
    // edited authority when present, refuses incomplete authority instead of regenerating it.
    // Exactly (CHUNK_SIZE_X+1)*(CHUNK_SIZE_Z+1) samples; no world mutation.
    // Legacy callers supply their original heightmap as baseline; regional callers
    // retain the analytic/committed baseline independent of renderer residency.
    bool sample_simulation_collision(i32 chunk_x,
                                     i32 chunk_z,
                                     std::span<float> heights,
                                     std::span<const float> baseline = {},
                                     ::luminumbra::body::TerrainLayerPtr* layers = nullptr) const;
    // Kit rocks that stand in a collision column. Null without a field, which is the
    // normal state of a world without a rock kit. Owner thread only; set the field
    // before the first chunk gets collision.
    void set_rock_field(std::shared_ptr<const World::RockField> field) {
        m_rock_field = std::move(field);
    }
    // Trunks and boulders beside the kit rocks. Set them before the first chunk gets
    // collision too; only the grown plants in them may change later.
    void set_scene_solids(std::shared_ptr<World::SceneSolids> solids) {
        m_scene_solids = std::move(solids);
    }
    [[nodiscard]] World::SceneSolids* scene_solids() const {
        return m_scene_solids.get();
    }
    [[nodiscard]] std::uint64_t collision_grown_revision() const {
        return m_scene_solids ? m_scene_solids->grown_revision() : 0;
    }
    // Everything solid in the scenery of a column: kit rocks, boulders, trunks.
    [[nodiscard]] ::luminumbra::body::ColumnRocksPtr collision_rocks(i32 x, i32 z) const {
        auto rocks = m_rock_field ? m_rock_field->column(x, z) : nullptr;
        return m_scene_solids ? m_scene_solids->column(x, z, rocks) : rocks;
    }
    [[nodiscard]] bool has_collision_rocks() const {
        return m_scene_solids || rock_field_digest() != 0;
    }
    // 0 without kit rocks.
    std::uint64_t rock_field_digest() const {
        return m_rock_field ? m_rock_field->shapes_digest() : 0;
    }
    // Owner-thread query after collision preparation. A procedural density
    // sample cannot describe a column containing an authoritative lattice.
    bool has_collision_sdf_override(i32 x, i32 z) const {
        const auto it = m_collision_columns.find(World::ActivationResidencyIndex::column_key(x, z));
        return it != m_collision_columns.end() && !it->second.runs.empty();
    }
    u64 simulation_collision_layer_rebuilds() const {
        return m_collision_layer_rebuilds;
    }
    // Owner-thread diagnostic: scalar terrain evaluations performed by collision sampling.
    u64 simulation_collision_terrain_evaluations() const {
        return m_collision_terrain_evaluations;
    }
    // Owner-thread edit stamp, including edits within an already prepared tick.
    u64 collision_edit_revision() const {
        return m_collision_edit_revision;
    }
    // Const owner-thread diagnostic: SDF inputs visited by collision projection.
    u64 simulation_collision_sdf_samples() const {
        return m_collision_sdf_samples;
    }
    // Const owner-thread diagnostic; cold inventory owns no projection sample arrays.
    std::size_t simulation_collision_projection_bytes() const;
    bool durable_residency() const {
        return m_durable_residency;
    }
    // Byte limit: 0 = unlimited, default 256 MiB. The parked count cap still applies.
    void set_parked_bytes_limit(std::size_t bytes) {
        if (bytes != m_parked_bytes_limit) {
            ++m_dirty_generation; // re-run activation so a changed limit takes effect
        }
        m_parked_bytes_limit = bytes;
    }
    // Clock used only to stamp parked chunks. Deliberately separate from begin_tick so it never
    // changes activation-queue scheduling on hosts that do not drive begin_tick.
    void note_persistence_tick(std::int64_t sim_tick) {
        m_persistence_tick = sim_tick;
    }
    ParkingStatus parking_status() const;
    bool persistence_save_requested() const {
        return m_persistence_save_requested;
    }
    [[nodiscard]] std::uint64_t persistence_request_generation() const {
        return m_persistence_request_generation;
    }
    void clear_persistence_save_request() {
        m_persistence_save_requested = false;
    }
    // Resident chunk, else parked chunk, else nullptr.
    std::shared_ptr<::Luminumbra::Chunk> find_authoritative_chunk(const IVec3& coords) const;
    // Owner-thread admission of one canonical Y=0 column. Generated renderer caches
    // cannot seed authority; incomplete or legacy saved water requires migration.
    // Returns nullptr on reservation or parking pressure, without replacing owners.
    // Admitted or authority-bearing Loading owners refuse until publication; a bare
    // Loading placeholder is superseded. Admitted handles remain canonical
    // until cleanup or residency retirement, independently of save reservations.
    std::shared_ptr<Chunk> resolve_water_column(const IVec3& coords);
    // Canonical authority only: never generates or reads Loading worker storage.
    std::shared_ptr<Chunk> inspect_water_column(const IVec3& coords) const;
    // Reserve equally for resident and absent participants before terrain generation.
    // False requests saving and leaves reservations unchanged (bounded backpressure).
    bool reserve_water_columns(std::span<const ChunkID> ids);
    // Maximum simultaneous unsaved columns, independent of resident storage.
    [[nodiscard]] std::size_t water_column_capacity() const;
    // Owner-thread, non-loading reservation queries. Headroom accounts for existing
    // reservations plus every required id, including columns not funded this tick.
    // Required ids must be sorted and unique, bounded by kMaxSimulationColumns.
    [[nodiscard]] std::size_t
    water_column_reservation_headroom(std::span<const ChunkID> required) const;
    [[nodiscard]] bool has_water_column_reservation(ChunkID id) const;
    // A fixed 128 KiB charge covers full terrain plus a 32x32 water grid;
    // using a fixed charge keeps admission identical across supported ABIs.
    static constexpr std::size_t kWaterColumnReservationBytes = 128 * 1024;
    static_assert(sizeof(Chunk) + std::size_t{17} * 17 * 17 * (sizeof(float) + sizeof(u8)) +
                      std::size_t{17} * 17 * sizeof(float) +
                      std::size_t{32} * 32 *
                          (5 * sizeof(std::int32_t) + 3 * sizeof(float) + sizeof(Vec2)) <=
                  kWaterColumnReservationBytes);
    // Retire matching unclaimed parked admissions; each span is bounded by
    // RegionalWater::kMaxSimulationColumns. Live caches keep their reservations
    // until a clean committed save or retirement.
    void discard_unclaimed_water_columns(std::span<const std::shared_ptr<Chunk>> candidates,
                                         std::span<const ChunkID> reservations = {});
    // Const work diagnostic: full terrain generations performed by column admission.
    std::uint64_t water_columns_generated() const {
        return m_water_columns_generated;
    }
    // Resident chunks plus parked chunks (parked ones sorted by id). No duplicates.
    std::vector<std::shared_ptr<::Luminumbra::Chunk>> snapshot_authoritative_chunks() const;
    std::vector<std::shared_ptr<::Luminumbra::Chunk>> snapshot_parked_chunks() const;
    // Moves every water-dirty chunk (resident and parked) to LoadedOrEdited authority and re-arms
    // its save-dirty bit. Only call with sim.active_regions on.
    void sync_water_authority();
    // Owner-thread consumers refuse publication after a committed chunk read has failed.
    [[nodiscard]] bool durable_read_failed() const noexcept {
        return m_durable_read_failed;
    }
    // Owner thread holds save ownership through preparation and publication. Sparse nodes
    // cover at most four far regions per changed participant; no whole-index copy.
    struct WaterAuthorityPublication {
        std::unique_lock<std::mutex> lock;
        std::map<std::pair<i32, i32>, u64> revisions;
        u64 revision = 0;
    };
    WaterAuthorityPublication prepare_water_authority_publication(std::span<Chunk* const> chunks);
    void publish_water_authority(WaterAuthorityPublication&& publication) noexcept;
    // Moves a parked chunk back into the resident map. Returns true iff the id was parked.
    bool unpark_chunk(ChunkID id);
    // Owner-thread committed identity inventory. Durable payloads are loaded only when wanted;
    // the loader must return the exact identity or throw (never regenerate expected authority).
    void set_durable_chunk_loader(std::function<std::shared_ptr<Chunk>(const IVec3&)> loader,
                                  std::function<void(std::string)> fault);
    void remember_durable_chunks(const std::vector<IVec3>& coords);
    // Commit-only retirement of records that no longer contain owned state.
    void forget_durable_chunks(const std::vector<IVec3>& coords);
    // Adopting another snapshot replaces the committed inventory instead of extending it.
    void replace_durable_chunks(const std::vector<IVec3>& coords);
    std::size_t durable_chunk_count() const {
        return m_durable_chunks.size();
    }
    std::vector<IVec3> durable_chunk_inventory() const;
    // Owner-thread membership is maintained at adoption/parking/eviction, never rebuilt per probe.
    Persistence::RegionDigestInputs region_digest_inputs(i32 rx, i32 rz) const;
    bool has_region_members(i32 rx, i32 rz) const;
    std::vector<std::pair<i32, i32>> authority_region_keys() const;
    // Const deterministic work diagnostic: number of regional input entries copied.
    u64 region_digest_input_items() const {
        return m_region_digest_input_items;
    }
    u64 region_digest_membership_updates() const {
        return m_digest_membership_revision;
    }
    // Cumulative queued inputs visited by water authority synchronization.
    u64 water_authority_input_items() const {
        return m_water_authority_input_items;
    }

    bool restore_authoritative_chunk(const IVec3& coords);
    void release_clean_parked_chunks();
    void note_persistence_outcome(bool ok);

private:
    int EditCanonicalTerrainVoxel(const Vec3& world_pos,
                                  float radius_m,
                                  bool fill,
                                  PhysicsSystem* physics_system);
    // Collision bodies and brush queries for the band an edit touched; shared by both edit paths.
    void RefreshEditedTerrainCollisions(const Vec3& world_pos,
                                        float radius_m,
                                        const IVec3& lo,
                                        const IVec3& hi,
                                        PhysicsSystem* physics_system);
    std::unique_ptr<Persistence::SimulationTerrainSource> m_simulation_terrain;
    struct StreamingState {
        std::unordered_map<ChunkID, std::shared_ptr<::Luminumbra::Chunk>> chunks;
        // Per-lane batches retain handles, chunks and the original due tick.
        // Generation follows dispatch order. Meshing uses stable due order
        // because stage B can arrive after ordinary batches due later.
        // Publication pops front batches. Under the per-tick barrier the
        // depth never exceeds 1 and every batch publishes the tick it was
        // dispatched, so this is byte-identical structure-only change; the
        // barrier swap gives due_tick = dispatch_tick + K its meaning.
        struct GenerationBatch {
            JobHandle handle;
            std::vector<std::shared_ptr<::Luminumbra::Chunk>> chunks;
            std::int64_t due_tick = -1;
        };
        std::deque<GenerationBatch> generation_batches;
        // Meshing work is split across two job lanes per dispatch: hole-fill
        // candidates (no active mesh yet) ride the High job lane so visible
        // gaps close ahead of bulk LOD/water remeshes on the Normal lane.
        struct MeshingJobChunk {
            std::shared_ptr<::Luminumbra::Chunk> chunk;
            bool terrain_mesh_required = true;
            u8 transition_faces = 0;
            // Inputs captured on the main thread; only this job touches the scratch
            // until its handle drains. Publication then consumes its mesh outputs.
            std::shared_ptr<::Luminumbra::Chunk> scratch;
            u32 mesh_version = 0;
            u32 water_mesh_version = 0;
            u64 terrain_edit_generation = 0;
            u32 voxel_revision = 0;
        };
        struct MeshingBatch {
            JobHandle handle;      // Normal lane
            JobHandle handle_high; // High lane
            std::vector<MeshingJobChunk> chunks;
            std::int64_t due_tick = -1;
        };
        std::deque<MeshingBatch> meshing_batches;
        //  ( step 1): the sim-truth promotion lane. LOD0
        // promotions of surface-band-only chunks generate their full voxel
        // field in a PROMOTION generation job (stage A, these handles); the
        // main thread publishes the staged sim truth in
        // process_completed_promotion_jobs and only then dispatches the
        // render-mesh batch (stage B) down the ordinary meshing lane —
        // meshing never writes sim truth.
        JobHandle promotion_job_handle;
        JobHandle promotion_job_handle_high;
        struct PromotionJobChunk {
            std::shared_ptr<::Luminumbra::Chunk> chunk;
            int lod_level = 0;
            bool high_priority = false;
            u8 transition_faces = 0;
        };
        std::vector<PromotionJobChunk> promotion_job_chunks; // stage A in flight
        std::vector<PromotionJobChunk>
            pending_promotion_mesh; // sim truth live, stage B not yet dispatched
        // promotion stays a depth-1 lane (its dispatch cadence is
        // low; stage B rides the meshing FIFO); due_tick joins it for the
        // activate_due scheduling shell.
        std::int64_t promotion_due_tick = -1;
    };

    StreamingState m_streaming_state;
    // the worldgen-epoch gate (see acquire_worldgen_sample_scope).
    struct WaterfallCrestCache;
    std::unique_ptr<WaterfallCrestCache> m_waterfall_crest_cache;
    mutable std::shared_mutex m_worldgen_epoch_mutex;
    mutable std::atomic<bool> m_worldgen_writer_pending{false};
    std::atomic<std::uint64_t> m_water_seed_terrain_generation{0};
    mutable WaterSeedColumnCache m_water_seed_columns;
    struct WaterSeedCounters {
        std::array<std::atomic<std::uint64_t>, WaterSeedWork::kSites> requested{};
        std::array<std::atomic<std::uint64_t>, WaterSeedWork::kSites> cache_hits{};
        std::array<std::atomic<std::uint64_t>, WaterSeedWork::kSites> computed{};
    };
    mutable WaterSeedCounters m_water_seed_counters;
    std::shared_ptr<HighWaterSeedInputs> request_water_seed_inputs(Chunk& chunk) const;
    mutable std::atomic<u64> m_far_lod_capture_epoch{0};
    std::atomic<u64> m_far_lod_authority_revision{0};
    std::atomic<u64> m_terrain_edit_revision{0};
    mutable std::mutex m_far_lod_region_revision_mutex;
    std::map<std::pair<i32, i32>, u64> m_far_lod_region_revisions;
    void bump_far_lod_authority_revision(const IVec3& chunk_coords, bool terrain_changed = true);
    //  telemetry (main-thread, never hashed).
    std::uint64_t m_promotion_batches_dispatched = 0;
    std::uint64_t m_promotion_chunks_dispatched = 0;
    // the current sim tick (-1 = no tick source, i.e. the
    // client). Set by begin_tick from the server runner each tick.
    std::int64_t m_current_sim_tick = -1;
    //  shadow state (main-thread, never hashed; -1 tick = shadow off).
    std::int64_t m_shadow_current_tick = -1;
    std::unordered_map<ChunkID, std::int64_t> m_shadow_generation_dispatch_tick;
    std::unordered_map<ChunkID, std::int64_t> m_shadow_promotion_dispatch_tick;
    std::vector<std::int64_t> m_shadow_gen_latency_samples;
    std::vector<std::int64_t> m_shadow_promo_latency_samples;
    std::uint64_t m_shadow_gen_dispatches = 0;
    std::uint64_t m_shadow_promo_dispatches = 0;
    void shadow_note_generation_dispatch(ChunkID id);
    void shadow_note_promotion_dispatch(ChunkID id);
    void shadow_note_ready(ChunkID id);
    void shadow_note_promotion_published(ChunkID id);
    void shadow_note_evicted(ChunkID id);
    StreamingBudgetFrameStats m_last_streaming_budget_stats;
    std::size_t m_last_meshing_snapshot_bytes = 0;
    bool m_meshing_snapshot_pass_active = false;
    mutable std::atomic<std::uint64_t> m_snapshot_copies{0};
    std::vector<Chunk*> m_renderable_chunks;
    // Surface construction can publish Ready from workers; only the owner rebuilds.
    mutable std::atomic<bool> m_renderable_chunks_dirty{true};
    RenderableViewWork m_renderable_view_work;
    void invalidate_renderable_chunks();
    void set_renderable_chunk_state(Chunk& chunk, ChunkState state);
    const World::ActivationResidencyIndex::LifecycleCounts& streaming_lifecycle_counts();
    // Debug-only oracle cadence for streaming_lifecycle_counts(). The member is
    // unconditional so the class layout never depends on NDEBUG.
    static constexpr std::uint64_t kLifecycleOracleCadence = 64;
    std::uint64_t m_lifecycle_oracle_calls = 0;
    // debug_set_streaming_radius_cap: 0 = uncapped (production behaviour).
    int m_streaming_radius_cap = 0;
    DbgStreamTimings m_dbg_stream; // runtime telemetry
    StreamingTelemetryStats m_streaming_telemetry_stats;
    uint64_t m_deferred_backlog_age_frames = 0;
    //  trailing per-frame queue-depth ring used to
    // derive StreamingTelemetryStats::settled_queue_depth (the min over the last
    // activation window). Sized to one full activation period so the window
    // always spans an activation tick + its drain. Telemetry only.
    std::array<std::size_t, 8> m_recent_queue_depths{};
    std::size_t m_recent_queue_depth_count = 0;
    std::size_t m_recent_queue_depth_cursor = 0;

    //  streaming elision: skip the O(N) Step-2/3 meshing-candidate pass on FULLY SETTLED
    // ticks. The decision to RUN the pass keys ONLY on deterministic, main-thread-observed signals
    // (a dirty-generation delta, EXACT anchor-vector inequality, chunk-count delta, an activation
    // tick, or a not-yet-drained previous pass) — NEVER on job-completion timing (the attempt-#1
    // determinism trap). Job-active state is consulted ONLY to decide whether the world has reached
    // quiescence (so a future tick MAY elide), which on the per-tick-quiesced hashed paths is
    // itself deterministic. `m_dirty_generation` is bumped at the chunk insert/erase +
    // synchronous-rebuild sites that mutate a settled world.
    std::uint64_t m_dirty_generation = 0;
    std::uint64_t m_last_serviced_generation = 0;
    std::function<void(const IVec3&)> m_voxelEditObserver;
    std::function<void(const IVec3&)> m_waterAuthorityObserver;
    std::function<void(std::size_t, std::size_t)> m_debug_surface_build_batch_observer;
    struct ParkedChunk {
        std::shared_ptr<::Luminumbra::Chunk> chunk;
        std::size_t bytes = 0;
        std::int64_t tick = -1;
    };
    std::unordered_map<ChunkID, ParkedChunk> m_parked;
    // Parked membership survives durable-residency mode changes, just like m_parked.
    std::unordered_map<u64, std::unordered_map<ChunkID, std::shared_ptr<Chunk>>> m_parked_columns;
    mutable u64 m_far_lod_capture_input_items = 0;
    struct DigestMembership {
        std::unordered_map<ChunkID, std::shared_ptr<Chunk>> live;
        std::unordered_map<ChunkID, std::shared_ptr<Chunk>> parked;
        std::unordered_map<ChunkID, IVec3> durable;
    };
    std::unordered_map<u64, DigestMembership> m_digest_members;
    mutable u64 m_region_digest_input_items = 0;
    u64 m_digest_membership_revision = 0;
    static u64 digest_region_id(i32 rx, i32 rz);
    void note_digest_chunk(const std::shared_ptr<Chunk>& chunk, bool parked, bool present);
    std::map<ChunkID, IVec3> m_durable_chunks;
    std::function<std::shared_ptr<Chunk>(const IVec3&)> m_durable_chunk_loader;
    std::function<void(std::string)> m_durable_chunk_fault;
    mutable bool m_durable_read_failed = false;
    // Derived column membership; never serialized or hashed.
    static constexpr std::size_t kCollisionSamples = (CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Z + 1);
    struct CollisionSlab {
        // Owner-published edits only. Cold inventory is represented by pending keys.
        std::shared_ptr<const world::SimulationTerrain> ground_edit;
        std::array<float, kCollisionSamples> surfaces{};
        u64 revision = 0;
        bool prepared = false;
        bool valid = true;
        bool active = false;
    };
    struct CollisionColumnSamples {
        std::array<float, kCollisionSamples> highest{};
        std::array<i32, kCollisionSamples> owners{};
        CollisionColumnSamples() {
            highest.fill(-std::numeric_limits<float>::infinity());
            owners.fill(std::numeric_limits<i32>::min());
        }
    };
    struct CollisionColumn {
        // Generated inputs are not staged before their first edit, unless
        // retiring an existing authority slab.
        std::map<i32, CollisionSlab> slabs;
        std::set<i32> pending;
        // Disjoint inclusive runs of active slabs, for clearing baseline heights.
        std::map<i32, i32> runs;
        // Fixed 289-sample arrays are allocated only when SDF is first projected;
        // cold durable membership keeps only its pending slab coordinates.
        std::unique_ptr<CollisionColumnSamples> samples;
        u64 revision = 0;
        std::size_t invalid = 0;
        // Applies the projected slabs to a finite generated height at one lattice corner.
        float project(float generated, std::size_t index) const;
    };
    mutable std::unordered_map<u64, CollisionColumn> m_collision_columns;
    // Decoded saved terrain for ground objects, oldest first. A clean saved chunk keeps no
    // ground_edit, and without this each falling object would read its file on every tick.
    // Null means that the record holds water only.
    struct SavedGround {
        ChunkID id = 0;
        std::shared_ptr<const world::SimulationTerrain> terrain;
    };
    static constexpr std::size_t kSavedGroundLimit = 64;
    mutable std::vector<SavedGround> m_saved_ground;
    // False when the saved terrain is missing or unusable.
    bool saved_ground(const IVec3& coords,
                      std::shared_ptr<const world::SimulationTerrain>& out) const;
    void update_collision_slab(const IVec3& coords,
                               const std::shared_ptr<Chunk>& source,
                               std::span<const bool> changed = {}) const;
    void invalidate_collision_samples(const IVec3& coords, std::span<const bool> changed = {});
    struct CollisionSamples {
        i32 x = 0;
        i32 z = 0;
        u64 generation = 0;
        u64 column_revision = 0;
        u64 last_use = 0;
        float centre = 0;
        bool saved = false;
        bool sdf = false;
        bool projected = false;
        bool layers_ready = false;
        ::luminumbra::body::TerrainLayerPtr layers;
        std::vector<float> layer_heights;
        bool structures_ready = false;
        std::vector<World::StructureVoxel> structures;
        bool initialized = false;
        bool valid = false;
        bool complete = false;
        std::array<float, (CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Z + 1)> heights{};
    };
    // At most 128 columns, with bounded keyed probing and least-recently-used
    // replacement. Resident authority is checked on every call. Saved samples
    // are invalidated at committed inventory/loader changes and terrain revisions.
    mutable std::array<CollisionSamples, 128> m_collision_samples{};
    mutable u64 m_collision_terrain_evaluations = 0;
    mutable u64 m_collision_sdf_samples = 0;
    u64 m_collision_edit_revision = 0;
    mutable u64 m_collision_sample_clock = 0;
    mutable u64 m_collision_layer_rebuilds = 0;
    [[nodiscard]] std::vector<World::StructureVoxel> column_structures(i32 x, i32 z) const;
    bool sample_collision_layers(CollisionSamples& cached,
                                 std::span<const float> heights,
                                 ::luminumbra::body::TerrainLayerPtr& layers,
                                 std::span<const std::shared_ptr<Chunk>> resolved = {},
                                 bool heights_are_generated = false) const;
    bool build_generated_collision_layers(
        i32 chunk_x,
        i32 chunk_z,
        std::span<const float> heights,
        bool heights_are_generated,
        i32 first_y,
        std::size_t slab_count,
        std::array<std::shared_ptr<const Chunk>, ::luminumbra::body::TerrainLayers::kSlabBudget>&
            slabs,
        ::luminumbra::body::TerrainLayerPtr& layers) const;
    bool refresh_chunk_collisions_batch(PhysicsSystem& physics_system,
                                        std::span<Luminumbra::Chunk* const> chunks,
                                        std::size_t* succeeded_count = nullptr,
                                        const std::stop_token& stop = {});
    // The awaiting body or the blocking caller owns the chunks and the count until this has ended.
    Core::Steps refresh_chunk_collisions(PhysicsSystem* physics,
                                         std::vector<Luminumbra::Chunk*> chunks,
                                         std::size_t* succeeded_count,
                                         std::stop_token stop = {});
    bool m_evictions_suspended = false;
    // Only restoration prepares derived seeds. Probes and regional reads skip that work.
    std::shared_ptr<Chunk> read_committed_chunk(const IVec3& coords,
                                                bool prepare_water = false) const;
    void record_durable_read_failure(const char* message) const;
    void migrate_restored_water_column(const std::shared_ptr<Chunk>& chunk);
    // Capacity is reserved before resolution, so reserved renderer caches are
    // not necessarily admitted. Unsaved reservations survive admission cleanup
    // until a clean committed save; at most 4096 fixed charges, also byte-limited.
    static constexpr std::size_t kMaxWaterReservations = 4096;
    std::set<ChunkID> m_water_column_reservations;
    // Canonical handles after successful resolution; at most
    // RegionalWater::kMaxSimulationColumns candidates.
    // Cleanup and residency retirement release these independently of saving.
    std::unordered_set<ChunkID> m_admitted_water_columns;
    std::uint64_t m_water_columns_generated = 0;
    std::size_t m_parked_bytes = 0;
    bool m_durable_residency = false;
    std::shared_ptr<World::FarWorldAuthorityChanges> m_far_world_changes;
    std::shared_ptr<const World::RockField> m_rock_field;
    std::shared_ptr<World::SceneSolids> m_scene_solids;
    std::shared_ptr<ChunkWaterChanges> m_water_changes = std::make_shared<ChunkWaterChanges>();
    std::vector<ChunkID> m_pending_water_changes;
    u64 m_water_authority_input_items = 0;
    std::size_t m_parked_bytes_limit = World::kDefaultParkedBytesLimit;
    void request_persistence_save() {
        ++m_persistence_request_generation;
        m_persistence_save_requested = true;
    }
    std::uint64_t m_persistence_request_generation = 0;
    bool m_persistence_save_requested = false;
    std::int64_t m_persistence_tick = -1;
    std::size_t m_parking_blocked_dirty = 0;
    std::size_t m_parking_deferred =
        0; // authoritative chunks kept resident this pass (not quiescent)
    std::vector<Vec3> m_last_anchor_positions;

    // Elide update_chunk_activation's O(radius^2)
    // wanted-set enumeration + O(N) eviction scan when the residency set is PROVABLY unchanged —
    // the anchor chunk coords are identical, no world mutation since (dirty_generation), and the
    // last activation created NOTHING (scheduled+deferred == 0, i.e. every wanted chunk was already
    // resident). All signals are deterministic main-thread state (NOT job-activity timing — the
    // attempt-#1 trap), so the skip is residency-equivalent and run==replay / host==peer stay
    // byte-identical. This is the dominant per-tick cost while stationary at high render distance.
    bool m_activation_has_run = false;
    std::vector<IVec3> m_last_activation_camera_chunks;
    std::uint64_t m_last_activation_dirty_generation = 0;
    std::size_t m_last_activation_pending =
        0; // scheduled_generation + deferred_generation last pass
    // Outstanding candidates survive frames between activation passes; the
    // per-frame generation counters reset even when activation does not run.
    std::size_t m_deferred_generation_candidates = 0;
    // Candidates outside the retained scheduler prefix, recomputed by update.
    // Publication barriers consume the prefix but cannot satisfy this backlog.
    std::size_t m_unadmitted_meshing_candidates = 0;
    std::size_t m_last_chunk_count = 0;
    bool m_last_pass_drained = false; // sticky: false forces the next tick's candidate pass to run

    // Gate the O(N) collision eligibility scan so settled worlds skip it.
    // Remesh/LOD0 promotion and synchronous surface-horizon rebuilds set this main-thread
    // work signal. Frame-capped scans and body-pool refusals keep it set for later ticks;
    // only a complete scan without refusals clears it. Starts true for the first scan.
    bool m_collision_pass_dirty = true;

    const std::vector<ChunkLOD> m_lod_levels = {
        {0, 1, 192.0f}, // LOD 0: Full detail up to 192 meters (~12 chunks)
        {1, 2, 384.0f}, // LOD 1: Half resolution up to 384 meters (~24 chunks)
        {2, 4, 640.0f}  // LOD 2: Quarter resolution beyond the near visual range
    };
    int get_lod_level_for_distance(float dist) const;
    int get_lod_step_for_level(int lod_level) const;

    // Required streaming LOD for a chunk: horizontal-only distance for
    // surface-band chunks (keeps the terrain surface on one LOD per column
    // so vertical LOD seams cannot open), 3D distance for deep/air chunks.
    // current_lod: the chunk's already-meshed LOD, or -1 if the
    // chunk has never been meshed. When >= 0, demotions (finer -> coarser)
    // apply an asymmetric hysteresis margin so chunks dwelling on a band
    // edge do not oscillate; promotions and first-time assignment are
    // unaffected (see implementation comment).
    int get_required_lod_for_chunk(const IVec3& coords,
                                   const Vec3& chunk_center,
                                   const Vec3& camera_position,
                                   int current_lod = -1);

    // Chunk-Y span of the terrain surface for a horizontal column.
    // Sampled at 5 points - the column center plus its 4 footprint corners -
    // so steep columns (mountains preset: >16 m height variation across one
    // chunk) report every chunk-Y their isosurface passes through, not just
    // the center sample. Corner samples are shared with the neighboring
    // columns, so adjacent spans overlap at shared corners and the cliff
    // wall between columns of different surface height is always inside one
    // of the two spans. center_y preserves the old single-point sample for
    // ordering (drain center-out) and collision selection.
    using ColumnSurfaceSpan = World::ActivationResidencyIndex::SurfaceSpan;
    // The policy span remains the procedural five-point span, even after edits;
    // changing that policy would change residency and the simulation hash.
    ColumnSurfaceSpan compute_column_surface_span(int chunk_x, int chunk_z) const;
    ColumnSurfaceSpan column_surface_span_from_heights(int chunk_x,
                                                       int chunk_z,
                                                       const std::array<float, 5>& heights) const;
    // Crease-relief worlds only: the same span over a 5 x 5 lattice that contains
    // the five-point samples (row-major, x fastest), so it never reports less.
    ColumnSurfaceSpan column_surface_span_from_lattice(
        int chunk_x,
        int chunk_z,
        const std::array<float, kCreaseSpanLattice * kCreaseSpanLattice>& heights) const;
    ColumnSurfaceSpan column_surface_span(int chunk_x, int chunk_z);
    void publish_generated_column_span(const ::Luminumbra::Chunk& chunk);
    void propagate_column_water_mesh_invalidations();
    WaterColumnMeshWork m_water_column_mesh_work;
    struct WaterMeshBorder {
        // Zero records capture of a usable source before its first invalidation.
        int resolution = 0;
        // Exact level/depth bits for at most 4*32-4 perimeter cells. Render-only;
        // retaining the last usable border also detects loss to a dry stack.
        std::array<u64, 124> cells{};
        // Index in `cells` of a perimeter cell.
        std::size_t slot(int x, int z) const;
        bool operator==(const WaterMeshBorder&) const = default;
    };
    static WaterMeshBorder capture_water_mesh_border(const Chunk& source);
    // Owner-thread cache, including const presentation capture. One entry per
    // resident column observed with a usable source; erased on loss or reset.
    mutable std::unordered_map<u64, WaterMeshBorder> m_water_mesh_borders;
    // Worldgen seed borders of columns presented before they own a simulation grid.
    std::unordered_map<u64, WaterMeshBorder> m_generated_water_borders;
    World::ActivationResidencyIndex m_activation_index;
    bool m_activation_plan_valid = false;
    int m_activation_plan_radius = -1;
    std::vector<IVec3> m_activation_plan_camera_chunks;
    std::size_t m_activation_plan_surface_columns = 0;
    int m_last_eviction_radius = -1;

    // --- Helper Functions ---
    // Returns true if it actually ran the activation pass (false if it was elided because the
    // wanted residency set is provably unchanged).  implementation note (streaming-residual).
    bool update_chunk_activation(const std::vector<Vec3>& anchors,
                                 PhysicsSystem* physics_system,
                                 bool restorations_only);
    // Signature updated to use shared_ptr
    struct MeshingWorkItem {
        std::shared_ptr<::Luminumbra::Chunk> chunk;
        int lod_level = 0;
        bool terrain_mesh_required = true;
        // Near-field hole-fill work rides the High job lane (see
        // MAX_HIGH_PRIORITY_MESHING_JOBS_PER_DISPATCH in the.cpp).
        bool high_priority = false;
        u8 transition_faces = 0;
        // Owner-thread diagnostic membership in the latest candidate scan.
        bool current_candidate = true;
    };
    struct MeshingDispatchResult {
        std::size_t admitted = 0;
        std::size_t consumed = 0;
        std::size_t submitted_candidates = 0;
    };
    // At most one scheduler prefix (4 * MAX_CHUNKS_TO_PROCESS_PER_FRAME). Only
    // descriptors are retained: mutable chunk buffers are copied at admission.
    std::vector<MeshingWorkItem> m_deferred_meshing;
    std::size_t m_deferred_meshing_cursor = 0;
    std::int64_t m_deferred_meshing_due_tick = -1;
    bool deferred_meshing_pending() const;
    MeshingDispatchResult dispatch_deferred_meshing();
    // Returns consumed and admitted counts, including current-candidate admissions.
    MeshingDispatchResult dispatch_meshing_jobs(std::span<const MeshingWorkItem> chunks_to_mesh,
                                                std::int64_t due_tick);
    void process_completed_meshing_jobs(bool force);
    bool meshing_jobs_active() const;
    //  promotion lane (see StreamingState). dispatch_promotion_jobs
    // runs stage A (sim-truth generation into staging);
    // process_completed_promotion_jobs publishes staged sim truth on the main
    // thread and dispatches stage B. promotion_pipeline_pending covers the
    // whole pipeline (jobs in flight OR unpublished results OR stage B not yet
    // dispatched) for the scheduling gates that today read meshing activity.
    std::size_t dispatch_promotion_jobs(const std::vector<MeshingWorkItem>& chunks_to_promote,
                                        std::int64_t due_tick);
    void process_completed_promotion_jobs(bool force);
    // MAIN-THREAD generation publication — flips completed
    // (pending_generation_ready) batch chunks Loading→Idle and clears the
    // batch bookkeeping + outstanding flag. Called from
    // wait_for_generation_jobs (barrier / mutate-site paths) and the
    // update-start observation (client path); becomes an activate_due
    // responsibility at the barrier swap.
    //  5b: `force` distinguishes the two publication regimes. force
    // = true (the explicit drains: wait_for_*, boot, hash, mutate sites)
    // publishes any drained batch regardless of due tick — legal only at
    // deterministic full-drain points. force = false (the per-frame client
    // hooks + dispatch heads) publishes a batch only once it is BOTH drained
    // AND due (due_tick -1 = client batch = due when drained), so on the
    // server the per-tick schedule belongs exclusively to activate_due.
    void publish_completed_generation_jobs(bool force);
    bool publish_front_generation_batch(bool force);
    bool publish_front_meshing_batch(bool force);
    bool promotion_jobs_active() const;
    bool promotion_pipeline_pending() const;
    //   (+5a-2): publication-keyed "a batch is outstanding" —
    // the lane FIFOs are appended at dispatch and popped at the main-thread
    // publish, so these are pure functions of main-thread events (unlike the
    // wall-clock *_jobs_active counter reads, which stay raw inside the
    // wait/publish machinery only).
    bool meshing_batch_outstanding() const;
    bool generation_batch_outstanding() const;
    // Raw counter read (machinery only): any generation batch's jobs in flight.
    bool generation_jobs_active() const;
    // Simulation-availability predicate for LOD0 consumers. Collision geometry
    // is built from the heightmap, while eligibility is keyed to publication of
    // the corresponding LOD0 render mesh. Keeping the predicate centralized
    // makes activation queue ownership explicit and tick-keyed.
    static bool sim_available_lod0(const ::Luminumbra::Chunk& chunk);
    void wait_for_generation_jobs();
    void wait_for_meshing_jobs();
    void reinitialize_noise(const TerrainGenParams* params = nullptr,
                            std::optional<int> seed = std::nullopt);

    // Scalar and SIMD paths share CombineShapedHeightSample's float operation
    // order. Only their noise reads differ (GenSingle2D, GenUniformGrid2D or
    // GenPositionArray2D); equivalence tests compare their exact float bits.
    struct ShapedHeightSample {
        float base_noise = 0.0f;        // detail FBM (at warped coords when shaping)
        float pre_island_height = 0.0f; // combined height before the island mask
        float island_noise = 0.0f;
        float island_mask = 1.0f;
        float final_height = 0.0f;     // after all carving and optional hydro
        float pre_carve_height = 0.0f; // final surface before the river carve
        bool island_applied = false;
    };
    ShapedHeightSample ComputeShapedHeightSample(float world_x, float world_z) const;
    float ComputeShapedHeight(float world_x, float world_z) const;
    float CoarseHeightFromShaped(float world_x,
                                 float world_z,
                                 int sample_step,
                                 const ShapedHeightSample& shaped) const;
    WorldGenLayerSample SampleWorldGenLayersFromHeight(const Vec3& world_pos,
                                                       const ShapedHeightSample& height) const;
    struct SamplingCache;
    struct ChunkSdfScratch {
        std::vector<float> cave_noise;
        std::vector<float> spaghetti_noise;
        std::vector<float> worley_noise;
    };
    void populate_chunk_sdf(
        ::Luminumbra::Chunk& chunk,
        std::span<const float> shaped_heights,
        const std::array<bool, (CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Z + 1)>& column_has_break,
        bool any_surface_break,
        float max_terrain_h,
        SamplingCache& cache,
        ChunkSdfScratch& scratch,
        bool stamp_structures = true,
        bool write_heightmap = true) const;
    bool scan_column_surface_breaks(
        i32 base_x,
        i32 base_z,
        std::array<bool, (CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Z + 1)>& column_has_break,
        SamplingCache& cache) const;
    struct ShapingNoiseSample {
        float continentalness = 0.0f;
        float erosion = 0.0f;
        float peaks_valleys = 0.0f;
        float base_noise = 0.0f;
        float island_noise = 0.0f;
    };
    // Shared float operation order for scalar, grid, position-array and material
    // sampling. Historical shaping is reserved for revision-1 consumers and the
    // erosion substrate; it deliberately omits relief, cliffs, lakes and rims.
    ShapedHeightSample CombineShapedHeightSample(float world_x,
                                                 float world_z,
                                                 const ShapingNoiseSample& noise,
                                                 bool complete_shaping,
                                                 SamplingCache* cache = nullptr) const;
    // The erosion substrate instantiates ApplyHydro=false, so the bake cannot
    // recurse. Keep the offset before the output store to permit in-place use.
    template<bool ApplyHydro>
    void ComputeShapedHeightsAtPositionsImpl(const float* xs,
                                             const float* zs,
                                             std::size_t count,
                                             float* out,
                                             bool complete_shaping,
                                             bool lakes = true) const;

    // SIMD-batched shaped heights for a chunk-aligned
    // (size_x * size_z) column grid whose origin is the integer world position
    // (base_x, base_z). Writes size_x*size_z final heights into out (row-major,
    // x fastest) that are BYTE-IDENTICAL to calling ComputeShapedHeight at each
    // column - every noise channel is evaluated through FastNoise's SIMD batch
    // entry points (GenUniformGrid2D for the unwarped continentalness/erosion/
    // warp channels; GenPositionArray2D for the warp-displaced base detail and
    // peaks channels), which produce the same float bits as the per-point
    // GenSingle2D scalar helper on this build (proven by the batch-vs-scalar
    // parity gtest, which now also exercises the SIMD path). The slow per-column
    // GenSingle2D loop cost ~26 us/column; the batched path is ~2 us/column.
    void ComputeShapedHeightGrid(int base_x, int base_z, int size_x, int size_z, float* out) const;

    // Hydraulic relief adds a cached, deterministic offset to the final surface.
    // The bake intentionally uses the historical incomplete analytic substrate
    // with hydro disabled, preserving terrain in saved worlds (issue #453).
    ShapedHeightSample
    ComputeShapedHeightSampleImpl(float world_x, float world_z, bool apply_hydro, bool lakes) const;
    float
    SampleHydroOffsetMeters(float world_x, float world_z, SamplingCache* cache = nullptr) const;

    // the five normalized climate dimensions consumed by the biome
    // lookup. continentalness/erosion/peaks_valleys REUSE the +3/+4/+5 shaping
    // control noises (sampled at the unwarped column, exactly as
    // ComputeShapedHeightSample reads them) so terrain and biomes agree;
    // temperature/humidity are the new +8/+9 climate noises. Only meaningful
    // when m_biomes_enabled.
    World::BiomeClimate ComputeClimateSample(float world_x, float world_z) const;

    // river influence [0, 1] from the +10 noise folded into PV space,
    // ramped across the valleys band. 0 outside the band / rivers disabled.
    // Shared by ComputeShapedHeightSample (carve) and RiverInfluenceAt (gate).
    float RiverInfluenceFromNoise(float world_x, float world_z) const;
    // carve depth at one column for a given river
    // influence [0, 1] (pure; 0 outside the band). Factored out so the coarse
    // anti-aliased sampler can re-evaluate the carve over a footprint stencil.
    float RiverCarveAmount(float final_height, float influence) const;
    // Lowers a carved river bed onto flat treads; identity when river terraces are off or the
    // influence is under river_terrace_min_influence. Pure. Called by the shared height helper
    // and by the coarse sampler so near, far and batched ground agree.
    float RiverTerracedBed(float carved_height, float influence) const;
    // Crown relief for one column (metres, never negative). Zero without sampling noise when
    // crowns are off or the column is below crown_start. Pure.
    float CrownHeight(float world_x, float world_z, float peaks_valleys, float erosion_01) const;
    // Water depth over a river bed, from the ground before its carve.
    float RiverDepth(float pre_carve_height, float influence) const;
    // Lakes that the finished ground holds (LakeField). Null when lakes are disabled.
    std::unique_ptr<World::LakeField> make_lake_field(const World::LakeField* warm = nullptr) const;
    std::optional<World::LakeField::Column>
    LakeColumnAt(float world_x, float world_z, SamplingCache* cache = nullptr) const;
    // The last step of every height path: hydraulic relief, then the lake basin.
    float FinishSurfaceHeight(float world_x,
                              float world_z,
                              float height,
                              bool lakes,
                              SamplingCache* cache = nullptr) const;
    //  terrace the height into cliff benches inside cliff-zones (smooth
    // mask, seed +12). Pure; returns `height` unchanged when cliffs disabled or
    // outside a cliff zone. Shared by the scalar + batched paths (byte-identical).
    float CliffTerracedHeight(float world_x, float world_z, float height) const;
    // Signed metres added to the shaped height by the crease relief (ridge
    // belts up, gorges down). Exactly 0 when both amplitudes are 0. Shared by
    // the scalar, batched and grid paths.
    float CreaseHeightOffset(float world_x, float world_z, float continentalness) const;
    // 2D rim depression (metres to LOWER the surface) from the nearest
    // surface-break feature, so dolines DIP the heightfield even on the
    // SDF-ignoring coarse/far path. Pure fn of (world_x, world_z, seed); returns 0
    // when surface_breaks disabled. Folded into all three height paths
    // (ComputeShapedHeightSampleImpl, ComputeShapedHeightGrid, GetTerrainHeightAtCoarse)
    // so near/far/coarse stay byte-identical.
    float
    SurfaceBreakRimDepression(float world_x, float world_z, SamplingCache* cache = nullptr) const;
    // the ONE shared surface-break sampler. Returns the per-column effective
    // cap (18 outside any feature, lowered toward entrance_min_cap inside a
    // cave-mouth/doline where the interior-proximity probe shows the cave noise is
    // already carved) and the analytic sinkhole carve (>=0) at world_pos. All four
    // CPU cave call sites route through this so the float-op sequence is
    // byte-identical across paths and chunk seams (absolute world coords only).
    // Returns {kCaveSurfaceCapDepth, 0} when surface_breaks_enabled is false (the
    // disabled path stays byte-identical to the pre-A3 implementation).
    struct SurfaceBreakSample {
        float effective_cap;
        float carve;
        bool inside_footprint = false;
    };
    float
    AnalyticOpeningAt(const Vec3& world_pos, float surface_height, bool& inside_footprint) const;
    SurfaceBreakSample sample_surface_breaks(const Vec3& world_pos,
                                             float surface_h,
                                             SamplingCache* cache = nullptr) const;
    // Monotone piecewise-linear spline over sorted [input, output] control
    // points: endpoint-clamped, plain lerp between neighbors, `fallback` when
    // the point list is empty.
    static float EvaluateShapingSpline(const std::vector<std::array<float, 2>>& points,
                                       float input,
                                       float fallback);

    int m_update_tick_counter = 0;
    bool m_first_update = true;

    // --- Dependencies ---
    struct WaterSeedSamplerTag {};
    SHIELD_WorldSystem(const SHIELD_WorldSystem& source, WaterSeedSamplerTag);

    JobSystem* m_job_system;
    TerrainGenParams m_params;
    mutable std::mutex m_chosen_start_mutex;
    mutable std::mutex m_chosen_start_compute_mutex; // one searcher at a time
    mutable std::uint64_t m_chosen_start_generation =
        0; // counts resets, under m_chosen_start_mutex
    mutable std::shared_ptr<const World::StartChoice> m_chosen_start;
    int m_seed;
    std::shared_ptr<const World::LandmarkVolumes> m_landmarks;

    // Noise states for procedural generation
    FastNoise::SmartNode<FastNoise::Generator> m_terrain_generator;
    FastNoise::SmartNode<FastNoise::Generator> m_cave_generator;
    FastNoise::SmartNode<FastNoise::Generator> m_spaghetti_generator; // noise-router tunnels
    FastNoise::SmartNode<FastNoise::Generator> m_worley_generator;    // Worley cheese caverns
    FastNoise::SmartNode<FastNoise::Generator> m_island_mask_generator;
    // Shaping control noises (always built; seed
    // offsets +3/+4/+5 for continentalness/erosion/peaks, the single warp
    // simplex is sampled with seeds +6 and +7 for the X/Z warp channels).
    FastNoise::SmartNode<FastNoise::Generator> m_continentalness_generator;
    FastNoise::SmartNode<FastNoise::Generator> m_erosion_generator;
    FastNoise::SmartNode<FastNoise::Generator> m_peaks_generator;
    FastNoise::SmartNode<FastNoise::Generator> m_warp_generator;
    //  climate noises (seed registry: +8 temperature, +9 humidity).
    // Only built when biomes are enabled; legacy worlds never construct them.
    FastNoise::SmartNode<FastNoise::Generator> m_temperature_generator;
    FastNoise::SmartNode<FastNoise::Generator> m_humidity_generator;
    //  river noise (seed registry: +10). Only built when rivers enabled.
    FastNoise::SmartNode<FastNoise::Generator> m_river_generator;

    // Biome table adopted from the preset snapshot on (re)init; direct callers
    // without a snapshot load m_params.biome_table_path. Empty/disabled otherwise.
    World::BiomeTable m_biome_table;
    bool m_biomes_enabled = false;

    // Structure pools adopted from the snapshot, or loaded from
    // m_params.structures_data_dir for direct callers; the combined
    // content hash is stamped into m_params.structures_content_hash so the far
    // cache key tracks template changes. Public accessors expose the deterministic
    // placement query so callers (and gates) can locate sites.
    std::vector<World::StructureTemplatePool> m_structure_pools;
    bool m_structures_enabled = false;

    WaterSystem* m_water_system;

    // Baked relief offsets of one region: the cropped interior (row-major,
    // kHydroRegionCells^2). A pure function of region, seed and params, so nothing is
    // saved and an evicted region is baked again bit for bit. Unused without hydro.
    // Water seed samplers share the cache of the world they were taken from; a reset
    // gives the world a new one.
    using HydroCache = World::RegionCache<std::vector<float>>;
    std::shared_ptr<HydroCache> m_hydro_cache =
        std::make_shared<HydroCache>(kServerHydroCacheRegions);
    std::unique_ptr<const World::LakeField> m_lake_field;
    // Hydro PREFETCH (re-enable erosion without the on-demand bake hitch): regions
    // currently queued for a background bake, so PrefetchHydroRegions doesn't
    // re-dispatch the same region every tick before its job lands.
    // mutable: PrefetchHydroRegions is const ( — the far-LOD scheduler holds a
    // const SHIELD_WorldSystem* and warms far regions ahead of the bake). It only
    // touches the deterministic, recompute-on-load hydro caches (already mutable),
    // so const-correctness is preserved (no world_hash-affecting state changes).
    // Kind (0 relief region, 1 lake cell) and its coordinates.
    using HydroPrefetchKey = std::tuple<int, std::int64_t, std::int64_t>;
    mutable std::set<HydroPrefetchKey> m_hydro_prefetch_inflight;
    mutable std::mutex m_hydro_prefetch_mutex;
    // One prefetch batch owns all queued/running hydro callbacks. Serializing
    // admission and fences keeps handle storage O(1); workers use the other mutex.
    mutable std::mutex m_hydro_prefetch_dispatch_mutex;
    mutable JobHandle m_hydro_prefetch_handle;
    mutable std::condition_variable m_hydro_prefetch_finished;
    // Ground that far-land planning asked for, under m_hydro_prefetch_mutex. Each runner is
    // one job that bakes one key and then queues itself again behind other work, so terrain
    // near the player waits for one bake at most.
    struct GroundBakeRunner;
    mutable std::deque<HydroPrefetchKey> m_ground_bakes;
    mutable std::set<HydroPrefetchKey> m_ground_bakes_open; // queued or running
    mutable std::size_t m_ground_bake_runners = 0;
    mutable bool m_ground_bake_failed = false;
    std::unique_ptr<FarDensityJobs> m_far_density_jobs;
    mutable std::function<void()> m_ground_bake_hook;
    template<typename Visit>
    void visit_missing_ground(const GroundArea& area, Visit&& visit) const;
    // Workers the far land may use, 0 without a running job system.
    std::size_t far_land_workers() const;
    // How many of them may bake for the far land, 0 when none will.
    std::size_t ground_bake_workers() const;
    bool queue_ground_bakes(const GroundArea& area, bool urgent) const;
    void run_ground_bake(std::shared_ptr<GroundBakeRunner> runner) const;
    void bake_ground(const HydroPrefetchKey& key) const;
    std::vector<float> bake_hydro_region(std::int64_t rx, std::int64_t rz) const;
    // Owner-thread reset/teardown drains queued bakes before taking the epoch
    // exclusively or releasing this world. Never wait while holding the epoch.
    void wait_for_hydro_prefetch_jobs() const;
    // Drops the bakes that have not started, like the wait. True while others still run.
    bool hydro_prefetch_jobs_stopping() const;
    void drop_waiting_ground_bakes() const; // needs m_hydro_prefetch_mutex
    // Every lane of streaming jobs in the order in which they feed each other.
    struct StreamingLane {
        bool (*busy)(const SHIELD_WorldSystem& world);
        void (*settle)(SHIELD_WorldSystem& world); // waits, then publishes
    };
    static std::span<const StreamingLane> streaming_lanes();
    void observe_settled_streaming();

public:
    // Bake the hydraulic-erosion regions covering a disc around (cx,cz) AHEAD of
    // demand, on background jobs, so when chunk-gen samples the height the region
    // is already warm in the cache (no main-thread / gen-critical-path bake stall —
    // the cause of the laggy-while-flying with hydro on). No-op when hydro is off.
    // const: only mutates the deterministic recompute-on-load hydro caches (mutable),
    // so the far-LOD scheduler (which holds a const SHIELD_WorldSystem*) can warm far
    // regions ahead of BuildPristineFarLodTile.
    void PrefetchHydroRegions(float cx, float cz, float radius_m) const;

    // Has the workers sample these tiles ahead of their captures, first one first,
    // instead of the tiles planned before.
    void PlanFarDensity(std::span<const std::shared_ptr<FarDensityBlock>> blocks) const;
    FarDensityJobs& far_density_jobs() const {
        return *m_far_density_jobs;
    }

    // Asks the workers for relief and lakes under the area that nobody has worked out yet.
    // Never waits. False when the queue is full: ask again later.
    bool QueueGroundBakes(const GroundArea& area) const;
    enum class GroundState {
        Ready,   // sampling the area bakes nothing
        Baking,  // the workers are on it: come back later
        Unaided, // no worker will bake it: sampling bakes on the calling thread
    };
    // Never waits. Puts what is missing at the front of the queue.
    GroundState GroundStateOf(const GroundArea& area) const;

    // The baked relief kept in memory, 16 KiB per region of 512 m. A server keeps 32 MiB. A
    // client also plans the far land, which reads about 5,400 regions each time, and keeps
    // up to 128 MiB so that a refresh does not bake them all again.
    static constexpr std::size_t kHydroRegionBytes = 64 * 64 * sizeof(float);
    static constexpr std::size_t kServerHydroCacheRegions = 2048;
    static constexpr std::size_t kClientHydroCacheRegions = 8192;
    // Before play: starts empty relief and lake caches sized for the same area.
    void set_hydro_cache_regions(std::size_t regions);
    std::size_t hydro_cache_regions() const {
        return m_hydro_cache->capacity();
    }
    World::RegionCache<std::vector<float>>::Stats hydro_cache_stats() const {
        return m_hydro_cache->stats();
    }
    World::LakeField::CacheStats lake_cache_stats() const {
        return m_lake_field ? m_lake_field->cache_stats() : World::LakeField::CacheStats{};
    }
    // Tests only: returns once every queued bake has finished.
    void wait_for_ground_bakes_for_testing() const {
        wait_for_hydro_prefetch_jobs();
    }
    // Tests only, before any request: runs on the worker before each far-land bake.
    void set_ground_bake_hook_for_testing(std::function<void()> hook) {
        m_ground_bake_hook = std::move(hook);
    }
};

} // namespace Luminumbra::Systems
