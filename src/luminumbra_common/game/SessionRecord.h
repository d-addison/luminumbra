#pragma once

// What a saved world remembers about the players of the session that was hosted in it. The
// bodies are in the save already. This names who owns them. It holds no credential.

#include "../net/SessionJoin.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace Luminumbra::world {

struct SessionRecord {
    // The first avatars, which belong to the host itself.
    std::uint32_t own = 0;
    std::string roster;  // SessionRoster
    std::string actions; // SessionActions
    Net::SessionSavedMembers members;
};

enum class SessionRecordStatus : std::uint8_t {
    Ok,
    // Written with another host secret, so none of its players could prove itself here.
    OtherHost,
    Damaged,
};

// Text for the metadata of the save. Empty when a part is larger than it can be.
[[nodiscard]] std::string EncodeSessionRecord(const SessionRecord& record,
                                              const Net::SessionCredential& secret);
[[nodiscard]] SessionRecordStatus DecodeSessionRecord(std::string_view text,
                                                      const Net::SessionCredential& secret,
                                                      SessionRecord& record);

} // namespace Luminumbra::world
