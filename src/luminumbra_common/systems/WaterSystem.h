#pragma once
#include "../../../include/luminumbra/core/Types.h"
#include "../core/JobSystem.h"
#include "../core/WaterAttribution.h"
#include "entt/entity/registry.hpp"
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Luminumbra {
class Chunk;
struct HighWaterSeedInputs;
} // namespace Luminumbra
namespace Luminumbra::world {
class ActiveRegionLedger;
struct RegionSchedule;
struct RegionWork;
} // namespace Luminumbra::world
namespace Luminumbra::Systems {
class SHIELD_WorldSystem;
}
namespace Luminumbra::Systems {
class WeatherSystem;
} // namespace Luminumbra::Systems
namespace Luminumbra::Components {
struct TransformComponent;
}

namespace Luminumbra::Systems {

namespace RegionalWater {
struct Plan;
}

namespace WaterScheduling {

// Integer-only scheduler input. Activity is derived from persisted water edge flux, and chunk ids
// are unique. Keeping the selection kernel independent of Chunk makes its cadence contract directly
// testable without constructing a streaming world.
struct Candidate {
    ChunkID id;
    std::uint64_t activity;
};

struct Selection {
    std::vector<ChunkID> chunk_ids;
    std::size_t next_cursor = 0;
};

// Select at most window_chunks candidates. Half the budget may favour non-zero activity; the
// remainder is filled by the persisted round-robin cursor so calm chunks cannot starve. Priority
// is totally ordered by (activity descending, chunk id ascending).
Selection SelectPriorityWindow(std::vector<Candidate> candidates,
                               std::size_t window_chunks,
                               std::size_t cursor);

} // namespace WaterScheduling

namespace WaterKernels {

// Refuse leaves both integer authority and runtime mirrors unchanged. Saturate retains the
// legacy solver's depth clamps, saturation sinks and receiver-limited seam transfers.
enum class OverflowPolicy {
    Refuse,
    Saturate
};
struct InteriorInputs {
    bool finite_hydrology = true;
    std::int32_t rain_mm = 0;
    std::int32_t evap_mm = 0;
    const WeatherSystem* weather_rain = nullptr;
    std::int32_t weather_scale_mm = 0;
};
struct Result {
    bool applied = false;
    bool saturated = false;
    bool water_mesh_invalidated = false; // The step reached the water remesh interval.
    bool mesh_cadence_due = false;       // Interior depth changed by more than 1 mm.
    std::int64_t source_mm = 0;
    std::int64_t sink_mm = 0;
    std::int64_t depth_before = 0;
    std::int64_t depth_after = 0;
    int wet_pairs = 0;
    std::size_t cells_visited = 0; // Interior cells or seam pairs committed by this call.
};

// Grids are bounded to 32x32 cells. Invalid shapes refuse before indexing; Refuse also
// requires complete momentum storage and nonnegative depths. Accounting is per call.
Result StepInterior(Chunk& chunk,
                    SHIELD_WorldSystem& shield,
                    const InteriorInputs& inputs,
                    OverflowPolicy policy = OverflowPolicy::Refuse);
// Exclusive transaction copy only. On refusal discard the copy. The owner handles
// cadence, dirty notices and publication after all interiors have finished.
Result StepStagedInterior(Chunk& grid, SHIELD_WorldSystem& shield, const InteriorInputs& inputs);
// Equal resolution is required. Refuse validates that owner is the neighbor's immediate
// -X or -Z chunk; Saturate retains the legacy caller's topology selection.
Result StepSharedFace(Chunk& owner,
                      Chunk& neighbor,
                      bool is_x,
                      OverflowPolicy policy = OverflowPolicy::Refuse);
// Advances the coalesced remesh cadence after a committed depth change above 1 mm.
// Returns true when the interval is reached and the water mesh was invalidated.
bool AdvanceWaterMeshCadence(Chunk& chunk) noexcept;

// Owner-thread activity origin, separate from each kernel's conservation totals.
// Capture after preparation and before mutation. Storage is reused, bounded to 32x32
// depths. Repeated Capture is idempotent for the same target/shape; Reset starts a
// new tick. Invalid shapes, mismatched targets, negative sources, overflowing Refuse
// injections and calls after Finalize refuse without changing the chunk.
class ActivityBaseline {
public:
    void Reset() noexcept;
    bool Capture(const Chunk& chunk);
    Result Inject(Chunk& chunk,
                  std::size_t cell,
                  std::int32_t millimetres,
                  OverflowPolicy policy = OverflowPolicy::Refuse);
    Result StepInterior(Chunk& chunk,
                        SHIELD_WorldSystem& shield,
                        const InteriorInputs& inputs,
                        OverflowPolicy policy = OverflowPolicy::Refuse);
    // Final depth includes every source, interior and face mutation. Calm time advances
    // only for interior/source targets; changed seam-only endpoints are still woken.
    Result Finalize(Chunk& chunk, bool advance_calm);
    [[nodiscard]] std::size_t cells_captured() const noexcept {
        return m_depth.size();
    }

private:
    bool Matches(const Chunk& chunk) const noexcept;
    std::vector<std::int32_t> m_depth;
    ChunkID m_id = 0;
    int m_resolution = 0;
    int m_calm_ticks = 0;
    bool m_sleeping = false;
    bool m_finalized = false;
};

} // namespace WaterKernels

// Adaptive water grid resolution levels
enum class WaterDetailLevel {
    Off = 0,    // No simulation
    Low = 4,    // 4x4 grid (16 cells)
    Medium = 8, // 8x8 grid (64 cells) - current default
    High = 16,  // 16x16 grid (256 cells)
    Ultra = 32  // 32x32 grid (1024 cells)
};

/**

 * @brief Manages the dynamic simulation of water flow and volume.

 * Operates on a 2.5D grid mapped across active chunks with adaptive resolution.

 */

class WaterSystem {
public:
    WaterSystem(JobSystem* job_system, SHIELD_WorldSystem* shield_system);

    /**

     * @brief The main simulation update, called once per game tick (30Hz).

     * @param registry The main ECS registry.

     * @param active_chunks Participating admitted chunks, or loaded chunks in legacy mode.
     * @param deterministic_authority Order admission and resize independently of residency.

     */

    void update(entt::registry& registry,
                const std::unordered_map<ChunkID, std::shared_ptr<Chunk>>& active_chunks,
                bool deterministic_authority = false);

    // Initializes an exclusively owned generated chunk without stepping water or changing
    // scheduler state. Optional terrain contains exactly one height per simulation cell.
    // Incomplete terrain falls back to world generation. Generation workers must hold
    // the world's sampling scope, as for other world-generation queries.
    void InitializeGeneratedWater(Chunk& chunk, std::span<const float> terrain = {}) const;

    // Owner-thread meshing work set: one id per changed chunk until publication or
    // loss of residency/eligibility. Never hashed or persisted. Retaining ids lets
    // water-only scheduler passes visit changed chunks rather than all residents.
    // Storage is bounded by pending residents plus distinct changes since the last pass.
    [[nodiscard]] const std::unordered_set<ChunkID>& mesh_invalidations() const;
    void retain_mesh_invalidation(ChunkID id);
    void acknowledge_mesh_invalidation(ChunkID id);

    // Explicit owner-thread execution; the caller supplies only participating residents.
    // Disabled by default. Streaming updates bind queries only while enabled; fixed-tick
    // session integration is separate. Refusal preserves every published output.
    void SetRegionalScheduling(bool enabled) {
        m_regional_scheduling = enabled;
    }
    // True when regional scheduling owns water. The per-chunk update path, which is the only
    // reader of a staged water-seed payload, then returns before it initializes any chunk.
    [[nodiscard]] bool regional_scheduling() const {
        return m_regional_scheduling;
    }
    // Adoption starts a new execution timeline; repeated ticks still refuse within it.
    void ResetRegionalTimeline();
    struct RegionalWork {
        std::uint64_t global_windows = 0, border_windows = 0, allocated_windows = 0;
        std::uint64_t preparation_cells = 0, water_cells = 0, total_cells = 0;
        std::int64_t source_mm = 0, sink_mm = 0;
        // Physical volume in mm * quarter-square-metres, integral at every resolution.
        std::int64_t volume_before_qmm = 0, volume_after_qmm = 0;
        std::int64_t preparation_volume_qmm = 0, source_volume_qmm = 0, sink_volume_qmm = 0;
        std::size_t residents_visited = 0, participants_visited = 0;
        std::vector<ChunkID> visits;
        bool operator==(const RegionalWork&) const = default;
    };
    [[nodiscard]] const RegionalWork& regional_work() const {
        return m_regional_work;
    }
    // Actual worker visits in the last published step. Scheduling diagnostics stay
    // separate from deterministic work, save records and hashes.
    [[nodiscard]] std::size_t regional_worker_cells() const {
        return m_regional_worker_cells;
    }
    // Explicit simulation admission; session integration is separate. The supplied
    // schedule is authoritative; planning filters it to admitted due owners. Admission uses
    // at most RegionalWater::kMaxSimulationColumns candidates from
    // RegionalWater::kMaxSimulationAnchors anchors and
    // RegionalWater::kMaxSimulationSources explicit sources and generated crests combined;
    // only funded columns may read committed payloads or generate terrain.
    // Parking pressure defers the whole call without publishing accounting.
    void UpdateRegionalFromSimulation(entt::registry& registry,
                                      std::span<const Vec3> anchors,
                                      world::ActiveRegionLedger& ledger,
                                      const world::RegionSchedule& schedule,
                                      std::vector<world::RegionWork>& completed,
                                      std::uint64_t cell_budget = 4096);
    void UpdateRegional(entt::registry& registry,
                        std::span<const std::shared_ptr<Chunk>> resident,
                        world::ActiveRegionLedger& ledger,
                        const world::RegionSchedule& schedule,
                        std::vector<world::RegionWork>& completed,
                        std::uint64_t cell_budget = 4096);

    /**
     * @brief Sets the ECS entity whose TransformComponent drives camera-relative water LOD.
     * @param camera_entity The active camera entity, or entt::null to clear it.
     */
    void set_camera_entity(EntityID camera_entity);

    // --- Public Queries ---

    /**

     * @brief Gets the interpolated water surface height at a specific world position.

     * @return The absolute world-space Y coordinate of the water surface.

     */

    f32 get_water_level_at(float world_x, float world_z) const;

    /**

     * @brief Gets the interpolated 2D flow velocity of water at a specific world position.

     * @return A Vec2 representing the horizontal flow vector.

     */

    Vec2 get_water_flow_at(float world_x, float world_z) const;

    /**

     * @brief Applies a displacement to the water simulation (e.g., from an explosion or object
     falling).

     * @param world_pos The center of the displacement.

     * @param volume The amount of water to displace (can be negative to create a hole).

     */

    void apply_displacement(const Vec3& world_pos, f32 volume);

    // TERRAFORM the water bed: adjust water_bed_mm by delta_mm (dig<0 / dam>0) for
    // cells within radius_m of world_pos + wake them; the fixed-point solver then drains/pools for
    // free. Returns cells touched, including saturated beds. An explicit owner map is
    // borrowed for this call only; omission uses the most recent update's map.
    int EditTerrainBed(const Vec3& world_pos,
                       std::int32_t delta_mm,
                       float radius_m,
                       const std::unordered_map<ChunkID, std::shared_ptr<Chunk>>* chunks = nullptr);

    //  FINITE HYDROLOGY: configure the conserved-water cycle. finite=true removes the perpetual
    // river source (water becomes finite/drainable); rain_mm_per_tick adds uniform rainfall (the
    // caller scales it by weather precipitation); evap_mm_per_tick recedes above-sea standing
    // water. All integer
    // -> deterministic. Default (true,0,0) conserves finite water; explicit false retains river
    // replenishment.
    void SetHydrology(bool finite, std::int32_t rain_mm_per_tick, std::int32_t evap_mm_per_tick) {
        m_finite_hydrology = finite;
        m_rain_mm_per_tick = rain_mm_per_tick;
        m_evap_mm_per_tick = evap_mm_per_tick;
    }

    //  ==: WEATHER-DRIVEN rain. When a WeatherSystem
    // is wired (the session owner gates this on sim.hydrology_weather; null = OFF,
    // byte-identical), each cell's rain becomes int(PrecipitationAt(cell)*scale+0.5)
    // INTEGER-QUANTIZED AT THE BOUNDARY (the only float->int crossing), then the
    // existing mm solver. The weather state read is the one updated earlier THIS
    // tick (the weather core runs before water in TickSimulation): a fixed 0-tick
    // phase, deterministic — the same documented convention scent uses for wind.
    void SetWeatherRain(const WeatherSystem* weather, std::int32_t scale_mm) {
        m_weather_rain = weather;
        m_weather_rain_scale_mm = scale_mm;
    }

    // water-source diagnostics (see the members): sources seen / mm injected this session.
    [[nodiscard]] std::int64_t debug_sources_seen() const {
        return m_debug_sources_seen;
    }
    [[nodiscard]] std::int64_t debug_source_injected_mm() const {
        return m_debug_source_injected_mm;
    }

    //  ( T.1): the WATER EPOCH — incremented by every terraform bed
    // edit that touched cells. Render-side consumers (the waterfall site cache)
    // fold it into their keys so a dammed river triggers ONE bounded re-survey
    // instead of per-frame re-detection. Deterministic (driven by sim edits).
    [[nodiscard]] std::uint64_t water_epoch() const {
        return m_water_epoch;
    }

    //  boot-settle mode. The per-tick init/sim caps exist to bound LIVE-play frame
    // cost; during the server BOOT water settle they make the fixed point unreachable:
    // init drains at MAX_WATER_INITS_PER_TICK=6 while the calm check exits early
    // (fresh-seeded chunks read asleep), and the cell-budget rotating window (64 chunks at Medium)
    // advances each awake chunk's ticks_below_threshold only once per rotation — with ~2900
    // awake chunks that is one sleep-counter step per ~45 ticks, x120 needed, >> any sane
    // settle cap (measured: the loaded heavy-oracle session exits its 400-cap with ALL 5433
    // water chunks still awake). Boot mode lifts BOTH caps (init ALL pending in order,
    // sim ALL awake chunks) so settle converges; loading-phase wall time is the only cost.
    // Set ONLY around the Boot settle loop — live-play behaviour is byte-identical.
    void SetBootSettleMode(bool on) {
        m_boot_settle_mode = on;
    }

    // Owner thread, immediately after the last fresh boot initialization pass.
    // Only generated springs with no other forcing use the shorter settle budget.
    [[nodiscard]] bool HasPerpetualBootRiver(const entt::registry& registry) const;

    // Owner-thread boot continuation immediately after update of this same chunk map.
    // Registry/residency must stay fixed until return.
    // Refusal changes nothing. Wall-clock timings retain only work actually executed.
    bool
    TryContinueSleepingBootPasses(entt::registry& registry,
                                  const std::unordered_map<ChunkID, std::shared_ptr<Chunk>>& chunks,
                                  std::uint64_t skipped);

    // gated High-resolution water (sim.water_high_res). The session owner calls
    // this ONCE at construction, BEFORE the first update() — never mid-run: the hashed
    // mm grids are sized by it, the seam pass hard-gates on one uniform resolution, and
    // the cell-budget window re-derives from it (4096/64 = 64 chunks at Medium 8x8;
    // 4096/256 = 16 chunks at High 16x16). Explicit Medium keeps every baseline
    // byte-identical. Values that do not divide the chunk evenly are rejected (the
    // seam pass needs cell-for-cell alignment), keeping the current resolution.
    void SetSimResolution(int cells_per_side);
    [[nodiscard]] int sim_resolution() const {
        return m_sim_resolution;
    }

    // Legacy boot-time save-migration pass; regional scheduling defers all resizing
    // to funded preparation. Resize every loaded legacy water chunk to the session
    // resolution in one call, bypassing MAX_WATER_RESIZES_PER_TICK (that cap bounds
    // LIVE frame cost; a loaded world whose saved resolution mismatches the session
    // flag would otherwise converge at 1 chunk/tick while the seam pass — which
    // hard-gates on equal resolution — walls off water at every mixed seam). Call at
    // world load, after chunk adoption and before the first live tick. Deterministic:
    // each chunk's resample (ResizeSimulationGrid's integer-bilinear mm path) is a
    // pure function of that chunk's loaded state + worldgen + the target resolution,
    // so the result is order-independent. Returns the number of chunks resized.
    std::size_t
    MigrateChunksToSimResolution(const std::unordered_map<ChunkID, std::shared_ptr<Chunk>>& chunks);

    //  loaded-boot water pause: a session booted FROM A SAVE must not advance
    // water during Boot at all — the restored state (depths, sleep flags, counters) IS
    // the authoritative mid-flow state, and the water network flows perpetually (wet/dry
    // boundary cells limit-cycle and wake propagation re-wakes their neighbours —
    // measured: awake GROWS past 2500 of 5433 even after 3000 full-set settle
    // iterations), so any boot-side stepping advances the loaded session past the
    // original's saved state and the water sub-hash can never round-trip. Paused,
    // update is a no-op; live ticks resume from the exact loaded state.
    void SetBootPaused(bool on) {
        m_boot_paused = on;
    }

    // (water-kernel perf) Per-sub-phase wall timing (ms) from the latest update() —
    // RUNTIME TELEMETRY ONLY (never hashed, never persisted), the DbgStreamTimings
    // pattern from SHIELD_WorldSystem. Localizes where the per-tick water budget goes.
    struct DbgWaterTimings {
        double init = 0.0; // adaptive-resize scan/apply + first-time grid seeding
        // Finer init subzones are populated only inside opt-in frame attribution.
        double selection = 0.0;
        double seed_inputs = 0.0;
        double initialization = 0.0;
        double sim = 0.0;         // per-chunk fixed-point kernel (StepChunkWaterFixed)
        double seam = 0.0;        // cross-chunk owner-edge shared-flux pass
        double bookkeeping = 0.0; // sources, wake/sleep scans, window selection, mass telemetry
    };
    [[nodiscard]] const DbgWaterTimings& dbg_water_timings() const {
        return m_dbg_water;
    }
    // Latest-update work counters, never hashed or persisted.
    [[nodiscard]] const WaterAttribution::Frame& dbg_seed_attribution() const {
        return m_seed_attribution;
    }

    // The sim-window cursor is EVOLUTION-RELEVANT state whenever more chunks are awake than the
    // derived window. At Medium it retains the historical flat rotation byte-for-byte. At High it
    // drives the fair-share portion of the deterministic activity-priority budget. It stays in
    // sorted CHUNK-INDEX space and is persisted as world_info.json waterSimCursor, so a loaded
    // session resumes the same selection sequence from the same water state. Nonzero cursors
    // participate in the authoritative world hash and the water checkpoint.
    [[nodiscard]] std::size_t GetSimWindowCursor() const {
        return m_water_sim_cursor;
    }
    void SetSimWindowCursor(std::size_t cursor) {
        m_water_sim_cursor = cursor;
    }

    // Discard derived selection data after replacing a world snapshot.
    void ResetActivityCache() {
        m_water_activity_cache.clear();
    }

    // Diagnostic: candidates visited during the latest grid preparation pass.
    [[nodiscard]] std::size_t grid_candidates_visited_last_update() const {
        return m_grid_candidates_visited_last_update;
    }

    // --- Adaptive Water Grid System ---

    /**
     * @brief Calculate the required water detail level for a chunk
     * @param chunk The chunk to evaluate
     * @param camera_distance Distance from camera to chunk center
     * @param has_player_interaction Whether the chunk has recent player interaction
     * @return The required water detail level
     */
    WaterDetailLevel
    CalculateRequiredDetail(const Chunk& chunk, float camera_distance, bool has_player_interaction);

    /**
     * @brief Resize a chunk's water simulation grid
     * @param chunk The chunk to resize
     * @param new_level The new detail level
     */
    // False leaves the chunk unchanged; incomplete grids remain ineligible for
    // simulation, seams and external water edits until valid state is supplied.
    bool ResizeSimulationGrid(Chunk& chunk, WaterDetailLevel new_level);

private:
    void ExecuteRegionalPlan(const RegionalWater::Plan& plan,
                             std::span<const std::shared_ptr<Chunk>> participants,
                             world::ActiveRegionLedger& ledger,
                             std::uint64_t tick,
                             std::vector<world::RegionWork>& completed,
                             std::size_t source_count);
    // (water performance contract) The float render-mirror sim (dispatch_simulation_jobs /
    // simulate_chunk_water + its WaterChunkSnapshot/Output/Neighbors structs) was DEAD CODE — zero
    // callers; the live path is the integer  StepChunkWaterFixed. Removed.
    Vec3 get_camera_position(entt::registry& registry) const;
    void inject_water_sources(entt::registry& registry, bool deterministic_authority);
    WaterKernels::ActivityBaseline& activity_for(Chunk& chunk);

    std::vector<std::shared_ptr<HighWaterSeedInputs>>
    prepare_high_water_seed_inputs(std::span<Chunk* const> to_init);
    void initialize_water_chunks(std::span<Chunk* const> to_init, bool deterministic_authority);
    void seed_chunk_water(Chunk* chunk,
                          std::span<const float> terrain,
                          const HighWaterSeedInputs* inputs) const;

    bool m_regional_scheduling = false;
    std::optional<std::uint64_t> m_last_regional_tick;
    RegionalWork m_regional_work;
    std::size_t m_regional_worker_cells = 0;
    JobSystem* m_job_system;
    SHIELD_WorldSystem* m_shield_system;

    // Holds a read-only pointer to the main chunk map from SHIELD_WorldSystem.

    // This is updated each frame in the `update` call.

    const std::unordered_map<ChunkID, std::shared_ptr<Chunk>>* m_active_chunks = nullptr;

    //  finite-hydrology config (set via SetHydrology; integer -> deterministic).
    bool m_finite_hydrology = true;
    std::int32_t m_rain_mm_per_tick = 0;
    std::int32_t m_evap_mm_per_tick = 0;
    // weather-driven rain (null = OFF; see SetWeatherRain).
    const WeatherSystem* m_weather_rain = nullptr;
    std::int32_t m_weather_rain_scale_mm = 0;
    // water-source diagnostics (never hashed): source entities seen by the injection loop
    // + total mm actually injected. Localizes "the spring did nothing" between
    // the entity/view/chunk-lookup half and the mm-write half.
    std::int64_t m_debug_sources_seen = 0;
    std::int64_t m_debug_source_injected_mm = 0;
    std::uint64_t m_water_epoch = 0; //  (see water_epoch())
    std::unordered_set<ChunkID> m_mesh_invalidations;
    struct ActivityTarget {
        Chunk* chunk = nullptr;
        WaterKernels::ActivityBaseline baseline;
    };
    // Reused high-water storage for distinct source/solver participants only, never
    // more than the supplied active map. Each baseline holds at most 1,024 depths.
    std::vector<ActivityTarget> m_activity_targets;
    std::unordered_map<ChunkID, std::size_t> m_activity_indices;
    std::size_t m_activity_count = 0;

    // boot-settle mode (see SetBootSettleMode). Lifts the init/sim caps during Boot.
    bool m_boot_settle_mode = false;
    // The single uniform hashed sim resolution (cells per chunk side). Default High
    // (16x16, 1 m cells) — see SetSimResolution; set once pre-world via sim.water_high_res.
    // At uniform resolution, live solver steps share the 4096-cell budget
    // (16 High chunks, 64 Medium chunks).
    // High first-time seeding costs about 4x per chunk, amortized at six chunks per live tick;
    // live migration resizes one chunk per tick. Steady-state solver time is a few percent higher
    // (see docs/known-limitations.md). Boot settle seeds/simulates the full backlog and world
    // load migrates all mismatched grids in one pass; the live caps do not bound those paths
    // or resident-chunk scans and activity scoring in the rest of the update.
    int m_sim_resolution = static_cast<int>(WaterDetailLevel::High);
    // loaded-boot water pause (see SetBootPaused). update is a no-op while set.
    bool m_boot_paused = false;

    // Deterministic per-tick water-sim budget cursor. Medium uses the historical flat rotating
    // window. Higher resolutions reserve a fair-share slice selected by this cursor while the
    // remaining budget favours chunks with persisted non-zero integer edge flux. This keeps an
    // active flow front advancing every wall tick without starving calm chunks.
    //  mass-conservation telemetry: last tick's total source/sink (mm) and whether the
    // integer mass invariant held (Σdepth change == Σsource − Σsink). Render/debug only — not
    // hashed.
public:
    [[nodiscard]] std::int64_t dbg_last_source_mm() const {
        return m_dbg_last_source_mm;
    }
    [[nodiscard]] std::int64_t dbg_last_sink_mm() const {
        return m_dbg_last_sink_mm;
    }
    [[nodiscard]] bool dbg_mass_ok() const {
        return m_dbg_mass_ok;
    }
    //  cross-chunk CONTINUITY proof — last tick's count of chunk-seam cell-pairs with
    // water depth>0 on BOTH sides (a river/lake spanning a chunk border). >0 proves cross-chunk
    // flux works.
    [[nodiscard]] int dbg_seam_wet_pairs() const {
        return m_dbg_seam_wet_pairs;
    }
    //  per-tick sim-load telemetry (never hashed, never persisted): chunks that were
    // awake/eligible before the rotating window was applied, and cells actually simulated
    // by the window this tick (chunks-in-window x cells-per-chunk at the uniform resolution).
    [[nodiscard]] std::size_t dbg_awake_water_chunks() const {
        return m_dbg_awake_water_chunks;
    }
    [[nodiscard]] std::size_t dbg_cells_simmed() const {
        return m_dbg_cells_simmed;
    }
    // Work performed by the latest update, including zero for empty/paused updates.
    // Separate from the legacy debug counter, whose early-return behavior is preserved.
    [[nodiscard]] std::size_t cells_stepped_last_update() const {
        return m_cells_stepped_last_update;
    }

private:
    std::int64_t m_dbg_last_source_mm = 0;
    std::int64_t m_dbg_last_sink_mm = 0;
    bool m_dbg_mass_ok = true;
    int m_dbg_seam_wet_pairs = 0;
    std::size_t m_dbg_awake_water_chunks = 0; // see dbg_awake_water_chunks()
    std::size_t m_dbg_cells_simmed = 0;       // see dbg_cells_simmed()
    std::size_t m_cells_stepped_last_update = 0;
    std::size_t m_grid_candidates_visited_last_update = 0;
    DbgWaterTimings m_dbg_water; // sub-phase telemetry (see dbg_water_timings())
    WaterAttribution::Frame m_seed_attribution{};

    std::size_t m_water_sim_cursor = 0;
    // Derived acceleration structure only: entries are reconstructed from persisted integer water
    // arrays on first use and refreshed after every selected simulation pass. Point lookups never
    // contribute container iteration order to scheduling.
    std::unordered_map<ChunkID, std::uint64_t> m_water_activity_cache;
    //  implementation note: rotating cursor for the per-tick water-grid RESIZE budget (see
    // MAX_WATER_RESIZES_PER_TICK). Same deterministic-window amortization as m_water_sim_cursor.
    std::size_t m_water_resize_cursor = 0;
    EntityID m_camera_entity = entt::null;
};

} // namespace Luminumbra::Systems
