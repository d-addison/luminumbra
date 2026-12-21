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
};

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
    for (std::size_t i = 0; i < shapes.count; ++i) {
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

BodyStepResult StepBodies(BodyRegistry& registry, std::uint64_t tick, const StepHooks& hooks) {
    BodyStepResult result;
    result.tick = tick;
    if (registry.empty()) {
        return result;
    }

    const auto visit = [&](StepStage stage, const BodyKey& key) {
        result.visits.push_back({stage, key});
    };
    const auto refuse = [&](RefusalReason reason, SweepFault fault, const BodyKey& key) {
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
        return result;
    };

    const std::vector<std::size_t> order = registry.SortedIndices();
    std::vector<BodyEntry>& entries = registry.entries();
    std::vector<Work> work;
    result.outcomes.reserve(order.size());

    // ---- Read --------------------------------------------------------------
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
        const LegalityFn legality = entry.legality ? entry.legality : [](const LegalityQuery&) {
            return LegalityVerdict::Start();
        };
        item.resolved = entry.ledger.Resolve(legality);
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
        visit(StepStage::Read, key);
    }
    if (work.empty()) {
        return result;
    }

    // ---- Decide ------------------------------------------------------------
    for (Work& item : work) {
        const DecideInput input{item.key, item.begin, item.resolved};
        visit(StepStage::Decide, item.key);
        item.proposed = item.resolved.next;
        if (hooks.decide_modules) {
            const auto fault = hooks.decide_modules(input, item.proposed, item.decision);
            if (fault != SweepFault::None)
                return refuse(RefusalReason::Sweep, fault, item.key);
        } else {
            item.decision = hooks.decide ? hooks.decide(input) : DefaultDecision(input);
        }
    }

    // ---- Propose -----------------------------------------------------------
    for (Work& item : work) {
        item.proposed.pitch = item.decision.pitch;
        for (std::size_t axis = 0; axis < 3; ++axis) {
            item.proposed.velocity_mm_s[axis] = SaturateI32(
                static_cast<std::int64_t>(item.decision.velocity_mm_s[axis]) + item.impulse[axis]);
        }
        visit(StepStage::Propose, item.key);
    }

    // ---- Sweep -------------------------------------------------------------
    // Freeze the world-constrained proposals of the whole group before
    // resolving any pair. This includes gravity, remainders, support carry
    // and walls that shorten a neighbour's available travel.
    const auto integrate = [&](Work& item, BodyState& state) {
        const BodyEntry& entry = entries[item.index];
        MotionRequest request;
        request.delta_yaw = item.decision.delta_yaw;
        MotionResult motion;
        auto profile = entry.profile;
        if (item.decision.suspend_gravity)
            profile.gravity_per_tick_mm_s = 0;
        const auto fault = IntegrateAndConstrain(
            state, item.travel(entry), request, *item.candidates, profile, item.budget, motion);
        item.contacts = std::move(motion.contacts);
        return fault;
    };
    const auto path = [](const Work& item, SweepBody& body) {
        for (std::size_t axis = 0; axis < 3; ++axis) {
            const auto d = item.trial.position_mm[axis] - item.begin.position_mm[axis];
            if (d < kInt32Min || d > kInt32Max)
                return false;
            body.delta_mm[axis] = static_cast<std::int32_t>(d);
        }
        body.delta_yaw = YawDifference(item.begin.yaw, item.trial.yaw);
        return true;
    };
    std::vector<SweepBody> bodies;
    if (work.size() > 1)
        bodies.reserve(work.size());
    for (Work& item : work) {
        visit(StepStage::Sweep, item.key);
        item.candidates = std::make_unique<CandidateSet>();
        if (hooks.candidates) {
            const auto fault =
                hooks.candidates(item.key, item.proposed, *item.candidates, item.budget);
            if (fault != SweepFault::None)
                return refuse(RefusalReason::Sweep, fault, item.key);
        }
        FinalizeCandidates(*item.candidates);
        item.trial = item.proposed;
        if (const auto fault = integrate(item, item.trial); fault != SweepFault::None)
            return refuse(RefusalReason::Sweep, fault, item.key);
        if (work.size() == 1)
            continue;
        auto& body = bodies.emplace_back();
        body.key = item.key;
        body.shapes = item.travel(entries[item.index]);
        body.start = {item.begin.position_mm, item.begin.yaw};
        if (!path(item, body))
            return refuse(RefusalReason::Pairs, SweepFault::ArithmeticOverflow, item.key);
    }
    // Freeze both directions before advancing either body. A constrained
    // path can create a new impact behind a stopped neighbour. Update just
    // those candidates, keeping earlier blockers and the original proposals.
    const auto add = [&](Work& item, const SweepBody& peer) {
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
    };
    WorkBudget pair_budget;
    std::vector<PairContact> contacts;
    bool recheck = false;
    while (bodies.size() > 1) {
        PairResolution pairs;
        if (const auto f = ResolveBodyPairs(bodies, pair_budget, pairs, recheck);
            f != SweepFault::None)
            return refuse(RefusalReason::Pairs, f, BodyKey{});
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
            if (const auto f = add(work[a], bodies[b]); f != SweepFault::None)
                return refuse(RefusalReason::Pairs, f, bodies[a].key);
            if (const auto f = add(work[b], bodies[a]); f != SweepFault::None)
                return refuse(RefusalReason::Pairs, f, bodies[b].key);
        }
        contacts.insert(contacts.end(), pairs.contacts.begin(), pairs.contacts.end());
        bool changed = false;
        for (std::size_t i = 0; i < work.size(); ++i) {
            auto& item = work[i];
            if (!item.has_peer)
                continue;
            item.has_peer = false;
            FinalizeCandidates(*item.candidates);
            item.trial = item.proposed;
            if (const auto f = integrate(item, item.trial); f != SweepFault::None)
                return refuse(RefusalReason::Sweep, f, item.key);
            const auto delta = bodies[i].delta_mm;
            const auto yaw = bodies[i].delta_yaw;
            if (!path(item, bodies[i]))
                return refuse(RefusalReason::Pairs, SweepFault::ArithmeticOverflow, item.key);
            changed |= bodies[i].delta_mm != delta || bodies[i].delta_yaw != yaw;
        }
        // An isolated pair has no third path to interrupt. All rechecks
        // spend the original tick's pair, cast and motion pass budgets.
        if (!recheck && (bodies.size() == 2 || !changed))
            break;
        recheck = true;
    }
    for (Work& item : work) {
        item.proposed = std::move(item.trial);
        if (hooks.posture) {
            item.end_shapes = item.travel(entries[item.index]);
            const DecideInput input{item.key, item.begin, item.resolved};
            const auto pose_fault =
                hooks.posture(input, item.proposed, item.end_shapes, *item.candidates, item.budget);
            if (pose_fault != SweepFault::None)
                return refuse(RefusalReason::Sweep, pose_fault, item.key);
        }
    }

    // ---- Pose at both boundaries ------------------------------------------
    const auto pose_of = [&](const Work& item, const BodyState& state, PoseBoundary boundary) {
        return hooks.pose ? hooks.pose(item.key, state, boundary)
                          : DefaultPoseDigest(item.key, state, boundary);
    };
    for (Work& item : work) {
        item.pose_begin = pose_of(item, item.begin, PoseBoundary::Begin);
        visit(StepStage::PoseBegin, item.key);
    }
    for (Work& item : work) {
        if (hooks.attachments) {
            if (!hooks.posture)
                item.end_shapes = entries[item.index].shapes;
            const auto fault = hooks.attachments(item.proposed, item.end_shapes);
            if (fault != SweepFault::None)
                return refuse(RefusalReason::Sweep, fault, item.key);
        }
        item.pose_end = pose_of(item, item.proposed, PoseBoundary::End);
        visit(StepStage::PoseEnd, item.key);
    }

    // ---- Contacts ----------------------------------------------------------
    const auto participant = [&](const BodyKey& key) -> const Work& {
        return *std::lower_bound(
            work.begin(), work.end(), key, [](const Work& item, const BodyKey& other) {
                return CompareKeys(item.key, other) < 0;
            });
    };
    // The proposal cast also sees targets behind an earlier blocker. Only
    // queue impulses for shape pairs reached during constrained motion.
    const auto reached = [&](BodyKey key, std::uint8_t shape, BodyKey peer, std::uint8_t other) {
        return std::ranges::any_of(participant(key).contacts, [&](const SweepHit& hit) {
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
    {
        if (hooks.contacts) {
            std::vector<ContactBody> roster;
            roster.reserve(work.size());
            for (auto& item : work)
                roster.push_back(
                    {item.begin, item.proposed, item.decision.stamina_cost, item.pending});
            BodyKey owner;
            if (auto fault = hooks.contacts(roster, owner); fault != SweepFault::None)
                return refuse(RefusalReason::Pairs, fault, owner);
        }
        for (const Work& item : work) {
            visit(StepStage::Contacts, item.key);
        }
    }

    // ---- Settle ------------------------------------------------------------
    for (Work& item : work) {
        visit(StepStage::Settle, item.key);
        BodyState& state = item.proposed;
        const std::uint16_t cost = item.decision.stamina_cost;
        state.stamina = static_cast<std::uint16_t>(state.stamina > cost ? state.stamina - cost : 0);
        std::vector<std::uint8_t> bytes;
        if (!EncodeState(state, bytes).ok()) {
            return refuse(RefusalReason::Encode, SweepFault::None, item.key);
        }
        // Publication uses exactly the bytes admitted by the settlement gate.
        item.state_hash = HashBytes(bytes);
        if (hooks.settle && !hooks.settle(item.key, state)) {
            return refuse(RefusalReason::Settle, SweepFault::None, item.key);
        }
    }

    // ---- Publish: nothing above mutated the registry --------------------------
    result.published.reserve(work.size());
    for (Work& item : work) {
        BodyEntry& entry = entries[item.index];
        item.resolved.next = item.proposed;
        (void)entry.ledger.Commit(std::move(item.resolved));
        if (hooks.posture || hooks.attachments)
            entry.shapes = item.end_shapes;
        std::erase_if(entry.pending,
                      [tick](const BodyImpulse& impulse) { return impulse.tick < tick; });
        entry.pending.insert(entry.pending.end(), item.pending.begin(), item.pending.end());
    }
    for (const PairContact& contact : contacts) {
        BodyEntry* first = registry.Find(contact.first);
        BodyEntry* second = registry.Find(contact.second);
        if (first == nullptr || second == nullptr) {
            continue;
        }
        BodyImpulse onto_first;
        onto_first.tick = tick;
        onto_first.source = contact.second;
        BodyImpulse onto_second;
        onto_second.tick = tick;
        onto_second.source = contact.first;
        const auto a = participant(contact.first).decision.mass_g;
        const auto b = participant(contact.second).decision.mass_g;
        const auto split = [a, b](std::int64_t component, std::int64_t other) {
            if (a == 0 || b == 0 || a == b)
                return RoundDiv(component, 2LL * kQ15One);
            // Resolve normal speed before weighting to keep the product in range.
            return RoundDiv(RoundDiv(component, kQ15One) * other, a + b);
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
            first->pending.push_back(onto_first);
            second->pending.push_back(onto_second);
        }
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
        visit(StepStage::Publish, item.key);
        result.published.push_back(std::move(pub));
    }
    return result;
}

std::uint64_t HashVisits(std::span<const StageVisit> visits) {
    Hasher h;
    for (const StageVisit& v : visits) {
        h.Byte(static_cast<std::uint8_t>(v.stage));
        h.Key(v.key);
    }
    return h.value;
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
