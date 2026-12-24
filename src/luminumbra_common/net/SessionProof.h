#pragma once

// Proves that both ends of a returning player's connection know its credential, without
// sending it. Fresh nonces from both ends make a recorded proof useless.
// A player that only kept its own key signs instead: the host then needs no shared secret.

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
// The public half of the key pair that a secret makes.
[[nodiscard]] SessionIdentity PublicIdentity(const SessionCredential& secret);
[[nodiscard]] SessionSignature SignSession(const SessionCredential& secret,
                                           const SessionJoinRequest& request,
                                           const SessionNonce& host_nonce);
// True when the owner of request.identity signed this request for this connection.
[[nodiscard]] bool CheckSessionSignature(const SessionSignature& signature,
                                         const SessionJoinRequest& request,
                                         const SessionNonce& host_nonce);
// Takes the same time wherever the first difference is.
[[nodiscard]] bool SameProof(const SessionProof& a, const SessionProof& b);
// A new credential, nonce or ticket.
[[nodiscard]] std::array<std::uint8_t, 32> MakeSessionSecret();

} // namespace Luminumbra::Net
