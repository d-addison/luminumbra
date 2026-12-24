#include "luminumbra_common/body/BodyCodec.h"
#include "luminumbra_common/net/BodyPrediction.h"
#include "luminumbra_common/net/NetworkSim.h"
#include "luminumbra_common/net/ReplicationEndpoint.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <initializer_list>

namespace net = Luminumbra::Net;
namespace body = luminumbra::body;

// The unselected fixture overload in server/modes/Replicate.cpp.
bool RunReplicate(net::NetworkSim&,
                  net::ReplicationServer&,
                  net::ReplicationClient&,
                  body::BodyRegistry&,
                  const net::BodyPredictionProxy&,
                  std::uint32_t,
                  const std::vector<net::BodyInterestCandidate>&);

namespace {
using Status = net::PredictionStatus;
constexpr body::BodyKey kOwner{body::BodyKind::Avatar, 7, 2};
constexpr body::BodyKey kCompanion{body::BodyKind::Creature, 7, 2};
constexpr std::uint32_t kProfileEpoch = 3;
constexpr net::BodyProxyRevision kRevision{19, 23, 29};
constexpr std::uint32_t kClient = 11;
constexpr std::uint64_t kRoot = 100;
constexpr std::uint64_t kNpc = 1000;

body::BodyRegistry Group(bool reverse = false) {
    body::SweepShapeSet shapes;
    shapes.count = 1;
    shapes.shapes[0] = {.a = {0, 300, 0}, .b = {0, 1500, 0}, .radius = 300};
    body::BodyRegistry group;
    for (auto key : {kOwner, kCompanion}) {
        body::BodyState s;
        s.key = key;
        s.session_epoch = 4;
        s.control_epoch = 8;
        s.position_mm = {key == kOwner ? 0 : 20000, 2000, 0};
        s.stamina = 10000;
        s.modules.push_back({2, 1, {5, 6}});
        EXPECT_TRUE(group.Add(body::BodyEntry(s, shapes)));
    }
    if (reverse)
        std::reverse(group.entries().begin(), group.entries().end());
    return group;
}

body::BodyIntentV1 Input(std::uint64_t tick, std::uint32_t edge = 0) {
    body::BodyIntentV1 c;
    c.key = kOwner;
    c.tick = tick;
    c.command_sequence = static_cast<std::uint32_t>(tick);
    c.session_epoch = 4;
    c.control_epoch = 8;
    c.axes[0] = body::kAxisMax;
    c.pace = 65535;
    c.effort = 0x3000;
    if (edge != 0) {
        body::BodyEdge press;
        press.sequence = edge;
        press.verb_namespace = body::verbs::kCore;
        press.verb = body::verbs::kJump;
        c.edges.push_back(press);
    }
    return c;
}

net::BodyPredictionProxy Static(std::uint64_t) {
    return {kRevision, {}};
}

net::BodyPredictionProxy Platform(std::uint64_t tick) {
    body::SweepCandidate slab;
    slab.kind = body::CandidateKind::Box;
    slab.priority = body::Obstruction::Solid;
    slab.target.kind = slab.kind;
    slab.target.geometry = body::detail::SolidId({5, 8, 0}, 0);
    slab.origin_mm = {static_cast<std::int64_t>(tick - 1) * 5, 1490, 0};
    slab.half_mm = {50000, 500, 50000};
    slab.delta_mm = {5, 0, 0};
    return {{19, 23 + tick, 29}, {slab}};
}

const body::BodyState& State(const body::BodyRegistry& group, body::BodyKey key = kOwner) {
    return group.Find(key)->ledger.state();
}

void Step(body::BodyRegistry& world, const body::BodyIntentV1& input) {
    ASSERT_EQ(world.Find(kOwner)->ledger.Admit(input).status, body::AdmitStatus::Accepted);
    const auto result = body::StepBodies(world, input.tick);
    ASSERT_EQ(result.status, body::StepStatus::Published);
    ASSERT_EQ(result.published.size(), world.size());
    EXPECT_EQ(result.visits.back().stage, body::StepStage::Publish);
}

std::vector<std::uint8_t> Correction(const body::BodyRegistry& group) {
    return net::EncodeBodyCorrection(group, kProfileEpoch, kRevision);
}

TEST(BodyPredictionHistory, Restore) {
    // A genuine vertical step, independent 30 Hz oracle. XZ-only replay freezes
    // at the first boundary even though gravity has acted three more times.
    net::LocalPlayerPredictor legacy;
    net::BodyPrediction prediction(Group(true), kOwner, kProfileEpoch, Static);
    for (std::uint64_t tick = 1; tick <= 4; ++tick) {
        ASSERT_EQ(prediction.RecordInput(Input(tick)), Status::Predicted);
        legacy.RecordInput(tick, 1, 0);
    }
    auto server = Group();
    Step(server, Input(1));
    auto s = State(server);
    ASSERT_EQ(s.position_mm[1], 1990);
    s.position_mm[1] += 60;
    s.stamina -= 11;
    s.modules[0].bytes[1] = 91;
    s.rng_ordinal = 88;
    server.Find(kOwner)->ledger = body::IntentLedger(s);
    auto linked = State(server, kCompanion);
    linked.position_residual[2] = -13;
    linked.energy = 77;
    server.Find(kCompanion)->ledger = body::IntentLedger(linked);
    server.Find(kCompanion)->pending.push_back({1, kOwner, {300, 0, 0}});
    legacy.Reconcile(0.133f, 2.05f, 0, 1);
    const auto legacy_y = static_cast<std::int64_t>(legacy.predicted().y * 1000.0f);
    EXPECT_GT(legacy_y - 1951, 1);
    const auto bytes = Correction(server);
    const auto result = prediction.Reconcile(1, bytes, true);
    ASSERT_EQ(result.status, Status::Replayed);
    EXPECT_EQ(result.error_mm[1], -60) << "tick 1 avatar 7 pre-correction Y";
    EXPECT_EQ(result.replayed, 3u);
    EXPECT_EQ(prediction.owner().position_mm[1], 1951) << "tick 4 avatar 7 position_mm[1]";
    EXPECT_EQ(prediction.owner().stamina, 9977) << "one cost per tick";
    for (std::uint64_t tick = 2; tick <= 4; ++tick)
        Step(server, Input(tick));
    EXPECT_EQ(State(prediction.group(), kCompanion), State(server, kCompanion));
    EXPECT_EQ(prediction.owner(), State(server));
    EXPECT_EQ(body::HashRegistry(prediction.group()), body::HashRegistry(server));
    EXPECT_EQ(prediction.Reconcile(1, bytes, true).status, Status::Stale);
    EXPECT_EQ(prediction.buffered(), 3u);
    EXPECT_TRUE(prediction.events().empty());

    // At S the platform is still valid. Only one revision used by the
    // replay is unavailable. No earlier replayed state can escape.
    auto idle = [](std::uint64_t tick) {
        auto command = Input(tick);
        command.pace = 0;
        return command;
    };
    bool changed = false;
    net::BodyPrediction moving(Group(), kOwner, kProfileEpoch, [&](std::uint64_t tick) {
        auto proxy = Platform(tick);
        if (changed && tick == 3)
            ++proxy.revision.supports;
        return proxy;
    });
    ASSERT_EQ(moving.RecordInput(idle(1)), Status::Predicted);
    auto corrected = moving.group();
    auto first = moving.owner();
    ASSERT_EQ(first.support.kind, body::SupportKind::Rigid);
    first.energy = 9;
    corrected.Find(kOwner)->ledger = body::IntentLedger(first);
    const auto baseline = net::EncodeBodyCorrection(corrected, kProfileEpoch, Platform(1).revision);
    for (std::uint64_t tick = 2; tick <= 5; ++tick)
        ASSERT_EQ(moving.RecordInput(idle(tick)), Status::Predicted);
    const auto frontier = body::HashRegistry(moving.group());
    EXPECT_EQ(moving.owner().position_mm[0] - first.position_mm[0], 20);
    changed = true;
    EXPECT_EQ(moving.Reconcile(1, baseline, true).status, Status::MissingProxy)
        << "tick 3 avatar 7 proxy.supports";
    EXPECT_TRUE(moving.suspended());
    EXPECT_EQ(body::HashRegistry(moving.group()), frontier);
    EXPECT_EQ(moving.counts().replay.rejected, 1u);
    EXPECT_EQ(moving.Reconcile(1, baseline, false).status, Status::Suspended);
    EXPECT_EQ(moving.Reconcile(1, baseline, true).status, Status::Baseline);
    EXPECT_EQ(moving.owner(), first);
}

TEST(BodyPredictionHistory, GapEdges) {
    net::BodyPrediction prediction(Group(), kOwner, kProfileEpoch, Static);
    ASSERT_EQ(prediction.RecordInput(Input(1, 1)), Status::Predicted);
    ASSERT_EQ(prediction.events().size(), 1u);
    EXPECT_EQ(prediction.events().front().sequence, 1u);
    ASSERT_EQ(prediction.RecordInput(Input(2)), Status::Predicted);
    auto server = Group();
    ASSERT_EQ(body::StepBodies(server, 1).status, body::StepStatus::Published);
    const auto correction = prediction.Reconcile(1, Correction(server), true);
    ASSERT_EQ(correction.status, Status::Replayed);
    EXPECT_EQ(correction.reinserted, 1u);
    EXPECT_EQ(prediction.owner().ledger.receipt_cursor, 1u);
    EXPECT_TRUE(prediction.events().empty());
    ASSERT_EQ(server.Find(kOwner)->ledger.Admit(Input(1, 1)).status, body::AdmitStatus::Accepted);
    Step(server, Input(2));
    EXPECT_EQ(prediction.owner(), State(server));
    EXPECT_EQ(prediction.Reconcile(2, Correction(server), true).status, Status::Matched);

    // A late input on the frontier waits for the next tick. An authoritative
    // queue already containing that edge must never receive another copy.
    net::BodyPrediction blocked(Group(), kOwner, kProfileEpoch, Static);
    ASSERT_EQ(blocked.RecordInput(Input(1, 1)), Status::Predicted);
    auto queued = Group();
    queued.Find(kOwner)->legality = [](const auto&) {
        return body::LegalityVerdict::Wait();
    };
    Step(queued, Input(1, 1));
    EXPECT_EQ(blocked.Reconcile(1, Correction(queued), true).reinserted, 0u);
    EXPECT_EQ(blocked.owner().ledger.queue.size(), 1u);
    ASSERT_EQ(blocked.RecordInput(Input(2)), Status::Predicted);
    EXPECT_EQ(blocked.owner().ledger.receipt_cursor, 1u);
    EXPECT_TRUE(blocked.owner().ledger.queue.empty());
}

TEST(BodyPredictionHistory, BoundsAndHostileCorrections) {
    net::BodyPrediction prediction(Group(), kOwner, kProfileEpoch, Static);
    auto server = Group();
    Step(server, Input(1));
    const auto bytes = Correction(server);
    ASSERT_FALSE(bytes.empty());
    for (std::size_t n = 0; n < bytes.size(); ++n) {
        net::BodyPrediction check(Group(), kOwner, kProfileEpoch, Static);
        ASSERT_EQ(check.RecordInput(Input(1)), Status::Predicted);
        const auto before = body::HashRegistry(check.group());
        ASSERT_EQ(check.Reconcile(1, std::span(bytes).first(n), true).status, Status::Invalid) << n;
        ASSERT_EQ(before, body::HashRegistry(check.group()));
    }
    auto incomplete = server;
    ASSERT_TRUE(incomplete.Remove(kCompanion));
    ASSERT_EQ(prediction.RecordInput(Input(1)), Status::Predicted);
    EXPECT_EQ(prediction.Reconcile(1, Correction(incomplete), true).status, Status::Invalid);
    EXPECT_TRUE(prediction.suspended());
    EXPECT_EQ(prediction.Reconcile(1, bytes, true).status, Status::Baseline);

    auto wrap = Input(2);
    wrap.command_sequence = 0;
    EXPECT_EQ(prediction.RecordInput(wrap), Status::Invalid);
    wrap.command_sequence = UINT32_MAX;
    EXPECT_EQ(prediction.RecordInput(wrap), Status::Invalid);
    EXPECT_EQ(prediction.RecordInput(Input(2, UINT32_MAX)), Status::Invalid);
    EXPECT_EQ(prediction.RecordInput(Input(UINT64_MAX)), Status::Invalid);
    EXPECT_EQ(prediction.RecordInput(Input(1)), Status::Invalid);
    EXPECT_EQ(prediction.RecordInput(Input(3)), Status::Invalid);
    Step(server, Input(2));
    for (std::uint64_t tick = 2; tick <= 130; ++tick) {
        ASSERT_EQ(prediction.RecordInput(Input(tick, tick == 130 ? 1 : 0)), Status::Predicted);
        ASSERT_LE(prediction.buffered(), net::kBodyHistoryTicks);
    }
    const auto counts = prediction.counts();
    EXPECT_EQ(counts.history.peak, 128u);
    EXPECT_EQ(counts.history.attempted, counts.history.accepted + counts.history.rejected);
    EXPECT_LE(counts.state_bytes, net::kBodyHistoryTicks * body::kMaxStateBytes);
    EXPECT_GT(counts.oldest_pre_bytes, 0u);
    EXPECT_LE(counts.input_bytes, net::kBodyHistoryTicks * body::kMaxCommandBytes);
    EXPECT_EQ(counts.event_bytes, sizeof(net::BodyEventId));
    EXPECT_EQ(counts.proxy_bytes, net::kBodyHistoryTicks * sizeof(net::BodyProxyRevision));
    RecordProperty("state_bytes", std::to_string(counts.state_bytes));
    RecordProperty("oldest_pre_bytes", std::to_string(counts.oldest_pre_bytes));
    RecordProperty("input_bytes", std::to_string(counts.input_bytes));
    RecordProperty("proxy_bytes", std::to_string(counts.proxy_bytes));
    RecordProperty("event_bytes", std::to_string(counts.event_bytes));
    const auto before = body::HashRegistry(prediction.group());
    EXPECT_EQ(prediction.Reconcile(2, Correction(server), true).status, Status::MissingHistory);
    EXPECT_EQ(body::HashRegistry(prediction.group()), before);
    EXPECT_EQ(prediction.RecordInput(Input(131)), Status::Suspended);
}

net::BodyRecord Record(const net::BodyRemotePose& p) {
    return {p.net_id,
            p.generation,
            p.parent_net_id,
            p.position_mm[0],
            p.position_mm[1],
            p.position_mm[2],
            net::EncodeBodyPose(p)};
}

net::BodyRemotePose Pose() {
    net::BodyRemotePose p;
    p.net_id = 2;
    p.generation = 1;
    p.profile_epoch = kProfileEpoch;
    p.session_epoch = 4;
    p.control_epoch = 8;
    p.yaw = body::kYawUnitsPerTurn - 256;
    p.gait_phase = 65530;
    p.gait_rate = 2;
    return p;
}

struct Link {
    net::NetworkSim network;
    net::ReplicationServer server;
    net::ReplicationClient client{kClient, &network.B()};
    std::shared_ptr<net::BodyPrediction> prediction;
    body::BodyRegistry world;

    explicit Link(net::NetworkConditions conditions = {}, bool reverse = false)
        : network(conditions)
        , prediction(
              std::make_shared<net::BodyPrediction>(Group(reverse), kOwner, kProfileEpoch, Static))
        , world(Group(!reverse)) {
        client.EnableBody();
        client.BindBodyPrediction(prediction);
        server.AddClient(kClient, &network.A());
        net::BodyInboxConfig config;
        config.initial = State(world);
        EXPECT_TRUE(server.AddBodyClient(kClient, config));
        EXPECT_EQ(server.SendBodyControl(kClient, net::BodyControlKind::Setup, kRoot, {}),
                  net::ReplicationServer::BodySend::Sent);
        Drain();
        EXPECT_EQ(client.TakeBodyControls().size(), 1u);
    }
    void Drain() {
        for (int i = 0; i < 8; ++i) {
            network.Tick();
            client.PumpInbound();
            server.PumpInbound();
        }
    }
    void Advance(std::uint64_t tick, const net::BodyRemotePose& npc) {
        const auto input = Input(tick, tick == 4 ? 1 : 0);
        ASSERT_EQ(prediction->RecordInput(input), Status::Predicted);
        ASSERT_TRUE(client.SendBodyCommand(input, client.body_replication().state_seq()));
        std::vector<net::BodyInterestCandidate> visible{
            {kRoot, 0, 0, 0, 0, net::EncodeBodyPose(Pose())},
            {kNpc,
             0,
             npc.position_mm[0],
             npc.position_mm[1],
             npc.position_mm[2],
             net::EncodeBodyPose(npc)}};
        if (world.entries().front().ledger.state().key == kOwner)
            std::reverse(visible.begin(), visible.end());
        ASSERT_TRUE(
            RunReplicate(network, server, client, world, Static(tick), kProfileEpoch, visible));
    }
};

TEST(BodyPredictionHistory, EndpointRefusalAndRecovery) {
    Link link;
    link.Advance(1, Pose());
    const auto* out = link.server.BodyOut(kClient);
    ASSERT_NE(out, nullptr);
    ASSERT_EQ(out->acked_state_seq(), 1u);
    const auto prior = link.client.body_replication().state_bytes();
    ASSERT_EQ(link.prediction->RecordInput(Input(2)), Status::Predicted);
    Step(link.world, Input(2));
    const auto send = [&](const std::vector<std::uint8_t>& frame) {
        ASSERT_FALSE(frame.empty());
        ASSERT_TRUE(link.network.A().SendFrame(frame, net::FrameDelivery::Unreliable));
        link.Drain();
    };
    net::BodyStateMsg msg;
    msg.net_id = 1;
    msg.generation = 1;
    msg.control_epoch = 8;
    msg.server_tick = 2;
    msg.consumed_tick = 2;
    msg.bytes = Correction(link.world);
    msg.target_hash = net::BodyHash64(msg.bytes);
    msg.state_seq = 1;
    send(net::EncodeBodyState(msg)); // duplicate sequence
    msg.state_seq = 2;
    auto truncated = net::EncodeBodyState(msg);
    truncated.pop_back();
    send(truncated);
    auto wrong = msg;
    wrong.generation = 2;
    send(net::EncodeBodyState(wrong));
    wrong = msg;
    ++wrong.control_epoch;
    send(net::EncodeBodyState(wrong));
    wrong = msg;
    wrong.consumed_tick = UINT64_MAX;
    send(net::EncodeBodyState(wrong));
    EXPECT_EQ(link.client.body_replication().state_bytes(), prior);
    EXPECT_FALSE(link.prediction->suspended());

    // The outer envelope passes its hash, the second member is truncated.
    auto bad = msg;
    bad.bytes.pop_back();
    bad.target_hash = net::BodyHash64(bad.bytes);
    const auto before = body::HashRegistry(link.prediction->group());
    send(net::EncodeBodyState(bad));
    EXPECT_TRUE(link.prediction->suspended());
    EXPECT_EQ(link.prediction->last_correction().status, Status::Invalid);
    EXPECT_EQ(link.client.body_replication().state_seq(), 1u);
    EXPECT_EQ(link.client.body_replication().state_bytes(), prior);
    EXPECT_EQ(out->acked_state_seq(), 0u);
    EXPECT_EQ(body::HashRegistry(link.prediction->group()), before);
    ASSERT_EQ(link.server.SendBodyState(kClient, msg.bytes, 2),
              net::ReplicationServer::BodySend::Sent);
    link.Drain();
    EXPECT_EQ(out->acked_state_seq(), 2u);
    EXPECT_FALSE(link.prediction->suspended());
    EXPECT_EQ(link.prediction->last_correction().status, Status::Baseline);
    EXPECT_EQ(link.prediction->owner(), State(link.world));

    // A valid correction outside the ring still requires an explicit refresh.
    Step(link.world, Input(3));
    ASSERT_EQ(link.server.SendBodyState(kClient, Correction(link.world), 3),
              net::ReplicationServer::BodySend::Sent);
    link.Drain();
    EXPECT_EQ(link.prediction->last_correction().status, Status::MissingHistory);
    EXPECT_EQ(out->acked_state_seq(), 0u);
    EXPECT_EQ(link.client.body_replication().state_seq(), 2u);
    EXPECT_EQ(link.prediction->owner().tick, 2u);
    ASSERT_EQ(link.server.SendBodyState(kClient, Correction(link.world), 3),
              net::ReplicationServer::BodySend::Sent);
    link.Drain();
    EXPECT_EQ(link.prediction->last_correction().status, Status::Baseline);
    EXPECT_EQ(link.prediction->owner(), State(link.world));

    net::BodySnapshotMsg snapshot;
    snapshot.snapshot_seq = 2;
    snapshot.interest_epoch = out->interest_epoch();
    snapshot.server_tick = 3;
    snapshot.records = link.client.body_replication().records();
    ASSERT_EQ(snapshot.records.size(), 2u);
    snapshot.records.back().payload.pop_back();
    snapshot.target_hash = net::BodyRecordSetHash(snapshot.records);
    send(net::EncodeBodySnapshot(snapshot));
    EXPECT_EQ(link.client.body_remotes()->newest_tick(), 1u);
    EXPECT_EQ(link.client.body_replication().snapshot_seq(), 1u);
    EXPECT_EQ(out->acked_snapshot_seq(), 0u);
}

TEST(BodyPredictionHistory, ControlChange) {
    Link link;
    link.Advance(1, Pose());
    const net::BodyControlMsg setup{2, 9, net::BodyControlKind::Setup, 3, 2, {}};
    ASSERT_TRUE(
        link.network.A().SendFrame(net::EncodeBodyControl(setup), net::FrameDelivery::Reliable));
    link.network.Tick();
    link.client.PumpInbound();
    EXPECT_TRUE(link.prediction->suspended());
    EXPECT_EQ(link.client.body_remotes()->buffered(), 0u);
    EXPECT_FALSE(link.client.SendBodyCommand(Input(2), 1));
    std::vector<std::uint8_t> frame;
    ASSERT_TRUE(link.network.B().IsPeerConnected());
    ASSERT_TRUE(link.network.A().TryReceiveFrame(frame));
    net::BodyAckMsg request;
    ASSERT_TRUE(net::DecodeBodyAck(frame, request));
    EXPECT_EQ(request.control_epoch, 9u);
    EXPECT_EQ(request.seq, 0u);

    // A new fixture roster can bind after the ordered setup on this connection.
    auto group = Group();
    for (auto& entry : group.entries()) {
        auto state = entry.ledger.state();
        state.control_epoch = 9;
        entry.ledger = body::IntentLedger(state);
    }
    auto next = std::make_shared<net::BodyPrediction>(group, kOwner, kProfileEpoch, Static);
    link.client.BindBodyPrediction(next);
    auto input = Input(1);
    input.control_epoch = 9;
    Step(group, input);
    net::BodyStateMsg state;
    state.net_id = 3;
    state.generation = 2;
    state.state_seq = 2;
    state.control_epoch = 9;
    state.server_tick = 1;
    state.consumed_tick = 1;
    state.bytes = Correction(group);
    state.target_hash = net::BodyHash64(state.bytes);
    ASSERT_TRUE(
        link.network.A().SendFrame(net::EncodeBodyState(state), net::FrameDelivery::Unreliable));
    link.client.PumpInbound();
    EXPECT_EQ(next->last_correction().status, Status::Baseline);
    EXPECT_EQ(next->owner(), State(group));
}

TEST(BodyPredictionHistory, SessionChange) {
    net::BodyPrediction prediction(Group(), kOwner, kProfileEpoch, Static);
    ASSERT_EQ(prediction.RecordInput(Input(1)), Status::Predicted);
    ASSERT_EQ(prediction.RecordInput(Input(2, 1)), Status::Predicted);
    // Input recorded while suspended is normally replayed. Not across a reconnect.
    prediction.Suspend(Status::MissingProxy);
    ASSERT_EQ(prediction.RecordInput(Input(3)), Status::Suspended);
    EXPECT_FALSE(prediction.BeginSession(4));
    EXPECT_FALSE(prediction.BeginSession(3));
    EXPECT_EQ(prediction.buffered(), 1u);
    ASSERT_TRUE(prediction.BeginSession(5));
    EXPECT_TRUE(prediction.suspended());
    EXPECT_EQ(prediction.buffered(), 0u);
    EXPECT_EQ(prediction.owner().session_epoch, 5u);
    EXPECT_EQ(prediction.RecordInput(Input(4)), Status::Invalid) << "old epoch";

    auto world = Group();
    for (std::uint64_t tick = 1; tick <= 6; ++tick)
        Step(world, Input(tick));
    const auto stale = Correction(world);
    EXPECT_EQ(prediction.Reconcile(6, stale, true).status, Status::Invalid);
    auto& ledger = world.Find(kOwner)->ledger;
    auto state = ledger.state();
    state.session_epoch = 5;
    ledger = body::IntentLedger(state);
    EXPECT_EQ(prediction.Reconcile(6, Correction(world), true).status, Status::Baseline);
    auto input = Input(7);
    input.session_epoch = 5;
    EXPECT_EQ(prediction.RecordInput(input), Status::Predicted);
}

TEST(BodyPredictionHistory, Remotes) {
    // A frontier gap defers the start to the next live tick. The same edge
    // must never present a second provisional event there.
    net::BodyPrediction gap(Group(), kOwner, kProfileEpoch, Static);
    ASSERT_EQ(gap.RecordInput(Input(1, 1)), Status::Predicted);
    ASSERT_EQ(gap.events().size(), 1u);
    auto missing = Group();
    ASSERT_EQ(body::StepBodies(missing, 1).status, body::StepStatus::Published);
    ASSERT_EQ(gap.Reconcile(1, Correction(missing), true).reinserted, 1u);
    ASSERT_EQ(gap.RecordInput(Input(2)), Status::Predicted);
    EXPECT_EQ(gap.owner().ledger.receipt_cursor, 1u);
    EXPECT_TRUE(gap.events().empty()) << "tick 2 avatar 7 event 1 duplicate provisional";

    Link clean;
    auto npc = Pose();
    for (std::uint64_t tick = 1; tick <= 40; ++tick) {
        SCOPED_TRACE(tick);
        npc.position_mm = {static_cast<std::int32_t>(10 * tick), 0, -50};
        clean.Advance(tick, npc);
        const auto& result = clean.prediction->last_correction();
        ASSERT_EQ(result.tick, tick);
        ASSERT_EQ(result.status, Status::Matched);
        for (const auto error : result.error_mm)
            EXPECT_LE(std::abs(error), 1);
        EXPECT_EQ(clean.prediction->owner(), State(clean.world));
    }
    const auto* remotes = clean.client.body_remotes();
    ASSERT_NE(remotes, nullptr);
    EXPECT_EQ(remotes->counts().peak, 32u);
    EXPECT_EQ(remotes->buffered(), 32u);
    ASSERT_EQ(remotes->Sample().size(), 2u);
    EXPECT_EQ(remotes->Sample().back().position_mm[0], 370);
    EXPECT_EQ(remotes->SampleAt(0).back().position_mm[0], 90);
    EXPECT_EQ(remotes->SampleAt(UINT64_MAX).back().position_mm[0], 400);
    EXPECT_EQ(clean.prediction->counts().comparisons, 40u);
    ASSERT_NE(clean.server.BodyOut(kClient), nullptr);
    EXPECT_GT(clean.server.BodyOut(kClient)->deltas_sent(), 0u);

    auto a = Pose();
    auto b = a;
    b.position_mm = {120, 30, -90};
    b.yaw = 256;
    b.gait_phase = 6;
    b.posture = 2;
    b.action_id = 55;
    b.action_start_tick = 16;
    net::BodySnapshotInterpolator samples;
    ASSERT_TRUE(samples.Push(10, 1, {Record(a)}));
    ASSERT_TRUE(samples.Push(16, 1, {Record(b)}));
    const auto middle = samples.Sample().front();
    EXPECT_EQ(middle.position_mm[0], 60);
    EXPECT_EQ(middle.yaw, 0);
    EXPECT_EQ(middle.gait_phase, 0) << "tick 13 npc 2 forward gait wrap";
    EXPECT_NE(middle.gait_phase, (a.gait_phase + b.gait_phase) / 2);
    EXPECT_EQ(middle.posture, 0u);
    EXPECT_EQ(middle.action_id, 0u);
    EXPECT_EQ(samples.SampleAt(15, 32768).front().position_mm[0], 110);
    EXPECT_EQ(samples.SampleAt(16).front(), b);
    EXPECT_FALSE(samples.Push(16, 1, {Record(a)}));
    EXPECT_FALSE(samples.Push(11, 1, {Record(a)}));
    auto malformed = Record(b);
    while (!malformed.payload.empty()) {
        malformed.payload.pop_back();
        EXPECT_FALSE(samples.Push(17, 1, {malformed}));
    }
    EXPECT_FALSE(samples.Push(17, 1, {Record(a), Record(a)}));
    EXPECT_EQ(samples.newest_tick(), 16u);
    b.position_mm[0] = 80000;
    ++b.relocation;
    ASSERT_TRUE(samples.Push(20, 1, {Record(b)}));
    EXPECT_EQ(samples.Sample().front().position_mm[0], 80000) << "tick 20 npc 2 relocation";
    EXPECT_NE(samples.Sample().front().position_mm[0], 20090);
    const auto reset = [&](auto change) {
        change(b);
        b.position_mm[0] += 400;
        ASSERT_TRUE(samples.Push(samples.newest_tick() + 4, 1, {Record(b)}));
        EXPECT_EQ(samples.SampleAt(0).front(), b);
    };
    reset([](auto& p) { p.alive = false; });
    reset([](auto& p) { p.alive = true; });
    reset([](auto& p) { ++p.session_epoch; });
    reset([](auto& p) { ++p.profile_epoch; });
    reset([](auto& p) { ++p.control_epoch; });
    reset([](auto& p) { ++p.generation; });
    reset([](auto& p) { ++p.seat; });
    EXPECT_FALSE(samples.Push(samples.newest_tick() + 1, 1, {Record(a)})) << "retired generation";
    ASSERT_TRUE(samples.Push(UINT64_MAX - 6, 2, {Record(a)}));
    ASSERT_TRUE(samples.Push(UINT64_MAX, 2, {Record(b)}));
    EXPECT_FALSE(samples.Push(0, 2, {Record(a)}));
    EXPECT_FALSE(samples.Push(1, 1, {Record(a)}));
    EXPECT_EQ(samples.newest_tick(), UINT64_MAX);
    EXPECT_EQ(samples.counts().attempted, samples.counts().accepted + samples.counts().rejected);
}

TEST(BodyPredictionHistory, LinkedDiscontinuities) {
    net::BodySnapshotInterpolator group;
    auto parent = Pose();
    auto rider = Pose();
    rider.net_id = 3;
    rider.parent_net_id = parent.net_id;
    ASSERT_TRUE(group.Push(5, 1, {Record(parent), Record(rider)}));
    parent.relocation = 1;
    parent.position_mm[0] = 10000;
    rider.position_mm[0] = 10200;
    EXPECT_FALSE(group.Push(11, 1, {Record(rider)}));
    ASSERT_TRUE(group.Push(11, 1, {Record(parent), Record(rider)}));
    EXPECT_EQ(group.Sample().back(), rider);
    auto retired = rider;
    ++rider.generation;
    ASSERT_TRUE(group.Push(12, 1, {Record(parent), Record(rider)}));
    EXPECT_FALSE(group.Push(13, 1, {Record(parent), Record(retired)}));
    EXPECT_EQ(group.newest_tick(), 12u);

    net::BodyPrediction owner(Group(), kOwner, kProfileEpoch, Static);
    ASSERT_EQ(owner.RecordInput(Input(1)), Status::Predicted);
    const auto warp = net::EncodeBodyCorrection(owner.group(), kProfileEpoch, kRevision, 1);
    EXPECT_EQ(owner.Reconcile(1, warp, true).status, Status::Discontinuity);
    EXPECT_TRUE(owner.suspended());
    EXPECT_EQ(owner.Reconcile(1, warp, false).status, Status::Suspended);
    EXPECT_EQ(owner.Reconcile(1, warp, true).status, Status::Baseline);
    ASSERT_EQ(owner.RecordInput(Input(2)), Status::Predicted);
    const auto wrong = net::EncodeBodyCorrection(owner.group(), kProfileEpoch + 1, kRevision, 1);
    EXPECT_EQ(owner.Reconcile(2, wrong, true).status, Status::Invalid);
    EXPECT_TRUE(owner.suspended());
}

TEST(BodyPredictionHistory, ProfileAndEdgeLimits) {
    auto profile = std::make_shared<body::BodyProfile>();
    profile->limits.edges_per_command = 0;
    net::BodyPrediction prediction(Group(), kOwner, kProfileEpoch, Static, profile);
    EXPECT_EQ(prediction.RecordInput(Input(1, 1)), Status::Invalid);
    EXPECT_EQ(prediction.RecordInput(Input(1)), Status::Predicted);
    EXPECT_TRUE(net::EncodeBodyCorrection(prediction.group(), kProfileEpoch, {1, 0, 1}).empty());

    // The authority refuses an edge between a frontier gap and the next step.
    net::BodyPrediction gap(Group(), kOwner, kProfileEpoch, Static);
    ASSERT_EQ(gap.RecordInput(Input(1, 1)), Status::Predicted);
    auto missed = Group();
    ASSERT_EQ(body::StepBodies(missed, 1).status, body::StepStatus::Published);
    ASSERT_EQ(gap.Reconcile(1, Correction(missed), true).reinserted, 1u);
    const body::EdgeReceipt refusal{
        1, body::EdgeStatus::Refused, body::EdgeReason::HostRefused, 3, 2, 0};
    gap.NoteResults(std::span(&refusal, 1));
    ASSERT_EQ(gap.RecordInput(Input(2)), Status::Predicted);
    EXPECT_EQ(gap.owner().ledger.receipt_cursor, 0u);
    EXPECT_TRUE(gap.events().empty());
}

// Fixed-width little-endian words. Pins were calculated separately from the
// analytic course and the packed A1 command layout, without running StepBodies.
std::uint64_t Pin(std::initializer_list<std::int64_t> words) {
    std::vector<std::uint8_t> bytes;
    for (const auto value : words) {
        for (int i = 0; i < 8; ++i)
            bytes.push_back(
                static_cast<std::uint8_t>(static_cast<std::uint64_t>(value) >> (i * 8)));
    }
    return body::HashBytes(bytes);
}

void CheckCourse(const body::BodyRegistry& world) {
    for (const auto& entry : world.entries()) {
        const auto& p = entry.profile;
        EXPECT_EQ(Pin({kProfileEpoch,
                       p.step_up_mm,
                       p.snap_down_mm,
                       p.gravity_per_tick_mm_s,
                       body::kWalkSpeedMmS}),
                  14847609334961526363ULL)
            << "motion profile";
        ASSERT_EQ(entry.shapes.count, 1u);
        const auto& c = entry.shapes.shapes[0];
        EXPECT_EQ(Pin({1, c.role, c.index, c.a.x, c.a.y, c.a.z, c.b.x, c.b.y, c.b.z, c.radius}),
                  1052782305605334415ULL)
            << "capsule rig";
    }
    EXPECT_EQ(Pin({kRevision.terrain, kRevision.supports, kRevision.fields}),
              15893116606541629340ULL)
        << "static proxy revisions";
}

TEST(BodyPredictionHistory, SeededLossAndOrder) {
    constexpr net::NetworkConditions conditions{2, 1, 20, 41};
    Link first(conditions);
    Link second(conditions, true);
    CheckCourse(first.world);
    CheckCourse(second.world);
    auto pose = Pose();
    std::vector<std::uint8_t> commands;
    std::vector<std::uint8_t> trace;
    for (std::uint64_t tick = 1; tick <= 80; ++tick) {
        SCOPED_TRACE("seed 41 avatar 7 tick " + std::to_string(tick));
        std::vector<std::uint8_t> encoded;
        ASSERT_TRUE(body::EncodeIntent(Input(tick, tick == 4 ? 1 : 0), encoded).ok());
        commands.insert(commands.end(), encoded.begin(), encoded.end());
        pose.position_mm[0] += 10;
        first.Advance(tick, pose);
        second.Advance(tick, pose);
        const auto& a = first.prediction->last_correction();
        const auto& b = second.prediction->last_correction();
        ASSERT_EQ(a.tick, b.tick);
        ASSERT_EQ(a.error_mm, b.error_mm);
        ASSERT_EQ(a.replayed, b.replayed);
        ASSERT_EQ(first.prediction->owner().position_mm, second.prediction->owner().position_mm);
        ASSERT_EQ(first.prediction->owner().ledger, second.prediction->owner().ledger);
        ASSERT_EQ(first.prediction->owner(), second.prediction->owner());
        ASSERT_EQ(first.client.body_remotes()->Sample(), second.client.body_remotes()->Sample());
        ASSERT_EQ(Correction(first.world), Correction(second.world));
        const auto state = Correction(first.world);
        trace.insert(trace.end(), state.begin(), state.end());
        ASSERT_FALSE(first.prediction->suspended());
    }
    for (auto* link : {&first, &second}) {
        link->Drain();
        // NetworkSim has immutable conditions. Repeat the last authoritative
        // boundary to cover loss without changing the connection or the tick.
        for (int i = 0; i < 3; ++i)
            ASSERT_EQ(link->server.SendBodyState(kClient, Correction(link->world), 80),
                      net::ReplicationServer::BodySend::Sent);
        link->Drain();
        EXPECT_EQ(link->prediction->owner(), State(link->world));
        EXPECT_EQ(link->prediction->buffered(), 0u);
        EXPECT_GT(link->prediction->counts().replay.accepted, 0u);
        EXPECT_GT(link->prediction->counts().comparisons, 30u);
        EXPECT_LT(link->prediction->counts().comparisons, 80u);
        EXPECT_EQ(link->prediction->counts().resets, 0u);
        EXPECT_EQ(link->client.body_remotes()->buffered(), 32u);
        const auto receipts = link->client.TakeBodyResults();
        ASSERT_EQ(receipts.size(), 1u);
        EXPECT_EQ(receipts.front().sequence, 1u);
    }
    EXPECT_EQ(body::HashBytes(commands), 11123998553243299684ULL);
    RecordProperty("command_digest", std::to_string(body::HashBytes(commands)));
    RecordProperty("trace_digest", std::to_string(body::HashBytes(trace)));
}
} // namespace
