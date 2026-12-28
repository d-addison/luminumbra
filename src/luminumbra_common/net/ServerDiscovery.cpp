#include "ServerDiscovery.h"
#include "DiscoveryWire.h"
#include "LockstepSession.h"

#include <algorithm>
#include <utility>

namespace Luminumbra::Net {
bool ValidDiscoveryText(std::string_view name, std::size_t limit) {
    if (name.empty() || name.size() > limit || name.front() == ' ' || name.back() == ' ')
        return false;
    while (!name.empty()) {
        const auto lead = static_cast<unsigned char>(name.front());
        name.remove_prefix(1);
        if (lead < 0x20 || lead == 0x7f)
            return false;
        if (lead < 0x80)
            continue;
        if (lead < 0xc2 || lead > 0xf4)
            return false;
        const unsigned count = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
        if (name.size() < count)
            return false;
        std::uint32_t scalar = lead & (0x3fu >> count);
        for (unsigned i = 0; i < count; ++i) {
            const auto byte = static_cast<unsigned char>(name.front());
            name.remove_prefix(1);
            if ((byte & 0xc0u) != 0x80u)
                return false;
            scalar = (scalar << 6u) | (byte & 0x3fu);
        }
        // Reject C1 controls, overlong encodings, surrogates and out-of-range scalars.
        if (scalar < 0xa0 || (count == 2 && scalar < 0x800) || (count == 3 && scalar < 0x10000) ||
            (scalar >= 0xd800 && scalar <= 0xdfff) || scalar > 0x10ffff ||
            (scalar >= 0x2028 && scalar <= 0x202e) || (scalar >= 0x2066 && scalar <= 0x2069))
            return false;
    }
    return true;
}

namespace {
bool ValidLabel(std::string_view text, std::size_t limit) {
    constexpr std::string_view allowed =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-:";
    return !text.empty() && text.size() <= limit &&
           text.find_first_not_of(allowed) == std::string_view::npos;
}
} // namespace

DiscoveryIdentity PublicIdentity(const HelloMsg& hello) {
    return {hello.protocol_version,
            hello.seed,
            hello.tick_rate_hz,
            hello.preset,
            hello.system_config_identity,
            hello.preset_content_hash,
            hello.protocol};
}

ServerMismatch CompareDiscoveryIdentity(const DiscoveryIdentity& local,
                                        const DiscoveryIdentity& server) {
    if (local.protocol_version != server.protocol_version ||
        local.protocol.replication_protocol_version !=
            server.protocol.replication_protocol_version ||
        !EngineVersionsInteroperate(local.protocol, server.protocol))
        return ServerMismatch::Protocol;
    if (local.protocol.mod_set_identity != server.protocol.mod_set_identity)
        return ServerMismatch::Mods;
    if (local.protocol.rock_kit != server.protocol.rock_kit)
        return ServerMismatch::RockKit;
    if (local.tick_rate_hz != server.tick_rate_hz)
        return ServerMismatch::TickRate;
    if (local.system_config_identity != server.system_config_identity)
        return ServerMismatch::Configuration;
    return local.seed == server.seed && local.preset == server.preset &&
                   local.preset_content_hash == server.preset_content_hash
               ? ServerMismatch::None
               : ServerMismatch::World;
}

namespace DiscoveryWire {
bool ValidIdentity(const DiscoveryIdentity& identity) {
    return identity.protocol_version != 0 && identity.protocol.replication_protocol_version != 0 &&
           identity.tick_rate_hz != 0 && ValidLabel(identity.preset, 64) &&
           ValidLabel(identity.system_config_identity, 64) &&
           ValidLabel(identity.preset_content_hash, 128);
}

bool ReadIdentity(std::string_view input, DiscoveryIdentity& identity) {
    auto& protocol = identity.protocol;
    if (!Number(Take(input), identity.protocol_version))
        return false;
    // An absent dot is an empty number, so all three parts are required.
    auto version = Take(input);
    if (!Number(Take(version, '.'), protocol.major) ||
        !Number(Take(version, '.'), protocol.minor) || !Number(version, protocol.patch) ||
        !Number(Take(input), protocol.replication_protocol_version) ||
        !Number(Take(input), protocol.mod_set_identity) ||
        !Number(Take(input), protocol.rock_kit) || !Number(Take(input), identity.seed) ||
        !Number(Take(input), identity.tick_rate_hz))
        return false;
    identity.preset = Take(input);
    identity.system_config_identity = Take(input);
    identity.preset_content_hash = input;
    return ValidIdentity(identity);
}

std::string WriteIdentity(const DiscoveryIdentity& identity) {
    const auto& protocol = identity.protocol;
    return std::to_string(identity.protocol_version) + '\t' + std::to_string(protocol.major) + '.' +
           std::to_string(protocol.minor) + '.' + std::to_string(protocol.patch) + '\t' +
           std::to_string(protocol.replication_protocol_version) + '\t' +
           std::to_string(protocol.mod_set_identity) + '\t' + std::to_string(protocol.rock_kit) +
           '\t' + std::to_string(identity.seed) + '\t' + std::to_string(identity.tick_rate_hz) +
           '\t' + identity.preset + '\t' + identity.system_config_identity + '\t' +
           identity.preset_content_hash;
}
} // namespace DiscoveryWire

bool ValidDiscoveryEndpoint(std::string_view endpoint) {
    using namespace DiscoveryWire;
    if (endpoint.size() > 21)
        return false;
    auto address = Take(endpoint, ':');
    std::uint16_t port = 0;
    if (!Number(endpoint, port) || port == 0)
        return false;
    for (unsigned i = 0; i < 4; ++i) {
        const auto field = i == 3 ? address : Take(address, '.');
        std::uint16_t octet = 0;
        if (!Number(field, octet) || octet > 255 || (i == 0 && (octet == 0 || octet >= 224)))
            return false;
    }
    return true;
}

bool ValidAdvertisement(const ServerAdvertisement& server) {
    return ValidDiscoveryEndpoint(server.endpoint) &&
           ValidDiscoveryText(server.name, kMaxServerNameBytes) &&
           ValidDiscoveryText(server.world, kMaxWorldNameBytes) && server.max_players != 0 &&
           server.players <= server.max_players && server.bots <= server.players &&
           (server.admission == ServerAdmission::AcceptingNew ||
            server.admission == ServerAdmission::ReturningOnly) &&
           DiscoveryWire::ValidIdentity(server.identity);
}

std::string EncodeBeacon(const ServerAdvertisement& server) {
    if (!ValidAdvertisement(server))
        return {};
    return "LUM3\t" + server.endpoint + '\t' + server.name + '\t' + server.world + '\t' +
           std::to_string(server.players) + '\t' + std::to_string(server.max_players) + '\t' +
           std::to_string(server.bots) + '\t' +
           (server.admission == ServerAdmission::AcceptingNew ? 'N' : 'R') + '\t' +
           DiscoveryWire::WriteIdentity(server.identity) + '\n';
}

std::optional<ServerAdvertisement> DecodeBeacon(std::string_view datagram) {
    using namespace DiscoveryWire;
    if (datagram.empty() || datagram.size() > kMaxBeaconBytes || datagram.back() != '\n' ||
        Take(datagram) != "LUM3")
        return std::nullopt;
    datagram.remove_suffix(1);
    ServerAdvertisement server;
    server.endpoint = Take(datagram);
    server.name = Take(datagram);
    server.world = Take(datagram);
    if (!Number(Take(datagram), server.players) || !Number(Take(datagram), server.max_players) ||
        !Number(Take(datagram), server.bots))
        return std::nullopt;
    const auto admission = Take(datagram);
    if (admission != "N" && admission != "R")
        return std::nullopt;
    server.admission =
        admission == "N" ? ServerAdmission::AcceptingNew : ServerAdmission::ReturningOnly;
    if (!ReadIdentity(datagram, server.identity) || !ValidAdvertisement(server))
        return std::nullopt;
    return server;
}

bool LanDiscovery::Observe(std::string_view datagram,
                           std::string_view source_ipv4,
                           std::uint64_t now_ms) {
    if (now_ms < m_now)
        return false;
    auto server = DecodeBeacon(datagram);
    if (!server ||
        source_ipv4 != std::string_view(server->endpoint).substr(0, server->endpoint.find(':')))
        return false;
    Prune(now_ms);
    const auto key = server->endpoint;
    if (m_hosts.size() >= kMaxLanHosts && !m_hosts.contains(key))
        return false;
    m_hosts.insert_or_assign(key, LanObservation{std::move(*server), now_ms});
    return true;
}

void LanDiscovery::Prune(std::uint64_t now_ms) {
    m_now = std::max(m_now, now_ms);
    std::erase_if(m_hosts, [this](const auto& entry) {
        return m_now - entry.second.received_ms >= kLanLifetimeMs;
    });
}

std::optional<std::uint64_t> LanDiscovery::LastHeardMs(const std::string& endpoint) const {
    const auto found = m_hosts.find(endpoint);
    if (found == m_hosts.end())
        return std::nullopt;
    return found->second.received_ms;
}

std::vector<ServerAdvertisement> LanDiscovery::Snapshot(std::uint64_t now_ms) {
    Prune(now_ms);
    std::vector<ServerAdvertisement> result;
    result.reserve(m_hosts.size());
    for (const auto& entry : m_hosts)
        result.push_back(entry.second.server);
    return result;
}
} // namespace Luminumbra::Net
