#pragma once

#include <cstddef>

namespace Luminumbra::Persistence {

// Observational, thread-local durability diagnostics. Never part of saved state.
struct DurabilityCounts {
    std::size_t journal_appends = 0;
    std::size_t directory_flushes = 0;
    std::size_t file_flushes = 0;
    // Subset of file_flushes: in-place journal body/delimiter barriers.
    std::size_t journal_file_flushes = 0;
    std::size_t write_through_moves = 0;
};

namespace detail {
// Inline storage also supports standalone artifact writers without linking the
// world-save service. All writers on the calling thread share this instance.
inline DurabilityCounts& DurabilityCounters() {
    static thread_local DurabilityCounts counts;
    return counts;
}
} // namespace detail

} // namespace Luminumbra::Persistence
