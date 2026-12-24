#include "DirectoryService.h"
#include "DiscoveryWire.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>

namespace {
using namespace Luminumbra::Net;

constexpr std::uint16_t kBackendPort = 27840;
constexpr std::size_t kMaxConnections = 64;

std::uint64_t NowMs() {
    const auto elapsed = std::chrono::steady_clock::now().time_since_epoch();
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count());
}

bool LoadCredentials(DirectoryService& service, const char* path) {
    std::ifstream input(path);
    std::array<char, 96> line{};
    bool loaded = false;
    while (input.getline(line.data(), static_cast<std::streamsize>(line.size()))) {
        const auto count = static_cast<std::size_t>(input.gcount());
        std::string_view text(line.data(), input.eof() ? count : count - 1);
        const auto endpoint = DiscoveryWire::Take(text, ' ');
        if (!service.Provision(endpoint, text))
            return false;
        loaded = true;
    }
    return loaded && input.eof() && !input.bad();
}

std::string RandomNonce() {
    std::array<unsigned char, 16> bytes{};
    if (::getrandom(bytes.data(), bytes.size(), GRND_NONBLOCK) !=
        static_cast<ssize_t>(bytes.size()))
        return {};
    constexpr std::string_view digits = "0123456789abcdef";
    std::string nonce;
    nonce.reserve(32);
    for (const auto byte : bytes) {
        nonce += digits[byte >> 4u];
        nonce += digits[byte & 15u];
    }
    return nonce;
}

void SendProbes(DirectoryService& service, int udp, std::uint64_t now_ms) {
    service.Prune(now_ms);
    for (unsigned i = 0; i < 8; ++i) {
        const auto job = service.TakeProbe(RandomNonce(), now_ms);
        if (!job)
            return;
        std::string_view endpoint(job->endpoint);
        const std::string address(DiscoveryWire::Take(endpoint, ':'));
        std::uint16_t port = 0;
        sockaddr_in target{};
        target.sin_family = AF_INET;
        if (!DiscoveryWire::Number(endpoint, port) ||
            ::inet_pton(AF_INET, address.c_str(), &target.sin_addr) != 1)
            continue;
        target.sin_port = htons(port);
        // A dropped send follows the same deadline as a lost response.
        (void)::sendto(udp,
                       job->challenge.data(),
                       job->challenge.size(),
                       0,
                       reinterpret_cast<const sockaddr*>(&target),
                       sizeof(target));
    }
}

void ReceiveProbes(DirectoryService& service, int udp, std::uint64_t now_ms) {
    for (unsigned i = 0; i < 16; ++i) {
        std::array<char, kDiscoveryProbeBytes + 1> buffer{};
        sockaddr_in source{};
        socklen_t length = sizeof(source);
        const auto count = ::recvfrom(
            udp, buffer.data(), buffer.size(), 0, reinterpret_cast<sockaddr*>(&source), &length);
        if (count < 0)
            return;
        std::array<char, INET_ADDRSTRLEN> address{};
        if (::inet_ntop(AF_INET, &source.sin_addr, address.data(), address.size()) == nullptr)
            continue;
        const auto endpoint =
            std::string(address.data()) + ':' + std::to_string(ntohs(source.sin_port));
        service.AcceptProbe(endpoint, {buffer.data(), static_cast<std::size_t>(count)}, now_ms);
    }
}

struct DirectoryConnection {
    std::uint64_t started_ms = 0;
    std::string input;
    std::string output;
    std::size_t sent = 0;

    bool Pump(DirectoryService& service, pollfd& socket, std::uint64_t now_ms) {
        if (now_ms - started_ms >= kDiscoveryTimeoutMs ||
            (socket.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
            return false;
        if ((socket.revents & POLLIN) != 0) {
            std::array<char, kDirectoryRequestBytes> buffer{};
            const auto count = ::recv(socket.fd, buffer.data(), buffer.size() - input.size(), 0);
            if (count < 0)
                return errno == EAGAIN || errno == EINTR;
            if (count == 0)
                return false;
            input.append(buffer.data(), static_cast<std::size_t>(count));
            if (input.find('\n') == std::string::npos)
                return input.size() < buffer.size();
            output = service.HandleRequest(input, now_ms);
            input.clear();
            socket.events = POLLOUT;
        }
        if ((socket.revents & POLLOUT) != 0) {
            const auto count =
                ::send(socket.fd, output.data() + sent, output.size() - sent, MSG_NOSIGNAL);
            if (count < 0)
                return errno == EAGAIN || errno == EINTR;
            sent += static_cast<std::size_t>(count);
            return count != 0 && sent < output.size();
        }
        return true;
    }
};

int Serve(DirectoryService& service, int listener, int udp) {
    std::array<pollfd, kMaxConnections + 2> sockets{};
    sockets.fill(pollfd{-1, POLLIN, 0});
    sockets[0].fd = listener;
    sockets[1].fd = udp;
    std::array<DirectoryConnection, kMaxConnections> clients{};
    std::uint64_t last_send = 0;
    while (true) {
        if (::poll(sockets.data(), sockets.size(), 100) < 0) {
            if (errno == EINTR)
                continue;
            return 1;
        }
        const auto now_ms = NowMs();
        if (now_ms - last_send >= 100) {
            SendProbes(service, udp, now_ms);
            last_send = now_ms;
        }
        if ((sockets[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
            return 1;
        if ((sockets[1].revents & (POLLIN | POLLERR)) != 0)
            ReceiveProbes(service, udp, now_ms);
        bool accepting = (sockets[0].revents & POLLIN) != 0;
        sockets[0].events = 0;
        for (std::size_t i = 0; i < clients.size(); ++i) {
            auto& socket = sockets[i + 2];
            auto& client = clients[i];
            if (socket.fd >= 0 && !client.Pump(service, socket, now_ms)) {
                ::close(socket.fd);
                socket.fd = -1;
                client = {};
            }
            if (socket.fd < 0 && accepting) {
                socket.fd = ::accept4(listener, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
                accepting = socket.fd >= 0;
                socket.events = POLLIN;
                client.started_ms = now_ms;
            }
            if (socket.fd < 0)
                sockets[0].events = POLLIN;
        }
    }
}
} // namespace

int main(int argc, char** argv) {
    Luminumbra::Net::DirectoryService service;
    if (argc != 2 || !LoadCredentials(service, argv[1])) {
        std::cerr << "Supply one valid directory credentials file.\n";
        return 2;
    }
    const int listener = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    const int udp = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(kBackendPort);
    const int reuse = 1;
    if (listener < 0 || udp < 0 ||
        ::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) != 0 ||
        ::bind(listener, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
        ::listen(listener, static_cast<int>(kMaxConnections)) != 0) {
        std::cerr << "Directory socket setup failed.\n";
        return 1;
    }
    return Serve(service, listener, udp);
}
