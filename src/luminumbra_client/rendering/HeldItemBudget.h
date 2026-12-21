#pragma once

#include "TreeLod.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>

namespace Luminumbra::Rendering {

inline constexpr std::uint64_t kHeldItemTriangleBudget = 150'000;

struct HeldItemStats {
    std::uint64_t main_triangles = 0;
    std::uint64_t shadow_triangles = 0;
    std::uint64_t main_trimmed = 0;
    std::uint64_t shadow_trimmed = 0;
    std::size_t omitted_draws = 0;

    std::uint64_t submitted() const {
        return main_triangles + shadow_triangles;
    }
};

// One instance in one pass. Zero cost denotes a missing resident level.
struct HeldItemDraw {
    std::array<std::uint32_t, kStaticPropLodCount> triangles{};
    std::size_t prop = 0;
    int cascade = -1;
    int level = -1;

    std::uint32_t cost() const {
        return level < 0 ? 0 : triangles[static_cast<std::size_t>(level)];
    }

    void select(int requested) {
        level = std::min(requested, kStaticPropLodCount - 1);
        while (level >= 0 && !cost()) {
            --level;
        }
    }

    void select_shadow() {
        if (triangles[2]) {
            level = 2;
        } else {
            select(kStaticPropLodCount - 1);
        }
    }

    void coarsen() {
        for (int next = level + 1; next < kStaticPropLodCount; ++next) {
            const auto candidate = triangles[static_cast<std::size_t>(next)];
            if (candidate && candidate < cost()) {
                level = next;
                return;
            }
        }
    }
};

// The caller supplies far cascades first and stable instance order within each
// pass. Take one cheaper resident step per instance per round. Never charge a
// missing mesh as a saving or feed a temporary substitution back into history.
inline HeldItemStats
TrimHeldItems(std::span<HeldItemDraw> shadows, std::span<HeldItemDraw> mainView, bool aiming) {
    HeldItemStats stats;
    std::uint64_t total = 0;
    for (const auto draws : {shadows, mainView}) {
        for (const auto& draw : draws) {
            total += draw.cost();
        }
    }
    const auto trim = [&](std::span<HeldItemDraw> draws, std::uint64_t& saved, bool omit) {
        bool progress = true;
        while (total > kHeldItemTriangleBudget && progress) {
            progress = false;
            for (auto& draw : draws) {
                if (total <= kHeldItemTriangleBudget) {
                    break;
                }
                const auto before = draw.cost();
                if (!before) {
                    continue;
                }
                if (omit) {
                    draw.level = -1;
                    ++stats.omitted_draws;
                } else {
                    draw.coarsen();
                }
                const auto reduction = before - draw.cost();
                total -= reduction;
                saved += reduction;
                progress = progress || reduction != 0;
            }
        }
    };
    trim(shadows, stats.shadow_trimmed, false);
    if (!aiming) {
        trim(mainView, stats.main_trimmed, false);
    }
    // Even the coarsest chains can exceed the cap. Sacrifice shadow draws
    // before visible instances, preserving LOD0 for every admitted ADS draw.
    trim(shadows, stats.shadow_trimmed, true);
    trim(mainView, stats.main_trimmed, true);
    return stats;
}

} // namespace Luminumbra::Rendering
