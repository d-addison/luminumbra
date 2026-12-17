#include "ReplicationAdmission.h"
#include "ai/DistantPolicy.h"

#include <algorithm>
#include <iterator>
#include <utility>

#include "ReplicationProtocol.h"

namespace Luminumbra::Net {

namespace {
// Ordered streams have no channel metadata. After validating a negotiated
// body frame, recover its logical channel from the tag. Transports with
// independent channels retain the received delivery class for validation.
void RestoreStreamDelivery(const ILockstepTransport& source,
                           const std::vector<std::uint8_t>& frame,
                           FrameDelivery& delivery) {
    const auto tag = static_cast<ReplMessageType>(frame.front());
    if (IsBodyReplMessageType(tag) && !BodyTagIsReliable(tag) &&
        (dynamic_cast<const TcpTransport*>(&source) ||
         dynamic_cast<const LoopbackTransport*>(&source)))
        delivery = FrameDelivery::Unreliable;
}

bool DecodeAdmissionHello(const std::vector<std::uint8_t>& frame, HelloMsg& hello) {
    return DecodeHello(frame, hello) && EncodeHello(hello) == frame;
}

bool PayloadLength(const std::vector<std::uint8_t>& frame, std::uint32_t& length) {
    if (frame.size() < 5)
        return false;
    length = 0;
    for (unsigned i = 0; i < 4; ++i)
        length |= static_cast<std::uint32_t>(frame[1 + i]) << (8 * i);
    return frame.size() - 5 == length;
}
} // namespace

ReplicationAdmissionState::ReplicationAdmissionState(ReplicationAdmissionRole role,
                                                     HelloMsg local,
                                                     std::uint32_t peer_client_id)
    : m_role(role)
    , m_local(std::move(local))
    , m_peer_client_id(peer_client_id) {
    if (m_role == ReplicationAdmissionRole::Host)
        m_local.client_id = 0;
}

ReplicationAdmissionAction ReplicationAdmissionState::Begin(std::uint64_t now) {
    if (m_phase != ReplicationAdmissionPhase::Idle)
        return ReplicationAdmissionAction::Discard;
    m_started = now;
    m_phase = m_role == ReplicationAdmissionRole::Host ? ReplicationAdmissionPhase::AwaitHello
                                                       : ReplicationAdmissionPhase::SendHello;
    return m_role == ReplicationAdmissionRole::Host ? ReplicationAdmissionAction::Discard
                                                    : ReplicationAdmissionAction::SendHello;
}

void ReplicationAdmissionState::EnableBody(const BodyWireIdentity& identity) {
    if (m_phase != ReplicationAdmissionPhase::Idle)
        return;
    const auto problem = BodyIdentityProblem(identity);
    if (!problem.empty()) {
        // Never fall back to the legacy handshake once body negotiation was requested.
        Fail("invalid local body identity: " + problem);
        return;
    }
    m_body = true;
    m_body_local = identity;
}

void ReplicationAdmissionState::Fail(const std::string& reason) {
    if (failed())
        return;
    m_reason = reason;
    m_phase = ReplicationAdmissionPhase::Failed;
}

void ReplicationAdmissionState::OnHelloSendResult(bool sent, std::uint64_t now) {
    if (m_phase != ReplicationAdmissionPhase::SendHello)
        return;
    if (!sent) {
        Fail("admission Hello send failed");
        return;
    }
    m_started = now;
    m_phase = ReplicationAdmissionPhase::AwaitAck;
}

void ReplicationAdmissionState::OnAckSendResult(bool sent) {
    if (m_phase != ReplicationAdmissionPhase::SendingAck && !admitted())
        return;
    if (!sent)
        Fail("admission ack send failed");
    else if (m_phase == ReplicationAdmissionPhase::SendingAck)
        m_phase = m_body ? ReplicationAdmissionPhase::AwaitBodyHello
                         : ReplicationAdmissionPhase::Admitted;
}

void ReplicationAdmissionState::OnBodyHelloSendResult(bool sent) {
    if (m_phase != ReplicationAdmissionPhase::SendBodyHello)
        return;
    if (!sent)
        Fail("body Hello send failed");
    else
        m_phase = ReplicationAdmissionPhase::AwaitBodyReply;
}

void ReplicationAdmissionState::OnBodyReplySendResult(bool sent) {
    if (m_phase != ReplicationAdmissionPhase::SendingBodyReply)
        return;
    if (!sent)
        Fail("body reply send failed");
    else
        m_phase = ReplicationAdmissionPhase::Admitted;
}

void ReplicationAdmissionState::CheckDeadline(std::uint64_t now) {
    if ((m_phase == ReplicationAdmissionPhase::AwaitBodyHello ||
         m_phase == ReplicationAdmissionPhase::AwaitBodyReply) &&
        now >= m_started && now - m_started >= kAdmissionTimeoutTicks) {
        Fail("body handshake timeout");
        return;
    }
    if ((m_phase == ReplicationAdmissionPhase::AwaitHello ||
         m_phase == ReplicationAdmissionPhase::AwaitAck ||
         m_phase == ReplicationAdmissionPhase::SendingAck) &&
        now >= m_started && now - m_started >= kAdmissionTimeoutTicks) {
        Fail(m_role == ReplicationAdmissionRole::Host ? "admission Hello timeout"
                                                      : "admission ack timeout");
    }
}

ReplicationAdmissionAction
ReplicationAdmissionState::OnFrame(const std::vector<std::uint8_t>& frame, FrameDelivery delivery) {
    if (failed() || m_phase == ReplicationAdmissionPhase::Idle ||
        m_phase == ReplicationAdmissionPhase::SendHello ||
        m_phase == ReplicationAdmissionPhase::SendBodyHello ||
        m_phase == ReplicationAdmissionPhase::SendingBodyReply)
        return ReplicationAdmissionAction::Discard;
    std::uint32_t length = 0;
    if (!PayloadLength(frame, length)) {
        Fail("malformed admission frame length");
        return ReplicationAdmissionAction::Discard;
    }
    // Body tags are fresh: they are routed by tag alone, never by the legacy length rule.
    // A session that did not negotiate the body protocol never surfaces them.
    if (frame[0] >= kFirstBodyTag && frame[0] <= kLastBodyTag) {
        return m_body ? OnBodyFrame(frame, delivery) : ReplicationAdmissionAction::Discard;
    }
    if (frame[0] != static_cast<std::uint8_t>(MessageType::Hello))
        return admitted() ? ReplicationAdmissionAction::Forward
                          : ReplicationAdmissionAction::Discard;

    // Length wins over magic: a command tick may itself begin with LSTP1.
    if (length == kUsercmdPayloadBytes) {
        UsercmdMsg command;
        if (!DecodeUsercmd(frame, command)) {
            Fail("malformed user command");
            return ReplicationAdmissionAction::Discard;
        }
        if (m_body && admitted()) {
            Fail("legacy user command on a body session");
            return ReplicationAdmissionAction::Discard;
        }
        return admitted() ? ReplicationAdmissionAction::Forward
                          : ReplicationAdmissionAction::Discard;
    }
    if (delivery != FrameDelivery::Reliable) {
        Fail("unreliable admission Hello");
        return ReplicationAdmissionAction::Discard;
    }
    if (length < sizeof(kLockstepMagic) ||
        !std::equal(std::begin(kLockstepMagic), std::end(kLockstepMagic), frame.begin() + 5)) {
        Fail("malformed admission Hello");
        return ReplicationAdmissionAction::Discard;
    }
    // Inspect version before the shared decoder rejects unsupported versions,
    // so admission retains its specific protocol mismatch diagnostic.
    if (length >= 7 &&
        (frame[10] != static_cast<std::uint8_t>(kLockstepProtocolVersion) || frame[11] != 0)) {
        Fail("protocol version mismatch");
        return ReplicationAdmissionAction::Discard;
    }
    HelloMsg peer;
    if (!DecodeAdmissionHello(frame, peer)) {
        Fail("malformed admission Hello");
        return ReplicationAdmissionAction::Discard;
    }
    if (peer.client_id != m_peer_client_id) {
        Fail("admission client id mismatch");
    } else if (m_local.protocol_version != kLockstepProtocolVersion ||
               peer.protocol_version != m_local.protocol_version) {
        Fail("protocol version mismatch");
    } else if (m_local.system_config_identity.empty() || peer.system_config_identity.empty() ||
               peer.system_config_identity != m_local.system_config_identity) {
        Fail("SystemConfig identity mismatch");
    } else if (m_local.preset_content_hash.empty() || peer.preset_content_hash.empty() ||
               peer.preset_content_hash != m_local.preset_content_hash) {
        Fail(
            luminumbra::ai::ContentMismatch(m_local.preset_content_hash, peer.preset_content_hash));
    } else if (!HelloMatches(m_local, peer)) {
        Fail("admission seed, preset or tick rate mismatch");
    }
    if (failed())
        return ReplicationAdmissionAction::Discard;
    if (m_role == ReplicationAdmissionRole::Host) {
        if (!admitted())
            m_phase = ReplicationAdmissionPhase::SendingAck;
        return ReplicationAdmissionAction::SendAck;
    }
    if (m_body) {
        // The body reply, not the legacy acknowledgement, admits a body joiner.
        if (m_phase != ReplicationAdmissionPhase::AwaitAck)
            return ReplicationAdmissionAction::Discard;
        m_phase = ReplicationAdmissionPhase::SendBodyHello;
        return ReplicationAdmissionAction::SendBodyHello;
    }
    m_phase = ReplicationAdmissionPhase::Admitted;
    return ReplicationAdmissionAction::Discard;
}

ReplicationAdmissionAction
ReplicationAdmissionState::OnBodyFrame(const std::vector<std::uint8_t>& frame,
                                       FrameDelivery delivery) {
    const auto type = static_cast<ReplMessageType>(frame[0]);
    if (!IsBodyHandshakeType(type)) {
        // Command, state, control, result and snapshot traffic exists only after the
        // positive reply; before it the peer broke the contract.
        if (!admitted()) {
            Fail("body traffic before the body handshake completed");
            return ReplicationAdmissionAction::Discard;
        }
        return ReplicationAdmissionAction::Forward;
    }
    if (delivery != FrameDelivery::Reliable) {
        Fail("unreliable body handshake");
        return ReplicationAdmissionAction::Discard;
    }
    if (type == ReplMessageType::BodyHello &&
        m_phase == ReplicationAdmissionPhase::AwaitBodyHello) {
        return OnBodyHello(frame);
    }
    if (type == ReplMessageType::BodyHelloReply &&
        m_phase == ReplicationAdmissionPhase::AwaitBodyReply) {
        return OnBodyHelloReply(frame);
    }
    Fail("unexpected body handshake frame");
    return ReplicationAdmissionAction::Discard;
}

ReplicationAdmissionAction
ReplicationAdmissionState::OnBodyHello(const std::vector<std::uint8_t>& frame) {
    std::uint16_t version = 0;
    if (!PeekBodyWireVersion(frame, version)) {
        Fail(BodyRejectText(BodyRejectReason::Malformed));
        return ReplicationAdmissionAction::Discard;
    }
    BodyWireIdentity peer;
    BodyRejectReason reason = BodyRejectReason::Version;
    if (version == kBodyWireVersion) {
        if (!DecodeBodyHello(frame, peer)) {
            Fail(BodyRejectText(BodyRejectReason::Malformed));
            return ReplicationAdmissionAction::Discard;
        }
        reason = BodyIdentityMismatch(m_body_local, peer);
    }
    BodyHelloReplyMsg reply;
    reply.host = m_body_local;
    reply.accepted = reason == BodyRejectReason::None;
    reply.reason = reason;
    reply.command_lead_ticks = reply.accepted ? NegotiatedBodyLead(m_body_local, peer) : 0;
    m_body_reply = EncodeBodyHelloReply(reply);
    if (!reply.accepted) {
        // The reply is still sent so the joiner learns why; the connection then closes.
        Fail(std::string("body handshake rejected: ") + BodyRejectText(reason));
        return ReplicationAdmissionAction::SendBodyReply;
    }
    m_body_lead = reply.command_lead_ticks;
    m_phase = ReplicationAdmissionPhase::SendingBodyReply;
    return ReplicationAdmissionAction::SendBodyReply;
}

ReplicationAdmissionAction
ReplicationAdmissionState::OnBodyHelloReply(const std::vector<std::uint8_t>& frame) {
    BodyHelloReplyMsg reply;
    if (!DecodeBodyHelloReply(frame, reply)) {
        // A host on another body version cannot be decoded, but its refusal is readable.
        std::uint16_t version = 0;
        if (PeekBodyWireVersion(frame, version) && version != kBodyWireVersion) {
            Fail(std::string("body handshake rejected: ") +
                 BodyRejectText(BodyRejectReason::Version));
        } else {
            Fail(BodyRejectText(BodyRejectReason::Malformed));
        }
        return ReplicationAdmissionAction::Discard;
    }
    if (!reply.accepted) {
        Fail(std::string("body handshake rejected: ") + BodyRejectText(reply.reason));
        return ReplicationAdmissionAction::Discard;
    }
    // A positive reply must echo identical pins; a host that accepted a different set
    // is refused here rather than trusted.
    const auto mismatch = BodyIdentityMismatch(m_body_local, reply.host);
    if (mismatch != BodyRejectReason::None) {
        Fail(std::string("body handshake reply mismatch: ") + BodyRejectText(mismatch));
        return ReplicationAdmissionAction::Discard;
    }
    if (reply.command_lead_ticks != NegotiatedBodyLead(m_body_local, reply.host)) {
        Fail(BodyRejectText(BodyRejectReason::Lead));
        return ReplicationAdmissionAction::Discard;
    }
    m_body_lead = reply.command_lead_ticks;
    m_phase = ReplicationAdmissionPhase::Admitted;
    return ReplicationAdmissionAction::Discard;
}

AdmittedReplicationTransport::AdmittedReplicationTransport(ILockstepTransport& transport,
                                                           ReplicationAdmissionRole role,
                                                           HelloMsg local,
                                                           std::uint32_t peer_client_id)
    : m_transport(transport)
    , m_state(role, std::move(local), peer_client_id) {}

void AdmittedReplicationTransport::CloseIfFailed() {
    if (m_state.failed() && !m_failure_closed) {
        m_failure_closed = true;
        m_transport.CloseWithReason(m_state.reason());
    }
}

void AdmittedReplicationTransport::Apply(ReplicationAdmissionAction action) {
    if (action == ReplicationAdmissionAction::SendHello) {
        m_state.OnHelloSendResult(
            m_transport.SendFrame(m_state.hello_frame(), FrameDelivery::Reliable), m_now);
    } else if (action == ReplicationAdmissionAction::SendAck) {
        m_state.OnAckSendResult(
            m_transport.SendFrame(m_state.hello_frame(), FrameDelivery::Reliable));
    } else if (action == ReplicationAdmissionAction::SendBodyHello) {
        m_state.OnBodyHelloSendResult(
            m_transport.SendFrame(m_state.body_hello_frame(), FrameDelivery::Reliable));
    } else if (action == ReplicationAdmissionAction::SendBodyReply) {
        m_state.OnBodyReplySendResult(
            m_transport.SendFrame(m_state.body_reply_frame(), FrameDelivery::Reliable));
    }
    CloseIfFailed();
}

void AdmittedReplicationTransport::Begin(std::uint64_t now,
                                         const std::vector<std::uint8_t>& first) {
    m_now = now;
    if (!m_transport.IsPeerConnected())
        m_state.Fail("admission disconnected");
    Apply(m_state.Begin(now));
    if (!first.empty() && !m_state.failed())
        Apply(m_state.OnFrame(first, FrameDelivery::Reliable));
}

void AdmittedReplicationTransport::PumpAdmission(std::uint64_t now) {
    m_now = now;
    if (!m_transport.IsPeerConnected())
        m_state.Fail("admission disconnected");
    m_state.CheckDeadline(now);
    CloseIfFailed();
    if (m_state.admitted() || m_state.failed())
        return;
    for (std::size_t i = 0; i < kAdmissionDrainLimit; ++i) {
        std::vector<std::uint8_t> frame;
        FrameDelivery delivery = FrameDelivery::Reliable;
        if (!m_transport.TryReceiveFrameWithDelivery(frame, delivery))
            break;
        Apply(m_state.OnFrame(frame, delivery));
        // Leave subsequent frames in the transport for the replication endpoint.
        if (m_state.admitted() || m_state.failed())
            break;
    }
    m_state.CheckDeadline(now);
    CloseIfFailed();
}

bool AdmittedReplicationTransport::SendFrame(const std::vector<std::uint8_t>& frame,
                                             FrameDelivery delivery) {
    if (!m_transport.IsPeerConnected()) {
        CloseWithReason("admission disconnected");
        return false;
    }
    if (!m_state.admitted())
        return false;
    // Only admission owns Hello sends, including retransmitted acknowledgements.
    if (!frame.empty() && frame[0] == static_cast<std::uint8_t>(MessageType::Hello) &&
        frame.size() != 5 + kUsercmdPayloadBytes)
        return false;
    if (!frame.empty()) {
        const auto type = static_cast<ReplMessageType>(frame[0]);
        if (IsBodyReplMessageType(type)) {
            // Body traffic needs the negotiated body protocol and its one delivery class;
            // admission owns the handshake tags.
            if (!m_state.body_ready() || IsBodyHandshakeType(type) ||
                (delivery == FrameDelivery::Reliable) != BodyTagIsReliable(type))
                return false;
        } else if (m_state.body_enabled() &&
                   frame[0] == static_cast<std::uint8_t>(MessageType::Hello) &&
                   frame.size() == 5 + kUsercmdPayloadBytes) {
            return false; // no legacy command on a body session
        }
    }
    return m_transport.SendFrame(frame, delivery);
}

bool AdmittedReplicationTransport::TryReceiveFrame(std::vector<std::uint8_t>& out) {
    FrameDelivery delivery = FrameDelivery::Reliable;
    return TryReceiveFrameWithDelivery(out, delivery);
}

bool AdmittedReplicationTransport::TryReceiveFrameWithDelivery(std::vector<std::uint8_t>& out,
                                                               FrameDelivery& delivery) {
    if (!m_transport.IsPeerConnected()) {
        CloseWithReason("admission disconnected");
        return false;
    }
    if (!m_state.admitted()) {
        PumpAdmission(m_now);
        return false;
    }
    for (std::size_t i = 0; i < kAdmissionDrainLimit; ++i) {
        if (!m_transport.TryReceiveFrameWithDelivery(out, delivery))
            return false;
        const auto action = m_state.OnFrame(out, delivery);
        Apply(action);
        if (m_state.failed())
            return false;
        if (action == ReplicationAdmissionAction::Forward) {
            RestoreStreamDelivery(m_transport, out, delivery);
            return true;
        }
    }
    return false;
}

FrameReceiveResult AdmittedReplicationTransport::TryReceiveFrameWithDeliveryBounded(
    std::vector<std::uint8_t>& out, FrameDelivery& delivery, FrameReceiveBudget& budget) {
    if (!m_transport.IsPeerConnected()) {
        CloseWithReason("admission disconnected");
        return FrameReceiveResult::Empty;
    }
    m_state.CheckDeadline(m_now);
    CloseIfFailed();
    if (m_state.failed())
        return FrameReceiveResult::Empty;
    // Unlike the compatibility receive seam, a control-only batch reports Yield.
    // Endpoint closure must not mistake the adapter's own work cap for an empty
    // source, and every consumed control frame charges the caller's byte budget.
    for (std::size_t i = 0; i < kAdmissionDrainLimit; ++i) {
        const auto result = m_transport.TryReceiveFrameWithDeliveryBounded(out, delivery, budget);
        if (result != FrameReceiveResult::Frame)
            return result;
        const auto action = m_state.OnFrame(out, delivery);
        Apply(action);
        if (m_state.failed())
            return FrameReceiveResult::Empty;
        if (action == ReplicationAdmissionAction::Forward) {
            RestoreStreamDelivery(m_transport, out, delivery);
            return FrameReceiveResult::Frame;
        }
    }
    return FrameReceiveResult::Yield;
}

bool AdmittedReplicationTransport::IsPeerConnected() const {
    return !m_state.failed() && m_transport.IsPeerConnected();
}

void AdmittedReplicationTransport::Close() {
    CloseWithReason("admission connection closed");
}

void AdmittedReplicationTransport::CloseWithReason(const std::string& reason) {
    m_state.Fail(reason);
    CloseIfFailed();
}

} // namespace Luminumbra::Net
