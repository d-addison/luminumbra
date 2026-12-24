#include "../support/SessionBodyWorld.h"
#include "../support/SessionJoinLink.h"
#include "../support/WaterSchedulerFixture.h"

#include "luminumbra_common/game/RuntimeCheckpoint.h"
#include "luminumbra_common/net/SessionJoin.h"
#include "luminumbra_common/systems/PhysicsSystem.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
namespace Support = Luminumbra::TestSupport;
using namespace Luminumbra::Net;
using Luminumbra::world::GameSession;
using Luminumbra::World::PlayerAvatar;
using Luminumbra::world::RestoredCheckpointWorld;
using Luminumbra::world::RuntimeCheckpoint;
using Luminumbra::world::RuntimeCheckpointReport;
using Luminumbra::world::RuntimeCheckpointSource;
using Luminumbra::World::SessionBodyKey;
using Luminumbra::world::SessionPlayers;

constexpr std::uint64_t kFingerprint = 77;
using Trace = std::map<std::uint64_t, std::uint64_t>;

constexpr std::uint64_t kOwn = 1;
constexpr std::uint64_t kFirstGuest = Luminumbra::world::kSessionCommandPlayer + 1;

std::uint64_t WorldHash(GameSession& session, const SessionPlayers& players) {
    const auto hash = players.Hash(session);
    if (!hash)
        throw std::runtime_error("World hash failed");
    return *hash;
}

class SessionJoinWorldTest : public testing::Test {
protected:
    Support::HeadlessRoot root;
    Luminumbra::JobSystem jobs;

    void SetUp() override {
        jobs.startup(1);
    }

    std::unique_ptr<GameSession> Fresh(SessionPlayers& players) {
        return Support::SessionBodyWorld(root.root_string(), jobs, players);
    }
};

struct Host {
    SessionPlayers players;
    std::vector<PlayerAvatar> avatars;
    std::unique_ptr<GameSession> session;
    std::unique_ptr<RuntimeCheckpointSource> source;
    std::unique_ptr<SessionJoinHost> join;
    Trace trace;
    std::vector<SessionEvent> events;

    // A pond, an object and one player that keeps walking and dropping things.
    void Start(std::unique_ptr<GameSession> world) {
        session = std::move(world);
        session->SetReplicatedSimulationAnchors({});
        auto chunk = Support::SchedulerChunk(0, 32);
        chunk->sdf_data.front() = 2.5f;
        chunk->mark_voxel_data_dirty();
        ASSERT_TRUE(session->GetWorldSystem()->adopt_streamed_chunk(chunk));
        ASSERT_NE(session->SpawnGroundObject(7, Luminumbra::Vec3{320, 160, 320}, 0, 0), 0u);
        SessionTickRecord first;
        first.tick = session->GetSimulationTickCount() + 1;
        first.events.push_back(
            Support::Arrival(kOwn, Support::StandingEye(*session, 100.0f, 100.0f)));
        ASSERT_TRUE(players.Apply(*session, avatars, first));
        source = std::make_unique<RuntimeCheckpointSource>(*session);
        SessionJoinHostConfig config;
        config.fingerprint = kFingerprint;
        config.completed_tick = session->GetSimulationTickCount();
        config.first_player = kFirstGuest;
        config.host_players = 2;
        join = std::make_unique<SessionJoinHost>(
            config,
            SessionJoinHostHooks{
                .checkpoint = [this](JoinCheckpoint& out) { return source->Poll(out); },
                .spawn =
                    [this](std::uint64_t player, std::vector<std::uint8_t>& spawn) {
                        const auto eye = Support::StandingEye(
                            *session,
                            100.0f + 4.0f * static_cast<float>(player - kFirstGuest + 1),
                            104.0f);
                        std::string refused;
                        if (!session->ProbeBodySpawn(eye, refused))
                            return false;
                        spawn = Support::Arrival(player, eye).spawn;
                        return true;
                    }});
    }

    void Step() {
        join->Poll();
        std::vector<SessionInput> local{
            {kOwn, Support::WalkBytes(*session, SessionBodyKey(kOwn), 0.8f, 0.3f)}};
        if (session->GetSimulationTickCount() % 16 == 0)
            local.push_back({Luminumbra::world::kSessionCommandPlayer,
                             Luminumbra::world::EncodeSessionCommand(
                                 "test.drop",
                                 Luminumbra::Commands::Permission::Modify,
                                 Luminumbra::Commands::EntryPoint::Headless)});
        const auto& record = join->BeginTick(local);
        events.insert(events.end(), record.events.begin(), record.events.end());
        ASSERT_TRUE(Support::AdvanceSession(*session, avatars, players, record));
        std::optional<std::uint64_t> hash;
        if (record.tick % 4 == 0)
            hash = trace[record.tick] = WorldHash(*session, players);
        join->EndTick(hash);
    }
    int Count(SessionEventKind kind) const {
        return static_cast<int>(std::ranges::count(events, kind, &SessionEvent::kind));
    }
};

struct Joiner {
    // Outlives the world, whose module state points into it.
    std::shared_ptr<SessionPlayers> players = std::make_shared<SessionPlayers>();
    std::unique_ptr<RestoredCheckpointWorld> world;
    std::unique_ptr<SessionJoinClient> join;
    std::string error;
    Trace trace;
    int restores = 0;

    void Start(std::shared_ptr<ILockstepTransport> link,
               const std::function<std::unique_ptr<GameSession>()>& fresh,
               const std::filesystem::path& scratch,
               std::optional<SessionResume> resume = std::nullopt) {
        SessionJoinClientConfig config;
        config.fingerprint = kFingerprint;
        config.resume = resume;
        join = std::make_unique<SessionJoinClient>(
            std::move(link),
            config,
            SessionJoinClientHooks{
                .restore =
                    [this, fresh, scratch](std::uint64_t tick, const std::string& bytes) {
                        ++restores;
                        RuntimeCheckpointReport report;
                        world = RuntimeCheckpoint::Restore(bytes, fresh(), scratch, report);
                        error = report.error;
                        return world && report.tick == tick &&
                                       players->BindRestored(world->session(), error)
                                   ? JoinWork::Ready
                                   : JoinWork::Failed;
                    },
                .apply =
                    [this](const SessionTickRecord& record,
                           bool verify,
                           std::optional<std::uint64_t>& hash) {
                        if (!Support::AdvanceSession(
                                world->session(), world->avatars(), *players, record))
                            return false;
                        if (verify)
                            hash = trace[record.tick] = WorldHash(world->session(), *players);
                        return true;
                    }});
    }
    void Step() {
        join->Poll();
        if (active())
            (void)join->SendInput(
                Support::WalkBytes(world->session(), SessionBodyKey(join->player()), -0.2f, 1.0f));
    }
    bool active() const {
        return join->phase() == SessionJoinPhase::Active;
    }
};

void ExpectSameTrace(const Trace& host, const Trace& joined) {
    std::size_t compared = 0;
    for (const auto& [tick, hash] : joined) {
        if (const auto found = host.find(tick); found != host.end()) {
            EXPECT_EQ(hash, found->second) << "tick " << tick;
            ++compared;
        }
    }
    EXPECT_GT(compared, 5u);
}

TEST_F(SessionJoinWorldTest, FirstPlayersJoinAWetEditedWorldThatKeepsRunning) {
    Host host;
    ASSERT_NO_FATAL_FAILURE(host.Start(Fresh(host.players)));
    for (int i = 0; i < 20; ++i)
        ASSERT_NO_FATAL_FAILURE(host.Step());
    std::vector<std::shared_ptr<Support::LinkState>> links;
    std::vector<std::unique_ptr<Joiner>> joiners;
    for (std::uint64_t i = 0; i < 2; ++i) {
        auto& link = links.emplace_back(std::make_shared<Support::LinkState>());
        link->faults = {.latency = 1, .jitter = 2, .seed = i + 1};
        auto& joiner = *joiners.emplace_back(std::make_unique<Joiner>());
        joiner.Start(
            std::make_shared<Support::LinkEnd>(link, 1),
            [this, &joiner] { return Fresh(*joiner.players); },
            root.path());
        ASSERT_TRUE(host.join->AddConnection(std::make_shared<Support::LinkEnd>(link, 0)));
    }
    const auto steps = [&](int count, const auto& done) {
        for (int i = 0; i < count && !done(); ++i) {
            const auto before = host.session->GetSimulationTickCount();
            ASSERT_NO_FATAL_FAILURE(host.Step());
            ASSERT_EQ(host.session->GetSimulationTickCount(), before + 1);
            for (auto& link : links)
                link->Advance();
            for (auto& joiner : joiners)
                joiner->Step();
            // Gives the encoder time. The host does not wait for it.
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    const auto never = [] {
        return false;
    };
    ASSERT_NO_FATAL_FAILURE(
        steps(5000, [&] { return joiners[0]->active() && joiners[1]->active(); }));
    for (const auto& joiner : joiners)
        ASSERT_TRUE(joiner->active())
            << joiner->error << DescribeSessionJoinRefusal(joiner->join->refusal());
    ASSERT_NO_FATAL_FAILURE(steps(80, never));
    EXPECT_EQ(host.Count(SessionEventKind::Activate), 2);
    EXPECT_EQ(host.avatars.size(), 3u);
    for (const auto& joiner : joiners)
        ExpectSameTrace(host.trace, joiner->trace);

    // The first one leaves. Everyone renumbers the avatars alike.
    joiners[0]->join->Leave();
    ASSERT_NO_FATAL_FAILURE(steps(80, never));
    EXPECT_EQ(host.Count(SessionEventKind::Depart), 1);
    EXPECT_EQ(host.avatars.size(), 2u);
    ASSERT_TRUE(joiners[1]->active());
    ExpectSameTrace(host.trace, joiners[1]->trace);
    EXPECT_GE(joiners[1]->trace.rbegin()->first + 16, host.trace.rbegin()->first);
}

// A player is lost and comes back twice: once with the world it had, once with nothing.
TEST_F(SessionJoinWorldTest, ReturningPlayerGetsItsAvatarBack) {
    Host host;
    ASSERT_NO_FATAL_FAILURE(host.Start(Fresh(host.players)));
    std::shared_ptr<Support::LinkState> link;
    std::unique_ptr<Joiner> joiner;
    const auto connect = [&](std::unique_ptr<Joiner> next, std::optional<SessionResume> resume) {
        joiner = std::move(next);
        link = std::make_shared<Support::LinkState>();
        joiner->Start(
            std::make_shared<Support::LinkEnd>(link, 1),
            [this, players = joiner->players] { return Fresh(*players); },
            root.path(),
            resume);
        ASSERT_TRUE(host.join->AddConnection(std::make_shared<Support::LinkEnd>(link, 0)));
    };
    const auto steps = [&](int count, const auto& done) {
        for (int i = 0; i < count && !done(); ++i) {
            ASSERT_NO_FATAL_FAILURE(host.Step());
            link->Advance();
            joiner->Step();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    const auto never = [] {
        return false;
    };
    const auto active = [&] {
        return joiner->active();
    };
    ASSERT_NO_FATAL_FAILURE(connect(std::make_unique<Joiner>(), std::nullopt));
    ASSERT_NO_FATAL_FAILURE(steps(5000, active));
    ASSERT_TRUE(joiner->active()) << joiner->error;
    ASSERT_NO_FATAL_FAILURE(steps(40, never));

    for (const bool keeps_world : {true, false}) {
        SCOPED_TRACE(keeps_world);
        link->open[1] = false;
        ASSERT_NO_FATAL_FAILURE(steps(40, never));
        ASSERT_EQ(host.avatars.size(), 2u);
        ASSERT_NE(host.players.roster().Find(kFirstGuest), nullptr);
        EXPECT_TRUE(host.players.roster().Find(kFirstGuest)->suspended);
        const auto* body = host.session->BodyRoster().Find(SessionBodyKey(kFirstGuest));
        ASSERT_NE(body, nullptr) << "it waits with the same key and generation";
        const auto waiting = body->ledger.state().position_mm;
        ASSERT_NO_FATAL_FAILURE(steps(10, never));
        EXPECT_EQ(host.session->BodyRoster()
                      .Find(SessionBodyKey(kFirstGuest))
                      ->ledger.state()
                      .position_mm,
                  waiting);
        auto resume = joiner->join->resume();
        if (!resume)
            FAIL() << "the lost player kept no place to return to";
        auto next = std::make_unique<Joiner>();
        if (keeps_world) {
            next->world = std::move(joiner->world);
            next->players = joiner->players;
        } else {
            resume->completed_tick = resume->completed_hash = 0;
        }
        ASSERT_NO_FATAL_FAILURE(connect(std::move(next), resume));
        ASSERT_NO_FATAL_FAILURE(steps(5000, active));
        ASSERT_TRUE(joiner->active())
            << joiner->error << DescribeSessionJoinRefusal(joiner->join->refusal());
        ASSERT_NO_FATAL_FAILURE(steps(40, never));
        EXPECT_EQ(joiner->restores, keeps_world ? 0 : 1);
        EXPECT_EQ(joiner->join->player(), kFirstGuest);
        EXPECT_FALSE(host.players.roster().Find(kFirstGuest)->suspended);
        const auto* resumed = host.session->BodyRoster().Find(SessionBodyKey(kFirstGuest));
        ASSERT_NE(resumed, nullptr);
        EXPECT_EQ(resumed->ledger.state().session_epoch,
                  host.players.roster().Find(kFirstGuest)->epoch);
        EXPECT_NE(resumed->ledger.state().position_mm, waiting) << "its input counts again";
        EXPECT_EQ(host.avatars.size(), 2u);
        ExpectSameTrace(host.trace, joiner->trace);
        EXPECT_GE(joiner->trace.rbegin()->first + 16, host.trace.rbegin()->first);
    }
    EXPECT_EQ(host.Count(SessionEventKind::Activate), 1);
    EXPECT_EQ(host.Count(SessionEventKind::Suspend), 2);
    EXPECT_EQ(host.Count(SessionEventKind::Resume), 2);
    EXPECT_EQ(host.Count(SessionEventKind::Depart), 0);
}

void WriteTrace(const Trace& trace, const std::string& path) {
    std::ofstream out(path + ".part");
    for (const auto& [tick, hash] : trace)
        out << tick << ' ' << hash << '\n';
    out.close();
    std::filesystem::rename(path + ".part", path);
}

// Runs over real sockets. session_join_process.py gives each process a role through
// join.role: "host", "join PORT" or "abort PORT". Without the file, one process has both.
TEST_F(SessionJoinWorldTest, JoinsOverTcp) {
    using namespace std::chrono_literals;
    std::string role = "both";
    int port = 0;
    if (std::ifstream file("join.role"); file)
        file >> role >> port;
    const auto deadline = std::chrono::steady_clock::now() + 100s;
    const bool hosts = role == "both" || role == "host";
    Host host;
    TcpListener listener;
    if (hosts) {
        ASSERT_NO_FATAL_FAILURE(host.Start(Fresh(host.players)));
        ASSERT_TRUE(listener.Listen(0, 8, "127.0.0.1"));
        port = listener.port();
        if (role == "host") {
            std::ofstream("port.part") << port;
            std::filesystem::rename("port.part", "port.txt");
        }
    }
    Joiner joiner;
    if (role != "host") {
        auto link = std::make_shared<TcpTransport>();
        ASSERT_TRUE(link->Connect("127.0.0.1", static_cast<std::uint16_t>(port), 5000));
        joiner.Start(
            link,
            [&] {
                // The process dies here, in the middle of its join.
                if (role == "abort")
                    std::_Exit(0);
                return Fresh(*joiner.players);
            },
            root.path());
    }
    std::uint64_t joined_at = 0;
    bool done = false;
    while (!done && std::chrono::steady_clock::now() < deadline) {
        if (hosts) {
            while (auto accepted = listener.AcceptOne()) {
                std::shared_ptr<ILockstepTransport> link = std::move(accepted);
                if (!host.join->AddConnection(link))
                    link->Close();
            }
            ASSERT_NO_FATAL_FAILURE(host.Step());
            done = role == "host" && std::filesystem::exists("finish");
        }
        if (role != "host") {
            joiner.Step();
            ASSERT_NE(joiner.join->phase(), SessionJoinPhase::Failed)
                << joiner.error << DescribeSessionJoinRefusal(joiner.join->refusal());
            if (joiner.active() && joined_at == 0)
                joined_at = joiner.join->completed_tick();
            done = joined_at != 0 && joiner.join->completed_tick() >= joined_at + 60;
        }
        std::this_thread::sleep_for(5ms);
    }
    ASSERT_TRUE(done) << "out of time as " << role;
    if (role != "host") {
        joiner.join->Leave();
        while (joiner.join->phase() != SessionJoinPhase::Failed &&
               std::chrono::steady_clock::now() < deadline) {
            if (hosts) {
                ASSERT_NO_FATAL_FAILURE(host.Step());
            }
            joiner.Step();
            std::this_thread::sleep_for(5ms);
        }
        if (role == "join")
            WriteTrace(joiner.trace, "joined.txt");
    }
    if (role == "both")
        ExpectSameTrace(host.trace, joiner.trace);
    if (hosts) {
        // Loopback delivery of the last Leave is not instant.
        for (int i = 0; i < 400 && host.avatars.size() != 1; ++i) {
            ASSERT_NO_FATAL_FAILURE(host.Step());
            std::this_thread::sleep_for(5ms);
        }
        EXPECT_EQ(host.avatars.size(), 1u);
        EXPECT_EQ(host.Count(SessionEventKind::Activate), host.Count(SessionEventKind::Depart));
        if (role == "host") {
            WriteTrace(host.trace, "host.txt");
            std::ofstream("activations.txt") << host.Count(SessionEventKind::Activate);
        }
    }
}
} // namespace
