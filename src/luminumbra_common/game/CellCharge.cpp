#include "game/CellCharge.h"

#include <algorithm>

namespace luminumbra::game {
namespace {
using Luminumbra::Containers::CellState;
using Luminumbra::world::WorldCalendar;
using Luminumbra::world::WorldClock;

bool CalendarUsable(const WorldCalendar& calendar) {
    return calendar.dayLengthTicks > 0 && calendar.dayLengthTicks < (std::uint64_t{1} << 31) &&
           calendar.daylightNumerator > 0 &&
           calendar.daylightNumerator < calendar.daylightDenominator &&
           calendar.daylightDenominator <= 65535;
}

std::uint64_t CeilDiv(std::uint64_t numerator, std::uint64_t divisor) {
    return numerator / divisor + (numerator % divisor != 0 ? 1u : 0u);
}

// Daylight ticks in [0, tick).
std::uint64_t
DaylightBefore(const WorldCalendar& calendar, const DaylightWindow& window, std::uint64_t tick) {
    const std::uint64_t day = calendar.dayLengthTicks;
    const std::uint64_t within = (std::min)((std::max)(tick % day, window.dawn), window.dusk);
    // tick / day * (dusk - dawn) <= tick, so it cannot overflow.
    return tick / day * (window.dusk - window.dawn) + (within - window.dawn);
}
} // namespace

std::optional<DaylightWindow> DaylightOf(const WorldCalendar& calendar) {
    if (!CalendarUsable(calendar)) {
        return std::nullopt;
    }
    // day < 2^31 and the fraction terms are below 2^17, so the products stay below 2^49.
    const std::uint64_t day = calendar.dayLengthTicks;
    const std::uint64_t n = calendar.daylightNumerator;
    const std::uint64_t d = calendar.daylightDenominator;
    return DaylightWindow{CeilDiv(day * (d - n), 2 * d), CeilDiv(day * (d + n), 2 * d)};
}

std::optional<std::uint64_t> EligibleTicks(const WorldCalendar& calendar,
                                           ChargeSource source,
                                           std::uint64_t from,
                                           std::uint64_t to) {
    if (from > to || to > WorldClock::kTickLimit) {
        return std::nullopt;
    }
    if (source == ChargeSource::Wheel) {
        return to - from;
    }
    const auto window = DaylightOf(calendar);
    if (!window) {
        return std::nullopt;
    }
    return DaylightBefore(calendar, *window, to) - DaylightBefore(calendar, *window, from);
}

std::optional<CellState>
ChargeCell(const CellRules& rules, CellState cell, std::uint64_t ticks, std::uint32_t rate) {
    if (!rules.Allows(cell) || !cell.present()) {
        return std::nullopt;
    }
    if (cell.damaged != 0 || rate == 0 || ticks == 0 || cell.charge == rules.capacity) {
        return cell;
    }
    const std::uint64_t unit = rules.progress_per_unit;
    // Progress still missing to a full cell; charge < capacity and progress < unit, so > 0.
    const std::uint64_t space = (rules.capacity - cell.charge) * unit - cell.progress;
    if (ticks >= CeilDiv(space, rate)) {
        cell.charge = static_cast<std::uint16_t>(rules.capacity);
        cell.progress = 0;
        return cell;
    }
    // ticks < ceil(space / rate), so ticks * rate < space + rate <= 2^16 * 2^16 + 2^32.
    const std::uint64_t total = cell.progress + ticks * rate;
    cell.charge = static_cast<std::uint16_t>(cell.charge + total / unit);
    cell.progress = static_cast<std::uint16_t>(total % unit);
    return cell;
}

std::optional<CellState> ChargeAt(const CellRules& rules,
                                  const WorldCalendar& calendar,
                                  ChargeSource source,
                                  std::uint32_t rate,
                                  const CellState& cell,
                                  std::uint64_t anchor,
                                  std::uint64_t now) {
    const auto ticks = EligibleTicks(calendar, source, anchor, now);
    return ticks ? ChargeCell(rules, cell, *ticks, rate) : std::nullopt;
}

CrankResult TurnCrank(const CellRules& rules, CellState& cell, std::uint64_t tick) {
    if (!cell.present() || !rules.Allows(cell) || tick >= WorldClock::kTickLimit) {
        return CrankResult::Invalid;
    }
    if (cell.damaged != 0) {
        return CrankResult::Damaged;
    }
    if (cell.last_turn_plus_one != 0) {
        const std::uint64_t last = cell.last_turn_plus_one - 1;
        if (tick < last || tick - last < rules.crank_cooldown_ticks) {
            return CrankResult::Cooling;
        }
    }
    if (cell.charge == rules.capacity) {
        return CrankResult::Full;
    }
    const std::uint64_t charge = cell.charge + std::uint64_t{rules.crank_units};
    if (charge >= rules.capacity) {
        cell.charge = static_cast<std::uint16_t>(rules.capacity);
        cell.progress = 0;
    } else {
        cell.charge = static_cast<std::uint16_t>(charge);
    }
    cell.last_turn_plus_one = tick + 1;
    return CrankResult::Turned;
}

} // namespace luminumbra::game
