#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "luminumbra_common/network/NetworkLoopbackAuthority.h"
#include "luminumbra_server/modes/ModeHelpers.h"
#include "support/SystemConfigVariants.h"
#include "support/UniqueTempPath.h"

namespace {

using Luminumbra::Net::EncodeHello;
using Luminumbra::Net::HelloMsg;
using Luminumbra::Net::ReplicationClient;
using Luminumbra::Net::ReplicationServer;
using Luminumbra::Net::TcpTransport;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

// Only socket delivery is asynchronous. Handshake time stays fixed at the
// caller's injected value, so no test waits for the real Hello timeout.
template<typename Predicate>
bool WaitUntil(Predicate ready) {
    const auto deadline = Clock::now() + 5s;
    while (Clock::now() < deadline) {
        if (ready()) {
            return Clock::now() < deadline;
        }
        std::this_thread::sleep_for(5ms);
    }
    return false;
}

bool Closed(TcpTransport& peer) {
    std::vector<std::uint8_t> frame;
    (void)peer.TryReceiveFrame(frame);
    return !peer.IsPeerConnected();
}

class RuntimeTcpHelloTest : public ::testing::Test {
protected:
    void SetUp() override {
        ServerCliOptions options;
        options.port = 0;
        ASSERT_TRUE(host.Listen(options, 1));
        ASSERT_NE(host.port(), 0);
        expected.client_id = 1;
        expected.system_config_identity = "runtime-test-config";
        expected.preset_content_hash = "runtime-test-preset";
        ASSERT_TRUE(peer.Connect(options.host, host.port(), 1000));
        ASSERT_TRUE(WaitUntil([&]() {
            EXPECT_FALSE(Poll(accepted_at));
            return host.pending_count() == 1;
        }));
    }

    bool Poll(Clock::time_point now) {
        return !host.Poll(expected, 0, now).empty();
    }

    void ExpectReleased() {
        EXPECT_EQ(host.pending_count(), 0u);
        EXPECT_EQ(host.slots().front().transport, nullptr);
        EXPECT_FALSE(host.slots().front().accepted);
    }

    RuntimeTcpHost host;
    TcpTransport peer;
    HelloMsg expected;
    const Clock::time_point accepted_at{100s};
    const Clock::time_point deadline = accepted_at + RuntimeTcpHost::kHelloTimeout;
};

TEST_F(RuntimeTcpHelloTest, SilentPeerExpiresAndFreesSlot) {
    EXPECT_FALSE(Poll(deadline - 1ms));
    EXPECT_EQ(host.pending_count(), 1u);
    EXPECT_FALSE(Closed(peer));
    EXPECT_FALSE(Poll(deadline));
    ExpectReleased();
    ASSERT_TRUE(WaitUntil([&]() { return Closed(peer); }));
}

TEST_F(RuntimeTcpHelloTest, HelloBeforeDeadlineIsAcceptedAndRetainsFollowingFrame) {
    ASSERT_TRUE(peer.SendFrame(EncodeHello(expected)));
    // The small first-frame limit must leave subsequent replication frames intact.
    const std::vector<std::uint8_t> following_frame(8192, 42);
    ASSERT_TRUE(peer.SendFrame(following_frame));
    ASSERT_TRUE(WaitUntil([&]() { return Poll(deadline - 1ms); }));
    const auto& slot = host.slots().front();
    EXPECT_TRUE(slot.accepted);
    EXPECT_EQ(host.pending_count(), 0u);
    ASSERT_NE(slot.transport, nullptr);
    EXPECT_FALSE(Poll(deadline + 1s));
    EXPECT_TRUE(slot.transport->IsPeerConnected());
    std::vector<std::uint8_t> received;
    ASSERT_TRUE(WaitUntil([&]() { return slot.transport->TryReceiveFrame(received); }));
    EXPECT_EQ(received, following_frame);
}

TEST_F(RuntimeTcpHelloTest, SlotAcceptsNewConnectionAfterExpiryWithFreshDeadline) {
    ASSERT_FALSE(Poll(deadline));
    ExpectReleased();
    peer.Close();

    const auto reaccepted_at = deadline + 1s;
    TcpTransport replacement;
    ASSERT_TRUE(replacement.Connect("127.0.0.1", host.port(), 1000));
    ASSERT_TRUE(WaitUntil([&]() {
        EXPECT_FALSE(Poll(reaccepted_at));
        return host.pending_count() == 1;
    }));
    ASSERT_TRUE(replacement.SendFrame(EncodeHello(expected)));
    const auto new_deadline = reaccepted_at + RuntimeTcpHost::kHelloTimeout;
    ASSERT_TRUE(WaitUntil([&]() { return Poll(new_deadline - 1ms); }));
    EXPECT_TRUE(host.slots().front().accepted);
    EXPECT_EQ(host.pending_count(), 0u);
}

TEST_F(RuntimeTcpHelloTest, DisconnectBeforeDeadlineReleasesSlot) {
    peer.Close();
    ASSERT_TRUE(WaitUntil([&]() {
        EXPECT_FALSE(Poll(accepted_at + 1s));
        return host.pending_count() == 0;
    }));
    ExpectReleased();
}

TEST_F(RuntimeTcpHelloTest, HelloAtDeadlineCannotReviveExpiredSlot) {
    ASSERT_TRUE(peer.SendFrame(EncodeHello(expected)));
    EXPECT_FALSE(Poll(deadline));
    ExpectReleased();
}

TEST_F(RuntimeTcpHelloTest, MismatchedIdentityBeforeDeadlineStillReleasesSlot) {
    auto hello = expected;
    hello.preset_content_hash = "incompatible";
    ASSERT_TRUE(peer.SendFrame(EncodeHello(hello)));
    ASSERT_TRUE(WaitUntil([&]() {
        EXPECT_FALSE(Poll(accepted_at + 1s));
        return host.pending_count() == 0;
    }));
    ExpectReleased();
}

TEST_F(RuntimeTcpHelloTest, CurrentAuthorityRefusesLegacyPeerBeforeAdmission) {
    Luminumbra::world::GameSession session;
    expected.system_config_identity = session.SystemConfigIdentity();
    auto hello = expected;
    hello.system_config_identity = session.LegacyRevision3SystemConfigIdentity();
    ASSERT_NE(hello.system_config_identity, expected.system_config_identity);
    ASSERT_TRUE(peer.SendFrame(EncodeHello(hello)));
    ASSERT_TRUE(WaitUntil([&]() {
        EXPECT_FALSE(Poll(accepted_at + 1s));
        return host.pending_count() == 0;
    }));
    ExpectReleased();
}

TEST_F(RuntimeTcpHelloTest, LegacyAuthorityRefusesCurrentPeerBeforeAdmission) {
    Luminumbra::world::GameSession session;
    expected.system_config_identity = session.LegacyRevision3SystemConfigIdentity();
    auto hello = expected;
    hello.system_config_identity = session.SystemConfigIdentity();
    ASSERT_NE(hello.system_config_identity, expected.system_config_identity);
    ASSERT_TRUE(peer.SendFrame(EncodeHello(hello)));
    ASSERT_TRUE(WaitUntil([&]() {
        EXPECT_FALSE(Poll(accepted_at + 1s));
        return host.pending_count() == 0;
    }));
    ExpectReleased();
}

TEST_F(RuntimeTcpHelloTest, SpeciesBrainMismatchRefusesAdmissionAndClosesPeer) {
    const Luminumbra::TestSupport::SpeciesIdentityFixture content;
    const auto baseline = content.Resolve();
    ASSERT_TRUE(baseline.ok);
    expected.preset_content_hash = baseline.preset_content_hash;
    content.Write("deer.json", R"({"id":"deer","brain":{"wander_weight":0.9}})");
    const auto changed = content.Resolve();
    ASSERT_TRUE(changed.ok);
    ASSERT_NE(changed.preset_content_hash, expected.preset_content_hash);
    auto hello = expected;
    hello.preset_content_hash = changed.preset_content_hash;
    ASSERT_TRUE(peer.SendFrame(EncodeHello(hello)));
    ASSERT_TRUE(WaitUntil([&]() {
        EXPECT_FALSE(Poll(accepted_at + 1s));
        return host.pending_count() == 0;
    }));
    ExpectReleased();
    ASSERT_TRUE(WaitUntil([&]() { return Closed(peer); }));
}

TEST_F(RuntimeTcpHelloTest, IdenticalSpeciesBytesFromAnotherRootAreAdmitted) {
    const Luminumbra::TestSupport::SpeciesIdentityFixture host_content, peer_content;
    const auto host_identity = host_content.Resolve(), peer_identity = peer_content.Resolve();
    ASSERT_TRUE(host_identity.ok);
    ASSERT_TRUE(peer_identity.ok);
    ASSERT_EQ(host_identity.preset_content_hash, peer_identity.preset_content_hash);
    expected.preset_content_hash = host_identity.preset_content_hash;
    auto hello = expected;
    hello.preset_content_hash = peer_identity.preset_content_hash;
    ASSERT_TRUE(peer.SendFrame(EncodeHello(hello)));
    ASSERT_TRUE(WaitUntil([&]() { return Poll(deadline - 1ms); }));
    EXPECT_TRUE(host.slots().front().accepted);
    ASSERT_NE(host.slots().front().transport, nullptr);
    EXPECT_TRUE(host.slots().front().transport->IsPeerConnected());
    EXPECT_EQ(host.pending_count(), 0u);
}

TEST_F(RuntimeTcpHelloTest, WrongClientIdBeforeDeadlineStillReleasesSlot) {
    auto hello = expected;
    hello.client_id += 1;
    ASSERT_TRUE(peer.SendFrame(EncodeHello(hello)));
    ASSERT_TRUE(WaitUntil([&]() {
        EXPECT_FALSE(Poll(accepted_at + 1s));
        return host.pending_count() == 0;
    }));
    ExpectReleased();
}

TEST_F(RuntimeTcpHelloTest, RejectsTrailingBytesAndClosesPeer) {
    auto frame = EncodeHello(expected);
    frame.push_back(0);
    ASSERT_TRUE(peer.SendFrame(frame));
    ASSERT_TRUE(WaitUntil([&]() {
        EXPECT_FALSE(Poll(accepted_at));
        return Closed(peer);
    }));
    ExpectReleased();
}

class RuntimeTcpHostTest : public ::testing::Test {
protected:
    void SetUp() override {
        options.port = 0;
        options.artifact_path = discovery.Path().string();
        ASSERT_TRUE(host.Listen(options, 2));
        ASSERT_NE(host.port(), 0);
        std::ifstream input(discovery.Path());
        ASSERT_TRUE(input);
        const auto record = nlohmann::json::parse(input);
        const auto& endpoint = record.at("endpoint");
        ASSERT_EQ(endpoint.at("transport"), "tcp");
        address = endpoint.at("host").get<std::string>();
        port = endpoint.at("port").get<std::uint16_t>();
        ASSERT_EQ(address, options.host);
        ASSERT_EQ(port, host.port());
        expected.system_config_identity = "runtime-test-config";
        expected.preset_content_hash = "runtime-test-preset";
    }

    bool Join(TcpTransport& peer, std::uint32_t id) const {
        auto hello = expected;
        hello.client_id = id;
        return peer.Connect(address, port, 1000) && peer.SendFrame(EncodeHello(hello));
    }

    void Pump() {
        server.PumpInbound();
        leaves += host.Prune(server, tick, [&](std::uint32_t id) { stopped.push_back(id); });
        for (const auto* slot : host.Poll(expected, tick, now)) {
            server.AddClient(slot->client_id, slot->transport.get());
            ++joins;
        }
    }

    void Advance() {
        Pump();
        Luminumbra::Net::ReplEntityState avatar;
        avatar.entity_id = 1;
        server.BroadcastSnapshot(++tick, {avatar});
    }

    bool Mirrored(ReplicationClient& client) {
        return WaitUntil([&]() {
            client.PumpInbound();
            return client.has_snapshot() && client.snapshot().server_tick == tick;
        });
    }

    Luminumbra::TestSupport::ScopedTempFile discovery{"tcp-", ".json"};
    ServerCliOptions options;
    RuntimeTcpHost host;
    ReplicationServer server;
    HelloMsg expected;
    std::string address;
    std::uint16_t port = 0;
    Clock::time_point now{100s};
    std::uint64_t tick = 0;
    std::uint32_t joins = 0;
    std::uint32_t leaves = 0;
    std::vector<std::uint32_t> stopped;
};

TEST_F(RuntimeTcpHostTest, DirectAndDiscoveredClientsJoinLateLeaveAndReconnectOnOnePort) {
    Advance();
    for (std::uint32_t cycle = 1; cycle <= 2; ++cycle) {
        // Dial the direct endpoint in reverse id order. A port-offset listener cannot
        // admit player two here, even while player one's slot is vacant.
        TcpTransport direct;
        auto hello = expected;
        hello.client_id = 2;
        ASSERT_TRUE(direct.Connect(options.host, host.port(), 1000));
        ASSERT_TRUE(direct.SendFrame(EncodeHello(hello)));
        ReplicationClient second(2, &direct);
        ASSERT_TRUE(WaitUntil([&]() {
            Pump();
            return server.has_client(2);
        }));
        EXPECT_FALSE(server.has_client(1));
        EXPECT_EQ(server.AckedSnapshotSeq(2), 0u);
        EXPECT_EQ(server.LatestUsercmd(2), nullptr);
        Advance();
        ASSERT_TRUE(Mirrored(second));
        Luminumbra::Net::UsercmdMsg cmd;
        cmd.tick = tick;
        cmd.player_id = 2;
        second.SendUsercmd(cmd);
        ASSERT_TRUE(WaitUntil([&]() {
            Pump();
            return server.LatestUsercmd(2) && server.AckedSnapshotSeq(2) > 0;
        }));

        TcpTransport discovered;
        ASSERT_TRUE(Join(discovered, 1));
        ReplicationClient first(1, &discovered);
        ASSERT_TRUE(WaitUntil([&]() {
            Pump();
            return server.client_count() == 2;
        }));
        EXPECT_EQ(host.slots().front().joined_tick, tick);
        EXPECT_LT(host.slots().back().joined_tick, tick);
        Advance();
        ASSERT_TRUE(Mirrored(first));
        ASSERT_TRUE(Mirrored(second));
        EXPECT_EQ(joins, 2 * cycle);

        direct.Close();
        ASSERT_TRUE(WaitUntil([&]() {
            Pump();
            return !server.has_client(2);
        }));
        EXPECT_EQ(host.slots().back().left_tick, tick);
        EXPECT_EQ(host.slots().back().transport, nullptr);
        EXPECT_GT(host.slots().back().last_ack, 0u);
        Advance();
        ASSERT_TRUE(Mirrored(first));
        discovered.Close();
        ASSERT_TRUE(WaitUntil([&]() {
            Pump();
            return server.client_count() == 0;
        }));
        EXPECT_EQ(leaves, 2 * cycle);
        Advance();
    }
    EXPECT_EQ(stopped, (std::vector<std::uint32_t>{2, 1, 2, 1}));
}

// Discovery publishes this, so it has to agree with what admission does.
TEST_F(RuntimeTcpHostTest, PopulationFollowsAdmission) {
    const auto expect = [&](std::uint32_t players) {
        const auto population = host.Population();
        EXPECT_EQ(population.players, players);
        EXPECT_EQ(population.max_players, 2u);
        EXPECT_EQ(population.bots, 0u);
        EXPECT_EQ(population.admission, Luminumbra::Net::ServerAdmission::AcceptingNew);
    };
    expect(0);
    // The second peer takes the place that the first one left. It has no link to the first,
    // so the host does accept a new player there.
    for (unsigned round = 0; round < 2; ++round) {
        TcpTransport peer;
        ASSERT_TRUE(Join(peer, 1));
        ASSERT_TRUE(WaitUntil([&]() {
            Pump();
            return server.client_count() == 1;
        }));
        expect(1);
        peer.Close();
        ASSERT_TRUE(WaitUntil([&]() {
            Pump();
            return server.client_count() == 0;
        }));
        expect(0);
    }
}

TEST_F(RuntimeTcpHostTest, StalledAndIncompatiblePeersCannotDelayAdmissionOrSnapshots) {
    TcpTransport stalled;
    ASSERT_TRUE(stalled.Connect(address, port, 1000));
    ASSERT_TRUE(WaitUntil([&]() {
        Pump();
        return host.pending_count() == 1;
    }));
    const auto expires = now + RuntimeTcpHost::kHelloTimeout;
    Advance();
    now += 1s;
    TcpTransport incompatible;
    ASSERT_TRUE(incompatible.Connect(address, port, 1000));
    auto hello = expected;
    hello.client_id = 1;
    ++hello.protocol_version;
    ASSERT_TRUE(incompatible.SendFrame(EncodeHello(hello)));
    TcpTransport healthy;
    ASSERT_TRUE(Join(healthy, 1));
    ReplicationClient client(1, &healthy);
    ASSERT_TRUE(WaitUntil([&]() {
        Pump();
        return Closed(incompatible) && server.has_client(1);
    }));
    ASSERT_EQ(joins, 1u);
    ASSERT_EQ(server.client_count(), 1u);
    for (int i = 0; i < 3; ++i) {
        Advance();
        ASSERT_TRUE(Mirrored(client));
        EXPECT_EQ(host.pending_count(), 1u);
        EXPECT_FALSE(Closed(stalled));
    }
    now = expires;
    Advance();
    EXPECT_EQ(host.pending_count(), 0u);
    ASSERT_TRUE(WaitUntil([&]() { return Closed(stalled); }));
    ASSERT_TRUE(Mirrored(client));
    EXPECT_EQ(leaves, 0u);
}

TEST_F(RuntimeTcpHostTest, FullPendingPoolStillAdmitsHealthyClient) {
    std::array<TcpTransport, 32> stalled{};
    for (auto& peer : stalled) {
        ASSERT_TRUE(peer.Connect(address, port, 1000));
        Pump();
    }
    ASSERT_TRUE(WaitUntil([&]() {
        Pump();
        return host.pending_count() == stalled.size();
    }));
    TcpTransport healthy;
    ASSERT_TRUE(Join(healthy, 2));
    ASSERT_TRUE(WaitUntil([&]() {
        Pump();
        return server.has_client(2);
    }));
    EXPECT_LE(host.pending_count(), stalled.size());
    ReplicationClient client(2, &healthy);
    Advance();
    ASSERT_TRUE(Mirrored(client));
}

TEST_F(RuntimeTcpHostTest, DuplicateAndReservedIdsCannotReplaceLiveClient) {
    TcpTransport owner;
    ASSERT_TRUE(Join(owner, 2));
    ReplicationClient client(2, &owner);
    ASSERT_TRUE(WaitUntil([&]() {
        Pump();
        return server.has_client(2);
    }));
    TcpTransport duplicate;
    TcpTransport reserved;
    ASSERT_TRUE(Join(duplicate, 2));
    ASSERT_TRUE(Join(reserved, 0));
    ASSERT_TRUE(WaitUntil([&]() {
        Pump();
        return Closed(duplicate) && Closed(reserved);
    }));
    EXPECT_EQ(joins, 1u);
    EXPECT_EQ(server.client_count(), 1u);
    Advance();
    ASSERT_TRUE(Mirrored(client));
}

// 127.0.0.2 reaches this computer too, but only a listener on every interface accepts it.
TEST(RuntimeTcpEndpointTest, OnlyAnExplicitAddressAcceptsMoreThanLoopback) {
    const auto accepts = [](const ServerCliOptions& options, const char* address) {
        RuntimeTcpHost host;
        EXPECT_TRUE(host.Listen(options, 1));
        TcpTransport peer;
        return peer.Connect(address, host.port(), 1000);
    };
    ServerCliOptions options;
    options.port = 0;
    EXPECT_TRUE(accepts(options, "127.0.0.1"));
    EXPECT_FALSE(accepts(options, "127.0.0.2"));
    options.host = "127.0.0.1";
    EXPECT_FALSE(accepts(options, "127.0.0.2"));
    options.host = "0.0.0.0";
    EXPECT_TRUE(accepts(options, "127.0.0.1"));
    EXPECT_TRUE(accepts(options, "127.0.0.2"));
}

TEST(RuntimeTcpEndpointTest, InvalidBindAddressCannotBeAdvertised) {
    Luminumbra::TestSupport::ScopedTempFile discovery{"tcp-", ".json"};
    ServerCliOptions options;
    options.port = 0;
    options.host = "invalid";
    options.artifact_path = discovery.Path().string();
    RuntimeTcpHost host;
    EXPECT_FALSE(host.Listen(options, 2));
    EXPECT_FALSE(std::filesystem::exists(discovery.Path()));
}

TEST(RuntimeTcpEndpointTest, FirstFrameLimitRejectsOversizedPayloadBeforeDelivery) {
    Luminumbra::Net::TcpListener listener;
    ASSERT_TRUE(listener.Listen(0, /*backlog=*/1, "127.0.0.1"));
    TcpTransport peer;
    ASSERT_TRUE(peer.Connect("127.0.0.1", listener.port(), 1000));
    std::unique_ptr<TcpTransport> accepted;
    ASSERT_TRUE(WaitUntil([&]() {
        accepted = listener.AcceptOne(64);
        return accepted != nullptr;
    }));
    ASSERT_TRUE(peer.SendFrame(std::vector<std::uint8_t>(65, 1)));
    std::vector<std::uint8_t> received;
    ASSERT_TRUE(WaitUntil([&]() {
        EXPECT_FALSE(accepted->TryReceiveFrame(received));
        return !accepted->IsPeerConnected();
    }));
    EXPECT_TRUE(received.empty());
}

// Red: the small limit ended with the first frame, so a stranger could announce 64 MiB next.
TEST(RuntimeTcpEndpointTest, AFrameLimitOutlivesTheFirstFrame) {
    Luminumbra::Net::TcpListener listener;
    ASSERT_TRUE(listener.Listen(0, /*backlog=*/1, "127.0.0.1"));
    TcpTransport peer;
    ASSERT_TRUE(peer.Connect("127.0.0.1", listener.port(), 1000));
    std::unique_ptr<TcpTransport> accepted;
    ASSERT_TRUE(WaitUntil([&]() {
        accepted = listener.AcceptOne(64);
        return accepted != nullptr;
    }));
    EXPECT_EQ(accepted->PeerAddress(), "127.0.0.1");
    EXPECT_EQ(TcpTransport{}.PeerAddress(), "");
    accepted->LimitReceiveFrames(100);
    ASSERT_TRUE(peer.SendFrame(std::vector<std::uint8_t>(64, 1)));
    ASSERT_TRUE(peer.SendFrame(std::vector<std::uint8_t>(100, 2)));
    ASSERT_TRUE(peer.SendFrame(std::vector<std::uint8_t>(101, 3)));
    std::vector<std::uint8_t> received;
    for (const std::size_t size : {64u, 100u}) {
        ASSERT_TRUE(WaitUntil([&]() { return accepted->TryReceiveFrame(received); }));
        EXPECT_EQ(received.size(), size);
    }
    ASSERT_TRUE(WaitUntil([&]() {
        EXPECT_FALSE(accepted->TryReceiveFrame(received));
        return !accepted->IsPeerConnected();
    }));
}

Luminumbra::Net::BodyWireIdentity BodyRules() {
    const luminumbra::body::FeatureCaps caps;
    const luminumbra::body::VerbSupport support;
    Luminumbra::Net::BodyWireIdentity id;
    id.rules_revision = 7;
    id.body_digest = std::string(64, 'a');
    id.rig_digest = std::string(64, 'b');
    id.item_digest = std::string(64, 'c');
    id.module_digest = std::string(64, 'd');
    id.plugin_features = caps.plugin_features;
    id.state_bytes = caps.state_bytes;
    id.id_length = caps.id_length;
    id.events = caps.events;
    id.core_handling_mask = support.core_handling_mask;
    id.modules = support.modules;
    id.policy_epoch = 1;
    id.max_command_lead_ticks = 4;
    return id;
}

// The slot opens only after the body rules match as well.
TEST_F(RuntimeTcpHelloTest, BodyHostOpensTheSlotAfterBodyAdmission) {
    host.SetBodyIdentity(BodyRules());
    ASSERT_TRUE(peer.SendFrame(EncodeHello(expected)));
    for (int i = 0; i < 10; ++i) {
        EXPECT_FALSE(Poll(accepted_at));
        std::this_thread::sleep_for(5ms);
    }
    EXPECT_EQ(host.pending_count(), 1u);
    EXPECT_FALSE(host.slots().front().accepted);

    Luminumbra::Net::AdmittedReplicationTransport gate(
        peer, Luminumbra::Net::ReplicationAdmissionRole::Joiner, expected, 0);
    gate.EnableBody(BodyRules());
    gate.Begin(0);
    bool joined = false;
    ASSERT_TRUE(WaitUntil([&]() {
        gate.PumpAdmission(0);
        joined = Poll(accepted_at) || joined;
        return joined && gate.admission().body_ready();
    })) << gate.admission().reason();
    const auto& slot = host.slots().front();
    ASSERT_NE(slot.gate, nullptr);
    EXPECT_EQ(slot.link(), slot.gate.get());
    EXPECT_TRUE(slot.gate->admission().body_ready());
    EXPECT_EQ(slot.gate->admission().body_command_lead(), 4u);
}

TEST_F(RuntimeTcpHelloTest, BodyHostRefusesOtherRulesAndASilentJoiner) {
    host.SetBodyIdentity(BodyRules());
    ASSERT_TRUE(peer.SendFrame(EncodeHello(expected)));
    auto rules = BodyRules();
    ++rules.rules_revision;
    Luminumbra::Net::AdmittedReplicationTransport gate(
        peer, Luminumbra::Net::ReplicationAdmissionRole::Joiner, expected, 0);
    gate.EnableBody(rules);
    gate.Begin(0);
    ASSERT_TRUE(WaitUntil([&]() {
        gate.PumpAdmission(0);
        EXPECT_FALSE(Poll(accepted_at));
        return host.pending_count() == 0;
    }));
    ExpectReleased();

    // A legacy joiner that stops after the raw Hello does not hold the slot forever.
    TcpTransport legacy;
    ASSERT_TRUE(legacy.Connect("127.0.0.1", host.port(), 1000));
    ASSERT_TRUE(legacy.SendFrame(EncodeHello(expected)));
    ASSERT_TRUE(WaitUntil([&]() {
        EXPECT_FALSE(Poll(accepted_at));
        return host.pending_count() == 1;
    }));
    // Wait until the raw Hello was read, then let the admission limit pass.
    std::this_thread::sleep_for(50ms);
    EXPECT_FALSE(Poll(accepted_at));
    EXPECT_FALSE(Poll(accepted_at + 6s));
    ExpectReleased();
}

TEST(RuntimeTcpEndpointTest, ReportsShareOneTcpPortAndKeepUdpOffsets) {
    using namespace luminumbra::network;
    auto report = BuildNetworkMultiClientAcceptFixture(2, 27015);
    ASSERT_TRUE(report.passed);
    EXPECT_EQ(report.tcpAcceptPorts, (std::vector<std::uint16_t>{27015, 27015}));
    EXPECT_EQ(report.udpAcceptPorts, (std::vector<std::uint16_t>{27015, 27016}));
    report.tcpAcceptPorts = report.udpAcceptPorts;
    EXPECT_FALSE(NetworkMultiClientAcceptMeetsBaseline(report));

    // A shared TCP endpoint works even when there is no room for a second port.
    auto runtime = BuildNetworkRuntimeJoinLeaveFixture(2, 65535);
    ASSERT_TRUE(runtime.passed);
    ASSERT_EQ(runtime.clients.size(), 2u);
    EXPECT_EQ(runtime.clients.front().acceptPort, 65535);
    EXPECT_EQ(runtime.clients.back().acceptPort, 65535);
    runtime.clients.back().acceptPort = 1;
    EXPECT_FALSE(NetworkRuntimeJoinLeaveMeetsBaseline(runtime));
}

} // namespace
