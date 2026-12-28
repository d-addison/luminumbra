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

inline constexpr std::size_t kMaxBeaconBytes = 496;
inline constexpr std::size_t kMaxServerNameBytes = 64;
inline constexpr std::size_t kMaxWorldNameBytes = 40;
inline constexpr std::size_t kMaxLanHosts = 128;
inline constexpr std::uint64_t kLanLifetimeMs = 6000;
inline constexpr std::uint64_t kBeaconIntervalMs = 2000;
inline constexpr std::uint16_t kLanDiscoveryPort = 27841;

// Only the public fields that decide admission, which still checks the live Hello. Use
// CompareDiscoveryIdentity for compatibility: equality also compares the patch version.
struct DiscoveryIdentity {
    std::uint16_t protocol_version = kLockstepProtocolVersion;
    std::uint64_t seed = 0;
    std::uint16_t tick_rate_hz = 30;
    std::string preset;
    std::string system_config_identity;
    std::string preset_content_hash;
    // Engine version, replication version, mod set and rock kit.
    SessionProtocol protocol = {};

    bool operator==(const DiscoveryIdentity&) const = default;
};

[[nodiscard]] DiscoveryIdentity PublicIdentity(const HelloMsg& hello);

// The first difference that admission would refuse. World covers seed, preset and content,
// which a client can still match by loading the advertised world.
enum class ServerMismatch {
    None,
    Protocol, // Lockstep, replication or engine version.
    Mods,
    RockKit, // Another rock content pack, or a pack on one side only.
    TickRate,
    Configuration,
    World
};

[[nodiscard]] ServerMismatch CompareDiscoveryIdentity(const DiscoveryIdentity& local,
                                                      const DiscoveryIdentity& server);

// A server can have room and still admit only the players it already knows.
enum class ServerAdmission {
    AcceptingNew,
    ReturningOnly
};

// Who occupies a server now. Bots are the players that the server itself controls.
struct ServerPopulation {
    std::uint32_t players = 0;
    std::uint32_t max_players = 0;
    std::uint32_t bots = 0;
    ServerAdmission admission = ServerAdmission::AcceptingNew;
};

// Text and counts are the server's own unverified claims.
struct ServerAdvertisement {
    std::string endpoint;
    std::string name;
    // Includes bots.
    std::uint16_t players = 0;
    std::uint16_t max_players = 0;
    DiscoveryIdentity identity;
    std::string world;
    std::uint16_t bots = 0;
    ServerAdmission admission = ServerAdmission::AcceptingNew;

    [[nodiscard]] std::uint16_t Humans() const {
        return static_cast<std::uint16_t>(players - bots);
    }

    bool operator==(const ServerAdvertisement&) const = default;
};

// Printable UTF-8 of 1 to `limit` bytes, without controls, line separators, bidi overrides
// or spaces at either end.
[[nodiscard]] bool ValidDiscoveryText(std::string_view text, std::size_t limit);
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
