// Terrain relief baked on workers ahead of far-land planning (#2979).
#include "../fixtures/TerrainFixtureParams.h"
#include "../support/GameSessionTestWorld.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/RegionCache.h"
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
using namespace Luminumbra;
using namespace std::chrono_literals;
using Cache = World::RegionCache<int>;
using Systems::GroundArea;
using Systems::SHIELD_WorldSystem;
using GroundState = SHIELD_WorldSystem::GroundState;

TEST(RegionCache, OneThreadBuildsARegionAndTheOthersWaitForIt) {
    Cache cache(8);
    std::atomic<int> builds = 0;
    std::vector<std::jthread> threads;
    std::atomic<int> sum = 0;
    for (int i = 0; i < 8; ++i)
        threads.emplace_back([&] {
            sum += *cache.get({3, -4}, [&] {
                ++builds;
                std::this_thread::sleep_for(20ms);
                return 7;
            });
        });
    threads.clear();
    EXPECT_EQ(builds, 1);
    EXPECT_EQ(sum, 56);
    EXPECT_EQ(cache.stats().built, 1u);
}

TEST(RegionCache, TheNextInLineBuildsAfterAFailure) {
    Cache cache(8);
    std::promise<void> started, fail;
    auto first = std::async(std::launch::async, [&] {
        cache.get({0, 0}, [&]() -> int {
            started.set_value();
            fail.get_future().wait();
            throw std::runtime_error("bake failed");
        });
    });
    started.get_future().wait();
    auto second =
        std::async(std::launch::async, [&] { return *cache.get({0, 0}, [] { return 5; }); });
    fail.set_value();
    EXPECT_THROW(first.get(), std::runtime_error);
    EXPECT_EQ(second.get(), 5);
}

TEST(RegionCache, ACallerThatWillNotWaitGetsNothingFromABusyRegion) {
    Cache cache(8);
    std::promise<void> started, finish;
    auto first = std::async(std::launch::async, [&] {
        return *cache.get({0, 0}, [&] {
            started.set_value();
            finish.get_future().wait();
            return 7;
        });
    });
    started.get_future().wait();
    EXPECT_EQ(cache.try_get({0, 0}, [] { return 5; }), nullptr);
    EXPECT_EQ(*cache.try_get({1, 0}, [] { return 5; }), 5) << "other regions are free";
    EXPECT_EQ(cache.stats().waits, 0u);
    auto second =
        std::async(std::launch::async, [&] { return *cache.get({0, 0}, [] { return 5; }); });
    while (cache.stats().waits == 0)
        std::this_thread::yield();
    finish.set_value();
    EXPECT_EQ(first.get(), 7);
    EXPECT_EQ(second.get(), 7);
    EXPECT_EQ(cache.stats().waits, 1u);
    EXPECT_EQ(*cache.try_get({0, 0}, [] { return 5; }), 7);
}

TEST(RegionCache, OfTwoValuesForOneRegionTheFirstStays) {
    Cache cache(8);
    const auto first = std::make_shared<const int>(1);
    EXPECT_EQ(cache.insert({2, 2}, first), first);
    EXPECT_EQ(cache.insert({2, 2}, std::make_shared<const int>(1)), first);
    EXPECT_EQ(cache.stats().entries, 1u);
}

TEST(RegionCache, MakingRoomLooksAtAFewRegionsHoweverManyThereAre) {
    constexpr int kSize = 4096;
    Cache cache(kSize);
    for (int i = 0; i < kSize; ++i)
        cache.insert({i, 0}, std::make_shared<const int>(i));
    EXPECT_EQ(cache.stats().looks, 0u);
    // Every region is in use, which is the longest search there is.
    std::uint64_t looks = 0;
    for (int i = 0; i < 100; ++i) {
        for (int j = 0; j < kSize; ++j)
            cache.read({j, 0}, [](const Cache::Entry&) {});
        cache.insert({i, 1}, std::make_shared<const int>(i));
        const auto now = cache.stats().looks;
        EXPECT_LE(now - looks, 16u);
        looks = now;
    }
    EXPECT_GE(looks, 100u);
}

TEST(RegionCache, StaysWithinItsSizeAndKeepsRegionsInUse) {
    Cache cache(64);
    int visited = 0;
    for (int i = 0; i < 1000; ++i) {
        EXPECT_EQ(*cache.get({i, 0}, [i] { return i; }), i);
        // Read all the time, so there is always something older to drop.
        visited += cache.read({0, 0}, [](const Cache::Entry&) {});
    }
    EXPECT_EQ(visited, 1000);
    EXPECT_EQ(cache.stats().entries, 64u);
    EXPECT_EQ(cache.stats().peak_entries, 64u);
    EXPECT_EQ(cache.stats().built, 1000u);
    EXPECT_TRUE(cache.contains({999, 0}));
}

TEST(RegionCache, AnEmptyResultIsAlsoCached) {
    Cache cache(4);
    EXPECT_FALSE(cache.get_shared({3, -2}, [] { return Cache::Entry{}; }));
    EXPECT_TRUE(cache.contains({3, -2}));
    EXPECT_FALSE(cache.get({3, -2}, [] { return 42; }));
    EXPECT_EQ(cache.stats().built, 1u);
}

Systems::TerrainGenParams Relief(bool lakes) {
    auto params = Luminumbra::Test::SyntheticTerrainParams();
    params.hydro_enabled = true;
    params.hydro_iterations = 4;
    params.lakes_enabled = lakes;
    return params;
}

GroundState Settle(const SHIELD_WorldSystem& world, const GroundArea& area) {
    auto state = world.GroundStateOf(area);
    for (const auto end = std::chrono::steady_clock::now() + 60s;
         state == GroundState::Baking && std::chrono::steady_clock::now() < end;
         state = world.GroundStateOf(area))
        std::this_thread::sleep_for(100us);
    return state;
}

// 3 x 3 relief regions on both sides of the origin.
constexpr GroundArea kArea{-700.0f, -700.0f, 700.0f, 700.0f};

TEST(GroundBakes, ReadyGroundNeedsNoBakeAndHasTheSameHeights) {
    for (const bool lakes : {false, true}) {
        const SHIELD_WorldSystem alone(nullptr, nullptr, Relief(lakes), 1337);
        for (const std::size_t workers : {1u, 4u}) {
            std::atomic<unsigned> bakes = 0;
            JobSystem jobs;
            jobs.startup(workers);
            SHIELD_WorldSystem world(&jobs, nullptr, Relief(lakes), 1337);
            // Uneven delays finish the bakes in another order than they were asked for.
            world.set_ground_bake_hook_for_testing([&] {
                std::this_thread::sleep_for(std::chrono::microseconds(++bakes * 7919 % 3000));
            });
            ASSERT_TRUE(world.QueueGroundBakes(kArea));
            ASSERT_EQ(Settle(world, kArea), GroundState::Ready);
            const auto built = world.hydro_cache_stats().built;
            EXPECT_GT(built, 8u);
            for (float z = kArea.min_z; z <= kArea.max_z; z += 100.0f)
                for (float x = kArea.min_x; x <= kArea.max_x; x += 100.0f)
                    ASSERT_EQ(world.GetTerrainHeightAt(x, z), alone.GetTerrainHeightAt(x, z))
                        << x << ' ' << z << " with " << workers << " workers";
            EXPECT_EQ(world.hydro_cache_stats().built, built);
            // Asked for twice above, baked once.
            if (!lakes) {
                EXPECT_EQ(bakes, built);
            }
        }
    }
}

TEST(GroundBakes, TheQueueIsBounded) {
    std::promise<void> release;
    std::atomic<unsigned> bakes = 0;
    const auto released = release.get_future().share();
    JobSystem jobs;
    jobs.startup(1);
    SHIELD_WorldSystem world(&jobs, nullptr, Relief(false), 1337);
    world.set_ground_bake_hook_for_testing([&] {
        ++bakes;
        released.wait();
    });
    EXPECT_FALSE(world.QueueGroundBakes({0.0f, 0.0f, 50'000.0f, 50'000.0f}));
    // One runner on one worker, however much is asked for.
    EXPECT_LE(jobs.get_runtime_stats().queue_depth, 1u);
    // What planning needs next still gets in.
    EXPECT_EQ(world.GroundStateOf(kArea), GroundState::Baking);
    release.set_value();
    EXPECT_EQ(Settle(world, kArea), GroundState::Ready);
    // It went ahead of the 512 that were waiting.
    EXPECT_LT(bakes, 64u);
}

TEST(GroundBakes, TerrainNearThePlayerWaitsForOneBakeAtMost) {
    std::promise<void> started, release;
    std::atomic<unsigned> bakes = 0;
    const auto released = release.get_future().share();
    std::promise<unsigned> ran;
    JobSystem jobs;
    jobs.startup(1);
    SHIELD_WorldSystem world(&jobs, nullptr, Relief(false), 1337);
    world.set_ground_bake_hook_for_testing([&] {
        if (++bakes == 1)
            started.set_value();
        released.wait();
    });
    world.QueueGroundBakes({0.0f, 0.0f, 5'000.0f, 5'000.0f});
    started.get_future().wait();
    jobs.dispatch([&] { ran.set_value(bakes); });
    release.set_value();
    EXPECT_EQ(ran.get_future().get(), 1u);
}

TEST(GroundBakes, LeavingTheWorldDropsWhatIsWaiting) {
    std::atomic<unsigned> bakes = 0;
    std::promise<void> started;
    JobSystem jobs;
    jobs.startup(2);
    auto world = std::make_unique<SHIELD_WorldSystem>(&jobs, nullptr, Relief(true), 1337);
    world->set_ground_bake_hook_for_testing([&] {
        if (++bakes == 1)
            started.set_value();
        std::this_thread::sleep_for(5ms);
    });
    world->QueueGroundBakes({0.0f, 0.0f, 50'000.0f, 50'000.0f});
    started.get_future().wait();
    world.reset();
    EXPECT_LT(bakes, 64u);
    const auto left = bakes.load();
    std::this_thread::sleep_for(20ms);
    EXPECT_EQ(bakes, left);
}

TEST(GroundBakes, WithoutWorkersTheCallerBakes) {
    const GroundArea far{20'000.0f, 0.0f, 20'100.0f, 100.0f};
    const SHIELD_WorldSystem alone(nullptr, nullptr, Relief(false), 1337);
    EXPECT_EQ(alone.GroundStateOf(far), GroundState::Unaided);

    std::promise<void> started;
    std::atomic<unsigned> bakes = 0;
    JobSystem jobs;
    jobs.startup(2);
    SHIELD_WorldSystem world(&jobs, nullptr, Relief(false), 1337);
    world.set_ground_bake_hook_for_testing([&] {
        if (++bakes == 1)
            started.set_value();
        std::this_thread::sleep_for(5ms);
    });
    world.QueueGroundBakes({0.0f, 0.0f, 5'000.0f, 5'000.0f});
    started.get_future().wait();
    jobs.shutdown();
    EXPECT_EQ(world.GroundStateOf(far), GroundState::Unaided);
    EXPECT_EQ(world.GetTerrainHeightAt(20'050.0f, 50.0f),
              alone.GetTerrainHeightAt(20'050.0f, 50.0f));
}

TEST(GroundBakes, AFailedBakeIsLeftToTheCaller) {
    JobSystem jobs;
    jobs.startup(2);
    SHIELD_WorldSystem world(&jobs, nullptr, Relief(false), 1337);
    world.set_ground_bake_hook_for_testing([] { throw std::runtime_error("bake failed"); });
    EXPECT_EQ(Settle(world, kArea), GroundState::Unaided);
    const SHIELD_WorldSystem alone(nullptr, nullptr, Relief(false), 1337);
    EXPECT_EQ(world.GetTerrainHeightAt(16.0f, 16.0f), alone.GetTerrainHeightAt(16.0f, 16.0f));
    // A reset world starts over.
    world.set_ground_bake_hook_for_testing({});
    world.set_seed(7331);
    EXPECT_EQ(Settle(world, kArea), GroundState::Ready);
}

TEST(GroundBakes, OnlyAClientKeepsTheLargeCache) {
    SHIELD_WorldSystem world(nullptr, nullptr, Relief(false), 1337);
    EXPECT_EQ(world.hydro_cache_regions(), 2048u);
    world.set_hydro_cache_regions(SHIELD_WorldSystem::kClientHydroCacheRegions);
    EXPECT_EQ(world.hydro_cache_regions() * SHIELD_WorldSystem::kHydroRegionBytes, 128u << 20);
    // The size outlives a reset.
    world.set_seed(7331);
    EXPECT_EQ(world.hydro_cache_regions(), 8192u);
}

TEST(GroundBakes, LakeBudgetsSurviveResetAndDetachedSamplersKeepTheirEpoch) {
    SHIELD_WorldSystem server(nullptr, nullptr, Relief(true), 1337);
    SHIELD_WorldSystem client(nullptr, nullptr, Relief(true), 1337);
    client.set_hydro_cache_regions(SHIELD_WorldSystem::kClientHydroCacheRegions);
    const auto small = server.lake_cache_stats();
    const auto large = client.lake_cache_stats();
    EXPECT_EQ(small.shapes.limit, 128u);
    EXPECT_EQ(small.candidates.limit, 256u);
    EXPECT_EQ(small.neighborhoods.limit, 1024u);
    EXPECT_EQ(large.shapes.limit, 512u);
    EXPECT_EQ(large.candidates.limit, 1024u);
    EXPECT_EQ(large.neighborhoods.limit, 4096u);
    const auto level = client.GeneratedWaterAt(10.0f, -10.0f).level;
    EXPECT_EQ(level, server.GeneratedWaterAt(10.0f, -10.0f).level);
    const auto sampler = client.capture_water_seed_sampler();
    EXPECT_TRUE(sampler->LakesReadyAt(10.0f, -10.0f));
    EXPECT_GT(client.lake_cache_stats().payload_bytes, 0u);
    client.set_seed(7331);
    EXPECT_EQ(client.lake_cache_stats().shapes.limit, large.shapes.limit);
    EXPECT_EQ(client.lake_cache_stats().payload_bytes, 0u);
    EXPECT_FALSE(client.LakesReadyAt(10.0f, -10.0f));
    EXPECT_EQ(sampler->GeneratedWaterAt(10.0f, -10.0f).level, level);
    EXPECT_EQ(sampler->lake_cache_stats().neighborhoods.built, 1u);
}

TEST(GroundBakes, ASessionGivesItsWorldsTheSizeItWasSet) {
    const TestSupport::HeadlessRoot root;
    JobSystem jobs;
    jobs.startup(1);
    world::GameSession client, server;
    for (auto* session : {&client, &server}) {
        session->SetRootPath(root.root_string());
        session->SetJobSystem(&jobs);
    }
    client.SetGroundCacheRegions(SHIELD_WorldSystem::kClientHydroCacheRegions);
    ASSERT_TRUE(server.CreateWorld("Ground", "1337", "default")) << server.GetWorldOpenError();
    EXPECT_EQ(server.GetWorldSystem()->hydro_cache_regions(), 2048u);
    ASSERT_TRUE(client.LoadWorld(server.GetMetadata().worldId)) << client.GetWorldOpenError();
    EXPECT_EQ(client.GetWorldSystem()->hydro_cache_regions(), 8192u);
    ASSERT_TRUE(client.CreateWorld("Ground 2", "1337", "default")) << client.GetWorldOpenError();
    EXPECT_EQ(client.GetWorldSystem()->hydro_cache_regions(), 8192u);
}
} // namespace
