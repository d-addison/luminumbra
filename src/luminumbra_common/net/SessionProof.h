#pragma once

// Proves that both ends of a returning player's connection know its credential, without
// sending it. Fresh nonces from both ends make a recorded proof useless, and the binding of the
// encrypted link makes one useless that somebody in between passes on.
// A player that only kept its own key signs instead: the host then needs no shared secret.

#include "SessionJoinProtocol.h"

#include <array>
#include <cstdint>
#include <optional>
#include <span>

namespace Luminumbra::Net {

[[nodiscard]] SessionProof HmacSha256(std::span<const std::uint8_t> key,
                                      std::span<const std::uint8_t> message);

// Where a proof or a signature holds, and nowhere else.
struct SessionProofContext {
    // SessionLink::binding().
    SessionBinding link{};
    // The host's nonce from the Challenge.
    SessionNonce nonce{};
    // The world that both sides believe they share. Its version is that of the protocol.
    SessionWorldInfo world = {};
};

// Player and Host proofs differ, so neither can be sent back as the other.
enum class SessionProofSide : std::uint8_t {
    Player = 1,
    Host = 2,
};
// Covers the whole request, so nobody can change it on the way.
[[nodiscard]] SessionProof ProveSession(const SessionCredential& credential,
                                        SessionProofSide side,
                                        const SessionJoinRequest& request,
                                        const SessionProofContext& context);
// The public half of the key pair that a secret makes.
[[nodiscard]] SessionIdentity PublicIdentity(const SessionCredential& secret);
[[nodiscard]] SessionSignature SignSession(const SessionCredential& secret,
                                           const SessionJoinRequest& request,
                                           const SessionProofContext& context);
// True when the owner of request.identity signed this request for this connection.
[[nodiscard]] bool CheckSessionSignature(const SessionSignature& signature,
                                         const SessionJoinRequest& request,
                                         const SessionProofContext& context);
// Takes the same time wherever the first difference is.
[[nodiscard]] bool SameProof(const SessionProof& a, const SessionProof& b);
// A new credential, nonce or ticket, from the random source of the system. Empty when that fails,
// which a running host must survive.
[[nodiscard]] std::optional<std::array<std::uint8_t, 32>> TryMakeSessionSecret();
// The same, for a place that cannot go on without one. Throws std::runtime_error.
[[nodiscard]] std::array<std::uint8_t, 32> MakeSessionSecret();
namespace Detail {
// For tests. Null goes back to the system. Fills every byte or returns false.
using RandomSource = bool (*)(std::span<std::uint8_t> bytes);
void SetSessionRandomForTests(RandomSource source);
} // namespace Detail
// Overwrites a secret that is no longer needed, also where the compiler sees no later use.
void WipeSecret(std::span<std::uint8_t> secret);
// Does so on every way out of a scope.
class SecretWiper {
public:
    explicit SecretWiper(SessionCredential& secret)
        : m_secret(&secret) {}
    explicit SecretWiper(std::optional<SessionCredential>& secret)
        : m_optional(&secret) {}
    ~SecretWiper() {
        if (m_optional && *m_optional)
            WipeSecret(**m_optional);
        if (m_secret)
            WipeSecret(*m_secret);
    }
    SecretWiper(const SecretWiper&) = delete;
    SecretWiper& operator=(const SecretWiper&) = delete;

private:
    SessionCredential* m_secret = nullptr;
    std::optional<SessionCredential>* m_optional = nullptr;
};

} // namespace Luminumbra::Net
