#include "DirectoryService.h"
#include "DiscoveryWire.h"
#include "ServerDiscovery.h"

#include <algorithm>
#include <utility>

namespace Luminumbra::Net {
namespace {
bool Hex(std::string_view text, std::size_t size) {
    return text.size() == size &&
           text.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

bool TokenMatches(std::string_view expected, std::string_view supplied) {
    if (supplied.size() != expected.size())
        return false;
    // Compare every byte even on an early mismatch.
    unsigned difference = 0;
    for (std::size_t i = 0; i < expected.size(); ++i)
        difference |=
            static_cast<unsigned char>(expected[i]) ^ static_cast<unsigned char>(supplied[i]);
    return difference == 0;
}

bool ValidQuery(const DirectoryQuery& query) {
    return query.limit > 0 && query.limit <= kDirectoryPageLimit &&
           (query.after.empty() || ValidDiscoveryEndpoint(query.after)) &&
           DiscoveryWire::ValidIdentity(query.local);
}

std::string_view ResultText(DirectoryResult result) {
    switch (result) {
        case DirectoryResult::Accepted:
            return "OK";
        case DirectoryResult::Invalid:
            return "INVALID";
        case DirectoryResult::Unauthorized:
            return "UNAUTHORIZED";
        case DirectoryResult::Expired:
            return "EXPIRED";
        case DirectoryResult::Capacity:
            return "CAPACITY";
        case DirectoryResult::RateLimited:
            return "LIMIT";
    }
    return "INVALID";
}

std::string_view ProbeText(ProbeStatus probe) {
    switch (probe) {
        case ProbeStatus::Unknown:
            return "unknown";
        case ProbeStatus::Reachable:
            return "reachable";
        case ProbeStatus::Unreachable:
            return "unreachable";
        case ProbeStatus::Mismatch:
            return "mismatch";
    }
    return "unknown";
}

std::string EncodePage(const DirectoryPage& page) {
    if (page.result != DirectoryResult::Accepted)
        return std::string(ResultText(page.result)) + '\n';
    std::string output = "OK\t";
    output += page.next.empty() ? "-" : page.next;
    output += '\n';
    for (const auto& row : page.listings) {
        output += ProbeText(row.probe);
        output += row.compatible ? "\tcompatible" : "\tincompatible";
        output += row.full ? "\tfull\t" : "\topen\t";
        output += EncodeBeacon(row.server);
    }
    return output;
}
} // namespace

std::string EncodeDirectoryPublication(DirectoryAction action,
                                       const ServerAdvertisement& server,
                                       std::string_view token) {
    if (!Hex(token, 64))
        return {};
    const auto beacon = EncodeBeacon(server);
    if (beacon.empty() || beacon.find(token) != std::string::npos)
        return {};
    std::string request = action == DirectoryAction::Register ? "REGISTER\t" : "HEARTBEAT\t";
    request += token;
    request += '\t';
    request += beacon;
    return request;
}

std::string EncodeDirectoryQuery(const DirectoryQuery& query) {
    if (!ValidQuery(query))
        return {};
    std::string request = "LIST\t";
    request += std::to_string(query.limit);
    request += '\t';
    request += query.after.empty() ? "-" : query.after;
    request += query.compatible_only ? "\tcompatible\t" : "\tall\t";
    request += DiscoveryWire::WriteIdentity(query.local);
    request += '\n';
    return request;
}

void DirectoryPublisher::SetEnabled(bool enabled) {
    if (enabled == m_enabled)
        return;
    m_enabled = enabled;
    m_pending = false;
    m_registered = false;
    m_sent_ms.reset();
}

std::optional<DirectoryAttempt> DirectoryPublisher::Poll(std::uint64_t now_ms) {
    if (!m_enabled)
        return std::nullopt;
    if (m_sent_ms) {
        if (now_ms < *m_sent_ms)
            return std::nullopt;
        const auto elapsed = now_ms - *m_sent_ms;
        if (m_pending && elapsed >= kDiscoveryTimeoutMs) {
            m_pending = false;
            m_registered = false;
        }
        if (elapsed < kDirectoryRefreshMs)
            return std::nullopt;
        if (elapsed >= kDirectoryLifetimeMs)
            m_registered = false;
    }
    m_sent_ms = now_ms;
    m_pending = true;
    return DirectoryAttempt{m_registered ? DirectoryAction::Heartbeat : DirectoryAction::Register,
                            ++m_sequence};
}

void DirectoryPublisher::Complete(std::uint64_t sequence, bool accepted, std::uint64_t now_ms) {
    if (!m_pending || sequence != m_sequence || !m_sent_ms || now_ms < *m_sent_ms)
        return;
    m_pending = false;
    m_registered = accepted && now_ms - *m_sent_ms < kDiscoveryTimeoutMs;
}

bool DirectoryService::DirectoryBudget::Consume(std::uint64_t now_ms, std::size_t limit) {
    if (second != now_ms / 1000) {
        second = now_ms / 1000;
        used = 0;
    }
    if (used >= limit)
        return false;
    ++used;
    return true;
}

bool DirectoryService::Provision(std::string_view endpoint, std::string_view token) {
    if (!ValidDiscoveryEndpoint(endpoint) || !Hex(token, 64) ||
        m_credentials.size() >= 2 * kDirectoryCapacity)
        return false;
    for (const auto& credential : m_credentials) {
        if (TokenMatches(credential.second, token))
            return false;
    }
    return m_credentials.emplace(endpoint, token).second;
}

void DirectoryService::Prune(std::uint64_t now_ms) {
    m_now = std::max(m_now, now_ms);
    std::erase_if(m_leases, [this](const auto& entry) {
        return m_now - entry.second.renewed_ms >= kDirectoryLifetimeMs;
    });
    for (auto& entry : m_leases) {
        auto& lease = entry.second;
        if (!lease.nonce.empty() && lease.probed_ms &&
            m_now - *lease.probed_ms >= kDiscoveryTimeoutMs) {
            lease.nonce.clear();
            lease.probe = ProbeStatus::Unreachable;
        }
    }
}

DirectoryResult DirectoryService::Publish(DirectoryAction action,
                                          const ServerAdvertisement& server,
                                          std::string_view token,
                                          std::uint64_t now_ms) {
    if (now_ms < m_now)
        return DirectoryResult::Invalid;
    m_now = now_ms;
    if (!m_writes.Consume(now_ms, 128))
        return DirectoryResult::RateLimited;
    if (!ValidAdvertisement(server))
        return DirectoryResult::Invalid;
    const auto credential = m_credentials.find(server.endpoint);
    if (credential == m_credentials.end() || !TokenMatches(credential->second, token))
        return DirectoryResult::Unauthorized;
    if (EncodeBeacon(server).find(token) != std::string::npos)
        return DirectoryResult::Invalid;
    Prune(now_ms);
    auto found = m_leases.find(server.endpoint);
    if (found == m_leases.end()) {
        if (action != DirectoryAction::Register)
            return DirectoryResult::Expired;
        if (m_leases.size() >= kDirectoryCapacity)
            return DirectoryResult::Capacity;
        found = m_leases.try_emplace(server.endpoint).first;
    }
    auto& lease = found->second;
    if (lease.server.identity != server.identity) {
        // Discard stale results without letting metadata changes bypass the probe interval.
        lease.probe = ProbeStatus::Unknown;
        lease.nonce.clear();
    }
    lease.server = server;
    lease.renewed_ms = now_ms;
    return DirectoryResult::Accepted;
}

DirectoryPage DirectoryService::Query(const DirectoryQuery& query, std::uint64_t now_ms) {
    DirectoryPage page;
    if (now_ms < m_now)
        return page;
    m_now = now_ms;
    if (!m_reads.Consume(now_ms, 64)) {
        page.result = DirectoryResult::RateLimited;
        return page;
    }
    if (!ValidQuery(query))
        return page;
    Prune(now_ms);
    page.result = DirectoryResult::Accepted;
    for (auto it = m_leases.upper_bound(query.after); it != m_leases.end(); ++it) {
        const auto& lease = it->second;
        const auto& server = lease.server;
        const bool compatible = CompatibleListing(query.local, server.identity, lease.probe);
        if (query.compatible_only && !compatible)
            continue;
        if (page.listings.size() == query.limit) {
            page.next = page.listings.back().server.endpoint;
            break;
        }
        page.listings.push_back(
            {server, lease.probe, compatible, server.players == server.max_players});
    }
    return page;
}

bool CompatibleListing(const DiscoveryIdentity& local,
                       const DiscoveryIdentity& server,
                       ProbeStatus probe) {
    return server == local && probe != ProbeStatus::Mismatch;
}

std::string EncodeDiscoveryProbe(std::string_view nonce) {
    if (!Hex(nonce, 32))
        return {};
    std::string challenge = "LUP1\t";
    challenge += nonce;
    challenge += '\t';
    challenge.resize(kDiscoveryProbeBytes, ' ');
    return challenge;
}

std::optional<ServerAdvertisement> DecodeDiscoveryProbeReply(std::string_view reply,
                                                             std::string_view nonce,
                                                             std::string_view source) {
    using DiscoveryWire::Take;
    if (reply.size() > kDiscoveryProbeBytes || Take(reply) != "LUR1" || nonce.empty() ||
        Take(reply) != nonce)
        return std::nullopt;
    auto observed = DecodeBeacon(reply);
    if (!observed || observed->endpoint != source)
        return std::nullopt;
    return observed;
}

std::string AnswerDiscoveryProbe(std::string_view challenge, const ServerAdvertisement& server) {
    using DiscoveryWire::Take;
    if (challenge.size() != kDiscoveryProbeBytes || Take(challenge) != "LUP1")
        return {};
    const auto nonce = Take(challenge);
    if (!Hex(nonce, 32) || challenge.find_first_not_of(' ') != std::string_view::npos)
        return {};
    const auto beacon = EncodeBeacon(server);
    if (beacon.empty())
        return {};
    return "LUR1\t" + std::string(nonce) + '\t' + beacon;
}

std::optional<DirectoryProbe> DirectoryService::TakeProbe(std::string_view nonce,
                                                          std::uint64_t now_ms) {
    if (now_ms < m_now || !Hex(nonce, 32))
        return std::nullopt;
    Prune(now_ms);
    for (auto& entry : m_leases) {
        auto& lease = entry.second;
        if (lease.probed_ms && now_ms - *lease.probed_ms < kDirectoryRefreshMs)
            continue;
        lease.probed_ms = now_ms;
        lease.nonce = nonce;
        return DirectoryProbe{entry.first, EncodeDiscoveryProbe(nonce)};
    }
    return std::nullopt;
}

bool DirectoryService::AcceptProbe(std::string_view source,
                                   std::string_view reply,
                                   std::uint64_t now_ms) {
    if (now_ms < m_now)
        return false;
    Prune(now_ms);
    const auto found = m_leases.find(source);
    if (found == m_leases.end())
        return false;
    const auto observed = DecodeDiscoveryProbeReply(reply, found->second.nonce, source);
    if (!observed)
        return false;
    auto& lease = found->second;
    lease.nonce.clear();
    lease.probe = observed->identity == lease.server.identity ? ProbeStatus::Reachable
                                                              : ProbeStatus::Mismatch;
    return true;
}

std::string DirectoryService::HandleRequest(std::string_view request, std::uint64_t now_ms) {
    using namespace DiscoveryWire;
    if (now_ms < m_now)
        return "INVALID\n";
    m_now = now_ms;
    if (!m_requests.Consume(now_ms, 256))
        return "LIMIT\n";
    if (request.empty() || request.size() > kDirectoryRequestBytes || request.back() != '\n')
        return "INVALID\n";
    const auto action = Take(request);
    if (action == "REGISTER" || action == "HEARTBEAT") {
        const auto token = Take(request);
        const auto server = DecodeBeacon(request);
        if (!server)
            return "INVALID\n";
        const auto operation =
            action == "REGISTER" ? DirectoryAction::Register : DirectoryAction::Heartbeat;
        return std::string(ResultText(Publish(operation, *server, token, now_ms))) + '\n';
    }
    if (action != "LIST")
        return "INVALID\n";
    request.remove_suffix(1);
    DirectoryQuery query;
    if (!Number(Take(request), query.limit))
        return "INVALID\n";
    const auto cursor = Take(request);
    if (cursor.empty())
        return "INVALID\n";
    if (cursor != "-")
        query.after = cursor;
    const auto filter = Take(request);
    if ((filter != "all" && filter != "compatible") || !ReadIdentity(request, query.local))
        return "INVALID\n";
    query.compatible_only = filter == "compatible";
    return EncodePage(Query(query, now_ms));
}

} // namespace Luminumbra::Net
