#include "ServerDiscovery.h"

#include "luminumbra_common/net/DiscoverySocket.h"
#include "luminumbra_common/net/ServerBrowser.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <utility>

namespace {

constexpr std::uint64_t kFindTimeoutMs = 15000;

// Reads one line of at most 64 characters. The reason never includes the contents.
std::string ReadToken(const std::filesystem::path& path, std::string& token) {
    std::error_code error;
#if !defined(_WIN32)
    using std::filesystem::perms;
    const auto permissions = std::filesystem::status(path, error).permissions();
    if (error)
        return "cannot be read";
    if ((permissions & (perms::group_all | perms::others_all)) != perms::none)
        return "must be readable only by its owner";
#endif
    std::ifstream input(path, std::ios::binary);
    char byte = 0;
    while (input.get(byte) && byte != '\n' && byte != '\r') {
        if (token.size() == 64)
            return "must hold one 64-digit token";
        token += byte;
    }
    return token.size() == 64 ? std::string() : "must hold one 64-digit token";
}

} // namespace

bool DiscoveryOptions::Parse(std::string_view flag,
                             const std::function<const char*()>& next,
                             bool& error) {
    const auto text = [&](std::string& target) {
        if (const char* value = next())
            target = value;
        return true;
    };
    if (flag == "--lan-announce") {
        announce_lan = true;
        return true;
    }
    if (flag == "--lan-discover") {
        find_lan_server = true;
        return true;
    }
    if (flag == "--directory-plaintext") {
        directory_plaintext = true;
        return true;
    }
    if (flag == "--server-name")
        return text(server_name);
    if (flag == "--world-name")
        return text(world_name);
    if (flag == "--discovery-interface")
        return text(interface_address);
    if (flag == "--directory")
        return text(directory);
    if (flag == "--directory-token-file")
        return text(directory_token_file);
    if (flag == "--discovery-port") {
        if (const char* value = next()) {
            const auto endpoint =
                Luminumbra::Net::ParseIpv4Endpoint(std::string("127.0.0.1:") + value);
            error = error || !endpoint;
            lan_port = endpoint ? endpoint->port : lan_port;
        }
        return true;
    }
    return false;
}

std::string DiscoveryOptions::Refusal(const ServerCliOptions& options) const {
    if ((Publishes() || find_lan_server) && (options.udp || options.steam))
        return "Discovery supports the TCP transport only";
    const bool lists = options.net_host && (options.server_mode || options.session);
    if (Publishes() && !lists)
        return "--lan-announce and --directory require --net-host with --server-mode or --session";
    if (find_lan_server && !options.net_join)
        return "--lan-discover requires --net-join";
    if (!world_name.empty()) {
        if (!lists || (options.session && !options.world_id.empty()))
            return "--world-name requires a new world and --net-host with --server-mode or "
                   "--session";
        if (!Luminumbra::Net::ValidDiscoveryText(world_name, Luminumbra::Net::kMaxWorldNameBytes))
            return "--world-name must be 1 to 40 bytes of printable UTF-8";
    }
    if (directory.empty() != directory_token_file.empty())
        return "--directory and --directory-token-file are used together";
    return {};
}

bool StartServerDiscovery(const ServerCliOptions& options,
                          const std::string& world_name,
                          std::uint16_t listen_port,
                          Luminumbra::Net::DiscoveryHost& discovery) {
    using namespace Luminumbra::Net;
    const auto& flags = options.discovery;
    if (!flags.Publishes())
        return true;
    const auto refuse = [](std::string_view reason) {
        LUMINUMBRA_CORE_ERROR("net-host discovery: {}", reason);
        return false;
    };
    DiscoveryHostConfig config;
    config.name = flags.server_name;
    config.world = world_name;
    config.listener.port = listen_port;
    config.announce_lan = flags.announce_lan;
    config.lan_port = flags.lan_port;
    config.allow_plaintext_token = flags.directory_plaintext;
    if (options.host != "0.0.0.0") {
        const auto address = ParseIpv4Address(options.host);
        if (!address)
            return refuse("--host must be an IPv4 address");
        config.listener.address = *address;
    }
    if (!flags.interface_address.empty()) {
        const auto address = ParseIpv4Address(flags.interface_address);
        if (!address)
            return refuse("--discovery-interface must be an IPv4 address");
        config.interface_address = *address;
    }
    if (!flags.directory.empty()) {
        config.directory = ParseIpv4Endpoint(flags.directory);
        if (!config.directory)
            return refuse("--directory must be IPv4:port");
        if (const auto reason = ReadToken(flags.directory_token_file, config.directory_token);
            !reason.empty())
            return refuse("--directory-token-file " + reason);
    }
    if (const auto reason = discovery.Start(std::move(config), DiscoveryNowMs()); !reason.empty())
        return refuse(reason);
    LUMINUMBRA_CORE_INFO("net-host discovery: LAN announcements {}, directory {}",
                         flags.announce_lan ? "on" : "off",
                         flags.directory.empty() ? "off" : flags.directory);
    return true;
}

void PollServerDiscovery(Luminumbra::Net::DiscoveryHost& discovery,
                         const Luminumbra::Net::ServerPopulation& population,
                         const Luminumbra::Net::HelloMsg& hello) {
    if (!discovery.Active())
        return;
    discovery.Poll(
        population, Luminumbra::Net::PublicIdentity(hello), Luminumbra::Net::DiscoveryNowMs());
}

bool FindLanServer(ServerCliOptions& options) {
    using namespace Luminumbra::Net;
    ServerBrowserConfig config;
    config.local = PublicIdentity(RuntimeHelloFrom(options));
    config.lan_port = options.discovery.lan_port;
    ServerBrowser browser;
    if (!browser.Start(std::move(config)) || !browser.LanAvailable()) {
        LUMINUMBRA_CORE_ERROR("net-join discovery: cannot listen on UDP {}",
                              options.discovery.lan_port);
        return false;
    }
    const auto started = DiscoveryNowMs();
    for (auto now = started; now - started < kFindTimeoutMs; now = DiscoveryNowMs()) {
        browser.Poll(now);
        for (const auto& row : browser.Servers()) {
            // A reply proves the endpoint answers, not only that something names it.
            // This program keeps no credential, so it always joins as a new player.
            if (!row.compatible || row.full || !row.ping_ms ||
                row.server.admission != ServerAdmission::AcceptingNew)
                continue;
            const auto endpoint = ParseIpv4Endpoint(row.server.endpoint);
            if (!endpoint)
                continue;
            options.host = FormatIpv4Address(endpoint->address);
            options.port = endpoint->port;
            LUMINUMBRA_CORE_INFO("net-join discovery: found {}", row.server.endpoint);
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::string seen;
    for (const auto& row : browser.Servers())
        seen += ' ' + row.server.endpoint +
                (!row.compatible                                          ? "=incompatible"
                 : row.full                                               ? "=full"
                 : row.server.admission == ServerAdmission::ReturningOnly ? "=returning-only"
                                                                          : "=no-reply");
    LUMINUMBRA_CORE_ERROR("net-join discovery: no compatible server with room on the local "
                          "network; seen:{}",
                          seen.empty() ? " none" : seen);
    return false;
}
