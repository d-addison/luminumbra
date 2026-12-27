// A fault that belongs to ONE body must never block the others (#2977).
//
// Detector BodyStepIsolation.* steps rosters in which one body faults on its own
// (a pass, cast or probe budget, a refused or overflowing gather, an arithmetic
// overflow, a crowd that exhausts the pair budget, a posture the budget could
// not check) and a second and third body stay healthy.
// Red: the step is Refused, nobody publishes, no ledger advances, and the same
// tick refuses again for ever: one body stalls the world.
// Green: the step publishes every body once. The faulted body ends its tick at a
// pose proven free of overlap (its swept pose, else the pose it began in, else
// that pose marked Unproven), the fault is counted in the outcome, its ledger
// advances exactly once, and it walks out again on the following ticks. The
// healthy bodies publish exactly what they publish when they are stepped alone.
// Faults of shared state (a module hook, a failed settle) still refuse the step.
//
// Everything here uses hand-built candidates: a flat slab, a leaning plane and
// capsule bodies.

#include "luminumbra_common/body/BodyCodec.h"
#include "luminumbra_common/body/BodyIntent.h"
#include "luminumbra_common/body/BodyRegistry.h"
#include "luminumbra_common/body/BodyState.h"
#include "luminumbra_common/body/BodyStep.h"
#include "luminumbra_common/body/BodySweep.h"
#include "luminumbra_common/net/BodyPrediction.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace body = ::luminumbra::body;
namespace net = ::Luminumbra::Net;

constexpr std::uint32_t kSessionEpoch = 7;
constexpr std::uint32_t kControlEpoch = 3;
constexpr std::uint16_t kEffort = 0x3000;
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

// A kerb 350 mm high whose face is 380 mm ahead of the origin: a body walking
// +z from the origin must step up onto it, which takes environment probes.
body::SweepCandidate Kerb() {
    body::SweepCandidate box;
    box.kind = body::CandidateKind::Box;
    box.priority = body::Obstruction::Solid;
    box.target.kind = body::CandidateKind::Box;
    box.target.geometry = body::detail::SolidId({1, 1, 0}, 1);
    box.origin_mm = {0, -150, 2380};
    box.half_mm = {2000, 500, 2000};
    return box;
}

body::BodyKey Key(std::uint64_t id) {
    return {body::BodyKind::Avatar, id, 0};
}

body::BodyState Initial(const body::BodyKey& key, std::array<std::int64_t, 3> at) {
    body::BodyState state;
    state.key = key;
    state.session_epoch = kSessionEpoch;
    state.control_epoch = kControlEpoch;
    state.position_mm = at;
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

// How a body walks on tick `tick` (1-based); a plain walk forward by default.
using Walk = std::function<std::int16_t(std::uint64_t tick)>;

struct Spec {
    body::BodyKey key;
    std::array<std::int64_t, 3> at{};
    Walk walk = [](std::uint64_t) {
        return body::kAxisMax;
    };
};

body::BodyRegistry Build(const std::vector<Spec>& specs, std::uint64_t ticks) {
    body::BodyRegistry registry;
    for (const Spec& spec : specs) {
        body::BodyEntry entry(Initial(spec.key, spec.at), Standing());
        for (std::uint64_t tick = 1; tick <= ticks; ++tick) {
            EXPECT_EQ(entry.ledger.Admit(Command(spec.key, tick, spec.walk(tick))).status,
                      body::AdmitStatus::Accepted);
        }
        EXPECT_TRUE(registry.Add(std::move(entry)));
    }
    return registry;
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

const body::BodyOutcome* OutcomeOf(const body::BodyStepResult& result, const body::BodyKey& key) {
    for (const body::BodyOutcome& outcome : result.outcomes) {
        if (outcome.key == key) {
            return &outcome;
        }
    }
    return nullptr;
}

const body::BodyState& StateOf(const body::BodyRegistry& registry, const body::BodyKey& key) {
    const body::BodyEntry* entry = registry.Find(key);
    EXPECT_NE(entry, nullptr);
    static const body::BodyState empty;
    return entry != nullptr ? entry->ledger.state() : empty;
}

// What takes one body's budget away on its own, decided by the gather hook.
enum class Injected : std::uint8_t {
    None,
    GatherRefused,  // UnknownGeometry
    GatherOverflow, // CandidateOverflow
    PassBudget,
    CastBudget,
    ProbeBudget,
    RangeOverflow, // the tick's end lies outside the world: ArithmeticOverflow
};

struct Plan {
    body::BodyKey victim = Key(20);
    Injected kind = Injected::None;
    // The first and last tick the fault applies on.
    std::uint64_t from = 1;
    std::uint64_t until = 1000;
    std::optional<body::SweepFault> posture;
};

body::SweepFault Exhaust(body::WorkCounter& counter, std::uint32_t limit) {
    while (body::WorkBudget::take(counter, limit)) {}
    return body::SweepFault::None;
}

body::StepHooks HooksFor(const Plan& plan, const std::uint64_t& tick) {
    body::StepHooks hooks;
    hooks.candidates = [&plan, &tick](const body::BodyKey& key,
                                      const body::BodyState&,
                                      body::CandidateSet& set,
                                      body::WorkBudget& budget) {
        const bool hit = key == plan.victim && tick >= plan.from && tick <= plan.until;
        if (hit && plan.kind == Injected::GatherRefused)
            return body::SweepFault::UnknownGeometry;
        if (hit && plan.kind == Injected::GatherOverflow)
            return body::SweepFault::CandidateOverflow;
        if (const auto f = body::AddCandidate(set, Slab(), budget); f != body::SweepFault::None)
            return f;
        if (hit && plan.kind == Injected::PassBudget)
            return Exhaust(budget.passes, body::kSweepPassBudget);
        if (hit && plan.kind == Injected::CastBudget)
            return Exhaust(budget.casts, body::kSweepCastBudget);
        if (plan.kind == Injected::ProbeBudget && key == plan.victim) {
            if (const auto f = body::AddCandidate(set, Kerb(), budget); f != body::SweepFault::None)
                return f;
        }
        if (hit && plan.kind == Injected::ProbeBudget)
            return Exhaust(budget.probes, body::kSweepProbeBudget);
        return body::SweepFault::None;
    };
    if (plan.posture) {
        hooks.posture = [&plan, &tick](const body::DecideInput& input,
                                       body::BodyState& proposed,
                                       body::SweepShapeSet& shapes,
                                       const body::CandidateSet&,
                                       body::WorkBudget&) {
            if (input.key != plan.victim || tick < plan.from || tick > plan.until)
                return body::SweepFault::None;
            // A half-finished change: the hook wrote before it faulted.
            proposed.pitch = 12345;
            shapes.count = 0;
            return *plan.posture;
        };
    }
    return hooks;
}

// The victim stands at the edge of the world for the overflow fault.
constexpr std::int64_t kEdge = (std::int64_t{1} << 40) - 40;

std::array<std::int64_t, 3> VictimStart(Injected kind) {
    return kind == Injected::RangeOverflow ? std::array<std::int64_t, 3>{0, 0, kEdge}
                                           : std::array<std::int64_t, 3>{0, 0, 0};
}

std::vector<Spec> Roster(Injected kind) {
    // Three walkers, far apart, healthy except for the one the plan names.
    return {{Key(10), {-20000, 0, 0}}, {Key(20), VictimStart(kind)}, {Key(30), {0, 0, 20000}}};
}

struct Kind {
    Injected kind;
    body::SweepFault fault;
    const char* name;
    bool every_tick = false; // the fault is the body's position, not a hook
};

const std::vector<Kind>& Kinds() {
    static const std::vector<Kind> kinds = {
        {Injected::GatherRefused, body::SweepFault::UnknownGeometry, "GatherRefused"},
        {Injected::GatherOverflow, body::SweepFault::CandidateOverflow, "GatherOverflow"},
        {Injected::PassBudget, body::SweepFault::PassBudget, "PassBudget"},
        {Injected::CastBudget, body::SweepFault::CastBudget, "CastBudget"},
        {Injected::ProbeBudget, body::SweepFault::ProbeBudget, "ProbeBudget"},
        {Injected::RangeOverflow, body::SweepFault::ArithmeticOverflow, "RangeOverflow", true},
    };
    return kinds;
}

// ----- one faulting body, others healthy -----------------------------------------

TEST(BodyStepIsolation, OneFaultingBodyNeverBlocksTheOthers) {
    for (const Kind& k : Kinds()) {
        SCOPED_TRACE(k.name);
        Plan plan;
        plan.kind = k.kind;
        plan.from = 2;
        plan.until = 3;
        const auto specs = Roster(k.kind);
        constexpr std::uint64_t kTicks = 5;
        body::BodyRegistry registry = Build(specs, kTicks);
        // The healthy bodies stepped alone, with no fault anywhere, are the reference.
        std::map<std::uint64_t, body::BodyRegistry> alone;
        for (const Spec& spec : specs)
            alone.emplace(spec.key.id, Build({spec}, kTicks));

        std::uint64_t tick = 0;
        const Plan none;
        for (tick = 1; tick <= kTicks; ++tick) {
            SCOPED_TRACE("tick " + std::to_string(tick));
            const body::BodyState before = StateOf(registry, plan.victim);
            const body::BodyStepResult result =
                body::StepBodies(registry, tick, HooksFor(plan, tick));
            const bool faulty = k.every_tick || (tick >= plan.from && tick <= plan.until);
            ASSERT_EQ(result.status, body::StepStatus::Published) << "one body stalled the world";
            ASSERT_EQ(result.published.size(), specs.size());
            EXPECT_EQ(result.isolated, faulty ? 1U : 0U);

            for (const Spec& spec : specs) {
                const body::BodyOutcome* outcome = OutcomeOf(result, spec.key);
                ASSERT_NE(outcome, nullptr);
                EXPECT_EQ(outcome->disposition, body::BodyDisposition::Published);
                const bool victim = spec.key == plan.victim;
                if (victim && faulty) {
                    EXPECT_EQ(outcome->fault, k.fault);
                    EXPECT_NE(outcome->isolation, body::Isolation::None);
                } else {
                    EXPECT_EQ(outcome->fault, body::SweepFault::None);
                    EXPECT_EQ(outcome->isolation, body::Isolation::None);
                }
                // Every ledger advances exactly once, the victim's included.
                EXPECT_EQ(StateOf(registry, spec.key).tick, tick);
                if (victim)
                    continue;
                const body::BodyStepResult reference =
                    body::StepBodies(alone.at(spec.key.id), tick, HooksFor(none, tick));
                ASSERT_EQ(reference.status, body::StepStatus::Published);
                EXPECT_EQ(PublicationOf(result, spec.key)->state, reference.published[0].state)
                    << "a healthy body must publish what it publishes alone";
                EXPECT_EQ(PublicationOf(result, spec.key)->state_hash,
                          reference.published[0].state_hash);
            }
            if (!faulty)
                continue;
            const body::BodyState& after = StateOf(registry, plan.victim);
            const auto* outcome = OutcomeOf(result, plan.victim);
            if (outcome->isolation == body::Isolation::Held ||
                outcome->isolation == body::Isolation::Unproven) {
                EXPECT_EQ(after.stamina, before.stamina);
                EXPECT_EQ(PublicationOf(result, plan.victim)->stamina_cost, 0U);
                EXPECT_EQ(after.position_mm, before.position_mm);
                EXPECT_EQ(after.velocity_mm_s, (std::array<std::int32_t, 3>{0, 0, 0}));
            } else {
                EXPECT_EQ(after.stamina, before.stamina - 3U);
                EXPECT_EQ(PublicationOf(result, plan.victim)->stamina_cost, 3U);
            }
        }
    }
}

TEST(BodyStepIsolation, TheIsolatedBodyWalksFreeAgain) {
    for (const Kind& k : Kinds()) {
        SCOPED_TRACE(k.name);
        if (k.kind == Injected::RangeOverflow)
            continue; // the position itself is the fault; covered by the walk-back test
        Plan plan;
        plan.kind = k.kind;
        plan.from = 2;
        plan.until = 3;
        body::BodyRegistry registry = Build(Roster(k.kind), 8);
        std::uint64_t tick = 0;
        std::vector<std::int64_t> z;
        for (tick = 1; tick <= 8; ++tick) {
            const auto result = body::StepBodies(registry, tick, HooksFor(plan, tick));
            ASSERT_EQ(result.status, body::StepStatus::Published) << "tick " << tick;
            z.push_back(StateOf(registry, plan.victim).position_mm[2]);
        }
        // Held while the fault lasts, moving again as soon as it is gone, and
        // the same distance per tick as before.
        EXPECT_GT(z[0], 0);
        EXPECT_EQ(z[1], z[0]) << "held at tick 2";
        EXPECT_EQ(z[2], z[0]) << "held at tick 3";
        EXPECT_GT(z[3], z[2]) << "walks out at tick 4";
        EXPECT_GT(z[4], z[3]);
    }
}

TEST(BodyStepIsolation, RosterOrderDoesNotChangeTheResult) {
    for (const Kind& k : Kinds()) {
        SCOPED_TRACE(k.name);
        Plan plan;
        plan.kind = k.kind;
        plan.from = 2;
        plan.until = 3;
        auto forward = Roster(k.kind);
        auto reversed = forward;
        std::reverse(reversed.begin(), reversed.end());
        auto rotated = forward;
        std::rotate(rotated.begin(), rotated.begin() + 1, rotated.end());
        body::BodyRegistry a = Build(forward, 5);
        body::BodyRegistry b = Build(reversed, 5);
        body::BodyRegistry c = Build(rotated, 5);
        std::uint64_t tick = 0;
        for (tick = 1; tick <= 5; ++tick) {
            const auto ra = body::StepBodies(a, tick, HooksFor(plan, tick));
            const auto rb = body::StepBodies(b, tick, HooksFor(plan, tick));
            const auto rc = body::StepBodies(c, tick, HooksFor(plan, tick));
            ASSERT_EQ(ra.status, body::StepStatus::Published);
            ASSERT_EQ(rb.status, body::StepStatus::Published);
            ASSERT_EQ(rc.status, body::StepStatus::Published);
            EXPECT_EQ(body::HashPublications(ra.published), body::HashPublications(rb.published));
            EXPECT_EQ(body::HashPublications(ra.published), body::HashPublications(rc.published));
            EXPECT_EQ(body::HashRegistry(a), body::HashRegistry(b));
            EXPECT_EQ(body::HashRegistry(a), body::HashRegistry(c));
            EXPECT_EQ(ra.outcomes, rb.outcomes);
            EXPECT_EQ(ra.outcomes, rc.outcomes);
            EXPECT_EQ(ra.isolated, rb.isolated);
        }
    }
}

// A fault before any pass ran: nothing was swept, so the body ends the tick on
// its start pose, proven free there.
TEST(BodyStepIsolation, AFaultBeforeAnyPassHoldsTheBodyWhereItBegan) {
    Plan plan;
    plan.kind = Injected::PassBudget;
    plan.from = 1;
    plan.until = 1;
    body::BodyRegistry registry = Build(Roster(plan.kind), 2);
    std::uint64_t tick = 1;
    const auto result = body::StepBodies(registry, tick, HooksFor(plan, tick));
    ASSERT_EQ(result.status, body::StepStatus::Published);
    const auto* outcome = OutcomeOf(result, plan.victim);
    ASSERT_NE(outcome, nullptr);
    // No pass ran: the pose is the start pose, proven free on the slab.
    EXPECT_EQ(outcome->isolation, body::Isolation::Held);
    EXPECT_EQ(StateOf(registry, plan.victim).position_mm, (std::array<std::int64_t, 3>{0, 0, 0}));
}

// A host that owns module state but supplies no checkpoint cannot start the step
// over, so a motion fault holds or rolls back only that body in place and the
// step still publishes.
TEST(BodyStepIsolation, AMotionFaultWithModulesButNoCheckpointStillIsolatesTheBody) {
    for (const bool posture_fault : {false, true}) {
        SCOPED_TRACE(posture_fault ? "posture" : "passes");
        Plan plan;
        plan.from = plan.until = 2;
        if (posture_fault)
            plan.posture = body::SweepFault::CastBudget;
        else
            plan.kind = Injected::PassBudget;
        body::BodyRegistry registry = Build(Roster(plan.kind), 3);
        std::uint64_t tick = 1;
        const auto arm = [&] {
            auto hooks = HooksFor(plan, tick);
            hooks.decide_modules =
                [](const body::DecideInput& input, body::BodyState&, body::Decision& decision) {
                    decision = body::DefaultDecision(input);
                    return body::SweepFault::None;
                };
            return hooks;
        };
        ASSERT_EQ(body::StepBodies(registry, tick, arm()).status, body::StepStatus::Published);
        const auto begin = StateOf(registry, plan.victim).position_mm;
        tick = 2;
        const auto result = body::StepBodies(registry, tick, arm());
        ASSERT_EQ(result.status, body::StepStatus::Published);
        EXPECT_EQ(result.isolated, 1U);
        const auto* outcome = OutcomeOf(result, plan.victim);
        ASSERT_NE(outcome, nullptr);
        EXPECT_EQ(outcome->isolation,
                  posture_fault ? body::Isolation::Rolled : body::Isolation::Held);
        EXPECT_EQ(StateOf(registry, plan.victim).tick, 2U);
        if (!posture_fault) {
            EXPECT_EQ(StateOf(registry, plan.victim).position_mm, begin);
        }
    }
}

// ----- a crowd that exhausts the pair budget -------------------------------------

TEST(BodyStepIsolation, ACrowdIsHeldAndTheRestOfTheWorldMoves) {
    // Fourteen bodies on one spot: 91 overlapping pairs against a budget of 64.
    std::vector<Spec> specs;
    for (std::uint64_t id = 100; id < 114; ++id)
        specs.push_back({Key(id), {static_cast<std::int64_t>(id - 100) * 20, 0, 0}});
    specs.push_back({Key(5), {30000, 0, 0}});
    specs.push_back({Key(6), {-30000, 0, 0}});
    body::BodyRegistry registry = Build(specs, 3);
    std::vector<Spec> backwards(specs.rbegin(), specs.rend());
    body::BodyRegistry order = Build(backwards, 3);
    Plan none;
    std::uint64_t tick = 0;
    for (tick = 1; tick <= 3; ++tick) {
        const auto result = body::StepBodies(registry, tick, HooksFor(none, tick));
        const auto other = body::StepBodies(order, tick, HooksFor(none, tick));
        ASSERT_EQ(result.status, body::StepStatus::Published) << "a crowd stalled the world";
        ASSERT_EQ(other.status, body::StepStatus::Published);
        EXPECT_EQ(body::HashPublications(result.published),
                  body::HashPublications(other.published));
        EXPECT_EQ(result.outcomes, other.outcomes);
        EXPECT_EQ(result.isolated, 14U);
        for (const Spec& spec : specs) {
            const auto* outcome = OutcomeOf(result, spec.key);
            ASSERT_NE(outcome, nullptr);
            const bool crowd = spec.key.id >= 100;
            EXPECT_EQ(outcome->fault,
                      crowd ? body::SweepFault::PairBudget : body::SweepFault::None);
            EXPECT_NE(outcome->isolation == body::Isolation::None, crowd);
            EXPECT_EQ(StateOf(registry, spec.key).tick, tick);
        }
        // The two walkers outside the crowd keep walking.
        EXPECT_GT(StateOf(registry, Key(5)).position_mm[2],
                  static_cast<std::int64_t>(tick - 1) * 10);
    }
}

TEST(BodyStepIsolation, AWorldWhoseEveryGatherIsRefusedStillPublishes) {
    const std::vector<Spec> specs = Roster(Injected::None);
    body::BodyRegistry registry = Build(specs, 2);
    body::StepHooks gone;
    gone.candidates =
        [](const body::BodyKey&, const body::BodyState&, body::CandidateSet&, body::WorkBudget&) {
            return body::SweepFault::UnknownGeometry;
        };
    const body::BodyRegistry before = Build(specs, 2);
    const auto result = body::StepBodies(registry, 1, gone);
    ASSERT_EQ(result.status, body::StepStatus::Published);
    EXPECT_EQ(result.isolated, specs.size());
    for (const Spec& spec : specs) {
        const auto* outcome = OutcomeOf(result, spec.key);
        ASSERT_NE(outcome, nullptr);
        EXPECT_EQ(outcome->fault, body::SweepFault::UnknownGeometry);
        EXPECT_EQ(outcome->isolation, body::Isolation::Unproven);
        EXPECT_EQ(StateOf(registry, spec.key).tick, 1U);
        EXPECT_EQ(StateOf(registry, spec.key).position_mm, StateOf(before, spec.key).position_mm);
    }
    // The ledger moved once: the next tick is due, not this one again.
    EXPECT_EQ(body::StepBodies(registry, 1, gone).status, body::StepStatus::Idle);
}

// ----- the posture hook ----------------------------------------------------------

TEST(BodyStepIsolation, APostureFaultRollsOnlyThatBodyBack) {
    Plan plan;
    plan.posture = body::SweepFault::CastBudget;
    plan.from = 2;
    plan.until = 2;
    const auto specs = Roster(Injected::None);
    body::BodyRegistry registry = Build(specs, 3);
    std::uint64_t tick = 1;
    ASSERT_EQ(body::StepBodies(registry, tick, HooksFor(plan, tick)).status,
              body::StepStatus::Published);
    const body::BodyState first = StateOf(registry, plan.victim);
    const std::size_t shapes = registry.Find(plan.victim)->shapes.count;
    tick = 2;
    const auto result = body::StepBodies(registry, tick, HooksFor(plan, tick));
    ASSERT_EQ(result.status, body::StepStatus::Published);
    EXPECT_EQ(result.isolated, 1U);
    const auto* outcome = OutcomeOf(result, plan.victim);
    ASSERT_NE(outcome, nullptr);
    EXPECT_EQ(outcome->isolation, body::Isolation::Rolled);
    EXPECT_EQ(outcome->fault, body::SweepFault::CastBudget);
    // The half-written posture is gone; the swept pose and the shapes stand.
    const body::BodyState& second = StateOf(registry, plan.victim);
    EXPECT_NE(second.pitch, 12345);
    EXPECT_EQ(registry.Find(plan.victim)->shapes.count, shapes);
    EXPECT_GT(second.position_mm[2], first.position_mm[2]);
    EXPECT_EQ(second.tick, 2U);
    tick = 3;
    EXPECT_EQ(body::StepBodies(registry, tick, HooksFor(plan, tick)).isolated, 0U);
}

// ----- faults of shared state still refuse ---------------------------------------

TEST(BodyStepIsolation, SharedStateFaultsStillRefuseTheStep) {
    const Plan none;
    std::uint64_t tick = 1;
    const auto refuses = [&](const auto& arm, body::RefusalReason reason) {
        body::BodyRegistry registry = Build(Roster(Injected::None), 2);
        const std::uint64_t before = body::HashRegistry(registry);
        body::StepHooks hooks = HooksFor(none, tick);
        arm(hooks);
        const auto result = body::StepBodies(registry, tick, hooks);
        EXPECT_EQ(result.status, body::StepStatus::Refused);
        EXPECT_EQ(result.reason, reason);
        EXPECT_TRUE(result.published.empty());
        EXPECT_EQ(body::HashRegistry(registry), before) << "a refused step changes nothing";
    };
    refuses(
        [](body::StepHooks& hooks) {
            hooks.settle = [](const body::BodyKey& key, const body::BodyState&) {
                return key.id != 20;
            };
        },
        body::RefusalReason::Settle);
    refuses(
        [](body::StepHooks& hooks) {
            hooks.decide_modules = [](const body::DecideInput& input,
                                      body::BodyState&,
                                      body::Decision&) {
                return input.key.id == 20 ? body::SweepFault::CastBudget : body::SweepFault::None;
            };
        },
        body::RefusalReason::Sweep);
    refuses(
        [](body::StepHooks& hooks) {
            hooks.attachments = [](body::BodyState& state, body::SweepShapeSet&) {
                return state.key.id == 20 ? body::SweepFault::CastBudget : body::SweepFault::None;
            };
        },
        body::RefusalReason::Sweep);
}

// ----- a leaning plane and a neighbour (the captured case of #2977) -----------------

// A square of leaning ground around `through`, as two terrain faces. The plane's
// Q15 normal is (6713, 31814, -4072); `turns` rotates the whole arrangement by
// quarter turns about the vertical through `through`.
struct Rot {
    int turns = 0;
    [[nodiscard]] std::array<std::int64_t, 2> operator()(std::int64_t x, std::int64_t z) const {
        std::array<std::int64_t, 2> p{x, z};
        for (int i = 0; i < ((turns % 4) + 4) % 4; ++i)
            p = {-p[1], p[0]};
        return p;
    }
};

constexpr std::int64_t kNx = 6713;
constexpr std::int64_t kNy = 31814;
constexpr std::int64_t kNz = -4072;
constexpr std::array<std::int64_t, 3> kThrough{111942, 5720, 104298};

std::int64_t SurfaceY(Rot rot, std::int64_t dx, std::int64_t dz) {
    // Undo the rotation to read the unrotated plane.
    Rot back{(4 - rot.turns % 4) % 4};
    const auto p = back(dx, dz);
    const std::int64_t num = kNx * p[0] + kNz * p[1];
    return kThrough[1] - (num >= 0 ? (num + kNy / 2) / kNy : -((-num + kNy / 2) / kNy));
}

std::vector<body::SweepCandidate> Plane(Rot rot) {
    constexpr std::int64_t kHalf = 6000;
    const auto vertex = [&](std::int64_t dx, std::int64_t dz) {
        const auto r = rot(dx, dz);
        return body::Vec3i{kThrough[0] + r[0], SurfaceY(rot, r[0], r[1]), kThrough[2] + r[1]};
    };
    const auto face = [&](std::uint16_t cell,
                          std::int64_t ax,
                          std::int64_t az,
                          std::int64_t px,
                          std::int64_t pz,
                          std::int64_t qx,
                          std::int64_t qz) {
        const body::Vec3i a = vertex(ax, az);
        const body::Vec3i p = vertex(px, pz);
        const body::Vec3i q = vertex(qx, qz);
        body::SweepCandidate tri;
        tri.kind = body::CandidateKind::Triangle;
        tri.priority = body::Obstruction::Terrain;
        tri.target.kind = body::CandidateKind::Triangle;
        tri.target.geometry = {.kind = body::GeometryKind::TerrainFace,
                               .face = 0,
                               .cell = cell,
                               .generation = 1,
                               .subshape = 0,
                               .primary = 7};
        tri.origin_mm = {a.x, a.y, a.z};
        tri.p = p - a;
        tri.q = q - a;
        return tri;
    };
    // A rotation keeps the winding, so the normals face up in every turn.
    return {face(1, -kHalf, -kHalf, -kHalf, kHalf, kHalf, -kHalf),
            face(2, kHalf, kHalf, kHalf, -kHalf, -kHalf, kHalf)};
}

struct Slope {
    Rot rot;
    // Offsets from `kThrough` in the unrotated frame.
    std::array<std::int64_t, 2> victim{32, -20};
    std::array<std::int64_t, 2> peer{-556, 105};
    std::int64_t lift = 3;
    std::array<std::int32_t, 2> victim_v{-137, 953}; // mm/s, x and z
    std::array<std::int32_t, 2> peer_v{5400, 0};     // mm/s toward the victim
    std::uint64_t peer_until = 1000;                 // the neighbour stands still after this tick
    bool reversed = false;
};

std::array<std::int64_t, 3> Place(const Slope& s, std::array<std::int64_t, 2> offset, int lift) {
    const auto r = s.rot(offset[0], offset[1]);
    return {kThrough[0] + r[0], SurfaceY(s.rot, r[0], r[1]) + lift, kThrough[2] + r[1]};
}

std::array<std::int32_t, 3> Velocity(const Slope& s, std::array<std::int32_t, 2> v) {
    const auto r = s.rot(v[0], v[1]);
    return {static_cast<std::int32_t>(r[0]), 0, static_cast<std::int32_t>(r[1])};
}

// Tick 1 settles both bodies on the ground; from tick 2 the victim walks into
// the neighbour, who walks toward it until tick `peer_until` and then stands.
struct SlopeTick {
    std::uint64_t tick = 0;
    body::StepStatus status = body::StepStatus::Idle;
    unsigned isolated = 0;
    body::SweepFault fault = body::SweepFault::None;   // the victim's
    body::Isolation isolation = body::Isolation::None; // the victim's
    body::SweepFault peer_fault = body::SweepFault::None;
    std::array<std::int64_t, 3> victim{};
    std::array<std::int64_t, 3> peer{};
    std::uint64_t victim_tick = 0;
    std::uint64_t peer_tick = 0;
    std::uint64_t hash = 0;
    std::uint64_t registry_hash = 0;
};

std::vector<SlopeTick> RunSlope(const Slope& s, std::uint64_t ticks = 2) {
    const body::BodyKey a = Key(67);
    const body::BodyKey b = Key(68);
    std::vector<Spec> specs = {{a, Place(s, s.peer, 0)},
                               {b, Place(s, s.victim, static_cast<int>(s.lift))}};
    if (s.reversed)
        std::reverse(specs.begin(), specs.end());
    body::BodyRegistry registry = Build(specs, ticks + 4);
    const auto plane = Plane(s.rot);
    std::uint64_t tick = 0;
    body::StepHooks hooks;
    hooks.candidates = [&](const body::BodyKey&,
                           const body::BodyState&,
                           body::CandidateSet& set,
                           body::WorkBudget& budget) {
        for (const auto& c : plane)
            if (const auto f = body::AddCandidate(set, c, budget); f != body::SweepFault::None)
                return f;
        return body::SweepFault::None;
    };
    hooks.decide = [&](const body::DecideInput& input) {
        body::Decision d;
        d.pitch = input.previous.pitch;
        if (tick >= 2) {
            const bool peer = input.key == a;
            if (!peer || tick <= s.peer_until)
                d.velocity_mm_s = Velocity(s, peer ? s.peer_v : s.victim_v);
        }
        return d;
    };
    std::vector<SlopeTick> out;
    for (tick = 1; tick <= ticks; ++tick) {
        const body::BodyStepResult result = body::StepBodies(registry, tick, hooks);
        SlopeTick t;
        t.tick = tick;
        t.status = result.status;
        t.isolated = result.isolated;
        if (const auto* o = OutcomeOf(result, b)) {
            t.fault = o->fault;
            t.isolation = o->isolation;
        }
        if (const auto* o = OutcomeOf(result, a))
            t.peer_fault = o->fault;
        t.victim = StateOf(registry, b).position_mm;
        t.peer = StateOf(registry, a).position_mm;
        t.victim_tick = StateOf(registry, b).tick;
        t.peer_tick = StateOf(registry, a).tick;
        t.hash = body::HashPublications(result.published);
        t.registry_hash = body::HashRegistry(registry);
        out.push_back(t);
        if (result.status != body::StepStatus::Published)
            break;
    }
    return out;
}

// The captured case of #2977: a player walking up a leaning plane while another
// player's body closes on it. The captured start was 12 mm above the plane.
// Only the plane's normal, the victim's wanted velocity and the contacts of the
// refused tick were captured; the neighbour's position and velocity were not, so
// these runs reproduce the same fault (a pass budget spent next to a neighbour
// on this slope), not the captured numbers.
TEST(BodyStepIsolation, ASlopeAndANeighbourDoNotStallTheWorld) {
    unsigned isolated_runs = 0;
    for (int turns = 0; turns < 4; ++turns)
        for (int peer_v : {2000, 5400})
            for (int dist : {-600, -650}) {
                Slope s;
                s.rot = {turns};
                s.lift = 12;
                s.peer_v = {peer_v, 0};
                s.peer = {dist, 105};
                SCOPED_TRACE("turns " + std::to_string(turns) + " peer_v " +
                             std::to_string(peer_v) + " dist " + std::to_string(dist));
                const auto run = RunSlope(s);
                ASSERT_EQ(run.size(), 2U);
                const SlopeTick& t = run.back();
                ASSERT_EQ(t.status, body::StepStatus::Published) << "one body stalled the world";
                EXPECT_EQ(t.victim_tick, 2U) << "the faulted ledger advances exactly once";
                EXPECT_EQ(t.peer_tick, 2U);
                EXPECT_EQ(t.peer_fault, body::SweepFault::None)
                    << "the healthy neighbour never faults";
                if (t.isolation != body::Isolation::None) {
                    EXPECT_EQ(t.fault, body::SweepFault::PassBudget);
                    EXPECT_EQ(t.isolated, 1U);
                    ++isolated_runs;
                } else {
                    EXPECT_EQ(t.fault, body::SweepFault::None);
                }
                // A neighbour closing at speed does fault the victim, in every turn.
                if (peer_v == 5400) {
                    EXPECT_EQ(t.fault, body::SweepFault::PassBudget);
                }
            }
    EXPECT_GT(isolated_runs, 0U)
        << "the slope no longer exhausts the pass budget: the test lost its subject";
}

TEST(BodyStepIsolation, ASlopeResultDoesNotDependOnTheRosterOrder) {
    for (int turns = 0; turns < 4; ++turns)
        for (int peer_v : {2000, 5400})
            for (int dist : {-540, -600, -650}) {
                Slope s;
                s.rot = {turns};
                s.lift = 12;
                s.peer_v = {peer_v, 0};
                s.peer = {dist, 105};
                SCOPED_TRACE("turns " + std::to_string(turns) + " peer_v " +
                             std::to_string(peer_v) + " dist " + std::to_string(dist));
                Slope r = s;
                r.reversed = true;
                const auto forward = RunSlope(s, 3);
                const auto reversed = RunSlope(r, 3);
                ASSERT_EQ(forward.size(), reversed.size());
                for (std::size_t i = 0; i < forward.size(); ++i) {
                    EXPECT_EQ(forward[i].status, body::StepStatus::Published);
                    EXPECT_EQ(forward[i].hash, reversed[i].hash);
                    EXPECT_EQ(forward[i].registry_hash, reversed[i].registry_hash);
                    EXPECT_EQ(forward[i].isolation, reversed[i].isolation);
                    EXPECT_EQ(forward[i].fault, reversed[i].fault);
                }
            }
}

// After the neighbour stands still the isolated player walks out again, on every
// turn, and the fault is gone.
TEST(BodyStepIsolation, ASlopePlayerWalksOutAgainOnTheFollowingTicks) {
    for (int turns = 0; turns < 4; ++turns) {
        Slope s;
        s.rot = {turns};
        s.lift = 12;
        s.peer_v = {5400, 0};
        s.peer = {-600, 105};
        s.peer_until = 2;
        SCOPED_TRACE("turns " + std::to_string(turns));
        const auto run = RunSlope(s, 8);
        ASSERT_EQ(run.size(), 8U);
        for (const SlopeTick& t : run) {
            ASSERT_EQ(t.status, body::StepStatus::Published) << "tick " << t.tick;
            EXPECT_EQ(t.victim_tick, t.tick);
            EXPECT_EQ(t.peer_tick, t.tick);
        }
        ASSERT_NE(run[1].isolation, body::Isolation::None) << "tick 2 must isolate the victim";
        // It moves again within a few ticks (never stuck on its start) ...
        bool moved = false;
        for (std::size_t i = 2; i < run.size(); ++i)
            moved |= run[i].victim != run[1].victim;
        EXPECT_TRUE(moved) << "the isolated player never walked out";
        // ... and by the end it is not faulting any more.
        EXPECT_EQ(run.back().isolated, 0U);
        EXPECT_EQ(run.back().fault, body::SweepFault::None);
    }
}

// ----- the host and the prediction reach the same result --------------------------

constexpr body::BodyKey kPredOwner{body::BodyKind::Avatar, 7, 2};
constexpr body::BodyKey kPredOther{body::BodyKind::Avatar, 8, 2};
constexpr std::uint32_t kPredProfileEpoch = 3;

body::BodyRegistry PredGroup(std::array<std::int64_t, 3> owner_at,
                             std::array<std::int64_t, 3> other_at) {
    body::BodyRegistry group;
    for (const auto& [key, at] :
         {std::pair{kPredOwner, owner_at}, std::pair{kPredOther, other_at}}) {
        body::BodyEntry entry(Initial(key, at), Standing());
        EXPECT_TRUE(group.Add(std::move(entry)));
    }
    return group;
}

// A proxy that fills the candidate budget: the neighbour's own candidates no
// longer fit, so the pair phase faults on the owner with CandidateOverflow.
net::BodyPredictionProxy FullProxy(std::uint64_t) {
    net::BodyPredictionProxy proxy;
    proxy.revision = {19, 23, 29};
    proxy.candidates.push_back(Slab());
    for (std::size_t i = 1; proxy.candidates.size() < body::kSweepCandidateBudget; ++i) {
        body::SweepCandidate far = Kerb();
        far.target.geometry = body::detail::SolidId({1, 1, 0}, static_cast<std::uint16_t>(10 + i));
        far.origin_mm = {900000 + static_cast<std::int64_t>(i) * 5000, -150, 0};
        far.half_mm = {1000, 500, 1000};
        proxy.candidates.push_back(far);
    }
    return proxy;
}

TEST(BodyStepIsolation, PeerOverflowNamesPairsUnlessAnEarlierAttachmentFaultWon) {
    for (const bool attachment : {false, true}) {
        SCOPED_TRACE(attachment);
        auto roster = PredGroup({0, 0, 0}, {0, 0, 700});
        const auto command = Command(kPredOwner, 1, body::kAxisMax);
        ASSERT_EQ(roster.Find(kPredOwner)->ledger.Admit(command).status,
                  body::AdmitStatus::Accepted);
        body::StepHooks hooks;
        hooks.checkpoint = [](const body::BodyKey&) {
            return [] {
            };
        };
        bool overflow = !attachment;
        hooks.decide = [&](const body::DecideInput& in) {
            if (in.key == kPredOwner)
                overflow = !attachment || in.drop_attachments;
            return body::DefaultDecision(in);
        };
        hooks.candidates = [&](const body::BodyKey& key,
                               const body::BodyState&,
                               body::CandidateSet& candidates,
                               body::WorkBudget& budget) {
            const auto result = body::AddCandidate(candidates, Slab(), budget);
            if (overflow && key == kPredOwner)
                budget.candidates.accepted = body::kSweepCandidateBudget;
            return result;
        };
        hooks.attachments = [attachment](body::BodyState& state, body::SweepShapeSet&) {
            return attachment && state.key == kPredOwner ? body::SweepFault::BadShape
                                                         : body::SweepFault::None;
        };
        const auto step = body::StepBodies(roster, 1, hooks);
        ASSERT_EQ(step.status, body::StepStatus::Published);
        const auto at = std::ranges::find(step.outcomes, kPredOwner, &body::BodyOutcome::key);
        ASSERT_NE(at, step.outcomes.end());
        EXPECT_EQ(step.restarts, attachment ? 1U : 0U);
        EXPECT_EQ(at->fault,
                  attachment ? body::SweepFault::BadShape : body::SweepFault::CandidateOverflow);
        EXPECT_EQ(at->cause, attachment ? body::RefusalReason::Sweep : body::RefusalReason::Pairs);
    }
}

TEST(BodyStepIsolation, TheHostAndThePredictionEndAFaultedTickTheSameWay) {
    // The owner walks +z at the other body, 700 mm ahead, on a full proxy.
    const auto owner_at = std::array<std::int64_t, 3>{0, 0, 0};
    const auto other_at = std::array<std::int64_t, 3>{0, 0, 700};
    net::BodyPrediction prediction(
        PredGroup(owner_at, other_at), kPredOwner, kPredProfileEpoch, FullProxy);
    body::BodyRegistry host = PredGroup(owner_at, other_at);
    unsigned isolated = 0;
    for (std::uint64_t tick = 1; tick <= 6; ++tick) {
        SCOPED_TRACE("tick " + std::to_string(tick));
        body::BodyIntentV1 command = Command(kPredOwner, tick, body::kAxisMax);
        ASSERT_EQ(host.Find(kPredOwner)->ledger.Admit(command).status, body::AdmitStatus::Accepted);
        const auto proxy = FullProxy(tick);
        body::StepHooks hooks;
        hooks.candidates = [&](const body::BodyKey&,
                               const body::BodyState& proposed,
                               body::CandidateSet& set,
                               body::WorkBudget& budget) {
            return proxy.Gather(proposed, set, budget);
        };
        const auto result = body::StepBodies(host, tick, hooks);
        ASSERT_EQ(result.status, body::StepStatus::Published) << "the host stalled";
        isolated += result.isolated;
        EXPECT_EQ(prediction.RecordInput(command), net::PredictionStatus::Predicted);
        for (const body::BodyKey& key : {kPredOwner, kPredOther}) {
            const auto& predicted = prediction.group().Find(key)->ledger.state();
            const auto& hosted = host.Find(key)->ledger.state();
            EXPECT_EQ(predicted.position_mm, hosted.position_mm);
            EXPECT_EQ(predicted.velocity_mm_s, hosted.velocity_mm_s);
            EXPECT_EQ(predicted.stamina, hosted.stamina);
            EXPECT_EQ(predicted.tick, hosted.tick);
        }
    }
    EXPECT_GT(isolated, 0U)
        << "the full proxy no longer isolates the owner: the test lost its subject";
}

// Missing geometry is not a prediction: the host, which has it, moves the body.
TEST(BodyStepIsolation, APredictionWithoutTheSupportingGeometryIsMissingNotRefused) {
    auto group = PredGroup({0, 0, 0}, {0, 0, 20000});
    // The owner stands on a support the proxy does not carry.
    {
        body::BodyEntry* owner = group.Find(kPredOwner);
        body::BodyState state = owner->ledger.state();
        state.support.kind = body::SupportKind::Terrain;
        state.support.support_id = 0x1234;
        owner->ledger = body::IntentLedger(state);
    }
    net::BodyPrediction prediction(
        std::move(group), kPredOwner, kPredProfileEpoch, [](std::uint64_t) {
            return net::BodyPredictionProxy{{19, 23, 29}, {Slab()}};
        });
    EXPECT_EQ(prediction.RecordInput(Command(kPredOwner, 1, body::kAxisMax)),
              net::PredictionStatus::MissingProxy);
}

} // namespace
