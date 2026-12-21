#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>

namespace Luminumbra::Rendering {

inline constexpr std::uint64_t kTextureMiB = 1024 * 1024;

struct TexturePoolConfig {
    std::uint64_t budget = 512 * kTextureMiB;
    std::uint64_t pinned = 0;
    bool small_gpu = false;
    bool debug = false;
};

// Leave room for render targets, geometry and the rest of the desktop. The
// hardware tier depends on capacity, even when the player raises the pool.
inline TexturePoolConfig TexturePoolFor(std::uint64_t capacity,
                                        std::uint64_t available,
                                        int requested_mib,
                                        bool debug = false) {
    const auto budget = available && capacity ? std::min(available, capacity)
                                              : std::max(available, capacity);
    const auto automatic = budget ? std::max(64 * kTextureMiB, budget / 2) : 512 * kTextureMiB;
    return {.budget = requested_mib > 0 ? static_cast<unsigned>(requested_mib) * kTextureMiB
                                        : automatic,
            .small_gpu = capacity && capacity <= 6144 * kTextureMiB,
            .debug = debug};
}

struct TextureResidency {
    std::size_t bytes = 0;
    std::size_t textures = 0;
    unsigned dropped = 0;
    unsigned bias = 0;
    bool loading_stopped = false;
};

struct TexturePoolMeter {
    TexturePoolConfig config;
    TextureResidency resident;

    std::uint64_t used() const {
        return config.pinned + resident.bytes;
    }

    std::string text() const {
        const auto mib = [](std::uint64_t bytes) {
            const auto tenths = bytes * 10 / kTextureMiB;
            return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10);
        };
        std::string label = "Texture VRAM " + mib(used()) + " / " + mib(config.budget) + " MiB";
        label += resident.dropped ? " | Mip +" + std::to_string(resident.dropped) : " | Full";
        if (resident.bias)
            label += " | LOD bias +" + std::to_string(resident.bias);
        if (resident.loading_stopped)
            label += " | High mips paused";
        if (config.debug)
            label += " | Blue 0, green 4, red 8+";
        return label;
    }
};

// One entry per immutable identity, including shared maps. The caller validates
// complete chains (up to 16384) and supplies entries in stable identity order.
struct TextureDemand {
    std::array<std::size_t, 15> bytes{};
    unsigned levels = 0;
    unsigned edge = 0;
    unsigned first = 0;
    bool visible = false;
    bool hero_held = false;

    std::size_t resident_bytes() const {
        std::size_t total = 0;
        for (auto level = first; level < levels; ++level)
            total += bytes[level];
        return total;
    }
};

// Plan from the full request each time, never from the last trimmed result.
// This prevents alternating promotions and evictions at a fixed budget.
inline TextureResidency PlanTexturePool(TexturePoolConfig pool,
                                        std::span<TextureDemand*> requests,
                                        bool previously_reduced) {
    TextureResidency result;
    for (auto* map : requests) {
        map->first = pool.small_gpu && map->hero_held && map->edge == 4096 && map->levels > 1
                         ? 1u
                         : 0u;
        result.bytes += map->resident_bytes();
    }
    const auto used = [&] { return pool.pinned + result.bytes; };
    const auto trim = [&](TextureDemand& map) {
        result.bytes -= map.bytes[map.first++];
    };
    if (used() >= pool.budget / 2) {
        for (auto* map : requests) {
            if (!map->visible && !map->hero_held) {
                while (map->first + 1 < map->levels && (map->edge >> map->first) > 256)
                    trim(*map);
            }
        }
    }

    const auto limit = pool.budget * 9 / 10;
    result.loading_stopped = used() >= limit;
    // Reserve the terminal mips before uploading any detail. Prefer visible
    // maps and protect held assets until other maps have taken a step.
    unsigned rounds = 0;
    while (used() >= limit) {
        const auto before = result.bytes;
        for (int priority = 0; priority < 3; ++priority) {
            for (auto* map : requests) {
                if (used() < limit)
                    break;
                const int rank = map->hero_held ? 2 : map->visible ? 1 : 0;
                if (rank == priority && map->first + 1 < map->levels)
                    trim(*map);
            }
        }
        if (before == result.bytes)
            break;
        ++rounds;
    }
    for (const auto* map : requests)
        result.dropped = std::max(result.dropped, map->first);
    // Only sustained pressure beyond a full reduction round warrants
    // coarser sampling. Mesh selection and its hysteresis stay independent.
    if (previously_reduced && rounds > 1)
        result.bias = std::min(2u, rounds - 1);
    return result;
}

} // namespace Luminumbra::Rendering
