// The body plan the network modes boot with, driven by two real peers.
#include "../support/GameSessionTestWorld.h"
#include "luminumbra_common/net/NetworkSim.h"
#include "luminumbra_common/net/ReplicationAdmission.h"
#include "luminumbra_common/persistence/SavedWorldCatalog.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_server/BalancedBodies.h"
#include "luminumbra_server/ServerWorldRunner.h"

#include <gtest/gtest.h>

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <utility>

namespace {
namespace net = Luminumbra::Net;
namespace server = Luminumbra::Server;

server::ServerWorldRunnerConfig HostConfig(const std::string& root) {
    server::ServerWorldRunnerConfig config;
    config.root_path = root;
    config.seed = "1337";
    config.surface_radius = config.collision_radius = config.test_streaming_radius_cap = 1;
    config.finite_hydrology = false;
    config.avatar_count = 3;
    return config;
}

net::HelloMsg Hello(std::uint32_t id) {
    net::HelloMsg hello;
    hello.client_id = id;
    hello.seed = 1337;
    hello.preset = "default";
    hello.system_config_identity = "balanced-host";
    hello.preset_content_hash = "balanced-host";
    return hello;
}

struct Peer {
    explicit Peer(std::uint32_t client_id)
        : id(client_id)
        , host(wire.A(), net::ReplicationAdmissionRole::Host, Hello(0), client_id)
        , join(wire.B(), net::ReplicationAdmissionRole::Joiner, Hello(client_id), 0)
        , client(client_id, &join) {}

    bool Admit(const net::BodyWireIdentity& theirs, const net::BodyWireIdentity& ours) {
        host.EnableBody(theirs);
        join.EnableBody(ours);
        host.Begin(0);
        join.Begin(0);
        for (int i = 0; i < 2; ++i) {
            host.PumpAdmission(0);
            join.PumpAdmission(0);
        }
        if (!host.admission().body_ready() || !join.admission().body_ready())
            return false;
        client.EnableBody();
        return true;
    }

    // One joiner loop turn, as the network modes run it.
    bool Turn() {
        client.PumpInbound();
        net::UsercmdMsg move;
        move.tick = client.body_replication().snapshot_seq() + 1;
        move.player_id = id;
        move.move_x = 32767;
        return movement.Send(client, move, join.admission().body_command_lead());
    }

    std::uint32_t id;
    net::NetworkSim wire{{.seed = 1337}};
    net::AdmittedReplicationTransport host;
    net::AdmittedReplicationTransport join;
    net::ReplicationClient client;
    server::ServerMovementSender movement;
};

TEST(BodyHostCutover, BalancedHostNeedsAnAvatar) {
    server::ServerWorldRunnerConfig config;
    config.avatar_count = 0;
    EXPECT_FALSE(server::UseBalancedBodies(config));
    EXPECT_FALSE(config.body_plan.has_value());
}

TEST(BodyHostCutover, BalancedHostRunsTwoPeersAndSurvivesOneLeaving) {
    Luminumbra::TestSupport::HeadlessRoot root;
    auto config = HostConfig(root.root_string());
    ASSERT_TRUE(server::UseBalancedBodies(config));
    server::ServerWorldRunner runner(std::move(config));
    ASSERT_TRUE(runner.Boot()) << runner.GetBootError();
    ASSERT_EQ(runner.Avatars().size(), 3u);
    ASSERT_NE(runner.BodyIdentity(), nullptr);

    // A joiner builds the same offer from its own policy, without the world.
    const auto offer = server::BalancedBodyIdentity(runner.BodyIdentity()->rules_revision);
    if (!offer) {
        FAIL() << "offer is missing";
    }
    EXPECT_EQ(*offer, *runner.BodyIdentity());
    auto old_rules = *offer;
    --old_rules.rules_revision;
    Peer stale(1);
    EXPECT_FALSE(stale.Admit(*runner.BodyIdentity(), old_rules));

    auto& server = runner.Replication();
    std::optional<Peer> first(std::in_place, 1);
    Peer second(2);
    if (!first) {
        FAIL() << "first is missing";
    }
    ASSERT_TRUE(first->Admit(*runner.BodyIdentity(), *offer));
    ASSERT_TRUE(second.Admit(*runner.BodyIdentity(), *offer));
    ASSERT_TRUE(runner.AttachClient(1, &first->host));
    ASSERT_TRUE(runner.AttachClient(2, &second.host));
    const float start_1 = runner.Avatars()[1].position.x;
    const float start_2 = runner.Avatars()[2].position.x;
    const float idle_x = runner.Avatars()[0].position.x;

    for (int tick = 0; tick < 60; ++tick) {
        SCOPED_TRACE(tick);
        if (tick == 30) {
            if (!first) {
                FAIL() << "first is missing";
            }
            first->host.Close(); // The host has not noticed yet.
            ASSERT_TRUE(second.Turn());
            server.PumpInbound();
            ASSERT_TRUE(runner.SetAvatarMove(2));
            ASSERT_EQ(runner.RunFixedTicks(1).ticks_executed, 1u);
            EXPECT_TRUE(runner.BroadcastBodies());
            runner.StopAvatarMove(1);
            first.reset();
            continue;
        }
        if (first) {
            ASSERT_TRUE(first->Turn());
        }
        ASSERT_TRUE(second.Turn());
        server.PumpInbound();
        if (first) {
            ASSERT_TRUE(runner.SetAvatarMove(1));
        }
        ASSERT_TRUE(runner.SetAvatarMove(2));
        ASSERT_EQ(runner.RunFixedTicks(1).ticks_executed, 1u);
        ASSERT_TRUE(runner.BroadcastBodies());
    }
    second.client.PumpInbound();
    server.PumpInbound();

    EXPECT_GT(runner.Avatars()[1].position.x - start_1, 0.5f);
    EXPECT_GT(runner.Avatars()[2].position.x - start_2, 0.5f);
    EXPECT_NEAR(runner.Avatars()[0].position.x, idle_x, 0.01f);
    EXPECT_EQ(second.client.body_replication().records().size(), 3u);
    const auto seen = second.movement.ControlledX(second.client);
    if (!seen) {
        FAIL() << "seen is missing";
    }
    EXPECT_NEAR(*seen, runner.Avatars()[2].position.x, 0.01f);
    // The soak gates read these; a body link must not report an idle zero.
    EXPECT_EQ(server.AckedSnapshotSeq(2), second.client.body_replication().snapshot_seq());
    EXPECT_EQ(server.SnapshotAge(2), 0u);
    EXPECT_GT(server.last_broadcast_max_client_bytes(), 0u);
}

// Both ends exchange their session rules; no body offer is involved.
bool SessionsAgree(const std::string& ours, const std::string& theirs) {
    net::NetworkSim wire{{.seed = 1337}};
    auto host_hello = Hello(0);
    auto join_hello = Hello(1);
    host_hello.system_config_identity = ours;
    join_hello.system_config_identity = theirs;
    net::AdmittedReplicationTransport host(
        wire.A(), net::ReplicationAdmissionRole::Host, host_hello, 1);
    net::AdmittedReplicationTransport join(
        wire.B(), net::ReplicationAdmissionRole::Joiner, join_hello, 0);
    host.Begin(0);
    join.Begin(0);
    for (int i = 0; i < 2; ++i) {
        host.PumpAdmission(0);
        join.PumpAdmission(0);
    }
    return host.admission().admitted() && join.admission().admitted();
}

std::string SaveError(const std::filesystem::path& root, std::uint32_t revision) {
    const auto save = root / "worlds/saves/older";
    std::filesystem::create_directories(save);
    std::ofstream(save / "world_info.json", std::ios::trunc)
        << R"({"container_version":2,"terrainGenerationRevision":1,"authorityRulesRevision":)"
        << revision << R"(,"name":"Older","seed":"1337","worldType":"default","creationTime":1})";
    return Luminumbra::Persistence::InspectSavedWorld(root, "older").error;
}

// Player bodies moved both region profiles to new rules. Peers and saves that
// still hold the legacy player must not open under them; ReplayModeAdmission
// holds the replay half.
TEST(BodyHostCutover, Identity) {
    struct Profile {
        bool regions;
        std::uint32_t revision;
        const char* current;
        const char* legacy_player;
    };
    for (const auto& profile : {Profile{false, 21, "d1a78ca3525730e8", "777187cfc7a26889"},
                                Profile{true, 26, "e036440a9367a6d2", "8beb22a82a91d65d"}}) {
        SCOPED_TRACE(profile.regions);
        Luminumbra::world::GameSession session;
        session.SetActiveRegionsEnabled(profile.regions);
        const auto revision = session.EffectiveIdentityValues().EffectiveAuthorityRulesRevision();
        EXPECT_EQ(revision, profile.revision);
        const auto identity = session.SystemConfigIdentity();
        EXPECT_EQ(identity, profile.current);
        EXPECT_TRUE(SessionsAgree(identity, identity));
        EXPECT_FALSE(SessionsAgree(identity, profile.legacy_player));
        EXPECT_FALSE(SessionsAgree(profile.legacy_player, identity));

        const auto ours = server::BalancedBodyIdentity(revision);
        const auto theirs = server::BalancedBodyIdentity(revision - 1);
        if (!ours) {
            FAIL() << "ours is missing";
        }
        if (!theirs) {
            FAIL() << "theirs is missing";
        }
        EXPECT_TRUE(Peer(1).Admit(*ours, *ours));
        EXPECT_FALSE(Peer(1).Admit(*ours, *theirs));
    }
    // One save marker covers both profiles.
    Luminumbra::TestSupport::HeadlessRoot root;
    const std::filesystem::path path(root.root_string());
    const auto older = SaveError(path, 25);
    EXPECT_NE(older.find("predates authority rules revision 26"), std::string::npos) << older;
    const auto current = SaveError(path, 26);
    EXPECT_EQ(current.find("authority rules revision"), std::string::npos) << current;
}

TEST(BodyHostCutover, MovementSenderKeepsTheAgreedLead) {
    Luminumbra::TestSupport::HeadlessRoot root;
    auto config = HostConfig(root.root_string());
    config.avatar_count = 2;
    ASSERT_TRUE(server::UseBalancedBodies(config));
    server::ServerWorldRunner runner(std::move(config));
    ASSERT_TRUE(runner.Boot()) << runner.GetBootError();
    Peer peer(1);
    ASSERT_TRUE(peer.Admit(*runner.BodyIdentity(), *runner.BodyIdentity()));
    // Before the setup arrives nothing is sent, and that is not an error.
    EXPECT_TRUE(peer.movement.Send(peer.client, {.tick = 1, .player_id = 1}, 8));
    ASSERT_TRUE(runner.AttachClient(1, &peer.host));
    ASSERT_EQ(peer.join.admission().body_command_lead(), net::kMaxBodyCommandLeadTicks);
    ASSERT_TRUE(peer.Turn());
    ASSERT_TRUE(peer.Turn()); // Sealed ticks are not sent again.
    runner.Replication().PumpInbound();
    const auto* inbox = runner.Replication().BodyInbox(1);
    ASSERT_NE(inbox, nullptr);
    EXPECT_EQ(inbox->ledger().buffered_commands(), std::size_t{net::kMaxBodyCommandLeadTicks});
}
} // namespace
