#include "body/TraversalAction.h"

#include <algorithm>
#include <cstdlib>
#include <type_traits>
#include <vector>

namespace luminumbra::body {
namespace {

constexpr auto kWrites = kWriteRoot | kWriteAction | kWriteCost;
constexpr int kAlignmentTicks = 3;
constexpr int kExitStepMm = 1500 / kTickDivisor;

Vec3i Position(const BodyState& state) {
    return {state.position_mm[0], state.position_mm[1], state.position_mm[2]};
}

// BodyCodec frames the slice. Enumerate its private fields just once, with
// the target kind implicit in the solid address.
template<class Memory, class Visit>
void Fields(Memory& m, Visit field) {
    field(m.action);
    field(m.grace);
    field(m.target.id);
    field(m.target.generation);
    field(m.support);
    field(m.origin.x);
    field(m.origin.y);
    field(m.origin.z);
    field(m.endpoint.x);
    field(m.endpoint.y);
    field(m.endpoint.z);
    field(m.apex);
    field(m.yaw);
    field(m.proposed.x);
    field(m.proposed.y);
    field(m.proposed.z);
    field(m.proposed.yaw);
}

FeatureStatus Write(const TraversalMemory& memory, StateBuffer& buffer) {
    if (buffer.capacity < kTraversalBytes || !buffer.data)
        return FeatureStatus::Fault;
    buffer.size = 0;
    Fields(memory, [&](auto value) {
        for (std::size_t i = 0; i < sizeof(value); ++i)
            buffer.data[buffer.size++] =
                static_cast<std::uint8_t>(static_cast<std::uint64_t>(value) >> (8 * i));
    });
    return buffer.size == kTraversalBytes ? FeatureStatus::Ok : FeatureStatus::Fault;
}

bool Read(const StateView& bytes, TraversalMemory& memory) {
    if (!bytes.data || bytes.size != kTraversalBytes)
        return false;
    std::size_t pos = 0;
    Fields(memory, [&](auto& value) {
        std::uint64_t word = 0;
        for (std::size_t i = 0; i < sizeof(value); ++i)
            word |= static_cast<std::uint64_t>(bytes.data[pos++]) << (8 * i);
        value = static_cast<std::remove_reference_t<decltype(value)>>(word);
    });
    if (memory.action > Traversal::Climb || memory.action == Traversal::Jump || memory.grace > 2 ||
        memory.yaw < 0 || memory.yaw >= kYawUnitsPerTurn || memory.proposed.yaw != 0)
        return false;
    if (memory.action == Traversal::None)
        return std::all_of(
            bytes.data + 2, bytes.data + bytes.size, [](std::uint8_t byte) { return byte == 0; });
    if (memory.grace != 0)
        return false;
    memory.target.kind = BodyKind::Other;
    for (const auto p : {memory.origin, memory.endpoint})
        for (const auto v : {p.x, p.y, p.z})
            if (v < -kSweepWorldRangeMm || v > kSweepWorldRangeMm)
                return false;
    for (const auto v : {memory.apex, memory.proposed.x, memory.proposed.y, memory.proposed.z})
        if (v < -kMaxRootPathMm || v > kMaxRootPathMm)
            return false;
    return true;
}

auto Slice(BodyState& state, std::uint16_t module) {
    return std::find_if(state.modules.begin(), state.modules.end(), [module](const auto& slice) {
        return slice.module_id == module;
    });
}

std::array<std::int32_t, 3> Velocity(Vec3i step) {
    return {static_cast<int>(step.x * kTickDivisor),
            static_cast<int>(step.y * kTickDivisor),
            static_cast<int>(step.z * kTickDivisor)};
}

bool InRange(Vec3i delta) {
    return std::abs(delta.x) <= kMaxRootPathMm && std::abs(delta.y) <= kMaxRootPathMm &&
           std::abs(delta.z) <= kMaxRootPathMm;
}

} // namespace

FeatureDesc TraversalAction::describe() const {
    return {.id = "traversal",
            .module = module_,
            .state_schema = kTraversalSchema,
            .state_bytes = kTraversalBytes,
            .phase = 2,
            .writes = kWrites};
}

FeatureStatus TraversalAction::validate(const ResolvedFeature& feature,
                                        const RigGeometry& rig) const {
    if (rig.plan != RigPlan::Biped || !(rig.capabilities & kCapBipedGait) || feature.cost < 0 ||
        feature.cost > UINT16_MAX || feature.queries < TraversalTicks(Traversal::Mantle) + 2)
        return FeatureStatus::Refused;
    for (const auto action : {Traversal::Vault, Traversal::Mantle}) {
        const auto path = static_cast<std::uint16_t>(action);
        if (std::find(rig.actionPaths.begin(), rig.actionPaths.end(), path) ==
            rig.actionPaths.end())
            return FeatureStatus::Refused;
    }
    return FeatureStatus::Ok;
}

FeatureStatus TraversalAction::initialize(const SpawnView&, StateBuffer& state) const {
    return Write({}, state);
}

FeatureStatus TraversalAction::encode(const StateView& state, StateBuffer& buffer) const {
    TraversalMemory memory;
    return Read(state, memory) ? Write(memory, buffer) : FeatureStatus::Fault;
}

FeatureStatus
TraversalAction::restore(const StateView& bytes, StateBuffer& out, std::uint16_t& consumed) const {
    const auto status = encode(bytes, out);
    if (status == FeatureStatus::Ok)
        consumed = bytes.size;
    return status;
}

FeatureStatus TraversalAction::propose(const TickView&,
                                       const StateView& state,
                                       QueryGate&,
                                       FeatureProposal& out) const {
    TraversalMemory previous;
    if (!entry_ || !Read(state, previous))
        return FeatureStatus::Fault;
    out = proposal_;
    return out.writes ? FeatureStatus::Ok : FeatureStatus::Refused;
}

FeatureStatus TraversalAction::settle(const ResultView& result,
                                      const StateView& previous,
                                      StateBuffer& next,
                                      EventBuffer&) const {
    return result.accepted ? Write(memory_, next) : encode(previous, next);
}

SweepFault TraversalAction::Begin(const TraversalView& view, const BodyEntry& entry) {
    view_ = &view;
    entry_ = &entry;
    admission_ = {};
    sequence_ = 0;
    cancel_ = false;
    exiting_ = false;
    event_ = TraversalEvent::Idle;
    proposal_ = {};
    cursor_ = {};
    memory_ = {};
    budget_.begin_tick();
    if (view.candidates.fault != SweepFault::None)
        return view.candidates.fault;
    if (view.candidates.count > kSweepCandidateBudget ||
        !WorkBudget::take(budget_.candidates,
                          kSweepCandidateBudget,
                          static_cast<std::uint32_t>(view.candidates.count)))
        return SweepFault::CandidateOverflow;
    const auto* feature = view.profile.find("traversal");
    const auto& state = entry.ledger.state();
    const auto it = std::find_if(state.modules.begin(), state.modules.end(), [&](const auto& s) {
        return s.module_id == module_;
    });
    if (!feature || feature->module != module_ || it == state.modules.end() ||
        it->version != kTraversalSchema || it->bytes.size() != kTraversalBytes ||
        !Read({it->bytes.data(), kTraversalBytes}, memory_))
        return SweepFault::BadShape;
    if (memory_.action != Traversal::None &&
        (!state.action_id || !state.action_phase || state.tick < state.action_start_tick ||
         (RootLed(memory_.action) &&
          (state.action_phase >= TraversalTicks(memory_.action) ||
           state.tick - state.action_start_tick != state.action_phase - 1U))))
        return SweepFault::BadShape;
    return SweepFault::None;
}

LegalityVerdict TraversalAction::Legal(const LegalityQuery& query) {
    const auto& edge = query.queued.edge;
    const auto& state = entry_->ledger.state();
    const bool module = edge.verb_namespace == verbs::kModule && edge.module == module_;
    if (!module && !(edge.verb_namespace == verbs::kCore &&
                     (edge.verb == verbs::kJump || edge.verb == verbs::kTraverse)))
        return LegalityVerdict::Start();
    const auto refuse = [](RouteReason reason) {
        return LegalityVerdict::Refuse(static_cast<std::uint8_t>(reason));
    };
    if (module && edge.verb == static_cast<unsigned>(Traversal::Cancel)) {
        if (!edge.addressed || *edge.addressed != state.action_id ||
            memory_.action == Traversal::None || edge.seat || edge.target || edge.sector ||
            (RootLed(memory_.action) && state.action_phase >= CommitTick(memory_.action)))
            return refuse(RouteReason::Invalid);
        cancel_ = true;
        return LegalityVerdict::Start();
    }
    if (edge.seat || edge.addressed || edge.sector)
        return refuse(RouteReason::Invalid);
    if (state.action_id || sequence_)
        return LegalityVerdict::Wait();
    if (!query.started_this_tick.empty())
        return LegalityVerdict::Wait();

    admission_ = AdmitTraversal(*view_, state, entry_->shapes, edge, memory_.grace, budget_);
    if (admission_.fault != SweepFault::None)
        return refuse(RouteReason::Budget);
    if (admission_.reason != RouteReason::None) {
        if (edge.verb_namespace == verbs::kCore && edge.verb == verbs::kJump &&
            admission_.reason == RouteReason::Support)
            return LegalityVerdict::Wait();
        return refuse(admission_.reason);
    }
    // The ledger pairs a same-tick press and release as a tap.
    cancel_ = query.queued.tap &&
              (admission_.action == Traversal::Ladder || admission_.action == Traversal::Climb);
    sequence_ = edge.sequence;
    return LegalityVerdict::Start();
}

void TraversalAction::Stop(BodyState& state, TraversalEvent event) {
    event_ = event;
    if (event == TraversalEvent::Falling)
        state.support = {};
    memory_ = {};
    state.action_id = 0;
    state.action_start_tick = 0;
    state.action_phase = 0;
}

SweepFault TraversalAction::RootMotion(const BodyState& state) {
    const auto& m = memory_;
    const auto facing = RotationOf(m.yaw);
    const auto local = [&](Vec3i p) {
        const auto v = UnrotateYaw(facing, p - m.origin);
        return RootPoint{v.x, v.y, v.z, 0};
    };
    if (!InRange(m.endpoint - m.origin) || !InRange(admission_.landing - m.origin) ||
        !InRange(Position(state) - m.origin))
        return SweepFault::OutOfRange;
    const auto end = local(m.endpoint);
    const auto target = local(admission_.landing);
    const auto n = TraversalTicks(m.action);
    std::vector<RootKnot> knots;
    knots.reserve(static_cast<std::size_t>(n + 1));
    for (int i = 0; i <= n; ++i) {
        const auto at = TraversalPoint(m.action, {end.x, end.y, end.z}, m.apex, i);
        knots.push_back({static_cast<std::uint32_t>(i), {at.x, at.y, at.z, 0}});
    }
    RootPath path;
    RootPathError error;
    if (!RootPathFromKnots(static_cast<std::uint16_t>(m.action), false, knots, path, error))
        return SweepFault::BadShape;

    cursor_.tick = state.action_phase;
    cursor_.nominal = RootPathPoint(path, cursor_.tick);
    cursor_.proposed = m.proposed;
    cursor_.achieved = local(Position(state));
    RootStep step;
    if (!ProposeRootStep(path, cursor_, &target, step, error))
        return SweepFault::BadShape;
    // Rotate cumulative proposals before differencing. Rounding never
    // accumulates and the body's achieved position cannot repay a shortfall.
    const auto world = [&](const RootPoint& p) {
        return RotateYaw(facing, {p.x, p.y, p.z});
    };
    proposal_.root_velocity_mm_s = Velocity(world(cursor_.proposed) - world(m.proposed));
    memory_.proposed = cursor_.proposed;
    return SweepFault::None;
}

void TraversalAction::RailMotion(const DecideInput& in, BodyState& state) {
    const auto feet = Position(state);
    const auto delta = admission_.rail - feet;
    const bool ladder = memory_.action == Traversal::Ladder;
    if (ladder && state.action_phase < kAlignmentTicks) {
        const auto left = kAlignmentTicks - state.action_phase;
        proposal_.root_velocity_mm_s =
            Velocity({RoundDiv(delta.x, left), 0, RoundDiv(delta.z, left)});
        return;
    }
    const auto axis = in.resolved.input.axes[static_cast<std::size_t>(BodyAxis::Vertical)];
    const auto speed = RoundDiv((ladder ? 2000LL : 1500LL) * axis, kAxisMax);
    const auto top = admission_.top + kRailCrossingGap;
    if (feet.y >= top) {
        if (speed == 0)
            return;
        if (speed > 0 && admission_.reason != RouteReason::None) {
            event_ = TraversalEvent::ExitBlocked;
            return;
        }
        // Keep the intermediate steps above the support snap. Reserve a
        // millimetre for rounding or for the final support cast. Reverse
        // along the crossing before descending the ladder.
        if (speed > 0 || (ladder && delta != Vec3i{})) {
            const auto travel =
                speed > 0 ? admission_.landing - feet : Vec3i{delta.x, top - feet.y, delta.z};
            const auto left = 1 + Length(travel) / (kExitStepMm - 1);
            exiting_ = speed > 0 && left == 1;
            const auto vertical = exiting_ ? travel.y : RoundDiv(top - feet.y, left);
            proposal_.root_velocity_mm_s =
                Velocity({RoundDiv(travel.x, left), vertical, RoundDiv(travel.z, left)});
            return;
        }
    }
    const auto carry = ladder ? delta : Vec3i{};
    proposal_.root_velocity_mm_s = Velocity(carry);
    const auto remaining = (top - feet.y) * kTickDivisor;
    proposal_.root_velocity_mm_s[1] =
        static_cast<int>(speed > 0 ? std::min(speed, remaining) : speed);
}

SweepFault TraversalAction::Plan(const DecideInput& in, BodyState& state, Decision& decision) {
    const auto prior = memory_.action;
    if (prior != Traversal::None) {
        const bool released = std::any_of(
            in.resolved.released.begin(), in.resolved.released.end(), [&](const auto& e) {
                return e.module == module_ && e.verb == static_cast<unsigned>(prior);
            });
        if (cancel_ || (released && !RootLed(prior))) {
            Stop(state, RootLed(prior) ? TraversalEvent::Cancelled : TraversalEvent::Falling);
            decision.velocity_mm_s = {};
            return SweepFault::None;
        }
        BodyEdge request;
        request.verb_namespace = verbs::kCore;
        request.verb = verbs::kTraverse;
        request.target = memory_.target;
        admission_ = AdmitTraversal(*view_, state, entry_->shapes, request, 0, budget_, prior);
        if (admission_.fault != SweepFault::None)
            return admission_.fault;
        const bool exit = !RootLed(prior) && admission_.target == memory_.target &&
                          state.position_mm[1] >= admission_.top + kRailCrossingGap &&
                          (admission_.reason == RouteReason::Clearance ||
                           admission_.reason == RouteReason::Support);
        if ((!exit && admission_.reason != RouteReason::None) ||
            (RootLed(prior) && memory_.support != admission_.support)) {
            const bool early = RootLed(prior) && state.action_phase < CommitTick(prior);
            Stop(state, early ? TraversalEvent::Cancelled : TraversalEvent::Falling);
            decision.velocity_mm_s = {};
            return SweepFault::None;
        }
        event_ = TraversalEvent::Following;
    } else if (sequence_) {
        if (cancel_) {
            Stop(state, TraversalEvent::Falling);
            decision.velocity_mm_s = {};
            return SweepFault::None;
        }
        event_ = TraversalEvent::Started;
        memory_ = {};
        proposal_.cost = admission_.debit;
        if (admission_.action == Traversal::Jump) {
            proposal_.writes = kWrites;
            proposal_.root_velocity_mm_s = decision.velocity_mm_s;
            proposal_.root_velocity_mm_s[1] = kJumpSpeedMmS;
            decision.suspend_gravity = true;
            state.support = {};
            state.position_residual[1] = 0;
            return SweepFault::None;
        }
        state.action_id = sequence_;
        state.action_start_tick = state.tick;
        state.action_phase = 0;
        memory_.action = admission_.action;
        memory_.target = admission_.target;
        memory_.support = admission_.support;
        memory_.origin = Position(state);
        memory_.endpoint = admission_.landing;
        memory_.apex = admission_.top + kTraversalClearance - memory_.origin.y;
        memory_.yaw = state.yaw;
        state.position_residual = {};
    } else {
        return SweepFault::None;
    }
    state.support = {};
    decision.suspend_gravity = true;
    decision.delta_yaw = 0;
    proposal_.writes = kWrites;
    if (RootLed(memory_.action))
        return RootMotion(state);
    RailMotion(in, state);
    return SweepFault::None;
}

SweepFault TraversalAction::Decide(const DecideInput& in,
                                   BodyState& state,
                                   Decision& decision,
                                   FeatureRegistry& graph) {
    if (admission_.fault != SweepFault::None)
        return admission_.fault;
    decision = DefaultDecision(in);
    decision.stamina_cost = 0;
    if (const auto fault = Plan(in, state, decision); fault != SweepFault::None)
        return fault;
    const auto* feature = view_->profile.find("traversal");
    if (!feature || budget_.casts.accepted > feature->queries)
        return SweepFault::CastBudget;
    TickView tick;
    tick.tick = static_cast<std::uint32_t>(state.tick);
    for (const auto& q : in.resolved.started) {
        const auto& e = q.edge;
        const int index = VerbIndex(e.verb_namespace, e.verb);
        if (index >= 0)
            tick.verbs_down |= 1ULL << index;
        else
            tick.module_verb = e.module;
    }
    const auto result = graph.Step(tick, state.modules, nullptr);
    if (!result.published || result.resolved.cost > UINT16_MAX ||
        (proposal_.writes && result.resolved.root_module != module_))
        return SweepFault::BadShape;
    if (result.resolved.root_module)
        decision.velocity_mm_s = result.resolved.root_velocity_mm_s;
    decision.stamina_cost = static_cast<std::uint16_t>(result.resolved.cost);
    return SweepFault::None;
}

SweepFault TraversalAction::Gather(CandidateSet& candidates, WorkBudget& budget) const {
    candidates = view_->candidates;
    budget = budget_;
    return candidates.fault;
}

SweepFault TraversalAction::Finish(const DecideInput& in, BodyState& state, WorkBudget& budget) {
    budget_ = budget;
    const auto action = memory_.action;
    if (action == Traversal::None) {
        if (event_ == TraversalEvent::Idle) {
            if (state.support.kind != SupportKind::None)
                memory_.grace = 0;
            else if (in.previous.support.kind != SupportKind::None)
                memory_.grace = 2;
            else if (memory_.grace)
                --memory_.grace;
        }
    } else {
        if (state.action_phase < UINT16_MAX)
            ++state.action_phase;
        if (RootLed(action)) {
            const auto moved =
                UnrotateYaw(RotationOf(memory_.yaw), Position(state) - Position(in.previous));
            RootPathError error;
            if (!SettleRootStep(cursor_,
                                {static_cast<int>(moved.x),
                                 static_cast<int>(moved.y),
                                 static_cast<int>(moved.z),
                                 0},
                                error))
                return SweepFault::BadShape;
            exiting_ = state.action_phase == TraversalTicks(action);
        }
        const bool landed = state.support.kind != SupportKind::None;
        // A swept shortfall invalidates the rest of a root path. Compare
        // in world space so rounding a rotated step cannot trigger an abort.
        const auto& p = memory_.proposed;
        if (RootLed(action) && !exiting_ &&
            Position(state) !=
                memory_.origin + RotateYaw(RotationOf(memory_.yaw), {p.x, p.y, p.z})) {
            const bool early = in.previous.action_phase < CommitTick(action);
            Stop(state, early ? TraversalEvent::Cancelled : TraversalEvent::Falling);
            state.velocity_mm_s = {};
        } else if (exiting_) {
            const auto error = Position(state) - admission_.landing;
            const bool arrived = landed && state.support.support_id == admission_.support &&
                                 std::abs(error.x) <= kContactGapMm &&
                                 std::abs(error.z) <= kContactGapMm &&
                                 std::abs(error.y) <= kContactGapMm;
            if (arrived || RootLed(action)) {
                Stop(state, arrived ? TraversalEvent::Landed : TraversalEvent::Falling);
                state.velocity_mm_s = {};
            } else {
                event_ = TraversalEvent::ExitBlocked;
                state.support = {};
            }
        } else if (!RootLed(action) && landed && proposal_.root_velocity_mm_s[1] < 0) {
            Stop(state, TraversalEvent::Landed);
        } else {
            state.support = {};
        }
    }
    auto it = Slice(state, module_);
    if (it == state.modules.end() || it->bytes.size() != kTraversalBytes)
        return SweepFault::BadShape;
    StateBuffer buffer{it->bytes.data(), kTraversalBytes, 0};
    return Write(memory_, buffer) == FeatureStatus::Ok ? SweepFault::None : SweepFault::BadShape;
}
} // namespace luminumbra::body
