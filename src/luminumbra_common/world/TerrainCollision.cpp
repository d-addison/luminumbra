#include "TerrainCollision.h"
#include "body/CollisionView.h"

#include <array>
#include <bit>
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

inline int RoundHalfAwayNonNeg(double value) {
    // Bit-identical to std::lround for every non-negative double, without a libm call.
    const double floored = std::floor(value);
    return static_cast<int>(floored) + (value - floored >= 0.5 ? 1 : 0);
}

using Point = std::array<std::uint16_t, 3>;
inline Point Crossing(int edge, const float (&values)[8]) {
    const auto [a, b] = kEdges[edge];
    const double low = values[a];
    const double high = values[b];
    const auto offset =
        std::abs(low - high) < 0.00001 ? 0 : RoundHalfAwayNonNeg(1000.0 * low / (low - high));
    Point p{};
    for (std::size_t i = 0; i < 3; ++i)
        p[i] = static_cast<std::uint16_t>(kCorners[a][i] == kCorners[b][i] ? kCorners[a][i] * 1000
                                                                           : offset);
    return p;
}

bool EmitCell(const Chunk& chunk, int x, int z, body::TerrainLayers& layers) {
    const float* sdf = chunk.sdf_data.data();
    const int base_y = chunk.get_coords().y * CHUNK_SIZE_Y;
    const auto cell_id = static_cast<std::uint16_t>(16 * z + x);
    const std::size_t z0 = static_cast<std::size_t>(z) * 289u + static_cast<std::size_t>(x);
    const std::size_t z1 = z0 + 289u;
    float v0 = sdf[z0];
    float v1 = sdf[z0 + 1u];
    float v2 = sdf[z1 + 1u];
    float v3 = sdf[z1];
    unsigned low_mask =
        (v0 < 0 ? 1u : 0u) | (v1 < 0 ? 2u : 0u) | (v2 < 0 ? 4u : 0u) | (v3 < 0 ? 8u : 0u);
    for (int y = 0; y < CHUNK_SIZE_Y; ++y) {
        const std::size_t y1_off = static_cast<std::size_t>(y + 1) * 17u;
        const float v4 = sdf[z0 + y1_off];
        const float v5 = sdf[z0 + y1_off + 1u];
        const float v6 = sdf[z1 + y1_off + 1u];
        const float v7 = sdf[z1 + y1_off];
        const unsigned high_mask =
            (v4 < 0 ? 1u : 0u) | (v5 < 0 ? 2u : 0u) | (v6 < 0 ? 4u : 0u) | (v7 < 0 ? 8u : 0u);
        const unsigned mask = low_mask | (high_mask << 4u);
        const unsigned edge_bits = static_cast<unsigned>(edgeTable[mask]);
        if (edge_bits) {
            const float values[8]{v0, v1, v2, v3, v4, v5, v6, v7};
            Point crossings[12];
            unsigned bits = edge_bits;
            while (bits) {
                const int edge = std::countr_zero(bits);
                bits &= bits - 1u;
                crossings[edge] = Crossing(edge, values);
            }
            const auto& row = triTable[mask];
            for (int i = 0; row[i] != -1; i += 3) {
                const auto& a = crossings[row[i]];
                const auto& b = crossings[row[i + 1]];
                const auto& c = crossings[row[i + 2]];
                if (a == b || b == c || c == a)
                    continue;
                if (layers.facets.size() == body::TerrainLayers::kFacetBudget)
                    return false;
                // Cap the allocation as well as the count on libraries whose
                // default vector growth would overshoot the per-column limit.
                if (layers.facets.size() == layers.facets.capacity())
                    layers.facets.reserve(
                        std::min(body::TerrainLayers::kFacetBudget,
                                 std::max<std::size_t>(1024, layers.facets.size() * 2)));
                layers.facets.push_back(
                    {base_y + y, cell_id, static_cast<std::uint8_t>(i / 3), {a, b, c}});
            }
        }
        v0 = v4;
        v1 = v5;
        v2 = v6;
        v3 = v7;
        low_mask = high_mask;
    }
    return true;
}
} // namespace

bool BuildTerrainLayers(std::span<const Chunk* const> slabs,
                        std::span<const float> heights,
                        body::TerrainLayerPtr& result) {
    if (slabs.size() > body::TerrainLayers::kSlabBudget || heights.size() != kSide * kSide)
        return false;
    // Mark lattice sites with air below the upper projection, or with stone of a structure
    // above it: the heights are those of the ground alone. Replace the
    // incident cells as a whole, so a mouth has no invisible heightfield lid
    // and both the underside and the walls enter the capsule sweep.
    std::array<bool, kSide * kSide> differs{};
    std::array<bool, body::TerrainLayers::kSlabBudget> slab_active{};
    for (std::size_t s = 0; s < slabs.size(); ++s) {
        const auto* chunk = slabs[s];
        if (!chunk || chunk->sdf_data.size() != kSide * kSide * kSide)
            return false;
        const int base = chunk->get_coords().y * CHUNK_SIZE_Y;
        const float* sdf = chunk->sdf_data.data();
        bool has_neg = false;
        bool has_pos = false;
        for (int z = 0; z <= CHUNK_SIZE_Z; ++z) {
            const std::size_t z_row = static_cast<std::size_t>(17 * z);
            for (int y = 0; y <= CHUNK_SIZE_Y; ++y) {
                const float world_y = static_cast<float>(base + y);
                for (int x = 0; x <= CHUNK_SIZE_X; ++x) {
                    const float d = *sdf++;
                    if (!std::isfinite(d))
                        return false;
                    const auto index = z_row + static_cast<std::size_t>(x);
                    if (d < 0.0f) {
                        has_neg = true;
                        if (world_y > heights[index])
                            differs[index] = true;
                    } else {
                        has_pos = true;
                        if (world_y < heights[index])
                            differs[index] = true;
                    }
                }
            }
        }
        slab_active[s] = has_neg && has_pos;
    }
    result.reset();
    if (std::none_of(differs.begin(), differs.end(), [](bool b) { return b; }))
        return true;
    auto layers = std::make_shared<body::TerrainLayers>();
    for (int z = 0; z < CHUNK_SIZE_Z; ++z)
        for (int x = 0; x < CHUNK_SIZE_X; ++x) {
            const auto k = static_cast<std::size_t>(x + 17 * z);
            if (differs[k] || differs[k + 1] || differs[k + 17] || differs[k + 18]) {
                layers->replaced.set(static_cast<std::size_t>(16 * z + x));
                for (std::size_t s = 0; s < slabs.size(); ++s)
                    if (slab_active[s] && !EmitCell(*slabs[s], x, z, *layers))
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
