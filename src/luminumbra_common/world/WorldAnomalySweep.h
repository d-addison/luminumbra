#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace Luminumbra::Systems {
class SHIELD_WorldSystem;
}

namespace Luminumbra::world {

// Diagnostic-only limits, independent of streaming, simulation and persistence.
inline constexpr std::size_t kSweepMaxSamplesPerClass = 16;
inline constexpr std::size_t kSweepMaxCandidatesPerClass = 4096;
inline constexpr std::size_t kSweepMaxCatalogueCells = 4096;
inline constexpr std::size_t kSweepMaxDensitySamples = 262144;
inline constexpr std::size_t kSweepMaxPropAnchors = 2;
inline constexpr std::size_t kSweepMaxPropsPerAnchor = 65536;
// A prop producer must bound its own placement queries by this additional limit
// per anchor. Thus total density work is at most 3 * kSweepMaxDensitySamples.
inline constexpr double kSweepPropRadiusM = 48.0;
inline constexpr double kSweepColumnStepM = 0.25;
inline constexpr double kSweepColumnDepthM = 64.0;
inline constexpr double kSweepColumnAboveM = 8.0;
inline constexpr double kSweepPropSearchAboveM = 64.0;
inline constexpr int kSweepRefinementSteps = 16;

struct SweepOptions {
    int seed = 424242;
    std::size_t samples_per_class = 4;
    double extent_m = 4096.0;
    std::size_t candidate_pool_per_class = 256;
    double floating_tolerance_m = 0.5;
    double buried_tolerance_m = 0.75;
    double thin_roof_threshold_m = 1.0;
    double lod_seam_tolerance_m = 0.25;
    // Keep a regression pool fixed across builds without changing the world's seed.
    std::optional<int> sampling_seed = std::nullopt;
};

struct SweepProp {
    std::string kind;
    double x = 0, y = 0, z = 0;
    double base_offset_m = 0; // positive intended settle depth: y + offset = base
};

struct SweepSurfaceBreak {
    bool found = false;
    double x = 0, z = 0, radius = 0, depth = 0;
};

// Pure callbacks, invoked synchronously with bounded work, never on a tick path.
// Required: height, coarse_height, density. Missing optional providers are reported.
// The caller retains the world and its immutable generation epoch throughout RunSweep.
// The prop producer returns at most kSweepMaxPropsPerAnchor placements and performs
// at most kSweepMaxDensitySamples density queries per call (including rejected props).
struct SweepSource {
    std::function<double(double, double)> height;
    std::function<double(double, double, int)> coarse_height;
    std::function<double(double, double, double)> density;
    // Band-limited volume density at (x,y,z), given exact column height and tier spacing.
    std::function<double(double, double, double, double, int)> volume_density;
    std::function<double(double, double)> water_level;
    std::function<std::uint8_t(double, double)> biome_id;
    std::function<SweepSurfaceBreak(int, int)> surface_break;
    std::function<std::vector<SweepProp>(double, double)> props;
    double surface_break_cell_size_m = 0;
    bool biomes_enabled = false;
};

// One seam crack probe: the fine-tier vertex at (x, z) is compared with the coarser
// owner (or, for the live handover, with full-resolution terrain).
struct SweepSeamProbe {
    double x = 0, z = 0;
    int fine_step = 0;
    bool along_x = false;         // shared edge runs along X, so neighbours differ in X
    bool full_resolution = false; // compare full-resolution terrain with the far tier
    std::string detail;
};

// Legacy far-LOD ownership probes for one camera, from the renderer's own admission rule
// (FarLodStore.h): one probe per shared region edge where the F1/F2 owner changes, at the
// odd fine vertex nearest the camera, plus the live/far handover at the inner clip radius.
std::vector<SweepSeamProbe> PlanLegacySeamProbes(double camera_x, double camera_z);

struct SweepSample {
    double x = 0, z = 0;
    double radius_m = 0;
    double depth_m = 0;
    double camera_ground_m = 0; // terrain at a LOD camera, independent of the probed seam
};

struct SweepClassResult {
    std::string class_id;
    std::size_t examined = 0;
    std::size_t selected = 0;
    std::string skipped_reason;
    std::vector<SweepSample> samples;
};

struct SweepFinding {
    std::string class_id;
    std::size_t sample_index = 0;
    std::string check_id;
    double x = 0, y = 0, z = 0;
    double measured_m = 0, threshold_m = 0;
    std::string detail;
    bool no_ground_found = false;
    double fine_height_m = 0, coarse_height_m = 0; // seam checks only
};

struct SweepSkip {
    std::string class_id;
    std::string reason;
};

struct SweepReport {
    SweepOptions options;
    std::vector<SweepClassResult> classes;
    std::vector<SweepFinding> findings;
    std::vector<SweepSkip> skipped_classes;
    std::size_t density_samples = 0;
    std::size_t prop_anchors = 0;
    std::size_t props_checked = 0;
};

// Selection order and rules:
// steep_slope: seeded integer-metre pool, central differences at +/-4 m;
// descending squared slope, ties signed X/Z. cave_mouth: catalogue cells in Z/X
// order, capped at kSweepMaxCatalogueCells, descending radius+depth, ties cell Z/X.
// water_edge: seeded 32 m axis pairs crossing positive water depth to dry terrain,
// 16 bisections; rivers and lakes deliberately share this class. biome_border:
// seeded 32 m axis pairs with different valid biome IDs, 16 bisections.
// lod_seam: seeded camera anchors; each selected anchor probes the shared 512 m region
// edges where the renderer's F1/F2 ownership actually changes, the live/F1 handover at
// the inner clip radius, and each adjacent volumetric tier radius (see
// PlanLegacySeamProbes). Edges between regions of the same owner are not seams and are
// not probed. Odd fine vertices on a shared edge compare against interpolated coarse
// endpoints, allowing the upper tile's skirt. Volumetric proxies compare the first
// vertical zero crossings of both tier fields at the same X/Z. The volume mesh check is
// explicitly skipped. Counts refer to camera anchors.
// Roof checks scan one column per sample and two extra seeded columns inside each
// cave footprint. Only the first sky-facing solid layer can be a thin roof.
// Prop checks cover the first kSweepMaxPropAnchors non-LOD samples, with coverage
// truncation reported. Every scan and allocation is capped by the limits above.
// Invalid options/providers or non-finite query outputs throw; density exhaustion
// returns a partial report with an explicit skipped_classes entry.
void ValidateSweepOptions(const SweepOptions& options);
SweepSource MakeSweepSource(const Systems::SHIELD_WorldSystem& world);
SweepReport RunSweep(const SweepSource& source, const SweepOptions& options);
// Holds the world's public generation scope for the complete sweep. Optional prop
// callbacks must use the same world without acquiring that non-recursive scope.
SweepReport RunSweep(const Systems::SHIELD_WorldSystem& world,
                     const SweepOptions& options,
                     const std::function<std::vector<SweepProp>(double, double)>& props = {});
std::string ToJson(const SweepReport& report);
std::string ToSummary(const SweepReport& report);

} // namespace Luminumbra::world
