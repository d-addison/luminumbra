#pragma once

#include "luminumbra_client/rendering/FarWorldWaterMesh.h"
#include "luminumbra_common/world/FarLodStore.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace Luminumbra::Rendering::WaterAudit {

struct Point {
    std::int64_t x = 0, z = 0;
    bool operator==(const Point&) const = default;
};

struct Sample {
    bool wet = false;
    std::optional<double> ground;
    // The ladder's encoded observation before any dry vertex is brought down to ground.
    std::optional<double> observed;
};

struct Cell {
    // Keep per-cell heights even at coincident vertices so a torn sheet remains detectable.
    // Index = dx + 2 * dz, independent of the two builders' opposite diagonals.
    std::array<double, 4> water{};
    unsigned corners = 0;
};

struct Patch {
    Point origin;
    std::int64_t step = 0;
    std::size_t side = 0; // samples including the shared border
    std::vector<Sample> samples;
    std::vector<Cell> cells;
};

// Read only indexed geometry. An unavailable observation or malformed sheet refuses the patch.
std::optional<Patch> ReadLadder(const FarVolumeRenderMesh& mesh,
                                const FarWorldWaterObservation& source);
// Sea and inland are separate sheets on the same grid. Supply the corresponding wet flags.
std::optional<Patch> ReadLegacy(const World::FarLodTile& tile,
                                const World::FarLodRegionMesh& ground,
                                const World::FarLodRegionMesh& water,
                                std::span<const std::uint8_t> wet);

struct Difference {
    Point cell, at;
    double meters = 0;
    bool shore = false;
};

struct EdgeDifference {
    Point cell, neighbour, at;
    double meters = 0;
    bool wetness = false;
    bool shore = false;
};

struct Report {
    std::size_t emitted = 0, shore = 0, missing_ground = 0, shared_segments = 0;
    // One worst corner per affected cell, one worst endpoint per shared segment.
    // Include flooded interiors too, distinguishing issues touching a shoreline.
    std::vector<Difference> exposed, buried, observed_above_ground;
    std::vector<EdgeDifference> edges;
};

// Patches of one sheet, each supplied once. Compare internal edges and all touching borders.
Report Inspect(std::span<const Patch> patches);

} // namespace Luminumbra::Rendering::WaterAudit
