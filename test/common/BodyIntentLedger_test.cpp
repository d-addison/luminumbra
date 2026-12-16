// Body intent and state codec, intent ledger seal/resolve, and receipts.
//
// Detectors: BodyIntentLedger.CanonicalBytes, BodyIntentLedger.SealRetryAndReceipts.
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "../support/BodyStepHost.h"
#include "luminumbra_common/body/BodyCodec.h"
#include "luminumbra_common/body/BodyIntent.h"
#include "luminumbra_common/body/BodyState.h"
#include "luminumbra_common/body/IntentLedger.h"

namespace {

using namespace luminumbra::body;
using luminumbra::body::testing::BodyStepHost;
using luminumbra::body::testing::Delivery;
using luminumbra::body::testing::MakeInitialState;
using luminumbra::body::testing::StepRecord;

using Bytes = std::vector<std::uint8_t>;

constexpr BodyKey kAvatar{BodyKind::Avatar, 0, 0};
constexpr BodyKey kCreature{BodyKind::Creature, 0, 0};

double Dt(int ticks) {
    return static_cast<double>(ticks) / 30.0;
}

BodyEdge Edge(std::uint8_t ns,
              std::uint8_t verb,
              EdgeDirection direction = EdgeDirection::Down,
              std::uint8_t sector = 0) {
    BodyEdge edge;
    edge.verb_namespace = ns;
    edge.verb = verb;
    edge.direction = direction;
    edge.sector = sector;
    return edge;
}

BodyEdge Edge(std::uint8_t ns, std::uint8_t verb, std::uint32_t sequence) {
    BodyEdge edge = Edge(ns, verb);
    edge.sequence = sequence;
    return edge;
}

BodyEdge Jump() {
    return Edge(verbs::kCore, verbs::kJump);
}
BodyEdge UseDown() {
    return Edge(verbs::kHandling, verbs::kUse);
}
BodyEdge UseUp() {
    return Edge(verbs::kHandling, verbs::kUse, EdgeDirection::Up);
}
BodyEdge Dismount() {
    return Edge(verbs::kCore, verbs::kDismount);
}

PollInput Poll(std::int16_t forward = 0, std::uint16_t pace = 0, std::uint64_t held = 0) {
    PollInput poll;
    poll.axes[static_cast<std::size_t>(BodyAxis::Forward)] = forward;
    poll.pace = pace;
    poll.held = held;
    return poll;
}

// Hand-built command whose edges already carry sequences, for direct ledger tests.
BodyIntentV1 Command(const BodyState& state,
                     std::uint64_t tick,
                     std::uint32_t command_sequence,
                     std::vector<BodyEdge> edges = {}) {
    BodyIntentV1 command;
    command.session_epoch = state.session_epoch;
    command.control_epoch = state.control_epoch;
    command.key = state.key;
    command.tick = tick;
    command.command_sequence = command_sequence;
    command.edges = std::move(edges);
    return command;
}

LegalityFn Always(LegalityVerdict verdict) {
    return [verdict](const LegalityQuery&) {
        return verdict;
    };
}

// Resolves and commits one tick with the given legality.
ResolvedTick Step(IntentLedger& ledger, const LegalityFn& legality) {
    ResolvedTick resolved = ledger.Resolve(legality);
    ResolvedTick copy = resolved;
    EXPECT_TRUE(ledger.Commit(std::move(resolved)));
    return copy;
}

std::vector<EdgeReceipt> Terminals(const std::vector<EdgeReceipt>& all) {
    std::vector<EdgeReceipt> out;
    for (const EdgeReceipt& r : all) {
        if (IsTerminal(r.status)) {
            out.push_back(r);
        }
    }
    return out;
}

const EdgeReceipt* TerminalFor(const std::vector<EdgeReceipt>& all, std::uint32_t sequence) {
    const EdgeReceipt* found = nullptr;
    for (const EdgeReceipt& r : all) {
        if (r.sequence == sequence && IsTerminal(r.status)) {
            EXPECT_EQ(found, nullptr) << "second terminal for edge " << sequence;
            found = &r;
        }
    }
    return found;
}

// ---- Canonical bytes --------------------------------------------------------

BodyIntentV1 VectorIntent() {
    BodyIntentV1 intent;
    intent.session_epoch = 0x01020304;
    intent.key = {BodyKind::Avatar, 0x1122334455667788ull, 0x0A0B0C0Du};
    intent.control_epoch = 5;
    intent.tick = 0x0102030405060708ull;
    intent.command_sequence = 9;
    intent.axes = {1, -1, 0x7FFF, -32767, 256, 0};
    intent.pace = 0x1234;
    intent.effort = 0xABCD;
    intent.look_yaw = -2;
    intent.look_pitch = 7680;
    intent.held = 0x8000000000000005ull;

    BodyEdge jump = Jump();
    jump.sequence = 1;
    BodyEdge use = UseDown();
    use.sequence = 2;
    use.target = BodyKey{BodyKind::Creature, 0, 0};
    BodyEdge release = UseUp();
    release.sequence = 3;
    intent.edges = {jump, use, release};
    return intent;
}

// Written by hand from the wire description, not by the encoder.
const Bytes kVectorBytes = {
    0x01,                                                             // version
    0x04, 0x03, 0x02, 0x01,                                           // session epoch
    0x01, 0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11,             // key kind, id
    0x0D, 0x0C, 0x0B, 0x0A,                                           // key generation
    0x05, 0x00, 0x00, 0x00,                                           // control epoch
    0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01,                   // tick
    0x09, 0x00, 0x00, 0x00,                                           // command sequence
    0x01, 0x00, 0xFF, 0xFF, 0xFF, 0x7F,                               // axes 0..2
    0x01, 0x80, 0x00, 0x01, 0x00, 0x00,                               // axes 3..5
    0x34, 0x12,                                                       // pace
    0xCD, 0xAB,                                                       // effort
    0xFE, 0xFF,                                                       // look yaw -2
    0x00, 0x1E,                                                       // look pitch 7680
    0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80,                   // held
    0x03,                                                             // edge count
    0x01, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x01, 0x00, 0x00, // jump down
    0x02, 0x00, 0x00, 0x00, 0x02, 0x01, 0x00, 0x00, 0x01, 0x00, 0x01, // use down, target
    0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, // creature 0
    0x03, 0x00, 0x00, 0x00, 0x02, 0x01, 0x00, 0x00, 0x02, 0x00, 0x00,             // use up
};

TEST(BodyIntentLedger, CanonicalBytes) {
    // Fixed little-endian vector, written independently of the encoder.
    Bytes encoded;
    ASSERT_TRUE(EncodeIntent(VectorIntent(), encoded).ok());
    EXPECT_EQ(encoded, kVectorBytes);
    BodyIntentV1 decoded;
    ASSERT_TRUE(DecodeIntent(kVectorBytes, decoded).ok());
    EXPECT_EQ(decoded, VectorIntent());

    // Typed identity: avatar 0 is not creature 0, and generations differ.
    BodyIntentV1 avatar = VectorIntent();
    avatar.key = kAvatar;
    BodyIntentV1 creature = avatar;
    creature.key = kCreature;
    BodyIntentV1 regenerated = avatar;
    regenerated.key.generation = 1;
    Bytes a, c, g;
    ASSERT_TRUE(EncodeIntent(avatar, a).ok());
    ASSERT_TRUE(EncodeIntent(creature, c).ok());
    ASSERT_TRUE(EncodeIntent(regenerated, g).ok());
    EXPECT_NE(a, c);
    EXPECT_NE(a, g);
    EXPECT_EQ(a[5], 0x01);
    EXPECT_EQ(c[5], 0x02);
    EXPECT_EQ(g[14], 0x01);
    BodyIntentV1 back;
    ASSERT_TRUE(DecodeIntent(c, back).ok());
    EXPECT_EQ(back.key.kind, BodyKind::Creature);

    // Encode(decode(x)) is x for the vector, and kind 0 / kind 4 never decode.
    Bytes again;
    ASSERT_TRUE(EncodeIntent(decoded, again).ok());
    EXPECT_EQ(again, kVectorBytes);
    for (const std::uint8_t kind : {std::uint8_t{0}, std::uint8_t{4}}) {
        Bytes bad = kVectorBytes;
        bad[5] = kind;
        BodyIntentV1 out;
        const CodecResult r = DecodeIntent(bad, out);
        EXPECT_EQ(r.status, CodecStatus::BadKey);
        EXPECT_STREQ(r.field, "key.kind");
    }
}

TEST(BodyIntentLedger, CanonicalBytesRefusals) {
    const Bytes sentinel(5, 0xEE);
    auto expect_encode_refused =
        [&](const BodyIntentV1& intent, CodecStatus status, const char* field) {
            Bytes out = sentinel;
            const CodecResult r = EncodeIntent(intent, out);
            EXPECT_EQ(r.status, status) << field;
            EXPECT_STREQ(r.field, field);
            EXPECT_EQ(out, sentinel) << "refused encode touched its destination: " << field;
        };

    BodyIntentV1 base = VectorIntent();
    {
        BodyIntentV1 i = base;
        i.axes[3] = std::numeric_limits<std::int16_t>::min();
        expect_encode_refused(i, CodecStatus::AxisOutOfRange, "axes");
    }
    {
        BodyIntentV1 i = base;
        i.look_yaw = kLookDeltaMax + 1;
        expect_encode_refused(i, CodecStatus::LookOutOfRange, "look_yaw");
    }
    {
        BodyIntentV1 i = base;
        i.look_pitch = -kLookDeltaMax - 1;
        expect_encode_refused(i, CodecStatus::LookOutOfRange, "look_pitch");
    }
    {
        BodyIntentV1 i = base;
        i.key.kind = BodyKind::None;
        expect_encode_refused(i, CodecStatus::BadKey, "key.kind");
    }
    {
        BodyIntentV1 i = base;
        i.edges.assign(kMaxNewEdgesPerCommand + 1, Edge(verbs::kCore, verbs::kJump, 1));
        expect_encode_refused(i, CodecStatus::TooManyEdges, "edges");
    }
    {
        // A required payload is missing: melee needs a sector.
        BodyIntentV1 i = base;
        i.edges = {Edge(verbs::kHandling, verbs::kMelee, 1)};
        expect_encode_refused(i, CodecStatus::BadEdge, "edge.sector");
    }
    {
        // A forbidden payload is present: jump carries no target.
        BodyIntentV1 i = base;
        BodyEdge jump = Edge(verbs::kCore, verbs::kJump, 1);
        jump.target = kCreature;
        i.edges = {jump};
        expect_encode_refused(i, CodecStatus::BadEdge, "edge.target");
    }
    {
        // A release for a verb that cannot be held.
        BodyIntentV1 i = base;
        i.edges = {Edge(verbs::kCore, verbs::kJump, EdgeDirection::Up)};
        i.edges[0].sequence = 1;
        expect_encode_refused(i, CodecStatus::BadEdge, "edge.direction");
    }

    // The per-command byte cap: 255 fits, 257 does not. (No edge mix hits 256 exactly.)
    BodyIntentV1 fits = Command(MakeInitialState(kAvatar), 1, 1);
    for (std::uint32_t s = 1; s <= 8; ++s) {
        BodyEdge grab = Edge(verbs::kHandling, verbs::kGrab, s);
        grab.target = kCreature;
        fits.edges.push_back(grab);
    }
    ASSERT_EQ(EncodedIntentSize(fits), 255u);
    Bytes fits_bytes;
    ASSERT_TRUE(EncodeIntent(fits, fits_bytes).ok());
    EXPECT_EQ(fits_bytes.size(), 255u);
    BodyIntentV1 too_big = Command(MakeInitialState(kAvatar), 1, 1);
    too_big.edges.push_back(Edge(verbs::kCore, verbs::kJump, 1));
    BodyEdge cancel = Edge(verbs::kCore, verbs::kCancel, 2);
    cancel.addressed = 1;
    too_big.edges.push_back(cancel);
    for (std::uint32_t s = 3; s <= 8; ++s) {
        BodyEdge mount = Edge(verbs::kHandling, verbs::kMount, s);
        mount.target = kCreature;
        mount.seat = 1;
        too_big.edges.push_back(mount);
    }
    ASSERT_EQ(EncodedIntentSize(too_big), 257u);
    expect_encode_refused(too_big, CodecStatus::TooLarge, "command");

    // Decode: a 257-byte input is refused before it is read; one trailing byte on a
    // 256-byte input is a trailing-byte refusal; both leave the destination alone.
    BodyIntentV1 untouched = VectorIntent();
    untouched.pace = 4242;
    {
        Bytes oversized = fits_bytes;
        oversized.push_back(0);
        oversized.push_back(0);
        BodyIntentV1 out = untouched;
        const CodecResult r = DecodeIntent(oversized, out);
        EXPECT_EQ(r.status, CodecStatus::TooLarge);
        EXPECT_EQ(out, untouched);
    }
    {
        Bytes trailing = fits_bytes;
        trailing.push_back(0);
        ASSERT_EQ(trailing.size(), 256u);
        BodyIntentV1 out = untouched;
        const CodecResult r = DecodeIntent(trailing, out);
        EXPECT_EQ(r.status, CodecStatus::TrailingBytes);
        EXPECT_EQ(out, untouched);
    }
    {
        Bytes trailing = kVectorBytes;
        trailing.push_back(0x7F);
        BodyIntentV1 out = untouched;
        EXPECT_EQ(DecodeIntent(trailing, out).status, CodecStatus::TrailingBytes);
        EXPECT_EQ(out, untouched);
    }
    // Every strict prefix is truncated; none touches the destination.
    for (std::size_t n = 0; n < kVectorBytes.size(); ++n) {
        BodyIntentV1 out = untouched;
        const CodecResult r =
            DecodeIntent(std::span<const std::uint8_t>(kVectorBytes.data(), n), out);
        EXPECT_FALSE(r.ok()) << n;
        EXPECT_EQ(out, untouched) << n;
    }
    // -32768 on the wire is refused too.
    {
        Bytes bad = kVectorBytes;
        bad[34] = 0x00;
        bad[35] = 0x80; // axis 0 = 0x8000
        BodyIntentV1 out = untouched;
        const CodecResult r = DecodeIntent(bad, out);
        EXPECT_EQ(r.status, CodecStatus::AxisOutOfRange);
        EXPECT_EQ(out, untouched);
    }
}

BodyState RichState() {
    BodyState s = MakeInitialState(kCreature, 9, 4);
    s.tick = 77;
    s.rng_ordinal = 12345;
    s.position_mm = {-5000000000ll, 42, 7};
    s.velocity_mm_s = {-8000, 0, 3};
    s.position_residual = {-29, 0, 29};
    s.yaw = kYawUnitsPerTurn - 1;
    s.pitch = -kPitchMax;
    s.support = {SupportKind::Terrain, 99, {1, -2, 3}, {0, 32767, -32767}, 4};
    s.posture = 2;
    s.gait = 5;
    s.medium = 1;
    s.ledger.last_command_sequence = 70;
    s.ledger.receipt_cursor = 10;
    s.ledger.terminal_ahead = {12, 14};
    s.ledger.carry.axes = {1, 2, 3, 4, 5, 6};
    s.ledger.carry.pace = 100;
    s.ledger.carry.gap_run = 2;
    s.ledger.carry.active_holds = 0b101;
    QueuedEdge q;
    q.edge = Dismount();
    q.edge.sequence = 11;
    q.receipt_tick = 76;
    q.window_ticks = 15;
    s.ledger.queue = {q};
    s.modules = {{3, 1, {1, 2, 3}}, {9, 2, {}}};
    return s;
}

TEST(BodyIntentLedger, CanonicalStateBytes) {
    const BodyState rich = RichState();
    Bytes bytes;
    ASSERT_TRUE(EncodeState(rich, bytes).ok());
    BodyState decoded;
    ASSERT_TRUE(DecodeState(bytes, decoded).ok());
    EXPECT_EQ(decoded, rich);
    Bytes again;
    ASSERT_TRUE(EncodeState(decoded, again).ok());
    EXPECT_EQ(again, bytes);
    EXPECT_EQ(bytes[0], kStateWireVersion);

    // Typed identity and generation reach the state bytes too.
    BodyState avatar = RichState();
    avatar.key = kAvatar;
    BodyState creature = avatar;
    creature.key = kCreature;
    Bytes ab, cb;
    ASSERT_TRUE(EncodeState(avatar, ab).ok());
    ASSERT_TRUE(EncodeState(creature, cb).ok());
    EXPECT_NE(ab, cb);

    // Exactly 4 KiB round-trips; one more byte is refused and nothing is written.
    BodyState big = MakeInitialState(kAvatar);
    big.modules = {{1, 1, {}}};
    Bytes base;
    ASSERT_TRUE(EncodeState(big, base).ok());
    big.modules[0].bytes.assign(kMaxStateBytes - base.size(), 0xA5);
    Bytes full;
    ASSERT_TRUE(EncodeState(big, full).ok());
    ASSERT_EQ(full.size(), kMaxStateBytes);
    BodyState full_back;
    ASSERT_TRUE(DecodeState(full, full_back).ok());
    EXPECT_EQ(full_back, big);

    big.modules[0].bytes.push_back(0xA5);
    const Bytes sentinel(3, 0x11);
    Bytes refused = sentinel;
    const CodecResult over = EncodeState(big, refused);
    EXPECT_EQ(over.status, CodecStatus::TooLarge);
    EXPECT_EQ(refused, sentinel);

    // A slice longer than the 16-bit length field must be refused outright, never
    // truncated to a smaller length.
    big.modules[0].bytes.assign(70000, 0xA5);
    refused = sentinel;
    const CodecResult huge = EncodeState(big, refused);
    EXPECT_EQ(huge.status, CodecStatus::TooLarge);
    EXPECT_STREQ(huge.field, "modules.bytes");
    EXPECT_EQ(refused, sentinel);
    big.modules[0].bytes.assign(kMaxStateBytes - base.size() + 1, 0xA5);

    Bytes oversized = full;
    oversized.push_back(0);
    BodyState untouched = RichState();
    BodyState out = untouched;
    EXPECT_EQ(DecodeState(oversized, out).status, CodecStatus::TooLarge);
    EXPECT_EQ(out, untouched);

    // A module length field larger than the remaining input is refused without
    // allocating that length.
    BodyState one = MakeInitialState(kAvatar);
    one.modules = {{1, 1, {1, 2, 3, 4}}};
    Bytes mod;
    ASSERT_TRUE(EncodeState(one, mod).ok());
    Bytes lying = mod;
    lying[lying.size() - 6] = 0xFF; // length low byte of the single module slice
    lying[lying.size() - 5] = 0xFF;
    out = untouched;
    const CodecResult lie = DecodeState(lying, out);
    EXPECT_EQ(lie.status, CodecStatus::Truncated);
    EXPECT_EQ(out, untouched);
    Bytes trailing = mod;
    trailing.push_back(0);
    out = untouched;
    EXPECT_EQ(DecodeState(trailing, out).status, CodecStatus::TrailingBytes);
    EXPECT_EQ(out, untouched);

    // Out-of-range state is refused on encode and on decode.
    BodyState bad = RichState();
    bad.position_residual[0] = 30;
    Bytes refused_bad = sentinel;
    EXPECT_EQ(EncodeState(bad, refused_bad).status, CodecStatus::BadRange);
    EXPECT_EQ(refused_bad, sentinel);
    bad = RichState();
    bad.ledger.terminal_ahead = {11}; // the contiguous successor must be absorbed
    EXPECT_EQ(EncodeState(bad, refused_bad).status, CodecStatus::BadOrder);
    bad = RichState();
    bad.ledger.carry.axes[0] = std::numeric_limits<std::int16_t>::min();
    EXPECT_EQ(EncodeState(bad, refused_bad).status, CodecStatus::AxisOutOfRange);
}

TEST(BodyIntentLedger, ReceiptBytes) {
    const std::vector<EdgeReceipt> receipts = {
        {1, EdgeStatus::Pending, EdgeReason::None, 0, 4, 9},
        {1, EdgeStatus::Started, EdgeReason::None, 0, 6, 9},
        {2, EdgeStatus::Refused, EdgeReason::HostRefused, 7, 6, 0},
    };
    Bytes bytes;
    ASSERT_TRUE(EncodeReceipts(receipts, bytes).ok());
    EXPECT_EQ(bytes.size(), 3 + receipts.size() * kEncodedReceiptBytes);
    // First receipt, written by hand: version, count, then sequence, status, reason,
    // host code, tick and deadline, all little-endian.
    const Bytes first_receipt = {0x01, 0x03, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x00,
                                 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                                 0x09, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    ASSERT_GE(bytes.size(), first_receipt.size());
    EXPECT_TRUE(std::equal(first_receipt.begin(), first_receipt.end(), bytes.begin()));
    std::vector<EdgeReceipt> back;
    ASSERT_TRUE(DecodeReceipts(bytes, back).ok());
    EXPECT_EQ(back, receipts);
    std::vector<EdgeReceipt> untouched = receipts;
    Bytes trailing = bytes;
    trailing.push_back(0);
    EXPECT_FALSE(DecodeReceipts(trailing, untouched).ok());
    EXPECT_EQ(untouched, receipts);
}

// ---- Seal, resolve and receipts --------------------------------------------

// Pulls the sealed commands for a tick range out of the capture, as bytes.
std::vector<Bytes> SealedBytes(IntentCapture& capture, std::uint64_t first, std::uint32_t count) {
    std::vector<Bytes> out;
    for (const BodyIntentV1& c : capture.Seal(first, count).commands) {
        Bytes b;
        EXPECT_TRUE(EncodeIntent(c, b).ok());
        out.push_back(std::move(b));
    }
    return out;
}

void RefusedTickIsRetriedUnchanged() {
    SCOPED_TRACE("refused tick 2 of 4");
    BodyStepHost host(kAvatar);
    bool refuse = true;
    host.prepare = [&](std::uint64_t tick) {
        return !(refuse && tick == 2);
    };

    PollInput first = Poll(20000, 40000);
    first.look_yaw = 20000; // spread over the batch by the per-tick look clamp
    first.edges = {Jump()};
    const auto outcome = host.RunFrame(Dt(4), first);
    ASSERT_EQ(outcome.advanced, 4u);
    EXPECT_EQ(outcome.executed, 1u);
    EXPECT_EQ(outcome.returned, 3u);
    EXPECT_EQ(host.clock().tick_count(), 1u);
    EXPECT_EQ(host.ledger().state().tick, 1u);

    const Bytes state_before = host.StateBytes();
    const std::uint32_t cursor_before = host.ledger().state().ledger.receipt_cursor;
    const std::uint64_t rng_before = host.ledger().state().rng_ordinal;
    const std::uint16_t stamina_before = host.ledger().state().stamina;
    const std::vector<Bytes> sealed_before = SealedBytes(host.capture(), 2, 3);
    ASSERT_EQ(sealed_before.size(), 3u);
    EXPECT_EQ(host.capture().sealed_commands(), 3u);

    // Retry with zero added time and a new poll: the sealed bytes must not see it.
    PollInput later = Poll(-30000, 65535);
    later.look_yaw = 5000;
    later.edges = {UseDown()};
    const auto retry = host.RunFrame(0.0, later);
    EXPECT_EQ(retry.advanced, 3u);
    EXPECT_EQ(retry.executed, 0u);
    EXPECT_EQ(retry.returned, 3u);
    EXPECT_EQ(host.StateBytes(), state_before);
    EXPECT_EQ(host.ledger().state().ledger.receipt_cursor, cursor_before);
    EXPECT_EQ(host.ledger().state().rng_ordinal, rng_before);
    EXPECT_EQ(host.ledger().state().stamina, stamina_before);
    EXPECT_EQ(SealedBytes(host.capture(), 2, 3), sealed_before);

    // Once the host accepts, the retried ticks run with the original bytes and the
    // later poll appears only afterwards, exactly once.
    refuse = false;
    const auto done = host.RunFrame(0.0, Poll(-30000, 65535));
    EXPECT_EQ(done.executed, 3u);
    EXPECT_EQ(host.ledger().state().tick, 4u);
    const auto after = host.RunFrame(Dt(1), Poll(-30000, 65535));
    EXPECT_EQ(after.executed, 1u);
    const auto* tick5 = host.RecordAt(5);
    ASSERT_NE(tick5, nullptr);
    BodyIntentV1 decoded;
    ASSERT_TRUE(DecodeIntent(tick5->command_bytes, decoded).ok());
    EXPECT_EQ(decoded.axes[static_cast<std::size_t>(BodyAxis::Forward)], -30000);
    ASSERT_EQ(decoded.edges.size(), 1u);
    EXPECT_EQ(decoded.edges[0].verb, verbs::kUse);
    EXPECT_EQ(decoded.edges[0].sequence, 2u);
    // The 20000 look budget was delivered once across ticks 1..3 and never again.
    std::int64_t yaw_total = 0;
    for (std::uint64_t t = 1; t <= 5; ++t) {
        BodyIntentV1 c;
        ASSERT_TRUE(DecodeIntent(host.RecordAt(t)->command_bytes, c).ok());
        yaw_total += c.look_yaw;
        if (t <= 3) {
            EXPECT_LE(c.look_yaw, kLookDeltaMax);
        }
    }
    EXPECT_EQ(yaw_total, 25000);
    EXPECT_EQ(host.codec_failures(), 0);
}

void HoldsAndDeltasSurviveCatchUp() {
    SCOPED_TRACE("holds survive catch-up; deltas and edges apply once");
    BodyStepHost host(kAvatar);
    PollInput poll = Poll(32767, 65535, kHeldSprint | kHeldGuard);
    poll.look_yaw = 7680;
    poll.look_pitch = -100;
    poll.edges = {Jump()};
    ASSERT_EQ(host.RunFrame(Dt(4), poll).executed, 4u);
    std::int64_t yaw = 0;
    std::int64_t pitch = 0;
    std::size_t edge_commands = 0;
    for (std::uint64_t t = 1; t <= 4; ++t) {
        BodyIntentV1 c;
        ASSERT_TRUE(DecodeIntent(host.RecordAt(t)->command_bytes, c).ok());
        EXPECT_EQ(c.held, kHeldSprint | kHeldGuard) << t;
        EXPECT_EQ(c.axes[1], 32767) << t;
        yaw += c.look_yaw;
        pitch += c.look_pitch;
        edge_commands += c.edges.empty() ? 0u : 1u;
    }
    EXPECT_EQ(yaw, 7680);
    EXPECT_EQ(pitch, -100);
    EXPECT_EQ(edge_commands, 1u);
    BodyIntentV1 c1;
    ASSERT_TRUE(DecodeIntent(host.RecordAt(1)->command_bytes, c1).ok());
    EXPECT_EQ(c1.edges.size(), 1u);
}

void GapPolicy() {
    SCOPED_TRACE("gap ticks");
    BodyStepHost host(kAvatar);
    host.legality = Always(LegalityVerdict::Start());
    PollInput hold = Poll(32767, 65535, kHeldGuard);
    hold.look_yaw = 500;
    hold.edges = {Edge(verbs::kHandling, verbs::kGuard)};
    Delivery drop;
    drop.drop = {2, 3, 4};
    // tick 1 delivered, ticks 2..4 never arrive
    ASSERT_EQ(host.RunFrame(Dt(4), hold, drop).executed, 4u);
    const StepRecord* t1 = host.RecordAt(1);
    const StepRecord* t2 = host.RecordAt(2);
    const StepRecord* t3 = host.RecordAt(3);
    const StepRecord* t4 = host.RecordAt(4);
    ASSERT_TRUE(t1 && t2 && t3 && t4);
    EXPECT_EQ(t1->gap_run, 0);
    EXPECT_EQ(t2->gap_run, 1);
    EXPECT_EQ(t3->gap_run, 2);
    EXPECT_EQ(t4->gap_run, 3);
    EXPECT_TRUE(t2->command_bytes.empty());

    // Ticks 1-2 of the gap retain axes with zero look and no presses; tick 3 neutralizes.
    BodyState replay = MakeInitialState(kAvatar);
    (void)replay;
    const BodyState& state = host.ledger().state();
    EXPECT_EQ(state.ledger.carry.gap_run, 3);
    EXPECT_EQ(state.ledger.carry.axes, (std::array<std::int16_t, kAxisCount>{}));
    EXPECT_EQ(state.ledger.carry.held, 0u);
    EXPECT_EQ(state.ledger.carry.active_holds, 0u);
    EXPECT_EQ(state.velocity_mm_s[1], 0);
    // Yaw moved only by tick 1's look.
    EXPECT_EQ(state.yaw, 500);
    BodyState s2;
    ASSERT_TRUE(DecodeState(t2->state_bytes, s2).ok());
    EXPECT_NE(s2.velocity_mm_s[1], 0);
    EXPECT_EQ(s2.yaw, 500);
    BodyState s3;
    ASSERT_TRUE(DecodeState(t3->state_bytes, s3).ok());
    EXPECT_NE(s3.velocity_mm_s[1], 0);
    EXPECT_EQ(s3.ledger.carry.axes[1], 32767);
    EXPECT_NE(s3.ledger.carry.active_holds, 0u);
    // The gap never invented a press.
    for (const std::uint64_t t : {2u, 3u, 4u}) {
        EXPECT_TRUE(host.RecordAt(t)->started.empty());
    }
    // A later command resets the run.
    ASSERT_EQ(host.RunFrame(Dt(1), Poll(1000, 1000)).executed, 1u);
    EXPECT_EQ(host.ledger().state().ledger.carry.gap_run, 0);
}

void GapAckIndependentOfEdges() {
    SCOPED_TRACE("a gap acknowledges nothing and never blocks unresolved edges");
    BodyStepHost host(kAvatar);
    // Interaction head waits while the gap runs, then expires on its own deadline.
    host.legality = Always(LegalityVerdict::Wait());
    PollInput p = Poll();
    p.edges = {Dismount()}; // window 15, receipt tick 1, deadline 15
    Delivery drop;
    drop.drop = {2, 3, 4};
    ASSERT_EQ(host.RunFrame(Dt(4), p, drop).executed, 4u);
    EXPECT_EQ(host.ledger().state().ledger.queue.size(), 1u);
    EXPECT_EQ(host.ledger().state().ledger.receipt_cursor, 0u);
    host.legality = Always(LegalityVerdict::Start());
    ASSERT_EQ(host.RunFrame(Dt(1), Poll()).executed, 1u); // tick 5, legal now
    const EdgeReceipt* r = TerminalFor(host.ledger().history(), 1);
    ASSERT_NE(r, nullptr);
    EXPECT_EQ(r->status, EdgeStatus::Started);
    EXPECT_EQ(r->tick, 5u);
}

struct Event {
    std::int16_t forward = 0;
    std::uint16_t pace = 0;
    std::uint64_t held = 0;
    std::int32_t yaw = 0;
    std::int32_t pitch = 0;
    std::vector<BodyEdge> edges;
};

// Continuous input changes only at the event ticks 1, 5 and 9.
const std::map<std::uint64_t, Event>& Events() {
    static const std::map<std::uint64_t, Event> events = {
        {1, {30000, 50000, 0, 400, 0, {UseDown()}}},
        {5, {20000, 50000, 0, 0, -100, {UseUp()}}},
        {9, {-12000, 60000, kHeldSprint, -90, 0, {Jump()}}},
    };
    return events;
}

PollInput PollForTick(std::uint64_t tick) {
    Event carried;
    for (const auto& [at, e] : Events()) {
        if (at <= tick) {
            carried = e;
        }
    }
    PollInput poll = Poll(carried.forward, carried.pace, carried.held);
    if (const auto it = Events().find(tick); it != Events().end()) {
        poll.look_yaw = it->second.yaw;
        poll.look_pitch = it->second.pitch;
        poll.edges = it->second.edges;
    }
    return poll;
}

LegalityFn ScenarioLegality() {
    return [](const LegalityQuery& q) {
        // Jump is legal only from its third tick; everything else starts at once.
        if (q.queued.edge.verb == verbs::kJump && q.tick < q.queued.receipt_tick + 2) {
            return LegalityVerdict::Wait();
        }
        return LegalityVerdict::Start();
    };
}

BodyStepHost RunScenario(const std::vector<int>& split,
                         const Delivery& delivery,
                         std::uint64_t total_ticks = 12) {
    BodyStepHost host(kAvatar);
    host.legality = ScenarioLegality();
    std::uint64_t tick = 1;
    for (const int group : split) {
        EXPECT_LE(group, 4);
        host.RunFrame(Dt(group), PollForTick(tick), delivery);
        tick += static_cast<std::uint64_t>(group);
    }
    EXPECT_EQ(tick, total_ticks + 1);
    EXPECT_EQ(host.ledger().state().tick, total_ticks);
    EXPECT_EQ(host.codec_failures(), 0);
    return host;
}

void SplitsMatchSingleStepReference() {
    const std::vector<std::vector<int>> splits = {
        {4, 4, 4},
        {2, 2, 4, 4},
        {1, 3, 4, 4},
        {4, 2, 2, 4},
        {1, 1, 2, 4, 4},
        {4, 4, 1, 3},
        {4, 4, 3, 1},
        {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
    };
    Delivery plain;
    Delivery gap;
    gap.drop = {6, 7, 8};
    Delivery shuffled;
    shuffled.reverse = true;
    shuffled.duplicate = true;
    Delivery both = gap;
    both.reverse = true;
    both.duplicate = true;

    for (const Delivery& delivery : {plain, gap, shuffled, both}) {
        const BodyStepHost reference = RunScenario({1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1}, delivery);
        for (const auto& split : splits) {
            std::string name;
            for (const int g : split) {
                name += std::to_string(g) + ",";
            }
            SCOPED_TRACE("split " + name + " drop=" + std::to_string(delivery.drop.size()) +
                         " reverse=" + std::to_string(delivery.reverse));
            const BodyStepHost host = RunScenario(split, delivery);
            std::uint64_t tick = 0;
            for (const int group : split) {
                tick += static_cast<std::uint64_t>(group);
                const StepRecord* got = host.RecordAt(tick);
                const StepRecord* want = reference.RecordAt(tick);
                ASSERT_TRUE(got && want);
                EXPECT_EQ(got->state_hash, want->state_hash) << "at boundary tick " << tick;
                EXPECT_EQ(got->state_bytes, want->state_bytes) << "at boundary tick " << tick;
            }
            EXPECT_EQ(host.ledger().history(), reference.ledger().history());
            // Every boundary state is canonical: it decodes and re-encodes to itself.
            for (const StepRecord& rec : host.records()) {
                BodyState decoded;
                ASSERT_TRUE(DecodeState(rec.state_bytes, decoded).ok()) << rec.tick;
                Bytes again;
                ASSERT_TRUE(EncodeState(decoded, again).ok());
                EXPECT_EQ(again, rec.state_bytes) << rec.tick;
            }
        }
    }
}

void LateEdgesReplayOnlyInsideTheirWindow() {
    SCOPED_TRACE("late edges");
    {
        BodyStepHost host(kAvatar);
        Delivery late;
        late.delay = {3};
        PollInput p = Poll(32767, 65535);
        p.edges = {};
        // The command for tick 3 carries the edge and arrives only after tick 4.
        host.RunFrame(Dt(2), Poll(32767, 65535));
        PollInput carrying = Poll(32767, 65535);
        carrying.edges = {Jump()};
        host.RunFrame(Dt(2), carrying, late); // ticks 3, 4: command for 3 is delayed
        ASSERT_EQ(host.ledger().state().tick, 4u);
        const BodyIntentV1* none = nullptr;
        (void)none;
        EXPECT_EQ(host.ledger().state().ledger.receipt_cursor, 0u);
        const auto flushed = host.FlushDelayed();
        ASSERT_EQ(flushed.size(), 1u);
        EXPECT_TRUE(flushed[0].late);
        EXPECT_EQ(flushed[0].status, AdmitStatus::Accepted);
        // Pending with its original receipt tick; a late command's axes are ignored.
        ASSERT_EQ(flushed[0].receipts.size(), 1u);
        EXPECT_EQ(flushed[0].receipts[0].status, EdgeStatus::Pending);
        EXPECT_EQ(flushed[0].receipts[0].tick, 3u);
        EXPECT_EQ(flushed[0].receipts[0].deadline, 8u);
        EXPECT_EQ(host.ledger().state().tick, 4u);
        host.RunFrame(Dt(1), Poll(32767, 65535));
        const EdgeReceipt* started = TerminalFor(host.ledger().history(), 1);
        ASSERT_NE(started, nullptr);
        EXPECT_EQ(started->status, EdgeStatus::Started);
        EXPECT_EQ(started->tick, 5u);
        // A second copy of the same late command is idempotent: no second terminal.
        BodyIntentV1 again;
        again.session_epoch = 7;
        again.control_epoch = 3;
        again.key = kAvatar;
        again.tick = 3;
        again.command_sequence = 3;
        BodyEdge jump = Jump();
        jump.sequence = 1;
        again.edges = {jump};
        const auto size_before = host.ledger().history().size();
        (void)host.ledger().Admit(again);
        EXPECT_EQ(host.ledger().history().size(), size_before);
    }
    {
        BodyStepHost host(kAvatar);
        Delivery late;
        late.delay = {1};
        PollInput carrying = Poll();
        carrying.edges = {Jump()};
        host.RunFrame(Dt(1), carrying, late);
        for (int i = 0; i < 11; ++i) {
            host.RunFrame(Dt(1), Poll());
        }
        ASSERT_EQ(host.ledger().state().tick, 12u);
        const auto flushed = host.FlushDelayed(); // window 1..6 ended long ago
        ASSERT_EQ(flushed.size(), 1u);
        EXPECT_TRUE(flushed[0].late);
        ASSERT_EQ(flushed[0].receipts.size(), 1u);
        EXPECT_EQ(flushed[0].receipts[0].status, EdgeStatus::Expired);
        EXPECT_EQ(flushed[0].receipts[0].deadline, 6u);
        EXPECT_TRUE(host.ledger().state().ledger.queue.empty());
        EXPECT_EQ(host.ledger().state().ledger.receipt_cursor, 1u);
    }
}

void ConflictingDuplicatesAreRejected() {
    SCOPED_TRACE("duplicates");
    IntentLedger ledger(MakeInitialState(kAvatar));
    const BodyState& s = ledger.state();
    BodyEdge jump = Jump();
    jump.sequence = 1;
    const BodyIntentV1 first = Command(s, 2, 1, {jump});
    EXPECT_EQ(ledger.Admit(first).status, AdmitStatus::Accepted);
    EXPECT_EQ(ledger.Admit(first).status, AdmitStatus::Duplicate);
    const BodyState before = ledger.state();
    BodyIntentV1 different = first;
    different.pace = 99;
    EXPECT_EQ(ledger.Admit(different).status, AdmitStatus::ConflictingDuplicate);
    // The same edge sequence with other content in another command is a conflict.
    BodyEdge other = Edge(verbs::kCore, verbs::kStanceStep, 1);
    EXPECT_EQ(ledger.Admit(Command(s, 3, 2, {other})).status, AdmitStatus::ConflictingDuplicate);
    EXPECT_EQ(ledger.buffered_commands(), 1u);
    EXPECT_EQ(ledger.state(), before);
    // The same identical edge in another command is accepted and applied once.
    EXPECT_EQ(ledger.Admit(Command(s, 3, 2, {jump})).status, AdmitStatus::Accepted);
    Step(ledger, Always(LegalityVerdict::Wait()));
    Step(ledger, Always(LegalityVerdict::Start()));
    Step(ledger, Always(LegalityVerdict::Start()));
    std::size_t terminals = 0;
    for (const EdgeReceipt& r : ledger.history()) {
        terminals += IsTerminal(r.status) && r.sequence == 1 ? 1u : 0u;
    }
    EXPECT_EQ(terminals, 1u);

    // Epochs, key, lead time, edge counts and the receipt window are validated
    // without touching anything.
    IntentLedger fresh(MakeInitialState(kAvatar));
    const BodyState pristine = fresh.state();
    BodyIntentV1 wrong_epoch = Command(pristine, 1, 1);
    wrong_epoch.control_epoch += 1;
    EXPECT_EQ(fresh.Admit(wrong_epoch).status, AdmitStatus::WrongEpoch);
    BodyIntentV1 wrong_session = Command(pristine, 1, 1);
    wrong_session.session_epoch += 1;
    EXPECT_EQ(fresh.Admit(wrong_session).status, AdmitStatus::WrongEpoch);
    BodyIntentV1 wrong_key = Command(pristine, 1, 1);
    wrong_key.key = kCreature;
    EXPECT_EQ(fresh.Admit(wrong_key).status, AdmitStatus::WrongTarget);
    EXPECT_EQ(fresh.Admit(Command(pristine, 0, 1)).status, AdmitStatus::BadTick);
    EXPECT_EQ(fresh.Admit(Command(pristine, kMaxCommandLeadTicks + 1, 1)).status,
              AdmitStatus::TooFarAhead);
    BodyIntentV1 crowded = Command(pristine, 1, 1);
    for (std::uint32_t i = 1; i <= kMaxNewEdgesPerCommand + 1; ++i) {
        crowded.edges.push_back(Edge(verbs::kCore, verbs::kJump, i));
    }
    EXPECT_EQ(fresh.Admit(crowded).status, AdmitStatus::TooManyEdges);
    BodyEdge zero = Jump();
    EXPECT_EQ(fresh.Admit(Command(pristine, 1, 1, {zero})).status, AdmitStatus::BadEdge);
    const AdmitResult beyond = fresh.Admit(
        Command(pristine, 1, 1, {Edge(verbs::kCore, verbs::kJump, kEdgeSequenceWindow + 1)}));
    EXPECT_EQ(beyond.status, AdmitStatus::SequenceWindow);
    EXPECT_TRUE(beyond.resync_requested);
    EXPECT_TRUE(fresh.resync_requested());
    EXPECT_EQ(fresh.state(), pristine);
    EXPECT_EQ(fresh.buffered_commands(), 0u);
    // The last sequence inside the window is accepted.
    EXPECT_EQ(
        fresh
            .Admit(Command(pristine, 1, 1, {Edge(verbs::kCore, verbs::kJump, kEdgeSequenceWindow)}))
            .status,
        AdmitStatus::Accepted);
}

void OverflowNeverEvictsAcceptedEdges() {
    SCOPED_TRACE("overflow");
    IntentLedger ledger(MakeInitialState(kAvatar));
    const BodyState s = ledger.state();
    auto dismounts = [](std::uint32_t first, std::uint32_t count) {
        std::vector<BodyEdge> edges;
        for (std::uint32_t i = 0; i < count; ++i) {
            BodyEdge e = Dismount();
            e.sequence = first + i;
            edges.push_back(e);
        }
        return edges;
    };
    ASSERT_EQ(ledger.Admit(Command(s, 1, 1, dismounts(1, 8))).status, AdmitStatus::Accepted);
    ASSERT_EQ(ledger.Admit(Command(s, 2, 2, dismounts(9, 8))).status, AdmitStatus::Accepted);
    ASSERT_EQ(ledger.Admit(Command(s, 3, 3, dismounts(17, 2))).status, AdmitStatus::Accepted);
    const LegalityFn wait = Always(LegalityVerdict::Wait());
    Step(ledger, wait);
    Step(ledger, wait);
    ASSERT_EQ(ledger.state().ledger.queue.size(), 16u);
    EXPECT_FALSE(ledger.resync_requested());
    const ResolvedTick third = Step(ledger, wait);
    // 17 and 18 are refused with a visible range and a resync; 1..16 all remain.
    if (!third.overflow_range.has_value()) {
        FAIL() << "the third tick must report the refused overflow range";
    }
    EXPECT_EQ(third.overflow_range->first, 17u);
    EXPECT_EQ(third.overflow_range->last, 18u);
    EXPECT_TRUE(third.resync_requested);
    EXPECT_TRUE(ledger.resync_requested());
    ASSERT_EQ(ledger.state().ledger.queue.size(), 16u);
    for (std::uint32_t i = 0; i < 16; ++i) {
        EXPECT_EQ(ledger.state().ledger.queue[i].edge.sequence, i + 1);
    }
    for (const std::uint32_t seq : {17u, 18u}) {
        const EdgeReceipt* r = TerminalFor(ledger.history(), seq);
        ASSERT_NE(r, nullptr);
        EXPECT_EQ(r->status, EdgeStatus::Refused);
        EXPECT_EQ(r->reason, EdgeReason::Overflow);
    }
    // The cursor waits for 1..16; 17 and 18 are recorded ahead of it.
    EXPECT_EQ(ledger.state().ledger.receipt_cursor, 0u);
    EXPECT_EQ(ledger.state().ledger.terminal_ahead, (std::vector<std::uint32_t>{17, 18}));
    // Once the queue drains, the cursor jumps over the ahead entries.
    while (!ledger.state().ledger.queue.empty()) {
        Step(ledger, Always(LegalityVerdict::Start()));
    }
    EXPECT_EQ(ledger.state().ledger.receipt_cursor, 18u);
    EXPECT_TRUE(ledger.state().ledger.terminal_ahead.empty());
    ledger.ClearResync();
    EXPECT_FALSE(ledger.resync_requested());

    // The producer side refuses locally, without consuming a sequence.
    IntentCapture capture(kAvatar, 7, 3);
    PollInput burst = Poll();
    burst.edges.assign(17, Dismount());
    const CaptureResult result = capture.Capture(burst);
    EXPECT_EQ(result.accepted, 16u);
    ASSERT_EQ(result.refused.size(), 1u);
    EXPECT_EQ(result.refused[0].poll_index, 16u);
    EXPECT_EQ(result.refused[0].reason, EdgeReason::Overflow);
    EXPECT_EQ(capture.next_edge_sequence(), 17u);
    EXPECT_EQ(capture.outstanding_edges(), 16u);
    // 16 queued edges seal as two commands within the 8-edge and 256-byte limits.
    const SealResult sealed = capture.Seal(1, 3);
    ASSERT_EQ(sealed.commands.size(), 3u);
    EXPECT_EQ(sealed.commands[0].edges.size(), 8u);
    EXPECT_EQ(sealed.commands[1].edges.size(), 8u);
    EXPECT_EQ(sealed.commands[2].edges.size(), 0u);
    for (const BodyIntentV1& c : sealed.commands) {
        EXPECT_LE(EncodedIntentSize(c), kMaxCommandBytes);
    }
    // A terminal receipt frees a slot.
    const EdgeReceipt done{1, EdgeStatus::Started, EdgeReason::None, 0, 1, 0};
    capture.NoteReceipts(std::span<const EdgeReceipt>(&done, 1));
    EXPECT_EQ(capture.outstanding_edges(), 15u);
    PollInput more = Poll();
    more.edges = {Dismount()};
    EXPECT_EQ(capture.Capture(more).accepted, 1u);
    EXPECT_EQ(capture.next_edge_sequence(), 18u);
}

void WindowIsLegalOnItsLastTickThenExpires() {
    SCOPED_TRACE("window");
    for (const std::uint64_t legal_tick : {6u, 7u}) {
        SCOPED_TRACE("legal from tick " + std::to_string(legal_tick));
        BodyStepHost host(kAvatar);
        std::vector<std::uint64_t> asked;
        host.legality = [&](const LegalityQuery& q) {
            asked.push_back(q.tick);
            return q.tick >= legal_tick ? LegalityVerdict::Start() : LegalityVerdict::Wait();
        };
        PollInput p = Poll();
        p.edges = {Jump()}; // window 6: receipt tick 1, last legal tick 6
        host.RunFrame(Dt(1), p);
        for (int i = 0; i < 6; ++i) {
            host.RunFrame(Dt(1), Poll());
        }
        const EdgeReceipt* r = TerminalFor(host.ledger().history(), 1);
        ASSERT_NE(r, nullptr);
        if (legal_tick == 6) {
            // Legality is asked on the last tick, before any expiry.
            EXPECT_EQ(r->status, EdgeStatus::Started);
            EXPECT_EQ(r->tick, 6u);
        } else {
            EXPECT_EQ(r->status, EdgeStatus::Expired);
            EXPECT_EQ(r->tick, 7u); // expiry is at receipt + N
            EXPECT_EQ(r->deadline, 6u);
            EXPECT_EQ(std::count(asked.begin(), asked.end(), 7u), 0);
            EXPECT_EQ(std::count(asked.begin(), asked.end(), 6u), 1);
        }
        EXPECT_EQ(host.ledger().state().ledger.receipt_cursor, 1u);
    }
}

void PressReleaseAndCancel() {
    SCOPED_TRACE("press, release and cancel");
    {
        // A release in a later tick cancels the pending press.
        BodyStepHost host(kAvatar);
        host.legality = Always(LegalityVerdict::Wait());
        PollInput down = Poll();
        down.edges = {UseDown()};
        host.RunFrame(Dt(1), down);
        PollInput up = Poll();
        up.edges = {UseUp()};
        host.RunFrame(Dt(1), up);
        const EdgeReceipt* pressed = TerminalFor(host.ledger().history(), 1);
        ASSERT_NE(pressed, nullptr);
        EXPECT_EQ(pressed->status, EdgeStatus::Cancelled);
        EXPECT_EQ(pressed->reason, EdgeReason::ReleasedBeforeStart);
        const EdgeReceipt* released = TerminalFor(host.ledger().history(), 2);
        ASSERT_NE(released, nullptr);
        EXPECT_EQ(released->status, EdgeStatus::Started);
        EXPECT_TRUE(host.ledger().state().ledger.queue.empty());
    }
    {
        // Down and up inside one tick stay a tap: it starts, and no hold remains.
        BodyStepHost host(kAvatar);
        PollInput tap = Poll();
        tap.edges = {UseDown(), UseUp()};
        host.RunFrame(Dt(1), tap);
        const auto* record = host.RecordAt(1);
        ASSERT_NE(record, nullptr);
        EXPECT_EQ(record->started, std::vector<std::uint32_t>{1});
        EXPECT_EQ(host.ledger().state().ledger.carry.active_holds, 0u);
        EXPECT_EQ(TerminalFor(host.ledger().history(), 1)->status, EdgeStatus::Started);
        EXPECT_EQ(TerminalFor(host.ledger().history(), 2)->status, EdgeStatus::Started);
        EXPECT_EQ(host.ledger().state().ledger.receipt_cursor, 2u);
    }
    {
        // A normal hold starts, stays active, and a later release clears it.
        BodyStepHost host(kAvatar);
        PollInput down = Poll();
        down.edges = {UseDown()};
        host.RunFrame(Dt(1), down);
        EXPECT_NE(host.ledger().state().ledger.carry.active_holds, 0u);
        host.RunFrame(Dt(2), Poll());
        EXPECT_NE(host.ledger().state().ledger.carry.active_holds, 0u);
        PollInput up = Poll();
        up.edges = {UseUp()};
        host.RunFrame(Dt(1), up);
        EXPECT_EQ(host.ledger().state().ledger.carry.active_holds, 0u);
        EXPECT_EQ(host.ledger().state().ledger.receipt_cursor, 2u);
        // A second release has nothing to release.
        PollInput stray = Poll();
        stray.edges = {UseUp()};
        host.RunFrame(Dt(1), stray);
        const EdgeReceipt* r = TerminalFor(host.ledger().history(), 3);
        ASSERT_NE(r, nullptr);
        EXPECT_EQ(r->status, EdgeStatus::Refused);
        EXPECT_EQ(r->reason, EdgeReason::UnmatchedRelease);
    }
    {
        // An explicit cancel consumes only the action it addresses.
        BodyStepHost host(kAvatar);
        host.legality = Always(LegalityVerdict::Wait());
        PollInput p = Poll();
        p.edges = {Edge(verbs::kHandling, verbs::kReload),
                   Edge(verbs::kHandling, verbs::kMelee, EdgeDirection::Down, 3)};
        BodyEdge cancel = Edge(verbs::kCore, verbs::kCancel);
        cancel.addressed = 2;
        p.edges.push_back(cancel);
        host.RunFrame(Dt(1), p);
        EXPECT_EQ(TerminalFor(host.ledger().history(), 2)->status, EdgeStatus::Cancelled);
        EXPECT_EQ(TerminalFor(host.ledger().history(), 2)->reason, EdgeReason::ExplicitCancel);
        EXPECT_EQ(TerminalFor(host.ledger().history(), 3)->status, EdgeStatus::Started);
        EXPECT_EQ(TerminalFor(host.ledger().history(), 1), nullptr); // reload still waits
        ASSERT_EQ(host.ledger().state().ledger.queue.size(), 1u);
        EXPECT_EQ(host.ledger().state().ledger.queue[0].edge.sequence, 1u);
        // Nothing to cancel is a refusal, not a surprise cancellation.
        PollInput again = Poll();
        BodyEdge nothing = Edge(verbs::kCore, verbs::kCancel);
        nothing.addressed = 2;
        again.edges = {nothing};
        host.RunFrame(Dt(1), again);
        const EdgeReceipt* r = TerminalFor(host.ledger().history(), 4);
        ASSERT_NE(r, nullptr);
        EXPECT_EQ(r->reason, EdgeReason::NoCancelTarget);
        EXPECT_EQ(host.ledger().state().ledger.queue.size(), 1u);
    }
}

void UnsupportedAndHostRefusedEdgesAreTerminal() {
    SCOPED_TRACE("refusals");
    VerbSupport support;
    constexpr int kReloadIndex = VerbIndex(verbs::kHandling, verbs::kReload);
    static_assert(kReloadIndex >= 0 && kReloadIndex < 64, "reload must have a dense verb index");
    support.core_handling_mask = ~(1ull << static_cast<unsigned>(kReloadIndex));
    BodyStepHost host(kAvatar, support);
    host.legality = [](const LegalityQuery& q) {
        return q.queued.edge.verb == verbs::kStanceStep ? LegalityVerdict::Refuse(42)
                                                        : LegalityVerdict::Start();
    };
    PollInput p = Poll();
    p.edges = {
        Edge(verbs::kHandling, verbs::kReload), Edge(verbs::kCore, verbs::kStanceStep), Jump()};
    const CaptureResult captured = host.capture().Capture(p);
    EXPECT_EQ(captured.accepted, 2u);
    ASSERT_EQ(captured.refused.size(), 1u);
    EXPECT_EQ(captured.refused[0].reason, EdgeReason::UnsupportedVerb);
    EXPECT_EQ(host.capture().next_edge_sequence(), 3u);
    host.RunFrame(Dt(2), Poll()); // one head per channel per tick: stance step, then jump
    const EdgeReceipt* refused = TerminalFor(host.ledger().history(), 1);
    ASSERT_NE(refused, nullptr);
    EXPECT_EQ(refused->status, EdgeStatus::Refused);
    EXPECT_EQ(refused->reason, EdgeReason::HostRefused);
    EXPECT_EQ(refused->host_code, 42);
    const EdgeReceipt* jumped = TerminalFor(host.ledger().history(), 2);
    ASSERT_NE(jumped, nullptr);
    EXPECT_EQ(jumped->status, EdgeStatus::Started);
    EXPECT_EQ(jumped->tick, 2u);

    // An unsupported verb reaching the authority is refused immediately.
    IntentLedger ledger(MakeInitialState(kAvatar), support);
    BodyEdge reload = Edge(verbs::kHandling, verbs::kReload, 1);
    ASSERT_EQ(ledger.Admit(Command(ledger.state(), 1, 1, {reload})).status, AdmitStatus::Accepted);
    const ResolvedTick tick = Step(ledger, Always(LegalityVerdict::Start()));
    ASSERT_EQ(Terminals(tick.receipts).size(), 1u);
    EXPECT_EQ(tick.receipts[0].reason, EdgeReason::UnsupportedVerb);
    EXPECT_TRUE(tick.started.empty());
    EXPECT_EQ(ledger.state().ledger.receipt_cursor, 1u);
}

void TieOrderIsFixed() {
    SCOPED_TRACE("tie order");
    BodyStepHost host(kAvatar);
    std::vector<std::uint32_t> order;
    host.legality = [&](const LegalityQuery& q) {
        order.push_back(q.queued.edge.sequence);
        return LegalityVerdict::Start();
    };
    BodyEdge grab = Edge(verbs::kHandling, verbs::kGrab);
    grab.target = kCreature;
    PollInput p = Poll();
    // seq 1 jump (motion), 2 grab (interaction, commitment), 3 guard (hands, defense),
    // 4 use (hands, commitment, behind guard in its channel).
    p.edges = {Jump(), grab, Edge(verbs::kHandling, verbs::kGuard), UseDown()};
    host.RunFrame(Dt(1), p);
    // Defense, then commitment, then motion; the second hands press waits its turn.
    EXPECT_EQ(order, (std::vector<std::uint32_t>{3, 2, 1}));
    order.clear();
    host.RunFrame(Dt(1), Poll());
    EXPECT_EQ(order, (std::vector<std::uint32_t>{4}));

    // Equal priority falls back to the lower edge sequence.
    BodyStepHost equal(kAvatar);
    std::vector<std::uint32_t> equal_order;
    equal.legality = [&](const LegalityQuery& q) {
        equal_order.push_back(q.queued.edge.sequence);
        return LegalityVerdict::Start();
    };
    PollInput q = Poll();
    q.edges = {grab, UseDown()};
    equal.RunFrame(Dt(1), q);
    EXPECT_EQ(equal_order, (std::vector<std::uint32_t>{1, 2}));
}

void ExactlyOneTerminalPerEdge() {
    SCOPED_TRACE("one terminal per unique edge");
    auto run = [] {
        BodyStepHost host(kAvatar);
        host.legality = [](const LegalityQuery& q) {
            switch (q.queued.edge.sequence % 4) {
                case 0:
                    return LegalityVerdict::Refuse(9);
                case 1:
                    return LegalityVerdict::Wait(); // runs out its window
                default:
                    return LegalityVerdict::Start();
            }
        };
        std::uint32_t issued = 0;
        for (int frame = 0; frame < 40; ++frame) {
            PollInput p = Poll(static_cast<std::int16_t>(frame * 100), 30000);
            if (frame % 3 == 0) {
                p.edges = {Jump(), Dismount()};
            } else if (frame % 3 == 1) {
                p.edges = {Edge(verbs::kHandling, verbs::kReload)};
            }
            host.RunFrame(
                Dt(1 + frame % 3), p, frame % 5 == 0 ? Delivery{{}, {}, true, true} : Delivery{});
        }
        for (int i = 0; i < 20; ++i) {
            host.RunFrame(Dt(1), Poll());
        }
        issued = host.capture().next_edge_sequence() - 1;
        return std::pair{std::move(host), issued};
    };
    auto [host, issued] = run();
    EXPECT_GT(issued, 20u);
    EXPECT_EQ(host.codec_failures(), 0);
    std::map<std::uint32_t, int> terminals;
    for (const EdgeReceipt& r : host.ledger().history()) {
        if (IsTerminal(r.status)) {
            ++terminals[r.sequence];
        }
    }
    EXPECT_EQ(terminals.size(), issued);
    for (const auto& [seq, count] : terminals) {
        EXPECT_EQ(count, 1) << "edge " << seq;
        EXPECT_GE(seq, 1u);
        EXPECT_LE(seq, issued);
    }
    EXPECT_EQ(host.ledger().state().ledger.receipt_cursor, issued);
    EXPECT_TRUE(host.ledger().state().ledger.terminal_ahead.empty());
    EXPECT_TRUE(host.ledger().state().ledger.queue.empty());
    EXPECT_EQ(host.capture().outstanding_edges(), 0u);

    // Repeating the run yields identical bytes and hashes at every tick.
    auto [again, ignored] = run();
    (void)ignored;
    ASSERT_EQ(again.records().size(), host.records().size());
    for (std::size_t i = 0; i < host.records().size(); ++i) {
        EXPECT_EQ(again.records()[i].state_hash, host.records()[i].state_hash) << i;
        EXPECT_EQ(again.records()[i].command_bytes, host.records()[i].command_bytes) << i;
    }
}

void EpochRenewalBeforeSequenceReuse() {
    SCOPED_TRACE("sequence exhaustion");
    IntentCapture capture(kAvatar, 7, 3, {}, 1, std::numeric_limits<std::uint32_t>::max());
    const SealResult sealed = capture.Seal(1, 2);
    EXPECT_EQ(sealed.status, SealStatus::RenewEpoch);
    EXPECT_TRUE(sealed.commands.empty());
    EXPECT_EQ(capture.next_command_sequence(), std::numeric_limits<std::uint32_t>::max());

    IntentCapture edges(kAvatar, 7, 3, {}, std::numeric_limits<std::uint32_t>::max(), 1);
    PollInput p = Poll();
    p.edges = {Jump()};
    const CaptureResult result = edges.Capture(p);
    EXPECT_EQ(result.accepted, 0u);
    ASSERT_EQ(result.refused.size(), 1u);
    EXPECT_EQ(edges.next_edge_sequence(), std::numeric_limits<std::uint32_t>::max());
}

TEST(BodyIntentLedger, SealRetryAndReceipts) {
    RefusedTickIsRetriedUnchanged();
    HoldsAndDeltasSurviveCatchUp();
    GapPolicy();
    GapAckIndependentOfEdges();
    SplitsMatchSingleStepReference();
    LateEdgesReplayOnlyInsideTheirWindow();
    ConflictingDuplicatesAreRejected();
    OverflowNeverEvictsAcceptedEdges();
    WindowIsLegalOnItsLastTickThenExpires();
    PressReleaseAndCancel();
    UnsupportedAndHostRefusedEdgesAreTerminal();
    TieOrderIsFixed();
    ExactlyOneTerminalPerEdge();
    EpochRenewalBeforeSequenceReuse();
}

} // namespace
