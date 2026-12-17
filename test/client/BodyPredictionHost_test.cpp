#include "player/BodyPredictionHost.h"

#include "luminumbra_common/net/NetworkSim.h"

#include <gtest/gtest.h>

namespace {
namespace net = Luminumbra::Net;
namespace body = luminumbra::body;
using Luminumbra::Client::BodyFeedback;
using Luminumbra::Client::BodyPredictionHost;
constexpr body::BodyKey kKey{body::BodyKind::Avatar, 3, 1};
constexpr net::BodyProxyRevision kView{8, 42, 11};

body::BodyRegistry Roster() {
    body::BodyState initial;
    initial.key = kKey;
    initial.session_epoch = 4;
    initial.control_epoch = 9;
    initial.stamina = 1000;
    body::SweepShapeSet shapes;
    shapes.count = 1;
    shapes.shapes[0] = {.a = {0, 300, 0}, .b = {0, 1500, 0}, .radius = 300};
    body::BodyRegistry roster;
    EXPECT_TRUE(roster.Add(body::BodyEntry(initial, shapes)));
    return roster;
}

body::BodyIntentV1 Seal(std::uint64_t tick) {
    body::BodyIntentV1 cmd;
    cmd.key = kKey;
    cmd.session_epoch = 4;
    cmd.control_epoch = 9;
    cmd.command_sequence = static_cast<std::uint32_t>(tick);
    cmd.tick = tick;
    cmd.effort = 0x3000;
    if (tick == 2) {
        body::BodyEdge edge;
        edge.sequence = 1;
        edge.verb_namespace = body::verbs::kCore;
        edge.verb = body::verbs::kJump;
        cmd.edges.push_back(edge);
    }
    return cmd;
}

struct HostFixture {
    net::NetworkSim wire{{}};
    net::ReplicationClient client{5, &wire.B()};
    net::ReplicationServer server;
    bool clear = true;
    bool available = true;
    std::shared_ptr<net::BodyPrediction> prediction = std::make_shared<net::BodyPrediction>(
        Roster(), kKey, 1, [this](std::uint64_t) -> std::optional<net::BodyPredictionProxy> {
            if (!available)
                return std::nullopt;
            return net::BodyPredictionProxy{kView, {}};
        });
    std::vector<BodyFeedback> feedback;
    std::unique_ptr<BodyPredictionHost> host;

    HostFixture() {
        server.AddClient(5, &wire.A());
        net::BodyInboxConfig config;
        config.initial = prediction->owner();
        EXPECT_TRUE(server.AddBodyClient(5, config));
        client.EnableBody();
        host = std::make_unique<BodyPredictionHost>(
            client,
            prediction,
            [this](BodyFeedback event, const net::BodyEventId& id) {
                EXPECT_EQ(id.key, kKey);
                EXPECT_EQ(id.sequence, 1u);
                feedback.push_back(event);
            },
            [this](const auto&, const auto&) { return clear; });
        EXPECT_EQ(server.SendBodyControl(5, net::BodyControlKind::Setup, 99, {}),
                  net::ReplicationServer::BodySend::Sent);
        host->Pump();
    }

    std::size_t Drain(net::ReplMessageType type) {
        std::size_t count = 0;
        std::vector<std::uint8_t> frame;
        while (wire.A().TryReceiveFrame(frame)) {
            net::ReplMessageType actual;
            if (net::PeekReplMessageType(frame, actual) && actual == type)
                ++count;
        }
        return count;
    }

    void Correct(body::BodyRegistry group, std::int64_t shift) {
        auto& ledger = group.Find(kKey)->ledger;
        auto state = ledger.state();
        state.position_mm[0] += shift;
        ledger = body::IntentLedger(state);
        ASSERT_EQ(server.SendBodyState(5, net::EncodeBodyCorrection(group, 1, kView), state.tick),
                  net::ReplicationServer::BodySend::Sent);
        host->Pump();
    }
};

TEST(BodyPredictionHistory, Presentation) {
    HostFixture f;
    ASSERT_TRUE(f.host->Submit(Seal(1)).sent);
    const auto first = f.prediction->group();
    ASSERT_TRUE(f.host->Submit(Seal(2)).sent);
    EXPECT_FALSE(f.host->Submit(Seal(2)).sent);
    ASSERT_TRUE(f.host->Submit(Seal(3)).sent);
    EXPECT_EQ(f.Drain(net::ReplMessageType::BodyCommand), 3u);
    f.Correct(first, 90);
    ASSERT_EQ(f.prediction->last_correction().replayed, 2u);
    EXPECT_EQ(f.Drain(net::ReplMessageType::BodyCommand), 0u);
    EXPECT_EQ(f.prediction->owner().stamina, 991u);
    EXPECT_EQ(f.prediction->owner().position_mm[0], 90);
    EXPECT_EQ(f.host->RenderPosition()[0], 0);
    EXPECT_EQ(f.host->provisional(), 1u);
    EXPECT_EQ(f.feedback.size(), 1u) << "tick 2 avatar 3 event 1 provisional audio";
    EXPECT_EQ(f.feedback.front(), BodyFeedback::Provisional);
    for (std::uint64_t tick = 4; tick <= 6; ++tick) {
        ASSERT_TRUE(f.host->Submit(Seal(tick)).sent);
        EXPECT_EQ(f.host->RenderPosition()[0], static_cast<std::int64_t>(tick - 3) * 30);
    }
    net::BodyResultMsg rejection;
    rejection.control_epoch = 9;
    rejection.message_sequence = 2;
    rejection.receipts.push_back(
        {1, body::EdgeStatus::Refused, body::EdgeReason::HostRefused, 7, 2, 0});
    const auto frame = net::EncodeBodyResult(rejection);
    ASSERT_TRUE(f.wire.A().SendFrame(frame, net::FrameDelivery::Reliable));
    ASSERT_TRUE(f.wire.A().SendFrame(frame, net::FrameDelivery::Reliable));
    f.host->Pump();
    EXPECT_EQ(f.host->provisional(), 0u);
    EXPECT_EQ(f.feedback, (std::vector{BodyFeedback::Provisional, BodyFeedback::Cancel}));
    f.clear = false;
    f.Correct(f.prediction->group(), 45);
    EXPECT_EQ(f.host->RenderPosition()[0], 135) << "blocked path snaps";
    f.clear = true;
    ASSERT_TRUE(f.host->Submit(Seal(7)).sent);
    f.Correct(f.prediction->group(), 1000);
    EXPECT_EQ(f.host->RenderPosition()[0], 1135) << "large correction snaps";
}

TEST(BodyPredictionHistory, DelayedReplacement) {
    HostFixture f;
    ASSERT_TRUE(f.host->Submit(Seal(1)).sent);
    f.available = false;
    ASSERT_EQ(f.host->Submit(Seal(2)).status, net::PredictionStatus::MissingProxy);
    f.available = true;
    ASSERT_TRUE(f.host->Submit(Seal(3)).sent);
    EXPECT_EQ(f.Drain(net::ReplMessageType::BodyCommand), 3u);
    auto authority = Roster();
    for (std::uint64_t tick = 1; tick <= 2; ++tick) {
        ASSERT_EQ(authority.Find(kKey)->ledger.Admit(Seal(tick)).status,
                  body::AdmitStatus::Accepted);
        ASSERT_EQ(body::StepBodies(authority, tick).status, body::StepStatus::Published);
    }
    f.Correct(authority, 0);
    EXPECT_EQ(f.prediction->last_correction().status, net::PredictionStatus::Baseline);
    EXPECT_EQ(f.prediction->last_correction().replayed, 1u);
    EXPECT_EQ(f.prediction->owner().tick, 3u);
    EXPECT_EQ(f.prediction->owner().stamina, 991u);
    EXPECT_EQ(f.host->RenderPosition(), f.prediction->owner().position_mm);
    EXPECT_EQ(f.Drain(net::ReplMessageType::BodyCommand), 0u);
    EXPECT_TRUE(f.feedback.empty());
    EXPECT_EQ(f.host->Submit(Seal(4)).status, net::PredictionStatus::Predicted);
}

TEST(BodyPredictionHistory, SuspendKeepsCaptureAndRequestsFull) {
    HostFixture f;
    ASSERT_TRUE(f.host->Submit(Seal(1)).sent);
    f.available = false;
    const auto lost = f.host->Submit(Seal(2));
    EXPECT_EQ(lost.status, net::PredictionStatus::MissingProxy);
    EXPECT_TRUE(lost.sent);
    EXPECT_EQ(f.prediction->owner().tick, 1u);
    EXPECT_EQ(f.prediction->owner().stamina, 997u);
    EXPECT_TRUE(f.feedback.empty());
    EXPECT_TRUE(f.host->Submit(Seal(3)).sent);
    EXPECT_EQ(f.Drain(net::ReplMessageType::BodyAck), 1u);
    EXPECT_EQ(f.client.body_sender().sealed_count(), 3u);
}
} // namespace
