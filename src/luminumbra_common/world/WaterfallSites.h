#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include <glm/glm.hpp>

namespace Luminumbra::Systems {
class SHIELD_WorldSystem;
}

namespace Luminumbra::World {

// Pure generated-world detection shared by simulation admission and rendering.
// Defaults survey a fixed lattice; edits and live water never affect the sites.
struct WaterfallSite {
    // World-space crest (lip) of the fall: the river column at the top of the
    // drop, y = the terrain surface height there.
    glm::vec3 crest{0.0f};
    // World-space foot of the fall: the plunge point at the bottom of the drop
    // (the lip advanced downstream by the detected run, y = the lower surface).
    glm::vec3 foot{0.0f};
    // Total vertical drop in metres (crest.y - foot.y, > 0).
    float drop_height = 0.0f;
    // Horizontal channel run the drop spans (metres) — the sheet length.
    float run_length = 0.0f;
    // Estimated channel width at the lip (metres) from the river-influence band.
    float width = 0.0f;
    // Unit downhill flow azimuth in the XZ plane (crest -> foot direction).
    glm::vec2 flow_dir{0.0f, 0.0f};
    // Mean slope across the drop (drop_height / run_length), the "steepness".
    float steepness = 0.0f;
    // Creation source: false = river-course lip (steep drop in the river channel);
    // true = perched-lake/tarn OUTLET (a rim dropoff where the lake spills over).
    // Diagnostic only (NOT hashed) — both kinds bake the same sheet dressing.
    bool lake_outlet = false;
    // Original terrain support for baked dressing, below the generated crest
    // and landing. Not part of the site hash or any simulation/save format.
    // Synthetic sites may omit support; unknown support never removes dressing.
    std::array<glm::vec3, 2> terrain_anchors{};
    // Fixed-width presence word avoids optional's indeterminate payload/padding
    // in the existing byte-equality diagnostic. Only 0 (unknown) and 1 are produced.
    std::uint32_t terrain_anchors_known = 0;
};

// Crest water depth (m) at which a sheet reads as a full waterfall: the live-factor
// ramp reaches 1 here, and the survey ranks crests at least this deep first.
inline constexpr float kWaterfallFullCrestDepth = 0.25f;

// Fixed detection parameters (PINNED — changing these changes the site set and
// is a deliberate gate update the baseline, exactly like the river PV band). Defaults are
// tuned for the shipped mountains preset (rivers enabled, channel carved toward
// SEA_LEVEL through sloped terrain).
// Every new output-affecting field must also enter WaterfallDetectKey, its
// equality/hash, and MakeWaterfallDetectKey. The builder guards the field count.
struct WaterfallDetectParams {
    float lattice_step = 4.0f;     // sample spacing (m); matches the river atlas step
    float min_drop = 3.0f;         // minimum vertical drop (m) to count as a fall
    float min_steepness = 0.45f;   // minimum drop/run slope (a near-cliff in the channel)
    float max_run = 16.0f;         // longest downstream run scanned for a drop (m)
    float river_threshold = 0.05f; // RiverInfluenceAt above this == on the river course
    float cluster_radius = 24.0f;  // de-dup radius (m): lips within this collapse to one site
    int half_extent = 768;         // analysis window half-extent (m) around the origin
    // --- Lake / tarn OUTLET detection ---
    // A perched lake (WaterLevelAt > SEA_LEVEL) that spills over its rim down a
    // slope creates a waterfall at the rim. A lake cell qualifies as an outlet
    // crest when an OUTSIDE neighbour (not itself in the lake) has terrain that
    // falls >= lake_outlet_min_drop below the lake surface within a short
    // downhill run. Tuned so only true rim dropoffs qualify, not gentle shores.
    float lake_surface_epsilon =
        0.25f; // WaterLevelAt must exceed SEA_LEVEL by this to be "in a lake"
    float lake_outlet_min_drop = 3.0f;       // min terrain fall below lake surface at the rim (m)
    float lake_outlet_min_steepness = 0.40f; // min drop/run slope of the rim dropoff
    float lake_outlet_max_run = 20.0f;       // longest downhill run scanned past the rim (m)
    // Admission requires 0.05 m of generated crest water; the separate live-factor
    // ramp still reaches full strength at 0.25 m. Shallow wet lips remain drawable.
    float min_crest_water_depth = 0.05f;
};

// Upper bound on the survey lattice. DetectWaterfalls visits side * side samples per pass,
// so the per-axis bound is what keeps an extreme half_extent with a small step from running
// for hours or exhausting memory. 4096 per axis (about 16.8M samples) is roughly 113 times
// the shipped default (385 by 385) and still admits the 0.5 m minimum step at the default
// 768 m half extent (3073 by 3073).
inline constexpr std::int64_t kMaxWaterfallLatticeSide = 4096;
inline constexpr std::int64_t kMaxWaterfallLatticeSamples =
    kMaxWaterfallLatticeSide * kMaxWaterfallLatticeSide;

// Square survey lattice over [-half_extent, +half_extent] on both axes. Sample i sits at
// -half_extent + i * step for i in [0, side), so the last sample never passes +half_extent
// and lies less than one step short of it. `step` is the EFFECTIVE spacing: callers must
// use it, not the requested one, because it can be larger than requested.
struct WaterfallLattice {
    float step = 4.0f;
    int half = 0;
    int side = 1;
};

// Validates the spacing and counts the samples with floating-point division, so any step
// (not just integral ones) surveys the requested window. A non-finite step falls back to
// the default spacing, a step below 0.5 m is raised to 0.5 m, and a negative half extent is
// 0. The lattice never exceeds kMaxWaterfallLatticeSamples: when the requested step would
// need more, the step is raised to the smallest float at least as large as the request that
// fits, so the whole window is still surveyed (never truncated), just more coarsely.
WaterfallLattice MakeWaterfallLattice(int half_extent, float lattice_step);

// Optional observation of what DetectWaterfalls actually surveyed: the lattice it used and the
// number of lattice samples visited by the river pass and by the lake-outlet pass (a pass
// that is disabled for the world visits none).
struct WaterfallSurveyStats {
    WaterfallLattice lattice{};
    std::int64_t river_samples = 0;
    std::int64_t lake_samples = 0;
};

// Returns the full unfiltered site vector in quantised (x, z, y) order.
// `stats`, when given, is overwritten with the survey the call performed.
std::vector<WaterfallSite> DetectWaterfalls(const Systems::SHIELD_WorldSystem& world,
                                            const WaterfallDetectParams& params = {},
                                            WaterfallSurveyStats* stats = nullptr);

} // namespace Luminumbra::World
