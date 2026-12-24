#pragma once

// Items that players of a joinable session have thrown and that have not come down yet. Every
// world of the session moves them alike, in whole millimetres.

#include "../net/SessionJoinProtocol.h"
#include "../world/GroundObjectStore.h"
#include "../world/SessionAction.h"
#include "GroundObjectBytes.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::world {

class GameSession;

class ThrownItems {
public:
    static constexpr std::size_t kMaxItems = Net::kMaxSessionPlayers * kSessionCarriedItems;
    static constexpr std::size_t kEntryBytes = SessionBytes::kItemBytes + 8 + 3 * 4 + 2;
    static constexpr std::size_t kMaxBytes = 4 + kMaxItems * kEntryBytes;
    static constexpr std::int64_t kRadiusMm = 60;
    static constexpr std::uint16_t kMaxTicks = 300;

    // Throws the item from its position so that it passes the aim if nothing is in the way.
    // False when too many items are in the air. Then nothing changes.
    [[nodiscard]] bool Throw(std::uint64_t player,
                             const GroundObject& item,
                             const std::array<std::int32_t, 3>& aim_mm);
    // One tick of flight. Items that came down lie in the world and are added to `landed`. One
    // that finds no room on the ground stays here and tries again.
    void Step(GameSession& session, std::uint64_t tick, std::vector<SessionDeed>& landed);

    [[nodiscard]] const std::vector<ThrownItem>& items() const {
        return m_items;
    }
    void Capture(std::string& bytes) const;
    // Reads up to the end of `bytes`. False, and no change, for anything Capture cannot write.
    [[nodiscard]] bool Restore(std::string_view bytes);

private:
    std::vector<ThrownItem> m_items; // oldest first
};

} // namespace Luminumbra::world
