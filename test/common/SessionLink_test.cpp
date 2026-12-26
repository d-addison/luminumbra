#include "../support/SessionJoinLink.h"

#include "luminumbra_common/net/SessionLink.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <vector>

namespace Luminumbra::Net {
// Moves a link to the end of its numbers, which no test can reach by sending.
struct SessionCipherTestPeer {
    static void SetSent(SessionLink& link, std::uint64_t sent) {
        if (!link.m_cipher)
            throw std::logic_error("the link has no cipher yet");
        link.m_cipher->m_sent = sent;
    }
};
} // namespace Luminumbra::Net

namespace {
using namespace Luminumbra::Net;
using Luminumbra::TestSupport::LinkEnd;
using Luminumbra::TestSupport::LinkState;

using Frames = std::vector<SessionFrame>;

constexpr int kHost = 0;
constexpr int kPlayer = 1;

// Accepts frames until it is told to be full, as a queue does.
class NarrowEnd final : public ILockstepTransport {
public:
    explicit NarrowEnd(std::shared_ptr<LinkState> state)
        : m_end(std::move(state), kPlayer) {}
    bool SendFrame(const std::vector<std::uint8_t>& frame, FrameDelivery = {}) override {
        if (full)
            refused.push_back(frame);
        return !full && m_end.SendFrame(frame);
    }
    bool TryReceiveFrame(std::vector<std::uint8_t>& out) override {
        return m_end.TryReceiveFrame(out);
    }
    [[nodiscard]] bool IsPeerConnected() const override {
        return m_end.IsPeerConnected();
    }
    void Close() override {
        m_end.Close();
    }
    bool full = false;
    Frames refused;

private:
    LinkEnd m_end;
};

struct Pair {
    std::shared_ptr<LinkState> state = std::make_shared<LinkState>();
    std::unique_ptr<SessionLink> host;
    std::unique_ptr<SessionLink> player;

    explicit Pair(bool ordered = true) {
        // Without a delay, but the link does not promise the order any more.
        state->faults.jitter = ordered ? 0 : 1;
        host = std::make_unique<SessionLink>(std::make_shared<LinkEnd>(state, kHost),
                                             SessionProofSide::Host);
        player = std::make_unique<SessionLink>(std::make_shared<LinkEnd>(state, kPlayer),
                                               SessionProofSide::Player);
    }
    void Meet() {
        player->Greet();
        Later();
        EXPECT_TRUE(Read(*host).empty());
        Later();
        EXPECT_TRUE(Read(*player).empty());
        EXPECT_TRUE(host->sealed() && player->sealed());
    }
    void Later() {
        state->now += 10;
    }
    Frames Read(SessionLink& link) {
        Frames frames;
        SessionFrame frame;
        while (link.TryReceiveFrame(frame))
            frames.push_back(frame);
        return frames;
    }
    // Takes the frames off the way to the host.
    Frames Take() {
        Frames frames;
        for (auto& pending : state->queues[kPlayer])
            frames.push_back(std::move(pending.bytes));
        state->queues[kPlayer].clear();
        return frames;
    }
    void Put(const SessionFrame& frame) {
        state->queues[kPlayer].push_back({state->now, ++state->order, frame});
    }
};

SessionFrame Input(std::uint8_t value) {
    return EncodeSessionInput({1, value, {value, 0xAB, 0xCD, 0xEF, 0x12, 0x34, 0x56, 0x78}});
}

TEST(SessionLinkTest, CarriesFramesThatNobodyElseCanRead) {
    Pair pair;
    pair.Meet();
    EXPECT_EQ(pair.host->binding(), pair.player->binding());
    EXPECT_NE(pair.host->binding(), SessionBinding{});
    ASSERT_TRUE(pair.player->SendFrame(Input(1)));
    ASSERT_TRUE(pair.player->SendFrame(Input(1)));
    ASSERT_TRUE(pair.host->SendFrame(Input(1)));
    EXPECT_EQ(pair.Read(*pair.host), (Frames{Input(1), Input(1)}));
    EXPECT_EQ(pair.Read(*pair.player), Frames{Input(1)});

    const auto& up = pair.state->sent[kPlayer];
    const auto& down = pair.state->sent[kHost];
    ASSERT_EQ(up.size(), 3u);
    ASSERT_EQ(down.size(), 2u);
    EXPECT_NE(up[1], up[2]) << "the same frame looks different every time";
    EXPECT_NE(up[1], down[1]) << "each direction has its own key";
    const std::vector<std::uint8_t> content{0xAB, 0xCD, 0xEF, 0x12, 0x34, 0x56, 0x78};
    for (const auto* side : {&up, &down})
        for (const auto& frame : *side)
            EXPECT_TRUE(std::ranges::search(frame, content).empty());
    EXPECT_EQ(up[1].size(), Input(1).size() + kSessionSealBytes);

    Pair other;
    other.Meet();
    EXPECT_NE(other.host->binding(), pair.host->binding());
}

TEST(SessionLinkTest, AFrameFromAnotherDirectionOrConnectionIsRefused) {
    Pair pair, other;
    pair.Meet();
    other.Meet();
    ASSERT_TRUE(pair.host->SendFrame(Input(1)));
    pair.Put(pair.state->sent[kHost].back());
    EXPECT_TRUE(pair.Read(*pair.host).empty());
    EXPECT_FALSE(pair.host->IsPeerConnected());

    Pair third;
    third.Meet();
    ASSERT_TRUE(other.player->SendFrame(Input(1)));
    third.Put(other.state->sent[kPlayer].back());
    EXPECT_TRUE(third.Read(*third.host).empty());
    EXPECT_FALSE(third.host->IsPeerConnected());
}

TEST(SessionLinkTest, AChangedOrShortenedFrameEndsTheLink) {
    const auto sealed_size = Input(1).size() + kSessionSealBytes;
    for (std::size_t at = 0; at < sealed_size; ++at) {
        for (const bool cut : {false, true}) {
            SCOPED_TRACE(testing::Message() << at << " " << cut);
            Pair pair;
            pair.Meet();
            ASSERT_TRUE(pair.player->SendFrame(Input(1)));
            auto frames = pair.Take();
            ASSERT_EQ(frames.size(), 1u);
            ASSERT_EQ(frames[0].size(), sealed_size);
            if (cut)
                frames[0].resize(at);
            else
                frames[0][at] ^= 1;
            pair.Put(frames[0]);
            EXPECT_TRUE(pair.Read(*pair.host).empty());
            EXPECT_FALSE(pair.host->IsPeerConnected());
            EXPECT_FALSE(pair.host->SendFrame(Input(2)));
        }
    }
}

TEST(SessionLinkTest, AnOrderedLinkTakesOnlyTheNextFrame) {
    for (const int what : {0, 1, 2}) {
        SCOPED_TRACE(what);
        Pair pair;
        pair.Meet();
        for (const std::uint8_t value : {1, 2, 3})
            ASSERT_TRUE(pair.player->SendFrame(Input(value)));
        const auto frames = pair.Take();
        ASSERT_EQ(frames.size(), 3u);
        pair.Put(frames[0]);
        // Repeated, left out, or swapped.
        pair.Put(frames[what == 0 ? 0 : 2]);
        pair.Put(frames[1]);
        EXPECT_EQ(pair.Read(*pair.host), Frames{Input(1)});
        EXPECT_FALSE(pair.host->IsPeerConnected());
    }
}

TEST(SessionLinkTest, AnUnorderedLinkTakesEachFrameOnce) {
    Pair pair(false);
    pair.Meet();
    Frames frames;
    for (int i = 0; i < 1100; ++i)
        ASSERT_TRUE(pair.player->SendFrame(Input(static_cast<std::uint8_t>(i % 200))));
    frames = pair.Take();
    ASSERT_EQ(frames.size(), 1100u);
    const auto read = [&](std::size_t at) {
        pair.Put(frames[at]);
        return pair.Read(*pair.host).size();
    };
    EXPECT_EQ(read(2), 1u);
    EXPECT_EQ(read(0), 1u) << "late, but new";
    EXPECT_EQ(read(0), 0u);
    EXPECT_EQ(read(2), 0u);
    EXPECT_EQ(read(1099), 1u);
    EXPECT_EQ(read(1), 0u) << "too late to know";
    EXPECT_EQ(read(1098), 1u);
    EXPECT_EQ(read(1098), 0u);
    frames[1097][20] ^= 1;
    EXPECT_EQ(read(1097), 0u);
    frames[1097][20] ^= 1;
    EXPECT_EQ(read(1097), 1u) << "a false copy does not use up the number";
    EXPECT_TRUE(pair.host->IsPeerConnected());
}

TEST(SessionLinkTest, AKeyThatGivesEverybodyTheSameSecretIsRefused) {
    // 0 and 1 are points of low order.
    for (const std::uint8_t low : {0, 1}) {
        SessionLinkKey key{};
        key[0] = low;
        {
            const auto state = std::make_shared<LinkState>();
            SessionLink host(std::make_shared<LinkEnd>(state, kHost), SessionProofSide::Host);
            LinkEnd peer(state, kPlayer);
            ASSERT_TRUE(peer.SendFrame(EncodeSessionHello({.key = key})));
            SessionFrame frame;
            EXPECT_FALSE(host.TryReceiveFrame(frame));
            EXPECT_FALSE(host.sealed());
            EXPECT_FALSE(host.IsPeerConnected());
        }
        const auto state = std::make_shared<LinkState>();
        SessionLink player(std::make_shared<LinkEnd>(state, kPlayer), SessionProofSide::Player);
        LinkEnd peer(state, kHost);
        player.Greet();
        ASSERT_TRUE(peer.SendFrame(EncodeSessionLinkKey(key)));
        SessionFrame frame;
        EXPECT_FALSE(player.TryReceiveFrame(frame));
        EXPECT_FALSE(player.sealed());
        EXPECT_FALSE(player.IsPeerConnected());
    }
}

TEST(SessionLinkTest, ThereIsNoWayBackToPlainFrames) {
    // Before the link is sealed, nothing about a player leaves.
    Pair fresh;
    EXPECT_FALSE(fresh.player->SendFrame(Input(1)));
    EXPECT_FALSE(fresh.player->SendFrame(EncodeSessionJoinRequest({})));
    EXPECT_FALSE(fresh.host->SendFrame(EncodeSessionJoinAccept({})));
    EXPECT_TRUE(fresh.state->sent[kPlayer].empty() && fresh.state->sent[kHost].empty());

    // A player takes no plain frame but an answer about the world or a refusal.
    for (const auto& frame : {EncodeSessionJoinAccept({.attempt = 1, .player = 2}),
                              EncodeSessionChallenge({}),
                              Input(1)}) {
        Pair pair;
        pair.player->Greet();
        LinkEnd raw(pair.state, kHost);
        ASSERT_TRUE(raw.SendFrame(frame));
        EXPECT_TRUE(pair.Read(*pair.player).empty());
        EXPECT_FALSE(pair.player->IsPeerConnected());
    }

    // After that not even these.
    for (const int side : {kHost, kPlayer}) {
        Pair pair;
        pair.Meet();
        auto& reader = side == kHost ? *pair.host : *pair.player;
        LinkEnd raw(pair.state, 1 - side);
        ASSERT_TRUE(raw.SendFrame(EncodeSessionJoinRefuse(SessionJoinRefusal::Version)));
        EXPECT_TRUE(pair.Read(reader).empty());
        EXPECT_FALSE(reader.IsPeerConnected());
    }
}

TEST(SessionLinkTest, ASecondOpeningCannotChangeTheKeys) {
    Pair pair;
    pair.player->Greet();
    pair.player->Greet();
    pair.Meet();
    EXPECT_EQ(pair.host->binding(), pair.player->binding()) << "a repeated opening is harmless";
    LinkEnd raw(pair.state, kPlayer);
    ASSERT_TRUE(raw.SendFrame(EncodeSessionHello({.key = {9}})));
    EXPECT_TRUE(pair.Read(*pair.host).empty());
    EXPECT_FALSE(pair.host->IsPeerConnected());
}

TEST(SessionLinkTest, AnotherVersionIsNamedAndNotSealed) {
    Pair pair;
    LinkEnd raw(pair.state, kPlayer);
    const auto hello = EncodeSessionHello({.version = kSessionJoinVersion - 1, .key = {9}});
    ASSERT_TRUE(raw.SendFrame(hello));
    EXPECT_EQ(pair.Read(*pair.host), Frames{hello});
    EXPECT_FALSE(pair.host->sealed());
    EXPECT_TRUE(pair.state->sent[kHost].empty());
}

// Red: a frame that the queue refused is sealed again and leaves a gap in the numbers.
TEST(SessionLinkTest, AFullQueueLosesNoNumber) {
    const auto state = std::make_shared<LinkState>();
    const auto narrow = std::make_shared<NarrowEnd>(state);
    SessionLink player(narrow, SessionProofSide::Player);
    SessionLink host(std::make_shared<LinkEnd>(state, kHost), SessionProofSide::Host);
    SessionFrame frame;
    player.Greet();
    EXPECT_FALSE(host.TryReceiveFrame(frame));
    EXPECT_FALSE(player.TryReceiveFrame(frame));
    narrow->full = true;
    EXPECT_TRUE(player.SendFrame(Input(1))) << "the link keeps this one";
    EXPECT_FALSE(player.SendFrame(Input(2)));
    ASSERT_GE(narrow->refused.size(), 2u);
    EXPECT_EQ(std::ranges::count(narrow->refused, narrow->refused[0]),
              static_cast<std::ptrdiff_t>(narrow->refused.size()))
        << "two frames must never share a number";
    narrow->full = false;
    EXPECT_TRUE(player.SendFrame(Input(3)));
    ASSERT_TRUE(host.TryReceiveFrame(frame));
    EXPECT_EQ(frame, Input(1));
    ASSERT_TRUE(host.TryReceiveFrame(frame));
    EXPECT_EQ(frame, Input(3));
    EXPECT_TRUE(host.IsPeerConnected());
}

// Anybody can put a plain frame on a link without an order. It must not cut the player off.
TEST(SessionLinkTest, APlainFrameOnASealedUnorderedLinkIsDropped) {
    for (const int side : {kHost, kPlayer}) {
        Pair pair(false);
        pair.Meet();
        auto& reader = side == kHost ? *pair.host : *pair.player;
        auto& writer = side == kHost ? *pair.player : *pair.host;
        LinkEnd raw(pair.state, 1 - side);
        ASSERT_TRUE(raw.SendFrame(EncodeSessionJoinRefuse(SessionJoinRefusal::Version)));
        ASSERT_TRUE(raw.SendFrame(EncodeSessionHello({.key = {9}})));
        ASSERT_TRUE(writer.SendFrame(Input(1)));
        pair.Later();
        EXPECT_EQ(pair.Read(reader), Frames{Input(1)});
        EXPECT_TRUE(reader.IsPeerConnected());
    }
}

TEST(SessionLinkTest, AFrameOverTheLimitEndsTheLink) {
    const auto exact = Input(1).size() + kSessionSealBytes;
    for (const bool ordered : {true, false}) {
        SCOPED_TRACE(ordered);
        Pair pair(ordered);
        pair.Meet();
        pair.host->LimitReceiveFrames(exact);
        ASSERT_TRUE(pair.player->SendFrame(Input(1)));
        pair.Later();
        EXPECT_EQ(pair.Read(*pair.host), Frames{Input(1)});
        ASSERT_TRUE(
            pair.player->SendFrame(EncodeSessionJoinPiece(1, 0, std::vector<std::uint8_t>(exact))));
        pair.Later();
        EXPECT_TRUE(pair.Read(*pair.host).empty());
        EXPECT_FALSE(pair.host->IsPeerConnected());
    }
    // The same for a peer that never opens the link.
    Pair fresh;
    fresh.host->LimitReceiveFrames(exact);
    fresh.Put(SessionFrame(exact + 1));
    EXPECT_TRUE(fresh.Read(*fresh.host).empty());
    EXPECT_FALSE(fresh.host->IsPeerConnected());
}

TEST(SessionLinkTest, TheLinkBelowGetsTheLimitToo) {
    const auto state = std::make_shared<LinkState>();
    const auto end = std::make_shared<LinkEnd>(state, kHost);
    SessionLink host(end, SessionProofSide::Host);
    host.LimitReceiveFrames(77);
    EXPECT_EQ(end->frame_limit, 77u);
}

// Red: the number starts again at zero, and two frames share a nonce.
TEST(SessionLinkTest, ALinkThatUsedEveryNumberEnds) {
    Pair pair;
    pair.Meet();
    constexpr auto kLast = std::numeric_limits<std::uint64_t>::max();
    SessionCipherTestPeer::SetSent(*pair.player, kLast - 1);
    EXPECT_TRUE(pair.player->SendFrame(Input(1)));
    const auto sent = pair.state->sent[kPlayer].size();
    EXPECT_FALSE(pair.player->SendFrame(Input(2)));
    EXPECT_FALSE(pair.player->IsPeerConnected());
    EXPECT_EQ(pair.state->sent[kPlayer].size(), sent);
}

// Prints what encryption costs. It is no limit, because test machines differ.
TEST(SessionLinkTest, MeasuresTheCostOfAFrame) {
    for (const std::size_t size : {64u, 1024u, 65536u}) {
        Pair pair;
        pair.Meet();
        const auto frame = EncodeSessionJoinPiece(1, 0, std::vector<std::uint8_t>(size));
        constexpr int kFrames = 500;
        SessionFrame out;
        const auto began = std::chrono::steady_clock::now();
        for (int i = 0; i < kFrames; ++i) {
            ASSERT_TRUE(pair.player->SendFrame(frame));
            ASSERT_TRUE(pair.host->TryReceiveFrame(out));
        }
        const std::chrono::duration<double, std::micro> spent =
            std::chrono::steady_clock::now() - began;
        EXPECT_EQ(out, frame);
        std::cout << size << " bytes: " << spent.count() / kFrames
                  << " us to seal and open one frame\n";
    }
}
} // namespace
