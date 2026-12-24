#include "DiscoveryHost.h"

#include <algorithm>
#include <array>
#include <utility>

namespace Luminumbra::Net {
namespace {
constexpr std::uint64_t kInterfaceRefreshMs = 10000;
constexpr unsigned kProbesPerPoll = 16;
} // namespace

std::string DiscoveryHost::Endpoint(std::uint32_t address) const {
    return FormatIpv4Endpoint({address, m_config.listener.port});
}

std::vector<std::uint32_t> DiscoveryHost::Addresses() const {
    if (m_config.interface_address != kIpv4Any)
        return {m_config.interface_address};
    if (m_config.listener.address != kIpv4Any)
        return {m_config.listener.address};
    auto addresses = LocalBroadcastAddresses();
    // A machine without a network can still be found by programs on it.
    if (addresses.empty())
        addresses.push_back(kIpv4Loopback);
    return addresses;
}

std::optional<DiscoveryHost::Station> DiscoveryHost::OpenStation(std::uint32_t address) const {
    Station station;
    station.address = address;
    station.responder = DiscoverySocket::Udp({address, m_config.listener.port});
    if (!station.responder)
        return std::nullopt;
    if (m_config.announce_lan) {
        station.beacon = DiscoverySocket::UdpBroadcast(address);
        if (!station.beacon)
            return std::nullopt;
    }
    return station;
}

std::string DiscoveryHost::Start(DiscoveryHostConfig config, std::uint64_t now_ms) {
    Stop();
    if (!config.announce_lan && !config.directory)
        return {};
    m_config = std::move(config);
    const auto listener = m_config.listener.address;
    const auto limited = m_config.interface_address;
    if (m_config.listener.port == 0 || m_config.lan_port == 0)
        return "discovery needs a listening port";
    if ((listener != kIpv4Any && !IsLocalNetworkAddress(listener)) ||
        (limited != kIpv4Any && !IsLocalNetworkAddress(limited)))
        return "discovery serves only private, link-local and loopback addresses";
    if (listener != kIpv4Any && limited != kIpv4Any && listener != limited)
        return "the discovery interface is not the listening address";
    constexpr const char* kUnreachable =
        "the server listens only on this computer, so other computers cannot join it; "
        "listen on a network address (--host 0.0.0.0) or limit discovery to loopback";
    if (m_config.announce_lan && IsLoopbackAddress(listener) && limited == kIpv4Any)
        return kUnreachable;
    // Reuse the wire rules for the names and catch an unusable token before the first tick.
    if (!ValidDiscoveryText(m_config.name, kMaxServerNameBytes))
        return "the public server name must be 1 to 64 bytes of printable UTF-8";
    if (!ValidDiscoveryText(m_config.world, kMaxWorldNameBytes))
        return "the public world name must be 1 to 40 bytes of printable UTF-8";
    const ServerAdvertisement sample{
        "127.0.0.1:1", m_config.name, 0, 1, {1, 0, 1, "p", "c", "h"}, m_config.world};
    if (m_config.directory) {
        if (listener == kIpv4Any && limited == kIpv4Any)
            return "a directory registration needs one explicit local address";
        if (!IsLocalNetworkAddress(m_config.directory->address))
            return "the directory must be on the local network";
        if (!IsLoopbackAddress(m_config.directory->address) && !m_config.allow_plaintext_token)
            return "the directory token would cross the network unencrypted";
        if (EncodeDirectoryPublication(DirectoryAction::Register, sample, m_config.directory_token)
                .empty())
            return "the directory token must be 64 lowercase hex digits";
        if (IsLoopbackAddress(listener) && !IsLoopbackAddress(m_config.directory->address))
            return kUnreachable;
    }
    for (const auto address : Addresses()) {
        auto station = OpenStation(address);
        if (!station) {
            m_stations.clear();
            return "cannot open the discovery sockets on UDP " + Endpoint(address);
        }
        m_stations.push_back(std::move(*station));
    }
    m_stations_ms = now_ms;
    m_publisher.SetEnabled(m_config.directory.has_value());
    m_active = true;
    return {};
}

void DiscoveryHost::Stop() {
    m_active = false;
    m_stations.clear();
    m_beacon_ms.reset();
    m_publisher.SetEnabled(false);
    m_exchange.Cancel();
    m_config = {};
    m_stats = {};
}

void DiscoveryHost::RefreshStations(std::uint64_t now_ms) {
    if (now_ms - m_stations_ms < kInterfaceRefreshMs || m_config.interface_address != kIpv4Any ||
        m_config.listener.address != kIpv4Any)
        return;
    m_stations_ms = now_ms;
    const auto addresses = Addresses();
    std::erase_if(m_stations, [&](const Station& station) {
        return std::ranges::find(addresses, station.address) == addresses.end();
    });
    for (const auto address : addresses) {
        if (std::ranges::find(m_stations, address, &Station::address) != m_stations.end())
            continue;
        // A failed address is tried again at the next refresh.
        if (auto station = OpenStation(address))
            m_stations.push_back(std::move(*station));
    }
}

void DiscoveryHost::AnswerProbes(ServerAdvertisement& server, std::uint64_t now_ms) {
    std::array<char, kDiscoveryProbeBytes + 1> buffer{};
    for (const auto& station : m_stations) {
        server.endpoint = Endpoint(station.address);
        for (unsigned i = 0; i < kProbesPerPoll; ++i) {
            const auto read = station.responder.ReceiveFrom(buffer);
            if (read.status == SocketStatus::Skipped)
                continue;
            if (read.status != SocketStatus::Ready)
                break;
            if (!m_probes.Consume(read.source.address, now_ms))
                continue;
            const auto reply = AnswerDiscoveryProbe({buffer.data(), read.size}, server);
            if (!reply.empty() && station.responder.SendTo(reply, read.source))
                ++m_stats.probes_answered;
        }
    }
}

void DiscoveryHost::SendBeacons(ServerAdvertisement& server, std::uint64_t now_ms) {
    if (!m_config.announce_lan || (m_beacon_ms && now_ms - *m_beacon_ms < kBeaconIntervalMs))
        return;
    m_beacon_ms = now_ms;
    for (const auto& station : m_stations) {
        server.endpoint = Endpoint(station.address);
        const auto target = IsLoopbackAddress(station.address) ? kIpv4Loopback : kIpv4Broadcast;
        if (station.beacon.SendTo(EncodeBeacon(server), {target, m_config.lan_port}))
            ++m_stats.beacons_sent;
    }
}

void DiscoveryHost::PollDirectory(ServerAdvertisement& server, std::uint64_t now_ms) {
    if (!m_config.directory)
        return;
    const auto finish = [&](bool accepted) {
        m_publisher.Complete(m_sequence, accepted, now_ms);
        ++(accepted ? m_stats.directory_accepted : m_stats.directory_failed);
        m_exchange.Cancel();
    };
    const auto state = m_exchange.Poll(now_ms);
    if (state == DirectoryExchange::State::Done)
        finish(DecodeDirectoryResult(m_exchange.Reply()) == DirectoryResult::Accepted);
    else if (state == DirectoryExchange::State::Failed)
        finish(false);
    const auto attempt = m_publisher.Poll(now_ms);
    if (!attempt)
        return;
    m_sequence = attempt->sequence;
    server.endpoint = Endpoint(m_stations.front().address);
    if (!m_exchange.Start(
            *m_config.directory,
            EncodeDirectoryPublication(attempt->action, server, m_config.directory_token),
            now_ms))
        finish(false);
}

void DiscoveryHost::Poll(const ServerPopulation& population,
                         const DiscoveryIdentity& identity,
                         std::uint64_t now_ms) {
    if (!m_active)
        return;
    RefreshStations(now_ms);
    ServerAdvertisement server;
    server.name = m_config.name;
    server.world = m_config.world;
    const auto capacity = std::min<std::uint32_t>(population.max_players, 65535);
    const auto players = std::min(population.players, capacity);
    server.max_players = static_cast<std::uint16_t>(capacity);
    server.players = static_cast<std::uint16_t>(players);
    server.bots = static_cast<std::uint16_t>(std::min(population.bots, players));
    server.admission = population.admission;
    server.identity = identity;
    AnswerProbes(server, now_ms);
    SendBeacons(server, now_ms);
    PollDirectory(server, now_ms);
}

} // namespace Luminumbra::Net
