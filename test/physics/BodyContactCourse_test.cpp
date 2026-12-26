// Headless courses through the shared step, including the terrain split used by the heightfield.
#include "luminumbra_common/body/BodyStep.h"
#include "luminumbra_common/body/HeldMotion.h"
#include "luminumbra_common/core/SimulationClock.h"
#include "luminumbra_common/net/BodyPrediction.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <utility>
#include <vector>

namespace {
using namespace luminumbra::body;
namespace net = Luminumbra::Net;
constexpr BodyKey kLeft{BodyKind::Avatar, 1, 7};
constexpr BodyKey kRight{BodyKind::Creature, 1, 3};

SweepShapeSet Capsule() {
    SweepShapeSet shapes;
    shapes.count = 1;
    shapes.shapes[0] = {.a = {0, 300, 0}, .b = {0, 1500, 0}, .radius = 300};
    return shapes;
}

BodyState Start(BodyKey key, std::int64_t x, std::int64_t y) {
    BodyState s;
    s.key = key;
    s.session_epoch = 1;
    s.control_epoch = 2;
    s.position_mm = {x, y, 8250};
    return s;
}

TEST(BodySweepCourse, BodyPairStopsBeforeCrossing) {
    for (const int right_speed : {0, -60000}) {
        SCOPED_TRACE(right_speed);
        BodyRegistry registry;
        ASSERT_TRUE(registry.Add({Start(kRight, 900, 0), Capsule()}));
        ASSERT_TRUE(registry.Add({Start(kLeft, -900, 0), Capsule()}));
        auto reverse = registry;
        std::ranges::reverse(reverse.entries());
        StepHooks hooks;
        hooks.decide = [=](const DecideInput& in) {
            Decision d;
            d.velocity_mm_s[0] = in.key == kLeft ? 60000 : right_speed;
            return d;
        };
        const auto step = StepBodies(registry, 1, hooks);
        const auto other = StepBodies(reverse, 1, hooks);
        ASSERT_EQ(step.status, StepStatus::Published);
        ASSERT_EQ(other.status, StepStatus::Published);
        EXPECT_EQ(HashPublications(step.published), HashPublications(other.published));
        EXPECT_EQ(HashRegistry(registry), HashRegistry(reverse));
        ASSERT_EQ(step.published.size(), 2u);
        const auto& a = step.published.front();
        const auto& b = step.published.back();
        const auto gap = b.anchor_mm[0] - a.anchor_mm[0];
        EXPECT_GE(gap, 600);
        EXPECT_LE(gap, 610);
        EXPECT_NEAR(a.anchor_mm[0], right_speed == 0 ? 300 : -300, 10);
        EXPECT_NEAR(b.anchor_mm[0], right_speed == 0 ? 900 : 300, 10);
        ASSERT_FALSE(a.contacts.empty());
        EXPECT_EQ(a.contacts.front().target.body, kRight);
        EXPECT_EQ(a.contacts.front().priority, Obstruction::Body);
        ASSERT_EQ(a.pair_contacts.size(), 1u);
        EXPECT_EQ(a.pair_contacts, b.pair_contacts);
        EXPECT_EQ(registry.entries().front().pending.size(), 1u);
    }
}

TEST(BodySweepCourse, BodyPairUsesWorldStopsAndRefusesIncompleteView) {
    // Two runners at equal speed. Only the lead runner reaches the wall.
    BodyRegistry roster;
    ASSERT_TRUE(roster.Add({Start(kLeft, -900, 0), Capsule()}));
    ASSERT_TRUE(roster.Add({Start(kRight, 0, 0), Capsule()}));
    StepHooks hooks;
    hooks.decide = [](const DecideInput&) {
        Decision d;
        d.velocity_mm_s[0] = 30000;
        d.suspend_gravity = true;
        return d;
    };
    SweepCandidate wall;
    wall.kind = wall.target.kind = CandidateKind::Box;
    wall.priority = Obstruction::Solid;
    wall.origin_mm = {650, 0, 8250};
    wall.half_mm = {10, 2000, 2000};
    bool full = true;
    hooks.candidates =
        [&](const BodyKey&, const BodyState&, CandidateSet& set, WorkBudget& budget) {
            if (full) {
                for (std::uint32_t i = 1; i < kSweepCandidateBudget; ++i) {
                    auto far = wall;
                    far.origin_mm[0] = 12000;
                    far.target.geometry.primary = i;
                    if (auto f = AddCandidate(set, far, budget); f != SweepFault::None)
                        return f;
                }
            }
            return AddCandidate(set, wall, budget);
        };
    auto complete = roster;
    // An incomplete view never moves a body (#2977): each body whose own gather
    // overflowed is held where it began, proven free there, and the step still
    // publishes every body once instead of stalling the world on the tick.
    const auto incomplete = StepBodies(roster, 1, hooks);
    ASSERT_EQ(incomplete.status, StepStatus::Published);
    ASSERT_EQ(incomplete.published.size(), 2u);
    EXPECT_EQ(incomplete.isolated, 2u);
    for (const auto& outcome : incomplete.outcomes) {
        EXPECT_EQ(outcome.fault, SweepFault::CandidateOverflow);
        EXPECT_EQ(outcome.isolation, Isolation::Unproven);
    }
    EXPECT_EQ(roster.Find(kLeft)->ledger.state().position_mm, Start(kLeft, -900, 0).position_mm);
    EXPECT_EQ(roster.Find(kRight)->ledger.state().position_mm, Start(kRight, 0, 0).position_mm);
    // A complete view of the same roster and tick moves them.
    full = false;
    const auto result = StepBodies(complete, 1, hooks);
    ASSERT_EQ(result.status, StepStatus::Published);
    const auto front = result.published.back().anchor_mm[0];
    EXPECT_NEAR(front, 332, 1);
    EXPECT_GE(front - result.published.front().anchor_mm[0], 600);
    EXPECT_GT(result.published.front().anchor_mm[0], -900);
}

TEST(BodySweepCourse, BodyPairStopsAtTheFirstBlocker) {
    BodyRegistry roster;
    constexpr BodyKey behind{BodyKind::Creature, 2, 3};
    for (auto [key, x] : {std::pair{kLeft, -900}, std::pair{kRight, 0}, std::pair{behind, 900}})
        ASSERT_TRUE(roster.Add({Start(key, x, 0), Capsule()}));
    StepHooks hooks;
    hooks.decide = [](const DecideInput& input) {
        Decision d;
        d.velocity_mm_s[0] = input.key == kLeft ? 60000 : 0;
        d.suspend_gravity = true;
        return d;
    };
    const auto step = StepBodies(roster, 1, hooks);
    ASSERT_EQ(step.status, StepStatus::Published);
    ASSERT_EQ(step.published.size(), 3u);
    EXPECT_NEAR(step.published[0].anchor_mm[0], -608, 1);
    EXPECT_EQ(step.published[1].anchor_mm[0], 0);
    EXPECT_EQ(step.published[2].anchor_mm[0], 900);
    EXPECT_EQ(step.published[0].pair_contacts.size(), 1u);
    EXPECT_TRUE(step.published[2].pair_contacts.empty());
    EXPECT_TRUE(roster.entries()[2].pending.empty());
}

TEST(BodySweepCourse, BodyPairPropagatesAStopToTheFollower) {
    BodyRegistry roster;
    constexpr BodyKey lead{BodyKind::Creature, 2, 3};
    for (auto [key, x] : {std::pair{kLeft, -900}, std::pair{kRight, 0}, std::pair{lead, 900}})
        ASSERT_TRUE(roster.Add({Start(key, x, 0), Capsule()}));
    auto reverse = roster;
    std::ranges::reverse(reverse.entries());
    StepHooks hooks;
    hooks.decide = [lead](const DecideInput& input) {
        Decision d;
        d.velocity_mm_s[0] = input.key == lead ? 0 : 30000;
        d.suspend_gravity = true;
        return d;
    };
    const auto step = StepBodies(roster, 1, hooks);
    ASSERT_EQ(step.status, StepStatus::Published);
    const auto other = StepBodies(reverse, 1, hooks);
    ASSERT_EQ(other.status, StepStatus::Published);
    EXPECT_EQ(HashPublications(step.published), HashPublications(other.published));
    ASSERT_EQ(step.published.size(), 3u);
    for (std::size_t i = 1; i < 3; ++i)
        EXPECT_GE(step.published[i].anchor_mm[0] - step.published[i - 1].anchor_mm[0], 600);
    EXPECT_EQ(step.published[1].pair_contacts.size(), 2u);
    EXPECT_GT(step.published[0].anchor_mm[0], -900);
}

SweepShapeSet Panel(QQuat rotation = {}) {
    RigGeometry rig;
    rig.roles.resize(1);
    rig.roles[0].local.rotation = rotation;
    RigShape panel;
    panel.kind = ShapeKind::Box;
    panel.dimensions = {400000, 300000, 20000};
    rig.stances.resize(1);
    rig.stances[0].shapes.push_back(panel);
    SweepShapeSet shapes;
    EXPECT_EQ(CompileShapeSet(rig, 0, shapes), SweepFault::None);
    return shapes;
}

CastResult Sweep(const SweepShapeSet& shapes, SweepMotion motion, const SweepCandidate& obstacle) {
    WorkBudget budget;
    CastResult cast;
    EXPECT_EQ(RelativeCast(shapes, motion, {&obstacle, 1}, budget, cast), SweepFault::None);
    return cast;
}

TEST(BodySweepCourse, BoxFitsItsAuthoredThickness) {
    SweepCandidate wall;
    wall.kind = wall.target.kind = CandidateKind::Box;
    wall.priority = Obstruction::Solid;
    wall.half_mm = {10, 2000, 30};
    SweepMotion move;
    move.start.position_mm = {-1000, 0, 80};
    move.delta_mm = {2000, 0, 0};
    // A 30 mm clearance along Z. The enclosing capsule would block this lane.
    EXPECT_FALSE(Sweep(Panel(), move, wall).hit());
    move.start.position_mm[2] = 0;
    const auto impact = Sweep(Panel(), move, wall);
    ASSERT_TRUE(impact.hit());
    EXPECT_NEAR(AtFraction(2000, impact.toi()), 582, 1);
    EXPECT_EQ(impact.hits.front().normal[0], -kQ15One);

    // A 90 degree rig rotation puts the short axis along X.
    const auto turned = Sweep(Panel({0, 707107, 0, 707107}), move, wall);
    ASSERT_TRUE(turned.hit());
    EXPECT_NEAR(AtFraction(2000, turned.toi()), 962, 1);
    move.start.yaw = kYawUnitsPerTurn / 4;
    EXPECT_EQ(Sweep(Panel(), move, wall).toi(), turned.toi());
}

TEST(BodySweepCourse, BoxAgainstTerrainAndOtherBodies) {
    SweepCandidate ground;
    ground.origin_mm = {-2000, 0, -2000};
    ground.p = {0, 0, 4000};
    ground.q = {4000, 0, 2000};
    SweepMotion fall;
    fall.start.position_mm = {0, 900, 0};
    fall.delta_mm = {0, -1000, 0};
    const auto hit = Sweep(Panel({707107, 0, 0, 707107}), fall, ground);
    ASSERT_TRUE(hit.hit());
    EXPECT_NEAR(AtFraction(1000, hit.toi()), 872, 1);
    EXPECT_EQ(hit.hits.front().normal[1], kQ15One);

    WorkBudget budget;
    CandidateSet set;
    ASSERT_EQ(BodyCandidates(kRight, Panel(), {}, 0, {}, 0, set, budget), SweepFault::None);
    SweepMotion cross;
    cross.start.position_mm = {-1000, -400, 350};
    cross.delta_mm = {2000, 0, 0};
    EXPECT_FALSE(Sweep(Capsule(), cross, set.items[0]).hit());
    cross.start.position_mm = {-1000, 0, 70};
    EXPECT_FALSE(Sweep(Panel(), cross, set.items[0]).hit());
    cross.start.position_mm[2] = 0;
    const auto panels = Sweep(Panel(), cross, set.items[0]);
    ASSERT_TRUE(panels.hit());
    EXPECT_EQ(panels.hits.front().target.body, kRight);
    EXPECT_NEAR(AtFraction(2000, panels.toi()), 192, 1);
}

TEST(BodySweepCourse, TurningPanelAndMaterialCoverage) {
    SweepCandidate post;
    post.kind = post.target.kind = CandidateKind::Box;
    post.origin_mm = {240, 0, -240};
    post.half_mm = {10, 100, 10};
    SweepMotion turn;
    turn.delta_yaw = kYawUnitsPerTurn / 4;
    const auto hit = Sweep(Panel(), turn, post);
    ASSERT_TRUE(hit.hit());
    EXPECT_GT(hit.toi(), kToiOne / 4);
    EXPECT_LT(hit.toi(), kToiOne / 2);

    SweepBody shield;
    shield.key = kLeft;
    shield.shapes = Panel();
    SweepBody incoming;
    incoming.key = kRight;
    incoming.shapes = Panel();
    incoming.start.position_mm[2] = 500;
    incoming.delta_mm[2] = -1000;
    WorkBudget budget;
    HeldWork work;
    std::optional<SweepHit> contact;
    // Movement clearance is reached after 452 mm, shield material only after 460 mm.
    ASSERT_EQ(ShieldCoverage(shield, incoming, 29818, budget, work, contact), SweepFault::None);
    EXPECT_FALSE(contact.has_value());
    ASSERT_EQ(ShieldCoverage(shield, incoming, 65535, budget, work, contact), SweepFault::None);
    if (!contact.has_value())
        FAIL() << "missing panel contact";
    EXPECT_NEAR(AtFraction(1000, contact->toi), 460, 1);
}

// A frozen 17x17 height column, sampled in metres by the real candidate gather.
template<class Height>
net::BodyPredictionProxy Terrain(Height height, float left, float right) {
    auto view = std::make_unique<PreparedCollisionView>();
    view->valid = view->frozen = true;
    view->column_count = 1;
    auto& column = view->columns[0];
    column.id = 123;
    for (std::size_t i = 0; i < column.heights.size(); ++i)
        column.heights[i] = height(static_cast<int>(i % kColumnSide));
    CandidateSet candidates;
    WorkBudget budget;
    EXPECT_EQ(GatherCandidates(*view, {{left, -20, 7}, {right, 20, 9}}, candidates, budget),
              SweepFault::None);
    return {{1, 2, 3}, {candidates.view().begin(), candidates.view().end()}};
}

BodyStepResult Advance(BodyRegistry& roster,
                       const net::BodyPredictionProxy& terrain,
                       std::int32_t speed = 0,
                       std::int32_t jump = 0) {
    StepHooks hooks;
    hooks.candidates =
        [&](const BodyKey&, const BodyState& state, CandidateSet& set, WorkBudget& budget) {
            return terrain.Gather(state, set, budget);
        };
    hooks.decide = [=](const DecideInput& in) {
        auto d = DefaultDecision(in);
        d.velocity_mm_s[0] = speed;
        if (jump)
            d.velocity_mm_s[1] = jump;
        return d;
    };
    return StepBodies(roster, roster.entries()[0].ledger.next_tick(), hooks);
}

TEST(BodySweepCourse, TerrainIdleThroughWalkableLimit) {
    for (const auto rise : {250, 750, 1000}) {
        SCOPED_TRACE(rise);
        const auto terrain =
            Terrain([=](int x) { return static_cast<float>((x - 8) * rise) / 1000.f; }, 5, 11);
        BodyRegistry roster;
        ASSERT_TRUE(roster.Add({Start(kLeft, 8000, 200), Capsule()}));
        const auto& s = roster.entries()[0].ledger.state();
        for (int i = 0; i < 10 && s.support.kind == SupportKind::None; ++i)
            ASSERT_EQ(Advance(roster, terrain).status, StepStatus::Published);
        ASSERT_EQ(s.support.kind, SupportKind::Terrain);
        const auto anchor = s.position_mm;
        for (int i = 0; i < 120; ++i) {
            const auto step = Advance(roster, terrain);
            ASSERT_EQ(step.status, StepStatus::Published);
            ASSERT_EQ(s.support.kind, SupportKind::Terrain);
            ASSERT_EQ(s.position_mm, anchor);
            ASSERT_EQ(s.velocity_mm_s, (std::array<std::int32_t, 3>{}));
            ASSERT_NE(step.published.front().state_hash, 0u);
        }
        EXPECT_GE(s.support.contact_age_ticks, 120);
    }
}

TEST(BodySweepCourse, SteepTerrainSlidesDownhill) {
    const auto terrain = Terrain([](int x) { return 1.25f * static_cast<float>(x - 8); }, 3, 12);
    BodyRegistry roster;
    ASSERT_TRUE(roster.Add({Start(kLeft, 8000, 200), Capsule()}));
    const auto& s = roster.entries()[0].ledger.state();
    for (int i = 0; i < 30; ++i) {
        const auto step = Advance(roster, terrain);
        ASSERT_EQ(step.status, StepStatus::Published) << i;
        ASSERT_EQ(s.support.kind, SupportKind::None);
        // The capsule must slide along the face without falling through it.
        const auto clearance = 4 * (s.position_mm[1] + 300) - 5 * (s.position_mm[0] - 8000);
        // The plane has normal (-5, 4, 0). Keep the centre within the
        // radius plus 20 mm for contact clearance and a tick across a seam.
        EXPECT_GT(clearance, 0);
        EXPECT_GE(clearance * clearance, 41 * 300 * 300);
        EXPECT_LE(clearance * clearance, 41 * 320 * 320);
    }
    // One second includes landing and a slide of at least one radius.
    EXPECT_LT(s.position_mm[0], 7700);
    EXPECT_LT(s.position_mm[1], -150);
}

TEST(BodySweepCourse, TerrainTransitionsAndJump) {
    const auto terrain =
        Terrain([](int x) { return 0.5f * static_cast<float>(std::clamp(x - 6, 0, 2)); }, 3, 12);
    BodyRegistry roster;
    ASSERT_TRUE(roster.Add({Start(kLeft, 5000, 12), Capsule()}));
    const auto& s = roster.entries()[0].ledger.state();
    for (int direction : {1, -1}) {
        std::int64_t ramp_error = 0;
        int ramp_ticks = 0;
        for (int tick = 0;
             tick < 65 && (direction == 1 ? s.position_mm[0] < 9000 : s.position_mm[0] > 5000);
             ++tick) {
            const auto x = s.position_mm[0];
            const auto step = Advance(roster, terrain, direction * 3000);
            ASSERT_EQ(step.status, StepStatus::Published) << tick;
            ASSERT_EQ(s.support.kind, SupportKind::Terrain) << s.position_mm[0];
            ASSERT_TRUE(Walkable(s.support.normal));
            // On the 1:2 ramp, projecting 100 mm onto the uphill tangent
            // leaves 80 mm of horizontal travel. Downhill uses the full wish.
            if (x > 6400 && x < 7600) {
                ++ramp_ticks;
                const auto error = (s.position_mm[0] - x) - (direction == 1 ? 80 : -100);
                EXPECT_LE(std::abs(error), kDistanceSlackMm);
                ramp_error += error;
                const auto height = (s.position_mm[0] - 6000) / 2;
                EXPECT_NEAR(s.position_mm[1] - height, 44, 2);
            }
            ASSERT_EQ(s.velocity_mm_s[1], 0);
        }
        EXPECT_GE(ramp_ticks, 10);
        EXPECT_LE(std::abs(ramp_error), 2 * kDistanceSlackMm);
        EXPECT_NEAR(s.position_mm[0], direction == 1 ? 9000 : 5000, 99);
        EXPECT_NEAR(s.position_mm[1], direction == 1 ? 1008 : 8, 1);
    }
    const auto feet = s.position_mm[1];
    ASSERT_EQ(Advance(roster, terrain, 0, 3000).status, StepStatus::Published);
    EXPECT_EQ(s.support.kind, SupportKind::None);
    EXPECT_EQ(s.position_mm[1], feet + 100);
    for (int tick = 0; tick < 24 && s.support.kind == SupportKind::None; ++tick)
        ASSERT_EQ(Advance(roster, terrain).status, StepStatus::Published);
    EXPECT_EQ(s.support.kind, SupportKind::Terrain);
    EXPECT_NEAR(s.position_mm[1], feet, 1);
}

TEST(BodySweepCourse, TerrainRampJumpClearsSnapAndLands) {
    const auto terrain = Terrain([](int x) { return 0.5f * static_cast<float>(x - 7); }, 4, 10);
    BodyRegistry roster;
    ASSERT_TRUE(roster.Add({Start(kLeft, 7000, 100), Capsule()}));
    const auto& s = roster.entries()[0].ledger.state();
    for (int i = 0; i < 10 && s.support.kind == SupportKind::None; ++i)
        ASSERT_EQ(Advance(roster, terrain).status, StepStatus::Published);
    ASSERT_EQ(s.support.kind, SupportKind::Terrain);
    const auto launch = s.position_mm;
    // The first rise is inside the snap distance. Snapping on the way up
    // would immediately cancel this jump.
    ASSERT_EQ(Advance(roster, terrain, 0, 3000).status, StepStatus::Published);
    ASSERT_EQ(s.support.kind, SupportKind::None);
    EXPECT_EQ(s.position_mm[1], launch[1] + 100);
    for (int tick = 0; tick < 24 && s.support.kind == SupportKind::None; ++tick)
        ASSERT_EQ(Advance(roster, terrain).status, StepStatus::Published);
    ASSERT_EQ(s.support.kind, SupportKind::Terrain);
    EXPECT_LT(s.support.normal[0], 0);
    EXPECT_NEAR(s.position_mm[1] - (s.position_mm[0] - 7000) / 2, 44, 2);
    EXPECT_EQ(s.velocity_mm_s[1], 0);
}

TEST(BodySweepCourse, TerrainTransitionsReplayFromAuthoritativeSlope) {
    const auto terrain =
        Terrain([](int x) { return 0.5f * static_cast<float>(std::clamp(x - 6, 0, 2)); }, 3, 12);
    BodyRegistry authority;
    BodyRegistry local;
    ASSERT_TRUE(authority.Add({Start(kLeft, 5000, 12), Capsule()}));
    ASSERT_TRUE(local.Add({Start(kLeft, 5050, 12), Capsule()}));
    net::BodyPrediction predicted(local, kLeft, 1, [&](std::uint64_t) { return terrain; });
    StepHooks hooks;
    hooks.candidates =
        [&](const BodyKey&, const BodyState& state, CandidateSet& set, WorkBudget& budget) {
            return terrain.Gather(state, set, budget);
        };
    std::vector<std::uint8_t> correction;
    for (std::uint32_t tick = 1; tick <= 56; ++tick) {
        BodyIntentV1 cmd;
        cmd.key = kLeft;
        cmd.tick = tick;
        cmd.command_sequence = tick;
        cmd.session_epoch = 1;
        cmd.control_epoch = 2;
        cmd.axes[static_cast<std::size_t>(BodyAxis::Strafe)] = tick <= 35 ? kAxisMax : -kAxisMax;
        cmd.pace = 65535;
        ASSERT_EQ(predicted.RecordInput(cmd), net::PredictionStatus::Predicted);
        ASSERT_EQ(authority.entries().front().ledger.Admit(cmd).status, AdmitStatus::Accepted);
        const auto step = StepBodies(authority, tick, hooks);
        ASSERT_EQ(step.status, StepStatus::Published) << tick;
        const auto& pub = step.published.front();
        ASSERT_NE(pub.state_hash, 0u);
        ASSERT_EQ(pub.state.support.kind, SupportKind::Terrain) << tick;
        if (tick == 16) {
            ASSERT_GT(pub.anchor_mm[0], 6000);
            ASSERT_LT(pub.anchor_mm[0], 8000);
            correction = net::EncodeBodyCorrection(authority, 1, terrain.revision);
        }
    }
    ASSERT_FALSE(correction.empty());
    const auto result = predicted.Reconcile(16, correction, true);
    ASSERT_EQ(result.status, net::PredictionStatus::Replayed);
    EXPECT_NE(result.error_mm[0], 0);
    EXPECT_EQ(result.replayed, 40u);
    EXPECT_EQ(predicted.owner(), authority.entries().front().ledger.state());
    EXPECT_EQ(HashRegistry(predicted.group()), HashRegistry(authority));
}

TEST(BodySweepCourse, TerrainSlopeCorrectionReplaysUphillAndIdleAcrossFrameRates) {
    const auto terrain = Terrain([](int x) { return 0.75f * static_cast<float>(x - 8); }, 5, 11);
    BodyRegistry authority;
    ASSERT_TRUE(authority.Add({Start(kLeft, 8000, 200), Capsule()}));
    StepHooks hooks;
    hooks.candidates =
        [&](const BodyKey&, const BodyState& state, CandidateSet& set, WorkBudget& budget) {
            return terrain.Gather(state, set, budget);
        };

    // Record an independent fixed-tick server trace. Send a mid-climb correction
    // after the client has already stopped, leaving both motion and rest to replay.
    std::vector<BodyIntentV1> inputs;
    std::vector<std::uint64_t> hashes;
    std::vector<std::uint8_t> correction;
    std::array<std::int64_t, 3> anchor{};
    constexpr std::uint32_t corrected_tick = 25;
    for (std::uint32_t tick = 1; tick <= 90; ++tick) {
        auto& cmd = inputs.emplace_back();
        cmd.key = kLeft;
        cmd.tick = tick;
        cmd.command_sequence = tick;
        cmd.session_epoch = 1;
        cmd.control_epoch = 2;
        if (tick > 10 && tick <= 40) {
            cmd.axes[static_cast<std::size_t>(BodyAxis::Strafe)] = kAxisMax;
            cmd.pace = 16384; // 1 m/s
        }
        ASSERT_EQ(authority.entries().front().ledger.Admit(cmd).status, AdmitStatus::Accepted);
        const auto step = StepBodies(authority, tick, hooks);
        ASSERT_EQ(step.status, StepStatus::Published) << tick;
        ASSERT_EQ(step.published.size(), 1u);
        const auto& state = step.published.front().state;
        ASSERT_NE(step.published.front().state_hash, 0u);
        hashes.push_back(HashRegistry(authority));
        if (tick >= 10) {
            ASSERT_EQ(state.support.kind, SupportKind::Terrain) << tick;
        }
        if (tick == corrected_tick)
            correction = net::EncodeBodyCorrection(authority, 1, terrain.revision);
        if (tick == 40) {
            anchor = state.position_mm;
            ASSERT_GT(anchor[0], 8500);
            ASSERT_GT(anchor[1], 400);
        } else if (tick > 40) {
            ASSERT_EQ(state.position_mm, anchor);
            ASSERT_EQ(state.velocity_mm_s, (std::array<std::int32_t, 3>{}));
        }
    }
    ASSERT_FALSE(correction.empty());

    for (int hz : {20, 30, 60, 120, 144}) {
        SCOPED_TRACE(hz);
        BodyRegistry local;
        ASSERT_TRUE(local.Add({Start(kLeft, 8060, 245), Capsule()}));
        net::BodyPrediction predicted(local, kLeft, 1, [&](std::uint64_t) { return terrain; });
        luminumbra::core::SimulationClock clock;
        std::size_t next = 0;
        bool corrected = false;
        for (int frame = 0; frame <= 3 * hz && next < inputs.size(); ++frame) {
            auto due = clock.advance(1.0 / hz);
            for (; due > 0 && next < inputs.size(); --due) {
                ASSERT_EQ(predicted.RecordInput(inputs[next]), net::PredictionStatus::Predicted);
                if (corrected) {
                    ASSERT_EQ(HashRegistry(predicted.group()), hashes[next]) << next;
                }
                ++next;
            }
            if (!corrected && next >= 45) {
                const auto result = predicted.Reconcile(corrected_tick, correction, true);
                ASSERT_EQ(result.status, net::PredictionStatus::Replayed);
                EXPECT_NE(result.error_mm[0], 0);
                EXPECT_NE(result.error_mm[1], 0);
                EXPECT_EQ(result.replayed, next - corrected_tick);
                ASSERT_EQ(HashRegistry(predicted.group()), hashes[next - 1]);
                corrected = true;
            }
        }
        EXPECT_TRUE(corrected);
        EXPECT_EQ(next, inputs.size());
        EXPECT_EQ(predicted.owner(), authority.entries().front().ledger.state());
    }
}
} // namespace
