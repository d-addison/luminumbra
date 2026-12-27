#pragma once

// What a saved world remembers about the players of the session that was hosted in it. The
// bodies are in the save already. This names who owns them. It holds no credential.

#include "../net/SessionJoin.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace luminumbra::game {
class ItemCatalogue;
}

namespace Luminumbra::world {

struct SessionRecord {
    // The first avatars, which belong to the host itself.
    std::uint32_t own = 0;
    std::string roster;  // SessionRoster
    std::string actions; // SessionActions
    Net::SessionSavedMembers members;
};

// Saved independently of the right to return. Only roster and actions travel here.
inline constexpr const char* kSessionInventoryKey = "session_inventory";
[[nodiscard]] std::string EncodeSessionInventory(const SessionRecord& record);
[[nodiscard]] bool DecodeSessionInventory(std::string_view text, SessionRecord& record);

enum class SessionRecordStatus : std::uint8_t {
    Ok,
    // Written with another host secret, so none of its players could prove itself here.
    OtherHost,
    Damaged,
};

// Text for the metadata of the save. Empty when a part is larger than it can be.
[[nodiscard]] std::string EncodeSessionRecord(const SessionRecord& record,
                                              const Net::SessionCredential& secret);
// Only a host opening the whole roster will subsequently adopt inline items.
[[nodiscard]] bool AdmitSessionRecord(std::string_view text,
                                      std::string& error,
                                      bool adopting_players = false,
                                      const luminumbra::game::ItemCatalogue* items = nullptr);
[[nodiscard]] bool AdmitSessionRecord(std::string_view text,
                                      const luminumbra::game::ItemCatalogue* items,
                                      std::string& error);
[[nodiscard]] SessionRecordStatus DecodeSessionRecord(std::string_view text,
                                                      const Net::SessionCredential& secret,
                                                      SessionRecord& record,
                                                      SessionRecord* abandoned = nullptr);

} // namespace Luminumbra::world
