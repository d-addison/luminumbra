#pragma once

#include <array>

namespace Luminumbra::Systems {
struct TerrainGenParams;
}

namespace Luminumbra::Tools {
// Call before world construction with a validated finite horizontal query box.
// Checks active hydro parameters and the cell, region and halo coordinate domain.
// Disabled hydro is ignored. Throws std::runtime_error on an unsupported domain.
void CheckHydroDomain(const Systems::TerrainGenParams& params,
                      const std::array<double, 2>& origin_m,
                      double reach_m);
} // namespace Luminumbra::Tools
