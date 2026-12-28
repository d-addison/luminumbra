#pragma once

// One fixed tick for every participating body.
//
// StepBodies is the pure tick pipeline the hosts and the prediction adapter
// share. The stages run for the whole roster in typed-key order, never in
// storage or ECS order:
//
//   Read      resolve each due, eligible body's next ledger tick (no mutation)
//             and take the impulses queued by the previous step
//   Decide    turn the resolved intent into a wanted velocity and a cost
//   Propose   add the queued impulses to the wanted velocity
//   Sweep     constrain against the frozen world and each neighbour's proposed path
//   PoseBegin pose digest at the tick's start boundary
//   PoseEnd   pose digest at the settled end boundary
//   Contacts  evaluate contacts and queue pair impulses for the next step
//   Settle    debit the cost once and validate the state that would publish
//   Publish   commit every ledger, then publish one settled record per body
//
// Nothing is changed until every body has settled. A fault that belongs to ONE
// body's motion (a pass, cast, probe, pair or candidate budget, an arithmetic
// overflow, a refused gather, a posture the budget could not check) never
// blocks the others: that body is isolated and still publishes, once, so its
// ledger advances exactly once and the tick is never repeated for it.
//
//   Stopped   the swept pose where its motion stopped, proven free of overlap
//             at the end of the tick against the world and every neighbour's
//             final path. It keeps the velocity the contacts left it.
//   Held      the pose it began the tick in, proven the same way. Its velocity
//             is zero and its support and remainders are as they were.
//   Unproven  the pose it began the tick in, which could not be proven (the
//             candidate set itself failed, or a neighbour ends inside it). The
//             outcome is marked so hosts and traces can see it.
//   Rolled    a posture change the budget could not check was dropped; the
//             body keeps its swept pose and its previous shapes.
//
// Stopped motion still pays its cost. Held and Unproven bodies wait on presses,
// record releases and discard the decision and its cost. Stateful decisions
// restart fully held if the sweep or posture cannot commit, provided the host
// supplies `StepHooks::checkpoint`; without one (or past kMaxStepRestarts) the
// body is held in place and the module members stay as the decision wrote them,
// so a motion fault never refuses the step. Neighbours see the original shapes
// and a frozen path.
//
// A fault in one body's MODULE hooks is isolated the same way, provided the
// host supplies `StepHooks::checkpoint` (without it nothing proves the module's
// own members can be put back, and the fault still refuses the step):
//
//   decide_modules faulted     the body is Held for the whole tick: no turn, no
//                              motion, no stamina cost. The step starts again
//                              from the module members as they were before it
//                              began, with that body held, so its half-written
//                              module state cannot leak into anything.
//   attachments faulted        the attachment change is dropped (Rolled): the
//                              body keeps its swept pose and its shapes. Same
//                              restart.
//   contacts faulted           the attacker the hook names is dropped from the
//                              contacts pass (ContactBody::dropped, Rolled) and
//                              the pass runs again from the same snapshot, once
//                              per attacker, in key order.
//   encode or settle refused   the body is Held and the step starts again, if
//                              the state it began the tick in encodes and
//                              settles.
//   a pair fault that names no body that can still change
//                              the bodies whose swept bounds touch the bodies
//                              it names are Held; none named: every body that
//                              can still change.
//
// A body Held or Unproven by any of this is counted in BodyEntry::held_ticks
// (consecutive ticks) and BodyOutcome::held_ticks, so a permanent fault shows.
//
// What still makes the whole step Refused (nothing changes; the host logs the
// reason once): a body whose begin state cannot be encoded or settled, a
// module hook that faults without a checkpoint, a contacts fault that names no
// body of the roster or one already dropped, and a restart budget
// (kMaxStepRestarts) that ran out. No ledger, impulse queue or publication
// moves, and the same tick can run again and produces exactly what a first
// attempt would.
//
// A body whose ledger is not at tick - 1 is NotDue and a body the frozen view
// does not cover is Waiting; both are skipped without consuming anything.

#include "body/BodyRegistry.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

namespace luminumbra::body {

enum class StepStage : std::uint8_t {
    Read = 0,
    Decide,
    Propose,
    Sweep,
    PoseBegin,
    PoseEnd,
    Contacts,
    Settle,
    Publish,
};

enum class PoseBoundary : std::uint8_t {
    Begin = 0,
    End,
};

struct StageVisit {
    StepStage stage = StepStage::Read;
    BodyKey key;
    friend constexpr bool operator==(const StageVisit&, const StageVisit&) = default;
};

enum class BodyDisposition : std::uint8_t {
    Published = 0,
    Waiting, // not eligible: the view does not cover it
    NotDue,  // its ledger is not at the step's predecessor tick
    Refused, // eligible, but the step as a whole was refused
};

// How an isolated body ended its tick. None for every body without a fault.
enum class Isolation : std::uint8_t {
    None = 0,
    Stopped,  // swept pose, proven free at the end of the tick
    Held,     // start pose, proven free at the end of the tick
    Unproven, // start pose that could not be proven; marked
    Rolled,   // posture change dropped; the swept pose stands
};

[[nodiscard]] constexpr const char* IsolationName(Isolation isolation) {
    switch (isolation) {
        case Isolation::None:
            return "none";
        case Isolation::Stopped:
            return "stopped";
        case Isolation::Held:
            return "held";
        case Isolation::Unproven:
            return "unproven";
        case Isolation::Rolled:
            return "rolled";
    }
    return "none";
}

// The stage a fault came from. On a refused step it names why nothing published;
// on an isolated body (BodyOutcome::cause) it names what the body was isolated for.
enum class RefusalReason : std::uint8_t {
    None = 0,
    Sweep,  // a body's motion or one of its module hooks faulted
    Pairs,  // neighbour resolution or the contacts pass faulted
    Encode, // a settled state cannot be encoded
    Settle, // the host refused the settled state
};

struct BodyOutcome {
    BodyKey key;
    BodyDisposition disposition = BodyDisposition::NotDue;
    // The fault that isolated this body, and how it ended the tick. Diagnostics
    // only: neither enters a publication hash or a wire or save layout.
    SweepFault fault = SweepFault::None;
    Isolation isolation = Isolation::None;
    // The stage the fault came from, and for how many consecutive ticks,
    // counting this one, the body has now ended Held or Unproven. Both are
    // diagnostics only, like `fault` and `isolation`.
    RefusalReason cause = RefusalReason::None;
    std::uint32_t held_ticks = 0;
    friend constexpr bool operator==(const BodyOutcome&, const BodyOutcome&) = default;
};

enum class StepStatus : std::uint8_t {
    Idle = 0, // nothing was due: nothing happened
    Published,
    Refused,
};

// The default locomotion speed at full axis and full pace.
inline constexpr std::int64_t kWalkSpeedMmS = 4000;

struct DecideInput {
    const BodyKey& key;
    const BodyState& previous;
    const ResolvedTick& resolved;
    // Set when this body's attachment hook faulted on an earlier attempt of this
    // tick: the body keeps walking, without claiming, gifting or changing hands.
    bool drop_attachments = false;
};

struct Decision {
    std::array<std::int32_t, 3> velocity_mm_s{};
    std::int32_t delta_yaw = 0;
    std::int32_t pitch = 0;
    std::uint16_t stamina_cost = 0;
    std::uint32_t mass_g = 0;     // zero keeps the original equal split of pair impulses
    bool suspend_gravity = false; // an action supplies the complete vertical proposal
    // Optional cleared action pose, immutable through Contacts. Posture still
    // selects the shapes to commit for the following tick.
    const SweepShapeSet* travel_shapes = nullptr;
    // What the controller wants on the ground, before any contact. A wall
    // contact limits how fast the body may slide along it to what this wish
    // itself would give against the same wall (BodyMotion.h, wall slide). It
    // holds only while `velocity_mm_s` still has the horizontal value the
    // controller produced (`wish_basis_mm_s`): a module that rewrites the
    // velocity (an action, a fall recovery, buoyancy) switches the limit off.
    // Unset leaves every contact as it was.
    bool has_wish = false;
    std::array<std::int32_t, 2> wish_mm_s{};       // x, z
    std::array<std::int32_t, 2> wish_basis_mm_s{}; // x, z of the velocity it came with
};

// Strafe and Forward axes scaled by pace, turned by the post-look yaw. A
// supported body keeps no vertical velocity; an unsupported one keeps its own
// (the motion layer applies gravity).
[[nodiscard]] Decision DefaultDecision(const DecideInput& input);

// The axis-aligned box around the body's one-tick path, grown by `margin_mm`,
// in metres for the frozen view's gather.
struct PathBox {
    std::array<std::int64_t, 3> min_mm{};
    std::array<std::int64_t, 3> max_mm{};
};
[[nodiscard]] PathBox
PathBoxOf(const BodyState& proposed, const SweepShapeSet& shapes, std::int64_t margin_mm);
// Conservative axis-aligned box around a body's swept displacement (start to
// start + delta_mm) and yaw arc, grown by `margin_mm`. Empty shape sets return
// an inverted box that overlaps nothing.
[[nodiscard]] PathBox SweptBoxOf(const SweepBody& body, std::int64_t margin_mm);

// The pose digest used when no pose hook is set: a hash of the boundary state.
[[nodiscard]] std::uint64_t
DefaultPoseDigest(const BodyKey& key, const BodyState& state, PoseBoundary boundary);

// Scratch only. Contacts can change action continuations, charge costs and
// enqueue impulses before the common encoding and settlement gates.
struct ContactBody {
    const BodyState& begin;
    BodyState& end;
    std::uint16_t& cost;
    std::vector<BodyImpulse>& pending;
    // Set when this body's own contacts must not be evaluated in this pass: it
    // is held for the tick, or its own contacts faulted. It can still be hit.
    bool dropped = false;
};

// A composed checkpoint can restore some participants even when another
// participant failed to supply coverage. Such a step cannot be retried.
struct StepCheckpoint {
    std::function<void()> restore;
    bool complete = false;

    StepCheckpoint() = default;
    template<class Restore>
        requires std::is_invocable_v<Restore&>
    StepCheckpoint(Restore action)
        : restore(std::move(action))
        , complete(bool(restore)) {}
};

struct StepHooks {
    // Frozen-view coverage. Unset: every body is eligible.
    std::function<bool(const BodyKey&)> eligible;
    // Unset: DefaultDecision.
    std::function<Decision(const DecideInput&)> decide;
    // Candidates for the body's tick; proposed.velocity_mm_s is the wanted
    // velocity. Unset: an empty set.
    std::function<SweepFault(const BodyKey&, const BodyState&, CandidateSet&, WorkBudget&)>
        candidates;
    // One pose per boundary and body. Unset: a digest of the boundary state.
    std::function<std::uint64_t(const BodyKey&, const BodyState&, PoseBoundary)> pose;
    // Last gate before anything commits. false refuses the whole step.
    std::function<bool(const BodyKey&, const BodyState&)> settle;
    // Pure inputs for isolation. Mass comes from the pre-decision load.
    std::function<std::uint32_t(const BodyState&)> nominal_mass;
    // Unclassified module verbs conservatively wait with grab and throw.
    std::function<bool(const BodyKey&, std::uint16_t)> attachment_module;
    // Preserve initial module slices and matching releases when hands cannot run.
    std::function<bool(const BodyState&, ResolvedTick&)> defer_hands;
    // Check remaining references after all transfers and spends, without legality.
    std::function<bool(const BodyKey&, const BodyEdge&)> valid_deferred;
    // Optional stateful alternative to decide. Both hooks write only scratch.
    // Posture uses the motion gather and its remaining budget at the end pose.
    std::function<SweepFault(const DecideInput&, BodyState&, Decision&)> decide_modules;
    std::function<SweepFault(
        const DecideInput&, BodyState&, SweepShapeSet&, const CandidateSet&, WorkBudget&)>
        posture;
    // After every body's sweep and posture, before the end pose is sampled.
    // Resolve attachment changes against the roster's settled transforms.
    std::function<SweepFault(BodyState&, SweepShapeSet&)> attachments;
    // `bodies` is in key order. A fault must name the attacker it belongs to in
    // `owner`: that attacker is dropped (ContactBody::dropped) and the pass runs
    // again on the same roster, whose scratch (state, cost, queued impulses) is
    // put back first. Everything else the hook touches goes through `checkpoint`.
    std::function<SweepFault(std::span<ContactBody>, BodyKey&)> contacts;
    // After all refusal gates, commit hand destinations. True restores an attachment
    // in its existing fixed-size module and requests a fresh publication digest.
    std::function<bool(BodyState&, SweepShapeSet&)> commit_attachments;
    // What a body's modules keep outside BodyState: returns a closure that puts
    // those members back exactly as they are now, however often it is called.
    // Taken for each due body before the step, and for the whole roster before
    // each contacts pass; run only after a fault. A module snapshots by copying
    // its whole state, so a member added later is covered without touching
    // this. Unset, or returning an empty closure for any due eligible body:
    // module faults refuse the step.
    std::function<StepCheckpoint(const BodyKey&)> checkpoint;
};

// The most times one step starts over after module faults (BodyStep.h header).
// Decide, attachment and settle faults each surface all at once, so three
// cover them; one more is spare.
inline constexpr std::uint32_t kMaxStepRestarts = 4;

struct BodyPublication {
    // The host can settle deferred references only after custody is final.
    void UpdateLedger(const LedgerCursor& cursor);

    std::uint64_t tick = 0;
    BodyKey key;
    BodyState state;
    std::uint64_t state_hash = 0;
    std::array<std::int64_t, 3> anchor_mm{};
    std::uint64_t pose_begin = 0;
    std::uint64_t pose_end = 0;
    std::array<std::int32_t, 3> impulse_applied_mm_s{};
    std::uint16_t stamina_cost = 0;
    std::vector<SweepHit> contacts;         // the hits that ended each motion pass
    std::vector<PairContact> pair_contacts; // neighbour contacts naming this body
};

struct BodyStepResult {
    std::uint64_t tick = 0;
    StepStatus status = StepStatus::Idle;
    RefusalReason reason = RefusalReason::None;
    SweepFault fault = SweepFault::None;
    BodyKey faulted;                        // the body a refusal names, when one does
    std::uint32_t isolated = 0;             // bodies that ended the tick isolated
    std::uint32_t held = 0;                 // of those, bodies Held or Unproven
    std::uint32_t max_held_ticks = 0;       // the longest run of held ticks of any body
    std::uint32_t restarts = 0;             // times the step started over after a module fault
    std::uint32_t contact_passes = 0;       // contacts passes rerun after dropping an attacker
    std::vector<BodyOutcome> outcomes;      // every body, in key order
    std::vector<StageVisit> visits;         // in visit order
    std::vector<BodyPublication> published; // in key order; empty unless Published
};

// Runs `tick` for every due body. Mutates `registry` only when the result is
// Published.
[[nodiscard]] BodyStepResult
StepBodies(BodyRegistry& registry, std::uint64_t tick, const StepHooks& hooks = {});

// Stable digests for tests and host traces.
[[nodiscard]] std::uint64_t HashVisits(std::span<const StageVisit> visits);
[[nodiscard]] std::uint64_t HashPublication(const BodyPublication& publication);
[[nodiscard]] std::uint64_t HashPublications(std::span<const BodyPublication> published);
// Ledger states and queued impulses in key order.
[[nodiscard]] std::uint64_t HashRegistry(const BodyRegistry& registry);

} // namespace luminumbra::body
