#include <gtest/gtest.h>

#include "app/BackgroundWorldScanState.h"

#include <chrono>
#include <memory>
#include <semaphore>
#include <thread>
#include <vector>

using Luminumbra::Client::App::BackgroundWorldScan;
using Luminumbra::Client::App::BackgroundWorldScanState;
using Luminumbra::Client::App::DrainBackgroundWorldScan;
using Luminumbra::Client::App::WaitForBackgroundWorldScan;
using namespace std::chrono_literals;

TEST(BackgroundWorldScanState, TwoConsecutiveWorldsEachClaimOnce) {
    Luminumbra::JobSystem jobs;
    BackgroundWorldScanState state;
    EXPECT_TRUE(state.TryClaimDispatch());
    state.scan = std::make_shared<BackgroundWorldScan>();
    EXPECT_FALSE(state.TryClaimDispatch());
    // Consuming results in the current world must not allow another dispatch.
    state.scan.reset();
    EXPECT_FALSE(state.TryClaimDispatch());
    DrainBackgroundWorldScan(state, jobs);
    EXPECT_TRUE(state.TryClaimDispatch());
    EXPECT_FALSE(state.TryClaimDispatch());
    jobs.shutdown();
}

TEST(BackgroundWorldScanState, WaitRetainsResultsAndClaim) {
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    BackgroundWorldScanState state;
    EXPECT_TRUE(state.TryClaimDispatch());
    state.scan = std::make_shared<BackgroundWorldScan>();
    const auto results = state.scan;
    state.handle = jobs.dispatch_batch(std::vector<Luminumbra::Job>{[results] {
        results->doline_surface_h = 42.0f;
    }});

    WaitForBackgroundWorldScan(state, jobs);
    EXPECT_EQ(state.scan, results);
    EXPECT_FLOAT_EQ(results->doline_surface_h, 42.0f);
    EXPECT_FALSE(state.handle.counter);
    EXPECT_FALSE(state.handle.completion);
    EXPECT_FALSE(state.TryClaimDispatch());
    WaitForBackgroundWorldScan(state, jobs);
    EXPECT_EQ(state.scan, results);
    EXPECT_FALSE(state.TryClaimDispatch());
    jobs.shutdown();
}

TEST(BackgroundWorldScanState, DrainWaitsBeforeResettingClaimAndResults) {
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    BackgroundWorldScanState state;
    EXPECT_TRUE(state.TryClaimDispatch());
    state.scan = std::make_shared<BackgroundWorldScan>();
    const std::weak_ptr<BackgroundWorldScan> results = state.scan;
    std::binary_semaphore job_started{0};
    std::binary_semaphore release_job{0};
    std::binary_semaphore drain_started{0};
    std::binary_semaphore drain_returned{0};
    state.handle = jobs.dispatch_batch(std::vector<Luminumbra::Job>{[&] {
        job_started.release();
        release_job.acquire();
    }});
    // Positive waits block: a load-dependent deadline would fail on a busy
    // host, and a real hang is caught by the CTest timeout instead.
    job_started.acquire();
    std::thread drainer([&] {
        drain_started.release();
        DrainBackgroundWorldScan(state, jobs);
        drain_returned.release();
    });

    drain_started.acquire();
    // A bounded wait observes non-completion while the job's latch is held;
    // no sleep or scheduler timing releases the job.
    EXPECT_FALSE(drain_returned.try_acquire_for(20ms));
    EXPECT_TRUE(state.dispatched.load(std::memory_order_relaxed));
    EXPECT_FALSE(state.TryClaimDispatch());
    EXPECT_FALSE(results.expired());
    // No fatal assertions before releasing: even a failed expectation must
    // unblock both threads and shut the pool down.
    release_job.release();
    drain_returned.acquire();
    drainer.join();
    EXPECT_FALSE(state.scan);
    EXPECT_TRUE(results.expired());
    EXPECT_FALSE(state.handle.counter);
    EXPECT_FALSE(state.handle.completion);
    EXPECT_TRUE(state.TryClaimDispatch());
    jobs.shutdown();
}

TEST(BackgroundWorldScanState, IdleDrainIsSafeAndIdempotent) {
    Luminumbra::JobSystem jobs;
    BackgroundWorldScanState state;
    DrainBackgroundWorldScan(state, jobs);
    DrainBackgroundWorldScan(state, jobs);
    EXPECT_FALSE(state.scan);
    EXPECT_FALSE(state.handle.counter);
    EXPECT_FALSE(state.handle.completion);
    EXPECT_TRUE(state.TryClaimDispatch());
    EXPECT_FALSE(state.TryClaimDispatch());
    jobs.shutdown();
}
