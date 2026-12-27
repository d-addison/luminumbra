#include "../fixtures/TerrainFixtureParams.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/systems/FarDensityJobs.h"
#include "luminumbra_common/systems/FarDensityRow.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/FarFrozenObservation.h"
#include "luminumbra_common/world/FarVolumeMemory.h"
#include <gtest/gtest-spi.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
using namespace Luminumbra;
using namespace std::chrono_literals;
using Systems::FarDensityBlock;
using Systems::FarDensityGrid;
using Systems::FarDensityJobs;
using Systems::FarDensityRow;
using Systems::SHIELD_WorldSystem;
using TakeResult = FarDensityJobs::TakeResult;
using Samples = std::vector<World::FarVolumeSample>;

constexpr std::uint64_t kPool = 64u << 20;

Systems::TerrainGenParams Caves() {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.caves_enabled = true;
    params.surface_breaks_enabled = true;
    return params;
}

struct Tile {
    FarDensityGrid grid;
    std::shared_ptr<std::vector<float>> heights;
    std::size_t size() const {
        return grid.side[0] * grid.side[1] * grid.side[2];
    }
};

Tile MakeTile(const SHIELD_WorldSystem& world, std::int64_t x) {
    Tile tile{{{x, -40, -72}, 8, World::FarCaveMode::BandLimited, {35, 11, 19}},
              std::make_shared<std::vector<float>>()};
    for (std::size_t z = 0; z < tile.grid.side[2]; ++z)
        for (std::size_t i = 0; i < tile.grid.side[0]; ++i)
            tile.heights->push_back(
                world.GetTerrainHeightAt(static_cast<float>(x + std::int64_t(i) * 8),
                                         static_cast<float>(-72 + std::int64_t(z) * 8)));
    return tile;
}

std::shared_ptr<FarDensityBlock> Block(const SHIELD_WorldSystem& world,
                                       const Tile& tile,
                                       const std::shared_ptr<World::FarVolumeMemoryPool>& pool,
                                       std::uint64_t headroom = 0) {
    return FarDensityBlock::Make(tile.grid,
                                 tile.heights,
                                 *tile.heights,
                                 world.water_seed_terrain_generation(),
                                 pool,
                                 headroom);
}

// Reads a tile the way a capture does: in order, sampling what no worker has finished.
struct Reader {
    std::size_t sampled = 0, copied = 0;
    Samples Read(const SHIELD_WorldSystem& world,
                 const Tile& tile,
                 FarDensityBlock* block,
                 const World::FarFrozenCaptureDeadline& deadline = {}) {
        const auto scope = world.acquire_worldgen_sample_scope();
        const auto [width, height, depth] = tile.grid.side;
        Samples all(tile.size());
        World::FarFrozenCaptureWork work({0, tile.size(), 0}, nullptr, deadline);
        FarDensityRow row(world);
        for (std::size_t z = 0; z < depth; ++z)
            for (std::size_t y = 0; y < height; ++y)
                for (std::size_t x = 0; x < width; x += FarDensityRow::kBatch) {
                    const auto count = std::min(FarDensityRow::kBatch, width - x);
                    const auto out = std::span(all).subspan((z * height + y) * width + x, count);
                    auto taken = TakeResult::NotReady;
                    if (block)
                        taken = world.far_density_jobs().Take(*block, x, y, z, out, work);
                    switch (taken) {
                        case TakeResult::Copied:
                            ++copied;
                            continue;
                        case TakeResult::Refused:
                            ADD_FAILURE()
                                << "Density batch refused at " << x << ", " << y << ", " << z;
                            return {};
                        case TakeResult::NotReady:
                            break;
                    }
                    ++sampled;
                    row.Sample({tile.grid.origin.x + std::int64_t(x) * 8,
                                tile.grid.origin.y + std::int64_t(y) * 8,
                                tile.grid.origin.z + std::int64_t(z) * 8},
                               8,
                               tile.grid.caves,
                               x,
                               std::span(*tile.heights).subspan(z * width + x, count),
                               out);
                }
        return all;
    }
};

bool SameBits(const Samples& a, const Samples& b) {
    return std::ranges::equal(a, b, [](const auto& left, const auto& right) {
        return std::bit_cast<std::uint32_t>(left.density) ==
                   std::bit_cast<std::uint32_t>(right.density) &&
               left.material == right.material;
    });
}

template<typename Condition>
bool Eventually(Condition&& condition) {
    const auto end = std::chrono::steady_clock::now() + 60s;
    while (!condition() && std::chrono::steady_clock::now() < end)
        std::this_thread::sleep_for(1ms);
    return condition();
}

TEST(FarDensityJobs, AnyNumberOfWorkersGivesTheCallersBits) {
    const SHIELD_WorldSystem alone(nullptr, nullptr, Caves(), 1337);
    std::vector<Tile> tiles;
    std::vector<Samples> expected;
    for (const std::int64_t x : {-1024, 0, 512, 4096}) {
        tiles.push_back(MakeTile(alone, x));
        expected.push_back(Reader{}.Read(alone, tiles.back(), nullptr));
    }
    for (const unsigned workers : {1u, 2u, 4u, 8u}) {
        SCOPED_TRACE(workers);
        JobSystem jobs;
        jobs.startup(workers);
        const SHIELD_WorldSystem world(&jobs, nullptr, Caves(), 1337);
        const auto pool = std::make_shared<World::FarVolumeMemoryPool>(kPool);
        std::vector<std::shared_ptr<FarDensityBlock>> blocks;
        for (const auto& tile : tiles)
            blocks.push_back(Block(world, tile, pool));
        world.PlanFarDensity(blocks);
        ASSERT_TRUE(Eventually([&] { return world.far_density_jobs().slabs_sampled() > 0; }));
        Reader reader;
        for (std::size_t i = 0; i < tiles.size(); ++i)
            EXPECT_TRUE(SameBits(reader.Read(world, tiles[i], blocks[i].get()), expected[i]));
        EXPECT_GT(reader.copied, 0u);
        // Read rows are gone, so a second capture samples them again.
        EXPECT_TRUE(SameBits(reader.Read(world, tiles[0], blocks[0].get()), expected[0]));
        blocks.clear();
        world.far_density_jobs().Drain();
        EXPECT_EQ(pool->used(), 0u);
    }
}

TEST(FarDensityJobs, WithoutWorkersTheCallerSamples) {
    const SHIELD_WorldSystem world(nullptr, nullptr, Caves(), 1337);
    const auto tile = MakeTile(world, 0);
    const auto pool = std::make_shared<World::FarVolumeMemoryPool>(kPool);
    const auto block = Block(world, tile, pool);
    world.PlanFarDensity({&block, 1});
    Reader reader;
    EXPECT_TRUE(
        SameBits(reader.Read(world, tile, block.get()), Reader{}.Read(world, tile, nullptr)));
    EXPECT_EQ(reader.copied, 0u);
}

TEST(FarDensityJobs, PlanStartsTheRunnerLimitWithOneWake) {
    constexpr std::size_t kWorkers = 4;
    constexpr std::size_t kRunners = kWorkers - 1;
    std::atomic<std::size_t> entered{0};
    std::atomic<bool> timed_out{false};
    JobSystem jobs;
    jobs.startup(kWorkers);
    const SHIELD_WorldSystem world(&jobs, nullptr, Caves(), 1337);
    const auto tile = MakeTile(world, 0);
    const auto pool = std::make_shared<World::FarVolumeMemoryPool>(kPool);
    const auto block = Block(world, tile, pool);
    ASSERT_TRUE(block);
    std::promise<void> release;
    const auto gate = release.get_future().share();
    world.far_density_jobs().set_hook_for_testing([&, gate] {
        ++entered;
        if (gate.wait_for(10s) != std::future_status::ready) {
            timed_out = true;
        }
    });
    ASSERT_TRUE(Eventually([&] { return jobs.get_runtime_stats().sleeping_workers == kWorkers; }));
    const auto before = jobs.get_runtime_stats();
    world.PlanFarDensity({&block, 1});
    ASSERT_TRUE(Eventually([&] { return entered.load() >= kRunners; }));
    // Replanning the same block while the first slabs are held needs no more runners.
    world.PlanFarDensity({&block, 1});
    const auto held = jobs.get_runtime_stats();
    EXPECT_EQ(entered.load(), kRunners);
    EXPECT_EQ(held.sleeping_workers, 1u);
    EXPECT_EQ(held.queue_depth, 0u);
    EXPECT_EQ(held.worker_wake_calls - before.worker_wake_calls, 1u);
    EXPECT_EQ(held.worker_wake_permits - before.worker_wake_permits, kRunners);
    release.set_value();
    ASSERT_TRUE(
        Eventually([&] { return world.far_density_jobs().slabs_sampled() == tile.grid.side[2]; }));
    world.far_density_jobs().Drain();
    EXPECT_FALSE(timed_out.load());
    EXPECT_EQ(entered.load(), tile.grid.side[2]);
}

TEST(FarDensityJobs, ExpiredDeadlineLeavesReadyBatchUntouched) {
    JobSystem jobs;
    jobs.startup(1);
    const SHIELD_WorldSystem world(&jobs, nullptr, Caves(), 1337);
    const auto tile = MakeTile(world, 0);
    const auto pool = std::make_shared<World::FarVolumeMemoryPool>(kPool);
    const auto block = Block(world, tile, pool);
    ASSERT_TRUE(block);
    world.PlanFarDensity({&block, 1});
    jobs.shutdown();
    ASSERT_GT(world.far_density_jobs().slabs_sampled(), 0u);

    // Finishing the last row would release the slab, so the same batch must still be readable.
    Samples out(FarDensityRow::kBatch, World::FarVolumeSample{0.0f, 255});
    const auto before = out;
    const auto x = tile.grid.side[0] - out.size();
    const auto y = tile.grid.side[1] - 1;
    const World::FarFrozenCaptureWork::Counts limits{0, out.size(), 0};
    const World::FarFrozenCaptureDeadline deadline{
        [](const void*) noexcept -> std::uint64_t { return 1; }, nullptr, 1};
    World::FarFrozenCaptureWork expired(limits, nullptr, deadline);
    const auto& ahead = world.far_density_jobs();
    EXPECT_EQ(ahead.Take(*block, x, y, 0, out, expired), TakeResult::Refused);
    EXPECT_TRUE(expired.deadline_exceeded());
    EXPECT_EQ(expired.counts().density, 0u);
    EXPECT_EQ(out, before);

    Reader reader;
    EXPECT_NONFATAL_FAILURE(reader.Read(world, tile, block.get(), deadline),
                            "Density batch refused at 0, 0, 0");
    EXPECT_EQ(reader.sampled, 0u);
    EXPECT_EQ(reader.copied, 0u);

    World::FarFrozenCaptureWork allowed(limits);
    EXPECT_EQ(ahead.Take(*block, x, y, 0, out, allowed), TakeResult::Copied);
    EXPECT_EQ(allowed.counts().density, out.size());
    EXPECT_NE(out, before);
}

TEST(FarDensityJobs, BusyWorkersDoNotHoldUpTheCaller) {
    std::promise<void> started, release;
    JobSystem jobs;
    jobs.startup(1);
    const SHIELD_WorldSystem world(&jobs, nullptr, Caves(), 1337);
    jobs.dispatch([&] {
        started.set_value();
        release.get_future().wait();
    });
    started.get_future().wait();
    const auto tile = MakeTile(world, 0);
    const auto pool = std::make_shared<World::FarVolumeMemoryPool>(kPool);
    const auto block = Block(world, tile, pool);
    world.PlanFarDensity({&block, 1});
    Reader reader;
    const auto read = reader.Read(world, tile, block.get());
    release.set_value();
    EXPECT_TRUE(block);
    EXPECT_GT(reader.sampled, 0u);
    EXPECT_EQ(reader.copied, 0u);
    EXPECT_TRUE(SameBits(read, Reader{}.Read(world, tile, nullptr)));
}

TEST(FarDensityJobs, ACaptureCaughtUpWithTheWorkersCarriesOnItself) {
    std::promise<void> started, release;
    const auto released = release.get_future().share();
    std::atomic<int> calls = 0;
    JobSystem jobs;
    jobs.startup(1);
    const SHIELD_WorldSystem world(&jobs, nullptr, Caves(), 1337);
    world.far_density_jobs().set_hook_for_testing([&] {
        if (++calls == 1)
            started.set_value();
        released.wait();
    });
    const auto tile = MakeTile(world, 0);
    const auto pool = std::make_shared<World::FarVolumeMemoryPool>(kPool);
    const auto block = Block(world, tile, pool);
    world.PlanFarDensity({&block, 1});
    started.get_future().wait();
    // The only worker is stuck in the first slab.
    Reader reader;
    const auto read = reader.Read(world, tile, block.get());
    release.set_value();
    EXPECT_TRUE(block);
    EXPECT_GT(reader.sampled, 0u);
    EXPECT_EQ(reader.copied, 0u);
    EXPECT_TRUE(SameBits(read, Reader{}.Read(world, tile, nullptr)));
    // It leaves alone the slabs the capture has begun.
    world.far_density_jobs().Drain();
    EXPECT_EQ(world.far_density_jobs().slabs_sampled(), 1u);
}

TEST(FarDensityJobs, AFailedSlabIsLeftToTheCaller) {
    std::atomic<int> calls = 0;
    JobSystem jobs;
    jobs.startup(1);
    SHIELD_WorldSystem world(&jobs, nullptr, Caves(), 1337);
    world.far_density_jobs().set_hook_for_testing([&] {
        ++calls;
        throw std::runtime_error("sampling failed");
    });
    auto tile = MakeTile(world, 0);
    const auto pool = std::make_shared<World::FarVolumeMemoryPool>(kPool);
    auto block = Block(world, tile, pool);
    // The only worker takes jobs in order, so whatever was planned has had its turn.
    const auto let_the_worker_run = [&jobs] {
        auto ran = std::make_shared<std::promise<void>>();
        auto done = ran->get_future();
        jobs.dispatch([ran] { ran->set_value(); });
        done.wait();
    };
    world.PlanFarDensity({&block, 1});
    let_the_worker_run();
    EXPECT_EQ(calls, 1);
    Reader reader;
    EXPECT_TRUE(
        SameBits(reader.Read(world, tile, block.get()), Reader{}.Read(world, tile, nullptr)));
    EXPECT_EQ(reader.copied, 0u);
    // Nothing more is tried in this world.
    block = Block(world, tile, pool);
    world.PlanFarDensity({&block, 1});
    let_the_worker_run();
    EXPECT_EQ(calls, 1);
    // A reset world starts over.
    world.far_density_jobs().set_hook_for_testing({});
    world.set_seed(7331);
    tile = MakeTile(world, 0);
    block = Block(world, tile, pool);
    world.PlanFarDensity({&block, 1});
    EXPECT_TRUE(Eventually([&] { return world.far_density_jobs().slabs_sampled() > 0; }));
}

TEST(FarDensityJobs, ABlockFromAnotherWorldgenIsNotUsed) {
    JobSystem jobs;
    jobs.startup(2);
    SHIELD_WorldSystem world(&jobs, nullptr, Caves(), 1337);
    const auto tile = MakeTile(world, 0);
    const auto pool = std::make_shared<World::FarVolumeMemoryPool>(kPool);
    const auto block = Block(world, tile, pool);
    world.PlanFarDensity({&block, 1});
    ASSERT_TRUE(
        Eventually([&] { return world.far_density_jobs().slabs_sampled() == tile.grid.side[2]; }));
    world.set_seed(7331);
    Samples out(4);
    World::FarFrozenCaptureWork work({0, out.size(), 0});
    EXPECT_EQ(world.far_density_jobs().Take(*block, 0, 0, 0, out, work), TakeResult::NotReady);
    EXPECT_EQ(work.counts().density, 0u);
}

TEST(FarDensityJobs, DroppingATileOrTheWorldDropsWhatIsWaiting) {
    std::atomic<unsigned> slabs = 0;
    JobSystem jobs;
    jobs.startup(2);
    auto world = std::make_unique<SHIELD_WorldSystem>(&jobs, nullptr, Caves(), 1337);
    world->far_density_jobs().set_hook_for_testing([&] {
        ++slabs;
        std::this_thread::sleep_for(20ms);
    });
    const auto tile = MakeTile(*world, 0);
    const auto pool = std::make_shared<World::FarVolumeMemoryPool>(kPool);
    auto block = Block(*world, tile, pool);
    world->PlanFarDensity({&block, 1});
    ASSERT_TRUE(Eventually([&] { return slabs > 0; }));
    block.reset();
    ASSERT_TRUE(Eventually([&] { return pool->used() == 0; }));
    EXPECT_LT(slabs, tile.grid.side[2]);

    block = Block(*world, tile, pool);
    const auto before = slabs.load();
    world->PlanFarDensity({&block, 1});
    ASSERT_TRUE(Eventually([&] { return slabs > before; }));
    world.reset();
    const auto left = slabs.load();
    EXPECT_LT(left - before, tile.grid.side[2]);
    std::this_thread::sleep_for(50ms);
    EXPECT_EQ(slabs, left);
}

TEST(FarDensityJobs, SamplesAreChargedAndLeaveTheHeadroomFree) {
    const SHIELD_WorldSystem world(nullptr, nullptr, Caves(), 1337);
    const auto tile = MakeTile(world, 0);
    const auto bytes = tile.size() * sizeof(World::FarVolumeSample);
    const auto pool = std::make_shared<World::FarVolumeMemoryPool>(2 * bytes);
    EXPECT_FALSE(Block(world, tile, pool, bytes));
    EXPECT_EQ(pool->used(), 0u);
    const auto block = Block(world, tile, pool);
    ASSERT_TRUE(block);
    EXPECT_GE(pool->used(), bytes);
    EXPECT_FALSE(Block(world, tile, pool));
}
} // namespace
