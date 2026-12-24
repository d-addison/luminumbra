#pragma once

#include "DirectoryExchange.h"
#include "DirectoryService.h"
#include "DiscoveryBudget.h"
#include "DiscoverySocket.h"
#include "ServerDiscovery.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Net {

inline constexpr std::size_t kMaxDirectServers = 64;

struct ServerBrowserConfig {
    // The Hello this client would send. Rows are compared with it.
    DiscoveryIdentity local;
    bool lan = true;
    std::uint16_t lan_port = kLanDiscoveryPort;
    std::optional<Ipv4Endpoint> directory;
};

enum class ServerPresence {
    Checking, // Listed, but not yet confirmed by a beacon or a reply.
    Online,
    Stale, // Its last source has gone quiet and the row will soon expire.
    Unreachable
};

// The first difference that admission would refuse. World covers seed, preset and content,
// which a client can still match by loading the advertised world.
enum class ServerMismatch {
    None,
    Protocol,
    TickRate,
    Configuration,
    World
};

enum class DirectoryStatus {
    Off,
    Loading,
    Available,
    Unavailable
};

struct BrowserServer {
    // Names, counts, admission and identity have no meaning while max_players is zero: the
    // server has not been heard yet.
    ServerAdvertisement server;
    bool on_lan = false;
    bool in_directory = false;
    bool direct = false;
    ServerPresence presence = ServerPresence::Checking;
    ServerMismatch mismatch = ServerMismatch::None;
    bool compatible = false;
    bool full = false;
    std::optional<std::uint32_t> ping_ms;
};

// Finds servers on the local network for a game browser screen. Nothing is sent or received
// before Start or after Stop. Poll never blocks, so call it once per frame. Rows are
// untrusted public claims: show server and world names as plain text and let the live Hello decide
// admission.
class ServerBrowser {
public:
    // False when no socket could be opened or the configuration is unusable.
    bool Start(ServerBrowserConfig config);
    void Stop();
    [[nodiscard]] bool Running() const {
        return m_running;
    }
    void Poll(std::uint64_t now_ms);

    // Asks the directory and every row again. Repeated calls coalesce to one per second.
    void Refresh();

    // Watches a typed, favourite or recent local endpoint until it is removed or Stop.
    bool AddDirect(std::string_view endpoint);
    void RemoveDirect(std::string_view endpoint);

    // Rows in endpoint order, brought up to date by Poll ten times a second.
    [[nodiscard]] const std::vector<BrowserServer>& Servers() const {
        return m_view;
    }
    [[nodiscard]] DirectoryStatus Directory() const {
        return m_directory_status;
    }
    // False when another program holds the beacon port. Other sources keep working.
    [[nodiscard]] bool LanAvailable() const {
        return static_cast<bool>(m_lan_socket);
    }

private:
    struct Row {
        ServerAdvertisement server;
        std::optional<std::uint64_t> lan_ms;
        std::optional<std::uint64_t> directory_ms;
        std::optional<std::uint64_t> reply_ms;
        std::optional<std::uint64_t> probed_ms;
        std::string nonce;
        unsigned misses = 0;
        ProbeStatus directory_probe = ProbeStatus::Unknown;
        std::optional<std::uint32_t> ping_ms;
        bool direct = false;
    };

    void PollLan(std::uint64_t now_ms);
    void PollDirectory(std::uint64_t now_ms);
    void AcceptDirectoryPage(DirectoryPage page, std::uint64_t now_ms);
    void ReceiveReplies(std::uint64_t now_ms);
    void SendProbes(std::uint64_t now_ms);
    void Expire(std::uint64_t now_ms);
    void BuildView(std::uint64_t now_ms);
    [[nodiscard]] ServerPresence Presence(const Row& row, std::uint64_t now_ms) const;

    bool m_running = false;
    ServerBrowserConfig m_config;
    DiscoverySocket m_lan_socket;
    DiscoverySocket m_probe_socket;
    DiscoveryBudget m_beacons{kBeaconIntervalMs, 8, 256};
    LanDiscovery m_lan;
    std::map<std::string, Row, std::less<>> m_rows;
    std::vector<BrowserServer> m_view;

    DirectoryExchange m_exchange;
    DirectoryQuery m_query;
    DirectoryStatus m_directory_status = DirectoryStatus::Off;
    std::vector<ServerListing> m_pages;
    std::optional<std::uint64_t> m_directory_ms;
    std::optional<std::uint64_t> m_probe_ms;
    std::optional<std::uint64_t> m_refresh_ms;
    std::optional<std::uint64_t> m_view_ms;
    bool m_refresh = false;
};

[[nodiscard]] ServerMismatch CompareDiscoveryIdentity(const DiscoveryIdentity& local,
                                                      const DiscoveryIdentity& server);

} // namespace Luminumbra::Net
