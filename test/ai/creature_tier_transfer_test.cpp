#include <gtest/gtest.h>

#include "ai/CreatureTierTransfer.h"
#include "components/CoreComponents.h"
#include "components/CreatureComponents.h"

#include <entt/entt.hpp>

#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
namespace A = luminumbra::ai;
namespace B = luminumbra::body;
namespace C = Luminumbra::Components;
using Tier = A::CreatureBodyTier;
using Move = A::CreatureTransfer;
using Travel = A::CoarseTravel;
using Edge = A::CreatureRouteEdge;

B::SweepCandidate Floor() {
    B::Triangle triangle;
    triangle.id.primary = 7;
    triangle.a = {-20, 0, -20};
    triangle.b = {-20, 0, 40};
    triangle.c = {40, 0, -20};
    B::SweepCandidate out;
    EXPECT_EQ(B::TriangleCandidate(triangle, out), B::SweepFault::None);
    return out;
}

B::SupportFrame Ground() {
    B::SupportFrame support;
    support.kind = B::SupportKind::Terrain;
    support.support_id = B::TargetDigest(Floor().target);
    support.normal = {0, 32767, 0};
    return support;
}

A::CreatureBodyComponent Body(std::uint64_t id, Tier tier = Tier::Coarse) {
    A::CreatureBodyComponent body;
    body.state.key = {B::BodyKind::Creature, id, 0};
    body.state.tick = 100;
    body.state.support = Ground();
    body.state.stamina = 6000;
    body.state.energy = 4321;
    body.state.gait = 2;
    body.state.gait_phase = 777;
    body.profile_digest = std::string(64, 'b');
    body.shapes.count = 1;
    body.shapes.shapes[0].a = {0, 300, 0};
    body.shapes.shapes[0].b = {0, 900, 0};
    body.shapes.shapes[0].radius = 300;
    body.tier = tier;
    return body;
}

void Act(A::CreatureBodyComponent& body) {
    body.state.action_id = 4;
    body.state.action_start_tick = 95;
}

A::CreatureTierCandidate At(const A::CreatureBodyComponent& body, std::int64_t distance) {
    A::CreatureTierCandidate candidate;
    candidate.body = &body;
    candidate.region_active = true;
    candidate.distance_mm = distance;
    return candidate;
}

Move Promote(B::BodyRegistry& pool,
             std::vector<A::CreatureBodyComponent*> group,
             std::uint64_t tick) {
    static const std::vector<B::SweepCandidate> scene{Floor()};
    const std::vector<std::span<const B::SweepCandidate>> scenes(group.size(), scene);
    return A::PromoteCreatureGroup(pool, group, scenes, tick);
}

A::CreatureRouteSegment Leg(std::int64_t x, std::int64_t y, std::int64_t z, Edge edge) {
    A::CreatureRouteSegment leg;
    leg.edge = edge;
    leg.end_mm = {x, y, z};
    leg.support = Ground();
    return leg;
}

TEST(CreatureTierPlan, EntersNearAndLeavesOnlyAfterTheFullCount) {
    auto body = Body(1);
    const A::CreatureTierRules rules;
    const auto plan = [&](std::int64_t distance) {
        const auto decision = A::PlanCreatureTiers(std::vector{At(body, distance)}, rules).at(0);
        body.tier = decision.tier;
        body.outside_ticks = decision.outside_ticks;
        return decision.tier;
    };
    EXPECT_EQ(plan(48001), Tier::Coarse);
    EXPECT_EQ(plan(48000), Tier::Full);
    EXPECT_EQ(plan(64000), Tier::Full);
    for (int i = 0; i < 29; ++i)
        EXPECT_EQ(plan(64001), Tier::Full);
    EXPECT_EQ(plan(60000), Tier::Full); // coming back starts the count again
    for (int i = 0; i < 29; ++i)
        EXPECT_EQ(plan(64001), Tier::Full);
    EXPECT_EQ(plan(64001), Tier::Coarse);
}

TEST(CreatureTierPlan, FrozenRegionSuspendsWithoutCounting) {
    auto body = Body(1, Tier::Full);
    body.outside_ticks = 12;
    auto candidate = At(body, 90000);
    candidate.region_active = false;
    candidate.interaction = true;
    const auto decision = A::PlanCreatureTiers(std::vector{candidate}, {}).at(0);
    EXPECT_EQ(decision.tier, Tier::Suspended);
    EXPECT_EQ(decision.outside_ticks, 12);
    EXPECT_FALSE(decision.deferred);
}

TEST(CreatureTierPlan, ClosingSpeedReservesEarly) {
    const auto body = Body(1);
    auto candidate = At(body, 58000);
    EXPECT_EQ(A::PlanCreatureTiers(std::vector{candidate}, {}).at(0).tier, Tier::Coarse);
    candidate.closing_mm_s = 10000; // ten metres before the next plan
    EXPECT_EQ(A::PlanCreatureTiers(std::vector{candidate}, {}).at(0).tier, Tier::Full);
}

TEST(CreatureTierPlan, CrowdedHorizonDefersWholeGroupsInAnyInputOrder) {
    std::vector<A::CreatureBodyComponent> bodies;
    for (std::uint64_t id = 1; id <= 6; ++id)
        bodies.push_back(Body(id, Tier::Suspended));
    // 5 and 6 ride together.
    bodies[5].link = A::CreatureLink::Seat;
    bodies[5].parent = bodies[4].state.key;
    // 1 is far beyond the leave distance but in the middle of an action.
    bodies[0].tier = Tier::Full;
    Act(bodies[0]);
    std::vector<A::CreatureTierCandidate> candidates;
    const std::int64_t distance[]{200000, 9000, 8000, 1000, 40000, 47000};
    for (std::size_t i = 0; i < bodies.size(); ++i)
        candidates.push_back(At(bodies[i], distance[i]));

    A::CreatureTierRules rules;
    rules.owner_budget = 4;
    const auto plan = A::PlanCreatureTiers(candidates, rules);
    ASSERT_EQ(plan.size(), 6u);
    const auto tier = [&](std::uint64_t id) {
        return plan[id - 1].tier;
    };
    EXPECT_EQ(tier(1), Tier::Full); // cannot leave
    EXPECT_EQ(tier(5), Tier::Full); // the linked pair, before nearer loose animals
    EXPECT_EQ(tier(6), Tier::Full);
    EXPECT_EQ(tier(4), Tier::Full); // nearest bin
    EXPECT_EQ(tier(2), Tier::Suspended);
    EXPECT_TRUE(plan[1].deferred);
    EXPECT_TRUE(plan[2].deferred);

    std::reverse(candidates.begin(), candidates.end());
    EXPECT_EQ(A::PlanCreatureTiers(candidates, rules), plan);

    rules.owner_budget = 2; // no room for both riders, so neither goes
    const auto small = A::PlanCreatureTiers(candidates, rules);
    EXPECT_EQ(small[0].tier, Tier::Full);
    EXPECT_EQ(small[3].tier, Tier::Full);
    EXPECT_TRUE(small[4].deferred);
    EXPECT_TRUE(small[5].deferred);

    // In one distance bin the lower identity wins, not the nearer animal.
    rules.owner_budget = 1;
    const std::vector pair{candidates[4], candidates[3]}; // 2 at 9 m, 3 at 8 m
    const auto ranked = A::PlanCreatureTiers(pair, rules);
    EXPECT_EQ(ranked[0].tier, Tier::Full);
    EXPECT_TRUE(ranked[1].deferred);

    candidates.push_back(candidates.front());
    EXPECT_THROW(static_cast<void>(A::PlanCreatureTiers(candidates, rules)), std::invalid_argument);
}

TEST(CreatureTierContinuity, HundredCyclesKeepTheBodyAndSkipNoTick) {
    B::BodyRegistry pool;
    auto body = Body(1);
    body.state.position_mm = {1234, 0, -567};
    body.state.position_residual = {11, 0, -4};
    body.state.velocity_mm_s = {900, 0, 0};
    const auto original = body;
    std::uint64_t tick = 100;
    for (int cycle = 0; cycle < 100; ++cycle) {
        ASSERT_EQ(Promote(pool, {&body}, tick), Move::Moved);
        ASSERT_NE(pool.Find(body.state.key), nullptr);
        ASSERT_EQ(pool.Find(body.state.key)->ledger.state().tick, tick);
        A::CreatureBodyComponent* group[]{&body};
        ASSERT_EQ(A::DemoteCreatureGroup(pool, group, Tier::Coarse, tick), Move::Moved);
        ASSERT_EQ(pool.Find(body.state.key), nullptr);
    }
    EXPECT_TRUE(body == original);

    // The same tick again is not a second visit, and a full body has no coarse visit.
    const A::CreatureRoute route{body.state.position_mm, {Leg(9999, 0, -567, Edge::Open)}};
    ASSERT_TRUE(A::BeginCreatureRoute(body, route));
    ASSERT_EQ(A::AdvanceCoarseCreature(body, &route, 900, tick + 10), Travel::Moving);
    const auto once = body;
    EXPECT_EQ(A::AdvanceCoarseCreature(body, &route, 900, tick + 10), Travel::Moving);
    EXPECT_TRUE(body == once);
    ASSERT_EQ(Promote(pool, {&body}, tick + 10), Move::Moved);
    EXPECT_EQ(A::AdvanceCoarseCreature(body, nullptr, 900, tick + 20), Travel::Invalid);
}

TEST(CreatureTierContinuity, PromotionNeedsTheOwedCoarseTimeFirst) {
    B::BodyRegistry pool;
    auto body = Body(1);
    EXPECT_EQ(Promote(pool, {&body}, 117), Move::Stale);
    EXPECT_EQ(Promote(pool, {&body}, 99), Move::Invalid);
    ASSERT_EQ(A::AdvanceCoarseCreature(body, nullptr, 0, 117), Travel::Idle);
    EXPECT_EQ(Promote(pool, {&body}, 117), Move::Moved);
}

TEST(CreatureTierContinuity, SuspendedGapIsSkippedNotSpent) {
    B::BodyRegistry pool;
    auto body = Body(1);
    ASSERT_EQ(Promote(pool, {&body}, 100), Move::Moved);
    // Mid-action, with an impulse still to apply.
    auto state = pool.Find(body.state.key)->ledger.state();
    state.action_id = 4;
    state.action_start_tick = 95;
    ASSERT_TRUE(pool.Remove(state.key));
    B::BodyEntry acting(state, body.shapes);
    acting.pending = {{.tick = 100, .source = {}, .delta_mm_s = {5, 0, 0}}};
    ASSERT_TRUE(pool.Add(std::move(acting)));

    A::CreatureBodyComponent* group[]{&body};
    EXPECT_EQ(A::DemoteCreatureGroup(pool, group, Tier::Coarse, 100), Move::Unsettled);
    EXPECT_NE(pool.Find(body.state.key), nullptr);
    ASSERT_EQ(A::DemoteCreatureGroup(pool, group, Tier::Suspended, 100), Move::Moved);
    EXPECT_EQ(body.state.tick, 100u);
    EXPECT_EQ(A::AdvanceCoarseCreature(body, nullptr, 900, 5000), Travel::Invalid);
    EXPECT_EQ(A::ResumeCoarseCreature(body, 5000), Move::Unsettled);
    EXPECT_EQ(body.state.tick, 100u);

    ASSERT_EQ(Promote(pool, {&body}, 5000), Move::Moved);
    EXPECT_EQ(body.state.tick, 5000u);
    EXPECT_EQ(body.state.action_start_tick, 4995u); // still five ticks in
    ASSERT_EQ(body.pending.size(), 1u);
    EXPECT_EQ(body.pending[0].tick, 5000u);
    EXPECT_EQ(body.state.position_mm, (std::array<std::int64_t, 3>{}));
}

TEST(CreatureTierContinuity, GroupMovesTogetherOrNotAtAll) {
    B::BodyRegistry pool;
    auto mount = Body(1, Tier::Suspended);
    auto rider = Body(2, Tier::Suspended);
    rider.link = A::CreatureLink::Seat;
    rider.parent = mount.state.key;
    EXPECT_EQ(Promote(pool, {&rider}, 100), Move::Invalid);

    rider.state.position_mm[1] = -100; // inside the floor
    const auto before = rider;
    EXPECT_EQ(Promote(pool, {&mount, &rider}, 100), Move::Blocked);
    EXPECT_TRUE(rider == before);
    EXPECT_EQ(mount.tier, Tier::Suspended);
    EXPECT_EQ(pool.Find(mount.state.key), nullptr);

    rider.state.position_mm[1] = 100; // above it
    EXPECT_EQ(Promote(pool, {&mount, &rider}, 100), Move::Unsupported);
    EXPECT_EQ(pool.Find(mount.state.key), nullptr);

    rider.state.position_mm[1] = 0;
    ASSERT_EQ(Promote(pool, {&mount, &rider}, 100), Move::Moved);
    EXPECT_NE(pool.Find(mount.state.key), nullptr);
    EXPECT_NE(pool.Find(rider.state.key), nullptr);
    A::CreatureBodyComponent* group[]{&mount, &rider};
    EXPECT_EQ(A::DemoteCreatureGroup(pool, group, Tier::Coarse, 100), Move::Unsettled);
    EXPECT_EQ(A::DemoteCreatureGroup(pool, group, Tier::Suspended, 100), Move::Moved);
    EXPECT_EQ(rider.parent, mount.state.key);
}

TEST(CoarseCreatureTravel, OneVisitEqualsManyAndKeepsTheRemainder) {
    const A::CreatureRoute route{{0, 0, 0},
                                 {Leg(700, 70, 0, Edge::Open), Leg(700, 0, -900, Edge::Open)}};
    auto once = Body(1);
    auto often = Body(1);
    ASSERT_TRUE(A::BeginCreatureRoute(once, route));
    ASSERT_TRUE(A::BeginCreatureRoute(often, route));
    for (std::uint64_t tick = 101; tick <= 130; ++tick)
        ASSERT_EQ(A::AdvanceCoarseCreature(often, &route, 1001, tick), Travel::Moving);
    ASSERT_EQ(A::AdvanceCoarseCreature(once, &route, 1001, 130), Travel::Moving);
    EXPECT_TRUE(once == often);
    // 1001 mm in one second: 700 along X, then 301 along negative Z.
    EXPECT_EQ(once.state.position_mm[0], 700);
    EXPECT_EQ(once.state.position_mm[2], -301);
    EXPECT_EQ(once.state.position_mm[1], 70 - 70 * 301 / 900);
    EXPECT_EQ(once.state.gait_phase, 777);
    EXPECT_EQ(once.state.stamina, 6000);

    EXPECT_EQ(A::AdvanceCoarseCreature(once, &route, 1001, 200), Travel::Arrived);
    EXPECT_EQ(once.state.position_mm, route.segments.back().end_mm);
    EXPECT_EQ(once.route_digest, 0u);
}

TEST(CoarseCreatureTravel, StopsAtEveryClosedEdge) {
    for (const auto edge : {Edge::Frozen, Edge::Unverified, Edge::Forbidden, Edge::Interaction}) {
        SCOPED_TRACE(static_cast<int>(edge));
        A::CreatureRoute route{{0, 0, 0}, {Leg(500, 0, 0, Edge::Open), Leg(900, 0, 0, edge)}};
        auto body = Body(1);
        ASSERT_TRUE(A::BeginCreatureRoute(body, route));
        const auto expected = edge == Edge::Frozen ? Travel::Waiting : Travel::NeedsPromotion;
        EXPECT_EQ(A::AdvanceCoarseCreature(body, &route, 3000, 200), expected);
        EXPECT_EQ(body.state.position_mm[0], 500);
        EXPECT_EQ(body.state.tick, 200u);

        // Admission opens the edge. The wait is not turned into distance.
        route.segments[1].edge = Edge::Open;
        EXPECT_EQ(A::AdvanceCoarseCreature(body, &route, 3000, 201), Travel::Moving);
        EXPECT_EQ(body.state.position_mm[0], 600);
    }
}

TEST(CoarseCreatureTravel, RefusesUnsoundAndChangedRoutes) {
    const auto digest = [](std::vector<A::CreatureRouteSegment> legs) {
        return A::CreatureRouteDigest({{0, 0, 0}, std::move(legs)});
    };
    EXPECT_NE(digest({Leg(500, 0, 0, Edge::Open)}), 0u);
    EXPECT_EQ(digest({}), 0u);
    EXPECT_EQ(digest({Leg(500, 0, 500, Edge::Open)}), 0u);
    EXPECT_EQ(digest({Leg(0, 0, 500, Edge::Open), Leg(500, 0, 500, Edge::Open)}), 0u);
    EXPECT_EQ(digest({Leg(512001, 0, 0, Edge::Open)}), 0u);
    EXPECT_EQ(digest({Leg(500, 501, 0, Edge::Open)}), 0u);

    const A::CreatureRoute route{{0, 0, 0}, {Leg(500, 0, 0, Edge::Open)}};
    auto body = Body(1);
    ASSERT_TRUE(A::BeginCreatureRoute(body, route));
    const auto before = body;
    auto changed = route;
    changed.segments[0].end_mm[0] = 501;
    EXPECT_EQ(A::AdvanceCoarseCreature(body, &changed, 1000, 110), Travel::Invalid);
    EXPECT_EQ(A::AdvanceCoarseCreature(body, nullptr, 1000, 110), Travel::Invalid);
    EXPECT_TRUE(body == before);

    auto elsewhere = Body(2);
    elsewhere.state.position_mm[0] = 1;
    EXPECT_FALSE(A::BeginCreatureRoute(elsewhere, route));
}

TEST(CreatureTierContinuity, ComponentsKeepExactFloatsUntilTheBodyChanges) {
    entt::registry r;
    const auto e = r.create();
    r.emplace<C::TransformComponent>(e).position = {1.2345f, 0.0f, -7.75f};
    r.emplace<C::CreatureComponent>(e).hunger = 1.0f / 3.0f;
    r.emplace<C::CreatureRegionComponent>(e).persistent_id = 1;
    r.emplace<C::CreatureCoarseComponent>(e);
    r.emplace<C::CreatureControllerComponent>(e, true);
    r.emplace<C::CreatureLocomotionStateComponent>(e).grounded = true;
    A::CreatureBodySeed seed;
    seed.profile_digest = std::string(64, 'c');
    seed.shapes = Body(1).shapes;
    seed.support = Ground();
    std::string error;
    ASSERT_TRUE(A::AdoptCreatureBody(r, e, seed, error)) << error;
    auto& body = r.get<A::CreatureBodyComponent>(e);
    const auto& position = r.get<C::TransformComponent>(e).position;
    const auto& hunger = r.get<C::CreatureComponent>(e).hunger;
    auto& coarse = r.get<C::CreatureCoarseComponent>(e);
    for (int cycle = 0; cycle < 100; ++cycle) {
        for (const auto tier : {Tier::Coarse, Tier::Suspended, Tier::Full}) {
            body.tier = tier;
            A::PublishCreatureBody(r, e);
            ASSERT_EQ(A::CreatureBodyConflict(r, e), nullptr);
        }
    }
    EXPECT_EQ(std::bit_cast<std::uint32_t>(position.x), std::bit_cast<std::uint32_t>(1.2345f));
    EXPECT_EQ(std::bit_cast<std::uint32_t>(hunger), std::bit_cast<std::uint32_t>(1.0f / 3.0f));

    body.tier = Tier::Coarse;
    A::PublishCreatureBody(r, e);
    coarse.hunger_ppm = 500000;
    body.state.position_mm[0] = 2000;
    body.tier = Tier::Full;
    A::PublishCreatureBody(r, e);
    EXPECT_FLOAT_EQ(hunger, 0.5f);
    EXPECT_FLOAT_EQ(position.x, 2.0f);
    EXPECT_EQ(A::CreatureBodyConflict(r, e), nullptr);
}
} // namespace
