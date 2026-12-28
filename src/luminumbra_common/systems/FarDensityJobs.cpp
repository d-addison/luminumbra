#include "systems/FarDensityJobs.h"
#include "core/JobSystem.h"
#include "core/Log.h"
#include "systems/FarDensityRow.h"
#include "systems/SHIELD_WorldSystem.h"
#include "world/FarFrozenObservation.h"

#include <algorithm>

namespace Luminumbra::Systems {

std::shared_ptr<FarDensityBlock>
FarDensityBlock::Make(const FarDensityGrid& grid,
                      std::shared_ptr<const void> owner,
                      std::span<const float> heights,
                      std::uint64_t world_generation,
                      const std::shared_ptr<World::FarVolumeMemoryPool>& pool,
                      std::uint64_t headroom) {
    const auto [width, height, depth] = grid.side;
    if (!pool || !width || !height || !depth || heights.size() != width * depth)
        return {};
    const auto bytes = sizeof(FarDensityBlock) + depth * sizeof(Slab) +
                       width * height * depth * sizeof(World::FarVolumeSample);
    const auto available = pool->limit() - std::min(pool->limit(), pool->used());
    if (available < headroom || available - headroom < bytes)
        return {};
    try {
        auto block = std::make_shared<FarDensityBlock>();
        block->pool_ = pool;
        block->lease_ = World::FarVolumeMemoryLease(*pool);
        if (!block->lease_.TryCharge(bytes))
            return {};
        block->grid_ = grid;
        block->owner_ = std::move(owner);
        block->heights_ = heights;
        block->world_generation_ = world_generation;
        block->slabs_ = std::vector<Slab>(depth);
        return block;
    } catch (const std::bad_alloc&) {
        return {}; // Sampling ahead is optional.
    }
}

// Released with the last copy of its job, whether the job ran, threw or was refused.
struct FarDensityJobs::Runner {
    explicit Runner(FarDensityJobs& owner)
        : jobs(owner) {}
    Runner(const Runner&) = delete;
    Runner& operator=(const Runner&) = delete;
    ~Runner() {
        if (!counted)
            return;
        const std::lock_guard<std::mutex> lock(jobs.mutex_);
        --jobs.runners_;
        jobs.idle_.notify_all();
    }
    FarDensityJobs& jobs;
    bool counted = false;
};

FarDensityJobs::FarDensityJobs(const SHIELD_WorldSystem& world)
    : world_(world) {}

FarDensityJobs::~FarDensityJobs() {
    Drain();
}

void FarDensityJobs::Plan(std::span<const std::shared_ptr<FarDensityBlock>> blocks,
                          JobSystem* jobs,
                          std::size_t workers) {
    // Keep the owners outside the lock so rejection or an allocation failure
    // can release counted runners through their normal destructor.
    std::vector<Job> initial;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        blocks_.clear();
        const auto generation = world_.water_seed_terrain_generation();
        if (!jobs || workers == 0 || (failed_ && failed_generation_ == generation)) {
            return;
        }
        std::size_t open = 0;
        for (const auto& block : blocks.first(std::min(blocks.size(), kBlocks))) {
            if (!block || block->next_ == block->slabs_.size() ||
                block->world_generation_ != generation) {
                continue;
            }
            blocks_.push_back(block);
            open += block->slabs_.size() - block->next_;
        }
        const auto wanted = std::min(workers, open);
        if (wanted <= runners_) {
            return;
        }
        initial.reserve(wanted - runners_);
        while (runners_ < wanted) {
            auto runner = std::make_shared<Runner>(*this);
            initial.push_back(MakeJob(*jobs, runner));
            ++runners_;
            runner->counted = true;
        }
    }
    jobs->dispatch_many(std::move(initial));
}

FarDensityJobs::Claim FarDensityJobs::ClaimSlab() {
    const std::lock_guard<std::mutex> lock(mutex_);
    while (!blocks_.empty()) {
        auto block = blocks_.front().lock();
        while (block && block->next_ < block->slabs_.size()) {
            const auto z = block->next_++;
            if (!block->slabs_[z].claimed.exchange(true))
                return {std::move(block), z};
        }
        blocks_.erase(blocks_.begin());
    }
    return {};
}

std::function<void()> FarDensityJobs::MakeJob(JobSystem& jobs, std::shared_ptr<Runner> runner) {
    return [this, &jobs, owner = std::move(runner)]() {
        const auto claim = ClaimSlab();
        if (!claim.block) {
            return;
        }
        // Whatever goes wrong here, the capture samples the rest and reports it.
        bool failed = false;
        try {
            const auto scope = world_.acquire_worldgen_sample_scope();
            if (claim.block->world_generation_ == world_.water_seed_terrain_generation()) {
                if (hook_) {
                    hook_();
                }
                SampleSlab(*claim.block, claim.z);
                sampled_.fetch_add(1, std::memory_order_relaxed);
            }
        } catch (...) {
            LUMINUMBRA_CORE_WARN("Sampling far land failed on a worker.");
            failed = true;
        }
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            if (failed) {
                failed_ = true;
                failed_generation_ = claim.block->world_generation_;
                blocks_.clear();
            }
            if (blocks_.empty()) {
                return;
            }
        }
        // One slab per job, so that other work gets its turn.
        jobs.dispatch(MakeJob(jobs, owner));
    };
}

void FarDensityJobs::SampleSlab(FarDensityBlock& block, std::size_t z) const {
    const auto& grid = block.grid_;
    const auto [width, height, depth] = grid.side;
    auto& slab = block.slabs_[z];
    slab.samples.resize(width * height);
    const std::span samples(slab.samples);
    FarDensityRow row(world_);
    for (std::size_t y = 0; y < height; ++y) {
        for (std::size_t x = 0; x < width; x += FarDensityRow::kBatch) {
            const auto count = std::min(FarDensityRow::kBatch, width - x);
            row.Sample({grid.origin.x + std::int64_t(x) * grid.spacing,
                        grid.origin.y + std::int64_t(y) * grid.spacing,
                        grid.origin.z + std::int64_t(z) * grid.spacing},
                       grid.spacing,
                       grid.caves,
                       x,
                       block.heights_.subspan(z * width + x, count),
                       samples.subspan(y * width + x, count));
        }
        slab.rows.store(y + 1, std::memory_order_release);
    }
}

FarDensityJobs::TakeResult FarDensityJobs::Take(FarDensityBlock& block,
                                                std::size_t x,
                                                std::size_t y,
                                                std::size_t z,
                                                std::span<World::FarVolumeSample> output,
                                                World::FarFrozenCaptureWork& work) const {
    const auto [width, height, depth] = block.grid_.side;
    if (z >= depth || y >= height || x > width || output.size() > width - x ||
        block.world_generation_ != world_.water_seed_terrain_generation())
        return TakeResult::NotReady;
    auto& slab = block.slabs_[z];
    if (y >= slab.rows.load(std::memory_order_acquire)) {
        // Workers leave a slab alone once the capture has begun it.
        slab.claimed = true;
        return TakeResult::NotReady;
    }
    if (!work.ChargeDensity(output.size()))
        return TakeResult::Refused;
    std::ranges::copy(std::span(slab.samples).subspan(y * width + x, output.size()),
                      output.begin());
    // The worker is done with a slab once it has published the last row.
    if (y + 1 == height && x + output.size() == width) {
        slab.rows.store(0, std::memory_order_relaxed);
        std::vector<World::FarVolumeSample>().swap(slab.samples);
    }
    return TakeResult::Copied;
}

void FarDensityJobs::Drain() {
    std::unique_lock<std::mutex> lock(mutex_);
    blocks_.clear();
    idle_.wait(lock, [this] { return runners_ == 0; });
}

bool FarDensityJobs::Stop() {
    const std::lock_guard<std::mutex> lock(mutex_);
    blocks_.clear();
    return runners_ == 0;
}
} // namespace Luminumbra::Systems
