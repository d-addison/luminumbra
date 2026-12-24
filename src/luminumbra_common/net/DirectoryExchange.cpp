#include "DirectoryExchange.h"
#include "DiscoveryWire.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <utility>

namespace Luminumbra::Net {
namespace {

std::optional<ProbeStatus> ReadProbe(std::string_view text) {
    if (text == "unknown")
        return ProbeStatus::Unknown;
    if (text == "reachable")
        return ProbeStatus::Reachable;
    if (text == "unreachable")
        return ProbeStatus::Unreachable;
    if (text == "mismatch")
        return ProbeStatus::Mismatch;
    return std::nullopt;
}

std::optional<ServerListing> ReadListing(std::string_view line, const DirectoryQuery& query) {
    using DiscoveryWire::Take;
    const auto probe = ReadProbe(Take(line));
    const auto compatible = Take(line);
    const auto room = Take(line);
    if (!probe || (compatible != "compatible" && compatible != "incompatible") ||
        (room != "open" && room != "full"))
        return std::nullopt;
    auto server = DecodeBeacon(line);
    if (!server)
        return std::nullopt;
    ServerListing listing;
    listing.probe = *probe;
    listing.compatible = CompatibleListing(query.local, server->identity, *probe);
    listing.full = server->players == server->max_players;
    listing.server = std::move(*server);
    return listing;
}

} // namespace

bool DirectoryExchange::Start(const Ipv4Endpoint& directory,
                              std::string request,
                              std::uint64_t now_ms) {
    Cancel();
    if (request.empty() || request.size() > kDirectoryRequestBytes)
        return false;
    m_socket = DiscoverySocket::Connect(directory);
    if (!m_socket)
        return false;
    m_request = std::move(request);
    m_started_ms = now_ms;
    m_state = State::Running;
    return true;
}

DirectoryExchange::State DirectoryExchange::Finish(State state) {
    m_socket.Close();
    // A publication carries a credential, so do not keep it after use.
    std::ranges::fill(m_request, '\0');
    m_request.clear();
    m_sent = 0;
    m_state = state;
    return state;
}

void DirectoryExchange::Cancel() {
    m_reply.clear();
    Finish(State::Idle);
}

DirectoryExchange::State DirectoryExchange::Poll(std::uint64_t now_ms) {
    if (m_state != State::Running)
        return m_state;
    if (now_ms < m_started_ms || now_ms - m_started_ms >= kDiscoveryTimeoutMs)
        return Finish(State::Failed);
    std::array<SocketWait, 1> wait{};
    wait[0].socket = &m_socket;
    wait[0].want_read = m_sent == m_request.size();
    wait[0].want_write = !wait[0].want_read;
    if (!WaitForSockets(wait, std::chrono::milliseconds(0)) || wait[0].failed)
        return Finish(State::Failed);
    if (wait[0].writable) {
        const auto sent = m_socket.Send(std::string_view(m_request).substr(m_sent));
        if (sent.status == SocketStatus::Closed)
            return Finish(State::Failed);
        m_sent += sent.size;
    }
    if (!wait[0].readable)
        return m_state;
    std::array<char, 4096> buffer{};
    // One byte past the limit is enough to recognise an oversized reply.
    for (std::size_t i = 0; i <= kDirectoryReplyBytes / buffer.size(); ++i) {
        const auto read = m_socket.Receive(buffer);
        if (read.status == SocketStatus::Empty)
            return m_state;
        if (read.status != SocketStatus::Ready)
            return Finish(m_reply.empty() || m_reply.back() != '\n' ? State::Failed : State::Done);
        if (read.size > kDirectoryReplyBytes - m_reply.size())
            return Finish(State::Failed);
        m_reply.append(buffer.data(), read.size);
    }
    return m_state;
}

std::optional<DirectoryResult> DecodeDirectoryResult(std::string_view reply) {
    constexpr std::array<std::pair<std::string_view, DirectoryResult>, 6> results{{
        {"OK\n", DirectoryResult::Accepted},
        {"INVALID\n", DirectoryResult::Invalid},
        {"UNAUTHORIZED\n", DirectoryResult::Unauthorized},
        {"EXPIRED\n", DirectoryResult::Expired},
        {"CAPACITY\n", DirectoryResult::Capacity},
        {"LIMIT\n", DirectoryResult::RateLimited},
    }};
    for (const auto& [text, result] : results) {
        if (reply == text)
            return result;
    }
    return std::nullopt;
}

std::optional<DirectoryPage> DecodeDirectoryPage(std::string_view reply,
                                                 const DirectoryQuery& query) {
    using DiscoveryWire::Take;
    if (reply.size() > kDirectoryReplyBytes)
        return std::nullopt;
    DirectoryPage page;
    if (const auto refused = DecodeDirectoryResult(reply)) {
        if (*refused == DirectoryResult::Accepted)
            return std::nullopt;
        page.result = *refused;
        return page;
    }
    auto header = Take(reply, '\n');
    if (Take(header) != "OK" || header.empty())
        return std::nullopt;
    std::string_view previous = query.after;
    while (!reply.empty()) {
        const auto end = reply.find('\n');
        if (end == std::string_view::npos || page.listings.size() == query.limit)
            return std::nullopt;
        auto listing = ReadListing(reply.substr(0, end + 1), query);
        reply.remove_prefix(end + 1);
        if (!listing || (!previous.empty() && listing->server.endpoint <= previous) ||
            (query.compatible_only && !listing->compatible))
            return std::nullopt;
        page.listings.push_back(std::move(*listing));
        previous = page.listings.back().server.endpoint;
    }
    // A cursor must advance, or a hostile directory could page a client forever.
    if (header != "-") {
        if (page.listings.empty() || header != page.listings.back().server.endpoint)
            return std::nullopt;
        page.next = header;
    }
    page.result = DirectoryResult::Accepted;
    return page;
}

} // namespace Luminumbra::Net
