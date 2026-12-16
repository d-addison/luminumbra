#include "luminumbra_common/world/RegionRng.h"

#include "luminumbra_common/core/JobSystem.h"
#include <array>
#include <gtest/gtest.h>

#include <limits>

namespace {
using Luminumbra::world::RegionRng;
using Luminumbra::world::RegionRngTag;

TEST(RegionRng, VersionOneKnownAnswers) {
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    EXPECT_EQ(RegionRng::kVersion, 1u);
    // Values pinned independently from the documented unsigned mixing recipe.
    EXPECT_EQ(RegionRng(0, {0, 0}, RegionRngTag::CreatureNeeds, 0).draw(0), 0x8c5206a620527dd8ull);
    EXPECT_EQ(RegionRng(0, {0, 0}, RegionRngTag::CreatureTravel, 0).draw(0), 0x4c55828bd8100161ull);
    const RegionRng negative(123, {-1, -32768}, RegionRngTag::CreatureNeeds, 9000, 42);
    EXPECT_EQ(negative.draw(0), 0x464509dfc0fd8d71ull);
    EXPECT_EQ(negative.draw(1), 0x10109867b3cf3918ull);
    EXPECT_EQ(RegionRng(max, {32767, -2}, RegionRngTag::CreatureTravel, max, max >> 1).draw(max),
              0x94ff14c8b716d580ull);
    EXPECT_EQ(RegionRng(123, {-1, -32768}, RegionRngTag::Population, 9000, 42).draw(0),
              0x4a08950ea413a0abull);
    EXPECT_EQ(RegionRng(123, {-1, -32768}, RegionRngTag::CreatureReproduction, 9000, 42).draw(0),
              0x3c6f0397c458b7b2ull);
}

TEST(RegionRng, IndexedDrawsHaveNoHiddenStateAndDomainsAreSeparate) {
    const RegionRng needs(123, {-1, -32768}, RegionRngTag::CreatureNeeds, 9000, 42);
    const auto first = needs.draw(0);
    (void)needs.draw(100);
    EXPECT_EQ(needs.draw(0), first);
    EXPECT_NE(RegionRng(123, {-1, -32768}, RegionRngTag::CreatureTravel, 9000, 42).draw(0), first);
    EXPECT_NE(RegionRng(123, {-1, -32768}, RegionRngTag::Population, 9000, 42).draw(0), first);
    EXPECT_NE(RegionRng(123, {-1, -32768}, RegionRngTag::CreatureReproduction, 9000, 42).draw(0),
              first);
    EXPECT_NE(RegionRng(123, {-32768, -1}, RegionRngTag::CreatureNeeds, 9000, 42).draw(0), first);
    EXPECT_NE(RegionRng(123, {-1, -32768}, RegionRngTag::CreatureNeeds, 9001, 42).draw(0), first);
    EXPECT_NE(RegionRng(123, {-1, -32768}, RegionRngTag::CreatureNeeds, 9000, 43).draw(0), first);
}

TEST(RegionRng, PermutingRegionsAndPartitioningDrawsPreservesEveryStream) {
    constexpr std::array<Luminumbra::world::RegionKey, 3> regions{{{-7, 9}, {9, -7}, {-7, 10}}};
    const auto sample = [&](std::size_t workers, bool reverse) {
        Luminumbra::JobSystem pool;
        pool.startup(workers);
        std::array<std::array<std::uint64_t, 16>, regions.size()> result{};
        std::vector<Luminumbra::Job> tasks;
        for (std::size_t i = 0; i < regions.size(); ++i) {
            const auto index = reverse ? regions.size() - 1 - i : i;
            for (std::size_t offset : {0u, 1u}) {
                tasks.emplace_back([&, index, offset] {
                    const RegionRng stream(
                        72, regions[index], RegionRngTag::CreatureTravel, 44, 32);
                    for (std::size_t draw = offset; draw < result[index].size(); draw += 2)
                        result[index][draw] = stream.draw(draw);
                });
            }
        }
        pool.wait(pool.dispatch_batch(tasks));
        return result;
    };
    const auto streams = sample(1, false);
    EXPECT_EQ(streams, sample(2, true));
    EXPECT_NE(streams[0], streams[1]);
    EXPECT_NE(streams[0], streams[2]);
    EXPECT_NE(streams[0][0],
              RegionRng(72, regions[0], RegionRngTag::CreatureTravel, 45, 32).draw(0));
}
} // namespace
