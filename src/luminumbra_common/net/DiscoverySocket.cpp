#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#endif

#include "DiscoverySocket.h"
#include "DiscoveryWire.h"
#include "ServerDiscovery.h"

#include <algorithm>
#include <array>
#include <exception>
#include <random>

namespace Luminumbra::Net {
namespace {

constexpr std::size_t kMaxInterfaces = 8;

#if defined(_WIN32)
using NativeSocket = SOCKET;
using NativePoll = WSAPOLLFD;
using NativeLength = int;
constexpr int kSendFlags = 0;

int LastError() {
    return ::WSAGetLastError();
}
bool WouldBlock(int error) {
    return error == WSAEWOULDBLOCK || error == WSAEINTR;
}
bool Connecting(int error) {
    return error == WSAEWOULDBLOCK;
}
// Windows reports an earlier unreachable peer on the next receive.
bool DatagramRefused(int error) {
    return error == WSAEMSGSIZE || error == WSAECONNRESET || error == WSAENETRESET;
}
void CloseNative(NativeSocket socket) {
    ::closesocket(socket);
}
bool SetNonBlocking(NativeSocket socket) {
    u_long enabled = 1;
    return ::ioctlsocket(socket, FIONBIO, &enabled) == 0;
}
int PollNative(NativePoll* sockets, std::size_t count, int timeout_ms) {
    return ::WSAPoll(sockets, static_cast<ULONG>(count), timeout_ms);
}
bool PollInterrupted() {
    return false;
}
bool NetworkReady() {
    static const bool ready = [] {
        WSADATA data{};
        return ::WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    return ready;
}
#else
using NativeSocket = int;
using NativePoll = pollfd;
using NativeLength = socklen_t;
#if defined(MSG_NOSIGNAL)
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

int LastError() {
    return errno;
}
bool WouldBlock(int error) {
    return error == EAGAIN || error == EWOULDBLOCK || error == EINTR;
}
bool Connecting(int error) {
    return error == EINPROGRESS;
}
bool DatagramRefused(int error) {
    return error == ECONNREFUSED;
}
void CloseNative(NativeSocket socket) {
    ::close(socket);
}
bool SetNonBlocking(NativeSocket socket) {
    const int flags = ::fcntl(socket, F_GETFL, 0);
    return flags >= 0 && ::fcntl(socket, F_SETFL, flags | O_NONBLOCK) == 0 &&
           ::fcntl(socket, F_SETFD, FD_CLOEXEC) == 0;
}
int PollNative(NativePoll* sockets, std::size_t count, int timeout_ms) {
    return ::poll(sockets, static_cast<nfds_t>(count), timeout_ms);
}
bool PollInterrupted() {
    return errno == EINTR;
}
bool NetworkReady() {
    return true;
}
#endif

NativeSocket Native(std::intptr_t handle) {
    return static_cast<NativeSocket>(handle);
}

bool SetOption(NativeSocket socket, int level, int name, int value) {
    return ::setsockopt(
               socket, level, name, reinterpret_cast<const char*>(&value), sizeof(value)) == 0;
}

bool Prepare(NativeSocket socket) {
    return SetNonBlocking(socket) && SetOption(socket, IPPROTO_IP, IP_TTL, 1);
}

sockaddr_in ToNative(const Ipv4Endpoint& endpoint) {
    sockaddr_in result{};
    result.sin_family = AF_INET;
    result.sin_addr.s_addr = htonl(endpoint.address);
    result.sin_port = htons(endpoint.port);
    return result;
}

Ipv4Endpoint FromNative(const sockaddr_in& address) {
    return {ntohl(address.sin_addr.s_addr), ntohs(address.sin_port)};
}

} // namespace

std::optional<std::uint32_t> ParseIpv4Address(std::string_view address) {
    if (address.empty() || address.size() > 15)
        return std::nullopt;
    std::uint32_t result = 0;
    for (unsigned i = 0; i < 4; ++i) {
        const auto field = i == 3 ? address : DiscoveryWire::Take(address, '.');
        std::uint16_t octet = 0;
        if (!DiscoveryWire::Number(field, octet) || octet > 255)
            return std::nullopt;
        result = (result << 8u) | octet;
    }
    return result;
}

std::optional<Ipv4Endpoint> ParseIpv4Endpoint(std::string_view endpoint) {
    if (!ValidDiscoveryEndpoint(endpoint))
        return std::nullopt;
    const auto address = ParseIpv4Address(DiscoveryWire::Take(endpoint, ':'));
    Ipv4Endpoint result;
    if (!address || !DiscoveryWire::Number(endpoint, result.port))
        return std::nullopt;
    result.address = *address;
    return result;
}

std::string FormatIpv4Address(std::uint32_t address) {
    return std::to_string(address >> 24u) + '.' + std::to_string((address >> 16u) & 255u) + '.' +
           std::to_string((address >> 8u) & 255u) + '.' + std::to_string(address & 255u);
}

std::string FormatIpv4Endpoint(const Ipv4Endpoint& endpoint) {
    return FormatIpv4Address(endpoint.address) + ':' + std::to_string(endpoint.port);
}

std::vector<std::uint32_t> LocalBroadcastAddresses() {
    std::vector<std::uint32_t> result;
    const auto add = [&result](const sockaddr_in& address) {
        const auto local = FromNative(address).address;
        if (IsLocalNetworkAddress(local) && !IsLoopbackAddress(local) &&
            result.size() < kMaxInterfaces && std::ranges::find(result, local) == result.end())
            result.push_back(local);
    };
#if defined(_WIN32)
    if (!NetworkReady())
        return result;
    const SOCKET socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (socket == INVALID_SOCKET)
        return result;
    std::array<INTERFACE_INFO, 64> interfaces{};
    DWORD bytes = 0;
    if (::WSAIoctl(socket,
                   SIO_GET_INTERFACE_LIST,
                   nullptr,
                   0,
                   interfaces.data(),
                   static_cast<DWORD>(sizeof(interfaces)),
                   &bytes,
                   nullptr,
                   nullptr) == 0) {
        const auto count = std::min(interfaces.size(), bytes / sizeof(INTERFACE_INFO));
        for (std::size_t i = 0; i < count; ++i) {
            const auto& entry = interfaces[i];
            constexpr u_long required = IFF_UP | IFF_BROADCAST;
            if ((entry.iiFlags & required) == required &&
                (entry.iiFlags & (IFF_LOOPBACK | IFF_POINTTOPOINT)) == 0 &&
                entry.iiAddress.Address.sa_family == AF_INET)
                add(entry.iiAddress.AddressIn);
        }
    }
    ::closesocket(socket);
#else
    ifaddrs* interfaces = nullptr;
    if (::getifaddrs(&interfaces) != 0)
        return result;
    for (const auto* entry = interfaces; entry != nullptr; entry = entry->ifa_next) {
        constexpr unsigned required = IFF_UP | IFF_BROADCAST;
        if (entry->ifa_addr != nullptr && entry->ifa_addr->sa_family == AF_INET &&
            (entry->ifa_flags & required) == required &&
            (entry->ifa_flags & (IFF_LOOPBACK | IFF_POINTOPOINT)) == 0)
            add(*reinterpret_cast<const sockaddr_in*>(entry->ifa_addr));
    }
    ::freeifaddrs(interfaces);
#endif
    return result;
}

std::string RandomDiscoveryNonce() {
    constexpr std::string_view digits = "0123456789abcdef";
    std::string nonce;
    nonce.reserve(32);
    try {
        std::random_device entropy;
        for (unsigned word = 0; word < 4; ++word) {
            auto bits = static_cast<std::uint32_t>(entropy());
            for (unsigned digit = 0; digit < 8; ++digit, bits >>= 4u)
                nonce += digits[bits & 15u];
        }
    } catch (const std::exception&) {
        return {};
    }
    return nonce;
}

std::uint64_t DiscoveryNowMs() {
    const auto elapsed = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
}

DiscoverySocket::~DiscoverySocket() {
    Close();
}

DiscoverySocket& DiscoverySocket::operator=(DiscoverySocket&& other) noexcept {
    if (this != &other) {
        Close();
        m_handle = std::exchange(other.m_handle, kClosed);
    }
    return *this;
}

void DiscoverySocket::Close() {
    if (m_handle != kClosed)
        CloseNative(Native(std::exchange(m_handle, kClosed)));
}

DiscoverySocket DiscoverySocket::Open(int type) {
    if (!NetworkReady())
        return {};
    DiscoverySocket socket(static_cast<std::intptr_t>(::socket(AF_INET, type, 0)));
    if (!socket || !Prepare(Native(socket.m_handle)))
        return {};
    return socket;
}

DiscoverySocket DiscoverySocket::Bound(int type, const Ipv4Endpoint& bind, bool shared) {
    if (bind.address != kIpv4Any && !IsLocalNetworkAddress(bind.address))
        return {};
    auto socket = Open(type);
    if (!socket)
        return {};
    const auto native = Native(socket.m_handle);
#if defined(_WIN32)
    // Windows address reuse would let another program take over an exclusive port.
    const int option = shared ? SO_REUSEADDR : SO_EXCLUSIVEADDRUSE;
    const bool configured = SetOption(native, SOL_SOCKET, option, 1);
#else
    // A restarted TCP listener may reuse a port in TIME_WAIT.
    const bool configured =
        (!shared && type != SOCK_STREAM) || SetOption(native, SOL_SOCKET, SO_REUSEADDR, 1);
#endif
    const auto address = ToNative(bind);
    if (!configured ||
        ::bind(native, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0)
        return {};
    return socket;
}

DiscoverySocket DiscoverySocket::Udp(const Ipv4Endpoint& bind) {
    return Bound(SOCK_DGRAM, bind, false);
}

DiscoverySocket DiscoverySocket::UdpShared(const Ipv4Endpoint& bind) {
    return Bound(SOCK_DGRAM, bind, true);
}

DiscoverySocket DiscoverySocket::UdpBroadcast(std::uint32_t source_address) {
    if (source_address == kIpv4Any)
        return {};
    auto socket = Udp({source_address, 0});
    if (socket && !SetOption(Native(socket.m_handle), SOL_SOCKET, SO_BROADCAST, 1))
        return {};
    return socket;
}

DiscoverySocket DiscoverySocket::Connect(const Ipv4Endpoint& peer) {
    if (!IsLocalNetworkAddress(peer.address) || peer.port == 0)
        return {};
    auto socket = Open(SOCK_STREAM);
    if (!socket)
        return {};
    const auto address = ToNative(peer);
    if (::connect(Native(socket.m_handle),
                  reinterpret_cast<const sockaddr*>(&address),
                  sizeof(address)) != 0 &&
        !Connecting(LastError()))
        return {};
    return socket;
}

DiscoverySocket DiscoverySocket::Listen(const Ipv4Endpoint& bind, int backlog) {
    if (bind.address == kIpv4Any)
        return {};
    auto socket = Bound(SOCK_STREAM, bind, false);
    if (socket && ::listen(Native(socket.m_handle), backlog) != 0)
        return {};
    return socket;
}

std::optional<Ipv4Endpoint> DiscoverySocket::LocalEndpoint() const {
    sockaddr_in address{};
    NativeLength length = sizeof(address);
    if (m_handle == kClosed ||
        ::getsockname(Native(m_handle), reinterpret_cast<sockaddr*>(&address), &length) != 0)
        return std::nullopt;
    return FromNative(address);
}

DiscoverySocket DiscoverySocket::Accept(Ipv4Endpoint& peer) const {
    if (m_handle == kClosed)
        return {};
    sockaddr_in address{};
    NativeLength length = sizeof(address);
    DiscoverySocket socket(static_cast<std::intptr_t>(
        ::accept(Native(m_handle), reinterpret_cast<sockaddr*>(&address), &length)));
    if (!socket)
        return {};
    peer = FromNative(address);
    if (!IsLocalNetworkAddress(peer.address) || !Prepare(Native(socket.m_handle)))
        return {};
    return socket;
}

bool DiscoverySocket::SendTo(std::string_view datagram, const Ipv4Endpoint& target) const {
    if (m_handle == kClosed || datagram.empty() || target.port == 0 ||
        (target.address != kIpv4Broadcast && !IsLocalNetworkAddress(target.address)))
        return false;
    const auto address = ToNative(target);
    const auto sent = ::sendto(Native(m_handle),
                               datagram.data(),
                               static_cast<NativeLength>(datagram.size()),
                               kSendFlags,
                               reinterpret_cast<const sockaddr*>(&address),
                               sizeof(address));
    return sent >= 0 && static_cast<std::size_t>(sent) == datagram.size();
}

SocketRead DiscoverySocket::ReceiveFrom(std::span<char> buffer) const {
    if (m_handle == kClosed || buffer.empty())
        return {};
    sockaddr_in address{};
    NativeLength length = sizeof(address);
    const auto count = ::recvfrom(Native(m_handle),
                                  buffer.data(),
                                  static_cast<NativeLength>(buffer.size()),
                                  0,
                                  reinterpret_cast<sockaddr*>(&address),
                                  &length);
    if (count < 0) {
        const auto error = LastError();
        if (WouldBlock(error))
            return {SocketStatus::Empty, 0, {}};
        return {DatagramRefused(error) ? SocketStatus::Skipped : SocketStatus::Closed, 0, {}};
    }
    const auto source = FromNative(address);
    const auto size = static_cast<std::size_t>(count);
    // POSIX truncates silently, so a full buffer counts as truncated.
    if (size == 0 || size == buffer.size() || !IsLocalNetworkAddress(source.address))
        return {SocketStatus::Skipped, 0, source};
    return {SocketStatus::Ready, size, source};
}

SocketRead DiscoverySocket::Send(std::string_view bytes) const {
    if (m_handle == kClosed || bytes.empty())
        return {};
    const auto count =
        ::send(Native(m_handle), bytes.data(), static_cast<NativeLength>(bytes.size()), kSendFlags);
    if (count < 0)
        return {WouldBlock(LastError()) ? SocketStatus::Empty : SocketStatus::Closed, 0, {}};
    return {SocketStatus::Ready, static_cast<std::size_t>(count), {}};
}

SocketRead DiscoverySocket::Receive(std::span<char> buffer) const {
    if (m_handle == kClosed || buffer.empty())
        return {};
    const auto count =
        ::recv(Native(m_handle), buffer.data(), static_cast<NativeLength>(buffer.size()), 0);
    if (count < 0)
        return {WouldBlock(LastError()) ? SocketStatus::Empty : SocketStatus::Closed, 0, {}};
    if (count == 0)
        return {};
    return {SocketStatus::Ready, static_cast<std::size_t>(count), {}};
}

bool WaitForSockets(std::span<SocketWait> sockets, std::chrono::milliseconds timeout) {
    std::vector<NativePoll> native;
    std::vector<SocketWait*> waits;
    native.reserve(sockets.size());
    waits.reserve(sockets.size());
    for (auto& wait : sockets) {
        wait.readable = wait.writable = wait.failed = false;
        if (wait.socket == nullptr || !*wait.socket)
            continue;
        NativePoll entry{};
        entry.fd = Native(wait.socket->m_handle);
        entry.events =
            static_cast<short>((wait.want_read ? POLLIN : 0) | (wait.want_write ? POLLOUT : 0));
        native.push_back(entry);
        waits.push_back(&wait);
    }
    if (native.empty())
        return true;
    if (PollNative(native.data(), native.size(), static_cast<int>(timeout.count())) < 0)
        return PollInterrupted();
    for (std::size_t i = 0; i < native.size(); ++i) {
        const auto events = native[i].revents;
        waits[i]->readable = (events & POLLIN) != 0;
        waits[i]->writable = (events & POLLOUT) != 0;
        waits[i]->failed = (events & (POLLERR | POLLNVAL)) != 0 ||
                           ((events & POLLHUP) != 0 && (events & POLLIN) == 0);
    }
    return true;
}

} // namespace Luminumbra::Net
