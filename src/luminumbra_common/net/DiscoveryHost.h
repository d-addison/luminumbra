#pragma once

#include "DirectoryExchange.h"
#include "DirectoryService.h"
#include "DiscoveryBudget.h"
#include "DiscoverySocket.h"
#include "ServerDiscovery.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace Luminumbra::Net {

struct DiscoveryHostConfig {
    std::string name;
    // The name in the hosted world's metadata.
    std::string world;
    // The game listener. An address of kIpv4Any means every local interface.
    Ipv4Endpoint listener;
    // Limits discovery to one of the machine's addresses.
    std::uint32_t interface_address = kIpv4Any;

    bool announce_lan = false;
    std::uint16_t lan_port = kLanDiscoveryPort;

    std::optional<Ipv4Endpoint> directory;
    std::string directory_token;
    // The backend protocol is plaintext. A directory on another machine needs this consent.
    bool allow_plaintext_token = false;
};

struct DiscoveryHostStats {
    std::uint64_t beacons_sent = 0;
    std::uint64_t probes_answered = 0;
    std::uint64_t directory_accepted = 0;
    std::uint64_t directory_failed = 0;
};

// Publishes one game server. It opens no socket until Start and never blocks in Poll.
class DiscoveryHost {
public:
    // Returns an empty string on success, or a reason without credentials.
    [[nodiscard]] std::string Start(DiscoveryHostConfig config, std::uint64_t now_ms);
    void Stop();
    [[nodiscard]] bool Active() const {
        return m_active;
    }
    void Poll(const ServerPopulation& population,
              const DiscoveryIdentity& identity,
              std::uint64_t now_ms);
    [[nodiscard]] const DiscoveryHostStats& Stats() const {
        return m_stats;
    }

private:
    struct Station {
        std::uint32_t address = 0;
        DiscoverySocket responder;
        DiscoverySocket beacon;
    };

    [[nodiscard]] std::vector<std::uint32_t> Addresses() const;
    [[nodiscard]] std::optional<Station> OpenStation(std::uint32_t address) const;
    [[nodiscard]] std::string Endpoint(std::uint32_t address) const;
    void RefreshStations(std::uint64_t now_ms);
    void AnswerProbes(ServerAdvertisement& server, std::uint64_t now_ms);
    void SendBeacons(ServerAdvertisement& server, std::uint64_t now_ms);
    void PollDirectory(ServerAdvertisement& server, std::uint64_t now_ms);

    bool m_active = false;
    DiscoveryHostConfig m_config;
    std::vector<Station> m_stations;
    std::uint64_t m_stations_ms = 0;
    std::optional<std::uint64_t> m_beacon_ms;
    DiscoveryBudget m_probes{1000, 8, 64};
    DirectoryPublisher m_publisher;
    DirectoryExchange m_exchange;
    std::uint64_t m_sequence = 0;
    DiscoveryHostStats m_stats;
};

} // namespace Luminumbra::Net
