#pragma once

#include "../fields/FieldPageState.h"
#include "../world/ActiveRegionLedger.h"
#include "RegionDiagnostics.h"

#include <algorithm>
#include <cstddef>

namespace Luminumbra::simulation {

// Owner thread, at a completed tick. Keep a single signed-key page even for a full
// ledger. The scheduler ranks due keys by proximity, so only the displayed rows
// are searched, and a resume acknowledgement alone never counts as being due.
inline RegionDiagnostics ObserveRegions(const world::ActiveRegionLedger& ledger,
                                        const world::RegionSchedule& schedule,
                                        const world::FieldPageState& fields,
                                        std::size_t page = 0) {
    RegionDiagnostics result;
    result.tick = ledger.tick();
    result.work = schedule.work;
    result.work_limit = ledger.config().work_limit;
    result.due = schedule.due.size();
    result.transitions = schedule.transitions.size();
    result.rejected_anchors = schedule.rejected.anchors;
    result.rejected_work = schedule.rejected.work;
    result.rejected_capacity = schedule.rejected.capacity;
    result.ambient_pages = fields.page_count();
    result.storms = fields.storm_count();
    result.soil_pages = fields.soil().pages().size();
    result.irrigation_pages = fields.irrigation().pages().size();

    const auto& records = ledger.records();
    constexpr auto size = RegionDiagnostics::kPageSize;
    result.page_count = records.empty() ? 1 : 1 + (records.size() - 1) / size;
    result.page = std::min(page, result.page_count - 1);
    const auto first = result.page * size;
    result.rows.reserve(std::min(records.size() - first, size));
    std::size_t index = 0;
    for (const auto& [key, record] : records) {
        auto state = RegionDiagnosticRow::State::Active;
        switch (record.state) {
            case world::RegionState::Active:
                ++result.active;
                break;
            case world::RegionState::Reduced:
                state = RegionDiagnosticRow::State::Reduced;
                ++result.reduced;
                break;
            case world::RegionState::Frozen:
                state = RegionDiagnosticRow::State::Frozen;
                ++result.frozen;
                break;
        }
        if (index++ < first || result.rows.size() == size)
            continue;
        const auto debt = ledger.water_debts().find(key);
        result.rows.push_back({key.x,
                               key.z,
                               state,
                               false,
                               record.wake_pending,
                               record.cadence_shift,
                               record.cadence_phase,
                               record.last_ticked,
                               record.frozen_at,
                               record.pressure,
                               record.water_cursor,
                               debt == ledger.water_debts().end() ? 0 : debt->second,
                               ledger.foliage_completion(key)});
    }
    for (const auto key : schedule.due) {
        const auto row =
            std::lower_bound(result.rows.begin(),
                             result.rows.end(),
                             key,
                             [](const RegionDiagnosticRow& entry, world::RegionKey owner) {
                                 return world::RegionKey{entry.x, entry.z} < owner;
                             });
        if (row != result.rows.end() && row->x == key.x && row->z == key.z)
            row->due = true;
    }
    return result;
}

} // namespace Luminumbra::simulation
