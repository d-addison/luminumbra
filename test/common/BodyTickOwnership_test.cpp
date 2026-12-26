// One owner per tick: the shared body step pipeline.
//
// Detector BodyTickOwnership.Stages hashes the ordered stage visits and the
// published state by typed body key. Red: visit the stages in storage order,
// debit a cost twice, or publish after a failed settle. Green: sorted read,
// decide, propose, sweep, pose at both boundaries, contacts and exactly one
// settled publication per eligible owner; a refused step leaves the roster and
// the queued impulses exactly as they were, so a retry is a first attempt.
//
// Including FeatureRegistry.h next to BodyStep.h pins that the two body result
// types never share a name: two definitions of one class break the one-definition
// rule and corrupt the object that is destroyed through the wrong destructor.
//
// Everything here uses hand-built candidates: a flat slab and capsule bodies.

#include "luminumbra_common/body/BodyCodec.h"
#include "luminumbra_common/body/BodyIntent.h"
#include "luminumbra_common/body/BodyRegistry.h"
#include "luminumbra_common/body/BodyState.h"
#include "luminumbra_common/body/BodyStep.h"
#include "luminumbra_common/body/BodySweep.h"
#include "luminumbra_common/body/CollisionView.h"
#include "luminumbra_common/body/FeatureRegistry.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <tuple>
#include <utility>
#include <vector>

namespace {

namespace body = ::luminumbra::body;

constexpr std::uint32_t kSessionEpoch = 7;
constexpr std::uint32_t kControlEpoch = 3;
constexpr std::uint16_t kEffort = 0x3000; // costs 3 stamina per tick
constexpr std::uint16_t kStartStamina = 60000;

body::SweepShapeSet Standing() {
    body::SweepShapeSet set;
    set.count = 1;
    set.shapes[0] = {.role = 0, .index = 0, .a = {0, 300, 0}, .b = {0, 1500, 0}, .radius = 300};
    return set;
}

body::SweepCandidate Slab() {
    body::SweepCandidate box;
    box.kind = body::CandidateKind::Box;
    box.priority = body::Obstruction::Solid;
    box.target.kind = body::CandidateKind::Box;
    box.target.geometry = body::detail::SolidId({1, 1, 0}, 0);
    box.origin_mm = {0, -500, 0};
    box.half_mm = {200000, 500, 200000};
    return box;
}

body::SweepFault GatherSlab(const body::BodyKey&,
                            const body::BodyState&,
                            body::CandidateSet& set,
                            body::WorkBudget& budget) {
    return body::AddCandidate(set, Slab(), budget);
}

body::BodyKey Key(body::BodyKind kind, std::uint64_t id) {
    return {kind, id, 0};
}

body::BodyState Initial(const body::BodyKey& key, std::int64_t x, std::int64_t z) {
    body::BodyState state;
    state.key = key;
    state.session_epoch = kSessionEpoch;
    state.control_epoch = kControlEpoch;
    state.position_mm = {x, 0, z};
    state.stamina = kStartStamina;
    state.energy = 1000;
    return state;
}

body::BodyIntentV1 Command(const body::BodyKey& key, std::uint64_t tick, std::int16_t forward) {
    body::BodyIntentV1 command;
    command.session_epoch = kSessionEpoch;
    command.key = key;
    command.control_epoch = kControlEpoch;
    command.tick = tick;
    command.command_sequence = static_cast<std::uint32_t>(tick);
    command.axes[static_cast<std::size_t>(body::BodyAxis::Forward)] = forward;
    command.pace = 65535;
    command.effort = kEffort;
    return command;
}

struct Spec {
    body::BodyKey key;
    std::int64_t x = 0;
    std::int64_t z = 0;
    std::int16_t forward = body::kAxisMax;
};

// Bodies far apart, each driven for `ticks` ticks.
std::vector<Spec> FarApart() {
    return {{Key(body::BodyKind::Creature, 5), 20000, 20000},
            {Key(body::BodyKind::Avatar, 30), 0, 0},
            {Key(body::BodyKind::Avatar, 10), -20000, 0},
            {Key(body::BodyKind::Avatar, 20), 0, 20000}};
}

body::BodyRegistry Build(const std::vector<Spec>& specs, std::uint64_t ticks) {
    body::BodyRegistry registry;
    for (const Spec& spec : specs) {
        body::BodyEntry entry(Initial(spec.key, spec.x, spec.z), Standing());
        for (std::uint64_t tick = 1; tick <= ticks; ++tick) {
            EXPECT_EQ(entry.ledger.Admit(Command(spec.key, tick, spec.forward)).status,
                      body::AdmitStatus::Accepted);
        }
        EXPECT_TRUE(registry.Add(std::move(entry)));
    }
    return registry;
}

body::StepHooks BaseHooks() {
    body::StepHooks hooks;
    hooks.candidates = GatherSlab;
    return hooks;
}

std::vector<body::StageVisit> ExpectedVisits(std::vector<body::BodyKey> keys) {
    std::sort(keys.begin(), keys.end(), [](const body::BodyKey& a, const body::BodyKey& b) {
        return body::CompareKeys(a, b) < 0;
    });
    std::vector<body::StageVisit> visits;
    constexpr auto kStages = std::to_array<body::StepStage>({body::StepStage::Read,
                                                             body::StepStage::Decide,
                                                             body::StepStage::Propose,
                                                             body::StepStage::Sweep,
                                                             body::StepStage::PoseBegin,
                                                             body::StepStage::PoseEnd,
                                                             body::StepStage::Contacts,
                                                             body::StepStage::Settle,
                                                             body::StepStage::Publish});
    for (const body::StepStage stage : kStages) {
        for (const body::BodyKey& key : keys) {
            visits.push_back({stage, key});
        }
    }
    return visits;
}

std::vector<body::BodyKey> KeysOf(const std::vector<Spec>& specs) {
    std::vector<body::BodyKey> keys;
    for (const Spec& spec : specs) {
        keys.push_back(spec.key);
    }
    return keys;
}

const body::BodyPublication* PublicationOf(const body::BodyStepResult& result,
                                           const body::BodyKey& key) {
    for (const body::BodyPublication& pub : result.published) {
        if (pub.key == key) {
            return &pub;
        }
    }
    return nullptr;
}

TEST(BodyTickOwnership, Stages) {
    const std::vector<Spec> specs = FarApart();
    constexpr std::uint64_t kTicks = 4;
    body::BodyRegistry registry = Build(specs, kTicks);

    // Single-body references: each owner stepped alone.
    std::map<std::pair<std::uint8_t, std::uint64_t>, body::BodyRegistry> alone;
    for (const Spec& spec : specs) {
        alone.emplace(std::make_pair(static_cast<std::uint8_t>(spec.key.kind), spec.key.id),
                      Build({spec}, kTicks));
    }
    // The same roster in reversed storage order.
    std::vector<Spec> reversed = specs;
    std::reverse(reversed.begin(), reversed.end());
    body::BodyRegistry permuted = Build(reversed, kTicks);

    std::map<std::tuple<std::uint8_t, std::uint64_t, std::uint8_t>, int> pose_calls;
    body::StepHooks hooks = BaseHooks();
    hooks.pose = [&](const body::BodyKey& key, const body::BodyState& state, body::PoseBoundary b) {
        ++pose_calls[{static_cast<std::uint8_t>(key.kind), key.id, static_cast<std::uint8_t>(b)}];
        return body::HashBytes(
            std::vector<std::uint8_t>{static_cast<std::uint8_t>(state.position_mm[0]),
                                      static_cast<std::uint8_t>(state.position_mm[2]),
                                      static_cast<std::uint8_t>(b)});
    };

    for (std::uint64_t tick = 1; tick <= kTicks; ++tick) {
        pose_calls.clear();
        const body::BodyStepResult result = body::StepBodies(registry, tick, hooks);
        ASSERT_EQ(result.status, body::StepStatus::Published) << "tick " << tick;
        ASSERT_EQ(result.published.size(), specs.size());

        // Stage order: every stage over the sorted roster, never storage order.
        const auto expected = ExpectedVisits(KeysOf(specs));
        ASSERT_EQ(result.visits.size(), expected.size());
        for (std::size_t i = 0; i < expected.size(); ++i) {
            ASSERT_EQ(result.visits[i], expected[i]) << "tick " << tick << " visit " << i;
        }
        EXPECT_EQ(body::HashVisits(result.visits), body::HashVisits(expected));

        // One pose per boundary and owner.
        EXPECT_EQ(pose_calls.size(), specs.size() * 2);
        for (const auto& [at, count] : pose_calls) {
            EXPECT_EQ(count, 1) << "pose sampled more than once";
        }

        // One publication per owner, in key order, matching the single-owner run
        // and the permuted-storage run.
        const body::BodyStepResult permuted_result = body::StepBodies(permuted, tick, hooks);
        ASSERT_EQ(permuted_result.status, body::StepStatus::Published);
        EXPECT_EQ(body::HashPublications(permuted_result.published),
                  body::HashPublications(result.published));
        EXPECT_EQ(body::HashVisits(permuted_result.visits), body::HashVisits(result.visits));
        EXPECT_EQ(body::HashRegistry(permuted), body::HashRegistry(registry));

        for (std::size_t i = 1; i < result.published.size(); ++i) {
            EXPECT_TRUE(body::CompareKeys(result.published[i - 1].key, result.published[i].key) <
                        0);
        }
        for (const Spec& spec : specs) {
            const auto key = std::make_pair(static_cast<std::uint8_t>(spec.key.kind), spec.key.id);
            const body::BodyStepResult single = body::StepBodies(alone.at(key), tick, BaseHooks());
            ASSERT_EQ(single.status, body::StepStatus::Published);
            ASSERT_EQ(single.published.size(), 1U);
            const body::BodyPublication* pub = PublicationOf(result, spec.key);
            if (pub == nullptr) {
                FAIL() << "missing publication";
            }
            EXPECT_EQ(pub->state, single.published[0].state) << "tick " << tick;
            EXPECT_EQ(pub->state_hash, single.published[0].state_hash);
            EXPECT_EQ(pub->tick, tick);
            EXPECT_EQ(pub->anchor_mm, pub->state.position_mm);
            // The cost is debited exactly once per tick.
            EXPECT_EQ(pub->stamina_cost, 3U);
            EXPECT_EQ(pub->state.stamina, kStartStamina - 3 * tick) << "tick " << tick;
            EXPECT_EQ(pub->state.tick, tick);
        }
    }
    // They moved: a stepped body is not a frozen one.
    const body::BodyEntry* walker = registry.Find(Key(body::BodyKind::Avatar, 30));
    if (walker == nullptr) {
        FAIL() << "missing entry";
    }
    EXPECT_NE(walker->ledger.state().position_mm[0] + walker->ledger.state().position_mm[2], 0);
}

TEST(BodyTickOwnership, StagesFaultPublishesNothing) {
    const std::vector<Spec> specs = FarApart();
    body::BodyRegistry registry = Build(specs, 2);
    body::BodyRegistry clean = Build(specs, 2);

    ASSERT_EQ(body::StepBodies(registry, 1, BaseHooks()).status, body::StepStatus::Published);
    ASSERT_EQ(body::StepBodies(clean, 1, BaseHooks()).status, body::StepStatus::Published);
    const std::uint64_t before = body::HashRegistry(registry);
    ASSERT_EQ(before, body::HashRegistry(clean));

    // A failed settle on one owner refuses the whole step.
    body::StepHooks failing = BaseHooks();
    const body::BodyKey victim = Key(body::BodyKind::Avatar, 20);
    failing.settle = [&](const body::BodyKey& key, const body::BodyState&) {
        return key != victim;
    };
    const body::BodyStepResult refused = body::StepBodies(registry, 2, failing);
    EXPECT_EQ(refused.status, body::StepStatus::Refused);
    EXPECT_EQ(refused.reason, body::RefusalReason::Settle);
    EXPECT_EQ(refused.faulted, victim);
    EXPECT_TRUE(refused.published.empty());
    EXPECT_EQ(body::HashRegistry(registry), before) << "a refused step must change nothing";
    for (const body::BodyEntry& entry : registry.entries()) {
        EXPECT_EQ(entry.ledger.state().tick, 1U);
    }

    // A fault of shared state refuses the same way: a failed attachment hook
    // runs after the bodies' reports were written, so nothing may publish.
    // (A refused gather on one or every body no longer refuses the step: it
    // isolates the bodies it belongs to; see BodyStepIsolation_test.cpp.)
    body::StepHooks gone = BaseHooks();
    gone.attachments = [](body::BodyState&, body::SweepShapeSet&) {
        return body::SweepFault::UnknownGeometry;
    };
    const body::BodyStepResult swept = body::StepBodies(registry, 2, gone);
    EXPECT_EQ(swept.status, body::StepStatus::Refused);
    EXPECT_EQ(swept.reason, body::RefusalReason::Sweep);
    EXPECT_EQ(swept.fault, body::SweepFault::UnknownGeometry);
    EXPECT_TRUE(swept.published.empty());
    EXPECT_EQ(body::HashRegistry(registry), before);

    // The retry is exactly a first attempt.
    const body::BodyStepResult retried = body::StepBodies(registry, 2, BaseHooks());
    const body::BodyStepResult first = body::StepBodies(clean, 2, BaseHooks());
    ASSERT_EQ(retried.status, body::StepStatus::Published);
    ASSERT_EQ(first.status, body::StepStatus::Published);
    EXPECT_EQ(body::HashPublications(retried.published), body::HashPublications(first.published));
    EXPECT_EQ(body::HashRegistry(registry), body::HashRegistry(clean));
}

TEST(BodyTickOwnership, StagesEligibilityAndDue) {
    const std::vector<Spec> specs = FarApart();
    body::BodyRegistry registry = Build(specs, 3);

    EXPECT_EQ(body::StepBodies(registry, 1, BaseHooks()).status, body::StepStatus::Published);

    // A body the frozen view does not cover consumes nothing and publishes
    // nothing; the rest still run.
    const body::BodyKey waiting = Key(body::BodyKind::Avatar, 10);
    body::StepHooks hooks = BaseHooks();
    hooks.eligible = [&](const body::BodyKey& key) {
        return key != waiting;
    };
    const body::BodyEntry* held = registry.Find(waiting);
    if (held == nullptr) {
        FAIL() << "missing entry";
    }
    const body::BodyState held_before = held->ledger.state();
    const body::BodyStepResult result = body::StepBodies(registry, 2, hooks);
    ASSERT_EQ(result.status, body::StepStatus::Published);
    EXPECT_EQ(result.published.size(), specs.size() - 1);
    EXPECT_EQ(PublicationOf(result, waiting), nullptr);
    EXPECT_EQ(held->ledger.state(), held_before);
    int waiting_count = 0;
    for (const body::BodyOutcome& outcome : result.outcomes) {
        waiting_count += outcome.disposition == body::BodyDisposition::Waiting ? 1 : 0;
        EXPECT_EQ(outcome.disposition == body::BodyDisposition::Waiting, outcome.key == waiting);
    }
    EXPECT_EQ(waiting_count, 1);
    for (const body::StageVisit& visit : result.visits) {
        EXPECT_NE(visit.key, waiting);
    }

    // The waiting body is now a tick behind: not due, never silently skipped
    // forward.
    const body::BodyStepResult next = body::StepBodies(registry, 3, BaseHooks());
    ASSERT_EQ(next.status, body::StepStatus::Published);
    EXPECT_EQ(next.published.size(), specs.size() - 1);
    EXPECT_EQ(held->ledger.state(), held_before);
    for (const body::BodyOutcome& outcome : next.outcomes) {
        if (outcome.key == waiting) {
            EXPECT_EQ(outcome.disposition, body::BodyDisposition::NotDue);
        }
    }

    // Nothing due and no roster are both idle.
    EXPECT_EQ(body::StepBodies(registry, 99, BaseHooks()).status, body::StepStatus::Idle);
    body::BodyRegistry empty;
    const body::BodyStepResult none = body::StepBodies(empty, 1, BaseHooks());
    EXPECT_EQ(none.status, body::StepStatus::Idle);
    EXPECT_TRUE(none.visits.empty());
    EXPECT_TRUE(none.published.empty());
}

TEST(BodyTickOwnership, StagesPairImpulseWaitsForNextStep) {
    // Two capsules close enough that one tick of approach touches.
    const body::BodyKey left = Key(body::BodyKind::Avatar, 1);
    const body::BodyKey right = Key(body::BodyKind::Avatar, 2);
    Spec a{left, 0, 0, body::kAxisMax};
    Spec b{right, 0, 700, 0};
    // `a` walks along +Z (yaw 0, forward) towards `b` standing still.
    body::BodyRegistry registry = Build({b, a}, 3);
    body::BodyRegistry replay = Build({a, b}, 3);

    const body::BodyStepResult first = body::StepBodies(registry, 1, BaseHooks());
    ASSERT_EQ(first.status, body::StepStatus::Published);
    const body::BodyPublication* pa = PublicationOf(first, left);
    const body::BodyPublication* pb = PublicationOf(first, right);
    if (pa == nullptr || pb == nullptr) {
        FAIL() << "missing publication";
    }
    // The contact is certified this tick, the impulse is not applied this tick.
    EXPECT_FALSE(pa->pair_contacts.empty());
    EXPECT_EQ(pa->pair_contacts, pb->pair_contacts);
    EXPECT_EQ(pa->impulse_applied_mm_s, (std::array<std::int32_t, 3>{0, 0, 0}));
    EXPECT_EQ(pb->impulse_applied_mm_s, (std::array<std::int32_t, 3>{0, 0, 0}));
    const body::BodyEntry* ea = registry.Find(left);
    const body::BodyEntry* eb = registry.Find(right);
    if (ea == nullptr || eb == nullptr) {
        FAIL() << "missing entry";
    }
    ASSERT_EQ(ea->pending.size(), 1U);
    ASSERT_EQ(eb->pending.size(), 1U);
    for (std::size_t axis = 0; axis < 3; ++axis) {
        EXPECT_EQ(ea->pending[0].delta_mm_s[axis], -eb->pending[0].delta_mm_s[axis]);
    }
    EXPECT_NE(ea->pending[0].delta_mm_s, (std::array<std::int32_t, 3>{0, 0, 0}));
    const std::array<std::int32_t, 3> queued_a = ea->pending[0].delta_mm_s;
    const std::array<std::int32_t, 3> queued_b = eb->pending[0].delta_mm_s;

    // A refused second tick leaves the queue exactly where it was.
    ASSERT_EQ(body::StepBodies(replay, 1, BaseHooks()).status, body::StepStatus::Published);
    body::StepHooks failing = BaseHooks();
    failing.settle = [](const body::BodyKey&, const body::BodyState&) {
        return false;
    };
    const std::uint64_t before = body::HashRegistry(registry);
    EXPECT_EQ(body::StepBodies(registry, 2, failing).status, body::StepStatus::Refused);
    EXPECT_EQ(body::HashRegistry(registry), before);
    EXPECT_EQ(ea->pending[0].delta_mm_s, queued_a);

    // The next step applies each queued impulse once, then rebuilds the queue
    // from its own contacts; the replay reaches the same bytes.
    const body::BodyStepResult second = body::StepBodies(registry, 2, BaseHooks());
    ASSERT_EQ(second.status, body::StepStatus::Published);
    EXPECT_EQ(PublicationOf(second, left)->impulse_applied_mm_s, queued_a);
    EXPECT_EQ(PublicationOf(second, right)->impulse_applied_mm_s, queued_b);
    const body::BodyStepResult again = body::StepBodies(replay, 2, BaseHooks());
    ASSERT_EQ(again.status, body::StepStatus::Published);
    EXPECT_EQ(body::HashPublications(again.published), body::HashPublications(second.published));
    EXPECT_EQ(body::HashRegistry(replay), body::HashRegistry(registry));
}

TEST(BodyTickOwnership, StagesImpulseWaitsForNextStep) {
    const body::BodyKey key = Key(body::BodyKind::Avatar, 1);
    body::BodyRegistry registry = Build({{key, 0, 0, 0}}, 3);
    body::BodyEntry* entry = registry.Find(key);
    if (entry == nullptr) {
        FAIL() << "missing entry";
    }
    // Produced by the rigid update of tick 1, so it belongs to tick 2.
    body::BodyImpulse impulse;
    impulse.tick = 1;
    impulse.delta_mm_s = {600, 0, 0};
    entry->pending.push_back(impulse);

    const body::BodyStepResult first = body::StepBodies(registry, 1, BaseHooks());
    ASSERT_EQ(first.status, body::StepStatus::Published);
    ASSERT_EQ(first.published.size(), 1U);
    EXPECT_EQ(first.published[0].impulse_applied_mm_s, (std::array<std::int32_t, 3>{0, 0, 0}));
    EXPECT_EQ(entry->pending.size(), 1U);

    const body::BodyStepResult second = body::StepBodies(registry, 2, BaseHooks());
    ASSERT_EQ(second.status, body::StepStatus::Published);
    ASSERT_EQ(second.published.size(), 1U);
    EXPECT_EQ(second.published[0].impulse_applied_mm_s, (std::array<std::int32_t, 3>{600, 0, 0}));
    EXPECT_TRUE(entry->pending.empty());

    const body::BodyStepResult third = body::StepBodies(registry, 3, BaseHooks());
    ASSERT_EQ(third.status, body::StepStatus::Published);
    EXPECT_EQ(third.published[0].impulse_applied_mm_s, (std::array<std::int32_t, 3>{0, 0, 0}));
}

} // namespace
