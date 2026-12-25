#include "net/DirectoryExchange.h"
#include "net/DirectoryService.h"
#include "net/DiscoveryBudget.h"
#include "net/DiscoveryHost.h"
#include "net/DiscoverySocket.h"
#include "net/ServerBrowser.h"
#include "net/ServerDiscovery.h"

#include <gtest/gtest.h>

#if !defined(_WIN32)
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace Luminumbra::Net;

constexpr std::uint64_t kStart = 100000;

DiscoveryIdentity Identity() {
    return {kLockstepProtocolVersion, 42, 30, "island", "config", "content"};
}

ServerAdvertisement Server(std::uint16_t port, std::string name = "Harbour") {
    return {"127.0.0.1:" + std::to_string(port), std::move(name), 1, 4, Identity(), "Cove"};
}

ServerPopulation Players(std::uint32_t players) {
    return {.players = players, .max_players = 4};
}

std::string Token() {
    return std::string(63, 'a') + '7';
}

std::uint16_t FreeUdpPort() {
    const auto socket = DiscoverySocket::Udp({kIpv4Loopback, 0});
    const auto local = socket.LocalEndpoint();
    return local ? local->port : 0;
}

// Delivery is real while protocol time is injected, so only arrival is waited for.
bool Eventually(const std::function<bool()>& done) {
    for (unsigned i = 0; i < 2000; ++i) {
        if (done())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

const BrowserServer* Find(const ServerBrowser& browser, std::string_view endpoint) {
    for (const auto& row : browser.Servers()) {
        if (row.server.endpoint == endpoint)
            return &row;
    }
    return nullptr;
}

DiscoveryHostConfig LoopbackHost(std::uint16_t port, std::uint16_t lan_port) {
    DiscoveryHostConfig config;
    config.name = "Harbour";
    config.world = "Cove";
    config.listener = {kIpv4Loopback, port};
    config.interface_address = kIpv4Loopback;
    config.announce_lan = true;
    config.lan_port = lan_port;
    return config;
}

// A directory process reduced to its sockets.
struct TestDirectory {
    DiscoverySocket listener = DiscoverySocket::Listen({kIpv4Loopback, 0}, 8);
    DirectoryService service;
    std::vector<std::string> publications;
    // Every request and reply, in order.
    std::vector<std::string> exchanges;
    std::function<std::string(std::string_view)> answer;

    Ipv4Endpoint Endpoint() const {
        return listener.LocalEndpoint().value_or(Ipv4Endpoint{});
    }

    // Never waits: the same test thread also drives the client.
    void Serve(std::uint64_t now_ms) {
        Ipv4Endpoint peer;
        while (auto client = listener.Accept(peer))
            clients.push_back({std::move(client), {}});
        std::erase_if(clients, [&](Client& client) {
            std::array<char, 1024> buffer{};
            const auto read = client.socket.Receive(buffer);
            if (read.status == SocketStatus::Empty)
                return false;
            if (read.status != SocketStatus::Ready)
                return true;
            client.request.append(buffer.data(), read.size);
            if (client.request.back() != '\n')
                return false;
            if (!client.request.starts_with("LIST"))
                publications.push_back(client.request);
            const auto reply =
                answer ? answer(client.request) : service.HandleRequest(client.request, now_ms);
            exchanges.push_back(client.request);
            exchanges.push_back(reply);
            // Loopback buffers hold the largest reply used here.
            EXPECT_EQ(client.socket.Send(reply).size, reply.size());
            return true;
        });
    }

    struct Client {
        DiscoverySocket socket;
        std::string request;
    };
    std::vector<Client> clients;
};

// The reconnect credential of the session join protocol: 32 random bytes per player.
using ReconnectCredential = std::array<std::uint8_t, 32>;

ReconnectCredential Credential() {
    ReconnectCredential credential{};
    for (std::size_t i = 0; i < credential.size(); ++i)
        credential[i] = static_cast<std::uint8_t>(0x83 + 37 * i);
    return credential;
}

std::uint64_t Word(const ReconnectCredential& credential, std::size_t index) {
    std::uint64_t word = 0;
    for (std::size_t i = 0; i < 8; ++i)
        word = word << 8u | credential[index * 8 + i];
    return word;
}

// Finds any eight-byte part of the credential as raw bytes, hex or decimal.
bool Reveals(std::string_view text, const ReconnectCredential& credential) {
    std::string lower(text);
    for (auto& c : lower)
        c = c >= 'A' && c <= 'F' ? static_cast<char>(c - 'A' + 'a') : c;
    for (std::size_t part = 0; part < 4; ++part) {
        std::string raw;
        std::string hex;
        for (std::size_t i = part * 8; i < part * 8 + 8; ++i) {
            raw += static_cast<char>(credential[i]);
            hex += "0123456789abcdef"[credential[i] >> 4u];
            hex += "0123456789abcdef"[credential[i] & 15u];
        }
        if (text.find(raw) != std::string_view::npos || lower.find(hex) != std::string::npos ||
            text.find(std::to_string(Word(credential, part))) != std::string_view::npos)
            return true;
    }
    return false;
}

TEST(DiscoverySockets, OnlyLocalNetworkPeersAreAccepted) {
    for (const auto* local : {"10.0.0.1:1",
                              "172.16.0.1:1",
                              "172.31.255.254:1",
                              "192.168.1.9:1",
                              "169.254.3.4:1",
                              "127.0.0.1:1"})
        EXPECT_TRUE(
            IsLocalNetworkAddress(ParseIpv4Endpoint(local).value_or(Ipv4Endpoint{}).address))
            << local;
    const auto udp = DiscoverySocket::Udp({kIpv4Any, 0});
    ASSERT_TRUE(udp);
    for (const auto* foreign : {"8.8.8.8:53",
                                "172.15.0.1:1",
                                "172.32.0.1:1",
                                "192.169.0.1:1",
                                "100.64.0.1:1",
                                "11.0.0.1:1",
                                "192.0.2.7:1"}) {
        const auto endpoint = ParseIpv4Endpoint(foreign);
        if (!endpoint) {
            FAIL() << foreign;
        }
        EXPECT_FALSE(IsLocalNetworkAddress(endpoint->address)) << foreign;
        EXPECT_FALSE(udp.SendTo("x", *endpoint)) << foreign;
        EXPECT_FALSE(DiscoverySocket::Connect(*endpoint)) << foreign;
        EXPECT_FALSE(DiscoverySocket::Udp(*endpoint)) << foreign;
    }
    EXPECT_FALSE(DiscoverySocket::Listen({kIpv4Any, 0}, 1));
    for (const auto address : LocalBroadcastAddresses()) {
        EXPECT_TRUE(IsLocalNetworkAddress(address));
        EXPECT_FALSE(IsLoopbackAddress(address));
    }
}

TEST(DiscoverySockets, EndpointTextRoundTripsAndRejectsVariants) {
    EXPECT_EQ(FormatIpv4Endpoint(ParseIpv4Endpoint("192.168.4.20:27840").value_or(Ipv4Endpoint{})),
              "192.168.4.20:27840");
    for (const auto* bad : {"",
                            "1.2.3",
                            "1.2.3.4",
                            "01.2.3.4:5",
                            "1.2.3.256:5",
                            "1.2.3.4:0",
                            "1.2.3.4:65536",
                            "1.2.3.4.5:6",
                            " 1.2.3.4:5",
                            "localhost:5"})
        EXPECT_FALSE(ParseIpv4Endpoint(bad)) << bad;
    EXPECT_FALSE(ParseIpv4Address("1.2.3"));
    EXPECT_FALSE(ParseIpv4Address("1.2.3.4.5"));
}

TEST(DiscoverySockets, TruncatedDatagramsAreSkipped) {
    const auto receiver = DiscoverySocket::Udp({kIpv4Loopback, 0});
    const auto sender = DiscoverySocket::Udp({kIpv4Loopback, 0});
    ASSERT_TRUE(receiver && sender);
    ASSERT_TRUE(
        sender.SendTo(std::string(9, 'x'), receiver.LocalEndpoint().value_or(Ipv4Endpoint{})));
    ASSERT_TRUE(sender.SendTo("fits", receiver.LocalEndpoint().value_or(Ipv4Endpoint{})));
    std::array<char, 8> buffer{};
    SocketRead read;
    ASSERT_TRUE(Eventually([&] {
        read = receiver.ReceiveFrom(buffer);
        return read.status != SocketStatus::Empty;
    }));
    EXPECT_EQ(read.status, SocketStatus::Skipped);
    ASSERT_TRUE(Eventually([&] {
        read = receiver.ReceiveFrom(buffer);
        return read.status != SocketStatus::Empty;
    }));
    EXPECT_EQ(read.status, SocketStatus::Ready);
    EXPECT_EQ(std::string_view(buffer.data(), read.size), "fits");
}

#if defined(__linux__)
TEST(DiscoverySockets, BeaconsCannotCrossARouter) {
    const int raw = ::socket(AF_INET, SOCK_DGRAM, 0);
    ASSERT_GE(raw, 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t length = sizeof(address);
    const int on = 1;
    const timeval timeout{2, 0};
    ASSERT_EQ(::bind(raw, reinterpret_cast<sockaddr*>(&address), length), 0);
    ASSERT_EQ(::getsockname(raw, reinterpret_cast<sockaddr*>(&address), &length), 0);
    ASSERT_EQ(::setsockopt(raw, IPPROTO_IP, IP_RECVTTL, &on, sizeof(on)), 0);
    ASSERT_EQ(::setsockopt(raw, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)), 0);

    DiscoveryHost host;
    ASSERT_EQ(host.Start(LoopbackHost(FreeUdpPort(), ntohs(address.sin_port)), kStart), "");
    host.Poll(Players(1), Identity(), kStart);

    std::array<char, 512> data{};
    alignas(cmsghdr) std::array<char, 64> control{};
    iovec part{data.data(), data.size()};
    msghdr message{};
    message.msg_iov = &part;
    message.msg_iovlen = 1;
    message.msg_control = control.data();
    message.msg_controllen = control.size();
    ASSERT_GT(::recvmsg(raw, &message, 0), 0);
    int hops = 0;
    for (auto* header = CMSG_FIRSTHDR(&message); header != nullptr;
         header = CMSG_NXTHDR(&message, header)) {
        if (header->cmsg_level == IPPROTO_IP && header->cmsg_type == IP_TTL)
            hops = *reinterpret_cast<const int*>(CMSG_DATA(header));
    }
    EXPECT_EQ(hops, 1);
    ::close(raw);
}
#endif

TEST(DiscoveryBudget, OneSourceCannotSpendTheSharedAllowance) {
    DiscoveryBudget budget(1000, 2, 3);
    EXPECT_TRUE(budget.Consume(1, 0));
    EXPECT_TRUE(budget.Consume(1, 1));
    for (unsigned i = 0; i < 100; ++i)
        EXPECT_FALSE(budget.Consume(1, 2));
    EXPECT_TRUE(budget.Consume(2, 3));
    EXPECT_FALSE(budget.Consume(3, 4));
    EXPECT_TRUE(budget.Consume(3, 1000));
}

TEST(DiscoveryHost, StaysSilentUntilEnabled) {
    const auto lan = DiscoverySocket::Udp({kIpv4Loopback, 0});
    ASSERT_TRUE(lan);
    auto config = LoopbackHost(FreeUdpPort(), lan.LocalEndpoint().value_or(Ipv4Endpoint{}).port);
    config.announce_lan = false;
    DiscoveryHost host;
    EXPECT_FALSE(host.Active());
    ASSERT_EQ(host.Start(config, kStart), "");
    EXPECT_FALSE(host.Active());
    host.Poll(Players(1), Identity(), kStart);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    std::array<char, 512> buffer{};
    EXPECT_EQ(lan.ReceiveFrom(buffer).status, SocketStatus::Empty);
    EXPECT_EQ(host.Stats().beacons_sent, 0u);
    // The probe port is free as well.
    EXPECT_TRUE(DiscoverySocket::Udp(config.listener));

    config.announce_lan = true;
    ASSERT_EQ(host.Start(config, kStart), "");
    host.Poll(Players(1), Identity(), kStart);
    host.Poll(Players(1), Identity(), kStart + kBeaconIntervalMs - 1);
    EXPECT_EQ(host.Stats().beacons_sent, 1u);
    host.Poll(Players(1), Identity(), kStart + kBeaconIntervalMs);
    EXPECT_EQ(host.Stats().beacons_sent, 2u);
    host.Stop();
    EXPECT_FALSE(host.Active());
}

TEST(DiscoveryHost, NeverTellsOtherComputersAboutALoopbackServer) {
    DiscoveryHost host;
    auto config = LoopbackHost(FreeUdpPort(), FreeUdpPort());
    config.interface_address = kIpv4Any;
    EXPECT_NE(host.Start(config, kStart).find("only on this computer"), std::string::npos);
    EXPECT_FALSE(host.Active());

    config = LoopbackHost(FreeUdpPort(), FreeUdpPort());
    config.directory = ParseIpv4Endpoint("192.168.77.1:27840");
    config.directory_token = Token();
    config.allow_plaintext_token = true;
    EXPECT_NE(host.Start(config, kStart).find("only on this computer"), std::string::npos);
    EXPECT_FALSE(host.Active());
}

TEST(DiscoveryHost, RefusesUnsafeConfigurationsWithoutEchoingTheToken) {
    DiscoveryHost host;
    const auto refused = [&](DiscoveryHostConfig config) {
        const auto reason = host.Start(std::move(config), kStart);
        EXPECT_FALSE(host.Active());
        EXPECT_EQ(reason.find(Token()), std::string::npos);
        return !reason.empty();
    };
    auto valid = LoopbackHost(FreeUdpPort(), FreeUdpPort());
    valid.directory = Ipv4Endpoint{kIpv4Loopback, 27840};
    valid.directory_token = Token();

    auto config = valid;
    config.directory = ParseIpv4Endpoint("192.168.77.1:27840");
    EXPECT_TRUE(refused(config));
    config.directory = ParseIpv4Endpoint("8.8.8.8:27840");
    config.allow_plaintext_token = true;
    EXPECT_TRUE(refused(config));
    config = valid;
    config.directory_token = "secret";
    EXPECT_TRUE(refused(config));
    config = valid;
    config.listener.address = kIpv4Any;
    config.interface_address = kIpv4Any;
    EXPECT_TRUE(refused(config));
    config = valid;
    config.listener.address = ParseIpv4Endpoint("8.8.8.8:1").value_or(Ipv4Endpoint{}).address;
    EXPECT_TRUE(refused(config));
    config = valid;
    config.name = "bad\nname";
    EXPECT_TRUE(refused(config));
    for (const auto& world : {std::string(), std::string("a\tb"), std::string(41, 'w')}) {
        config = valid;
        config.world = world;
        EXPECT_TRUE(refused(config)) << world;
    }
    EXPECT_EQ(host.Start(valid, kStart), "");
    EXPECT_TRUE(host.Active());
}

TEST(DiscoveryHost, ProbeRepliesAreBoundedAndIgnoreMalformedChallenges) {
    const auto port = FreeUdpPort();
    DiscoveryHost host;
    ASSERT_EQ(host.Start(LoopbackHost(port, FreeUdpPort()), kStart), "");
    const auto client = DiscoverySocket::Udp({kIpv4Loopback, 0});
    const std::string nonce(32, 'a');
    const auto challenge = EncodeDiscoveryProbe(nonce);
    ASSERT_EQ(challenge.size(), kDiscoveryProbeBytes);
    const Ipv4Endpoint target{kIpv4Loopback, port};
    for (const auto& bad : {std::string("LUP1"),
                            challenge.substr(1),
                            challenge + "x",
                            std::string(kDiscoveryProbeBytes, 'x'),
                            std::string(1400, 'x')})
        ASSERT_TRUE(client.SendTo(bad, target));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    host.Poll(Players(1), Identity(), kStart);
    EXPECT_EQ(host.Stats().probes_answered, 0u);

    // The next second starts a fresh allowance of eight answers for this source.
    for (unsigned i = 0; i < 12; ++i)
        ASSERT_TRUE(client.SendTo(challenge, target));
    ASSERT_TRUE(Eventually([&] {
        host.Poll(Players(1), Identity(), kStart + 1000);
        return host.Stats().probes_answered >= 8u;
    }));
    // Late arrivals of the other four must not be answered within the same second.
    for (unsigned i = 0; i < 20; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        host.Poll(Players(1), Identity(), kStart + 1001);
    }
    EXPECT_EQ(host.Stats().probes_answered, 8u);
    std::array<char, kDiscoveryProbeBytes + 1> buffer{};
    auto read = client.ReceiveFrom(buffer);
    ASSERT_TRUE(Eventually([&] {
        if (read.status != SocketStatus::Ready)
            read = client.ReceiveFrom(buffer);
        return read.status == SocketStatus::Ready;
    }));
    EXPECT_LE(read.size, challenge.size());
    const auto server = DecodeDiscoveryProbeReply(
        {buffer.data(), read.size}, nonce, "127.0.0.1:" + std::to_string(port));
    if (!server) {
        FAIL() << "no probe reply was decoded";
    }
    EXPECT_EQ(server->identity, Identity());
    EXPECT_FALSE(DecodeDiscoveryProbeReply(
        {buffer.data(), read.size}, std::string(32, 'b'), server->endpoint));
    EXPECT_FALSE(DecodeDiscoveryProbeReply({buffer.data(), read.size}, nonce, "127.0.0.1:9"));
}

TEST(ServerBrowser, LanRowsAppearChangeStateAndDisappear) {
    const auto lan_port = FreeUdpPort();
    const auto port = FreeUdpPort();
    const auto endpoint = "127.0.0.1:" + std::to_string(port);
    ServerBrowser browser;
    browser.Poll(kStart);
    EXPECT_FALSE(browser.LanAvailable());
    EXPECT_FALSE(browser.AddDirect(endpoint));
    ASSERT_TRUE(browser.Start({.local = Identity(), .lan_port = lan_port, .directory = {}}));
    ASSERT_TRUE(browser.LanAvailable());
    EXPECT_EQ(browser.Directory(), DirectoryStatus::Off);

    DiscoveryHost host;
    ASSERT_EQ(host.Start(LoopbackHost(port, lan_port), kStart), "");
    auto now = kStart;
    const auto step = [&](std::uint32_t players, const DiscoveryIdentity& identity) {
        now += 100;
        host.Poll(Players(players), identity, now);
        browser.Poll(now);
    };
    const BrowserServer* row = nullptr;
    ASSERT_TRUE(Eventually([&] {
        step(1, Identity());
        row = Find(browser, endpoint);
        return row != nullptr && row->ping_ms.has_value();
    }));
    EXPECT_EQ(row->presence, ServerPresence::Online);
    EXPECT_TRUE(row->on_lan);
    EXPECT_FALSE(row->in_directory);
    EXPECT_TRUE(row->compatible);
    EXPECT_FALSE(row->full);
    EXPECT_EQ(row->server.players, 1);

    auto other = Identity();
    other.protocol_version += 1;
    ASSERT_TRUE(Eventually([&] {
        step(4, other);
        row = Find(browser, endpoint);
        return row != nullptr && row->full;
    }));
    EXPECT_FALSE(row->compatible);
    EXPECT_EQ(row->mismatch, ServerMismatch::Protocol);

    // Closing the server first makes its row stale or unreachable, then removes it.
    host.Stop();
    bool warned = false;
    for (unsigned i = 0; i < 80 && !browser.Servers().empty(); ++i) {
        now += 100;
        browser.Poll(now);
        row = Find(browser, endpoint);
        warned = warned || (row != nullptr && row->presence != ServerPresence::Online);
    }
    EXPECT_TRUE(warned);
    EXPECT_TRUE(browser.Servers().empty());

    browser.Stop();
    EXPECT_FALSE(browser.Running());
    EXPECT_FALSE(browser.LanAvailable());
}

TEST(ServerBrowser, MalformedAndFloodedBeaconsStayBounded) {
    const auto lan_port = FreeUdpPort();
    ServerBrowser browser;
    ASSERT_TRUE(browser.Start({.local = Identity(), .lan_port = lan_port, .directory = {}}));
    const auto sender = DiscoverySocket::Udp({kIpv4Loopback, 0});
    const Ipv4Endpoint target{kIpv4Loopback, lan_port};
    const auto beacon = EncodeBeacon(Server(4000));
    auto forged = Server(4000);
    forged.endpoint = "192.168.1.2:4000";
    for (const auto& bad : {beacon.substr(0, beacon.size() - 1),
                            "X" + beacon,
                            beacon + beacon,
                            std::string(2000, 'A'),
                            std::string(8, '\0'),
                            EncodeBeacon(forged)})
        ASSERT_TRUE(sender.SendTo(bad, target));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    browser.Poll(kStart);
    EXPECT_TRUE(browser.Servers().empty());

    for (std::uint16_t i = 0; i < 60; ++i)
        ASSERT_TRUE(
            sender.SendTo(EncodeBeacon(Server(static_cast<std::uint16_t>(5000 + i))), target));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    browser.Poll(kStart + 2 * kBeaconIntervalMs);
    EXPECT_EQ(browser.Servers().size(), 8u);
}

TEST(ServerBrowser, DirectEntriesReportUnreachableAndStayUntilRemoved) {
    ServerBrowser browser;
    ASSERT_TRUE(browser.Start({.local = Identity(), .lan = false, .directory = {}}));
    const auto endpoint = "127.0.0.1:" + std::to_string(FreeUdpPort());
    EXPECT_FALSE(browser.AddDirect("8.8.8.8:4000"));
    EXPECT_FALSE(browser.AddDirect("nonsense"));
    ASSERT_TRUE(browser.AddDirect(endpoint));
    browser.Poll(kStart);
    ASSERT_EQ(browser.Servers().size(), 1u);
    EXPECT_EQ(browser.Servers()[0].presence, ServerPresence::Checking);
    EXPECT_FALSE(browser.Servers()[0].compatible);
    browser.Poll(kStart + kDiscoveryTimeoutMs);
    EXPECT_EQ(browser.Servers()[0].presence, ServerPresence::Checking);
    browser.Poll(kStart + 2 * kDiscoveryTimeoutMs);
    EXPECT_EQ(browser.Servers()[0].presence, ServerPresence::Unreachable);
    browser.RemoveDirect(endpoint);
    browser.Poll(kStart + 3 * kDiscoveryTimeoutMs);
    EXPECT_TRUE(browser.Servers().empty());
}

TEST(DirectoryExchange, EndsOnTimeoutOversizeAndPartialReplies) {
    TestDirectory directory;
    ASSERT_TRUE(directory.listener);
    DirectoryExchange exchange;
    EXPECT_FALSE(exchange.Start(directory.Endpoint(), "", kStart));
    EXPECT_FALSE(
        exchange.Start(directory.Endpoint(), std::string(kDirectoryRequestBytes + 1, 'x'), 0));

    ASSERT_TRUE(exchange.Start(directory.Endpoint(), "LIST\n", kStart));
    EXPECT_EQ(exchange.Poll(kStart + kDiscoveryTimeoutMs - 1), DirectoryExchange::State::Running);
    EXPECT_EQ(exchange.Poll(kStart + kDiscoveryTimeoutMs), DirectoryExchange::State::Failed);
    Ipv4Endpoint peer;
    (void)directory.listener.Accept(peer);

    const auto run = [&](std::string reply) {
        directory.answer = [reply = std::move(reply)](std::string_view) {
            return reply;
        };
        EXPECT_TRUE(exchange.Start(directory.Endpoint(), "LIST\n", kStart));
        Eventually([&] {
            if (exchange.Poll(kStart) == DirectoryExchange::State::Running)
                directory.Serve(kStart);
            return exchange.Status() != DirectoryExchange::State::Running;
        });
        return exchange.Status();
    };
    EXPECT_EQ(run("OK\n"), DirectoryExchange::State::Done);
    EXPECT_EQ(exchange.Reply(), "OK\n");
    EXPECT_EQ(run("OK"), DirectoryExchange::State::Failed);
    EXPECT_EQ(run(std::string(kDirectoryReplyBytes, 'x') + "\n"), DirectoryExchange::State::Failed);
}

TEST(DirectoryExchange, PageDecoderRejectsMalformedAnswers) {
    DirectoryQuery query{.local = Identity(), .limit = 2, .after = {}};
    const auto a = EncodeBeacon(Server(4000));
    const auto b = EncodeBeacon(Server(4001));
    const auto c = EncodeBeacon(Server(4002));
    const std::string open = "reachable\tcompatible\topen\t";

    const auto page = DecodeDirectoryPage("OK\t127.0.0.1:4001\n" + open + a + open + b, query);
    if (!page) {
        FAIL() << "the page was refused";
    }
    EXPECT_EQ(page->listings.size(), 2u);
    EXPECT_EQ(page->next, "127.0.0.1:4001");
    EXPECT_TRUE(page->listings[0].compatible);
    EXPECT_TRUE(DecodeDirectoryPage("OK\t-\n", query));
    const auto limited = DecodeDirectoryPage("LIMIT\n", query);
    if (!limited) {
        FAIL() << "the rate limit answer was refused";
    }
    EXPECT_EQ(limited->result, DirectoryResult::RateLimited);

    // The directory's own labels cannot make a different build look compatible.
    auto other = Server(4000);
    other.identity.seed = 7;
    const auto relabelled = DecodeDirectoryPage("OK\t-\n" + open + EncodeBeacon(other), query);
    if (!relabelled) {
        FAIL() << "the relabelled page was refused";
    }
    EXPECT_FALSE(relabelled->listings[0].compatible);

    for (const auto& bad : {std::string(),
                            std::string("OK"),
                            std::string("OK\n"),
                            std::string("OK\t\n"),
                            std::string("NOPE\n"),
                            std::string("LIMIT\nLIMIT\n"),
                            "OK\t-\n" + open,
                            "OK\t-\n" + open + a.substr(0, a.size() - 1),
                            "OK\t-\nmaybe\tcompatible\topen\t" + a,
                            "OK\t-\nreachable\tyes\topen\t" + a,
                            "OK\t-\n" + open + b + open + a,
                            "OK\t-\n" + open + a + open + a,
                            "OK\t-\n" + open + a + open + b + open + c,
                            "OK\t127.0.0.1:4000\n" + open + a + open + b,
                            std::string("OK\t127.0.0.1:4000\n"),
                            "OK\t-\n" + std::string(kDirectoryReplyBytes, 'x')})
        EXPECT_FALSE(DecodeDirectoryPage(bad, query)) << bad.substr(0, 80);
    query.after = "127.0.0.1:4000";
    EXPECT_FALSE(DecodeDirectoryPage("OK\t-\n" + open + a, query));
}

TEST(DirectoryRegistration, HeartbeatsAndSurvivesDirectoryLoss) {
    std::optional<TestDirectory> directory(std::in_place);
    const auto lan_port = FreeUdpPort();
    const auto port = FreeUdpPort();
    const auto endpoint = "127.0.0.1:" + std::to_string(port);
    ASSERT_TRUE(directory->service.Provision(endpoint, Token()));
    auto config = LoopbackHost(port, lan_port);
    config.directory = directory->Endpoint();
    config.directory_token = Token();
    DiscoveryHost host;
    ASSERT_EQ(host.Start(config, kStart), "");
    ServerBrowser browser;
    ASSERT_TRUE(
        browser.Start({.local = Identity(), .lan_port = lan_port, .directory = config.directory}));

    auto now = kStart;
    const auto pump = [&] {
        host.Poll(Players(2), Identity(), now);
        browser.Poll(now);
        if (directory)
            directory->Serve(now);
    };
    ASSERT_TRUE(Eventually([&] {
        pump();
        return host.Stats().directory_accepted == 1;
    }));
    now += kDirectoryRefreshMs;
    ASSERT_TRUE(Eventually([&] {
        pump();
        return host.Stats().directory_accepted == 2;
    }));
    ASSERT_EQ(directory->publications.size(), 2u);
    EXPECT_TRUE(directory->publications[0].starts_with("REGISTER\t" + Token()));
    EXPECT_TRUE(directory->publications[1].starts_with("HEARTBEAT\t" + Token()));
    now += kDirectoryRefreshMs;
    ASSERT_TRUE(Eventually([&] {
        now += 1;
        pump();
        const auto* row = Find(browser, endpoint);
        return browser.Directory() == DirectoryStatus::Available && row != nullptr &&
               row->in_directory && row->on_lan;
    }));

    // The token went only to the directory. Losing it leaves beacons and LAN rows working.
    directory.reset();
    const auto beacons = host.Stats().beacons_sent;
    const auto began = std::chrono::steady_clock::now();
    for (unsigned i = 0; i < 250; ++i) {
        now += 100;
        host.Poll(Players(2), Identity(), now);
        browser.Poll(now);
    }
    const auto spent = std::chrono::steady_clock::now() - began;
    // 250 host polls would take minutes if a lost directory could block one of them.
    EXPECT_LT(spent, std::chrono::seconds(5));
    EXPECT_GT(host.Stats().directory_failed, 0u);
    EXPECT_GE(host.Stats().beacons_sent, beacons + 12);
    EXPECT_EQ(browser.Directory(), DirectoryStatus::Unavailable);
    ASSERT_TRUE(Eventually([&] {
        now += 100;
        host.Poll(Players(2), Identity(), now);
        browser.Poll(now);
        const auto* row = Find(browser, endpoint);
        return row != nullptr && row->on_lan && row->presence == ServerPresence::Online;
    }));
}

// Each message is compared with one built from the public fields alone, so any field added to
// a packet fails here, whatever it holds. The session's private Hello fields are filled with
// parts of a reconnect credential to show that they stop at PublicIdentity.
TEST(DiscoveryHost, NoMessageCarriesAReconnectCredential) {
    const auto credential = Credential();
    // The search itself has to work for the checks below to mean anything.
    ASSERT_TRUE(Reveals("x" + std::string(credential.begin(), credential.end()), credential));
    ASSERT_TRUE(Reveals("seed " + std::to_string(Word(credential, 3)), credential));
    ASSERT_FALSE(Reveals(EncodeBeacon(Server(4000)), credential));

    HelloMsg hello;
    hello.seed = 42;
    hello.preset = "island";
    hello.system_config_identity = "config";
    hello.preset_content_hash = "content";
    hello.hash_cadence_ticks = Word(credential, 0);
    hello.max_frame_bytes = Word(credential, 1);
    hello.retained_byte_limit = Word(credential, 2);
    hello.retained_message_limit = Word(credential, 3);

    TestDirectory directory;
    const auto port = FreeUdpPort();
    const auto endpoint = "127.0.0.1:" + std::to_string(port);
    ASSERT_TRUE(directory.service.Provision(endpoint, Token()));
    const auto lan = DiscoverySocket::Udp({kIpv4Loopback, 0});
    const auto client = DiscoverySocket::Udp({kIpv4Loopback, 0});
    ASSERT_TRUE(lan && client);
    auto config = LoopbackHost(port, lan.LocalEndpoint().value_or(Ipv4Endpoint{}).port);
    config.directory = directory.Endpoint();
    config.directory_token = Token();
    DiscoveryHost host;
    ASSERT_EQ(host.Start(config, kStart), "");
    ServerBrowser browser;
    ASSERT_TRUE(browser.Start(
        {.local = PublicIdentity(hello), .lan = false, .directory = config.directory}));

    const ServerPopulation population{
        .players = 3, .max_players = 4, .bots = 2, .admission = ServerAdmission::ReturningOnly};
    auto expected = Server(port);
    expected.identity.protocol = CurrentSessionProtocol(); // the hello carries the build's own
    expected.players = 3;
    expected.bots = 2;
    expected.admission = ServerAdmission::ReturningOnly;
    const auto beacon = EncodeBeacon(expected);
    ASSERT_FALSE(beacon.empty());

    const std::string nonce(32, 'a');
    ASSERT_TRUE(client.SendTo(EncodeDiscoveryProbe(nonce), {kIpv4Loopback, port}));
    auto now = kStart;
    ASSERT_TRUE(Eventually([&] {
        now += 10;
        host.Poll(population, PublicIdentity(hello), now);
        browser.Poll(now);
        directory.Serve(now);
        const auto* row = Find(browser, endpoint);
        return host.Stats().probes_answered != 0 && directory.publications.size() >= 2 &&
               row != nullptr && row->in_directory;
    }));
    // The screen gets the same values from the directory page.
    const auto* row = Find(browser, endpoint);
    ASSERT_NE(row, nullptr);
    EXPECT_EQ(row->server, expected);
    EXPECT_EQ(row->server.Humans(), 1);
    EXPECT_FALSE(row->full);

    std::array<char, kDiscoveryProbeBytes + 1> buffer{};
    auto read = lan.ReceiveFrom(buffer);
    ASSERT_EQ(read.status, SocketStatus::Ready);
    EXPECT_EQ(std::string_view(buffer.data(), read.size), beacon);
    // The browser probes from its own socket, so this reply answers the challenge above.
    read = client.ReceiveFrom(buffer);
    ASSERT_EQ(read.status, SocketStatus::Ready);
    EXPECT_EQ(std::string_view(buffer.data(), read.size), "LUR1\t" + nonce + "\t" + beacon);

    const auto query = EncodeDirectoryQuery({.local = PublicIdentity(hello), .after = {}});
    ASSERT_FALSE(query.empty());
    bool listed = false;
    for (std::size_t i = 0; i < directory.exchanges.size(); i += 2) {
        const auto& request = directory.exchanges[i];
        const auto& reply = directory.exchanges[i + 1];
        EXPECT_FALSE(Reveals(request, credential) || Reveals(reply, credential));
        if (request.starts_with("LIST")) {
            EXPECT_EQ(request, query);
            if (reply == "OK\t-\n")
                continue;
            listed = true;
            EXPECT_EQ(reply, "OK\t-\nunknown\tcompatible\topen\t" + beacon);
        } else {
            const auto* action = request.starts_with("REGISTER") ? "REGISTER\t" : "HEARTBEAT\t";
            EXPECT_EQ(request, action + Token() + "\t" + beacon);
            EXPECT_EQ(reply, "OK\n");
        }
    }
    EXPECT_TRUE(listed);
}

TEST(ServerBrowser, FollowsDirectoryPagesAndDropsForeignRows) {
    TestDirectory directory;
    for (unsigned i = 0; i < 40; ++i) {
        const auto endpoint = "127.0.0.1:" + std::to_string(4000 + i);
        const auto token = std::string(62, 'b') + std::to_string(10 + i);
        ASSERT_TRUE(directory.service.Provision(endpoint, token));
        ASSERT_EQ(directory.service.Publish(DirectoryAction::Register,
                                            Server(static_cast<std::uint16_t>(4000 + i)),
                                            token,
                                            kStart),
                  DirectoryResult::Accepted);
    }
    auto foreign = Server(4000);
    foreign.endpoint = "8.8.8.8:4000";
    ASSERT_TRUE(directory.service.Provision(foreign.endpoint, std::string(64, 'c')));
    ASSERT_EQ(
        directory.service.Publish(DirectoryAction::Register, foreign, std::string(64, 'c'), kStart),
        DirectoryResult::Accepted);
    ServerBrowser browser;
    ASSERT_TRUE(
        browser.Start({.local = Identity(), .lan = false, .directory = directory.Endpoint()}));
    auto now = kStart;
    ASSERT_TRUE(Eventually([&] {
        now += 1;
        browser.Poll(now);
        directory.Serve(now);
        return browser.Servers().size() >= 40;
    }));
    EXPECT_EQ(browser.Servers().size(), 40u);
    EXPECT_EQ(Find(browser, foreign.endpoint), nullptr);
    EXPECT_FALSE(
        browser.Start({.local = Identity(), .directory = ParseIpv4Endpoint("8.8.8.8:27840")}));
}

} // namespace
