// A fault in one body's modules must never block the others.
//
// Every body publishes once. The faulted body is held where it began, or
// loses just its attachment change or its contact pass. Distant peers must
// publish exactly what they publish when nothing faults. The faulted body
// resumes from the last state it actually committed.
//
// Hand-built candidates only: a flat slab and capsule bodies.

#include "../support/BodyCourse.h"
#include "luminumbra_common/body/BipedGaits.h"
#include "luminumbra_common/body/BodyCodec.h"
#include "luminumbra_common/body/BodyContinuation.h"
#include "luminumbra_common/body/BodyHands.h"
#include "luminumbra_common/body/BodyIntent.h"
#include "luminumbra_common/body/BodyMotion.h"
#include "luminumbra_common/body/BodyRegistry.h"
#include "luminumbra_common/body/BodyState.h"
#include "luminumbra_common/body/BodyStep.h"
#include "luminumbra_common/body/BodySweep.h"
#include "luminumbra_common/body/GroundActions.h"
#include "luminumbra_common/body/IntentLedger.h"
#include "luminumbra_common/body/MeleeClock.h"
#include "luminumbra_common/game/BipedRoster.h"
#include "luminumbra_common/game/LiveCombat.h"
#include "luminumbra_common/net/BodyPrediction.h"
#include "luminumbra_common/world/GroundObjectStore.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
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

struct IsolationRun {
    static constexpr std::uint64_t kTicks = 5;
    const Expect& c;
    const Plan plan{.fault = c.fault};
    const Plan quiet = Quiet(c.fault);
    const std::vector<Spec> specs = Roster();
    body::BodyRegistry registry = Build(specs, kTicks);
    body::BodyRegistry clean = Build(specs, kTicks);
    body::BodyRegistry solo{};
    Modules modules{};
    Modules reference_modules{};
    Modules solo_modules{};

    void AdvanceSolo(std::uint64_t tick, bool faulty, bool held, body::BodyStepResult& walk) {
        if (held) {
            // Consume the command and last tick's impulse without running motion.
            auto& entry = *solo.Find(plan.victim);
            auto resolved = entry.ledger.Resolve(
                [](const body::LegalityQuery&) { return body::LegalityVerdict::Wait(); });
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
    }

    void CheckBody(const Spec& spec,
                   std::uint64_t tick,
                   const body::BodyStepResult& result,
                   const body::BodyStepResult& reference,
                   const body::BodyStepResult& walk,
                   std::map<std::uint64_t, int>& calls) {
        const bool faulty = Active(plan, tick);
        const bool held = faulty && c.isolation == body::Isolation::Held;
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
            return;
        }
        EXPECT_EQ(outcome->isolation, body::Isolation::None);
        EXPECT_EQ(outcome->held_ticks, 0U);
        EXPECT_EQ(modules.calls[spec.key.id] - calls[spec.key.id], 3);
    }

    void CheckFaultEffects(std::uint64_t tick,
                           const body::BodyState& before,
                           const body::BodyStepResult& result) const {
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

    void CheckTick(std::uint64_t tick) {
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
        ASSERT_NO_FATAL_FAILURE(AdvanceSolo(tick, faulty, held, walk));
        for (const Spec& spec : specs) {
            ASSERT_NO_FATAL_FAILURE(CheckBody(spec, tick, result, reference, walk, calls));
        }
        if (faulty)
            CheckFaultEffects(tick, before, result);
    }
};

TEST(BodyModuleIsolation, OneBodysModuleFaultNeverBlocksTheOthers) {
    for (const Expect& c : Cases()) {
        SCOPED_TRACE(c.name);
        IsolationRun run{c};
        // The peers walk uninterrupted. Model the victim separately without
        // injecting faults, so its recovery starts from the expected boundary.
        ASSERT_NE(run.clean.Find(run.plan.victim), nullptr);
        ASSERT_TRUE(run.solo.Add(*run.clean.Find(run.plan.victim)));
        for (std::uint64_t tick = 1; tick <= IsolationRun::kTicks; ++tick) {
            ASSERT_NO_FATAL_FAILURE(run.CheckTick(tick));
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
    Modules modules;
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
        EXPECT_EQ(result.restarts, 3U);
        EXPECT_EQ(OutcomeOf(result, Key(10))->isolation, body::Isolation::Held);
        EXPECT_EQ(OutcomeOf(result, Key(20))->isolation, body::Isolation::Rolled);
        EXPECT_EQ(OutcomeOf(result, Key(30))->isolation, body::Isolation::Held);
        EXPECT_EQ(StateOf(registry, Key(10)).position_mm[2], 0);
        EXPECT_GT(StateOf(registry, Key(20)).position_mm[2], 0);
        EXPECT_EQ(StateOf(registry, Key(30)).position_mm[2], 20000);
        for (const body::BodyKey key : {Key(10), Key(20), Key(30)}) {
            const auto& entry = *registry.Find(key);
            EXPECT_EQ(entry.ledger.state().tick, tick);
            EXPECT_EQ(entry.shapes, Standing());
            if (key == Key(20)) {
                EXPECT_EQ(modules.calls[key.id], static_cast<int>(2 * tick));
                EXPECT_EQ(entry.ledger.state().stamina,
                          kStartStamina - tick * ((kEffort >> 12) + 1));
                ASSERT_EQ(entry.pending.size(), 1U);
                EXPECT_EQ(entry.pending.front(), (body::BodyImpulse{tick, key, {}}));
            } else {
                EXPECT_EQ(modules.calls[key.id], 0);
                EXPECT_EQ(entry.ledger.state().stamina, kStartStamina);
                EXPECT_TRUE(entry.pending.empty());
            }
        }
    }
}

TEST(BodyModuleIsolation, TwoContactFaultsThenASettlementVetoRestoreEveryEffect) {
    auto roster = Build(Roster(), 1);
    const Plan quiet = Quiet(Fault::Contacts);
    Modules modules;
    const std::uint64_t tick = 1;
    auto hooks = HooksFor(quiet, tick, modules);
    int passes = 0;
    hooks.contacts = [&](std::span<body::ContactBody> group, body::BodyKey& owner) {
        ++passes;
        for (auto& actor : group) {
            if (actor.dropped)
                continue;
            ++modules.calls[actor.begin.key.id];
            for (auto& target : group) {
                target.cost += 7;
                target.pending.push_back({tick, actor.begin.key, {13, 0, 0}});
            }
            if (actor.begin.key != Key(30)) {
                owner = actor.begin.key;
                return body::SweepFault::PairBudget;
            }
        }
        return body::SweepFault::None;
    };
    hooks.settle = [](const body::BodyKey& key, const body::BodyState& state) {
        return key != Key(30) || state.velocity_mm_s[2] == 0;
    };
    const auto result = body::StepBodies(roster, tick, hooks);
    ASSERT_EQ(result.status, body::StepStatus::Published);
    EXPECT_EQ(result.restarts, 1U);
    EXPECT_EQ(result.contact_passes, 4U);
    EXPECT_EQ(passes, 6);
    EXPECT_EQ(result.isolated, 3U);
    for (const auto& entry : roster.entries()) {
        const auto& state = entry.ledger.state();
        const bool held = state.key == Key(30);
        EXPECT_EQ(modules.calls[state.key.id], held ? 0 : 2);
        EXPECT_EQ(state.stamina, kStartStamina - (held ? 0 : kEffort >> 12));
        EXPECT_TRUE(entry.pending.empty());
        EXPECT_EQ(OutcomeOf(result, state.key)->cause,
                  held ? body::RefusalReason::Settle : body::RefusalReason::Pairs);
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
    hooks.checkpoint = [&registry, inner = hooks.checkpoint](const body::BodyKey& key) {
        auto* entry = registry.Find(key);
        return [entry, shapes = entry->shapes, saved = inner(key)] {
            entry->shapes = shapes;
            saved.restore();
        };
    };
    std::uint32_t attempt = 0;
    std::uint64_t previous = 0;
    bool found = false;
    hooks.decide_modules =
        [&](const body::DecideInput& input, body::BodyState&, body::Decision& decision) {
            ++modules.calls[input.key.id];
            registry.Find(input.key)->shapes.count = 0;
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
    for (const auto& entry : registry.entries()) {
        EXPECT_EQ(entry.shapes, Standing());
        EXPECT_EQ(modules.calls[entry.ledger.state().key.id], 0);
        EXPECT_EQ(entry.ledger.buffered_commands(), 1U);
    }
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

    // A world recoil has no body source. The correction must replay it exactly once.
    host.Find(kPredOwner)->pending.push_back({3, {}, {600, 0, 0}});
    const auto bytes = net::EncodeBodyCorrection(host, kPredProfileEpoch, Proxy(3).revision);
    ASSERT_FALSE(bytes.empty());
    const auto correction = prediction.Reconcile(3, bytes, true);
    ASSERT_EQ(correction.status, net::PredictionStatus::Replayed);
    EXPECT_EQ(correction.replayed, 1U);
    EXPECT_NE(correction.error_mm[2], 0) << "the correction names the difference";
    EXPECT_EQ(prediction.owner().tick, fourth.tick);
    EXPECT_GT(prediction.owner().position_mm[0], 0);
    EXPECT_TRUE(prediction.group().Find(kPredOwner)->pending.empty());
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

TEST(BodyModuleIsolation, PredictionRejectsPartialWorldSourceKeysInBothDirections) {
    auto group = PredGroup();
    ASSERT_EQ(body::StepBodies(group, 1).status, body::StepStatus::Published);
    auto& pending = group.Find(kPredOther)->pending;
    pending.push_back({1, {}, {11, 12, 13}});
    auto bytes = net::EncodeBodyCorrection(group, kPredProfileEpoch, Proxy(1).revision);
    constexpr auto impulse_size = body::kEncodedKeyBytes + 3 * sizeof(std::int32_t);
    ASSERT_GE(bytes.size(), impulse_size);
    pending.front().source.id = 1;
    EXPECT_TRUE(net::EncodeBodyCorrection(group, kPredProfileEpoch, Proxy(1).revision).empty());
    // The final member has exactly one impulse. Leave the kind empty and set an id byte.
    bytes[bytes.size() - impulse_size + 1] = 1;
    net::BodyPrediction prediction(PredGroup(), kPredOwner, kPredProfileEpoch, Proxy);
    ASSERT_EQ(prediction.RecordInput(Command(kPredOwner, 1)), net::PredictionStatus::Predicted);
    EXPECT_EQ(prediction.Reconcile(1, bytes, true).status, net::PredictionStatus::Invalid);
}

// ----- the real player modules --------------------------------------------------------

// Inject the fault after the real module has run, so its writes must be rolled back.
void InjectPlayerFault(body_course::Course& faulty, const Plan& plan) {
    using namespace body_course;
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
}

void CheckUnaffectedNpc(const body_course::Course& faulty,
                        const body_course::Course& clean,
                        std::int64_t npc_z,
                        const body::BodyStepResult& result,
                        const body::BodyStepResult& reference) {
    using namespace body_course;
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
}

void CheckPlayerTick(body_course::Course& faulty,
                     body_course::Course& clean,
                     const Plan& plan,
                     std::uint64_t tick) {
    using namespace body_course;
    const Fault fault = plan.fault;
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
        EXPECT_EQ(player->isolation, fault == Fault::Decide ? Isolation::Held : Isolation::Rolled);
    }
    ASSERT_NO_FATAL_FAILURE(CheckUnaffectedNpc(faulty, clean, npc_z, result, reference));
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
        InjectPlayerFault(faulty, plan);
        for (std::uint64_t tick = 1; tick <= 12; ++tick) {
            ASSERT_NO_FATAL_FAILURE(CheckPlayerTick(faulty, clean, plan, tick));
        }
        EXPECT_EQ(faulty.entry().held_ticks, 0U);
    }
}

// ----- review findings regression coverage ----------------------------------------

constexpr body::BodyKey kBipedA{body::BodyKind::Avatar, 1, 1};
constexpr body::BodyKey kBipedB{body::BodyKind::Avatar, 2, 1};
constexpr const char* kSaveIdentity = "0123456789abcdef";

body::SweepCandidate CombatFloor() {
    return body_course::Box(1, {0, -500, 0}, {20000, 500, 20000});
}

// Two real BipedRoster avatars sharing one ground-object store, custody list and
// save/reload boundary, mirroring GameSession's ApplyCombat + BodyContinuation path.
struct TwoBipedWorld {
    std::shared_ptr<const luminumbra::game::BipedPolicy> policy;
    body::BodyRegistry registry;
    Luminumbra::world::GroundObjectStore ground;
    std::vector<body::HeldContinuation> custody;
    luminumbra::game::CombatReport last_combat;
    std::vector<luminumbra::game::CombatSpend> spenders;
    std::function<void(body::StepHooks&)> host_hooks;
    std::uint32_t next_seq_a = 1;
    std::uint32_t next_seq_b = 1;

    explicit TwoBipedWorld(std::string_view restriction = {})
        : policy(body_course::CompilePolicy("balanced", restriction)) {
        const std::array<std::pair<body::BodyKey, std::int64_t>, 2> spawns{
            {{kBipedA, -700}, {kBipedB, 700}}};
        for (const auto& [key, x] : spawns) {
            body::BodyState state = body_course::Standing();
            state.key = key;
            state.position_mm = {x, 2, 0};
            state.support.support_id = body::TargetDigest(CombatFloor().target);
            body::BodyEntry entry(state, policy->stances.sets[0]);
            entry.profile = policy->motion;
            entry.ledger = body::IntentLedger(state, policy->profile->verbs);
            EXPECT_TRUE(registry.Add(std::move(entry)));
        }
    }

    void SpawnItem(std::uint64_t id, std::int64_t x, std::int64_t z) {
        Luminumbra::world::GroundObject object;
        object.id = id;
        object.type = 7;
        object.x_mm = x;
        object.y_mm = 0;
        object.z_mm = z;
        object.spawn_tick = std::max<std::uint64_t>(1, registry.Find(kBipedA)->ledger.state().tick);
        object.flags = Luminumbra::world::GroundObject::kSettled;
        ASSERT_TRUE(ground.insert(object));
    }

    body::BodyIntentV1 MakeCommand(const body::BodyKey& key,
                                   std::vector<body::BodyEdge> edges = {},
                                   std::int16_t forward = 0) {
        auto* entry = registry.Find(key);
        const auto& state = entry->ledger.state();
        body::BodyIntentV1 command;
        command.key = key;
        command.session_epoch = state.session_epoch;
        command.control_epoch = state.control_epoch;
        command.tick = entry->ledger.next_tick();
        command.command_sequence = static_cast<std::uint32_t>(command.tick);
        command.axes[static_cast<std::size_t>(body::BodyAxis::Forward)] = forward;
        command.pace = forward ? 65535 : 0;
        std::uint32_t& seq = key == kBipedA ? next_seq_a : next_seq_b;
        for (auto& edge : edges) {
            if (edge.sequence == 0)
                edge.sequence = seq++;
        }
        command.edges = std::move(edges);
        return command;
    }

    static body::BodyEdge GrabEdge(std::uint64_t object_id) {
        body::BodyEdge edge;
        edge.verb_namespace = body::verbs::kHandling;
        edge.verb = body::verbs::kGrab;
        edge.target = luminumbra::game::GroundItemKey(object_id);
        return edge;
    }

    body::BodyEdge DropEdge(std::uint32_t grab_seq) const {
        body::BodyEdge edge;
        edge.verb_namespace = body::verbs::kModule;
        edge.verb = static_cast<std::uint8_t>(body::HandVerb::Drop);
        edge.module = body::BodyHands::Select(*policy->profile)->module;
        edge.addressed = grab_seq;
        return edge;
    }

    static body::BodyEdge MeleeEdge(std::uint8_t sector = 1) {
        body::BodyEdge edge;
        edge.verb_namespace = body::verbs::kHandling;
        edge.verb = body::verbs::kMelee;
        edge.sector = sector;
        return edge;
    }

    static body::BodyEdge GuardEdge() {
        body::BodyEdge edge;
        edge.verb_namespace = body::verbs::kHandling;
        edge.verb = body::verbs::kGuard;
        return edge;
    }

    body::HandState Hands(const body::BodyKey& key) const {
        body::HandState hands;
        EXPECT_TRUE(
            body::BodyHands::Read(*policy->profile, registry.Find(key)->ledger.state(), hands));
        return hands;
    }

    body::MeleeState Melee(const body::BodyKey& key) const {
        body::MeleeState melee;
        EXPECT_TRUE(body::ReadMelee(*policy->profile, registry.Find(key)->ledger.state(), melee));
        return melee;
    }

    body::ContinuationPlan Plan() const {
        body::ContinuationPlan plan;
        plan.player = kBipedA;
        plan.avatars = {kBipedB};
        plan.profile = policy->profile;
        plan.item_digest = body::Sha256Hex("none");
        plan.module_digest = body::Sha256Hex(body::kBipedMovementPolicy);
        plan.policy_epoch = 1;
        plan.motion = policy->motion;
        plan.standing = policy->stances.sets[0];
        plan.geometry = {CombatFloor()};
        return plan;
    }

    body::BodyStepResult Step(const body::BodyIntentV1& cmd_a,
                              const body::BodyIntentV1& cmd_b,
                              std::span<const luminumbra::game::CombatGift> gifts = {},
                              const std::function<void(body::StepHooks&)>& tune = {}) {
        EXPECT_EQ(registry.Find(kBipedA)->ledger.Admit(cmd_a).status, body::AdmitStatus::Accepted);
        EXPECT_EQ(registry.Find(kBipedB)->ledger.Admit(cmd_b).status, body::AdmitStatus::Accepted);
        return StepAdmitted(gifts, tune);
    }

    body::BodyStepResult StepAdmitted(std::span<const luminumbra::game::CombatGift> gifts = {},
                                      const std::function<void(body::StepHooks&)>& tune = {}) {
        const auto tick = registry.Find(kBipedA)->ledger.next_tick();
        const body::CollisionLease lease{tick + 100, tick, 7, 44};
        body::MediumView medium;
        medium.valid = true;
        medium.generation = lease.generation;
        medium.tick = tick;
        medium.edit_revision = lease.edit_revision;
        medium.count = registry.entries().size();
        medium.samples_taken = static_cast<std::uint32_t>(2 * medium.count);
        for (std::size_t i = 0; i < medium.count; ++i) {
            medium.samples[i].token = static_cast<body::OwnerToken>(i);
            medium.samples[i].water = {body::FieldStatus::Absent, -1000.0f, {}};
        }
        medium.content_hash = body::HashMedium(medium);

        const auto gather =
            [](const body::PathBox&, body::CandidateSet& set, body::WorkBudget& work) {
                const auto fault = body::AddCandidate(set, CombatFloor(), work);
                if (fault != body::SweepFault::None)
                    return fault;
                body::FinalizeCandidates(set);
                return body::SweepFault::None;
            };
        luminumbra::game::CombatWorld world;
        world.ground = [this](std::uint64_t id) -> std::optional<Luminumbra::world::GroundObject> {
            const auto* found = ground.find(id);
            return found ? std::optional<Luminumbra::world::GroundObject>(*found) : std::nullopt;
        };
        world.gifts = gifts;
        world.spenders = spenders;

        luminumbra::game::BipedRoster roster;
        roster.Enter(world);
        for (std::size_t i = 0; i < registry.entries().size(); ++i) {
            auto& entry = registry.entries()[i];
            EXPECT_TRUE(roster.Add(
                entry, policy, {}, medium, lease, static_cast<body::OwnerToken>(i), gather));
        }
        body::StepHooks hooks;
        if (host_hooks)
            host_hooks(hooks);
        roster.Bind(hooks);
        if (tune)
            tune(hooks);
        const auto result = body::StepBodies(registry, tick, hooks);
        last_combat = roster.combat();
        roster.End();
        if (result.status == body::StepStatus::Published) {
            ApplyCombat(last_combat);
        }
        return result;
    }

    void ApplyCombat(const luminumbra::game::CombatReport& report) {
        for (const auto& take : report.taken) {
            const auto* found = ground.find(take.object);
            ASSERT_NE(found, nullptr) << "taken object missing from ground store";
            const auto object = *found;
            ASSERT_TRUE(ground.erase(take.object));
            custody.push_back(
                {luminumbra::game::HeldItem(*policy->arms, object, take.owner), object});
        }
        const auto held_it = [&](const body::BodyKey& key) {
            return std::ranges::find_if(custody, [&](const body::HeldContinuation& item) {
                return item.object.key == key;
            });
        };
        for (const auto& spent : report.spent) {
            const auto it = held_it(spent.object);
            ASSERT_NE(it, custody.end());
            custody.erase(it);
        }
        for (const auto& carry : report.carried) {
            if (const auto it = held_it(carry.object); it != custody.end()) {
                it->object.pose = carry.pose;
                it->object.velocity_mm_s = carry.velocity_mm_s;
            }
        }
        for (const auto& transfer : report.custody.transfers) {
            const auto it = held_it(transfer.object);
            if (it == custody.end())
                continue;
            auto retained = it->retained;
            custody.erase(it);
            if (retained) {
                retained->x_mm = transfer.destination.position_mm[0];
                retained->y_mm = transfer.destination.position_mm[1];
                retained->z_mm = transfer.destination.position_mm[2];
                ASSERT_TRUE(ground.insert(*retained));
            }
        }
        std::ranges::sort(custody,
                          [](const body::HeldContinuation& a, const body::HeldContinuation& b) {
                              return body::CompareKeys(a.object.key, b.object.key) < 0;
                          });
    }

    void SaveAndReload(body::RestoredBodies& restored,
                       Luminumbra::world::GroundObjectStore& reloaded_ground) const {
        const auto plan = Plan();
        constexpr std::uint32_t kVersion = 3;
        std::vector<body::BodyContinuation> decoded;
        for (const auto& [kind, id] : {std::pair{body::ControllerKind::Player, 0u},
                                       std::pair{body::ControllerKind::Avatar, 0u}}) {
            body::BodyContinuation record;
            ASSERT_TRUE(body::CaptureContinuation(
                plan, registry, custody, ground, kind, id, kSaveIdentity, record));
            std::vector<std::uint8_t> bytes(16384);
            std::uint32_t size = 0;
            ASSERT_TRUE(body::EncodeContinuation(record, kVersion, bytes, size));
            body::BodyContinuation round_trip;
            ASSERT_TRUE(body::DecodeContinuation({bytes.data(), size}, kVersion, round_trip));
            EXPECT_EQ(round_trip, record);
            decoded.push_back(std::move(round_trip));
        }
        const std::string ground_bytes = ground.serialize();
        std::string error;
        if (!ground_bytes.empty()) {
            const auto next_id = ground.objects().rbegin()->first + 1;
            ASSERT_TRUE(Luminumbra::world::GroundObjectStore::parse(
                ground_bytes, next_id, reloaded_ground, error))
                << error;
        }
        const auto tick = registry.Find(kBipedA)->ledger.state().tick;
        ASSERT_TRUE(body::RestoreContinuations(
            plan, decoded, tick, kSaveIdentity, reloaded_ground, restored, error))
            << error;
        auto joining = plan;
        joining.join_epoch = registry.Find(kBipedA)->ledger.state().session_epoch + 1;
        body::RestoredBodies joined;
        ASSERT_TRUE(body::RestoreContinuations(
            joining, decoded, tick, kSaveIdentity, reloaded_ground, joined, error, true))
            << error;
        ASSERT_NE(joined.roster.Find(kBipedA), nullptr);
        EXPECT_TRUE(joined.roster.Find(kBipedA)->ledger.state().ledger.queue.empty());
        EXPECT_EQ(body::HashRegistry(restored.roster), body::HashRegistry(registry));
        EXPECT_EQ(restored.custody, custody);
        for (const auto& key : {kBipedA, kBipedB}) {
            EXPECT_EQ(restored.roster.Find(key)->shapes, registry.Find(key)->shapes);
            EXPECT_EQ(restored.roster.Find(key)->ledger.pending_commands(),
                      registry.Find(key)->ledger.pending_commands());
            const auto* fresh = joined.roster.Find(key);
            ASSERT_NE(fresh, nullptr);
            EXPECT_TRUE(fresh->ledger.pending_commands().empty());
            auto expected = Hands(key);
            body::RecordGrabRelease(expected, registry.Find(key)->ledger.state().ledger.releases);
            body::HandState hands;
            ASSERT_TRUE(body::BodyHands::Read(*policy->profile, fresh->ledger.state(), hands));
            EXPECT_EQ(hands.pending_drop, expected.pending_drop);
        }
    }
};

void FailDecision(body::StepHooks& hooks) {
    hooks.decide_modules = [inner = hooks.decide_modules](const body::DecideInput& in,
                                                          body::BodyState& state,
                                                          body::Decision& decision) {
        const auto result = inner(in, state, decision);
        EXPECT_EQ(result, body::SweepFault::None);
        return in.key == kBipedA ? body::SweepFault::CastBudget : result;
    };
}

void FailAttachments(body::StepHooks& hooks) {
    hooks.attachments = [inner = hooks.attachments](body::BodyState& state,
                                                    body::SweepShapeSet& shapes) {
        const auto result = inner(state, shapes);
        EXPECT_EQ(result, body::SweepFault::None);
        return state.key == kBipedA ? body::SweepFault::BadShape : result;
    };
}

TEST(BodyModuleIsolation, GrabUpSurvivesRollbackSaveAndCorrectionUntilHandsRun) {
    for (const auto fault : {FailDecision, FailAttachments}) {
        SCOPED_TRACE(fault == FailDecision ? "decision" : "attachment");
        TwoBipedWorld world;
        constexpr std::uint64_t item = 80;
        world.SpawnItem(item, -700, 400);
        const auto grab = world.MakeCommand(kBipedA, {TwoBipedWorld::GrabEdge(item)});
        ASSERT_EQ(world.Step(grab, world.MakeCommand(kBipedB)).status, body::StepStatus::Published);
        ASSERT_EQ(world.Hands(kBipedA).object, luminumbra::game::GroundItemKey(item));

        const auto proxy = [](std::uint64_t) {
            return net::BodyPredictionProxy{{19, 23, 29}, {CombatFloor()}};
        };
        net::BodyPrediction predicted(
            world.registry, kBipedA, kPredProfileEpoch, proxy, world.policy->profile);
        body::BodyEdge up;
        up.verb_namespace = body::verbs::kHandling;
        up.verb = body::verbs::kGrab;
        up.direction = body::EdgeDirection::Up;
        const auto command = world.MakeCommand(kBipedA, {up});
        ASSERT_EQ(predicted.RecordInput(command), net::PredictionStatus::Predicted);
        const auto result = world.Step(command, world.MakeCommand(kBipedB), {}, fault);
        ASSERT_EQ(result.status, body::StepStatus::Published);
        ASSERT_EQ(result.restarts, 1U);
        ASSERT_TRUE(world.last_combat.custody.transfers.empty());
        ASSERT_EQ(world.custody.size(), 1U);
        const auto released = command.edges.front().sequence;
        EXPECT_EQ(world.Hands(kBipedA).pending_drop, released);
        EXPECT_EQ(StateOf(world.registry, kBipedA).ledger.receipt_cursor, released);
        EXPECT_EQ(StateOf(world.registry, kBipedA).ledger.carry.active_holds, 0U);

        world.registry.Find(kBipedA)->pending.push_back({command.tick, {}, {150, 0, 0}});
        const auto bytes = net::EncodeBodyCorrection(
            world.registry, kPredProfileEpoch, proxy(command.tick).revision);
        ASSERT_FALSE(bytes.empty());
        const auto next = world.MakeCommand(kBipedA, {}, body::kAxisMax);
        ASSERT_EQ(predicted.RecordInput(next), net::PredictionStatus::Predicted);
        const auto correction = predicted.Reconcile(command.tick, bytes, true);
        ASSERT_EQ(correction.status, net::PredictionStatus::Replayed);
        EXPECT_EQ(correction.reinserted, 0U);
        ASSERT_EQ(correction.replayed, 1U);
        // Prediction steps motion and recoil. Only the host runs the hands.
        auto reference = world.registry;
        ASSERT_EQ(reference.Find(kBipedA)->ledger.Admit(next).status, body::AdmitStatus::Accepted);
        body::StepHooks motion;
        motion.candidates =
            [scene = proxy(next.tick)](const auto&, const auto& state, auto& set, auto& work) {
                return scene.Gather(state, set, work);
            };
        ASSERT_EQ(body::StepBodies(reference, next.tick, motion).status,
                  body::StepStatus::Published);
        EXPECT_EQ(body::HashRegistry(predicted.group()), body::HashRegistry(reference));
        EXPECT_EQ(predicted.owner(), StateOf(reference, kBipedA));
        EXPECT_TRUE(predicted.group().Find(kBipedA)->pending.empty());
        EXPECT_EQ(predicted.owner().tick, next.tick);

        TwoBipedWorld replay;
        replay.registry = world.registry;
        replay.custody = world.custody;
        body::RestoredBodies restored;
        Luminumbra::world::GroundObjectStore ground;
        ASSERT_NO_FATAL_FAILURE(world.SaveAndReload(restored, ground));
        world.registry = std::move(restored.roster);
        world.custody = std::move(restored.custody);
        world.ground = std::move(ground);
        // Replay the same next input through real biped modules at both boundaries.
        const auto peer = world.MakeCommand(kBipedB);
        const auto actual = world.Step(next, peer);
        const auto repeated = replay.Step(next, peer);
        ASSERT_EQ(actual.status, body::StepStatus::Published);
        ASSERT_EQ(repeated.status, body::StepStatus::Published);
        EXPECT_EQ(body::HashPublications(repeated.published),
                  body::HashPublications(actual.published));
        EXPECT_EQ(body::HashRegistry(replay.registry), body::HashRegistry(world.registry));
        ASSERT_EQ(world.last_combat.custody.transfers.size(), 1U);
        EXPECT_EQ(world.last_combat.custody.transfers.front().sequence, released);
        EXPECT_EQ(replay.last_combat.custody.transfers, world.last_combat.custody.transfers);
        EXPECT_FALSE(world.Hands(kBipedA).object.valid());
        EXPECT_TRUE(world.custody.empty());
        EXPECT_NE(world.ground.find(item), nullptr);
        ASSERT_EQ(world.Step(world.MakeCommand(kBipedA), world.MakeCommand(kBipedB)).status,
                  body::StepStatus::Published);
        EXPECT_TRUE(world.last_combat.custody.transfers.empty());
    }
}

TEST(BodyModuleIsolation, LateGrabReleaseSurvivesCursorHandoffHoldAndReload) {
    for (const bool newer_first : {true, false}) {
        SCOPED_TRACE(newer_first);
        TwoBipedWorld world;
        constexpr std::uint64_t item = 87;
        world.SpawnItem(item, -700, 400);
        const auto grab = world.MakeCommand(kBipedA, {TwoBipedWorld::GrabEdge(item)});
        ASSERT_EQ(world.Step(grab, world.MakeCommand(kBipedB)).status, body::StepStatus::Published);
        ASSERT_TRUE(world.Hands(kBipedA).object.valid());
        auto up = TwoBipedWorld::GrabEdge(item);
        up.direction = body::EdgeDirection::Up;
        up.target.reset();
        const auto delayed = world.MakeCommand(kBipedA, {up});
        const auto sequence = delayed.edges.front().sequence;
        ASSERT_EQ(world.StepAdmitted().status, body::StepStatus::Published);
        const auto newer = world.MakeCommand(kBipedA, {TwoBipedWorld::GrabEdge(item)});
        auto& ledger = world.registry.Find(kBipedA)->ledger;
        auto state = ledger.state();
        if (newer_first) {
            ASSERT_EQ(ledger.Admit(newer).status, body::AdmitStatus::Accepted);
        }
        const auto admitted = ledger.Admit(delayed);
        ASSERT_TRUE(admitted.late);
        ASSERT_EQ(admitted.receipts.size(), 1U);
        ASSERT_EQ(admitted.receipts.front().status, body::EdgeStatus::Started);
        ASSERT_TRUE(ledger.Admit(delayed).receipts.empty());
        if (!newer_first) {
            ASSERT_EQ(ledger.Admit(newer).status, body::AdmitStatus::Accepted);
        }
        body::RestoredBodies before;
        Luminumbra::world::GroundObjectStore ground;
        ASSERT_NO_FATAL_FAILURE(world.SaveAndReload(before, ground));
        world.registry = std::move(before.roster);
        auto& owner = world.registry.Find(kBipedA)->ledger;
        state.ledger = owner.state().ledger;
        body::IntentLedger staged(std::move(state), owner.verb_support());
        ASSERT_EQ(staged.Admit(newer).status, body::AdmitStatus::Accepted);
        owner = std::move(staged);
        const auto held = world.StepAdmitted({}, FailDecision);
        ASSERT_EQ(held.held, 1U);
        EXPECT_EQ(world.Hands(kBipedA).pending_drop, sequence);
        EXPECT_TRUE(owner.state().ledger.releases.empty());
        ASSERT_TRUE(world.last_combat.custody.transfers.empty());
        body::RestoredBodies after;
        ASSERT_NO_FATAL_FAILURE(world.SaveAndReload(after, ground));
        world.registry = std::move(after.roster);
        ASSERT_EQ(world.StepAdmitted().status, body::StepStatus::Published);
        ASSERT_EQ(world.last_combat.custody.transfers.size(), 1U);
        EXPECT_EQ(world.last_combat.custody.transfers.front().sequence, sequence);
        EXPECT_NE(world.ground.find(item), nullptr);
        ASSERT_EQ(world.StepAdmitted().status, body::StepStatus::Published);
        EXPECT_TRUE(world.last_combat.custody.transfers.empty());
    }
}

TEST(BodyModuleIsolation, DeferredTargetsMustStillExistAfterSpends) {
    TwoBipedWorld world;
    constexpr std::uint64_t item = 84;
    world.SpawnItem(item, 700, 400);
    const auto take = world.MakeCommand(kBipedB, {TwoBipedWorld::GrabEdge(item)});
    ASSERT_EQ(world.Step(world.MakeCommand(kBipedA), take).status, body::StepStatus::Published);
    ASSERT_EQ(world.custody.size(), 1U);
    world.spenders.push_back({kBipedB, world.Hands(kBipedB).object});
    const auto plan = world.Plan();
    const body::CommandLinks links{&plan, world.registry, world.custody, world.ground};
    world.host_hooks = [&](body::StepHooks& hooks) {
        hooks.valid_deferred = [&](const auto& key, const auto& edge) {
            return links.Valid(*world.registry.Find(key), edge);
        };
    };
    ASSERT_TRUE(links.Valid(*world.registry.Find(kBipedA), TwoBipedWorld::GrabEdge(item)));
    auto absent = TwoBipedWorld::GrabEdge(item + 1);
    const auto press = world.MakeCommand(kBipedA, {absent, TwoBipedWorld::GrabEdge(item)});
    auto repeat = press;
    ++repeat.tick;
    ++repeat.command_sequence;
    repeat.pace = 2000;
    ASSERT_EQ(world.registry.Find(kBipedA)->ledger.Admit(repeat).status,
              body::AdmitStatus::Accepted);
    const auto step = world.Step(press, world.MakeCommand(kBipedB), {}, FailDecision);
    ASSERT_EQ(step.status, body::StepStatus::Published);
    ASSERT_EQ(step.held, 1U);
    ASSERT_EQ(world.last_combat.spent.size(), 1U);
    ASSERT_TRUE(world.custody.empty());
    const auto& ledger = world.registry.Find(kBipedA)->ledger;
    EXPECT_TRUE(ledger.state().ledger.queue.empty());
    EXPECT_EQ(ledger.state().ledger.receipt_cursor, press.edges.back().sequence);
    repeat.edges.clear();
    ASSERT_EQ(ledger.pending_commands().at(repeat.tick), repeat);
    EXPECT_EQ(
        std::ranges::count(ledger.history(), body::EdgeStatus::Refused, &body::EdgeReceipt::status),
        2);
    body::RestoredBodies restored;
    Luminumbra::world::GroundObjectStore ground;
    ASSERT_NO_FATAL_FAILURE(world.SaveAndReload(restored, ground));
}

TEST(BodyModuleIsolation, PickupReplacesGroundIdWithTheSurvivingCustodyKey) {
    TwoBipedWorld world;
    constexpr std::uint64_t item = 86;
    world.SpawnItem(item, 0, 400);
    auto stale = TwoBipedWorld::GrabEdge(item);
    if (!stale.target)
        FAIL() << "Expected the grab to target the spawned item";
    ++stale.target->generation;
    const auto wait = world.MakeCommand(kBipedA, {stale, TwoBipedWorld::GrabEdge(item)});
    const auto grab = world.MakeCommand(kBipedB, {TwoBipedWorld::GrabEdge(item)});
    const auto result = world.Step(wait, grab, {}, FailDecision);
    ASSERT_EQ(result.status, body::StepStatus::Published);
    ASSERT_EQ(world.custody.size(), 1U);
    ASSERT_EQ(world.custody.front().object.parent, kBipedB);
    const auto& ledger = StateOf(world.registry, kBipedA).ledger;
    ASSERT_EQ(ledger.queue.size(), 1U);
    EXPECT_EQ(ledger.receipt_cursor, wait.edges.front().sequence);
    EXPECT_EQ(ledger.queue.front().edge, wait.edges.back());
    body::RestoredBodies restored;
    Luminumbra::world::GroundObjectStore ground;
    ASSERT_NO_FATAL_FAILURE(world.SaveAndReload(restored, ground));
}

TEST(BodyModuleIsolation, FirstTickHoldRecoversAndAttachmentRollbackAllowsLastTickJumpAndGuard) {
    TwoBipedWorld world;
    body::BodyEdge jump;
    jump.verb_namespace = body::verbs::kCore;
    jump.verb = body::verbs::kJump;
    const auto first = world.MakeCommand(kBipedA, {jump});
    const auto held = world.Step(first, world.MakeCommand(kBipedB), {}, FailDecision);
    ASSERT_EQ(held.status, body::StepStatus::Published);
    ASSERT_EQ(held.held, 1U);
    const auto& initial = StateOf(world.registry, kBipedA);
    body::GroundMemory ground;
    body::BipedMemory motion;
    EXPECT_TRUE(body::ReadGround(*world.policy->profile, initial, ground));
    EXPECT_TRUE(body::ReadBiped(*world.policy->profile, initial, motion));
    EXPECT_FALSE(world.Hands(kBipedA).object.valid());
    EXPECT_EQ(world.Melee(kBipedA).phase, body::MeleePhase::Ready);
    ASSERT_EQ(initial.ledger.queue.size(), 1U);
    const auto deadline = initial.ledger.queue.front().deadline();
    ASSERT_GT(deadline, first.tick);
    for (auto tick = first.tick + 1; tick < deadline; ++tick) {
        const auto wait =
            world.Step(world.MakeCommand(kBipedA), world.MakeCommand(kBipedB), {}, FailDecision);
        ASSERT_EQ(wait.held, 1U);
    }
    const auto result =
        world.Step(world.MakeCommand(kBipedA), world.MakeCommand(kBipedB), {}, FailAttachments);
    ASSERT_EQ(result.status, body::StepStatus::Published);
    ASSERT_EQ(result.tick, deadline);
    ASSERT_EQ(result.restarts, 1U);
    EXPECT_GT(StateOf(world.registry, kBipedA).velocity_mm_s[1], 0);
    EXPECT_TRUE(StateOf(world.registry, kBipedA).ledger.queue.empty());
    EXPECT_EQ(StateOf(world.registry, kBipedA).ledger.receipt_cursor, first.edges.front().sequence);

    TwoBipedWorld guard;
    const auto defend = guard.MakeCommand(kBipedA, {TwoBipedWorld::GuardEdge()});
    ASSERT_EQ(guard.Step(defend, guard.MakeCommand(kBipedB), {}, FailAttachments).restarts, 1U);
    EXPECT_EQ(guard.Melee(kBipedA).guard, defend.edges.front().sequence);
    EXPECT_FALSE(guard.Hands(kBipedA).object.valid());
}

void FailSweep(body::StepHooks& hooks) {
    hooks.candidates = [inner = hooks.candidates](const body::BodyKey& key,
                                                  const body::BodyState& state,
                                                  body::CandidateSet& set,
                                                  body::WorkBudget& work) {
        return key == kBipedA ? body::SweepFault::UnknownGeometry : inner(key, state, set, work);
    };
}

body::BodyEdge DiveEdge() {
    body::BodyEdge dive;
    dive.verb_namespace = body::verbs::kModule;
    dive.module = 5;
    dive.verb = static_cast<std::uint8_t>(body::GroundVerb::Dive);
    dive.sector = 1;
    return dive;
}

TEST(BodyModuleIsolation, RestrictedHeldQueueRefusesOnlyExcessPresses) {
    TwoBipedWorld world(R"({"schema":"luminumbra.body_restriction.v1","id":"small",
                           "limits":{"queued_edges":1}})");
    const auto& initial = StateOf(world.registry, kBipedA);
    body::IntentCapture capture(
        kBipedA, initial.session_epoch, initial.control_epoch, world.policy->profile->verbs);
    auto up = TwoBipedWorld::GuardEdge();
    up.direction = body::EdgeDirection::Up;
    body::PollInput poll;
    poll.edges = {DiveEdge(), up, DiveEdge()};
    const auto captured = capture.Capture(poll);
    ASSERT_EQ(captured.accepted, 2U);
    ASSERT_EQ(captured.refused.size(), 1U);
    EXPECT_EQ(captured.refused.front().poll_index, 2U);
    EXPECT_EQ(captured.refused.front().reason, body::EdgeReason::Overflow);
    const auto first = world.MakeCommand(kBipedA, {DiveEdge(), DiveEdge()});
    const auto result = world.Step(first, world.MakeCommand(kBipedB), {}, FailSweep);
    ASSERT_EQ(result.held, 1U);
    auto& ledger = world.registry.Find(kBipedA)->ledger;
    ASSERT_EQ(ledger.state().ledger.queue.size(), 1U);
    EXPECT_EQ(ledger.state().ledger.queue.front().edge, first.edges.front());
    ASSERT_TRUE(ledger.resync_requested());
    const auto overflow = std::ranges::find(
        ledger.history(), first.edges.back().sequence, &body::EdgeReceipt::sequence);
    ASSERT_NE(overflow, ledger.history().end());
    EXPECT_EQ(overflow->status, body::EdgeStatus::Refused);
    EXPECT_EQ(overflow->reason, body::EdgeReason::Overflow);
    auto late = world.MakeCommand(kBipedA, {DiveEdge()});
    late.tick = first.tick;
    const auto admitted = ledger.Admit(late);
    ASSERT_TRUE(admitted.late);
    if (!admitted.overflow_range)
        FAIL() << "Expected the refused edge range";
    EXPECT_EQ(admitted.overflow_range->first, late.edges.front().sequence);
    EXPECT_EQ(admitted.overflow_range->last, late.edges.front().sequence);
    ASSERT_EQ(ledger.state().ledger.queue.size(), 1U);
    EXPECT_EQ(ledger.state().ledger.queue.front().edge, first.edges.front());
    body::RestoredBodies restored;
    Luminumbra::world::GroundObjectStore ground;
    ASSERT_NO_FATAL_FAILURE(world.SaveAndReload(restored, ground));
    world.registry = std::move(restored.roster);
    ASSERT_EQ(world.StepAdmitted().isolated, 0U);
    const auto& resumed = StateOf(world.registry, kBipedA);
    EXPECT_EQ(body::ActiveGroundAction(resumed), body::GroundAction::Dive);
    EXPECT_EQ(resumed.ledger.receipt_cursor, late.edges.front().sequence);

    auto mixed = world.MakeCommand(kBipedA, {TwoBipedWorld::GrabEdge(99), DiveEdge()});
    mixed.tick = resumed.tick;
    const auto plan = world.Plan();
    const body::CommandLinks links{&plan, world.registry, world.custody, world.ground};
    auto& owner = *world.registry.Find(kBipedA);
    const auto replay =
        owner.ledger.Admit(mixed, [&](const auto& edge) { return links.Valid(owner, edge); });
    ASSERT_TRUE(replay.late);
    ASSERT_EQ(replay.receipts.size(), 2U);
    EXPECT_EQ(replay.receipts.front().reason, body::EdgeReason::HostRefused);
    EXPECT_EQ(replay.receipts.back().status, body::EdgeStatus::Pending);
    ASSERT_EQ(owner.ledger.state().ledger.queue.size(), 1U);
    EXPECT_EQ(owner.ledger.state().ledger.queue.front().edge, mixed.edges.back());
    ASSERT_NO_FATAL_FAILURE(world.SaveAndReload(restored, ground));
}

TEST(BodyModuleIsolation, ASweepHoldDuringAttachmentRetryLeavesTheDiveCancellable) {
    TwoBipedWorld world;
    const auto dive = world.MakeCommand(kBipedA, {DiveEdge()});
    const auto original = world.registry.Find(kBipedA)->shapes;
    const auto stamina = StateOf(world.registry, kBipedA).stamina;
    int sweeps = 0;
    const auto retry = [&](body::StepHooks& hooks) {
        FailAttachments(hooks);
        hooks.candidates = [&, inner = hooks.candidates](
                               const auto& key, const auto& state, auto& set, auto& work) {
            if (key == kBipedA && ++sweeps == 2)
                return body::SweepFault::UnknownGeometry;
            return inner(key, state, set, work);
        };
    };
    const auto result = world.Step(dive, world.MakeCommand(kBipedB), {}, retry);
    ASSERT_EQ(result.status, body::StepStatus::Published);
    ASSERT_EQ(result.restarts, 2U);
    ASSERT_EQ(result.held, 1U);
    ASSERT_EQ(StateOf(world.registry, kBipedA).ledger.queue.size(), 1U);
    EXPECT_EQ(StateOf(world.registry, kBipedA).action_id, 0U);
    EXPECT_EQ(StateOf(world.registry, kBipedA).stamina, stamina);
    EXPECT_EQ(world.registry.Find(kBipedA)->shapes, original);
    body::RestoredBodies restored;
    Luminumbra::world::GroundObjectStore ground;
    ASSERT_NO_FATAL_FAILURE(world.SaveAndReload(restored, ground));
    world.registry = std::move(restored.roster);
    body::BodyEdge cancel;
    cancel.verb_namespace = body::verbs::kCore;
    cancel.verb = body::verbs::kCancel;
    cancel.addressed = dive.edges.front().sequence;
    const auto next = world.MakeCommand(kBipedA, {cancel});
    const auto recovered = world.Step(next, world.MakeCommand(kBipedB));
    ASSERT_EQ(recovered.status, body::StepStatus::Published);
    EXPECT_EQ(recovered.isolated, 0U);
    const auto& ledger = world.registry.Find(kBipedA)->ledger;
    EXPECT_EQ(ledger.state().action_id, 0U);
    EXPECT_TRUE(ledger.state().ledger.queue.empty());
    ASSERT_EQ(ledger.history().size(), 2U);
    EXPECT_EQ(ledger.history().front().status, body::EdgeStatus::Cancelled);
    EXPECT_EQ(ledger.history().back().status, body::EdgeStatus::Started);
    ASSERT_NO_FATAL_FAILURE(world.SaveAndReload(restored, ground));
}

TEST(BodyModuleIsolation, DiveStartsAndResumesOnlyAfterPostureCommits) {
    for (const bool initial : {true, false}) {
        SCOPED_TRACE(initial);
        TwoBipedWorld world;
        const auto next = [&] {
            return world.Step(world.MakeCommand(kBipedA), world.MakeCommand(kBipedB));
        };
        const auto reload = [&] {
            body::RestoredBodies restored;
            Luminumbra::world::GroundObjectStore ground;
            ASSERT_NO_FATAL_FAILURE(world.SaveAndReload(restored, ground));
            world.registry = std::move(restored.roster);
        };
        if (!initial) {
            ASSERT_EQ(next().isolated, 0U);
        }
        const auto before = StateOf(world.registry, kBipedA);
        const auto shapes = world.registry.Find(kBipedA)->shapes;
        const auto command = world.MakeCommand(kBipedA, {DiveEdge()});
        const auto held = world.Step(command, world.MakeCommand(kBipedB), {}, FailSweep);
        ASSERT_EQ(held.status, body::StepStatus::Published);
        ASSERT_EQ(held.held, 1U);
        const auto& state = StateOf(world.registry, kBipedA);
        EXPECT_EQ(state.action_id, 0U);
        EXPECT_EQ(state.action_phase, 0U);
        EXPECT_EQ(state.stamina, before.stamina);
        EXPECT_EQ(state.posture, before.posture);
        EXPECT_EQ(world.registry.Find(kBipedA)->shapes, shapes);
        ASSERT_EQ(state.ledger.queue.size(), 1U);
        EXPECT_EQ(state.ledger.queue.front().edge, command.edges.front());
        ASSERT_NO_FATAL_FAILURE(reload());
        ASSERT_EQ(next().status, body::StepStatus::Published);
        const auto started = StateOf(world.registry, kBipedA);
        ASSERT_EQ(body::ActiveGroundAction(started), body::GroundAction::Dive);
        ASSERT_EQ(started.action_phase, 1U);
        EXPECT_EQ(started.stamina, before.stamina - 200U);
        const auto prone = world.registry.Find(kBipedA)->shapes;
        EXPECT_NE(prone, shapes);
        const auto interrupt = [](body::StepHooks& hooks) {
            hooks.posture = [inner = hooks.posture](const auto& input, auto&... args) {
                const auto fault = inner(input, args...);
                return input.key == kBipedA ? body::SweepFault::CastBudget : fault;
            };
        };
        const auto paused =
            world.Step(world.MakeCommand(kBipedA), world.MakeCommand(kBipedB), {}, interrupt);
        ASSERT_EQ(paused.held, 1U);
        const auto& frozen = StateOf(world.registry, kBipedA);
        EXPECT_EQ(frozen.action_phase, started.action_phase);
        EXPECT_EQ(frozen.modules, started.modules);
        EXPECT_EQ(frozen.stamina, started.stamina);
        EXPECT_EQ(world.registry.Find(kBipedA)->shapes, prone);
        ASSERT_NO_FATAL_FAILURE(reload());
        for (int i = 1; i < body::ActionDuration(body::GroundAction::Dive); ++i) {
            const auto resumed = next();
            ASSERT_EQ(resumed.status, body::StepStatus::Published);
            ASSERT_EQ(resumed.isolated, 0U);
        }
        EXPECT_EQ(StateOf(world.registry, kBipedA).action_id, 0U);
        ASSERT_NO_FATAL_FAILURE(reload());
    }
}

TEST(BodyModuleIsolation, DelayedCommandsAndSweepFaultsStayEqualAcrossEveryReloadAndJoin) {
    TwoBipedWorld live;
    TwoBipedWorld peer;
    constexpr std::uint64_t item = 88;
    for (auto* world : {&live, &peer}) {
        world->SpawnItem(item, 700, 400);
    }
    std::mt19937 random(0x48554c44U);
    std::map<int, std::vector<body::BodyIntentV1>> arrivals;
    int held = 0;
    int late = 0;
    int early = 0;
    int active = 0;
    constexpr int inputs = 64;
    for (int frame = 1; frame <= inputs + 32; ++frame) {
        SCOPED_TRACE(frame);
        if (frame == 3) {
            // Hit the byte or count bound on the first attempted dive.
            Luminumbra::world::GroundObject filler;
            filler.id = 1000;
            filler.type = 7;
            filler.spawn_tick = 1;
            filler.x_mm = 15000;
            while (live.ground.insert(filler)) {
                ASSERT_TRUE(peer.ground.insert(filler));
                ++filler.id;
            }
            ASSERT_TRUE(Luminumbra::world::GroundObjectStore::valid(filler));
            ASSERT_FALSE(peer.ground.insert(filler));
            ASSERT_GT(filler.id, 1000U);
        }
        if (frame <= inputs) {
            // Each command is made two ticks ahead. Reorder both delayed and
            // future input, including new presses beside older releases.
            for (const auto key : {kBipedA, kBipedB}) {
                std::vector<body::BodyEdge> edges;
                std::int16_t forward = 0;
                if (key == kBipedA) {
                    forward = static_cast<std::int16_t>(static_cast<int>(random() % 6001) - 3000);
                    if (frame == 1 || random() % 6 == 0)
                        edges.push_back(DiveEdge());
                } else if (random() % 3 == 0) {
                    auto grab = TwoBipedWorld::GrabEdge(item);
                    if (random() % 2 == 0) {
                        grab.direction = body::EdgeDirection::Up;
                        grab.target.reset();
                    }
                    edges.push_back(grab);
                }
                if (random() % 7 == 0)
                    edges.push_back(TwoBipedWorld::GrabEdge(item + 1));
                auto command = live.MakeCommand(key, std::move(edges), forward);
                command.tick += 2;
                command.command_sequence += 2;
                const int delay = frame == 1 ? 0 : static_cast<int>(random() % 5);
                arrivals[frame + delay].push_back(std::move(command));
            }
        }
        auto& due = arrivals[frame];
        if (random() % 2 != 0)
            std::ranges::reverse(due);
        for (const auto& command : due) {
            const auto tick = static_cast<std::uint64_t>(frame);
            early += command.tick > tick;
            late += command.tick < tick;
            for (auto* world : {&live, &peer}) {
                const auto plan = world->Plan();
                const body::CommandLinks links{
                    &plan, world->registry, world->custody, world->ground};
                auto& owner = *world->registry.Find(command.key);
                const auto admission = owner.ledger.Admit(
                    command, [&](const auto& edge) { return links.Valid(owner, edge); });
                ASSERT_EQ(admission.status, body::AdmitStatus::Accepted);
            }
        }
        const bool fault = frame == 3 || (frame <= inputs && random() % 4 == 0);
        const auto inject = [fault](body::StepHooks& hooks) {
            if (fault)
                FailSweep(hooks);
        };
        const auto left = live.StepAdmitted({}, inject);
        const auto right = peer.StepAdmitted({}, inject);
        ASSERT_EQ(left.status, body::StepStatus::Published);
        ASSERT_EQ(right.status, body::StepStatus::Published);
        ASSERT_EQ(left.held, fault ? 1U : 0U);
        held += left.held != 0;
        active += StateOf(live.registry, kBipedA).action_id != 0;
        ASSERT_EQ(body::HashPublications(left.published), body::HashPublications(right.published));
        ASSERT_EQ(body::HashRegistry(live.registry), body::HashRegistry(peer.registry));
        ASSERT_EQ(live.custody, peer.custody);
        ASSERT_EQ(live.ground.objects(), peer.ground.objects());
        for (const auto key : {kBipedA, kBipedB}) {
            const auto& a = *live.registry.Find(key);
            const auto& b = *peer.registry.Find(key);
            ASSERT_EQ(a.ledger.state(), b.ledger.state());
            ASSERT_EQ(a.ledger.pending_commands(), b.ledger.pending_commands());
            ASSERT_EQ(a.shapes, b.shapes);
        }
        body::RestoredBodies restored;
        Luminumbra::world::GroundObjectStore ground;
        ASSERT_NO_FATAL_FAILURE(peer.SaveAndReload(restored, ground));
        peer.registry = std::move(restored.roster);
        peer.custody = std::move(restored.custody);
        peer.ground = std::move(ground);
        ASSERT_EQ(live.ground.objects(), peer.ground.objects());
        if (frame == 3) {
            // Retire the capacity fixture only after the full store round-trips.
            for (std::uint64_t id = 1000; live.ground.erase(id); ++id) {
                ASSERT_TRUE(peer.ground.erase(id));
            }
        }
    }
    EXPECT_GT(held, 0);
    EXPECT_GT(late, 0);
    EXPECT_GT(early, 0);
    EXPECT_GT(active, 0);
    for (const auto key : {kBipedA, kBipedB}) {
        const auto& ledger = live.registry.Find(key)->ledger;
        EXPECT_EQ(ledger.state().action_id, 0U);
        EXPECT_EQ(ledger.state().action_phase, 0U);
        EXPECT_TRUE(ledger.state().ledger.queue.empty());
        EXPECT_TRUE(ledger.state().ledger.releases.empty());
        EXPECT_TRUE(ledger.pending_commands().empty());
        EXPECT_EQ(ledger.state().ledger.receipt_cursor + 1,
                  key == kBipedA ? live.next_seq_a : live.next_seq_b);
    }
}

TEST(BodyModuleIsolation, FirstSweepFailureStillInitializesGroundForRecovery) {
    TwoBipedWorld world;
    const auto held =
        world.Step(world.MakeCommand(kBipedA), world.MakeCommand(kBipedB), {}, FailSweep);
    ASSERT_EQ(held.status, body::StepStatus::Published);
    ASSERT_EQ(held.held, 1U);
    body::GroundMemory ground;
    EXPECT_TRUE(body::ReadGround(*world.policy->profile, StateOf(world.registry, kBipedA), ground));
    const auto next = world.Step(world.MakeCommand(kBipedA), world.MakeCommand(kBipedB));
    ASSERT_EQ(next.status, body::StepStatus::Published);
    EXPECT_EQ(next.isolated, 0U);
    EXPECT_EQ(StateOf(world.registry, kBipedA).tick, 2U);
}

TEST(BodyModuleIsolation, HostAndBipedCheckpointsCoverEveryContactParticipant) {
    for (const bool complete : {true, false}) {
        SCOPED_TRACE(complete);
        TwoBipedWorld world;
        std::map<std::uint64_t, int> effects;
        world.host_hooks = [&](body::StepHooks& hooks) {
            hooks.checkpoint = [&](const body::BodyKey& key) -> std::function<void()> {
                if (!complete && key == kBipedB)
                    return {};
                return [&, id = key.id, count = effects[key.id]] {
                    effects[id] = count;
                };
            };
            hooks.contacts = [&](std::span<body::ContactBody> group, body::BodyKey& owner) {
                for (const auto& actor : group) {
                    if (actor.dropped)
                        continue;
                    if (actor.begin.key == kBipedA || complete)
                        ++effects[actor.begin.key.id];
                    if (actor.begin.key == kBipedA)
                        owner = actor.begin.key;
                }
                return owner.valid() ? body::SweepFault::PairBudget : body::SweepFault::None;
            };
        };
        world.SpawnItem(85, -700, 400);
        const auto grab = world.MakeCommand(kBipedA, {TwoBipedWorld::GrabEdge(85)});
        const auto result = world.Step(grab, world.MakeCommand(kBipedB));
        EXPECT_EQ(effects[kBipedA.id], 0);
        if (complete) {
            ASSERT_EQ(result.status, body::StepStatus::Published);
            EXPECT_EQ(result.contact_passes, 1U);
            EXPECT_EQ(effects[kBipedB.id], 1);
            EXPECT_EQ(world.last_combat.taken.size(), 1U);
        } else {
            EXPECT_EQ(result.status, body::StepStatus::Refused);
            EXPECT_EQ(result.contact_passes, 0U);
            EXPECT_TRUE(world.last_combat.taken.empty());
            EXPECT_NE(world.ground.find(85), nullptr);
        }
    }
}

TEST(BodyModuleIsolation, CloseStrikeReportAndRecoilMatchAfterContactRollback) {
    TwoBipedWorld clean;
    TwoBipedWorld retried;
    for (auto* world : {&clean, &retried}) {
        auto& ledger = world->registry.Find(kBipedB)->ledger;
        auto state = ledger.state();
        state.position_mm = {-700, 2, 1000};
        ledger = body::IntentLedger(state, world->policy->profile->verbs);
    }
    const auto drop_defender = [](body::StepHooks& hooks) {
        hooks.contacts = [inner = hooks.contacts](std::span<body::ContactBody> group,
                                                  body::BodyKey& owner) {
            const auto fault = inner(group, owner);
            if (fault != body::SweepFault::None)
                return fault;
            for (const auto& actor : group) {
                if (actor.begin.key == kBipedB && !actor.dropped) {
                    owner = actor.begin.key;
                    return body::SweepFault::PairBudget;
                }
            }
            return body::SweepFault::None;
        };
    };
    unsigned impacts = 0;
    for (int tick = 1; tick <= 20; ++tick) {
        SCOPED_TRACE(tick);
        std::vector<body::BodyEdge> attack;
        if (tick == 2)
            attack.push_back(TwoBipedWorld::MeleeEdge());
        const auto a = clean.MakeCommand(kBipedA, attack);
        const auto b = clean.MakeCommand(kBipedB);
        const auto reference = clean.Step(a, b);
        const auto result = retried.Step(a, b, {}, drop_defender);
        ASSERT_EQ(reference.status, body::StepStatus::Published);
        ASSERT_EQ(result.status, body::StepStatus::Published);
        ASSERT_EQ(result.contact_passes, 1U);
        EXPECT_EQ(body::HashRegistry(retried.registry), body::HashRegistry(clean.registry));
        EXPECT_EQ(body::HashPublications(result.published),
                  body::HashPublications(reference.published));
        const auto& report = retried.last_combat;
        EXPECT_EQ(report.impacts, clean.last_combat.impacts);
        ASSERT_EQ(report.custody.traces.size(), 2U);
        ASSERT_EQ(clean.last_combat.custody.traces.size(), 2U);
        for (std::size_t i = 0; i < report.custody.traces.size(); ++i) {
            const auto& trace = report.custody.traces[i];
            const auto& expected = clean.last_combat.custody.traces[i];
            EXPECT_EQ(trace.owner, expected.owner);
            EXPECT_EQ(trace.mass_g, expected.mass_g);
            EXPECT_EQ(trace.reason, expected.reason);
            EXPECT_EQ(trace.budget, expected.budget);
            EXPECT_EQ(trace.held.solids, expected.held.solids);
            EXPECT_EQ(trace.held.casts, expected.held.casts);
            EXPECT_EQ(trace.held.pairs, expected.held.pairs);
        }
        EXPECT_TRUE(report.taken.empty());
        EXPECT_TRUE(report.carried.empty());
        EXPECT_TRUE(report.spent.empty());
        EXPECT_TRUE(report.prop_releases.empty());
        EXPECT_TRUE(report.custody.transfers.empty());
        for (const auto& event : report.impacts) {
            ++impacts;
            EXPECT_EQ(event.id.target, kBipedB);
            EXPECT_GT(event.impulse_mm_s[2], 0);
            const auto& pending = retried.registry.Find(kBipedB)->pending;
            ASSERT_EQ(pending.size(), 1U);
            EXPECT_EQ(pending.front().delta_mm_s, event.impulse_mm_s);
        }
    }
    EXPECT_EQ(impacts, 1U);
}

TEST(BodyModuleIsolation, BeginPreservesTheOriginalClockBeforeAdvancingGuard) {
    TwoBipedWorld world;
    const auto guard = world.MakeCommand(kBipedA, {TwoBipedWorld::GuardEdge()});
    ASSERT_EQ(world.Step(guard, world.MakeCommand(kBipedB)).status, body::StepStatus::Published);
    const auto before = world.Melee(kBipedA);
    ASSERT_NE(before.guard, 0U);
    body::MeleeClock clock;
    body::MeleeState initial;
    ASSERT_TRUE(clock.Begin(*world.policy->profile,
                            StateOf(world.registry, kBipedA),
                            luminumbra::game::LiveEffects{}.Rules(),
                            {},
                            &initial));
    EXPECT_EQ(initial, before);
    EXPECT_EQ(clock.state.guard_age, before.guard_age + 1);
}

// Finding 1: A held body must not run entry.legality (no claim, no consumed key press,
// no custody split); a peer grabbing the same object in the same tick wins cleanly and
// saves/reloads through ValidateLinks.
TEST(BodyModuleIsolation, HeldBodyDoesNotClaimObjectOrConsumePressAndReloadsCleanly) {
    for (const Fault fault : {Fault::Decide, Fault::Settle}) {
        SCOPED_TRACE(fault == Fault::Decide ? "Decide" : "Settle");
        TwoBipedWorld world;
        // Settle initial slices.
        for (int i = 0; i < 2; ++i) {
            const auto warmup = world.Step(world.MakeCommand(kBipedA), world.MakeCommand(kBipedB));
            ASSERT_EQ(warmup.status, body::StepStatus::Published);
        }
        constexpr std::uint64_t kItem = 77;
        world.SpawnItem(kItem, 0, 400);
        const auto a_before = world.registry.Find(kBipedA)->ledger.state();
        const auto standing_shapes = world.registry.Find(kBipedA)->shapes;

        const auto cmd_a =
            world.MakeCommand(kBipedA, {TwoBipedWorld::GrabEdge(kItem)}, body::kAxisMax);
        const auto cmd_b = world.MakeCommand(kBipedB, {TwoBipedWorld::GrabEdge(kItem)});
        std::uint32_t held_mass = 0;
        const auto result = world.Step(cmd_a, cmd_b, {}, [&](body::StepHooks& hooks) {
            hooks.nominal_mass = [&, mass = hooks.nominal_mass](const body::BodyState& state) {
                const auto grams = mass(state);
                if (state.key == kBipedA)
                    held_mass = grams;
                return grams;
            };
            if (fault == Fault::Decide) {
                hooks.decide_modules = [inner = hooks.decide_modules](const body::DecideInput& in,
                                                                      body::BodyState& proposed,
                                                                      body::Decision& decision) {
                    const auto f = inner(in, proposed, decision);
                    EXPECT_EQ(f, body::SweepFault::None);
                    return in.key == kBipedA ? body::SweepFault::CastBudget : f;
                };
            } else {
                hooks.settle = [](const body::BodyKey& key, const body::BodyState& state) {
                    return !(key == kBipedA && state.velocity_mm_s[2] != 0);
                };
            }
        });
        ASSERT_EQ(result.status, body::StepStatus::Published);
        EXPECT_EQ(result.restarts, 1U);
        EXPECT_EQ(OutcomeOf(result, kBipedA)->isolation, body::Isolation::Held);
        EXPECT_EQ(OutcomeOf(result, kBipedB)->isolation, body::Isolation::None);

        EXPECT_EQ(held_mass, world.policy->profile->physical.mass_g);
        ASSERT_EQ(world.last_combat.custody.traces.size(), 1U);
        EXPECT_EQ(world.last_combat.custody.traces.front().owner, kBipedB);
        EXPECT_GT(world.last_combat.custody.traces.front().mass_g, held_mass);

        // Held body A: no claim, no carried shapes, Grab press still queued (not consumed).
        EXPECT_FALSE(world.Hands(kBipedA).object.valid());
        EXPECT_EQ(world.registry.Find(kBipedA)->shapes, standing_shapes);
        EXPECT_EQ(world.registry.Find(kBipedA)->ledger.state().position_mm, a_before.position_mm);
        EXPECT_EQ(world.registry.Find(kBipedA)->ledger.state().velocity_mm_s,
                  (std::array<std::int32_t, 3>{0, 0, 0}));
        ASSERT_EQ(world.registry.Find(kBipedA)->ledger.state().ledger.queue.size(), 1U);
        EXPECT_EQ(world.registry.Find(kBipedA)->ledger.state().ledger.queue.front().edge.sequence,
                  cmd_a.edges.front().sequence);

        // Healthy peer B won the item: hands, physics shapes, ground store and custody agree.
        EXPECT_EQ(world.Hands(kBipedB).object, luminumbra::game::GroundItemKey(kItem));
        EXPECT_GT(world.registry.Find(kBipedB)->shapes.count, standing_shapes.count);
        EXPECT_EQ(world.ground.find(kItem), nullptr);
        ASSERT_EQ(world.last_combat.taken.size(), 1U);
        EXPECT_EQ(world.last_combat.taken.front().owner, kBipedB);
        ASSERT_EQ(world.custody.size(), 1U);
        EXPECT_EQ(world.custody.front().object.parent, kBipedB);
        EXPECT_EQ(world.custody.front().object.key, luminumbra::game::GroundItemKey(kItem));

        body::RestoredBodies restored;
        Luminumbra::world::GroundObjectStore reloaded_ground;
        ASSERT_NO_FATAL_FAILURE(world.SaveAndReload(restored, reloaded_ground));

        // Resume stepping from the reloaded world cleanly.
        world.registry = std::move(restored.roster);
        world.custody = std::move(restored.custody);
        world.ground = std::move(reloaded_ground);
        const auto after_reload =
            world.Step(world.MakeCommand(kBipedA), world.MakeCommand(kBipedB));
        ASSERT_EQ(after_reload.status, body::StepStatus::Published);
        EXPECT_EQ(after_reload.isolated, 0U);
        EXPECT_FALSE(world.Hands(kBipedA).object.valid());
        EXPECT_EQ(world.Hands(kBipedB).object, luminumbra::game::GroundItemKey(kItem));
    }
}

// Finding 2: An attachments fault must never split world custody, physics shapes and
// BodyState — for simultaneous grabs, gifts in Decide, or already-held items.
TEST(BodyModuleIsolation, AttachmentFaultKeepsCustodyShapesAndBodyStateTogetherAndReloads) {
    // 2a: Two bodies grabbing the same object, first faults in hooks.attachments.
    {
        TwoBipedWorld world;
        for (int i = 0; i < 2; ++i)
            ASSERT_EQ(world.Step(world.MakeCommand(kBipedA), world.MakeCommand(kBipedB)).status,
                      body::StepStatus::Published);
        constexpr std::uint64_t kItem = 81;
        world.SpawnItem(kItem, 0, 400);
        const auto standing_shapes = world.registry.Find(kBipedA)->shapes;
        const auto cmd_a = world.MakeCommand(kBipedA, {TwoBipedWorld::GrabEdge(kItem)});
        const auto cmd_b = world.MakeCommand(kBipedB, {TwoBipedWorld::GrabEdge(kItem)});
        const auto result = world.Step(cmd_a, cmd_b, {}, [](body::StepHooks& hooks) {
            hooks.attachments = [inner = hooks.attachments](body::BodyState& state,
                                                            body::SweepShapeSet& shapes) {
                const auto f = inner(state, shapes);
                EXPECT_EQ(f, body::SweepFault::None);
                return state.key == kBipedA ? body::SweepFault::CastBudget : f;
            };
        });
        ASSERT_EQ(result.status, body::StepStatus::Published);
        EXPECT_EQ(result.restarts, 1U);
        EXPECT_EQ(OutcomeOf(result, kBipedA)->isolation, body::Isolation::Rolled);
        EXPECT_EQ(OutcomeOf(result, kBipedB)->isolation, body::Isolation::None);

        EXPECT_FALSE(world.Hands(kBipedA).object.valid());
        EXPECT_EQ(world.registry.Find(kBipedA)->shapes, standing_shapes);
        ASSERT_EQ(world.registry.Find(kBipedA)->ledger.state().ledger.queue.size(), 1U);
        EXPECT_EQ(world.registry.Find(kBipedA)->ledger.state().ledger.queue.front().edge.sequence,
                  cmd_a.edges.front().sequence);

        EXPECT_EQ(world.Hands(kBipedB).object, luminumbra::game::GroundItemKey(kItem));
        EXPECT_GT(world.registry.Find(kBipedB)->shapes.count, standing_shapes.count);
        EXPECT_EQ(world.ground.find(kItem), nullptr);
        ASSERT_EQ(world.last_combat.taken.size(), 1U);
        EXPECT_EQ(world.last_combat.taken.front().owner, kBipedB);
        ASSERT_EQ(world.custody.size(), 1U);
        EXPECT_EQ(world.custody.front().object.parent, kBipedB);

        body::RestoredBodies restored;
        Luminumbra::world::GroundObjectStore reloaded_ground;
        ASSERT_NO_FATAL_FAILURE(world.SaveAndReload(restored, reloaded_ground));
    }

    // 2b: A CombatGift delivered in Decide while hooks.attachments faults must leave
    // the gift on the ground, shapes unattached and hands empty.
    {
        TwoBipedWorld world;
        for (int i = 0; i < 2; ++i)
            ASSERT_EQ(world.Step(world.MakeCommand(kBipedA), world.MakeCommand(kBipedB)).status,
                      body::StepStatus::Published);
        constexpr std::uint64_t kGift = 82;
        world.SpawnItem(kGift, 5000, 5000);
        const auto standing_shapes = world.registry.Find(kBipedA)->shapes;
        const std::array<luminumbra::game::CombatGift, 1> gifts{{{kBipedA, kGift}}};
        const auto result = world.Step(
            world.MakeCommand(kBipedA),
            world.MakeCommand(kBipedB),
            gifts,
            [](body::StepHooks& hooks) {
                hooks.attachments = [inner = hooks.attachments](body::BodyState& state,
                                                                body::SweepShapeSet& shapes) {
                    const auto f = inner(state, shapes);
                    EXPECT_EQ(f, body::SweepFault::None);
                    return state.key == kBipedA ? body::SweepFault::BadShape : f;
                };
            });
        ASSERT_EQ(result.status, body::StepStatus::Published);
        EXPECT_TRUE(world.last_combat.taken.empty());
        EXPECT_NE(world.ground.find(kGift), nullptr);
        EXPECT_TRUE(world.custody.empty());
        EXPECT_FALSE(world.Hands(kBipedA).object.valid());
        EXPECT_EQ(world.registry.Find(kBipedA)->shapes, standing_shapes);

        body::RestoredBodies restored;
        Luminumbra::world::GroundObjectStore reloaded_ground;
        ASSERT_NO_FATAL_FAILURE(world.SaveAndReload(restored, reloaded_ground));
    }

    // 2c: Already holding an item, walking forward and pressing Drop while
    // hooks.attachments faults keeps ownership intact, updates carried pose and leaves Drop queued.
    {
        TwoBipedWorld world;
        for (int i = 0; i < 2; ++i)
            ASSERT_EQ(world.Step(world.MakeCommand(kBipedA), world.MakeCommand(kBipedB)).status,
                      body::StepStatus::Published);
        constexpr std::uint64_t kHeld = 83;
        world.SpawnItem(kHeld, -700, 400);
        ASSERT_EQ(world
                      .Step(world.MakeCommand(kBipedA, {TwoBipedWorld::GrabEdge(kHeld)}),
                            world.MakeCommand(kBipedB))
                      .status,
                  body::StepStatus::Published);
        ASSERT_EQ(world.Hands(kBipedA).object, luminumbra::game::GroundItemKey(kHeld));
        ASSERT_EQ(world.custody.size(), 1U);
        const auto pose_before = world.custody.front().object.pose.position_mm;
        const auto drop_cmd =
            world.MakeCommand(kBipedA, {world.DropEdge(world.Hands(kBipedA).grab)}, body::kAxisMax);
        const auto result =
            world.Step(drop_cmd, world.MakeCommand(kBipedB), {}, [](body::StepHooks& hooks) {
                hooks.attachments = [inner = hooks.attachments](body::BodyState& state,
                                                                body::SweepShapeSet& shapes) {
                    const auto f = inner(state, shapes);
                    EXPECT_EQ(f, body::SweepFault::None);
                    return state.key == kBipedA ? body::SweepFault::CastBudget : f;
                };
            });
        ASSERT_EQ(result.status, body::StepStatus::Published);
        EXPECT_EQ(world.Hands(kBipedA).object, luminumbra::game::GroundItemKey(kHeld));
        EXPECT_EQ(world.ground.find(kHeld), nullptr);
        ASSERT_EQ(world.custody.size(), 1U);
        EXPECT_GT(world.custody.front().object.pose.position_mm[2], pose_before[2])
            << "carried pose follows the walking holder even when attachment changes are rolled";
        ASSERT_EQ(world.registry.Find(kBipedA)->ledger.state().ledger.queue.size(), 1U);
        EXPECT_EQ(world.registry.Find(kBipedA)->ledger.state().ledger.queue.front().edge.sequence,
                  drop_cmd.edges.front().sequence);

        body::RestoredBodies restored;
        Luminumbra::world::GroundObjectStore reloaded_ground;
        ASSERT_NO_FATAL_FAILURE(world.SaveAndReload(restored, reloaded_ground));
    }
}

// Finding 3: LiveCombat::Contacts must not overwrite a forced_hold body's melee
// module slice with post-Begin() MeleeClock state (mid-swing phase advance or guard age).
TEST(BodyModuleIsolation, HeldBipedDoesNotAdvanceMeleeSliceOrGuardWhileHeld) {
    // 3a: Held on the final Windup tick must NOT advance elapsed or transition to Release.
    {
        TwoBipedWorld world;
        for (int i = 0; i < 2; ++i)
            ASSERT_EQ(world.Step(world.MakeCommand(kBipedA), world.MakeCommand(kBipedB)).status,
                      body::StepStatus::Published);
        ASSERT_EQ(world
                      .Step(world.MakeCommand(kBipedA, {TwoBipedWorld::MeleeEdge(1)}),
                            world.MakeCommand(kBipedB))
                      .status,
                  body::StepStatus::Published);
        ASSERT_EQ(world.Melee(kBipedA).phase, body::MeleePhase::Windup);
        const auto windup = world.Melee(kBipedA).windup;
        ASSERT_GT(windup, 1U);
        // Step up to the last Windup tick (elapsed == windup - 1).
        for (std::uint8_t step = 1; step < windup; ++step) {
            ASSERT_EQ(world.Step(world.MakeCommand(kBipedA), world.MakeCommand(kBipedB)).status,
                      body::StepStatus::Published);
        }
        ASSERT_EQ(world.Melee(kBipedA).phase, body::MeleePhase::Windup);
        ASSERT_EQ(world.Melee(kBipedA).elapsed, windup - 1U);
        const auto before_state = world.registry.Find(kBipedA)->ledger.state();
        const auto before_melee = world.Melee(kBipedA);

        const auto held = world.Step(
            world.MakeCommand(kBipedA), world.MakeCommand(kBipedB), {}, [](body::StepHooks& hooks) {
                hooks.decide_modules = [inner = hooks.decide_modules](const body::DecideInput& in,
                                                                      body::BodyState& proposed,
                                                                      body::Decision& decision) {
                    const auto f = inner(in, proposed, decision);
                    EXPECT_EQ(f, body::SweepFault::None);
                    return in.key == kBipedA ? body::SweepFault::CastBudget : f;
                };
            });
        ASSERT_EQ(held.status, body::StepStatus::Published);
        EXPECT_EQ(OutcomeOf(held, kBipedA)->isolation, body::Isolation::Held);
        EXPECT_EQ(world.registry.Find(kBipedA)->ledger.state().modules, before_state.modules);
        EXPECT_EQ(world.Melee(kBipedA), before_melee);
        EXPECT_EQ(world.registry.Find(kBipedA)->ledger.state().stamina, before_state.stamina);

        // Next healthy tick transitions Windup -> Release cleanly.
        ASSERT_EQ(world.Step(world.MakeCommand(kBipedA), world.MakeCommand(kBipedB)).status,
                  body::StepStatus::Published);
        EXPECT_EQ(world.Melee(kBipedA).phase, body::MeleePhase::Release);
    }

    // 3b: Held while guarding must NOT advance guard_age.
    {
        TwoBipedWorld world;
        for (int i = 0; i < 2; ++i)
            ASSERT_EQ(world.Step(world.MakeCommand(kBipedA), world.MakeCommand(kBipedB)).status,
                      body::StepStatus::Published);
        ASSERT_EQ(world
                      .Step(world.MakeCommand(kBipedA, {TwoBipedWorld::GuardEdge()}),
                            world.MakeCommand(kBipedB))
                      .status,
                  body::StepStatus::Published);
        ASSERT_NE(world.Melee(kBipedA).guard, 0U);
        ASSERT_EQ(world.Melee(kBipedA).guard_age, 0U);
        const auto before_state = world.registry.Find(kBipedA)->ledger.state();
        const auto before_melee = world.Melee(kBipedA);

        const auto held = world.Step(
            world.MakeCommand(kBipedA), world.MakeCommand(kBipedB), {}, [](body::StepHooks& hooks) {
                hooks.decide_modules = [inner = hooks.decide_modules](const body::DecideInput& in,
                                                                      body::BodyState& proposed,
                                                                      body::Decision& decision) {
                    const auto f = inner(in, proposed, decision);
                    EXPECT_EQ(f, body::SweepFault::None);
                    return in.key == kBipedA ? body::SweepFault::CastBudget : f;
                };
            });
        ASSERT_EQ(held.status, body::StepStatus::Published);
        EXPECT_EQ(OutcomeOf(held, kBipedA)->isolation, body::Isolation::Held);
        EXPECT_EQ(world.registry.Find(kBipedA)->ledger.state().modules, before_state.modules);
        EXPECT_EQ(world.Melee(kBipedA), before_melee);
    }
}

// Finding 4: A refused step restores every start checkpoint (both when late is empty
// and when late is non-empty), and never runs a wasted restart after an unrecoverable fault.
TEST(BodyModuleIsolation, RefusedStepRestoresCheckpointsAndStopsImmediatelyWhenUnrecoverable) {
    // 4a: Refusal at kMaxStepRestarts restores external module state and registry shapes.
    {
        TwoBipedWorld world;
        for (int i = 0; i < 2; ++i)
            ASSERT_EQ(world.Step(world.MakeCommand(kBipedA), world.MakeCommand(kBipedB)).status,
                      body::StepStatus::Published);
        constexpr std::uint64_t kItem = 91;
        world.SpawnItem(kItem, 0, 400);
        const auto shapes_before = world.registry.Find(kBipedA)->shapes;
        const auto hash_before = body::HashRegistry(world.registry);
        // Body A claims kItem in Read/Decide, then Contacts returns an invalid owner -> Refused.
        const auto refused = world.Step(
            world.MakeCommand(kBipedA, {TwoBipedWorld::GrabEdge(kItem)}),
            world.MakeCommand(kBipedB),
            {},
            [](body::StepHooks& hooks) {
                hooks.contacts = [inner = hooks.contacts](std::span<body::ContactBody> bodies,
                                                          body::BodyKey& owner) {
                    const auto f = inner(bodies, owner);
                    EXPECT_EQ(f, body::SweepFault::None);
                    owner = body::BodyKey{body::BodyKind::Avatar, 999, 1}; // not in roster
                    return body::SweepFault::BadShape;
                };
            });
        EXPECT_EQ(refused.status, body::StepStatus::Refused);
        EXPECT_EQ(refused.reason, body::RefusalReason::Pairs);
        EXPECT_EQ(body::HashRegistry(world.registry), hash_before);
        EXPECT_EQ(world.registry.Find(kBipedA)->shapes, shapes_before);
        EXPECT_TRUE(world.last_combat.taken.empty())
            << "refused step must rewind LiveCombat's report via start checkpoints";
        EXPECT_NE(world.ground.find(kItem), nullptr);
    }

    // 4b: Body 10 faults (holdable -> added to late) and Body 20 faults in the same
    // stage (unholdable -> Refused). StepBodies must return Refused on attempt 0
    // without restarting, and restore all checkpoints.
    {
        body::BodyRegistry registry = Build(Roster(), 2);
        Modules modules;
        std::uint64_t tick = 1;
        const Plan quiet = Quiet(Fault::Decide);
        body::StepHooks hooks = HooksFor(quiet, tick, modules);
        int decide_calls = 0;
        hooks.decide_modules =
            [&](const body::DecideInput& input, body::BodyState&, body::Decision& decision) {
                ++decide_calls;
                ++modules.calls[input.key.id];
                decision = body::DefaultDecision(input);
                if (input.key == Key(10) || input.key == Key(20))
                    return body::SweepFault::CastBudget;
                return body::SweepFault::None;
            };
        hooks.settle = [](const body::BodyKey& key, const body::BodyState&) {
            return key != Key(20); // Body 20 cannot even be held
        };
        const auto before = body::HashRegistry(registry);
        const auto result = body::StepBodies(registry, tick, hooks);
        EXPECT_EQ(result.status, body::StepStatus::Refused);
        EXPECT_EQ(result.reason, body::RefusalReason::Sweep);
        EXPECT_EQ(result.faulted, Key(20));
        EXPECT_EQ(result.restarts, 0U) << "must not restart once an unholdable body refused";
        EXPECT_EQ(decide_calls, 2) << "only Body 10 and Body 20 ran on attempt 0";
        EXPECT_EQ(modules.calls[10], 0) << "start checkpoint restored Body 10";
        EXPECT_EQ(modules.calls[20], 0) << "start checkpoint restored Body 20";
        EXPECT_EQ(body::HashRegistry(registry), before);
    }
}

// Finding 5: Returning an empty checkpoint closure for any due eligible body must fail
// closed (refuse the step on module faults), both directly and in a mixed BipedRoster.
TEST(BodyModuleIsolation, MissingCheckpointRefusesFailClosedInStepAndMixedBipedRoster) {
    // 5a: Direct StepBodies where Body 20 returns an empty checkpoint closure.
    for (const Fault fault : {Fault::Decide, Fault::Contacts}) {
        SCOPED_TRACE(fault == Fault::Decide ? "Decide" : "Contacts");
        Plan plan{.victim = Key(10), .fault = fault, .from = 1, .until = 1};
        body::BodyRegistry registry = Build({{Key(10), {0, 0, 0}}, {Key(20), {0, 0, 20000}}}, 2);
        Modules modules;
        std::uint64_t tick = 1;
        body::StepHooks hooks = HooksFor(plan, tick, modules);
        hooks.checkpoint = [&modules](const body::BodyKey& key) -> std::function<void()> {
            if (key == Key(20))
                return {}; // missing checkpoint
            const int saved = modules.calls[key.id];
            return [&modules, id = key.id, saved] {
                modules.calls[id] = saved;
            };
        };
        const auto before = body::HashRegistry(registry);
        const auto result = body::StepBodies(registry, tick, hooks);
        EXPECT_EQ(result.status, body::StepStatus::Refused);
        EXPECT_EQ(body::HashRegistry(registry), before);
        EXPECT_EQ(modules.calls[10], 0) << "valid checkpoints are still restored on refusal";
    }

    // 5b: Mixed BipedRoster + non-biped with stateful decide_modules and no checkpoint -> Refused.
    {
        const auto policy = body_course::CompilePolicy("balanced");
        body::BodyRegistry registry;
        body::BodyState biped_state = body_course::Standing();
        biped_state.key = kBipedA;
        biped_state.position_mm = {-5000, 2, 0};
        body::BodyEntry biped_entry(biped_state, policy->stances.sets[0]);
        biped_entry.profile = policy->motion;
        biped_entry.ledger = body::IntentLedger(biped_state, policy->profile->verbs);
        body::BodyIntentV1 biped_cmd = body_course::Forward();
        biped_cmd.key = kBipedA;
        biped_cmd.session_epoch = biped_cmd.control_epoch = 1;
        biped_cmd.tick = biped_cmd.command_sequence = 1;
        ASSERT_EQ(biped_entry.ledger.Admit(biped_cmd).status, body::AdmitStatus::Accepted);
        ASSERT_TRUE(registry.Add(std::move(biped_entry)));

        const body::BodyKey kCreature{body::BodyKind::Creature, 50, 1};
        body::BodyEntry other_entry(Initial(kCreature, {5000, 0, 0}), Standing());
        ASSERT_EQ(other_entry.ledger.Admit(Command(kCreature, 1)).status,
                  body::AdmitStatus::Accepted);
        ASSERT_TRUE(registry.Add(std::move(other_entry)));

        const body::CollisionLease lease{101, 1, 7, 44};
        body::MediumView medium;
        medium.valid = true;
        medium.generation = lease.generation;
        medium.tick = 1;
        medium.edit_revision = lease.edit_revision;
        medium.count = 1;
        medium.samples_taken = 2;
        medium.samples[0].token = 0;
        medium.samples[0].water = {body::FieldStatus::Absent, -1000.0f, {}};
        medium.content_hash = body::HashMedium(medium);
        const auto gather =
            [](const body::PathBox&, body::CandidateSet& set, body::WorkBudget& work) {
                const auto f = body::AddCandidate(set, Slab(), work);
                if (f != body::SweepFault::None)
                    return f;
                body::FinalizeCandidates(set);
                return body::SweepFault::None;
            };

        {
            luminumbra::game::BipedRoster roster;
            auto& entry = *registry.Find(kBipedA);
            const auto valid = entry.shapes;
            entry.shapes.count = entry.shapes.shapes.size() + 1;
            ASSERT_TRUE(policy->arms);
            EXPECT_FALSE(roster.Add(entry, policy, {}, medium, lease, 0, gather));
            EXPECT_EQ(roster.size(), 0U);
            EXPECT_FALSE(entry.legality);
            entry.shapes = valid;
            EXPECT_TRUE(roster.Add(entry, policy, {}, medium, lease, 0, gather));
        }

        // 5b: Host installed stateful decide_modules for non-biped without checkpoint -> fail
        // closed.
        {
            luminumbra::game::BipedRoster roster;
            ASSERT_TRUE(roster.Add(*registry.Find(kBipedA), policy, {}, medium, lease, 0, gather));
            int creature_calls = 0;
            body::StepHooks hooks;
            hooks.candidates = [](const body::BodyKey&,
                                  const body::BodyState&,
                                  body::CandidateSet& set,
                                  body::WorkBudget& work) {
                return body::AddCandidate(set, Slab(), work);
            };
            hooks.decide_modules = [&creature_calls](const body::DecideInput& in,
                                                     body::BodyState&,
                                                     body::Decision& decision) {
                ++creature_calls;
                decision = body::DefaultDecision(in);
                return body::SweepFault::None;
            };
            roster.Bind(hooks);
            hooks.decide_modules = [inner = hooks.decide_modules](const body::DecideInput& in,
                                                                  body::BodyState& proposed,
                                                                  body::Decision& decision) {
                const auto f = inner(in, proposed, decision);
                return in.key == kBipedA ? body::SweepFault::CastBudget : f;
            };
            const auto before = body::HashRegistry(registry);
            const auto result = body::StepBodies(registry, 1, hooks);
            roster.End();
            EXPECT_EQ(result.status, body::StepStatus::Refused);
            EXPECT_EQ(body::HashRegistry(registry), before);
            (void)creature_calls;
        }

        // 5c: Same mixed roster with pure default-motion creature (no extra module hooks) ->
        // Published.
        {
            luminumbra::game::BipedRoster roster;
            ASSERT_TRUE(roster.Add(*registry.Find(kBipedA), policy, {}, medium, lease, 0, gather));
            body::StepHooks hooks;
            hooks.candidates = [](const body::BodyKey&,
                                  const body::BodyState&,
                                  body::CandidateSet& set,
                                  body::WorkBudget& work) {
                return body::AddCandidate(set, Slab(), work);
            };
            roster.Bind(hooks);
            hooks.decide_modules = [inner = hooks.decide_modules](const body::DecideInput& in,
                                                                  body::BodyState& proposed,
                                                                  body::Decision& decision) {
                const auto f = inner(in, proposed, decision);
                return in.key == kBipedA ? body::SweepFault::CastBudget : f;
            };
            const auto result = body::StepBodies(registry, 1, hooks);
            roster.End();
            ASSERT_EQ(result.status, body::StepStatus::Published);
            EXPECT_EQ(OutcomeOf(result, kBipedA)->isolation, body::Isolation::Held);
            EXPECT_EQ(OutcomeOf(result, kCreature)->isolation, body::Isolation::None);
            EXPECT_GT(StateOf(registry, kCreature).position_mm[2], 0);
        }
    }
}

// Finding 7: SweptBoxOf covers mid-path motion that static begin/trial boxes miss,
// and both SweptBoxOf and PathBoxOf clamp oversized shape counts without OOB reads.
TEST(BodyModuleIsolation, SweptBoundsCoverMidPathOverlapAndClampOversizedShapes) {
    const auto touch = [](const body::PathBox& a, const body::PathBox& b) {
        for (std::size_t axis = 0; axis < 3; ++axis)
            if (a.max_mm[axis] < b.min_mm[axis] || b.max_mm[axis] < a.min_mm[axis])
                return false;
        return true;
    };
    constexpr std::int64_t margin = body::kContactGapMm + body::kDistanceSlackMm + 2;
    const auto shapes = Standing();

    // Mover starts at rest at z = 0, travels +1500 mm to hit a wall at z = 1500 (trial vel = 0).
    // Pinned peer sits stationary at z = 750 right in the middle of the swept segment.
    body::BodyState begin_state = Initial(Key(10), {0, 0, 0});
    body::BodyState trial_state = Initial(Key(10), {0, 0, 1500});
    body::BodyState pinned_state = Initial(Key(20), {0, 0, 750});

    // Static end-boxes miss the mid-path peer (the bug in the old fallback).
    const auto old_begin = body::PathBoxOf(begin_state, shapes, margin);
    const auto old_trial = body::PathBoxOf(trial_state, shapes, margin);
    const auto old_pinned = body::PathBoxOf(pinned_state, shapes, margin);
    ASSERT_FALSE(touch(old_begin, old_pinned));
    ASSERT_FALSE(touch(old_trial, old_pinned));

    // SweptBoxOf covers [start, start + delta_mm] and detects the overlap.
    body::SweepBody mover;
    mover.key = Key(10);
    mover.shapes = shapes;
    mover.start = {begin_state.position_mm, 0};
    mover.delta_mm = {0, 0, 1500};
    body::SweepBody pinned;
    pinned.key = Key(20);
    pinned.shapes = shapes;
    pinned.start = {pinned_state.position_mm, 0};
    EXPECT_TRUE(touch(body::SweptBoxOf(mover, margin), body::SweptBoxOf(pinned, margin)));

    // Empty shape set returns an inverted box that overlaps nothing.
    body::SweepBody empty = pinned;
    empty.shapes = {};
    EXPECT_FALSE(touch(body::SweptBoxOf(mover, margin), body::SweptBoxOf(empty, margin)));

    // Oversized shape count is clamped cleanly without out-of-bounds reads.
    body::SweepShapeSet valid_full;
    valid_full.count = body::kSweepShapeBudget;
    for (std::size_t i = 0; i < body::kSweepShapeBudget; ++i)
        valid_full.shapes[i] = shapes.shapes[0];
    body::SweepShapeSet oversized = valid_full;
    oversized.count = body::kSweepShapeBudget + 6;
    EXPECT_EQ(body::PathBoxOf(begin_state, oversized, margin).min_mm,
              body::PathBoxOf(begin_state, valid_full, margin).min_mm);
    EXPECT_EQ(body::PathBoxOf(begin_state, oversized, margin).max_mm,
              body::PathBoxOf(begin_state, valid_full, margin).max_mm);
    body::SweepBody full_body = mover;
    full_body.shapes = valid_full;
    body::SweepBody over_body = mover;
    over_body.shapes = oversized;
    EXPECT_EQ(body::SweptBoxOf(over_body, margin).min_mm,
              body::SweptBoxOf(full_body, margin).min_mm);
    EXPECT_EQ(body::SweptBoxOf(over_body, margin).max_mm,
              body::SweptBoxOf(full_body, margin).max_mm);
}

// Finding 8: A touching peer hitting a forced_hold body must get the real mass-weighted
// pair impulse split (not 50/50), and a forced_hold body must report zero applied impulse.
TEST(BodyModuleIsolation, TouchingHeldBodyKeepsMassWeightedImpulseAndZeroesAppliedImpulse) {
    constexpr std::uint32_t kHeavyMassG = 80000;
    constexpr std::uint32_t kLightMassG = 10000;
    const auto make_roster = [] {
        body::BodyRegistry reg;
        for (const auto& [key, z] :
             {std::pair{Key(10), std::int64_t{0}}, std::pair{Key(20), std::int64_t{650}}}) {
            body::BodyEntry entry(Initial(key, {0, 0, z}), Standing());
            for (std::uint64_t tick = 1; tick <= 2; ++tick) {
                body::BodyIntentV1 cmd = Command(key, tick);
                cmd.axes[static_cast<std::size_t>(body::BodyAxis::Forward)] =
                    (key == Key(20) && tick == 2) ? static_cast<std::int16_t>(-body::kAxisMax) : 0;
                cmd.pace = (key == Key(20) && tick == 2) ? 65535 : 0;
                EXPECT_EQ(entry.ledger.Admit(cmd).status, body::AdmitStatus::Accepted);
            }
            EXPECT_TRUE(reg.Add(std::move(entry)));
        }
        return reg;
    };

    // Reference: Body 10 stands still cleanly with mass 80 kg; Body 20 (10 kg) runs into it.
    body::BodyRegistry ref = make_roster();
    body::StepHooks ref_hooks;
    ref_hooks.candidates = [](const body::BodyKey&,
                              const body::BodyState&,
                              body::CandidateSet& set,
                              body::WorkBudget& budget) {
        return body::AddCandidate(set, Slab(), budget);
    };
    ref_hooks.decide = [](const body::DecideInput& in) {
        body::Decision d = body::DefaultDecision(in);
        d.mass_g = in.key == Key(10) ? kHeavyMassG : kLightMassG;
        return d;
    };
    ASSERT_EQ(body::StepBodies(ref, 1, ref_hooks).status, body::StepStatus::Published);
    ASSERT_EQ(body::StepBodies(ref, 2, ref_hooks).status, body::StepStatus::Published);
    ASSERT_EQ(ref.Find(Key(10))->pending.size(), 1U);
    ASSERT_EQ(ref.Find(Key(20))->pending.size(), 1U);
    const auto ref_heavy = ref.Find(Key(10))->pending.front().delta_mm_s;
    const auto ref_light = ref.Find(Key(20))->pending.front().delta_mm_s;
    // 80 kg vs 10 kg => light body receives ~8x the impulse of the heavy body.
    ASSERT_GT(std::abs(ref_light[2]), std::abs(ref_heavy[2]) * 4);

    // Rebuild from the canonical state between ticks. Neither the previous
    // decision nor a failed replacement is a source of nominal mass.
    for (const auto& [reload, wrote_mass] : {std::pair{false, false},
                                             std::pair{false, true},
                                             std::pair{true, false},
                                             std::pair{true, true}}) {
        SCOPED_TRACE(reload);
        SCOPED_TRACE(wrote_mass);
        body::BodyRegistry faulty = make_roster();
        auto warmup = ref_hooks;
        warmup.decide = [](const body::DecideInput& in) {
            auto d = body::DefaultDecision(in);
            d.mass_g = 12345;
            return d;
        };
        ASSERT_EQ(body::StepBodies(faulty, 1, warmup).status, body::StepStatus::Published);
        if (reload) {
            body::BodyRegistry restored;
            for (const auto& entry : faulty.entries()) {
                body::BodyEntry copy(entry.ledger.state(), entry.shapes);
                copy.pending = entry.pending;
                for (const auto& command : entry.ledger.pending_commands())
                    ASSERT_EQ(copy.ledger.Admit(command.second).status,
                              body::AdmitStatus::Accepted);
                ASSERT_TRUE(restored.Add(std::move(copy)));
            }
            ASSERT_EQ(body::HashRegistry(restored), body::HashRegistry(faulty));
            faulty = std::move(restored);
        }
        auto hooks = ref_hooks;
        hooks.checkpoint = [](const body::BodyKey&) {
            return [] {
            };
        };
        hooks.nominal_mass = [](const body::BodyState& state) {
            return state.key == Key(10) ? kHeavyMassG : kLightMassG;
        };
        hooks.decide_modules = [decide = hooks.decide, wrote_mass](const body::DecideInput& in,
                                                                   body::BodyState&,
                                                                   body::Decision& d) {
            if (in.key == Key(10)) {
                if (wrote_mass)
                    d.mass_g = 0U - kLightMassG;
                return body::SweepFault::CastBudget;
            }
            d = decide(in);
            return body::SweepFault::None;
        };
        faulty.Find(Key(10))->pending.push_back({1, Key(20), {0, 0, 500}});
        const auto step = body::StepBodies(faulty, 2, hooks);
        ASSERT_EQ(step.status, body::StepStatus::Published);
        EXPECT_EQ(OutcomeOf(step, Key(10))->isolation, body::Isolation::Held);
        EXPECT_EQ(PublicationOf(step, Key(10))->impulse_applied_mm_s,
                  (std::array<std::int32_t, 3>{}));
        EXPECT_EQ(faulty.Find(Key(10))->pending, ref.Find(Key(10))->pending);
        EXPECT_EQ(faulty.Find(Key(20))->pending, ref.Find(Key(20))->pending);
    }

    // Even two successful decisions can sum to more than a 32-bit mass.
    auto large = make_roster();
    ref_hooks.decide = [](const body::DecideInput& in) {
        auto d = body::DefaultDecision(in);
        d.mass_g = in.key == Key(10) ? 0U - kLightMassG : kLightMassG;
        return d;
    };
    ASSERT_EQ(body::StepBodies(large, 1, ref_hooks).status, body::StepStatus::Published);
    ASSERT_EQ(body::StepBodies(large, 2, ref_hooks).status, body::StepStatus::Published);
    ASSERT_EQ(large.Find(Key(10))->pending.size(), 1U);
    ASSERT_EQ(large.Find(Key(20))->pending.size(), 1U);
    EXPECT_EQ(large.Find(Key(10))->pending.front().delta_mm_s[2], 0);
    EXPECT_GT(std::abs(large.Find(Key(20))->pending.front().delta_mm_s[2]), std::abs(ref_light[2]));
}

// Finding 9: GroundActions::Save/Restore and BipedRoster/LiveCombat checkpoints restore
// in place without ending object lifetime while pointers/references exist.
TEST(BodyModuleIsolation, CheckpointsRestoreInPlaceWithoutEndingObjectLifetime) {
    static_assert(std::is_copy_assignable_v<body::GroundActions::Snapshot>);
    const auto policy = body_course::CompilePolicy("balanced");
    body::BodyState state = body_course::Standing();
    state.key = kBipedA;
    body::BodyEntry entry(state, policy->stances.sets[0]);
    body::CandidateSet frozen;
    body::WorkBudget work;
    body::GroundActions actions{{*policy->profile, policy->stances, {}}, entry, frozen, work};
    const body::GroundActions* const addr = &actions;
    const body::GroundActions& ref = actions;

    const auto saved = actions.Save();
    actions.biped.input.load.gear_g = 1234;
    actions.biped.input.posture.lean_lock = true;
    actions.biped.input.turn_cap = 512;
    actions.work.casts.accepted = 7;
    actions.memory.rearm = 5;
    actions.water.immersed_mm = 300;
    actions.modifiers.mass_g = 99999;
    actions.travel.count = 2;
    actions.fault = body::SweepFault::CastBudget;
    actions.incident_y_mm_s = -4321;

    actions.Restore(saved);
    EXPECT_EQ(&actions, addr);
    EXPECT_EQ(ref.biped.input.load.gear_g, saved.input.load.gear_g);
    EXPECT_EQ(ref.biped.input.posture.lean_lock, saved.input.posture.lean_lock);
    EXPECT_EQ(ref.biped.input.turn_cap, saved.input.turn_cap);
    EXPECT_EQ(ref.work, saved.work);
    EXPECT_EQ(ref.memory.rearm, saved.memory.rearm);
    EXPECT_EQ(ref.water.immersed_mm, saved.water.immersed_mm);
    EXPECT_EQ(ref.modifiers.mass_g, saved.modifiers.mass_g);
    EXPECT_EQ(ref.travel.count, saved.travel.count);
    EXPECT_EQ(ref.fault, saved.fault);
    EXPECT_EQ(ref.incident_y_mm_s, saved.incident_y_mm_s);

    // Repeated rollbacks in one tick through BipedRoster + LiveCombat stay coherent.
    TwoBipedWorld world;
    for (int i = 0; i < 2; ++i)
        ASSERT_EQ(world.Step(world.MakeCommand(kBipedA), world.MakeCommand(kBipedB)).status,
                  body::StepStatus::Published);
    const auto result = world.Step(
        world.MakeCommand(kBipedA, {}, body::kAxisMax),
        world.MakeCommand(kBipedB, {}, body::kAxisMax),
        {},
        [](body::StepHooks& hooks) {
            hooks.decide_modules = [inner = hooks.decide_modules](const body::DecideInput& in,
                                                                  body::BodyState& proposed,
                                                                  body::Decision& decision) {
                const auto f = inner(in, proposed, decision);
                return in.key == kBipedA ? body::SweepFault::CastBudget : f;
            };
            hooks.attachments = [inner = hooks.attachments](body::BodyState& s,
                                                            body::SweepShapeSet& shapes) {
                const auto f = inner(s, shapes);
                return s.key == kBipedB ? body::SweepFault::CastBudget : f;
            };
        });
    ASSERT_EQ(result.status, body::StepStatus::Published);
    EXPECT_EQ(result.restarts, 2U);
    EXPECT_EQ(OutcomeOf(result, kBipedA)->isolation, body::Isolation::Held);
    EXPECT_EQ(OutcomeOf(result, kBipedB)->isolation, body::Isolation::Rolled);
    ASSERT_EQ(world.Step(world.MakeCommand(kBipedA), world.MakeCommand(kBipedB)).status,
              body::StepStatus::Published);
}

// Finding 10: A Contacts fault on an already-isolated body must not overwrite its
// earlier Sweep cause with Pairs.
TEST(BodyModuleIsolation, ContactsFaultDoesNotOverwriteEarlierSweepCause) {
    body::BodyRegistry registry;
    for (const auto& [key, at] : {std::pair{Key(10), std::array<std::int64_t, 3>{-20000, 2, 0}},
                                  std::pair{Key(20), std::array<std::int64_t, 3>{0, 2, 0}}}) {
        body::BodyState state = Initial(key, at);
        state.support.kind = body::SupportKind::Rigid;
        state.support.normal[1] = body::kQ15One;
        state.support.support_id = body::TargetDigest(Slab().target);
        body::BodyEntry entry(state, Standing());
        body::BodyIntentV1 cmd = Command(key, 1);
        if (key == Key(20)) {
            cmd.axes[static_cast<std::size_t>(body::BodyAxis::Strafe)] = body::kAxisMax;
        }
        ASSERT_EQ(entry.ledger.Admit(cmd).status, body::AdmitStatus::Accepted);
        ASSERT_TRUE(registry.Add(std::move(entry)));
    }
    body::SweepCandidate wall;
    wall.kind = body::CandidateKind::Box;
    wall.priority = body::Obstruction::Solid;
    wall.target.kind = body::CandidateKind::Box;
    wall.target.geometry = body::detail::SolidId({1, 1, 0}, 2);
    wall.origin_mm = {0, 1000, 1360};
    wall.half_mm = {20000, 1000, 1000};

    body::StepHooks hooks;
    hooks.checkpoint = [](const body::BodyKey&) {
        return std::function<void()>([] {});
    };
    hooks.candidates = [wall](const body::BodyKey& key,
                              const body::BodyState&,
                              body::CandidateSet& set,
                              body::WorkBudget& budget) {
        if (const auto f = body::AddCandidate(set, Slab(), budget); f != body::SweepFault::None)
            return f;
        if (key == Key(20)) {
            if (const auto f = body::AddCandidate(set, wall, budget); f != body::SweepFault::None)
                return f;
            // Leave exactly one motion pass so Pass 0 moves to the wall and Pass 1 hits PassBudget.
            for (std::uint32_t i = 0; i + 1 < body::kSweepPassBudget; ++i)
                (void)body::WorkBudget::take(budget.passes, body::kSweepPassBudget);
        }
        return body::SweepFault::None;
    };
    hooks.contacts = [](std::span<body::ContactBody> bodies, body::BodyKey& owner) {
        for (const auto& participant : bodies) {
            if (participant.begin.key == Key(20) && !participant.dropped) {
                owner = Key(20);
                return body::SweepFault::PairBudget;
            }
        }
        return body::SweepFault::None;
    };
    const auto result = body::StepBodies(registry, 1, hooks);
    ASSERT_EQ(result.status, body::StepStatus::Published);
    EXPECT_EQ(result.contact_passes, 1U);
    const auto* outcome = OutcomeOf(result, Key(20));
    ASSERT_NE(outcome, nullptr);
    EXPECT_EQ(outcome->isolation, body::Isolation::Stopped);
    EXPECT_EQ(outcome->fault, body::SweepFault::PassBudget);
    EXPECT_EQ(outcome->cause, body::RefusalReason::Sweep);
}

// Finding 12: IntegrateAndConstrain must skip posture expansion (expand_to) when
// ProveTurn or GrantTurn already faulted.
TEST(BodyModuleIsolation, TurnFaultSkipsPostureExpansion) {
    body::SweepShapeSet crouched;
    crouched.count = 1;
    crouched.shapes[0] = {.role = 0, .index = 0, .a = {0, 300, 0}, .b = {0, 900, 0}, .radius = 300};
    const auto standing = Standing();

    body::CandidateSet scene;
    body::WorkBudget gather_budget;
    ASSERT_EQ(body::AddCandidate(scene, Slab(), gather_budget), body::SweepFault::None);
    body::FinalizeCandidates(scene);

    body::BodyState state = Initial(Key(10), {0, 2, 0});
    state.support.kind = body::SupportKind::Rigid;
    state.support.support_id = body::TargetDigest(Slab().target);
    state.support.normal[1] = body::kQ15One;

    // 3 casts left: pass 0 takes #1, support takes #2, ProveTurn base takes #3, and
    // ProveTurn target fails with CastBudget (1 rejected cast). expand_to must not run.
    body::WorkBudget budget;
    budget.casts.accepted = body::kSweepCastBudget - 3;
    body::MotionRequest request;
    request.delta_yaw = 10 * 256;
    request.expand_to = &standing;
    body::MotionResult motion;
    const auto fault = body::IntegrateAndConstrain(
        state, crouched, request, scene, body::MotionProfile{}, budget, motion);
    EXPECT_EQ(fault, body::SweepFault::CastBudget);
    EXPECT_FALSE(motion.expanded);
    EXPECT_FALSE(motion.expansion_refused);
    EXPECT_EQ(budget.casts.rejected, 1U);
}

TEST(BodyModuleIsolation, CorrectionChecksEachParticipantsOwnQueueLimit) {
    const auto policy = body_course::CompilePolicy(
        "balanced", R"({"schema":"luminumbra.body_restriction.v1","id":"small",
                        "limits":{"queued_edges":1}})");
    for (const auto key : {kPredOther, kPredOwner}) {
        SCOPED_TRACE(key.id);
        auto group = PredGroup();
        group.Find(kPredOther)->legality = [](const body::LegalityQuery&) {
            return body::LegalityVerdict::Wait();
        };
        net::BodyPrediction prediction(
            group, kPredOwner, kPredProfileEpoch, Proxy, policy->profile);
        ASSERT_EQ(prediction.RecordInput(Command(kPredOwner, 1)), net::PredictionStatus::Predicted);
        auto host = prediction.group();
        auto& ledger = host.Find(key)->ledger;
        // Encode a well-formed correction under the unrestricted host profile.
        // Only a receiver whose local limit is one must reject these two presses.
        ledger = body::IntentLedger(ledger.state());
        auto command = Command(key, 1);
        command.edges = {DiveEdge(), DiveEdge()};
        command.edges.front().sequence = 1;
        command.edges.back().sequence = 2;
        ASSERT_TRUE(ledger.Admit(command).late);
        ASSERT_EQ(ledger.state().ledger.queue.size(), 2U);
        const auto bytes = net::EncodeBodyCorrection(host, kPredProfileEpoch, Proxy(1).revision);
        ASSERT_FALSE(bytes.empty());
        ASSERT_EQ(prediction.RecordInput(Command(kPredOwner, 2)), net::PredictionStatus::Predicted);
        const auto result = prediction.Reconcile(1, bytes, true);
        if (key == kPredOwner) {
            EXPECT_EQ(result.status, net::PredictionStatus::Invalid);
            EXPECT_TRUE(prediction.owner().ledger.queue.empty());
        } else {
            ASSERT_EQ(result.status, net::PredictionStatus::Replayed);
            EXPECT_EQ(result.replayed, 1U);
            EXPECT_EQ(StateOf(prediction.group(), key).ledger.queue, ledger.state().ledger.queue);
            EXPECT_EQ(prediction.group().Find(kPredOwner)->ledger.verb_support().QueueLimit(), 1U);
        }
    }
}

} // namespace
