#include "WaterfallDetect.h"
#include "TerrainAnchor.h"
#include "WaterfallWater.h"
#include "luminumbra_common/core/IntegerPrimitives.h"
#include "luminumbra_common/world/FarLodStore.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

namespace Luminumbra::Rendering {

namespace {

// Stable quantization helpers (mm grid) so the determinism hash is robust to
// the last float bit but still discriminates real position differences.
int32_t quant_mm(float metres) {
    return static_cast<int32_t>(std::lround(static_cast<double>(metres) * 1000.0));
}

std::uint32_t parameter_bits(float value) {
    return std::bit_cast<std::uint32_t>(value == 0.0f ? 0.0f : value);
}

} // namespace

uint64_t HashWaterfallSites(const std::vector<WaterfallSite>& sites) {
    uint64_t h = Core::kFnv1a64StandardBasis;
    const uint64_t count = sites.size();
    h = Core::Fnv1a64(&count, sizeof(count), h);
    for (const WaterfallSite& s : sites) {
        const int32_t q[] = {
            quant_mm(s.crest.x),
            quant_mm(s.crest.y),
            quant_mm(s.crest.z),
            quant_mm(s.foot.x),
            quant_mm(s.foot.y),
            quant_mm(s.foot.z),
            quant_mm(s.drop_height),
            quant_mm(s.run_length),
            quant_mm(s.width),
            quant_mm(s.flow_dir.x),
            quant_mm(s.flow_dir.y),
            quant_mm(s.steepness),
            s.lake_outlet ? 1 : 0,
        };
        h = Core::Fnv1a64(q, sizeof(q), h);
    }
    return h;
}

WaterfallDetectKey MakeWaterfallDetectKey(const Luminumbra::Systems::SHIELD_WorldSystem& world,
                                          const WaterfallDetectParams& params) {
    // Eleven floats and one int have stable layout on the supported ABIs.
    // Adding a parameter must update the key builder, equality/hash and table test.
    static_assert(sizeof(WaterfallDetectParams) == 11 * sizeof(float) + sizeof(int),
                  "Update the waterfall cache key and parameter coverage test");
    WaterfallDetectKey key;
    key.seed = world.get_seed();
    const auto& terrain = world.get_params();
    key.terrain_params_hash = World::ComputeTerrainParamsHash(terrain, key.seed);
    key.rivers_enabled = terrain.rivers_enabled;
    key.lakes_enabled = terrain.lakes_enabled;
    key.biomes_enabled = terrain.biomes_enabled;
    key.temperature_frequency_bits = std::bit_cast<std::uint32_t>(terrain.temperature_frequency);
    key.half_extent = params.half_extent;
    key.lattice_step_bits = parameter_bits(params.lattice_step);
    key.min_drop_bits = parameter_bits(params.min_drop);
    key.min_steepness_bits = parameter_bits(params.min_steepness);
    key.max_run_bits = parameter_bits(params.max_run);
    key.river_threshold_bits = parameter_bits(params.river_threshold);
    key.cluster_radius_bits = parameter_bits(params.cluster_radius);
    key.lake_surface_epsilon_bits = parameter_bits(params.lake_surface_epsilon);
    key.lake_outlet_min_drop_bits = parameter_bits(params.lake_outlet_min_drop);
    key.lake_outlet_min_steepness_bits = parameter_bits(params.lake_outlet_min_steepness);
    key.lake_outlet_max_run_bits = parameter_bits(params.lake_outlet_max_run);
    key.min_crest_water_depth_bits = parameter_bits(params.min_crest_water_depth);
    key.water_epoch = world.water_epoch(); // terraform edits re-key
    return key;
}

std::size_t WaterfallSiteCache::KeyHash::operator()(const WaterfallDetectKey& k) const noexcept {
    uint64_t h = Core::kFnv1a64StandardBasis;
    h = Core::Fnv1a64(&k.seed, sizeof(k.seed), h);
    h = Core::Fnv1a64(&k.terrain_params_hash, sizeof(k.terrain_params_hash), h);
    const std::uint8_t gates[]{static_cast<std::uint8_t>(k.rivers_enabled),
                               static_cast<std::uint8_t>(k.lakes_enabled),
                               static_cast<std::uint8_t>(k.biomes_enabled)};
    h = Core::Fnv1a64(gates, sizeof(gates), h);
    h = Core::Fnv1a64(&k.temperature_frequency_bits, sizeof(k.temperature_frequency_bits), h);
    h = Core::Fnv1a64(&k.half_extent, sizeof(k.half_extent), h);
    h = Core::Fnv1a64(&k.lattice_step_bits, sizeof(k.lattice_step_bits), h);
    h = Core::Fnv1a64(&k.min_drop_bits, sizeof(k.min_drop_bits), h);
    h = Core::Fnv1a64(&k.min_steepness_bits, sizeof(k.min_steepness_bits), h);
    h = Core::Fnv1a64(&k.max_run_bits, sizeof(k.max_run_bits), h);
    h = Core::Fnv1a64(&k.river_threshold_bits, sizeof(k.river_threshold_bits), h);
    h = Core::Fnv1a64(&k.cluster_radius_bits, sizeof(k.cluster_radius_bits), h);
    h = Core::Fnv1a64(&k.lake_surface_epsilon_bits, sizeof(k.lake_surface_epsilon_bits), h);
    h = Core::Fnv1a64(&k.lake_outlet_min_drop_bits, sizeof(k.lake_outlet_min_drop_bits), h);
    h = Core::Fnv1a64(
        &k.lake_outlet_min_steepness_bits, sizeof(k.lake_outlet_min_steepness_bits), h);
    h = Core::Fnv1a64(&k.lake_outlet_max_run_bits, sizeof(k.lake_outlet_max_run_bits), h);
    h = Core::Fnv1a64(&k.min_crest_water_depth_bits, sizeof(k.min_crest_water_depth_bits), h);
    h = Core::Fnv1a64(&k.water_epoch, sizeof(k.water_epoch), h); //
    return static_cast<std::size_t>(h);
}

const std::vector<WaterfallSite>&
WaterfallSiteCache::sites_for(const Luminumbra::Systems::SHIELD_WorldSystem& world,
                              const WaterfallDetectParams& params) {
    const WaterfallDetectKey key = MakeWaterfallDetectKey(world, params);
    auto it = m_cache.find(key);
    if (it != m_cache.end()) {
        return it->second;
    }
    // epoch changes create new entries; keep the cache BOUNDED so a
    // terraform-happy session doesn't accumulate stale surveys (each holds a
    // full site vector). Dropping all entries on overflow is fine — the next
    // query recomputes exactly one survey.
    if (m_cache.size() >= 8) {
        m_cache.clear();
    }
    auto [inserted, ok] = m_cache.emplace(key, DetectWaterfalls(world, params));
    (void)ok;
    return inserted->second;
}

WaterfallSheetDefects ClassifyWaterfallSheet(float top_y,
                                             float bed_y,
                                             float live_factor,
                                             std::uint32_t sheet_draws,
                                             bool crest_grid_present,
                                             float live_surface_y) {
    std::uint32_t defects = WATERFALL_SHEET_HEALTHY;
    if (live_factor >= 0.02f && sheet_draws == 0) {
        defects |= WATERFALL_NOT_DRAWN;
    }
    const float supported_y = crest_grid_present ? std::max(bed_y, live_surface_y) : bed_y;
    if (top_y > supported_y + 0.15f) {
        defects |= WATERFALL_SHEET_FLOATING;
    }
    return static_cast<WaterfallSheetDefects>(defects);
}

// the live upstream water factor (see the header contract).
float LiveWaterFactorAt(const Luminumbra::Systems::SHIELD_WorldSystem& world,
                        const WaterfallSite& site,
                        float full_depth) {
    // Geometry is baked at world entry. A water-epoch cache re-key does not
    // replace those vertices. Retire dressing whose generated bank or landing
    // has since been excavated, even if the upstream column is still wet.
    if (site.terrain_anchors_known == 1) {
        for (const auto& anchor : site.terrain_anchors) {
            if (TerrainRemovesAnchor(world, anchor)) {
                return 0.0f;
            }
        }
    }
    // "Unknown" (no streamed grid at the crest) must read NEUTRAL, not
    // extinguished — distant sites keep their authored sheets.
    const auto cell = LiveWaterCellAt(world, site.crest);
    if (!cell) {
        return 1.0f;
    }
    const float terrain = world.GetTerrainHeightAt(site.crest.x, site.crest.z);
    // The water must reach the lip, and a higher neighbouring bed must not
    // masquerade as water. Excavating the bed still starves the old lip.
    const float depth =
        std::min(cell->surface_y - terrain, static_cast<float>(cell->depth_mm) * 0.001f);
    if (full_depth <= 1e-4f)
        return depth > 0.0f ? 1.0f : 0.0f;
    return std::clamp(depth / full_depth, 0.0f, 1.0f);
}

} // namespace Luminumbra::Rendering
