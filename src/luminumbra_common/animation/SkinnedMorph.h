#pragma once

#include "MorphMesh.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace luminumbra::animation {

// Two vec3 vertex attributes per target, following the five LMS2 attributes.
inline constexpr uint32_t kMaxSkinMorphs = 4;
inline constexpr uint32_t kMorphNameBytes = 64;

static_assert(sizeof(MorphDelta) == 24);

struct SkinMorphTarget {
    std::array<char, kMorphNameBytes> name{};
    float weight = 0;

    bool operator==(const SkinMorphTarget&) const = default;
};
static_assert(sizeof(SkinMorphTarget) == 68);

inline bool ValidMorphName(std::string_view name) {
    return !name.empty() && name.size() < kMorphNameBytes && name.front() != ' ' &&
           name.back() != ' ' &&
           std::ranges::all_of(name, [](char c) { return c >= ' ' && c <= '~'; });
}

inline bool ValidMorphWeight(float weight) {
    return std::isfinite(weight) && weight >= 0 && weight <= 1;
}

inline bool ValidMorphTargets(std::span<const SkinMorphTarget> targets) {
    if (targets.empty() || targets.size() > kMaxSkinMorphs) {
        return false;
    }
    for (std::size_t i = 0; i < targets.size(); ++i) {
        const auto& target = targets[i];
        const auto end = std::ranges::find(target.name, '\0');
        const auto length = static_cast<std::size_t>(end - target.name.begin());
        if (!ValidMorphName({target.name.data(), length}) || !ValidMorphWeight(target.weight) ||
            !std::all_of(end, target.name.end(), [](char c) { return c == '\0'; })) {
            return false;
        }
        for (const auto& earlier : targets.first(i)) {
            if (earlier.name == target.name) {
                return false;
            }
        }
    }
    return true;
}

inline bool ValidMorphDelta(const MorphDelta& delta) {
    const auto finite = [](float value) {
        return std::isfinite(value);
    };
    return std::ranges::all_of(delta.position, finite) && std::ranges::all_of(delta.normal, finite);
}

// Replicate just the active prefix in asset order. Unused lanes stay zero.
using MorphWeights = std::array<uint8_t, kMaxSkinMorphs>;

inline uint8_t QuantizeMorphWeight(float weight) {
    return ValidMorphWeight(weight)
               ? static_cast<uint8_t>(static_cast<double>(weight) * 255.0 + 0.5)
               : uint8_t{0};
}

struct MorphBinding {
    uint32_t count = 0;
    uint32_t signature = 0;
    MorphWeights defaults{};
};

inline MorphBinding BindMorphTargets(std::span<const SkinMorphTarget> targets) {
    MorphBinding result;
    if (!ValidMorphTargets(targets)) {
        return result;
    }
    // Hash the ordered, zero-padded names. Reordering targets invalidates the clip binding.
    result.signature = 2166136261u;
    for (const auto& target : targets) {
        for (const char c : target.name) {
            result.signature ^= static_cast<uint8_t>(c);
            result.signature *= 16777619u;
        }
        result.defaults[result.count++] = QuantizeMorphWeight(target.weight);
    }
    return result;
}

} // namespace luminumbra::animation
