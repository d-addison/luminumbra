#pragma once

#include "OctaImpostor.h"
#include "TexturePool.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>

namespace Luminumbra::Rendering {

struct TreeAtlasTier {
    OctaImpostorGrid grid;
    unsigned side;
    float range;
};

inline constexpr TreeAtlasTier kSmallTreeAtlas{{8, 128}, 1024, 1500.f};
// Eight clear texels on the top and right edges.
inline constexpr TreeAtlasTier kLargeTreeAtlas{{12, 170}, 2048, 3000.f};

inline constexpr TreeAtlasTier TreeAtlasFor(TexturePoolConfig pool) {
    return pool.small_gpu ? kSmallTreeAtlas : kLargeTreeAtlas;
}

inline std::size_t TreeAtlasLevelBytes(unsigned side) {
    const std::size_t blocks = (side + 3u) / 4u;
    return blocks * blocks * 16;
}

inline std::size_t TreeAtlasBytes(unsigned side) {
    std::size_t bytes = 0;
    for (; side; side >>= 1)
        bytes += TreeAtlasLevelBytes(side);
    return bytes;
}

struct TreeAtlasPlan {
    std::uint64_t cap = 0;
    std::size_t sets = 0;
    unsigned first = 0;
    unsigned side = 0;

    std::size_t bytes() const {
        return sets * 2 * TreeAtlasBytes(side);
    }
};

// Keep the same detail across a species. Reserve material arrays and leave
// headroom below the pool's high-water mark for streamed maps.
inline TreeAtlasPlan PlanTreeAtlases(TexturePoolConfig pool, std::size_t variants, bool shared) {
    const auto limit = pool.budget * 9 / 10;
    const auto free = limit > pool.pinned ? limit - pool.pinned - 1 : 0;
    TreeAtlasPlan plan;
    plan.cap = std::min(free, pool.budget / (pool.small_gpu ? 8u : 4u));
    plan.sets = shared ? std::min(variants, std::size_t{1}) : variants;
    plan.side = TreeAtlasFor(pool).side;
    while (plan.sets && TreeAtlasBytes(plan.side) > plan.cap / plan.sets / 2) {
        // Below this point a view would have fewer than 20 pixels across.
        if (plan.side <= 256) {
            plan.sets = 0;
            plan.side = 0;
            break;
        }
        ++plan.first;
        plan.side >>= 1;
    }
    return plan;
}

inline bool ValidTreeAtlasGrid(unsigned side, int grid) {
    return side && grid > 0 &&
           (side % static_cast<unsigned>(grid) == 0 ||
            (grid == kLargeTreeAtlas.grid.gridResolution && side >= 256 &&
             side <= kLargeTreeAtlas.side && std::has_single_bit(side)));
}

} // namespace Luminumbra::Rendering
