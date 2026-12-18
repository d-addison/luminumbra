#include "TerrainCollision.h"
#include "body/CollisionView.h"

#include <array>
#include <cmath>

namespace Luminumbra::World {
namespace {
namespace body = ::luminumbra::body;
#include "MarchingCubesTables.inl"

// Same corner order, solid sign and outward winding as PolygoniseTerrain.
// Always interpolate from the low end of an edge, even across slab seams.
constexpr int kCorners[8][3] = {
    {0, 0, 0}, {1, 0, 0}, {1, 0, 1}, {0, 0, 1}, {0, 1, 0}, {1, 1, 0}, {1, 1, 1}, {0, 1, 1}};
constexpr int kEdges[12][2] = {
    {0, 1}, {1, 2}, {3, 2}, {0, 3}, {4, 5}, {5, 6}, {7, 6}, {4, 7}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};

constexpr std::size_t kSide = CHUNK_SIZE_X + 1;
static_assert(sizeof(body::TerrainFacet) <= 28);
static_assert(CHUNK_SIZE_X == 16 && CHUNK_SIZE_Y == 16 && CHUNK_SIZE_Z == 16);

float Density(const Chunk& chunk, int x, int y, int z) {
    return chunk.sdf_data[static_cast<std::size_t>(x + 17 * (y + 17 * z))];
}

using Point = std::array<std::uint16_t, 3>;
Point Crossing(int edge, const float (&values)[8]) {
    const auto [a, b] = kEdges[edge];
    const double low = values[a];
    const double high = values[b];
    const auto offset = std::abs(low - high) < 0.00001
                            ? 0
                            : static_cast<int>(std::lround(1000.0 * low / (low - high)));
    Point p{};
    for (std::size_t i = 0; i < 3; ++i)
        p[i] = static_cast<std::uint16_t>(kCorners[a][i] == kCorners[b][i] ? kCorners[a][i] * 1000
                                                                           : offset);
    return p;
}

bool EmitCell(const Chunk& chunk, int x, int z, body::TerrainLayers& layers) {
    for (int y = 0; y < CHUNK_SIZE_Y; ++y) {
        float values[8]{};
        unsigned mask = 0;
        for (int i = 0; i < 8; ++i) {
            const auto [dx, dy, dz] = kCorners[i];
            values[i] = Density(chunk, x + dx, y + dy, z + dz);
            if (values[i] < 0)
                mask |= 1u << i;
        }
        if (!edgeTable[mask])
            continue;
        const auto& row = triTable[mask];
        for (int i = 0; row[i] != -1; i += 3) {
            const auto a = Crossing(row[i], values);
            const auto b = Crossing(row[i + 1], values);
            const auto c = Crossing(row[i + 2], values);
            if (a == b || b == c || c == a)
                continue;
            if (layers.facets.size() == body::TerrainLayers::kFacetBudget)
                return false;
            // Cap the allocation as well as the count on libraries whose
            // default vector growth would overshoot the per-column limit.
            if (layers.facets.size() == layers.facets.capacity())
                layers.facets.reserve(
                    std::min(body::TerrainLayers::kFacetBudget,
                             std::max<std::size_t>(64, layers.facets.size() * 2)));
            layers.facets.push_back({chunk.get_coords().y * CHUNK_SIZE_Y + y,
                                     static_cast<std::uint16_t>(16 * z + x),
                                     static_cast<std::uint8_t>(i / 3),
                                     {a, b, c}});
        }
    }
    return true;
}
} // namespace

bool BuildTerrainLayers(std::span<const Chunk* const> slabs,
                        std::span<const float> heights,
                        body::TerrainLayerPtr& result) {
    if (slabs.size() > body::TerrainLayers::kSlabBudget || heights.size() != kSide * kSide)
        return false;
    // Mark lattice sites with air below the upper projection. Replace the
    // incident cells as a whole, so a mouth has no invisible heightfield lid
    // and both the underside and the walls enter the capsule sweep.
    std::array<bool, kSide * kSide> hidden{};
    for (const auto& chunk : slabs) {
        if (!chunk || chunk->sdf_data.size() != kSide * kSide * kSide)
            return false;
        const int base = chunk->get_coords().y * CHUNK_SIZE_Y;
        for (int z = 0; z <= CHUNK_SIZE_Z; ++z)
            for (int y = 0; y <= CHUNK_SIZE_Y; ++y)
                for (int x = 0; x <= CHUNK_SIZE_X; ++x) {
                    const float d = Density(*chunk, x, y, z);
                    if (!std::isfinite(d))
                        return false;
                    const auto index = static_cast<std::size_t>(x + 17 * z);
                    if (d >= 0 && static_cast<float>(base + y) < heights[index])
                        hidden[index] = true;
                }
    }
    result.reset();
    if (std::none_of(hidden.begin(), hidden.end(), [](bool b) { return b; }))
        return true;
    auto layers = std::make_shared<body::TerrainLayers>();
    for (int z = 0; z < CHUNK_SIZE_Z; ++z)
        for (int x = 0; x < CHUNK_SIZE_X; ++x) {
            const auto k = static_cast<std::size_t>(x + 17 * z);
            if (hidden[k] || hidden[k + 1] || hidden[k + 17] || hidden[k + 18]) {
                layers->replaced.set(static_cast<std::size_t>(16 * z + x));
                for (const auto& chunk : slabs)
                    if (!EmitCell(*chunk, x, z, *layers))
                        return false;
            }
            layers->offsets[static_cast<std::size_t>(16 * z + x + 1)] =
                static_cast<std::uint32_t>(layers->facets.size());
        }
    auto hash = body::detail::kFnvOffset;
    for (std::size_t cell = 0; cell < layers->replaced.size(); ++cell)
        body::detail::fold(hash, layers->replaced[cell]);
    for (const auto& f : layers->facets) {
        body::detail::fold(hash, static_cast<u32>(f.y));
        body::detail::fold(hash, f.cell);
        body::detail::fold(hash, f.face);
        for (const auto& v : f.vertices)
            body::detail::fold(
                hash, v[0] | (static_cast<u64>(v[1]) << 16) | (static_cast<u64>(v[2]) << 32));
    }
    layers->digest = hash;
    result = std::move(layers);
    return true;
}
} // namespace Luminumbra::World
