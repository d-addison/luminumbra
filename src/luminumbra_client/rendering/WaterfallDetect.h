#pragma once

#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/WaterfallSites.h"

#include <array>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include <glm/glm.hpp>

namespace Luminumbra::Rendering {

using World::DetectWaterfalls;
using World::WaterfallDetectParams;
using World::WaterfallSite;

// Stable, hashable key for the per-world site cache: the world seed plus the
// (quantized) detection window. Two SHIELD_WorldSystems built from the same
// seed/params produce the same key -> the same cached site set.
struct WaterfallDetectKey {
    int seed = 0;
    int half_extent = 0;
    int lattice_step_milli = 0;
    int min_drop_milli = 0;
    int min_steepness_milli = 0;
    // terraform bed edits advance the sim's water epoch; folding it
    // here makes a dammed/dug river trigger ONE bounded re-survey (a new cache
    // entry) instead of per-frame re-detection or a stale-forever site set.
    std::uint64_t water_epoch = 0;

    bool operator==(const WaterfallDetectKey& o) const {
        return seed == o.seed && half_extent == o.half_extent &&
               lattice_step_milli == o.lattice_step_milli && min_drop_milli == o.min_drop_milli &&
               min_steepness_milli == o.min_steepness_milli && water_epoch == o.water_epoch;
    }
};

// FNV-1a hash of the quantized site fields, order-preserving. The determinism
// surface the WaterfallVisual gate asserts (same seed -> same hash).
uint64_t HashWaterfallSites(const std::vector<WaterfallSite>& sites);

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
                        float full_depth = 0.25f);

// Per-world cache: detection is computed once per (seed, window) and reused for
// every subsequent query (camera/frame independent — regression review). Render-side,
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
// key derivation is a pure function of the seed/window).
WaterfallDetectKey MakeWaterfallDetectKey(const Luminumbra::Systems::SHIELD_WorldSystem& world,
                                          const WaterfallDetectParams& params);

} // namespace Luminumbra::Rendering
