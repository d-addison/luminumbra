#pragma once

#include "LockstepSession.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Net {

inline constexpr std::size_t kMaxBeaconBytes = 448;
inline constexpr std::size_t kMaxLanHosts = 128;
inline constexpr std::uint64_t kLanLifetimeMs = 6000;
inline constexpr std::uint64_t kBeaconIntervalMs = 2000;
inline constexpr std::uint16_t kLanDiscoveryPort = 27841;

// Only the public fields used by HelloMatches. Admission still checks the live Hello.
struct DiscoveryIdentity {
    std::uint16_t protocol_version = kLockstepProtocolVersion;
    std::uint64_t seed = 0;
    std::uint16_t tick_rate_hz = 30;
    std::string preset;
    std::string system_config_identity;
    std::string preset_content_hash;

    bool operator==(const DiscoveryIdentity&) const = default;
};

[[nodiscard]] DiscoveryIdentity PublicIdentity(const HelloMsg& hello);

struct ServerAdvertisement {
    std::string endpoint;
    std::string name;
    std::uint16_t players = 0;
    std::uint16_t max_players = 0;
    DiscoveryIdentity identity;

    bool operator==(const ServerAdvertisement&) const = default;
};

[[nodiscard]] bool ValidDiscoveryEndpoint(std::string_view endpoint);
[[nodiscard]] bool ValidAdvertisement(const ServerAdvertisement& server);
// One complete datagram, including its terminating LF. Invalid input encodes as empty.
[[nodiscard]] std::string EncodeBeacon(const ServerAdvertisement& server);
[[nodiscard]] std::optional<ServerAdvertisement> DecodeBeacon(std::string_view datagram);

// Supply local monotonic milliseconds, independent of simulation ticks.
class LanDiscovery {
public:
    bool Observe(std::string_view datagram, std::string_view source_ipv4, std::uint64_t now_ms);
    void Prune(std::uint64_t now_ms);
    // Time of the last valid beacon for a host that has not expired.
    [[nodiscard]] std::optional<std::uint64_t> LastHeardMs(const std::string& endpoint) const;
    [[nodiscard]] std::vector<ServerAdvertisement> Snapshot(std::uint64_t now_ms);

private:
    struct LanObservation {
        ServerAdvertisement server;
        std::uint64_t received_ms = 0;
    };
    std::map<std::string, LanObservation> m_hosts;
    std::uint64_t m_now = 0;
};

} // namespace Luminumbra::Net
