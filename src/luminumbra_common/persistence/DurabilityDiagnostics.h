#pragma once

#include <atomic>
#include <cstddef>

namespace Luminumbra::Persistence {

// Observational durability diagnostics. Never part of saved state.
struct DurabilityCounts {
    std::size_t journal_appends = 0;
    std::size_t directory_flushes = 0;
    std::size_t file_flushes = 0;
    // Subset of file_flushes: in-place journal body/delimiter barriers.
    std::size_t journal_file_flushes = 0;
    std::size_t write_through_moves = 0;
};

namespace detail {
// Process-wide, because saves flush on job-system workers rather than on the
// thread that requested them. Inline storage also supports standalone artifact
// writers without linking the world-save service.
struct DurabilityCounterStorage {
    std::atomic<std::size_t> journal_appends{0};
    std::atomic<std::size_t> directory_flushes{0};
    std::atomic<std::size_t> file_flushes{0};
    std::atomic<std::size_t> journal_file_flushes{0};
    std::atomic<std::size_t> write_through_moves{0};
};

inline DurabilityCounterStorage& DurabilityCounters() {
    static DurabilityCounterStorage counts;
    return counts;
}
} // namespace detail

} // namespace Luminumbra::Persistence
