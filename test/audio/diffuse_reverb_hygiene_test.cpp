// Allocation and lock probe around DiffuseReverb's audio-thread calls (#2433).
//
// Operator new is counted on every toolchain. Direct C allocation and pthread
// mutex calls are seen only where the linker can wrap them (Linux). Elsewhere
// this executable has no lock result: the lock cases are not compiled.
#include "../support/AllocationScope.h"
#include "audio/DiffuseReverb.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <span>
#include <vector>
#ifdef LUMINUMBRA_WRAP_AUDIO_CALLS
#include <mutex>
#include <pthread.h>
#endif

namespace {
struct CallProbe {
    bool watching = false;
    std::size_t cAllocations = 0;
    std::size_t locks = 0;
};

// Constant-initialized, so reading it from the malloc wrapper cannot allocate or lock.
CallProbe& Probe() noexcept {
    static constinit thread_local CallProbe probe;
    return probe;
}
} // namespace

#ifdef LUMINUMBRA_WRAP_AUDIO_CALLS
extern "C" {
void* __real_malloc(std::size_t);
void* __real_calloc(std::size_t, std::size_t);
void* __real_realloc(void*, std::size_t);
int __real_pthread_mutex_lock(pthread_mutex_t*);
int __real_pthread_mutex_trylock(pthread_mutex_t*);
void* __wrap_malloc(std::size_t size) {
    Probe().cAllocations += Probe().watching;
    return __real_malloc(size);
}
void* __wrap_calloc(std::size_t count, std::size_t size) {
    Probe().cAllocations += Probe().watching;
    return __real_calloc(count, size);
}
void* __wrap_realloc(void* storage, std::size_t size) {
    Probe().cAllocations += Probe().watching;
    return __real_realloc(storage, size);
}
int __wrap_pthread_mutex_lock(pthread_mutex_t* mutex) {
    Probe().locks += Probe().watching;
    return __real_pthread_mutex_lock(mutex);
}
int __wrap_pthread_mutex_trylock(pthread_mutex_t* mutex) {
    Probe().locks += Probe().watching;
    return __real_pthread_mutex_trylock(mutex);
}
}
#endif

namespace {
using Luminumbra::Client::Audio::DiffuseReverb;
using Luminumbra::Client::Audio::DiffuseReverbParams;
using Luminumbra::Client::Audio::ReverbStage;

constexpr std::size_t kRate = 48000;

struct Counts {
    std::size_t news = 0;
    std::size_t cAllocations = 0;
    std::size_t locks = 0;
};

template<class Body>
Counts Watch(Body&& body) {
    Counts counts;
    Probe().cAllocations = Probe().locks = 0;
    {
        const Luminumbra::TestSupport::AllocationScope allocations;
        Probe().watching = true;
        body();
        Probe().watching = false;
        counts.news = allocations.calls();
    }
    counts.cAllocations = Probe().cAllocations;
    counts.locks = Probe().locks;
    return counts;
}

// 60 seconds of synthetic input in uneven callback sizes, with a new parameter
// snapshot every 100 ms and a silence long enough to drain and clear the tail.
Counts RenderSweep(DiffuseReverb& room, double& wetEnergy) {
    constexpr std::array<std::size_t, 5> kBlocks{480, 127, 1024, 1, 333};
    std::array<float, 2 * 1024> stereo{};
    Counts total;
    std::size_t frame = 0;
    std::size_t nextChange = 0;
    for (std::size_t block = 0; frame < kRate * 60; ++block) {
        const auto frames = std::min(kBlocks[block % kBlocks.size()], kRate * 60 - frame);
        const bool silent = frame >= kRate * 30 && frame < kRate * 45;
        for (std::size_t i = 0; i < frames * 2; ++i)
            stereo[i] = silent ? 0.0f : ((frame * 2 + i) % 97 == 0 ? 0.5f : 0.0f);
        const bool change = frame >= nextChange;
        const auto step = static_cast<float>((frame / (kRate / 10)) % 11) / 10.0f;
        const DiffuseReverbParams params{.wet = 1.0f - step / 2,
                                         .dry = step / 2,
                                         .size = step,
                                         .damping = 1.0f - step,
                                         .rt60 = {0.3f + 3 * step, 1.0f + step, 4.0f - 3 * step},
                                         .bypass = step > 0.95f};
        const auto counts = Watch([&] {
            if (change)
                room.set_parameters(params);
            room.process(std::span(stereo).first(frames * 2));
        });
        if (change)
            nextChange += kRate / 10;
        total.news += counts.news;
        total.cAllocations += counts.cAllocations;
        total.locks += counts.locks;
        for (std::size_t i = 0; i < frames * 2; ++i)
            wetEnergy += std::abs(stereo[i]);
        frame += frames;
    }
    return total;
}

TEST(DiffuseReverbHygiene, SteadyStateRenderNeitherAllocatesNorLocks) {
    DiffuseReverb room(kRate, {.wet = 1, .dry = 0});
    double energy = 0;
    const auto counts = RenderSweep(room, energy);
    EXPECT_GT(energy, 1.0) << "the probe must have watched audible work";
    EXPECT_EQ(counts.news, 0u);
    EXPECT_EQ(counts.cAllocations, 0u);
    EXPECT_EQ(counts.locks, 0u);
}

// Every init-time allocation: the engine state, then for each of two channels
// 16 delay rings, 4 allpass rings and 1 pre-delay ring.
TEST(DiffuseReverbHygiene, ConstructionAllocationsAreTheListedOnes) {
    const auto counts = Watch([] { DiffuseReverb room(kRate); });
#if defined(_MSC_VER) && defined(_DEBUG)
    EXPECT_GE(counts.news, 43u); // Debug containers add bookkeeping allocations.
#else
    EXPECT_EQ(counts.news, 43u);
#endif
}

// Red doubles sit on the real callback path as the reverb's downstream stage.
struct AllocatingStage final : ReverbStage {
    void process(std::span<float> stereo) noexcept override {
        std::vector<float> copy(stereo.begin(), stereo.end());
        stereo[0] = copy.front();
    }
};

TEST(DiffuseReverbHygiene, ProbeCatchesAnAllocatingStage) {
    AllocatingStage stage;
    DiffuseReverb room(kRate, {}, &stage);
    std::array<float, 64> stereo{};
    EXPECT_GT(Watch([&] { room.process(stereo); }).news, 0u);
}

#ifdef LUMINUMBRA_WRAP_AUDIO_CALLS
struct CAllocatingStage final : ReverbStage {
    void process(std::span<float>) noexcept override {
        void* volatile sink = std::malloc(16);
        std::free(sink);
    }
};

struct LockingStage final : ReverbStage {
    std::mutex mutex;
    void process(std::span<float>) noexcept override {
        const std::scoped_lock lock(mutex);
    }
};

TEST(DiffuseReverbHygiene, ProbeCatchesAMallocingStage) {
    CAllocatingStage stage;
    DiffuseReverb room(kRate, {}, &stage);
    std::array<float, 64> stereo{};
    EXPECT_GT(Watch([&] { room.process(stereo); }).cAllocations, 0u);
}

TEST(DiffuseReverbHygiene, ProbeCatchesALockingStage) {
    LockingStage stage;
    DiffuseReverb room(kRate, {}, &stage);
    std::array<float, 64> stereo{};
    EXPECT_GT(Watch([&] { room.process(stereo); }).locks, 0u);
}
#endif
} // namespace
