#pragma once

#include "world/FarVolume.h"
#include <array>
#include <cstdint>
#include <optional>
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

    // Surface materials looked up rather than answered from the column.
    std::uint64_t MaterialLookups() const {
        return material_lookups_;
    }
    // Batches in a tier that samples cave noise, and those of them in which no
    // position was deep enough for the noise to reach its density.
    std::uint64_t NoiseBatches() const {
        return noise_batches_;
    }
    std::uint64_t SkippedNoiseBatches() const {
        return skipped_noise_batches_;
    }

private:
    // What every cached column depends on besides its own position. Any change
    // drops all of them. The generation moves with every seed or parameter change.
    struct Key {
        std::uint64_t world_generation = 0;
        std::int64_t origin_x = 0;
        std::uint32_t spacing = 0;
        World::FarCaveMode mode{};
        bool operator==(const Key&) const = default;
    };
    std::uint8_t SurfaceMaterial(std::size_t column, float x, std::int64_t z, float height);

    const SHIELD_WorldSystem& world_;
    std::optional<Key> key_;
    std::uint64_t material_lookups_ = 0;
    std::uint64_t noise_batches_ = 0, skipped_noise_batches_ = 0;
    struct Tap {
        float height, cap;
    };
    // Four horizontal quadrature positions per column, including both halos.
    struct Column {
        std::int64_t z = World::kFarVolumeExactCoordinateLimitMeters;
        bool inside_footprint = false;
        std::array<Tap, 4> taps;
        // The surface material reads x, z and the column height, never Y.
        std::int64_t material_z = World::kFarVolumeExactCoordinateLimitMeters;
        std::uint32_t material_height_bits = 0;
        std::uint8_t material = 0;
    };
    std::array<Column, 131> taps_;
};
} // namespace Luminumbra::Systems
