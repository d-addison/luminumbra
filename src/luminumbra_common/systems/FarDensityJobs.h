#pragma once

#include "world/FarVolume.h"
#include "world/FarVolumeMemory.h"
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

namespace Luminumbra {
class JobSystem;
}

namespace Luminumbra::World {
class FarFrozenCaptureWork;
}

namespace Luminumbra::Systems {

class SHIELD_WorldSystem;

// The sample lattice of one far tile without terrain edits, halo included.
struct FarDensityGrid {
    World::FarVolumePosition origin{};
    std::uint32_t spacing = 0;
    World::FarCaveMode caves{};
    std::array<std::size_t, 3> side{};
    bool operator==(const FarDensityGrid&) const = default;
};

// The density of one far tile, sampled ahead of its capture. Everything a worker
// reads is fixed when the block is made. Workers fill z slabs row by row;
// the capture takes finished rows in its own order and samples the others itself, so
// who sampled a row never shows in the result.
class FarDensityBlock {
public:
    // Null when the samples do not fit beside `headroom` free bytes in the pool.
    // `heights` holds side[0] * side[2] values and lives as long as `owner`.
    static std::shared_ptr<FarDensityBlock>
    Make(const FarDensityGrid& grid,
         std::shared_ptr<const void> owner,
         std::span<const float> heights,
         std::uint64_t world_generation,
         const std::shared_ptr<World::FarVolumeMemoryPool>& pool,
         std::uint64_t headroom);

    const FarDensityGrid& grid() const {
        return grid_;
    }

private:
    friend class FarDensityJobs;
    struct Slab {
        std::atomic<bool> claimed = false; // by one worker, or by the capture
        std::atomic<std::size_t> rows = 0; // y rows a worker has finished
        std::vector<World::FarVolumeSample> samples;
    };
    FarDensityGrid grid_;
    std::shared_ptr<const void> owner_;
    std::span<const float> heights_;
    std::uint64_t world_generation_ = 0;
    // The pool outlives its lease, whichever thread drops the block last.
    std::shared_ptr<World::FarVolumeMemoryPool> pool_;
    World::FarVolumeMemoryLease lease_;
    std::vector<Slab> slabs_;
    std::size_t next_ = 0; // guarded by FarDensityJobs::mutex_
};

// Samples planned blocks on the job system, first block first. The queue does not
// keep a block alive: a capture that goes away takes its waiting work with it.
class FarDensityJobs {
public:
    // The tile being captured and the next one. Two fit below the memory peak that
    // the ladder reaches anyway; more would raise it.
    static constexpr std::size_t kBlocks = 2;

    explicit FarDensityJobs(const SHIELD_WorldSystem& world);
    ~FarDensityJobs();
    FarDensityJobs(const FarDensityJobs&) = delete;
    FarDensityJobs& operator=(const FarDensityJobs&) = delete;

    // Replaces what is queued. Does nothing without workers.
    void Plan(std::span<const std::shared_ptr<FarDensityBlock>> blocks,
              JobSystem* jobs,
              std::size_t workers);

    enum class TakeResult {
        NotReady,
        Refused,
        Copied
    };
    // Charge a finished batch before copying it. Only NotReady permits local sampling.
    TakeResult Take(FarDensityBlock& block,
                    std::size_t x,
                    std::size_t y,
                    std::size_t z,
                    std::span<World::FarVolumeSample> output,
                    World::FarFrozenCaptureWork& work) const;

    // Drops what has not started and waits for the slabs being sampled.
    void Drain();
    // The same without waiting: drops what has not started. True once nothing runs any more.
    bool Stop();

    std::uint64_t slabs_sampled() const {
        return sampled_.load(std::memory_order_relaxed);
    }
    // Runs on the worker before each slab. Set it while nothing is planned.
    void set_hook_for_testing(std::function<void()> hook) {
        hook_ = std::move(hook);
    }

private:
    struct Runner;
    struct Claim {
        std::shared_ptr<FarDensityBlock> block;
        std::size_t z = 0;
    };
    Claim ClaimSlab();
    std::function<void()> MakeJob(JobSystem& jobs, std::shared_ptr<Runner> runner);
    void SampleSlab(FarDensityBlock& block, std::size_t z) const;

    const SHIELD_WorldSystem& world_;
    std::mutex mutex_;
    std::condition_variable idle_;
    std::vector<std::weak_ptr<FarDensityBlock>> blocks_;
    std::size_t runners_ = 0;
    std::atomic<std::uint64_t> sampled_ = 0;
    // World generation whose sampling threw. Captures sample that world themselves.
    std::uint64_t failed_generation_ = 0;
    bool failed_ = false;
    std::function<void()> hook_;
};
} // namespace Luminumbra::Systems
