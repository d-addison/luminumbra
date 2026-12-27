#pragma once

#include "../world/WorldClock.h"

#include <cstddef>
#include <cstdint>

namespace Luminumbra::Containers {

// Independent of the object id, the time it was put down and the time its region was active.
// The catalogue selects the meaningful field. Tick zero is a real batch date.
// Cell is a loose power cell. SocketTool is a tool with one cell socket; its own wear stays in
// `condition`, independent of the charge of the cell inside.
enum class ItemStateKind : std::uint8_t {
    None,
    Condition,
    Batch,
    Cell,
    SocketTool
};

// One individually identifiable power cell. Serial zero means "no cell" and then every other
// field is zero. Whole charge units and the progress towards the next unit are integers; the
// catalogue decides the capacity and the size of one unit.
struct CellState {
    // 8 serial + 2 charge + 2 progress + 1 damaged + 8 crank stamp. Encoded field by field,
    // never as the in-memory struct.
    static constexpr std::size_t kBytes = 8 + 2 + 2 + 1 + 8;
    std::uint64_t serial = 0;
    std::uint16_t charge = 0;
    std::uint16_t progress = 0;
    std::uint8_t damaged = 0;
    // A nonzero value records a completed crank turn at (value - 1).
    std::uint64_t last_turn_plus_one = 0;

    [[nodiscard]] bool present() const {
        return serial != 0;
    }
    // Format bounds only. Capacity and the unit size come from the catalogue definition.
    [[nodiscard]] bool Valid() const {
        if (serial == 0) {
            return *this == CellState{};
        }
        return damaged <= 1 && last_turn_plus_one <= world::WorldClock::kTickLimit;
    }
    bool operator==(const CellState&) const = default;
};

struct ItemState {
    // 1 condition + 8 made tick + 8 tool serial + the cell.
    static constexpr std::size_t kBytes = 1 + 8 + 8 + CellState::kBytes;
    // The layout before cells existed: condition and made tick only.
    static constexpr std::size_t kPreviousBytes = 1 + 8;
    std::uint8_t condition = 100;
    std::uint64_t made_tick = 0;
    // Nonzero only for a tool with a cell socket.
    std::uint64_t tool_serial = 0;
    CellState cell{};

    // True when the state names one individual item that must never be split, merged or copied.
    [[nodiscard]] bool Serialized() const {
        return tool_serial != 0 || cell.serial != 0;
    }
    // What names this one item among others of its kind: the serial of the tool, else of the cell.
    // Zero for an item that is only its kind.
    [[nodiscard]] std::uint64_t Identity() const {
        return tool_serial != 0 ? tool_serial : cell.serial;
    }
    [[nodiscard]] bool Valid() const {
        return condition <= 100 && made_tick < world::WorldClock::kTickLimit &&
               (condition == 100 || made_tick == 0) && cell.Valid() &&
               (tool_serial == 0 || cell.serial != tool_serial);
    }
    [[nodiscard]] bool Fits(ItemStateKind kind) const {
        if (!Valid()) {
            return false;
        }
        switch (kind) {
            case ItemStateKind::Cell:
                return tool_serial == 0 && cell.serial != 0 && condition == 100 && made_tick == 0;
            case ItemStateKind::SocketTool:
                return tool_serial != 0 && made_tick == 0;
            default:
                break;
        }
        return !Serialized() && (kind == ItemStateKind::Condition || condition == 100) &&
               (kind == ItemStateKind::Batch || made_tick == 0);
    }
    bool operator==(const ItemState&) const = default;
};

} // namespace Luminumbra::Containers
