#pragma once

// Asks a host which world it runs, for a player that has only its address.

#include "SessionJoinProtocol.h"

#include <chrono>
#include <cstdint>
#include <stop_token>
#include <string>

namespace Luminumbra::Net {

enum class WorldQueryState {
    Answered,
    // Nothing accepts connections there.
    Unreachable,
    // Something does, but it does not speak this protocol.
    NotAHost,
    Refused,
    Stopped
};

struct WorldQueryResult {
    WorldQueryState state = WorldQueryState::Unreachable;
    // Only with Answered. It has this game's kSessionJoinVersion.
    SessionWorldInfo world = {};
    // Only with Refused.
    SessionJoinRefusal refusal = SessionJoinRefusal::None;
};

// Blocks for at most `patience`, once to connect and once for the answer. Run it on a worker.
// A stop takes effect within about half a second.
[[nodiscard]] WorldQueryResult QuerySessionWorld(const std::string& address,
                                                 std::uint16_t port,
                                                 std::chrono::milliseconds patience,
                                                 const std::stop_token& stop);

} // namespace Luminumbra::Net
