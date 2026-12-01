#pragma once

#include "../../../include/luminumbra/core/Types.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>

namespace Luminumbra {

// Area-conservative depth remap for the bounded power-of-two water grids (at
// most 4,096 source/destination cells). Refinement replicates depth, not volume.
// Coarsening averages covered cells, carrying remainders in z-major order so the
// total rounds once to the nearest destination-cell mm volume (ties upward).
// The unavoidable error is at most half that quantum; representable volumes are
// exact. Beds are elevations and retain their separate interpolation rule.
inline bool ResampleWaterDepths(std::span<const std::int32_t> source,
                                int source_resolution,
                                std::span<std::int32_t> destination,
                                int destination_resolution) {
    const auto supported = [](int resolution) {
        return resolution > 1 && resolution <= 64 && 64 % resolution == 0;
    };
    if (!supported(source_resolution) || !supported(destination_resolution) ||
        source.size() != static_cast<std::size_t>(source_resolution * source_resolution) ||
        destination.size() !=
            static_cast<std::size_t>(destination_resolution * destination_resolution)) {
        return false;
    }
    const int ratio =
        source_resolution > destination_resolution ? source_resolution / destination_resolution : 1;
    const int divisor = ratio * ratio;
    std::int64_t remainder = divisor / 2;
    for (int z = 0; z < destination_resolution; ++z) {
        for (int x = 0; x < destination_resolution; ++x) {
            const int sx = x * source_resolution / destination_resolution;
            const int sz = z * source_resolution / destination_resolution;
            std::int64_t sum = remainder;
            for (int dz = 0; dz < ratio; ++dz) {
                for (int dx = 0; dx < ratio; ++dx) {
                    const auto value =
                        source[static_cast<std::size_t>((sz + dz) * source_resolution + sx + dx)];
                    sum += value > 0 ? value : 0;
                }
            }
            destination[static_cast<std::size_t>(z * destination_resolution + x)] =
                static_cast<std::int32_t>(sum / divisor);
            remainder = sum % divisor;
        }
    }
    return true;
}

// Initial water in river-bearing worlds uses a shared 1 m quadrature, including
// the sea/lake maximum at each sample. Averaging surfaces or sampling a coarser
// cell's centre loses sub-cell channels. Remap integer depths instead: physical
// volume differs by at most half a destination-cell mm per chunk. This runs only
// at initialization; storage and sampling are bounded to 256 canonical cells.
// Bed heights are batch-sampled with the scalar bits to avoid per-sample
// hydro-cache locking and noise cost at boot.
template<typename World>
bool ComputeConservativeWaterSeedDepths(std::span<std::int32_t> destination,
                                        const IVec3& coords,
                                        int resolution,
                                        const World& world) {
    if (resolution <= 1 || resolution > 64 || 64 % resolution != 0 ||
        destination.size() != static_cast<std::size_t>(resolution * resolution)) {
        return false;
    }
    std::array<std::int32_t, 256> depths{};
    std::array<float, 256> xs{};
    std::array<float, 256> zs{};
    std::array<float, 256> beds{};
    for (int z = 0; z < 16; ++z) {
        for (int x = 0; x < 16; ++x) {
            const float wx =
                static_cast<float>(coords.x * CHUNK_SIZE_X) + static_cast<float>(x) + 0.5f;
            const float wz =
                static_cast<float>(coords.z * CHUNK_SIZE_Z) + static_cast<float>(z) + 0.5f;
            const auto cell = static_cast<std::size_t>(z * 16 + x);
            xs[cell] = wx;
            zs[cell] = wz;
        }
    }
    world.ComputeShapedHeightsAtPositions(xs.data(), zs.data(), xs.size(), beds.data());
    for (int z = 0; z < 16; ++z) {
        for (int x = 0; x < 16; ++x) {
            const auto cell = static_cast<std::size_t>(z * 16 + x);
            const float wx = xs[cell];
            const float wz = zs[cell];
            const float rest = world.WaterLevelAt(wx, wz);
            const float bed = beds[cell];
            const double depth = std::round(static_cast<double>(rest - bed) * 1000.0);
            // Match the inline initializer's saturating quantization boundary.
            depths[static_cast<std::size_t>(z * 16 + x)] =
                std::isnan(depth)
                    ? 0
                    : static_cast<std::int32_t>(std::clamp(
                          depth,
                          0.0,
                          static_cast<double>(std::numeric_limits<std::int32_t>::max())));
        }
    }
    return ResampleWaterDepths(depths, 16, destination, resolution);
}

// Edited beds own the complete 17x17 heightmap, independent of renderer LOD.
// Sample cell centres with exact binary weights; refuse partial data before any
// writes. At most 4,096 cells; all nodes lie inside the supplied chunk boundary.
inline bool SampleWaterSeedHeightmap(std::span<float> destination,
                                     std::span<const float> heightmap,
                                     int resolution) {
    if (resolution <= 1 || resolution > 64 || 64 % resolution != 0 ||
        destination.size() != static_cast<std::size_t>(resolution * resolution) ||
        heightmap.size() != static_cast<std::size_t>((CHUNK_SIZE_X + 1) * (CHUNK_SIZE_Z + 1))) {
        return false;
    }
    const int denominator = 2 * resolution;
    for (int z = 0; z < resolution; ++z) {
        for (int x = 0; x < resolution; ++x) {
            const int numerator_x = (2 * x + 1) * CHUNK_SIZE_X;
            const int numerator_z = (2 * z + 1) * CHUNK_SIZE_Z;
            const auto node = static_cast<std::size_t>(
                numerator_z / denominator * (CHUNK_SIZE_X + 1) + numerator_x / denominator);
            float height = heightmap[node];
            if (numerator_x % denominator != 0 || numerator_z % denominator != 0) {
                const float weight_x =
                    static_cast<float>(numerator_x % denominator) / static_cast<float>(denominator);
                const float weight_z =
                    static_cast<float>(numerator_z % denominator) / static_cast<float>(denominator);
                const float top = height + (heightmap[node + 1] - height) * weight_x;
                const float bottom_left = heightmap[node + CHUNK_SIZE_X + 1];
                const float bottom =
                    bottom_left + (heightmap[node + CHUNK_SIZE_X + 2] - bottom_left) * weight_x;
                height = top + (bottom - top) * weight_z;
            }
            destination[static_cast<std::size_t>(z * resolution + x)] = height;
        }
    }
    return true;
}

struct WaterSeedGeneration {
    std::uint64_t terrain = 0;
    std::uint64_t edit = 0;
};

inline bool operator==(const WaterSeedGeneration& lhs, const WaterSeedGeneration& rhs) {
    return lhs.terrain == rhs.terrain && lhs.edit == rhs.edit;
}

// Derived inputs only, never hashed or persisted. One payload per pending column,
// bounded to High's 256 cells (two 1 KiB arrays); no resolution-sized allocation.
// The main thread owns the chunk's shared_ptr; a worker retains its own copy.
// After ready is released, both arrays, resolution and generation are immutable. Dropping
// the main-thread copy on fallback lets a late worker release its storage safely.
struct HighWaterSeedInputs {
    static constexpr int kResolution = 16;
    static constexpr std::size_t kCells = 256;
    WaterSeedGeneration generation{};
    std::array<float, kCells> terrain{};
    std::array<float, kCells> rest{};
    int resolution = 0;
    std::atomic<bool> ready{false};

    static constexpr bool supports_resolution(int cells_per_side) {
        return cells_per_side > 1 && cells_per_side <= kResolution &&
               CHUNK_SIZE_X % cells_per_side == 0 && CHUNK_SIZE_Z % cells_per_side == 0;
    }

    [[nodiscard]] bool ready_for(int cells_per_side) const {
        return supports_resolution(cells_per_side) && ready.load(std::memory_order_acquire) &&
               resolution == cells_per_side;
    }
};

// Call under the world's sampling scope. Keep the inline path's exact float
// operations and z-major/x-minor query order; no heightmap interpolation.
template<typename World>
void ComputeWaterSeedInputs(HighWaterSeedInputs& inputs,
                            const IVec3& coords,
                            int resolution,
                            const World& world,
                            std::span<const float> terrain = {}) {
    // Supported payload resolutions divide the 16 m chunk: at most 256 cells. Refuse
    // unsupported sizes before indexing either fixed array or supplied terrain.
    if (!HighWaterSeedInputs::supports_resolution(resolution))
        return;
    const auto cells = static_cast<std::size_t>(resolution) * static_cast<std::size_t>(resolution);
    if (!terrain.empty() && terrain.size() != cells)
        return;
    const float cell_width_x = CHUNK_SIZE_X / static_cast<float>(resolution);
    const float cell_width_z = CHUNK_SIZE_Z / static_cast<float>(resolution);
    for (int z = 0; z < resolution; ++z) {
        for (int x = 0; x < resolution; ++x) {
            const float world_x = static_cast<float>(coords.x * CHUNK_SIZE_X) +
                                  (static_cast<float>(x) + 0.5f) * cell_width_x;
            const float world_z = static_cast<float>(coords.z * CHUNK_SIZE_Z) +
                                  (static_cast<float>(z) + 0.5f) * cell_width_z;
            const auto cell = static_cast<std::size_t>(z) * static_cast<std::size_t>(resolution) +
                              static_cast<std::size_t>(x);
            inputs.rest[cell] = world.WaterLevelAt(world_x, world_z);
            inputs.terrain[cell] =
                terrain.empty() ? world.GetTerrainHeightAt(world_x, world_z) : terrain[cell];
        }
    }
    inputs.resolution = resolution;
    inputs.ready.store(true, std::memory_order_release);
}

template<typename World>
void ComputeHighWaterSeedInputs(HighWaterSeedInputs& inputs,
                                const IVec3& coords,
                                const World& world) {
    ComputeWaterSeedInputs(inputs, coords, HighWaterSeedInputs::kResolution, world);
}

} // namespace Luminumbra
