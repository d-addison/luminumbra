#define GLM_ENABLE_EXPERIMENTAL

#include "WaterSystem.h"
#include "../components/CoreComponents.h"
#include "../core/JobSystem.h"
#include "../core/Log.h"
#include "../core/WaterAttribution.h"
#include "../core/WaterComponents.h"
#include "../core/WaterSeedInputs.h"
#include "../world/ActiveRegionLedger.h"
#include "../world/Chunk.h"
#include "SHIELD_WorldSystem.h"
#include "WeatherSystem.h" // Weather-driven per-cell rain.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono> // (water-kernel perf) sub-phase wall timers — telemetry only, never hashed
#include <cmath>
#include <exception>
#include <glm/gtx/compatibility.hpp>
#include <limits>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <thread>
#include <utility>

namespace Luminumbra::Systems {

constexpr int WATER_MESH_DIRTY_TICK_INTERVAL =
    15; // responsive water mesh (render-only, not
        // hashed) so a filling river updates its surface ~0.5s
        // instead of 2s — visible flowing water, not stale mesh.
//  implementation note (streaming-burst amortization): cap how many chunks first-time-initialize
// their water sim grid per tick. Each init samples WaterLevelAt + GetTerrainHeightAt for every
// cell (resolution^2), so a moving camera that streams in many water chunks at once initialized
// ALL of them in one tick -> a 300ms+ spike (research: time-slice the streaming integration). The
// deferred chunks keep has_water_sim=false and init over the next ticks, draining the backlog. The
// cap is a DETERMINISTIC count (same active-chunk iteration order on host==peer), and each chunk's
// init result is order-independent (pure worldgen samples), so run==replay / host==peer hold.
constexpr int MAX_WATER_INITS_PER_TICK = 6;
//  implementation note: cap how much active water is SIMULATED per tick. The sim dispatches
// the woken chunks to workers then m_job_system->waits on completion (+ snapshot/integrate
// copies), all O(chunks_to_sim); moving into water-heavy terrain woke hundreds at once -> ~450ms
// main-thread block. Medium retains the deterministic ROTATING window byte-for-byte. Higher
// resolutions spend most of the same cell budget on chunks carrying active integer edge flux and
// reserve the rest for cursor-driven rotation, so active flow fronts advance every wall tick while
// every awake chunk remains starvation-free. Deterministic selection is guarded by the
// WaterDeterminism live-water gate.
//  the budget is expressed in CELLS, not chunks, because per-tick sim cost scales with
// cell count (the kernel is O(resolution^2) per chunk). At the uniform Medium resolution every
// chunk is 64 cells, so 4096 cells == the historical 64-chunk window EXACTLY — the derived
// window length, cursor evolution and hash trajectory are unchanged. A future higher uniform
// resolution automatically shrinks the chunk window to keep per-tick cell work constant; the
// activity-priority split compensates cadence without changing per-sim-pass physics.
constexpr std::size_t MAX_WATER_CELLS_PER_TICK = 4096;
//  implementation note: cap how many water chunks RESIZE their sim grid per tick. Each resize
//  re-samples
// GetTerrainHeightAt per cell (~30us, up to 1024 at Ultra), so a burst of LOD-boundary crossings
// while moving spiked the adaptive loop to ~180ms. Same deterministic rotating-window amortization
// (sorted by chunk id) as the init/sim caps — bounded per-tick cost, every chunk still reaches its
// target res over a few ticks. Guarded by the WaterDeterminism live-water gate.
constexpr std::size_t MAX_WATER_RESIZES_PER_TICK = 1;

// ---: fixed-point virtual-pipes (Mei) flowing-water solver ----------------------------
// Integer-only so host==peer is BIT-exact (the water-state hash FNV-1a's the raw int32 bits). Depth
// and flux are in MILLIMETRES (per unit cell area -> flux and depth share mm units). The whole
// hashed path is integer: no float/libm/RNG/wall-clock. Mass is exact (one shared int32 flux
// subtracted from one cell, added to its neighbour).
// Integer-grid policy: arithmetic widens to int64 before operating. Beds saturate to [INT32_MIN,
// INT32_MAX], depths to [0, INT32_MAX], and evolved flux to [-2000000000, 2000000000]. Load
// saturates wider JSON integers to int32 and refuses noninteger cells; loaded int32 bits
// round-trip unchanged. Migration and every depth edit normalize negative depths before applying
// deltas. Sources count accepted depth plus normalization; internal transfer saturation counts
// as a sink, while seams limit transfer to receiver capacity. Surface = int64(bed) + depth stays
// wide and is not an int32 grid; the float render mirrors regenerate from it.
constexpr std::int64_t MM_PER_M = 1000;
constexpr std::int32_t MIN_FLOW_MM =
    2; // sub-2mm surface diffs produce no flux (kills limit-cycle jitter)
constexpr std::int64_t K_ACCEL =
    256; // gain: q += (K_ACCEL*dSurf_mm) >> FLOW_SHIFT  (dSurf 1m -> +62mm)
constexpr int FLOW_SHIFT = 12;
constexpr std::int64_t
    FRICTION_NUM = 200,
    FRICTION_SHIFT = 8; // q = (q*200)>>8 ~ 0.78 (strong damping -> stable, modest steady flow)

// --- resolution scaling of the per-edge flow constants (derived, not tuned) -----------------
// MIN_FLOW_MM and K_ACCEL above are CALIBRATED AT MEDIUM (8x8 -> cell size L = 2 m). Depth and
// flux are stored PER CELL AREA (mm of depth over one cell), so every depth-per-area input —
// rain, evaporation, the river discharge, the sub-mm film cull — is resolution-invariant by
// construction: 1 mm of depth is 1 mm of depth over whatever area the cell covers, and the
// symmetric apply (A -= q; B += q) moves q mm between two EQUAL-AREA cells, i.e. the same
// physical volume at any resolution. Only the per-EDGE dynamics see the cell size:
//
//  K_ACCEL — the pipe gain k = K_ACCEL / 2^FLOW_SHIFT sets the discrete surface celerity.
//    Linearizing the update (q += k*dSurf; depth -= div q) gives depth_tt = k*lap(depth) on
//    the CELL lattice: a disturbance propagates ~sqrt(k) cells/tick = sqrt(k)*L metres/tick.
//    Halving L halves the physical propagation speed unless k scales by (L_medium/L)^2, i.e.
//    k ∝ res^2. The Mei virtual-pipes view agrees: the volume-flux gain is g*A_pipe/L_pipe
//    per unit dSurf; with the pipe cross-section ∝ cell width and the pipe length = L, the
//    DEPTH-flux gain (volume gain / cell area) goes as 1/L^2. The same scaling preserves the
//    slope-driven steady discharge: q_ss = k*f/(1-f)*dSurf with dSurf across one cell ∝
//    slope*L, so the volume flux per metre of front, q_ss*L, goes as k*L^2 — invariant
//    exactly when k ∝ 1/L^2. High (1 m cells): 4x Medium's K_ACCEL for overlapping
//    water columns. This derivation REQUIRES dSurf = slope*L.
//  FREE FALL — when the lower surface is at or below the upper bed, the columns do not
//    overlap: dSurf is a finite drop at a rim, not slope*L. Applying the smooth-slope gain
//    here gives q*L ∝ dSurf/L, doubling High's discharge per metre of rim. Instead use
//    k ∝ 1/L for these edges, so q*L is invariant for the same drop and carried momentum
//    scales the same way. Medium retains its calibrated gain; High uses 2x, not 4x.
//    This changes neither the donor's available-depth limit nor symmetric mass transfer.
//    Once the lower surface submerges the upper bed, the overlapping-column law resumes.
//  FRICTION — a per-TICK multiplicative damping (q *= 200/256 each tick) discretizing
//    dq/dt = -gamma*q in TIME only; the tick length does not change with resolution, so the
//    factor is resolution-INDEPENDENT and stays as calibrated.
//  MIN_FLOW_MM — the anti-jitter cutoff thresholds dSurf, a surface-height DIFFERENCE across
//    ONE CELL: the physical slope it suppresses is MIN_FLOW_MM / L. Left at 2 mm it would cut
//    off a 2x steeper gradient at 1 m cells — proportionally more flow killed near
//    equilibrium (lumpier pools, stalled spreading; measured as the seam_wet drop in the
//    water-smoke workload). Scaling ∝ L (2 mm at 2 m -> 1 mm at 1 m) suppresses the same
//    physical slope and the same limit-cycle amplitude in depth units.
//  Stability — the scaled gain at High is k = 1024/4096 = 1/4; the symplectic-Euler pipe
//    lattice is stable for k <= 1/2 (2D 5-point operator, spectral bound k*8 <= 4, undamped)
//    and the 0.78 friction factor adds margin. int64 headroom: |K_ACCEL_scaled*dSurf| stays
//    orders of magnitude under 2^63 and the existing +-2e9 flux clamp still fits int32.
//
// Cadence is deliberately NOT compensated in these constants. The scheduler handles the smaller
// High window by prioritizing chunks with active persisted integer flux; inflating k here would
// change the physics per simulated step instead of the schedule and break the invariance above.
constexpr int FLOW_CALIBRATION_RES = static_cast<int>(WaterDetailLevel::Medium); // 8 -> 2 m
constexpr std::int64_t KAccelForResolution(int res) {
    const std::int64_t r = res;
    const std::int64_t m = FLOW_CALIBRATION_RES;
    return (K_ACCEL * r * r) / (m * m); // k ∝ 1/L^2 == res^2 (exact at every legal res)
}
constexpr std::int64_t KAccelForEdge(int res,
                                     std::int64_t surface_a,
                                     std::int32_t bed_a,
                                     std::int64_t surface_b,
                                     std::int32_t bed_b) {
    const bool free_fall = (surface_a > surface_b && surface_b <= bed_a) ||
                           (surface_b > surface_a && surface_a <= bed_b);
    return free_fall ? (K_ACCEL * res) / FLOW_CALIBRATION_RES : KAccelForResolution(res);
}
constexpr std::int32_t MinFlowForResolution(int res) {
    const auto scaled = static_cast<std::int32_t>(
        (static_cast<std::int64_t>(MIN_FLOW_MM) * FLOW_CALIBRATION_RES) / res); // ∝ L == 1/res
    return scaled > 1 ? scaled : 1; // integer mm domain: never below the 1 mm quantum
}
// The Medium default must be BYTE-IDENTICAL to the historical constants, and High carries the
// derived x4 / x1/2 exactly.
static_assert(KAccelForResolution(static_cast<int>(WaterDetailLevel::Medium)) == K_ACCEL);
static_assert(MinFlowForResolution(static_cast<int>(WaterDetailLevel::Medium)) == MIN_FLOW_MM);
static_assert(KAccelForResolution(static_cast<int>(WaterDetailLevel::High)) == 4 * K_ACCEL);
static_assert(MinFlowForResolution(static_cast<int>(WaterDetailLevel::High)) == 1);
constexpr std::int32_t RIVER_DISCHARGE_MM = 24; // mm/tick injected at a river-channel source cell
constexpr float RIVER_SOURCE_THRESHOLD = 0.45f; // RiverInfluenceAt >= this => source cell
constexpr std::int32_t EVAP_MM = 1; // cull <1mm films on non-source cells (deterministic)

//  the HASHED water-sim grid runs at ONE FIXED resolution for ALL simulated chunks,
// a DETERMINISTIC function of worldgen only (NOT camera distance). This is required for (a)
// host==peer — a camera-driven resolution made the hashed mm state differ per peer — and (b)
// cross-chunk flux, which needs neighbour chunks' boundary cells to align cell-for-cell.
// Chunks are 16 m across, so Medium (8x8) is 2 m cells and High (16x16 -> 1 m cells)
// resolves a river channel. Visual mesh LOD, if wanted, stays a separate  concern.
// The resolution lives in m_sim_resolution (default High); explicit sim.water_high_res=false
// selects Medium at construction via SetSimResolution — never mid-run.
// At uniform resolution, live solver steps are bounded by the 4096-cell budget:
// 16 chunks at High, 64 at Medium.
// High first-time grid seeding costs about 4x per chunk, amortized at six chunks per live tick;
// live grid migration resizes one chunk per tick. Steady-state solver time is a few percent higher
// (see docs/known-limitations.md). These caps do not bound resident-chunk scans or activity
// scoring; boot settle seeds and simulates the full backlog, and world load migrates all mismatched
// grids in one pass. Cross-chunk flux REQUIRES a uniform resolution (boundary cells must align). A
// mixed-resolution variant would require explicit seam resampling.

// Per-tick rotating sim-window length in CHUNKS, derived from the cell budget at the single
// uniform sim resolution. Medium (8x8 = 64 cells/chunk) -> 4096/64 = 64 chunks, identical to the
// historical fixed 64-chunk window, so the persisted waterSimCursor semantics and the hashed
// trajectory are untouched; only a resolution change re-derives it (High: 4096/256 = 16 chunks).
// Derived at runtime from m_sim_resolution in update() — with explicit Medium the
// values (64 cells/chunk, 64-chunk window) and arithmetic are identical to the old
// constexpr pair, so the explicit Medium trajectory is byte-identical.

namespace {

std::int32_t ClampWaterBed(std::int64_t value) {
    return static_cast<std::int32_t>(std::clamp<std::int64_t>(
        value, std::numeric_limits<std::int32_t>::min(), std::numeric_limits<std::int32_t>::max()));
}

std::int32_t ClampWaterDepth(std::int64_t value) {
    return static_cast<std::int32_t>(
        std::clamp<std::int64_t>(value, 0, std::numeric_limits<std::int32_t>::max()));
}

// Quantization boundary only: preserve the caller's rounding, bound before conversion.
// NaN contributes zero; infinities saturate like finite out-of-range inputs.
std::int32_t QuantizedWaterMm(double value) {
    if (std::isnan(value))
        return 0;
    return static_cast<std::int32_t>(
        std::clamp(value,
                   static_cast<double>(std::numeric_limits<std::int32_t>::min()),
                   static_cast<double>(std::numeric_limits<std::int32_t>::max())));
}

std::int64_t AddWaterDepth(std::int32_t& depth, std::int64_t amount) {
    const std::int64_t before = depth;
    depth = ClampWaterDepth(static_cast<std::int64_t>(ClampWaterDepth(before)) + amount);
    return static_cast<std::int64_t>(depth) - before;
}

// Explicit floor division gives the historical arithmetic-right-shift result on every compiler.
// Pipe acceleration/friction magnitudes stay below 2^45 at all saved resolutions (<= 32).
std::int64_t WaterFloorShift(std::int64_t value, int shift) {
    const std::int64_t divisor = std::int64_t{1} << shift;
    return value >= 0 ? value / divisor : -((-value + divisor - 1) / divisor);
}

// Saved grids are at most 32 by 32. Check before any size multiplication
// or bed/depth indexing, including grids whose migration was refused.
bool HasCompleteIntegerWaterGrid(const Chunk& chunk, int resolution) {
    if (resolution <= 1 || resolution > 32 || 32 % resolution != 0 ||
        !chunk.has_water_sim.load(std::memory_order_relaxed))
        return false;
    const auto cells = static_cast<std::size_t>(resolution) * static_cast<std::size_t>(resolution);
    return chunk.water_bed_mm.size() == cells && chunk.water_depth_mm.size() == cells;
}

constexpr std::size_t DeriveSimWindowChunks(std::size_t cells_per_chunk) {
    return std::max<std::size_t>(std::size_t{1}, MAX_WATER_CELLS_PER_TICK / cells_per_chunk);
}

std::uint64_t WaterActivityScore(const Chunk& chunk) {
    std::uint64_t activity = 0;
    const int resolution = chunk.current_water_resolution.load(std::memory_order_relaxed);
    if (!HasCompleteIntegerWaterGrid(chunk, resolution) ||
        chunk.water_edge_flux.size() !=
            2u * static_cast<std::size_t>(resolution) * static_cast<std::size_t>(resolution)) {
        return activity;
    }

    auto magnitude = [](std::int64_t value) {
        return static_cast<std::uint64_t>(value < 0 ? -value : value);
    };
    auto score_edge = [&](std::size_t from, std::size_t to, std::size_t edge) {
        const std::int64_t flux = chunk.water_edge_flux[edge];
        // Ignore a dry terrain slope with no moving water. A wet surface gradient is potential
        // flow (including a just-dug pit whose old flux is still zero); non-zero flux remains
        // active while momentum is settling.
        if (chunk.water_depth_mm[from] == 0 && chunk.water_depth_mm[to] == 0 && flux == 0) {
            return;
        }
        const std::int64_t from_surface =
            static_cast<std::int64_t>(chunk.water_bed_mm[from]) + chunk.water_depth_mm[from];
        const std::int64_t to_surface =
            static_cast<std::int64_t>(chunk.water_bed_mm[to]) + chunk.water_depth_mm[to];
        activity = std::max(activity, magnitude(from_surface - to_surface));
        activity = std::max(activity, magnitude(flux));
    };
    for (int z = 0; z < resolution; ++z) {
        for (int x = 0; x < resolution; ++x) {
            const std::size_t cell = static_cast<std::size_t>(z * resolution + x);
            if (x + 1 < resolution) {
                score_edge(cell, cell + 1, 2 * cell);
            }
            if (z + 1 < resolution) {
                score_edge(cell, cell + static_cast<std::size_t>(resolution), 2 * cell + 1);
            }
        }
    }
    return activity;
}

int GetWaterResolution(const Chunk& chunk) {
    return chunk.current_water_resolution.load(std::memory_order_relaxed);
}

size_t GetWaterCellCount(int resolution) {
    return static_cast<size_t>(resolution) * static_cast<size_t>(resolution);
}

bool HasCompleteWaterGrid(const Chunk& chunk, int resolution) {
    if (!HasCompleteIntegerWaterGrid(chunk, resolution)) {
        return false;
    }

    const size_t cell_count = GetWaterCellCount(resolution);
    return chunk.water_level_data.size() >= cell_count &&
           chunk.water_flow_data.size() >= cell_count &&
           chunk.water_sim_terrain_height.size() >= cell_count;
}

int FloorDiv(int value, int divisor) {
    int quotient = value / divisor;
    int remainder = value % divisor;
    if (remainder != 0 && ((remainder < 0) != (divisor < 0))) {
        --quotient;
    }
    return quotient;
}

int PositiveMod(int value, int divisor) {
    int result = value % divisor;
    return result < 0 ? result + divisor : result;
}

// While a worker steps one chunk of the parallel interior pass, the kernel's dirty marks are
// only counted here. The marks feed shared, order-sensitive queues (distant-world change
// notices and the water-change queue), so update() replays them in chunk-id order after the join.
struct DeferredWaterMarkCounts {
    int total = 0;
    int geometry = 0;
};

DeferredWaterMarkCounts*& DeferredWaterMarks() {
    thread_local DeferredWaterMarkCounts* marks = nullptr;
    return marks;
}

void MarkRuntimeWaterMutation(Chunk& chunk,
                              bool make_authoritative = false,
                              bool geometry_changed = true) {
    if (DeferredWaterMarks() != nullptr && !make_authoritative) {
        ++DeferredWaterMarks()->total;
        if (geometry_changed)
            ++DeferredWaterMarks()->geometry;
        return;
    }
    if (make_authoritative || chunk.has_water_authority())
        chunk.mark_water_data_dirty();
    else
        chunk.mark_dirty_for_save();
    chunk.mark_water_state_dirty(geometry_changed);
}

// Sleep flags and calm counters are saved with durable water. Admitted bookkeeping
// claims water ownership; legacy bookkeeping preserves regenerable water.
void MarkWaterBookkeeping(Chunk& chunk, bool make_authoritative = false) {
    if (make_authoritative || chunk.needs_authority()) {
        MarkRuntimeWaterMutation(chunk, make_authoritative, false);
    }
}

void InvalidateWaterMesh(Chunk& chunk, std::unordered_set<ChunkID>& mesh_invalidations) {
    chunk.water_mesh_generated.store(false);
    chunk.water_mesh_dirty_ticks = 0;
    mesh_invalidations.insert(chunk.get_id());
    ++chunk.water_mesh_invalidation_version;
}

enum class InteriorMode {
    Immediate,
    DeferActivity,
    Staged
};

// Integer virtual-pipes step for one chunk (internal edges only). Injects
// deterministic river sources, runs flux -> K outflow-clamp -> symmetric apply on
// the int32 depth/bed/edge_flux, applies the sea/edge sink + evaporation, and regenerates the float
// water_level_data mirror for the mesher. Accumulates per-tick source/sink mm into out_src/out_sink
// for the mass-conservation invariant. Everything that feeds the hash is integer + row-major
// fixed order -> bit-exact host==peer / run==replay.
// (water-kernel perf) out_depth_before/out_depth_after: in-kernel mass accumulators replacing
// the two whole-window Σdepth passes update() used to run around the kernel loop. Per chunk they
// accumulate Σ(depth at kernel entry) — the depth_before snapshot — and Σ(depth at kernel exit),
// read in the final per-cell pass where both arrays are already hot. These feed ONLY the
// debug_water_mass_ok bookkeeping (never hashed, never persisted), and integer addition is
// associative/commutative, so the totals are bit-exact regardless of summation order. The
// cross-chunk seam pass that runs between the kernels and the old post-pass is a symmetric
// transfer WITHIN the sim window (A -= q; B += q), so it nets to zero in Σdepth — the
// kernel-exit total equals the old post-seam total exactly. A chunk that early-returns here
// contributed equally to both of the old sums (delta zero), and contributes zero to both
// accumulators — the compared difference is identical.
void StepChunkWaterFixed(Chunk& c,
                         SHIELD_WorldSystem& shield,
                         std::int64_t& out_src,
                         std::int64_t& out_sink,
                         std::int64_t& out_depth_before,
                         std::int64_t& out_depth_after,
                         bool finite_hydrology,
                         std::int32_t rain_mm,
                         std::int32_t evap_mm,
                         const WeatherSystem* weather_rain,
                         std::int32_t weather_scale_mm,
                         WaterKernels::Result& result,
                         WaterKernels::OverflowPolicy policy,
                         InteriorMode mode) {
    const int res = GetWaterResolution(c);
    if (!HasCompleteIntegerWaterGrid(c, res))
        return;
    const int n = res * res;
    // Bed/depth are authoritative. Flux may be absent in adopted grids; restore
    // the historical zero-momentum initialization, bounded to 2 * 32 * 32 entries.
    if (c.water_edge_flux.size() != 2 * static_cast<std::size_t>(n)) {
        c.water_edge_flux.assign(2 * static_cast<std::size_t>(n), 0);
        MarkRuntimeWaterMutation(c, false, false);
    }

    // A regional transaction already owns a disposable copy. Keep the same refusal checks
    // without copying it again or swapping worker-local capacity into a published grid.
    const bool refuse = policy == WaterKernels::OverflowPolicy::Refuse;
    const bool staged = mode == InteriorMode::Staged;
    const bool use_scratch = refuse && !staged;
    thread_local std::vector<std::int32_t> checked_depth, checked_flux, checked_sources;
    if (use_scratch) {
        checked_sources.clear();
        checked_depth = c.water_depth_mm;
        checked_flux = c.water_edge_flux;
        if (!finite_hydrology && c.water_src_mm.size() == static_cast<std::size_t>(n)) {
            checked_sources = c.water_src_mm;
        }
    }
    auto& depth = use_scratch ? checked_depth : c.water_depth_mm;
    const auto& bed = c.water_bed_mm;
    auto& flux = use_scratch ? checked_flux : c.water_edge_flux;
    auto& sources = use_scratch ? checked_sources : c.water_src_mm;
    bool saturated = false;
    auto add_source = [&](std::int32_t& cell, std::int64_t amount) {
        const auto accepted = AddWaterDepth(cell, amount);
        saturated = saturated || accepted != amount;
        out_src += accepted;
    };
    const IVec3 cc = c.get_coords();
    const float cw_x = static_cast<float>(CHUNK_SIZE_X) / static_cast<float>(res);
    const float cw_z = static_cast<float>(CHUNK_SIZE_Z) / static_cast<float>(res);
    const std::int32_t sea_mm = 0; // SEA_LEVEL == 0
    auto IDX = [res](int x, int z) {
        return static_cast<std::size_t>(z * res + x);
    };

    // Each thread runs one chunk at a time and overwrites its bounded scratch on reuse.
    thread_local std::vector<std::int32_t> tl_depth_before;
    tl_depth_before.assign(depth.begin(), depth.end()); // for the activity delta + remesh signal
    const std::vector<std::int32_t>& depth_before = tl_depth_before;
    // Durable change is judged on the final state against kernel entry; tentative edge flux that
    // the outflow clamp returns to its entry value leaves the chunk clean.
    thread_local std::array<std::int32_t, 2 * 32 * 32> tl_flux_entry{};
    if (!staged) {
        std::copy(flux.begin(), flux.end(), tl_flux_entry.begin());
    }
    for (auto& d : depth)
        add_source(d, 0);

    // --- : SOURCES (deterministic, pure function of position) ---
    //  FINITE HYDROLOGY: when finite_hydrology is on, water is a CONSERVED quantity — there is
    // NO perpetual river source. Bodies are fed by RAIN and emptied by drainage/evaporation, so a
    // basin you drain stays drained and depressions fill when it rains (real-life cycle). The
    // classic behaviour (perpetual river springs) is the finite_hydrology==false default.
    if (!finite_hydrology) {
        // (Step 2) The river source is a PURE function of cell position, so cache it once instead
        // of re-running the per-cell noise (RiverInfluenceAt) every tick. The size-guard rebuilds
        // the mask lazily on first sim / after a resize / for persistence-loaded chunks (which skip
        // the init loop) — same cell-centre formula, same threshold/discharge, same row order, so
        // the consumed result is BYTE-IDENTICAL to the per-tick computation (run==replay /
        // host==peer).
        if (static_cast<int>(sources.size()) != n) {
            sources.assign(static_cast<std::size_t>(n), 0);
            for (int z = 0; z < res; ++z)
                for (int x = 0; x < res; ++x) {
                    const float wx = static_cast<float>(cc.x * CHUNK_SIZE_X) +
                                     (static_cast<float>(x) + 0.5f) * cw_x;
                    const float wz = static_cast<float>(cc.z * CHUNK_SIZE_Z) +
                                     (static_cast<float>(z) + 0.5f) * cw_z;
                    if (shield.RiverInfluenceAt(wx, wz) >= RIVER_SOURCE_THRESHOLD) {
                        sources[IDX(x, z)] = RIVER_DISCHARGE_MM;
                    }
                }
        }
        for (std::size_t i = 0; i < static_cast<std::size_t>(n); ++i) {
            add_source(depth[i], std::max<std::int32_t>(0, sources[i]));
        }
    }
    // RAIN: deterministic uniform input (mm/tick; the caller scales it by the weather
    // precipitation). It lands on every column; the flux below carries it to the low spots, so
    // rainfall pools into puddles -> ponds -> lakes and runs off slopes toward the sea.
    if (rain_mm > 0) {
        for (std::size_t i = 0; i < static_cast<std::size_t>(n); ++i)
            add_source(depth[i], rain_mm);
    }
    //  ==: WEATHER-DRIVEN per-cell rain. Precipitation is
    // sampled at the cell CENTRE and integer-quantized AT THE BOUNDARY (the only
    // float->int crossing; row-order iteration -> deterministic), then joins the mm
    // domain like the uniform rain above. weather_rain == null (the default) touches
    // nothing — byte-identical to pre-. The weather state is the one the weather
    // core produced earlier THIS tick (fixed 0-tick phase, the scent/wind convention).
    if (weather_rain != nullptr && weather_scale_mm > 0) {
        for (int z = 0; z < res; ++z) {
            for (int x = 0; x < res; ++x) {
                const float wx =
                    static_cast<float>(cc.x * CHUNK_SIZE_X) + (static_cast<float>(x) + 0.5f) * cw_x;
                const float wz =
                    static_cast<float>(cc.z * CHUNK_SIZE_Z) + (static_cast<float>(z) + 0.5f) * cw_z;
                const float p = weather_rain->PrecipitationAt(Vec3(wx, 0.0f, wz));
                const std::int32_t r =
                    QuantizedWaterMm(p * static_cast<float>(weather_scale_mm) + 0.5f);
                if (r > 0) {
                    add_source(depth[IDX(x, z)], r);
                }
            }
        }
    }

    // --- : FLUX on +X and +Z internal edges, from the read-only surface snapshot ---
    // (Step 3) thread_local scratch, resize-without-shrink; all n entries written below, so
    // byte-identical to a fresh value-initialized vector.
    thread_local std::vector<std::int64_t> surf;
    surf.resize(static_cast<std::size_t>(n));
    for (std::size_t i = 0; i < static_cast<std::size_t>(n); ++i)
        surf[i] = static_cast<std::int64_t>(bed[i]) + depth[i];
    // Per-edge constants at THIS chunk's resolution (see the resolution-scaling block above).
    // At the Medium default these are the exact historical integers -> byte-identical.
    const std::int32_t min_flow_mm = MinFlowForResolution(res);
    auto compute_edge = [&](std::size_t i, std::size_t j, std::size_t eidx) {
        // Two dry cells at rest have no donor. Any tentative slope flow
        // would clamp back to zero before transfer.
        if ((depth[i] | depth[j] | flux[eidx]) == 0)
            return;
        const std::int64_t dSurf = surf[i] - surf[j];
        const auto k_accel = KAccelForEdge(res, surf[i], bed[i], surf[j], bed[j]);
        std::int64_t q =
            static_cast<std::int64_t>(flux[eidx]) + WaterFloorShift(k_accel * dSurf, FLOW_SHIFT);
        q = WaterFloorShift(q * FRICTION_NUM, FRICTION_SHIFT);
        if (dSurf < min_flow_mm && dSurf > -min_flow_mm)
            q = 0;
        saturated = saturated || q > 2000000000LL || q < -2000000000LL;
        if (q > 2000000000LL)
            q = 2000000000LL;
        if (q < -2000000000LL)
            q = -2000000000LL;
        flux[eidx] = static_cast<std::int32_t>(q);
    };
    for (int z = 0; z < res; ++z)
        for (int x = 0; x < res; ++x) {
            const std::size_t i = IDX(x, z);
            if (x + 1 < res)
                compute_edge(i, IDX(x + 1, z), 2 * i + 0);
            else
                flux[2 * i + 0] = 0;
            if (z + 1 < res)
                compute_edge(i, IDX(x, z + 1), 2 * i + 1);
            else
                flux[2 * i + 1] = 0;
        }

    // --- : K outflow-clamp per cell (Sigma_out <= depth -> non-negative + mass-exact) ---
    // A cell's outgoing edges are the ones where IT is the higher (source) side: +X/+Z of i when
    // the flux is positive, and +X/+Z of the left/up neighbour when their flux is negative. Each
    // edge has exactly ONE source cell, so per-cell clamps touch disjoint edge sets ->
    // order-independent.
    for (int z = 0; z < res; ++z)
        for (int x = 0; x < res; ++x) {
            const std::size_t i = IDX(x, z);
            std::int32_t* e[4];
            std::int32_t sgn[4];
            int ne = 0;
            std::int64_t out = 0;
            auto add_out = [&](std::int32_t* ptr, std::int32_t s) {
                const std::int64_t o =
                    static_cast<std::int64_t>(*ptr) * s; // outflow magnitude if >0
                if (o > 0) {
                    out += o;
                    e[ne] = ptr;
                    sgn[ne] = s;
                    ++ne;
                }
            };
            if (x + 1 < res)
                add_out(&flux[2 * i + 0], +1);
            if (z + 1 < res)
                add_out(&flux[2 * i + 1], +1);
            if (x - 1 >= 0)
                add_out(&flux[2 * IDX(x - 1, z) + 0], -1);
            if (z - 1 >= 0)
                add_out(&flux[2 * IDX(x, z - 1) + 1], -1);
            const std::int64_t d = depth[i];
            if (out > d) {
                for (int k = 0; k < ne; ++k) {
                    const std::int64_t mag = static_cast<std::int64_t>(*e[k]) * sgn[k]; // positive
                    const std::int64_t scaled = (mag * d) / out; // floor toward 0
                    *e[k] = static_cast<std::int32_t>(scaled * sgn[k]);
                }
            }
        }

    // At most 1024 cells, each receiving at most four 2e9-mm edges. Accumulate all
    // transfers before saturating once, so edge iteration order cannot discard different water.
    thread_local std::vector<std::int64_t> next_depth;
    next_depth.assign(depth.begin(), depth.end());
    for (int z = 0; z < res; ++z)
        for (int x = 0; x < res; ++x) {
            const std::size_t i = IDX(x, z);
            if (x + 1 < res) {
                const std::int32_t q = flux[2 * i + 0];
                next_depth[i] -= q;
                next_depth[IDX(x + 1, z)] += q;
            }
            if (z + 1 < res) {
                const std::int32_t q = flux[2 * i + 1];
                next_depth[i] -= q;
                next_depth[IDX(x, z + 1)] += q;
            }
        }

    if (refuse) {
        for (std::size_t i = 0; i < next_depth.size(); ++i) {
            saturated = saturated || next_depth[i] < 0 ||
                        next_depth[i] > std::numeric_limits<std::int32_t>::max() ||
                        bed[i] == std::numeric_limits<std::int32_t>::min();
        }
        if (saturated) {
            result.saturated = true;
            out_src = 0;
            return;
        }
    }
    if (use_scratch) {
        c.water_edge_flux = flux;
        if (!finite_hydrology) {
            c.water_src_mm.swap(checked_sources);
        }
    }

    // --- Sinks (sea/edge) + evaporation + defensive clamp + float render mirror ---
    std::int64_t max_delta = 0;
    std::int64_t sum_before = 0; // (water-kernel perf) in-kernel mass accumulators (see header
    std::int64_t sum_after = 0;  // comment) — depth_before[i] is read here anyway for max_delta.
    const bool have_mirror = (static_cast<int>(c.water_level_data.size()) == n);
    for (int z = 0; z < res; ++z)
        for (int x = 0; x < res; ++x) {
            const std::size_t i = IDX(x, z);
            depth[i] = ClampWaterDepth(next_depth[i]);
            saturated = saturated || next_depth[i] != depth[i];
            out_sink += next_depth[i] - depth[i];
            if (bed[i] <= sea_mm) { // ocean is an infinite SINK: settle the surface at sea level
                const auto sea_depth = static_cast<std::int64_t>(sea_mm) - bed[i];
                const std::int32_t target = ClampWaterDepth(sea_depth);
                saturated = saturated || sea_depth != target;
                if (depth[i] > target) {
                    out_sink += (depth[i] - target);
                    depth[i] = target;
                }
            } else {
                //  EVAPORATION (finite hydrology): above-sea standing water loses evap_mm/tick, so
                // without rain ponds slowly recede — the drying half of the cycle. (Caller keeps it
                // gentle.)
                if (evap_mm > 0 && depth[i] > 0) {
                    const std::int32_t e = depth[i] < evap_mm ? depth[i] : evap_mm;
                    depth[i] -= e;
                    out_sink += e;
                }
                if (depth[i] > 0 && depth[i] < EVAP_MM) { // cull sub-mm films on dry land
                    out_sink += depth[i];
                    depth[i] = 0;
                }
            }
            std::int64_t dl = static_cast<std::int64_t>(depth[i]) - depth_before[i];
            if (dl < 0)
                dl = -dl;
            if (dl > max_delta)
                max_delta = dl;
            sum_before += depth_before[i];
            sum_after += depth[i];
            if (have_mirror)
                c.water_level_data[i] =
                    static_cast<float>(static_cast<std::int64_t>(bed[i]) + depth[i]) /
                    static_cast<float>(MM_PER_M);
        }
    if (use_scratch) {
        c.water_depth_mm = depth;
    }
    result.applied = true;
    result.saturated = saturated;
    result.cells_visited = static_cast<std::size_t>(n);
    out_depth_before += sum_before;
    out_depth_after += sum_after;
    c.max_water_delta_last_tick = static_cast<float>(max_delta) / static_cast<float>(MM_PER_M);
    result.mesh_cadence_due = max_delta > 1;
    if (mode == InteriorMode::Immediate && result.mesh_cadence_due) {
        result.water_mesh_invalidated = WaterKernels::AdvanceWaterMeshCadence(c);
    }
    if (!staged &&
        (max_delta > 0 || !std::equal(flux.begin(), flux.end(), tl_flux_entry.begin()))) {
        MarkRuntimeWaterMutation(c, false, max_delta > 0);
    }
}

} // namespace

bool WaterKernels::AdvanceWaterMeshCadence(Chunk& chunk) noexcept {
    if (chunk.water_mesh_dirty_ticks >= WATER_MESH_DIRTY_TICK_INTERVAL - 1) {
        chunk.water_mesh_generated.store(false);
        chunk.water_mesh_dirty_ticks = 0;
        ++chunk.water_mesh_invalidation_version;
        return true;
    }
    ++chunk.water_mesh_dirty_ticks;
    return false;
}

namespace WaterKernels {
namespace {
Result RunInterior(Chunk& chunk,
                   SHIELD_WorldSystem& shield,
                   const InteriorInputs& inputs,
                   OverflowPolicy policy,
                   InteriorMode mode) {
    Result result;
    const int resolution = GetWaterResolution(chunk);
    if (!HasCompleteIntegerWaterGrid(chunk, resolution)) {
        return result;
    }
    if (policy == OverflowPolicy::Refuse &&
        (chunk.water_edge_flux.size() != 2 * GetWaterCellCount(resolution) ||
         std::any_of(chunk.water_depth_mm.begin(),
                     chunk.water_depth_mm.end(),
                     [](std::int32_t depth) { return depth < 0; }))) {
        return result;
    }
    StepChunkWaterFixed(chunk,
                        shield,
                        result.source_mm,
                        result.sink_mm,
                        result.depth_before,
                        result.depth_after,
                        inputs.finite_hydrology,
                        inputs.rain_mm,
                        inputs.evap_mm,
                        inputs.weather_rain,
                        inputs.weather_scale_mm,
                        result,
                        policy,
                        mode);
    return result;
}
} // namespace
} // namespace WaterKernels

WaterKernels::Result WaterKernels::StepInterior(Chunk& chunk,
                                                SHIELD_WorldSystem& shield,
                                                const InteriorInputs& inputs,
                                                OverflowPolicy policy) {
    return RunInterior(chunk, shield, inputs, policy, InteriorMode::Immediate);
}

WaterKernels::Result WaterKernels::StepStagedInterior(Chunk& grid,
                                                      SHIELD_WorldSystem& shield,
                                                      const InteriorInputs& inputs) {
    return RunInterior(grid, shield, inputs, OverflowPolicy::Refuse, InteriorMode::Staged);
}

void WaterKernels::ActivityBaseline::Reset() noexcept {
    m_depth.clear();
    m_resolution = 0;
    m_finalized = false;
}

bool WaterKernels::ActivityBaseline::Matches(const Chunk& chunk) const noexcept {
    return !m_finalized && m_resolution != 0 && m_id == chunk.get_id() &&
           m_resolution == GetWaterResolution(chunk) &&
           HasCompleteIntegerWaterGrid(chunk, m_resolution) &&
           m_depth.size() == chunk.water_depth_mm.size();
}

bool WaterKernels::ActivityBaseline::Capture(const Chunk& chunk) {
    if (m_finalized) {
        return false;
    }
    if (m_resolution != 0) {
        return Matches(chunk);
    }
    const int resolution = GetWaterResolution(chunk);
    if (!HasCompleteIntegerWaterGrid(chunk, resolution)) {
        return false;
    }
    m_depth = chunk.water_depth_mm;
    m_id = chunk.get_id();
    m_resolution = resolution;
    m_calm_ticks = chunk.ticks_below_threshold;
    m_sleeping = chunk.is_water_sleeping.load(std::memory_order_relaxed);
    return true;
}

WaterKernels::Result WaterKernels::ActivityBaseline::Inject(Chunk& chunk,
                                                            std::size_t cell,
                                                            std::int32_t millimetres,
                                                            OverflowPolicy policy) {
    Result result;
    const auto resolution = GetWaterResolution(chunk);
    if (m_finalized || !HasCompleteIntegerWaterGrid(chunk, resolution) ||
        (m_resolution != 0 && !Matches(chunk)) || cell >= chunk.water_depth_mm.size() ||
        millimetres < 0) {
        return result;
    }
    const std::int64_t before = chunk.water_depth_mm[cell];
    const auto after =
        ClampWaterDepth(static_cast<std::int64_t>(ClampWaterDepth(before)) + millimetres);
    result.saturated = after - before != millimetres;
    if (policy == OverflowPolicy::Refuse && result.saturated) {
        return result;
    }
    if (after != before) {
        if (!Capture(chunk)) {
            return result;
        }
        chunk.water_depth_mm[cell] = after;
        if (chunk.water_level_data.size() == chunk.water_depth_mm.size()) {
            chunk.water_level_data[cell] =
                static_cast<float>(static_cast<std::int64_t>(chunk.water_bed_mm[cell]) + after) /
                1000.0f;
        }
        chunk.is_water_sleeping.store(false, std::memory_order_relaxed);
        MarkRuntimeWaterMutation(chunk);
    }
    result.applied = true;
    result.source_mm = after - before;
    result.depth_before = before;
    result.depth_after = after;
    result.cells_visited = 1;
    return result;
}

WaterKernels::Result WaterKernels::ActivityBaseline::StepInterior(Chunk& chunk,
                                                                  SHIELD_WorldSystem& shield,
                                                                  const InteriorInputs& inputs,
                                                                  OverflowPolicy policy) {
    if (inputs.rain_mm < 0 || inputs.evap_mm < 0 || inputs.weather_scale_mm < 0 ||
        !Capture(chunk)) {
        return {};
    }
    // Defer all cadence effects, including the mesh invalidation version.
    return RunInterior(chunk, shield, inputs, policy, InteriorMode::DeferActivity);
}

WaterKernels::Result WaterKernels::ActivityBaseline::Finalize(Chunk& chunk, bool advance_calm) {
    Result result;
    if (!Matches(chunk)) {
        return result;
    }
    std::int64_t delta = 0;
    for (std::size_t cell = 0; cell < m_depth.size(); ++cell) {
        const auto change = static_cast<std::int64_t>(chunk.water_depth_mm[cell]) - m_depth[cell];
        delta = std::max(delta, change < 0 ? -change : change);
    }
    const auto previous_delta = chunk.max_water_delta_last_tick;
    const auto previous_calm = chunk.ticks_below_threshold;
    const auto previous_sleep = chunk.is_water_sleeping.load();
    chunk.max_water_delta_last_tick = static_cast<float>(delta) / 1000.0f;
    if (delta > 1) {
        result.water_mesh_invalidated = AdvanceWaterMeshCadence(chunk);
    }
    if (delta > 0) {
        chunk.ticks_below_threshold = 0;
        chunk.is_water_sleeping.store(false);
    } else if (advance_calm) {
        chunk.ticks_below_threshold =
            m_calm_ticks < std::numeric_limits<int>::max() ? m_calm_ticks + 1 : m_calm_ticks;
        chunk.is_water_sleeping.store(m_sleeping || chunk.ticks_below_threshold >= 120);
    } else {
        chunk.ticks_below_threshold = m_calm_ticks;
        chunk.is_water_sleeping.store(m_sleeping);
    }
    if (previous_delta != chunk.max_water_delta_last_tick ||
        previous_calm != chunk.ticks_below_threshold ||
        previous_sleep != chunk.is_water_sleeping.load()) {
        MarkWaterBookkeeping(chunk);
    }
    m_finalized = true;
    result.applied = true;
    result.cells_visited = m_depth.size();
    return result;
}

WaterKernels::Result
WaterKernels::StepSharedFace(Chunk& owner, Chunk& neighbor, bool is_x, OverflowPolicy policy) {
    Result result;
    const int res = GetWaterResolution(owner);
    if (!HasCompleteIntegerWaterGrid(owner, res) || GetWaterResolution(neighbor) != res ||
        !HasCompleteIntegerWaterGrid(neighbor, res)) {
        return result;
    }
    const auto cells = GetWaterCellCount(res);
    const auto ac = owner.get_coords(), bc = neighbor.get_coords();
    if (owner.water_edge_flux.size() != 2 * cells ||
        (policy == OverflowPolicy::Refuse &&
         (static_cast<std::int64_t>(bc.x) != static_cast<std::int64_t>(ac.x) + (is_x ? 1 : 0) ||
          bc.y != ac.y ||
          static_cast<std::int64_t>(bc.z) != static_cast<std::int64_t>(ac.z) + (is_x ? 0 : 1)))) {
        return result;
    }
    // Each face has at most 32 independent pairs; validate all before the first mutation.
    std::array<std::int32_t, 32> staged_flux{};
    Chunk* A = &owner;
    Chunk* B = &neighbor;
    const bool isX = is_x;
    const bool have_mirror_A = A->water_level_data.size() == cells;
    const bool have_mirror_B = B->water_level_data.size() == cells;
    const auto min_flow_mm = MinFlowForResolution(res);
    // Mutations are recorded once per chunk after the face pass, not per sample.
    bool mutated_a = false;
    bool mutated_b = false;
    bool geometry_a = false;
    bool geometry_b = false;
    for (int t = 0; t < res; ++t) {
        std::size_t ai, bi, slot;
        if (isX) {
            ai = static_cast<std::size_t>(t * res + (res - 1));
            bi = static_cast<std::size_t>(t * res + 0);
            slot = 2 * ai + 0;
        } else {
            ai = static_cast<std::size_t>((res - 1) * res + t);
            bi = static_cast<std::size_t>(0 * res + t);
            slot = 2 * ai + 1;
        }
        if (A->water_depth_mm[ai] < 0 || B->water_depth_mm[bi] < 0) {
            return result;
        }
        const std::int64_t surfA =
            static_cast<std::int64_t>(A->water_bed_mm[ai]) + A->water_depth_mm[ai];
        const std::int64_t surfB =
            static_cast<std::int64_t>(B->water_bed_mm[bi]) + B->water_depth_mm[bi];
        const std::int64_t dSurf = surfA - surfB;
        const auto k_accel =
            KAccelForEdge(res, surfA, A->water_bed_mm[ai], surfB, B->water_bed_mm[bi]);
        std::int64_t q = static_cast<std::int64_t>(A->water_edge_flux[slot]) +
                         WaterFloorShift(k_accel * dSurf, FLOW_SHIFT);
        q = WaterFloorShift(q * FRICTION_NUM, FRICTION_SHIFT);
        if (dSurf < min_flow_mm && dSurf > -min_flow_mm)
            q = 0;
        result.saturated = result.saturated || q > 2000000000LL || q < -2000000000LL;
        if (q > 2000000000LL)
            q = 2000000000LL;
        if (q < -2000000000LL)
            q = -2000000000LL;
        if (q > 0) {
            if (q > A->water_depth_mm[ai])
                q = A->water_depth_mm[ai];
            const auto requested = q;
            q = std::min(q,
                         static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max()) -
                             B->water_depth_mm[bi]);
            result.saturated = result.saturated || q != requested;
        } else if (q < 0) {
            if (-q > B->water_depth_mm[bi])
                q = -static_cast<std::int64_t>(B->water_depth_mm[bi]);
            const auto requested = q;
            q = std::max(q,
                         static_cast<std::int64_t>(A->water_depth_mm[ai]) -
                             std::numeric_limits<std::int32_t>::max());
            result.saturated = result.saturated || q != requested;
        }
        staged_flux[static_cast<std::size_t>(t)] = static_cast<std::int32_t>(q);
    }
    if (policy == WaterKernels::OverflowPolicy::Refuse && result.saturated) {
        return result;
    }
    for (int t = 0; t < res; ++t) {
        const auto ai = static_cast<std::size_t>(isX ? t * res + res - 1 : (res - 1) * res + t);
        const auto bi = static_cast<std::size_t>(isX ? t * res : t);
        const auto slot = 2 * ai + (isX ? 0u : 1u);
        const std::int64_t q = staged_flux[static_cast<std::size_t>(t)];
        result.depth_before +=
            static_cast<std::int64_t>(A->water_depth_mm[ai]) + B->water_depth_mm[bi];
        const std::int32_t flux_prev = A->water_edge_flux[slot];
        A->water_edge_flux[slot] = static_cast<std::int32_t>(q);
        if (A->water_edge_flux[slot] != flux_prev)
            mutated_a = true;
        AddWaterDepth(A->water_depth_mm[ai], -q);
        AddWaterDepth(B->water_depth_mm[bi], q);
        result.depth_after +=
            static_cast<std::int64_t>(A->water_depth_mm[ai]) + B->water_depth_mm[bi];
        if (A->water_depth_mm[ai] > 0 && B->water_depth_mm[bi] > 0)
            ++result.wet_pairs;
        if (q != 0) {
            A->is_water_sleeping.store(false, std::memory_order_relaxed);
            B->is_water_sleeping.store(false, std::memory_order_relaxed);
            mutated_a = true;
            mutated_b = true;
            geometry_a = true;
            geometry_b = true;
            if (have_mirror_A)
                A->water_level_data[ai] =
                    static_cast<float>(static_cast<std::int64_t>(A->water_bed_mm[ai]) +
                                       A->water_depth_mm[ai]) /
                    static_cast<float>(MM_PER_M);
            if (have_mirror_B)
                B->water_level_data[bi] =
                    static_cast<float>(static_cast<std::int64_t>(B->water_bed_mm[bi]) +
                                       B->water_depth_mm[bi]) /
                    static_cast<float>(MM_PER_M);
        }
    }
    if (mutated_a)
        MarkRuntimeWaterMutation(*A, false, geometry_a);
    if (mutated_b)
        MarkRuntimeWaterMutation(*B, false, geometry_b);
    result.applied = true;
    result.cells_visited = static_cast<std::size_t>(res);
    return result;
}

WaterScheduling::Selection WaterScheduling::SelectPriorityWindow(std::vector<Candidate> candidates,
                                                                 std::size_t window_chunks,
                                                                 std::size_t cursor) {
    Selection result;
    if (candidates.empty() || window_chunks == 0) {
        return result;
    }

    const auto id_less = [](const Candidate& a, const Candidate& b) {
        return a.id < b.id;
    };
    if (!std::is_sorted(candidates.begin(), candidates.end(), id_less)) {
        std::sort(candidates.begin(), candidates.end(), id_less);
    }
    const std::size_t total = candidates.size();
    cursor %= total;
    if (total <= window_chunks) {
        result.chunk_ids.reserve(total);
        for (const Candidate& candidate : candidates) {
            result.chunk_ids.push_back(candidate.id);
        }
        result.next_cursor = cursor;
        return result;
    }

    const std::size_t priority_limit = window_chunks / 2;
    std::vector<std::size_t> priority_order(total);
    std::iota(priority_order.begin(), priority_order.end(), std::size_t{0});
    const auto priority_less = [&candidates](std::size_t lhs, std::size_t rhs) {
        const Candidate& a = candidates[lhs];
        const Candidate& b = candidates[rhs];
        if (a.activity != b.activity) {
            return a.activity > b.activity;
        }
        return a.id < b.id;
    };
    const auto priority_end = priority_order.begin() + static_cast<std::ptrdiff_t>(priority_limit);
    std::partial_sort(priority_order.begin(), priority_end, priority_order.end(), priority_less);

    std::vector<bool> selected(total, false);
    result.chunk_ids.reserve(window_chunks);
    for (auto it = priority_order.begin(); it != priority_end; ++it) {
        const std::size_t index = *it;
        if (candidates[index].activity == 0) {
            break;
        }
        selected[index] = true;
        result.chunk_ids.push_back(candidates[index].id);
    }

    std::size_t visited = 0;
    while (result.chunk_ids.size() < window_chunks && visited < total) {
        const std::size_t index = (cursor + visited) % total;
        ++visited;
        if (!selected[index]) {
            selected[index] = true;
            result.chunk_ids.push_back(candidates[index].id);
        }
    }
    result.next_cursor = (cursor + visited) % total;
    return result;
}

WaterSystem::WaterSystem(JobSystem* job_system, SHIELD_WorldSystem* shield_system)
    : m_job_system(job_system)
    , m_shield_system(shield_system) {}

void WaterSystem::ResetRegionalTimeline() {
    m_last_regional_tick.reset();
    m_regional_work = {};
    m_regional_worker_cells = 0;
    m_mesh_invalidations.clear();
    m_active_chunks = nullptr;
    m_cells_stepped_last_update = 0;
    m_grid_candidates_visited_last_update = 0;
    m_debug_sources_seen = 0;
    m_debug_source_injected_mm = 0;
    m_water_activity_cache.clear();
}

void WaterSystem::set_camera_entity(EntityID camera_entity) {
    m_camera_entity = camera_entity;
}

Vec3 WaterSystem::get_camera_position(entt::registry& registry) const {
    if (m_camera_entity != entt::null && registry.valid(m_camera_entity)) {
        if (const auto* transform =
                registry.try_get<const Components::TransformComponent>(m_camera_entity)) {
            return transform->position;
        }
    }

    auto camera_view =
        registry
            .view<const Components::TransformComponent, const Components::ActiveCameraComponent>();
    if (camera_view.begin() != camera_view.end()) {
        return camera_view.get<const Components::TransformComponent>(camera_view.front()).position;
    }

    return Vec3(0.0f);
}

std::vector<std::shared_ptr<HighWaterSeedInputs>>
WaterSystem::prepare_high_water_seed_inputs(std::span<Chunk* const> to_init) {
    // Only take completed worker payloads. Leave misses empty so boot jobs can
    // prepare them or live initialization can batch the entire terrain grid.
    std::vector<std::shared_ptr<HighWaterSeedInputs>> high_seed_inputs;
    if (m_sim_resolution == HighWaterSeedInputs::kResolution) {
        if (to_init.size() > high_seed_inputs.max_size()) {
            throw std::length_error("Water seed input handle count exceeds capacity");
        }
        high_seed_inputs.resize(to_init.size());
        const auto terrain_generation = m_shield_system->water_seed_terrain_generation();
        for (std::size_t i = 0; i < to_init.size(); ++i) {
            Chunk& chunk = *to_init[i];
            auto inputs = chunk.take_water_seed_inputs();
            const WaterSeedGeneration generation{terrain_generation,
                                                 chunk.water_seed_edit_generation()};
            const bool stale =
                inputs && (inputs->generation != generation ||
                           generation.terrain == std::numeric_limits<std::uint64_t>::max() ||
                           generation.edit == std::numeric_limits<std::uint64_t>::max());
            if (stale) {
                ++m_seed_attribution.stale_columns;
                inputs.reset();
            }
            if (inputs && inputs->ready_for(m_sim_resolution)) {
                ++m_seed_attribution.precomputed_columns;
            } else {
                ++m_seed_attribution.fallback_columns;
                inputs.reset();
            }
            high_seed_inputs[i] = std::move(inputs);
        }
    }
    return high_seed_inputs;
}

namespace {
// One task owns only derived inputs and a detached sampler. At most 64 tasks
// are in flight, each with two 256-float arrays (128 KiB total sample storage).
struct BootWaterSeedTask {
    std::shared_ptr<const SHIELD_WorldSystem> sampler;
    std::shared_ptr<HighWaterSeedInputs> inputs;
    std::shared_ptr<std::atomic<bool>> released;
    IVec3 coords;
    int resolution;
    bool reuse_terrain;

    BootWaterSeedTask(std::shared_ptr<const SHIELD_WorldSystem> sample_owner,
                      std::shared_ptr<HighWaterSeedInputs> output,
                      std::shared_ptr<std::atomic<bool>> release_fence,
                      IVec3 chunk_coords,
                      int cells_per_side,
                      bool have_terrain)
        : sampler(std::move(sample_owner))
        , inputs(std::move(output))
        , released(std::move(release_fence))
        , coords(chunk_coords)
        , resolution(cells_per_side)
        , reuse_terrain(have_terrain) {}
    ~BootWaterSeedTask() {
        inputs.reset();
        sampler.reset();
        released->store(true, std::memory_order_release);
    }
    void compute() const {
        const auto cells =
            static_cast<std::size_t>(resolution) * static_cast<std::size_t>(resolution);
        const auto terrain = reuse_terrain ? std::span<const float>(inputs->terrain.data(), cells)
                                           : std::span<const float>{};
        ComputeWaterSeedInputs(*inputs, coords, resolution, *sampler, terrain);
    }
};
} // namespace

void WaterSystem::initialize_water_chunks(std::span<Chunk* const> pending,
                                          bool deterministic_authority) {
    // Match the existing boot surface-build sub-batch size; live play still
    // prepares only its six selected chunks inline. No world-sized payload list.
    constexpr std::size_t kBootSeedBatch = 64;
    const bool use_seed_inputs = HighWaterSeedInputs::supports_resolution(m_sim_resolution) &&
                                 m_shield_system->get_params().lakes_enabled;
    const bool parallel_boot = use_seed_inputs && m_boot_settle_mode && m_job_system;
    std::shared_ptr<const SHIELD_WorldSystem> sampler;
    for (std::size_t begin = 0; begin < pending.size();) {
        const auto count = std::min(kBootSeedBatch, pending.size() - begin);
        const auto to_init = pending.subspan(begin, count);
        const auto seed_start = WaterAttribution::CurrentFrame()
                                    ? std::chrono::steady_clock::now()
                                    : std::chrono::steady_clock::time_point{};
        // Only the owner publishes the live heightmap. Copy the cell heights
        // here before dispatch so workers never observe a renderer LOD change.
        const int res = m_sim_resolution;
        const bool exact_nodes = CHUNK_SIZE_X % (2 * res) == 0 && CHUNK_SIZE_Z % (2 * res) == 0;
        std::vector<std::vector<float>> terrain_seed(to_init.size());
        for (std::size_t i = 0; i < to_init.size(); ++i) {
            const Chunk* cp = to_init[i];
            const bool edited = deterministic_authority &&
                                cp->sdf_provenance() == ChunkSdfProvenance::LoadedOrEdited;
            // Generated beds can reuse only exact LOD0 nodes. Admitted edits
            // own their heightmap at any LOD, including High half-cell centres.
            if (!edited && (!exact_nodes || cp->current_lod.load(std::memory_order_acquire) != 0))
                continue;
            if (cp->heightmap_data.empty())
                continue;
            auto& heights = terrain_seed[i];
            heights.resize(static_cast<std::size_t>(res * res));
            if (!SampleWaterSeedHeightmap(heights, cp->heightmap_data, res))
                heights.clear(); // incomplete heightmap uses analytic fallback
        }

        // A ready payload only avoids sampling; it never affects selection, the cap,
        // publication, or cell order. Retire the request even on fallback so a late
        // worker cannot retain storage in an already initialized column.
        // At most six handles in live play; boot uses one per resident init candidate.
        auto high_seed_inputs = use_seed_inputs
                                    ? prepare_high_water_seed_inputs(to_init)
                                    : std::vector<std::shared_ptr<HighWaterSeedInputs>>{};
        if (parallel_boot) {
            high_seed_inputs.resize(to_init.size());
            std::vector<Job> jobs;
            std::vector<std::shared_ptr<std::atomic<bool>>> released;
            jobs.reserve(to_init.size());
            released.reserve(to_init.size());
            for (std::size_t i = 0; i < to_init.size(); ++i) {
                if (high_seed_inputs[i])
                    continue;
                if (!sampler)
                    sampler = m_shield_system->capture_water_seed_sampler();
                auto inputs = std::make_shared<HighWaterSeedInputs>();
                if (!terrain_seed[i].empty())
                    std::copy(
                        terrain_seed[i].begin(), terrain_seed[i].end(), inputs->terrain.begin());
                high_seed_inputs[i] = inputs;
                auto fence = std::make_shared<std::atomic<bool>>(false);
                auto task = std::make_shared<BootWaterSeedTask>(sampler,
                                                                inputs,
                                                                fence,
                                                                to_init[i]->get_coords(),
                                                                m_sim_resolution,
                                                                !terrain_seed[i].empty());
                jobs.emplace_back([task = std::move(task)] { task->compute(); });
                released.push_back(std::move(fence));
            }
            const auto handle = m_job_system->dispatch_batch(jobs);
            jobs.clear();
            m_job_system->wait(handle);
            // JobSystem's completion decrement precedes destruction of its callable.
            // Drain the final capture release as well, including rejected dispatches.
            for (const auto& fence : released) {
                while (!fence->load(std::memory_order_acquire))
                    std::this_thread::yield();
            }
            for (std::size_t i = 0; i < to_init.size(); ++i) {
                auto& inputs = high_seed_inputs[i];
                if (!inputs->ready_for(m_sim_resolution)) {
                    ComputeWaterSeedInputs(*inputs,
                                           to_init[i]->get_coords(),
                                           m_sim_resolution,
                                           *sampler,
                                           terrain_seed[i]);
                }
            }
        }
        if (WaterAttribution::CurrentFrame()) {
            m_dbg_water.seed_inputs += std::chrono::duration<double, std::milli>(
                                           std::chrono::steady_clock::now() - seed_start)
                                           .count();
        }

        // Initialization is always main-thread ordered, including bulk boot settle.
        // Worker jobs prepare inputs only and never publish simulation state.
        const auto initialization_start = WaterAttribution::CurrentFrame()
                                              ? std::chrono::steady_clock::now()
                                              : std::chrono::steady_clock::time_point{};
        for (std::size_t i = 0; i < to_init.size(); ++i) {
            // Payloads exist only for the high grid; any other configured grid
            // retires a staged request here so it cannot outlive initialization.
            if (!use_seed_inputs || m_sim_resolution != HighWaterSeedInputs::kResolution)
                to_init[i]->stage_water_seed_inputs({});
            const auto* inputs = high_seed_inputs.empty() ? nullptr : high_seed_inputs[i].get();
            if (deterministic_authority) {
                to_init[i]->is_water_sleeping.store(false);
                to_init[i]->ticks_below_threshold = 0;
                to_init[i]->max_water_delta_last_tick = 0.0f;
            }
            seed_chunk_water(to_init[i],
                             terrain_seed[i],
                             inputs && inputs->ready_for(m_sim_resolution) ? inputs : nullptr);
            if (deterministic_authority || to_init[i]->needs_authority()) {
                MarkRuntimeWaterMutation(*to_init[i], deterministic_authority);
            }
            m_water_activity_cache.erase(to_init[i]->get_id());
            InvalidateWaterMesh(*to_init[i], m_mesh_invalidations);
        }
        if (WaterAttribution::CurrentFrame()) {
            m_dbg_water.initialization +=
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                          initialization_start)
                    .count();
        }
        begin += count;
    }
}

void WaterSystem::InitializeGeneratedWater(Chunk& chunk, std::span<const float> terrain) const {
    if (chunk.has_water_sim.load()) {
        return;
    }
    seed_chunk_water(&chunk, terrain, nullptr);
    if (chunk.has_water_authority()) {
        MarkRuntimeWaterMutation(chunk);
    }
    chunk.stage_water_seed_inputs({});
    chunk.is_water_sleeping.store(false);
    chunk.ticks_below_threshold = 0;
    chunk.max_water_delta_last_tick = 0.0f;
}

void WaterSystem::seed_chunk_water(Chunk* cp,
                                   std::span<const float> terrain,
                                   const HighWaterSeedInputs* inputs) const {
    //  init directly at the fixed camera-independent sim resolution (no later
    // camera-driven resize -> the hashed grid is uniform + stable on every peer).
    const int initial_resolution = m_sim_resolution;
    // Acceleration data is optional. Never index unpublished, partial or differently
    // sized samples; retain the exact inline queries and rounding on fallback.
    if (inputs && !inputs->ready_for(initial_resolution))
        inputs = nullptr;
    // A published or prepared grid already owns its finite water, including a
    // drained grid or an edited bed. Initialization must never refill it.
    if (cp->has_water_sim.load()) {
        return;
    }
    cp->current_water_resolution.store(initial_resolution);
    // The validated session resolution divides the 16 m chunk: at most 256 cells.
    const size_t sim_size =
        static_cast<size_t>(initial_resolution) * static_cast<size_t>(initial_resolution);
    cp->water_level_data.assign(sim_size, SEA_LEVEL);
    cp->water_flow_data.assign(sim_size, Vec2(0.0f));
    cp->water_sim_terrain_height.resize(sim_size);
    cp->water_rest_level.assign(sim_size, SEA_LEVEL);
    // fixed-point flowing-water state (HASHED). bed = terrain, depth = standing water
    // above bed; sea, lakes and generated rivers start with finite water volumes.
    cp->water_depth_mm.assign(sim_size, 0);
    cp->water_bed_mm.assign(sim_size, 0);
    cp->water_edge_flux.assign(2 * sim_size, 0);
    const IVec3 c_coords = cp->get_coords();
    const float cell_width_x = CHUNK_SIZE_X / (float)initial_resolution;
    const float cell_width_z = CHUNK_SIZE_Z / (float)initial_resolution;
    const bool edited_bed = cp->sdf_provenance() == ChunkSdfProvenance::LoadedOrEdited;
    const bool rivers_enabled = m_shield_system->get_params().rivers_enabled;
    // Legacy session resolutions have at most 256 cells. An explicit complete
    // bed takes precedence; otherwise an edited chunk owns its heightmap.
    std::array<float, HighWaterSeedInputs::kCells> sampled_terrain{};
    if (rivers_enabled && edited_bed && terrain.size() != sim_size &&
        SampleWaterSeedHeightmap(
            std::span(sampled_terrain).first(sim_size), cp->heightmap_data, initial_resolution)) {
        terrain = std::span(sampled_terrain).first(sim_size);
    }
    const bool have_terrain = (terrain.size() == sim_size);
    const auto cell_world_x = [&](int x) {
        return static_cast<float>(c_coords.x * CHUNK_SIZE_X) +
               (static_cast<float>(x) + 0.5f) * cell_width_x;
    };
    const auto cell_world_z = [&](int z) {
        return static_cast<float>(c_coords.z * CHUNK_SIZE_Z) +
               (static_cast<float>(z) + 0.5f) * cell_width_z;
    };
    // Without a heightmap or prepared inputs, sample the whole grid in one batch.
    // ComputeShapedHeightsAtPositions returns GetTerrainHeightAt's exact bits at every
    // position (height_sampling_equivalence_test), but resolves each hydro region once
    // per call instead of taking the shared hydro-cache lock four times per cell. That
    // lock traffic contends with streaming workers and dominated the init tail.
    static_assert(CHUNK_SIZE_X * CHUNK_SIZE_Z <= HighWaterSeedInputs::kCells);
    if (!inputs && !have_terrain) {
        std::array<float, HighWaterSeedInputs::kCells> xs;
        std::array<float, HighWaterSeedInputs::kCells> zs;
        for (int z = 0; z < initial_resolution; ++z) {
            for (int x = 0; x < initial_resolution; ++x) {
                const std::size_t cell = static_cast<std::size_t>(z * initial_resolution + x);
                xs[cell] = cell_world_x(x);
                zs[cell] = cell_world_z(z);
            }
        }
        m_shield_system->ComputeShapedHeightsAtPositions(
            xs.data(), zs.data(), sim_size, sampled_terrain.data());
    }
    for (int z = 0; z < initial_resolution; ++z) {
        for (int x = 0; x < initial_resolution; ++x) {
            const float world_x = cell_world_x(x);
            const float world_z = cell_world_z(z);
            const std::size_t cell = static_cast<std::size_t>(z * initial_resolution + x);
            // Shared worldgen surface, including bank-bounded river depth. Prepared
            // inputs use the identical query; finite hydrology does not refill it.
            const float rest =
                inputs ? inputs->rest[cell] : m_shield_system->WaterLevelAt(world_x, world_z);
            // Reuse the mesher's heightmap (byte-identical) when the main thread provided it;
            // else use the batch sample above — same bits, so water_bed_mm is identical
            // either way.
            const float terrain_h = have_terrain
                                        ? terrain[cell]
                                        : (inputs ? inputs->terrain[cell] : sampled_terrain[cell]);
            cp->water_level_data[cell] = rest;
            cp->water_rest_level[cell] = rest;
            cp->water_sim_terrain_height[cell] = terrain_h;
            cp->water_bed_mm[cell] = QuantizedWaterMm(std::round(terrain_h * MM_PER_M));
            const auto depth0 =
                QuantizedWaterMm(std::round(static_cast<double>(rest - terrain_h) * MM_PER_M));
            cp->water_depth_mm[cell] = ClampWaterDepth(depth0);
        }
    }
    // An admitted edit owns its supplied bed. The shared quadrature describes
    // generated terrain only; it must not seed water through a raised edit.
    if (rivers_enabled && initial_resolution != 16 && !edited_bed) {
        ComputeConservativeWaterSeedDepths(
            cp->water_depth_mm, c_coords, initial_resolution, *m_shield_system);
        for (std::size_t cell = 0; cell < sim_size; ++cell) {
            cp->water_level_data[cell] =
                static_cast<float>(static_cast<std::int64_t>(cp->water_bed_mm[cell]) +
                                   cp->water_depth_mm[cell]) /
                static_cast<float>(MM_PER_M);
        }
    }
    cp->has_water_sim.store(true);
    cp->water_mesh_generated.store(false);
    cp->water_mesh_dirty_ticks = 0;
    cp->bump_water_geometry_revision();
}

const std::unordered_set<ChunkID>& WaterSystem::mesh_invalidations() const {
    return m_mesh_invalidations;
}

void WaterSystem::retain_mesh_invalidation(ChunkID id) {
    m_mesh_invalidations.insert(id);
}

void WaterSystem::acknowledge_mesh_invalidation(ChunkID id) {
    m_mesh_invalidations.erase(id);
}

WaterKernels::ActivityBaseline& WaterSystem::activity_for(Chunk& chunk) {
    const auto [position, inserted] =
        m_activity_indices.try_emplace(chunk.get_id(), m_activity_count);
    if (inserted) {
        if (m_activity_count == m_activity_targets.size()) {
            m_activity_targets.emplace_back();
        }
        auto& target = m_activity_targets[m_activity_count++];
        target.chunk = &chunk;
        target.baseline.Reset();
    }
    return m_activity_targets[position->second].baseline;
}

void WaterSystem::inject_water_sources(entt::registry& registry, bool deterministic_authority) {
    auto source_view = registry.view<const Components::TransformComponent,
                                     const Components::FlowingWaterSourceComponent>();

    for (auto entity : source_view) {
        auto& transform = source_view.get<const Components::TransformComponent>(entity);
        auto& source = source_view.get<const Components::FlowingWaterSourceComponent>(entity);
        ++m_debug_sources_seen; // water-source diagnostics
        if (deterministic_authority &&
            (!world::ActiveRegionLedger::valid_anchor(transform.position) ||
             transform.position.y < static_cast<float>(Chunk::kPackedMinY) * CHUNK_SIZE_Y ||
             transform.position.y >=
                 (static_cast<float>(Chunk::kPackedMaxY) + 1.0f) * CHUNK_SIZE_Y))
            continue;
        IVec3 chunk_coords = SHIELD_WorldSystem::world_to_chunk_coords(transform.position);
        if (deterministic_authority)
            chunk_coords.y = 0;
        auto it = m_active_chunks->find(Chunk::calculate_id(chunk_coords));
        // water-source FINDING (empirical): water grids live on the 2.5D COLUMN's y=0
        // chunk, but a spring standing on sub-sea-level terrain (river beds carve
        // below 0) resolves to the y=-1 chunk and silently no-ops. Fall back to
        // the column's y=0 chunk when the direct chunk carries no water sim.
        if (it == m_active_chunks->end() || !it->second ||
            !it->second->has_water_sim.load(std::memory_order_relaxed)) {
            IVec3 col = chunk_coords;
            col.y = 0;
            it = m_active_chunks->find(Chunk::calculate_id(col));
        }
        if (it != m_active_chunks->end() && it->second) {
            Chunk& chunk = *it->second;
            const int resolution = GetWaterResolution(chunk);
            if (!HasCompleteWaterGrid(chunk, resolution)) {
                continue;
            }

            // Floor before subtracting the integer origin, as the regional planner does.
            // Truncating first moves negative fractional positions one cell too far.
            const int sim_x =
                static_cast<int>(std::floor(static_cast<double>(transform.position.x) * resolution /
                                            CHUNK_SIZE_X)) -
                chunk_coords.x * resolution;
            const int sim_z =
                static_cast<int>(std::floor(static_cast<double>(transform.position.z) * resolution /
                                            CHUNK_SIZE_Z)) -
                chunk_coords.z * resolution;
            int index = std::clamp(sim_z, 0, resolution - 1) * resolution +
                        std::clamp(sim_x, 0, resolution - 1);
            float cell_area = (static_cast<float>(CHUNK_SIZE_X) / static_cast<float>(resolution)) *
                              (static_cast<float>(CHUNK_SIZE_Z) / static_cast<float>(resolution));
            float water_added = source.flow_rate * SECONDS_PER_TICK / cell_area;
            // water-source: the injection routes through the INTEGER mm
            // domain — the hashed sim truth — quantized ONCE at this boundary
            // (metres -> mm, round-half-up); the float mirror regenerates FROM mm
            // (surface = bed + depth, the same one-way formula the solver uses).
            // The old code added metres into the float mirror directly, a
            // sim-relevant float mutation the mm solver never saw.
            const std::int32_t add_mm = QuantizedWaterMm(water_added * 1000.0f + 0.5f);
            if (add_mm > 0 && index < static_cast<int>(chunk.water_depth_mm.size())) {
                // Capture once, before the first accepted millimetre. Keep the legacy
                // wake and dirty marks even for a spring already at saturation.
                if (chunk.water_depth_mm[static_cast<std::size_t>(index)] <
                    std::numeric_limits<std::int32_t>::max()) {
                    activity_for(chunk).Capture(chunk);
                }
                const auto added =
                    AddWaterDepth(chunk.water_depth_mm[static_cast<std::size_t>(index)], add_mm);
                m_debug_source_injected_mm += added;
                if (index < static_cast<int>(chunk.water_level_data.size()) &&
                    index < static_cast<int>(chunk.water_bed_mm.size())) {
                    chunk.water_level_data[static_cast<std::size_t>(index)] =
                        static_cast<float>(
                            static_cast<std::int64_t>(
                                chunk.water_bed_mm[static_cast<std::size_t>(index)]) +
                            chunk.water_depth_mm[static_cast<std::size_t>(index)]) /
                        1000.0f;
                }
                // WAKE UP: An internal event occurred in this chunk.
                chunk.is_water_sleeping.store(false, std::memory_order_relaxed);
                MarkRuntimeWaterMutation(chunk, deterministic_authority, added != 0);
                m_water_activity_cache.erase(chunk.get_id());
            }
        }
    }
}

bool WaterSystem::HasPerpetualBootRiver(const entt::registry& registry) const {
    if (!m_boot_settle_mode || m_boot_paused || m_regional_scheduling || !m_active_chunks ||
        m_finite_hydrology || m_rain_mm_per_tick > 0 || m_evap_mm_per_tick > 0 ||
        (m_weather_rain && m_weather_rain_scale_mm > 0) ||
        !registry.view<const Components::FlowingWaterSourceComponent>().empty())
        return false;

    // The uncapped init pass has built the fixed-point source masks. A preset
    // can enable rivers without a single channel in the resident footprint.
    for (const auto& [id, chunk] : *m_active_chunks) {
        (void)id;
        if (chunk && chunk->has_water_sim.load(std::memory_order_acquire) &&
            std::any_of(chunk->water_src_mm.begin(),
                        chunk->water_src_mm.end(),
                        [](std::int32_t rate) { return rate > 0; }))
            return true;
    }
    return false;
}

bool WaterSystem::TryContinueSleepingBootPasses(
    entt::registry& registry,
    const std::unordered_map<ChunkID, std::shared_ptr<Chunk>>& chunks,
    std::uint64_t skipped) {
    if (skipped == 0 || skipped > 240 || m_active_chunks != &chunks || !m_boot_settle_mode ||
        m_boot_paused || m_regional_scheduling || m_rain_mm_per_tick > 0 ||
        (m_weather_rain && m_weather_rain_scale_mm > 0))
        return false;
    // Boot-only proof, bounded by the resident set already participating in every boot pass.
    // Read directly: public snapshots also advance observation diagnostics.
    for (const auto& [id, chunk] : chunks) {
        (void)id;
        if (!chunk || !chunk->has_water_sim.load(std::memory_order_acquire) ||
            !chunk->is_water_sleeping.load(std::memory_order_relaxed) ||
            chunk->pending_lod.load(std::memory_order_acquire) >= 0 ||
            (chunk->get_state() != ChunkState::Ready && chunk->get_state() != ChunkState::Idle) ||
            GetWaterResolution(*chunk) != m_sim_resolution ||
            !HasCompleteWaterGrid(*chunk, m_sim_resolution) ||
            chunk->water_edge_flux.size() != 2u * GetWaterCellCount(m_sim_resolution))
            return false;
    }
    std::int64_t sources = 0;
    if (!chunks.empty()) {
        const auto source_view = registry.view<const Components::TransformComponent,
                                               const Components::FlowingWaterSourceComponent>();
        for (const auto entity : source_view) {
            // Observations count every registry source, including nonresident sources.
            if (sources == std::numeric_limits<std::int64_t>::max())
                return false;
            ++sources;
            const auto& position =
                source_view.get<const Components::TransformComponent>(entity).position;
            const auto rate =
                source_view.get<const Components::FlowingWaterSourceComponent>(entity).flow_rate;
            // Refuse malformed source coordinates before the legacy float-to-int conversion.
            if (!world::ActiveRegionLedger::valid_anchor(position) ||
                position.y < static_cast<float>(Chunk::kPackedMinY) * CHUNK_SIZE_Y ||
                position.y >= (static_cast<float>(Chunk::kPackedMaxY) + 1.0f) * CHUNK_SIZE_Y ||
                !std::isfinite(rate))
                return false;
            auto coords = SHIELD_WorldSystem::world_to_chunk_coords(position);
            auto resident = chunks.find(Chunk::calculate_id(coords));
            if (resident == chunks.end()) {
                coords.y = 0;
                resident = chunks.find(Chunk::calculate_id(coords));
            }
            if (resident == chunks.end())
                continue;
            const float cell_area =
                (static_cast<float>(CHUNK_SIZE_X) / static_cast<float>(m_sim_resolution)) *
                (static_cast<float>(CHUNK_SIZE_Z) / static_cast<float>(m_sim_resolution));
            const float water_added = rate * SECONDS_PER_TICK / cell_area;
            // Even a saturated grid wakes on a positive attempt, regardless of accepted volume.
            if (QuantizedWaterMm(water_added * 1000.0f + 0.5f) > 0)
                return false;
        }
    }
    if (m_debug_sources_seen < 0)
        return false;
    const auto remaining = std::numeric_limits<std::int64_t>::max() - m_debug_sources_seen;
    if (static_cast<std::uint64_t>(sources) > static_cast<std::uint64_t>(remaining) / skipped)
        return false;

    m_debug_sources_seen += sources * static_cast<std::int64_t>(skipped);
    m_cells_stepped_last_update = 0;
    m_grid_candidates_visited_last_update = chunks.size();
    // Empty-map updates return before normalizing these legacy counters.
    if (!chunks.empty()) {
        m_dbg_awake_water_chunks = 0;
        m_dbg_cells_simmed = 0;
        m_dbg_last_source_mm = 0;
        m_dbg_last_sink_mm = 0;
        m_dbg_mass_ok = true;
        m_dbg_seam_wet_pairs = 0;
    }
    m_seed_attribution.precomputed_columns = 0;
    m_seed_attribution.fallback_columns = 0;
    m_seed_attribution.stale_columns = 0;
    return true;
}

namespace {

WaterKernels::Result StepLegacyInterior(Chunk& chunk,
                                        SHIELD_WorldSystem& shield,
                                        const WaterKernels::InteriorInputs& inputs,
                                        bool boot_settle) {
    // Dry land stays in the boot window until its sleep counter matures.
    // Every tentative outflow there clamps to zero. Require a complete cached
    // spring mask and no momentum so the full step still handles first use,
    // repairs and dirty marks. Seams can deliver water later in this pass.
    const auto zero = [](std::int32_t value) {
        return value == 0;
    };
    const auto& depth = chunk.water_depth_mm;
    const auto& flux = chunk.water_edge_flux;
    const auto& springs = chunk.water_src_mm;
    const auto& bed = chunk.water_bed_mm;
    if (boot_settle && !inputs.finite_hydrology && !inputs.weather_rain && inputs.rain_mm == 0 &&
        HasCompleteIntegerWaterGrid(chunk, GetWaterResolution(chunk)) &&
        springs.size() == depth.size() && flux.size() == 2 * depth.size() &&
        std::all_of(depth.begin(), depth.end(), zero) &&
        std::all_of(springs.begin(), springs.end(), zero) &&
        std::all_of(flux.begin(), flux.end(), zero) &&
        std::all_of(bed.begin(), bed.end(), [](std::int32_t mm) { return mm >= 0; })) {
        if (chunk.water_level_data.size() == bed.size()) {
            std::transform(
                bed.begin(), bed.end(), chunk.water_level_data.begin(), [](std::int32_t mm) {
                    return static_cast<float>(mm) / static_cast<float>(MM_PER_M);
                });
        }
        chunk.max_water_delta_last_tick = 0.0f;
        return {.applied = true, .cells_visited = depth.size()};
    }
    return WaterKernels::StepInterior(
        chunk, shield, inputs, WaterKernels::OverflowPolicy::Saturate);
}

// Interior kernels of one update() window, spread over the job system. Each kernel reads and
// writes only its own chunk (plus thread-local scratch), so chunks are independent. Everything
// shared and order-sensitive (dirty-mark queues, mesh invalidations, mass totals) stays in
// update()'s id-ordered serial pass, which consumes `results` and `marks` afterwards: the
// outcome is byte-identical to stepping the window serially.
//
// The calling thread drains the window too, so progress never depends on worker availability.
// Late jobs find `closed` set and return without touching chunk memory; the caller waits only
// for workers that are mid-chunk, and a job that never gets scheduled costs nothing.
struct ParallelInteriorStep {
    std::vector<Chunk*> chunks;
    std::vector<WaterKernels::Result> results;
    std::vector<std::uint8_t> marks;
    std::vector<std::uint8_t> geometry_marks;
    SHIELD_WorldSystem* shield = nullptr;
    WaterKernels::InteriorInputs inputs;
    bool boot_settle = false;
    std::atomic<std::size_t> next{0};
    std::atomic<int> in_flight{0};
    std::atomic<bool> closed{false};
    std::atomic<bool> failed{false};
    std::exception_ptr error;

    void fail(std::exception_ptr cause) {
        bool expected = false;
        if (failed.compare_exchange_strong(expected, true))
            error = std::move(cause);
        next.store(chunks.size(), std::memory_order_relaxed);
    }

    void drain() {
        struct MarkScope {
            DeferredWaterMarkCounts counts{};
            MarkScope() {
                DeferredWaterMarks() = &counts;
            }
            ~MarkScope() {
                DeferredWaterMarks() = nullptr;
            }
        };
        for (;;) {
            const std::size_t i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= chunks.size())
                return;
            if (!chunks[i])
                continue; // Stepped on the owner after the worker drain.
            try {
                MarkScope scope;
                results[i] = StepLegacyInterior(*chunks[i], *shield, inputs, boot_settle);
                marks[i] = static_cast<std::uint8_t>(std::min(scope.counts.total, 255));
                geometry_marks[i] = static_cast<std::uint8_t>(std::min(scope.counts.geometry, 255));
            } catch (...) {
                fail(std::current_exception());
                return;
            }
        }
    }

    void run_on_worker() {
        in_flight.fetch_add(1, std::memory_order_seq_cst);
        if (!closed.load(std::memory_order_seq_cst))
            drain();
        in_flight.fetch_sub(1, std::memory_order_seq_cst);
    }
};

constexpr std::size_t kParallelInteriorMinChunks = 16;
constexpr std::size_t kParallelInteriorChunksPerJob = 8;

} // namespace

void WaterSystem::update(entt::registry& registry,
                         const std::unordered_map<ChunkID, std::shared_ptr<Chunk>>& active_chunks,
                         bool deterministic_authority) {
    if (m_shield_system && m_shield_system->durable_read_failed()) {
        throw std::runtime_error("water update refused after durable chunk read error");
    }
    if (m_regional_scheduling) {
        m_active_chunks = &active_chunks;
        return;
    }
    m_cells_stepped_last_update = 0;
    m_grid_candidates_visited_last_update = 0;
    // (water-kernel perf) sub-phase wall timers — RUNTIME TELEMETRY ONLY (never hashed),
    // the _dbg_split pattern from SHIELD_WorldSystem::update.
    m_dbg_water = {};
    m_seed_attribution = {};
    auto dbg_prev = std::chrono::steady_clock::now();
    auto dbg_split = [&](double& slot) {
        const auto now = std::chrono::steady_clock::now();
        slot += std::chrono::duration<double, std::milli>(now - dbg_prev).count();
        dbg_prev = now;
    };

    m_active_chunks = &active_chunks;
    if (m_active_chunks->empty())
        return;
    // a session booted from a save pauses water for the whole Boot (see
    // SetBootPaused) — no init, no wake/sleep mutation, no stepping. The loaded
    // mid-flow water state stays bit-exact until live ticks resume it.
    if (m_boot_paused)
        return;

    // --- ADAPTIVE WATER GRID SYSTEM INTEGRATION ---
    // Apply adaptive resolution to active water chunks.  implementation note: each resolution
    // change re-samples GetTerrainHeightAt per cell (~30us, up to 1024 cells at Ultra), so a burst
    // of chunks crossing LOD boundaries at once when moving spiked this loop to ~180ms. Collect the
    // chunks that actually need a resize, then apply a DETERMINISTIC per-tick budget (sorted by
    // chunk id, rotating window via m_water_resize_cursor) — identical amortization to the init/sim
    // caps. Deferred chunks keep their current resolution one more tick and resize over the next
    // few ticks; the selection is timing-independent (id-sorted), so run==replay / host==peer hold
    // (WaterDeterminism gate).
    //
    // (water-kernel perf) This scan and the first-time-INIT scan below used to be two separate
    // full passes over the active-chunk map. Their predicates are disjoint (resize candidates
    // require has_water_sim==true, init candidates require it false) and the map is not mutated
    // between the old passes (a resize touches chunk contents, never map membership, and only
    // chunks already has_water_sim==true), so ONE pass fills both lists with the exact same
    // membership AND the same capped first-N init selection (same map, same iteration order) —
    // byte-identical, half the map-walk cost. The old per-chunk camera-distance math is dropped:
    // CalculateRequiredDetail deterministically ignores its distance/interaction arguments (the
    // hashed sim grid is camera-independent — see its body), so the computed detail level is
    // unchanged.
    struct ResizeRequest {
        Chunk* chunk;
        ChunkID id;
        WaterDetailLevel level;
    };
    std::vector<ResizeRequest> resize_requests;
    // Select uninitialized chunks in canonical ChunkID order across STL implementations.
    std::vector<Chunk*> to_init;
    const auto chunk_less = [](const Chunk* lhs, const Chunk* rhs) {
        return lhs->get_id() < rhs->get_id();
    };
    for (const auto& active_chunk : active_chunks) {
        ++m_grid_candidates_visited_last_update;
        const auto& chunk_ptr = active_chunk.second;
        if (!chunk_ptr) {
            continue;
        }
        if (chunk_ptr->has_water_sim.load()) {
            const WaterDetailLevel required_detail =
                CalculateRequiredDetail(*chunk_ptr, 0.0f, false);
            // Legacy float-only chunks also need conversion at the session resolution.
            // (Off is left to the existing path — never disabled here, preserving prior behaviour).
            if (required_detail != WaterDetailLevel::Off &&
                (static_cast<int>(required_detail) != chunk_ptr->current_water_resolution.load() ||
                 (chunk_ptr->water_bed_mm.empty() && chunk_ptr->water_depth_mm.empty()))) {
                const int saved_resolution = GetWaterResolution(*chunk_ptr);
                const bool migratable_legacy =
                    chunk_ptr->water_bed_mm.empty() && chunk_ptr->water_depth_mm.empty() &&
                    saved_resolution > 1 && saved_resolution <= 32 && 32 % saved_resolution == 0;
                if (deterministic_authority && !migratable_legacy &&
                    !HasCompleteIntegerWaterGrid(*chunk_ptr, saved_resolution)) {
                    continue;
                }
                const ResizeRequest request{chunk_ptr.get(), chunk_ptr->get_id(), required_detail};
                if (deterministic_authority && !resize_requests.empty()) {
                    if (request.id < resize_requests.front().id)
                        resize_requests.front() = request;
                } else {
                    resize_requests.push_back(request);
                }
            }
        } else {
            // Live admission retains only the six lowest ids, so selection storage
            // stays bounded and STL-independent even with a large participating set.
            // Boot-settle mode keeps all pending candidates so boot can reach its fixed point.
            if (m_boot_settle_mode || to_init.size() < MAX_WATER_INITS_PER_TICK) {
                to_init.push_back(chunk_ptr.get());
                if (!m_boot_settle_mode)
                    std::push_heap(to_init.begin(), to_init.end(), chunk_less);
            } else if (chunk_less(chunk_ptr.get(), to_init.front())) {
                std::pop_heap(to_init.begin(), to_init.end(), chunk_less);
                to_init.back() = chunk_ptr.get();
                std::push_heap(to_init.begin(), to_init.end(), chunk_less);
            }
        }
    }
    std::sort(to_init.begin(), to_init.end(), chunk_less);
    if (!resize_requests.empty()) {
        std::sort(resize_requests.begin(),
                  resize_requests.end(),
                  [](const ResizeRequest& a, const ResizeRequest& b) { return a.id < b.id; });
        const std::size_t total = resize_requests.size();
        const auto start = deterministic_authority ? 0 : m_water_resize_cursor % total;
        const std::size_t budget = std::min<std::size_t>(MAX_WATER_RESIZES_PER_TICK, total);
        for (std::size_t i = 0; i < budget; ++i) {
            const ResizeRequest& req = resize_requests[(start + i) % total];
            if (ResizeSimulationGrid(*req.chunk, req.level) && deterministic_authority &&
                !req.chunk->has_water_authority()) {
                req.chunk->mark_water_data_dirty();
            }
        }
        if (!deterministic_authority)
            m_water_resize_cursor = (start + budget) % total;
    }

    if (WaterAttribution::CurrentFrame())
        dbg_split(m_dbg_water.selection);

    initialize_water_chunks(to_init, deterministic_authority);
    if (WaterAttribution::CurrentFrame()) {
        dbg_prev = std::chrono::steady_clock::now();
        m_dbg_water.init =
            m_dbg_water.selection + m_dbg_water.seed_inputs + m_dbg_water.initialization;
    } else {
        dbg_split(m_dbg_water.init);
    }

    m_activity_indices.clear();
    m_activity_count = 0;
    inject_water_sources(registry, deterministic_authority);

    // --- Step 2: Wake up sleeping chunks that are adjacent to active ones (propagation) ---
    // wake propagation is TWO-PHASE — decide against the PRE-PASS sleep
    // snapshot, then apply. The old single pass woke chunks in unordered_map
    // iteration order while READING the flags it was mutating, so a multi-hop wake
    // cascade within one tick depended on the map's insertion history — which
    // differs between a progressively-streamed session and a save-adopted one
    // (run==replay held, save/load and host!=peer did not: the heavy oracle's
    // resim leg diverged at its first tick on exactly this). Deferred application
    // makes the pass order-independent; a cascade now propagates one neighbour
    // hop per tick, deterministically.
    // (water-kernel perf) The wake pass and the Step-3 sim-collection pass used to be two
    // separate full walks over the active-chunk map. They are merged into ONE walk: wake
    // decisions still read only PRE-PASS sleep flags (every store is deferred to after the
    // scan, exactly as before, so the two-phase order-independence argument above is intact),
    // and sim membership is computed from (pre-pass flag, woken-this-pass) — algebraically
    // identical to the old second pass's post-application read (post_sleep = pre_sleep &&
    // !woken; nothing else mutates the flag between the old passes). Same map, same iteration
    // order, no mutation during the scan -> the collected vector is element-for-element
    // identical (its order is anyway erased by the id-sort below). Halves the map-walk cost.
    //
    // when rain is falling, keep EVERY water chunk awake — rain must land on dry, otherwise
    // sleeping, land so puddles/ponds form in the low spots (sleeping chunks are skipped and
    // never get rain). Without rain this is the normal "simulate only active chunks" fast path.
    // weather-driven rain keeps chunks awake the same way (a storm cell may
    // rain on any chunk even when the uniform rate is zero).
    const bool rain_active =
        m_rain_mm_per_tick > 0 || (m_weather_rain != nullptr && m_weather_rain_scale_mm > 0);
    std::vector<Chunk*> chunks_to_wake;
    std::vector<Chunk*> chunks_to_sim;
    chunks_to_sim.reserve(m_active_chunks->size());
    for (const auto& active_chunk : *m_active_chunks) {
        const auto& chunk_ptr = active_chunk.second;
        if (!chunk_ptr ||
            !HasCompleteIntegerWaterGrid(*chunk_ptr, GetWaterResolution(*chunk_ptr))) {
            continue;
        }

        const bool sleeping_pre = chunk_ptr->is_water_sleeping.load(std::memory_order_relaxed);
        bool woken = false;
        if (sleeping_pre) {
            IVec3 self_coords = chunk_ptr->get_coords();
            const IVec3 neighbor_offsets[] = {{0, 0, 1}, {0, 0, -1}, {1, 0, 0}, {-1, 0, 0}};
            for (const auto& offset : neighbor_offsets) {
                IVec3 neighbor_coords = self_coords + offset;
                auto it = m_active_chunks->find(Chunk::calculate_id(neighbor_coords));
                if (it != m_active_chunks->end() && it->second &&
                    HasCompleteIntegerWaterGrid(*it->second, GetWaterResolution(*it->second)) &&
                    !it->second->is_water_sleeping.load(std::memory_order_relaxed)) {
                    // WAKE UP (deferred): a neighbor is active per the pre-pass state.
                    chunks_to_wake.push_back(chunk_ptr.get());
                    woken = true;
                    break;
                }
            }
        }
        if (chunk_ptr->has_water_sim.load() && (rain_active || !sleeping_pre || woken)) {
            chunks_to_sim.push_back(chunk_ptr.get());
        }
    }
    for (Chunk* chunk : chunks_to_wake) {
        chunk->is_water_sleeping.store(false, std::memory_order_relaxed);
        MarkWaterBookkeeping(*chunk, deterministic_authority);
    }

    // Bound per-tick work to MAX_WATER_CELLS_PER_TICK. Medium retains its historical flat rotating
    // window exactly, preserving the default-off hash trajectory. At higher resolutions, rank by
    // persisted integer water activity (descending, chunk-id tie-break), reserve half the chunk
    // slots for the persisted cursor, and spend the remainder on active flow. Thus active flow
    // fronts keep Medium-like wall-clock cadence while every awake chunk remains starvation-free.
    // No wall clock, float score, unordered iteration order, or job timing feeds selection.
    //  boot-settle mode: no rotating window — sim EVERY awake chunk each call so
    // ticks_below_threshold advances every settle iteration and the sleep threshold (120
    // calm ticks) is reachable within a bounded settle (see SetBootSettleMode).
    const std::size_t water_cells_per_chunk = GetWaterCellCount(m_sim_resolution);
    const std::size_t water_sim_window_chunks = DeriveSimWindowChunks(water_cells_per_chunk);
    m_dbg_awake_water_chunks = chunks_to_sim.size();
    if (!m_boot_settle_mode && chunks_to_sim.size() > water_sim_window_chunks) {
        std::sort(chunks_to_sim.begin(), chunks_to_sim.end(), [](const Chunk* a, const Chunk* b) {
            return a->get_id() < b->get_id();
        });
        const std::size_t total = chunks_to_sim.size();
        m_water_sim_cursor %= total;
        std::vector<Chunk*> window;
        window.reserve(water_sim_window_chunks);
        if (m_sim_resolution == static_cast<int>(WaterDetailLevel::Medium)) {
            for (std::size_t i = 0; i < water_sim_window_chunks; ++i) {
                window.push_back(chunks_to_sim[(m_water_sim_cursor + i) % total]);
            }
            m_water_sim_cursor = (m_water_sim_cursor + water_sim_window_chunks) % total;
        } else {
            std::vector<WaterScheduling::Candidate> candidates;
            candidates.reserve(total);
            for (const Chunk* chunk : chunks_to_sim) {
                const ChunkID id = chunk->get_id();
                auto activity = m_water_activity_cache.find(id);
                if (activity == m_water_activity_cache.end()) {
                    activity = m_water_activity_cache.emplace(id, WaterActivityScore(*chunk)).first;
                }
                candidates.push_back({id, activity->second});
            }
            // A cross-chunk flow step needs both sides of a seam in the selected window. Find the
            // bounded set of strongest seeds first, then spread only those scores to their four
            // resident neighbours. This budgets active fronts as connected patches without an
            // all-candidate neighbour expansion every tick.
            const std::size_t seed_limit = water_sim_window_chunks / 2;
            std::vector<WaterScheduling::Candidate> seeds;
            seeds.reserve(seed_limit);
            const auto stronger = [](const WaterScheduling::Candidate& a,
                                     const WaterScheduling::Candidate& b) {
                if (a.activity != b.activity) {
                    return a.activity > b.activity;
                }
                return a.id < b.id;
            };
            for (const WaterScheduling::Candidate& candidate : candidates) {
                if (candidate.activity == 0) {
                    continue;
                }
                const auto position =
                    std::lower_bound(seeds.begin(), seeds.end(), candidate, stronger);
                seeds.insert(position, candidate);
                if (seeds.size() > seed_limit) {
                    seeds.pop_back();
                }
            }
            constexpr IVec3 neighbor_offsets[] = {{0, 0, 1}, {0, 0, -1}, {1, 0, 0}, {-1, 0, 0}};
            for (const WaterScheduling::Candidate& seed : seeds) {
                const auto seed_chunk = std::lower_bound(
                    chunks_to_sim.begin(),
                    chunks_to_sim.end(),
                    seed.id,
                    [](const Chunk* chunk, ChunkID value) { return chunk->get_id() < value; });
                if (seed_chunk == chunks_to_sim.end() || (*seed_chunk)->get_id() != seed.id) {
                    continue;
                }
                const IVec3 coords = (*seed_chunk)->get_coords();
                for (const IVec3& offset : neighbor_offsets) {
                    const ChunkID neighbor_id = Chunk::calculate_id(coords + offset);
                    const auto it =
                        std::lower_bound(candidates.begin(),
                                         candidates.end(),
                                         neighbor_id,
                                         [](const WaterScheduling::Candidate& candidate,
                                            ChunkID value) { return candidate.id < value; });
                    if (it != candidates.end() && it->id == neighbor_id) {
                        it->activity = std::max(it->activity, seed.activity);
                    }
                }
            }
            const WaterScheduling::Selection selection = WaterScheduling::SelectPriorityWindow(
                std::move(candidates), water_sim_window_chunks, m_water_sim_cursor);
            for (const ChunkID id : selection.chunk_ids) {
                const auto it = std::lower_bound(
                    chunks_to_sim.begin(),
                    chunks_to_sim.end(),
                    id,
                    [](const Chunk* chunk, ChunkID value) { return chunk->get_id() < value; });
                if (it != chunks_to_sim.end() && (*it)->get_id() == id) {
                    window.push_back(*it);
                }
            }
            m_water_sim_cursor = selection.next_cursor;
        }
        chunks_to_sim.swap(window);
    }
    m_dbg_cells_simmed = chunks_to_sim.size() * water_cells_per_chunk;
    m_cells_stepped_last_update = m_dbg_cells_simmed;

    // --- Step 4:  — INTEGER virtual-pipes. Per chunk: internal-edge flux + sources/sinks
    // (StepChunkWaterFixed). Then a CROSS-CHUNK owner-edge shared-flux pass so rivers/lakes are
    // CONTINUOUS + mass-conserved across chunk seams. Mass invariant: over the simmed
    // set Σdepth changes by exactly (Σsource − Σsink); the cross-chunk pass is pure symmetric
    // transfer WITHIN the set -> nets to zero in Σdepth. FIXED order (id-sorted) so cross-chunk
    // apply is deterministic.
    std::sort(chunks_to_sim.begin(), chunks_to_sim.end(), [](const Chunk* a, const Chunk* b) {
        return a->get_id() < b->get_id();
    });
    // (water-kernel perf) The seam pass only transfers to a neighbour that is IN the sim
    // window (both sides must be inside the Σdepth mass sum). The window is id-sorted and
    // every element came from the active-chunk map (non-null, unique ids), so a binary search
    // over it is exactly equivalent to the old active-map find + unordered_set membership
    // check — same pointer or nothing — without building a per-tick unordered_set or hashing
    // into the big map.
    auto find_in_window = [&chunks_to_sim](ChunkID id) -> Chunk* {
        const auto it = std::lower_bound(chunks_to_sim.begin(),
                                         chunks_to_sim.end(),
                                         id,
                                         [](const Chunk* c, ChunkID v) { return c->get_id() < v; });
        return (it != chunks_to_sim.end() && (*it)->get_id() == id) ? *it : nullptr;
    };
    dbg_split(m_dbg_water.bookkeeping);

    // (water-kernel perf) The two whole-window Σdepth passes that bracketed this loop are now
    // in-kernel accumulators (see StepChunkWaterFixed's header comment for the bit-exactness
    // argument — they feed only the debug mass invariant below, never the hash).
    std::int64_t depth_before = 0, depth_after = 0;
    std::int64_t src_mm = 0, sink_mm = 0;
    const WaterKernels::InteriorInputs interior_inputs{.finite_hydrology = m_finite_hydrology,
                                                       .rain_mm = m_rain_mm_per_tick,
                                                       .evap_mm = m_evap_mm_per_tick,
                                                       .weather_rain = m_weather_rain,
                                                       .weather_scale_mm = m_weather_rain_scale_mm};
    // Large windows step their chunk kernels in parallel (see ParallelInteriorStep); the id-ordered
    // loop below then replays each chunk's dirty marks exactly where the serial kernel made them.
    // Only spring targets need the owner-thread activity baseline.
    std::shared_ptr<ParallelInteriorStep> parallel;
    if (m_job_system != nullptr && m_weather_rain == nullptr &&
        chunks_to_sim.size() >= kParallelInteriorMinChunks && !m_job_system->is_current_worker()) {
        const std::size_t workers = m_job_system->get_runtime_stats().worker_count;
        if (workers > 0) {
            parallel = std::make_shared<ParallelInteriorStep>();
            parallel->chunks = chunks_to_sim;
            if (!m_activity_indices.empty()) {
                for (auto*& target : parallel->chunks) {
                    if (m_activity_indices.contains(target->get_id()))
                        target = nullptr;
                }
            }
            parallel->results.assign(chunks_to_sim.size(), WaterKernels::Result{});
            parallel->marks.assign(chunks_to_sim.size(), 0);
            parallel->geometry_marks.assign(chunks_to_sim.size(), 0);
            parallel->shield = m_shield_system;
            parallel->inputs = interior_inputs;
            parallel->boot_settle = m_boot_settle_mode;
            const std::size_t job_count =
                std::min(workers,
                         (chunks_to_sim.size() + kParallelInteriorChunksPerJob - 1) /
                             kParallelInteriorChunksPerJob);
            std::vector<Job> jobs;
            jobs.reserve(job_count);
            for (std::size_t j = 0; j < job_count; ++j) {
                jobs.emplace_back([state = parallel] { state->run_on_worker(); });
            }
            (void)m_job_system->dispatch_batch(jobs, JobPriority::High);
            parallel->drain();
            parallel->closed.store(true, std::memory_order_seq_cst);
            while (parallel->in_flight.load(std::memory_order_seq_cst) > 0)
                std::this_thread::yield();
            if (parallel->failed.load(std::memory_order_seq_cst))
                std::rethrow_exception(parallel->error);
        }
    }
    std::size_t window_index = 0;
    for (Chunk* chunk : chunks_to_sim) {
        if (deterministic_authority && !chunk->has_water_authority()) {
            chunk->mark_water_data_dirty();
        }
        WaterKernels::Result result;
        if (m_activity_indices.contains(chunk->get_id())) {
            result = activity_for(*chunk).StepInterior(
                *chunk, *m_shield_system, interior_inputs, WaterKernels::OverflowPolicy::Saturate);
        } else if (parallel) {
            result = parallel->results[window_index];
            for (int mark = 0; mark < parallel->marks[window_index]; ++mark)
                MarkRuntimeWaterMutation(
                    *chunk, false, mark < parallel->geometry_marks[window_index]);
        } else {
            result =
                StepLegacyInterior(*chunk, *m_shield_system, interior_inputs, m_boot_settle_mode);
        }
        ++window_index;
        src_mm += result.source_mm;
        sink_mm += result.sink_mm;
        depth_before += result.depth_before;
        depth_after += result.depth_after;
        if (result.water_mesh_invalidated) {
            m_mesh_invalidations.insert(chunk->get_id());
        }
    }
    dbg_split(m_dbg_water.sim);

    // Cross-chunk owner-edge shared flux. Each chunk OWNS its +X (east) and +Z (north) boundary
    // edges; it reads the neighbour's POST-internal bed+depth, computes the same pipe flux as an
    // internal edge, clamps to the SOURCE (higher) cell's available depth (sequential -> never
    // negative), and applies it SYMMETRICALLY across the seam (A -= q; B += q -> mass conserved).
    // Both chunks must be in the sim set so the transfer stays inside the Σdepth sum. The boundary
    // flux persists in the owner's edge_flux slot (the +X slot of x=res-1 / +Z slot of z=res-1,
    // which the internal step leaves at 0). Integer + fixed id-sorted order -> bit-exact host==peer
    // / run==replay.
    int seam_wet_pairs =
        0; // CONTINUITY proof: seam cell-pairs with water on BOTH sides of the border
    for (Chunk* A : chunks_to_sim) {
        const int res = GetWaterResolution(*A);
        if (!HasCompleteIntegerWaterGrid(*A, res))
            continue;
        const IVec3 ac = A->get_coords();
        auto step_face = [&](Chunk* B, bool isX) {
            if (GetWaterResolution(*B) != res || !HasCompleteIntegerWaterGrid(*B, res)) {
                return;
            }
            seam_wet_pairs +=
                WaterKernels::StepSharedFace(*A, *B, isX, WaterKernels::OverflowPolicy::Saturate)
                    .wet_pairs;
        };
        if (Chunk* east = find_in_window(Chunk::calculate_id(ac + IVec3(1, 0, 0))))
            step_face(east, true);
        if (Chunk* north = find_in_window(Chunk::calculate_id(ac + IVec3(0, 0, 1))))
            step_face(north, false);
    }
    dbg_split(m_dbg_water.seam);

    // This also covers sources outside the solver window.
    for (std::size_t index = 0; index < m_activity_count; ++index) {
        auto& target = m_activity_targets[index];
        const auto result = target.baseline.Finalize(*target.chunk, true);
        if (result.water_mesh_invalidated)
            m_mesh_invalidations.insert(target.chunk->get_id());
        if (deterministic_authority)
            MarkWaterBookkeeping(*target.chunk, true);
    }

    m_dbg_last_source_mm = src_mm;
    m_dbg_last_sink_mm = sink_mm;
    m_dbg_mass_ok = ((depth_after - depth_before) == (src_mm - sink_mm));
    m_dbg_seam_wet_pairs = seam_wet_pairs;

    // --- Step 5: Update sleep states for chunks that were just simulated ---
    const int TICKS_TO_SLEEP = 120;        // ~4 seconds at 30 ticks per second
    const float SLEEP_THRESHOLD = 0.0001f; // The max water level change to be considered "calm"

    for (Chunk* chunk : chunks_to_sim) {
        if (m_activity_indices.contains(chunk->get_id())) {
            if (m_sim_resolution != static_cast<int>(WaterDetailLevel::Medium)) {
                m_water_activity_cache[chunk->get_id()] = WaterActivityScore(*chunk);
            }
            continue;
        }
        const auto previous_counter = chunk->ticks_below_threshold;
        const bool was_sleeping = chunk->is_water_sleeping.load(std::memory_order_relaxed);
        if (chunk->max_water_delta_last_tick < SLEEP_THRESHOLD) {
            if (chunk->ticks_below_threshold < std::numeric_limits<int>::max())
                chunk->ticks_below_threshold++;
            if (chunk->ticks_below_threshold >= TICKS_TO_SLEEP) {
                // GO TO SLEEP: Chunk has been calm for long enough.
                chunk->is_water_sleeping.store(true, std::memory_order_relaxed);
            }
        } else {
            // STAY AWAKE: Chunk is active, reset its calm counter.
            chunk->ticks_below_threshold = 0;
            chunk->is_water_sleeping.store(false, std::memory_order_relaxed);
        }
        if (chunk->ticks_below_threshold != previous_counter ||
            chunk->is_water_sleeping.load(std::memory_order_relaxed) != was_sleeping)
            MarkWaterBookkeeping(*chunk, deterministic_authority);
        if (m_sim_resolution != static_cast<int>(WaterDetailLevel::Medium)) {
            m_water_activity_cache[chunk->get_id()] = WaterActivityScore(*chunk);
        }
    }
    dbg_split(m_dbg_water.bookkeeping);
    m_seed_attribution.selection_ms = m_dbg_water.selection;
    m_seed_attribution.seed_inputs_ms = m_dbg_water.seed_inputs;
    m_seed_attribution.initialization_ms = m_dbg_water.initialization;
    m_seed_attribution.sim_ms = m_dbg_water.sim;
    m_seed_attribution.seam_ms = m_dbg_water.seam;
    m_seed_attribution.bookkeeping_ms = m_dbg_water.bookkeeping;
    WaterAttribution::Record(m_seed_attribution);
}

f32 WaterSystem::get_water_level_at(float world_x, float world_z) const {
    if (m_shield_system && m_shield_system->durable_read_failed()) {
        throw std::runtime_error("water query refused after durable chunk read error");
    }
    if (!m_active_chunks)
        return SEA_LEVEL;

    IVec3 chunk_coords = SHIELD_WorldSystem::world_to_chunk_coords({world_x, 0, world_z});
    auto it = m_active_chunks->find(Chunk::calculate_id(chunk_coords));
    if (it == m_active_chunks->end() || !it->second || !it->second->has_water_sim.load()) {
        return SEA_LEVEL;
    }

    const Chunk& chunk = *it->second;
    const int resolution = GetWaterResolution(chunk);
    if (!HasCompleteWaterGrid(chunk, resolution)) {
        return SEA_LEVEL;
    }

    Vec3 base_pos = Vec3(chunk.get_coords() * IVec3(CHUNK_SIZE_X, 0, CHUNK_SIZE_Z));
    float local_x = world_x - base_pos.x;
    float local_z = world_z - base_pos.z;

    float sim_xf = (local_x / CHUNK_SIZE_X) * static_cast<float>(resolution) - 0.5f;
    float sim_zf = (local_z / CHUNK_SIZE_Z) * static_cast<float>(resolution) - 0.5f;

    int x0 = static_cast<int>(sim_xf);
    int z0 = static_cast<int>(sim_zf);

    x0 = std::clamp(x0, 0, resolution - 2);
    z0 = std::clamp(z0, 0, resolution - 2);

    float tx = sim_xf - static_cast<float>(x0);
    float tz = sim_zf - static_cast<float>(z0);

    float h00 = chunk.water_level_data[static_cast<std::size_t>(z0 * resolution + x0)];
    float h10 = chunk.water_level_data[static_cast<std::size_t>(z0 * resolution + (x0 + 1))];
    float h01 = chunk.water_level_data[static_cast<std::size_t>((z0 + 1) * resolution + x0)];
    float h11 = chunk.water_level_data[static_cast<std::size_t>((z0 + 1) * resolution + (x0 + 1))];

    float h_z0 = glm::mix(h00, h10, tx);
    float h_z1 = glm::mix(h01, h11, tx);

    return glm::mix(h_z0, h_z1, tz);
}

Vec2 WaterSystem::get_water_flow_at(float world_x, float world_z) const {
    if (m_shield_system && m_shield_system->durable_read_failed()) {
        throw std::runtime_error("water query refused after durable chunk read error");
    }
    if (!m_active_chunks) {
        return Vec2(0.0f);
    }

    IVec3 chunk_coords = SHIELD_WorldSystem::world_to_chunk_coords({world_x, 0.0f, world_z});
    auto it = m_active_chunks->find(Chunk::calculate_id(chunk_coords));

    if (it == m_active_chunks->end() || !it->second || !it->second->has_water_sim.load()) {
        return Vec2(0.0f);
    }

    const Chunk& chunk = *it->second;
    const int resolution = GetWaterResolution(chunk);
    if (!HasCompleteWaterGrid(chunk, resolution)) {
        return Vec2(0.0f);
    }

    Vec3 base_pos = Vec3(chunk.get_coords() * IVec3(CHUNK_SIZE_X, 0, CHUNK_SIZE_Z));
    float local_x = world_x - base_pos.x;
    float local_z = world_z - base_pos.z;

    float sim_xf = (local_x / CHUNK_SIZE_X) * static_cast<float>(resolution);
    float sim_zf = (local_z / CHUNK_SIZE_Z) * static_cast<float>(resolution);

    int x0 = static_cast<int>(sim_xf);
    int z0 = static_cast<int>(sim_zf);
    float tx = sim_xf - static_cast<float>(x0);
    float tz = sim_zf - static_cast<float>(z0);

    x0 = std::clamp(x0, 0, resolution - 2);
    z0 = std::clamp(z0, 0, resolution - 2);
    int x1 = x0 + 1;
    int z1 = z0 + 1;

    const auto& flow_data = chunk.water_flow_data;
    const Vec2& f00 = flow_data[static_cast<std::size_t>(z0 * resolution + x0)];
    const Vec2& f10 = flow_data[static_cast<std::size_t>(z0 * resolution + x1)];
    const Vec2& f01 = flow_data[static_cast<std::size_t>(z1 * resolution + x0)];
    const Vec2& f11 = flow_data[static_cast<std::size_t>(z1 * resolution + x1)];

    Vec2 f_z0 = glm::lerp(f00, f10, tx);
    Vec2 f_z1 = glm::lerp(f01, f11, tx);

    return glm::lerp(f_z0, f_z1, tz);
}

void WaterSystem::apply_displacement(const Vec3& world_pos, f32 volume) {
    if (m_shield_system && m_shield_system->durable_read_failed()) {
        throw std::runtime_error("water edit refused after durable chunk read error");
    }
    if (!m_active_chunks)
        return;

    const int radius = 2;
    const float total_cells = (2 * radius + 1) * (2 * radius + 1);

    IVec3 chunk_coords = SHIELD_WorldSystem::world_to_chunk_coords(world_pos);
    auto source_it = m_active_chunks->find(Chunk::calculate_id(chunk_coords));
    if (source_it == m_active_chunks->end() || !source_it->second) {
        return;
    }

    const int source_resolution = GetWaterResolution(*source_it->second);
    if (!HasCompleteWaterGrid(*source_it->second, source_resolution)) {
        return;
    }

    Vec3 base_chunk_pos = Vec3(chunk_coords * IVec3(CHUNK_SIZE_X, 0, CHUNK_SIZE_Z));
    float local_x = world_pos.x - base_chunk_pos.x;
    float local_z = world_pos.z - base_chunk_pos.z;
    int center_sim_x =
        static_cast<int>((local_x / CHUNK_SIZE_X) * static_cast<float>(source_resolution));
    int center_sim_z =
        static_cast<int>((local_z / CHUNK_SIZE_Z) * static_cast<float>(source_resolution));

    for (int dz = -radius; dz <= radius; ++dz) {
        for (int dx = -radius; dx <= radius; ++dx) {
            int current_sim_x = center_sim_x + dx;
            int current_sim_z = center_sim_z + dz;

            IVec3 target_chunk_coords = chunk_coords;
            target_chunk_coords.x += FloorDiv(current_sim_x, source_resolution);
            target_chunk_coords.z += FloorDiv(current_sim_z, source_resolution);

            int source_cell_x = PositiveMod(current_sim_x, source_resolution);
            int source_cell_z = PositiveMod(current_sim_z, source_resolution);

            auto it = m_active_chunks->find(Chunk::calculate_id(target_chunk_coords));
            if (it != m_active_chunks->end() && it->second) {
                Chunk& target_chunk = *it->second;
                const int target_resolution = GetWaterResolution(target_chunk);
                if (!HasCompleteWaterGrid(target_chunk, target_resolution)) {
                    continue;
                }

                int final_sim_x =
                    std::clamp(static_cast<int>(((static_cast<float>(source_cell_x) + 0.5f) /
                                                 static_cast<float>(source_resolution)) *
                                                static_cast<float>(target_resolution)),
                               0,
                               target_resolution - 1);
                int final_sim_z =
                    std::clamp(static_cast<int>(((static_cast<float>(source_cell_z) + 0.5f) /
                                                 static_cast<float>(source_resolution)) *
                                                static_cast<float>(target_resolution)),
                               0,
                               target_resolution - 1);

                float distance = std::sqrt(static_cast<float>(dx * dx + dz * dz));
                float falloff = 1.0f - std::min(distance / (radius + 1.0f), 1.0f);
                falloff = falloff * falloff; // Cosine-like falloff

                const float target_cell_area =
                    (static_cast<float>(CHUNK_SIZE_X) / static_cast<float>(target_resolution)) *
                    (static_cast<float>(CHUNK_SIZE_Z) / static_cast<float>(target_resolution));
                const float base_height_delta = volume / target_cell_area;
                int index = final_sim_z * target_resolution + final_sim_x;
                // fixed-point water: the displacement routes through the INTEGER mm
                // domain, quantized ONCE at this boundary (round-half-away); depth
                // clamps at zero (no negative water); the float mirror regenerates
                // FROM mm (one-way — the old code added metres into the mirror
                // directly, a sim-relevant float mutation the mm solver never saw).
                // A sub-half-mm splash quantizes to 0 and disturbs nothing.
                const float add_m = (base_height_delta / total_cells) * falloff;
                const std::int32_t add_mm =
                    QuantizedWaterMm(add_m * 1000.0f + (add_m >= 0.0f ? 0.5f : -0.5f));
                if (add_mm != 0 && index < static_cast<int>(target_chunk.water_depth_mm.size())) {
                    std::int32_t& d = target_chunk.water_depth_mm[static_cast<std::size_t>(index)];
                    const auto added = AddWaterDepth(d, add_mm);
                    if (index < static_cast<int>(target_chunk.water_level_data.size()) &&
                        index < static_cast<int>(target_chunk.water_bed_mm.size())) {
                        target_chunk.water_level_data[static_cast<std::size_t>(index)] =
                            static_cast<float>(
                                static_cast<std::int64_t>(
                                    target_chunk.water_bed_mm[static_cast<std::size_t>(index)]) +
                                d) /
                            1000.0f;
                    }
                    // WAKE UP: An external event disturbed this chunk.
                    target_chunk.is_water_sleeping.store(false, std::memory_order_relaxed);
                    MarkRuntimeWaterMutation(target_chunk, false, added != 0);
                    m_water_activity_cache.erase(target_chunk.get_id());
                }
            }
        }
    }
}

// TERRAFORM the water bed (dig / dam). Adjusts the integer bed height
// (water_bed_mm) by delta_mm for every sim cell within radius_m of world_pos (delta<0 = dig a
// channel, delta>0 = raise a dam), then WAKES those chunks so the fixed-point solver re-routes next
// tick. The solver drains/pools FOR FREE because its flux reads only Δ(bed+depth) — no special
// drain path. The edit is deterministic (integer delta, applied in the sim tick; replicate the edit
// as a command for host==peer). The VOXEL/SDF terrain + its render mesh are a separate concern;
// this couples WATER to a bed change. Returns the number of cells edited.
int WaterSystem::EditTerrainBed(const Vec3& world_pos,
                                std::int32_t delta_mm,
                                float radius_m,
                                const std::unordered_map<ChunkID, std::shared_ptr<Chunk>>* chunks) {
    if (m_shield_system && m_shield_system->durable_read_failed()) {
        throw std::runtime_error("water bed edit refused after durable chunk read error");
    }
    const auto* owners = chunks ? chunks : m_active_chunks;
    if (!owners || delta_mm == 0)
        return 0;
    const float r2 = radius_m * radius_m;
    int edited_total = 0;
    for (const auto& kv : *owners) {
        const std::shared_ptr<Chunk>& cptr = kv.second;
        if (!cptr)
            continue;
        Chunk& c = *cptr;
        const int res = GetWaterResolution(c);
        if (!HasCompleteIntegerWaterGrid(c, res))
            continue;
        const IVec3 cc = c.get_coords();
        const float cw_x = static_cast<float>(CHUNK_SIZE_X) / static_cast<float>(res);
        const float cw_z = static_cast<float>(CHUNK_SIZE_Z) / static_cast<float>(res);
        bool edited = false;
        for (int z = 0; z < res; ++z) {
            for (int x = 0; x < res; ++x) {
                const float wx =
                    static_cast<float>(cc.x * CHUNK_SIZE_X) + (static_cast<float>(x) + 0.5f) * cw_x;
                const float wz =
                    static_cast<float>(cc.z * CHUNK_SIZE_Z) + (static_cast<float>(z) + 0.5f) * cw_z;
                const float dx = wx - world_pos.x;
                const float dz = wz - world_pos.z;
                if (dx * dx + dz * dz <= r2) {
                    auto& bed = c.water_bed_mm[static_cast<std::size_t>(z * res + x)];
                    bed = ClampWaterBed(static_cast<std::int64_t>(bed) + delta_mm);
                    edited = true;
                    ++edited_total;
                }
            }
        }
        if (edited) {
            c.stage_water_seed_inputs({});
            c.is_water_sleeping.store(false, std::memory_order_relaxed);
            MarkRuntimeWaterMutation(c, chunks != nullptr);
            InvalidateWaterMesh(c, m_mesh_invalidations);
            m_water_activity_cache.erase(c.get_id());
        }
    }
    // a bed edit that touched cells advances the WATER EPOCH so the
    // render-side waterfall survey re-runs once (bounded) against the new terrain.
    if (edited_total > 0) {
        ++m_water_epoch;
    }
    return edited_total;
}

// --- ADAPTIVE WATER GRID SYSTEM IMPLEMENTATION ---

WaterDetailLevel WaterSystem::CalculateRequiredDetail(const Chunk& chunk,
                                                      float camera_distance,
                                                      bool has_player_interaction) {
    //  the HASHED sim grid is CAMERA-INDEPENDENT — every simulated water chunk runs at
    // the single fixed session resolution (m_sim_resolution). A camera-driven resolution made the
    // hashed mm water state differ per peer (host!=peer) and misaligned cross-chunk boundary cells.
    // Uniform resolution is required so neighbour chunks exchange flux cell-for-cell. (Visual mesh
    // LOD, if ever wanted, is a separate render-only concern — it must NOT drive this hashed grid.)
    (void)chunk;
    (void)camera_distance;
    (void)has_player_interaction;
    return static_cast<WaterDetailLevel>(m_sim_resolution);
}

void WaterSystem::SetSimResolution(int cells_per_side) {
    // One uniform grid for the whole session: the resolution must divide the chunk so
    // seam cells align cell-for-cell (see SetSimResolution's header contract). Reject
    // anything else and keep the current resolution — the caller wires this once from
    // sim.water_high_res before the first update, so a rejected value simply leaves
    // the current session resolution in place.
    if (cells_per_side <= 1 || CHUNK_SIZE_X % cells_per_side != 0 ||
        CHUNK_SIZE_Z % cells_per_side != 0) {
        return;
    }
    m_sim_resolution = cells_per_side;
}

std::size_t WaterSystem::MigrateChunksToSimResolution(
    const std::unordered_map<ChunkID, std::shared_ptr<Chunk>>& chunks) {
    if (m_shield_system && m_shield_system->durable_read_failed()) {
        throw std::runtime_error("water migration refused after durable chunk read error");
    }
    // Regional preparation owns resizing, including sleeping saved columns. Eager
    // boot or streaming migration would make eligibility depend on residency.
    if (m_regional_scheduling) {
        return 0;
    }
    const auto target_level = static_cast<WaterDetailLevel>(m_sim_resolution);
    std::size_t migrated = 0;
    for (const auto& entry : chunks) {
        Chunk* cp = entry.second.get();
        // Only chunks that already carry live water sim state migrate — resizing a
        // chunk without one would fabricate water where the session never seeded it.
        if (cp == nullptr || !cp->has_water_sim.load(std::memory_order_relaxed)) {
            continue;
        }
        if (cp->current_water_resolution.load(std::memory_order_relaxed) == m_sim_resolution &&
            HasCompleteIntegerWaterGrid(*cp, m_sim_resolution)) {
            ResizeSimulationGrid(*cp, target_level);
            continue;
        }
        if (ResizeSimulationGrid(*cp, target_level))
            ++migrated;
    }
    return migrated;
}

bool WaterSystem::ResizeSimulationGrid(Chunk& chunk, WaterDetailLevel new_level) {
    int new_resolution = static_cast<int>(new_level);
    int current_resolution = chunk.current_water_resolution.load();

    if (new_resolution == current_resolution &&
        !(chunk.water_bed_mm.empty() && chunk.water_depth_mm.empty())) {
        if (!HasCompleteIntegerWaterGrid(chunk, current_resolution)) {
            return false;
        }
        // Integer validation bounds every mirror to at most 32x32 cells.
        const auto cells = GetWaterCellCount(current_resolution);
        const bool rebuild_surface = chunk.water_level_data.size() != cells;
        const bool rebuild_terrain = chunk.water_sim_terrain_height.size() != cells;
        const bool rebuild_flow = chunk.water_flow_data.size() != cells;
        if (rebuild_surface) {
            chunk.water_level_data.resize(cells);
            for (std::size_t index = 0; index < cells; ++index) {
                chunk.water_level_data[index] =
                    static_cast<float>(static_cast<std::int64_t>(chunk.water_bed_mm[index]) +
                                       chunk.water_depth_mm[index]) /
                    static_cast<float>(MM_PER_M);
            }
        }
        if (rebuild_terrain) {
            chunk.water_sim_terrain_height.resize(cells);
            for (std::size_t index = 0; index < cells; ++index) {
                chunk.water_sim_terrain_height[index] =
                    static_cast<float>(chunk.water_bed_mm[index]) / static_cast<float>(MM_PER_M);
            }
        }
        if (rebuild_flow) {
            chunk.water_flow_data.assign(cells, Vec2(0.0f));
        }
        // The rest-level mirror is optional; a stale size would make the column incomplete.
        if (!chunk.water_rest_level.empty() && chunk.water_rest_level.size() != cells) {
            chunk.water_rest_level.clear();
        }
        if (rebuild_surface || rebuild_terrain || rebuild_flow) {
            if (rebuild_surface) {
                chunk.bump_water_geometry_revision();
            }
            // Mirror repair changes render inputs, never integer authority or save ownership.
            InvalidateWaterMesh(chunk, m_mesh_invalidations);
        }
        return true;
    }

    if (new_resolution <= 0) { // Disable simulation
        m_water_activity_cache.erase(chunk.get_id());
        chunk.water_level_data.clear();
        chunk.water_flow_data.clear();
        chunk.water_sim_terrain_height.clear();
        chunk.water_rest_level.clear();
        chunk.has_water_sim.store(false);
        InvalidateWaterMesh(chunk, m_mesh_invalidations);
        chunk.current_water_resolution.store(0);
        MarkRuntimeWaterMutation(chunk);
        return true;
    }

    // Session grids divide the chunk; historical saved grids are bounded to 32.
    // Validate before multiplying sizes or allocating migration storage.
    if (new_resolution <= 1 || new_resolution > CHUNK_SIZE_X ||
        CHUNK_SIZE_X % new_resolution != 0 || CHUNK_SIZE_Z % new_resolution != 0 ||
        current_resolution <= 1 || current_resolution > 32 || 32 % current_resolution != 0) {
        return false;
    }

    const auto old_cell_count = GetWaterCellCount(current_resolution);
    // Empty integer grids are historical float-only saves. Partial integer
    // truth is malformed; refuse it before changing any chunk state.
    const bool legacy_float_only = chunk.water_bed_mm.empty() && chunk.water_depth_mm.empty();
    const bool complete_integer_pair = chunk.water_bed_mm.size() == old_cell_count &&
                                       chunk.water_depth_mm.size() == old_cell_count;
    if (!legacy_float_only && !complete_integer_pair) {
        return false;
    }

    m_water_activity_cache.erase(chunk.get_id());

    // Store old data for interpolation
    std::vector<f32> old_water_levels = std::move(chunk.water_level_data);
    std::vector<Vec2> old_flow_data = std::move(chunk.water_flow_data);
    const bool can_interpolate_surface = old_water_levels.size() >= old_cell_count;
    const auto flow_at = [&](int x, int z) {
        const auto index = static_cast<std::size_t>(z * current_resolution + x);
        return index < old_flow_data.size() ? old_flow_data[index] : Vec2(0.0f);
    };
    // Remap hashed depth by covered area in integer mm. Beds retain their
    // elevation interpolation. Neither operation reads the float mirrors;
    // mirrors regenerate from the resulting integer state.
    const std::vector<std::int32_t> old_depth_mm = std::move(chunk.water_depth_mm);
    const std::vector<std::int32_t> old_bed_mm = std::move(chunk.water_bed_mm);
    // Endpoint-aligned bilinear sampling with 1/256 weights, all integer.
    // Round ties toward +infinity, including negative beds. Each weighted sum
    // fits int64: weights sum to 65536 and samples are int32.
    const auto sample_mm = [&](const std::vector<std::int32_t>& grid, int x, int z) {
        const std::int64_t denominator = new_resolution - 1;
        const std::int64_t nx = static_cast<std::int64_t>(x) * (current_resolution - 1);
        const std::int64_t nz = static_cast<std::int64_t>(z) * (current_resolution - 1);
        const auto x0 = static_cast<int>(nx / denominator);
        const auto z0 = static_cast<int>(nz / denominator);
        const int x1 = std::min(x0 + 1, current_resolution - 1);
        const int z1 = std::min(z0 + 1, current_resolution - 1);
        const std::int64_t fx = (2 * (nx % denominator) * 256 + denominator) / (2 * denominator);
        const std::int64_t fz = (2 * (nz % denominator) * 256 + denominator) / (2 * denominator);
        const auto at = [&](int sx, int sz) {
            return static_cast<std::int64_t>(
                grid[static_cast<std::size_t>(sz * current_resolution + sx)]);
        };
        const std::int64_t sum = (256 - fx) * (256 - fz) * at(x0, z0) +
                                 fx * (256 - fz) * at(x1, z0) + (256 - fx) * fz * at(x0, z1) +
                                 fx * fz * at(x1, z1) + 32768;
        // Explicit floor division avoids implementation-defined negative shifts.
        const std::int64_t rounded = sum >= 0 ? sum / 65536 : -((-sum + 65535) / 65536);
        return ClampWaterBed(rounded);
    };

    // Resize arrays
    const size_t new_sim_size = static_cast<size_t>(new_resolution * new_resolution);
    chunk.water_level_data.resize(new_sim_size);
    chunk.water_flow_data.resize(new_sim_size);
    chunk.water_sim_terrain_height.resize(new_sim_size);
    // The seed-time rest level belongs to the old grid. It is an optional mirror, so drop it
    // rather than leave a mis-sized copy that makes the resized column incomplete.
    chunk.water_rest_level.clear();

    // Regenerate terrain height data for new resolution
    const IVec3 c_coords = chunk.get_coords();
    const float cell_width_x = CHUNK_SIZE_X / (float)new_resolution;
    const float cell_width_z = CHUNK_SIZE_Z / (float)new_resolution;

    for (int z = 0; z < new_resolution; ++z) {
        for (int x = 0; x < new_resolution; ++x) {
            std::size_t idx = static_cast<std::size_t>(z * new_resolution + x);
            float world_x = static_cast<float>(c_coords.x * CHUNK_SIZE_X) +
                            (static_cast<float>(x) + 0.5f) * cell_width_x;
            float world_z = static_cast<float>(c_coords.z * CHUNK_SIZE_Z) +
                            (static_cast<float>(z) + 0.5f) * cell_width_z;
            chunk.water_sim_terrain_height[idx] =
                m_shield_system->GetTerrainHeightAt(world_x, world_z);

            // Bilinear interpolation from old grid
            {
                float old_x = (static_cast<float>(x) / (float)(new_resolution - 1)) *
                              static_cast<float>(current_resolution - 1);
                float old_z = (static_cast<float>(z) / (float)(new_resolution - 1)) *
                              static_cast<float>(current_resolution - 1);

                int x0 = (int)std::floor(old_x);
                int z0 = (int)std::floor(old_z);
                int x1 = std::min(x0 + 1, current_resolution - 1);
                int z1 = std::min(z0 + 1, current_resolution - 1);

                float fx = old_x - static_cast<float>(x0);
                float fz = old_z - static_cast<float>(z0);

                chunk.water_level_data[idx] = SEA_LEVEL;
                if (can_interpolate_surface) {
                    // Sample old grid
                    float w00 =
                        old_water_levels[static_cast<std::size_t>(z0 * current_resolution + x0)];
                    float w10 =
                        old_water_levels[static_cast<std::size_t>(z0 * current_resolution + x1)];
                    float w01 =
                        old_water_levels[static_cast<std::size_t>(z1 * current_resolution + x0)];
                    float w11 =
                        old_water_levels[static_cast<std::size_t>(z1 * current_resolution + x1)];

                    // Bilinear interpolation
                    float w0 = w00 * (1.0f - fx) + w10 * fx;
                    float w1 = w01 * (1.0f - fx) + w11 * fx;
                    chunk.water_level_data[idx] = w0 * (1.0f - fz) + w1 * fz;
                }

                // Similar interpolation for flow data
                Vec2 f00 = flow_at(x0, z0);
                Vec2 f10 = flow_at(x1, z0);
                Vec2 f01 = flow_at(x0, z1);
                Vec2 f11 = flow_at(x1, z1);

                Vec2 f0 = f00 * (1.0f - fx) + f10 * fx;
                Vec2 f1 = f01 * (1.0f - fx) + f11 * fx;
                chunk.water_flow_data[idx] = f0 * (1.0f - fz) + f1 * fz;
            }
        }
    }

    // Preserve authoritative bed and depth through migration. Only legacy grids
    // without integer beds seed them from terrain. Float mirrors never feed a
    // complete integer grid; flux resets as before.
    chunk.water_depth_mm.assign(new_sim_size, 0);
    chunk.water_bed_mm.assign(new_sim_size, 0);
    chunk.water_edge_flux.assign(2 * new_sim_size, 0);
    if (complete_integer_pair) {
        // Source/destination sizes and supported resolutions were checked above.
        ResampleWaterDepths(old_depth_mm, current_resolution, chunk.water_depth_mm, new_resolution);
    }
    for (int z = 0; z < new_resolution; ++z) {
        for (int x = 0; x < new_resolution; ++x) {
            const std::size_t idx = static_cast<std::size_t>(z * new_resolution + x);
            const float terr = chunk.water_sim_terrain_height[idx];
            chunk.water_bed_mm[idx] =
                complete_integer_pair
                    ? sample_mm(old_bed_mm, x, z)
                    : QuantizedWaterMm(std::round(terr * static_cast<float>(MM_PER_M)));
            if (!complete_integer_pair) {
                // No old mm truth (fresh/legacy chunk): fall back to the resampled
                // float surface minus terrain, retaining normal-range legacy rounding.
                const auto d = QuantizedWaterMm(std::round((chunk.water_level_data[idx] - terr) *
                                                           static_cast<float>(MM_PER_M)));
                chunk.water_depth_mm[idx] = ClampWaterDepth(d);
            }
            // The mirror regenerates FROM mm (one-way): surface = bed + depth.
            chunk.water_level_data[idx] =
                static_cast<float>(static_cast<std::int64_t>(chunk.water_bed_mm[idx]) +
                                   chunk.water_depth_mm[idx]) /
                static_cast<float>(MM_PER_M);
        }
    }

    chunk.has_water_sim.store(true);
    MarkRuntimeWaterMutation(chunk);
    InvalidateWaterMesh(chunk, m_mesh_invalidations);
    chunk.current_water_resolution.store(new_resolution);
    return true;
}

} // namespace Luminumbra::Systems
