#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "LockstepSession.h"
#include "ReplicationProtocol.h"

namespace Luminumbra::Net {

// Local 30 Hz handshake time, independent of simulation progress: 150 ticks is
// nominally five seconds, separate from the runtime TCP steady-clock deadline.
inline constexpr std::uint64_t kAdmissionTimeoutTicks = 150;
// A host opens its port before its world is ready, so its first answer can take this long.
inline constexpr std::uint64_t kHostLoadingTimeoutTicks = 1800;
inline constexpr std::size_t kAdmissionDrainLimit = 32;

enum class ReplicationAdmissionRole {
    Host,
    Joiner
};
enum class ReplicationAdmissionPhase {
    Idle,
    AwaitHello,
    SendHello,
    SendingAck,
    AwaitAck,
    Admitted,
    Failed,
    // Body negotiation phases (EnableBody only). They sit between the legacy Hello
    // exchange and Admitted, so nothing is admitted before the positive body reply.
    SendBodyHello,   // joiner: send the BodyHello
    AwaitBodyReply,  // joiner: wait for the reliable reply
    AwaitBodyHello,  // host: wait for the BodyHello
    SendingBodyReply // host: send the reply, then admit
};
enum class ReplicationAdmissionAction {
    Discard,
    SendHello,
    SendAck,
    Forward,
    SendBodyHello,
    SendBodyReply
};

// Pure policy: callers supply monotonic local handshake ticks and perform actions.
class ReplicationAdmissionState {
public:
    ReplicationAdmissionState(ReplicationAdmissionRole role,
                              HelloMsg local,
                              std::uint32_t peer_client_id);
    ReplicationAdmissionAction Begin(std::uint64_t now);
    ReplicationAdmissionAction OnFrame(const std::vector<std::uint8_t>& frame,
                                       FrameDelivery delivery);
    void OnHelloSendResult(bool sent, std::uint64_t now);
    void OnAckSendResult(bool sent);
    void OnBodyHelloSendResult(bool sent);
    void OnBodyReplySendResult(bool sent);
    void CheckDeadline(std::uint64_t now);
    // Joiner only: the whole exchange may last kHostLoadingTimeoutTicks.
    void AllowHostLoading();
    void Fail(const std::string& reason);

    [[nodiscard]] bool admitted() const {
        return m_phase == ReplicationAdmissionPhase::Admitted;
    }
    [[nodiscard]] bool failed() const {
        return m_phase == ReplicationAdmissionPhase::Failed;
    }
    [[nodiscard]] ReplicationAdmissionPhase phase() const {
        return m_phase;
    }
    [[nodiscard]] const std::string& reason() const {
        return m_reason;
    }
    [[nodiscard]] std::vector<std::uint8_t> hello_frame() const {
        return EncodeHello(m_local);
    }

    // Opt in to the body protocol. Call before Begin. The legacy handshake is then
    // followed by a reliable BodyHello and a positive BodyHelloReply; the state is
    // admitted only after that reply, and a mismatch fails before any spawn. Without
    // this call the state machine is byte-identical to the version 1 behavior. An
    // identity that cannot be encoded fails the state at once (no silent downgrade).
    void EnableBody(const BodyWireIdentity& identity);
    [[nodiscard]] bool body_enabled() const {
        return m_body;
    }
    // True once the positive reply has been exchanged (implies admitted()).
    [[nodiscard]] bool body_ready() const {
        return m_body && admitted();
    }
    // The negotiated command lead; meaningful once body_ready().
    [[nodiscard]] std::uint8_t body_command_lead() const {
        return m_body_lead;
    }
    [[nodiscard]] const BodyWireIdentity& body_identity() const {
        return m_body_local;
    }
    [[nodiscard]] std::vector<std::uint8_t> body_hello_frame() const {
        return EncodeBodyHello(m_body_local);
    }
    [[nodiscard]] const std::vector<std::uint8_t>& body_reply_frame() const {
        return m_body_reply;
    }

private:
    ReplicationAdmissionAction OnBodyFrame(const std::vector<std::uint8_t>& frame,
                                           FrameDelivery delivery);
    ReplicationAdmissionAction OnBodyHello(const std::vector<std::uint8_t>& frame);
    ReplicationAdmissionAction OnBodyHelloReply(const std::vector<std::uint8_t>& frame);
    ReplicationAdmissionRole m_role;
    HelloMsg m_local;
    bool m_body = false;
    BodyWireIdentity m_body_local;
    std::vector<std::uint8_t> m_body_reply;
    std::uint8_t m_body_lead = 0;
    std::uint32_t m_peer_client_id;
    ReplicationAdmissionPhase m_phase = ReplicationAdmissionPhase::Idle;
    std::uint64_t m_limit = kAdmissionTimeoutTicks;
    std::uint64_t m_started = 0;
    std::string m_reason;
};

// Non-owning: the underlying connection must outlive this adapter, and this
// adapter must outlive endpoints registered with it. Control never reaches replication.
class AdmittedReplicationTransport final : public ILockstepTransport {
public:
    AdmittedReplicationTransport(ILockstepTransport& transport,
                                 ReplicationAdmissionRole role,
                                 HelloMsg local,
                                 std::uint32_t peer_client_id);
    // Opt in to body negotiation before Begin (see ReplicationAdmissionState::EnableBody).
    // Body-tagged frames can then be sent and received only after the positive reply;
    // without it, body tags are refused in both directions.
    void EnableBody(const BodyWireIdentity& identity) {
        m_state.EnableBody(identity);
    }
    void Begin(std::uint64_t now);
    // Call before Begin when the host may still be loading its world.
    void AllowHostLoading() {
        m_state.AllowHostLoading();
    }
    void PumpAdmission(std::uint64_t now);
    [[nodiscard]] const ReplicationAdmissionState& admission() const {
        return m_state;
    }

    bool SendFrame(const std::vector<std::uint8_t>& frame,
                   FrameDelivery delivery = FrameDelivery::Reliable) override;
    [[nodiscard]] std::size_t MaxFramePayloadBytes() const override {
        return m_transport.MaxFramePayloadBytes();
    }
    [[nodiscard]] std::size_t MaxReceiveFramePayloadBytes() const override {
        return m_transport.MaxReceiveFramePayloadBytes();
    }
    bool TryReceiveFrame(std::vector<std::uint8_t>& out) override;
    bool TryReceiveFrameWithDelivery(std::vector<std::uint8_t>& out,
                                     FrameDelivery& delivery) override;
    FrameReceiveResult TryReceiveFrameWithDeliveryBounded(std::vector<std::uint8_t>& out,
                                                          FrameDelivery& delivery,
                                                          FrameReceiveBudget& budget) override;
    [[nodiscard]] bool IsPeerConnected() const override;
    void Close() override;
    [[nodiscard]] bool IsPublicPlaintext() const override {
        return m_transport.IsPublicPlaintext();
    }
    void LimitReceiveFrames(std::size_t payload_bytes) override {
        m_transport.LimitReceiveFrames(payload_bytes);
    }
    [[nodiscard]] std::string PeerAddress() const override {
        return m_transport.PeerAddress();
    }
    void CloseWithReason(const std::string& reason) override;

private:
    void Apply(ReplicationAdmissionAction action);
    void CloseIfFailed();
    ILockstepTransport& m_transport;
    ReplicationAdmissionState m_state;
    std::uint64_t m_now = 0;
    bool m_failure_closed = false;
};

} // namespace Luminumbra::Net
