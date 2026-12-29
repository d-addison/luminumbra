#pragma once

// Proves that both ends of a returning player's connection know its credential, without
// sending it. Fresh nonces from both ends make a recorded proof useless.

#include "SessionJoinProtocol.h"

#include <array>
#include <cstdint>
#include <span>

namespace Luminumbra::Net {

[[nodiscard]] SessionProof HmacSha256(std::span<const std::uint8_t> key,
                                      std::span<const std::uint8_t> message);

// Player and Host proofs differ, so neither can be sent back as the other.
enum class SessionProofSide : std::uint8_t {
    Player = 1,
    Host = 2,
};
// Covers the whole request, so nobody can change it on the way.
[[nodiscard]] SessionProof ProveSession(const SessionCredential& credential,
                                        SessionProofSide side,
                                        const SessionJoinRequest& request,
                                        const SessionNonce& host_nonce);
// Takes the same time wherever the first difference is.
[[nodiscard]] bool SameProof(const SessionProof& a, const SessionProof& b);
// A new credential, nonce or ticket.
[[nodiscard]] std::array<std::uint8_t, 32> MakeSessionSecret();

} // namespace Luminumbra::Net
