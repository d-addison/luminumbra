#pragma once

// The messages with which the two peers of one LockstepSession take it up again over a new
// link, after the old one closed. Both sides send a request, then a proof that they know the
// key of the session. The key is made from one ticket of each side, sent once at the start.
// Later links never carry it.

#include "LockstepSession.h"
#include "SessionProof.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace Luminumbra::Net {

inline constexpr std::uint16_t kLockstepResumeVersion = 1;
// No message below is larger. A link that takes less cannot carry them.
inline constexpr std::size_t kLockstepResumeFrameBytes = 128;

// Both worlds stand still from the loss of the link until both proofs are checked, so the
// ticks stay true.
struct LockstepResumeRequest {
    std::uint32_t client_id = 0;
    std::uint32_t epoch = 0;          // links used so far
    std::uint64_t agreed_tick = 0;    // the last tick that ran
    std::uint64_t confirmed_tick = 0; // the last tick whose hash from the other side matched
    SessionNonce nonce{};
};

[[nodiscard]] std::vector<std::uint8_t> EncodeLockstepTicket(const SessionCredential& ticket);
[[nodiscard]] bool DecodeLockstepTicket(const std::vector<std::uint8_t>& frame,
                                        SessionCredential& ticket);
[[nodiscard]] std::vector<std::uint8_t>
EncodeLockstepResumeRequest(const LockstepResumeRequest& request);
// Refuses another version, and a frame that is too short or too long.
[[nodiscard]] bool DecodeLockstepResumeRequest(const std::vector<std::uint8_t>& frame,
                                               LockstepResumeRequest& request);
[[nodiscard]] std::vector<std::uint8_t> EncodeLockstepResumeProof(const SessionProof& proof);
[[nodiscard]] bool DecodeLockstepResumeProof(const std::vector<std::uint8_t>& frame,
                                             SessionProof& proof);

// lower is the ticket of the peer with the lower client id.
[[nodiscard]] SessionCredential LockstepSessionKey(const SessionCredential& lower,
                                                   const SessionCredential& higher);
// Covers both requests, so neither can be changed, repeated or sent back.
[[nodiscard]] SessionProof ProveLockstepResume(const SessionCredential& key,
                                               const LockstepResumeRequest& prover,
                                               const LockstepResumeRequest& other);

} // namespace Luminumbra::Net
