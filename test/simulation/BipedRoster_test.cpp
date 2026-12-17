#include "../support/GameSessionTestWorld.h"
#include "luminumbra_common/core/JobSystem.h"
#include "luminumbra_common/game/BipedRoster.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/GameSession.h"

#include <gtest/gtest.h>

namespace {
namespace body = luminumbra::body;
constexpr body::BodyKey kLocal{body::BodyKind::Avatar, 0, 1};
constexpr body::BodyKey kPeer{body::BodyKind::Avatar, 1, 1};

void RunRoster(bool reverse, std::vector<std::uint64_t>& hashes) {
    Luminumbra::TestSupport::HeadlessRoot root;
    Luminumbra::JobSystem jobs;
    jobs.startup(reverse ? 2 : 1);
    auto instance = std::make_unique<Luminumbra::world::GameSession>();
    auto& session = *instance;
    session.SetAetherStateEnabled(false);
    session.SetRootPath(root.root_string());
    session.SetJobSystem(&jobs);
    session.SetActiveRegionsEnabled(false);
    ASSERT_TRUE(session.CreateTransientWorld("Biped roster", "1337", "default"));
    ASSERT_TRUE(session.SelectBipeds());
    const auto origin = session.GetMetadata().spawnPoint;
    for (const auto key : {reverse ? kPeer : kLocal, reverse ? kLocal : kPeer}) {
        const float x = origin.x + (key == kPeer ? 5.0f : 0.0f);
        const glm::vec3 feet{
            x, session.GetWorldSystem()->GetTerrainHeightAt(x, origin.z) + 3.0f, origin.z};
        ASSERT_TRUE(session.AdmitBiped(key, feet)) << key.id;
        EXPECT_FALSE(session.AdmitBiped(key, feet));
        EXPECT_FALSE(session.AdmitBiped({body::BodyKind::Avatar, 42, 1}, feet));
    }
    auto& roster = session.BodyRoster();
    ASSERT_EQ(roster.size(), 2u);
    EXPECT_FALSE(session.GetPhysicsSystem()->has_player_controller());
    EXPECT_EQ(session.GetPhysicsSystem()->avatar_character_slot_count(), 0u);
    std::uint32_t dispatched = 0;
    session.SetBodyInput([&](std::uint64_t tick) {
        ++dispatched;
        body::BodyIntentV1 command;
        command.key = kLocal;
        command.session_epoch = command.control_epoch = 1;
        command.tick = tick;
        command.command_sequence = dispatched;
        command.axes[0] = body::kAxisMax;
        command.pace = 65535;
        command.held = body::kHeldSprint;
        return roster.Find(kLocal)->ledger.Admit(command).status == body::AdmitStatus::Accepted;
    });
    for (std::uint32_t tick = 1; tick <= 4; ++tick) {
        SCOPED_TRACE(tick);
        const auto* before = roster.Find(kLocal);
        ASSERT_NE(before, nullptr);
        const auto stamina = before->ledger.state().stamina;
        ASSERT_EQ(session.TickSimulation(1.0 / 30.0), 1u);
        EXPECT_EQ(dispatched, tick);
        const auto& step = session.LastBodyStep();
        ASSERT_EQ(step.status, body::StepStatus::Published) << body::SweepFaultName(step.fault);
        ASSERT_EQ(step.published.size(), 2u);
        EXPECT_EQ(step.published[0].key, kLocal);
        EXPECT_EQ(step.published[1].key, kPeer);
        EXPECT_EQ(step.published[0].state.stamina, stamina - step.published[0].stamina_cost);
        EXPECT_GT(step.published[0].state.velocity_mm_s[0], 0);
        EXPECT_EQ(session.BodyTrace().rigid_updates, tick);
        EXPECT_EQ(session.BodyTrace().avatar_updates, 0u);
        EXPECT_EQ(session.BodyTrace().dispatches, tick);
        hashes.push_back(body::HashRegistry(roster));
        hashes.push_back(body::HashPublications(step.published));
    }
}
TEST(BodyHostCutover, Composition) {
    std::vector<std::uint64_t> first, second;
    ASSERT_NO_FATAL_FAILURE(RunRoster(false, first));
    ASSERT_NO_FATAL_FAILURE(RunRoster(true, second));
    ASSERT_EQ(first.size(), 8u);
    EXPECT_EQ(first, second);
}
} // namespace
