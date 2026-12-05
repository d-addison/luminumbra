#pragma once

#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/WaterfallSites.h"

#include <array>
#include <cstdint>
#include <limits>
#include <unordered_map>
#include <vector>

#include <glm/glm.hpp>

namespace Luminumbra::Rendering {

using World::DetectWaterfalls;
using World::kWaterfallFullCrestDepth;
using World::WaterfallDetectParams;
using World::WaterfallSite;

// Stable, hashable key for the per-world site cache: seed, terrain generation
// identity, water epoch and exact float bits of all detection parameters (signed
// zero normalized to positive zero). The terrain identity uses
// ComputeTerrainParamsHash plus exact scan gates and relief inputs
// omitted by that hash. This is an in-memory key, never serialized or hashed as
// raw struct bytes. New output-affecting inputs must update the builder,
// equality, member-wise hash and parameter coverage tables together; struct size
// cannot guard completeness because padding varies across supported ABIs.
struct WaterfallDetectKey {
    int seed = 0;
    std::uint64_t terrain_params_hash = 0;
    bool rivers_enabled = false;
    bool lakes_enabled = false;
    // Biome relief uses the temperature generator even if its table failed to
    // load. The shared terrain hash omits this gate and temperature frequency.
    bool biomes_enabled = false;
    std::uint32_t temperature_frequency_bits = 0;
    int half_extent = 0;
    std::uint32_t lattice_step_bits = 0;
    std::uint32_t min_drop_bits = 0;
    std::uint32_t min_steepness_bits = 0;
    std::uint32_t max_run_bits = 0;
    std::uint32_t river_threshold_bits = 0;
    std::uint32_t cluster_radius_bits = 0;
    std::uint32_t lake_surface_epsilon_bits = 0;
    std::uint32_t lake_outlet_min_drop_bits = 0;
    std::uint32_t lake_outlet_min_steepness_bits = 0;
    std::uint32_t lake_outlet_max_run_bits = 0;
    std::uint32_t min_crest_water_depth_bits = 0;
    // terraform bed edits advance the sim's water epoch; folding it
    // here makes a dammed/dug river trigger ONE bounded re-survey (a new cache
    // entry) instead of per-frame re-detection or a stale-forever site set.
    std::uint64_t water_epoch = 0;

    bool operator==(const WaterfallDetectKey& o) const {
        return seed == o.seed && terrain_params_hash == o.terrain_params_hash &&
               rivers_enabled == o.rivers_enabled && lakes_enabled == o.lakes_enabled &&
               biomes_enabled == o.biomes_enabled &&
               temperature_frequency_bits == o.temperature_frequency_bits &&
               half_extent == o.half_extent && lattice_step_bits == o.lattice_step_bits &&
               min_drop_bits == o.min_drop_bits && min_steepness_bits == o.min_steepness_bits &&
               max_run_bits == o.max_run_bits && river_threshold_bits == o.river_threshold_bits &&
               cluster_radius_bits == o.cluster_radius_bits &&
               lake_surface_epsilon_bits == o.lake_surface_epsilon_bits &&
               lake_outlet_min_drop_bits == o.lake_outlet_min_drop_bits &&
               lake_outlet_min_steepness_bits == o.lake_outlet_min_steepness_bits &&
               lake_outlet_max_run_bits == o.lake_outlet_max_run_bits &&
               min_crest_water_depth_bits == o.min_crest_water_depth_bits &&
               water_epoch == o.water_epoch;
    }
};

// FNV-1a hash of the quantized site fields, order-preserving. The determinism
// surface the WaterfallVisual gate asserts (same seed -> same hash).
uint64_t HashWaterfallSites(const std::vector<WaterfallSite>& sites);

enum WaterfallSheetDefects : std::uint32_t {
    WATERFALL_SHEET_HEALTHY = 0,
    WATERFALL_NOT_DRAWN = 1u << 0,
    WATERFALL_SHEET_FLOATING = 1u << 1,
};

// Survey-view sites only. The live surface must be supplied for a gridded crest;
// the five-argument form diagnoses ungridded crests using the bed alone.
WaterfallSheetDefects
ClassifyWaterfallSheet(float top_y,
                       float bed_y,
                       float live_factor,
                       std::uint32_t sheet_draws,
                       bool crest_grid_present,
                       float live_surface_y = std::numeric_limits<float>::lowest());

// the LIVE upstream water factor for a site, [0,1]. Reads the live
// water surface at the CREST (the render float mirror, one-way derived from the
// mm truth — legal after derived-state reclassification): 1 = a healthy sheet (water depth at the
// crest
// >= full_depth), 0 = upstream dammed/drained (the sheet extinguishes). Returns
// 1 (neutral) when the crest's chunk carries no live grid — an UNSTREAMED site
// is unknown, not extinguished. Resident edited SDFs retire the baked sheet
// when either generated bank/landing anchor was removed. Pure; render-only.
float LiveWaterFactorAt(const Luminumbra::Systems::SHIELD_WorldSystem& world,
                        const WaterfallSite& site,
                        float full_depth = kWaterfallFullCrestDepth);

// Per-world cache: detection is computed once per (seed, terrain generation
// identity, epoch, detection parameters) and
// reused for every subsequent query (camera/frame independent — regression review). Render-side,
// owned by the RenderPipeline; never hashed.
class WaterfallSiteCache {
public:
    // Returns the cached site set for `world`, computing+caching it on first use.
    const std::vector<WaterfallSite>&
    sites_for(const Luminumbra::Systems::SHIELD_WorldSystem& world,
              const WaterfallDetectParams& params = {});

    void clear() {
        m_cache.clear();
    }
    std::size_t cached_world_count() const {
        return m_cache.size();
    }

private:
    struct KeyHash {
        std::size_t operator()(const WaterfallDetectKey& k) const noexcept;
    };
    std::unordered_map<WaterfallDetectKey, std::vector<WaterfallSite>, KeyHash> m_cache;
};

// Builds the cache key for a world + params (PUBLIC so the gate can assert the
// key derivation is a pure function of seed, terrain generation identity, epoch
// and detection parameters).
WaterfallDetectKey MakeWaterfallDetectKey(const Luminumbra::Systems::SHIELD_WorldSystem& world,
                                          const WaterfallDetectParams& params);

} // namespace Luminumbra::Rendering
