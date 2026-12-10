#pragma once

#include <atomic>
#include <cstddef>

namespace Luminumbra::Persistence {

// Observational durability diagnostics. Never part of saved state. Counters
// record barrier requests, including those skipped by non-durable fixtures.
struct DurabilityCounts {
    std::size_t journal_appends = 0;
    std::size_t directory_flushes = 0;
    std::size_t file_flushes = 0;
    // Subset of file_flushes: in-place journal body/delimiter barriers.
    std::size_t journal_file_flushes = 0;
    std::size_t write_through_moves = 0;
    // Subset of requested barriers skipped by an explicit non-durable fixture.
    std::size_t skipped_barriers = 0;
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
    std::atomic<std::size_t> skipped_barriers{0};
};

inline DurabilityCounterStorage& DurabilityCounters() {
    static DurabilityCounterStorage counts;
    return counts;
}

inline std::atomic<bool>& DurabilityBarriersEnabled() {
    static std::atomic<bool> enabled{true};
    return enabled;
}

// Fixture-only, process-wide because save work also runs on job-system workers.
// Establish before starting workers and destroy after joining them. Normal
// persistence always uses barriers; no runtime option or environment enables this.
class ScopedNonDurableSavesForTesting {
public:
    ScopedNonDurableSavesForTesting()
        : m_previous(DurabilityBarriersEnabled().exchange(false)) {}
    ~ScopedNonDurableSavesForTesting() {
        DurabilityBarriersEnabled().store(m_previous);
    }
    ScopedNonDurableSavesForTesting(const ScopedNonDurableSavesForTesting&) = delete;
    ScopedNonDurableSavesForTesting& operator=(const ScopedNonDurableSavesForTesting&) = delete;

private:
    bool m_previous;
};

inline bool SkipDurabilityBarrierForTesting() {
    if (DurabilityBarriersEnabled().load())
        return false;
    ++DurabilityCounters().skipped_barriers;
    return true;
}
} // namespace detail

} // namespace Luminumbra::Persistence
