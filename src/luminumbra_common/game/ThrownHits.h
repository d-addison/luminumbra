#pragma once

// What a flying item meets on its way through one tick, and what that does.

#include "LiveCombat.h"

#include <array>
#include <cstdint>
#include <optional>
#include <span>

namespace luminumbra::game {

struct StruckTarget {
    CombatTarget target;
    std::array<std::int64_t, 3> at_mm{}; // the item when it met the target
};

// The target a ball meets first on a straight way, as the same standing capsule a swing meets.
// The lower id wins between two that it meets at once.
[[nodiscard]] std::optional<StruckTarget> FirstStruck(std::span<const CombatTarget> targets,
                                                      const std::array<std::int64_t, 3>& from_mm,
                                                      const std::array<std::int64_t, 3>& to_mm,
                                                      std::int64_t radius_mm);

// The hit, by the strike policy of the live game. An item that only falls down on the animal
// after its flight was stopped, or that moves no faster than a drop from the hand, does no harm
// and gives false.
[[nodiscard]] bool ThrownImpact(const StruckTarget& struck,
                                const std::array<std::int32_t, 3>& velocity_mm_s,
                                body::BodyImpact& out);

} // namespace luminumbra::game
