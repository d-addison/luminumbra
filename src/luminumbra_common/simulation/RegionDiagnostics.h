#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace Luminumbra::simulation {

// Owned presentation values. No registry handles, pointers to live records or save reads.
struct RegionDiagnosticRow {
    enum class State {
        Active,
        Reduced,
        Frozen
    };
    std::int32_t x = 0, z = 0;
    State state = State::Active;
    bool due = false, wake_pending = false;
    std::uint8_t shift = 0;
    std::uint32_t phase = 0;
    std::uint64_t last_tick = 0, frozen_at = 0, pressure = 0;
    std::uint64_t water_cursor = 0, water_debt = 0;
    std::optional<std::uint64_t> foliage_tick;
    bool operator==(const RegionDiagnosticRow&) const = default;
};

struct RegionDiagnostics {
    static constexpr std::size_t kPageSize = 16;
    std::uint64_t tick = 0, work = 0, work_limit = 0;
    std::size_t active = 0, reduced = 0, frozen = 0, due = 0, transitions = 0;
    std::uint32_t rejected_anchors = 0, rejected_work = 0, rejected_capacity = 0;
    std::size_t ambient_pages = 0, storms = 0, soil_pages = 0, irrigation_pages = 0;
    std::size_t page = 0, page_count = 1;
    std::vector<RegionDiagnosticRow> rows;
    bool operator==(const RegionDiagnostics&) const = default;
};

} // namespace Luminumbra::simulation
