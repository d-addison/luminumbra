#include "HydroDomain.h"

#include <cmath>
#include <cstdint>
#include <stdexcept>

#include "systems/SHIELD_WorldSystem.h"
#include "world/StationDiscovery.h"

namespace Luminumbra::Tools {
void CheckHydroDomain(const Systems::TerrainGenParams& params,
                      const std::array<double, 2>& origin_m,
                      double reach_m) {
    if (!params.hydro_enabled) {
        return;
    }
    // Keep every binary32 world/cell quotient within +/-2^62, reserving
    // headroom for bilinear neighbours, region origins, halos and cache deltas.
    constexpr float minimum_cell_size = 0x1p-39f; // 2^23 metres / 2^62 cells
    const float cs = params.hydro_cell_size_m;
    if (!std::isfinite(cs) || cs < minimum_cell_size || params.hydro_iterations < 0 ||
        params.hydro_iterations > 512) {
        throw std::runtime_error("hydro cell size or iterations outside supported domain");
    }
    for (const float value : {params.hydro_talus_height,
                              params.hydro_rain_per_sweep,
                              params.hydro_solubility,
                              params.hydro_sediment_capacity,
                              params.hydro_max_offset}) {
        if (!std::isfinite(value) || value < 0) {
            throw std::runtime_error("hydro parameter must be finite and nonnegative");
        }
    }
    for (const float value :
         {params.hydro_thermal_rate, params.hydro_deposition, params.hydro_evaporation}) {
        if (!std::isfinite(value) || value < 0 || value > 1) {
            throw std::runtime_error("hydro rate outside finite unit interval");
        }
    }
    // Mirror SampleHydroOffsetMeters' 64-cell regions and iterations+8 halo.
    // Validate the query box AND the no-hydro bake positions before constructing
    // the world. Those positions feed the terrain samplers. At most 1104^2
    // cells per bake (64 + 2 * (512 + 8)), with arithmetic inside int range.
    constexpr std::int64_t region_cells = 64;
    const std::int64_t halo = params.hydro_iterations + 8;
    constexpr double bound = static_cast<double>(world::kStationHorizontalBoundMm) / 1000;
    const auto region_origin = [](std::int64_t cell) {
        return (cell / region_cells - (cell % region_cells < 0 ? 1 : 0)) * region_cells;
    };
    for (const double origin : origin_m) {
        const float lower = static_cast<float>(origin - reach_m) / cs;
        const float upper = static_cast<float>(origin + reach_m) / cs;
        constexpr double cell_bound = 0x1p62;
        if (!std::isfinite(lower) || !std::isfinite(upper) || lower < -cell_bound ||
            upper > cell_bound) {
            throw std::runtime_error("hydro query outside cell coordinate domain");
        }
        const auto first = static_cast<std::int64_t>(std::floor(lower));
        const auto last = static_cast<std::int64_t>(std::floor(upper));
        const auto padded_first = region_origin(first) - halo;
        const auto padded_last = region_origin(last + 1) + region_cells - 1 + halo;
        const float first_m = static_cast<float>(padded_first) * cs;
        const float last_m = static_cast<float>(padded_last) * cs;
        if (!std::isfinite(first_m) || !std::isfinite(last_m) || first_m < -bound ||
            last_m > bound) {
            throw std::runtime_error("hydro region and halo outside horizontal domain");
        }
    }
}

} // namespace Luminumbra::Tools
