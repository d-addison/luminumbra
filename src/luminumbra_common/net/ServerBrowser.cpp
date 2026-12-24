#include "ServerBrowser.h"

#include <algorithm>
#include <array>
#include <iterator>
#include <utility>

namespace Luminumbra::Net {
namespace {

constexpr std::uint64_t kProbeIntervalMs = 5000;
constexpr std::uint64_t kProbeBatchMs = 100;
constexpr unsigned kProbesPerBatch = 8;
constexpr unsigned kMissesUntilUnreachable = 2;
constexpr unsigned kDatagramsPerPoll = 64;
// More than two beacons late.
constexpr std::uint64_t kLanStaleMs = 2 * kBeaconIntervalMs + 500;
constexpr std::uint64_t kDirectoryStaleMs = kDirectoryRefreshMs + 2 * kDiscoveryTimeoutMs;
constexpr std::uint64_t kReplyStaleMs = kProbeIntervalMs + kDiscoveryTimeoutMs;
constexpr std::uint64_t kManualRefreshMs = 1000;
constexpr std::uint64_t kViewIntervalMs = 100;

bool Within(const std::optional<std::uint64_t>& time, std::uint64_t now_ms, std::uint64_t age) {
    return time && now_ms - *time < age;
}

} // namespace

ServerMismatch CompareDiscoveryIdentity(const DiscoveryIdentity& local,
                                        const DiscoveryIdentity& server) {
    if (local.protocol_version != server.protocol_version)
        return ServerMismatch::Protocol;
    if (local.tick_rate_hz != server.tick_rate_hz)
        return ServerMismatch::TickRate;
    if (local.system_config_identity != server.system_config_identity)
        return ServerMismatch::Configuration;
    return local == server ? ServerMismatch::None : ServerMismatch::World;
}

bool ServerBrowser::Start(ServerBrowserConfig config) {
    Stop();
    if (config.directory && (!IsLocalNetworkAddress(config.directory->address) ||
                             EncodeDirectoryQuery({.local = config.local, .after = {}}).empty()))
        return false;
    m_probe_socket = DiscoverySocket::Udp({kIpv4Any, 0});
    if (!m_probe_socket)
        return false;
    if (config.lan)
        m_lan_socket = DiscoverySocket::UdpShared({kIpv4Any, config.lan_port});
    m_config = std::move(config);
    m_directory_status = m_config.directory ? DirectoryStatus::Loading : DirectoryStatus::Off;
    m_running = true;
    return true;
}

void ServerBrowser::Stop() {
    *this = ServerBrowser{};
}

void ServerBrowser::Refresh() {
    m_refresh = m_running;
}

bool ServerBrowser::AddDirect(std::string_view endpoint) {
    const auto parsed = ParseIpv4Endpoint(endpoint);
    if (!m_running || !parsed || !IsLocalNetworkAddress(parsed->address))
        return false;
    const auto known = m_rows.find(endpoint);
    if (known != m_rows.end() && known->second.direct)
        return true;
    if (std::ranges::count_if(m_rows, [](const auto& entry) { return entry.second.direct; }) >=
        static_cast<std::ptrdiff_t>(kMaxDirectServers))
        return false;
    auto& row = m_rows[std::string(endpoint)];
    row.server.endpoint = endpoint;
    row.direct = true;
    return true;
}

void ServerBrowser::RemoveDirect(std::string_view endpoint) {
    const auto found = m_rows.find(endpoint);
    if (found != m_rows.end())
        found->second.direct = false;
}

void ServerBrowser::Poll(std::uint64_t now_ms) {
    if (!m_running)
        return;
    if (m_refresh && !Within(m_refresh_ms, now_ms, kManualRefreshMs)) {
        m_refresh = false;
        m_refresh_ms = now_ms;
        if (m_exchange.Status() != DirectoryExchange::State::Running)
            m_directory_ms.reset();
        for (auto& [endpoint, row] : m_rows) {
            if (row.nonce.empty())
                row.probed_ms.reset();
        }
    }
    PollLan(now_ms);
    PollDirectory(now_ms);
    ReceiveReplies(now_ms);
    Expire(now_ms);
    SendProbes(now_ms);
    // Rows change slowly, so a render loop does not pay for the copies on every frame.
    if (!Within(m_view_ms, now_ms, kViewIntervalMs)) {
        m_view_ms = now_ms;
        BuildView(now_ms);
    }
}

void ServerBrowser::PollLan(std::uint64_t now_ms) {
    std::array<char, kMaxBeaconBytes + 1> buffer{};
    bool heard_any = false;
    for (unsigned i = 0; i < kDatagramsPerPoll; ++i) {
        const auto read = m_lan_socket.ReceiveFrom(buffer);
        if (read.status == SocketStatus::Skipped)
            continue;
        if (read.status != SocketStatus::Ready)
            break;
        if (m_beacons.Consume(read.source.address, now_ms))
            heard_any |= m_lan.Observe(
                {buffer.data(), read.size}, FormatIpv4Address(read.source.address), now_ms);
    }
    if (!heard_any)
        return;
    for (auto& server : m_lan.Snapshot(now_ms)) {
        auto& row = m_rows[server.endpoint];
        const auto heard = m_lan.LastHeardMs(server.endpoint);
        if (heard == row.lan_ms)
            continue;
        row.lan_ms = heard;
        row.server = std::move(server);
    }
}

void ServerBrowser::PollDirectory(std::uint64_t now_ms) {
    if (!m_config.directory)
        return;
    const auto fail = [this] {
        m_pages.clear();
        m_exchange.Cancel();
        m_directory_status = DirectoryStatus::Unavailable;
    };
    const auto request = [&] {
        if (!m_exchange.Start(*m_config.directory, EncodeDirectoryQuery(m_query), now_ms))
            fail();
    };
    const auto state = m_exchange.Poll(now_ms);
    if (state == DirectoryExchange::State::Running)
        return;
    if (state == DirectoryExchange::State::Failed) {
        fail();
    } else if (state == DirectoryExchange::State::Done) {
        auto page = DecodeDirectoryPage(m_exchange.Reply(), m_query);
        m_exchange.Cancel();
        if (!page || page->result != DirectoryResult::Accepted ||
            m_pages.size() + page->listings.size() > kDirectoryCapacity) {
            fail();
        } else {
            const auto next = page->next;
            AcceptDirectoryPage(std::move(*page), now_ms);
            if (!next.empty()) {
                m_query.after = next;
                request();
            }
        }
        return;
    }
    if (Within(m_directory_ms, now_ms, kDirectoryRefreshMs))
        return;
    m_directory_ms = now_ms;
    m_pages.clear();
    m_query = {.local = m_config.local, .after = {}};
    request();
}

void ServerBrowser::AcceptDirectoryPage(DirectoryPage page, std::uint64_t now_ms) {
    const bool complete = page.next.empty();
    std::ranges::move(page.listings, std::back_inserter(m_pages));
    if (!complete)
        return;
    m_directory_status = DirectoryStatus::Available;
    // A complete answer also proves which servers have left.
    for (auto& [endpoint, row] : m_rows)
        row.directory_ms.reset();
    for (auto& listing : m_pages) {
        const auto endpoint = ParseIpv4Endpoint(listing.server.endpoint);
        if (!endpoint || !IsLocalNetworkAddress(endpoint->address))
            continue;
        auto& row = m_rows[listing.server.endpoint];
        row.directory_ms = now_ms;
        row.directory_probe = listing.probe;
        // The server's own beacon or reply is fresher than its last registration.
        if (!row.lan_ms && !Within(row.reply_ms, now_ms, kReplyStaleMs))
            row.server = std::move(listing.server);
    }
    m_pages.clear();
}

void ServerBrowser::ReceiveReplies(std::uint64_t now_ms) {
    std::array<char, kDiscoveryProbeBytes + 1> buffer{};
    for (unsigned i = 0; i < kDatagramsPerPoll; ++i) {
        const auto read = m_probe_socket.ReceiveFrom(buffer);
        if (read.status == SocketStatus::Skipped)
            continue;
        if (read.status != SocketStatus::Ready)
            return;
        const auto found = m_rows.find(FormatIpv4Endpoint(read.source));
        if (found == m_rows.end())
            continue;
        auto& row = found->second;
        auto server =
            DecodeDiscoveryProbeReply({buffer.data(), read.size}, row.nonce, found->first);
        if (!server)
            continue;
        row.server = std::move(*server);
        row.ping_ms = static_cast<std::uint32_t>(now_ms - *row.probed_ms);
        row.reply_ms = now_ms;
        row.nonce.clear();
        row.misses = 0;
    }
}

void ServerBrowser::Expire(std::uint64_t now_ms) {
    for (auto& [endpoint, row] : m_rows) {
        if (!Within(row.lan_ms, now_ms, kLanLifetimeMs))
            row.lan_ms.reset();
        if (!Within(row.directory_ms, now_ms, kDirectoryLifetimeMs))
            row.directory_ms.reset();
        if (!row.nonce.empty() && !Within(row.probed_ms, now_ms, kDiscoveryTimeoutMs)) {
            row.nonce.clear();
            row.ping_ms.reset();
            // One lost datagram is common. Ask again at once before reporting a failure.
            if (++row.misses < kMissesUntilUnreachable)
                row.probed_ms.reset();
        }
    }
    std::erase_if(m_rows, [](const auto& entry) {
        const auto& row = entry.second;
        return !row.direct && !row.lan_ms && !row.directory_ms;
    });
}

void ServerBrowser::SendProbes(std::uint64_t now_ms) {
    if (Within(m_probe_ms, now_ms, kProbeBatchMs))
        return;
    m_probe_ms = now_ms;
    unsigned sent = 0;
    for (auto& [endpoint, row] : m_rows) {
        if (!row.nonce.empty() || Within(row.probed_ms, now_ms, kProbeIntervalMs))
            continue;
        const auto target = ParseIpv4Endpoint(endpoint);
        auto nonce = RandomDiscoveryNonce();
        if (!target || nonce.empty())
            continue;
        // A refused send ends the same way as a lost reply.
        (void)m_probe_socket.SendTo(EncodeDiscoveryProbe(nonce), *target);
        row.nonce = std::move(nonce);
        row.probed_ms = now_ms;
        if (++sent == kProbesPerBatch)
            return;
    }
}

ServerPresence ServerBrowser::Presence(const Row& row, std::uint64_t now_ms) const {
    if (row.misses >= kMissesUntilUnreachable)
        return ServerPresence::Unreachable;
    const bool on_lan = Within(row.lan_ms, now_ms, kLanStaleMs);
    const bool replied = Within(row.reply_ms, now_ms, kReplyStaleMs);
    if (on_lan)
        return ServerPresence::Online;
    // A host that stopped its beacons is leaving, even if it answered a moment ago.
    if (row.lan_ms && !row.directory_ms && !row.direct)
        return ServerPresence::Stale;
    if (row.directory_ms && !Within(row.directory_ms, now_ms, kDirectoryStaleMs) && !replied)
        return ServerPresence::Stale;
    if (replied)
        return ServerPresence::Online;
    if (row.directory_ms && row.directory_probe == ProbeStatus::Unreachable)
        return ServerPresence::Unreachable;
    return row.reply_ms ? ServerPresence::Stale : ServerPresence::Checking;
}

void ServerBrowser::BuildView(std::uint64_t now_ms) {
    m_view.clear();
    m_view.reserve(m_rows.size());
    for (const auto& [endpoint, row] : m_rows) {
        BrowserServer view;
        view.server = row.server;
        view.on_lan = row.lan_ms.has_value();
        view.in_directory = row.directory_ms.has_value();
        view.direct = row.direct;
        view.presence = Presence(row, now_ms);
        view.ping_ms = row.ping_ms;
        if (row.server.max_players != 0) {
            view.mismatch = CompareDiscoveryIdentity(m_config.local, row.server.identity);
            view.compatible = view.mismatch == ServerMismatch::None;
            view.full = row.server.players == row.server.max_players;
        }
        m_view.push_back(std::move(view));
    }
}

} // namespace Luminumbra::Net
