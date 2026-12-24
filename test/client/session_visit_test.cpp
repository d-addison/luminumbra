// The player's stay in a hosted world, as the graphical client uses it: SessionVisit joins a
// SessionHost over local connections. No window and no graphics.

#include "../support/GameSessionTestWorld.h"

#include "luminumbra_client/session/SessionCredentials.h"
#include "luminumbra_client/session/SessionVisit.h"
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
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
namespace fs = std::filesystem;
namespace Net = Luminumbra::Net;
namespace Server = Luminumbra::Server;
namespace Support = Luminumbra::TestSupport;
using Luminumbra::Client::SessionCredentials;
using Luminumbra::Client::SessionVisit;
using Luminumbra::Client::VisitFailure;
using Luminumbra::Client::VisitState;
using Luminumbra::Client::VisitTarget;
using Refusal = Net::SessionJoinRefusal;

struct TempFolder {
    fs::path path = Support::CreateUniqueTempDirectory("luminumbra_credentials_test_");
    ~TempFolder() {
        std::error_code error;
        fs::remove_all(path, error);
    }
};

Net::SessionResume Somebody(std::uint64_t player) {
    Net::SessionResume resume;
    resume.player = player;
    for (std::size_t i = 0; i < resume.credential.size(); ++i)
        resume.credential[i] = static_cast<std::uint8_t>(i * 7 + 3);
    resume.completed_tick = 99;
    resume.completed_hash = 98;
    return resume;
}

fs::path OnlyFile(const fs::path& directory) {
    std::vector<fs::path> files;
    for (const auto& entry : fs::directory_iterator(directory))
        files.push_back(entry.path());
    return files.size() == 1 ? files[0] : fs::path();
}

TEST(SessionCredentials, ReturnsWhatItKeptForThatServerOnly) {
    const TempFolder folder;
    const SessionCredentials store(folder.path / "players");
    EXPECT_FALSE(store.Load("10.0.0.2:5000/default/7"));
    ASSERT_TRUE(store.Save("10.0.0.2:5000/default/7", Somebody(12)));
    const auto kept = store.Load("10.0.0.2:5000/default/7");
    ASSERT_TRUE(kept);
    EXPECT_EQ(kept->player, 12u);
    EXPECT_EQ(kept->credential, Somebody(12).credential);
    EXPECT_TRUE(kept->entered);
    EXPECT_EQ(kept->completed_tick, 0u) << "a new process has no world to continue";
    EXPECT_EQ(kept->completed_hash, 0u);
    EXPECT_FALSE(store.Load("10.0.0.2:5001/default/7"));

    ASSERT_TRUE(store.Save("10.0.0.2:5000/default/7", Somebody(13)));
    EXPECT_EQ(store.Load("10.0.0.2:5000/default/7")->player, 13u);
    const auto file = OnlyFile(folder.path / "players");
    ASSERT_FALSE(file.empty()) << "no draft stays behind";
#if !defined(_WIN32)
    EXPECT_EQ(fs::status(file).permissions(), fs::perms::owner_read | fs::perms::owner_write);
    EXPECT_EQ(fs::status(folder.path / "players").permissions(), fs::perms::owner_all);
#endif
    store.Forget("10.0.0.2:5000/default/7");
    EXPECT_FALSE(store.Load("10.0.0.2:5000/default/7"));
}

TEST(SessionCredentials, IgnoresFilesThatAreNotItsOwn) {
    const TempFolder folder;
    const SessionCredentials store(folder.path);
    ASSERT_TRUE(store.Save("a", Somebody(12)));
    const auto file = OnlyFile(folder.path);
    std::string good;
    {
        std::ifstream in(file, std::ios::binary);
        good.assign(std::istreambuf_iterator<char>(in), {});
    }
    const auto loads = [&](const std::string& text) {
        std::ofstream(file, std::ios::binary | std::ios::trunc) << text;
        return store.Load("a").has_value();
    };
    const auto changed = [&good](const std::string& from, const std::string& to) {
        auto text = good;
        const auto at = text.find(from);
        EXPECT_NE(at, std::string::npos) << from;
        return at == std::string::npos ? std::string() : text.replace(at, from.size(), to);
    };
    ASSERT_TRUE(loads(good));
    EXPECT_FALSE(loads(""));
    EXPECT_FALSE(loads(good.substr(0, good.size() / 2)));
    EXPECT_FALSE(loads(good + std::string(5000, ' '))) << "too long";
    EXPECT_FALSE(loads("[1]"));
    EXPECT_FALSE(loads(changed(R"("schema":"1")", R"("schema":"2")")));
    EXPECT_FALSE(loads(changed(R"("server":"a")", R"("server":"b")")));
    EXPECT_FALSE(loads(changed(R"("player":"12")", R"("player":"0")")));
    EXPECT_FALSE(loads(changed(R"("player":"12")", R"("player":"12x")")));
    EXPECT_FALSE(loads(changed(R"("player":"12")", R"("player":12)")));
    EXPECT_FALSE(loads(changed(R"("credential":")", R"("credential":"0)")));
    EXPECT_FALSE(loads(changed(R"("credential":"03)", R"("credential":"zz)")));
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
    SessionCredentials credentials{root.path() / "players"};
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
        SessionVisit visit(&credentials);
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
        SessionVisit visit(&credentials);
        ASSERT_TRUE(visit.Begin(Target()));
        EXPECT_TRUE(visit.returning());
        ASSERT_TRUE(Until(visit, VisitState::Active)) << visit.detail();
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
    SessionVisit visit(&credentials);
    ASSERT_TRUE(visit.Begin(Target()));
    EXPECT_FALSE(visit.returning()) << "leaving gives the place up";
    ASSERT_TRUE(Until(visit, VisitState::Active)) << visit.detail();
    EXPECT_NE(visit.guest()->player(), player);
}

TEST_F(SessionVisitTest, ALostConnectionContinuesTheSameWorld) {
    ASSERT_NO_FATAL_FAILURE(Host());
    relay = std::make_unique<Relay>(host.status().port);
    SessionVisit visit(&credentials);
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

TEST_F(SessionVisitTest, AHostThatForgotThePlayerTakesItAsSomebodyNew) {
    ASSERT_NO_FATAL_FAILURE(Host());
    const auto port = host.status().port;
    const auto world_id = host.status().world_id;
    SessionVisit visit(&credentials);
    ASSERT_TRUE(visit.Begin(Target()));
    ASSERT_TRUE(Until(visit, VisitState::Active)) << visit.detail();

    host.Stop();
    ASSERT_TRUE(Until(visit, VisitState::Reconnecting));
    ASSERT_NO_FATAL_FAILURE(Host(port, world_id));
    ASSERT_TRUE(Until(visit, VisitState::Failed));
    EXPECT_EQ(visit.failure(), VisitFailure::Refused);
    EXPECT_EQ(visit.refusal(), Refusal::Credential);

    ASSERT_TRUE(visit.BeginAsNewPlayer());
    EXPECT_FALSE(visit.returning());
    ASSERT_TRUE(Until(visit, VisitState::Active)) << visit.detail();
}

TEST_F(SessionVisitTest, CancelKeepsThePlaceOfAReturningPlayer) {
    ASSERT_NO_FATAL_FAILURE(Host());
    {
        SessionVisit visit(&credentials);
        ASSERT_TRUE(visit.Begin(Target()));
        ASSERT_TRUE(Until(visit, VisitState::Active)) << visit.detail();
    }
    {
        SessionVisit visit(&credentials);
        ASSERT_TRUE(visit.Begin(Target()));
        visit.Cancel();
        ASSERT_TRUE(Until(visit, VisitState::Idle));
        ASSERT_TRUE(visit.Begin(Target())) << "the visit can be used again";
        EXPECT_TRUE(visit.returning());
        visit.Cancel();
        ASSERT_TRUE(Until(visit, VisitState::Idle));
    }
}

TEST_F(SessionVisitTest, NobodyAtTheAddressIsNamed) {
    std::uint16_t port = 0;
    {
        Net::TcpListener closed;
        ASSERT_TRUE(closed.Listen(0, 1, "127.0.0.1"));
        port = closed.port();
    }
    SessionVisit visit(&credentials);
    auto target = Target();
    target.port = port;
    ASSERT_TRUE(visit.Begin(std::move(target)));
    ASSERT_TRUE(Until(visit, VisitState::Failed));
    EXPECT_EQ(visit.failure(), VisitFailure::Unreachable);
    EXPECT_EQ(visit.world(), nullptr);
}

TEST_F(SessionVisitTest, AHostWithAnotherWorldIsRefusedByName) {
    ASSERT_NO_FATAL_FAILURE(Host());
    SessionVisit visit(&credentials);
    auto target = Target();
    target.world.seed = "4242";
    ASSERT_TRUE(visit.Begin(std::move(target)));
    ASSERT_TRUE(Until(visit, VisitState::Failed));
    EXPECT_EQ(visit.failure(), VisitFailure::Refused);
    EXPECT_EQ(visit.refusal(), Refusal::Incompatible);
}
} // namespace
