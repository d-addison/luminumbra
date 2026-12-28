#pragma once

// What a player of a joinable session sends for its body, and how every world admits it.
// The bytes come from other machines. Each world takes the same decision from the same
// bytes, and nothing that a player sends can fail a tick.

#include "../body/BodyIntent.h"
#include "../net/SessionJoinProtocol.h"
#include "../world/SessionAction.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace Luminumbra::world {

class GameSession;

// The first byte of every session input.
enum class SessionInputKind : std::uint8_t {
    Command = 2,
    Body = 3,
    Action = 4,  // one SessionAction, then a Body input or nothing
    Guarded = 5, // one SessionAction and its SessionGuard, then a Body input or nothing
};

// A bundle repeats recent commands, so that one lost input does not lose an edge.
inline constexpr std::size_t kMaxSessionIntents = 3;

// The newest commands that fit into one input, in tick order. Empty when even the newest
// one does not fit into `room` bytes, or when the ticks do not ascend.
[[nodiscard]] std::vector<std::uint8_t>
EncodeSessionIntents(std::span<const luminumbra::body::BodyIntentV1> commands,
                     std::size_t room = Net::kMaxSessionInputBytes);

// The input that carries an action and the body input next to it, which may be empty. Empty
// when both together are too long.
[[nodiscard]] std::vector<std::uint8_t> JoinSessionInput(const SessionAction& action,
                                                         std::span<const std::uint8_t> body);

// The same for a guarded action. Empty when the kind may not travel with this guard, or when
// all three together are too long.
[[nodiscard]] std::vector<std::uint8_t> JoinSessionInput(const SessionAction& action,
                                                         const SessionGuard& guard,
                                                         std::span<const std::uint8_t> body);

// The bytes that an action takes in an input, kind byte included, for budgeting the body that
// goes with it.
[[nodiscard]] std::size_t SessionActionInputBytes(bool guarded);

// What one input carries: its action, if the envelope holds a valid one, and the rest for the
// body. The envelope is skipped whether or not its action is valid, as before, so a refused
// action never turns its bytes into a body input.
struct SplitSessionInput {
    bool envelope = false;
    std::optional<SessionAction> action;
    std::optional<SessionGuard> guard; // set for guarded kinds, and for guarded transfers
    std::span<const std::uint8_t> body;
};
[[nodiscard]] SplitSessionInput SplitSessionActionInput(std::span<const std::uint8_t> bytes);

// All or nothing. False leaves `commands` empty.
[[nodiscard]] bool DecodeSessionIntents(std::span<const std::uint8_t> bytes,
                                        std::vector<luminumbra::body::BodyIntentV1>& commands);

struct SessionInputResult {
    std::size_t accepted = 0;
    std::size_t refused = 0;
    std::size_t repeated = 0; // seen before, which is normal
};

// Offers the commands to the ledger of `key` for `tick`, the tick that comes next.
//
// A player cannot see the tick its input will reach, so its newest command moves to `tick`
// when it arrives late. Older late commands only deliver edges whose window is still open.
// Their axes and look are lost. When nothing new arrives, the ledger holds the last axes for
// two ticks and then lets the body stand.
SessionInputResult AdmitSessionInput(GameSession& session,
                                     const luminumbra::body::BodyKey& key,
                                     std::uint64_t tick,
                                     std::span<const std::uint8_t> bytes);

} // namespace Luminumbra::world
