#include "luminumbra_common/core/JobSystem.h"

#include "luminumbra_common/core/StepMarker.h"

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <future>
#include <iostream>
#include <latch>
#include <memory>
#include <mutex>
#include <semaphore>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;

TEST(StepMarkerClock, CombinesKernelAndUserTicksBeforeConvertingToNanoseconds) {
    using namespace Luminumbra::Core;
    EXPECT_EQ(ThreadTimeNs(1, UINT32_MAX, 2, 1), (4ULL << 32) * 100);
    EXPECT_EQ(ThreadTimeNs(0, 12, 0, 45), 5700u);
    EXPECT_EQ(ThreadTimeNs(UINT32_MAX, 1, 0, 0), 0u);
    EXPECT_EQ(ThreadTimeNs(0, 1, UINT32_MAX, 0), 0u);
    EXPECT_EQ(ThreadTimeDelta(900, 1200), 300u);
    EXPECT_EQ(ThreadTimeDelta(0, 1200), 1200u);
    EXPECT_EQ(ThreadTimeDelta(std::nullopt, 1200), 0u);
    EXPECT_EQ(ThreadTimeDelta(10, std::nullopt), 0u);
    EXPECT_EQ(ThreadTimeDelta(1200, 0), 0u);
    EXPECT_EQ(ThreadTimeDelta(100, 99), 0u);
}

template<typename Predicate>
bool WaitUntil(Predicate ready) {
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (!ready()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

// The producer always hands work to a sleeping worker. Keep the wait for
// acknowledgement out of the interval, and retain the raw tail for review.
TEST(JobDispatchTiming, SleepingWorker) {
    using Luminumbra::Core::StepMarkerLog;
    const Luminumbra::Core::StepMarker marker("dispatch_probe", 0);
    constexpr std::size_t samples = 4096;
    struct Sample {
        std::uint64_t wall;
        std::uint64_t cpu;
    };
    const auto time_call = [](auto&& submit) {
        const auto cpu = StepMarkerLog::ReadThreadCpuNs();
        const auto start = StepMarkerLog::NowNs();
        submit();
        const auto wall = StepMarkerLog::NowNs() - start;
        return Sample{wall,
                      Luminumbra::Core::ThreadTimeDelta(cpu, StepMarkerLog::ReadThreadCpuNs())};
    };
    std::vector<Sample> control(samples), actual(samples);
    // Minimal condition-variable control. The producer can only take the
    // mutex after wait has atomically released it. No second notification
    // can satisfy the predicate for the next iteration.
    std::mutex mutex;
    std::condition_variable wake;
    std::binary_semaphore ready(0);
    bool pending = false;
    std::thread worker([&] {
        std::unique_lock lock(mutex);
        for (std::size_t i = 0; i < samples; ++i) {
            ready.release();
            wake.wait(lock, [&] { return pending; });
            pending = false;
        }
    });
    for (auto& sample : control) {
        ready.acquire();
        sample = time_call([&] {
            {
                const std::lock_guard lock(mutex);
                pending = true;
            }
            wake.notify_one();
        });
    }
    worker.join();

    std::atomic<std::size_t> completed{0};
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    const auto deadline = std::chrono::steady_clock::now() + 90s;
    for (std::size_t i = 0; i < samples; ++i) {
        while (completed.load() != i || jobs.get_runtime_stats().sleeping_workers != 1) {
            ASSERT_LT(std::chrono::steady_clock::now(), deadline);
            std::this_thread::yield();
        }
        actual[i] = time_call([&] { jobs.dispatch([&] { ++completed; }); });
    }
    jobs.shutdown();
    ASSERT_EQ(completed.load(), samples);
    if (!Luminumbra::Core::ReadEnvironment("LUMINUMBRA_DISPATCH_BENCH"))
        return;
    for (std::size_t i = 0; i < samples; ++i) {
        std::cout << "dispatch_ns " << i << ' ' << control[i].wall << ' ' << control[i].cpu << ' '
                  << actual[i].wall << ' ' << actual[i].cpu << '\n';
    }
}

TEST(JobSystemWakeTest, ConcurrentDispatchersWakeEveryIdleRound) {
#if defined(__SANITIZE_THREAD__)
    std::cout << "thread_sanitizer active\n";
#elif defined(__clang__)
#if __has_feature(thread_sanitizer)
    std::cout << "thread_sanitizer active\n";
#endif
#endif
    constexpr std::size_t kWorkers = 4;
    constexpr std::size_t kDispatchers = 8;
    constexpr std::size_t kRounds = 32;
    constexpr std::size_t kBurst = 16;
    std::vector<std::atomic<int>> hits(kDispatchers * kRounds * kBurst);
    Luminumbra::JobSystem jobs;
    jobs.startup(kWorkers);
    const auto idle = [&jobs] {
        const auto stats = jobs.get_runtime_stats();
        return stats.sleeping_workers == kWorkers && stats.queue_depth == 0;
    };
    ASSERT_TRUE(WaitUntil(idle));
    for (std::size_t round = 0; round < kRounds; ++round) {
        std::latch ready(kDispatchers);
        std::vector<std::jthread> producers;
        std::promise<void> start;
        const auto gate = start.get_future().share();
        for (std::size_t id = 0; id < kDispatchers; ++id) {
            producers.emplace_back([&, gate, sender = round * kDispatchers + id] {
                const auto lane = sender % 2 == 0 ? Luminumbra::JobPriority::High
                                                  : Luminumbra::JobPriority::Normal;
                ready.count_down();
                gate.wait();
                for (std::size_t offset = 0; offset < kBurst; ++offset) {
                    const auto index = sender * kBurst + offset;
                    jobs.dispatch([&hits, index] { ++hits[index]; }, lane);
                }
            });
        }
        ready.wait();
        start.set_value();
        producers.clear();
        // No later dispatch or shutdown can rescue a stranded job.
        ASSERT_TRUE(WaitUntil(idle)) << "round " << round;
    }
    for (const auto& count : hits) {
        EXPECT_EQ(count.load(), 1);
    }
}

TEST(JobSystemWakeTest, OversizedBatchWakesPoolOnceAndSkipsBusyWorkers) {
    constexpr std::size_t kWorkers = 3;
    constexpr std::size_t kJobs = 513;
    std::atomic<std::size_t> entered{0};
    std::atomic<bool> timed_out{false};
    auto extra = std::make_shared<std::atomic<int>>(0);
    Luminumbra::JobSystem jobs;
    jobs.startup(kWorkers);
    ASSERT_TRUE(WaitUntil([&] { return jobs.get_runtime_stats().sleeping_workers == kWorkers; }));
    std::promise<void> release;
    const auto gate = release.get_future().share();
    const std::vector<Luminumbra::Job> batch(kJobs, [&, gate] {
        ++entered;
        if (gate.wait_for(10s) != std::future_status::ready) {
            timed_out = true;
        }
    });
    const auto handle = jobs.dispatch_batch(batch);
    ASSERT_TRUE(WaitUntil([&] { return entered.load() == kWorkers; }));
    const auto held = jobs.get_runtime_stats();
    EXPECT_EQ(held.queue_depth, kJobs - kWorkers);
    EXPECT_EQ(held.worker_wake_calls, 1u);
    EXPECT_EQ(held.worker_wake_permits, kWorkers);
    EXPECT_EQ(held.sleeping_workers, 0u);

    const auto count = [extra] {
        ++*extra;
    };
    jobs.dispatch(count);
    jobs.dispatch_many(std::vector<Luminumbra::Job>(kJobs, count), Luminumbra::JobPriority::High);
    EXPECT_TRUE(jobs.try_dispatch(
        +[](void* data) { ++*static_cast<std::atomic<int>*>(data); }, extra, 2 * kJobs));
    EXPECT_EQ(jobs.get_runtime_stats().high_priority_queue_depth, kJobs);
    EXPECT_EQ(jobs.get_runtime_stats().worker_wake_calls, held.worker_wake_calls);
    release.set_value();
    ASSERT_TRUE(WaitUntil([&] { return jobs.get_runtime_stats().sleeping_workers == kWorkers; }));
    ASSERT_TRUE(handle.counter);
    ASSERT_EQ(handle.counter->load(), 0);
    jobs.wait(handle);
    EXPECT_FALSE(timed_out.load());
    EXPECT_EQ(entered.load(), kJobs);
    EXPECT_EQ(extra->load(), static_cast<int>(kJobs) + 2);
}

TEST(JobSystemWakeTest, ShutdownDrainsConcurrentAdmissionsAndRestarts) {
    constexpr std::size_t kDispatchers = 6;
    constexpr std::size_t kWorkers = 3;
    std::atomic<int> accepted{0};
    std::atomic<bool> timed_out{false};
    auto completed = std::make_shared<std::atomic<int>>(0);
    const auto run = +[](void* payload) {
        ++*static_cast<std::atomic<int>*>(payload);
    };
    Luminumbra::JobSystem jobs;
    jobs.startup(kWorkers);
    // Hold shutdown in its drain until both kinds of batch have been refused.
    std::promise<void> release;
    jobs.dispatch([&timed_out, gate = release.get_future().share()] {
        if (gate.wait_for(10s) != std::future_status::ready) {
            timed_out = true;
        }
    });
    std::latch started(kDispatchers);
    std::vector<std::jthread> producers;
    std::promise<void> race;
    const auto start = race.get_future().share();
    for (std::size_t id = 0; id < kDispatchers; ++id) {
        producers.emplace_back([&, start, id] {
            const auto lane =
                id % 2 == 0 ? Luminumbra::JobPriority::High : Luminumbra::JobPriority::Normal;
            if (jobs.try_dispatch(run, completed, 64, lane)) {
                ++accepted;
            }
            started.count_down();
            start.wait();
            for (int attempt = 0; attempt < 1024; ++attempt) {
                if (jobs.try_dispatch(run, completed, 64, lane)) {
                    ++accepted;
                } else if (!jobs.get_runtime_stats().accepting_jobs) {
                    return;
                }
            }
        });
    }
    started.wait();
    std::jthread closer([&] {
        start.wait();
        jobs.shutdown();
    });
    race.set_value();
    EXPECT_TRUE(WaitUntil([&] { return jobs.get_runtime_stats().stop_requested; }));
    auto owner = std::make_shared<int>(1);
    const std::weak_ptr<int> observer = owner;
    jobs.dispatch_many({[token = std::move(owner), completed] {
        completed->fetch_add(*token);
    }});
    EXPECT_TRUE(observer.expired());
    const auto rejected = jobs.dispatch_batch({[completed] {
        ++*completed;
    }});
    release.set_value();
    producers.clear();
    closer.join();
    EXPECT_FALSE(timed_out.load());
    ASSERT_TRUE(rejected.counter);
    ASSERT_EQ(rejected.counter->load(), 0);
    jobs.wait(rejected);
    EXPECT_GE(accepted.load(), static_cast<int>(kDispatchers));
    EXPECT_EQ(completed->load(), accepted.load());
    EXPECT_FALSE(jobs.try_dispatch(run, completed, 64));
    EXPECT_EQ(jobs.get_runtime_stats().queue_depth, 0u);
    EXPECT_EQ(jobs.get_runtime_stats().sleeping_workers, 0u);

    jobs.startup(kWorkers);
    ASSERT_TRUE(WaitUntil([&] { return jobs.get_runtime_stats().sleeping_workers == kWorkers; }));
    ASSERT_TRUE(jobs.try_dispatch(run, completed, 1));
    ASSERT_TRUE(WaitUntil([&] { return completed->load() == accepted.load() + 1; }));
    EXPECT_EQ(jobs.get_runtime_stats().worker_wake_calls, 1u);
    EXPECT_EQ(jobs.get_runtime_stats().worker_wake_permits, 1u);
}

class RunningJobSystem {
public:
    RunningJobSystem() {
        job_system.startup();
    }

    ~RunningJobSystem() {
        job_system.shutdown();
    }

    RunningJobSystem(const RunningJobSystem&) = delete;
    RunningJobSystem& operator=(const RunningJobSystem&) = delete;

    Luminumbra::JobSystem job_system;
};

TEST(JobSystemStressTest, DispatchRunsThousandsOfIndependentJobs) {
    if (std::thread::hardware_concurrency() == 0) {
        GTEST_SKIP() << "JobSystem cannot start workers when hardware_concurrency is zero.";
    }

    constexpr int kJobCount = 4096;
    constexpr auto kTimeout = 10s;

    std::atomic<int> completed{0};
    std::mutex mutex;
    std::condition_variable completed_cv;
    // Shutdown joins callbacks before any captured state is destroyed, including
    // a fatal timeout assertion or an exception during dispatch.
    RunningJobSystem system;

    for (int i = 0; i < kJobCount; ++i) {
        system.job_system.dispatch([&completed, &completed_cv]() {
            const int done = completed.fetch_add(1, std::memory_order_relaxed) + 1;
            if (done == kJobCount) {
                completed_cv.notify_one();
            }
        });
    }

    std::unique_lock<std::mutex> lock(mutex);
    ASSERT_TRUE(completed_cv.wait_for(lock, kTimeout, [&completed]() {
        return completed.load(std::memory_order_relaxed) == kJobCount;
    }));
}

TEST(JobSystemStressTest, BatchDispatchCompletesManyIndependentBatches) {
    if (std::thread::hardware_concurrency() == 0) {
        GTEST_SKIP() << "JobSystem cannot start workers when hardware_concurrency is zero.";
    }

    constexpr std::size_t kBatchCount = 64;
    constexpr std::size_t kJobsPerBatch = 64;
    constexpr int kTotalJobs = static_cast<int>(kBatchCount * kJobsPerBatch);
    constexpr auto kTimeout = 10s;

    std::array<std::atomic<int>, kBatchCount> batch_counts;
    for (auto& count : batch_counts) {
        count.store(0, std::memory_order_relaxed);
    }

    std::atomic<int> completed{0};
    std::mutex mutex;
    std::condition_variable completed_cv;
    std::vector<Luminumbra::JobHandle> handles;
    handles.reserve(kBatchCount);
    RunningJobSystem system;

    for (std::size_t batch_index = 0; batch_index < kBatchCount; ++batch_index) {
        std::vector<Luminumbra::Job> jobs;
        jobs.reserve(kJobsPerBatch);

        for (std::size_t job_index = 0; job_index < kJobsPerBatch; ++job_index) {
            jobs.emplace_back([&batch_counts, &completed, &completed_cv, batch_index]() {
                batch_counts[batch_index].fetch_add(1, std::memory_order_relaxed);
                const int done = completed.fetch_add(1, std::memory_order_relaxed) + 1;
                if (done == kTotalJobs) {
                    completed_cv.notify_one();
                }
            });
        }

        handles.push_back(system.job_system.dispatch_batch(jobs));
    }

    {
        std::unique_lock<std::mutex> lock(mutex);
        ASSERT_TRUE(completed_cv.wait_for(lock, kTimeout, [&completed]() {
            return completed.load(std::memory_order_relaxed) == kTotalJobs;
        }));
    }

    for (const Luminumbra::JobHandle& handle : handles) {
        system.job_system.wait(handle);
    }

    for (const auto& count : batch_counts) {
        EXPECT_EQ(count.load(std::memory_order_relaxed), static_cast<int>(kJobsPerBatch));
    }
}

// Single-worker fixture whose worker is parked on a gate job until
// release is called, so every dispatch made while the gate is held lands
// in the queues before the worker pops anything. This makes lane-selection
// order fully deterministic without timing assumptions.
class GatedSingleWorker {
public:
    GatedSingleWorker() {
        job_system.startup(1);
        job_system.dispatch([this]() {
            gate_entered.store(true, std::memory_order_release);
            while (!release_gate.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
        });
        while (!gate_entered.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
    }

    ~GatedSingleWorker() {
        release();
        job_system.shutdown();
    }

    void release() {
        release_gate.store(true, std::memory_order_release);
    }

    Luminumbra::JobSystem job_system;

private:
    std::atomic<bool> gate_entered{false};
    std::atomic<bool> release_gate{false};
};

constexpr int kHighLaneMarker = 1;
constexpr int kNormalLaneMarker = 0;

TEST(JobSystem, BoundedDispatchChecksBothLanesAndDrainsAcceptedPayloadsOnClose) {
    GatedSingleWorker system;
    auto completed = std::make_shared<std::atomic<int>>(0);
    const auto task = +[](void* payload) {
        static_cast<std::atomic<int>*>(payload)->fetch_add(1, std::memory_order_relaxed);
    };
    EXPECT_FALSE(system.job_system.try_dispatch(task, completed, 0));
    EXPECT_FALSE(system.job_system.try_dispatch(nullptr, completed, 2));
    ASSERT_TRUE(system.job_system.try_dispatch(task, completed, 2, Luminumbra::JobPriority::High));
    ASSERT_TRUE(
        system.job_system.try_dispatch(task, completed, 2, Luminumbra::JobPriority::Normal));
    EXPECT_FALSE(system.job_system.try_dispatch(task, completed, 2));
    EXPECT_EQ(system.job_system.get_runtime_stats().queue_depth, 2u);
    system.release();
    system.job_system.shutdown(); // Delivers both accepted payloads before closing.
    EXPECT_EQ(completed->load(std::memory_order_relaxed), 2);
    EXPECT_FALSE(system.job_system.try_dispatch(task, completed, 2));
}

TEST(JobSystem, BoundedDispatchRetainsPayloadUntilExecutionThenReleasesStorage) {
    std::atomic<int> completed{0};
    GatedSingleWorker system;
    struct Payload {
        std::atomic<int>* count;
    };
    auto payload = std::make_shared<Payload>(Payload{&completed});
    std::weak_ptr<Payload> observer = payload;
    ASSERT_TRUE(system.job_system.try_dispatch(
        +[](void* data) {
            static_cast<Payload*>(data)->count->fetch_add(1, std::memory_order_relaxed);
        },
        payload,
        1));
    payload.reset();
    EXPECT_FALSE(observer.expired());
    system.release();
    system.job_system.shutdown();
    EXPECT_EQ(completed.load(std::memory_order_relaxed), 1);
    EXPECT_TRUE(observer.expired());
}

TEST(JobSystem, AvailableDispatchRejectsBusyOrBackloggedPoolAndAdmitsIdleCapacity) {
    // Declare shared synchronization state before the pool so shutdown joins
    // workers before any referenced state is destroyed.
    std::atomic<int> blocker_entered{0};
    std::atomic<bool> second_entered{false};
    std::atomic<bool> release_blockers{false};
    std::atomic<int> completed{0};
    auto payload = std::make_shared<std::atomic<int>*>(&completed);
    const auto task = +[](void* data) {
        (*static_cast<std::atomic<int>**>(data))->fetch_add(1, std::memory_order_relaxed);
    };

    struct ReleaseGuard {
        std::atomic<bool>& flag;
        ~ReleaseGuard() {
            flag.store(true, std::memory_order_release);
        }
    };

    Luminumbra::JobSystem jobs;
    const ReleaseGuard guard{release_blockers};
    EXPECT_FALSE(jobs.try_dispatch_available(task, payload));
    jobs.startup(2);
    ASSERT_TRUE(WaitUntil([&] {
        const auto stats = jobs.get_runtime_stats();
        return stats.sleeping_workers == 2u && stats.busy_workers == 0u;
    }));
    EXPECT_FALSE(jobs.try_dispatch_available(nullptr, payload));

    // Occupy one of two workers; one worker remains available.
    jobs.dispatch([&] {
        blocker_entered.fetch_add(1, std::memory_order_release);
        while (!release_blockers.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
    });
    ASSERT_TRUE(WaitUntil([&] {
        const auto stats = jobs.get_runtime_stats();
        return blocker_entered.load(std::memory_order_acquire) == 1 && stats.busy_workers == 1u;
    }));

    // Occupy the second worker as well -> saturated pool rejects immediately.
    jobs.dispatch([&] {
        blocker_entered.fetch_add(1, std::memory_order_release);
        while (!release_blockers.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
    });
    ASSERT_TRUE(WaitUntil([&] {
        const auto stats = jobs.get_runtime_stats();
        return blocker_entered.load(std::memory_order_acquire) == 2 && stats.busy_workers == 2u;
    }));
    EXPECT_FALSE(jobs.try_dispatch_available(task, payload));
    EXPECT_EQ(jobs.get_runtime_stats().queue_depth, 0u);

    // Release both blockers and wait for the pool to become idle again.
    release_blockers.store(true, std::memory_order_release);
    ASSERT_TRUE(WaitUntil([&] {
        const auto stats = jobs.get_runtime_stats();
        return stats.sleeping_workers == 2u && stats.busy_workers == 0u && stats.queue_depth == 0u;
    }));

    // Occupy only one worker with a fresh gate, leaving one worker available.
    release_blockers.store(false, std::memory_order_release);
    blocker_entered.store(0, std::memory_order_release);
    jobs.dispatch([&] {
        blocker_entered.fetch_add(1, std::memory_order_release);
        while (!release_blockers.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
    });
    ASSERT_TRUE(WaitUntil([&] {
        const auto stats = jobs.get_runtime_stats();
        return blocker_entered.load(std::memory_order_acquire) == 1 && stats.busy_workers == 1u &&
               stats.sleeping_workers == 1u;
    }));

    // Park the remaining worker on a gate via try_dispatch_available, proving
    // admission accepts exactly up to available capacity and rejects excess.
    struct SecondGate {
        std::atomic<bool>* entered;
        std::atomic<bool>* release;
        std::atomic<int>* done;
    };
    auto second_payload =
        std::make_shared<SecondGate>(SecondGate{&second_entered, &release_blockers, &completed});
    ASSERT_TRUE(jobs.try_dispatch_available(
        +[](void* data) {
            auto& gate = *static_cast<SecondGate*>(data);
            gate.entered->store(true, std::memory_order_release);
            while (!gate.release->load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            gate.done->fetch_add(1, std::memory_order_relaxed);
        },
        second_payload));
    EXPECT_FALSE(jobs.try_dispatch_available(task, payload));
    ASSERT_TRUE(WaitUntil([&] { return second_entered.load(std::memory_order_acquire); }));
    release_blockers.store(true, std::memory_order_release);
    jobs.shutdown();
    EXPECT_EQ(completed.load(std::memory_order_relaxed), 1);
    EXPECT_FALSE(jobs.try_dispatch_available(task, payload));
}

std::vector<Luminumbra::Job> MakeLaneMarkerJobs(int count,
                                                int marker,
                                                std::mutex& order_mutex,
                                                std::vector<int>& completion_order) {
    std::vector<Luminumbra::Job> jobs;
    jobs.reserve(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) {
        jobs.emplace_back([marker, &order_mutex, &completion_order]() {
            std::lock_guard<std::mutex> lock(order_mutex);
            completion_order.push_back(marker);
        });
    }
    return jobs;
}

TEST(JobSystemPriorityTest, HighJobsCompleteBeforeQueuedNormalBacklog) {
    constexpr int kNormalJobs = 32;
    constexpr int kHighJobs = 5;

    std::mutex order_mutex;
    std::vector<int> completion_order;
    GatedSingleWorker gated;

    // Normal backlog is queued FIRST; the High jobs arrive behind it and must
    // still be served ahead of it (modulo the starvation guard).
    const Luminumbra::JobHandle normal_handle = gated.job_system.dispatch_batch(
        MakeLaneMarkerJobs(kNormalJobs, kNormalLaneMarker, order_mutex, completion_order));
    const Luminumbra::JobHandle high_handle = gated.job_system.dispatch_batch(
        MakeLaneMarkerJobs(kHighJobs, kHighLaneMarker, order_mutex, completion_order),
        Luminumbra::JobPriority::High);

    gated.release();
    gated.job_system.wait(high_handle);
    gated.job_system.wait(normal_handle);

    std::vector<int> order;
    {
        std::lock_guard<std::mutex> lock(order_mutex);
        order = completion_order;
    }
    ASSERT_EQ(order.size(), static_cast<std::size_t>(kNormalJobs + kHighJobs));

    // The very first job served after the gate must come from the High lane.
    EXPECT_EQ(order.front(), kHighLaneMarker);

    // At most one Normal job per kNormalServiceInterval High jobs may be
    // interleaved before the last High job completes.
    std::size_t last_high_index = 0;
    for (std::size_t i = 0; i < order.size(); ++i) {
        if (order[i] == kHighLaneMarker) {
            last_high_index = i;
        }
    }
    std::size_t normals_before_last_high = 0;
    for (std::size_t i = 0; i < last_high_index; ++i) {
        if (order[i] == kNormalLaneMarker) {
            ++normals_before_last_high;
        }
    }
    EXPECT_LE(normals_before_last_high,
              static_cast<std::size_t>(kHighJobs) / Luminumbra::JobSystem::kNormalServiceInterval);
}

TEST(JobSystemPriorityTest, NormalJobsAreNotStarvedByHighBacklog) {
    constexpr int kHighJobs = 20;
    constexpr int kNormalJobs = 3;

    std::mutex order_mutex;
    std::vector<int> completion_order;
    GatedSingleWorker gated;

    const Luminumbra::JobHandle high_handle = gated.job_system.dispatch_batch(
        MakeLaneMarkerJobs(kHighJobs, kHighLaneMarker, order_mutex, completion_order),
        Luminumbra::JobPriority::High);
    const Luminumbra::JobHandle normal_handle = gated.job_system.dispatch_batch(
        MakeLaneMarkerJobs(kNormalJobs, kNormalLaneMarker, order_mutex, completion_order));

    gated.release();
    gated.job_system.wait(high_handle);
    gated.job_system.wait(normal_handle);

    std::vector<int> order;
    {
        std::lock_guard<std::mutex> lock(order_mutex);
        order = completion_order;
    }
    ASSERT_EQ(order.size(), static_cast<std::size_t>(kHighJobs + kNormalJobs));

    // Every Normal job must be served after at most kNormalServiceInterval
    // High jobs each, even though the High backlog outlasts the Normal lane.
    const std::size_t interval = Luminumbra::JobSystem::kNormalServiceInterval;
    std::size_t normals_seen = 0;
    for (std::size_t i = 0; i < order.size(); ++i) {
        if (order[i] == kNormalLaneMarker) {
            ++normals_seen;
            EXPECT_LE(i + 1, normals_seen * (interval + 1))
                << "normal job " << normals_seen << " was starved until position " << i;
        }
    }
    EXPECT_EQ(normals_seen, static_cast<std::size_t>(kNormalJobs));

    // The High backlog must still outlast the last Normal job: the tail of
    // the completion order is pure High-lane work.
    EXPECT_EQ(order.back(), kHighLaneMarker);
}

TEST(JobSystemPriorityTest, RuntimeStatsReportPerLaneQueueDepths) {
    std::mutex order_mutex;
    std::vector<int> completion_order;
    GatedSingleWorker gated;

    const Luminumbra::JobHandle high_handle = gated.job_system.dispatch_batch(
        MakeLaneMarkerJobs(2, kHighLaneMarker, order_mutex, completion_order),
        Luminumbra::JobPriority::High);
    const Luminumbra::JobHandle normal_handle = gated.job_system.dispatch_batch(
        MakeLaneMarkerJobs(3, kNormalLaneMarker, order_mutex, completion_order));

    const auto queued_stats = gated.job_system.get_runtime_stats();
    EXPECT_EQ(queued_stats.worker_count, 1u);
    EXPECT_EQ(queued_stats.high_priority_queue_depth, 2u);
    EXPECT_EQ(queued_stats.normal_priority_queue_depth, 3u);
    // queue_depth stays the lane total for backward compatibility.
    EXPECT_EQ(queued_stats.queue_depth, 5u);
    EXPECT_TRUE(queued_stats.accepting_jobs);
    EXPECT_FALSE(queued_stats.stop_requested);

    gated.release();
    gated.job_system.wait(high_handle);
    gated.job_system.wait(normal_handle);

    const auto drained_stats = gated.job_system.get_runtime_stats();
    EXPECT_EQ(drained_stats.high_priority_queue_depth, 0u);
    EXPECT_EQ(drained_stats.normal_priority_queue_depth, 0u);
    EXPECT_EQ(drained_stats.queue_depth, 0u);
}

TEST(JobSystemStressTest, BatchCountersCanBeReusedAcrossSequentialBatches) {
    if (std::thread::hardware_concurrency() == 0) {
        GTEST_SKIP() << "JobSystem cannot start workers when hardware_concurrency is zero.";
    }

    constexpr int kBatchIterations = 512;
    constexpr int kJobsPerBatch = 8;

    std::atomic<int> completed{0};
    RunningJobSystem system;

    for (int batch = 0; batch < kBatchIterations; ++batch) {
        completed.store(0, std::memory_order_relaxed);
        std::vector<Luminumbra::Job> jobs;
        jobs.reserve(kJobsPerBatch);

        for (int i = 0; i < kJobsPerBatch; ++i) {
            jobs.emplace_back(
                [&completed]() { completed.fetch_add(1, std::memory_order_relaxed); });
        }

        const Luminumbra::JobHandle handle = system.job_system.dispatch_batch(jobs);
        system.job_system.wait(handle);

        ASSERT_EQ(completed.load(std::memory_order_acquire), kJobsPerBatch) << "batch " << batch;
    }
}

// exercise the pooled-slot ring hard -- many
// dispatch/complete cycles that force the lane ring well past its initial
// capacity (256/lane) and back to empty repeatedly, asserting every job runs
// exactly once and the completion barrier drains each time. A leak or
// use-after-free in the slot recycling would surface as a wrong count or a
// hang.
TEST(JobSystemPoolTest, RingGrowsAndRecyclesAcrossManyCycles) {
    if (std::thread::hardware_concurrency() == 0) {
        GTEST_SKIP() << "JobSystem cannot start workers when hardware_concurrency is zero.";
    }

    constexpr int kCycles = 200;
    constexpr int kJobsPerCycle = 1000; // > initial 256/lane capacity -> growth

    std::atomic<long long> grand_total{0};
    std::atomic<int> ran{0};
    RunningJobSystem system;

    for (int cycle = 0; cycle < kCycles; ++cycle) {
        ran.store(0, std::memory_order_relaxed);
        std::vector<Luminumbra::Job> jobs;
        jobs.reserve(kJobsPerCycle);
        for (int i = 0; i < kJobsPerCycle; ++i) {
            jobs.emplace_back([&ran, &grand_total]() {
                ran.fetch_add(1, std::memory_order_relaxed);
                grand_total.fetch_add(1, std::memory_order_relaxed);
            });
        }
        const Luminumbra::JobHandle handle = system.job_system.dispatch_batch(jobs);
        system.job_system.wait(handle);
        ASSERT_EQ(ran.load(std::memory_order_acquire), kJobsPerCycle) << "cycle " << cycle;
    }

    EXPECT_EQ(grand_total.load(std::memory_order_acquire),
              static_cast<long long>(kCycles) * kJobsPerCycle);
}

// nested dispatch -- outer jobs each dispatch an
// inner batch (collecting handles) WITHOUT blocking inside the worker. The main
// thread then drains the outer barrier and every inner handle. This stresses
// the ring with interleaved outer+inner slots and recycling, but avoids the
// fixed-pool deadlock that blocking on inner work from inside a worker would
// cause (a worker parked in wait cannot service the inner jobs it waits on --
// a pre-existing thread-pool hazard, unrelated to the pooling change). The
// engine itself never blocks inside a job; nested *dispatch* is the realistic
// pattern.
TEST(JobSystemPoolTest, NestedDispatchCompletesFully) {
    if (std::thread::hardware_concurrency() == 0) {
        GTEST_SKIP() << "JobSystem cannot start workers when hardware_concurrency is zero.";
    }

    constexpr int kOuter = 16;
    constexpr int kInner = 32;

    std::atomic<int> inner_ran{0};
    std::mutex handles_mutex;
    std::vector<Luminumbra::JobHandle> inner_handles;
    inner_handles.reserve(kOuter);
    RunningJobSystem system;

    std::vector<Luminumbra::Job> outer_jobs;
    outer_jobs.reserve(kOuter);
    for (int o = 0; o < kOuter; ++o) {
        outer_jobs.emplace_back([&system, &inner_ran, &handles_mutex, &inner_handles]() {
            std::vector<Luminumbra::Job> inner_jobs;
            inner_jobs.reserve(kInner);
            for (int i = 0; i < kInner; ++i) {
                inner_jobs.emplace_back(
                    [&inner_ran]() { inner_ran.fetch_add(1, std::memory_order_relaxed); });
            }
            Luminumbra::JobHandle inner_handle = system.job_system.dispatch_batch(inner_jobs);
            std::lock_guard<std::mutex> lock(handles_mutex);
            inner_handles.push_back(std::move(inner_handle));
        });
    }

    const Luminumbra::JobHandle outer_handle = system.job_system.dispatch_batch(outer_jobs);
    system.job_system.wait(outer_handle); // all inner batches now dispatched

    std::vector<Luminumbra::JobHandle> to_wait;
    {
        std::lock_guard<std::mutex> lock(handles_mutex);
        to_wait = inner_handles;
    }
    for (const Luminumbra::JobHandle& handle : to_wait) {
        system.job_system.wait(handle);
    }

    EXPECT_EQ(inner_ran.load(std::memory_order_acquire), kOuter * kInner);
}

// an empty batch returns a default (null) handle
// and waiting on it is a no-op -- no allocation, no hang.
TEST(JobSystemPoolTest, EmptyBatchReturnsNullHandleAndWaitIsNoop) {
    RunningJobSystem system;
    const std::vector<Luminumbra::Job> none;
    const Luminumbra::JobHandle handle = system.job_system.dispatch_batch(none);
    EXPECT_FALSE(static_cast<bool>(handle.completion));
    EXPECT_FALSE(static_cast<bool>(handle.counter));
    // Must return immediately.
    system.job_system.wait(handle);
}

// jobs that throw must still complete their batch
// slot (run_slot's Finisher runs during unwind) so the barrier drains and the
// worker survives to serve later work.
TEST(JobSystemPoolTest, ThrowingJobsStillDrainTheBarrier) {
    if (std::thread::hardware_concurrency() == 0) {
        GTEST_SKIP() << "JobSystem cannot start workers when hardware_concurrency is zero.";
    }

    constexpr int kJobs = 128;
    std::atomic<int> survived{0};
    std::atomic<int> after{0};
    RunningJobSystem system;

    std::vector<Luminumbra::Job> jobs;
    jobs.reserve(kJobs);
    for (int i = 0; i < kJobs; ++i) {
        jobs.emplace_back([i, &survived]() {
            survived.fetch_add(1, std::memory_order_relaxed);
            if (i % 3 == 0) {
                throw std::runtime_error("intentional job failure");
            }
        });
    }

    const Luminumbra::JobHandle handle = system.job_system.dispatch_batch(jobs);
    // If a throwing job leaked its completion decrement, this would hang.
    system.job_system.wait(handle);
    EXPECT_EQ(survived.load(std::memory_order_acquire), kJobs);

    // The pool/workers are still healthy: a subsequent batch completes.
    std::vector<Luminumbra::Job> more;
    more.reserve(8);
    for (int i = 0; i < 8; ++i) {
        more.emplace_back([&after]() { after.fetch_add(1, std::memory_order_relaxed); });
    }
    system.job_system.wait(system.job_system.dispatch_batch(more));
    EXPECT_EQ(after.load(std::memory_order_acquire), 8);
}

// after shutdown, dispatch_batch must reject the
// batch, drive the counter to 0, and return a handle whose wait does not
// hang (the lost-wakeup-safe reject path). dispatch of a single job after
// shutdown must be a no-op.
TEST(JobSystemPoolTest, DispatchAfterShutdownRejectsWithoutHang) {
    Luminumbra::JobSystem job_system;
    job_system.startup();
    job_system.shutdown();

    std::atomic<int> ran{0};
    std::vector<Luminumbra::Job> jobs;
    jobs.reserve(4);
    for (int i = 0; i < 4; ++i) {
        jobs.emplace_back([&ran]() { ran.fetch_add(1, std::memory_order_relaxed); });
    }

    const Luminumbra::JobHandle handle = job_system.dispatch_batch(jobs);
    // Reject path must leave a waitable handle that does not block.
    job_system.wait(handle);
    EXPECT_EQ(ran.load(std::memory_order_acquire), 0);

    // Single dispatch after shutdown is a silent no-op.
    job_system.dispatch([&ran]() { ran.fetch_add(1, std::memory_order_relaxed); });
    EXPECT_EQ(ran.load(std::memory_order_acquire), 0);
}

// At most four workers/captures participate. The existing ten-second stress
// deadline also bounds both gates, so an assertion failure cannot strand a
// worker in a capture destructor or make shutdown wait indefinitely.
struct CaptureLifetimeGate {
    std::mutex mutex;
    std::condition_variable condition;
    const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + 10s;
    bool callbacks_released = false;
    bool captures_released = false;
    std::size_t destructors_entered = 0;
    std::atomic<bool> timed_out{false};
    std::array<std::atomic<int>, 4> callback_writes{};
    std::array<std::atomic<int>, 4> destructor_writes{};

    void release() {
        std::lock_guard<std::mutex> lock(mutex);
        callbacks_released = true;
        captures_released = true;
        condition.notify_all();
    }
};

struct CaptureReleaseGuard {
    std::shared_ptr<CaptureLifetimeGate> gate;
    ~CaptureReleaseGuard() {
        gate->release();
    }
};

struct HeldJobCapture {
    HeldJobCapture(std::shared_ptr<CaptureLifetimeGate> lifetime_gate, std::size_t index)
        : gate(std::move(lifetime_gate))
        , write_index(index) {}

    ~HeldJobCapture() {
        std::unique_lock<std::mutex> lock(gate->mutex);
        ++gate->destructors_entered;
        gate->condition.notify_all();
        if (!gate->condition.wait_until(
                lock, gate->deadline, [this] { return gate->captures_released; })) {
            gate->timed_out.store(true, std::memory_order_relaxed);
        }
        gate->destructor_writes[write_index].store(1, std::memory_order_relaxed);
    }

    std::shared_ptr<CaptureLifetimeGate> gate;
    std::size_t write_index;
};

void CheckCaptureCompletion(std::size_t job_count,
                            Luminumbra::JobPriority priority,
                            bool throwing,
                            bool drain_on_shutdown = false) {
    const auto gate = std::make_shared<CaptureLifetimeGate>();
    std::atomic<int> reused{0};
    Luminumbra::JobSystem job_system;
    job_system.startup(job_count);
    // Destruction order releases the gates before joining shutdown or workers,
    // including on an ASSERT return below.
    std::jthread shutdown_thread;
    const CaptureReleaseGuard release_guard{gate};
    std::vector<std::weak_ptr<HeldJobCapture>> owners;
    std::vector<Luminumbra::Job> jobs;
    for (std::size_t index = 0; index < job_count; ++index) {
        auto capture = std::make_shared<HeldJobCapture>(gate, index);
        owners.emplace_back(capture);
        jobs.emplace_back([capture, throwing] {
            {
                std::unique_lock<std::mutex> lock(capture->gate->mutex);
                if (!capture->gate->condition.wait_until(lock, capture->gate->deadline, [&capture] {
                        return capture->gate->callbacks_released;
                    })) {
                    capture->gate->timed_out.store(true, std::memory_order_relaxed);
                }
            }
            capture->gate->callback_writes[capture->write_index].store(1,
                                                                       std::memory_order_relaxed);
            if (throwing) {
                throw std::runtime_error("capture completion failure");
            }
        });
    }
    const Luminumbra::JobHandle handle = job_system.dispatch_batch(jobs, priority);
    // No caller-owned callable or capture remains when callbacks may return.
    jobs.clear();
    if (drain_on_shutdown) {
        shutdown_thread = std::jthread([&job_system] { job_system.shutdown(); });
        while (!job_system.get_runtime_stats().stop_requested &&
               std::chrono::steady_clock::now() < gate->deadline) {
            std::this_thread::yield();
        }
        ASSERT_TRUE(job_system.get_runtime_stats().stop_requested);
    }
    {
        std::lock_guard<std::mutex> lock(gate->mutex);
        gate->callbacks_released = true;
        gate->condition.notify_all();
    }
    {
        std::unique_lock<std::mutex> lock(gate->mutex);
        ASSERT_TRUE(gate->condition.wait_until(lock, gate->deadline, [&gate, job_count] {
            return gate->destructors_entered == job_count;
        }));
        ASSERT_FALSE(gate->timed_out.load(std::memory_order_relaxed));
        // This is a controlled lifetime boundary, not an elapsed-time guess:
        // every final capture destructor is entered and is still held here.
        // Before the fix every corresponding decrement has already happened.
        EXPECT_EQ(handle.counter->load(std::memory_order_acquire), static_cast<int>(job_count));
    }
    gate->release();
    job_system.wait(handle);
    EXPECT_EQ(handle.counter->load(std::memory_order_acquire), 0);
    for (std::size_t index = 0; index < job_count; ++index) {
        EXPECT_TRUE(owners[index].expired());
        EXPECT_EQ(gate->callback_writes[index].load(std::memory_order_relaxed), 1);
        // Only completion's acquire observes this write after gate release.
        EXPECT_EQ(gate->destructor_writes[index].load(std::memory_order_relaxed), 1);
    }
    if (shutdown_thread.joinable()) {
        shutdown_thread.join();
        job_system.startup(job_count);
    }
    // Recycle more than one lane's initial 256 slots, retaining the old handle.
    std::vector<Luminumbra::Job> more(
        260, [&reused] { reused.fetch_add(1, std::memory_order_relaxed); });
    job_system.wait(job_system.dispatch_batch(more, priority));
    EXPECT_EQ(reused.load(std::memory_order_relaxed), 260);
    EXPECT_EQ(handle.counter->load(std::memory_order_acquire), 0);
    EXPECT_EQ(job_system.get_runtime_stats().queue_depth, 0U);
    job_system.shutdown();
    EXPECT_FALSE(gate->timed_out.load(std::memory_order_relaxed));
}

TEST(JobSystemCompletionTest, SingleNormalJobReleasesCapturesBeforeCompletion) {
    for (const auto priority : {Luminumbra::JobPriority::Normal, Luminumbra::JobPriority::High}) {
        CheckCaptureCompletion(1, priority, false);
    }
}

TEST(JobSystemCompletionTest, SingleThrowingJobReleasesCapturesBeforeCompletion) {
    for (const auto priority : {Luminumbra::JobPriority::Normal, Luminumbra::JobPriority::High}) {
        CheckCaptureCompletion(1, priority, true);
    }
}

TEST(JobSystemCompletionTest, MultipleNormalJobsReleaseCapturesBeforeCompletion) {
    for (const auto priority : {Luminumbra::JobPriority::Normal, Luminumbra::JobPriority::High}) {
        CheckCaptureCompletion(4, priority, false);
    }
}

TEST(JobSystemCompletionTest, MultipleThrowingJobsReleaseCapturesBeforeCompletion) {
    for (const auto priority : {Luminumbra::JobPriority::Normal, Luminumbra::JobPriority::High}) {
        CheckCaptureCompletion(4, priority, true);
    }
}

TEST(JobSystemCompletionTest, ShutdownDrainsNormalCapturesBeforeCompletion) {
    CheckCaptureCompletion(4, Luminumbra::JobPriority::Normal, false, true);
}

TEST(JobSystemCompletionTest, ShutdownDrainsThrowingCapturesBeforeCompletion) {
    CheckCaptureCompletion(4, Luminumbra::JobPriority::High, true, true);
}

} // namespace

#include "jobsystem_throughput_test.cpp"
