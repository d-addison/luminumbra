#include "SessionLink.h"

#include <monocypher.h>

#include <algorithm>
#include <limits>
#include <string_view>
#include <utility>

namespace Luminumbra::Net {
namespace {
constexpr std::size_t kMac = 16;
constexpr std::size_t kNumberAt = 1;
constexpr std::size_t kMacAt = kNumberAt + sizeof(std::uint64_t);
constexpr auto kSealedTag = static_cast<std::uint8_t>(SessionJoinTag::Sealed);
static_assert(kSessionSealBytes == kMacAt + kMac);

std::array<std::uint8_t, 24> NonceOf(std::uint64_t number) {
    std::array<std::uint8_t, 24> nonce{};
    for (std::size_t i = 0; i < sizeof(number); ++i)
        nonce[i] = static_cast<std::uint8_t>(number >> (8 * i));
    return nonce;
}

// Frames that may cross before the link is sealed. None of them is about a player.
bool MayBePlain(std::span<const std::uint8_t> frame) {
    const auto tag = PeekSessionJoinTag(frame);
    return tag == SessionJoinTag::Ask || tag == SessionJoinTag::World ||
           tag == SessionJoinTag::Refuse;
}
} // namespace

std::optional<SessionCipher> SessionCipher::Make(SessionProofSide side,
                                                 SessionLinkKey& secret,
                                                 const SessionLinkKey& peer,
                                                 std::span<const std::uint8_t> hello,
                                                 std::span<const std::uint8_t> key,
                                                 bool ordered) {
    SessionLinkKey shared{};
    crypto_x25519(shared.data(), secret.data(), peer.data());
    WipeSecret(secret);
    unsigned any = 0;
    for (const auto byte : shared)
        any |= byte;
    if (any == 0)
        return std::nullopt;

    SessionCipher cipher;
    cipher.m_ordered = ordered;
    constexpr std::string_view kLabel = "luminumbra session link";
    std::vector<std::uint8_t> transcript(kLabel.begin(), kLabel.end());
    // Both have a fixed size, so no other pair gives the same bytes.
    transcript.insert(transcript.end(), hello.begin(), hello.end());
    transcript.insert(transcript.end(), key.begin(), key.end());
    crypto_blake2b(
        cipher.m_binding.data(), cipher.m_binding.size(), transcript.data(), transcript.size());

    // The first half is for what the player sends, the second for what the host sends.
    std::array<std::uint8_t, 64> keys{};
    crypto_blake2b_keyed(keys.data(),
                         keys.size(),
                         shared.data(),
                         shared.size(),
                         transcript.data(),
                         transcript.size());
    WipeSecret(shared);
    const bool player = side == SessionProofSide::Player;
    std::copy_n(keys.begin(), 32, (player ? cipher.m_send : cipher.m_receive).begin());
    std::copy_n(keys.begin() + 32, 32, (player ? cipher.m_receive : cipher.m_send).begin());
    WipeSecret(keys);
    return cipher;
}

SessionCipher::~SessionCipher() {
    WipeSecret(m_send);
    WipeSecret(m_receive);
}

bool SessionCipher::Seal(std::span<const std::uint8_t> frame, SessionFrame& sealed) {
    // A number that comes twice under one key would give both frames away.
    if (m_sent == std::numeric_limits<std::uint64_t>::max())
        return false;
    const auto nonce = NonceOf(m_sent++);
    sealed.resize(kSessionSealBytes + frame.size());
    sealed[0] = kSealedTag;
    std::copy_n(nonce.begin(), sizeof(std::uint64_t), sealed.begin() + kNumberAt);
    crypto_aead_lock(sealed.data() + kSessionSealBytes,
                     sealed.data() + kMacAt,
                     m_send.data(),
                     nonce.data(),
                     sealed.data(),
                     kMacAt,
                     frame.data(),
                     frame.size());
    return true;
}

bool SessionCipher::Open(std::span<const std::uint8_t> sealed, SessionFrame& frame) {
    if (sealed.size() < kSessionSealBytes || sealed.size() > kMaxFramePayloadBytes ||
        sealed[0] != kSealedTag)
        return false;
    std::uint64_t number = 0;
    for (std::size_t i = 0; i < sizeof(number); ++i)
        number |= std::uint64_t{sealed[kNumberAt + i]} << (8 * i);
    const bool late = number < m_next;
    if (number == std::numeric_limits<std::uint64_t>::max() ||
        (m_ordered ? number != m_next
                   : late && (m_next - number > kWindow || m_opened[number % kWindow])))
        return false;
    frame.resize(sealed.size() - kSessionSealBytes);
    if (crypto_aead_unlock(frame.data(),
                           sealed.data() + kMacAt,
                           m_receive.data(),
                           NonceOf(number).data(),
                           sealed.data(),
                           kMacAt,
                           sealed.data() + kSessionSealBytes,
                           frame.size()) != 0)
        return false;
    // Only now, so that a forged number cannot move the window.
    if (!late) {
        if (number - m_next >= kWindow)
            m_opened.reset();
        else
            for (auto skipped = m_next; skipped < number; ++skipped)
                m_opened.reset(skipped % kWindow);
        m_next = number + 1;
    }
    m_opened.set(number % kWindow);
    return true;
}

SessionLink::SessionLink(std::shared_ptr<ILockstepTransport> link, SessionProofSide side)
    : m_link(std::move(link))
    , m_side(side)
    , m_ordered(m_link->KeepsFrameOrder()) {}

SessionLink::~SessionLink() {
    WipeSecret(m_secret);
}

void SessionLink::Greet() {
    if (m_side != SessionProofSide::Player || m_cipher || m_closed)
        return;
    if (m_own.empty()) {
        const auto secret = TryMakeSessionSecret();
        if (!secret)
            return Close();
        m_secret = *secret;
        SessionHello hello;
        crypto_x25519_public_key(hello.key.data(), m_secret.data());
        m_own = EncodeSessionHello(hello);
    }
    (void)m_link->SendFrame(m_own);
}

bool SessionLink::Flush() {
    if (m_waiting.empty())
        return true;
    if (!m_link->SendFrame(m_waiting))
        return false;
    m_waiting.clear();
    return true;
}

bool SessionLink::SendFrame(const std::vector<std::uint8_t>& frame, FrameDelivery) {
    if (m_closed)
        return false;
    if (!m_cipher)
        return MayBePlain(frame) && m_link->SendFrame(frame);
    if (frame.size() > MaxFramePayloadBytes() || !Flush())
        return false;
    if (!m_cipher->Seal(frame, m_waiting)) {
        Close();
        return false;
    }
    return Flush() || m_link->IsPeerConnected();
}

std::size_t SessionLink::MaxFramePayloadBytes() const {
    const auto limit = std::min(kMaxFramePayloadBytes, m_link->MaxFramePayloadBytes());
    return limit - std::min(limit, kSessionSealBytes);
}

std::size_t SessionLink::MaxReceiveFramePayloadBytes() const {
    const auto limit = m_link->MaxReceiveFramePayloadBytes();
    return limit - std::min(limit, kSessionSealBytes);
}

SessionLink::Taken SessionLink::TakePlain(SessionFrame& out) {
    // The peer repeats its opening until it hears back, so copies can still be on their way.
    if (m_cipher) {
        const bool copy = m_received == m_peer && !(m_ordered && m_heard);
        if (copy && m_side == SessionProofSide::Host && !m_heard)
            (void)m_link->SendFrame(m_own);
        // Anybody on the way can put such a frame in. Without an order it is only dropped, like a
        // false sealed one.
        return copy || !m_ordered ? Taken::Nothing : Taken::Broken;
    }
    if (m_side == SessionProofSide::Host) {
        SessionHello hello;
        if (!DecodeSessionHello(m_received, hello) || hello.version != kSessionJoinVersion) {
            out = std::move(m_received);
            return Taken::Frame;
        }
        const auto secret = TryMakeSessionSecret();
        if (!secret)
            return Taken::Broken;
        m_secret = *secret;
        SessionLinkKey key{};
        crypto_x25519_public_key(key.data(), m_secret.data());
        m_own = EncodeSessionLinkKey(key);
        m_peer = std::move(m_received);
        m_cipher = SessionCipher::Make(m_side, m_secret, hello.key, m_peer, m_own, m_ordered);
        if (!m_cipher)
            return Taken::Broken;
        (void)m_link->SendFrame(m_own);
        return Taken::Nothing;
    }
    SessionLinkKey key{};
    if (!m_own.empty() && DecodeSessionLinkKey(m_received, key)) {
        m_peer = std::move(m_received);
        m_cipher = SessionCipher::Make(m_side, m_secret, key, m_own, m_peer, m_ordered);
        return m_cipher ? Taken::Nothing : Taken::Broken;
    }
    if (!MayBePlain(m_received))
        return Taken::Broken;
    out = std::move(m_received);
    return Taken::Frame;
}

SessionLink::Taken SessionLink::Take(SessionFrame& out) {
    if (m_received.size() > m_receive_limit)
        return Taken::Broken;
    if (m_received.empty() || m_received[0] != kSealedTag)
        return TakePlain(out);
    if (!m_cipher)
        return Taken::Broken;
    if (m_cipher->Open(m_received, out)) {
        m_heard = true;
        return Taken::Frame;
    }
    // Without an order, a late copy is no attack.
    return m_ordered ? Taken::Broken : Taken::Nothing;
}

FrameReceiveResult SessionLink::TryReceiveFrameWithDeliveryBounded(std::vector<std::uint8_t>& out,
                                                                   FrameDelivery& delivery,
                                                                   FrameReceiveBudget& budget) {
    if (m_closed)
        return FrameReceiveResult::Empty;
    (void)Flush();
    while (true) {
        const auto result =
            m_link->TryReceiveFrameWithDeliveryBounded(m_received, delivery, budget);
        if (result != FrameReceiveResult::Frame)
            return result;
        const auto taken = Take(out);
        if (taken == Taken::Frame)
            return FrameReceiveResult::Frame;
        if (taken == Taken::Broken) {
            Close();
            return FrameReceiveResult::Empty;
        }
    }
}

bool SessionLink::TryReceiveFrameWithDelivery(std::vector<std::uint8_t>& out,
                                              FrameDelivery& delivery) {
    FrameReceiveBudget budget;
    return TryReceiveFrameWithDeliveryBounded(out, delivery, budget) == FrameReceiveResult::Frame;
}

bool SessionLink::TryReceiveFrame(std::vector<std::uint8_t>& out) {
    FrameDelivery delivery{};
    return TryReceiveFrameWithDelivery(out, delivery);
}

void SessionLink::CloseWithReason(const std::string& reason) {
    m_closed = true;
    m_link->CloseWithReason(reason);
}

bool SessionLink::IsPeerConnected() const {
    return !m_closed && m_link->IsPeerConnected();
}

void SessionLink::Close() {
    m_closed = true;
    m_link->Close();
}

bool SessionLink::IsPublicPlaintext() const {
    return m_link->IsPublicPlaintext();
}

void SessionLink::LimitReceiveFrames(std::size_t payload_bytes) {
    m_receive_limit = payload_bytes;
    m_link->LimitReceiveFrames(payload_bytes);
}

std::string SessionLink::PeerAddress() const {
    return m_link->PeerAddress();
}

} // namespace Luminumbra::Net
