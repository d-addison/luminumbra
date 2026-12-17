#pragma once

#include <cstdint>
#include <string>

#include "../core/IntegerPrimitives.h"

namespace luminumbra::foliage {

// Stable 16-bit species id derived from the template id string (FNV-1a, folded to 16 bits). Stable
// across file-set changes and runs (NOT a load-order index), so it round-trips through persistence
// (CropLifecycleComponent.species_id / PlantGrowthComponent.species_id) and the plant sub-hash. 0
// is reserved for "unspecified", so a real species never collides with it. Kept in this
// engine-side header so engine code can derive ids without including the plant component schema.
[[nodiscard]] inline std::uint16_t SpeciesId16(const std::string& id) {
    std::uint64_t h = Luminumbra::Core::kFnv1a64HistoricalBasis;
    for (const char ch : id) {
        h ^= static_cast<unsigned char>(ch);
        h *= 1099511628211ull;
    }
    const std::uint16_t v = static_cast<std::uint16_t>((h ^ (h >> 32)) & 0xFFFFu);
    return v == 0 ? 1 : v;
}

} // namespace luminumbra::foliage
