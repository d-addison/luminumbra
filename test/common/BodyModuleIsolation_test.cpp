// A fault in one body's modules must never block the others.
//
// Every body publishes once. The faulted body is held where it began, or
// loses just its attachment change or its contact pass. Distant peers must
// publish exactly what they publish when nothing faults. The faulted body
// resumes from the last state it actually committed.
//
// Hand-built candidates only: a flat slab and capsule bodies.

#include "../support/BodyCourse.h"
#include "luminumbra_common/body/BodyCodec.h"
#include "luminumbra_common/body/BodyIntent.h"
#include "luminumbra_common/body/BodyRegistry.h"
#include "luminumbra_common/body/BodyState.h"
#include "luminumbra_common/body/BodyStep.h"
#include "luminumbra_common/body/BodySweep.h"
#include "luminumbra_common/body/IntentLedger.h"
#include "luminumbra_common/net/BodyPrediction.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace {

namespace body = ::luminumbra::body;
namespace net = ::Luminumbra::Net;

constexpr std::uint32_t kSessionEpoch = 7;
constexpr std::uint32_t kControlEpoch = 3;
constexpr std::uint16_t kEffort = 0x3000;
constexpr std::uint16_t kStartStamina = 10000;
constexpr std::uint8_t kBadPosture = 200; // far above kPostureMax: it cannot be encoded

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

body::BodyIntentV1 Command(const body::BodyKey& key, std::uint64_t tick) {
    body::BodyIntentV1 command;
    command.session_epoch = kSessionEpoch;
    command.key = key;
    command.control_epoch = kControlEpoch;
    command.tick = tick;
    command.command_sequence = static_cast<std::uint32_t>(tick);
    command.axes[static_cast<std::size_t>(body::BodyAxis::Forward)] = body::kAxisMax;
    command.pace = 65535;
    command.effort = kEffort;
    return command;
}

struct Spec {
    body::BodyKey key;
    std::array<std::int64_t, 3> at{};
};

body::BodyRegistry Build(const std::vector<Spec>& specs, std::uint64_t ticks) {
    body::BodyRegistry registry;
    for (const Spec& spec : specs) {
        body::BodyEntry entry(Initial(spec.key, spec.at), Standing());
        for (std::uint64_t tick = 1; tick <= ticks; ++tick) {
            EXPECT_EQ(entry.ledger.Admit(Command(spec.key, tick)).status,
                      body::AdmitStatus::Accepted);
        }
        EXPECT_TRUE(registry.Add(std::move(entry)));
    }
    return registry;
}

// Three walkers far apart; the middle one is the victim of every plan.
std::vector<Spec> Roster() {
    return {{Key(10), {-20000, 0, 0}}, {Key(20), {0, 0, 0}}, {Key(30), {0, 0, 20000}}};
}

const body::BodyPublication* PublicationOf(const body::BodyStepResult& result,
                                           const body::BodyKey& key) {
    for (const body::BodyPublication& pub : result.published)
        if (pub.key == key)
            return &pub;
    return nullptr;
}

const body::BodyOutcome* OutcomeOf(const body::BodyStepResult& result, const body::BodyKey& key) {
    for (const body::BodyOutcome& outcome : result.outcomes)
        if (outcome.key == key)
            return &outcome;
    return nullptr;
}

const body::BodyState& StateOf(const body::BodyRegistry& registry, const body::BodyKey& key) {
    const body::BodyEntry* entry = registry.Find(key);
    EXPECT_NE(entry, nullptr);
    static const body::BodyState empty;
    return entry != nullptr ? entry->ledger.state() : empty;
}

// ----- the modules under test --------------------------------------------------------

// What each fault is, and what the step must make of it.
enum class Fault : std::uint8_t {
    Decide,
    Attach,
    Encode,
    Settle,
    Contacts
};

struct Expect {
    Fault fault;
    const char* name;
    body::SweepFault sweep;
    body::RefusalReason cause;
    body::Isolation isolation;
    int victim_calls; // module calls one tick leaves behind for the victim while it faults
};

const std::vector<Expect>& Cases() {
    using body::Isolation;
    using body::RefusalReason;
    using body::SweepFault;
    static const std::vector<Expect> cases = {
        {Fault::Decide, "Decide", SweepFault::CastBudget, RefusalReason::Sweep, Isolation::Held, 0},
        {Fault::Attach,
         "Attach",
         SweepFault::CastBudget,
         RefusalReason::Sweep,
         Isolation::Rolled,
         2},
        {Fault::Encode, "Encode", SweepFault::None, RefusalReason::Encode, Isolation::Held, 0},
        {Fault::Settle, "Settle", SweepFault::None, RefusalReason::Settle, Isolation::Held, 0},
        {Fault::Contacts,
         "Contacts",
         SweepFault::CastBudget,
         RefusalReason::Pairs,
         Isolation::Rolled,
         2},
    };
    return cases;
}

// A module's own state, which no BodyState holds: one counter per body. Every
// hook below counts its calls in it, and the faulting ones write it before they
// fault, as a module that changes its members and then fails does.
struct Modules {
    std::map<std::uint64_t, int> calls;
};

struct Plan {
    body::BodyKey victim = Key(20);
    Fault fault = Fault::Decide;
    std::uint64_t from = 2; // the first and last tick the fault applies on
    std::uint64_t until = 3;
    bool checkpoint = true;
};

bool Active(const Plan& plan, std::uint64_t tick) {
    return tick >= plan.from && tick <= plan.until;
}

body::StepHooks HooksFor(const Plan& plan, const std::uint64_t& tick, Modules& modules) {
    body::StepHooks hooks;
    hooks.candidates = [](const body::BodyKey&,
                          const body::BodyState&,
                          body::CandidateSet& set,
                          body::WorkBudget& budget) {
        return body::AddCandidate(set, Slab(), budget);
    };
    if (plan.checkpoint) {
        hooks.checkpoint = [&modules](const body::BodyKey& key) {
            const int saved = modules.calls[key.id];
            return [&modules, id = key.id, saved] {
                modules.calls[id] = saved;
            };
        };
    }
    hooks.decide_modules = [&plan, &tick, &modules](const body::DecideInput& input,
                                                    body::BodyState& proposed,
                                                    body::Decision& decision) {
        ++modules.calls[input.key.id];
        decision = body::DefaultDecision(input);
        if (input.key != plan.victim || !Active(plan, tick))
            return body::SweepFault::None;
        if (plan.fault == Fault::Decide)
            return body::SweepFault::CastBudget;
        if (plan.fault == Fault::Encode)
            proposed.posture = kBadPosture; // fails to encode when the tick is settled
        return body::SweepFault::None;
    };
    hooks.attachments = [&plan, &tick, &modules](body::BodyState& state,
                                                 body::SweepShapeSet& shapes) {
        ++modules.calls[state.key.id];
        if (state.key != plan.victim || !Active(plan, tick) || plan.fault != Fault::Attach)
            return body::SweepFault::None;
        state.pitch = 12345; // a half-finished change
        shapes.count = 0;
        return body::SweepFault::CastBudget;
    };
    hooks.contacts = [&plan, &tick, &modules](std::span<body::ContactBody> bodies,
                                              body::BodyKey& owner) {
        bool faulted = false;
        for (body::ContactBody& self : bodies) {
            if (self.dropped)
                continue;
            ++modules.calls[self.begin.key.id];
            self.cost += 1;
            self.pending.push_back({tick, self.begin.key, {0, 0, 0}});
            if (self.begin.key != plan.victim || !Active(plan, tick) ||
                plan.fault != Fault::Contacts)
                continue;
            // The victim's pass has already changed its targets when it faults.
            for (body::ContactBody& other : bodies) {
                if (&other == &self)
                    continue;
                other.cost += 5;
                other.pending.push_back({tick, self.begin.key, {1, 0, 0}});
                ++modules.calls[other.begin.key.id];
            }
            owner = self.begin.key;
            faulted = true;
        }
        return faulted ? body::SweepFault::CastBudget : body::SweepFault::None;
    };
    hooks.settle = [&plan, &tick](const body::BodyKey& key, const body::BodyState& state) {
        const bool refused = key == plan.victim && Active(plan, tick) &&
                             plan.fault == Fault::Settle && state.velocity_mm_s[2] != 0;
        return !refused;
    };
    return hooks;
}

// The plan that never faults: the reference every healthy body is compared with.
Plan Quiet(Fault fault) {
    Plan plan;
    plan.fault = fault;
    plan.from = 1;
    plan.until = 0;
    return plan;
}

// ----- one faulting body, others healthy -----------------------------------------

TEST(BodyModuleIsolation, OneBodysModuleFaultNeverBlocksTheOthers) {
    for (const Expect& c : Cases()) {
        SCOPED_TRACE(c.name);
        constexpr std::uint64_t kTicks = 5;
        const Plan plan{.fault = c.fault};
        const Plan quiet = Quiet(c.fault);
        const auto specs = Roster();
        body::BodyRegistry registry = Build(specs, kTicks);
        body::BodyRegistry clean = Build(specs, kTicks);
        // The peers walk uninterrupted. Model the victim separately without
        // injecting faults, so its recovery starts from the expected boundary.
        body::BodyRegistry solo;
        ASSERT_NE(clean.Find(plan.victim), nullptr);
        ASSERT_TRUE(solo.Add(*clean.Find(plan.victim)));
        Modules modules;
        Modules reference_modules;
        Modules solo_modules;
        for (std::uint64_t tick = 1; tick <= kTicks; ++tick) {
            SCOPED_TRACE("tick " + std::to_string(tick));
            const bool faulty = Active(plan, tick);
            const bool held = faulty && c.isolation == body::Isolation::Held;
            const body::BodyState before = StateOf(registry, plan.victim);
            std::map<std::uint64_t, int> calls = modules.calls;
            const auto result = body::StepBodies(registry, tick, HooksFor(plan, tick, modules));
            const auto reference =
                body::StepBodies(clean, tick, HooksFor(quiet, tick, reference_modules));
            ASSERT_EQ(result.status, body::StepStatus::Published) << "one body stalled the world";
            ASSERT_EQ(reference.status, body::StepStatus::Published);
            ASSERT_EQ(reference.isolated, 0U);
            ASSERT_EQ(result.published.size(), specs.size());
            EXPECT_EQ(result.isolated, faulty ? 1U : 0U);
            EXPECT_EQ(result.held, held ? 1U : 0U);

            body::BodyStepResult walk;
            if (held) {
                // Consume the command and last tick's impulse without running motion.
                auto& entry = *solo.Find(plan.victim);
                auto resolved = entry.ledger.Resolve(
                    [](const body::LegalityQuery&) { return body::LegalityVerdict::Start(); });
                resolved.next.velocity_mm_s = {};
                ASSERT_TRUE(entry.ledger.Commit(std::move(resolved)));
                entry.pending.clear();
            } else {
                auto hooks = HooksFor(quiet, tick, solo_modules);
                if (faulty && c.fault == Fault::Contacts)
                    hooks.contacts = {};
                walk = body::StepBodies(solo, tick, hooks);
                ASSERT_EQ(walk.status, body::StepStatus::Published);
                ASSERT_EQ(walk.isolated, 0U);
            }

            for (const Spec& spec : specs) {
                SCOPED_TRACE("body " + std::to_string(spec.key.id));
                const body::BodyOutcome* outcome = OutcomeOf(result, spec.key);
                ASSERT_NE(outcome, nullptr);
                EXPECT_EQ(outcome->disposition, body::BodyDisposition::Published);
                // Every ledger advances exactly once, the victim's included.
                EXPECT_EQ(StateOf(registry, spec.key).tick, tick);
                const bool victim = spec.key == plan.victim;
                const auto* actual = PublicationOf(result, spec.key);
                ASSERT_NE(actual, nullptr);
                EXPECT_TRUE(actual->pair_contacts.empty());
                EXPECT_EQ(StateOf(registry, spec.key), actual->state);
                const auto& expected = victim ? solo : clean;
                EXPECT_EQ(registry.Find(spec.key)->pending, expected.Find(spec.key)->pending)
                    << "what a faulted pass queued onto a target is gone";
                if (victim && held) {
                    const auto& want = StateOf(solo, spec.key);
                    std::vector<std::uint8_t> bytes;
                    ASSERT_TRUE(body::EncodeState(want, bytes).ok());
                    EXPECT_EQ(actual->state, want);
                    EXPECT_EQ(actual->state_hash, body::HashBytes(bytes));
                } else {
                    const auto* want = PublicationOf(victim ? walk : reference, spec.key);
                    ASSERT_NE(want, nullptr);
                    EXPECT_EQ(actual->state, want->state);
                    EXPECT_EQ(actual->state_hash, want->state_hash);
                }
                if (victim && faulty) {
                    EXPECT_EQ(outcome->isolation, c.isolation);
                    EXPECT_EQ(outcome->fault, c.sweep);
                    EXPECT_EQ(outcome->cause, c.cause);
                    EXPECT_EQ(modules.calls[spec.key.id] - calls[spec.key.id], c.victim_calls)
                        << "the modules of the faulted body keep nothing a fault wrote";
                    continue;
                }
                EXPECT_EQ(outcome->isolation, body::Isolation::None);
                EXPECT_EQ(outcome->held_ticks, 0U);
                EXPECT_EQ(modules.calls[spec.key.id] - calls[spec.key.id], 3);
            }
            if (!faulty)
                continue;
            const body::BodyState& after = StateOf(registry, plan.victim);
            if (c.isolation == body::Isolation::Held) {
                // No turn, no motion, no cost: the body ends where it began.
                EXPECT_EQ(after.position_mm, before.position_mm);
                EXPECT_EQ(after.velocity_mm_s, (std::array<std::int32_t, 3>{0, 0, 0}));
                EXPECT_EQ(after.yaw, before.yaw);
                EXPECT_EQ(after.stamina, before.stamina);
                EXPECT_EQ(after.posture, before.posture);
                EXPECT_EQ(OutcomeOf(result, plan.victim)->held_ticks, tick - plan.from + 1);
            } else {
                // Only the faulted change is gone; the body moved as it would.
                const auto& want = StateOf(clean, plan.victim);
                EXPECT_EQ(after.position_mm, want.position_mm);
                EXPECT_EQ(after.velocity_mm_s, want.velocity_mm_s);
                EXPECT_NE(after.pitch, 12345);
                const auto dropped = c.fault == Fault::Contacts ? tick - plan.from + 1 : 0;
                EXPECT_EQ(after.stamina, want.stamina + dropped)
                    << "a dropped pass leaves no cost behind";
                EXPECT_EQ(OutcomeOf(result, plan.victim)->held_ticks, 0U);
                EXPECT_EQ(result.contact_passes, c.fault == Fault::Contacts ? 1U : 0U);
            }
        }
    }
}

// The bodies and the counters they leave behind after a fault that lasts.
TEST(BodyModuleIsolation, AFaultThatNeverClearsHoldsOnlyThatBodyAndIsCounted) {
    for (const Expect& c : Cases()) {
        if (c.isolation != body::Isolation::Held)
            continue;
        SCOPED_TRACE(c.name);
        constexpr std::uint64_t kTicks = 30;
        Plan plan{.fault = c.fault};
        plan.from = 1;
        plan.until = 1000;
        const auto specs = Roster();
        body::BodyRegistry registry = Build(specs, kTicks);
        Modules modules;
        std::uint64_t tick = 0;
        std::int64_t healthy_z = -1;
        for (tick = 1; tick <= kTicks; ++tick) {
            const auto result = body::StepBodies(registry, tick, HooksFor(plan, tick, modules));
            ASSERT_EQ(result.status, body::StepStatus::Published) << "tick " << tick;
            EXPECT_EQ(result.max_held_ticks, tick) << "a permanent fault is visible";
            EXPECT_EQ(OutcomeOf(result, plan.victim)->held_ticks, tick);
            EXPECT_EQ(registry.Find(plan.victim)->held_ticks, tick);
            EXPECT_EQ(StateOf(registry, plan.victim).tick, tick);
            EXPECT_EQ(StateOf(registry, plan.victim).position_mm[2], 0);
            const std::int64_t z = StateOf(registry, Key(30)).position_mm[2];
            EXPECT_GT(z, healthy_z) << "the others keep moving";
            healthy_z = z;
        }
    }
}

TEST(BodyModuleIsolation, TheFaultedBodyWalksFreeAgain) {
    for (const Expect& c : Cases()) {
        SCOPED_TRACE(c.name);
        const Plan plan{.fault = c.fault};
        body::BodyRegistry registry = Build(Roster(), 8);
        Modules modules;
        std::vector<std::int64_t> z;
        for (std::uint64_t tick = 1; tick <= 8; ++tick) {
            const auto result = body::StepBodies(registry, tick, HooksFor(plan, tick, modules));
            ASSERT_EQ(result.status, body::StepStatus::Published) << "tick " << tick;
            z.push_back(StateOf(registry, plan.victim).position_mm[2]);
            if (tick > plan.until) {
                EXPECT_EQ(OutcomeOf(result, plan.victim)->held_ticks, 0U);
                EXPECT_EQ(registry.Find(plan.victim)->held_ticks, 0U);
                EXPECT_EQ(modules.calls[plan.victim.id],
                          3 * static_cast<int>(tick) - (3 - c.victim_calls) * 2)
                    << "the modules of the victim count only the ticks they ran";
            }
        }
        EXPECT_GT(z[0], 0);
        if (c.isolation == body::Isolation::Held) {
            EXPECT_EQ(z[1], z[0]) << "held at tick 2";
            EXPECT_EQ(z[2], z[0]) << "held at tick 3";
            EXPECT_GT(z[3], z[2]) << "walks out at tick 4";
        } else {
            EXPECT_GT(z[1], z[0]) << "keeps walking through the fault";
            EXPECT_GT(z[2], z[1]);
        }
        EXPECT_GT(z[4], z[3]);
        EXPECT_GT(z[7], z[6]);
    }
}

TEST(BodyModuleIsolation, RosterOrderDoesNotChangeTheResult) {
    for (const Expect& c : Cases()) {
        SCOPED_TRACE(c.name);
        const Plan plan{.fault = c.fault};
        auto forward = Roster();
        auto reversed = forward;
        std::reverse(reversed.begin(), reversed.end());
        auto rotated = forward;
        std::rotate(rotated.begin(), rotated.begin() + 1, rotated.end());
        body::BodyRegistry a = Build(forward, 5);
        body::BodyRegistry b = Build(reversed, 5);
        body::BodyRegistry d = Build(rotated, 5);
        Modules ma;
        Modules mb;
        Modules md;
        for (std::uint64_t tick = 1; tick <= 5; ++tick) {
            const auto ra = body::StepBodies(a, tick, HooksFor(plan, tick, ma));
            const auto rb = body::StepBodies(b, tick, HooksFor(plan, tick, mb));
            const auto rd = body::StepBodies(d, tick, HooksFor(plan, tick, md));
            ASSERT_EQ(ra.status, body::StepStatus::Published);
            ASSERT_EQ(rb.status, body::StepStatus::Published);
            ASSERT_EQ(rd.status, body::StepStatus::Published);
            EXPECT_EQ(body::HashPublications(ra.published), body::HashPublications(rb.published));
            EXPECT_EQ(body::HashPublications(ra.published), body::HashPublications(rd.published));
            EXPECT_EQ(body::HashRegistry(a), body::HashRegistry(b));
            EXPECT_EQ(body::HashRegistry(a), body::HashRegistry(d));
            EXPECT_EQ(ra.outcomes, rb.outcomes);
            EXPECT_EQ(ra.outcomes, rd.outcomes);
            EXPECT_EQ(ra.restarts, rb.restarts);
            EXPECT_EQ(ma.calls, mb.calls);
            EXPECT_EQ(ma.calls, md.calls);
        }
    }
}

// Several bodies fault in the same tick, each in its own module.
TEST(BodyModuleIsolation, SeveralFaultsInOneTickAreFoundTogetherAndHeld) {
    constexpr std::uint64_t kTicks = 3;
    const auto specs = Roster();
    body::BodyRegistry registry = Build(specs, kTicks);
    body::BodyRegistry clean = Build(specs, kTicks);
    Modules modules;
    Modules reference_modules;
    std::uint64_t tick = 0;
    const Plan quiet = Quiet(Fault::Decide);
    body::StepHooks hooks = HooksFor(quiet, tick, modules);
    // 10 faults in decide, 20 in attachments, 30 refuses its settled state.
    hooks.decide_modules = [inner = hooks.decide_modules](const body::DecideInput& input,
                                                          body::BodyState& proposed,
                                                          body::Decision& decision) {
        const auto fault = inner(input, proposed, decision);
        return input.key.id == 10 ? body::SweepFault::CastBudget : fault;
    };
    hooks.attachments = [inner = hooks.attachments](body::BodyState& state,
                                                    body::SweepShapeSet& shapes) {
        const auto fault = inner(state, shapes);
        return state.key.id == 20 ? body::SweepFault::CastBudget : fault;
    };
    hooks.settle = [](const body::BodyKey& key, const body::BodyState& state) {
        return !(key.id == 30 && state.velocity_mm_s[2] != 0);
    };
    for (tick = 1; tick <= kTicks; ++tick) {
        const auto result = body::StepBodies(registry, tick, hooks);
        ASSERT_EQ(result.status, body::StepStatus::Published) << "tick " << tick;
        EXPECT_EQ(result.isolated, 3U);
        EXPECT_EQ(result.held, 2U);
        EXPECT_LE(result.restarts, body::kMaxStepRestarts);
        EXPECT_EQ(OutcomeOf(result, Key(10))->isolation, body::Isolation::Held);
        EXPECT_EQ(OutcomeOf(result, Key(20))->isolation, body::Isolation::Rolled);
        EXPECT_EQ(OutcomeOf(result, Key(30))->isolation, body::Isolation::Held);
        EXPECT_EQ(StateOf(registry, Key(10)).position_mm[2], 0);
        EXPECT_GT(StateOf(registry, Key(20)).position_mm[2], 0);
        EXPECT_EQ(StateOf(registry, Key(30)).position_mm[2], 20000);
        for (const body::BodyKey key : {Key(10), Key(20), Key(30)})
            EXPECT_EQ(StateOf(registry, key).tick, tick);
    }
}

// A step that keeps finding new faults does not start over for ever.
TEST(BodyModuleIsolation, TheStepStartsOverAFewTimesAndThenRefuses) {
    constexpr std::uint64_t kBodies = 9;
    std::vector<Spec> specs;
    for (std::uint64_t id = 1; id <= kBodies; ++id)
        specs.push_back({Key(id), {static_cast<std::int64_t>(id) * 20000, 0, 0}});
    body::BodyRegistry registry = Build(specs, 1);
    Modules modules;
    std::uint64_t tick = 1;
    const Plan quiet = Quiet(Fault::Decide);
    body::StepHooks hooks = HooksFor(quiet, tick, modules);
    // Each attempt of the step finds one more body whose decide faults: the
    // lowest body that is not held yet (the calls come in key order).
    std::uint32_t attempt = 0;
    std::uint64_t previous = 0;
    bool found = false;
    hooks.decide_modules =
        [&](const body::DecideInput& input, body::BodyState&, body::Decision& decision) {
            decision = body::DefaultDecision(input);
            if (attempt == 0 || input.key.id <= previous) {
                ++attempt;
                found = false;
            }
            previous = input.key.id;
            if (found)
                return body::SweepFault::None;
            found = true;
            return body::SweepFault::CastBudget;
        };
    const std::uint64_t before = body::HashRegistry(registry);
    const auto result = body::StepBodies(registry, tick, hooks);
    EXPECT_EQ(result.status, body::StepStatus::Refused) << "the restarts are bounded";
    EXPECT_EQ(result.reason, body::RefusalReason::Sweep);
    EXPECT_EQ(result.restarts, body::kMaxStepRestarts);
    EXPECT_EQ(attempt, body::kMaxStepRestarts + 1);
    EXPECT_EQ(body::HashRegistry(registry), before) << "a refused step changes nothing";
}

// ----- what still refuses ------------------------------------------------------------

TEST(BodyModuleIsolation, WithoutACheckpointAModuleFaultStillRefusesTheStep) {
    for (const Expect& c : Cases()) {
        SCOPED_TRACE(c.name);
        Plan plan{.fault = c.fault};
        plan.checkpoint = false;
        body::BodyRegistry registry = Build(Roster(), 3);
        const std::uint64_t before = body::HashRegistry(registry);
        Modules modules;
        std::uint64_t tick = 1;
        plan.from = 1;
        const auto refused = body::StepBodies(registry, tick, HooksFor(plan, tick, modules));
        EXPECT_EQ(refused.status, body::StepStatus::Refused);
        EXPECT_EQ(refused.reason, c.cause);
        EXPECT_TRUE(refused.published.empty());
        EXPECT_EQ(body::HashRegistry(registry), before) << "a refused step changes nothing";
    }
}

// A body whose begin state cannot be encoded cannot be held either.
TEST(BodyModuleIsolation, ABodyThatCannotBeHeldStillRefusesTheStep) {
    body::BodyRegistry registry = Build(Roster(), 2);
    {
        body::BodyEntry* entry = registry.Find(Key(20));
        body::BodyState state = entry->ledger.state();
        state.posture = kBadPosture;
        entry->ledger = body::IntentLedger(state);
        EXPECT_TRUE(entry->ledger.Admit(Command(Key(20), 1)).status == body::AdmitStatus::Accepted);
    }
    const std::uint64_t before = body::HashRegistry(registry);
    const Plan quiet = Quiet(Fault::Decide);
    Modules modules;
    std::uint64_t tick = 1;
    const auto result = body::StepBodies(registry, tick, HooksFor(quiet, tick, modules));
    EXPECT_EQ(result.status, body::StepStatus::Refused);
    EXPECT_EQ(result.reason, body::RefusalReason::Encode);
    EXPECT_EQ(body::HashRegistry(registry), before);
}

// ----- the host, a prediction and the correction ---------------------------------------

constexpr body::BodyKey kPredOwner{body::BodyKind::Avatar, 7, 2};
constexpr body::BodyKey kPredOther{body::BodyKind::Avatar, 8, 2};
constexpr std::uint32_t kPredProfileEpoch = 3;

body::BodyRegistry PredGroup() {
    body::BodyRegistry group;
    for (const auto& [key, at] :
         {std::pair{kPredOwner, std::array<std::int64_t, 3>{0, 0, 0}},
          std::pair{kPredOther, std::array<std::int64_t, 3>{0, 0, 20000}}}) {
        body::BodyEntry entry(Initial(key, at), Standing());
        EXPECT_TRUE(group.Add(std::move(entry)));
    }
    return group;
}

net::BodyPredictionProxy Proxy(std::uint64_t) {
    return net::BodyPredictionProxy{{19, 23, 29}, {Slab()}};
}

// The host holds the owner for two ticks (a module fault the prediction cannot
// know about). The prediction walks on, is corrected, and then both agree on
// every later tick.
TEST(BodyModuleIsolation, ThePredictionIsCorrectedAndConvergesOnTheHost) {
    net::BodyPrediction prediction(PredGroup(), kPredOwner, kPredProfileEpoch, Proxy);
    body::BodyRegistry host = PredGroup();
    Modules modules;
    const Plan plan{.victim = kPredOwner, .fault = Fault::Decide};
    std::uint64_t tick = 0;
    auto hooks = HooksFor(plan, tick, modules);
    // Prediction runs DefaultDecision and the slab sweep. The synthetic contact
    // hook also charges one point and queues an impulse even in empty space.
    // Keep the decision fault as the only difference between the two runs.
    hooks.contacts = {};
    std::int64_t first_step_z = 0;
    for (tick = 1; tick <= 3; ++tick) {
        SCOPED_TRACE("tick " + std::to_string(tick));
        const body::BodyIntentV1 command = Command(kPredOwner, tick);
        ASSERT_EQ(host.Find(kPredOwner)->ledger.Admit(command).status, body::AdmitStatus::Accepted);
        const auto result = body::StepBodies(host, tick, hooks);
        ASSERT_EQ(result.status, body::StepStatus::Published) << "the host stalled";
        ASSERT_EQ(prediction.RecordInput(command), net::PredictionStatus::Predicted);
        EXPECT_EQ(result.held, Active(plan, tick) ? 1U : 0U);
        EXPECT_EQ(StateOf(prediction.group(), kPredOther), StateOf(host, kPredOther));
        if (tick == 1) {
            EXPECT_EQ(body::HashRegistry(prediction.group()), body::HashRegistry(host));
            first_step_z = host.Find(kPredOwner)->ledger.state().position_mm[2];
        }
    }
    // The host held the owner; the prediction, which has no modules, walked.
    EXPECT_EQ(host.Find(kPredOwner)->ledger.state().position_mm[2], first_step_z)
        << "the host held the owner at ticks 2 and 3";
    EXPECT_GT(prediction.owner().position_mm[2],
              host.Find(kPredOwner)->ledger.state().position_mm[2])
        << "the prediction cannot know the host held the owner";
    // A later command is recorded before the correction arrives.
    const body::BodyIntentV1 fourth = Command(kPredOwner, 4);
    ASSERT_EQ(prediction.RecordInput(fourth), net::PredictionStatus::Predicted);

    const auto bytes = net::EncodeBodyCorrection(host, kPredProfileEpoch, Proxy(3).revision);
    const auto correction = prediction.Reconcile(3, bytes, true);
    ASSERT_EQ(correction.status, net::PredictionStatus::Replayed);
    EXPECT_EQ(correction.replayed, 1U);
    EXPECT_NE(correction.error_mm[2], 0) << "the correction names the difference";
    EXPECT_EQ(prediction.owner().tick, fourth.tick);
    EXPECT_EQ(prediction.owner().stamina, kStartStamina - 2 * (kEffort >> 12))
        << "only the first step and the replayed fourth step cost stamina";

    // From here both walk the same ticks and end in the same state.
    ASSERT_EQ(host.Find(kPredOwner)->ledger.Admit(fourth).status, body::AdmitStatus::Accepted);
    for (tick = 4; tick <= 6; ++tick) {
        SCOPED_TRACE("tick " + std::to_string(tick));
        if (tick > 4) {
            const body::BodyIntentV1 command = Command(kPredOwner, tick);
            ASSERT_EQ(host.Find(kPredOwner)->ledger.Admit(command).status,
                      body::AdmitStatus::Accepted);
            ASSERT_EQ(prediction.RecordInput(command), net::PredictionStatus::Predicted);
        }
        const auto result = body::StepBodies(host, tick, hooks);
        ASSERT_EQ(result.status, body::StepStatus::Published);
        EXPECT_EQ(result.isolated, 0U);
        for (const body::BodyKey& key : {kPredOwner, kPredOther}) {
            SCOPED_TRACE("body " + std::to_string(key.id));
            const auto& predicted = prediction.group().Find(key)->ledger.state();
            const auto& hosted = host.Find(key)->ledger.state();
            EXPECT_EQ(predicted.position_mm, hosted.position_mm) << "tick " << tick;
            EXPECT_EQ(predicted.velocity_mm_s, hosted.velocity_mm_s);
            EXPECT_EQ(predicted.stamina, hosted.stamina);
            EXPECT_EQ(predicted.tick, hosted.tick);
            EXPECT_EQ(predicted, hosted);
        }
        EXPECT_EQ(body::HashRegistry(prediction.group()), body::HashRegistry(host));
    }
}

// ----- the real player modules --------------------------------------------------------

// Inject the fault after the real module has run, so its writes must be rolled back.
TEST(BodyModuleIsolation, TheRealPlayerModulesComeBackUnchangedFromAFault) {
    using namespace body_course;
    for (const Fault fault : {Fault::Decide, Fault::Attach, Fault::Contacts}) {
        SCOPED_TRACE(fault == Fault::Decide   ? "Decide"
                     : fault == Fault::Attach ? "Attach"
                                              : "Contacts");
        const auto floor = [](std::uint64_t) {
            return std::vector{Box(1, {0, -500, 20000}, {2500, 500, 24000})};
        };
        Course faulty(CompilePolicy("balanced"), body_course::Standing(), floor);
        Course clean(CompilePolicy("balanced"), body_course::Standing(), floor);
        const Plan plan{.victim = kPlayer, .fault = fault, .from = 5, .until = 7};
        faulty.tune = [&faulty, plan](StepHooks& hooks) {
            if (!Active(plan, faulty.state().tick + 1))
                return;
            if (plan.fault == Fault::Decide) {
                hooks.decide_modules = [inner = hooks.decide_modules](const DecideInput& input,
                                                                      BodyState& proposed,
                                                                      Decision& decision) {
                    const auto result = inner(input, proposed, decision);
                    EXPECT_EQ(result, SweepFault::None);
                    return input.key == kPlayer ? SweepFault::CastBudget : result;
                };
            } else if (plan.fault == Fault::Attach) {
                hooks.attachments = [inner = hooks.attachments](BodyState& state,
                                                                SweepShapeSet& shapes) {
                    const auto result = inner(state, shapes);
                    EXPECT_EQ(result, SweepFault::None);
                    return state.key == kPlayer ? SweepFault::CastBudget : result;
                };
            } else {
                hooks.contacts = [inner = hooks.contacts](std::span<ContactBody> bodies,
                                                          BodyKey& owner) {
                    const auto result = inner(bodies, owner);
                    if (result != SweepFault::None)
                        return result;
                    // The retry still runs for the NPC. A dropped player can be
                    // a target, but no longer has an attack that can fault.
                    for (const auto& participant : bodies) {
                        if (participant.begin.key == kPlayer && !participant.dropped) {
                            owner = kPlayer;
                            return SweepFault::CastBudget;
                        }
                    }
                    return SweepFault::None;
                };
            }
        };
        for (std::uint64_t tick = 1; tick <= 12; ++tick) {
            SCOPED_TRACE("tick " + std::to_string(tick));
            const BodyState before = faulty.state();
            const auto npc_z = faulty.state(kNpc).position_mm[2];
            const auto result = faulty.step(Forward());
            const auto reference = clean.step(Forward());
            const bool in_window = Active(plan, tick);
            ASSERT_EQ(reference.isolated, 0U);
            EXPECT_EQ(result.isolated, in_window ? 1U : 0U);
            EXPECT_EQ(result.restarts, in_window && fault != Fault::Contacts ? 1U : 0U);
            EXPECT_EQ(result.contact_passes, in_window && fault == Fault::Contacts ? 1U : 0U);
            const auto* player = OutcomeOf(result, kPlayer);
            ASSERT_NE(player, nullptr);
            if (in_window) {
                EXPECT_EQ(player->fault, SweepFault::CastBudget);
                EXPECT_EQ(player->cause,
                          fault == Fault::Contacts ? RefusalReason::Pairs : RefusalReason::Sweep);
                EXPECT_EQ(player->isolation,
                          fault == Fault::Decide ? Isolation::Held : Isolation::Rolled);
            }
            // The other body is never touched by the player's fault.
            EXPECT_GT(faulty.state(kNpc).position_mm[2], npc_z);
            EXPECT_EQ(faulty.local(kNpc), clean.local(kNpc));
            EXPECT_EQ(faulty.entry(kNpc).pending, clean.entry(kNpc).pending);
            EXPECT_EQ(faulty.entry(kNpc).shapes, clean.entry(kNpc).shapes);
            const auto* npc = PublicationOf(result, kNpc);
            const auto* peer = PublicationOf(reference, kNpc);
            ASSERT_NE(npc, nullptr);
            ASSERT_NE(peer, nullptr);
            EXPECT_EQ(HashPublication(*npc), HashPublication(*peer));
            if (fault == Fault::Decide && in_window) {
                EXPECT_EQ(faulty.state().position_mm, before.position_mm);
                EXPECT_EQ(faulty.state().velocity_mm_s, (std::array<std::int32_t, 3>{0, 0, 0}));
                EXPECT_EQ(faulty.state().stamina, before.stamina);
                EXPECT_EQ(faulty.state().modules, before.modules);
                EXPECT_EQ(faulty.state().tick, tick);
                EXPECT_EQ(player->held_ticks, tick - plan.from + 1);
            } else if (fault != Fault::Decide || tick < plan.from) {
                EXPECT_EQ(faulty.state(), clean.state())
                    << "a dropped attachment or contact pass changes nothing else";
            } else {
                EXPECT_GT(faulty.state().position_mm[2], before.position_mm[2])
                    << "the held player walks out again";
                EXPECT_EQ(player->held_ticks, 0U);
            }
        }
        EXPECT_EQ(faulty.entry().held_ticks, 0U);
    }
}

} // namespace
