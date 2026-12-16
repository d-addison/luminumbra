#include "../support/AllocationScope.h"
#include "net/ReplicationDelta.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <limits>

namespace {
using namespace Luminumbra::Net;
using Luminumbra::TestSupport::AllocationScope;

TEST(ReplicationDeltaAllocations, FlatScratchAndReservedOutputsHaveConstantAllocationCount) {
    // Release libraries allocate once per nonempty vector. MSVC debug iterators
    // also allocate container proxies, so allow one proxy per vector and move.
#if defined(_ITERATOR_DEBUG_LEVEL) && _ITERATOR_DEBUG_LEVEL != 0
    constexpr std::size_t kMakeAllocationBudget = 12;
    constexpr std::size_t kApplyAllocationBudget = 15;
#else
    constexpr std::size_t kMakeAllocationBudget = 4;
    constexpr std::size_t kApplyAllocationBudget = 5;
#endif
    for (const std::uint32_t count : {64u, 1024u}) {
        SnapshotMsg baseline;
        SnapshotMsg current;
        current.removed_ids = {(std::numeric_limits<std::uint32_t>::max)(),
                               (std::numeric_limits<std::uint32_t>::max)()};
        for (std::uint32_t id = 0; id < count; ++id) {
            ReplEntityState entity;
            entity.entity_id = id;
            baseline.entities.push_back(entity);
            entity.entity_id += count / 2;
            entity.px_mm = 1;
            current.entities.push_back(entity);
        }
        // Exercise duplicate baseline indexing without another retained entity.
        baseline.entities.push_back(baseline.entities.front());
        for (int tick = 0; tick < 8; ++tick) {
            current.server_tick = static_cast<std::uint64_t>(tick);
            std::size_t make_calls = 0;
            std::size_t apply_calls = 0;
            const auto delta = [&] {
                const AllocationScope scope;
                auto result = MakeSnapshotDelta(baseline, current);
                make_calls = scope.calls();
                return result;
            }();
            const auto full = [&] {
                const AllocationScope scope;
                auto result = TryApplySnapshotDelta(
                    baseline, delta, (std::numeric_limits<std::size_t>::max)());
                apply_calls = scope.calls();
                return result;
            }();
            EXPECT_LE(make_calls, kMakeAllocationBudget);
            EXPECT_LE(apply_calls, kApplyAllocationBudget);
            if (!full) {
                FAIL() << "reconstruction unexpectedly refused unbounded input";
                return;
            }
            EXPECT_EQ(full->entities, current.entities);
            EXPECT_EQ(delta.entities.size(), count);
            EXPECT_EQ(delta.removed_ids.size(), count / 2 + 1);
        }
    }
}
} // namespace
