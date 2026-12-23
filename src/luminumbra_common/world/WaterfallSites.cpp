#include "WaterfallSites.h"
#include "../systems/SHIELD_WorldSystem.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace Luminumbra::World {
namespace {

// Stable quantization helpers (mm grid) so the determinism hash is robust to
// the last float bit but still discriminates real position differences.
int32_t quant_mm(float metres) {
    return static_cast<int32_t>(std::lround(static_cast<double>(metres) * 1000.0));
}

// A lip candidate emitted by the scan before de-duplication.
struct LipCandidate {
    glm::vec3 crest{0.0f};
    glm::vec3 foot{0.0f};
    float drop = 0.0f;
    float run = 0.0f;
    float width = 0.0f;
    glm::vec2 flow{0.0f, 0.0f};
    float steepness = 0.0f;
    bool lake_outlet = false;
};

} // namespace

WaterfallLattice MakeWaterfallLattice(int half_extent, float lattice_step) {
    constexpr float kMinStep = 0.5f;
    constexpr double kMaxSide = static_cast<double>(kMaxWaterfallLatticeSide);
    static_assert(kMaxWaterfallLatticeSide <= std::numeric_limits<int>::max());
    WaterfallLattice lattice;
    lattice.step = std::isfinite(lattice_step) ? std::max(kMinStep, lattice_step)
                                               : WaterfallDetectParams{}.lattice_step;
    lattice.half = std::max(0, half_extent);
    const double span = 2.0 * static_cast<double>(lattice.half);
    const auto count_for = [span](float step) {
        return std::floor(span / static_cast<double>(step)) + 1.0;
    };
    if (count_for(lattice.step) > kMaxSide) {
        // count <= kMaxSide holds exactly when span / step < kMaxSide, so start at the
        // rounded threshold and advance one float at a time until it fits.
        lattice.step = std::max(lattice.step, static_cast<float>(span / kMaxSide));
        while (count_for(lattice.step) > kMaxSide) {
            lattice.step = std::nextafter(lattice.step, std::numeric_limits<float>::infinity());
        }
    }
    lattice.side = static_cast<int>(count_for(lattice.step));
    return lattice;
}

std::vector<WaterfallSite> DetectWaterfalls(const Luminumbra::Systems::SHIELD_WorldSystem& world,
                                            const WaterfallDetectParams& params,
                                            WaterfallSurveyStats* stats) {
    std::vector<WaterfallSite> sites;
    const WaterfallLattice lattice = MakeWaterfallLattice(params.half_extent, params.lattice_step);
    if (stats != nullptr) {
        *stats = WaterfallSurveyStats{};
        stats->lattice = lattice;
    }

    // Rivers and lake outlets are independent sources of waterfall lips.
    if (!world.get_params().rivers_enabled && !world.get_params().lakes_enabled) {
        return sites;
    }

    const float step = lattice.step;
    const int half = lattice.half;
    const int side = lattice.side;

    std::vector<LipCandidate> lips;

    // --- 1. Scan the river course for steep downstream drops. -------------
    // At each river cell, descend along the local height gradient over a short
    // run. If the channel surface drops >= min_drop with slope >= min_steepness
    // over that run, the cell is a waterfall lip. PURE: every value is a
    // function of (seed, params) via RiverInfluenceAt + GetTerrainHeightAt.
    if (world.get_params().rivers_enabled) {
        for (int zi = 0; zi < side; ++zi) {
            if (stats != nullptr) {
                stats->river_samples += side;
            }
            const float cz = static_cast<float>(-half) + static_cast<float>(zi) * step;
            for (int xi = 0; xi < side; ++xi) {
                const float cx = static_cast<float>(-half) + static_cast<float>(xi) * step;

                const float influence = world.RiverInfluenceAt(cx, cz);
                if (influence <= params.river_threshold) {
                    continue;
                }

                const float h0 = world.GetTerrainHeightAt(cx, cz);

                // Downhill gradient (central difference over one lattice step). The
                // flow heads toward the lower neighbour; a nearly flat column has no
                // fall.
                const float hxp = world.GetTerrainHeightAt(cx + step, cz);
                const float hxn = world.GetTerrainHeightAt(cx - step, cz);
                const float hzp = world.GetTerrainHeightAt(cx, cz + step);
                const float hzn = world.GetTerrainHeightAt(cx, cz - step);
                glm::vec2 grad((hxp - hxn), (hzp - hzn)); // points uphill scaled by 2*step
                const float grad_len = std::sqrt(grad.x * grad.x + grad.y * grad.y);
                if (grad_len < 1e-4f) {
                    continue;
                }
                // Downhill unit direction.
                const glm::vec2 down(-grad.x / grad_len, -grad.y / grad_len);

                // Walk downstream until the cumulative drop qualifies, the river
                // course ends, or we exceed max_run.
                const int max_steps = std::max(1, static_cast<int>(params.max_run / step));
                float run = 0.0f;
                float prev_h = h0;
                float best_drop = 0.0f;
                float best_run = 0.0f;
                glm::vec3 best_foot(cx, h0, cz);
                for (int s = 1; s <= max_steps; ++s) {
                    const float sx = cx + down.x * step * static_cast<float>(s);
                    const float sz = cz + down.y * step * static_cast<float>(s);
                    const float hs = world.GetTerrainHeightAt(sx, sz);
                    // Must keep descending; an uphill sample ends the run.
                    if (hs > prev_h + 0.05f) {
                        break;
                    }
                    run += step;
                    const float drop = h0 - hs;
                    if (drop > best_drop) {
                        best_drop = drop;
                        best_run = run;
                        best_foot = glm::vec3(sx, hs, sz);
                    }
                    prev_h = hs;
                    // Stop scanning once we have a clearly qualifying drop so the
                    // run measures the cliff, not the whole valley descent.
                    if (best_drop >= params.min_drop && best_run > 0.0f) {
                        const float slope_now = best_drop / std::max(best_run, step);
                        if (slope_now >= params.min_steepness) {
                            break;
                        }
                    }
                }

                if (best_drop < params.min_drop || best_run <= 0.0f) {
                    continue;
                }
                const float steepness = best_drop / std::max(best_run, step);
                if (steepness < params.min_steepness) {
                    continue;
                }

                LipCandidate lip;
                lip.crest = glm::vec3(cx, h0, cz);
                lip.foot = best_foot;
                lip.drop = best_drop;
                lip.run = best_run;
                lip.steepness = steepness;
                lip.flow = down;
                // Channel width estimate: the influence band scaled by the carve
                // footprint (a centre column influence ~1 is the widest). Clamp to a
                // sane visual range so the sheet stays a channel, not a wall.
                lip.width = std::clamp(2.0f + influence * 6.0f, 2.0f, 12.0f);
                lips.push_back(lip);
            }
        }
    }

    // --- 1b. Scan perched-lake / tarn RIMS for spill (outlet) dropoffs. ---
    // Waterfalls also form when a lake spills over its rim. A cell that is
    // INSIDE a perched lake (WaterLevelAt >
    // SEA_LEVEL) whose downhill direction leaves the lake and FALLS away below the
    // lake surface over a short run is a spill point — a waterfall crest at the
    // rim. PURE: every value is a function of (seed, params) via WaterLevelAt +
    // GetTerrainHeightAt. Only runs when lakes are enabled (else byte-zero work).
    if (world.get_params().lakes_enabled) {
        const float lake_eps = std::max(0.0f, params.lake_surface_epsilon);
        const int lake_max_steps = std::max(1, static_cast<int>(params.lake_outlet_max_run / step));
        for (int zi = 0; zi < side; ++zi) {
            if (stats != nullptr) {
                stats->lake_samples += side;
            }
            const float cz = static_cast<float>(-half) + static_cast<float>(zi) * step;
            for (int xi = 0; xi < side; ++xi) {
                const float cx = static_cast<float>(-half) + static_cast<float>(xi) * step;

                // Must be inside (or at the surface of) a perched lake.
                const float lake_surface = world.WaterLevelAt(cx, cz);
                if (lake_surface <= Luminumbra::SEA_LEVEL + lake_eps) {
                    continue;
                }

                // Downhill terrain gradient (central difference). Points uphill.
                const float hxp = world.GetTerrainHeightAt(cx + step, cz);
                const float hxn = world.GetTerrainHeightAt(cx - step, cz);
                const float hzp = world.GetTerrainHeightAt(cx, cz + step);
                const float hzn = world.GetTerrainHeightAt(cx, cz - step);
                glm::vec2 grad((hxp - hxn), (hzp - hzn));
                const float grad_len = std::sqrt(grad.x * grad.x + grad.y * grad.y);
                if (grad_len < 1e-4f) {
                    continue; // flat lake interior — no spill direction
                }
                const glm::vec2 down(-grad.x / grad_len, -grad.y / grad_len);

                // The immediate downhill neighbour must leave the lake (be OUTSIDE
                // this lake basin), otherwise we are still in the lake interior.
                const float nx = cx + down.x * step;
                const float nz = cz + down.y * step;
                const float neigh_surface = world.WaterLevelAt(nx, nz);
                const bool neigh_outside =
                    neigh_surface <= Luminumbra::SEA_LEVEL + lake_eps ||
                    neigh_surface < lake_surface - 0.05f; // a lower water body downstream
                if (!neigh_outside) {
                    continue;
                }

                // Walk downhill past the rim; measure how far the terrain falls
                // below the lake surface (the spill drop). Require a steep dropoff.
                float run = 0.0f;
                float prev_h = lake_surface;
                float best_drop = 0.0f;
                float best_run = 0.0f;
                glm::vec3 best_foot(cx, lake_surface, cz);
                for (int s = 1; s <= lake_max_steps; ++s) {
                    const float sx = cx + down.x * step * static_cast<float>(s);
                    const float sz = cz + down.y * step * static_cast<float>(s);
                    const float hs = world.GetTerrainHeightAt(sx, sz);
                    if (hs > prev_h + 0.05f) {
                        break; // climbing again — past the dropoff
                    }
                    run += step;
                    const float drop = lake_surface - hs;
                    if (drop > best_drop) {
                        best_drop = drop;
                        best_run = run;
                        best_foot = glm::vec3(sx, hs, sz);
                    }
                    prev_h = hs;
                    if (best_drop >= params.lake_outlet_min_drop && best_run > 0.0f) {
                        const float slope_now = best_drop / std::max(best_run, step);
                        if (slope_now >= params.lake_outlet_min_steepness) {
                            break;
                        }
                    }
                }

                if (best_drop < params.lake_outlet_min_drop || best_run <= 0.0f) {
                    continue;
                }
                const float steepness = best_drop / std::max(best_run, step);
                if (steepness < params.lake_outlet_min_steepness) {
                    continue;
                }

                LipCandidate lip;
                // Crest sits at the lake surface at the rim (connected upstream).
                lip.crest = glm::vec3(cx, lake_surface, cz);
                lip.foot = best_foot;
                lip.drop = best_drop;
                lip.run = best_run;
                lip.steepness = steepness;
                lip.flow = down;
                lip.width = 4.0f; // a lake outlet reads as a modest channel
                lip.lake_outlet = true;
                lips.push_back(lip);
            }
        }
    }

    if (lips.empty()) {
        return sites;
    }

    // --- 1c. CONNECT each lip to the generated water surfaces. -----
    // Upstream: pin the crest Y to the UPSTREAM water surface (river/lake) at the
    // lip so the sheet starts AT the water, not the bare channel floor. For lake
    // outlets the crest Y is already the lake surface; for river lips this lifts
    // the crest from the carved channel floor to the river/sea surface.
    // Downstream: raise the foot Y to max(terrain, WaterLevelAt(foot)) so when the
    // fall lands in an existing river/lake/sea the sheet reaches that surface.
    // NOTE: where the foot is dry we leave it at terrain — auto-creating a plunge
    // POOL (new standing water) would be a sim/world_hash-affecting change and is
    // not part of generated site detection.
    std::erase_if(lips, [&](const LipCandidate& lip) {
        const float crest_water = world.WaterLevelAt(lip.crest.x, lip.crest.z);
        const float crest_bed = world.GetTerrainHeightAt(lip.crest.x, lip.crest.z);
        return crest_water - crest_bed < params.min_crest_water_depth;
    });
    for (LipCandidate& lip : lips) {
        const float crest_water = world.WaterLevelAt(lip.crest.x, lip.crest.z);
        lip.crest.y = std::max(lip.crest.y, crest_water);
        const float foot_water = world.WaterLevelAt(lip.foot.x, lip.foot.z);
        lip.foot.y = std::max(lip.foot.y, foot_water);
        // Recompute drop after the surface connection (clamp non-negative).
        lip.drop = std::max(0.0f, lip.crest.y - lip.foot.y);
    }

    // --- 2. De-duplicate lips into discrete sites. -----------------------
    // Greedy clustering by crest proximity: process lips in a DETERMINISTIC
    // order (steepest drop first, ties broken by quantized position), and emit a
    // site only when its crest is farther than cluster_radius from every
    // already-emitted site crest. The steepest lip in a cluster wins (it is the
    // true cliff face). This is order-stable: the sort key is a pure function of
    // the lip fields.
    std::stable_sort(lips.begin(), lips.end(), [](const LipCandidate& a, const LipCandidate& b) {
        if (a.drop != b.drop)
            return a.drop > b.drop;
        const int32_t ax = quant_mm(a.crest.x), bx = quant_mm(b.crest.x);
        if (ax != bx)
            return ax < bx;
        const int32_t az = quant_mm(a.crest.z), bz = quant_mm(b.crest.z);
        if (az != bz)
            return az < bz;
        const int32_t ay = quant_mm(a.crest.y), by = quant_mm(b.crest.y);
        if (ay != by)
            return ay < by;
        if (a.lake_outlet != b.lake_outlet)
            return !a.lake_outlet;
        const int32_t afx = quant_mm(a.foot.x), bfx = quant_mm(b.foot.x);
        if (afx != bfx)
            return afx < bfx;
        const int32_t afz = quant_mm(a.foot.z), bfz = quant_mm(b.foot.z);
        if (afz != bfz)
            return afz < bfz;
        const int32_t afy = quant_mm(a.foot.y), bfy = quant_mm(b.foot.y);
        if (afy != bfy)
            return afy < bfy;
        const int32_t arun = quant_mm(a.run), brun = quant_mm(b.run);
        if (arun != brun)
            return arun < brun;
        const int32_t aw = quant_mm(a.width), bw = quant_mm(b.width);
        if (aw != bw)
            return aw < bw;
        return quant_mm(a.steepness) < quant_mm(b.steepness);
    });

    const float cluster_r2 = params.cluster_radius * params.cluster_radius;
    for (const LipCandidate& lip : lips) {
        // Surface connection can flatten a lip (foot water meets crest water) — a
        // sheet with no real fall would render as a degenerate quad; drop it.
        if (lip.drop < params.min_drop) {
            continue;
        }
        bool merged = false;
        for (const WaterfallSite& existing : sites) {
            const float dx = existing.crest.x - lip.crest.x;
            const float dz = existing.crest.z - lip.crest.z;
            if (dx * dx + dz * dz <= cluster_r2) {
                merged = true;
                break;
            }
        }
        if (merged) {
            continue;
        }
        WaterfallSite site;
        site.crest = lip.crest;
        site.foot = lip.foot;
        site.drop_height = lip.drop;
        site.run_length = lip.run;
        site.width = lip.width;
        site.flow_dir = lip.flow;
        site.steepness = lip.steepness;
        site.lake_outlet = lip.lake_outlet;
        site.terrain_anchors = std::array{
            Vec3(lip.crest.x,
                 world.GetTerrainHeightAt(lip.crest.x, lip.crest.z) - 0.5f,
                 lip.crest.z),
            Vec3(lip.foot.x, world.GetTerrainHeightAt(lip.foot.x, lip.foot.z) - 0.5f, lip.foot.z)};
        site.terrain_anchors_known = 1;
        sites.push_back(site);
    }

    // --- 3. Final stable spatial ordering. -------------------------------
    // Sort the emitted sites by quantized (x, z, y) so the returned vector is
    // byte-identical across runs regardless of the scan/cluster traversal.
    std::sort(sites.begin(), sites.end(), [](const WaterfallSite& a, const WaterfallSite& b) {
        const int32_t ax = quant_mm(a.crest.x), bx = quant_mm(b.crest.x);
        if (ax != bx)
            return ax < bx;
        const int32_t az = quant_mm(a.crest.z), bz = quant_mm(b.crest.z);
        if (az != bz)
            return az < bz;
        return quant_mm(a.crest.y) < quant_mm(b.crest.y);
    });

    return sites;
}

} // namespace Luminumbra::World
