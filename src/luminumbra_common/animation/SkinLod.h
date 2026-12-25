#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace luminumbra::animation {

// Order is part of the LMS2 wire format.
inline constexpr auto kSkinRoles = std::to_array<std::string_view>(
    {"player", "npc", "large_creature", "hero_creature", "creature", "mob"});
inline constexpr auto kSkinBoneCaps = std::to_array<uint32_t>({128, 96, 64, 32, 24});
inline constexpr auto kSkinInfluences = std::to_array<size_t>({4, 4, 2, 1, 1});

// The most triangles a skin of this role may draw at full detail.
constexpr uint32_t SkinTriangleCap(std::string_view role) {
    const auto found = std::find(kSkinRoles.begin(), kSkinRoles.end(), role);
    return found - kSkinRoles.begin() < 4 ? 50000 : 35000;
}

inline bool ValidSkinChain(uint32_t role, std::span<const uint32_t> triangles) {
    if (role >= kSkinRoles.size() || triangles.size() < 4 || triangles.size() > 5) {
        return false;
    }
    const uint32_t cap = SkinTriangleCap(kSkinRoles[role]);
    const uint32_t target = role < 4 ? 8000 : 5600;
    constexpr auto percent = std::to_array<uint32_t>({100, 60, 35, 20});
    for (size_t level = 0; level < percent.size(); ++level) {
        if (!triangles[level] || triangles[level] > cap * percent[level] / 100 ||
            (level && triangles[level] > triangles[level - 1])) {
            return false;
        }
    }
    return (triangles[3] > target) == (triangles.size() == 5) && triangles.back() > 0 &&
           triangles.back() <= target;
}

inline size_t SelectSkinLod(float distance, size_t coarseLevels) {
    constexpr auto thresholds = std::to_array<float>({10, 25, 50, 100});
    size_t level = 0;
    while (level < coarseLevels && level < thresholds.size() && distance >= thresholds[level]) {
        ++level;
    }
    return level;
}

// Gather the same model-space transforms used by the full pose. Socket and gameplay
// queries keep using the original joint indices.
inline bool GatherSkinPalette(std::span<const float> full,
                              std::span<const uint32_t> slots,
                              std::vector<float>& reduced) {
    if (slots.empty() || full.size() % 16 != 0) {
        return false;
    }
    reduced.resize(slots.size() * 16);
    for (size_t i = 0; i < slots.size(); ++i) {
        if (slots[i] >= full.size() / 16) {
            return false;
        }
        std::copy_n(full.data() + slots[i] * 16, 16, reduced.data() + i * 16);
    }
    return true;
}

} // namespace luminumbra::animation
