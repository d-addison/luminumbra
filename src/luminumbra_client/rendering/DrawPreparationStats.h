#pragma once

#include <cstdint>

namespace Luminumbra::Rendering {

// Count individual chunk records and whole water lists (including dry lists).
struct DrawPreparationStats {
    std::uint64_t snapshots_reused = 0;
    std::uint64_t snapshots_rebuilt = 0;
    std::uint64_t water_lists_reused = 0;
    std::uint64_t water_lists_rebuilt = 0;
    std::uint64_t water_scans_skipped = 0;

    void add(const DrawPreparationStats& frame) {
        snapshots_reused += frame.snapshots_reused;
        snapshots_rebuilt += frame.snapshots_rebuilt;
        water_lists_reused += frame.water_lists_reused;
        water_lists_rebuilt += frame.water_lists_rebuilt;
        water_scans_skipped += frame.water_scans_skipped;
    }
};

} // namespace Luminumbra::Rendering
