#pragma once

// Gives every peer of a test session the same region work, so that a region far from every
// player is reduced and frozen, and later woken again, by the production scheduler.
//
// A session module task runs once per fixed tick on the host and on every guest, from the
// same tick number, so the work depends on nothing but the simulation tick. The region
// scheduler config must also be the same on every peer; see kFrozenScheduler.

#include "luminumbra_common/world/ActiveRegionLedger.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_common/world/SessionModule.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace Luminumbra::TestSupport {

// A region about 1.6 km from the world spawn: no player stands near it.
inline constexpr world::RegionKey kFrozenRegion{3, 3};
// The work period: busy for the first part of it, idle for the rest. A busy run freezes the
// region (budget zero), an idle one lets the scheduler wake it again.
inline constexpr std::uint64_t kFrozenPeriod = 120;
inline constexpr std::uint64_t kFrozenBusy = 60;

// Budget zero: any work is over the budget. One tick of hold per transition.
inline constexpr world::RegionSchedulerConfig kFrozenScheduler{
    .work_limit = 0, .hold_ticks = 1, .reduced_shift = 1};

inline bool FrozenWorkIsBusy(std::uint64_t tick) {
    return tick % kFrozenPeriod < kFrozenBusy;
}

inline void RunFrozenWork(void*, const world::SessionTaskContext& context) {
    // Put the region on the ledger once: work for an unknown region is rejected. An edit also
    // forces a wake, so it must not repeat or the region could never stay frozen.
    if (!context.session.GetActiveRegionLedger().records().contains(kFrozenRegion))
        context.session.NotifyGroundObjectEdit(Vec3{1664.0f, 0.0f, 1664.0f});
    // The wake: once per period, at the start of the idle phase, an edit in each region
    // forces it Active again (a frozen region only thaws on an edit or a nearby player). The
    // work of the next busy phase freezes it once more. The edit is a function of the tick
    // alone, so every peer wakes the same regions on the same tick.
    if (context.tick % kFrozenPeriod == kFrozenBusy) {
        context.session.NotifyGroundObjectEdit(Vec3{256.0f, 0.0f, 256.0f});
        context.session.NotifyGroundObjectEdit(Vec3{1664.0f, 0.0f, 1664.0f});
    }
    if (FrozenWorkIsBusy(context.tick))
        context.session.RecordActiveRegionWork({kFrozenRegion, 1, 0, 0, 0});
}

// The same ledger record without any work: the region is known and never reduced or frozen.
inline void RunFrozenRecordOnly(void*, const world::SessionTaskContext& context) {
    if (!context.session.GetActiveRegionLedger().records().contains(kFrozenRegion))
        context.session.NotifyGroundObjectEdit(Vec3{1664.0f, 0.0f, 1664.0f});
}

// A stateless task still needs a codec, or the session refuses runtime checkpoints.
inline bool CaptureFrozenWork(const void*, std::string& bytes) {
    bytes.clear();
    return true;
}
inline bool RestoreFrozenWork(void*, std::string_view bytes) {
    return bytes.empty();
}

inline world::SessionModule FrozenWorkModule(bool work = true) {
    world::SessionModule module;
    module.tasks.push_back({.id = "frozen_work",
                            .phase = "Agents",
                            .run = work ? &RunFrozenWork : &RunFrozenRecordOnly});
    module.checkpoint = world::SessionModuleState{
        .version = 1, .max_bytes = 8, .capture = &CaptureFrozenWork, .restore = &RestoreFrozenWork};
    return module;
}

inline bool RegisterFrozenWork(world::GameSession& session, bool work = true) {
    return session.RegisterModule("frozen_work", FrozenWorkModule(work)) ==
           world::SessionModuleResult::Ok;
}

} // namespace Luminumbra::TestSupport
