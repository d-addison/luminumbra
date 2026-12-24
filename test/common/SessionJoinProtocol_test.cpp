#include "luminumbra_common/net/SessionJoinProtocol.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <span>
#include <vector>

namespace {
using namespace Luminumbra::Net;

SessionCredential Credential() {
    SessionCredential credential{};
    for (std::size_t i = 0; i < credential.size(); ++i)
        credential[i] = static_cast<std::uint8_t>(i * 7 + 1);
    return credential;
}

SessionTickFrame Tick() {
    SessionTickFrame frame;
    frame.verify = true;
    frame.record.tick = 0x0102030405060708ull;
    frame.record.events = {{SessionEventKind::Activate, 2, 1, {9, 8, 7}},
                           {SessionEventKind::Depart, 5, 3, {}}};
    frame.record.inputs = {{1, {1, 2, 3, 4}}, {2, {}}};
    return frame;
}

// Every shorter frame, one extra byte, and a wrong length or tag must refuse.
template<typename Decode>
void ExpectExact(const SessionFrame& frame, const Decode& decode) {
    ASSERT_FALSE(frame.empty());
    ASSERT_TRUE(decode(frame));
    for (std::size_t size = 0; size < frame.size(); ++size)
        EXPECT_FALSE(decode(SessionFrame(frame.begin(), frame.begin() + size))) << size;
    auto changed = frame;
    changed.push_back(0);
    EXPECT_FALSE(decode(changed));
    for (const std::size_t at : {0u, 1u, 4u}) {
        changed = frame;
        changed[at] ^= 0x40;
        EXPECT_FALSE(decode(changed)) << at;
    }
}

template<typename Message>
auto With(bool (*decode)(std::span<const std::uint8_t>, Message&)) {
    return [decode](const SessionFrame& frame) {
        Message message;
        return decode(frame, message);
    };
}

TEST(SessionJoinProtocolTest, EveryMessageRoundTripsAndRefusesOtherLengths) {
    const SessionJoinRequest request{.fingerprint = 11,
                                     .player = 12,
                                     .credential = Credential(),
                                     .completed_tick = 13,
                                     .completed_hash = 14};
    auto frame = EncodeSessionJoinRequest(request);
    ExpectExact(frame, With(&DecodeSessionJoinRequest));
    SessionJoinRequest request_out;
    ASSERT_TRUE(DecodeSessionJoinRequest(frame, request_out));
    EXPECT_EQ(request_out.fingerprint, 11u);
    EXPECT_EQ(request_out.player, 12u);
    EXPECT_EQ(request_out.credential, Credential());
    EXPECT_EQ(request_out.completed_tick, 13u);
    EXPECT_EQ(request_out.completed_hash, 14u);

    const SessionJoinAccept accept{.attempt = 1,
                                   .player = 2,
                                   .credential = Credential(),
                                   .base_tick = 3,
                                   .checkpoint_bytes = 4,
                                   .piece_bytes = 5,
                                   .checkpoint_digest = 6};
    frame = EncodeSessionJoinAccept(accept);
    ExpectExact(frame, With(&DecodeSessionJoinAccept));
    SessionJoinAccept accept_out;
    ASSERT_TRUE(DecodeSessionJoinAccept(frame, accept_out));
    EXPECT_EQ(accept_out.base_tick, 3u);
    EXPECT_EQ(accept_out.checkpoint_digest, 6u);

    ExpectExact(EncodeSessionJoinRefuse(SessionJoinRefusal::Full), With(&DecodeSessionJoinRefuse));
    ExpectExact(EncodeSessionPieceAck({7, 8}), With(&DecodeSessionPieceAck));
    ExpectExact(EncodeSessionTickAck({7, 8, std::nullopt}), With(&DecodeSessionTickAck));
    ExpectExact(EncodeSessionTickAck({7, 8, 9}), With(&DecodeSessionTickAck));
    ExpectExact(EncodeSessionLeave(), &DecodeSessionLeave);

    frame = EncodeSessionTick(Tick());
    ExpectExact(frame, With(&DecodeSessionTick));
    SessionTickFrame tick;
    ASSERT_TRUE(DecodeSessionTick(frame, tick));
    EXPECT_TRUE(tick.verify);
    EXPECT_EQ(tick.record.tick, 0x0102030405060708ull);
    ASSERT_EQ(tick.record.events.size(), 2u);
    EXPECT_EQ(tick.record.events[0].spawn, (std::vector<std::uint8_t>{9, 8, 7}));
    EXPECT_EQ(tick.record.events[1].kind, SessionEventKind::Depart);
    ASSERT_EQ(tick.record.inputs.size(), 2u);
    EXPECT_EQ(tick.record.inputs[0].bytes, (std::vector<std::uint8_t>{1, 2, 3, 4}));

    const std::vector<std::uint8_t> payload{1, 2, 3};
    SessionJoinPiece piece;
    ASSERT_TRUE(DecodeSessionJoinPiece(EncodeSessionJoinPiece(1, 2, payload), piece));
    EXPECT_EQ(piece.index, 2u);
    EXPECT_EQ(piece.bytes, payload);
    SessionInputMsg input;
    ASSERT_TRUE(DecodeSessionInput(EncodeSessionInput({3, 4, payload}), input));
    EXPECT_EQ(input.epoch, 3u);
    EXPECT_EQ(input.sequence, 4u);
    EXPECT_EQ(input.bytes, payload);
}

TEST(SessionJoinProtocolTest, AnotherVersionKeepsOnlyItsNumber) {
    auto frame = EncodeSessionJoinRequest({.version = kSessionJoinVersion + 1, .fingerprint = 5});
    frame.resize(9);
    frame[1] = 4;
    SessionJoinRequest request;
    ASSERT_TRUE(DecodeSessionJoinRequest(frame, request));
    EXPECT_EQ(request.version, kSessionJoinVersion + 1);
    EXPECT_EQ(request.fingerprint, 0u);
    frame[5] = kSessionJoinVersion;
    frame[6] = 0;
    EXPECT_FALSE(DecodeSessionJoinRequest(frame, request));
}

TEST(SessionJoinProtocolTest, RefusesOversizedAndInvalidFields) {
    const std::vector<std::uint8_t> most(kMaxJoinPieceBytes);
    const std::vector<std::uint8_t> more(kMaxJoinPieceBytes + 1);
    SessionJoinPiece piece;
    EXPECT_TRUE(DecodeSessionJoinPiece(EncodeSessionJoinPiece(1, 0, most), piece));
    EXPECT_FALSE(DecodeSessionJoinPiece(EncodeSessionJoinPiece(1, 0, more), piece));
    EXPECT_FALSE(DecodeSessionJoinPiece(EncodeSessionJoinPiece(1, 0, {}), piece));

    SessionInputMsg input;
    EXPECT_TRUE(EncodeSessionInput({1, 1, std::vector<std::uint8_t>(257)}).empty());
    auto frame = EncodeSessionInput({1, 1, std::vector<std::uint8_t>(256)});
    ASSERT_TRUE(DecodeSessionInput(frame, input));
    frame.push_back(0);
    const auto size = static_cast<std::uint32_t>(frame.size() - 5);
    for (unsigned i = 0; i < 4; ++i)
        frame[1 + i] = static_cast<std::uint8_t>(size >> (8 * i));
    EXPECT_FALSE(DecodeSessionInput(frame, input));

    const auto accepts = [](SessionJoinAccept accept) {
        SessionJoinAccept out;
        return DecodeSessionJoinAccept(EncodeSessionJoinAccept(accept), out);
    };
    const SessionJoinAccept good{
        .attempt = 1, .player = 2, .checkpoint_bytes = 4, .piece_bytes = 5};
    EXPECT_TRUE(accepts(good));
    auto bad = good;
    bad.checkpoint_bytes = kMaxJoinCheckpointBytes + 1;
    EXPECT_FALSE(accepts(bad));
    bad = good;
    bad.piece_bytes = 0;
    EXPECT_FALSE(accepts(bad));
    bad.piece_bytes = kMaxJoinPieceBytes + 1;
    EXPECT_FALSE(accepts(bad));
    bad = good;
    bad.attempt = 0;
    EXPECT_FALSE(accepts(bad));

    SessionJoinRefusal refusal{};
    EXPECT_FALSE(
        DecodeSessionJoinRefuse(EncodeSessionJoinRefuse(SessionJoinRefusal::None), refusal));
    EXPECT_FALSE(DecodeSessionJoinRefuse(
        EncodeSessionJoinRefuse(static_cast<SessionJoinRefusal>(200)), refusal));
}

TEST(SessionJoinProtocolTest, TickRecordsAreOrderedAndBounded) {
    const auto refused = [](const auto& change) {
        auto frame = Tick();
        change(frame.record);
        return EncodeSessionTick(frame).empty();
    };
    EXPECT_FALSE(refused([](SessionTickRecord&) {}));
    EXPECT_TRUE(refused([](SessionTickRecord& record) { record.tick = 0; }));
    EXPECT_TRUE(refused([](SessionTickRecord& record) { record.events[1].player = 2; }));
    EXPECT_TRUE(refused([](SessionTickRecord& record) { record.inputs[1].player = 1; }));
    EXPECT_TRUE(refused([](SessionTickRecord& record) { record.events[0].epoch = 0; }));
    EXPECT_TRUE(refused([](SessionTickRecord& record) { record.events[1].spawn = {1}; }));
    EXPECT_TRUE(refused([](SessionTickRecord& record) { record.events[0].spawn.resize(65); }));
    EXPECT_TRUE(refused([](SessionTickRecord& record) { record.inputs[0].bytes.resize(257); }));
    EXPECT_TRUE(refused([](SessionTickRecord& record) {
        record.events[0].kind = static_cast<SessionEventKind>(9);
    }));

    SessionTickFrame full;
    full.record.tick = 1;
    for (std::uint64_t player = 1; player <= kMaxSessionPlayers; ++player) {
        full.record.events.push_back(
            {SessionEventKind::Activate, player, 1, std::vector<std::uint8_t>(kMaxSpawnBytes)});
        full.record.inputs.push_back({player, std::vector<std::uint8_t>(kMaxSessionInputBytes)});
    }
    const auto frame = EncodeSessionTick(full);
    ASSERT_FALSE(frame.empty());
    EXPECT_LE(frame.size(), kMaxTickRecordBytes);
    SessionTickFrame out;
    EXPECT_TRUE(DecodeSessionTick(frame, out));
    full.record.inputs.push_back({kMaxSessionPlayers + 1, {}});
    EXPECT_TRUE(EncodeSessionTick(full).empty());

    // The same rules hold for bytes that this encoder never writes.
    auto swapped = EncodeSessionTick(Tick());
    swapped[5 + 1 + 8 + 2 + 1] = 6;
    EXPECT_FALSE(DecodeSessionTick(swapped, out));
}
} // namespace
