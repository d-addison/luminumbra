#include "NetSocketsTransport.h"

#if defined(LUMINUMBRA_ENABLE_STEAM) || defined(LUMINUMBRA_ENABLE_GNS)

#include <algorithm>
#include <cstdio>
#include <vector>

#include "steam/isteamnetworkingsockets.h"
#include "steam/isteamnetworkingutils.h"

#include "../core/Log.h"

namespace Luminumbra::Net {

namespace {
// v1: single peer per transport. The global connection-status callback is
// process-wide, so it fans out to every live transport; each one claims the
// events for its own listen socket / connection.
std::vector<NetSocketsTransport*>& ActiveTransports() {
    static std::vector<NetSocketsTransport*> s;
    return s;
}
} // namespace

bool InitializeNetSocketsBackend(NetSocketsBackend& backend, std::uint32_t argument) {
    if (backend.ready)
        return true;
    if (!backend.initialize(argument))
        return false;
    // Route connection-status changes (accept/connect/close) to our static dispatcher.
    SteamNetworkingUtils()->SetGlobalCallback_SteamNetConnectionStatusChanged(
        &NetSocketsTransport::OnConnStatusChangedStatic);
    backend.ready = true;
    return true;
}

void ShutdownNetSocketsBackend(NetSocketsBackend& backend) {
    if (!backend.ready)
        return;
    backend.shutdown();
    backend.ready = false;
}

void RunNetSocketsBackendCallbacks(NetSocketsBackend& backend) {
    if (backend.ready)
        backend.run_callbacks();
}

NetSocketsTransport::NetSocketsTransport(NetSocketsBackend& backend, const char* name)
    : m_backend(backend)
    , m_name(name) {
    ActiveTransports().push_back(this);
}

NetSocketsTransport::~NetSocketsTransport() {
    Close();
    auto& v = ActiveTransports();
    v.erase(std::remove(v.begin(), v.end(), this), v.end());
}

bool NetSocketsTransport::Listen(std::uint16_t port) {
    return Listen(port, "0.0.0.0");
}

bool NetSocketsTransport::Listen(std::uint16_t port, const std::string& address) {
    if (!m_backend.ready || m_closed || m_peer_closed)
        return false;
    SteamNetworkingIPAddr addr;
    addr.Clear(); // any interface
    if (address != "0.0.0.0" && !addr.ParseString(address.c_str())) {
        LUMINUMBRA_CORE_ERROR("{}: bad listen address '{}'", m_name, address);
        return false;
    }
    m_is_host = true;
    addr.m_port = port;
    m_listen = SteamNetworkingSockets()->CreateListenSocketIP(addr, 0, nullptr);
    return m_listen != k_HSteamListenSocket_Invalid;
}

bool NetSocketsTransport::Connect(const std::string& host, std::uint16_t port) {
    if (!m_backend.ready || m_closed || m_peer_closed)
        return false;
    m_is_host = false;
    SteamNetworkingIPAddr addr;
    addr.Clear();
    char hostport[128];
    std::snprintf(hostport, sizeof(hostport), "%s:%u", host.c_str(), static_cast<unsigned>(port));
    if (!addr.ParseString(hostport)) {
        LUMINUMBRA_CORE_ERROR("{}: bad address '{}'", m_name, hostport);
        return false;
    }
    m_conn = SteamNetworkingSockets()->ConnectByIPAddress(addr, 0, nullptr);
    return m_conn != k_HSteamNetConnection_Invalid;
}

void NetSocketsTransport::OnConnStatusChangedStatic(
    SteamNetConnectionStatusChangedCallback_t* info) {
    for (NetSocketsTransport* transport : ActiveTransports()) {
        transport->HandleConnStatusChanged(info);
    }
}

void NetSocketsTransport::HandleConnStatusChanged(SteamNetConnectionStatusChangedCallback_t* info) {
    if (m_closed)
        return;
    switch (info->m_info.m_eState) {
        case k_ESteamNetworkingConnectionState_Connecting:
            // Host: a client is dialling our listen socket -> accept it as our peer.
            if (m_is_host && m_listen != k_HSteamListenSocket_Invalid &&
                info->m_info.m_hListenSocket == m_listen &&
                m_conn == k_HSteamNetConnection_Invalid) {
                m_conn = info->m_hConn;
                SteamNetworkingSockets()->AcceptConnection(m_conn);
            }
            break;
        case k_ESteamNetworkingConnectionState_Connected:
            if (info->m_hConn == m_conn) {
                m_connected = true;
                m_ever_connected = true;
            }
            break;
        case k_ESteamNetworkingConnectionState_ClosedByPeer:
        case k_ESteamNetworkingConnectionState_ProblemDetectedLocally:
            if (info->m_hConn == m_conn) {
                if (m_close_reason.empty())
                    m_close_reason = info->m_info.m_szEndDebug;
                LUMINUMBRA_CORE_WARN("{}: connection ended ({}): {}",
                                     m_name,
                                     info->m_info.m_eEndReason,
                                     m_close_reason);
                // An established peer may still have messages beyond our local budget.
                // Keep its handle until those messages and the local queue drain.
                m_peer_closed = true;
                m_connected = false;
                if (!m_ever_connected)
                    Close();
            }
            break;
        default:
            break;
    }
}

std::size_t NetSocketsTransport::MaxFramePayloadBytes() const {
    // One backend message per frame, with no additional transport framing.
    return std::min(kMaxFramePayloadBytes,
                    static_cast<std::size_t>(k_cbMaxSteamNetworkingSocketsMessageSizeSend));
}

bool NetSocketsTransport::SendFrame(const std::vector<std::uint8_t>& frame,
                                    FrameDelivery delivery) {
    if (frame.size() > MaxFramePayloadBytes() || m_closed || m_peer_closed || !m_backend.ready ||
        m_conn == k_HSteamNetConnection_Invalid)
        return false;
    const int flags = (delivery == FrameDelivery::Reliable) ? k_nSteamNetworkingSend_Reliable
                                                            : k_nSteamNetworkingSend_Unreliable;
    const EResult result = SteamNetworkingSockets()->SendMessageToConnection(
        m_conn, frame.data(), static_cast<std::uint32_t>(frame.size()), flags, nullptr);
    if (result == k_EResultOK)
        return true;
    // LimitExceeded is send-buffer pressure; Ignored is the documented temporary
    // refusal for UnreliableNoDelay. All other errors make this handle unsendable.
    if (result != k_EResultLimitExceeded && result != k_EResultIgnored) {
        m_peer_closed = true;
        m_connected = false;
        if (!m_ever_connected)
            Close();
    }
    return false;
}

void NetSocketsTransport::DrainInto() {
    if (m_closed || !m_backend.ready || m_conn == k_HSteamNetConnection_Invalid)
        return;
    // At most the byte budget plus one maximum frame is copied locally. Pull
    // singly so excess messages remain in the backend's bounded receive buffer.
    for (int i = 0; i < 32 && m_recv.CanReceive(); ++i) {
        SteamNetworkingMessage_t* message = nullptr;
        const int count =
            SteamNetworkingSockets()->ReceiveMessagesOnConnection(m_conn, &message, 1);
        if (count <= 0) {
            if (count < 0 || m_peer_closed)
                Close();
            return;
        }
        const bool accepted =
            message->m_cbSize >= 0 &&
            m_recv.Push(message->m_pData, static_cast<std::size_t>(message->m_cbSize));
        if (accepted) {
            m_recv_delivery.push_back((message->m_nFlags & k_nSteamNetworkingSend_Reliable) != 0
                                          ? FrameDelivery::Reliable
                                          : FrameDelivery::Unreliable);
        }
        message->Release();
        if (!accepted) {
            Close();
            return;
        }
    }
}

bool NetSocketsTransport::TryReceiveFrame(std::vector<std::uint8_t>& out) {
    FrameDelivery delivery = FrameDelivery::Reliable;
    return TryReceiveFrameWithDelivery(out, delivery);
}

bool NetSocketsTransport::TryReceiveFrameWithDelivery(std::vector<std::uint8_t>& out,
                                                      FrameDelivery& delivery) {
    DrainInto();
    if (!m_recv.TryReceiveFrame(out))
        return false;
    delivery = m_recv_delivery.front();
    m_recv_delivery.pop_front();
    return true;
}

bool NetSocketsTransport::IsPeerConnected() const {
    // Only an established peer can have valid frames to drain before closure.
    return m_ever_connected && ((m_closed || m_peer_closed) ? !m_recv.IsDrained() : m_connected);
}

void NetSocketsTransport::Close() {
    CloseWithReason(m_close_reason.empty() ? "closing" : m_close_reason);
}

void NetSocketsTransport::CloseWithReason(const std::string& reason) {
    // Cleanup and admission's disconnect observation retain the original cause.
    if (m_close_reason.empty())
        m_close_reason = reason;
    m_closed = true;
    m_recv.Close();
    if (m_conn != k_HSteamNetConnection_Invalid && m_backend.ready) {
        LUMINUMBRA_CORE_INFO("{}: closing connection: {}", m_name, m_close_reason);
        SteamNetworkingSockets()->CloseConnection(m_conn, 0, m_close_reason.c_str(), true);
    }
    m_conn = k_HSteamNetConnection_Invalid;
    if (m_listen != k_HSteamListenSocket_Invalid && m_backend.ready) {
        SteamNetworkingSockets()->CloseListenSocket(m_listen);
    }
    m_listen = k_HSteamListenSocket_Invalid;
    m_connected = false;
}

} // namespace Luminumbra::Net

#endif // defined(LUMINUMBRA_ENABLE_STEAM) || defined(LUMINUMBRA_ENABLE_GNS)
