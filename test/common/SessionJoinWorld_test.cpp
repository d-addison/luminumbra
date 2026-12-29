#include "../support/GameSessionTestWorld.h"
#include "../support/SessionJoinLink.h"
#include "../support/WaterSchedulerFixture.h"

#include "luminumbra_common/core/IntegerPrimitives.h"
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
namespace P = Luminumbra::Persistence;
namespace Support = Luminumbra::TestSupport;
using namespace Luminumbra::Net;
using Luminumbra::world::GameSession;
using Luminumbra::world::OwnerContinuationOptions;
using Luminumbra::World::PlayerAvatar;
using Luminumbra::world::RestoredCheckpointWorld;
using Luminumbra::world::RuntimeCheckpoint;
using Luminumbra::world::RuntimeCheckpointReport;
using Luminumbra::world::RuntimeCheckpointSource;
using Luminumbra::world::SessionModule;
using Luminumbra::world::SessionModuleResult;
using Luminumbra::world::SessionModuleState;
using Luminumbra::World::SessionRoster;

constexpr std::uint64_t kFingerprint = 77;
using Trace = std::map<std::uint64_t, std::uint64_t>;

SessionModule RosterModule(SessionRoster& roster) {
    SessionModule module;
    module.checkpoint =
        SessionModuleState{.version = SessionRoster::kStateVersion,
                           .max_bytes = SessionRoster::kMaxStateBytes,
                           .state = &roster,
                           .capture =
                               [](const void* state, std::string& bytes) {
                                   static_cast<const SessionRoster*>(state)->Capture(bytes);
                                   return true;
                               },
                           .restore =
                               [](void* state, std::string_view bytes) {
                                   return static_cast<SessionRoster*>(state)->Restore(bytes);
                               }};
    return module;
}

// Covers the terrain, water, entities and objects, and the exact state of every avatar.
std::uint64_t WorldHash(GameSession& session, const SessionRoster& roster) {
    const auto result = session.CaptureAuthorityHashes({}, P::AuthorityCaptureParts::Composite);
    std::string avatars, players;
    if (!result.capture || !session.CaptureOwnerContinuation(avatars))
        throw std::runtime_error("World hash failed");
    roster.Capture(players);
    const std::string text = result.capture->composite + P::StableChecksum(avatars) + players;
    return Luminumbra::Core::Fnv1a64(
        text.data(), text.size(), Luminumbra::Core::kFnv1a64StandardBasis);
}

// The one way to advance a world, used by the host and by every joined process.
// Input bytes: walk x, walk z, and whether the player drops objects as it goes.
bool ApplyTick(GameSession& session,
               std::vector<PlayerAvatar>& avatars,
               SessionRoster& roster,
               const SessionTickRecord& record) {
    auto& physics = *session.GetPhysicsSystem();
    if (record.tick != session.GetSimulationTickCount() + 1 ||
        !roster.Apply(record, avatars, physics))
        return false;
    if (!record.events.empty())
        session.ConfigureOwnerContinuation(
            avatars, static_cast<std::uint32_t>(avatars.size()), false, false);
    for (const auto& entry : roster.entries())
        physics.set_avatar_wish_velocity(entry.avatar, {0.0f, 0.0f});
    for (const auto& input : record.inputs) {
        const auto* entry = roster.Find(input.player);
        if (!entry || entry->suspended || input.bytes.size() != 3)
            return false;
        const auto axis = [&](std::size_t at) {
            return static_cast<float>(static_cast<std::int8_t>(input.bytes[at])) / 32.0f;
        };
        physics.set_avatar_wish_velocity(entry->avatar, {axis(0), axis(1)});
        if (input.bytes[2] != 0 && record.tick % 16 == 0 &&
            session.SpawnGroundObject(
                7, avatars[entry->avatar].position, 0, static_cast<std::uint32_t>(input.player)) ==
                0)
            return false;
    }
    // The tick steps the avatars itself; the roster then follows their bodies.
    if (session.TickSimulation(session.GetSimulationClock().fixed_dt()) != 1u ||
        session.GetRegionSchedulerFault())
        return false;
    for (std::size_t i = 0; i < avatars.size(); ++i) {
        avatars[i].position = physics.get_avatar_position(i);
        avatars[i].velocity = physics.get_avatar_velocity(i);
    }
    return true;
}

class SessionJoinWorldTest : public testing::Test {
protected:
    Support::HeadlessRoot root;
    Luminumbra::JobSystem jobs;

    void SetUp() override {
        jobs.startup(1);
    }

    std::unique_ptr<GameSession> Fresh(SessionRoster& roster) {
        auto game =
            std::make_unique<GameSession>(OwnerContinuationOptions{.owner_continuation = true});
        game->SetRootPath(root.root_string());
        game->SetJobSystem(&jobs);
        game->SetActiveRegionsEnabled(true);
        game->SetAetherStateEnabled(true);
        if (!game->CreateTransientWorld("Join", "1337", "default") ||
            game->RegisterModule("players", RosterModule(roster)) != SessionModuleResult::Ok)
            throw std::runtime_error("World creation failed: " + game->GetWorldOpenError());
        return game;
    }
};

struct Host {
    SessionRoster roster;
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
        avatars.emplace_back().position = {4, 60, 4};
        ASSERT_EQ(session->GetPhysicsSystem()->create_avatar_character(avatars[0].position), 0u);
        ASSERT_TRUE(roster.Adopt(1, 0));
        session->ConfigureOwnerContinuation(avatars, 1, false, false);
        source = std::make_unique<RuntimeCheckpointSource>(*session);
        SessionJoinHostConfig config;
        config.fingerprint = kFingerprint;
        config.completed_tick = session->GetSimulationTickCount();
        join = std::make_unique<SessionJoinHost>(
            config,
            SessionJoinHostHooks{
                .checkpoint = [this](JoinCheckpoint& out) { return source->Poll(out); },
                .spawn =
                    [this](std::uint64_t player, std::vector<std::uint8_t>& spawn) {
                        PlayerAvatar avatar;
                        avatar.position = {4.0f + 6.0f * static_cast<float>(player), 60, 4};
                        spawn = Luminumbra::World::EncodeAvatarSpawn(avatar);
                        return session->GetPhysicsSystem()->avatar_character_slot_count() ==
                               avatars.size();
                    }});
    }

    void Step() {
        join->Poll();
        const std::vector<SessionInput> local{{1, {20, 9, 1}}};
        const auto& record = join->BeginTick(local);
        events.insert(events.end(), record.events.begin(), record.events.end());
        ASSERT_TRUE(ApplyTick(*session, avatars, roster, record));
        std::optional<std::uint64_t> hash;
        if (record.tick % 4 == 0)
            hash = trace[record.tick] = WorldHash(*session, roster);
        join->EndTick(hash);
    }
    int Count(SessionEventKind kind) const {
        return static_cast<int>(std::ranges::count(events, kind, &SessionEvent::kind));
    }
};

struct Joiner {
    // Outlives world, whose module state can point into its roster.
    std::unique_ptr<Joiner> previous;
    SessionRoster roster;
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
                        return world && report.tick == tick ? JoinWork::Ready : JoinWork::Failed;
                    },
                .apply =
                    [this](const SessionTickRecord& record,
                           bool verify,
                           std::optional<std::uint64_t>& hash) {
                        if (!ApplyTick(world->session(), world->avatars(), roster, record))
                            return false;
                        if (verify)
                            hash = trace[record.tick] = WorldHash(world->session(), roster);
                        return true;
                    }});
    }
    void Step() {
        join->Poll();
        if (active())
            (void)join->SendInput(std::vector<std::uint8_t>{251, 40, 1});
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
    ASSERT_NO_FATAL_FAILURE(host.Start(Fresh(host.roster)));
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
            [this, &joiner] { return Fresh(joiner.roster); },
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
    ASSERT_NO_FATAL_FAILURE(host.Start(Fresh(host.roster)));
    std::shared_ptr<Support::LinkState> link;
    std::unique_ptr<Joiner> joiner;
    const auto connect = [&](std::unique_ptr<Joiner> next, std::optional<SessionResume> resume) {
        joiner = std::move(next);
        link = std::make_shared<Support::LinkState>();
        joiner->Start(
            std::make_shared<Support::LinkEnd>(link, 1),
            [this, roster = &joiner->roster] { return Fresh(*roster); },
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
        ASSERT_NE(host.roster.Find(2), nullptr);
        EXPECT_TRUE(host.roster.Find(2)->suspended);
        auto resume = joiner->join->resume();
        if (!resume)
            FAIL() << "the lost player kept no place to return to";
        auto next = std::make_unique<Joiner>();
        if (keeps_world) {
            std::string players;
            joiner->roster.Capture(players);
            ASSERT_TRUE(next->roster.Restore(players));
            // The old world refers to the old roster, so only its owner moves.
            next->world = std::move(joiner->world);
            next->previous = std::exchange(joiner, nullptr);
        } else {
            resume->completed_tick = resume->completed_hash = 0;
        }
        ASSERT_NO_FATAL_FAILURE(connect(std::move(next), resume));
        ASSERT_NO_FATAL_FAILURE(steps(5000, active));
        ASSERT_TRUE(joiner->active())
            << joiner->error << DescribeSessionJoinRefusal(joiner->join->refusal());
        ASSERT_NO_FATAL_FAILURE(steps(40, never));
        EXPECT_EQ(joiner->restores, keeps_world ? 0 : 1);
        EXPECT_EQ(joiner->join->player(), 2u);
        EXPECT_FALSE(host.roster.Find(2)->suspended);
        EXPECT_EQ(host.avatars.size(), 2u);
        ExpectSameTrace(host.trace, joiner->trace);
        EXPECT_GE(joiner->trace.rbegin()->first + 16, host.trace.rbegin()->first);
    }
    EXPECT_EQ(host.Count(SessionEventKind::Activate), 1);
    EXPECT_EQ(host.Count(SessionEventKind::Suspend), 2);
    EXPECT_EQ(host.Count(SessionEventKind::Resume), 2);
    EXPECT_EQ(host.Count(SessionEventKind::Depart), 0);
}

TEST_F(SessionJoinWorldTest, RosterRefusesEventsThatDoNotFit) {
    SessionRoster roster;
    auto session = Fresh(roster);
    auto& physics = *session->GetPhysicsSystem();
    std::vector<PlayerAvatar> avatars(1);
    avatars[0].position = {4, 60, 4};
    ASSERT_EQ(physics.create_avatar_character(avatars[0].position), 0u);
    ASSERT_TRUE(roster.Adopt(1, 0));
    EXPECT_FALSE(roster.Adopt(1, 1));
    EXPECT_FALSE(roster.Adopt(2, 0));
    const auto spawn = Luminumbra::World::EncodeAvatarSpawn(avatars[0]);
    const auto apply = [&](std::vector<SessionEvent> events) {
        SessionTickRecord record;
        record.tick = 1;
        record.events = std::move(events);
        return roster.Apply(record, avatars, physics);
    };
    using Kind = SessionEventKind;
    for (const auto& bad : std::vector<std::vector<SessionEvent>>{
             {{Kind::Activate, 1, 1, spawn}},
             {{Kind::Activate, 2, 1, {}}},
             {{Kind::Activate, 2, 1, std::vector<std::uint8_t>(16, 0xFF)}},
             {{Kind::Depart, 9, 1, {}}},
             {{Kind::Resume, 1, 1, {}}},
             {{Kind::Activate, 2, 1, spawn}, {Kind::Suspend, 3, 1, {}}}}) {
        EXPECT_FALSE(apply(bad));
        EXPECT_EQ(avatars.size(), 1u);
        EXPECT_EQ(roster.entries().size(), 1u);
        EXPECT_EQ(physics.avatar_character_slot_count(), 1u);
    }
    // One player leaves in the tick in which two others arrive.
    ASSERT_TRUE(apply({{Kind::Activate, 2, 1, spawn}}));
    ASSERT_TRUE(apply({{Kind::Depart, 1, 1, {}},
                       {Kind::Suspend, 2, 1, {}},
                       {Kind::Activate, 5, 1, spawn},
                       {Kind::Activate, 6, 1, spawn}}));
    ASSERT_EQ(avatars.size(), 3u);
    EXPECT_EQ(physics.avatar_character_slot_count(), 3u);
    EXPECT_EQ(roster.Find(1), nullptr);
    ASSERT_NE(roster.Find(2), nullptr);
    ASSERT_NE(roster.Find(6), nullptr);
    EXPECT_EQ(roster.Find(2)->avatar, 0u);
    EXPECT_TRUE(roster.Find(2)->suspended);
    EXPECT_EQ(roster.Find(6)->avatar, 2u);

    std::string bytes, again;
    roster.Capture(bytes);
    SessionRoster restored;
    ASSERT_TRUE(restored.Restore(bytes));
    restored.Capture(again);
    EXPECT_EQ(again, bytes);
    for (std::size_t size = 0; size < bytes.size(); ++size)
        EXPECT_FALSE(restored.Restore(std::string_view(bytes).substr(0, size))) << size;
    EXPECT_FALSE(restored.Restore(bytes + '\0'));
    EXPECT_FALSE(restored.Restore(std::string(SessionRoster::kMaxStateBytes + 1, '\x01')));
    restored.Capture(again);
    EXPECT_EQ(again, bytes);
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
        ASSERT_NO_FATAL_FAILURE(host.Start(Fresh(host.roster)));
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
                return Fresh(joiner.roster);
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
