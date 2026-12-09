// sim.irrigation: DETERMINISTIC soil-MOISTURE / water-diffusion grid that
// feeds plant moisture. A WaterSourceComponent (dug channel / spring) deposits
// moisture into its cell; the grid DIFFUSES it to neighbours and DRAINS every
// cell toward a dry baseline each tick. Deterministic: integer fixed-point store,
// id-ordered traversal, per-cell deposit summed (order-independent), out-of-place
// integer diffusion; NO rng / wall-clock / libm. Gated by WaterSourceComponent: a
// registry with none leaves an at-baseline grid untouched (no-op), so the
// canonical NetworkStateHash baseline stays byte-identical.
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <vector>

#include <entt/entt.hpp>

#include "components/CoreComponents.h"
#include "components/IrrigationComponents.h"
#include "systems/IrrigationSystem.h"

namespace {

namespace Comp = ::Luminumbra::Components;
using luminumbra::foliage::IrrigationGrid;
using luminumbra::foliage::kMoistureBaseline;
using luminumbra::foliage::kMoistureDrainPerTick;
using luminumbra::foliage::kMoistureMax;
using luminumbra::foliage::MoistureAt;
using luminumbra::foliage::RunIrrigationOnTick;

// Grid anchored at the origin with 1m cells, so world (x,z) maps directly to cell
// (floor(x), floor(z)).
constexpr float kOX = 0.0f;
constexpr float kOZ = 0.0f;
constexpr float kCell = 1.0f;

// Spawn a water source at (x,z) with a given per-tick output strength.
entt::entity spawnSource(entt::registry& r, float x, float z, std::uint16_t output = 1000) {
    auto e = r.create();
    auto& tf = r.emplace<Comp::TransformComponent>(e);
    tf.position.x = x;
    tf.position.y = 0.0f;
    tf.position.z = z;
    auto& s = r.emplace<Comp::WaterSourceComponent>(e);
    s.output = output;
    return e;
}

// ---- gating: empty roster / no opt-in ----

// No sources at all -> an at-baseline grid stays exactly at baseline (true no-op).
TEST(Irrigation, EmptyRosterStaysBaseline) {
    entt::registry r;
    IrrigationGrid grid(8, 8); // initialized dry (baseline)
    const auto stats = RunIrrigationOnTick(r, grid, kOX, kOZ, kCell);
    EXPECT_EQ(stats.sources, 0);
    EXPECT_EQ(stats.deposited, 0);
    EXPECT_EQ(stats.drained, 0);
    EXPECT_TRUE(grid.all_at(kMoistureBaseline))
        << "no water sources => no deposit; an at-baseline grid stays at baseline";
}

// A transform-only entity WITHOUT WaterSourceComponent is ignored entirely.
TEST(Irrigation, EntityWithoutSourceIsIgnored) {
    entt::registry r;
    IrrigationGrid grid(8, 8);
    auto e = r.create();
    auto& tf = r.emplace<Comp::TransformComponent>(e);
    tf.position.x = 2.0f;
    tf.position.z = 2.0f;
    const auto stats = RunIrrigationOnTick(r, grid, kOX, kOZ, kCell);
    EXPECT_EQ(stats.sources, 0) << "a non-source entity is not a participant";
    EXPECT_EQ(stats.deposited, 0);
    EXPECT_TRUE(grid.all_at(kMoistureBaseline));
}

// ---- core: a source raises local moisture ----

TEST(Irrigation, SourceRaisesLocalMoisture) {
    entt::registry r;
    IrrigationGrid grid(8, 8);
    spawnSource(r, 4.0f, 4.0f, 2000);

    EXPECT_EQ(MoistureAt(grid, 4.0f, 4.0f, kOX, kOZ, kCell), kMoistureBaseline);

    const auto stats = RunIrrigationOnTick(r, grid, kOX, kOZ, kCell);
    EXPECT_EQ(stats.sources, 1);
    EXPECT_GT(stats.deposited, 0);

    EXPECT_GT(MoistureAt(grid, 4.0f, 4.0f, kOX, kOZ, kCell), kMoistureBaseline)
        << "the source's cell is wetter than the dry baseline";
}

// Two springs on one cell wet it more than a single spring of the same output.
TEST(Irrigation, MoreSourcesWetCellMore) {
    entt::registry oneReg;
    IrrigationGrid oneGrid(4, 4);
    spawnSource(oneReg, 1.0f, 1.0f, 1000);
    RunIrrigationOnTick(oneReg, oneGrid, kOX, kOZ, kCell);
    const std::int32_t one = MoistureAt(oneGrid, 1.0f, 1.0f, kOX, kOZ, kCell);

    entt::registry manyReg;
    IrrigationGrid manyGrid(4, 4);
    spawnSource(manyReg, 1.0f, 1.0f, 1000);
    spawnSource(manyReg, 1.2f, 1.3f, 1000); // same cell (1,1)
    RunIrrigationOnTick(manyReg, manyGrid, kOX, kOZ, kCell);
    const std::int32_t many = MoistureAt(manyGrid, 1.0f, 1.0f, kOX, kOZ, kCell);

    EXPECT_GT(many, one) << "two springs on one cell deposit (and retain) more";
}

// Deposit is order-INDEPENDENT: summing per-cell means the final level does not
// depend on source id ordering (two sources, same cell, same total).
TEST(Irrigation, DepositOrderIndependent) {
    auto run = [](bool reversed) {
        entt::registry r;
        IrrigationGrid grid(4, 4);
        if (!reversed) {
            spawnSource(r, 1.0f, 1.0f, 700);
            spawnSource(r, 1.5f, 1.5f, 1300);
        } else {
            spawnSource(r, 1.5f, 1.5f, 1300);
            spawnSource(r, 1.0f, 1.0f, 700);
        }
        RunIrrigationOnTick(r, grid, kOX, kOZ, kCell);
        return MoistureAt(grid, 1.0f, 1.0f, kOX, kOZ, kCell);
    };
    EXPECT_EQ(run(false), run(true));
}

TEST(Irrigation, DormantIntegerReductionMatchesLegacyAcrossPermutationsAndRegionGates) {
    using luminumbra::foliage::IrrigationSourceOrder;
    std::array<int, 4> permutation{0, 1, 2, 3};
    do {
        for (const bool regional : {false, true}) {
            entt::registry registry;
            for (const auto index : permutation) {
                const auto hole = registry.create();
                registry.destroy(hole);
                constexpr std::array<std::uint16_t, 4> outputs{0, 700, 65535, 999};
                spawnSource(registry,
                            index == 3 ? 1000.0f : 1.25f,
                            1.25f,
                            outputs[static_cast<std::size_t>(index)]);
            }
            registry.sort<Comp::WaterSourceComponent>(
                [](const auto& a, const auto& b) { return a.output > b.output; });
            const std::array due{Luminumbra::world::RegionKey{0, 0}};
            const auto gate = regional ? Luminumbra::world::RegionConsumerGate(registry, due)
                                       : Luminumbra::world::RegionConsumerGate{};
            IrrigationGrid legacy(4, 4), candidate(4, 4);
            for (int tick = 0; tick < 8; ++tick) {
                const auto expected = RunIrrigationOnTick(registry, legacy, kOX, kOZ, kCell, gate);
                const auto actual =
                    RunIrrigationOnTick(registry,
                                        candidate,
                                        kOX,
                                        kOZ,
                                        kCell,
                                        gate,
                                        IrrigationSourceOrder::PermutationInvariant);
                EXPECT_EQ(actual.sources, expected.sources);
                EXPECT_EQ(actual.deposited, expected.deposited);
                EXPECT_EQ(actual.drained, expected.drained);
                EXPECT_EQ(actual.sources, regional ? 3 : 4);
                EXPECT_EQ(actual.deposited, 66235);
                EXPECT_GT(candidate.AtCell(1, 1), kMoistureBaseline);
                for (int z = 0; z < 4; ++z)
                    for (int x = 0; x < 4; ++x)
                        EXPECT_EQ(candidate.AtCell(x, z), legacy.AtCell(x, z));
            }
        }
    } while (std::next_permutation(permutation.begin(), permutation.end()));
}

TEST(Irrigation, DormantReductionSaturatesDenseSourcesWithoutSignedOverflow) {
    entt::registry registry;
    constexpr int sources = 33000;
    constexpr auto output = (std::numeric_limits<std::uint16_t>::max)();
    for (int index = 0; index < sources; ++index)
        spawnSource(registry, 0.0f, 0.0f, output);
    IrrigationGrid grid(1, 1);
    const auto stats =
        RunIrrigationOnTick(registry,
                            grid,
                            kOX,
                            kOZ,
                            kCell,
                            {},
                            luminumbra::foliage::IrrigationSourceOrder::PermutationInvariant);
    EXPECT_EQ(stats.sources, sources);
    EXPECT_EQ(stats.deposited, std::int64_t{sources} * output);
    EXPECT_GT(stats.deposited, (std::numeric_limits<std::int32_t>::max)());
    EXPECT_EQ(grid.AtCell(0, 0), kMoistureMax - kMoistureDrainPerTick);
    EXPECT_EQ(stats.drained, stats.deposited - grid.AtCell(0, 0));
}

TEST(Irrigation, DenseSaturatedSourcesStaySaturatedInBothSourceOrders) {
    using luminumbra::foliage::IrrigationSourceOrder;
    // 33000 * 65535 = 2,162,655,000 exceeds INT32_MAX; a signed 32-bit sum wraps
    // negative and would clamp the cell to the dry baseline.
    constexpr int sources = 33000;
    constexpr auto output = (std::numeric_limits<std::uint16_t>::max)();
    for (const auto order :
         {IrrigationSourceOrder::Legacy, IrrigationSourceOrder::PermutationInvariant}) {
        for (const std::int32_t initial : {kMoistureBaseline, kMoistureMax}) {
            SCOPED_TRACE(static_cast<int>(order));
            SCOPED_TRACE(initial);
            entt::registry registry;
            for (int index = 0; index < sources; ++index)
                spawnSource(registry, 0.0f, 0.0f, output);
            IrrigationGrid grid(1, 1, initial);
            const auto stats = RunIrrigationOnTick(registry, grid, kOX, kOZ, kCell, {}, order);
            EXPECT_EQ(stats.sources, sources);
            EXPECT_EQ(stats.deposited, std::int64_t{sources} * output);
            EXPECT_GT(stats.deposited, std::int64_t{(std::numeric_limits<std::int32_t>::max)()});
            EXPECT_EQ(grid.AtCell(0, 0), kMoistureMax - kMoistureDrainPerTick);
            EXPECT_EQ(stats.drained, stats.deposited + initial - grid.AtCell(0, 0));
        }
    }
}

TEST(Irrigation, ApplyDepositSaturatesInsteadOfWrappingOnWetCells) {
    // Existing moisture plus an unsaturated deposit must not overflow int32
    // before the clamp (kMoistureMax + INT32_MAX wraps negative in 32 bits).
    for (const std::int32_t deposit : {(std::numeric_limits<std::int32_t>::max)(),
                                       (std::numeric_limits<std::int32_t>::max)() - 1}) {
        SCOPED_TRACE(deposit);
        IrrigationGrid grid(1, 1, kMoistureMax);
        luminumbra::foliage::ApplyDepositDiffuseDrain(grid, std::vector<std::int32_t>{deposit});
        EXPECT_EQ(grid.AtCell(0, 0), kMoistureMax - kMoistureDrainPerTick);
    }
}

// Pinned against the pre-change header: rosters whose per-cell deposit never
// overflows must produce bit-identical grids in both source orders.
TEST(Irrigation, NonOverflowingRosterGridIsUnchangedInBothSourceOrders) {
    using luminumbra::foliage::IrrigationSourceOrder;
    for (const auto order :
         {IrrigationSourceOrder::Legacy, IrrigationSourceOrder::PermutationInvariant}) {
        SCOPED_TRACE(static_cast<int>(order));
        entt::registry registry;
        spawnSource(registry, 0.5f, 0.5f, 700);
        spawnSource(registry, 0.5f, 0.5f, 65535);
        spawnSource(registry, 1.5f, 0.5f, 1000);
        spawnSource(registry, 2.5f, 2.5f, 42);
        spawnSource(registry, 9.0f, 9.0f, 5000); // outside the grid
        for (int index = 0; index < 70; ++index)
            spawnSource(registry, 3.5f, 1.5f, 65535); // 4,587,450: over the cap, under INT32_MAX
        IrrigationGrid grid(4, 4, 300);
        std::int64_t deposited = 0;
        for (int tick = 0; tick < 3; ++tick)
            deposited += RunIrrigationOnTick(registry, grid, kOX, kOZ, kCell, {}, order).deposited;
        EXPECT_EQ(deposited, 13964181);
        constexpr std::array<std::int32_t, 16> expected{122111,
                                                        57196,
                                                        285056,
                                                        1172249,
                                                        40267,
                                                        131628,
                                                        914766,
                                                        2804774,
                                                        3395,
                                                        24160,
                                                        258126,
                                                        1031475,
                                                        411,
                                                        288,
                                                        23734,
                                                        148712};
        for (int z = 0; z < 4; ++z)
            for (int x = 0; x < 4; ++x)
                EXPECT_EQ(grid.AtCell(x, z), expected[static_cast<std::size_t>(z * 4 + x)]);
    }
}

// ---- diffusion: moisture spreads to neighbours ----

TEST(Irrigation, MoistureDiffusesToNeighbours) {
    entt::registry r;
    IrrigationGrid grid(8, 8);
    spawnSource(r, 4.0f, 4.0f, 4000); // strong source so excess exceeds the share denom

    // A neighbour starts dry; after a few ticks the spreading wets it.
    EXPECT_EQ(MoistureAt(grid, 5.0f, 4.0f, kOX, kOZ, kCell), kMoistureBaseline);
    for (int t = 0; t < 4; ++t)
        RunIrrigationOnTick(r, grid, kOX, kOZ, kCell);

    EXPECT_GT(MoistureAt(grid, 5.0f, 4.0f, kOX, kOZ, kCell), kMoistureBaseline)
        << "moisture migrated from the source cell into an adjacent cell";
    EXPECT_GT(MoistureAt(grid, 4.0f, 5.0f, kOX, kOZ, kCell), kMoistureBaseline);
}

// ---- drain: fallow cells relax toward baseline ----

// A wet cell with NO source drains back toward the dry baseline over ticks.
TEST(Irrigation, FallowCellDrainsTowardBaseline) {
    entt::registry r; // empty: pure drain (no source feeding)
    IrrigationGrid grid(4, 4);
    grid.SetCell(2, 2, 2000); // a puddle, no neighbours wet
    const std::int32_t start = grid.AtCell(2, 2);

    std::int32_t prev = start;
    for (int t = 0; t < 50; ++t) {
        RunIrrigationOnTick(r, grid, kOX, kOZ, kCell);
        const std::int32_t now = grid.AtCell(2, 2);
        EXPECT_LE(now, prev) << "an unfed wet cell monotonically dries (drain + spread out)";
        prev = now;
    }
    EXPECT_LT(prev, start) << "the cell dried toward baseline";
    EXPECT_GE(prev, kMoistureBaseline) << "drain never undershoots the dry baseline";
}

// Over enough ticks an unfed grid returns ALL the way to the dry baseline.
TEST(Irrigation, FullDryDownToBaseline) {
    entt::registry r;
    IrrigationGrid grid(2, 2);
    grid.Reset(1500);
    // drain step per tick + diffusion redistribution; plenty of headroom.
    const int ticks = (1500 / kMoistureDrainPerTick) + 16;
    for (int t = 0; t < ticks; ++t)
        RunIrrigationOnTick(r, grid, kOX, kOZ, kCell);
    EXPECT_TRUE(grid.all_at(kMoistureBaseline))
        << "with no source, every cell drains fully to the dry baseline";
}

// ---- MoistureAt query stability + bounds ----

TEST(Irrigation, MoistureAtIsStableAndBounded) {
    entt::registry r;
    IrrigationGrid grid(8, 8);
    spawnSource(r, 4.0f, 4.0f, 3000);
    for (int t = 0; t < 6; ++t)
        RunIrrigationOnTick(r, grid, kOX, kOZ, kCell);

    // Repeated queries return the same value (pure read, no mutation).
    const std::int32_t a = MoistureAt(grid, 4.0f, 4.0f, kOX, kOZ, kCell);
    const std::int32_t b = MoistureAt(grid, 4.0f, 4.0f, kOX, kOZ, kCell);
    EXPECT_EQ(a, b);
    // Out-of-grid query is a defined baseline (not UB).
    EXPECT_EQ(MoistureAt(grid, -100.0f, -100.0f, kOX, kOZ, kCell), kMoistureBaseline);
    EXPECT_EQ(MoistureAt(grid, 1000.0f, 1000.0f, kOX, kOZ, kCell), kMoistureBaseline);
    // All in-grid values stay within [baseline, max].
    for (int z = 0; z < grid.height(); ++z)
        for (int x = 0; x < grid.width(); ++x) {
            EXPECT_GE(grid.AtCell(x, z), kMoistureBaseline);
            EXPECT_LE(grid.AtCell(x, z), kMoistureMax);
        }
}

// A continuously-fed grid never exceeds saturation (max) even over many ticks.
TEST(Irrigation, BoundedUnderSustainedInput) {
    entt::registry r;
    IrrigationGrid grid(1, 1);
    spawnSource(r, 0.0f, 0.0f, std::numeric_limits<std::uint16_t>::max());
    for (int t = 0; t < 100; ++t)
        RunIrrigationOnTick(r, grid, kOX, kOZ, kCell);
    EXPECT_EQ(grid.AtCell(0, 0), kMoistureMax - kMoistureDrainPerTick)
        << "each sustained deposit saturates before the fixed drain step";
}

// ---- determinism: run == replay ----

TEST(Irrigation, SystemDeterministicRunEqualsReplay) {
    auto run = [] {
        entt::registry r;
        IrrigationGrid grid(6, 6);
        spawnSource(r, 1.0f, 1.0f, 900);
        spawnSource(r, 4.0f, 2.0f, 1500);
        spawnSource(r, 1.0f, 1.0f, 600); // second source same cell
        std::vector<std::int32_t> trail;
        for (int t = 0; t < 12; ++t) {
            const auto st = RunIrrigationOnTick(r, grid, kOX, kOZ, kCell);
            trail.push_back(static_cast<std::int32_t>(st.deposited));
            trail.push_back(static_cast<std::int32_t>(st.drained));
            for (int z = 0; z < grid.height(); ++z)
                for (int x = 0; x < grid.width(); ++x)
                    trail.push_back(grid.AtCell(x, z));
        }
        return trail;
    };
    EXPECT_EQ(run(), run());
}

// Diffusion is conservative away from the boundary/drain: with drain disabled-equivalent
// (single tick, no drain effect on freshly-deposited excess beyond one step), the total
// moisture-above-baseline after one tick equals deposited minus the single drain step
// applied to wet cells. We assert the looser invariant that the grid total never exceeds
// the cumulative deposit (no moisture is created by diffusion).
TEST(Irrigation, DiffusionDoesNotCreateMoisture) {
    entt::registry r;
    IrrigationGrid grid(5, 5);
    spawnSource(r, 2.0f, 2.0f, 3000);

    std::int64_t cumulativeDeposit = 0;
    for (int t = 0; t < 8; ++t) {
        const auto st = RunIrrigationOnTick(r, grid, kOX, kOZ, kCell);
        cumulativeDeposit += st.deposited;
        std::int64_t total = 0;
        for (int z = 0; z < grid.height(); ++z)
            for (int x = 0; x < grid.width(); ++x)
                total += grid.AtCell(x, z) - kMoistureBaseline;
        EXPECT_LE(total, cumulativeDeposit)
            << "grid moisture-above-baseline never exceeds the moisture put in";
    }
}

} // namespace
