// Avatars of a headless host that owns a saved world.
#include "../support/GameSessionTestWorld.h"
#include "luminumbra_common/body/BodyStep.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "luminumbra_common/world/GameSession.h"
#include "luminumbra_server/BalancedBodies.h"
#include "luminumbra_server/ServerWorldRunner.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>

namespace {
namespace body = luminumbra::body;
namespace server = Luminumbra::Server;
using Runner = server::ServerWorldRunner;

constexpr int kAvatars = 3;

server::ServerWorldRunnerConfig DurableConfig(const std::string& root, bool regions) {
    server::ServerWorldRunnerConfig config;
    config.root_path = root;
    config.seed = "1337";
    config.surface_radius = config.collision_radius = config.test_streaming_radius_cap = 1;
    config.finite_hydrology = false;
    config.avatar_count = kAvatars;
    config.heavy_snapshot = true;
    config.systems_config_override = luminumbra::core::SystemConfig::FromJsonString(
        regions ? R"({"sim":{"active_regions":{"enabled":true}}})"
                : R"({"sim":{"active_regions":{"enabled":false}}})");
    return config;
}

// Walk every body for one tick, each in its own direction.
void Walk(Runner& runner) {
    for (auto& entry : runner.Session()->BodyRoster().entries()) {
        const auto& state = entry.ledger.state();
        body::BodyIntentV1 command;
        command.key = state.key;
        command.control_epoch = state.control_epoch;
        command.session_epoch = state.session_epoch;
        command.command_sequence = state.ledger.last_command_sequence + 1;
        command.tick = entry.ledger.next_tick();
        command.axes[state.key.id % 2] = 32767;
        command.pace = 32767;
        ASSERT_EQ(entry.ledger.Admit(command).status, body::AdmitStatus::Accepted);
    }
    ASSERT_EQ(runner.RunFixedTicks(1).ticks_executed, 1u);
}

void ExpectSameBodies(Runner& a, Runner& b) {
    EXPECT_EQ(body::HashRegistry(a.Session()->BodyRoster()),
              body::HashRegistry(b.Session()->BodyRoster()));
    ASSERT_EQ(a.Avatars().size(), b.Avatars().size());
    for (std::size_t i = 0; i < a.Avatars().size(); ++i)
        EXPECT_EQ(a.Avatars()[i].position, b.Avatars()[i].position) << i;
    EXPECT_EQ(a.ComputeWorldHash(), b.ComputeWorldHash());
}

TEST(DurableBodies, PlanFollowsTheAvatarCount) {
    server::ServerWorldRunnerConfig config;
    config.avatar_count = 0;
    EXPECT_TRUE(server::UseDurableBodies(config));
    EXPECT_FALSE(config.body_plan.has_value());
    config.avatar_count = 1;
    ASSERT_TRUE(server::UseDurableBodies(config));
    ASSERT_TRUE(config.body_plan.has_value());
    EXPECT_NO_THROW(static_cast<void>(Runner::DescribeReplayBoot(config)));
    ASSERT_TRUE(server::UseBalancedBodies(config));
    EXPECT_THROW(static_cast<void>(Runner::DescribeReplayBoot(config)), std::invalid_argument);
}

class DurableBodySaves : public testing::TestWithParam<bool> {};

TEST_P(DurableBodySaves, MovingBodiesResumeExactly) {
    Luminumbra::TestSupport::HeadlessRoot root;
    auto config = DurableConfig(root.root_string(), GetParam());
    ASSERT_TRUE(server::UseDurableBodies(config));
    Runner original(config, {.owner_continuation = true});
    ASSERT_TRUE(original.Boot()) << original.GetBootError();
    ASSERT_EQ(original.Session()->BodyRoster().size(), static_cast<std::size_t>(kAvatars));
    const auto start = original.Avatars().front().position;
    for (int tick = 0; tick < 40; ++tick)
        ASSERT_NO_FATAL_FAILURE(Walk(original));
    EXPECT_NE(original.Avatars().front().position, start);
    ASSERT_GT(original.SaveFullSnapshot(), 0u);

    config.world_id = original.Session()->GetMetadata().worldId;
    Runner loaded(config, {.owner_continuation = true});
    ASSERT_TRUE(loaded.Boot()) << loaded.GetBootError();
    ASSERT_NO_FATAL_FAILURE(ExpectSameBodies(original, loaded));
    for (int tick = 0; tick < 30; ++tick) {
        ASSERT_NO_FATAL_FAILURE(Walk(original));
        ASSERT_NO_FATAL_FAILURE(Walk(loaded));
    }
    ASSERT_NO_FATAL_FAILURE(ExpectSameBodies(original, loaded));
}

TEST_P(DurableBodySaves, AnotherRosterIsRefused) {
    Luminumbra::TestSupport::HeadlessRoot root;
    auto config = DurableConfig(root.root_string(), GetParam());
    ASSERT_TRUE(server::UseDurableBodies(config));
    std::string world;
    {
        Runner original(config, {.owner_continuation = true});
        ASSERT_TRUE(original.Boot()) << original.GetBootError();
        ASSERT_NO_FATAL_FAILURE(Walk(original));
        ASSERT_GT(original.SaveFullSnapshot(), 0u);
        world = original.Session()->GetMetadata().worldId;
    }
    config.world_id = world;
    config.avatar_count = kAvatars - 1;
    ASSERT_TRUE(server::UseDurableBodies(config));
    Runner fewer(config, {.owner_continuation = true});
    EXPECT_FALSE(fewer.Boot());
    config.avatar_count = kAvatars;
    config.body_plan.reset();
    Runner legacy(config, {.owner_continuation = true});
    EXPECT_FALSE(legacy.Boot());
}

INSTANTIATE_TEST_SUITE_P(RegionBackends, DurableBodySaves, testing::Bool());

// The standalone server keeps no exact owner save. Its avatars start again at
// the spawn point of the world it loads.
TEST(DurableBodies, StandaloneServerPlacesBodiesAgain) {
    Luminumbra::TestSupport::HeadlessRoot root;
    auto config = DurableConfig(root.root_string(), true);
    config.heavy_snapshot = false;
    ASSERT_TRUE(server::UseDurableBodies(config));
    {
        Runner first(config);
        ASSERT_TRUE(first.Boot()) << first.GetBootError();
        for (int tick = 0; tick < 5; ++tick)
            ASSERT_NO_FATAL_FAILURE(Walk(first));
        config.world_id = first.Session()->GetMetadata().worldId;
        EXPECT_FALSE(first.Shutdown().save_failed);
    }
    Runner second(config);
    ASSERT_TRUE(second.Boot()) << second.GetBootError();
    EXPECT_EQ(second.Session()->BodyRoster().size(), static_cast<std::size_t>(kAvatars));
    ASSERT_NO_FATAL_FAILURE(Walk(second));
}
} // namespace
