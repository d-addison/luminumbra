#pragma once

// Encrypts one session connection, so that nobody on the way can read or change it.
//
// The player opens with a Hello and the host answers with a Key. Each carries an X25519 key made
// for this connection alone. From then on every frame is sealed; there is no way back to plain
// frames. Only the question for the world, its answer and a refusal can go before that.
//
// It does not prove who the host is. Somebody in between can still open one connection to each
// side, so whatever proves a player must cover binding(), which differs on those two connections.

#include "LockstepSession.h"
#include "SessionJoinProtocol.h"
#include "SessionProof.h"

#include <array>
#include <bitset>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace Luminumbra::Net {

inline constexpr std::size_t kSessionSealBytes = 1 + sizeof(std::uint64_t) + 16;

// The keys of one connection. A frame carries its number, which is also the nonce of its key and
// so never repeats.
class SessionCipher {
public:
    // Empty when the peer sent a key that gives everybody the same secret. Wipes secret.
    // hello and key are the two frames as they crossed the link.
    [[nodiscard]] static std::optional<SessionCipher> Make(SessionProofSide side,
                                                           SessionLinkKey& secret,
                                                           const SessionLinkKey& peer,
                                                           std::span<const std::uint8_t> hello,
                                                           std::span<const std::uint8_t> key,
                                                           bool ordered);
    ~SessionCipher();
    SessionCipher(const SessionCipher& other) = default;
    SessionCipher& operator=(const SessionCipher& other) = default;

    void Seal(std::span<const std::uint8_t> frame, SessionFrame& sealed);
    // False for a frame that was changed, cut short, or already opened. On an ordered link also
    // for one that is not the next.
    [[nodiscard]] bool Open(std::span<const std::uint8_t> sealed, SessionFrame& frame);
    // The same at both ends of this connection and nowhere else. Not a secret.
    [[nodiscard]] const SessionBinding& binding() const {
        return m_binding;
    }

private:
    SessionCipher() = default;
    // How late a frame may come on a link without an order.
    static constexpr std::uint64_t kWindow = 1024;

    SessionLinkKey m_send{};
    SessionLinkKey m_receive{};
    SessionBinding m_binding{};
    std::uint64_t m_sent = 0;
    // One past the highest number opened.
    std::uint64_t m_next = 0;
    std::bitset<kWindow> m_opened;
    bool m_ordered = true;
};

class SessionLink final : public ILockstepTransport {
public:
    SessionLink(std::shared_ptr<ILockstepTransport> link, SessionProofSide side);
    ~SessionLink() override;
    SessionLink(const SessionLink&) = delete;
    SessionLink& operator=(const SessionLink&) = delete;

    // The player's first frame. Repeat it until sealed().
    void Greet();
    [[nodiscard]] bool sealed() const {
        return m_cipher.has_value();
    }
    // Zero until sealed().
    [[nodiscard]] SessionBinding binding() const {
        return m_cipher ? m_cipher->binding() : SessionBinding{};
    }

    // Always reliable. False for anything but Ask, World and Refuse while the link is not sealed.
    bool SendFrame(const std::vector<std::uint8_t>& frame,
                   FrameDelivery delivery = FrameDelivery::Reliable) override;
    [[nodiscard]] std::size_t MaxFramePayloadBytes() const override;
    [[nodiscard]] std::size_t MaxReceiveFramePayloadBytes() const override;
    // Before the link is sealed, a host sees frames that are no Hello of this version, and a
    // player sees a refusal. A frame that breaks the rules closes the link.
    bool TryReceiveFrame(std::vector<std::uint8_t>& out) override;
    bool TryReceiveFrameWithDelivery(std::vector<std::uint8_t>& out,
                                     FrameDelivery& delivery) override;
    FrameReceiveResult TryReceiveFrameWithDeliveryBounded(std::vector<std::uint8_t>& out,
                                                          FrameDelivery& delivery,
                                                          FrameReceiveBudget& budget) override;
    void CloseWithReason(const std::string& reason) override;
    [[nodiscard]] bool IsPeerConnected() const override;
    void Close() override;
    // Of the link below. Encryption alone does not show who the host is.
    [[nodiscard]] bool IsPublicPlaintext() const override;

private:
    enum class Taken {
        Frame,
        Nothing,
        Broken,
    };
    [[nodiscard]] Taken Take(SessionFrame& out);
    [[nodiscard]] Taken TakePlain(SessionFrame& out);
    // Sends what the link below had no room for.
    bool Flush();

    std::shared_ptr<ILockstepTransport> m_link;
    SessionProofSide m_side;
    bool m_ordered;
    bool m_closed = false;
    // The peer has sealed a frame, so it needs no more help to start.
    bool m_heard = false;
    SessionLinkKey m_secret{};
    // What each side opened with.
    SessionFrame m_own;
    SessionFrame m_peer;
    std::optional<SessionCipher> m_cipher;
    // A sealed frame keeps its number, so a refused one is sent again and never sealed again.
    SessionFrame m_waiting;
    SessionFrame m_received;
};

} // namespace Luminumbra::Net
