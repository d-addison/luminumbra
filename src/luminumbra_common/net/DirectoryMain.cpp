#include "DirectoryService.h"
#include "DiscoveryBudget.h"
#include "DiscoverySocket.h"
#include "DiscoveryWire.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace {
using namespace Luminumbra::Net;

constexpr Ipv4Endpoint kBackend{kIpv4Loopback, 27840};
constexpr std::size_t kMaxConnections = 64;
constexpr std::size_t kMaxConnectionsPerSource = 8;

bool LoadCredentials(DirectoryService& service, const char* path) {
    std::ifstream input(path);
    std::array<char, 96> line{};
    bool loaded = false;
    while (input.getline(line.data(), static_cast<std::streamsize>(line.size()))) {
        const auto count = static_cast<std::size_t>(input.gcount());
        std::string_view text(line.data(), input.eof() ? count : count - 1);
        const auto endpoint = DiscoveryWire::Take(text, ' ');
        // Probes go to provisioned endpoints, so none may lie outside the local network.
        const auto address = ParseIpv4Endpoint(endpoint);
        if (!address || !IsLocalNetworkAddress(address->address) ||
            !service.Provision(endpoint, text))
            return false;
        loaded = true;
    }
    return loaded && input.eof() && !input.bad();
}

void SendProbes(DirectoryService& service, const DiscoverySocket& udp, std::uint64_t now_ms) {
    service.Prune(now_ms);
    for (unsigned i = 0; i < 8; ++i) {
        const auto job = service.TakeProbe(RandomDiscoveryNonce(), now_ms);
        if (!job)
            return;
        // A dropped send follows the same deadline as a lost response.
        if (const auto target = ParseIpv4Endpoint(job->endpoint))
            (void)udp.SendTo(job->challenge, *target);
    }
}

void ReceiveProbes(DirectoryService& service, const DiscoverySocket& udp, std::uint64_t now_ms) {
    for (unsigned i = 0; i < 16; ++i) {
        std::array<char, kDiscoveryProbeBytes + 1> buffer{};
        const auto read = udp.ReceiveFrom(buffer);
        if (read.status == SocketStatus::Skipped)
            continue;
        if (read.status != SocketStatus::Ready)
            return;
        service.AcceptProbe(FormatIpv4Endpoint(read.source), {buffer.data(), read.size}, now_ms);
    }
}

struct DirectoryConnection {
    DiscoverySocket socket;
    Ipv4Endpoint peer;
    std::uint64_t started_ms = 0;
    std::string input;
    std::string output;
    std::size_t sent = 0;

    bool Pump(DirectoryService& service,
              DiscoveryBudget& requests,
              const SocketWait& ready,
              std::uint64_t now_ms) {
        if (now_ms - started_ms >= kDiscoveryTimeoutMs || ready.failed)
            return false;
        if (ready.readable && output.empty()) {
            std::array<char, kDirectoryRequestBytes> buffer{};
            const auto read = socket.Receive(std::span(buffer).first(buffer.size() - input.size()));
            if (read.status == SocketStatus::Empty)
                return true;
            if (read.status != SocketStatus::Ready)
                return false;
            input.append(buffer.data(), read.size);
            if (input.find('\n') == std::string::npos)
                return input.size() < buffer.size();
            // A proxy on this machine hides its clients and applies its own limits.
            output = IsLoopbackAddress(peer.address) || requests.Consume(peer.address, now_ms)
                         ? service.HandleRequest(input, now_ms)
                         : "LIMIT\n";
            input.clear();
            return true;
        }
        if (ready.writable && !output.empty()) {
            const auto written = socket.Send(std::string_view(output).substr(sent));
            sent += written.size;
            return written.status != SocketStatus::Closed && sent < output.size();
        }
        return true;
    }
};

int Serve(DirectoryService& service, const DiscoverySocket& listener, const DiscoverySocket& udp) {
    std::array<DirectoryConnection, kMaxConnections> clients{};
    std::array<SocketWait, kMaxConnections + 2> waits{};
    DiscoveryBudget requests{1000, 16, 256};
    std::uint64_t last_send = 0;
    waits[1].socket = &udp;
    waits[1].want_read = true;
    while (true) {
        bool room = false;
        for (std::size_t i = 0; i < clients.size(); ++i) {
            auto& wait = waits[i + 2];
            wait.socket = clients[i].socket ? &clients[i].socket : nullptr;
            wait.want_read = clients[i].output.empty();
            wait.want_write = !wait.want_read;
            room = room || !clients[i].socket;
        }
        // Leave new connections in the system queue while every slot is busy.
        waits[0].socket = room ? &listener : nullptr;
        waits[0].want_read = true;
        if (!WaitForSockets(waits, std::chrono::milliseconds(100)) || waits[0].failed)
            return 1;
        const auto now_ms = DiscoveryNowMs();
        if (now_ms - last_send >= 100) {
            SendProbes(service, udp, now_ms);
            last_send = now_ms;
        }
        ReceiveProbes(service, udp, now_ms);
        for (std::size_t i = 0; i < clients.size(); ++i) {
            if (clients[i].socket && !clients[i].Pump(service, requests, waits[i + 2], now_ms))
                clients[i] = {};
        }
        if (!waits[0].readable)
            continue;
        for (auto& client : clients) {
            if (client.socket)
                continue;
            Ipv4Endpoint peer;
            auto socket = listener.Accept(peer);
            if (!socket)
                break;
            std::size_t open = 0;
            for (const auto& other : clients)
                open += other.socket && other.peer.address == peer.address ? 1 : 0;
            if (!IsLoopbackAddress(peer.address) && open >= kMaxConnectionsPerSource)
                continue;
            client.socket = std::move(socket);
            client.peer = peer;
            client.started_ms = now_ms;
        }
    }
}
} // namespace

int main(int argc, char** argv) {
    DirectoryService service;
    auto address = kBackend;
    bool usage = argc == 2;
    if (argc == 4 && std::string_view(argv[2]) == "--listen") {
        const auto listen = ParseIpv4Endpoint(argv[3]);
        usage = listen && IsLocalNetworkAddress(listen->address);
        address = listen.value_or(address);
    }
    if (!usage || !LoadCredentials(service, argv[1])) {
        std::cerr << "Usage: luminumbra_directory <credentials file> [--listen IPv4:port]\n"
                     "The file and the listening address accept only local network endpoints.\n";
        return 2;
    }
    const auto listener = DiscoverySocket::Listen(address, static_cast<int>(kMaxConnections));
    // Wildcard UDP reaches every provisioned local endpoint.
    const auto udp = DiscoverySocket::Udp({kIpv4Any, 0});
    if (!listener || !udp) {
        std::cerr << "Directory socket setup failed.\n";
        return 1;
    }
    std::cout << "Directory listening on " << FormatIpv4Endpoint(address) << std::endl;
    return Serve(service, listener, udp);
}
