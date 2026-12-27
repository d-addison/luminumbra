#pragma once

// Land looks of a generated world: the windows around the start and further starts, measured
// with LandLook.h.

#include "LandLook.h"
#include "TerrainAnalysis.h"

#include <filesystem>

namespace Luminumbra::World::Look {

using Generator = Analysis::Generator;

inline constexpr int kHalfExtentM = 1024; // a window reaches this far each way from its start
inline constexpr int kPitchM = 8;
inline constexpr int kProbeM =
    1; // spacing of the height probes along a cell edge: the body's lattice
inline constexpr int kWaterProbeM = 2; // spacing of the probes that look for water along an edge
static_assert(kPitchM % kProbeM == 0 && kWaterProbeM % kProbeM == 0);

// The spawn and the first viable ground to each side of it, a fixed far step away.
std::vector<Vec2> Starts(const Generator& world);

// The ground around one start, a plain grid with the start in its middle.
Grid SampleWindow(const Generator& world, Vec2 start);

// One row for each start of a world: the metrics of Measure, plus preset, seed and start index.
std::vector<nlohmann::json> Rows(const Generator& world, const Params& params);

// The rows of one preset file over several seeds, measured on up to `workers` threads. Each row
// also names its preset and seed. The order is the seeds', then the starts'.
std::vector<nlohmann::json> PresetRows(const std::filesystem::path& preset_file,
                                       const std::vector<int>& seeds,
                                       const Params& params,
                                       unsigned workers);

} // namespace Luminumbra::World::Look
