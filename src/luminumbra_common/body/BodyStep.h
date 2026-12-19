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
// Nothing is changed until every body has settled. A terminal fault (a sweep
// budget, a refused gather, an unencodable state or a failed settle hook) makes
// the whole step Refused: no ledger, impulse queue or publication moves, and
// the same tick can run again and produces exactly what a first attempt would.
//
// A body whose ledger is not at tick - 1 is NotDue and a body the frozen view
// does not cover is Waiting; both are skipped without consuming anything.

#include "body/BodyRegistry.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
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

struct BodyOutcome {
    BodyKey key;
    BodyDisposition disposition = BodyDisposition::NotDue;
    friend constexpr bool operator==(const BodyOutcome&, const BodyOutcome&) = default;
};

enum class StepStatus : std::uint8_t {
    Idle = 0, // nothing was due: nothing happened
    Published,
    Refused,
};

enum class RefusalReason : std::uint8_t {
    None = 0,
    Sweep,  // a body's motion faulted
    Pairs,  // neighbour resolution faulted
    Encode, // a settled state cannot be encoded
    Settle, // the host refused the settled state
};

// The default locomotion speed at full axis and full pace.
inline constexpr std::int64_t kWalkSpeedMmS = 4000;

struct DecideInput {
    const BodyKey& key;
    const BodyState& previous;
    const ResolvedTick& resolved;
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
    // Optional stateful alternative to decide. Both hooks write only scratch.
    // Posture uses the motion gather and its remaining budget at the end pose.
    std::function<SweepFault(const DecideInput&, BodyState&, Decision&)> decide_modules;
    std::function<SweepFault(
        const DecideInput&, BodyState&, SweepShapeSet&, const CandidateSet&, WorkBudget&)>
        posture;
    // After every body's sweep and posture, before the end pose is sampled.
    // Resolve attachment changes against the roster's settled transforms.
    std::function<SweepFault(BodyState&, SweepShapeSet&)> attachments;
    std::function<SweepFault(std::span<ContactBody>, BodyKey&)> contacts;
};

struct BodyPublication {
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
