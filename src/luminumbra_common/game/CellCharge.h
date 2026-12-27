#pragma once

#include "game/ItemCatalogue.h"
#include "world/WorldClock.h"

#include <cstdint>
#include <optional>

namespace luminumbra::game {

// Whole-number charging of one power cell. Nothing here reads a frame time, a float or a real
// clock: the same inputs give the same cell on every machine.
//
// A cell holds `charge` whole units and `progress` towards the next one; a unit is
// `CellRules::progress_per_unit` progress. A charger adds `rate` progress for every tick that is
// eligible for it.
enum class ChargeSource : std::uint8_t {
    Sun,  // only the daylight ticks of the calendar
    Wheel // every tick
};

// First tick of daylight in a day (dawn, inclusive) and the first tick after it (dusk,
// exclusive): ceil(D*(d-n)/(2d)) and ceil(D*(d+n)/(2d)) for a day of D ticks and daylight n/d.
// Null when the calendar is not one WorldClock accepts.
struct DaylightWindow {
    std::uint64_t dawn = 0;
    std::uint64_t dusk = 0;
};
[[nodiscard]] std::optional<DaylightWindow> DaylightOf(const Luminumbra::world::WorldCalendar&);

// Eligible ticks in [from, to). Null when from > to, to is above WorldClock::kTickLimit or the
// calendar is invalid. Constant time however far apart the ticks are.
[[nodiscard]] std::optional<std::uint64_t> EligibleTicks(const Luminumbra::world::WorldCalendar&,
                                                         ChargeSource source,
                                                         std::uint64_t from,
                                                         std::uint64_t to);

// The cell after `ticks` eligible ticks at `rate` progress per tick. A damaged cell, a full
// cell and a rate of zero gain nothing. Null when the cell breaks the rules. Saturates exactly
// at capacity with zero progress; the product of ticks and rate is only formed when it is
// below one cell's remaining room, so it cannot overflow.
[[nodiscard]] std::optional<Luminumbra::Containers::CellState>
ChargeCell(const CellRules& rules,
           Luminumbra::Containers::CellState cell,
           std::uint64_t ticks,
           std::uint32_t rate);

// A cell that has been in a charger since `anchor` (with the charge it had then), seen at
// `now`. Null for a future anchor, a time above the clock limit, a bad calendar or a bad cell.
[[nodiscard]] std::optional<Luminumbra::Containers::CellState>
ChargeAt(const CellRules& rules,
         const Luminumbra::world::WorldCalendar& calendar,
         ChargeSource source,
         std::uint32_t rate,
         const Luminumbra::Containers::CellState& cell,
         std::uint64_t anchor,
         std::uint64_t now);

enum class CrankResult : std::uint8_t {
    Turned,
    Full,    // nothing to add; the stamp is not used up
    Cooling, // an earlier turn is too recent, or lies in the future
    Damaged,
    Invalid // no cell, a cell the rules refuse, or a tick at or above the clock limit
};
// One deliberate turn at `tick`. `cell` changes only when the result is Turned: it gains
// `crank_units` whole units (capped at capacity, then with zero progress) and records the turn.
// The stamp travels with the cell, so passing it between players cannot skip the cooldown.
[[nodiscard]] CrankResult
TurnCrank(const CellRules& rules, Luminumbra::Containers::CellState& cell, std::uint64_t tick);

} // namespace luminumbra::game
