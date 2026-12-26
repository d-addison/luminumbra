#pragma once

#include "../world/WorldClock.h"

#include <cstddef>
#include <cstdint>

namespace Luminumbra::Containers {

// Independent of the object id, the time it was put down and the time its region was active.
// The catalogue selects the meaningful field. Tick zero is a real batch date.
enum class ItemStateKind : std::uint8_t {
    None,
    Condition,
    Batch
};

struct ItemState {
    static constexpr std::size_t kBytes = 1 + 8;
    std::uint8_t condition = 100;
    std::uint64_t made_tick = 0;

    [[nodiscard]] bool Valid() const {
        return condition <= 100 && made_tick < world::WorldClock::kTickLimit &&
               (condition == 100 || made_tick == 0);
    }
    [[nodiscard]] bool Fits(ItemStateKind kind) const {
        return Valid() && (kind == ItemStateKind::Condition || condition == 100) &&
               (kind == ItemStateKind::Batch || made_tick == 0);
    }
    bool operator==(const ItemState&) const = default;
};

} // namespace Luminumbra::Containers
