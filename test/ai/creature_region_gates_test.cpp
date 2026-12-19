#include "ai/CreatureBrainSystem.h"
#include "ai/CreatureReproductionSystem.h"
#include "ai/InstinctSystem.h"
#include "ai/PerceptionSystem.h"
#include "ai/SteeringConsumer.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>

namespace {
namespace A = luminumbra::ai;
namespace C = Luminumbra::Components;
namespace W = Luminumbra::world;

entt::entity Actor(entt::registry& registry, float x) {
    const auto e = registry.create();
    registry.emplace<C::CreatureComponent>(e);
    registry.emplace<C::TransformComponent>(e).position = {x, 0, 1};
    registry.emplace<C::CreatureCoarseComponent>(e);
    registry.emplace<C::CreatureGenomeComponent>(e);
    registry.emplace<C::InstinctAgentComponent>(e).actor_id = "actor";
    registry.emplace<C::NeedsComponent>(e).needs.push_back({"food", 0.5f, 0.125f});
    registry.emplace<C::PerceptionComponent>(e);
    registry.emplace<C::AwarenessComponent>(e);
    registry.emplace<C::MigratoryComponent>(e).wish_x = 2;
    return e;
}

TEST(CreatureRegionGates, FullCoarseAndOffDueMatrixUsesCapturedOwnerAndTier) {
    for (const auto tier : {C::CreatureTier::Full, C::CreatureTier::Coarse}) {
        for (const bool due : {false, true}) {
            SCOPED_TRACE(static_cast<int>(tier));
            SCOPED_TRACE(due);
            entt::registry registry;
            // Deliberately put the transform across the boundary from the sealed owner.
            const auto actor = Actor(registry, due ? 513.0f : 1.0f);
            registry.emplace<C::CreatureRegionComponent>(
                actor, std::uint64_t{1}, due ? 0 : 1, 0, std::uint64_t{0});
            auto& coarse = registry.get<C::CreatureCoarseComponent>(actor);
            coarse.tier = tier;
            const std::array owners{W::RegionKey{0, 0}};
            A::CreatureTickAdmission admission;
            admission.Capture(registry, W::RegionConsumerGate(registry, owners));
            coarse.tier =
                tier == C::CreatureTier::Full ? C::CreatureTier::Coarse : C::CreatureTier::Full;
            const bool full = tier == C::CreatureTier::Full && due;
            EXPECT_EQ(admission.Allows(actor), full);
            EXPECT_EQ(admission.AllowsCoarse(actor), tier == C::CreatureTier::Coarse && due);
            EXPECT_EQ(admission.ElapsedTicks(actor), full ? 1u : 0u);
            EXPECT_EQ(A::RunPerceptionSystemOnTick(registry, 0.1f, &admission).perceivers, full);
            EXPECT_EQ(
                A::RunInstinctSystemOnTick(registry, 1, nullptr, true, &admission).agents_seen,
                full);
            EXPECT_EQ(A::RunCreatureBrainSystemOnTick(
                          registry, 0.1f, {}, nullptr, 0, 0, 0, true, nullptr, &admission)
                          .updated,
                      full);
            EXPECT_EQ(A::RunSteeringConsumerOnTick(registry, &admission).migrated, full);
            A::RunMatingResolveOnTick(registry, 1, 77, {}, nullptr, &admission);
            EXPECT_EQ(registry.get<C::CreatureGenomeComponent>(actor).age_ticks, full ? 1u : 0u);
            EXPECT_EQ(registry.get<C::NeedsComponent>(actor).needs.front().pressure,
                      full ? 0.625f : 0.5f);
        }
    }
}

TEST(CreatureRegionGates, CoarseNeighborsCannotInfluencePerceptionPlanningOrFlocking) {
    const auto run = [](bool neighbor, C::CreatureTier tier) {
        entt::registry registry;
        const auto actor = Actor(registry, 1);
        if (neighbor) {
            const auto other = registry.create();
            registry.emplace<C::CreatureComponent>(other).wish_x = 1;
            registry.emplace<C::TransformComponent>(other).position = {2, 0, 1};
            registry.emplace<C::CreatureCoarseComponent>(other).tier = tier;
            auto& target = registry.emplace<C::SensableComponent>(other);
            target.faction = 7;
            target.noise_loudness = 1;
            auto& option = registry.emplace<C::OpportunityComponent>(other);
            option.id = "graze";
            option.need = "food";
            option.satisfaction = 1;
        }
        A::CreatureTickAdmission admission;
        admission.Capture(registry, {});
        const bool full = neighbor && tier == C::CreatureTier::Full;
        EXPECT_EQ(A::RunPerceptionSystemOnTick(registry, 0.1f, &admission).sensing, full);
        EXPECT_EQ(A::RunInstinctSystemOnTick(registry, 1, nullptr, true, &admission)
                      .opportunities_considered,
                  full);
        A::RunCreatureBrainSystemOnTick(
            registry, 0.1f, {}, nullptr, 0, 0, 0, true, nullptr, &admission);
        const auto& creature = registry.get<C::CreatureComponent>(actor);
        return std::pair{creature.wish_x, creature.wish_z};
    };
    const auto alone = run(false, C::CreatureTier::Full);
    EXPECT_EQ(run(true, C::CreatureTier::Coarse), alone);
    EXPECT_NE(run(true, C::CreatureTier::Full), alone);
}

TEST(CreatureRegionGates, ReducedOwnerSkipsAlreadySpentWindowAndFrozenOwnerSuspendsBothTiers) {
    entt::registry registry;
    const auto e = Actor(registry, 1);
    auto& state = registry.get<C::CreatureCoarseComponent>(e);
    state.tier = C::CreatureTier::Coarse;
    auto& owner =
        registry.emplace<C::CreatureRegionComponent>(e, std::uint64_t{1}, 0, 0, std::uint64_t{2});
    W::ActiveRegionLedger ledger({0, 2, 1});
    const W::RegionKey key{0, 0};
    ASSERT_EQ(W::ActiveRegionLedger::phase(key, 1), 1u);
    ledger.mark_edited(key, W::WorldClock{});
    ledger.schedule(W::WorldClock(1));
    const std::array work{W::RegionWork{key, 1}};
    A::CreatureTickAdmission admission;
    const auto advance = [&](std::uint64_t tick) {
        ledger.schedule(W::WorldClock(tick), {}, work, [](W::RegionKey) { return 1ull; });
        admission.Capture(registry, {}, &ledger);
    };
    advance(2);
    advance(3);
    ASSERT_EQ(ledger.records().at(key).state, W::RegionState::Reduced);
    ASSERT_EQ(ledger.records().at(key).last_ticked, 3u);
    EXPECT_FALSE(admission.AllowsCoarse(e)); // tick 2 already spent the [2,3] window
    owner.region_stamp = 1;
    admission.Capture(registry, {}, &ledger);
    EXPECT_TRUE(admission.AllowsCoarse(e));
    advance(4);
    EXPECT_FALSE(admission.AllowsCoarse(e)); // off phase
    advance(5);
    ASSERT_EQ(ledger.records().at(key).state, W::RegionState::Frozen);
    EXPECT_FALSE(admission.AllowsCoarse(e));
    state.tier = C::CreatureTier::Full;
    admission.Capture(registry, {}, &ledger);
    EXPECT_FALSE(admission.Allows(e));
    EXPECT_EQ(admission.ElapsedTicks(e), 0u);
    ledger.wake_frozen(key);
    advance(100);
    EXPECT_TRUE(admission.Allows(e));
    EXPECT_EQ(admission.ElapsedTicks(e), 1u);
}
} // namespace
