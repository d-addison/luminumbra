// The composed player modules on the real session and server host.
//
// Red: the body roster falls back to the default 4 m/s motion, an NPC joins with
// no ground slice, or a second policy can be bound to one key. Green: gait,
// stance, jump and stamina all come from the one Balanced profile.

#include "../support/GameSessionTestWorld.h"
#include "luminumbra_common/animation/RigCompanion.h"
#include "luminumbra_common/body/BipedGaits.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/game/BipedRoster.h"
#include "luminumbra_server/ServerWorldRunner.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {
namespace body = luminumbra::body;
namespace game = luminumbra::game;
namespace server = Luminumbra::Server;
namespace comp = Luminumbra::Components;
using Runner = server::ServerWorldRunner;

constexpr body::BodyKey kPlayer{body::BodyKind::Avatar, 91, 1};
constexpr body::BodyKey kNpc{body::BodyKind::Creature, 91, 1};

std::shared_ptr<const game::BipedPolicy> Policy() {
    std::string error;
    auto policy = game::CompileBalancedBiped(error);
    EXPECT_NE(policy, nullptr) << error;
    return policy;
}

server::ServerWorldRunnerConfig Config(const std::string& root,
                                       std::shared_ptr<const game::BipedPolicy> policy) {
    server::ServerWorldRunnerConfig config;
    config.root_path = root;
    config.seed = "1337";
    config.surface_radius = config.collision_radius = config.test_streaming_radius_cap = 1;
    config.finite_hydrology = false;
    config.avatar_count = 1;
    auto& plan = config.body_plan.emplace();
    plan.owners = {{0, 1, kPlayer}};
    plan.spawn.profile = policy->profile;
    plan.spawn.standing = policy->stances.sets[0];
    plan.spawn.motion = policy->motion;
    plan.spawn.policy_epoch = 1;
    plan.spawn.join_epoch = 5;
    plan.spawn.item_digest = body::Sha256Hex("none");
    plan.spawn.module_digest = body::Sha256Hex(body::kBipedMovementPolicy);
    plan.biped = std::move(policy);
    return config;
}

body::BodyIntentV1 Command(const body::BodyEntry& entry) {
    body::BodyIntentV1 command;
    const auto& state = entry.ledger.state();
    command.key = state.key;
    command.session_epoch = state.session_epoch;
    command.control_epoch = state.control_epoch;
    command.tick = entry.ledger.next_tick();
    command.command_sequence = static_cast<std::uint32_t>(command.tick);
    return command;
}

TEST(BipedRoster, BalancedProfileCompilesWithEveryShippedModule) {
    const auto policy = Policy();
    ASSERT_NE(policy, nullptr);
    EXPECT_EQ(body::MotionPreset(*policy->profile), body::BipedPreset::Balanced);
    for (const auto* id : {"stamina",
                           "ground.actions",
                           "ground.slide",
                           "ground.dive",
                           "ground.dolphin",
                           "ground.jump",
                           "buoyancy",
                           "hands",
                           "melee"})
        EXPECT_NE(policy->profile->find(id), nullptr) << id;
    const auto& arms = policy->arms;
    if (!arms)
        FAIL() << "the shipped policy has no arms";
    EXPECT_FALSE(arms->hurts.empty());
    // Without the view capability no body frame is built and the camera stays behind.
    EXPECT_TRUE(policy->profile->capabilities & body::kCapView);
    // Without a stride the gait phase never advances and no foot ever lands.
    EXPECT_GT(policy->stances.stride_um, 0);
}

TEST(BipedRoster, ReachCoversEveryDirectionAndAQueuedImpulse) {
    const auto policy = Policy();
    ASSERT_NE(policy, nullptr);
    body::BodyState state;
    state.key = kPlayer;
    state.posture = 2;
    state.velocity_mm_s = {-6000, 0, 3000};
    body::BodyEntry entry(state, policy->stances.sets[2]);
    entry.pending.push_back({0, {}, {0, 0, 30000}});
    const auto box = game::BipedReach(entry, *policy);
    EXPECT_LT(box.min_mm[0], -(6000 + 9000) / 30 - 150);
    EXPECT_GT(box.max_mm[2], (3000 + 9000 + 30000) / 30 + 150);
    // Standing headroom is included even though the body is prone.
    EXPECT_GT(box.max_mm[1], 1800 + 5000 / 30);
}

TEST(BipedRoster, OneKeyCannotGetTwoWriters) {
    const auto policy = Policy();
    ASSERT_NE(policy, nullptr);
    body::BodyState state;
    state.key = kPlayer;
    state.stamina = 10000;
    body::BodyEntry entry(state, policy->stances.sets[0]);
    const auto gather = [](const body::PathBox&, body::CandidateSet&, body::WorkBudget&) {
        return body::SweepFault::None;
    };
    std::string error;
    const auto dry = game::CompileBalancedBiped(
        error, R"({"schema":"luminumbra.body_restriction.v1","id":"dry","deny":["buoyancy"]})");
    ASSERT_NE(dry, nullptr) << error;
    game::BipedRoster roster;
    ASSERT_TRUE(roster.Add(entry, dry, {}, {}, {}, 0, gather));
    EXPECT_FALSE(roster.Add(entry, dry, {}, {}, {}, 0, gather));
    EXPECT_EQ(roster.size(), 1u);
    roster.End();
    EXPECT_FALSE(entry.legality);
    // The water module fails closed when the medium was not sampled this tick.
    EXPECT_FALSE(roster.Add(entry, policy, {}, {}, {}, 0, gather));
    EXPECT_FALSE(entry.legality);
}

TEST(BipedRoster, ServerRunsGaitAndJumpForPlayerAndNpc) {
    Luminumbra::TestSupport::HeadlessRoot root;
    const auto policy = Policy();
    ASSERT_NE(policy, nullptr);
    Runner runner(Config(root.root_string(), policy));
    ASSERT_TRUE(runner.Boot()) << runner.GetBootError();
    auto& session = *runner.Session();
    auto& registry = session.GetRegistry();
    const auto npc = registry.create();
    registry.emplace<comp::TransformComponent>(npc).position =
        runner.Avatars().front().position + glm::vec3(6.0f, 0.0f, 0.0f);
    registry.emplace<comp::ReplicatedComponent>(npc).network_id = 700;
    ASSERT_TRUE(runner.AttachNpc(npc, kNpc));
    EXPECT_FALSE(session.ComposeBiped(kPlayer, policy));

    // Settle on the terrain first.
    for (int i = 0; i < 90; ++i)
        ASSERT_EQ(runner.RunFixedTicks(1).ticks_executed, 1u);
    ASSERT_EQ(session.BodyTrace().refused_steps, 0u);
    ASSERT_EQ(session.BodyTrace().biped_waits, 0u);
    const auto state = [&](body::BodyKey key) -> const body::BodyState& {
        return session.BodyRoster().Find(key)->ledger.state();
    };
    ASSERT_NE(state(kPlayer).support.kind, body::SupportKind::None);

    int peak = 0;
    std::uint16_t phase = state(kPlayer).gait_phase;
    bool advanced = false;
    for (int i = 0; i < 12; ++i) {
        for (const auto key : {kPlayer, kNpc}) {
            auto* entry = session.BodyRoster().Find(key);
            auto command = Command(*entry);
            command.axes[static_cast<std::size_t>(body::BodyAxis::Forward)] = body::kAxisMax;
            command.pace = 65535;
            ASSERT_EQ(entry->ledger.Admit(command).status, body::AdmitStatus::Accepted);
        }
        ASSERT_EQ(runner.RunFixedTicks(1).ticks_executed, 1u);
        peak = std::max(peak, std::abs(state(kPlayer).velocity_mm_s[2]));
        advanced = advanced || state(kPlayer).gait_phase != phase;
        // Ramped, never the default motion's instant 4 m/s.
        if (i == 0) {
            EXPECT_LT(std::abs(state(kPlayer).velocity_mm_s[2]), 1000);
        }
    }
    EXPECT_GT(peak, 1800);
    EXPECT_LE(peak, 3600);
    EXPECT_TRUE(advanced);
    EXPECT_EQ(state(kPlayer).gait, 1u);
    EXPECT_EQ(state(kNpc).gait, 1u);

    auto* entry = session.BodyRoster().Find(kPlayer);
    auto jump = Command(*entry);
    body::BodyEdge edge;
    edge.sequence = 1;
    edge.verb_namespace = body::verbs::kCore;
    edge.verb = body::verbs::kJump;
    jump.edges.push_back(edge);
    const auto stamina = state(kPlayer).stamina;
    ASSERT_EQ(entry->ledger.Admit(jump).status, body::AdmitStatus::Accepted);
    ASSERT_EQ(runner.RunFixedTicks(1).ticks_executed, 1u);
    EXPECT_GT(state(kPlayer).velocity_mm_s[1], 4000);
    EXPECT_EQ(state(kPlayer).support.kind, body::SupportKind::None);
    EXPECT_LT(state(kPlayer).stamina, stamina);
}

// The server registers the needs module, and its slowdown reaches the composed body.
TEST(BipedRoster, AColdHungryPlayerWalksSlowerButStillWalks) {
    const auto policy = Policy();
    ASSERT_NE(policy, nullptr);
    const auto walk = [&](const char* needs) {
        using namespace Luminumbra::Commands;
        Luminumbra::TestSupport::HeadlessRoot root;
        Runner runner(Config(root.root_string(), policy));
        EXPECT_TRUE(runner.Boot()) << runner.GetBootError();
        auto& session = *runner.Session();
        EXPECT_EQ(runner.RunFixedTicks(90).ticks_executed, 90u);
        const auto set = session.SubmitCommand(
            needs, {EntryPoint::Shortcut, Authority::Authoritative, Permission::Modify});
        EXPECT_EQ(set.status, Status::Queued) << set.message;
        // The command runs in the first of these ticks and applies before that body step.
        int peak = 0;
        for (int i = 0; i < 20; ++i) {
            auto* entry = session.BodyRoster().Find(kPlayer);
            auto command = Command(*entry);
            command.axes[static_cast<std::size_t>(body::BodyAxis::Forward)] = body::kAxisMax;
            command.pace = 65535;
            EXPECT_EQ(entry->ledger.Admit(command).status, body::AdmitStatus::Accepted);
            EXPECT_EQ(runner.RunFixedTicks(1).ticks_executed, 1u);
            const auto& velocity = session.BodyRoster().Find(kPlayer)->ledger.state().velocity_mm_s;
            peak = std::max(peak, std::abs(velocity[2]));
        }
        return peak;
    };
    const int fine = walk("needs.set 91 1 0 1");
    const int worst = walk("needs.set 91 0 0 0");
    EXPECT_GT(fine, 1800);
    EXPECT_LT(worst, fine * 9 / 10);
    EXPECT_GT(worst, fine * 7 / 10);
}

TEST(BipedRoster, AMissedTickHoldsTheBodyAndLeavesItSteppable) {
    Luminumbra::TestSupport::HeadlessRoot root;
    const auto policy = Policy();
    ASSERT_NE(policy, nullptr);
    Runner runner(Config(root.root_string(), policy));
    ASSERT_TRUE(runner.Boot()) << runner.GetBootError();
    auto& session = *runner.Session();
    ASSERT_EQ(runner.RunFixedTicks(30).ticks_executed, 30u);
    const auto* entry = session.BodyRoster().Find(kPlayer);
    const auto before = entry->ledger.state();
    ASSERT_EQ(session.BodyTrace().view_unavailable, 0u);

    // The reserved view is not frozen yet, so this gather replaces it and
    // nobody can step in that tick.
    std::vector<std::uint64_t> ticks;
    bool spoil = true;
    session.SetBodyTickHooks(
        {[&](std::uint64_t tick) {
             ticks.push_back(tick);
             if (!std::exchange(spoil, false))
                 return;
             body::CandidateSet scene;
             body::WorkBudget work;
             (void)session.GatherBodyScene(body::PathBoxOf(before, policy->stances.sets[0], 500),
                                           scene,
                                           work,
                                           runner.Avatars().front().position);
         },
         [&](std::uint64_t tick) {
             EXPECT_EQ(session.BodyRoster().Find(kPlayer)->ledger.state().tick, tick);
         }});
    ASSERT_EQ(runner.RunFixedTicks(1).ticks_executed, 1u);
    EXPECT_EQ(session.BodyTrace().view_unavailable, 1u);
    EXPECT_EQ(entry->ledger.state().tick, before.tick + 1);
    EXPECT_EQ(entry->ledger.state().position_mm, before.position_mm);

    const auto published = session.BodyTrace().published_steps;
    ASSERT_EQ(runner.RunFixedTicks(1).ticks_executed, 1u);
    EXPECT_EQ(session.BodyTrace().published_steps, published + 1);
    EXPECT_EQ(entry->ledger.state().tick, before.tick + 2);
    EXPECT_EQ(ticks, (std::vector<std::uint64_t>{before.tick + 1, before.tick + 2}));
    session.SetBodyTickHooks({});
}

// A command runs after the tick reserved its collision view.
TEST(BipedRoster, AnEditDuringTheTickStillStepsTheBody) {
    Luminumbra::TestSupport::HeadlessRoot root;
    const auto policy = Policy();
    ASSERT_NE(policy, nullptr);
    Runner runner(Config(root.root_string(), policy));
    ASSERT_TRUE(runner.Boot()) << runner.GetBootError();
    auto& session = *runner.Session();
    ASSERT_EQ(runner.RunFixedTicks(30).ticks_executed, 30u);
    ASSERT_EQ(session.BodyTrace().view_unavailable, 0u);
    const auto published = session.BodyTrace().published_steps;

    const auto beside = runner.Avatars().front().position + glm::vec3(3.0f, 0.0f, 0.0f);
    int edited = 0;
    session.SetBodyTickHooks(
        {[&](std::uint64_t) {
             auto* world = session.GetWorldSystem();
             const glm::vec3 ground{
                 beside.x, world->GetTerrainHeightAt(beside.x, beside.z), beside.z};
             edited = world->EditTerrainVoxel(ground, 1.5f, false, nullptr);
         },
         {}});
    ASSERT_EQ(runner.RunFixedTicks(1).ticks_executed, 1u);
    session.SetBodyTickHooks({});
    EXPECT_GT(edited, 0);
    EXPECT_EQ(session.BodyTrace().view_unavailable, 0u);
    EXPECT_EQ(session.BodyTrace().published_steps, published + 1);
}
} // namespace
