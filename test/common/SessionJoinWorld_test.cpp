#include "../support/SessionBodyWorld.h"
#include "../support/SessionJoinLink.h"
#include "../support/WaterSchedulerFixture.h"

#include "luminumbra_common/components/CombustionComponents.h"
#include "luminumbra_common/components/IrrigationComponents.h"
#include "luminumbra_common/components/SoilComponents.h"
#include "luminumbra_common/game/RuntimeCheckpoint.h"
#include "luminumbra_common/net/SessionJoin.h"
#include "luminumbra_common/systems/FarmingSystem.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/PlantDiseaseSystem.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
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

    std::unique_ptr<GameSession> FoliageSource(const Support::HeadlessRoot& directory,
                                               SessionPlayers& players) {
        return Support::SessionBodyWorld(
            directory.root_string(), jobs, players, {}, {}, /*persistent=*/true);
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

namespace Plants = luminumbra::foliage;
namespace Components = Luminumbra::Components;

void ChangePlants(GameSession& session, std::uint64_t tick) {
    auto& registry = session.GetRegistry();
    if (tick == 1) {
        session.SetReplicatedSimulationAnchors({});
        session.PinActiveRegion({0, 0}, true);
        session.PinActiveRegion({1, 0}, true);
    }
    if (tick == 2) {
        const auto spring = Support::ClockTestPlant(registry, {511, 20, 8});
        registry.emplace<Components::SoilFeederComponent>(spring);
        registry.emplace<Components::WaterSourceComponent>(spring).output = 16000;
    }
    if (tick % 24 == 3) {
        const auto seed = Plants::PlantSeed(registry, {24, 20, 8}, {}, 0, tick - 1);
        ASSERT_TRUE(registry.valid(seed));
        registry.emplace<Components::SoilFeederComponent>(seed);
        registry.patch<Components::PlantGrowthComponent>(seed, [](auto& growth) {
            growth.stage = static_cast<std::uint8_t>(Components::PlantStage::Mature);
        });
    }
    if (tick % 24 == 16) {
        Plants::FarmingController farm;
        const auto plants =
            registry.view<const Components::PlantTag, const Components::SoilFeederComponent>(
                entt::exclude<Components::WaterSourceComponent>);
        ASSERT_NE(plants.begin(), plants.end());
        const auto target = *plants.begin();
        ASSERT_TRUE(farm.Harvest(registry, target).harvestable);
        ASSERT_FALSE(registry.valid(target));
    }
    if (tick == 20) {
        const auto infected = Support::ClockTestPlant(registry, {32, 20, 8});
        auto& health = registry.emplace<Components::PlantHealthComponent>(infected);
        health.state = static_cast<std::uint8_t>(Components::PlantDiseaseState::Infected);
        health.resistance = 0;
        health.infected_ticks = Plants::kSickTicks - 1;
    }
    if (tick == 42) {
        const auto burning = Support::ClockTestPlant(registry, {48, 20, 8});
        auto& fuel = registry.emplace<Components::CombustibleComponent>(burning);
        fuel.set_state(Components::BurnState::Burning);
        fuel.burn_ticks_remaining = 3;
    }
}

void CompareFoliage(Host& kept, Host& rebuilt) {
    ASSERT_TRUE(kept.session->SameFoliageIndexes(*rebuilt.session));
    EXPECT_EQ(kept.session->GetFieldPages().serialize(),
              rebuilt.session->GetFieldPages().serialize());
    EXPECT_EQ(WorldHash(*kept.session, kept.players), WorldHash(*rebuilt.session, rebuilt.players));
}

TEST_F(SessionJoinWorldTest, FoliageSourceSavesItsCanonicalGeneration) {
    Host source;
    source.session = FoliageSource(root, source.players);
    for (std::uint64_t tick = 1; tick <= 2; ++tick) {
        ASSERT_NO_FATAL_FAILURE(ChangePlants(*source.session, tick));
        SessionTickRecord record;
        record.tick = tick;
        ASSERT_TRUE(
            Support::AdvanceSession(*source.session, source.avatars, source.players, record));
    }
    ASSERT_GT(source.session->GetFoliageMoisture({511, 20, 8}), 0);
    ASSERT_TRUE(source.session->SaveWorldState()) << source.session->GetWorldOpenError();
    SessionPlayers players;
    auto restored = Fresh(players);
    ASSERT_TRUE(restored->LoadWorldStateFrom(source.session->GetWorldSaveDir()))
        << restored->GetWorldOpenError();
    EXPECT_EQ(restored->GetSimulationTickCount(), 2u);
    EXPECT_EQ(restored->GetFieldPages().serialize(), source.session->GetFieldPages().serialize());
    EXPECT_EQ(restored->ComputePlantSubHash(), source.session->ComputePlantSubHash());
}

TEST_F(SessionJoinWorldTest, FoliageMatchesFullRebuildThroughUnloadReloadAndJoin) {
    const auto save = root.path() / "planted";
    {
        const Support::HeadlessRoot reference_root;
        Host kept, rebuilt;
        kept.session = FoliageSource(root, kept.players);
        rebuilt.session = FoliageSource(reference_root, rebuilt.players);
        ASSERT_FALSE(kept.session->GetMetadata().worldId.empty());
        ASSERT_FALSE(rebuilt.session->GetMetadata().worldId.empty());
        ASSERT_FALSE(kept.session->GetWorldSaveDir().empty());
        ASSERT_FALSE(rebuilt.session->GetWorldSaveDir().empty());
        ASSERT_NE(kept.session->GetWorldSaveDir().string(),
                  rebuilt.session->GetWorldSaveDir().string());
        rebuilt.session->RebuildFoliageEachTickForTesting();
        for (std::uint64_t tick = 1; tick <= 144; ++tick) {
            SCOPED_TRACE(tick);
            for (auto* world : {&kept, &rebuilt}) {
                ASSERT_NO_FATAL_FAILURE(ChangePlants(*world->session, tick));
                SessionTickRecord record;
                record.tick = tick;
                ASSERT_TRUE(Support::AdvanceSession(
                    *world->session, world->avatars, world->players, record));
            }
            ASSERT_NO_FATAL_FAILURE(CompareFoliage(kept, rebuilt));
        }
        const auto& live = kept.session->GetRegistry();
        const auto fuels = live.view<const Components::CombustibleComponent>();
        const auto sick = live.view<const Components::PlantHealthComponent>();
        ASSERT_EQ(fuels.size(), 1u);
        ASSERT_EQ(sick.size(), 1u);
        EXPECT_TRUE(Plants::PlantStandsDead(live, fuels.front()));
        EXPECT_TRUE(Plants::PlantStandsDead(live, sick.front()));
        EXPECT_GT(kept.session->GetFoliageMoisture({512, 20, 8}), 0);
        EXPECT_LT(kept.session->GetFoliageIndexWork().flattened_pages,
                  rebuilt.session->GetFoliageIndexWork().flattened_pages);
        const auto reference = root.path() / "reference";
        ASSERT_TRUE(kept.session->SaveWorldStateTo(save)) << kept.session->GetWorldOpenError();
        ASSERT_TRUE(rebuilt.session->SaveWorldStateTo(reference))
            << rebuilt.session->GetWorldOpenError();
        using Save = Luminumbra::Persistence::WorldSaveService;
        const auto members = std::to_array(
            {&Save::plant_entities_path, &Save::field_pages_path, &Save::active_regions_path});
        for (const auto member : members) {
            const auto bytes = Support::ReadClockTestFile(member(save));
            ASSERT_FALSE(bytes.empty()) << member(save).filename().string();
            EXPECT_EQ(bytes, Support::ReadClockTestFile(member(reference)));
        }
    }

    // Both sessions have been destroyed. Load the same disk generation into fresh
    // hosts, then feed the real join host's records to both on every fixed tick.
    Host kept, rebuilt;
    for (auto* world : {&kept, &rebuilt}) {
        auto loaded = Fresh(world->players);
        ASSERT_TRUE(loaded->LoadWorldStateFrom(save)) << loaded->GetWorldOpenError();
        ASSERT_EQ(loaded->GetSimulationTickCount(), 144u);
        ASSERT_EQ(loaded->GetFoliageIndexWork(), GameSession::FoliageIndexWork{});
        if (world == &rebuilt) {
            loaded->RebuildFoliageEachTickForTesting();
        }
        ASSERT_NO_FATAL_FAILURE(world->Start(std::move(loaded)));
    }
    auto link = std::make_shared<Support::LinkState>();
    Joiner guest;
    guest.Start(
        std::make_shared<Support::LinkEnd>(link, 1),
        [&] {
            auto receiver = Fresh(*guest.players);
            receiver->RebuildFoliageEachTickForTesting();
            return receiver;
        },
        root.path());
    ASSERT_TRUE(kept.join->AddConnection(std::make_shared<Support::LinkEnd>(link, 0)));
    int active_ticks = 0;
    for (int step = 0; step < 900 && active_ticks < 64; ++step) {
        SCOPED_TRACE(step);
        kept.join->Poll();
        const auto& record = kept.join->BeginTick();
        for (auto* world : {&kept, &rebuilt}) {
            ASSERT_TRUE(
                Support::AdvanceSession(*world->session, world->avatars, world->players, record));
        }
        ASSERT_NO_FATAL_FAILURE(CompareFoliage(kept, rebuilt));
        const auto hash = WorldHash(*kept.session, kept.players);
        kept.trace.emplace(record.tick, hash);
        kept.join->EndTick(hash);
        link->Advance();
        guest.Step();
        if (guest.active()) {
            ++active_ticks;
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    ASSERT_EQ(active_ticks, 64) << guest.error << DescribeSessionJoinRefusal(guest.join->refusal());
    ASSERT_GT(guest.restores, 0);
    ASSERT_TRUE(guest.world);
    EXPECT_GT(guest.world->session().GetFoliageIndexWork().flattened_pages, 0u);
    ExpectSameTrace(kept.trace, guest.trace);
}

TEST_F(SessionJoinWorldTest, ACheckpointReportAppearsOnlyOnceItsEncodingHasFinished) {
    Host host;
    ASSERT_NO_FATAL_FAILURE(host.Start(Fresh(host.players)));
    for (int i = 0; i < 5; ++i)
        ASSERT_NO_FATAL_FAILURE(host.Step());
    JoinCheckpoint checkpoint;
    auto work = JoinWork::Pending;
    for (int polls = 0; polls < 20000 && work == JoinWork::Pending; ++polls) {
        work = host.source->Poll(checkpoint);
        if (work != JoinWork::Pending)
            break;
        // The worker may still be writing. Nothing of it can be visible, or a reader that sees
        // a tick would take the size fields that follow it as final.
        EXPECT_EQ(host.source->report().tick, 0u);
        EXPECT_EQ(host.source->report().transfer_bytes, 0u);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ASSERT_EQ(work, JoinWork::Ready);
    const auto& report = host.source->report();
    EXPECT_TRUE(report.error.empty()) << report.error;
    EXPECT_EQ(report.tick, checkpoint.tick);
    EXPECT_GT(report.chunks, 0u);
    EXPECT_GT(report.captured_bytes, 0u);
    ASSERT_NE(checkpoint.bytes, nullptr);
    EXPECT_EQ(report.transfer_bytes, checkpoint.bytes->size());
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
