#pragma once

#include "TexturePool.h"
#include "luminumbra_common/core/GraphicsPresets.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <span>
#include <vector>

namespace Luminumbra::Rendering {

// How sharp the textures of moving models may be, and how much video memory they may take
// together. A "page" is the base colour, normal and surface map of one model.
struct SkinnedPageLimit {
    std::uint32_t side = 1024;
    std::uint64_t budget = 64 * kTextureMiB;

    bool operator==(const SkinnedPageLimit&) const = default;
};

inline constexpr std::uint32_t kSkinnedPageMaxSide = 4096;
// Every page keeps this size for good, so a model never waits for its textures.
inline constexpr std::uint32_t kSkinnedPageFloor = 128;
// Written to the card in one frame at most.
inline constexpr std::uint64_t kSkinnedPageUpload = 2 * kTextureMiB;
// A model that nobody saw for this many frames falls back to the floor.
inline constexpr std::uint32_t kSkinnedPageIdle = 300;

inline SkinnedPageLimit SkinnedPageLimitFor(luminumbra::core::GraphicsPreset tier,
                                            std::uint64_t pool) {
    using enum luminumbra::core::GraphicsPreset;
    const auto limit = tier == Low      ? SkinnedPageLimit{512, 32 * kTextureMiB}
                       : tier == Medium ? SkinnedPageLimit{1024, 64 * kTextureMiB}
                       : tier == High   ? SkinnedPageLimit{2048, 192 * kTextureMiB}
                                        : SkinnedPageLimit{4096, 384 * kTextureMiB};
    return {limit.side, std::min(limit.budget, pool / 4)};
}

struct SkinnedPageDemand {
    std::uint32_t authored = 0; // Side of the largest map.
    std::uint32_t resident = 0; // Side in use now.
    float pixels = 0;           // Height of the model on the screen, the largest one drawn.
    std::uint32_t idle = 0;     // Frames since it was last drawn.
    // All maps with their levels, by the base-two logarithm of the side.
    std::array<std::uint64_t, std::bit_width(kSkinnedPageMaxSide)> bytes{};

    std::uint32_t floor() const {
        return std::min(authored, kSkinnedPageFloor);
    }
    std::uint64_t at(std::uint32_t side) const {
        return bytes[static_cast<std::size_t>(std::bit_width(side) - 1)];
    }
    // On the card with the floor, which stays beside a sharper copy.
    std::uint64_t cost(std::uint32_t side) const {
        return at(floor()) + (side > floor() ? at(side) : 0);
    }
};

// The side that a page needs: two texels for each pixel of the model's height, because the
// front and the back share one map.
inline std::uint32_t WantedSkinnedSide(const SkinnedPageDemand& page, std::uint32_t limit) {
    const auto top = std::max(page.floor(), std::min(page.authored, limit));
    if (page.idle >= kSkinnedPageIdle || !(page.pixels > 0))
        return page.floor();
    const auto texels = std::min(page.pixels * 2.0f, static_cast<float>(kSkinnedPageMaxSide));
    return std::clamp(std::bit_ceil(static_cast<std::uint32_t>(texels)), page.floor(), top);
}

// One side for each page. The pages together stay within the budget, unless even the floors do
// not fit. Whoever has the most texels for each pixel gives up a level first.
inline std::vector<std::uint32_t> PlanSkinnedPages(std::span<const SkinnedPageDemand> pages,
                                                   const SkinnedPageLimit& limit) {
    std::vector<std::uint32_t> sides;
    std::uint64_t total = 0;
    for (const auto& page : pages) {
        auto side = WantedSkinnedSide(page, limit.side);
        // A model that walks to and fro keeps its page until a quarter of the side would do.
        if (page.idle < kSkinnedPageIdle && page.resident > side && page.resident < side * 4 &&
            page.resident <= std::max(limit.side, page.floor()))
            side = page.resident;
        sides.push_back(side);
        total += page.cost(side);
    }
    while (total > limit.budget) {
        std::size_t worst = pages.size();
        float most = -1;
        for (std::size_t i = 0; i < pages.size(); ++i) {
            if (sides[i] <= pages[i].floor())
                continue;
            const float share = static_cast<float>(sides[i]) / std::max(pages[i].pixels, 1.0f);
            if (share > most) {
                most = share;
                worst = i;
            }
        }
        if (worst == pages.size())
            break;
        total -= pages[worst].cost(sides[worst]);
        sides[worst] /= 2;
        total += pages[worst].cost(sides[worst]);
    }
    return sides;
}

} // namespace Luminumbra::Rendering
