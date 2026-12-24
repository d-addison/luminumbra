// Seeded two-minute prediction soak over the replication endpoints.
//
// Red: a correction that skips the vertical axis, loses its baseline, repeats a
// receipt or hides its error behind a reset. Green: nine cells of four clients
// commit 3600 ticks each, stay inside the error limits and end byte-identical.

#include "luminumbra_common/body/BodyCodec.h"
#include "luminumbra_common/core/DeterministicRng.h"
#include "luminumbra_common/net/BodyPrediction.h"
#include "luminumbra_common/net/NetworkSim.h"
#include "luminumbra_common/net/ReplicationEndpoint.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace net = Luminumbra::Net;
namespace body = luminumbra::body;

// The prediction fixture overload in server/modes/Replicate.cpp.
bool RunReplicate(net::NetworkSim&,
                  net::ReplicationServer&,
                  net::ReplicationClient&,
                  body::BodyRegistry&,
                  const net::BodyPredictionProxy&,
                  std::uint32_t,
                  const std::vector<net::BodyInterestCandidate>&);

namespace {
constexpr std::uint64_t kTicks = 3600;
constexpr std::uint64_t kCleanTicks = 30;
constexpr std::uint32_t kEpoch = 3;
constexpr body::BodyKey kCompanion{body::BodyKind::Creature, 90, 1};

struct Cell {
    std::uint64_t seed;
    net::NetworkConditions wire; // delay, jitter, one in N lost
    std::uint64_t lead;
};

// Ground that drifts sideways and rises and falls, so a correction that drops
// either the support's motion or the vertical axis diverges.
net::BodyPredictionProxy Ground(std::uint64_t tick) {
    const auto height = [](std::uint64_t t) {
        const auto wave = static_cast<std::int64_t>(t % 240);
        return 4 * std::min(wave, 240 - wave);
    };
    body::SweepCandidate slab;
    slab.kind = slab.target.kind = body::CandidateKind::Box;
    slab.priority = body::Obstruction::Solid;
    slab.target.geometry = body::detail::SolidId({5, 8, 0}, 0);
    slab.origin_mm = {static_cast<std::int64_t>(tick - 1) * 5, height(tick - 1) - 500, 0};
    slab.half_mm = {900000, 500, 900000};
    slab.delta_mm = {5, static_cast<std::int32_t>(height(tick) - height(tick - 1)), 0};
    return {{19, 23 + tick, 29}, {slab}};
}

class Client {
public:
    Client(const Cell& cell, std::uint32_t id)
        : m_cell(cell)
        , m_id(id)
        , m_key{body::BodyKind::Avatar, id, 1}
        , m_network(Wire(cell, id))
        , m_client(id, &m_network.B())
        , m_prediction(std::make_shared<net::BodyPrediction>(Group(), m_key, kEpoch, Ground))
        , m_world(Group()) {
        m_client.EnableBody();
        m_client.BindBodyPrediction(m_prediction);
        m_server.AddClient(id, &m_network.A());
        net::BodyInboxConfig config;
        config.initial = m_world.Find(m_key)->ledger.state();
        EXPECT_TRUE(m_server.AddBodyClient(id, config));
        EXPECT_EQ(m_server.SendBodyControl(id, net::BodyControlKind::Setup, id, {}),
                  net::ReplicationServer::BodySend::Sent);
        Drain();
        EXPECT_EQ(m_client.TakeBodyControls().size(), 1u);
    }

    // One loop turn. The client runs `lead` ticks ahead of the server.
    void Turn(std::uint64_t turn) {
        if (turn == kTicks - kCleanTicks + 1)
            m_network.SetConditions({.seed = m_cell.seed});
        if (turn <= kTicks) {
            const auto input = Input(turn);
            ASSERT_EQ(m_prediction->RecordInput(input), net::PredictionStatus::Predicted);
            ASSERT_TRUE(m_client.SendBodyCommand(input, m_client.body_replication().state_seq()));
        }
        if (turn <= m_cell.lead) {
            m_network.Tick();
            m_server.PumpInbound();
            return;
        }
        const auto tick = turn - m_cell.lead;
        const auto& state = m_world.Find(m_key)->ledger.state();
        net::BodyRemotePose pose;
        for (std::size_t axis = 0; axis < 3; ++axis)
            pose.position_mm[axis] = static_cast<std::int32_t>(state.position_mm[axis]);
        const std::vector<net::BodyInterestCandidate> visible{{m_id,
                                                               0,
                                                               pose.position_mm[0],
                                                               pose.position_mm[1],
                                                               pose.position_mm[2],
                                                               net::EncodeBodyPose(pose)}};
        ASSERT_TRUE(
            RunReplicate(m_network, m_server, m_client, m_world, Ground(tick), kEpoch, visible));
        Sample();
    }

    void Finish() {
        Drain();
        const auto bytes = net::EncodeBodyCorrection(m_world, kEpoch, Ground(kTicks).revision);
        for (int i = 0; i < 3; ++i)
            ASSERT_EQ(m_server.SendBodyState(m_id, bytes, kTicks),
                      net::ReplicationServer::BodySend::Sent);
        Drain();
        EXPECT_EQ(m_prediction->buffered(), 0u) << "a correction is still pending";
        EXPECT_FALSE(m_prediction->suspended());
        EXPECT_EQ(m_prediction->owner().tick, kTicks);
        EXPECT_EQ(m_prediction->owner(), m_world.Find(m_key)->ledger.state());
        const auto counts = m_prediction->counts();
        EXPECT_EQ(counts.resets, 0u);
        EXPECT_LE(counts.history.peak, net::kBodyHistoryTicks);

        // Every press gets one receipt, whatever the wire did to it.
        std::set<std::uint32_t> receipts;
        for (const auto& receipt : m_client.TakeBodyResults())
            EXPECT_TRUE(receipts.insert(receipt.sequence).second)
                << "receipt " << receipt.sequence << " arrived twice";
        EXPECT_EQ(receipts.size(), m_presses);
        std::set<std::uint32_t> effects;
        for (const auto& event : m_prediction->events())
            EXPECT_TRUE(effects.insert(event.sequence).second) << "effect repeated";
        RecordLimits(counts);
    }

    [[nodiscard]] std::uint64_t digest() const {
        std::vector<std::uint8_t> bytes;
        EXPECT_TRUE(body::EncodeState(m_world.Find(m_key)->ledger.state(), bytes).ok());
        return body::HashBytes(bytes);
    }

private:
    static net::NetworkConditions Wire(const Cell& cell, std::uint32_t id) {
        auto wire = cell.wire;
        wire.seed = cell.seed * 1000 + id;
        return wire;
    }

    [[nodiscard]] body::BodyRegistry Group() const {
        body::SweepShapeSet shapes;
        shapes.count = 1;
        shapes.shapes[0] = {.a = {0, 300, 0}, .b = {0, 1500, 0}, .radius = 300};
        body::BodyRegistry group;
        for (const auto key : {m_key, kCompanion}) {
            body::BodyState state;
            state.key = key;
            state.session_epoch = 4;
            state.control_epoch = 8;
            state.position_mm = {key == m_key ? 0 : 400000, 2, 0};
            state.stamina = 10000;
            state.support.kind = body::SupportKind::Rigid;
            state.support.normal[1] = body::kQ15One;
            EXPECT_TRUE(group.Add(body::BodyEntry(state, shapes)));
        }
        return group;
    }

    [[nodiscard]] body::BodyIntentV1 Input(std::uint64_t tick) {
        body::BodyIntentV1 command;
        command.key = m_key;
        command.tick = tick;
        command.command_sequence = static_cast<std::uint32_t>(tick);
        command.session_epoch = 4;
        command.control_epoch = 8;
        if (tick > kTicks - kCleanTicks)
            return command;
        // A new direction every 1.5 seconds and a jump every five.
        const auto r = luminumbra::core::DeterministicRng::mix(m_cell.seed * 31 + m_id +
                                                               (tick / 45) * 0x9E3779B97F4A7C15ull);
        command.axes[0] = static_cast<std::int16_t>(static_cast<int>(r % 3 * 32767) - 32767);
        command.axes[1] = static_cast<std::int16_t>(static_cast<int>(r / 3 % 3 * 32767) - 32767);
        command.pace = 65535;
        if (tick % 150 == 40) {
            body::BodyEdge press;
            press.sequence = ++m_presses;
            press.verb_namespace = body::verbs::kCore;
            press.verb = body::verbs::kJump;
            command.edges.push_back(press);
        }
        return command;
    }

    // Pre-correction error of each new owner baseline, at its own tick.
    void Sample() {
        const auto& last = m_prediction->last_correction();
        ASSERT_FALSE(m_prediction->suspended()) << static_cast<int>(last.status);
        if (last.tick == m_sampled)
            return;
        m_sampled = last.tick;
        const auto& e = last.error_mm;
        m_errors.push_back(std::hypot(
            static_cast<double>(e[0]), static_cast<double>(e[1]), static_cast<double>(e[2])));
    }

    void RecordLimits(const net::PredictionCounts& counts) {
        // Baselines that share one pump are compared but only the newest is
        // visible here. Most must be sampled, or the percentile means nothing.
        ASSERT_GT(m_errors.size(), kTicks / 2);
        EXPECT_GE(m_errors.size() * 10, counts.comparisons * 7);
        std::sort(m_errors.begin(), m_errors.end());
        const auto rank = (m_errors.size() * 99 + 99) / 100;
        const double p99 = m_errors[rank - 1], worst = m_errors.back();
        const std::string id = "client_" + std::to_string(m_id);
        testing::Test::RecordProperty(id + "_samples", std::to_string(m_errors.size()));
        testing::Test::RecordProperty(id + "_p99_mm", std::to_string(p99));
        testing::Test::RecordProperty(id + "_max_mm", std::to_string(worst));
        if (m_cell.wire.latency_ticks == 0) {
            EXPECT_LE(worst, 1.0);
        } else {
            EXPECT_LE(p99, 500.0);
            EXPECT_LE(worst, 2000.0);
            EXPECT_GT(counts.replay.accepted, 0u) << "the impaired wire never caused a replay";
        }
    }

    void Drain() {
        for (int i = 0; i < 12; ++i) {
            m_network.Tick();
            m_client.PumpInbound();
            m_server.PumpInbound();
        }
    }

    Cell m_cell;
    std::uint32_t m_id;
    body::BodyKey m_key;
    net::NetworkSim m_network;
    net::ReplicationServer m_server;
    net::ReplicationClient m_client;
    std::shared_ptr<net::BodyPrediction> m_prediction;
    body::BodyRegistry m_world;
    std::vector<double> m_errors;
    std::uint64_t m_sampled = 0;
    std::uint32_t m_presses = 0;
};

std::vector<std::uint64_t> RunCell(const Cell& cell) {
    std::vector<std::uint64_t> digests;
    for (std::uint32_t id = 11; id <= 14; ++id) {
        SCOPED_TRACE("seed " + std::to_string(cell.seed) + " client " + std::to_string(id));
        Client client(cell, id);
        for (std::uint64_t turn = 1; turn <= kTicks + cell.lead; ++turn) {
            client.Turn(turn);
            if (testing::Test::HasFatalFailure()) {
                ADD_FAILURE() << "first failure at turn " << turn;
                return {};
            }
        }
        client.Finish();
        digests.push_back(client.digest());
    }
    return digests;
}

void Soak(std::uint64_t seed, net::NetworkConditions wire, std::uint64_t lead) {
    const auto digests = RunCell({seed, wire, lead});
    ASSERT_EQ(digests.size(), 4u);
    std::string text;
    for (const auto digest : digests)
        text += std::to_string(digest) + " ";
    testing::Test::RecordProperty("final_state_digests", text);
}

// One case per cell, so a failure names its seed and its wire.
TEST(BodyAQualification, SoakSeed17Clean) {
    Soak(17, {0, 0, 0}, 0);
}
TEST(BodyAQualification, SoakSeed17Delay2Jitter1Loss20) {
    Soak(17, {2, 1, 20}, 3);
}
TEST(BodyAQualification, SoakSeed17Delay5Jitter2Loss10) {
    Soak(17, {5, 2, 10}, 7);
}
TEST(BodyAQualification, SoakSeed41Clean) {
    Soak(41, {0, 0, 0}, 0);
}
TEST(BodyAQualification, SoakSeed41Delay2Jitter1Loss20) {
    Soak(41, {2, 1, 20}, 3);
}
TEST(BodyAQualification, SoakSeed41Delay5Jitter2Loss10) {
    Soak(41, {5, 2, 10}, 7);
}
TEST(BodyAQualification, SoakSeed97Clean) {
    Soak(97, {0, 0, 0}, 0);
}
TEST(BodyAQualification, SoakSeed97Delay2Jitter1Loss20) {
    Soak(97, {2, 1, 20}, 3);
}
TEST(BodyAQualification, SoakSeed97Delay5Jitter2Loss10) {
    Soak(97, {5, 2, 10}, 7);
}
} // namespace
