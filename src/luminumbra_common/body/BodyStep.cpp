#include "body/BodyStep.h"

#include "body/BodyCodec.h"

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <memory>
#include <utility>

namespace luminumbra::body {

namespace {

constexpr std::int64_t kInt32Max = std::numeric_limits<std::int32_t>::max();
constexpr std::int64_t kInt32Min = std::numeric_limits<std::int32_t>::min();

std::int32_t SaturateI32(std::int64_t value) {
    return static_cast<std::int32_t>(std::clamp(value, kInt32Min, kInt32Max));
}

std::int64_t WrapYawUnits(std::int64_t yaw) {
    const std::int64_t turn = kYawUnitsPerTurn;
    const std::int64_t r = yaw % turn;
    return r < 0 ? r + turn : r;
}

// Shortest signed turn between two wrapped yaws.
std::int32_t YawDifference(std::int32_t from, std::int32_t to) {
    std::int64_t d = WrapYawUnits(static_cast<std::int64_t>(to) - from);
    if (d > kYawUnitsPerTurn / 2) {
        d -= kYawUnitsPerTurn;
    }
    return static_cast<std::int32_t>(d);
}

struct Hasher {
    std::uint64_t value = 14695981039346656037ull;
    void Byte(std::uint8_t b) {
        value ^= b;
        value *= 1099511628211ull;
    }
    void U64(std::uint64_t v) {
        for (int i = 0; i < 8; ++i) {
            Byte(static_cast<std::uint8_t>(v >> (8 * i)));
        }
    }
    void I64(std::int64_t v) {
        U64(static_cast<std::uint64_t>(v));
    }
    void Key(const BodyKey& key) {
        Byte(static_cast<std::uint8_t>(key.kind));
        U64(key.id);
        U64(key.generation);
    }
};

std::uint64_t StateHashOf(const BodyState& state) {
    std::vector<std::uint8_t> bytes;
    if (!EncodeState(state, bytes).ok()) {
        return 0;
    }
    return HashBytes(bytes);
}

// Everything one body carries between stages.
struct Work {
    std::size_t index = 0;
    BodyKey key;
    ResolvedTick resolved;
    BodyState begin;
    std::uint64_t state_hash = 0;
    std::array<std::int32_t, 3> impulse{};
    Decision decision;
    SweepShapeSet end_shapes;
    BodyState proposed;
    BodyState trial;
    std::unique_ptr<CandidateSet> candidates;
    WorkBudget budget;
    bool has_peer = false;
    [[nodiscard]] const SweepShapeSet& travel(const BodyEntry& entry) const {
        return decision.travel_shapes ? *decision.travel_shapes : entry.shapes;
    }
    std::vector<SweepHit> contacts;
    std::vector<BodyImpulse> pending;
    std::uint64_t pose_begin = 0;
    std::uint64_t pose_end = 0;
    // Per-body isolation: the fault that ended this body's sweep, how the body
    // ends its tick, and whether its path is fixed for the pair phase.
    SweepFault fault = SweepFault::None;
    Isolation isolation = Isolation::None;
    RefusalReason cause = RefusalReason::None;
    void RecordFault(SweepFault value, RefusalReason reason) {
        // Encode and settle faults have no SweepFault. The cause is the marker.
        if (cause == RefusalReason::None) {
            fault = value;
            cause = reason;
        }
    }
    bool pinned = false;
    // A module fault of an earlier attempt of this step (Forcing): the body is
    // held for the whole tick, or its attachment change is dropped.
    bool forced_hold = false;
    bool forced_no_attachments = false;
    // Its own contacts are not evaluated: held, or they faulted.
    bool dropped = false;
};

// What an earlier attempt of the step learned about one body's modules.
enum class Forcing : std::uint8_t {
    Hold,
    DropAttachments,
};

struct Forced {
    BodyKey key;
    Forcing how = Forcing::Hold;
    SweepFault fault = SweepFault::None;
    RefusalReason cause = RefusalReason::Sweep;
};

// Only the waiting resolution and its release bookkeeping advance on a hold.
BodyState HeldStateOf(const BodyState& begin, const BodyState& next) {
    BodyState state = next;
    state.position_mm = begin.position_mm;
    state.position_residual = begin.position_residual;
    state.yaw = begin.yaw;
    state.pitch = begin.pitch;
    state.velocity_mm_s = {};
    state.support = begin.support;
    state.posture = begin.posture;
    state.gait = begin.gait;
    return state;
}

// Consecutive ticks the body has ended Held or Unproven, counting this one.
std::uint32_t HeldTicks(const Work& item, const BodyEntry& entry) {
    if (item.isolation != Isolation::Held && item.isolation != Isolation::Unproven)
        return 0;
    return entry.held_ticks == std::numeric_limits<std::uint32_t>::max() ? entry.held_ticks
                                                                         : entry.held_ticks + 1;
}

} // namespace

std::uint64_t DefaultPoseDigest(const BodyKey& key, const BodyState& state, PoseBoundary boundary) {
    Hasher h;
    h.Byte(static_cast<std::uint8_t>(boundary));
    h.Key(key);
    for (const std::int64_t p : state.position_mm) {
        h.I64(p);
    }
    h.I64(state.yaw);
    h.I64(state.pitch);
    h.U64(state.gait_phase);
    h.Byte(state.posture);
    h.Byte(state.gait);
    return h.value;
}

Decision DefaultDecision(const DecideInput& input) {
    const BodyState& previous = input.previous;
    const TickInput& in = input.resolved.input;
    Decision d;
    d.delta_yaw = in.look_yaw;
    d.pitch = static_cast<std::int32_t>(std::clamp<std::int64_t>(
        static_cast<std::int64_t>(previous.pitch) + in.look_pitch, -kPitchMax, kPitchMax));

    const auto scaled = [&](std::int16_t axis) {
        return RoundDiv(static_cast<std::int64_t>(axis) * in.pace * kWalkSpeedMmS,
                        static_cast<std::int64_t>(kAxisMax) * 65535);
    };
    const std::int64_t strafe = scaled(in.axes[static_cast<std::size_t>(BodyAxis::Strafe)]);
    const std::int64_t forward = scaled(in.axes[static_cast<std::size_t>(BodyAxis::Forward)]);
    const std::int64_t yaw = WrapYawUnits(static_cast<std::int64_t>(previous.yaw) + in.look_yaw);
    const Vec3i world = RotateYaw(RotationOf(yaw), Vec3i{strafe, 0, forward});
    d.velocity_mm_s[0] = SaturateI32(world.x);
    d.velocity_mm_s[2] = SaturateI32(world.z);
    d.velocity_mm_s[1] = previous.support.kind != SupportKind::None ? 0 : previous.velocity_mm_s[1];
    d.stamina_cost = static_cast<std::uint16_t>(in.effort >> 12);
    return d;
}

PathBox PathBoxOf(const BodyState& proposed, const SweepShapeSet& shapes, std::int64_t margin_mm) {
    std::int64_t horizontal = 0;
    std::int64_t low = 0;
    std::int64_t high = 0;
    const std::size_t count = std::min(shapes.count, shapes.shapes.size());
    for (std::size_t i = 0; i < count; ++i) {
        const SweepShape& shape = shapes.shapes[i];
        const auto extent = ShapeExtent(shape);
        for (const Vec3i& end : {shape.a, shape.b}) {
            const std::int64_t flat = std::max(std::abs(end.x), std::abs(end.z));
            horizontal =
                std::max(horizontal, flat * 2 + (shape.box() ? extent.x + extent.z : shape.radius));
            low = std::min(low, end.y - extent.y);
            high = std::max(high, end.y + extent.y);
        }
    }
    PathBox box;
    for (std::size_t axis = 0; axis < 3; ++axis) {
        const std::int64_t travel = proposed.velocity_mm_s[axis] / kTickDivisor + 1;
        const std::int64_t at = proposed.position_mm[axis];
        const std::int64_t extent_low = axis == 1 ? -low : horizontal;
        const std::int64_t extent_high = axis == 1 ? high : horizontal;
        box.min_mm[axis] = at + std::min<std::int64_t>(travel, 0) - extent_low - margin_mm;
        box.max_mm[axis] = at + std::max<std::int64_t>(travel, 0) + extent_high + margin_mm;
    }
    return box;
}

PathBox SweptBoxOf(const SweepBody& body, std::int64_t margin_mm) {
    constexpr auto kMax = std::numeric_limits<std::int64_t>::max();
    constexpr auto kMin = std::numeric_limits<std::int64_t>::min();
    PathBox box;
    box.min_mm = {kMax, kMax, kMax};
    box.max_mm = {kMin, kMin, kMin};
    const std::size_t count = std::min(body.shapes.count, body.shapes.shapes.size());
    if (count == 0) {
        return box;
    }
    const auto add_point = [&](const Vec3i& p) {
        box.min_mm[0] = std::min(box.min_mm[0], p.x);
        box.min_mm[1] = std::min(box.min_mm[1], p.y);
        box.min_mm[2] = std::min(box.min_mm[2], p.z);
        box.max_mm[0] = std::max(box.max_mm[0], p.x);
        box.max_mm[1] = std::max(box.max_mm[1], p.y);
        box.max_mm[2] = std::max(box.max_mm[2], p.z);
    };
    const auto clamp_reach = [](std::int64_t v) {
        constexpr std::int64_t kCap = std::int64_t{1} << 20;
        return v == kMin ? kCap : std::min(std::abs(v), kCap);
    };
    const Vec3i start{
        body.start.position_mm[0], body.start.position_mm[1], body.start.position_mm[2]};
    const Vec3i end{
        start.x + body.delta_mm[0], start.y + body.delta_mm[1], start.z + body.delta_mm[2]};
    const std::int64_t yaw0 = body.start.yaw;
    const std::int64_t yaw1 = yaw0 + body.delta_yaw;
    for (std::size_t s = 0; s < count; ++s) {
        const SweepShape& shape = body.shapes.shapes[s];
        const std::int64_t reach_a = clamp_reach(shape.a.x) + clamp_reach(shape.a.z);
        const std::int64_t reach_b = clamp_reach(shape.b.x) + clamp_reach(shape.b.z);
        const std::int64_t box_reach = shape.box() ? clamp_reach(shape.half_mm.x) +
                                                         clamp_reach(shape.half_mm.y) +
                                                         clamp_reach(shape.half_mm.z) + 1
                                                   : 0;
        const std::int64_t reach = std::max(reach_a, reach_b) + box_reach;
        const std::int64_t grow = shape.radius + ArcBoundMm(body.delta_yaw, reach) + 1;
        const Vec3i base_extent = shape.box() ? ShapeExtent(shape) : Vec3i{};
        for (const auto& [offset, yaw] : {std::pair{start, yaw0}, std::pair{end, yaw1}}) {
            const YawRotation rot = RotationOf(yaw);
            if (shape.box()) {
                const Vec3i center = offset + RotateYaw(rot, shape.a);
                const std::int64_t hx =
                    RoundShift(std::abs(rot.c) * base_extent.x + std::abs(rot.s) * base_extent.z,
                               30) +
                    1;
                const std::int64_t hz =
                    RoundShift(std::abs(rot.s) * base_extent.x + std::abs(rot.c) * base_extent.z,
                               30) +
                    1;
                const Vec3i ext{hx + grow, base_extent.y + grow, hz + grow};
                add_point(center - ext);
                add_point(center + ext);
            } else {
                const Vec3i pa = offset + RotateYaw(rot, shape.a);
                const Vec3i pb = offset + RotateYaw(rot, shape.b);
                const Vec3i ext{grow, grow, grow};
                add_point(pa - ext);
                add_point(pa + ext);
                add_point(pb - ext);
                add_point(pb + ext);
            }
        }
    }
    for (std::size_t axis = 0; axis < 3; ++axis) {
        box.min_mm[axis] -= margin_mm;
        box.max_mm[axis] += margin_mm;
    }
    return box;
}

namespace {

// Scratch for one attempt. Each phase works on the same bodies in key order.
// A false return stops the attempt, either with a refusal in result or with
// the complete list of faults for this phase in late.
struct StepAttempt {
    BodyStepResult& result;
    std::vector<BodyEntry>& entries;
    const StepHooks& hooks;
    std::vector<Forced>& late;
    bool may_restart;

    std::vector<Work> work{};
    const LegalityFn wait = [](const LegalityQuery&) {
        return LegalityVerdict::Wait();
    };
    const LegalityFn default_start = [](const LegalityQuery&) {
        return LegalityVerdict::Start();
    };

    std::vector<SweepBody> bodies{};
    // frozen[i] != 0: body i's path is fixed. Pairs of two fixed bodies are not
    // resolved, and a fixed body is never re-integrated.
    std::vector<std::uint8_t> frozen{};
    bool any_isolated = false;
    std::vector<PairContact> contacts{};
    bool recheck = false;

    void Visit(StepStage stage, const BodyKey& key) {
        result.visits.push_back({stage, key});
    }
    bool Refuse(RefusalReason reason, SweepFault fault, const BodyKey& key);
    bool Restart(const Work& item, Forcing how, SweepFault fault, RefusalReason cause);

    void Read(const std::vector<std::size_t>& order, std::span<const Forced> forced);
    bool Decide();
    void Propose();
    void SweepWorld();
    bool ResolvePairs();
    bool ApplyPosture();
    bool SamplePoses();
    bool RunContacts(bool may_retry_contacts);
    bool Settle();
    void RecordOutcomes();
    void StageImpulses();
    void Publish();

    SweepFault Integrate(Work& item, BodyState& state) const;
    void Isolate(Work& item,
                 SweepFault fault,
                 Isolation how,
                 RefusalReason cause = RefusalReason::Sweep);
    void Stop(Work& item, SweepFault fault);
    void Refresh(std::size_t i);
    bool Proven(std::size_t i) const;
    bool Verify();
    bool HoldFaultedPairs(const PairResolution& pairs, SweepFault fault);
    std::uint64_t PoseOf(const Work& item, const BodyState& state, PoseBoundary boundary) const;
    Work& Participant(const BodyKey& key);
};

bool StepAttempt::Refuse(RefusalReason reason, SweepFault fault, const BodyKey& key) {
    result.status = StepStatus::Refused;
    result.reason = reason;
    result.fault = fault;
    result.faulted = key;
    result.published.clear();
    for (BodyOutcome& outcome : result.outcomes) {
        if (outcome.disposition == BodyDisposition::Published) {
            outcome.disposition = BodyDisposition::Refused;
        }
    }
    return false;
}

// A fault that needs the step run again. False: refuse instead (no
// checkpoint, the restarts ran out, or the body could not be held).
bool StepAttempt::Restart(const Work& item, Forcing how, SweepFault fault, RefusalReason cause) {
    if (!may_restart)
        return false;
    if (how == Forcing::Hold) {
        auto held_resolved = entries[item.index].ledger.Resolve(wait);
        if (hooks.defer_hands && !hooks.defer_hands(item.begin, held_resolved))
            return false;
        const BodyState held = HeldStateOf(item.begin, held_resolved.next);
        std::vector<std::uint8_t> bytes;
        if (!EncodeState(held, bytes).ok() || (hooks.settle && !hooks.settle(item.key, held)))
            return false;
    }
    if (item.cause != RefusalReason::None)
        late.push_back({item.key, how, item.fault, item.cause});
    else
        late.push_back({item.key, how, fault, cause});
    return true;
}

void StepAttempt::Read(const std::vector<std::size_t>& order, std::span<const Forced> forced) {
    const auto tick = result.tick;
    for (const std::size_t index : order) {
        BodyEntry& entry = entries[index];
        const BodyKey key = entry.ledger.state().key;
        if (entry.ledger.next_tick() != tick) {
            result.outcomes.push_back({key, BodyDisposition::NotDue});
            continue;
        }
        if (hooks.eligible && !hooks.eligible(key)) {
            result.outcomes.push_back({key, BodyDisposition::Waiting});
            continue;
        }
        result.outcomes.push_back({key, BodyDisposition::Published});
        if (work.empty()) {
            work.reserve(order.size());
            constexpr auto stages = static_cast<std::size_t>(StepStage::Publish) + 1;
            result.visits.reserve(order.size() * stages);
        }
        Work& item = work.emplace_back();
        item.index = index;
        item.key = key;
        item.begin = entry.ledger.state();
        const auto at = std::lower_bound(
            forced.begin(), forced.end(), key, [](const Forced& one, const BodyKey& other) {
                return CompareKeys(one.key, other) < 0;
            });
        if (at != forced.end() && at->key == key) {
            item.forced_hold = at->how == Forcing::Hold;
            item.dropped = item.forced_hold;
            item.forced_no_attachments = !item.forced_hold;
            item.RecordFault(at->fault, at->cause);
        }
        const auto& legality = entry.legality ? entry.legality : default_start;
        if (item.forced_hold) {
            item.resolved = entry.ledger.Resolve(wait);
        } else if (item.forced_no_attachments) {
            item.resolved = entry.ledger.Resolve([&](const LegalityQuery& query) {
                const auto& edge = query.queued.edge;
                const bool handling = edge.verb_namespace == verbs::kHandling &&
                                      (edge.verb == verbs::kGrab || edge.verb == verbs::kThrow);
                const bool module =
                    edge.verb_namespace == verbs::kModule &&
                    (!hooks.attachment_module || hooks.attachment_module(key, edge.module));
                return handling || module ? LegalityVerdict::Wait() : legality(query);
            });
        } else {
            item.resolved = entry.ledger.Resolve(legality);
        }
        std::array<std::int64_t, 3> sum{};
        for (const BodyImpulse& impulse : entry.pending) {
            if (impulse.tick >= tick) {
                continue; // produced this tick: it waits for the next step
            }
            for (std::size_t axis = 0; axis < 3; ++axis) {
                sum[axis] = std::clamp(sum[axis] + impulse.delta_mm_s[axis], kInt32Min, kInt32Max);
            }
        }
        for (std::size_t axis = 0; axis < 3; ++axis) {
            item.impulse[axis] = static_cast<std::int32_t>(sum[axis]);
        }
        Visit(StepStage::Read, key);
    }
}

bool StepAttempt::Decide() {
    for (Work& item : work) {
        if ((item.forced_hold || item.forced_no_attachments) && hooks.defer_hands &&
            !hooks.defer_hands(item.begin, item.resolved))
            return Refuse(RefusalReason::Encode, SweepFault::None, item.key);
        const DecideInput input{item.key, item.begin, item.resolved, item.forced_no_attachments};
        Visit(StepStage::Decide, item.key);
        item.proposed = item.resolved.next;
        if (item.forced_hold) {
            // No decision: no turn, no motion, no cost; keep nominal mass for
            // peer impulse weighting and do not impart queued impulses.
            item.proposed = HeldStateOf(item.begin, item.resolved.next);
            item.decision = {};
            item.decision.pitch = item.begin.pitch;
            if (hooks.nominal_mass)
                item.decision.mass_g = hooks.nominal_mass(item.begin);
            item.impulse = {};
        } else if (hooks.decide_modules) {
            const auto fault = hooks.decide_modules(input, item.proposed, item.decision);
            if (fault != SweepFault::None &&
                !Restart(item, Forcing::Hold, fault, RefusalReason::Sweep))
                return Refuse(RefusalReason::Sweep, fault, item.key);
        } else {
            item.decision = hooks.decide ? hooks.decide(input) : DefaultDecision(input);
        }
    }
    return late.empty(); // every body's decide fault is found before the step starts over
}

void StepAttempt::Propose() {
    for (Work& item : work) {
        item.proposed.pitch = item.decision.pitch;
        for (std::size_t axis = 0; axis < 3; ++axis) {
            item.proposed.velocity_mm_s[axis] = SaturateI32(
                static_cast<std::int64_t>(item.decision.velocity_mm_s[axis]) + item.impulse[axis]);
        }
        Visit(StepStage::Propose, item.key);
    }
}

SweepFault StepAttempt::Integrate(Work& item, BodyState& state) const {
    const BodyEntry& entry = entries[item.index];
    MotionRequest request;
    request.delta_yaw = item.decision.delta_yaw;
    if (item.decision.has_wish &&
        item.decision.velocity_mm_s[0] == item.decision.wish_basis_mm_s[0] &&
        item.decision.velocity_mm_s[2] == item.decision.wish_basis_mm_s[1]) {
        // Knocks are not the controller's wish: they stay free to slide.
        request.limit_slide = true;
        for (std::size_t i = 0; i < 2; ++i)
            request.wish_mm_s[i] = SaturateI32(
                static_cast<std::int64_t>(item.decision.wish_mm_s[i]) + item.impulse[2 * i]);
    }
    MotionResult motion;
    auto profile = entry.profile;
    if (item.decision.suspend_gravity)
        profile.gravity_per_tick_mm_s = 0;
    const auto fault = IntegrateAndConstrain(
        state, item.travel(entry), request, *item.candidates, profile, item.budget, motion);
    item.contacts = std::move(motion.contacts);
    return fault;
}

bool UpdatePath(const Work& item, SweepBody& body) {
    for (std::size_t axis = 0; axis < 3; ++axis) {
        const auto d = item.trial.position_mm[axis] - item.begin.position_mm[axis];
        if (d < kInt32Min || d > kInt32Max)
            return false;
        body.delta_mm[axis] = static_cast<std::int32_t>(d);
    }
    body.delta_yaw = YawDifference(item.begin.yaw, item.trial.yaw);
    return true;
}

// A fault that belongs to one body ends only that body's tick. The body
// keeps the pose it stopped at (Stopped), or goes back to its start pose
// with no velocity (Held). The caller proves the pose before anything is
// published; see `Verify`.
void StepAttempt::Isolate(Work& item, SweepFault fault, Isolation how, RefusalReason cause) {
    item.RecordFault(fault, cause);
    item.pinned = true;
    any_isolated = true;
    if (how == Isolation::Stopped) {
        item.isolation = Isolation::Stopped;
        return;
    }
    item.isolation = how;
    item.trial = item.proposed;
    item.trial.position_mm = item.begin.position_mm;
    item.trial.yaw = item.begin.yaw;
    item.trial.velocity_mm_s = {};
    item.trial.position_residual = item.begin.position_residual;
    item.trial.support = item.begin.support;
    item.contacts.clear();
}

// After a fault in the integration. A body that did not move, or whose
// fault says nothing was swept, is held.
void StepAttempt::Stop(Work& item, SweepFault fault) {
    const bool swept =
        item.trial.position_mm != item.begin.position_mm || item.trial.yaw != item.begin.yaw;
    const bool arithmetic =
        fault == SweepFault::ArithmeticOverflow || fault == SweepFault::OutOfRange;
    Isolate(item, fault, swept && !arithmetic ? Isolation::Stopped : Isolation::Held);
}

// Publishes the body's (possibly shortened) path to its neighbours.
void StepAttempt::Refresh(std::size_t i) {
    if (!frozen.empty())
        frozen[i] = work[i].pinned ? 1 : 0;
    if (bodies.empty())
        return;
    if (!UpdatePath(work[i], bodies[i])) {
        Isolate(work[i], SweepFault::ArithmeticOverflow, Isolation::Held);
        frozen[i] = 1;
        (void)UpdatePath(work[i], bodies[i]); // the start pose: a zero path
    }
}

// Freeze the world-constrained proposals of the whole group before
// resolving any pair. This includes gravity, remainders, support carry
// and walls that shorten a neighbour's available travel.
void StepAttempt::SweepWorld() {
    if (work.size() > 1) {
        bodies.reserve(work.size());
        frozen.resize(work.size(), 0);
    }
    for (std::size_t i = 0; i < work.size(); ++i) {
        Work& item = work[i];
        Visit(StepStage::Sweep, item.key);
        item.candidates = std::make_unique<CandidateSet>();
        item.trial = item.proposed;
        bool usable = true;
        if (hooks.candidates) {
            const auto fault =
                hooks.candidates(item.key, item.proposed, *item.candidates, item.budget);
            if (fault != SweepFault::None) {
                // No proof is possible without the candidates: hold, mark.
                Isolate(item, fault, Isolation::Unproven);
                usable = false;
            }
        }
        if (usable) {
            FinalizeCandidates(*item.candidates);
            if (item.forced_hold) {
                // A module fault of an earlier attempt: it does not move.
                Isolate(item, item.fault, Isolation::Held);
            } else if (const auto fault = Integrate(item, item.trial); fault != SweepFault::None) {
                Stop(item, fault);
            }
        }
        if (work.size() == 1)
            continue;
        auto& body = bodies.emplace_back();
        body.key = item.key;
        body.shapes = item.travel(entries[item.index]);
        // Shapes over the budget cannot be paired; the body is held (its own
        // sweep faulted) and neighbours do not see it, instead of refusing.
        if (body.shapes.count > kSweepShapeBudget)
            body.shapes = {};
        body.start = {item.begin.position_mm, item.begin.yaw};
        Refresh(i);
    }
}

// Freeze both directions before advancing either body. A constrained
// path can create a new impact behind a stopped neighbour. Update just
// those candidates, keeping earlier blockers and the original proposals.
SweepFault AddPeer(Work& item, const SweepBody& peer) {
    item.has_peer = true;
    bool found = false;
    auto& set = *item.candidates;
    for (auto& c : std::span(set.items).first(set.count)) {
        if (c.kind == CandidateKind::BodyShape && c.target.body == peer.key) {
            c.delta_mm = peer.delta_mm;
            c.delta_yaw = peer.delta_yaw;
            found = true;
        }
    }
    if (found)
        return SweepFault::None;
    return BodyCandidates(peer.key,
                          peer.shapes,
                          peer.start.position_mm,
                          peer.start.yaw,
                          peer.delta_mm,
                          peer.delta_yaw,
                          set,
                          item.budget);
}

// The end pose of an isolated body is free against the world and against
// every neighbour at the end of ITS path. A pose certified at the last
// window inside the tick says nothing about the end of the tick, so this
// asks the narrow phase for the distance at the end.
bool StepAttempt::Proven(std::size_t i) const {
    const Work& item = work[i];
    if (item.candidates->fault != SweepFault::None)
        return false;
    auto proof = std::make_unique<CandidateSet>();
    for (const SweepCandidate& c : item.candidates->view()) {
        const bool peer =
            c.kind == CandidateKind::BodyShape &&
            std::ranges::any_of(bodies, [&](const SweepBody& b) { return b.key == c.target.body; });
        if (!peer)
            proof->items[proof->count++] = c;
    }
    WorkBudget scratch;
    for (std::size_t j = 0; j < bodies.size(); ++j) {
        if (j == i)
            continue;
        const SweepBody& peer = bodies[j];
        if (BodyCandidates(peer.key,
                           peer.shapes,
                           peer.start.position_mm,
                           peer.start.yaw,
                           peer.delta_mm,
                           peer.delta_yaw,
                           *proof,
                           scratch) != SweepFault::None)
            return false;
    }
    FinalizeCandidates(*proof);
    SweepFault fault = SweepFault::None;
    const std::int64_t gap = Separation(item.travel(entries[item.index]),
                                        {item.trial.position_mm, item.trial.yaw},
                                        proof->view(),
                                        kToiOne,
                                        fault);
    return fault == SweepFault::None && gap >= -kDistanceSlackMm;
}

// Proves every isolated body's end pose. A body whose swept pose cannot be
// proven falls back to its start pose, and then to a marked, unproven start
// pose. Falling back shortens a path, so it repeats until nothing changes:
// each body changes at most twice. Returns true when a path changed.
bool StepAttempt::Verify() {
    bool any_changed = false;
    for (bool changed = true; changed;) {
        changed = false;
        for (std::size_t i = 0; i < work.size(); ++i) {
            Work& item = work[i];
            if (!item.pinned || item.isolation == Isolation::Unproven ||
                item.isolation == Isolation::Rolled)
                continue;
            if (Proven(i))
                continue;
            if (item.isolation == Isolation::Stopped) {
                Isolate(item, item.fault, Isolation::Held);
                Refresh(i);
                changed = any_changed = true;
                if (Proven(i))
                    continue;
            }
            item.isolation = Isolation::Unproven;
        }
    }
    return any_changed;
}

// The fault names the bodies it belongs to. Holding them fixes
// their paths, so the next resolution cannot fault on them.
bool StepAttempt::HoldFaultedPairs(const PairResolution& pairs, SweepFault fault) {
    bool pinned_now = false;
    for (const std::size_t i : pairs.faulted) {
        if (work[i].pinned)
            continue;
        Isolate(work[i], fault, Isolation::Held, RefusalReason::Pairs);
        Refresh(i);
        pinned_now = true;
    }
    if (!pinned_now) {
        // Every body it names is fixed already, so the fault is in
        // a pair that cannot be resolved against it. Hold the
        // bodies that can still change and touch what it names; with
        // none named, all of them.
        const auto reach = [&](std::size_t idx) {
            constexpr std::int64_t margin = kContactGapMm + kDistanceSlackMm + 2;
            return SweptBoxOf(bodies[idx], margin);
        };
        const auto touch = [](const PathBox& a, const PathBox& b) {
            for (std::size_t axis = 0; axis < 3; ++axis)
                if (a.max_mm[axis] < b.min_mm[axis] || b.max_mm[axis] < a.min_mm[axis])
                    return false;
            return true;
        };
        for (std::size_t i = 0; i < work.size(); ++i) {
            if (work[i].pinned)
                continue;
            bool nearby = pairs.faulted.empty();
            const auto mine = reach(i);
            for (const std::size_t k : pairs.faulted)
                if (!nearby && k < bodies.size())
                    nearby = touch(mine, reach(k));
            if (!nearby)
                continue;
            Isolate(work[i], fault, Isolation::Held, RefusalReason::Pairs);
            Refresh(i);
            pinned_now = true;
        }
    }
    return pinned_now;
}

bool StepAttempt::ResolvePairs() {
    WorkBudget pair_budget;
    for (;;) {
        while (bodies.size() > 1) {
            PairResolution pairs;
            if (const auto f = ResolveBodyPairs(bodies, pair_budget, pairs, recheck, frozen);
                f != SweepFault::None) {
                if (!HoldFaultedPairs(pairs, f))
                    return Refuse(RefusalReason::Pairs, f, BodyKey{});
                continue;
            }
            if (pairs.neighbours.empty())
                break;
            for (const auto& [a, b] : pairs.neighbours) {
                // A new relative cast supersedes the earlier impact for this
                // pair. A retry must never queue a second copy of its impulse.
                if (recheck) {
                    std::erase_if(contacts, [&](const PairContact& previous) {
                        return previous.first == bodies[a].key && previous.second == bodies[b].key;
                    });
                }
                for (const auto& [self, other] : {std::pair{a, b}, std::pair{b, a}}) {
                    if (work[self].pinned)
                        continue; // a fixed path does not move again
                    if (const auto f = AddPeer(work[self], bodies[other]); f != SweepFault::None) {
                        Isolate(work[self], f, Isolation::Held, RefusalReason::Pairs);
                        Refresh(self);
                    }
                }
            }
            contacts.insert(contacts.end(), pairs.contacts.begin(), pairs.contacts.end());
            bool changed = false;
            bool integrated = false;
            for (std::size_t i = 0; i < work.size(); ++i) {
                auto& item = work[i];
                if (!item.has_peer)
                    continue;
                item.has_peer = false;
                if (item.pinned)
                    continue;
                integrated = true;
                FinalizeCandidates(*item.candidates);
                item.trial = item.proposed;
                if (const auto f = Integrate(item, item.trial); f != SweepFault::None)
                    Stop(item, f);
                const auto delta = bodies[i].delta_mm;
                const auto yaw = bodies[i].delta_yaw;
                Refresh(i);
                changed |= bodies[i].delta_mm != delta || bodies[i].delta_yaw != yaw;
            }
            // An isolated pair has no third path to interrupt. All rechecks
            // spend the original tick's pair, cast and motion pass budgets.
            if (!integrated || (!recheck && (bodies.size() == 2 || !changed)))
                break;
            recheck = true;
        }
        if (!any_isolated || !Verify())
            break;
        recheck = true; // a path shortened after the pair phase: neighbours look again
    }
    return true;
}

bool StepAttempt::ApplyPosture() {
    for (Work& item : work) {
        item.proposed = std::move(item.trial);
        const bool kept =
            item.isolation == Isolation::Held || item.isolation == Isolation::Unproven;
        if (kept) {
            if (!item.forced_hold && hooks.decide_modules && may_restart) {
                // The decision wrote module members and legality can already
                // have claimed items. Rebuild the whole pass from the
                // checkpoint so even peers sweep against the original shapes.
                // Without one (or past the restart cap) the body is held in
                // place below: a motion fault never refuses the step.
                if (!Restart(item, Forcing::Hold, item.fault, item.cause))
                    return Refuse(item.cause, item.fault, item.key);
                continue;
            }
            if (!item.forced_hold) {
                item.resolved = entries[item.index].ledger.Resolve(wait);
                if (hooks.defer_hands && !hooks.defer_hands(item.begin, item.resolved))
                    return Refuse(RefusalReason::Encode, SweepFault::None, item.key);
                item.proposed = HeldStateOf(item.begin, item.resolved.next);
                item.decision.stamina_cost = 0;
                item.impulse = {};
                item.dropped = true;
                item.forced_hold = true;
            }
            if (hooks.posture)
                item.end_shapes = entries[item.index].shapes;
            continue;
        }
        if (hooks.posture) {
            item.end_shapes = item.travel(entries[item.index]);
            const DecideInput input{
                item.key, item.begin, item.resolved, item.forced_no_attachments};
            const BodyState before = item.proposed;
            const auto pose_fault =
                hooks.posture(input, item.proposed, item.end_shapes, *item.candidates, item.budget);
            if (pose_fault != SweepFault::None) {
                if (hooks.decide_modules && may_restart) {
                    if (!Restart(item, Forcing::Hold, pose_fault, RefusalReason::Sweep))
                        return Refuse(RefusalReason::Sweep, pose_fault, item.key);
                    continue;
                }
                // The change is dropped; the swept pose and the earlier shapes stay.
                item.proposed = before;
                item.end_shapes = entries[item.index].shapes;
                item.RecordFault(pose_fault, RefusalReason::Sweep);
                if (item.isolation == Isolation::None)
                    item.isolation = Isolation::Rolled;
                any_isolated = true;
            }
        }
    }

    return late.empty();
}

std::uint64_t
StepAttempt::PoseOf(const Work& item, const BodyState& state, PoseBoundary boundary) const {
    return hooks.pose ? hooks.pose(item.key, state, boundary)
                      : DefaultPoseDigest(item.key, state, boundary);
}

bool StepAttempt::SamplePoses() {
    for (Work& item : work) {
        item.pose_begin = PoseOf(item, item.begin, PoseBoundary::Begin);
        Visit(StepStage::PoseBegin, item.key);
    }
    for (Work& item : work) {
        if (hooks.attachments) {
            if (!hooks.posture)
                item.end_shapes = entries[item.index].shapes;
            // A held body keeps what it holds, and an attachment change that
            // faulted in an earlier attempt of this step is dropped.
            if (item.forced_hold || item.forced_no_attachments) {
                if (item.forced_no_attachments && item.isolation == Isolation::None) {
                    item.isolation = Isolation::Rolled;
                    any_isolated = true;
                }
            } else {
                const auto fault = hooks.attachments(item.proposed, item.end_shapes);
                if (fault != SweepFault::None &&
                    !Restart(item, Forcing::DropAttachments, fault, RefusalReason::Sweep))
                    return Refuse(RefusalReason::Sweep, fault, item.key);
            }
        }
        item.pose_end = PoseOf(item, item.proposed, PoseBoundary::End);
        Visit(StepStage::PoseEnd, item.key);
    }
    return late.empty(); // every body's attachment fault is found before it starts over
}

Work& StepAttempt::Participant(const BodyKey& key) {
    return *std::lower_bound(
        work.begin(), work.end(), key, [](const Work& item, const BodyKey& other) {
            return CompareKeys(item.key, other) < 0;
        });
}

bool StepAttempt::RunContacts(bool may_retry_contacts) {
    // The proposal cast also sees targets behind an earlier blocker. Only
    // queue impulses for shape pairs reached during constrained motion.
    const auto reached = [&](BodyKey key, std::uint8_t shape, BodyKey peer, std::uint8_t other) {
        return std::ranges::any_of(Participant(key).contacts, [&](const SweepHit& hit) {
            return hit.shape == shape && hit.target.kind == CandidateKind::BodyShape &&
                   hit.target.body == peer && hit.target.shape == other;
        });
    };
    if (recheck)
        std::sort(contacts.begin(), contacts.end(), PairBefore);
    std::erase_if(contacts, [&](const PairContact& pair) {
        const auto a = pair.hit.shape;
        const auto b = pair.hit.target.shape;
        return !reached(pair.first, a, pair.second, b) && !reached(pair.second, b, pair.first, a);
    });
    if (hooks.contacts) {
        // What a pass may touch, as it was before the pass: the roster's own
        // scratch here, the modules' members through the checkpoint.
        struct Scratch {
            BodyState end;
            std::uint16_t cost = 0;
            std::vector<BodyImpulse> pending;
        };
        std::vector<Scratch> before;
        std::vector<std::function<void()>> modules;
        bool contacts_checkpointed = false;
        if (may_retry_contacts && hooks.checkpoint) {
            contacts_checkpointed = true;
            before.reserve(work.size());
            modules.reserve(work.size());
            for (const Work& item : work) {
                before.push_back({item.proposed, item.decision.stamina_cost, item.pending});
                auto saved = hooks.checkpoint(item.key);
                if (!saved.complete)
                    contacts_checkpointed = false;
                modules.push_back(std::move(saved.restore));
            }
        }
        std::vector<ContactBody> roster;
        roster.reserve(work.size());
        // One pass per attacker at most: a pass that faults drops the
        // attacker it names, and the next one starts from the same snapshot.
        for (std::size_t pass = 0;; ++pass) {
            roster.clear();
            for (auto& item : work)
                roster.push_back({item.begin,
                                  item.proposed,
                                  item.decision.stamina_cost,
                                  item.pending,
                                  item.dropped});
            BodyKey owner;
            const auto fault = hooks.contacts(roster, owner);
            if (fault == SweepFault::None)
                break;
            const auto at = std::lower_bound(
                work.begin(), work.end(), owner, [](const Work& item, const BodyKey& other) {
                    return CompareKeys(item.key, other) < 0;
                });
            if (!contacts_checkpointed || at == work.end() || at->key != owner || at->dropped ||
                pass >= work.size())
                return Refuse(RefusalReason::Pairs, fault, owner);
            for (std::size_t i = 0; i < work.size(); ++i) {
                work[i].proposed = before[i].end;
                work[i].decision.stamina_cost = before[i].cost;
                work[i].pending = before[i].pending;
                if (modules[i])
                    modules[i]();
            }
            at->dropped = true;
            at->RecordFault(fault, RefusalReason::Pairs);
            if (at->isolation == Isolation::None)
                at->isolation = Isolation::Rolled;
            any_isolated = true;
            ++result.contact_passes;
        }
    }
    for (const Work& item : work) {
        Visit(StepStage::Contacts, item.key);
    }
    return true;
}

bool StepAttempt::Settle() {
    for (Work& item : work) {
        Visit(StepStage::Settle, item.key);
        BodyState& state = item.proposed;
        const auto& ledger = entries[item.index].ledger;
        if (hooks.valid_deferred &&
            (!state.ledger.queue.empty() || ledger.buffered_commands() != 0)) {
            item.resolved.next.ledger = std::move(state.ledger);
            ledger.RefuseInvalid(
                [&](const BodyEdge& edge) { return hooks.valid_deferred(item.key, edge); },
                item.resolved);
            state.ledger = std::move(item.resolved.next.ledger);
        }
        const std::uint16_t cost = item.decision.stamina_cost;
        state.stamina = static_cast<std::uint16_t>(state.stamina > cost ? state.stamina - cost : 0);
        std::vector<std::uint8_t> bytes;
        // A body that did not begin the tick unencodable can start it again held.
        const auto fail = [&](RefusalReason reason) {
            return !item.forced_hold && Restart(item, Forcing::Hold, SweepFault::None, reason);
        };
        if (!EncodeState(state, bytes).ok()) {
            if (fail(RefusalReason::Encode))
                continue;
            return Refuse(RefusalReason::Encode, SweepFault::None, item.key);
        }
        // A refused hand transfer refreshes this digest at publication.
        item.state_hash = HashBytes(bytes);
        if (hooks.settle && !hooks.settle(item.key, state)) {
            if (fail(RefusalReason::Settle))
                continue;
            return Refuse(RefusalReason::Settle, SweepFault::None, item.key);
        }
    }
    return late.empty(); // every body's refused state is found before the step starts over
}

// A refusal above leaves no marks. Every isolated body is named in the
// outcomes and counted, so the fault is visible to hosts and diagnostics.
void StepAttempt::RecordOutcomes() {
    if (any_isolated) {
        std::size_t next = 0;
        for (const Work& item : work) {
            if (item.isolation == Isolation::None)
                continue;
            while (next < result.outcomes.size() && result.outcomes[next].key != item.key)
                ++next;
            if (next == result.outcomes.size())
                break;
            auto& outcome = result.outcomes[next];
            outcome.fault = item.fault;
            outcome.isolation = item.isolation;
            outcome.cause = item.cause;
            outcome.held_ticks = HeldTicks(item, entries[item.index]);
            result.held += outcome.held_ticks != 0 ? 1 : 0;
            result.max_held_ticks = std::max(result.max_held_ticks, outcome.held_ticks);
            ++result.isolated;
        }
    }
}

// Stage pair impulses from the settled proposals before changing any ledger.
void StepAttempt::StageImpulses() {
    const auto tick = result.tick;
    for (const PairContact& contact : contacts) {
        Work& first = Participant(contact.first);
        Work& second = Participant(contact.second);
        BodyImpulse onto_first;
        onto_first.tick = tick;
        onto_first.source = contact.second;
        BodyImpulse onto_second;
        onto_second.tick = tick;
        onto_second.source = contact.first;
        const auto a = first.decision.mass_g;
        const auto b = second.decision.mass_g;
        const auto split = [a, b](std::int64_t component, std::int64_t other) {
            if (a == 0 || b == 0 || a == b)
                return RoundDiv(component, 2LL * kQ15One);
            // Resolve normal speed before weighting to keep the product in range.
            return RoundDiv(RoundDiv(component, kQ15One) * other, static_cast<std::int64_t>(a) + b);
        };
        bool any = false;
        for (std::size_t axis = 0; axis < 3; ++axis) {
            const auto component = static_cast<std::int64_t>(contact.hit.normal[axis]) *
                                   contact.hit.closing_mm * kTickDivisor;
            onto_first.delta_mm_s[axis] = SaturateI32(split(component, b));
            onto_second.delta_mm_s[axis] = SaturateI32(split(-component, a));
            any = any || onto_first.delta_mm_s[axis] != 0 || onto_second.delta_mm_s[axis] != 0;
        }
        if (any) {
            first.pending.push_back(onto_first);
            second.pending.push_back(onto_second);
        }
    }
}

// Nothing above mutated the registry.
void StepAttempt::Publish() {
    const auto tick = result.tick;
    result.published.reserve(work.size());
    for (Work& item : work) {
        BodyEntry& entry = entries[item.index];
        if (hooks.commit_attachments && hooks.commit_attachments(item.proposed, item.end_shapes)) {
            item.state_hash = StateHashOf(item.proposed);
            item.pose_end = PoseOf(item, item.proposed, PoseBoundary::End);
        }
        item.resolved.next = item.proposed;
        (void)entry.ledger.Commit(std::move(item.resolved));
        if (hooks.posture || hooks.attachments)
            entry.shapes = item.end_shapes;
        entry.held_ticks = HeldTicks(item, entry);
        std::erase_if(entry.pending,
                      [tick](const BodyImpulse& impulse) { return impulse.tick < tick; });
        entry.pending.insert(entry.pending.end(), item.pending.begin(), item.pending.end());
    }
    result.status = StepStatus::Published;
    for (Work& item : work) {
        BodyPublication pub;
        pub.tick = tick;
        pub.key = item.key;
        pub.state = std::move(item.proposed);
        pub.state_hash = item.state_hash;
        pub.anchor_mm = pub.state.position_mm;
        pub.pose_begin = item.pose_begin;
        pub.pose_end = item.pose_end;
        pub.impulse_applied_mm_s = item.impulse;
        pub.stamina_cost = item.decision.stamina_cost;
        pub.contacts = std::move(item.contacts);
        for (const PairContact& contact : contacts) {
            if (contact.first == item.key || contact.second == item.key) {
                pub.pair_contacts.push_back(contact);
            }
        }
        Visit(StepStage::Publish, item.key);
        result.published.push_back(std::move(pub));
    }
}

// One attempt of the step. Module faults that need the modules put back and the
// step run again are appended to `late` and the attempt ends there; the caller
// puts the modules back and runs it again with those bodies in `forced`. With
// `may_restart` false they refuse the step instead.
BodyStepResult RunStep(BodyRegistry& registry,
                       std::uint64_t tick,
                       const StepHooks& hooks,
                       std::span<const Forced> forced,
                       std::vector<Forced>& late,
                       bool may_restart,
                       bool may_retry_contacts) {
    BodyStepResult result;
    result.tick = tick;
    if (registry.empty()) {
        return result;
    }

    const std::vector<std::size_t> order = registry.SortedIndices();
    std::vector<BodyEntry>& entries = registry.entries();
    result.outcomes.reserve(order.size());
    StepAttempt attempt{result, entries, hooks, late, may_restart};
    attempt.Read(order, forced);
    if (attempt.work.empty())
        return result;
    if (!attempt.Decide())
        return result;
    attempt.Propose();
    attempt.SweepWorld();
    if (!attempt.ResolvePairs())
        return result;
    if (!attempt.ApplyPosture())
        return result;
    if (!attempt.SamplePoses())
        return result;
    if (!attempt.RunContacts(may_retry_contacts))
        return result;
    if (!attempt.Settle())
        return result;

    attempt.RecordOutcomes();
    attempt.StageImpulses();
    attempt.Publish();
    return result;
}

} // namespace

BodyStepResult StepBodies(BodyRegistry& registry, std::uint64_t tick, const StepHooks& hooks) {
    // Without a checkpoint a module fault refuses the step, as it always did.
    if (!hooks.checkpoint) {
        std::vector<Forced> none;
        return RunStep(registry, tick, hooks, {}, none, false, false);
    }
    // The modules of every due body as they were before the step. A restart or
    // refusal puts them back; nothing else outside the registry is written
    // before Publish, and the registry itself is not. A missing checkpoint for
    // any due eligible body fails closed on module faults.
    std::vector<std::function<void()>> start;
    start.reserve(registry.size());
    bool all_checkpointed = true;
    for (const std::size_t index : registry.SortedIndices()) {
        const BodyEntry& entry = registry.entries()[index];
        if (entry.ledger.next_tick() != tick)
            continue;
        const BodyKey key = entry.ledger.state().key;
        if (hooks.eligible && !hooks.eligible(key))
            continue;
        auto saved = hooks.checkpoint(key);
        if (!saved.complete)
            all_checkpointed = false;
        start.push_back(std::move(saved.restore));
    }
    const auto restore_all = [&] {
        for (const auto& restore : start)
            if (restore)
                restore();
    };
    std::vector<Forced> forced;
    std::vector<Forced> late;
    std::uint32_t contact_passes = 0;
    for (std::uint32_t restarts = 0;; ++restarts) {
        late.clear();
        auto result = RunStep(registry,
                              tick,
                              hooks,
                              forced,
                              late,
                              all_checkpointed && restarts < kMaxStepRestarts,
                              all_checkpointed);
        contact_passes += result.contact_passes;
        result.contact_passes = contact_passes;
        result.restarts = restarts;
        if (result.status == StepStatus::Refused) {
            restore_all();
            return result;
        }
        if (late.empty())
            return result;
        restore_all();
        for (const Forced& one : late) {
            const auto at =
                std::ranges::find_if(forced, [&](const Forced& f) { return f.key == one.key; });
            if (at == forced.end()) {
                forced.push_back(one);
            } else if (at->how != Forcing::Hold && one.how == Forcing::Hold) {
                at->how = Forcing::Hold;
            }
        }
        std::ranges::stable_sort(
            forced, [](const Forced& a, const Forced& b) { return CompareKeys(a.key, b.key) < 0; });
    }
}

std::uint64_t HashVisits(std::span<const StageVisit> visits) {
    Hasher h;
    for (const StageVisit& v : visits) {
        h.Byte(static_cast<std::uint8_t>(v.stage));
        h.Key(v.key);
    }
    return h.value;
}

void BodyPublication::UpdateLedger(const LedgerCursor& cursor) {
    state.ledger = cursor;
    state_hash = StateHashOf(state);
}

std::uint64_t HashPublication(const BodyPublication& p) {
    Hasher h;
    h.U64(p.tick);
    h.Key(p.key);
    h.U64(p.state_hash);
    for (const std::int64_t a : p.anchor_mm) {
        h.I64(a);
    }
    h.U64(p.pose_begin);
    h.U64(p.pose_end);
    for (const std::int32_t i : p.impulse_applied_mm_s) {
        h.I64(i);
    }
    h.U64(p.stamina_cost);
    h.U64(p.contacts.size());
    for (const SweepHit& hit : p.contacts) {
        h.U64(hit.toi);
        h.I64(hit.separation_mm);
        h.I64(hit.closing_mm);
        for (const std::int16_t n : hit.normal) {
            h.I64(n);
        }
        for (const std::int64_t q : hit.point_mm) {
            h.I64(q);
        }
    }
    h.U64(p.pair_contacts.size());
    for (const PairContact& pair : p.pair_contacts) {
        h.Key(pair.first);
        h.Key(pair.second);
        h.U64(pair.hit.toi);
        h.I64(pair.hit.closing_mm);
    }
    return h.value;
}

std::uint64_t HashPublications(std::span<const BodyPublication> published) {
    Hasher h;
    for (const BodyPublication& p : published) {
        h.U64(HashPublication(p));
    }
    return h.value;
}

std::uint64_t HashRegistry(const BodyRegistry& registry) {
    Hasher h;
    const auto& entries = registry.entries();
    for (const std::size_t index : registry.SortedIndices()) {
        const BodyEntry& entry = entries[index];
        h.U64(StateHashOf(entry.ledger.state()));
        h.U64(entry.pending.size());
        for (const BodyImpulse& impulse : entry.pending) {
            h.U64(impulse.tick);
            h.Key(impulse.source);
            for (const std::int32_t d : impulse.delta_mm_s) {
                h.I64(d);
            }
        }
    }
    return h.value;
}

} // namespace luminumbra::body
