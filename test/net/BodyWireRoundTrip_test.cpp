// Body wire protocol round trips. The handshake, command, state, control and
// result tags are fresh; each test drives them through transports that carry the
// delivery class of every frame, the way GnsTransport and NetSocketsTransport do.

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "luminumbra_common/body/BodyCodec.h"
#include "luminumbra_common/body/BodyProfile.h"
#include "luminumbra_common/body/IntentLedger.h"
#include "luminumbra_common/net/BodyCommands.h"
#include "luminumbra_common/net/LockstepSession.h"
#include "luminumbra_common/net/NetworkSim.h"
#include "luminumbra_common/net/ReplicationAdmission.h"
#include "luminumbra_common/net/ReplicationDelta.h"
#include "luminumbra_common/net/ReplicationEndpoint.h"
#include "luminumbra_common/net/ReplicationProtocol.h"

namespace {
using namespace Luminumbra::Net;

// The id a key holds in the table; a missing key fails the test at the caller.
BodyIdTable::Ident IdentOf(const BodyIdTable& ids, std::uint64_t key) {
    const auto ident = ids.Find(key);
    if (!ident.has_value()) {
        throw std::runtime_error("no id for key " + std::to_string(key));
    }
    return *ident;
}

// ---------------------------------------------------------------------------
// Fixtures
// ---------------------------------------------------------------------------

HelloMsg LegacyIdentity(std::uint32_t client_id) {
    HelloMsg hello;
    hello.client_id = client_id;
    hello.seed = 42;
    hello.preset = "default";
    hello.system_config_identity = "body-wire-test-config";
    hello.preset_content_hash = "body-wire-test-preset";
    return hello;
}

BodyWireIdentity BodyIdentity(std::uint8_t lead = 4) {
    const luminumbra::body::FeatureCaps caps;
    const luminumbra::body::VerbSupport support;
    BodyWireIdentity id;
    id.rules_revision = 7;
    id.residency = 1;
    id.tick_rate_hz = 30;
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
    id.policy_epoch = 3;
    id.max_command_lead_ticks = lead;
    return id;
}

struct Packet {
    std::vector<std::uint8_t> bytes;
    FrameDelivery delivery = FrameDelivery::Reliable;
};
struct Wire {
    std::deque<Packet> packets;
    bool open = true;
};

// A direct transport that records the class of every send and reports it on receive.
class ClassTransport final : public ILockstepTransport {
public:
    ClassTransport(std::shared_ptr<Wire> tx, std::shared_ptr<Wire> rx)
        : m_tx(std::move(tx))
        , m_rx(std::move(rx)) {}

    bool SendFrame(const std::vector<std::uint8_t>& frame,
                   FrameDelivery delivery = FrameDelivery::Reliable) override {
        sends.push_back({frame, delivery});
        if (!IsPeerConnected())
            return false;
        m_tx->packets.push_back({frame, delivery});
        return true;
    }
    bool TryReceiveFrame(std::vector<std::uint8_t>& out) override {
        FrameDelivery delivery = FrameDelivery::Reliable;
        return TryReceiveFrameWithDelivery(out, delivery);
    }
    bool TryReceiveFrameWithDelivery(std::vector<std::uint8_t>& out,
                                     FrameDelivery& delivery) override {
        if (m_rx->packets.empty())
            return false;
        out = std::move(m_rx->packets.front().bytes);
        delivery = m_rx->packets.front().delivery;
        m_rx->packets.pop_front();
        return true;
    }
    [[nodiscard]] bool IsPeerConnected() const override {
        return m_tx->open && m_rx->open;
    }
    void Close() override {
        CloseWithReason("closed");
    }
    void CloseWithReason(const std::string& reason) override {
        close_reason = reason;
        m_tx->open = m_rx->open = false;
    }
    std::vector<Packet> sends;
    std::string close_reason;

private:
    std::shared_ptr<Wire> m_tx;
    std::shared_ptr<Wire> m_rx;
};

struct BodyPair {
    std::shared_ptr<Wire> to_host = std::make_shared<Wire>();
    std::shared_ptr<Wire> to_join = std::make_shared<Wire>();
    ClassTransport host_wire{to_join, to_host};
    ClassTransport join_wire{to_host, to_join};
    AdmittedReplicationTransport host{
        host_wire, ReplicationAdmissionRole::Host, LegacyIdentity(0), 1};
    AdmittedReplicationTransport join{
        join_wire, ReplicationAdmissionRole::Joiner, LegacyIdentity(1), 0};

    void EnableBody(const BodyWireIdentity& host_id, const BodyWireIdentity& join_id) {
        host.EnableBody(host_id);
        join.EnableBody(join_id);
    }
    void Begin() {
        host.Begin(0);
        join.Begin(0);
    }
    void PumpBoth(std::uint64_t now, int rounds = 1) {
        for (int i = 0; i < rounds; ++i) {
            host.PumpAdmission(now);
            join.PumpAdmission(now);
        }
    }
};

std::vector<std::uint8_t> TaggedFrame(ReplMessageType type, std::size_t payload_bytes) {
    std::vector<std::uint8_t> frame;
    frame.push_back(static_cast<std::uint8_t>(type));
    for (unsigned i = 0; i < 4; ++i)
        frame.push_back(static_cast<std::uint8_t>((payload_bytes >> (8 * i)) & 0xFF));
    frame.resize(5 + payload_bytes, 0x5A);
    return frame;
}

constexpr ReplMessageType kBodyDataTags[] = {ReplMessageType::BodyCommand,
                                             ReplMessageType::BodyState,
                                             ReplMessageType::BodyControl,
                                             ReplMessageType::BodyResult,
                                             ReplMessageType::BodySnapshot,
                                             ReplMessageType::BodyAck};

FrameDelivery ClassFor(ReplMessageType type) {
    return BodyTagIsReliable(type) ? FrameDelivery::Reliable : FrameDelivery::Unreliable;
}

// ---------------------------------------------------------------------------
// tags, canonical bytes and the positive handshake
// ---------------------------------------------------------------------------

TEST(BodyWireRoundTrip, Tags) {
    // Fresh tags: distinct, outside the lockstep and version 1 replication bytes.
    std::vector<std::uint8_t> seen;
    for (const auto type : {ReplMessageType::BodyHello,
                            ReplMessageType::BodyHelloReply,
                            ReplMessageType::BodyCommand,
                            ReplMessageType::BodyState,
                            ReplMessageType::BodyControl,
                            ReplMessageType::BodyResult,
                            ReplMessageType::BodySnapshot,
                            ReplMessageType::BodyAck}) {
        const auto tag = static_cast<std::uint8_t>(type);
        EXPECT_TRUE(IsBodyReplMessageType(type));
        EXPECT_EQ(std::count(seen.begin(), seen.end(), tag), 0);
        seen.push_back(tag);
        EXPECT_GT(tag, static_cast<std::uint8_t>(MessageType::Bye));
        EXPECT_GT(tag, static_cast<std::uint8_t>(ReplMessageType::Ack));
    }
    EXPECT_FALSE(IsBodyReplMessageType(ReplMessageType::Usercmd));
    EXPECT_FALSE(IsBodyReplMessageType(ReplMessageType::Ack));
    EXPECT_TRUE(BodyTagIsReliable(ReplMessageType::BodyControl));
    EXPECT_TRUE(BodyTagIsReliable(ReplMessageType::BodyResult));
    EXPECT_FALSE(BodyTagIsReliable(ReplMessageType::BodyCommand));
    EXPECT_FALSE(BodyTagIsReliable(ReplMessageType::BodyState));
    EXPECT_FALSE(BodyTagIsReliable(ReplMessageType::BodySnapshot));
    EXPECT_FALSE(BodyTagIsReliable(ReplMessageType::BodyAck));
    // The body wire never moves the replication or lockstep constants.
    EXPECT_EQ(kReplProtocolVersion, 1);
    EXPECT_EQ(kLockstepProtocolVersion, 5);
    EXPECT_EQ(kUsercmdPayloadBytes, 19u);

    // Canonical BodyHello bytes: envelope, magic, then the fixed little-endian block.
    const auto hello = EncodeBodyHello(BodyIdentity());
    ASSERT_EQ(hello.size(), 5 + kBodyIdentityPayloadBytes);
    const std::vector<std::uint8_t> head(hello.begin(), hello.begin() + 33);
    const std::vector<std::uint8_t> expected_head = {
        0x10, 0xAC, 0x00, 0x00, 0x00,        // tag, payload length 172
        'B',  'O',  'D',  'Y',  '1',         // magic
        0x01, 0x00,                          // body wire version
        0x07, 0x00, 0x00, 0x00,              // rules revision
        0x01,                                // residency
        0x1E, 0x00,                          // tick rate
        0xE8, 0x03, 0x00, 0x00,              // position scale
        0xE8, 0x03, 0x00, 0x00,              // angle scale
        0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA}; // body digest (first six bytes)
    EXPECT_EQ(head, expected_head);
    EXPECT_EQ(hello[5 + 5 + 2 + 4 + 1 + 2 + 8 + 32], 0xBB); // rig digest follows the body digest
    EXPECT_EQ(hello.back(), 4);                             // offered lead is last
    ReplMessageType peeked{};
    ASSERT_TRUE(PeekReplMessageType(hello, peeked));
    EXPECT_EQ(peeked, ReplMessageType::BodyHello);

    BodyWireIdentity decoded;
    ASSERT_TRUE(DecodeBodyHello(hello, decoded));
    EXPECT_EQ(decoded, BodyIdentity());

    // Strict decode: every truncation, a trailing byte and each non-canonical field fail.
    for (std::size_t n = 0; n < hello.size(); ++n) {
        const std::vector<std::uint8_t> cut(hello.begin(), hello.begin() + n);
        EXPECT_FALSE(DecodeBodyHello(cut, decoded)) << n;
    }
    auto trailing = hello;
    trailing.push_back(0);
    EXPECT_FALSE(DecodeBodyHello(trailing, decoded));
    auto bad_magic = hello;
    bad_magic[5] = 'X';
    EXPECT_FALSE(DecodeBodyHello(bad_magic, decoded));
    auto bad_modules = hello;
    bad_modules[hello.size() - 6] = 2; // the modules flag must be 0 or 1
    EXPECT_FALSE(DecodeBodyHello(bad_modules, decoded));
    auto bad_lead = hello;
    bad_lead.back() = static_cast<std::uint8_t>(kMaxBodyCommandLeadTicks + 1);
    EXPECT_FALSE(DecodeBodyHello(bad_lead, decoded));

    // An identity that cannot be encoded produces no frame.
    auto upper = BodyIdentity();
    upper.rig_digest = std::string(64, 'B');
    EXPECT_TRUE(EncodeBodyHello(upper).empty());
    auto short_digest = BodyIdentity();
    short_digest.item_digest = std::string(63, 'c');
    EXPECT_TRUE(EncodeBodyHello(short_digest).empty());
    auto zero_caps = BodyIdentity();
    zero_caps.events = 0;
    EXPECT_TRUE(EncodeBodyHello(zero_caps).empty());
    auto big_lead = BodyIdentity();
    big_lead.max_command_lead_ticks = kMaxBodyCommandLeadTicks + 1;
    EXPECT_TRUE(EncodeBodyHello(big_lead).empty());

    // The reply echoes the host identity; accepted and reason must agree.
    BodyHelloReplyMsg reply;
    reply.accepted = true;
    reply.command_lead_ticks = 3;
    reply.host = BodyIdentity();
    const auto reply_frame = EncodeBodyHelloReply(reply);
    ASSERT_EQ(reply_frame.size(), 5 + kBodyHelloReplyPayloadBytes);
    EXPECT_EQ(reply_frame[0], 0x11);
    EXPECT_EQ(reply_frame[5], 1);
    EXPECT_EQ(reply_frame[6], 0);
    EXPECT_EQ(reply_frame[7], 3);
    BodyHelloReplyMsg reply_back;
    ASSERT_TRUE(DecodeBodyHelloReply(reply_frame, reply_back));
    EXPECT_TRUE(reply_back.accepted);
    EXPECT_EQ(reply_back.command_lead_ticks, 3);
    EXPECT_EQ(reply_back.host, BodyIdentity());
    auto contradictory = reply;
    contradictory.reason = BodyRejectReason::RigDigest;
    EXPECT_TRUE(EncodeBodyHelloReply(contradictory).empty());
    auto rejected_with_lead = reply;
    rejected_with_lead.accepted = false;
    rejected_with_lead.reason = BodyRejectReason::RigDigest;
    EXPECT_TRUE(EncodeBodyHelloReply(rejected_with_lead).empty());
    for (std::size_t n = 0; n < reply_frame.size(); ++n) {
        const std::vector<std::uint8_t> cut(reply_frame.begin(), reply_frame.begin() + n);
        EXPECT_FALSE(DecodeBodyHelloReply(cut, reply_back)) << n;
    }

    // A body frame is never a version 1 message, whatever its payload.
    UsercmdMsg command;
    EXPECT_FALSE(
        DecodeUsercmd(TaggedFrame(ReplMessageType::BodyCommand, kUsercmdPayloadBytes), command));
    HelloMsg legacy_hello;
    EXPECT_FALSE(DecodeHello(hello, legacy_hello));
    EXPECT_FALSE(DecodeBodyHello(EncodeHello(LegacyIdentity(1)), decoded));
}

TEST(BodyWireRoundTrip, TagsPositiveHandshake) {
    BodyPair pair;
    pair.EnableBody(BodyIdentity(4), BodyIdentity(6));
    pair.Begin();
    EXPECT_FALSE(pair.join.admission().admitted());

    // Walk the handshake one step at a time. Nothing is admitted before the reply.
    pair.host.PumpAdmission(0); // legacy Hello in, acknowledgement out
    EXPECT_EQ(pair.host.admission().phase(), ReplicationAdmissionPhase::AwaitBodyHello);
    EXPECT_FALSE(pair.host.admission().admitted());
    pair.join.PumpAdmission(0); // acknowledgement in, BodyHello out
    EXPECT_EQ(pair.join.admission().phase(), ReplicationAdmissionPhase::AwaitBodyReply);
    EXPECT_FALSE(pair.join.admission().admitted());
    // The legacy admission is complete, but a body command may still not be sent.
    for (const auto type : kBodyDataTags)
        EXPECT_FALSE(pair.join.SendFrame(TaggedFrame(type, 8), ClassFor(type)));
    pair.host.PumpAdmission(0); // BodyHello in, positive reply out
    EXPECT_TRUE(pair.host.admission().body_ready());
    pair.join.PumpAdmission(0); // reply in
    EXPECT_TRUE(pair.join.admission().body_ready());
    EXPECT_EQ(pair.join.admission().body_command_lead(), 4);
    EXPECT_EQ(pair.host.admission().body_command_lead(), 4);

    // Every handshake frame was reliable; the frames are exactly the encoded forms.
    ASSERT_EQ(pair.join_wire.sends.size(), 2u);
    ASSERT_EQ(pair.host_wire.sends.size(), 2u);
    EXPECT_EQ(pair.join_wire.sends[0].bytes, EncodeHello(LegacyIdentity(1)));
    EXPECT_EQ(pair.join_wire.sends[1].bytes, EncodeBodyHello(BodyIdentity(6)));
    EXPECT_EQ(pair.host_wire.sends[0].bytes, EncodeHello(LegacyIdentity(0)));
    BodyHelloReplyMsg reply;
    reply.accepted = true;
    reply.command_lead_ticks = 4;
    reply.host = BodyIdentity(4);
    EXPECT_EQ(pair.host_wire.sends[1].bytes, EncodeBodyHelloReply(reply));
    for (const auto& packet : pair.join_wire.sends)
        EXPECT_EQ(packet.delivery, FrameDelivery::Reliable);
    for (const auto& packet : pair.host_wire.sends)
        EXPECT_EQ(packet.delivery, FrameDelivery::Reliable);

    // After the reply each data tag travels only on its own class.
    for (const auto type : kBodyDataTags) {
        const auto frame = TaggedFrame(type, 8);
        const auto right = ClassFor(type);
        const auto wrong =
            right == FrameDelivery::Reliable ? FrameDelivery::Unreliable : FrameDelivery::Reliable;
        EXPECT_FALSE(pair.join.SendFrame(frame, wrong)) << static_cast<int>(type);
        EXPECT_TRUE(pair.join.SendFrame(frame, right)) << static_cast<int>(type);
        std::vector<std::uint8_t> got;
        FrameDelivery delivery = FrameDelivery::Reliable;
        ASSERT_TRUE(pair.host.TryReceiveFrameWithDelivery(got, delivery));
        EXPECT_EQ(got, frame);
        EXPECT_EQ(delivery, right);
    }
    // The handshake tags belong to admission alone.
    EXPECT_FALSE(pair.join.SendFrame(EncodeBodyHello(BodyIdentity())));
    EXPECT_FALSE(pair.host.SendFrame(EncodeBodyHelloReply(reply)));
    // A body session carries no legacy command.
    const auto legacy_command = EncodeUsercmd(UsercmdMsg{});
    EXPECT_FALSE(pair.join.SendFrame(legacy_command, FrameDelivery::Unreliable));
}

// Drives both ends to a verdict: pumps until neither state is still negotiating, then
// advances local handshake time past the deadline so a silent peer is a failure.
void Settle(BodyPair& pair) {
    pair.PumpBoth(0, 8);
    pair.PumpBoth(kAdmissionTimeoutTicks + 1, 2);
}

TEST(BodyWireRoundTrip, TagsRejectEveryChangedPin) {
    using Mutator = std::function<void(BodyWireIdentity&)>;
    const std::vector<std::pair<const char*, Mutator>> pins = {
        {"rules_revision",
         [](BodyWireIdentity& id) {
             id.rules_revision += 1;
         }},
        {"residency",
         [](BodyWireIdentity& id) {
             id.residency = 0;
         }},
        {"tick_rate_hz",
         [](BodyWireIdentity& id) {
             id.tick_rate_hz = 60;
         }},
        {"pos_scale",
         [](BodyWireIdentity& id) {
             id.pos_scale += 1;
         }},
        {"angle_scale",
         [](BodyWireIdentity& id) {
             id.angle_scale += 1;
         }},
        {"body_digest",
         [](BodyWireIdentity& id) {
             id.body_digest = std::string(64, 'e');
         }},
        {"rig_digest",
         [](BodyWireIdentity& id) {
             id.rig_digest = std::string(64, 'e');
         }},
        {"item_digest",
         [](BodyWireIdentity& id) {
             id.item_digest = std::string(64, 'e');
         }},
        {"module_digest",
         [](BodyWireIdentity& id) {
             id.module_digest = std::string(64, 'e');
         }},
        {"plugin_features",
         [](BodyWireIdentity& id) {
             id.plugin_features += 1;
         }},
        {"state_bytes",
         [](BodyWireIdentity& id) {
             id.state_bytes += 1;
         }},
        {"id_length",
         [](BodyWireIdentity& id) {
             id.id_length += 1;
         }},
        {"events",
         [](BodyWireIdentity& id) {
             id.events += 1;
         }},
        {"core_handling_mask",
         [](BodyWireIdentity& id) {
             id.core_handling_mask ^= 1;
         }},
        {"modules",
         [](BodyWireIdentity& id) {
             id.modules = !id.modules;
         }},
        {"policy_epoch",
         [](BodyWireIdentity& id) {
             id.policy_epoch += 1;
         }},
    };
    for (const auto& [name, mutate] : pins) {
        BodyPair pair;
        auto changed = BodyIdentity();
        mutate(changed);
        ASSERT_NE(changed, BodyIdentity()) << name;
        pair.EnableBody(BodyIdentity(), changed);
        pair.Begin();
        Settle(pair);
        // A changed pin is never admitted, on either side, and nothing spawns.
        EXPECT_FALSE(pair.host.admission().admitted()) << name;
        EXPECT_FALSE(pair.join.admission().admitted()) << name;
        EXPECT_FALSE(pair.host.admission().body_ready()) << name;
        EXPECT_FALSE(pair.join.admission().body_ready()) << name;
        EXPECT_TRUE(pair.host.admission().failed()) << name;
        EXPECT_TRUE(pair.join.admission().failed()) << name;
        // No body data frame can leave either end.
        for (const auto type : kBodyDataTags) {
            EXPECT_FALSE(pair.join.SendFrame(TaggedFrame(type, 8), ClassFor(type))) << name;
            EXPECT_FALSE(pair.host.SendFrame(TaggedFrame(type, 8), ClassFor(type))) << name;
        }
    }
}

TEST(BodyWireRoundTrip, TagsRejectReasonNamesThePin) {
    BodyPair pair;
    auto changed = BodyIdentity();
    changed.rig_digest = std::string(64, 'f');
    pair.EnableBody(BodyIdentity(), changed);
    pair.Begin();
    pair.PumpBoth(0, 4);
    EXPECT_TRUE(pair.host.admission().failed());
    EXPECT_NE(pair.host.admission().reason().find(BodyRejectText(BodyRejectReason::RigDigest)),
              std::string::npos)
        << pair.host.admission().reason();
    // The refusal still reached the joiner as a reliable reply, so it fails too.
    ASSERT_EQ(pair.host_wire.sends.size(), 2u);
    BodyHelloReplyMsg reply;
    ASSERT_TRUE(DecodeBodyHelloReply(pair.host_wire.sends[1].bytes, reply));
    EXPECT_FALSE(reply.accepted);
    EXPECT_EQ(reply.reason, BodyRejectReason::RigDigest);
    EXPECT_EQ(pair.host_wire.sends[1].delivery, FrameDelivery::Reliable);
    EXPECT_TRUE(pair.join.admission().failed());
}

TEST(BodyWireRoundTrip, TagsRefuseBodyTrafficBeforeTheHandshake) {
    for (const auto type : kBodyDataTags) {
        ReplicationAdmissionState host(ReplicationAdmissionRole::Host, LegacyIdentity(0), 1);
        host.EnableBody(BodyIdentity());
        host.Begin(0);
        (void)host.OnFrame(TaggedFrame(type, 8), ClassFor(type));
        EXPECT_TRUE(host.failed()) << static_cast<int>(type);
        EXPECT_FALSE(host.admitted()) << static_cast<int>(type);
    }
    // After the legacy exchange, but before the reply, the joiner refuses too.
    BodyPair pair;
    pair.EnableBody(BodyIdentity(), BodyIdentity());
    pair.Begin();
    pair.host.PumpAdmission(0);
    pair.join.PumpAdmission(0);
    ASSERT_EQ(pair.join.admission().phase(), ReplicationAdmissionPhase::AwaitBodyReply);
    // Sending is refused until the positive reply, in the right delivery class too.
    for (const auto type : kBodyDataTags) {
        EXPECT_FALSE(pair.join.SendFrame(TaggedFrame(type, 8), ClassFor(type)))
            << static_cast<int>(type);
    }
    pair.to_join->packets.push_back(
        {TaggedFrame(ReplMessageType::BodyState, 8), FrameDelivery::Unreliable});
    pair.join.PumpAdmission(0);
    EXPECT_TRUE(pair.join.admission().failed());
    EXPECT_FALSE(pair.join.admission().admitted());
}

TEST(BodyWireRoundTrip, TagsDoNotAcceptACommandAsHello) {
    // A frame that carries a valid BodyHello payload under the command tag is a command
    // on the wrong side of the handshake, never a hello.
    auto retagged = EncodeBodyHello(BodyIdentity());
    retagged[0] = static_cast<std::uint8_t>(ReplMessageType::BodyCommand);
    {
        BodyWireIdentity decoded;
        EXPECT_FALSE(DecodeBodyHello(retagged, decoded));
    }
    ReplicationAdmissionState host(ReplicationAdmissionRole::Host, LegacyIdentity(0), 1);
    host.EnableBody(BodyIdentity());
    host.Begin(0);
    (void)host.OnFrame(EncodeHello(LegacyIdentity(1)), FrameDelivery::Reliable);
    ASSERT_EQ(host.phase(), ReplicationAdmissionPhase::SendingAck);
    host.OnAckSendResult(true);
    ASSERT_EQ(host.phase(), ReplicationAdmissionPhase::AwaitBodyHello);
    (void)host.OnFrame(retagged, FrameDelivery::Reliable);
    EXPECT_FALSE(host.admitted());
    EXPECT_TRUE(host.failed());
    // And a real Hello under the version 1 tag is not a BodyHello either.
    ReplicationAdmissionState host2(ReplicationAdmissionRole::Host, LegacyIdentity(0), 1);
    host2.EnableBody(BodyIdentity());
    host2.Begin(0);
    (void)host2.OnFrame(EncodeHello(LegacyIdentity(1)), FrameDelivery::Reliable);
    host2.OnAckSendResult(true);
    ASSERT_EQ(host2.phase(), ReplicationAdmissionPhase::AwaitBodyHello);
    (void)host2.OnFrame(EncodeHello(LegacyIdentity(1)), FrameDelivery::Reliable);
    EXPECT_FALSE(host2.admitted());
}

TEST(BodyWireRoundTrip, TagsHandshakeIsReliableOnly) {
    ReplicationAdmissionState host(ReplicationAdmissionRole::Host, LegacyIdentity(0), 1);
    host.EnableBody(BodyIdentity());
    host.Begin(0);
    (void)host.OnFrame(EncodeHello(LegacyIdentity(1)), FrameDelivery::Reliable);
    host.OnAckSendResult(true);
    ASSERT_EQ(host.phase(), ReplicationAdmissionPhase::AwaitBodyHello);
    (void)host.OnFrame(EncodeBodyHello(BodyIdentity()), FrameDelivery::Unreliable);
    EXPECT_TRUE(host.failed());
    EXPECT_FALSE(host.admitted());
}

TEST(BodyWireRoundTrip, TagsNeverDowngradeToLegacy) {
    {
        // A body host never admits a legacy joiner.
        BodyPair pair;
        pair.host.EnableBody(BodyIdentity());
        pair.Begin();
        Settle(pair);
        EXPECT_FALSE(pair.host.admission().admitted());
        EXPECT_TRUE(pair.host.admission().failed());
        EXPECT_NE(pair.host.admission().reason().find("body handshake timeout"), std::string::npos)
            << pair.host.admission().reason();
    }
    {
        // A body joiner never trusts a legacy host.
        BodyPair pair;
        pair.join.EnableBody(BodyIdentity());
        pair.Begin();
        Settle(pair);
        EXPECT_FALSE(pair.join.admission().admitted());
        EXPECT_TRUE(pair.join.admission().failed());
        EXPECT_NE(pair.join.admission().reason().find("body handshake timeout"), std::string::npos)
            << pair.join.admission().reason();
    }
}

TEST(BodyWireRoundTrip, TagsLegacyPairIsByteIdentical) {
    BodyPair pair;
    pair.Begin();
    pair.PumpBoth(0, 4);
    EXPECT_TRUE(pair.host.admission().admitted());
    EXPECT_TRUE(pair.join.admission().admitted());
    EXPECT_FALSE(pair.host.admission().body_ready());
    ASSERT_EQ(pair.join_wire.sends.size(), 1u);
    ASSERT_EQ(pair.host_wire.sends.size(), 1u);
    EXPECT_EQ(pair.join_wire.sends[0].bytes, EncodeHello(LegacyIdentity(1)));
    EXPECT_EQ(pair.host_wire.sends[0].bytes, EncodeHello(LegacyIdentity(0)));
    // The 19-byte usercmd still dispatches, and a body tag is still refused.
    UsercmdMsg cmd;
    cmd.tick = 9;
    EXPECT_TRUE(pair.join.SendFrame(EncodeUsercmd(cmd), FrameDelivery::Unreliable));
    EXPECT_FALSE(pair.join.SendFrame(TaggedFrame(ReplMessageType::BodyCommand, 8),
                                     FrameDelivery::Unreliable));
}

// ---------------------------------------------------------------------------
// command envelope, consumption acknowledgement, edge results
// ---------------------------------------------------------------------------

body::BodyKey TestKey() {
    return {body::BodyKind::Avatar, 7, 1};
}

body::BodyState InitialBodyState() {
    body::BodyState state;
    state.key = TestKey();
    state.session_epoch = 1;
    state.control_epoch = 1;
    return state;
}

body::BodyEdge JumpEdge() {
    body::BodyEdge edge;
    edge.verb_namespace = body::verbs::kCore;
    edge.verb = body::verbs::kJump;
    edge.direction = body::EdgeDirection::Down;
    return edge;
}

body::LegalityVerdict AlwaysStart(const body::LegalityQuery&) {
    return body::LegalityVerdict::Start();
}

// A completed body session: admitted transports, a server with a registered body
// client, and a client that has opted in. The packets on the wire stay inspectable.
struct BodyRig {
    BodyPair pair;
    ReplicationServer server;
    ReplicationClient client{1, &pair.join};
    body::IntentCapture capture{TestKey(), 1, 1};

    explicit BodyRig(std::uint8_t lead = 4) {
        pair.EnableBody(BodyIdentity(lead), BodyIdentity(lead));
        pair.Begin();
        pair.PumpBoth(0, 4);
        server.AddClient(1, &pair.host);
        BodyInboxConfig config;
        config.initial = InitialBodyState();
        config.lead_ticks = lead;
        server.AddBodyClient(1, config);
        client.EnableBody();
    }

    // Seals one command for `tick` (with a jump press when asked) and sends it.
    body::BodyIntentV1 Seal(std::uint64_t tick, bool jump) {
        body::PollInput poll;
        if (jump)
            poll.edges.push_back(JumpEdge());
        capture.Capture(poll);
        auto sealed = capture.Seal(tick, 1);
        EXPECT_EQ(sealed.commands.size(), 1u);
        return sealed.commands.front();
    }
    // Packets the client put on the wire since the last call.
    std::deque<Packet> TakeUp() {
        return std::exchange(pair.to_host->packets, {});
    }
    void Deliver(const std::deque<Packet>& packets) {
        for (const auto& packet : packets)
            pair.to_host->packets.push_back(packet);
        server.PumpInbound();
    }
    bool Commit() {
        auto* inbox = server.BodyInbox(1);
        if (inbox == nullptr)
            return false;
        return server.CommitBodyTick(1, inbox->Resolve(AlwaysStart));
    }
    // Delivers whatever the server sent down to the client.
    void PumpClient() {
        client.PumpInbound();
    }
};

// Every packet that carried a press is lost. The server consumes those ticks
// without it, so only a resend can still give the press its one result.
TEST(BodyWireRoundTrip, LostPressStillGetsOneResult) {
    BodyRig rig;
    std::vector<body::EdgeReceipt> results;
    std::uint32_t press = 0;
    for (std::uint64_t tick = 1; tick <= 60; ++tick) {
        const auto command = rig.Seal(tick, tick == 10);
        if (tick == 10)
            press = command.edges.at(0).sequence;
        ASSERT_TRUE(rig.client.SendBodyCommand(command, 0));
        const auto packets = rig.TakeUp();
        if (tick < 10 || tick > 12)
            rig.Deliver(packets);
        ASSERT_TRUE(rig.Commit());
        rig.PumpClient();
        for (const auto& receipt : rig.client.TakeBodyResults())
            results.push_back(receipt);
    }
    ASSERT_NE(press, 0u);
    ASSERT_EQ(results.size(), 1u);
    EXPECT_EQ(results.front().sequence, press);
    // Its buffer window closed long ago: it reports that and never starts late.
    EXPECT_EQ(results.front().status, body::EdgeStatus::Expired);
}

TEST(BodyWireRoundTrip, ResendKeepsFreshCommandsRedundant) {
    body::IntentCapture capture(TestKey(), 1, 1);
    BodyCommandSender sender;
    const auto seal = [&](std::uint64_t tick, bool jump) {
        body::PollInput poll;
        if (jump)
            poll.edges.push_back(JumpEdge());
        capture.Capture(poll);
        return capture.Seal(tick, 1).commands.front();
    };
    const auto lost = seal(1, true);
    ASSERT_TRUE(sender.Push(lost));
    for (std::uint64_t tick = 2; tick <= 40; ++tick)
        ASSERT_TRUE(sender.Push(seal(tick, false)));

    const auto carries = [&](const BodyCommandEnvelope& e) {
        return e.commands.front().tick == lost.tick;
    };
    // Still inside the buffer window: a resend could start the action too late.
    sender.OnConsumed(1);
    EXPECT_FALSE(carries(sender.Build(0)));
    EXPECT_FALSE(carries(sender.Build(0)));

    sender.OnConsumed(30);
    int resent = 0;
    for (int i = 0; i < 4; ++i) {
        const auto e = sender.Build(0);
        ASSERT_FALSE(EncodeBodyCommand(e).empty());
        ASSERT_EQ(e.commands.size(), 3u);
        EXPECT_EQ(e.commands[2].tick, 40u);
        EXPECT_EQ(e.commands[1].tick, 39u);
        resent += carries(e) ? 1 : 0;
    }
    EXPECT_EQ(resent, 2);

    body::EdgeReceipt receipt;
    receipt.sequence = lost.edges.front().sequence;
    receipt.status = body::EdgeStatus::Expired;
    sender.OnResults({receipt});
    EXPECT_FALSE(carries(sender.Build(0)));
    EXPECT_FALSE(carries(sender.Build(0)));
}

TEST(BodyWireRoundTrip, CommitCodec) {
    BodyCommandEnvelope e;
    e.packet_sequence = 9;
    e.last_applied_state_seq = 5;
    body::IntentCapture capture(TestKey(), 1, 1);
    for (std::uint64_t tick = 1; tick <= 3; ++tick) {
        body::PollInput poll;
        poll.edges.push_back(JumpEdge());
        capture.Capture(poll);
        e.commands.push_back(capture.Seal(tick, 1).commands.front());
    }
    e.intended_tick = 3;
    e.outstanding_edges = {1, 2, 3};
    const auto frame = EncodeBodyCommand(e);
    ASSERT_FALSE(frame.empty());
    EXPECT_EQ(frame[0], 0x12);
    EXPECT_LE(frame.size(), 5 + kMaxBodyEnvelopePayloadBytes);
    BodyCommandEnvelope back;
    ASSERT_TRUE(DecodeBodyCommand(frame, back));
    EXPECT_EQ(back, e);
    // Every logical command stays within 256 bytes on the wire.
    for (const auto& command : e.commands) {
        std::vector<std::uint8_t> bytes;
        ASSERT_TRUE(body::EncodeIntent(command, bytes).ok());
        EXPECT_LE(bytes.size(), body::kMaxCommandBytes);
    }
    // Strict decode: truncation, trailing bytes and every flipped length are refused.
    for (std::size_t n = 0; n < frame.size(); ++n) {
        const std::vector<std::uint8_t> cut(frame.begin(), frame.begin() + n);
        EXPECT_FALSE(DecodeBodyCommand(cut, back)) << n;
    }
    auto trailing = frame;
    trailing.push_back(0);
    trailing[1] = static_cast<std::uint8_t>(trailing[1] + 1);
    EXPECT_FALSE(DecodeBodyCommand(trailing, back));
    // Shape: four commands, descending ticks, wrong intended tick, unsorted edges.
    auto four = e;
    four.commands.push_back(e.commands.back());
    four.commands.back().tick = 4;
    four.intended_tick = 4;
    EXPECT_TRUE(EncodeBodyCommand(four).empty());
    auto descending = e;
    std::swap(descending.commands[0], descending.commands[2]);
    EXPECT_TRUE(EncodeBodyCommand(descending).empty());
    auto wrong_intent = e;
    wrong_intent.intended_tick = 2;
    EXPECT_TRUE(EncodeBodyCommand(wrong_intent).empty());
    auto unsorted = e;
    unsorted.outstanding_edges = {3, 2};
    EXPECT_TRUE(EncodeBodyCommand(unsorted).empty());
    auto none = e;
    none.commands.clear();
    EXPECT_TRUE(EncodeBodyCommand(none).empty());
    // A command frame is never a version 1 usercmd.
    UsercmdMsg legacy;
    EXPECT_FALSE(DecodeUsercmd(frame, legacy));

    // Ack and result codecs round trip and refuse anything non-canonical.
    BodyAckMsg ack;
    ack.control_epoch = 1;
    ack.tick = 77;
    const auto ack_frame = EncodeBodyAck(ack);
    ASSERT_EQ(ack_frame.size(), 5 + kBodyAckPayloadBytes);
    BodyAckMsg ack_back;
    ASSERT_TRUE(DecodeBodyAck(ack_frame, ack_back));
    EXPECT_EQ(ack_back, ack);
    for (std::size_t n = 0; n < ack_frame.size(); ++n) {
        const std::vector<std::uint8_t> cut(ack_frame.begin(), ack_frame.begin() + n);
        EXPECT_FALSE(DecodeBodyAck(cut, ack_back)) << n;
    }
    BodyResultMsg result;
    result.message_sequence = 4;
    result.control_epoch = 1;
    body::EdgeReceipt receipt;
    receipt.sequence = 2;
    receipt.status = body::EdgeStatus::Started;
    receipt.tick = 9;
    result.receipts.push_back(receipt);
    const auto result_frame = EncodeBodyResult(result);
    ASSERT_FALSE(result_frame.empty());
    BodyResultMsg result_back;
    ASSERT_TRUE(DecodeBodyResult(result_frame, result_back));
    EXPECT_EQ(result_back, result);
    auto pending = result;
    pending.receipts[0].status = body::EdgeStatus::Pending;
    EXPECT_TRUE(EncodeBodyResult(pending).empty()); // only terminal results travel
    for (std::size_t n = 0; n < result_frame.size(); ++n) {
        const std::vector<std::uint8_t> cut(result_frame.begin(), result_frame.begin() + n);
        EXPECT_FALSE(DecodeBodyResult(cut, result_back)) << n;
    }
}

// Detector: a tap sealed early must survive packets arriving out of order, and the
// consumption acknowledgement moves only when the host commits.
TEST(BodyWireRoundTrip, Commit) {
    BodyRig rig;
    ASSERT_TRUE(rig.pair.host.admission().body_ready());
    ASSERT_NE(rig.server.BodyInbox(1), nullptr);

    // Ticks 1..5; the jump press is sealed into tick 2 only.
    std::vector<std::deque<Packet>> up;
    for (std::uint64_t tick = 1; tick <= 5; ++tick) {
        ASSERT_TRUE(rig.client.SendBodyCommand(rig.Seal(tick, tick == 2)));
        up.push_back(rig.TakeUp());
        ASSERT_EQ(up.back().size(), 1u);
        EXPECT_EQ(up.back().front().delivery, FrameDelivery::Unreliable);
        EXPECT_EQ(up.back().front().bytes[0], 0x12);
    }
    // The packet for tick 5 carries ticks 3..5 and does not repeat tick 2. Deliver it
    // first, then the packet for tick 2 late: a newest-only receiver would drop the tap.
    rig.Deliver(up[4]);
    rig.Deliver(up[1]);
    auto* inbox = rig.server.BodyInbox(1);
    ASSERT_NE(inbox, nullptr);
    EXPECT_EQ(inbox->ledger().buffered_commands(), 5u);

    // Nothing was committed, so nothing was acknowledged and no result exists.
    rig.PumpClient();
    EXPECT_EQ(rig.client.body_consumed_tick(), 0u);
    EXPECT_TRUE(rig.client.TakeBodyResults().empty());
    EXPECT_EQ(inbox->consumed_tick(), 0u);

    // The host looks at a tick and refuses it: still nothing moves.
    auto refused = inbox->Resolve(AlwaysStart);
    refused.tick += 1; // not the next tick, so Commit refuses
    EXPECT_FALSE(rig.server.CommitBodyTick(1, std::move(refused)));
    rig.PumpClient();
    EXPECT_EQ(rig.client.body_consumed_tick(), 0u);
    EXPECT_EQ(inbox->consumed_tick(), 0u);

    // Commit ticks 1..5. The acknowledgement follows each commit; the tap's edge ends
    // with exactly one reliable terminal result.
    for (int i = 0; i < 5; ++i)
        ASSERT_TRUE(rig.Commit());
    EXPECT_EQ(inbox->consumed_tick(), 5u);
    rig.PumpClient();
    EXPECT_EQ(rig.client.body_consumed_tick(), 5u);
    const auto results = rig.client.TakeBodyResults();
    ASSERT_EQ(results.size(), 1u);
    EXPECT_EQ(results[0].sequence, 1u);
    EXPECT_EQ(results[0].status, body::EdgeStatus::Started);
    EXPECT_EQ(results[0].tick, 2u);
    EXPECT_TRUE(rig.client.body_sender().outstanding().empty());
    EXPECT_EQ(rig.client.body_sender().sealed_count(), 0u);
}

TEST(BodyWireRoundTrip, CommitClassesAndOnce) {
    BodyRig rig;
    for (std::uint64_t tick = 1; tick <= 3; ++tick) {
        ASSERT_TRUE(rig.client.SendBodyCommand(rig.Seal(tick, tick == 1)));
        auto packets = rig.TakeUp();
        rig.Deliver(packets);
        rig.Deliver(packets); // a duplicated datagram changes nothing
    }
    for (int i = 0; i < 3; ++i)
        ASSERT_TRUE(rig.Commit());
    // Results travel reliably, acknowledgements unreliably, one result per edge.
    std::size_t result_frames = 0;
    std::size_t ack_frames = 0;
    for (const auto& sent : rig.pair.host_wire.sends) {
        if (sent.bytes.empty())
            continue;
        if (sent.bytes[0] == 0x15) {
            ++result_frames;
            EXPECT_EQ(sent.delivery, FrameDelivery::Reliable);
        } else if (sent.bytes[0] == 0x17) {
            ++ack_frames;
            EXPECT_EQ(sent.delivery, FrameDelivery::Unreliable);
        }
    }
    EXPECT_EQ(result_frames, 1u);
    EXPECT_EQ(ack_frames, 3u);
    // The same commands again, after the commit, cannot produce a second result.
    ASSERT_TRUE(rig.client.SendBodyCommand(rig.Seal(4, false)));
    rig.Deliver(rig.TakeUp());
    ASSERT_TRUE(rig.Commit());
    rig.PumpClient();
    const auto results = rig.client.TakeBodyResults();
    ASSERT_EQ(results.size(), 1u);
    EXPECT_EQ(results[0].status, body::EdgeStatus::Started);
}

// A gap acknowledgement releases the command, never its edge.
TEST(BodyWireRoundTrip, CommitGapDoesNotRetireEdge) {
    BodyRig rig;
    ASSERT_TRUE(rig.client.SendBodyCommand(rig.Seal(1, false)));
    rig.Deliver(rig.TakeUp());
    ASSERT_TRUE(rig.client.SendBodyCommand(rig.Seal(2, true))); // the tap
    const auto delayed = rig.TakeUp();                          // held back by the network
    ASSERT_TRUE(rig.client.SendBodyCommand(rig.Seal(3, false)));
    // Tick 3 still repeats tick 2 (current plus two prior), so drop it as well: only
    // the stalled packet knows the tap.
    (void)rig.TakeUp();
    // The server resolves ticks 1, 2 (a gap) and 3 (a gap) without the tap.
    for (int i = 0; i < 3; ++i)
        ASSERT_TRUE(rig.Commit());
    rig.PumpClient();
    EXPECT_EQ(rig.client.body_consumed_tick(), 3u);
    EXPECT_EQ(rig.client.body_sender().sealed_count(), 0u);
    // The edge is unresolved: the gap acknowledgement did not retire it.
    EXPECT_EQ(rig.client.body_sender().outstanding().count(1), 1u);
    EXPECT_TRUE(rig.client.TakeBodyResults().empty());
    // The late datagram arrives; the edge is still inside its window and resolves once.
    rig.Deliver(delayed);
    ASSERT_TRUE(rig.client.SendBodyCommand(rig.Seal(4, false)));
    rig.Deliver(rig.TakeUp());
    ASSERT_TRUE(rig.Commit());
    rig.PumpClient();
    const auto results = rig.client.TakeBodyResults();
    ASSERT_EQ(results.size(), 1u);
    EXPECT_EQ(results[0].sequence, 1u);
    EXPECT_NE(results[0].status, body::EdgeStatus::Pending);
    EXPECT_TRUE(rig.client.body_sender().outstanding().empty());
}

TEST(BodyWireRoundTrip, CommitDropsWhatIsNotBodyTraffic) {
    BodyRig rig(2);
    auto* inbox = rig.server.BodyInbox(1);
    ASSERT_NE(inbox, nullptr);
    const auto frame = [&](std::uint64_t tick) {
        BodyCommandEnvelope e;
        e.commands.push_back(rig.Seal(tick, false));
        e.intended_tick = tick;
        return EncodeBodyCommand(e);
    };
    // Beyond the negotiated lead: dropped before it reaches the ledger.
    auto far = inbox->OnCommandFrame(frame(1 + 2 + 1));
    EXPECT_EQ(far.too_far, 1u);
    EXPECT_EQ(inbox->ledger().buffered_commands(), 0u);
    auto near = inbox->OnCommandFrame(frame(1 + 2));
    EXPECT_EQ(near.accepted, 1u);
    EXPECT_TRUE(inbox->OnCommandFrame({0x12, 0, 0, 0, 0}).malformed);

    // The wrong delivery class is dropped; so is any frame from a non-body client.
    rig.pair.to_host->packets.push_back({frame(2), FrameDelivery::Reliable});
    rig.server.PumpInbound();
    EXPECT_EQ(inbox->ledger().buffered_commands(), 1u);

    ReplicationServer plain;
    plain.AddClient(1, &rig.pair.host);
    rig.pair.to_host->packets.push_back({frame(2), FrameDelivery::Unreliable});
    plain.PumpInbound();
    EXPECT_EQ(plain.BodyInbox(1), nullptr);
    EXPECT_FALSE(plain.CommitBodyTick(1, body::ResolvedTick{}));
    EXPECT_FALSE(rig.server.AddBodyClient(1, BodyInboxConfig{}));
    EXPECT_FALSE(rig.server.AddBodyClient(9, BodyInboxConfig{}));
}

TEST(BodyWireRoundTrip, CommitResultsApplyInServerOrder) {
    BodyResultReceiver receiver;
    const auto message = [](std::uint32_t sequence, std::uint32_t edge) {
        BodyResultMsg m;
        m.message_sequence = sequence;
        m.control_epoch = 1;
        body::EdgeReceipt r;
        r.sequence = edge;
        r.status = body::EdgeStatus::Started;
        m.receipts.push_back(r);
        return m;
    };
    EXPECT_TRUE(receiver.Receive(message(3, 30)));
    EXPECT_TRUE(receiver.Receive(message(2, 20)));
    EXPECT_TRUE(receiver.Take(1).empty()); // nothing applies before message 1
    EXPECT_TRUE(receiver.Receive(message(1, 10)));
    EXPECT_FALSE(receiver.Receive(message(1, 10))); // a repeat is dropped
    const auto released = receiver.Take(1);
    ASSERT_EQ(released.size(), 3u);
    EXPECT_EQ(released[0].sequence, 10u);
    EXPECT_EQ(released[1].sequence, 20u);
    EXPECT_EQ(released[2].sequence, 30u);
    EXPECT_FALSE(receiver.Receive(message(1000, 5))); // outside the reorder window
}

// ---------------------------------------------------------------------------
// baselines, interest and the two delivery classes
// ---------------------------------------------------------------------------

// Wraps one end of a transport and records every frame with its delivery class.
class TapTransport final : public ILockstepTransport {
public:
    explicit TapTransport(ILockstepTransport& inner)
        : m_inner(inner) {}
    bool SendFrame(const std::vector<std::uint8_t>& frame,
                   FrameDelivery delivery = FrameDelivery::Reliable) override {
        sent.push_back({frame, delivery});
        return m_inner.SendFrame(frame, delivery);
    }
    bool TryReceiveFrame(std::vector<std::uint8_t>& out) override {
        FrameDelivery delivery = FrameDelivery::Reliable;
        return TryReceiveFrameWithDelivery(out, delivery);
    }
    bool TryReceiveFrameWithDelivery(std::vector<std::uint8_t>& out,
                                     FrameDelivery& delivery) override {
        if (!m_inner.TryReceiveFrameWithDelivery(out, delivery))
            return false;
        received.push_back({out, delivery});
        return true;
    }
    [[nodiscard]] bool IsPeerConnected() const override {
        return m_inner.IsPeerConnected();
    }
    void Close() override {
        m_inner.Close();
    }
    std::vector<Packet> sent;
    std::vector<Packet> received;

private:
    ILockstepTransport& m_inner;
};

// A server and a body client connected through the jittering network simulator.
struct SimRig {
    NetworkSim sim;
    TapTransport server_end;
    TapTransport client_end;
    ReplicationServer server;
    ReplicationClient client;

    explicit SimRig(const NetworkConditions& conditions)
        : sim(conditions)
        , server_end(sim.A())
        , client_end(sim.B())
        , client(1, &client_end) {
        server.AddClient(1, &server_end);
        BodyInboxConfig config;
        config.initial = InitialBodyState();
        EXPECT_TRUE(server.AddBodyClient(1, config));
        client.EnableBody();
    }
    void Run(int ticks) {
        for (int i = 0; i < ticks; ++i) {
            sim.Tick();
            server.PumpInbound();
            client.PumpInbound();
        }
    }
};

BodyInterestCandidate
Cand(std::uint64_t key, std::uint64_t parent, std::int32_t x_mm, std::uint8_t tag) {
    BodyInterestCandidate c;
    c.key = key;
    c.parent_key = parent;
    c.px_mm = x_mm;
    c.payload = {tag, static_cast<std::uint8_t>(tag + 1)};
    return c;
}

// Keys 10/11/12 are the controlled group (10 is the root); 20/21 is a nearby tree;
// 30 is far outside the radius.
std::vector<BodyInterestCandidate> World() {
    return {Cand(10, 0, 0, 1),
            Cand(11, 10, 100, 2),
            Cand(12, 11, 200, 3),
            Cand(20, 0, 2000, 4),
            Cand(21, 20, 2100, 5),
            Cand(30, 0, 900000, 6)};
}

// The client's records must be exactly the chosen candidates, under the server's ids.
void ExpectRecordsAre(const SimRig& rig,
                      const std::vector<BodyInterestCandidate>& candidates,
                      const std::vector<std::uint64_t>& keys) {
    const auto* out = rig.server.BodyOut(1);
    ASSERT_NE(out, nullptr);
    const auto& records = rig.client.body_replication().records();
    ASSERT_EQ(records.size(), keys.size());
    for (const auto key : keys) {
        const auto ident = out->ids().Find(key);
        if (!ident.has_value()) {
            FAIL() << "no id for key " << key;
        }
        const auto record = std::find_if(records.begin(), records.end(), [&](const BodyRecord& r) {
            return r.net_id == ident->net_id;
        });
        if (record == records.end()) {
            FAIL() << "client has no record for key " << key;
        }
        const auto cand = std::find_if(
            candidates.begin(), candidates.end(), [&](const auto& c) { return c.key == key; });
        ASSERT_NE(cand, candidates.end());
        EXPECT_EQ(record->generation, ident->generation) << key;
        EXPECT_EQ(record->px_mm, cand->px_mm) << key;
        EXPECT_EQ(record->payload, cand->payload) << key;
        const auto parent = cand->parent_key == 0 ? std::optional<BodyIdTable::Ident>{}
                                                  : out->ids().Find(cand->parent_key);
        EXPECT_EQ(record->parent_net_id, parent.has_value() ? parent->net_id : 0u) << key;
    }
    EXPECT_TRUE(BodyRecordSetValid(records));
}

// Detector: a delta rebuilds the exact full set from the acknowledged baseline, ids and
// parent links hold, and nothing the client holds ever differs from a server set.
TEST(BodyWireRoundTrip, Baselines) {
    SimRig rig({.latency_ticks = 1, .jitter_ticks = 2, .drop_one_in = 0, .seed = 11});
    auto world = World();
    ASSERT_EQ(rig.server.SendBodyControl(1, BodyControlKind::Setup, 10, {9, 9}),
              ReplicationServer::BodySend::Sent);
    rig.Run(8);
    const auto controls = rig.client.TakeBodyControls();
    ASSERT_EQ(controls.size(), 1u);
    EXPECT_EQ(controls[0].kind, BodyControlKind::Setup);
    const auto* out = rig.server.BodyOut(1);
    ASSERT_NE(out, nullptr);
    EXPECT_EQ(controls[0].net_id, IdentOf(out->ids(), 10).net_id);
    EXPECT_EQ(controls[0].payload, (std::vector<std::uint8_t>{9, 9}));

    // First snapshot: a full set. The far body is outside the radius, its tree is not.
    const auto first = rig.server.BroadcastBodySnapshots(1, world, 5000);
    EXPECT_EQ(first.sent, 1u);
    rig.Run(8);
    EXPECT_EQ(out->fulls_sent(), 1u);
    EXPECT_EQ(out->deltas_sent(), 0u);
    EXPECT_EQ(out->acked_snapshot_seq(), 1u);
    ExpectRecordsAre(rig, world, {10, 11, 12, 20, 21});
    const auto full_bytes = rig.server_end.sent.back().bytes.size();

    // One remainder changes: the next set is a delta against the ACKNOWLEDGED one and
    // rebuilds exactly, with no replacement request.
    world[4].px_mm += 40;
    EXPECT_EQ(rig.server.BroadcastBodySnapshots(2, world, 5000).sent, 1u);
    rig.Run(8);
    EXPECT_EQ(out->deltas_sent(), 1u);
    EXPECT_LT(rig.server_end.sent.back().bytes.size(), full_bytes);
    EXPECT_EQ(rig.server_end.sent.back().delivery, FrameDelivery::Unreliable);
    EXPECT_EQ(rig.client.body_replication().replacements_requested(), 0u);
    EXPECT_EQ(rig.client.body_replication().snapshot_seq(), 2u);
    EXPECT_EQ(out->acked_snapshot_seq(), 2u);
    ExpectRecordsAre(rig, world, {10, 11, 12, 20, 21});

    // The nearby tree leaves and a body enters: it takes a freed id under a new
    // generation, which a delta must not paper over (it forces a full set).
    const auto id20 = IdentOf(out->ids(), 20);
    const auto id21 = IdentOf(out->ids(), 21);
    world[3].px_mm = 800000; // 20 and 21 leave
    world[4].px_mm = 800100;
    world[5].px_mm = 2000; // 30 arrives
    const auto fulls_before = out->fulls_sent();
    EXPECT_EQ(rig.server.BroadcastBodySnapshots(3, world, 5000).sent, 1u);
    rig.Run(8);
    EXPECT_EQ(rig.client.body_replication().replacements_requested(), 0u);
    ExpectRecordsAre(rig, world, {10, 11, 12, 30});
    const auto new_ident = IdentOf(out->ids(), 30);
    EXPECT_EQ(new_ident.net_id, std::min(id20.net_id, id21.net_id));
    EXPECT_EQ(new_ident.generation, 2u);
    EXPECT_EQ(out->fulls_sent(), fulls_before + 1);
}

TEST(BodyWireRoundTrip, BaselinesIdsAreNeverReusedUnderTheSameGeneration) {
    BodyIdTable ids;
    const auto a = ids.Acquire(100);
    const auto b = ids.Acquire(200);
    EXPECT_NE(a.net_id, b.net_id);
    EXPECT_EQ(ids.Acquire(100).net_id, a.net_id); // stable while live
    ids.Release(100);
    const auto c = ids.Acquire(300);
    EXPECT_EQ(c.net_id, a.net_id);         // the slot is recycled
    EXPECT_GT(c.generation, a.generation); // but never under the old generation
    ids.Release(300);
    EXPECT_GT(ids.Acquire(400).generation, c.generation);
    // A delta never crosses a generation change.
    BodySnapshotMsg base;
    base.snapshot_seq = 1;
    BodyRecord r;
    r.net_id = a.net_id;
    r.generation = a.generation;
    base.records = {r};
    auto next = base;
    next.snapshot_seq = 2;
    next.records[0].generation = c.generation;
    EXPECT_FALSE(MakeBodySnapshotDelta(base, next).has_value());
}

TEST(BodyWireRoundTrip, BaselinesInterestKeepsTheControlledGroupWhole) {
    auto world = World();
    BodyInterestRequest request;
    request.controlled_key = 12; // any member of the linked tree selects the whole tree
    request.radius_mm = 5000;
    const auto chosen = SelectBodyInterest(world, request);
    if (!chosen.has_value()) {
        FAIL() << "interest refused";
    }
    std::vector<std::uint64_t> keys;
    for (const auto i : *chosen)
        keys.push_back(world[i].key);
    EXPECT_EQ(keys, (std::vector<std::uint64_t>{10, 11, 12, 20, 21}));

    // A nearby child comes with its parent even when only the child is in range.
    world[3].px_mm = 900000;
    world[4].px_mm = 3000;
    const auto with_parent = SelectBodyInterest(world, request);
    if (!with_parent.has_value()) {
        FAIL() << "interest refused";
    }
    keys.clear();
    for (const auto i : *with_parent)
        keys.push_back(world[i].key);
    EXPECT_EQ(keys, (std::vector<std::uint64_t>{10, 11, 12, 20, 21}));

    // A controlled group larger than a page is refused, never truncated.
    std::vector<BodyInterestCandidate> big;
    big.push_back(Cand(1, 0, 0, 1));
    for (std::uint64_t k = 2; k <= kMaxBodyPageRecords + 1; ++k)
        big.push_back(Cand(k, k - 1, 0, 1));
    request.controlled_key = 1;
    EXPECT_FALSE(SelectBodyInterest(big, request).has_value());
    big.pop_back(); // exactly one page is fine
    EXPECT_TRUE(SelectBodyInterest(big, request).has_value());
    // Inconsistent candidates: duplicate key, missing parent, a cycle.
    auto dup = World();
    dup.push_back(dup.front());
    request.controlled_key = 10;
    EXPECT_FALSE(SelectBodyInterest(dup, request).has_value());
    auto orphan = World();
    orphan[1].parent_key = 99;
    EXPECT_FALSE(SelectBodyInterest(orphan, request).has_value());
    auto cycle = World();
    cycle[0].parent_key = 12;
    EXPECT_FALSE(SelectBodyInterest(cycle, request).has_value());
    // The server refuses (counts, sends nothing) when the controlled group is too big.
    SimRig rig({});
    ASSERT_EQ(rig.server.SendBodyControl(1, BodyControlKind::Setup, 1, {}),
              ReplicationServer::BodySend::Sent);
    big.push_back(Cand(kMaxBodyPageRecords + 1, kMaxBodyPageRecords, 0, 1));
    const auto before = rig.server_end.sent.size();
    const auto stats = rig.server.BroadcastBodySnapshots(1, big, 1000);
    EXPECT_EQ(stats.refused, 1u);
    EXPECT_EQ(stats.sent, 0u);
    EXPECT_EQ(rig.server_end.sent.size(), before);
}

TEST(BodyWireRoundTrip, BaselinesNeverApplyPartially) {
    BodyReplicationOut out;
    BodyReplicationIn in;
    out.BeginControl(1);
    in.BeginControl(1);
    auto world = World();
    std::vector<BodyInterestCandidate> picked = world;
    BodyInterestRequest request;
    request.controlled_key = 10;
    request.radius_mm = 5000;
    const auto selected = SelectBodyInterest(picked, request);
    if (!selected.has_value()) {
        FAIL() << "the interest set was refused";
    }
    const auto& chosen = *selected;
    const auto first = BuildBodyRecords(out.ids(), picked, chosen);
    BodySnapshotMsg msg;
    ASSERT_TRUE(DecodeBodySnapshot(out.MakeSnapshot(first, 1), msg));
    const auto ack1 = in.OnSnapshot(msg);
    if (!ack1.has_value()) {
        FAIL() << "first snapshot not acknowledged";
    }
    BodyAckMsg ack;
    ASSERT_TRUE(DecodeBodyAck(*ack1, ack));
    out.OnAck(ack);
    const auto held = in.records();

    // A delta whose parent is missing from the result is refused whole.
    picked[4].px_mm += 5;
    const auto second = BuildBodyRecords(out.ids(), picked, chosen);
    BodySnapshotMsg delta;
    ASSERT_TRUE(DecodeBodySnapshot(out.MakeSnapshot(second, 2), delta));
    ASSERT_NE(delta.delta_from_seq, 0u);
    const auto ack_seq = [](const std::optional<std::vector<std::uint8_t>>& frame) {
        BodyAckMsg decoded;
        decoded.seq = 0xFFFFFFFFu;
        if (frame.has_value() && DecodeBodyAck(*frame, decoded))
            return decoded.seq;
        return 0xFFFFFFFFu; // no acknowledgement at all
    };
    auto no_parent = delta;
    no_parent.removed.push_back(IdentOf(out.ids(), 20).net_id); // 21 would be orphaned
    EXPECT_EQ(ack_seq(in.OnSnapshot(no_parent)), 0u);
    EXPECT_EQ(in.records(), held);
    EXPECT_EQ(in.replacements_requested(), 1u);

    // A changed remainder, a wrong baseline and a wrong interest each ask for a
    // replacement and leave the held set untouched.
    auto tampered = delta;
    ASSERT_FALSE(tampered.records.empty());
    tampered.records[0].px_mm += 1;
    const auto request_ack = in.OnSnapshot(tampered);
    if (!request_ack.has_value()) {
        FAIL() << "a rejected delta must request a replacement";
    }
    ASSERT_TRUE(DecodeBodyAck(*request_ack, ack));
    EXPECT_EQ(ack.kind, BodyAckKind::Snapshot);
    EXPECT_EQ(ack.seq, 0u);
    EXPECT_EQ(in.records(), held);
    auto wrong_base = delta;
    wrong_base.delta_from_seq = 77;
    EXPECT_TRUE(in.OnSnapshot(wrong_base).has_value());
    EXPECT_EQ(in.records(), held);
    EXPECT_EQ(in.snapshot_seq(), 1u);

    // The replacement request makes the server's next set a full one.
    out.OnAck(ack);
    ASSERT_TRUE(DecodeBodySnapshot(out.MakeSnapshot(second, 3), delta));
    EXPECT_EQ(delta.delta_from_seq, 0u);
    EXPECT_TRUE(in.OnSnapshot(delta).has_value());
    EXPECT_EQ(in.records(), second);

    // A delta needs a real baseline sequence.
    EXPECT_FALSE(TryApplyBodySnapshotDelta(second, 1, BodySnapshotMsg{}).has_value());
}

TEST(BodyWireRoundTrip, BaselinesOwnerState) {
    SimRig rig({.latency_ticks = 0, .jitter_ticks = 1, .drop_one_in = 0, .seed = 5});
    ASSERT_EQ(rig.server.SendBodyState(1, {1, 2, 3}, 1), ReplicationServer::BodySend::NoControl);
    ASSERT_EQ(rig.server.SendBodyControl(1, BodyControlKind::Setup, 10, {}),
              ReplicationServer::BodySend::Sent);
    rig.Run(6);
    std::vector<std::uint8_t> state(900, 0);
    for (std::size_t i = 0; i < state.size(); ++i)
        state[i] = static_cast<std::uint8_t>(i * 7);
    ASSERT_EQ(rig.server.SendBodyState(1, state, 1), ReplicationServer::BodySend::Sent);
    rig.Run(6);
    const auto* out = rig.server.BodyOut(1);
    ASSERT_NE(out, nullptr);
    EXPECT_EQ(rig.client.body_replication().state_bytes(), state);
    EXPECT_EQ(out->acked_state_seq(), 1u);
    EXPECT_EQ(rig.server_end.sent.back().delivery, FrameDelivery::Unreliable);
    const auto full_size = rig.server_end.sent.back().bytes.size();
    // Two scattered byte changes: a small delta, rebuilt exactly.
    state[10] ^= 0xFF;
    state[700] ^= 0x0F;
    ASSERT_EQ(rig.server.SendBodyState(1, state, 2), ReplicationServer::BodySend::Sent);
    rig.Run(6);
    EXPECT_EQ(out->deltas_sent(), 1u);
    EXPECT_LT(rig.server_end.sent.back().bytes.size(), full_size / 4);
    EXPECT_EQ(rig.client.body_replication().state_bytes(), state);
    EXPECT_EQ(rig.client.body_replication().replacements_requested(), 0u);
    // The owner-state limit is enforced and refused, never truncated.
    std::vector<std::uint8_t> huge(kMaxBodyOwnerStateBytes + 1, 1);
    EXPECT_EQ(rig.server.SendBodyState(1, huge, 3), ReplicationServer::BodySend::Refused);
    std::vector<std::uint8_t> limit(kMaxBodyOwnerStateBytes, 2);
    EXPECT_EQ(rig.server.SendBodyState(1, limit, 3), ReplicationServer::BodySend::Sent);
    rig.Run(6);
    EXPECT_EQ(rig.client.body_replication().state_bytes(), limit);
    // A state delta against a baseline the client does not hold is refused whole.
    BodyStateMsg base_msg;
    ASSERT_TRUE(DecodeBodyState(rig.server_end.sent.back().bytes, base_msg));
    BodyReplicationIn lone;
    lone.BeginControl(base_msg.control_epoch);
    auto lost_base = base_msg;
    lost_base.state_seq = 9;
    lost_base.delta_from_seq = 8;
    EXPECT_TRUE(lone.OnState(lost_base).has_value());
    EXPECT_TRUE(lone.state_bytes().empty());
    EXPECT_EQ(lone.replacements_requested(), 1u);
}

// Unreliable state and snapshots lost, delayed or reordered by the simulator never leave
// the client on a set the server did not send, and it converges once traffic gets through.
TEST(BodyWireRoundTrip, BaselinesTransport) {
    SimRig rig({.latency_ticks = 2, .jitter_ticks = 4, .drop_one_in = 3, .seed = 29});
    ASSERT_EQ(rig.server.SendBodyControl(1, BodyControlKind::Setup, 10, {}),
              ReplicationServer::BodySend::Sent);
    rig.Run(12);
    ASSERT_EQ(rig.client.TakeBodyControls().size(), 1u);

    // A mirror of the server's id assignment gives the hash of each set it sent.
    BodyIdTable mirror;
    (void)mirror.Acquire(10);
    std::map<std::uint32_t, std::uint64_t> sent_hash;
    auto world = World();
    BodyInterestRequest request;
    request.controlled_key = 10;
    request.radius_mm = 5000;
    std::uint32_t seq = 0;
    const auto broadcast = [&](std::uint64_t tick) {
        const auto stats = rig.server.BroadcastBodySnapshots(tick, world, request.radius_mm);
        ASSERT_EQ(stats.sent, 1u);
        const auto chosen = SelectBodyInterest(world, request);
        if (!chosen.has_value()) {
            FAIL() << "interest refused";
        }
        sent_hash[++seq] = BodyRecordSetHash(BuildBodyRecords(mirror, world, *chosen));
    };
    for (int step = 0; step < 60; ++step) {
        world[4].px_mm += 3 * (step % 5);
        broadcast(static_cast<std::uint64_t>(step));
        rig.Run(1);
        const auto& in = rig.client.body_replication();
        if (in.snapshot_seq() != 0) {
            ASSERT_TRUE(sent_hash.contains(in.snapshot_seq()));
            EXPECT_EQ(BodyRecordSetHash(in.records()), sent_hash[in.snapshot_seq()]) << step;
            EXPECT_GE(in.records().size(), 3u); // the controlled group is never partial
        }
    }
    // Traffic stops changing; keep sending until one gets through.
    for (int extra = 0; extra < 40 && rig.client.body_replication().snapshot_seq() != seq;
         ++extra) {
        broadcast(100 + static_cast<std::uint64_t>(extra));
        rig.Run(6);
    }
    EXPECT_EQ(rig.client.body_replication().snapshot_seq(), seq);
    ExpectRecordsAre(rig, world, {10, 11, 12, 20, 21});
    const auto* out = rig.server.BodyOut(1);
    ASSERT_NE(out, nullptr);
    EXPECT_GT(out->deltas_sent(), 0u);
    // Classes: snapshots, state and acknowledgements ride the unreliable class.
    for (const auto& packet : rig.server_end.sent) {
        ReplMessageType type{};
        ASSERT_TRUE(PeekReplMessageType(packet.bytes, type));
        EXPECT_EQ(packet.delivery, ClassFor(type)) << static_cast<int>(type);
    }
    for (const auto& packet : rig.client_end.sent) {
        ReplMessageType type{};
        ASSERT_TRUE(PeekReplMessageType(packet.bytes, type));
        EXPECT_EQ(packet.delivery, ClassFor(type)) << static_cast<int>(type);
    }
}

// Reliable setup, effects and edge results come out in the order the server produced
// them although the simulator jitters the reliable class too.
TEST(BodyWireRoundTrip, BaselinesReliableOrder) {
    SimRig rig({.latency_ticks = 2, .jitter_ticks = 6, .drop_one_in = 0, .seed = 3});
    ASSERT_EQ(rig.server.SendBodyControl(1, BodyControlKind::Setup, 10, {}),
              ReplicationServer::BodySend::Sent);
    // Three jump edges sealed into ticks 1..3 reach the host, which commits them one at
    // a time; setup, results and effects interleave in one reliable sequence.
    body::IntentCapture capture(TestKey(), 1, 1);
    for (std::uint64_t tick = 1; tick <= 3; ++tick) {
        body::PollInput poll;
        poll.edges.push_back(JumpEdge());
        capture.Capture(poll);
        ASSERT_TRUE(rig.client.SendBodyCommand(capture.Seal(tick, 1).commands.front()));
    }
    rig.Run(14);
    auto* inbox = rig.server.BodyInbox(1);
    ASSERT_NE(inbox, nullptr);
    for (std::uint8_t tick = 1; tick <= 3; ++tick) {
        ASSERT_TRUE(rig.server.CommitBodyTick(1, inbox->Resolve(AlwaysStart)));
        ASSERT_EQ(rig.server.SendBodyControl(1, BodyControlKind::Effect, 10, {tick}),
                  ReplicationServer::BodySend::Sent);
    }
    std::vector<body::EdgeReceipt> receipts;
    std::vector<BodyControlMsg> controls;
    for (int step = 0; step < 30; ++step) {
        rig.Run(1);
        for (auto& c : rig.client.TakeBodyControls())
            controls.push_back(std::move(c));
        for (const auto& r : rig.client.TakeBodyResults())
            receipts.push_back(r);
    }
    ASSERT_EQ(controls.size(), 4u);
    EXPECT_EQ(controls[0].kind, BodyControlKind::Setup);
    for (std::size_t i = 1; i < controls.size(); ++i) {
        EXPECT_EQ(controls[i].kind, BodyControlKind::Effect);
        EXPECT_EQ(controls[i].payload, (std::vector<std::uint8_t>{static_cast<std::uint8_t>(i)}));
        EXPECT_GT(controls[i].message_sequence, controls[i - 1].message_sequence);
    }
    ASSERT_EQ(receipts.size(), 3u); // one terminal result per edge, exactly once
    for (std::size_t i = 1; i < receipts.size(); ++i)
        EXPECT_GT(receipts[i].sequence, receipts[i - 1].sequence);
    // The simulator really reordered the reliable class on arrival, so the order above
    // is the receiver's doing and not luck.
    std::uint32_t newest = 0;
    std::size_t inversions = 0;
    for (const auto& packet : rig.client_end.received) {
        std::uint32_t sequence = 0;
        BodyControlMsg control;
        BodyResultMsg result;
        if (DecodeBodyControl(packet.bytes, control))
            sequence = control.message_sequence;
        else if (DecodeBodyResult(packet.bytes, result))
            sequence = result.message_sequence;
        else
            continue;
        EXPECT_EQ(packet.delivery, FrameDelivery::Reliable);
        if (sequence < newest)
            ++inversions;
        newest = std::max(newest, sequence);
    }
    EXPECT_GT(inversions, 0u);
}

TEST(BodyWireRoundTrip, BaselinesControlChangeStartsClean) {
    SimRig rig({.latency_ticks = 0, .jitter_ticks = 0, .drop_one_in = 0, .seed = 1});
    auto world = World();
    ASSERT_EQ(rig.server.SendBodyControl(1, BodyControlKind::Effect, 10, {1}),
              ReplicationServer::BodySend::NoControl);
    ASSERT_EQ(rig.server.SendBodyControl(1, BodyControlKind::Setup, 10, {}),
              ReplicationServer::BodySend::Sent);
    rig.Run(3);
    (void)rig.server.BroadcastBodySnapshots(1, world, 5000);
    rig.Run(3);
    const auto* out = rig.server.BodyOut(1);
    ASSERT_NE(out, nullptr);
    const auto epoch_before = out->interest_epoch();
    EXPECT_EQ(out->acked_snapshot_seq(), 1u);
    // A new control: baselines drop, the next set is full under a new interest epoch.
    ASSERT_EQ(rig.server.SendBodyControl(1, BodyControlKind::Setup, 20, {}),
              ReplicationServer::BodySend::Sent);
    EXPECT_GT(out->interest_epoch(), epoch_before);
    EXPECT_EQ(out->acked_snapshot_seq(), 0u);
    const auto fulls = out->fulls_sent();
    (void)rig.server.BroadcastBodySnapshots(2, world, 5000);
    EXPECT_EQ(out->fulls_sent(), fulls + 1);
    rig.Run(3);
    EXPECT_EQ(rig.client.body_replication().replacements_requested(), 0u);
    EXPECT_EQ(rig.client.TakeBodyControls().size(), 2u);
}

} // namespace
