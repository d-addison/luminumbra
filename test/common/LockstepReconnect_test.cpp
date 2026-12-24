// A lockstep session whose link is lost and replaced (LockstepConfig::reconnect).

#include "../support/SessionJoinLink.h"
#include "../support/UniqueTempPath.h"
#include "luminumbra_common/net/LockstepResume.h"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace Luminumbra::Net;
using Luminumbra::TestSupport::LinkEnd;
using Luminumbra::TestSupport::LinkFaults;
using Luminumbra::TestSupport::LinkState;

// The hash depends on every input ever applied, so a lost, repeated or changed input shows.
struct Peer {
    std::uint32_t id = 0;
    std::uint64_t state = 1;
    std::uint64_t ticks = 0;
    std::uint64_t wrong_from = 0;
    std::map<std::uint64_t, int> collected;
    std::map<std::uint64_t, std::string> hashes;
    std::unique_ptr<LockstepSession> session;
    TickOutcome last = TickOutcome::WaitingForPeer;

    static std::vector<std::uint8_t> Collect(std::uint64_t tick, void* user) {
        auto& peer = *static_cast<Peer*>(user);
        ++peer.collected[tick];
        return {static_cast<std::uint8_t>(tick * 31 + peer.id * 7),
                static_cast<std::uint8_t>(peer.collected[tick])};
    }
    static bool Step(std::uint64_t tick, const std::vector<std::uint8_t>& merged, void* user) {
        auto& peer = *static_cast<Peer*>(user);
        if (tick != ++peer.ticks)
            return false;
        for (const auto byte : merged)
            peer.state = (peer.state ^ byte) * 1099511628211ull;
        return true;
    }
    static void Capture(std::uint64_t tick, HashMsg& out, void* user) {
        auto& peer = *static_cast<Peer*>(user);
        const bool wrong = peer.wrong_from && tick >= peer.wrong_from;
        out.tick = tick;
        out.world_hash = std::to_string(peer.state + (wrong ? 1 : 0));
        peer.hashes[tick] = out.world_hash;
    }
};

class LockstepReconnectTest : public ::testing::Test {
protected:
    static constexpr std::uint64_t kCadence = 5;

    void Start(bool host_reconnects = true, bool guest_reconnects = true) {
        for (std::uint32_t id = 0; id < 2; ++id) {
            LockstepConfig config;
            config.seed = 9;
            config.local_client_id = id;
            config.peer_client_id = 1 - id;
            config.preset_content_hash = "content";
            config.system_config_identity = "reconnect-test";
            config.hash_cadence_ticks = kCadence;
            config.max_frame_payload_bytes = 1024;
            config.reconnect = id ? guest_reconnects : host_reconnects;
            peers[id].id = id;
            peers[id].session = std::make_unique<LockstepSession>(
                config,
                ends[id].get(),
                LockstepHooks{.collect_local_input = Peer::Collect,
                              .apply_and_step = Peer::Step,
                              .capture_hashes = Peer::Capture,
                              .user = &peers[id]});
            peers[id].session->SetDumpPath(dump.Path().string() + std::to_string(id));
        }
        for (int i = 0; i < 50 && !(Session(0).Handshake() & Session(1).Handshake()); ++i)
            link->Advance();
        ASSERT_TRUE(Session(0).Handshake() && Session(1).Handshake());
    }
    void NewLink(LinkFaults faults = {}) {
        link = std::make_shared<LinkState>();
        link->faults = faults;
        for (int side = 0; side < 2; ++side) {
            // The session must not touch a lost link again: the old one is destroyed here.
            ends[side] = std::make_unique<LinkEnd>(link, side);
        }
    }
    LockstepSession& Session(int id) {
        return *peers[id].session;
    }
    void PumpOne(int id, std::uint64_t budget) {
        peers[id].last = Session(id).PumpTick(budget).outcome;
    }
    void Pump(std::uint64_t budget, int rounds) {
        for (int i = 0; i < rounds; ++i) {
            link->Advance();
            PumpOne(0, budget);
            PumpOne(1, budget);
        }
    }
    // The link dies with everything still on it.
    void Cut() {
        link->open[0] = link->open[1] = false;
        link->queues[0].clear();
        link->queues[1].clear();
    }
    void CutAndSuspend(std::uint64_t budget) {
        Cut();
        Pump(budget, 30);
        ASSERT_EQ(peers[0].last, TickOutcome::Suspended);
        ASSERT_EQ(peers[1].last, TickOutcome::Suspended);
    }
    void ReconnectBoth(LinkFaults faults = {}) {
        auto old = std::move(ends);
        NewLink(faults);
        ASSERT_TRUE(Session(0).Reconnect(ends[0].get()));
        ASSERT_TRUE(Session(1).Reconnect(ends[1].get()));
    }
    void ExpectSameWorlds(std::uint64_t ticks) {
        for (const auto& peer : peers) {
            EXPECT_EQ(peer.ticks, ticks);
            for (std::uint64_t tick = 1; tick <= ticks; ++tick)
                EXPECT_EQ(peer.collected.at(tick), 1) << "input collected twice, tick " << tick;
        }
        EXPECT_EQ(peers[0].state, peers[1].state);
        EXPECT_EQ(peers[0].hashes, peers[1].hashes);
        // Every checkpoint was compared on both sides, also those that a lost link carried.
        EXPECT_EQ(Session(0).AdmissionStatus().confirmed_hash_tick, ticks);
        EXPECT_EQ(Session(1).AdmissionStatus().confirmed_hash_tick, ticks);
    }

    Luminumbra::TestSupport::ScopedTempFile dump{"lockstep_reconnect_", ".lrec1"};
    std::shared_ptr<LinkState> link;
    std::array<std::unique_ptr<LinkEnd>, 2> ends;
    std::array<Peer, 2> peers;
};

TEST_F(LockstepReconnectTest, RepeatedLinkLossKeepsBothWorldsEqual) {
    NewLink({.latency = 2, .jitter = 0});
    Start();
    // A link lost before both tickets arrived ends the session, so the first loss comes after.
    for (int i = 0; i < 50 && !(Session(0).Status().resumable && Session(1).Status().resumable);
         ++i)
        Pump(200, 1);
    ASSERT_TRUE(Session(0).Status().resumable && Session(1).Status().resumable);
    std::uint32_t epoch = 1;
    for (const int rounds : {1, 7, 12, 23, 4, 31}) {
        Pump(200, rounds);
        ASSERT_NO_FATAL_FAILURE(CutAndSuspend(200));
        EXPECT_TRUE(Session(0).Status().suspended);
        EXPECT_FALSE(Session(0).Status().peer_disconnected);
        const auto stopped = Session(0).AgreedTick();
        Pump(200, 20);
        EXPECT_EQ(Session(0).AgreedTick(), stopped) << "nobody runs alone in strict lockstep";
        ASSERT_NO_FATAL_FAILURE(ReconnectBoth({.latency = 2}));
        Pump(200, 10);
        ++epoch;
        for (int id = 0; id < 2; ++id) {
            EXPECT_FALSE(Session(id).Status().suspended);
            EXPECT_EQ(Session(id).Status().epoch, epoch);
        }
    }
    Pump(200, 900);
    EXPECT_EQ(peers[0].last, TickOutcome::Finished);
    EXPECT_EQ(peers[1].last, TickOutcome::Finished);
    ExpectSameWorlds(200);
}

// One side can stop many ticks before the other, and either can be ahead.
TEST_F(LockstepReconnectTest, ResumesWithTheSidesAtDifferentTicks) {
    for (int ahead = 0; ahead < 2; ++ahead) {
        SCOPED_TRACE(ahead);
        peers = {};
        NewLink();
        Start();
        Pump(100, 17);
        // The frames of one side still arrive while its own are lost with the link.
        for (int i = 0; i < 12; ++i) {
            link->Advance();
            PumpOne(1 - ahead, 100);
            PumpOne(ahead, 100);
            link->queues[ahead].clear();
        }
        ASSERT_NO_FATAL_FAILURE(CutAndSuspend(100));
        EXPECT_GT(Session(ahead).AgreedTick(), Session(1 - ahead).AgreedTick());
        ASSERT_NO_FATAL_FAILURE(ReconnectBoth());
        Pump(100, 300);
        ExpectSameWorlds(100);
    }
}

TEST_F(LockstepReconnectTest, ALinkLostAtTheLastTickDoesNotEndOneSideAlone) {
    NewLink();
    Start();
    for (int round = 0; round < 1000 && Session(0).AgreedTick() < 40; ++round) {
        PumpOne(0, 40);
        if (Session(0).AgreedTick() < 40)
            PumpOne(1, 40);
    }
    ASSERT_EQ(Session(0).AgreedTick(), 40u);
    ASSERT_LT(Session(1).AgreedTick(), 40u);
    ASSERT_NO_FATAL_FAILURE(CutAndSuspend(40));
    ASSERT_NO_FATAL_FAILURE(ReconnectBoth());
    Pump(40, 100);
    EXPECT_EQ(peers[0].last, TickOutcome::Finished);
    EXPECT_EQ(peers[1].last, TickOutcome::Finished);
    ExpectSameWorlds(40);
}

TEST_F(LockstepReconnectTest, ADifferentWorldIsStillFoundAfterwards) {
    NewLink();
    Start();
    Pump(100, 13);
    ASSERT_NO_FATAL_FAILURE(CutAndSuspend(100));
    peers[1].wrong_from = peers[1].ticks + 1;
    ASSERT_NO_FATAL_FAILURE(ReconnectBoth());
    Pump(100, 100);
    EXPECT_EQ(peers[0].last, TickOutcome::Desync);
}

TEST_F(LockstepReconnectTest, OnlyTheTruePeerCanResume) {
    NewLink();
    Start();
    Pump(100, 13);
    ASSERT_NO_FATAL_FAILURE(CutAndSuspend(100));
    auto old = std::move(ends);

    // Does not know the key. It sees the request of this side and answers with a guess.
    const auto stranger = [&](const std::vector<std::uint8_t>& first,
                              const std::vector<std::uint8_t>& second) {
        NewLink();
        EXPECT_TRUE(Session(0).Reconnect(ends[0].get()));
        EXPECT_TRUE(ends[1]->SendFrame(first));
        EXPECT_TRUE(ends[1]->SendFrame(second));
        const auto tick = Session(0).AgreedTick();
        PumpOne(0, 100);
        PumpOne(0, 100);
        EXPECT_EQ(peers[0].last, TickOutcome::Suspended);
        EXPECT_FALSE(Session(0).Status().reconnecting);
        EXPECT_FALSE(Session(0).Status().reconnect_error.empty());
        EXPECT_FALSE(link->open[0]) << "the link of a stranger is closed";
        EXPECT_EQ(Session(0).AgreedTick(), tick);
    };
    const LockstepResumeRequest claim{.client_id = 1, .epoch = 1, .agreed_tick = 10};
    stranger(EncodeLockstepResumeRequest(claim), EncodeLockstepResumeProof({}));
    stranger(EncodeLockstepResumeRequest(claim), EncodeInput({.tick = 14, .client_id = 1}));
    auto other_id = claim;
    other_id.client_id = 0;
    stranger(EncodeLockstepResumeRequest(other_id), EncodeLockstepResumeProof({}));
    stranger(EncodeBye({.tick = 1}), {});
    stranger({}, {});

    // Sends the request and the proof of this side back to it.
    NewLink();
    ASSERT_TRUE(Session(0).Reconnect(ends[0].get()));
    PumpOne(0, 100);
    std::vector<std::uint8_t> frame;
    ASSERT_TRUE(ends[1]->TryReceiveFrame(frame));
    ASSERT_TRUE(ends[1]->SendFrame(frame));
    PumpOne(0, 100);
    EXPECT_EQ(peers[0].last, TickOutcome::Suspended);
    EXPECT_FALSE(Session(0).Status().reconnecting);

    // The true peer still can, and what it sent then is worthless on the next link.
    ASSERT_NO_FATAL_FAILURE(ReconnectBoth());
    Pump(100, 20);
    ASSERT_FALSE(Session(0).Status().suspended);
    const auto recorded = link->sent[1];
    ASSERT_NO_FATAL_FAILURE(CutAndSuspend(100));
    ASSERT_GE(recorded.size(), 2u);
    stranger(recorded[0], recorded[1]);

    ASSERT_NO_FATAL_FAILURE(ReconnectBoth());
    Pump(100, 300);
    ExpectSameWorlds(100);
}

TEST_F(LockstepReconnectTest, ANewAttemptReplacesASilentOne) {
    NewLink();
    Start();
    EXPECT_FALSE(Session(0).Reconnect(ends[0].get())) << "only a suspended session";
    Pump(60, 9);
    ASSERT_NO_FATAL_FAILURE(CutAndSuspend(60));
    EXPECT_FALSE(Session(0).Reconnect(nullptr));
    ASSERT_NO_FATAL_FAILURE(ReconnectBoth());
    link->silent = true;
    Pump(60, 20);
    EXPECT_EQ(peers[0].last, TickOutcome::Suspended);
    EXPECT_TRUE(Session(0).Status().reconnecting);
    // The next one is cut half way: one side may already have resumed.
    ASSERT_NO_FATAL_FAILURE(ReconnectBoth());
    PumpOne(0, 60);
    PumpOne(1, 60);
    PumpOne(0, 60);
    ASSERT_NO_FATAL_FAILURE(CutAndSuspend(60));
    ASSERT_NO_FATAL_FAILURE(ReconnectBoth());
    Pump(60, 200);
    EXPECT_EQ(Session(0).Status().epoch, Session(1).Status().epoch);
    ExpectSameWorlds(60);
}

// A peer with the right key that lacks more than this side still has.
TEST_F(LockstepReconnectTest, ExpiredHistoryEndsTheSession) {
    NewLink();
    const auto first = link;
    Start();
    Pump(200, 150);
    ASSERT_NO_FATAL_FAILURE(CutAndSuspend(200));
    SessionCredential tickets[2];
    for (int side = 0; side < 2; ++side) {
        bool found = false;
        for (const auto& frame : first->sent[side])
            found = found || DecodeLockstepTicket(frame, tickets[side]);
        ASSERT_TRUE(found);
    }
    const auto old = std::move(ends);
    NewLink();
    ASSERT_TRUE(Session(0).Reconnect(ends[0].get()));
    PumpOne(0, 200);
    std::vector<std::uint8_t> frame;
    LockstepResumeRequest theirs;
    ASSERT_TRUE(ends[1]->TryReceiveFrame(frame));
    ASSERT_TRUE(DecodeLockstepResumeRequest(frame, theirs));
    const LockstepResumeRequest mine{.client_id = 1, .epoch = 1, .agreed_tick = 3};
    ASSERT_TRUE(ends[1]->SendFrame(EncodeLockstepResumeRequest(mine)));
    ASSERT_TRUE(ends[1]->SendFrame(EncodeLockstepResumeProof(
        ProveLockstepResume(LockstepSessionKey(tickets[0], tickets[1]), mine, theirs))));
    PumpOne(0, 200);
    EXPECT_EQ(peers[0].last, TickOutcome::PeerDisconnected);
    EXPECT_FALSE(Session(0).Status().reconnect_error.empty());
    bool bye = false;
    for (const auto& sent : link->sent[0])
        bye = bye || (!sent.empty() && sent[0] == static_cast<std::uint8_t>(MessageType::Bye));
    EXPECT_TRUE(bye) << "the other side must learn that waiting is useless";
}

TEST_F(LockstepReconnectTest, LeavingIsFinal) {
    NewLink();
    Start();
    Pump(100, 9);
    Session(1).Disconnect();
    Pump(100, 20);
    EXPECT_EQ(peers[0].last, TickOutcome::PeerDisconnected);
    EXPECT_FALSE(Session(0).Reconnect(ends[0].get()));

    peers = {};
    NewLink();
    Start();
    Pump(100, 9);
    ASSERT_NO_FATAL_FAILURE(CutAndSuspend(100));
    Session(0).Disconnect();
    PumpOne(0, 100);
    EXPECT_EQ(peers[0].last, TickOutcome::PeerDisconnected);
    EXPECT_FALSE(Session(0).Status().suspended);
}

TEST_F(LockstepReconnectTest, NothingChangesUnlessBothSidesAsk) {
    for (const auto& [host, guest] : {std::pair(false, false), {true, false}, {false, true}}) {
        SCOPED_TRACE(testing::Message() << host << guest);
        peers = {};
        NewLink();
        Start(host, guest);
        Pump(100, 9);
        EXPECT_FALSE(Session(0).Status().resumable);
        EXPECT_FALSE(Session(1).Status().resumable);
        Cut();
        Pump(100, 30);
        EXPECT_EQ(peers[0].last, TickOutcome::PeerDisconnected);
        EXPECT_EQ(peers[1].last, TickOutcome::PeerDisconnected);
    }
}

TEST_F(LockstepReconnectTest, TheKeyIsNeverMadeOverAPublicLink) {
    NewLink();
    link->public_plaintext = true;
    Start();
    Pump(100, 9);
    SessionCredential ticket;
    for (const auto& side : link->sent)
        for (const auto& frame : side)
            EXPECT_FALSE(DecodeLockstepTicket(frame, ticket));
    EXPECT_FALSE(Session(0).Status().resumable);
}

TEST(LockstepResumeMessages, RefuseDamagedFrames) {
    const LockstepResumeRequest request{
        .client_id = 1, .epoch = 2, .agreed_tick = 3, .confirmed_tick = 4, .nonce = {5}};
    const auto good = EncodeLockstepResumeRequest(request);
    EXPECT_LE(good.size(), kLockstepResumeFrameBytes);
    LockstepResumeRequest out;
    ASSERT_TRUE(DecodeLockstepResumeRequest(good, out));
    EXPECT_EQ(EncodeLockstepResumeRequest(out), good);
    for (std::size_t bytes = 0; bytes < good.size(); ++bytes)
        EXPECT_FALSE(DecodeLockstepResumeRequest({good.begin(), good.begin() + bytes}, out));
    auto bad = good;
    bad.push_back(0);
    EXPECT_FALSE(DecodeLockstepResumeRequest(bad, out)) << "too long";
    bad = good;
    ++bad[5];
    EXPECT_FALSE(DecodeLockstepResumeRequest(bad, out)) << "another version";
    SessionProof proof{7};
    const auto frame = EncodeLockstepResumeProof(proof);
    ASSERT_TRUE(DecodeLockstepResumeProof(frame, proof));
    EXPECT_FALSE(DecodeLockstepResumeProof({frame.begin(), frame.end() - 1}, proof));
    EXPECT_FALSE(DecodeLockstepTicket(frame, proof)) << "another message";
}

// One end of a session over TCP that loses its link five times. publish gets the port of the
// host. The trace has one line per checkpoint, then the number of links used.
void PlayOverTcp(bool host,
                 const std::function<void(std::uint16_t)>& publish,
                 std::uint16_t port,
                 std::string& trace) {
    constexpr std::uint64_t kTicks = 600;
    constexpr std::uint32_t kDrops = 5;
    const Luminumbra::TestSupport::ScopedTempFile dump{"lockstep_reconnect_tcp_", ".lrec1"};
    TcpListener listener;
    if (host) {
        const bool listening = listener.Listen(0, 4, "127.0.0.1");
        publish(listening ? listener.port() : 0);
        ASSERT_TRUE(listening);
    }
    const auto open = [&]() -> std::unique_ptr<TcpTransport> {
        if (host)
            return listener.AcceptOneBlocking(20000);
        auto link = std::make_unique<TcpTransport>();
        return link->Connect("127.0.0.1", port, 20000) ? std::move(link) : nullptr;
    };
    auto link = open();
    ASSERT_TRUE(link);
    Peer peer;
    peer.id = host ? 0 : 1;
    LockstepConfig config;
    config.local_client_id = peer.id;
    config.peer_client_id = 1 - peer.id;
    config.preset_content_hash = "content";
    config.system_config_identity = "reconnect-test";
    config.reconnect = true;
    LockstepSession session(config,
                            link.get(),
                            {.collect_local_input = Peer::Collect,
                             .apply_and_step = Peer::Step,
                             .capture_hashes = Peer::Capture,
                             .user = &peer});
    session.SetDumpPath(dump.Path().string());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    const auto wait = [] {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    };
    while (!session.Handshake()) {
        ASSERT_LT(std::chrono::steady_clock::now(), deadline);
        wait();
    }
    std::uint32_t drops = 0;
    TickResult result;
    while (result.outcome != TickOutcome::Finished) {
        ASSERT_LT(std::chrono::steady_clock::now(), deadline);
        // The guest cuts the link itself, at ticks that share no factor with the cadence.
        if (!host && drops < kDrops && session.AgreedTick() >= (drops + 1) * 97) {
            ++drops;
            link->Close();
        }
        result = session.PumpTick(kTicks);
        ASSERT_NE(result.outcome, TickOutcome::Desync);
        ASSERT_NE(result.outcome, TickOutcome::PeerDisconnected);
        if (result.outcome == TickOutcome::Suspended && !session.Status().reconnecting) {
            link = open();
            ASSERT_TRUE(link);
            ASSERT_TRUE(session.Reconnect(link.get()));
        }
        if (result.outcome != TickOutcome::Advanced)
            wait();
    }
    // Serves the other side until it has finished too: its last hashes arrive after that.
    while (session.AdmissionStatus().confirmed_hash_tick < kTicks &&
           std::chrono::steady_clock::now() < deadline) {
        (void)session.PumpTick(kTicks);
        wait();
    }
    for (const auto& [tick, hash] : peer.hashes)
        trace += std::to_string(tick) + " " + hash + "\n";
    trace += "links " + std::to_string(session.Status().epoch) + "\n";
    EXPECT_EQ(session.AdmissionStatus().confirmed_hash_tick, kTicks);
    for (std::uint64_t tick = 1; tick <= kTicks; ++tick)
        EXPECT_EQ(peer.collected.at(tick), 1);
    EXPECT_EQ(session.Status().epoch, kDrops + 1);
    session.Disconnect();
}

// lockstep_reconnect_process.py runs this in two processes, each with a role file. Without
// one, two threads play both roles.
TEST(LockstepReconnectTcp, FiveLostLinksOverTcp) {
    if (std::ifstream file("reconnect.role"); file) {
        std::string role;
        std::uint16_t port = 0;
        file >> role >> port;
        std::string trace;
        PlayOverTcp(
            role == "host",
            [](std::uint16_t open) {
                std::ofstream("port.tmp") << open;
                std::filesystem::rename("port.tmp", "port.txt");
            },
            port,
            trace);
        std::ofstream("trace.txt") << trace;
        return;
    }
    std::promise<std::uint16_t> port;
    std::string traces[2];
    std::thread host([&] {
        PlayOverTcp(true, [&](std::uint16_t open) { port.set_value(open); }, 0, traces[0]);
    });
    PlayOverTcp(false, {}, port.get_future().get(), traces[1]);
    host.join();
    EXPECT_FALSE(traces[0].empty());
    EXPECT_EQ(traces[0], traces[1]);
}
} // namespace
