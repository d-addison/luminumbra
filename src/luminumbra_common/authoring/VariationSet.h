#pragma once

#include "../core/DeterministicRng.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Authoring {

struct VariationPart {
    std::string part;
    double weight;
    double upperBound; // Exclusive cumulative probability, computed once at admission.
};

struct VariationSet {
    std::vector<VariationPart> pool;
    double totalWeight = 0;
    std::array<std::array<double, 3>, 2> tintRamp{};
    std::array<double, 2> wearRange{};
    std::array<double, 2> scaleRange{};
    std::array<double, 4> seasonRamp{};

    // The ordinal also indexes consumer data compiled in pool order.
    [[nodiscard]] std::size_t selectIndex(std::uint64_t seed) const {
        const auto bits = luminumbra::core::DeterministicRng::mix(seed);
        const double draw = static_cast<double>(bits >> 11) * 0x1p-53;
        // The last bound is exactly one. Equal adjacent bounds skip zero-weight parts.
        const auto found = std::upper_bound(
            pool.begin(), pool.end(), draw, [](double value, const VariationPart& entry) {
                return value < entry.upperBound;
            });
        return static_cast<std::size_t>(found - pool.begin());
    }

    [[nodiscard]] const VariationPart& select(std::uint64_t seed) const {
        return pool.at(selectIndex(seed));
    }
};

// Each binding retains the admitted set even when a worker outlives the kit.
using VariationPools = std::map<std::string, std::shared_ptr<const VariationSet>>;
struct VariationSets {
    std::string kitId;
    VariationPools sets;
    VariationPools cover;
    VariationPools canopy;
    VariationPools vignetteSlots;
    VariationPools loot;
    VariationPools soundscape;
};

// Both headless and presentation kit compilers join against their pinned part inventory.
[[nodiscard]] VariationSets
LoadVariationSets(std::string_view sidecar,
                  std::string_view kitId,
                  const std::function<bool(const std::string&)>& hasPart);

} // namespace Luminumbra::Authoring
