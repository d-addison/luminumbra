// The player's stay in a hosted world, as the graphical client uses it: SessionVisit joins a
// SessionHost over local connections. No window and no graphics.

#include "../support/GameSessionTestWorld.h"
#include "../support/OptionalValue.h"
#include "../support/SessionBodyWorld.h"

#include "luminumbra_client/session/HostedSave.h"
#include "luminumbra_client/session/PlayTogether.h"
#include "luminumbra_client/session/PlayerKey.h"
#include "luminumbra_client/session/SessionVisit.h"
#include "luminumbra_client/session/VisitActions.h"
#include "luminumbra_client/session/VisitScreen.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/net/LockstepSession.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_server/SessionHost.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
namespace fs = std::filesystem;
namespace Net = Luminumbra::Net;
namespace Server = Luminumbra::Server;
namespace Support = Luminumbra::TestSupport;
using Luminumbra::Vec3;
using Luminumbra::Client::AimVisitAction;
using Luminumbra::Client::DescribeVisitFailure;
using Luminumbra::Client::PlayerKey;
using Luminumbra::Client::PlayStage;
using Luminumbra::Client::PlayTogether;
using Luminumbra::Client::PlayTogetherConfig;
using Luminumbra::Client::SessionVisit;
using Luminumbra::Client::VisitActionText;
using Luminumbra::Client::VisitFailure;
using Luminumbra::Client::VisitState;
using Luminumbra::Client::VisitTarget;
using Refusal = Net::SessionJoinRefusal;

struct TempFolder {
    fs::path path = Support::CreateUniqueTempDirectory("luminumbra_visit_test_");
    ~TempFolder() {
        std::error_code error;
        fs::remove_all(path, error);
    }
};

// Red: every start of the game is somebody new, or a host can follow a player to other worlds.
TEST(PlayerKeyTest, AnInstallationHasOneSecretPerWorld) {
    const TempFolder folder;
    const auto file = folder.path / "players" / "player.key";
    const auto secret = PlayerKey(file).For("7", "default");
    ASSERT_TRUE(secret);
    EXPECT_EQ(PlayerKey(file).For("7", "default"), secret) << "a later start of the game";
    EXPECT_NE(PlayerKey(file).For("8", "default"), secret);
    EXPECT_NE(PlayerKey(file).For("7", "flat"), secret);
    EXPECT_NE(PlayerKey(folder.path / "other" / "player.key").For("7", "default"), secret);
#if !defined(_WIN32)
    EXPECT_EQ(fs::status(file).permissions(), fs::perms::owner_read | fs::perms::owner_write);
#endif
}

TEST(PlayerKeyTest, ADamagedKeyIsKeptAndNotUsed) {
    const TempFolder folder;
    const auto file = folder.path / "player.key";
    std::ofstream(file, std::ios::binary) << "short";
    EXPECT_FALSE(PlayerKey(file).For("7", "default"));
    std::ifstream in(file, std::ios::binary);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(in), {}), "short");
}

// Passes frames between a visit and a host, so that a test can cut the connection.
class Relay {
public:
    explicit Relay(std::uint16_t host)
        : m_host(host) {
        EXPECT_TRUE(m_listener.Listen(0, 4, "127.0.0.1"));
    }
    std::uint16_t port() const {
        return m_listener.port();
    }
    void Pass() {
        if (auto accepted = m_listener.AcceptOne()) {
            m_player = std::move(accepted);
            m_server = std::make_unique<Net::TcpTransport>();
            EXPECT_TRUE(m_server->Connect("127.0.0.1", m_host));
        }
        if (!m_player)
            return;
        std::vector<std::uint8_t> frame;
        while (m_player->TryReceiveFrame(frame))
            (void)m_server->SendFrame(frame);
        while (m_server->TryReceiveFrame(frame))
            (void)m_player->SendFrame(frame);
    }
    void Cut() {
        m_player->Close();
        m_server->Close();
        m_player.reset();
        m_server.reset();
    }

private:
    std::uint16_t m_host;
    Net::TcpListener m_listener;
    std::unique_ptr<Net::ILockstepTransport> m_player;
    std::unique_ptr<Net::TcpTransport> m_server;
};

class SessionVisitTest : public testing::Test {
protected:
    Support::HeadlessRoot root;
    PlayerKey key{root.path() / "players" / "player.key"};
    Server::SessionHost host;
    std::unique_ptr<Relay> relay;

    Server::ServerWorldRunnerConfig World() const {
        Server::ServerWorldRunnerConfig config;
        config.root_path = root.root_string();
        config.systems_config_override = luminumbra::core::SystemConfig::FromJsonString(
            R"({"sim":{"active_regions":{"enabled":true}}})");
        config.seed = "1337";
        config.surface_radius = 1;
        config.collision_radius = 1;
        config.test_streaming_radius_cap = 2;
        config.autosave_interval_ticks = 0;
        return config;
    }
    bool Until(const std::function<bool()>& done) const {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(90);
        while (!done()) {
            if (std::chrono::steady_clock::now() > end)
                return false;
            if (relay)
                relay->Pass();
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
        return true;
    }
    bool Until(SessionVisit& visit, VisitState state) const {
        return Until([&] {
            visit.Poll();
            return visit.state() == state;
        });
    }
    void Host(std::uint16_t port = 0, const std::string& world_id = {}) {
        Server::SessionHostConfig config;
        config.world = World();
        config.world.save_root = root.path() / "hosted";
        config.world.world_id = world_id;
        config.address = "127.0.0.1";
        config.port = port;
        ASSERT_TRUE(host.Start(std::move(config)));
        ASSERT_TRUE(
            Until([this] { return host.status().state != Server::SessionHostState::Starting; }));
        ASSERT_EQ(host.status().state, Server::SessionHostState::Running) << host.status().error;
    }
    // Without its secret a host cannot tell who somebody was.
    bool ForgetPlayers() const {
        return fs::remove(root.path() / "hosted" / "session_host.key");
    }
    VisitTarget Target() const {
        VisitTarget target;
        target.world = World();
        target.address = "127.0.0.1";
        target.port = relay ? relay->port() : host.status().port;
        return target;
    }
};

TEST_F(SessionVisitTest, APlayerReturnsAfterARestartUntilItLeaves) {
    ASSERT_NO_FATAL_FAILURE(Host());
    std::uint64_t player = 0;
    {
        SessionVisit visit(&key);
        EXPECT_EQ(visit.world(), nullptr);
        ASSERT_TRUE(visit.Begin(Target()));
        EXPECT_FALSE(visit.Begin(Target())) << "one visit at a time";
        EXPECT_EQ(visit.state(), VisitState::Preparing);
        ASSERT_TRUE(Until(visit, VisitState::Active)) << visit.detail();
        ASSERT_NE(visit.world(), nullptr);
        EXPECT_FALSE(visit.returning());
        EXPECT_EQ(visit.generation(), 1u);
        player = visit.guest()->player();
    }
    {
        SessionVisit visit(&key);
        ASSERT_TRUE(visit.Begin(Target()));
        ASSERT_TRUE(Until(visit, VisitState::Active)) << visit.detail();
        EXPECT_TRUE(visit.returning());
        EXPECT_EQ(visit.guest()->player(), player);

        int released = 0;
        visit.before_release = [&] {
            EXPECT_NE(visit.world(), nullptr);
            ++released;
        };
        visit.Leave();
        ASSERT_TRUE(Until(visit, VisitState::Idle));
        EXPECT_NE(visit.world(), nullptr) << "it stays until the view lets go of it";
        visit.Clear();
        EXPECT_EQ(visit.world(), nullptr);
        EXPECT_EQ(released, 1);
        EXPECT_TRUE(Until([this] { return host.status().players == 0; }));
    }
    SessionVisit visit(&key);
    ASSERT_TRUE(visit.Begin(Target()));
    ASSERT_TRUE(Until(visit, VisitState::Active)) << visit.detail();
    EXPECT_FALSE(visit.returning()) << "leaving gives the place up";
    EXPECT_NE(visit.guest()->player(), player);
}

TEST_F(SessionVisitTest, ALostConnectionContinuesTheSameWorld) {
    ASSERT_NO_FATAL_FAILURE(Host());
    relay = std::make_unique<Relay>(host.status().port);
    SessionVisit visit(&key);
    ASSERT_TRUE(visit.Begin(Target()));
    ASSERT_TRUE(Until(visit, VisitState::Active)) << visit.detail();
    const auto player = visit.guest()->player();
    const auto* world = visit.world();
    const auto tick = visit.guest()->completed_tick();

    relay->Cut();
    ASSERT_TRUE(Until(visit, VisitState::Reconnecting));
    EXPECT_EQ(visit.world(), world) << "the player keeps seeing the last state";
    ASSERT_TRUE(Until(visit, VisitState::Active)) << visit.detail();
    EXPECT_EQ(visit.guest()->player(), player);
    EXPECT_EQ(visit.world(), world);
    EXPECT_EQ(visit.generation(), 1u) << "the host still had the missed ticks";
    EXPECT_GT(visit.guest()->completed_tick(), tick);
    EXPECT_EQ(host.status().players, 1u);
}

TEST_F(SessionVisitTest, ARestartedHostGivesThePlaceBack) {
    ASSERT_NO_FATAL_FAILURE(Host());
    const auto port = host.status().port;
    const auto world_id = host.status().world_id;
    SessionVisit visit(&key);
    ASSERT_TRUE(visit.Begin(Target()));
    ASSERT_TRUE(Until(visit, VisitState::Active)) << visit.detail();
    const auto player = visit.guest()->player();

    host.Stop();
    ASSERT_TRUE(Until(visit, VisitState::Reconnecting));
    ASSERT_NO_FATAL_FAILURE(Host(port, world_id));
    ASSERT_TRUE(Until(visit, VisitState::Active)) << visit.detail();
    EXPECT_EQ(visit.guest()->player(), player);
    EXPECT_EQ(host.status().players, 1u);
}

TEST_F(SessionVisitTest, AHostThatForgotThePlayerTakesItAsSomebodyNew) {
    ASSERT_NO_FATAL_FAILURE(Host());
    const auto port = host.status().port;
    const auto world_id = host.status().world_id;
    SessionVisit visit(&key);
    ASSERT_TRUE(visit.Begin(Target()));
    ASSERT_TRUE(Until(visit, VisitState::Active)) << visit.detail();

    host.Stop();
    ASSERT_TRUE(Until(visit, VisitState::Reconnecting));
    ASSERT_TRUE(ForgetPlayers());
    ASSERT_NO_FATAL_FAILURE(Host(port, world_id));
    ASSERT_TRUE(Until(visit, VisitState::Failed));
    EXPECT_EQ(visit.failure(), VisitFailure::Refused);
    EXPECT_EQ(visit.refusal(), Refusal::Credential);

    ASSERT_TRUE(visit.BeginAsNewPlayer());
    ASSERT_TRUE(Until(visit, VisitState::Active)) << visit.detail();
    EXPECT_FALSE(visit.returning());
}

TEST_F(SessionVisitTest, CancelKeepsThePlaceOfAReturningPlayer) {
    ASSERT_NO_FATAL_FAILURE(Host());
    std::uint64_t player = 0;
    {
        SessionVisit visit(&key);
        ASSERT_TRUE(visit.Begin(Target()));
        ASSERT_TRUE(Until(visit, VisitState::Active)) << visit.detail();
        player = visit.guest()->player();
    }
    SessionVisit visit(&key);
    ASSERT_TRUE(visit.Begin(Target()));
    visit.Cancel();
    ASSERT_TRUE(Until(visit, VisitState::Idle));
    ASSERT_TRUE(visit.Begin(Target())) << "the visit can be used again";
    ASSERT_TRUE(Until(visit, VisitState::Active)) << visit.detail();
    EXPECT_TRUE(visit.returning());
    EXPECT_EQ(visit.guest()->player(), player);
}

// Red: the host opens its world again on another port, and its visitors have lost their places.
TEST_F(SessionVisitTest, AHostIsTheSameAtAnotherAddress) {
    ASSERT_NO_FATAL_FAILURE(Host());
    const auto world_id = host.status().world_id;
    const auto port = host.status().port;
    std::uint64_t player = 0;
    {
        SessionVisit visit(&key);
        ASSERT_TRUE(visit.Begin(Target()));
        ASSERT_TRUE(Until(visit, VisitState::Active)) << visit.detail();
        player = visit.guest()->player();
        host.Stop();
    }
    Net::TcpListener taken;
    (void)taken.Listen(port, 1, "127.0.0.1");
    ASSERT_NO_FATAL_FAILURE(Host(0, world_id));
    ASSERT_NE(host.status().port, port);
    SessionVisit visit(&key);
    ASSERT_TRUE(visit.Begin(Target()));
    ASSERT_TRUE(Until(visit, VisitState::Active)) << visit.detail();
    EXPECT_TRUE(visit.returning());
    EXPECT_EQ(visit.guest()->player(), player);
}

TEST_F(SessionVisitTest, TwoCopiesOfTheGamePlaySideBySide) {
    ASSERT_NO_FATAL_FAILURE(Host());
    SessionVisit first(&key);
    ASSERT_TRUE(first.Begin(Target()));
    ASSERT_TRUE(Until(first, VisitState::Active)) << first.detail();
    SessionVisit second(&key);
    ASSERT_TRUE(second.Begin(Target()));
    ASSERT_TRUE(Until([&] {
        first.Poll();
        second.Poll();
        return second.state() == VisitState::Active;
    })) << second.detail();
    EXPECT_EQ(first.state(), VisitState::Active);
    EXPECT_NE(first.guest()->player(), second.guest()->player());
}

TEST_F(SessionVisitTest, NobodyAtTheAddressIsNamed) {
    std::uint16_t port = 0;
    {
        Net::TcpListener closed;
        ASSERT_TRUE(closed.Listen(0, 1, "127.0.0.1"));
        port = closed.port();
    }
    SessionVisit visit(&key);
    auto target = Target();
    target.port = port;
    ASSERT_TRUE(visit.Begin(std::move(target)));
    ASSERT_TRUE(Until(visit, VisitState::Failed));
    EXPECT_EQ(visit.failure(), VisitFailure::Unreachable);
    EXPECT_EQ(visit.world(), nullptr);
}

TEST_F(SessionVisitTest, AHostWithAnotherWorldIsRefusedByName) {
    ASSERT_NO_FATAL_FAILURE(Host());
    SessionVisit visit(&key);
    auto target = Target();
    target.world.seed = "4242";
    ASSERT_TRUE(visit.Begin(std::move(target)));
    ASSERT_TRUE(Until(visit, VisitState::Failed));
    EXPECT_EQ(visit.failure(), VisitFailure::Refused);
    EXPECT_EQ(visit.refusal(), Refusal::Incompatible);
}

class PlayTogetherTest : public SessionVisitTest {
protected:
    PlayTogetherConfig Config(const char* player) const {
        PlayTogetherConfig config;
        config.world = World();
        config.directory = root.path() / player;
        config.listen = "127.0.0.1";
        return config;
    }
    bool Until(PlayTogether& play, PlayStage stage) const {
        return SessionVisitTest::Until([&] {
            play.Poll();
            return play.stage() == stage;
        });
    }
    // What the browser shows for `host`.
    Net::BrowserServer Row() const {
        const auto status = host.status();
        Net::BrowserServer row;
        row.server.endpoint = "127.0.0.1:" + std::to_string(status.port);
        row.server.max_players = 4;
        row.server.identity.protocol_version = Net::kSessionDiscoveryProtocol;
        row.server.identity.seed = status.seed;
        row.server.identity.preset = status.preset;
        return row;
    }
};

TEST_F(PlayTogetherTest, AHostedWorldIsSavedAndCanBeHostedAgain) {
    PlayTogether play(Config("me"));
    ASSERT_TRUE(play.HostNew("Our valley", "a word", "default")) << play.notice();
    EXPECT_FALSE(play.HostNew("Another", "", "")) << "one world at a time";
    ASSERT_TRUE(Until(play, PlayStage::Playing)) << play.notice();
    EXPECT_TRUE(play.hosting());
    EXPECT_EQ(play.host_status().players, 1u);
    const auto first = play.host_status();
    const auto player = play.visit().guest()->player();
    ASSERT_NE(play.visit().world(), nullptr);
    play.Leave();
    ASSERT_TRUE(Until(play, PlayStage::Idle));
    EXPECT_EQ(play.notice(), "");
    EXPECT_FALSE(play.hosting());
    play.visit().Clear();

    ASSERT_TRUE(play.HostSaved(first.world_id)) << play.notice();
    ASSERT_TRUE(Until(play, PlayStage::Playing)) << play.notice();
    EXPECT_EQ(play.host_status().world_id, first.world_id);
    EXPECT_EQ(play.host_status().seed, first.seed);
    EXPECT_EQ(play.visit().guest()->player(), player) << "its own place, on another port too";
    play.Shutdown();
    EXPECT_EQ(play.stage(), PlayStage::Idle);
    EXPECT_EQ(play.visit().world(), nullptr);
}

TEST_F(PlayTogetherTest, AHostThatCannotStartSaysWhy) {
    Host();
    auto config = Config("me");
    config.port = host.status().port;
    PlayTogether play(std::move(config));
    ASSERT_TRUE(play.HostNew("Our valley", "1", "default"));
    ASSERT_TRUE(Until(play, PlayStage::Idle));
    EXPECT_NE(play.notice().find("in use"), std::string::npos) << play.notice();
    EXPECT_FALSE(play.HostNew("two\nlines", "1", "default"));
    EXPECT_NE(play.notice(), "");
    EXPECT_FALSE(play.HostSaved(""));

    auto other = Config("you");
    other.port = host.status().port;
    other.any_port = true;
    PlayTogether elsewhere(std::move(other));
    ASSERT_TRUE(elsewhere.HostNew("Our valley", "1", "default"));
    ASSERT_TRUE(Until(elsewhere, PlayStage::Playing)) << elsewhere.notice();
    EXPECT_NE(elsewhere.host_status().port, host.status().port);
    elsewhere.Shutdown();
}

TEST_F(PlayTogetherTest, ALaterStartReturnsAndAForgottenPlayerIsSomebodyNew) {
    Host();
    {
        PlayTogether play(Config("me"));
        ASSERT_TRUE(play.Join(Row())) << play.notice();
        ASSERT_TRUE(Until(play, PlayStage::Playing)) << play.notice();
        EXPECT_FALSE(play.hosting());
        EXPECT_FALSE(play.visit().returning());
        play.Shutdown();
    }
    PlayTogether play(Config("me"));
    ASSERT_TRUE(play.Join(Row()));
    ASSERT_TRUE(Until(play, PlayStage::Playing)) << play.notice();
    EXPECT_TRUE(play.visit().returning());
    play.Cancel();
    ASSERT_TRUE(Until(play, PlayStage::Idle));
    play.visit().Clear();

    const auto before = host.status();
    host.Stop();
    ASSERT_TRUE(ForgetPlayers());
    Host(before.port, before.world_id);
    ASSERT_TRUE(play.Join(Row()));
    ASSERT_TRUE(Until(play, PlayStage::Playing)) << play.notice();
    EXPECT_FALSE(play.visit().returning());
    play.Shutdown();
}

TEST_F(PlayTogetherTest, ATypedAddressIsChecked) {
    PlayTogether play(Config("me"));
    for (const char* text : {"",
                             "  ",
                             "my friend",
                             "host.example:24642",
                             "192.168.1",
                             "192.168.1.20:",
                             "127.0.0.1:0",
                             "127.0.0.1:65536",
                             "127.0.0.1:24642:1",
                             "127.0.0.1 24642"}) {
        EXPECT_FALSE(play.JoinAddress(text)) << text;
        EXPECT_NE(play.notice().find("as numbers"), std::string::npos) << text;
        EXPECT_EQ(play.stage(), PlayStage::Idle);
    }
    for (const char* text : {"8.8.8.8", "8.8.8.8:24642"}) {
        EXPECT_FALSE(play.JoinAddress(text));
        EXPECT_EQ(play.notice(),
                  DescribeVisitFailure(VisitFailure::Refused, Refusal::Unprotected, {}));
    }
    ASSERT_TRUE(play.JoinAddress(" 127.0.0.1 "));
    EXPECT_EQ(play.Activity(), "Asking 127.0.0.1:24642");
    play.Cancel();
    ASSERT_TRUE(Until(play, PlayStage::Idle));
    EXPECT_EQ(play.notice(), "") << "the player ended it";
}

// The host answers no discovery request here. Its address alone is enough.
TEST_F(PlayTogetherTest, ATypedAddressNeedsNoDiscovery) {
    ASSERT_NO_FATAL_FAILURE(Host());
    const auto row = Row();
    PlayTogether play(Config("me"));
    ASSERT_TRUE(play.JoinAddress(row.server.endpoint)) << play.notice();
    EXPECT_EQ(play.stage(), PlayStage::Asking);
    ASSERT_TRUE(Until(play, PlayStage::Playing)) << play.notice();
    play.Shutdown();

    auto old = row;
    old.server.identity.protocol_version = Net::kSessionDiscoveryProtocol - 1;
    EXPECT_FALSE(play.Join(old));
    EXPECT_EQ(play.notice(), DescribeVisitFailure(VisitFailure::Refused, Refusal::Version, {}));
    auto silent = row;
    silent.server.max_players = 0;
    EXPECT_FALSE(play.Join(silent)) << "its world is not known yet";
}

TEST_F(PlayTogetherTest, AnAddressWithoutAHostSaysWhy) {
    Net::TcpListener listener;
    ASSERT_TRUE(listener.Listen(0, 4, "127.0.0.1"));
    const auto address = "127.0.0.1:" + std::to_string(listener.port());
    std::vector<std::shared_ptr<Net::ILockstepTransport>> links;
    // Answers every connection with one frame, or with silence.
    const auto ask = [&](const Net::SessionFrame& answer) {
        PlayTogether play(Config("me"));
        EXPECT_TRUE(play.JoinAddress(address));
        EXPECT_TRUE(SessionVisitTest::Until([&] {
            if (std::shared_ptr<Net::ILockstepTransport> link = listener.AcceptOne()) {
                if (!answer.empty()) {
                    EXPECT_TRUE(link->SendFrame(answer));
                }
                links.push_back(std::move(link));
            }
            play.Poll();
            return play.stage() == PlayStage::Idle;
        }));
        return play.notice();
    };
    const auto version = DescribeVisitFailure(VisitFailure::Refused, Refusal::Version, {});
    EXPECT_NE(ask({}).find("not a Luminumbra world"), std::string::npos);
    EXPECT_NE(ask({1, 2, 3}).find("not a Luminumbra world"), std::string::npos);
    EXPECT_EQ(ask(Net::EncodeSessionJoinRefuse(Refusal::Protocol)), version);
    EXPECT_EQ(ask(Net::EncodeSessionWorld(
                  {.version = Net::kSessionJoinVersion + 1, .seed = 1, .preset = "default"})),
              version);
    EXPECT_EQ(ask(Net::EncodeSessionJoinRefuse(Refusal::Unprotected)),
              DescribeVisitFailure(VisitFailure::Refused, Refusal::Unprotected, {}));
    links.clear();
    listener.Close();
    EXPECT_EQ(ask({}), DescribeVisitFailure(VisitFailure::Unreachable, Refusal::None, {}));
}

// Every file below a folder, with its content and time.
std::map<std::string, std::pair<std::string, fs::file_time_type>> Files(const fs::path& folder) {
    std::map<std::string, std::pair<std::string, fs::file_time_type>> files;
    for (const auto& entry : fs::recursive_directory_iterator(folder)) {
        if (!entry.is_regular_file())
            continue;
        std::ifstream in(entry.path(), std::ios::binary);
        files[entry.path().lexically_relative(folder).generic_string()] = {
            std::string(std::istreambuf_iterator<char>(in), {}), entry.last_write_time()};
    }
    return files;
}

std::size_t Entries(const fs::path& folder) {
    std::error_code error;
    const fs::directory_iterator entries(folder, error);
    return error ? 0 : static_cast<std::size_t>(std::distance(entries, {}));
}

// Red: a player who hosts their own world finds it changed, or unusable on their own.
TEST_F(PlayTogetherTest, AHostedSinglePlayerWorldIsACopy) {
    const auto own = root.path() / "own";
    std::string id;
    {
        Luminumbra::JobSystem jobs;
        jobs.startup(1);
        Luminumbra::world::GameSession session;
        session.SetJobSystem(&jobs);
        session.SetRootPath(root.root_string());
        session.SetSaveRootPath(own);
        session.SetActiveRegionsEnabled(true);
        ASSERT_TRUE(session.CreateWorld("My valley", "4242", "default"));
        ASSERT_NE(session.SpawnGroundObject(7, 5200, 0, -1500, 0, 31), 0u);
        ASSERT_TRUE(session.SaveWorld());
        ASSERT_TRUE(session.SaveWorldState());
        id = session.GetMetadata().worldId;
    }
    const auto save = own / "worlds" / "saves" / id;
    const auto before = Files(save);
    ASSERT_FALSE(before.empty());

    auto config = Config("me");
    config.own_directory = own;
    PlayTogether play(std::move(config));
    ASSERT_TRUE(play.HostCopy(id)) << play.notice();
    EXPECT_EQ(play.stage(), PlayStage::StartingHost);
    EXPECT_FALSE(play.HostCopy(id)) << "one world at a time";
    ASSERT_TRUE(Until(play, PlayStage::Playing)) << play.notice();
    const auto hosted = play.host_status();
    EXPECT_EQ(hosted.world_id, id + "_copy1");
    EXPECT_TRUE(Luminumbra::Client::IsWorldCopy(hosted.world_id));
    EXPECT_EQ(hosted.seed, 4242u);
    const auto& objects = play.visit().world()->Session()->GetGroundObjects().objects();
    ASSERT_EQ(objects.size(), 1u) << "the world goes on where it was";
    EXPECT_EQ(objects.begin()->second.payload, 31u);
    play.Leave();
    ASSERT_TRUE(Until(play, PlayStage::Idle));
    EXPECT_EQ(play.notice(), "");
    EXPECT_EQ(Files(save), before);
    play.visit().Clear();

    // The copy goes on as a hosted world, and a second copy does not replace it.
    ASSERT_TRUE(play.HostSaved(hosted.world_id));
    ASSERT_TRUE(Until(play, PlayStage::Playing)) << play.notice();
    play.Shutdown();
    ASSERT_TRUE(play.HostCopy(id));
    ASSERT_TRUE(Until(play, PlayStage::Playing)) << play.notice();
    EXPECT_EQ(play.host_status().world_id, id + "_copy2");
    play.Shutdown();
    EXPECT_EQ(Files(save), before);

    ASSERT_TRUE(play.HostCopy("gone"));
    ASSERT_TRUE(Until(play, PlayStage::Idle));
    EXPECT_NE(play.notice(), "");
}

TEST(WorldCopy, OnlyACompleteSaveIsCopied) {
    using Luminumbra::Client::CopySavedWorld;
    const TempFolder folder;
    const auto from = folder.path / "own";
    const auto to = folder.path / "hosted";
    const auto saves = to / "worlds" / "saves";
    const auto save = from / "worlds" / "saves" / "valley";
    fs::create_directories(save / "regions");
    std::ofstream(save / "regions" / "r.0.0", std::ios::binary) << std::string(3000, 'r');
    EXPECT_NE(CopySavedWorld(from, "valley", to).error, "") << "it has no metadata";
    std::ofstream(save / "world_info.json") << "{}";

    for (const char* outside : {"", ".", "..", "../valley", "a\\b", "c:valley"})
        EXPECT_NE(CopySavedWorld(from, outside, to).error, "") << outside;
    EXPECT_EQ(Entries(saves), 0u);

    const auto copy = CopySavedWorld(from, "valley", to);
    EXPECT_EQ(copy.error, "");
    ASSERT_EQ(copy.world_id, "valley_copy1");
    auto expected = Files(save);
    auto copied = Files(saves / copy.world_id);
    ASSERT_EQ(copied.size(), expected.size());
    for (const auto& [name, file] : expected)
        EXPECT_EQ(copied[name].first, file.first) << name;
    EXPECT_EQ(Entries(to / "worlds" / "copying"), 0u);

    std::stop_source stop;
    stop.request_stop();
    const auto stopped = CopySavedWorld(from, "valley", to, stop.get_token());
    EXPECT_EQ(stopped.world_id, "");
    EXPECT_EQ(stopped.error, "") << "the player asked for it";
    EXPECT_EQ(Entries(to / "worlds" / "copying"), 0u);

    // An interrupted save is first repaired where it belongs.
    fs::create_directory(save / "journal");
    EXPECT_NE(CopySavedWorld(from, "valley", to).error.find("interrupted"), std::string::npos);
    fs::remove(save / "journal");
#if !defined(_WIN32)
    fs::create_symlink(folder.path, save / "regions" / "elsewhere");
    EXPECT_NE(CopySavedWorld(from, "valley", to).error, "");
#endif
    EXPECT_EQ(Entries(saves), 1u);

    EXPECT_FALSE(Luminumbra::Client::IsWorldCopy("valley"));
    EXPECT_FALSE(Luminumbra::Client::IsWorldCopy("valley_copy"));
    EXPECT_FALSE(Luminumbra::Client::IsWorldCopy("valley_copy1b"));
}

TEST(VisitFailureText, EveryRefusalHasItsOwnSentence) {
    std::set<std::string> texts;
    for (auto refusal = static_cast<int>(Refusal::Version);
         refusal <= static_cast<int>(Refusal::Package);
         ++refusal)
        texts.insert(
            DescribeVisitFailure(VisitFailure::Refused, static_cast<Refusal>(refusal), {}));
    EXPECT_EQ(texts.size(), static_cast<std::size_t>(Refusal::Package));
    EXPECT_FALSE(texts.contains(""));
    EXPECT_EQ(DescribeVisitFailure(VisitFailure::None, Refusal::None, {}), "");
    EXPECT_NE(DescribeVisitFailure(VisitFailure::Refused, Refusal::Package, "needs trees 2")
                  .find("needs trees 2"),
              std::string::npos);
}

TEST(VisitActionTextTest, APlayerReadsWhyTheHostRefused) {
    using Kind = Luminumbra::world::SessionActionKind;
    using Result = Luminumbra::world::SessionActionResult;
    Luminumbra::world::SessionHands hands;
    std::set<std::string> texts;
    for (auto result = static_cast<int>(Result::TooFar);
         result <= static_cast<int>(Result::Unsupported);
         ++result)
        texts.insert(VisitActionText(Kind::Harvest, static_cast<Result>(result), hands));
    EXPECT_EQ(texts.size(), static_cast<std::size_t>(Result::Unsupported));
    EXPECT_FALSE(texts.contains(""));
    EXPECT_EQ(VisitActionText(Kind::Dig, Result::Done, hands), "") << "the ground shows it";
    EXPECT_NE(VisitActionText(Kind::Eat, Result::NotFood, hands), "");
    EXPECT_NE(VisitActionText(Kind::Eat, Result::NotHungry, hands),
              VisitActionText(Kind::Eat, Result::NotFood, hands));
    hands.items[2].emplace();
    EXPECT_NE(VisitActionText(Kind::PickUp, Result::Done, hands).find("1 of 4"), std::string::npos);
}

// Red: a player that uses the keys at rest is told that its own hands are too far away.
TEST(VisitActionAimTest, WhatThePlayerLooksAtIsWithinReach) {
    using Kind = Luminumbra::world::SessionActionKind;
    Luminumbra::TestSupport::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(1);
    Luminumbra::world::SessionPlayers players;
    const auto world = Luminumbra::TestSupport::SessionBodyWorld(root.root_string(), jobs, players);
    const auto& terrain = *world->GetWorldSystem();
    const auto& items = world->GetGroundObjects();
    const auto eye = Luminumbra::TestSupport::StandingEye(*world, 100.0f, 100.0f);
    const auto item = eye + Vec3(0.3f, -1.5f, 1.6f);
    const auto mm = Luminumbra::TestSupport::Value(Luminumbra::world::SessionActionAim(item));
    ASSERT_NE(world->SpawnGroundObject(7, mm[0], mm[1], mm[2], 0, 0), 0u);
    for (auto kind = static_cast<int>(Kind::Dig); kind <= static_cast<int>(Kind::Throw); ++kind) {
        SCOPED_TRACE(kind);
        const auto request = AimVisitAction(static_cast<Kind>(kind),
                                            terrain,
                                            items,
                                            eye,
                                            Vec3(0.0f, -0.6f, 0.8f),
                                            "wheat",
                                            nullptr);
        ASSERT_TRUE(request);
        EXPECT_LE(glm::distance(eye, Luminumbra::TestSupport::Value(request).aim),
                  Luminumbra::world::SessionActionReach(static_cast<Kind>(kind)));
    }
    const auto found =
        AimVisitAction(Kind::PickUp, terrain, items, eye, glm::normalize(item - eye), "", nullptr);
    ASSERT_TRUE(found);
    EXPECT_LT(glm::distance(Luminumbra::TestSupport::Value(found).aim, item), 0.01f);
    // Eating needs no target in the world.
    const auto eat = AimVisitAction(Kind::Eat, terrain, items, eye, Vec3(0, 1, 0), "", nullptr);
    ASSERT_TRUE(eat);
    EXPECT_LE(glm::distance(eye, Luminumbra::TestSupport::Value(eat).aim),
              Luminumbra::world::SessionActionReach(Kind::Eat));
    // Equipping goes round the carried items and needs another one.
    Luminumbra::world::SessionHands hands;
    hands.items[0].emplace();
    EXPECT_FALSE(AimVisitAction(Kind::Equip, terrain, items, eye, Vec3(0, 0, 1), "", &hands));
    hands.items[3].emplace();
    ASSERT_TRUE(AimVisitAction(Kind::Equip, terrain, items, eye, Vec3(0, 0, 1), "", &hands));
    EXPECT_EQ(Luminumbra::TestSupport::Value(
                  AimVisitAction(Kind::Equip, terrain, items, eye, Vec3(0, 0, 1), "", &hands))
                  .subject,
              3u);
}

// Red: the menu comes back while a newer copy of the world is on its way, a world that is gone
// stays on screen, or a visit replaces the player's own running world.
TEST(VisitScreenTest, TheScreenFollowsTheVisit) {
    using Screen = Luminumbra::Client::VisitScreen;
    using Stage = Luminumbra::Client::PlayStage;
    // A first join stays on the page until its world is there.
    EXPECT_EQ(NextVisitScreen(Screen::None, Stage::Joining, true, true), Screen::None);
    EXPECT_EQ(NextVisitScreen(Screen::None, Stage::Playing, false, true), Screen::None);
    EXPECT_EQ(NextVisitScreen(Screen::None, Stage::Playing, true, true), Screen::World);
    EXPECT_EQ(NextVisitScreen(Screen::None, Stage::Playing, true, false), Screen::None);
    // The menu is not on screen during a visit, and that must not end it.
    EXPECT_EQ(NextVisitScreen(Screen::World, Stage::Playing, true, false), Screen::World);
    // A silent host leaves the last picture; a replaced world waits for the next one.
    EXPECT_EQ(NextVisitScreen(Screen::World, Stage::Reconnecting, true, false), Screen::World);
    EXPECT_EQ(NextVisitScreen(Screen::Waiting, Stage::Reconnecting, true, false), Screen::Waiting);
    EXPECT_EQ(NextVisitScreen(Screen::Waiting, Stage::Playing, true, false), Screen::World);
    for (const auto over : {Stage::Idle, Stage::Leaving, Stage::StoppingHost}) {
        EXPECT_EQ(NextVisitScreen(Screen::World, over, true, false), Screen::None);
        EXPECT_EQ(NextVisitScreen(Screen::Waiting, over, false, false), Screen::None);
    }
}

// A host that never answers must not hold the player for as long as the system would wait.
TEST(SessionConnect, GivesUpWhenNobodyAnswersInTime) {
    using Clock = std::chrono::steady_clock;
    Luminumbra::Net::TcpListener busy;
    ASSERT_TRUE(busy.Listen(0, 1, "127.0.0.1"));
    // Nobody accepts, so the short queue of waiting connections fills up.
    std::vector<std::unique_ptr<Luminumbra::Net::TcpTransport>> waiting;
    bool refused = false;
    for (int i = 0; i < 16 && !refused; ++i) {
        auto transport = std::make_unique<Luminumbra::Net::TcpTransport>();
        const auto start = Clock::now();
        refused = !transport->Connect("127.0.0.1", busy.port(), 200);
        EXPECT_LT(Clock::now() - start, std::chrono::seconds(5));
        waiting.push_back(std::move(transport));
    }
    EXPECT_TRUE(refused);
}

} // namespace
