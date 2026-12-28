#include "../support/BodyAimFixture.h"
#include "../support/GameSessionTestWorld.h"
#include "luminumbra_common/body/BipedGaits.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/core/ComponentRegistry.h"
#include "luminumbra_common/net/BodyPrediction.h"
#include "luminumbra_common/net/NetworkSim.h"
#include "luminumbra_common/net/ReplicationAdmission.h"
#include "luminumbra_server/ServerWorldRunner.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace {
namespace net = Luminumbra::Net;
namespace server = Luminumbra::Server;
namespace body = luminumbra::body;
namespace comp = Luminumbra::Components;
using Runner = server::ServerWorldRunner;

constexpr body::BodyKey kControlled{body::BodyKind::Avatar, 91, 7};
constexpr body::BodyKey kIdle{body::BodyKind::Avatar, 11, 9};
constexpr body::BodyKey kNpc{body::BodyKind::Creature, 91, 7};

server::ServerWorldRunnerConfig Config(const std::string& root) {
    server::ServerWorldRunnerConfig config;
    config.root_path = root;
    config.seed = "1337";
    config.surface_radius = config.collision_radius = config.test_streaming_radius_cap = 1;
    config.finite_hydrology = false;
    config.avatar_count = 2;
    auto& plan = config.body_plan.emplace();
    // Client 1 controls player 0. The NPC even shares its numeric id and generation.
    plan.owners = {{1, 27, kIdle}, {0, 1, kControlled}};
    auto& spawn = plan.spawn;
    const auto rig = aim_fixture::Rig();
    spawn.profile = aim_fixture::Profile(rig);
    spawn.policy_epoch = 3;
    spawn.join_epoch = 5;
    spawn.item_digest = body::Sha256Hex("marker/grip0/2000/80000000");
    spawn.module_digest = body::Sha256Hex(body::kBipedMovementPolicy);
    if (body::CompileShapeSet(rig, 0, spawn.standing) != body::SweepFault::None)
        throw std::runtime_error("standing rig");
    spawn.geometry.push_back(aim_fixture::Box(1, {0, -100000, 0}, {10000, 500, 10000}));
    return config;
}

net::HelloMsg Hello(std::uint32_t id) {
    net::HelloMsg hello;
    hello.client_id = id;
    hello.seed = 1337;
    hello.preset = "default";
    hello.system_config_identity = "transient-server";
    hello.preset_content_hash = "body-cutover";
    return hello;
}

struct Peer {
    net::NetworkSim wire{{.seed = 1337}};
    net::AdmittedReplicationTransport host{
        wire.A(), net::ReplicationAdmissionRole::Host, Hello(0), 1};
    net::AdmittedReplicationTransport join{
        wire.B(), net::ReplicationAdmissionRole::Joiner, Hello(1), 0};
    net::ReplicationClient client{1, &join};

    void Handshake(const net::BodyWireIdentity& identity, bool mismatch = false) {
        host.EnableBody(identity);
        auto offer = identity;
        offer.max_command_lead_ticks = 2;
        if (mismatch)
            ++offer.policy_epoch;
        join.EnableBody(offer);
        host.Begin(0);
        join.Begin(0);
        for (int i = 0; i < 2; ++i) {
            host.PumpAdmission(0);
            join.PumpAdmission(0);
        }
        if (join.admission().body_ready())
            client.EnableBody();
    }
};

const body::IntentLedger& Ledger(Runner& runner, body::BodyKey key) {
    const auto* entry = runner.Session()->BodyRoster().Find(key);
    if (!entry)
        throw std::runtime_error("missing body");
    return entry->ledger;
}

entt::entity Replicated(Runner& runner, std::uint32_t id, std::uint16_t type) {
    auto& registry = runner.Session()->GetRegistry();
    const auto e = registry.create();
    registry.emplace<comp::TransformComponent>(e).position =
        runner.Avatars().front().position + glm::vec3(6.0f, 0.0f, -4.0f);
    auto& rep = registry.emplace<comp::ReplicatedComponent>(e);
    rep.network_id = id;
    rep.type_id = type;
    return e;
}

void CheckProjection(Runner& runner, Peer& peer, std::uint32_t tick) {
    ASSERT_TRUE(runner.BroadcastBodies());
    EXPECT_FALSE(runner.BroadcastBodies());
    peer.client.PumpInbound();
    auto& server = runner.Replication();
    server.PumpInbound();
    const auto* out = server.BodyOut(1);
    ASSERT_NE(out, nullptr);
    const auto& remote = peer.client.body_replication();
    EXPECT_EQ(peer.client.body_consumed_tick(), tick);
    EXPECT_EQ(remote.state_consumed_tick(), tick);
    EXPECT_EQ(remote.snapshot_seq(), tick);
    EXPECT_EQ(remote.state_seq(), tick);
    EXPECT_EQ(out->acked_snapshot_seq(), tick);
    EXPECT_EQ(out->acked_state_seq(), tick);
    EXPECT_FALSE(peer.client.has_snapshot());
    body::BodyRegistry group;
    ASSERT_TRUE(group.Add(*runner.Session()->BodyRoster().Find(kControlled)));
    EXPECT_EQ(remote.state_bytes(), net::EncodeBodyCorrection(group, 3, {tick, tick, tick}));

    auto expected = Luminumbra::World::BuildAvatarReplStates(runner.Avatars());
    const auto entities = Luminumbra::World::BuildEntityReplStates(runner.Session()->GetRegistry());
    expected.insert(expected.end(), entities.begin(), entities.end());
    ASSERT_EQ(remote.records().size(), expected.size());
    EXPECT_EQ(out->ids().live(), expected.size());
    for (const auto& member : expected) {
        const auto id = out->ids().Find(std::uint64_t{member.entity_id} + 1);
        if (!id.has_value())
            FAIL() << "missing network member " << member.entity_id;
        const auto& records = remote.records();
        const auto it = std::ranges::find(records, id->net_id, &net::BodyRecord::net_id);
        ASSERT_NE(it, records.end());
        EXPECT_EQ(it->generation, id->generation);
        EXPECT_EQ(it->px_mm, member.px_mm);
        EXPECT_EQ(it->py_mm, member.py_mm);
        EXPECT_EQ(it->pz_mm, member.pz_mm);
        if (member.entity_id == 0) {
            EXPECT_TRUE(net::MatchesBodyControl(*it, Ledger(runner, kControlled).state()));
        }
    }
}

constexpr auto kFirst = net::UsercmdMsg{.tick = 1, .player_id = 1, .move_x = 32767};

void CheckAdmission(Runner& runner, Peer& peer, const body::ContinuationPlan& spawn) {
    auto& session = *runner.Session();
    ASSERT_NE(runner.BodyIdentity(), nullptr);
    EXPECT_TRUE(session.GetWorldSaveDir().empty());
    EXPECT_EQ(session.GetPhysicsSystem()->avatar_character_slot_count(), 0u);
    const auto& identity = *runner.BodyIdentity();
    EXPECT_EQ(identity.body_digest,
              "9aac3ae92129361bf3e46d213232354e911cc95d716803da6198efb3a2ebef3a");
    EXPECT_EQ(identity.module_digest,
              "2f896a9ee192a6648a2332ac9e23cd6fac79632475823d4b87b4c23d86dd2115");
    EXPECT_EQ(identity.body_digest, spawn.profile->authority_sha256);
    EXPECT_EQ(identity.rig_digest, body::Sha256Hex(aim_fixture::kRig));
    EXPECT_EQ(identity.module_digest, body::ContinuationModuleDigest(spawn));
    EXPECT_EQ(identity.rules_revision,
              session.EffectiveIdentityValues().EffectiveAuthorityRulesRevision());
    ASSERT_EQ(session.GetSimulationTickCount(), 0u);
    auto& server = runner.Replication();
    EXPECT_FALSE(runner.AttachClient(1, &peer.host));
    EXPECT_FALSE(runner.AttachClient(1, &peer.wire.A()));
    Peer denied;
    denied.Handshake(identity, true);
    EXPECT_FALSE(runner.AttachClient(1, &denied.host));
    EXPECT_EQ(server.BodyInbox(1), nullptr);
    peer.Handshake(identity);
    ASSERT_TRUE(peer.host.admission().body_ready()) << peer.host.admission().reason();
    ASSERT_TRUE(peer.client.body_enabled());
    EXPECT_FALSE(runner.AttachClient(3, &peer.host));
    ASSERT_TRUE(runner.AttachClient(1, &peer.host));
    EXPECT_FALSE(runner.AttachClient(1, &peer.host));
    peer.client.PumpInbound();
    const auto* inbox = server.BodyInbox(1);
    ASSERT_NE(inbox, nullptr);
    ASSERT_EQ(inbox->lead_ticks(), 2u);
    EXPECT_EQ(inbox->ledger().state().key, kControlled);
}

void SendCommands(Runner& runner, Peer& peer, server::ServerMovementSender& movement) {
    auto& server = runner.Replication();
    const auto* inbox = server.BodyInbox(1);
    ASSERT_NE(inbox, nullptr);
    // Neither v1 diagnostics nor a packet addressed to a different generation
    // may move the slot selected by the peer.
    runner.SetAvatarMove(1, -1.0f, 0.0f);
    body::BodyIntentV1 stale;
    stale.key = kControlled;
    --stale.key.generation;
    stale.session_epoch = 5;
    stale.control_epoch = 1;
    stale.tick = stale.command_sequence = 1;
    net::BodyCommandEnvelope envelope;
    envelope.packet_sequence = 1;
    envelope.intended_tick = 1;
    envelope.commands.push_back(stale);
    ASSERT_TRUE(
        peer.join.SendFrame(net::EncodeBodyCommand(envelope), net::FrameDelivery::Unreliable));
    server.PumpInbound();
    EXPECT_EQ(inbox->ledger().buffered_commands(), 0u);
    ASSERT_TRUE(movement.Send(peer.client, kFirst));
    ASSERT_TRUE(movement.Send(peer.client, kFirst));
    ASSERT_TRUE(movement.Send(peer.client, {.tick = 2, .player_id = 1, .move_z = 32767}));
    server.PumpInbound();
    ASSERT_EQ(inbox->ledger().buffered_commands(), 2u);
    for (const auto& [tick, command] : inbox->ledger().pending_commands()) {
        std::vector<std::uint8_t> encoded;
        ASSERT_TRUE(body::EncodeIntent(command, encoded).ok());
        EXPECT_EQ(body::HashBytes(encoded),
                  tick == 1 ? 11070102403265116515ull : 8541426670049529139ull);
    }
}

void CheckReconnect(Runner& runner, Peer& rejoin) {
    auto& server = runner.Replication();
    runner.StopAvatarMove(1);
    EXPECT_EQ(server.BodyInbox(1), nullptr);
    EXPECT_EQ(Ledger(runner, kControlled).state().control_epoch, 2u);
    EXPECT_FALSE(runner.SetAvatarMove(1));
    EXPECT_EQ(runner.RunFixedTicks(1).ticks_executed, 1u);
    EXPECT_EQ(Ledger(runner, kControlled).state().velocity_mm_s[2], 0);
    rejoin.Handshake(*runner.BodyIdentity());
    ASSERT_TRUE(runner.AttachClient(1, &rejoin.host));
    rejoin.client.PumpInbound();
    server::ServerMovementSender rebound;
    ASSERT_TRUE(rebound.Send(rejoin.client, kFirst));
    server.PumpInbound();
    ASSERT_TRUE(runner.SetAvatarMove(1));
    const auto& commands = Ledger(runner, kControlled).pending_commands();
    ASSERT_EQ(commands.size(), 1u);
    EXPECT_EQ(commands.begin()->second.tick, 4u);
    EXPECT_EQ(commands.begin()->second.control_epoch, 2u);
    EXPECT_EQ(runner.RunFixedTicks(1).ticks_executed, 1u);
    EXPECT_EQ(Ledger(runner, kControlled).state().velocity_mm_s[0], 4000);
}

TEST(ServerWorldCommands, QueuedCommandsRunOnTheServerTickAndReportTheirResults) {
    namespace commands = Luminumbra::Commands;
    Luminumbra::TestSupport::HeadlessRoot root;
    Runner runner(Config(root.root_string()));
    EXPECT_EQ(runner.SubmitCommand("game.mark", commands::Permission::Modify).status,
              commands::Status::Unavailable);
    ASSERT_TRUE(runner.Boot()) << runner.GetBootError();
    std::vector<std::uint64_t> ticks;
    commands::Definition mark;
    mark.name = "game.mark";
    mark.description = "Record the executing tick";
    mark.authority = commands::Authority::Authoritative;
    mark.state = &ticks;
    mark.execute = [](void* state, const commands::Invocation& invocation) {
        static_cast<std::vector<std::uint64_t>*>(state)->push_back(invocation.tick);
        return commands::Result{};
    };
    Luminumbra::world::SessionModule module;
    module.commands.push_back(mark);
    ASSERT_EQ(runner.Session()->RegisterModule("game", std::move(module)),
              Luminumbra::world::SessionModuleResult::Ok);
    EXPECT_EQ(runner.SubmitCommand("game.mark", commands::Permission::ReadOnly).status,
              commands::Status::Denied);
    const auto queued = runner.SubmitCommand("game.mark", commands::Permission::Modify);
    ASSERT_EQ(queued.status, commands::Status::Queued);
    EXPECT_TRUE(ticks.empty());
    const auto report = runner.RunFixedTicks(2);
    ASSERT_EQ(report.ticks_executed, 2u);
    EXPECT_EQ(ticks, (std::vector<std::uint64_t>{queued.tick}));
    ASSERT_EQ(report.command_results.size(), 1u);
    EXPECT_EQ(report.command_results[0].result.status, commands::Status::Ok);
    EXPECT_EQ(report.command_results[0].result.tick, queued.tick);

    ASSERT_EQ(runner.SubmitCommand("game.mark", commands::Permission::Modify).status,
              commands::Status::Queued);
    ASSERT_EQ(runner.Session()->UnregisterModule("game"),
              Luminumbra::world::SessionModuleResult::Ok);
    const auto unloaded = runner.RunFixedTicks(1);
    ASSERT_EQ(unloaded.command_results.size(), 1u);
    EXPECT_EQ(unloaded.command_results[0].result.status, commands::Status::Unavailable);
    EXPECT_EQ(ticks.size(), 1u);
}

TEST(ServerWorldComponents, AttachedClientsReceiveWhatTheTickLeaves) {
    using Luminumbra::ComponentCodec;
    using Luminumbra::ComponentRecord;
    using Warmth = std::map<std::uint64_t, std::string>;
    const auto codec = [](Warmth& values) {
        ComponentCodec result;
        result.id = "camp.warmth";
        result.version = 1;
        result.required = true;
        result.state = &values;
        result.max_record_bytes = ComponentCodec::kMaxRecordBytes;
        result.encode =
            [](const void* state, const entt::registry&, std::vector<ComponentRecord>& out) {
                const auto& own = *static_cast<const Warmth*>(state);
                for (const auto& [entity, bytes] : own)
                    out.push_back({entity, bytes});
                return !own.contains(99);
            };
        result.validate = [](std::span<const ComponentRecord>, std::string&) {
            return true;
        };
        result.decode =
            [](void* state, entt::registry&, std::span<const ComponentRecord> records) noexcept {
                auto& own = *static_cast<Warmth*>(state);
                own.clear();
                for (const auto& record : records)
                    own.emplace(record.entity, record.bytes);
            };
        return result;
    };
    Warmth served{{7, "warm"}};
    Warmth received;
    Luminumbra::TestSupport::HeadlessRoot root;
    auto config = Config(root.root_string());
    config.register_modules = [&](Luminumbra::world::GameSession& session) {
        Luminumbra::world::SessionModule module;
        module.components.push_back(codec(served));
        return session.RegisterModule("camp", std::move(module)) ==
               Luminumbra::world::SessionModuleResult::Ok;
    };
    Peer peer;
    // A client registers what the server does: the game's own parts, then the module.
    Luminumbra::world::GameSession visitor;
    std::string refused;
    ASSERT_TRUE(visitor.RegisterPlayModules(refused)) << refused;
    Luminumbra::world::SessionModule camp;
    camp.components.push_back(codec(received));
    ASSERT_EQ(visitor.RegisterModule("camp", std::move(camp)),
              Luminumbra::world::SessionModuleResult::Ok);
    const auto own = visitor.RegisteredComponents();
    peer.client.components().SetRegistry(own);
    Runner runner(config);
    ASSERT_TRUE(runner.Boot()) << runner.GetBootError();
    // Creating the world clears component values.
    served = {{7, "warm"}};
    peer.Handshake(*runner.BodyIdentity());
    ASSERT_TRUE(runner.AttachClient(1, &peer.host));
    entt::registry entities;
    const auto step = [&] {
        const auto report = runner.RunFixedTicks(1);
        EXPECT_FALSE(report.region_fault) << report.region_fault_message;
        EXPECT_TRUE(runner.BroadcastBodies());
        peer.client.PumpInbound();
        EXPECT_TRUE(peer.client.components().error().empty()) << peer.client.components().error();
        own.Restore(
            entities, peer.client.components().blocks(), Luminumbra::ComponentScope::Required);
    };
    step();
    EXPECT_EQ(peer.client.components().sequence(), 1u);
    EXPECT_EQ(received, served);
    served = {{7, "hot"}, {8, "cold"}};
    step();
    EXPECT_EQ(received, served);
    const auto before = peer.client.components().blocks();
    step();
    // Hunger and thirst fall on every tick, so that part moves on. Nothing else may.
    const auto& after = peer.client.components().blocks();
    ASSERT_EQ(before.size(), after.size());
    std::vector<std::string> moved;
    for (std::size_t i = 0; i < before.size(); ++i) {
        if (before[i] != after[i])
            moved.push_back(after[i].id);
    }
    EXPECT_EQ(moved, std::vector<std::string>{"game.body_needs"});
    EXPECT_EQ(peer.client.components().sequence(), 3u);
    EXPECT_EQ(received, served);

    served[99] = "cannot be encoded";
    const auto report = runner.RunFixedTicks(1);
    EXPECT_TRUE(report.region_fault);
    EXPECT_NE(report.region_fault_message.find("Component replication failed"), std::string::npos);
}

void ExerciseHost(bool mixed, bool reverse, std::vector<std::uint64_t>& hashes) {
    SCOPED_TRACE(reverse);
    Luminumbra::TestSupport::HeadlessRoot root;
    auto config = Config(root.root_string());
    if (!config.body_plan.has_value())
        FAIL() << "missing server plan";
    if (reverse)
        std::ranges::reverse(config.body_plan->owners);
    Peer peer;
    Peer rejoin;
    Runner runner(config);
    ASSERT_TRUE(runner.Boot()) << runner.GetBootError();
    ASSERT_NO_FATAL_FAILURE(CheckAdmission(runner, peer, config.body_plan->spawn));
    auto& session = *runner.Session();
    const auto* inbox = runner.Replication().BodyInbox(1);
    ASSERT_NE(inbox, nullptr);
    entt::entity npc = entt::null;
    entt::entity arrow = entt::null;
    if (mixed) {
        npc = Replicated(runner, 1000, 1);
        ASSERT_TRUE(runner.AttachNpc(npc, kNpc));
        EXPECT_FALSE(runner.AttachNpc(npc, kNpc));
        arrow = Replicated(runner, 2000, 2);
    }
    if (reverse)
        std::ranges::reverse(session.BodyRoster().entries());
    const auto idle = Ledger(runner, kIdle).state().position_mm;
    const auto origin = Ledger(runner, kControlled).state().position_mm;
    server::ServerMovementSender movement;
    ASSERT_NO_FATAL_FAILURE(SendCommands(runner, peer, movement));
    for (std::uint32_t tick = 1; tick <= 2; ++tick) {
        SCOPED_TRACE(tick);
        EXPECT_TRUE(runner.SetAvatarMove(1)) << "typed route";
        EXPECT_EQ(Ledger(runner, kControlled).buffered_commands(), 3u - tick)
            << "typed pending commands";
        EXPECT_EQ(inbox->consumed_tick(), tick - 1);
        if (mixed) {
            EXPECT_TRUE(runner.SetNpcMove(npc, 0, {0.0f, 2.0f}));
            EXPECT_TRUE(runner.SetNpcMove(npc, 0, {-2.0f, 0.0f}));
            EXPECT_EQ(Ledger(runner, kNpc).buffered_commands(), 1u) << "one sealed NPC wish";
            if (tick == 2)
                session.GetRegistry().destroy(arrow);
        }
        const auto report = runner.RunFixedTicks(1);
        ASSERT_FALSE(report.region_fault)
            << report.region_fault_message
            << " published=" << session.LastBodyStep().published.size()
            << " reason=" << static_cast<int>(session.LastBodyStep().reason)
            << " fault=" << static_cast<int>(session.LastBodyStep().fault);
        ASSERT_EQ(report.ticks_executed, 1u);
        EXPECT_EQ(session.BodyTrace().dispatches, tick);
        EXPECT_EQ(session.BodyTrace().published_steps, tick);
        EXPECT_EQ(session.LastBodyStep().published.size(), mixed ? 3u : 2u);
        EXPECT_EQ(runner.OwnerAnchorVisitCount(), 2u);
        const auto& controlled = Ledger(runner, kControlled).state();
        EXPECT_EQ(controlled.ledger.last_command_sequence, tick);
        EXPECT_EQ(controlled.velocity_mm_s[0], tick == 1 ? 4000 : 0);
        EXPECT_EQ(controlled.velocity_mm_s[2], tick == 1 ? 0 : 4000);
        EXPECT_GT(controlled.position_mm[0], origin[0]);
        EXPECT_EQ(inbox->ledger().state(), controlled);
        EXPECT_EQ(Ledger(runner, kIdle).state().position_mm[0], idle[0]);
        const auto motion = session.BodyParticipantMotion(kControlled);
        if (!motion.has_value())
            FAIL() << "missing avatar anchor";
        EXPECT_EQ(runner.Avatars().front().position, motion->position);
        if (mixed) {
            const auto& state = Ledger(runner, kNpc).state();
            EXPECT_EQ(state.ledger.last_command_sequence, tick);
            EXPECT_GT(state.velocity_mm_s[2], 0);
            EXPECT_EQ(state.velocity_mm_s[0], 0);
            EXPECT_EQ(session.GetPhysicsSystem()->avatar_character_slot_count(), 0u);
        }
        ASSERT_NO_FATAL_FAILURE(CheckProjection(runner, peer, tick));
        const auto x = movement.ControlledX(peer.client);
        if (!x.has_value())
            FAIL() << "controlled net id lost";
        EXPECT_NEAR(x.value(), motion->position.x, 0.001f);
        hashes.push_back(body::HashRegistry(session.BodyRoster()));
        hashes.push_back(body::HashPublications(session.LastBodyStep().published));
    }
    ASSERT_NO_FATAL_FAILURE(CheckReconnect(runner, rejoin));
    runner.Shutdown();
}
} // namespace

TEST(BodyHostCutover, Server) {
    for (bool mixed : {true, false}) {
        SCOPED_TRACE(mixed);
        std::vector<std::uint64_t> forward;
        std::vector<std::uint64_t> reversed;
        ASSERT_NO_FATAL_FAILURE(ExerciseHost(mixed, false, forward));
        ASSERT_NO_FATAL_FAILURE(ExerciseHost(mixed, true, reversed));
        EXPECT_EQ(forward, reversed);
    }
}

TEST(BodyHostCutover, ServerAdmissionRollback) {
    Luminumbra::TestSupport::HeadlessRoot root;
    for (int refusal : {0, 1, 2}) {
        auto config = Config(root.root_string());
        if (!config.body_plan.has_value())
            FAIL() << "missing server plan";
        auto& plan = *config.body_plan;
        if (refusal == 0) {
            plan.owners.front().client_id = 1;
        } else if (refusal == 1) {
            plan.spawn.geometry.clear();
        } else {
            // Seed 1337, second phyllotaxis spawn, after one accepted owner.
            plan.spawn.geometry = {aim_fixture::Box(2, {21050, 7000, -5300}, {800, 50000, 800})};
        }
        Runner runner(config);
        EXPECT_FALSE(runner.Boot());
        if (refusal == 2) {
            EXPECT_NE(runner.GetBootError().find("Blocked body clearance"), std::string::npos);
        }
        EXPECT_EQ(runner.Session(), nullptr);
        EXPECT_TRUE(runner.Avatars().empty());
        EXPECT_EQ(runner.SpawnedAvatarCount(), 0u);
        EXPECT_FALSE(runner.GetBootError().empty());
    }
}

TEST(BodyHostCutover, ServerModes) {
    // Optional SDKs need not be linked to check every entry point. All six
    // hosts use the same admitted adapter exercised above.
    for (const std::string name :
         {"Replicate", "NetRuntime", "NetSoak", "NetTcp", "Gns", "Steam"}) {
        SCOPED_TRACE(name);
        std::ifstream file(std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                           "src/luminumbra_server/modes" / (name + ".cpp"));
        ASSERT_TRUE(file.is_open());
        const std::string source{std::istreambuf_iterator<char>(file), {}};
        EXPECT_NE(source.find("runner.AttachClient("), std::string::npos);
        EXPECT_NE(source.find("runner.SetAvatarMove("), std::string::npos);
        EXPECT_NE(source.find("runner.BroadcastBodies()"), std::string::npos);
        EXPECT_EQ(source.find(".LatestUsercmd("), std::string::npos);
        EXPECT_EQ(source.find(".SendUsercmd("), std::string::npos);
        EXPECT_EQ(source.find("set_avatar_wish_velocity("), std::string::npos);
        if (name != "NetRuntime") {
            EXPECT_NE(source.find("movement.Send(client, cmd"), std::string::npos);
            EXPECT_NE(source.find("client.EnableBody()"), std::string::npos);
        }
        // Each host boots Balanced bodies and admits a peer to them before attaching it.
        EXPECT_NE(source.find("UseBalancedBodies(config)"), std::string::npos);
        const bool tcp_host = name == "NetRuntime" || name == "NetSoak";
        EXPECT_NE(source.find(name == "Replicate" ? "AdmitLoopback("
                              : tcp_host          ? "host.SetBodyIdentity("
                                                  : "AwaitBodyAdmission("),
                  std::string::npos);
        if (name == "Replicate") {
            EXPECT_NE(source.find("runner.SetNpcMove("), std::string::npos);
            EXPECT_NE(source.find("runner.AttachNpc("), std::string::npos);
        }
    }
}
