#include "JobSystem.h"
#include "../../../include/luminumbra/core/Types.h"
#include "core/Environment.h"
#include "core/Log.h"
#include "core/Profiler.h"
#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <exception>
#include <iterator>
#include <new>
#include <string>
#include <utility>

#if defined(__linux__)
#include <cerrno>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace Luminumbra {

namespace {

JobSystem*& CurrentWorkerPool() {
    static thread_local JobSystem* pool = nullptr;
    return pool;
}

// cache-line size for false-sharing avoidance. The
// completion counter is written by every worker that finishes a job in the
// batch (a contended hot atomic); padding it onto its own line keeps those RMW
// stores off the line that holds the mutex/condition_variable the waiter polls.
#if defined(__cpp_lib_hardware_interference_size)
constexpr std::size_t kCacheLine = std::hardware_destructive_interference_size;
#else
constexpr std::size_t kCacheLine = 64;
#endif

} // namespace

// align the completion counter to its own cache
// line so the batch-wide atomic decrement contended by every finishing worker
// does not false-share with `mutex`/`condition` (the line the single waiter
// loads under the lock). `counter` keeps its acquire/release semantics; only
// its placement changes, so the lost-wakeup discipline below is untouched.
#if defined(_MSC_VER)
#pragma warning(push)
// Cache-line isolation intentionally adds layout padding. The assertions below
// keep the diagnostic suppression local to the one type requiring that layout.
#pragma warning(disable : 4324)
#endif
struct JobCompletionState {
    explicit JobCompletionState(int job_count)
        : counter(job_count) {}

    alignas(kCacheLine) std::atomic<int> counter;
    // Padded onto a separate line from the counter above.
    alignas(kCacheLine) std::mutex mutex;
    std::condition_variable condition;
};
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

static_assert(alignof(JobCompletionState) >= kCacheLine);
static_assert(offsetof(JobCompletionState, mutex) >= kCacheLine);

namespace {

void complete_job(const std::shared_ptr<JobCompletionState>& completion) {
    if (!completion) {
        return;
    }

    if (completion->counter.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        // notify with completion->mutex HELD (the
        // canonical condition_variable idiom) rather than after a momentary empty
        // lock. The waiter (JobSystem::wait) evaluates `counter <= 0` under this
        // mutex before blocking; the counter is an atomic decremented OUTSIDE the
        // mutex, so holding the lock across the notify guarantees the waiter is
        // either pre-predicate (observes 0, never blocks) or already enqueued on
        // the CV (receives the notify) -- the wakeup cannot slip into the gap
        // between the waiter releasing the mutex inside wait and finishing its
        // CV enqueue. Hardening (not the root cause of this task's crash, which
        // was a FastNoise SIMD over-read), kept because it is the correct idiom.
        LUMIN_PROFILE_LOCK(
            std::lock_guard<std::mutex>, lock, completion->mutex, "Job completion lock wait");
        completion->condition.notify_all();
    }
}

} // namespace

// run one pooled slot and complete its batch. The
// completion decrement runs on EVERY exit path (normal return or a throwing
// job) so the batch barrier in wait always drains -- this replaces the
// per-job CompletionGuard lambda the old dispatch_batch wrapped each job in.
// A member (declared in the header) so it can name the private PooledJob type.
void JobSystem::run_slot(PooledJob& slot) {
    LUMIN_PROFILE_ZONE_N("Worker job execution");
#if defined(LUMINUMBRA_ENABLE_TRACY)
    LUMIN_PROFILE_PLOT("Job queue delay (ms)",
                       (std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() -
                                                                  slot.enqueued_at)
                            .count()));
#endif
    struct Finisher {
        std::shared_ptr<JobCompletionState> completion;
        ~Finisher() {
            complete_job(completion);
        }
    } finisher{std::move(slot.completion)};

    // Declare the callable after its completion guard: reverse destruction
    // order releases every job-owned capture before publishing completion,
    // including when the callback throws. Both run outside the queue lock.
    Job job = std::move(slot.job);
    const auto task = slot.task;
    auto payload = std::move(slot.payload);
    slot.task = nullptr;
    slot.job = nullptr;
    slot.completion.reset();

    if (job) {
        job();
    } else if (task) {
        task(payload.get());
    }
}

// ---- PooledQueue --------------------------------------------------------
// a pre-sized ring of PooledJob slots replacing the
// std::queue<Job>. push into an already-grown lane and pop are both
// allocation-free; growth doubles capacity (never shrinks) so steady-state
// dispatch reuses slots. All calls are serialized by JobSystem::m_queue_mutex.

// Initial slot count per lane. Sized so typical streaming batches (chunk
// generation / meshing) fit without an early growth; growth still handles
// bursts.
namespace {
constexpr std::size_t kInitialPoolCapacity = 256;
}

JobSystem::PooledQueue::PooledQueue() {
    m_slots.resize(kInitialPoolCapacity);
}

void JobSystem::PooledQueue::grow() {
    const std::size_t old_cap = m_slots.empty() ? 0 : m_slots.size();
    const std::size_t new_cap = old_cap == 0 ? kInitialPoolCapacity : old_cap * 2;

    std::vector<PooledJob> grown;
    grown.resize(new_cap);
    // Re-linearize the live slots [head, head+size) into the front of the new
    // buffer so head=0 after growth. An empty pool holds no live slots, so the
    // modulo by old_cap only runs when old_cap is non-zero.
    if (old_cap != 0) {
        for (std::size_t i = 0; i < m_size; ++i) {
            grown[i] = std::move(m_slots[(m_head + i) % old_cap]);
        }
    }
    m_slots = std::move(grown);
    m_head = 0;
    m_tail = m_size;
}

void JobSystem::PooledQueue::push(PooledJob&& slot) {
    if (m_size == m_slots.size()) {
        grow();
    }
#if defined(LUMINUMBRA_ENABLE_TRACY)
    slot.enqueued_at = std::chrono::steady_clock::now();
#endif
    m_slots[m_tail] = std::move(slot);
    m_tail = (m_tail + 1) % m_slots.size();
    ++m_size;
}

JobSystem::PooledJob JobSystem::PooledQueue::pop() {
    // Caller guarantees !empty.
    PooledJob out = std::move(m_slots[m_head]);
    // Release any state the vacated slot still references so a long-lived ring
    // does not pin shared_ptrs / lambda captures between reuses.
    m_slots[m_head].job = nullptr;
    m_slots[m_head].completion.reset();
    m_slots[m_head].task = nullptr;
    m_slots[m_head].payload.reset();
    m_head = (m_head + 1) % m_slots.size();
    --m_size;
    return out;
}

JobSystem::PooledJob JobSystem::PooledQueue::pop_at(std::size_t offset) {
    // Caller guarantees offset < size. Swap the selected slot to the front
    // and pop — the displaced front job is served later (the  service-
    // order perturbation); ring invariants (head/tail/size) are untouched.
    const std::size_t index = (m_head + offset) % m_slots.size();
    if (index != m_head) {
        std::swap(m_slots[index], m_slots[m_head]);
    }
    return pop();
}

#if defined(__linux__)
static_assert(std::atomic<std::uint32_t>::is_always_lock_free);
static_assert(sizeof(std::atomic<std::uint32_t>) == 4);

void JobSystem::WorkerSemaphore::release(std::ptrdiff_t count) noexcept {
    // At most one permit per worker. Always wake this many, even when a
    // concurrent dispatch still has unclaimed permits in the word.
    m_permits.fetch_add(static_cast<std::uint32_t>(count), std::memory_order_release);
    const auto limit = static_cast<int>(count);
    if (::syscall(SYS_futex, &m_permits, FUTEX_WAKE_PRIVATE, limit, nullptr, nullptr, 0) < 0) {
        // Admission is already visible. A broken futex cannot safely strand
        // its sleepers or report the submitted jobs as rejected.
        std::terminate();
    }
}

void JobSystem::WorkerSemaphore::acquire() noexcept {
    auto available = m_permits.load(std::memory_order_relaxed);
    for (;;) {
        if (available == 0) {
            // The kernel checks for zero as it parks us. A permit published
            // in the gap prevents sleep unless another waiter already took it.
            if (::syscall(SYS_futex, &m_permits, FUTEX_WAIT_PRIVATE, 0, nullptr, nullptr, 0) < 0 &&
                errno != EAGAIN && errno != EINTR) {
                std::terminate();
            }
            available = m_permits.load(std::memory_order_relaxed);
        } else if (m_permits.compare_exchange_strong(available,
                                                     available - 1,
                                                     std::memory_order_acquire,
                                                     std::memory_order_relaxed)) {
            return;
        }
    }
}
#endif

// ---- JobSystem ----------------------------------------------------------

JobSystem::~JobSystem() {
    shutdown();
}

void JobSystem::startup(std::size_t worker_count) {
    std::size_t num_threads = worker_count;
    if (num_threads == 0) {
        num_threads = std::thread::hardware_concurrency();
    }
    if (num_threads == 0) {
        num_threads = 1;
    }

    {
        LUMIN_PROFILE_LOCK(
            std::unique_lock<std::mutex>, lock, m_queue_mutex, "Job queue lock wait");
        if (m_accepting_jobs || !m_workers.empty()) {
            LUMINUMBRA_CORE_WARN("JobSystem startup requested while already running.");
            return;
        }

        m_stop_threads.store(false, std::memory_order_release);
        m_accepting_jobs = true;
        m_consecutive_high_served = 0;
        m_busy_workers = 0;
        m_worker_wake_calls = 0;
        m_worker_wake_permits = 0;

        // opt-in adversarial job-service
        // throttle. Read ONCE at startup (mirrors LUMINUMBRA_JOB_WORKERS);
        // unset/empty/0 = off = one predictable branch at the pop site.
        m_throttle_enabled = false;
        m_throttle_seed = 0;
        m_throttle_pop_counter = 0;
        if (const auto throttle = Core::ReadEnvironment("LUMINUMBRA_JOB_THROTTLE")) {
            const std::uint64_t seed = std::strtoull(throttle->c_str(), nullptr, 10);
            if (seed != 0) {
                m_throttle_enabled = true;
                m_throttle_seed = seed;
            }
        }
    }

    try {
        m_io_executor.startup(m_throttle_seed);
        m_workers.reserve(num_threads);
        for (std::size_t i = 0; i < num_threads; ++i) {
            m_workers.emplace_back(&JobSystem::worker_loop, this);
        }
    } catch (...) {
        shutdown();
        throw;
    }
    if (m_throttle_enabled) {
        LUMINUMBRA_CORE_INFO("JobSystem started with " + std::to_string(num_threads) +
                             " threads (throttle armed, seed " + std::to_string(m_throttle_seed) +
                             ").");
    } else {
        LUMINUMBRA_CORE_INFO("JobSystem started with " + std::to_string(num_threads) + " threads.");
    }
}

void JobSystem::shutdown() {
    {
        LUMIN_PROFILE_LOCK(
            std::unique_lock<std::mutex>, lock, m_queue_mutex, "Job queue lock wait");
        if (!m_accepting_jobs && m_workers.empty()) {
            return;
        }

        m_accepting_jobs = false;
        m_stop_threads.store(true, std::memory_order_release);
        unlock_and_wake(lock, m_sleeping_workers);
    }

    for (std::thread& worker : m_workers) {
        if (worker.joinable()) {
            worker.join();
        }
    }

    {
        LUMIN_PROFILE_LOCK(
            std::unique_lock<std::mutex>, lock, m_queue_mutex, "Job queue lock wait");
        m_workers.clear();
    }
    // CPU workers may enter nested persistence boundaries while draining.
    // Join them before closing I/O admission, then drain the storage lane.
    m_io_executor.shutdown();
}

JobSystem::PooledQueue& JobSystem::queue_for(JobPriority priority) {
    return priority == JobPriority::High ? m_high_queue : m_normal_queue;
}

JobSystem::PooledJob JobSystem::throttled_pop(PooledQueue& queue) {
    // Caller holds m_queue_mutex and guarantees !queue.empty.
    if (!m_throttle_enabled) {
        return queue.pop();
    }
    // SplitMix64 over (seed, pop counter): a seeded, wall-clock-free selection
    // from a small window at the head. Adversarial to service order (
    // the throttle must REORDER, not merely slow) while
    // repeatable for a given seed and arrival sequence. The matrix asserts sim
    // hashes are INVARIANT under it.
    constexpr std::size_t kThrottleWindow = 8;
    std::uint64_t x = m_throttle_seed + 0x9E3779B97F4A7C15ull * (++m_throttle_pop_counter);
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBull;
    x ^= x >> 31;
    const std::size_t window = std::min(queue.size(), kThrottleWindow);
    return queue.pop_at(static_cast<std::size_t>(x % window));
}

void JobSystem::unlock_and_wake(std::unique_lock<std::mutex>& lock, std::size_t count) {
    // Deduct before unlocking so concurrent producers cannot count the same
    // sleeper twice. A permit is for one trip through the wait loop, even if
    // another worker takes the work before the sleeper gets the lock back.
    const auto wake = std::min(count, m_sleeping_workers);
    if (wake == 0) {
        lock.unlock();
        return;
    }
    m_sleeping_workers -= wake;
    ++m_worker_wake_calls;
    m_worker_wake_permits += wake;
    lock.unlock();
    m_worker_wake.release(static_cast<std::ptrdiff_t>(wake));
}

void JobSystem::dispatch(Job job, JobPriority priority) {
    if (!job) {
        return;
    }

    LUMIN_PROFILE_LOCK(std::unique_lock<std::mutex>, lock, m_queue_mutex, "Job queue lock wait");
    if (!m_accepting_jobs || m_stop_threads.load(std::memory_order_acquire)) {
        lock.unlock();
        LUMINUMBRA_CORE_WARN("JobSystem rejected job dispatch while shutting down.");
        return;
    }
    queue_for(priority).push(PooledJob{std::move(job), nullptr, nullptr, {}});
    unlock_and_wake(lock, 1);
}

bool JobSystem::try_dispatch(void (*task)(void*),
                             std::shared_ptr<void> payload,
                             std::size_t queue_limit,
                             JobPriority priority) {
    if (!task) {
        return false;
    }
    LUMIN_PROFILE_LOCK(std::unique_lock<std::mutex>, lock, m_queue_mutex, "Job queue lock wait");
    // Subtraction avoids overflowing the combined lane depth.
    if (!m_accepting_jobs || m_stop_threads.load(std::memory_order_acquire) ||
        m_high_queue.size() >= queue_limit ||
        m_normal_queue.size() >= queue_limit - m_high_queue.size()) {
        return false;
    }
    queue_for(priority).push(PooledJob{{}, {}, task, std::move(payload)});
    unlock_and_wake(lock, 1);
    return true;
}

bool JobSystem::try_dispatch_available(void (*task)(void*),
                                       std::shared_ptr<void> payload,
                                       JobPriority priority) {
    if (!task) {
        return false;
    }
    LUMIN_PROFILE_LOCK(std::unique_lock<std::mutex>, lock, m_queue_mutex, "Job queue lock wait");
    const std::size_t workers = m_workers.size();
    // Subtraction prevents overflow on the combined lane depth.
    if (!m_accepting_jobs || m_stop_threads.load(std::memory_order_acquire) ||
        m_busy_workers >= workers || m_high_queue.size() >= workers - m_busy_workers ||
        m_normal_queue.size() >= workers - m_busy_workers - m_high_queue.size()) {
        return false;
    }
    queue_for(priority).push(PooledJob{{}, {}, task, std::move(payload)});
    unlock_and_wake(lock, 1);
    return true;
}

template<typename Iterator>
bool JobSystem::enqueue_batch(Iterator first,
                              Iterator last,
                              const std::shared_ptr<JobCompletionState>& completion,
                              JobPriority priority) {
    LUMIN_PROFILE_LOCK(std::unique_lock<std::mutex>, lock, m_queue_mutex, "Job queue lock wait");
    if (!m_accepting_jobs || m_stop_threads.load(std::memory_order_acquire)) {
        return false;
    }

    auto& queue = queue_for(priority);
    const auto before = queue.size();
    try {
        for (; first != last; ++first) {
            queue.push(PooledJob{*first, completion, nullptr, {}});
        }
    } catch (...) {
        // A callable copy or ring growth can throw after a prefix was admitted.
        unlock_and_wake(lock, queue.size() - before);
        throw;
    }
    unlock_and_wake(lock, queue.size() - before);
    return true;
}

void JobSystem::dispatch_many(std::vector<Job> jobs, JobPriority priority) {
    if (!jobs.empty() && !enqueue_batch(std::make_move_iterator(jobs.begin()),
                                        std::make_move_iterator(jobs.end()),
                                        nullptr,
                                        priority)) {
        LUMINUMBRA_CORE_WARN("JobSystem rejected batch dispatch while shutting down.");
    }
}

JobHandle JobSystem::dispatch_batch(const std::vector<Job>& jobs, JobPriority priority) {
    if (jobs.empty()) {
        return JobHandle{};
    }

    auto completion = std::make_shared<JobCompletionState>(static_cast<int>(jobs.size()));
    JobHandle handle{std::shared_ptr<std::atomic<int>>(completion, &completion->counter),
                     completion};
    if (!enqueue_batch(jobs.begin(), jobs.end(), completion, priority)) {
        // same lost-wakeup discipline as
        // complete_job -- drop the counter to 0 and notify with completion->mutex
        // HELD so a waiter that called wait concurrently with this rejection
        // cannot miss the wakeup.
        {
            LUMIN_PROFILE_LOCK(
                std::lock_guard<std::mutex>, lock, completion->mutex, "Job completion lock wait");
            completion->counter.store(0, std::memory_order_release);
            completion->condition.notify_all();
        }
        LUMINUMBRA_CORE_WARN("JobSystem rejected batch dispatch while shutting down.");
    }
    return handle;
}

void JobSystem::wait(const JobHandle& handle) {
    LUMIN_PROFILE_ZONE_N("Job completion wait");
    if (handle.completion) {
        LUMIN_PROFILE_LOCK(std::unique_lock<std::mutex>,
                           lock,
                           handle.completion->mutex,
                           "Job completion lock wait");
        LUMIN_PROFILE_WAIT("Job condition wait", handle.completion->condition.wait(lock, [&handle] {
            return handle.completion->counter.load(std::memory_order_acquire) <= 0;
        }));
    } else if (handle.counter) {
        while (handle.counter->load(std::memory_order_acquire) > 0) {
            std::this_thread::yield();
        }
    }
}

JobSystem::RuntimeStats JobSystem::get_runtime_stats() const {
    LUMIN_PROFILE_LOCK(std::unique_lock<std::mutex>, lock, m_queue_mutex, "Job queue lock wait");
    RuntimeStats stats;
    stats.worker_count = m_workers.size();
    stats.high_priority_queue_depth = m_high_queue.size();
    stats.normal_priority_queue_depth = m_normal_queue.size();
    stats.queue_depth = stats.high_priority_queue_depth + stats.normal_priority_queue_depth;
    stats.accepting_jobs = m_accepting_jobs;
    stats.stop_requested = m_stop_threads.load(std::memory_order_acquire);
    stats.sleeping_workers = m_sleeping_workers;
    stats.busy_workers = m_busy_workers;
    stats.worker_wake_calls = m_worker_wake_calls;
    stats.worker_wake_permits = m_worker_wake_permits;
    return stats;
}

bool JobSystem::is_current_worker() const noexcept {
    return CurrentWorkerPool() == this;
}

bool JobSystem::is_worker_thread() noexcept {
    return CurrentWorkerPool() != nullptr || IoExecutor::is_worker_thread();
}

void JobSystem::worker_loop() {
    CurrentWorkerPool() = this;
    LUMIN_PROFILE_THREAD("Job worker");
    bool was_busy = false;
    while (true) {
        PooledJob slot;
        {
            LUMIN_PROFILE_LOCK(
                std::unique_lock<std::mutex>, lock, m_queue_mutex, "Job queue lock wait");
            if (was_busy) {
                --m_busy_workers;
                was_busy = false;
            }
            while (m_high_queue.empty() && m_normal_queue.empty() && !m_stop_threads.load()) {
                ++m_sleeping_workers;
                lock.unlock();
                LUMIN_PROFILE_WAIT("Worker condition wait", m_worker_wake.acquire());
                LUMIN_PROFILE_WAIT("Job queue lock wait", lock.lock());
            }

            if (m_stop_threads.load() && m_high_queue.empty() && m_normal_queue.empty()) {
                CurrentWorkerPool() = nullptr;
                return;
            }

            // Prefer the High lane, but serve a Normal job after
            // kNormalServiceInterval consecutive High jobs so a sustained
            // High backlog cannot starve Normal work. The counter also
            // accumulates while only High work exists, so Normal work that
            // arrives behind a long High burst is served promptly.
            const bool high_available = !m_high_queue.empty();
            const bool normal_available = !m_normal_queue.empty();
            const bool serve_normal =
                normal_available &&
                (!high_available || m_consecutive_high_served >= kNormalServiceInterval);

            if (serve_normal) {
                slot = throttled_pop(m_normal_queue);
                m_consecutive_high_served = 0;
            } else {
                slot = throttled_pop(m_high_queue);
                ++m_consecutive_high_served;
            }
            ++m_busy_workers;
            was_busy = true;
        }

        // run outside the queue lock. run_slot
        // completes the batch (Finisher) on both the normal and throwing paths,
        // so the completion barrier in wait drains exactly as before.
        try {
            run_slot(slot);
        } catch (const std::exception& exception) {
            LUMINUMBRA_CORE_ERROR("JobSystem worker caught job exception: " +
                                  std::string(exception.what()));
        } catch (...) {
            LUMINUMBRA_CORE_ERROR("JobSystem worker caught unknown job exception.");
        }
    }
}

} // namespace Luminumbra
