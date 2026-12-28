#include "net/DirectoryExchange.h"
#include "net/DirectoryService.h"
#include "net/LockstepSession.h"
#include "net/ProtocolNegotiation.h"
#include "net/ServerDiscovery.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace {
using namespace Luminumbra::Net;

constexpr std::string_view kSource = "192.0.2.7";

HelloMsg LocalHello() {
    HelloMsg hello;
    hello.seed = 42;
    hello.preset = "island";
    hello.system_config_identity = "config";
    hello.preset_content_hash = "content";
    return hello;
}

ServerAdvertisement Host(std::size_t index = 0) {
    return {std::string(kSource) + ":" + std::to_string(4000 + index),
            "Harbour",
            1,
            4,
            PublicIdentity(LocalHello()),
            "Cove"};
}

std::string Token(std::size_t index = 0) {
    const auto suffix = std::to_string(index);
    return std::string(64 - suffix.size(), 'a') + suffix;
}

DirectoryQuery Browse() {
    DirectoryQuery query;
    query.local = PublicIdentity(LocalHello());
    return query;
}

TEST(ServerDiscoveryDirectory, LanRefreshReplacesOneRowAndExpiresOnTheBoundary) {
    LanDiscovery lan;
    auto server = Host();
    server.name = "Port \xc3\xa9\xf0\x9f\x8c\x8a";
    const auto beacon = EncodeBeacon(server);
    ASSERT_FALSE(beacon.empty());
    EXPECT_EQ(DecodeBeacon(beacon), server);
    EXPECT_FALSE(lan.Observe(beacon, "192.0.2.8", 0));
    ASSERT_TRUE(lan.Observe(beacon, kSource, 0));
    EXPECT_EQ(lan.Snapshot(0), std::vector<ServerAdvertisement>{server});
    server.players = 4;
    ASSERT_TRUE(lan.Observe(EncodeBeacon(server), kSource, 2000));
    EXPECT_FALSE(lan.Observe(beacon, kSource, 1000));
    EXPECT_FALSE(lan.Observe(beacon + "x", kSource, 3000));
    EXPECT_EQ(lan.Snapshot(2000 + kLanLifetimeMs - 1), std::vector<ServerAdvertisement>{server});
    EXPECT_TRUE(lan.Snapshot(2000 + kLanLifetimeMs).empty());
}

TEST(ServerDiscoveryDirectory, RejectsMalformedFramingUtf8AndFieldOverflow) {
    const auto beacon = EncodeBeacon(Host());
    ASSERT_FALSE(beacon.empty());
    for (std::size_t length = 0; length < beacon.size(); ++length) {
        EXPECT_FALSE(DecodeBeacon(std::string_view(beacon).substr(0, length)));
    }
    EXPECT_FALSE(DecodeBeacon("BAD" + beacon));
    EXPECT_FALSE(DecodeBeacon(beacon + beacon));
    EXPECT_FALSE(DecodeBeacon(std::string(kMaxBeaconBytes, 'x') + '\n'));
    const auto names = std::to_array<std::string>({"",
                                                   " ",
                                                   "a\tb",
                                                   "\xc0\xaf",
                                                   "\xe0\x80\x80",
                                                   "\xed\xa0\x80",
                                                   "\xf4\x90\x80\x80",
                                                   "\xe2\x82",
                                                   "\x80",
                                                   "\xc2\x85",
                                                   "\xe2\x80\xae",
                                                   std::string(65, 'x'),
                                                   std::string(1, '\0')});
    for (const auto& name : names) {
        auto server = Host();
        server.name = name;
        EXPECT_TRUE(EncodeBeacon(server).empty());
        auto invalid = beacon;
        invalid.replace(invalid.find("Harbour"), 7, name);
        EXPECT_FALSE(DecodeBeacon(invalid));
    }
    for (const auto endpoint : {"0.0.0.0:1",
                                "224.0.0.1:1",
                                "192.0.2.7:0",
                                "192.0.2.7:65536",
                                "192.0.2.7:040",
                                "192.0.2.256:5",
                                "user@192.0.2.7:1",
                                "host:1"}) {
        EXPECT_FALSE(ValidDiscoveryEndpoint(endpoint));
    }
    for (const auto fields : {"5\t4", "0\t0", "1\t65536", "-1\t4", "1x\t4", "01\t4"}) {
        auto invalid = beacon;
        invalid.replace(invalid.find("\t1\t4\t") + 1, 3, fields);
        EXPECT_FALSE(DecodeBeacon(invalid));
    }
    auto server = Host();
    server.identity.preset_content_hash.clear();
    EXPECT_TRUE(EncodeBeacon(server).empty());
    server.identity.preset_content_hash.assign(129, 'a');
    EXPECT_TRUE(EncodeBeacon(server).empty());
    server = Host();
    server.identity.protocol_version = 0;
    EXPECT_TRUE(EncodeBeacon(server).empty());
}

TEST(ServerDiscoveryDirectory, WorldPopulationAndAdmissionAreStrict) {
    auto server = Host();
    server.world = "Caf\xc3\xa9 Cove";
    server.players = 3;
    server.bots = 2;
    server.admission = ServerAdmission::ReturningOnly;
    const auto beacon = EncodeBeacon(server);
    const auto decoded = DecodeBeacon(beacon);
    if (!decoded) {
        FAIL() << "the beacon was refused";
    }
    EXPECT_EQ(*decoded, server);
    EXPECT_EQ(decoded->Humans(), 1);

    const std::string fields = "\t3\t4\t2\tR\t";
    ASSERT_NE(beacon.find(fields), std::string::npos);
    const auto with = [&](std::string_view changed) {
        auto packet = beacon;
        return packet.replace(packet.find(fields), fields.size(), changed);
    };
    EXPECT_TRUE(DecodeBeacon(with("\t3\t4\t3\tN\t")));
    for (const auto* bad : {"\t3\t4\t4\tR\t",
                            "\t3\t4\t65536\tR\t",
                            "\t3\t4\t-1\tR\t",
                            "\t3\t4\t02\tR\t",
                            "\t3\t4\t\tR\t",
                            "\t3\t4\t2\t\t",
                            "\t3\t4\t2\tr\t",
                            "\t3\t4\t2\tX\t",
                            "\t3\t4\t2\tRR\t",
                            "\t3\t4\t2\t",
                            "\t3\t4\tR\t",
                            "\t3\t4\t"})
        EXPECT_FALSE(DecodeBeacon(with(bad))) << bad;
    // The format without these fields is refused, not guessed at.
    auto previous = beacon;
    previous.replace(0, 4, "LUM1");
    EXPECT_FALSE(DecodeBeacon(previous));

    const std::string world = "\t" + server.world + "\t";
    for (const auto& bad : {std::string(),
                            std::string("a\tb"),
                            std::string("a\nb"),
                            std::string("a\0b", 3),
                            std::string("\x1b[2J"),
                            std::string("\x7f"),
                            std::string("\xc2\x85"),
                            std::string("\xe2\x80\xae"),
                            std::string("\xc3"),
                            std::string(" Cove"),
                            std::string("Cove "),
                            std::string(kMaxWorldNameBytes + 1, 'w')}) {
        auto packet = beacon;
        packet.replace(packet.find(world), world.size(), "\t" + bad + "\t");
        EXPECT_FALSE(DecodeBeacon(packet)) << bad;
        auto invalid = server;
        invalid.world = bad;
        EXPECT_TRUE(EncodeBeacon(invalid).empty()) << bad;
    }
    auto invalid = server;
    invalid.bots = 4;
    EXPECT_TRUE(EncodeBeacon(invalid).empty());
    invalid = server;
    invalid.admission = static_cast<ServerAdmission>(7);
    EXPECT_TRUE(EncodeBeacon(invalid).empty());
}

TEST(ServerDiscoveryDirectory, MaximumPublicFieldsFitAllEnvelopes) {
    auto server = Host();
    server.endpoint = "223.255.255.254:65535";
    server.name.assign(64, 'N');
    server.world.assign(kMaxWorldNameBytes, 'W');
    server.players = server.max_players = server.bots = 65535;
    server.admission = ServerAdmission::ReturningOnly;
    server.identity.protocol_version = 65535;
    server.identity.seed = (std::numeric_limits<std::uint64_t>::max)();
    server.identity.tick_rate_hz = 65535;
    server.identity.preset.assign(64, 'P');
    server.identity.system_config_identity.assign(64, 'S');
    server.identity.preset_content_hash.assign(128, 'C');
    server.identity.protocol = {
        65535, 65535, 65535, 65535, (std::numeric_limits<std::uint64_t>::max)()};
    const auto beacon = EncodeBeacon(server);
    ASSERT_LE(beacon.size(), kMaxBeaconBytes);
    EXPECT_EQ(DecodeBeacon(beacon), server);
    // Every row of a full page can be this long.
    const auto row = std::string("unreachable\tincompatible\tfull\t").size() + beacon.size();
    EXPECT_LE(std::string("OK\t\n").size() + server.endpoint.size() + kDirectoryPageLimit * row,
              kDirectoryReplyBytes);
    const auto request = EncodeDirectoryPublication(DirectoryAction::Heartbeat, server, Token());
    ASSERT_FALSE(request.empty());
    EXPECT_LE(request.size(), kDirectoryRequestBytes);
    DirectoryService service;
    ASSERT_TRUE(service.Provision(server.endpoint, Token()));
    ASSERT_EQ(service.Publish(DirectoryAction::Register, server, Token(), 0),
              DirectoryResult::Accepted);
    EXPECT_EQ(service.HandleRequest(request, 1), "OK\n");
    const auto job = service.TakeProbe(std::string(32, 'e'), 1).value_or(DirectoryProbe{});
    const auto answer = AnswerDiscoveryProbe(job.challenge, server);
    EXPECT_LE(answer.size(), kDiscoveryProbeBytes);
    EXPECT_TRUE(service.AcceptProbe(server.endpoint, answer, 2));
}

TEST(ServerDiscoveryDirectory, LanCapPermitsRefreshAndReusesExpiredSlots) {
    LanDiscovery lan;
    for (std::size_t i = 0; i < kMaxLanHosts; ++i) {
        ASSERT_TRUE(lan.Observe(EncodeBeacon(Host(i)), kSource, 0));
    }
    const auto extra = EncodeBeacon(Host(kMaxLanHosts));
    EXPECT_FALSE(lan.Observe(extra, kSource, 1));
    EXPECT_TRUE(lan.Observe(EncodeBeacon(Host()), kSource, 1));
    EXPECT_TRUE(lan.Observe(extra, kSource, kLanLifetimeMs));
    EXPECT_EQ(lan.Snapshot(kLanLifetimeMs).size(), 2u);
}

TEST(ServerDiscoveryDirectory, LeaseOwnerAloneCanRegisterAndRenew) {
    DirectoryService service;
    auto server = Host();
    EXPECT_FALSE(service.Provision(server.endpoint, ""));
    EXPECT_EQ(service.Publish(DirectoryAction::Register, server, Token(), 0),
              DirectoryResult::Unauthorized);
    ASSERT_TRUE(service.Provision(server.endpoint, Token()));
    EXPECT_FALSE(service.Provision(server.endpoint, Token(1)));
    EXPECT_FALSE(service.Provision(Host(1).endpoint, Token()));
    ASSERT_TRUE(service.Provision(Host(1).endpoint, Token(1)));
    EXPECT_EQ(service.Publish(DirectoryAction::Register, server, Token(1), 0),
              DirectoryResult::Unauthorized);
    ASSERT_EQ(service.Publish(DirectoryAction::Register, server, Token(), 0),
              DirectoryResult::Accepted);
    server.players = 2;
    ASSERT_EQ(service.Publish(DirectoryAction::Heartbeat, server, Token(), 5000),
              DirectoryResult::Accepted);
    auto impostor = server;
    impostor.name = "Replacement";
    for (const auto operation : {DirectoryAction::Register, DirectoryAction::Heartbeat}) {
        EXPECT_EQ(service.Publish(operation, impostor, Token(1), 6000),
                  DirectoryResult::Unauthorized);
    }
    const auto page = service.Query(Browse(), kDirectoryLifetimeMs);
    ASSERT_EQ(page.listings.size(), 1u);
    EXPECT_EQ(page.listings.front().server, server);
    const auto expiry = kDirectoryLifetimeMs + 5000;
    EXPECT_EQ(service.Publish(DirectoryAction::Heartbeat, server, Token(), expiry),
              DirectoryResult::Expired);
    EXPECT_TRUE(service.Query(Browse(), expiry).listings.empty());
    EXPECT_EQ(service.Publish(DirectoryAction::Register, server, Token(1), expiry),
              DirectoryResult::Unauthorized);
    EXPECT_EQ(service.Publish(DirectoryAction::Register, server, Token(), expiry),
              DirectoryResult::Accepted);
}

TEST(ServerDiscoveryDirectory, CompatibilityFollowsTheSessionNegotiationRule) {
    const auto identity = [](std::uint16_t major, std::uint16_t minor, std::uint16_t patch) {
        auto result = PublicIdentity(LocalHello());
        result.protocol.major = major;
        result.protocol.minor = minor;
        result.protocol.patch = patch;
        return result;
    };
    const std::array versions{identity(0, 4, 0),
                              identity(0, 5, 1),
                              identity(1, 0, 0),
                              identity(1, 0, 7),
                              identity(1, 1, 0),
                              identity(2, 0, 0)};
    for (const auto& local : versions) {
        for (const auto& peer : versions) {
            // Both the browser and the directory must agree with admission.
            const bool admitted = NegotiateSessionProtocol(local.protocol, peer.protocol).accepted;
            EXPECT_EQ(CompareDiscoveryIdentity(local, peer) == ServerMismatch::None, admitted);
            EXPECT_EQ(CompatibleListing(local, peer, ProbeStatus::Reachable), admitted);
        }
    }
    EXPECT_EQ(CompareDiscoveryIdentity(identity(1, 0, 0), identity(1, 0, 7)), ServerMismatch::None);
    EXPECT_EQ(CompareDiscoveryIdentity(identity(1, 0, 0), identity(1, 1, 0)),
              ServerMismatch::Protocol);
    EXPECT_FALSE(CompatibleListing(identity(1, 0, 0), identity(1, 0, 7), ProbeStatus::Mismatch));

    auto other = identity(1, 0, 0);
    ++other.protocol.replication_protocol_version;
    EXPECT_EQ(CompareDiscoveryIdentity(identity(1, 0, 0), other), ServerMismatch::Protocol);
    other = identity(1, 0, 0);
    ++other.protocol.mod_set_identity;
    EXPECT_EQ(CompareDiscoveryIdentity(identity(1, 0, 0), other), ServerMismatch::Mods);

    // A join refuses another rock pack, a missing one and an extra one, so the listing does too.
    other = identity(1, 0, 0);
    other.protocol.rock_kit = 77;
    auto third = other;
    ++third.protocol.rock_kit;
    for (const auto& [local, peer] : {std::pair(identity(1, 0, 0), other),
                                      std::pair(other, identity(1, 0, 0)),
                                      std::pair(other, third)}) {
        EXPECT_FALSE(NegotiateSessionProtocol(local.protocol, peer.protocol).accepted);
        EXPECT_EQ(CompareDiscoveryIdentity(local, peer), ServerMismatch::RockKit);
        EXPECT_FALSE(CompatibleListing(local, peer, ProbeStatus::Reachable));
    }
    EXPECT_EQ(CompareDiscoveryIdentity(other, other), ServerMismatch::None);

    // The versions survive the wire, and a malformed engine version is refused.
    auto server = Host();
    server.identity = identity(1, 2, 3);
    server.identity.protocol.rock_kit = UINT64_MAX;
    auto beacon = EncodeBeacon(server);
    EXPECT_EQ(DecodeBeacon(beacon), server);
    const auto version = beacon.find("\t1.2.3\t");
    ASSERT_NE(version, std::string::npos);
    for (const auto* bad : {"1.2", "1.2.", "1.2.3.4", "1.02.3", "-1.2.3", "65536.2.3"}) {
        auto changed = beacon;
        changed.replace(version + 1, 5, bad);
        EXPECT_FALSE(DecodeBeacon(changed)) << bad;
    }
}

TEST(ServerDiscoveryDirectory, StableCursorFiltersIdentityAndKeepsFullHostsVisible) {
    DirectoryService service;
    auto full = Host();
    full.players = full.max_players;
    auto protocol = Host(1);
    ++protocol.identity.protocol_version;
    auto content = Host(2);
    content.identity.preset_content_hash += "-changed";
    const auto hosts = std::array{full, protocol, content, Host(3)};
    for (std::size_t i = 0; i < hosts.size(); ++i) {
        ASSERT_TRUE(service.Provision(hosts[i].endpoint, Token(i)));
        ASSERT_EQ(service.Publish(DirectoryAction::Register, hosts[i], Token(i), 0),
                  DirectoryResult::Accepted);
    }
    auto query = Browse();
    query.limit = 2;
    const auto first = service.Query(query, 0);
    ASSERT_EQ(first.listings.size(), 2u);
    EXPECT_TRUE(first.listings.front().full);
    EXPECT_TRUE(first.listings.front().compatible);
    EXPECT_FALSE(first.listings.back().compatible);
    EXPECT_EQ(first.next, protocol.endpoint);
    query.after = first.next;
    const auto second = service.Query(query, 0);
    ASSERT_EQ(second.listings.size(), 2u);
    EXPECT_EQ(second.listings.front().server, content);
    EXPECT_FALSE(second.listings.front().compatible);
    EXPECT_TRUE(second.next.empty());
    query.after.clear();
    query.compatible_only = true;
    const auto filtered = service.Query(query, 0);
    ASSERT_EQ(filtered.listings.size(), 2u);
    EXPECT_EQ(filtered.listings.front().server, full);
    EXPECT_EQ(filtered.listings.back().server, Host(3));
    EXPECT_TRUE(filtered.next.empty());
    query.limit = 0;
    EXPECT_EQ(service.Query(query, 0).result, DirectoryResult::Invalid);
    query.limit = kDirectoryPageLimit + 1;
    EXPECT_EQ(service.Query(query, 0).result, DirectoryResult::Invalid);
}

TEST(ServerDiscoveryDirectory, EntryAndRequestLimitsRecoverWithoutManualCleanup) {
    DirectoryService service;
    for (std::size_t i = 0; i <= kDirectoryCapacity; ++i) {
        const auto server = Host(i);
        ASSERT_TRUE(service.Provision(server.endpoint, Token(i)));
        const auto result = service.Publish(DirectoryAction::Register, server, Token(i), i * 10);
        ASSERT_EQ(result,
                  i < kDirectoryCapacity ? DirectoryResult::Accepted : DirectoryResult::Capacity);
    }
    for (unsigned i = 0; i < 64; ++i) {
        const auto page = service.Query(Browse(), 3000);
        ASSERT_EQ(page.listings.size(), kDirectoryPageLimit);
        EXPECT_FALSE(page.next.empty());
    }
    EXPECT_EQ(service.Query(Browse(), 3000).result, DirectoryResult::RateLimited);
    EXPECT_EQ(service.Query(Browse(), 4000).result, DirectoryResult::Accepted);
    for (unsigned i = 0; i < 128; ++i) {
        ASSERT_EQ(service.Publish(DirectoryAction::Heartbeat, Host(), "invalid", 4000),
                  DirectoryResult::Unauthorized);
    }
    EXPECT_EQ(service.Publish(DirectoryAction::Heartbeat, Host(), Token(), 4000),
              DirectoryResult::RateLimited);
    EXPECT_EQ(service.Publish(DirectoryAction::Register,
                              Host(kDirectoryCapacity),
                              Token(kDirectoryCapacity),
                              kDirectoryLifetimeMs),
              DirectoryResult::Accepted);
}

TEST(ServerDiscoveryDirectory, ProbeRejectsSpoofsExpiresAndDetectsChangedIdentity) {
    DirectoryService service;
    auto server = Host();
    ASSERT_TRUE(service.Provision(server.endpoint, Token()));
    ASSERT_EQ(service.Publish(DirectoryAction::Register, server, Token(), 0),
              DirectoryResult::Accepted);
    const auto first = service.TakeProbe(std::string(32, 'b'), 0).value_or(DirectoryProbe{});
    ASSERT_EQ(first.endpoint, server.endpoint);
    EXPECT_EQ(first.challenge.size(), kDiscoveryProbeBytes);
    EXPECT_TRUE(AnswerDiscoveryProbe(first.challenge + "x", server).empty());
    const auto reply = AnswerDiscoveryProbe(first.challenge, server);
    ASSERT_FALSE(reply.empty());
    EXPECT_LE(reply.size(), first.challenge.size());
    EXPECT_EQ(reply.find(Token()), std::string::npos);
    EXPECT_FALSE(service.AcceptProbe(Host(1).endpoint, reply, 1));
    EXPECT_FALSE(service.AcceptProbe(server.endpoint, reply, kDiscoveryTimeoutMs));
    const auto timeout = service.Query(Browse(), kDiscoveryTimeoutMs);
    ASSERT_EQ(timeout.listings.size(), 1u);
    EXPECT_EQ(timeout.listings.front().probe, ProbeStatus::Unreachable);
    const auto second = service.TakeProbe(std::string(32, 'c'), 10000).value_or(DirectoryProbe{});
    EXPECT_FALSE(service.AcceptProbe(server.endpoint, reply, 10001));
    const auto success = AnswerDiscoveryProbe(second.challenge, server);
    ASSERT_TRUE(service.AcceptProbe(server.endpoint, success, 10001));
    EXPECT_FALSE(service.AcceptProbe(server.endpoint, success, 10002));
    const auto reached = service.Query(Browse(), 10002);
    ASSERT_EQ(reached.listings.size(), 1u);
    EXPECT_EQ(reached.listings.front().probe, ProbeStatus::Reachable);
    const auto third = service.TakeProbe(std::string(32, 'd'), 20000).value_or(DirectoryProbe{});
    ++server.identity.seed;
    ASSERT_TRUE(
        service.AcceptProbe(server.endpoint, AnswerDiscoveryProbe(third.challenge, server), 20001));
    const auto changed = service.Query(Browse(), 20001);
    ASSERT_EQ(changed.listings.size(), 1u);
    EXPECT_EQ(changed.listings.front().probe, ProbeStatus::Mismatch);
    EXPECT_FALSE(changed.listings.front().compatible);
    EXPECT_TRUE(service.Query(Browse(), kDirectoryLifetimeMs).listings.empty());
}

TEST(ServerDiscoveryDirectory, MetadataChangeInvalidatesPendingProbeWithoutAcceleratingIt) {
    DirectoryService service;
    auto server = Host();
    ASSERT_TRUE(service.Provision(server.endpoint, Token()));
    ASSERT_EQ(service.Publish(DirectoryAction::Register, server, Token(), 0),
              DirectoryResult::Accepted);
    const auto job = service.TakeProbe(std::string(32, 'e'), 0).value_or(DirectoryProbe{});
    const auto reply = AnswerDiscoveryProbe(job.challenge, server);
    ASSERT_FALSE(reply.empty());
    server.identity.system_config_identity = "updated";
    ASSERT_EQ(service.Publish(DirectoryAction::Heartbeat, server, Token(), 1),
              DirectoryResult::Accepted);
    EXPECT_FALSE(service.AcceptProbe(server.endpoint, reply, 2));
    EXPECT_FALSE(service.TakeProbe(std::string(32, 'f'), 2));
    EXPECT_TRUE(service.TakeProbe(std::string(32, 'f'), kDirectoryRefreshMs));
    const auto page = service.Query(Browse(), kDirectoryRefreshMs);
    ASSERT_EQ(page.listings.size(), 1u);
    EXPECT_FALSE(page.listings.front().compatible);
    EXPECT_EQ(page.listings.front().probe, ProbeStatus::Unknown);
}

TEST(ServerDiscoveryDirectory, WireResponsesOnlyExposePublicFields) {
    DirectoryService service;
    auto server = Host();
    const auto token = Token();
    ASSERT_TRUE(service.Provision(server.endpoint, token));
    const auto beacon = EncodeBeacon(server);
    const auto protocol = CurrentSessionProtocol();
    const auto identity =
        std::to_string(kLockstepProtocolVersion) + '\t' + std::to_string(protocol.major) + '.' +
        std::to_string(protocol.minor) + '.' + std::to_string(protocol.patch) + '\t' +
        std::to_string(protocol.replication_protocol_version) + '\t' +
        std::to_string(protocol.mod_set_identity) + "\t0\t42\t30\tisland\tconfig\tcontent\n";
    EXPECT_EQ(beacon, "LUM3\t192.0.2.7:4000\tHarbour\tCove\t1\t4\t0\tN\t" + identity);
    const auto registration = EncodeDirectoryPublication(DirectoryAction::Register, server, token);
    EXPECT_EQ(registration, "REGISTER\t" + token + "\t" + beacon);
    EXPECT_EQ(service.HandleRequest(registration, 0), "OK\n");
    auto query = Browse();
    query.limit = 1;
    const auto list = EncodeDirectoryQuery(query);
    EXPECT_EQ(list, "LIST\t1\t-\tall\t" + identity);
    const auto response = service.HandleRequest(list, 0);
    EXPECT_EQ(response, "OK\t-\nunknown\tcompatible\topen\t" + beacon);
    EXPECT_EQ(response.find(token), std::string::npos);
    EXPECT_EQ(service.HandleRequest("HEARTBEAT\t" + Token(1) + "\t" + beacon, 10),
              "UNAUTHORIZED\n");
    server.players = server.max_players;
    EXPECT_EQ(service.HandleRequest("HEARTBEAT\t" + token + "\t" + EncodeBeacon(server), 10),
              "OK\n");
    EXPECT_EQ(service.HandleRequest(list, 10),
              "OK\t-\nunknown\tcompatible\tfull\t" + EncodeBeacon(server));
    server.name = token;
    EXPECT_TRUE(EncodeDirectoryPublication(DirectoryAction::Heartbeat, server, token).empty());
    EXPECT_EQ(service.HandleRequest("REGISTER\t" + token + "\t" + EncodeBeacon(server), 10),
              "INVALID\n");
    EXPECT_EQ(service.HandleRequest(list, 10).find(token), std::string::npos);
    EXPECT_EQ(service.HandleRequest(list + list, 10), "INVALID\n");
    EXPECT_EQ(service.HandleRequest("LIST\t33\t-\tall\t" + identity, 10), "INVALID\n");
    EXPECT_EQ(service.HandleRequest("LIST\t1\t-\tcompatible\t" + identity, 30010), "OK\t-\n");
}

TEST(ServerDiscoveryDirectory, GarbageAlsoConsumesTheWireBudget) {
    DirectoryService service;
    const auto oversized = std::string(kDirectoryRequestBytes, 'a') + '\n';
    for (unsigned i = 0; i < 256; ++i) {
        ASSERT_EQ(service.HandleRequest(oversized, 0), "INVALID\n");
    }
    const auto list = EncodeDirectoryQuery(Browse());
    EXPECT_EQ(service.HandleRequest(list, 999), "LIMIT\n");
    EXPECT_EQ(service.HandleRequest(list, 1000), "OK\t-\n");
}

TEST(ServerDiscoveryDirectory, DirectoryLossLeavesLanAndDirectFramesProgressing) {
    DirectoryPublisher publisher;
    EXPECT_FALSE(publisher.Poll(0));
    publisher.SetEnabled(true);
    const auto initial = publisher.Poll(0).value_or(DirectoryAttempt{});
    ASSERT_NE(initial.sequence, 0u);
    EXPECT_EQ(initial.action, DirectoryAction::Register);
    publisher.Complete(initial.sequence, true, 1);

    auto [host, client] = MakeLoopbackPair();
    LanDiscovery lan;
    const auto server = Host();
    std::uint64_t attempts = 0;
    std::uint64_t last_sequence = 0;
    // Leave every subsequent job unanswered while advancing the injected clock.
    for (std::uint64_t tick = 1; tick <= 1200; ++tick) {
        const auto now_ms = tick * 1000 / 30;
        if (const auto job = publisher.Poll(now_ms)) {
            ++attempts;
            EXPECT_EQ(job->action,
                      attempts == 1 ? DirectoryAction::Heartbeat : DirectoryAction::Register);
            last_sequence = job->sequence;
        }
        if (tick == 1 || tick % 60 == 0) {
            ASSERT_TRUE(lan.Observe(EncodeBeacon(server), kSource, now_ms));
        }
        const auto visible = lan.Snapshot(now_ms);
        ASSERT_EQ(visible.size(), 1u);
        EXPECT_EQ(visible.front().endpoint, server.endpoint);
        ASSERT_TRUE(host->SendFrame(EncodeInput(InputMsg{tick, 0, {}})));
        std::vector<std::uint8_t> frame;
        ASSERT_TRUE(client->TryReceiveFrame(frame));
        InputMsg received;
        ASSERT_TRUE(DecodeInput(frame, received));
        ASSERT_EQ(received.tick, tick);
    }
    EXPECT_EQ(attempts, 4u);
    publisher.Complete(initial.sequence, true, 40001);
    publisher.Complete(last_sequence, false, 40002);
    const auto retry = publisher.Poll(50000).value_or(DirectoryAttempt{});
    EXPECT_GT(retry.sequence, last_sequence);
    EXPECT_EQ(retry.action, DirectoryAction::Register);
    publisher.SetEnabled(false);
    EXPECT_FALSE(publisher.Poll(60000));
}
} // namespace
