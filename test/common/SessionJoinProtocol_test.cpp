#include "luminumbra_common/net/SessionJoinProtocol.h"
#include "luminumbra_common/net/SessionProof.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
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
        EXPECT_FALSE(
            decode(SessionFrame(frame.begin(), frame.begin() + static_cast<std::ptrdiff_t>(size))))
            << size;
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
                                     .rock_kit = 15,
                                     .player = 12,
                                     .credential_number = 16,
                                     .nonce = Credential(),
                                     .completed_tick = 13,
                                     .completed_hash = 14};
    auto frame = EncodeSessionJoinRequest(request);
    ExpectExact(frame, With(&DecodeSessionJoinRequest));
    SessionJoinRequest request_out;
    ASSERT_TRUE(DecodeSessionJoinRequest(frame, request_out));
    EXPECT_EQ(request_out.fingerprint, 11u);
    EXPECT_EQ(request_out.rock_kit, 15u);
    EXPECT_EQ(request_out.player, 12u);
    EXPECT_EQ(request_out.credential_number, 16u);
    EXPECT_EQ(request_out.nonce, Credential());
    EXPECT_EQ(request_out.completed_tick, 13u);
    EXPECT_EQ(request_out.completed_hash, 14u);

    const SessionJoinAccept accept{.attempt = 1,
                                   .player = 2,
                                   .credential = Credential(),
                                   .credential_number = 17,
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
    EXPECT_EQ(accept_out.credential, Credential());
    EXPECT_EQ(accept_out.credential_number, 17u);

    // An accepted return also has the proof of the host.
    auto returning = accept;
    returning.returning = true;
    returning.proof.fill(0x55);
    frame = EncodeSessionJoinAccept(returning);
    ExpectExact(frame, With(&DecodeSessionJoinAccept));
    accept_out = {};
    ASSERT_TRUE(DecodeSessionJoinAccept(frame, accept_out));
    EXPECT_TRUE(accept_out.returning);
    EXPECT_EQ(accept_out.proof, returning.proof);
    EXPECT_EQ(accept_out.credential, Credential());
    returning.credential_number = 0;
    EXPECT_FALSE(DecodeSessionJoinAccept(EncodeSessionJoinAccept(returning), accept_out));

    frame = EncodeSessionChallenge(Credential());
    ExpectExact(frame, With(&DecodeSessionChallenge));
    SessionNonce nonce{};
    ASSERT_TRUE(DecodeSessionChallenge(frame, nonce));
    EXPECT_EQ(nonce, Credential());
    EXPECT_FALSE(DecodeSessionProof(frame, nonce));
    frame = EncodeSessionProof(Credential());
    ExpectExact(frame, With(&DecodeSessionProof));
    EXPECT_FALSE(DecodeSessionChallenge(frame, nonce));

    SessionSignature signature{};
    signature.fill(0x33);
    signature[63] = 0x44;
    frame = EncodeSessionSignature(signature);
    ExpectExact(frame, With(&DecodeSessionSignature));
    SessionSignature signature_out{};
    ASSERT_TRUE(DecodeSessionSignature(frame, signature_out));
    EXPECT_EQ(signature_out, signature);
    EXPECT_FALSE(DecodeSessionProof(frame, nonce));

    auto named = request;
    named.player = 0;
    named.credential_number = 0;
    named.identity = Credential();
    frame = EncodeSessionJoinRequest(named);
    ExpectExact(frame, With(&DecodeSessionJoinRequest));
    ASSERT_TRUE(DecodeSessionJoinRequest(frame, request_out));
    EXPECT_EQ(request_out.identity, Credential());
    named.player = 12;
    named.credential_number = 1;
    EXPECT_FALSE(DecodeSessionJoinRequest(EncodeSessionJoinRequest(named), request_out))
        << "a player returns with its credential or with its identity";

    for (const auto& [player, number] : {std::pair{12u, 0u}, std::pair{0u, 1u}}) {
        auto other = request;
        other.player = player;
        other.credential_number = number;
        EXPECT_FALSE(DecodeSessionJoinRequest(EncodeSessionJoinRequest(other), request_out));
    }

    // A new player says which character it wants to begin as. A returning player does not: its
    // character is the one the session already holds.
    auto raced = named;
    raced.player = 0;
    raced.credential_number = 0;
    raced.character = "dipsnout";
    frame = EncodeSessionJoinRequest(raced);
    ExpectExact(frame, With(&DecodeSessionJoinRequest));
    request_out = {};
    ASSERT_TRUE(DecodeSessionJoinRequest(frame, request_out));
    EXPECT_EQ(request_out.character, "dipsnout");
    EXPECT_EQ(request_out.identity, Credential());
    for (const auto& bad : {std::string(kMaxCharacterBytes + 1, 'a'),
                            std::string("Lowhead"),
                            std::string("low head"),
                            std::string("low-head")}) {
        auto other = raced;
        other.character = bad;
        EXPECT_FALSE(DecodeSessionJoinRequest(EncodeSessionJoinRequest(other), request_out)) << bad;
    }
    auto comes_back = request;
    comes_back.character = "lowhead";
    EXPECT_FALSE(DecodeSessionJoinRequest(EncodeSessionJoinRequest(comes_back), request_out))
        << "a comes_back player does not choose again";
    EXPECT_TRUE(ValidSessionCharacter(""));
    EXPECT_TRUE(ValidSessionCharacter("lowhead_2"));
    EXPECT_FALSE(ValidSessionCharacter("Lowhead"));

    frame = EncodeSessionLinkKey(Credential());
    ExpectExact(frame, With(&DecodeSessionLinkKey));
    SessionLinkKey key{};
    ASSERT_TRUE(DecodeSessionLinkKey(frame, key));
    EXPECT_EQ(key, Credential());
    frame = EncodeSessionHello({.version = kSessionJoinVersion, .key = Credential()});
    ExpectExact(frame, With(&DecodeSessionHello));
    SessionHello hello;
    ASSERT_TRUE(DecodeSessionHello(frame, hello));
    EXPECT_EQ(hello.version, kSessionJoinVersion);
    EXPECT_EQ(hello.key, Credential());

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

TEST(SessionJoinProtocolTest, ASignatureCoversTheWholeRequestAndTheConnection) {
    SessionCredential key = Credential();
    SessionJoinRequest request{.fingerprint = 11, .rock_kit = 15};
    request.nonce = Credential();
    request.identity = PublicIdentity(key);
    SessionProofContext context{.world = {.seed = 4, .preset = "islands"}};
    context.nonce.fill(6);
    context.link.fill(7);
    const auto signature = SignSession(key, request, context);
    EXPECT_TRUE(CheckSessionSignature(signature, request, context));
    const auto elsewhere = [&](const auto& change) {
        auto changed = context;
        change(changed);
        return !CheckSessionSignature(signature, request, changed);
    };
    EXPECT_TRUE(elsewhere([](auto& c) { ++c.nonce[31]; }));
    EXPECT_TRUE(elsewhere([](auto& c) { ++c.link[0]; }));
    EXPECT_TRUE(elsewhere([](auto& c) { ++c.world.seed; }));
    EXPECT_TRUE(elsewhere([](auto& c) { c.world.preset.pop_back(); }));
    EXPECT_EQ(PublicIdentity(key), request.identity);
    EXPECT_NE(request.identity, key);
    const auto refused = [&](const auto& change) {
        auto changed = request;
        change(changed);
        return !CheckSessionSignature(signature, changed, context);
    };
    EXPECT_TRUE(refused([](auto& r) { ++r.version; }));
    EXPECT_TRUE(refused([](auto& r) { ++r.fingerprint; }));
    EXPECT_TRUE(refused([](auto& r) { ++r.rock_kit; }));
    EXPECT_TRUE(refused([](auto& r) { ++r.nonce[31]; }));
    EXPECT_TRUE(refused([](auto& r) { ++r.completed_tick; }));
    EXPECT_TRUE(refused([](auto& r) { ++r.completed_hash; }));
    EXPECT_TRUE(refused([&](auto& r) { r.identity = PublicIdentity(context.nonce); }));
    EXPECT_TRUE(refused([](auto& r) { r.identity = {}; }));
    EXPECT_FALSE(CheckSessionSignature(signature, request, {}));
    for (const std::size_t at : {0u, 31u, 32u, 63u}) {
        auto changed = signature;
        changed[at] ^= 1;
        EXPECT_FALSE(CheckSessionSignature(changed, request, context)) << at;
    }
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

// Test cases 1 and 6 of RFC 4231.
TEST(SessionJoinProtocolTest, ARequestCarriesItsPackages) {
    SessionJoinRequest request{.version = kSessionJoinVersion, .fingerprint = 5};
    request.packages = {{"test.beta", 7}, {"test.alpha", 0x0102030405060708}};
    const auto frame = EncodeSessionJoinRequest(request);
    ExpectExact(frame, With(&DecodeSessionJoinRequest));
    SessionJoinRequest out;
    ASSERT_TRUE(DecodeSessionJoinRequest(frame, out));
    // The order is the load order, so it stays.
    EXPECT_EQ(out.packages, request.packages);

    const auto accepts = [&](std::vector<luminumbra::mods::PackageIdentity> packages) {
        request.packages = std::move(packages);
        return DecodeSessionJoinRequest(EncodeSessionJoinRequest(request), out);
    };
    EXPECT_FALSE(accepts({{"test.alpha", 0}}));
    EXPECT_FALSE(accepts({{"", 1}}));
    EXPECT_FALSE(accepts({{"Test alpha", 1}}));
    EXPECT_FALSE(accepts({{"test.alpha", 1}, {"test.alpha", 2}}));
    EXPECT_FALSE(accepts({{std::string(81, 'a'), 1}}));

    std::vector<luminumbra::mods::PackageIdentity> most;
    for (std::size_t i = 0; i < luminumbra::mods::PackageIdentity::kMaxCount; ++i)
        most.push_back({std::string(78, 'a') + std::to_string(10 + i), i + 1});
    EXPECT_TRUE(accepts(most));
    // A host refuses a larger first frame unread.
    EXPECT_LE(EncodeSessionJoinRequest(request).size(), kMaxSessionJoinRequestBytes);
    most.push_back({"one.more", 1});
    EXPECT_FALSE(accepts(most));
}

TEST(SessionJoinProtocolTest, APackageRefusalCarriesItsDetail) {
    SessionJoinRefusal refusal{};
    std::string detail;
    const auto decodes = [&](std::string_view text) {
        return DecodeSessionJoinRefuseDetail(
            EncodeSessionJoinRefuse(SessionJoinRefusal::Package, text), refusal, detail);
    };
    ASSERT_TRUE(decodes("Package 'x' differs."));
    EXPECT_EQ(refusal, SessionJoinRefusal::Package);
    EXPECT_EQ(detail, "Package 'x' differs.");
    EXPECT_TRUE(decodes(std::string(kMaxRefusalDetailBytes, 'a')));
    EXPECT_FALSE(decodes(std::string(kMaxRefusalDetailBytes + 1, 'a')));
    EXPECT_FALSE(decodes(""));
    // A host's text goes to the player's log.
    EXPECT_FALSE(decodes("line\nbreak"));
    ASSERT_TRUE(DecodeSessionJoinRefuseDetail(
        EncodeSessionJoinRefuse(SessionJoinRefusal::Full), refusal, detail));
    EXPECT_TRUE(detail.empty());
}

TEST(SessionJoinProtocolTest, ProofUsesHmacSha256) {
    const auto hex = [](std::size_t key, std::uint8_t fill, std::string_view text) {
        const std::vector<std::uint8_t> secret(key, fill), message(text.begin(), text.end());
        std::string out;
        for (const auto byte : HmacSha256(secret, message))
            for (const int shift : {4, 0})
                out += "0123456789abcdef"[byte >> shift & 15];
        return out;
    };
    EXPECT_EQ(hex(20, 0x0b, "Hi There"),
              "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7");
    EXPECT_EQ(hex(131, 0xaa, "Test Using Larger Than Block-Size Key - Hash Key First"),
              "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
}

TEST(SessionJoinProtocolTest, ProofCoversTheWholeRequestAndItsSide) {
    const SessionJoinRequest request{.fingerprint = 1,
                                     .player = 2,
                                     .credential_number = 5,
                                     .nonce = Credential(),
                                     .completed_tick = 3};
    SessionProofContext context{.world = {.seed = 4, .preset = "islands"}};
    const auto prove = [&](const SessionJoinRequest& r) {
        return ProveSession(Credential(), SessionProofSide::Player, r, context);
    };
    const auto proof = prove(request);
    EXPECT_TRUE(SameProof(proof, prove(request)));
    EXPECT_FALSE(
        SameProof(proof, ProveSession(Credential(), SessionProofSide::Host, request, context)));
    EXPECT_FALSE(SameProof(proof, ProveSession({}, SessionProofSide::Player, request, context)));
    for (int field = 0; field < 6; ++field) {
        auto other = request;
        if (field == 0)
            ++other.fingerprint;
        else if (field == 1)
            ++other.player;
        else if (field == 2)
            ++other.nonce[31];
        else if (field == 4)
            ++other.credential_number;
        else if (field == 3)
            ++other.completed_tick;
        else
            ++other.completed_hash;
        EXPECT_FALSE(SameProof(proof, prove(other))) << field;
    }
    const auto original = context;
    context.nonce[0] = 1;
    EXPECT_FALSE(SameProof(proof, prove(request)));
    context = original;
    context.link[0] = 1;
    EXPECT_FALSE(SameProof(proof, prove(request)));
    context = original;
    ++context.world.seed;
    EXPECT_FALSE(SameProof(proof, prove(request)));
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

TEST(SessionJoinProtocol, AWorldIsAskedForAndDescribed) {
    ExpectExact(EncodeSessionAsk(),
                [](const SessionFrame& frame) { return DecodeSessionAsk(frame); });
    const SessionWorldInfo world{.version = 7, .seed = 0x0102030405060708ull, .preset = "islands"};
    const auto frame = EncodeSessionWorld(world);
    SessionWorldInfo out;
    ExpectExact(frame, [&](const SessionFrame& bytes) { return DecodeSessionWorld(bytes, out); });
    ASSERT_TRUE(DecodeSessionWorld(frame, out));
    EXPECT_EQ(out.version, world.version);
    EXPECT_EQ(out.seed, world.seed);
    EXPECT_EQ(out.preset, world.preset);

    EXPECT_TRUE(EncodeSessionWorld({.preset = ""}).empty());
    EXPECT_TRUE(EncodeSessionWorld({.preset = "a\nb"}).empty());
    EXPECT_TRUE(EncodeSessionWorld({.preset = std::string(kMaxWorldPresetBytes + 1, 'a')}).empty());
    // The same rules hold for bytes that this encoder never writes.
    auto control = frame;
    control.back() = 7;
    EXPECT_FALSE(DecodeSessionWorld(control, out));
    auto longer = EncodeSessionWorld({.preset = std::string(kMaxWorldPresetBytes, 'a')});
    longer.push_back('a');
    ++longer[1];
    ++longer[5 + 2 + 8];
    EXPECT_FALSE(DecodeSessionWorld(longer, out));
}
} // namespace
