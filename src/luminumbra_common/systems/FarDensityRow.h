#pragma once

#include "world/FarVolume.h"
#include <array>
#include <span>

namespace Luminumbra::Systems {

// One validated tile under the world sampling scope. Rows run along X, then
// Y, then Z. A filtered tap's height and cave cap are independent of Y.
class FarDensityRow {
public:
    explicit FarDensityRow(const SHIELD_WorldSystem& world)
        : world_(world) {}
    static constexpr std::size_t kBatch = 32;
    void Sample(const World::FarVolumePosition& first,
                std::uint32_t spacing,
                World::FarCaveMode mode,
                std::size_t x,
                std::span<const float> heights,
                std::span<World::FarVolumeSample> output);

private:
    const SHIELD_WorldSystem& world_;
    struct Tap {
        float height, cap;
    };
    // Four horizontal quadrature positions per column, including both halos.
    struct Column {
        std::int64_t z = World::kFarVolumeExactCoordinateLimitMeters;
        bool inside_footprint = false;
        std::array<Tap, 4> taps;
    };
    std::array<Column, 131> taps_;
};
} // namespace Luminumbra::Systems
