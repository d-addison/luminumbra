#pragma once

#include "FarWorldSessionLimits.h"
#include <utility>

namespace Luminumbra::Rendering {
// Owner-thread refresh orchestration, inactive until explicitly configured.
// The host fences publication during Pump and exclusively delegates source and
// frozen pumping to this owner. Renderer scheduling remains with the host.
// Destroy/cancel before renderer teardown; injected clocks outlive the binding.
class FarWorldSessionController final {
public:
    enum class Phase {
        Idle,
        Source,
        Planning,
        Admission,
        Waiting,
        Complete,
        Refused
    };
    explicit FarWorldSessionController(FarWorldRenderer& renderer);
    ~FarWorldSessionController();
    FarWorldSessionController(const FarWorldSessionController&) = delete;
    FarWorldSessionController& operator=(const FarWorldSessionController&) = delete;
    FarWorldRefusal Configure(JobSystem& jobs,
                              std::uint64_t epoch,
                              const World::FarWorldAuthorityProducer::FrozenPolicy& policy,
                              const FarWorldSessionQualificationLimits& limits);
    // Supply this configuration to the saved session's producer attachment.
    // Its owning pool is the renderer's admitted overall source/control domain.
    World::FarWorldAuthorityConfig SourceConfig() const;
    FarWorldRefusal Attach(const std::shared_ptr<World::FarWorldAuthorityProducer>& producer,
                           const std::shared_ptr<const Systems::SHIELD_WorldSystem>& world);
    // Canonical wanted set, at most limits.tiles (and 512) keys. During an active
    // refresh this replaces only the single successor, never the accepted source.
    // Empty/invalid requests preserve both active and queued transactions.
    bool Request(std::span<const World::FarTileKey> keys);
    // At most one pump per increasing prepared-frame number. Only the
    // publication snapshot needs the owner boundary, and before_copy runs
    // right before it. Play polls saved reads. Loading takes the warmup slice
    // but also yields after loading_ticks_per_pump, so the screen keeps drawing.
    Phase Pump(std::uint64_t frame,
               bool benchmark_warmup = false,
               const World::FarWorldAuthorityProducer::BeforeCopy& before_copy = {},
               bool loading = false);
    void Cancel();
    Phase phase() const;
    // Tiles planned so far out of the wanted set. Zero total outside Planning.
    struct Progress {
        std::size_t done = 0, total = 0;
    };
    Progress planning() const;
    const FarWorldRefreshWork& work() const;
    World::FarWorldAuthorityProducer::FrozenResult failure() const;
    // Retires handoff first, then prunes only keys absent from its complete
    // snapshot. No staging occurs between those steps; pending attempts pin all.
    std::size_t RetireIdleHistory();
    // Narrow const history diagnostic, independent of mutable planner internals.
    bool Retains(const World::FarTileKey& key) const;

private:
    struct Impl;
    void CheckOwner() const;
    void Refuse(FarWorldRefusal refusal,
                const World::FarWorldAuthorityProducer::FrozenResult& failure = {});
    void Begin();
    void PlanAdmission();
    FarWorldRenderer& renderer_;
    const std::thread::id owner_ = std::this_thread::get_id();
    std::shared_ptr<World::FarVolumeMemoryPool> pool_;
    World::FarVolumeMemoryLease charge_;
    std::shared_ptr<Impl> impl_;
    Phase phase_ = Phase::Idle;
    FarWorldRefusal refusal_ = FarWorldRefusal::None;
    FarWorldRefreshWork work_;
    World::FarWorldAuthorityProducer::FrozenResult failure_;
};

// Keep the worker boundary pending across any number of readiness checks.
// Waiting can finish or refuse a target, but only a later Pump can begin a copy.
class FarStreamWait {
public:
    bool Take(FarWorldSessionController::Phase phase, bool requested, bool defer) noexcept {
        pending_ = pending_ || requested;
        if (defer && phase == FarWorldSessionController::Phase::Waiting)
            return false;
        return std::exchange(pending_, false);
    }

private:
    bool pending_ = false;
};
} // namespace Luminumbra::Rendering
