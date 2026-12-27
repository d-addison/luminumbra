#pragma once

// Items that players have thrown and that have not come down yet, by their hands or by the
// older carried items of a joinable session. Every world moves them alike, in whole
// millimetres. A session module: what flies is saved, restored, hashed and sent to a player
// that joins with the other entity components.

#include "../net/SessionJoinProtocol.h"
#include "../world/GroundObjectStore.h"
#include "../world/SessionAction.h"
#include "../world/SessionModule.h"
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
    static constexpr std::string_view kModule = "thrown_items";
    static constexpr std::string_view kComponent = "game.thrown_items";
    // Raise it when the record or a number below or in the implementation changes.
    // 3 holds the whole item state (serial and cell). Version 2 is read from a saved world
    // with no cell in flight and written again as 3.
    static constexpr std::uint32_t kComponentVersion = 3;
    static constexpr std::uint32_t kPreviousComponentVersion = 2;
    static constexpr std::size_t kMaxItems = Net::kMaxSessionPlayers * kSessionCarriedItems;
    static constexpr std::size_t kRecordBytes = SessionBytes::kItemBytes + 8 + 3 * 4 + 2;
    static constexpr std::size_t kPreviousRecordBytes =
        SessionBytes::kPreviousItemBytes + 8 + 3 * 4 + 2;
    static constexpr std::int64_t kRadiusMm = 60;
    static constexpr std::uint16_t kMaxTicks = 300;

    ThrownItems() = default;
    // The session calls into it.
    ThrownItems(const ThrownItems&) = delete;
    ThrownItems& operator=(const ThrownItems&) = delete;

    [[nodiscard]] bool Register(SessionModuleHost& session, std::string& error);

    // Throws the item from its position so that it passes the aim if nothing is in the way.
    // False when too many items are in the air. Then nothing changes.
    [[nodiscard]] bool Throw(std::uint64_t player,
                             const GroundObject& item,
                             const std::array<std::int32_t, 3>& aim_mm);
    // The same with the speed at which it leaves the hand.
    [[nodiscard]] bool Launch(std::uint64_t player,
                              const GroundObject& item,
                              const std::array<std::int32_t, 3>& velocity_mm_s);
    // One tick of flight, at the end of the session's tick. Items that came down lie in the
    // world. One that finds no room on the ground stays here and tries again.
    void Step(GameSession& session, std::uint64_t tick);

    // Ascending by item id.
    [[nodiscard]] const std::vector<ThrownItem>& items() const {
        return m_items;
    }
    [[nodiscard]] bool Flies(std::uint64_t item) const;
    // The newest landings, oldest first, for eyes and ears. No part of the state.
    [[nodiscard]] const std::vector<SessionDeed>& landed() const {
        return m_landed;
    }
    [[nodiscard]] ComponentCodec Codec();
    [[nodiscard]] static bool
    Decode(const ComponentRecord& record,
           ThrownItem& thrown,
           SessionBytes::StateLayout layout = SessionBytes::StateLayout::Current);

private:
    GameSession* m_session = nullptr;
    std::vector<ThrownItem> m_items;
    std::vector<SessionDeed> m_landed;
};

} // namespace Luminumbra::world
