#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Nonblocking IPv4 sockets for discovery. Every socket uses a hop limit of one and refuses
// peers outside private, link-local and loopback ranges, so no router can forward its traffic.
namespace Luminumbra::Net {

// Host byte order.
struct Ipv4Endpoint {
    std::uint32_t address = 0;
    std::uint16_t port = 0;

    bool operator==(const Ipv4Endpoint&) const = default;
};

inline constexpr std::uint32_t kIpv4Any = 0;
inline constexpr std::uint32_t kIpv4Loopback = 0x7f000001;
inline constexpr std::uint32_t kIpv4Broadcast = 0xffffffff;

[[nodiscard]] std::optional<Ipv4Endpoint> ParseIpv4Endpoint(std::string_view endpoint);
[[nodiscard]] std::optional<std::uint32_t> ParseIpv4Address(std::string_view address);
[[nodiscard]] std::string FormatIpv4Address(std::uint32_t address);
[[nodiscard]] std::string FormatIpv4Endpoint(const Ipv4Endpoint& endpoint);

[[nodiscard]] constexpr bool IsLoopbackAddress(std::uint32_t address) {
    return address >> 24u == 127;
}

// 10/8, 172.16/12, 192.168/16, 169.254/16 and 127/8.
[[nodiscard]] constexpr bool IsLocalNetworkAddress(std::uint32_t address) {
    return address >> 24u == 10 || address >> 20u == 0xac1 || address >> 16u == 0xc0a8 ||
           address >> 16u == 0xa9fe || IsLoopbackAddress(address);
}

// Local addresses of running broadcast interfaces, at most eight.
[[nodiscard]] std::vector<std::uint32_t> LocalBroadcastAddresses();

// 128 random bits as lowercase hex. Empty when the system has no entropy source.
[[nodiscard]] std::string RandomDiscoveryNonce();

// Monotonic milliseconds shared by every discovery clock.
[[nodiscard]] std::uint64_t DiscoveryNowMs();

enum class SocketStatus {
    Ready,
    Empty,   // Nothing can move now.
    Skipped, // One datagram was refused. More may follow.
    Closed
};

struct SocketRead {
    SocketStatus status = SocketStatus::Closed;
    std::size_t size = 0;
    Ipv4Endpoint source;
};

struct SocketWait;

class DiscoverySocket {
public:
    DiscoverySocket() = default;
    ~DiscoverySocket();
    DiscoverySocket(DiscoverySocket&& other) noexcept
        : m_handle(std::exchange(other.m_handle, kClosed)) {}
    DiscoverySocket& operator=(DiscoverySocket&& other) noexcept;
    DiscoverySocket(const DiscoverySocket&) = delete;
    DiscoverySocket& operator=(const DiscoverySocket&) = delete;

    // The bind address is kIpv4Any or a local network address. Port zero picks a free port.
    [[nodiscard]] static DiscoverySocket Udp(const Ipv4Endpoint& bind);
    // Broadcast sends to the whole link, from a specific local address.
    [[nodiscard]] static DiscoverySocket UdpBroadcast(std::uint32_t source_address);
    // Several programs on one machine may listen for beacons together.
    [[nodiscard]] static DiscoverySocket UdpShared(const Ipv4Endpoint& bind);
    [[nodiscard]] static DiscoverySocket Connect(const Ipv4Endpoint& peer);
    [[nodiscard]] static DiscoverySocket Listen(const Ipv4Endpoint& bind, int backlog);

    [[nodiscard]] explicit operator bool() const {
        return m_handle != kClosed;
    }
    void Close();
    [[nodiscard]] std::optional<Ipv4Endpoint> LocalEndpoint() const;

    // Closes and refuses peers outside the local network.
    [[nodiscard]] DiscoverySocket Accept(Ipv4Endpoint& peer) const;

    bool SendTo(std::string_view datagram, const Ipv4Endpoint& target) const;
    // Truncated datagrams and foreign sources are reported as Skipped.
    [[nodiscard]] SocketRead ReceiveFrom(std::span<char> buffer) const;

    [[nodiscard]] SocketRead Send(std::string_view bytes) const;
    [[nodiscard]] SocketRead Receive(std::span<char> buffer) const;

private:
    static constexpr std::intptr_t kClosed = -1;
    explicit DiscoverySocket(std::intptr_t handle)
        : m_handle(handle) {}
    static DiscoverySocket Open(int type);
    static DiscoverySocket Bound(int type, const Ipv4Endpoint& bind, bool shared);
    friend bool WaitForSockets(std::span<SocketWait>, std::chrono::milliseconds);

    std::intptr_t m_handle = kClosed;
};

struct SocketWait {
    const DiscoverySocket* socket = nullptr; // Null entries never become ready.
    bool want_read = false;
    bool want_write = false;
    bool readable = false;
    bool writable = false;
    bool failed = false;
};

// Returns false only when waiting itself fails. A zero timeout never blocks.
bool WaitForSockets(std::span<SocketWait> sockets, std::chrono::milliseconds timeout);

} // namespace Luminumbra::Net
