#pragma once

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace luminumbra::body {

// One marching-cubes triangle. Coordinates are millimetres relative to the
// integer voxel origin. Cell and table slot identify the same face after edits
// to a different voxel, regardless of the triangle's position in storage.
struct TerrainFacet {
    std::int32_t y = 0;
    std::uint16_t cell = 0;
    std::uint8_t face = 0;
    std::array<std::array<std::uint16_t, 3>, 3> vertices{};
    friend bool operator==(const TerrainFacet&, const TerrainFacet&) = default;
};

struct TerrainLayers {
    static constexpr std::size_t kSlabBudget = 8;
    static constexpr std::size_t kFacetBudget = 16384;
    std::vector<TerrainFacet> facets;
    // A replaced cell with no crossings is open through the entire band.
    std::bitset<256> replaced;
    std::array<std::uint32_t, 257> offsets{};
    std::uint64_t digest = 0;
};
using TerrainLayerPtr = std::shared_ptr<const TerrainLayers>;

} // namespace luminumbra::body
