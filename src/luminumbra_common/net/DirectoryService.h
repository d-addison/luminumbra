#pragma once

#include "ServerDiscovery.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Net {

inline constexpr std::size_t kDirectoryCapacity = 256;
inline constexpr std::size_t kDirectoryPageLimit = 32;
inline constexpr std::size_t kDirectoryRequestBytes = 544;
inline constexpr std::size_t kDiscoveryProbeBytes = 512;
inline constexpr std::uint64_t kDirectoryLifetimeMs = 30000;
inline constexpr std::uint64_t kDirectoryRefreshMs = 10000;
inline constexpr std::uint64_t kDiscoveryTimeoutMs = 3000;

enum class DirectoryAction {
    Register,
    Heartbeat
};

struct DirectoryAttempt {
    DirectoryAction action = DirectoryAction::Register;
    std::uint64_t sequence = 0;
};

// Poll offers at most one job to a separate network worker. Dropped jobs time out locally.
class DirectoryPublisher {
public:
    void SetEnabled(bool enabled);
    [[nodiscard]] std::optional<DirectoryAttempt> Poll(std::uint64_t now_ms);
    void Complete(std::uint64_t sequence, bool accepted, std::uint64_t now_ms);

private:
    bool m_enabled = false;
    bool m_pending = false;
    bool m_registered = false;
    std::uint64_t m_sequence = 0;
    std::optional<std::uint64_t> m_sent_ms;
};

enum class DirectoryResult {
    Accepted,
    Invalid,
    Unauthorized,
    Expired,
    Capacity,
    RateLimited
};
enum class ProbeStatus {
    Unknown,
    Reachable,
    Unreachable,
    Mismatch
};

struct DirectoryQuery {
    DiscoveryIdentity local;
    bool compatible_only = false;
    std::size_t limit = kDirectoryPageLimit;
    std::string after;
};

struct ServerListing {
    ServerAdvertisement server;
    ProbeStatus probe = ProbeStatus::Unknown;
    bool compatible = false;
    bool full = false;
};

struct DirectoryPage {
    DirectoryResult result = DirectoryResult::Invalid;
    std::vector<ServerListing> listings;
    std::string next;
};

// Publication lines contain a bearer credential. Send only to the configured TLS peer.
// Both encoders return an empty string for invalid input.
[[nodiscard]] std::string EncodeDirectoryPublication(DirectoryAction action,
                                                     const ServerAdvertisement& server,
                                                     std::string_view token);
[[nodiscard]] std::string EncodeDirectoryQuery(const DirectoryQuery& query);

// The one compatibility rule for directory answers and client rows.
[[nodiscard]] bool CompatibleListing(const DiscoveryIdentity& local,
                                     const DiscoveryIdentity& server,
                                     ProbeStatus probe);

// The nonce is 32 lowercase hex digits. Invalid input encodes as empty.
[[nodiscard]] std::string EncodeDiscoveryProbe(std::string_view nonce);
// Accepts only the outstanding nonce and an advertisement for the replying endpoint.
[[nodiscard]] std::optional<ServerAdvertisement> DecodeDiscoveryProbeReply(
    std::string_view reply, std::string_view nonce, std::string_view source);

// A challenge is padded to avoid reflecting more UDP bytes than the sender supplied.
[[nodiscard]] std::string AnswerDiscoveryProbe(std::string_view challenge,
                                               const ServerAdvertisement& server);

struct DirectoryProbe {
    std::string endpoint;
    std::string challenge;
};

// Single-owner event loop. All times are local monotonic milliseconds.
// Only the operator provisions endpoints. No request can create or rotate a credential.
class DirectoryService {
public:
    bool Provision(std::string_view endpoint, std::string_view token);
    DirectoryResult Publish(DirectoryAction action,
                            const ServerAdvertisement& server,
                            std::string_view token,
                            std::uint64_t now_ms);
    [[nodiscard]] DirectoryPage Query(const DirectoryQuery& query, std::uint64_t now_ms);
    void Prune(std::uint64_t now_ms);

    // Supply a fresh random 128-bit nonce in lowercase hex for each outbound job.
    [[nodiscard]] std::optional<DirectoryProbe> TakeProbe(std::string_view nonce,
                                                          std::uint64_t now_ms);
    bool AcceptProbe(std::string_view source, std::string_view reply, std::uint64_t now_ms);

    // One bounded line over a confidential transport. Replies contain public data only.
    [[nodiscard]] std::string HandleRequest(std::string_view request, std::uint64_t now_ms);

private:
    struct DirectoryLease {
        ServerAdvertisement server;
        std::uint64_t renewed_ms = 0;
        ProbeStatus probe = ProbeStatus::Unknown;
        std::string nonce;
        std::optional<std::uint64_t> probed_ms;
    };

    struct DirectoryBudget {
        std::uint64_t second = 0;
        std::size_t used = 0;
        bool Consume(std::uint64_t now_ms, std::size_t limit);
    };

    std::map<std::string, std::string, std::less<>> m_credentials;
    std::map<std::string, DirectoryLease, std::less<>> m_leases;
    DirectoryBudget m_requests;
    DirectoryBudget m_reads;
    DirectoryBudget m_writes;
    std::uint64_t m_now = 0;
};

} // namespace Luminumbra::Net
