#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "core/EngineVersion.h"
#include "luminumbra_common/mods/ModDependencySolver.h"
#include "luminumbra_common/net/LockstepSession.h"
#include "luminumbra_common/net/ProtocolNegotiation.h"
#include "luminumbra_common/net/ReplicationAdmission.h"
#include "luminumbra_common/net/ReplicationProtocol.h"

namespace {
using namespace Luminumbra::Net;
using Bytes = std::vector<std::uint8_t>;

constexpr const char* kMinorRefusal = "Engine version mismatch (local 1.0.0, peer 1.1.0). "
                                      "Matching major and minor versions required.";

// The bytes a released 1.0.258 build sends. Changing them needs a new lockstep version,
// which 1.x builds do not allow.
const Bytes kGoldenHello{
    0x01, 109,  0,    0,    0,                      // Hello tag and payload length
    'L',  'S',  'T',  'P',  '1',                    // magic
    5,    0,                                        // lockstep version
    42,   0,    0,    0,    0,    0,    0,    0,    // seed
    30,   0,    1,    0,    0,    0,                // tick rate and client id
    1,    0,    0,    0,    'p',                    // preset
    1,    0,    0,    0,    'i',                    // system_config_identity
    4,    0,    0,    0,    'a',  'b',  'c',  'd',  // preset_content_hash
    3,    0,    0,    0,    3,    0,    0,    0,    // horizon start and minimum
    10,   0,    0,    0,                            // horizon maximum
    30,   0,    0,    0,    0,    0,    0,    0,    // hash cadence
    0,    0,    0,    4,    0,    0,    0,    0,    // frame limit (64 MiB)
    0,    0,    0,    0,    0,    0,    0,    0,    // retained bytes
    0,    0,    0,    0,    0,    0,    0,    0,    // retained messages
    1,    0,    0,    0,    0x02, 0x01,             // engine 1.0.258
    1,    0,                                        // replication version
    0xef, 0xcd, 0xab, 0x89, 0x67, 0x45, 0x23, 0x01, // ordered mod set
    0,    0,    0,    0,    0,    0,    0,    0,    // rock kit, none installed
    0,    0,                                        // package count
};

// A genuine version 4 frame: the same fields, ending before the last 26 bytes.
Bytes VersionFourHello() {
    Bytes bytes(kGoldenHello.begin(), kGoldenHello.end() - 26);
    bytes[1] = 83;
    bytes[10] = 4;
    return bytes;
}

TEST(ProtocolV1Negotiation, GoldenHello) {
    HelloMsg expected;
    expected.seed = 42;
    expected.client_id = 1;
    expected.preset = "p";
    expected.system_config_identity = "i";
    expected.preset_content_hash = "abcd";
    expected.protocol = {1, 0, 258, 1, 0x0123456789abcdefULL};
    EXPECT_EQ(EncodeHello(expected), kGoldenHello);
    HelloMsg decoded;
    ASSERT_TRUE(DecodeHello(kGoldenHello, decoded));
    EXPECT_EQ(decoded.protocol, expected.protocol);
    EXPECT_EQ(EncodeHello(decoded), kGoldenHello);
    EXPECT_TRUE(UnsupportedHelloVersion(kGoldenHello).empty());
}

TEST(ProtocolV1Negotiation, GoldenReplicationFrames) {
    const Bytes command{
        0x01, 19,   0,    0,    0,                      // Usercmd tag and length
        0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01, // tick
        7,    0,    0,    0,                            // player
        0xff, 0x7f, 0x01, 0x80, 0xfe, 0xff, 3,          // move x, move z, yaw, actions
    };
    const UsercmdMsg usercmd{0x0102030405060708ULL, 7, 32767, -32767, -2, 3};
    EXPECT_EQ(EncodeUsercmd(usercmd), command);
    UsercmdMsg decoded_command;
    ASSERT_TRUE(DecodeUsercmd(command, decoded_command));
    EXPECT_EQ(decoded_command, usercmd);

    const Bytes set{
        0x02, 59,   0,    0,    0,             // Snapshot tag and length
        5,    0,    0,    0,    0,    0, 0, 0, // server tick
        6,    0,    0,    0,    4,    0, 0, 0, // sequence and baseline
        3,    0,    0,    0,    0,    0, 0, 0, // acknowledged command
        1,    0,    0,    0,                   // entity count
        9,    0,    0,    0,                   // entity id
        1,    0,    0,    0,                   // x
        0xff, 0xff, 0xff, 0xff,                // y
        2,    0,    0,    0,                   // z
        3,    0,    1,    0x02, 0x01, 4, 5,    // yaw, flags, type, animation
        1,    0,    0,    0,    8,    0, 0, 0, // removed ids
    };
    SnapshotMsg snapshot;
    snapshot.server_tick = 5;
    snapshot.snapshot_seq = 6;
    snapshot.delta_from_seq = 4;
    snapshot.acked_usercmd_tick = 3;
    snapshot.entities = {{9, 1, -1, 2, 3, 1, 0x0102, 4, 5}};
    snapshot.removed_ids = {8};
    EXPECT_EQ(EncodeSnapshot(snapshot), set);
    SnapshotMsg decoded_set;
    ASSERT_TRUE(DecodeSnapshot(set, decoded_set));
    EXPECT_EQ(EncodeSnapshot(decoded_set), set);

    const Bytes ack{
        0x03,
        12,
        0,
        0,
        0, // Ack tag and length
        0x78,
        0x56,
        0x34,
        0x12, // snapshot sequence
        0x08,
        0x07,
        0x06,
        0x05,
        0x04,
        0x03,
        0x02,
        0x01, // command tick
    };
    EXPECT_EQ(EncodeAck({0x12345678, 0x0102030405060708ULL}), ack);
    AckMsg decoded_ack;
    ASSERT_TRUE(DecodeAck(ack, decoded_ack));
    EXPECT_EQ(EncodeAck(decoded_ack), ack);
}

LockstepConfig SessionConfig() {
    LockstepConfig config;
    config.system_config_identity = "config";
    config.preset_content_hash = "abcd";
    config.protocol = {1, 0, 0, 1, 0x0123456789abcdefULL};
    return config;
}

// Runs both halves of a real loopback handshake and returns each side's refusal text.
std::pair<std::string, std::string> LoopbackHandshake(const SessionProtocol& host_protocol,
                                                      const SessionProtocol& joiner_protocol) {
    auto [host_wire, joiner_wire] = MakeLoopbackPair();
    auto config = SessionConfig();
    config.local_client_id = 0;
    config.peer_client_id = 1;
    config.protocol = host_protocol;
    LockstepHooks hooks;
    hooks.collect_local_input = [](std::uint64_t, void*) {
        return Bytes{};
    };
    hooks.apply_and_step = [](std::uint64_t, const Bytes&, void*) {
        return true;
    };
    LockstepSession host(config, host_wire.get(), hooks);
    config.local_client_id = 1;
    config.peer_client_id = 0;
    config.protocol = joiner_protocol;
    // Queue the joiner's Hello first, as single-process drivers do.
    EXPECT_TRUE(joiner_wire->SendFrame(EncodeHello(MakeLockstepHello(config))));
    const bool host_ok = host.Handshake();
    EXPECT_EQ(host_ok, host.Status().handshake_error.empty());
    Bytes frame;
    HelloMsg from_host;
    EXPECT_TRUE(joiner_wire->TryReceiveFrame(frame) && DecodeHello(frame, from_host));
    const auto joiner = NegotiateSessionProtocol(joiner_protocol, from_host.protocol);
    EXPECT_EQ(host_ok, joiner.accepted);
    return {host.Status().handshake_error, joiner.reason};
}

TEST(ProtocolV1Negotiation, FreezeIsOffBeforeOneAndOnFromOne) {
    EXPECT_EQ(CurrentSessionProtocol().frozen(),
              !luminumbra::core::kEngineVersionNumeric.starts_with("0."));
    const SessionProtocol before{0, 3, 3, 1, 7};
    const SessionProtocol next{0, 4, 0, 1, 7};
    EXPECT_FALSE(before.frozen());
    EXPECT_TRUE(NegotiateSessionProtocol(before, next).accepted);

    const SessionProtocol stable{1, 0, 0, 1, 7};
    const SessionProtocol minor{1, 1, 0, 1, 7};
    EXPECT_TRUE(stable.frozen());
    EXPECT_EQ(NegotiateSessionProtocol(stable, minor).reason, kMinorRefusal);
    // A frozen peer refuses a 0.x one, and both sides reach that answer.
    EXPECT_FALSE(NegotiateSessionProtocol(before, stable).accepted);
    EXPECT_FALSE(NegotiateSessionProtocol(stable, before).accepted);
}

TEST(ProtocolV1Negotiation, FreezeOffStillRequiresReplicationVersionAndMods) {
    const SessionProtocol local{0, 3, 3, 1, 7};
    auto peer = local;
    peer.replication_protocol_version = 2;
    EXPECT_EQ(NegotiateSessionProtocol(local, peer).reason,
              "Unsupported replication protocol (local 1, peer 2).");
    peer = local;
    peer.mod_set_identity = 8;
    EXPECT_EQ(NegotiateSessionProtocol(local, peer).reason, "Mod-set identity mismatch.");
}

TEST(ProtocolV1Negotiation, RockKitsMustMatchAndNoKitStaysCompatible) {
    const SessionProtocol without{0, 3, 3, 1, 7};
    auto with = without;
    with.rock_kit = 0x1234;
    auto other = without;
    other.rock_kit = 0x1235;
    EXPECT_TRUE(NegotiateSessionProtocol(without, without).accepted);
    EXPECT_TRUE(NegotiateSessionProtocol(with, with).accepted);
    for (const auto& [local, peer] : {std::pair{with, without}, {without, with}, {with, other}}) {
        const auto result = NegotiateSessionProtocol(local, peer);
        EXPECT_FALSE(result.accepted);
        EXPECT_NE(result.reason.find("Rock content pack mismatch"), std::string::npos);
    }
    // Both ends of a real handshake refuse with the same clear message.
    const auto [host, join] = LoopbackHandshake(with, without);
    EXPECT_NE(host.find("Rock content pack mismatch"), std::string::npos);
    EXPECT_NE(join.find("Rock content pack mismatch"), std::string::npos);
}

TEST(ProtocolV1Negotiation, PackagesMustMatchAndTheRefusalNamesOne) {
    const SessionProtocol without{0, 3, 3, 1, 7};
    auto with = without;
    with.packages = {{"test.fire", 1}, {"test.water", 2}};
    auto other = with;
    other.packages[1].digest = 3;
    auto swapped = with;
    std::swap(swapped.packages[0], swapped.packages[1]);
    EXPECT_TRUE(NegotiateSessionProtocol(with, with).accepted);
    const std::string end = " Host and players need the same packages.";
    const auto refusal = [](const SessionProtocol& local, const SessionProtocol& peer) {
        const auto result = NegotiateSessionProtocol(local, peer);
        EXPECT_FALSE(result.accepted);
        return result.reason;
    };
    EXPECT_EQ(refusal(with, without),
              "Package mismatch. This side has package 'test.fire', the other side does not." +
                  end);
    EXPECT_EQ(refusal(without, with),
              "Package mismatch. The other side has package 'test.fire', this side does not." +
                  end);
    EXPECT_EQ(refusal(with, other),
              "Package mismatch. Package 'test.water' is different on the two sides." + end);
    EXPECT_NE(refusal(with, swapped).find("loads in another order"), std::string::npos);
    // Other mods too: the refusal still names the package.
    other.mod_set_identity = 8;
    EXPECT_NE(refusal(with, other).find("'test.water'"), std::string::npos);

    const std::pair<std::string, std::string> accepted;
    EXPECT_EQ(LoopbackHandshake(with, with), accepted);
    const auto [host, join] = LoopbackHandshake(with, other);
    EXPECT_NE(host.find("'test.water'"), std::string::npos);
    EXPECT_NE(join.find("'test.water'"), std::string::npos);
}

TEST(ProtocolV1Negotiation, LoopbackAcceptsPatchAndRefusesMinorOrMajor) {
    const SessionProtocol local{1, 0, 0, 1, 7};
    const std::pair<std::string, std::string> accepted;
    EXPECT_EQ(LoopbackHandshake(local, local), accepted);
    EXPECT_EQ(LoopbackHandshake(local, {1, 0, 3, 1, 7}), accepted);
    EXPECT_EQ(LoopbackHandshake({1, 0, 3, 1, 7}, local), accepted);
    EXPECT_EQ(LoopbackHandshake({0, 3, 3, 1, 7}, {0, 4, 0, 1, 7}), accepted);
    const auto minor = LoopbackHandshake(local, {1, 1, 0, 1, 7});
    EXPECT_EQ(minor.first, kMinorRefusal);
    EXPECT_EQ(minor.second,
              "Engine version mismatch (local 1.1.0, peer 1.0.0). "
              "Matching major and minor versions required.");
    EXPECT_EQ(LoopbackHandshake(local, {2, 0, 0, 1, 7}).first,
              "Engine version mismatch (local 1.0.0, peer 2.0.0). "
              "Matching major and minor versions required.");
}

TEST(ProtocolV1Negotiation, VersionFourHelloIsRefusedByVersionOnEveryPath) {
    const std::string refusal = "Unsupported lockstep protocol (local 5, peer 4). "
                                "Both sides need the same game version.";
    const auto old = VersionFourHello();
    EXPECT_EQ(UnsupportedHelloVersion(old), refusal);
    // The version alone decides: nothing after it is read.
    Bytes only_version(old.begin(), old.begin() + 12);
    only_version[1] = 7;
    EXPECT_EQ(UnsupportedHelloVersion(only_version), refusal);
    HelloMsg decoded;
    EXPECT_FALSE(DecodeHello(old, decoded));

    auto [host_wire, peer_wire] = MakeLoopbackPair();
    ASSERT_TRUE(peer_wire->SendFrame(old));
    LockstepSession session(SessionConfig(), host_wire.get(), {});
    EXPECT_FALSE(session.Handshake());
    EXPECT_EQ(session.Status().handshake_error, refusal);

    ReplicationAdmissionState host(
        ReplicationAdmissionRole::Host, MakeLockstepHello(SessionConfig()), 1);
    host.Begin(0);
    EXPECT_EQ(host.OnFrame(old, FrameDelivery::Reliable), ReplicationAdmissionAction::Discard);
    EXPECT_TRUE(host.failed());
    EXPECT_EQ(host.reason(), refusal);
}

TEST(ProtocolV1Negotiation, TruncatedVersionFiveHelloIsMalformedOnEveryPath) {
    for (std::size_t cut = 1; cut <= 26; ++cut) {
        Bytes bytes(kGoldenHello.begin(), kGoldenHello.end() - static_cast<std::ptrdiff_t>(cut));
        bytes[1] = static_cast<std::uint8_t>(109 - cut);
        EXPECT_TRUE(UnsupportedHelloVersion(bytes).empty()) << cut;

        auto [host_wire, peer_wire] = MakeLoopbackPair();
        ASSERT_TRUE(peer_wire->SendFrame(bytes));
        LockstepSession session(SessionConfig(), host_wire.get(), {});
        EXPECT_FALSE(session.Handshake()) << cut;
        EXPECT_EQ(session.Status().handshake_error, "malformed lockstep Hello") << cut;

        ReplicationAdmissionState host(
            ReplicationAdmissionRole::Host, MakeLockstepHello(SessionConfig()), 1);
        host.Begin(0);
        host.OnFrame(bytes, FrameDelivery::Reliable);
        EXPECT_TRUE(host.failed()) << cut;
        EXPECT_EQ(host.reason(), "malformed admission Hello") << cut;
    }
}

TEST(ProtocolV1Negotiation, SessionDefaultsUseBuildVersionAndEmptyModSet) {
    const auto protocol = CurrentSessionProtocol();
    const auto numeric = std::to_string(protocol.major) + "." + std::to_string(protocol.minor) +
                         "." + std::to_string(protocol.patch);
    EXPECT_EQ(numeric, luminumbra::core::kEngineVersionNumeric);
    EXPECT_EQ(protocol.mod_set_identity, luminumbra::mods::ModSolution{}.identity);
    EXPECT_EQ(HelloMsg{}.protocol, protocol);
    EXPECT_EQ(LockstepConfig{}.protocol, protocol);
}

TEST(ProtocolV1Negotiation, SessionHelloRequiresCompleteCompatibilityBlock) {
    auto hello = MakeLockstepHello(SessionConfig());
    hello.protocol.patch = 3;
    hello.protocol.rock_kit = 0x1122334455667788;
    hello.protocol.packages = {{"a.b", 9}};
    auto bytes = EncodeHello(hello);
    constexpr auto suffix = std::to_array<std::uint8_t>(
        {1,    0,    0,    0,    3,    0,    1,    0,    0xef, 0xcd, 0xab, 0x89, 0x67, 0x45,
         0x23, 0x01, 0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11, 1,    0,    3,    0,
         0,    0,    'a',  '.',  'b',  9,    0,    0,    0,    0,    0,    0,    0});
    ASSERT_GE(bytes.size(), suffix.size() + 5);
    EXPECT_TRUE(std::equal(suffix.rbegin(), suffix.rend(), bytes.rbegin()));
    HelloMsg decoded;
    ASSERT_TRUE(DecodeHello(bytes, decoded));
    EXPECT_EQ(decoded.protocol, hello.protocol);
    ASSERT_LT(bytes.size(), 256u);
    for (std::size_t cut = 0; cut < suffix.size(); ++cut) {
        bytes.pop_back();
        bytes.at(1) = static_cast<std::uint8_t>(bytes.size() - 5);
        EXPECT_FALSE(DecodeHello(bytes, decoded)) << cut;
    }
}

TEST(ProtocolV1Negotiation, LockstepRefusesDifferentMinorBeforeScheduling) {
    const auto config = SessionConfig();
    auto peer = MakeLockstepHello(config);
    peer.client_id = 1;
    peer.protocol.minor = 1;
    auto [host_wire, peer_wire] = MakeLoopbackPair();
    ASSERT_TRUE(peer_wire->SendFrame(EncodeHello(peer)));
    LockstepSession session(config, host_wire.get(), {});
    EXPECT_FALSE(session.Handshake());
    EXPECT_FALSE(session.Status().handshaken);
    EXPECT_EQ(session.Status().handshake_error,
              "Engine version mismatch (local 1.0.0, peer 1.1.0). "
              "Matching major and minor versions required.");
    EXPECT_EQ(session.AgreedTick(), 0u);
    std::vector<std::uint8_t> bytes;
    ASSERT_TRUE(peer_wire->TryReceiveFrame(bytes));
    HelloMsg local;
    ASSERT_TRUE(DecodeHello(bytes, local));
    EXPECT_FALSE(HelloMatches(local, peer));
    EXPECT_FALSE(peer_wire->TryReceiveFrame(bytes));
}

TEST(ProtocolV1Negotiation, ReplicationAdmitsPatchButRefusesDifferentMods) {
    const auto local = MakeLockstepHello(SessionConfig());
    auto peer = local;
    peer.client_id = 1;
    peer.protocol.patch = 3;
    ReplicationAdmissionState host(ReplicationAdmissionRole::Host, local, 1);
    host.Begin(0);
    EXPECT_EQ(host.OnFrame(EncodeHello(peer), FrameDelivery::Reliable),
              ReplicationAdmissionAction::SendAck);
    host.OnAckSendResult(true);
    EXPECT_TRUE(host.admitted());

    ++peer.protocol.mod_set_identity;
    ReplicationAdmissionState other(ReplicationAdmissionRole::Host, local, 1);
    other.Begin(0);
    EXPECT_EQ(other.OnFrame(EncodeHello(peer), FrameDelivery::Reliable),
              ReplicationAdmissionAction::Discard);
    EXPECT_TRUE(other.failed());
    EXPECT_EQ(other.reason(), "Mod-set identity mismatch.");
}

} // namespace
