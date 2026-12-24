// A world hosted inside the player's own program, joined over a real local connection. This is
// what the graphical client does when it hosts.

#include "../support/GameSessionTestWorld.h"

#include "luminumbra_common/net/LockstepSession.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_server/SessionGuest.h"
#include "luminumbra_server/SessionHost.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>

namespace {
namespace Support = Luminumbra::TestSupport;
using namespace Luminumbra::Net;
using Luminumbra::Server::ServerWorldRunnerConfig;
using Luminumbra::Server::SessionGuest;
using Luminumbra::Server::SessionHost;
using Luminumbra::Server::SessionHostConfig;
using Luminumbra::Server::SessionHostState;

class SessionHostTest : public testing::Test {
protected:
    Support::HeadlessRoot root;
    SessionHost host;
    std::shared_ptr<TcpTransport> link;
    // Of the last join: the most that was still to come and had arrived.
    std::size_t transfer = 0;
    std::size_t transferred = 0;

    ServerWorldRunnerConfig World() const {
        ServerWorldRunnerConfig config;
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
    SessionHostConfig Hosted() const {
        SessionHostConfig config;
        config.world = World();
        config.world.save_root = root.path() / "hosted";
        config.address = "127.0.0.1";
        return config;
    }
    static bool Until(const std::function<bool()>& done) {
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(90);
        while (!done()) {
            if (std::chrono::steady_clock::now() > end)
                return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
        return true;
    }
    void Run(SessionHostConfig config) {
        ASSERT_TRUE(host.Start(std::move(config)));
        ASSERT_TRUE(Until([this] { return host.status().state != SessionHostState::Starting; }));
        ASSERT_EQ(host.status().state, SessionHostState::Running) << host.status().error;
        ASSERT_NE(host.status().port, 0);
    }
    void Join(SessionGuest& guest, SessionJoinClientConfig config = {}) {
        link = std::make_shared<TcpTransport>();
        transfer = transferred = 0;
        ASSERT_TRUE(link->Connect("127.0.0.1", host.status().port));
        ASSERT_TRUE(guest.Connect(link, std::move(config))) << guest.error();
        const bool active = Until([&] {
            guest.Poll();
            transfer = std::max(transfer, guest.transfer_bytes());
            transferred = std::max(transferred, guest.transferred_bytes());
            return guest.phase() == SessionJoinPhase::Active ||
                   guest.phase() == SessionJoinPhase::Failed;
        });
        ASSERT_TRUE(active);
        ASSERT_EQ(guest.phase(), SessionJoinPhase::Active)
            << DescribeSessionJoinRefusal(guest.refusal()) << guest.error();
    }
};

TEST_F(SessionHostTest, ItsOwnerJoinsAndReturnsLikeEverybodyElse) {
    ASSERT_NO_FATAL_FAILURE(Run(Hosted()));
    const auto status = host.status();
    EXPECT_EQ(status.seed, 1337u);
    EXPECT_FALSE(host.Start(Hosted())) << "one world at a time";

    std::uint64_t player = 0;
    SessionJoinClientConfig returning;
    {
        SessionGuest guest(World(), root.path());
        ASSERT_TRUE(guest.Prepare()) << guest.error();
        ASSERT_NO_FATAL_FAILURE(Join(guest));
        EXPECT_GT(transfer, 0u);
        EXPECT_GT(transferred, 0u);
        EXPECT_LE(transferred, transfer);
        player = guest.player();
        const auto entered = guest.completed_tick();
        ASSERT_TRUE(Until([&] {
            guest.Poll();
            return guest.body() && guest.completed_tick() > entered + 20;
        }));
        EXPECT_EQ(guest.phase(), SessionJoinPhase::Active);
        EXPECT_TRUE(Until([this] { return host.status().players == 1; }));
        ASSERT_TRUE(guest.resume().has_value());
        auto resume = guest.resume().value_or(SessionResume{});
        // The program ends without a word. Only this much of its world was written down.
        resume.completed_tick = 0;
        resume.completed_hash = 0;
        returning.resume = resume;
    }
    {
        SessionGuest guest(World(), root.path());
        ASSERT_TRUE(guest.Prepare()) << guest.error();
        ASSERT_NO_FATAL_FAILURE(Join(guest, returning));
        EXPECT_EQ(guest.player(), player) << "the credential names the same player";
        EXPECT_EQ(host.status().players, 1u);

        guest.Leave();
        EXPECT_TRUE(Until([&guest] {
            guest.Poll();
            return guest.phase() == SessionJoinPhase::Failed;
        }));
        EXPECT_TRUE(Until([this] { return host.status().players == 0; }));
    }
    host.Stop();
    EXPECT_EQ(host.status().state, SessionHostState::Stopped) << host.status().error;
    EXPECT_FALSE(host.status().save_failed);

    // The world is where the owner asked, and an owner can host it again.
    auto again = Hosted();
    again.world.world_id = status.world_id;
    ASSERT_TRUE(std::filesystem::exists(root.path() / "hosted/worlds/saves" / status.world_id));
    ASSERT_NO_FATAL_FAILURE(Run(std::move(again)));
    EXPECT_EQ(host.status().world_id, status.world_id);
    EXPECT_EQ(host.status().seed, 1337u);
}

TEST_F(SessionHostTest, AWorldIsReleasedBeforeACheckpointReplacesIt) {
    auto config = Hosted();
    config.world.session_host.emplace().history_ticks = 300;
    ASSERT_NO_FATAL_FAILURE(Run(std::move(config)));
    SessionGuest guest(World(), root.path());
    int released = 0;
    guest.before_replace = [&] {
        EXPECT_NE(guest.world(), nullptr) << "it is still there";
        ++released;
    };
    ASSERT_TRUE(guest.Prepare()) << guest.error();
    ASSERT_NO_FATAL_FAILURE(Join(guest));
    EXPECT_EQ(released, 0) << "there was no world before the first checkpoint";
    const auto player = guest.player();

    link->Close();
    ASSERT_TRUE(Until([&guest] {
        guest.Poll();
        return guest.phase() == SessionJoinPhase::Failed;
    }));
    EXPECT_EQ(guest.refusal(), SessionJoinRefusal::Closed);
    ASSERT_NE(guest.world(), nullptr) << "a lost player keeps the last world";
    const auto lost = host.status().ticks;
    ASSERT_TRUE(Until([&] { return host.status().ticks > lost + 360; }));
    ASSERT_NO_FATAL_FAILURE(Join(guest));
    EXPECT_EQ(guest.player(), player);
    EXPECT_EQ(guest.restores(), 2u) << "the host no longer had the ticks it missed";
    EXPECT_EQ(released, 1);
}

TEST_F(SessionHostTest, ATakenPortIsNamed) {
    TcpListener other;
    ASSERT_TRUE(other.Listen(0, 1, "127.0.0.1"));
    auto config = Hosted();
    config.port = other.port();
    ASSERT_TRUE(host.Start(std::move(config)));
    ASSERT_TRUE(Until([this] { return !host.Busy(); }));
    EXPECT_EQ(host.status().state, SessionHostState::Failed);
    EXPECT_NE(host.status().error.find(std::to_string(other.port())), std::string::npos)
        << host.status().error;
    ASSERT_NO_FATAL_FAILURE(Run(Hosted())) << "a failed host can start again";
}
} // namespace
