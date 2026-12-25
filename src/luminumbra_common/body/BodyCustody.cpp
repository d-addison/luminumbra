#include "body/HeldMotion.h"

#include "body/BodyCodec.h"

#include <algorithm>
#include <utility>

namespace luminumbra::body {
namespace {

struct Carrier {
    HandState hands;
    CarryObject* item = nullptr;
    GripBinding grip;
    CustodyTrace trace;
    SweepPose end;
    SweepShapeSet shapes;
    bool acquired = false;
    std::uint32_t release = 0;
    SweepFault fault = SweepFault::None;

    LegalityVerdict Refuse(CustodyReason reason) {
        trace.reason = reason;
        return LegalityVerdict::Refuse(static_cast<std::uint8_t>(reason));
    }
};

Vec3i Position(const SweepPose& pose) {
    const auto& p = pose.position_mm;
    return {p[0], p[1], p[2]};
}

// The biped appends upper volumes, then carried volumes, with a shared
// stance/trim/lean offset. Read it from the resolved shape set.
Vec3i Offset(const BipedStances& rig, const SweepShapeSet& shapes, std::size_t carried) {
    if (shapes.count < rig.upper.count + carried)
        return {}; // initial standing capsule
    return shapes.shapes[shapes.count - rig.upper.count - carried].a - rig.upper.shapes[0].a;
}

struct Transaction {
    const CarryInputs& in;
    BodyRegistry registry;
    CarryGraph& graph;
    const CarryStorage& storage;
    std::vector<Carrier> carriers;
    std::vector<GripBinding> bindings;
    std::vector<CustodyEvent> events;
    CandidateSet scene;
    WorkBudget gather;

    Transaction(const CarryInputs& inputs,
                const BodyRegistry& original,
                CarryGraph& scratch,
                const CarryStorage& store)
        : in(inputs)
        , registry(original)
        , graph(scratch)
        , storage(store) {}

    Carrier& Owner(const BodyKey& key) {
        return *std::find_if(
            carriers.begin(), carriers.end(), [&](const auto& c) { return c.trace.owner == key; });
    }

    SweepFault PrepareItems(const ResolvedFeature& hands) {
        auto& objects = graph.objects;
        auto owners = registry.size();
        const auto allowed = [&](std::uint16_t socket) {
            return std::binary_search(hands.sockets.begin(), hands.sockets.end(), socket);
        };
        std::sort(objects.begin(), objects.end(), [](const auto& a, const auto& b) {
            return CompareKeys(a.key, b.key) < 0;
        });
        bindings.resize(objects.size());
        for (std::size_t i = 0; i < objects.size(); ++i) {
            auto& item = objects[i];
            const auto key = item.key;
            if (!key.valid() || registry.Find(key) || (i && key == objects[i - 1].key) ||
                (item.parent != BodyKey{} &&
                 (!item.parent.valid() || item.in_flight || !registry.Find(item.parent) ||
                  graph.WouldCycle(item.parent, key))))
                return SweepFault::BadShape;
            if (!allowed(item.grip.primary) || (item.grip.support && !allowed(*item.grip.support)))
                return SweepFault::BadShape;
            WorkCounter solids;
            const auto fault = CompileGrip(in.rig, item.grip, bindings[i], solids);
            if (fault != SweepFault::None)
                return fault;
            if (key.kind == BodyKind::Other) {
                if ((i && key.kind == objects[i - 1].key.kind && key.id == objects[i - 1].key.id) ||
                    !item.type || !storage.locate(item))
                    return SweepFault::BadShape;
            } else if (item.type || item.in_flight) {
                return SweepFault::BadShape;
            } else if (++owners > kViewOwnerBudget) {
                return SweepFault::CandidateOverflow;
            }
            if (item.pose.yaw < 0 || item.pose.yaw >= kYawUnitsPerTurn ||
                std::any_of(item.pose.position_mm.begin(), item.pose.position_mm.end(), [](auto v) {
                    return v < -kSweepWorldRangeMm || v > kSweepWorldRangeMm;
                }))
                return SweepFault::OutOfRange;
        }
        return SweepFault::None;
    }

    SweepFault Prepare() {
        const auto* hands = BodyHands::Select(in.profile);
        if (!storage.locate || !storage.claim || !storage.place || !hands ||
            !in.stances.upper.count || in.stances.upper.count > kSweepShapeBudget ||
            in.load.supported_g != 0)
            return SweepFault::BadShape;
        if (registry.size() > kViewOwnerBudget || graph.objects.size() > kSweepCandidateBudget)
            return SweepFault::CandidateOverflow;
        if (auto f = PrepareItems(*hands); f != SweepFault::None)
            return f;
        for (const auto& obstacle : in.obstacles) {
            if (auto f = AddCandidate(scene, obstacle, gather); f != SweepFault::None)
                return f;
        }
        // Equal target IDs must denote identical geometry. Conflicting
        // duplicates cannot be resolved by an unstable sort.
        for (std::size_t i = 0; i < scene.count; ++i)
            for (std::size_t j = 0; j < i; ++j)
                if (scene.items[i].target == scene.items[j].target &&
                    scene.items[i] != scene.items[j])
                    return SweepFault::UnknownGeometry;
        FinalizeCandidates(scene);
        carriers.resize(registry.size());
        for (auto index : registry.SortedIndices()) {
            auto& entry = registry.entries()[index];
            const auto& state = entry.ledger.state();
            auto& c = carriers[index];
            if (std::any_of(state.position_mm.begin(), state.position_mm.end(), [](auto v) {
                    return v < -kSweepWorldRangeMm || v > kSweepWorldRangeMm;
                }))
                return SweepFault::OutOfRange;
            c.trace.owner = state.key;
            c.end = {state.position_mm, state.yaw};
            c.shapes = entry.shapes;
            c.trace.budget = gather;
            if (!BodyHands::Read(in.profile, state, c.hands) || !entry.shapes.count ||
                entry.shapes.count > kSweepShapeBudget)
                return SweepFault::BadShape;
            for (std::size_t i = 0; i < graph.objects.size(); ++i) {
                auto& item = graph.objects[i];
                if (item.parent != state.key)
                    continue;
                if (c.item || c.hands.object != item.key)
                    return SweepFault::BadShape;
                c.item = &item;
                c.grip = bindings[i];
                const auto count = c.grip.solids.count;
                if (entry.shapes.count < count + in.stances.upper.count ||
                    !WorkBudget::take(
                        c.trace.held.solids, kMaxRigHeldShapes, static_cast<std::uint32_t>(count)))
                    return SweepFault::ShapeBudget;
                const auto offset = Offset(in.stances, entry.shapes, count);
                if (GripPose(c.grip, offset, state) != item.pose)
                    return SweepFault::BadShape;
                for (std::size_t j = 0; j < count; ++j) {
                    auto shape = c.grip.solids.shapes[j];
                    const auto slot = entry.shapes.count - count + j;
                    shape.index = static_cast<std::uint8_t>(slot);
                    shape.a = shape.a + offset;
                    shape.b = shape.b + offset;
                    if (shape != entry.shapes.shapes[slot])
                        return SweepFault::BadShape;
                }
            }
            if (c.hands.object.valid() != (c.item != nullptr))
                return SweepFault::BadShape;
            const auto prior = entry.legality;
            entry.legality = [this, &entry, &c, prior](const LegalityQuery& query) {
                if (prior) {
                    const auto verdict = prior(query);
                    if (verdict.decision != EdgeDecision::Start)
                        return verdict;
                }
                if (in.actions && in.actions->legal) {
                    const auto decision = in.actions->legal(
                        c.trace.owner, c.hands, c.item ? &c.grip : nullptr, query);
                    if (decision)
                        return *decision;
                }
                return Legal(entry, c, query.queued.edge);
            };
        }
        return SweepFault::None;
    }

    LegalityVerdict Claim(const BodyEntry& entry, Carrier& c, const BodyEdge& edge) {
        if (!edge.target)
            return c.Refuse(CustodyReason::Unknown);
        const auto& state = entry.ledger.state();
        if (graph.WouldCycle(state.key, *edge.target))
            return c.Refuse(CustodyReason::Cycle);
        if (c.item)
            return c.Refuse(CustodyReason::HandsBusy);
        auto it = std::find_if(graph.objects.begin(), graph.objects.end(), [&](const auto& object) {
            return object.key == *edge.target;
        });
        if (it == graph.objects.end())
            return c.Refuse(CustodyReason::Unknown);
        auto& item = *it;
        if (item.parent.valid() || item.in_flight)
            return c.Refuse(CustodyReason::Claimed);
        const auto& grip = bindings[static_cast<std::size_t>(it - graph.objects.begin())];
        const auto offset = Offset(in.stances, entry.shapes, 0);
        if (!WithinReach(grip, {state.position_mm, state.yaw}, offset, Position(item.pose)))
            return c.Refuse(CustodyReason::OutOfReach);
        if (!CanCarry(in.profile, in.load, item.grip.mass_g))
            return c.Refuse(CustodyReason::Overload);
        if (!WorkBudget::take(c.trace.held.solids,
                              kMaxRigHeldShapes,
                              static_cast<std::uint32_t>(grip.solids.count))) {
            c.fault = SweepFault::ShapeBudget;
            return c.Refuse(CustodyReason::Blocked);
        }
        HeldPath path;
        path.pose = GripPose(grip, offset, state);
        c.fault = LiftToGrip(grip, item.pose, scene, c.trace.budget, c.trace.held, path);
        if (c.fault != SweepFault::None || !path.clear())
            return c.Refuse(CustodyReason::Blocked);
        if (item.type && !storage.claim(item))
            return c.Refuse(CustodyReason::Storage);
        item.parent = state.key;
        item.pose = path.pose;
        c.hands.object = item.key;
        c.hands.grab = edge.sequence;
        c.item = &item;
        c.grip = grip;
        c.acquired = true;
        return LegalityVerdict::Start();
    }

    LegalityVerdict Legal(const BodyEntry& entry, Carrier& c, const BodyEdge& edge) {
        const auto* feature = BodyHands::Select(in.profile);
        if (!in.profile.verbs.Supports(edge))
            return c.Refuse(CustodyReason::InvalidAction);
        auto& hands = c.hands;
        if (edge.verb_namespace == verbs::kHandling) {
            if (edge.verb == verbs::kGrab)
                return Claim(entry, c, edge);
            if (edge.verb != verbs::kThrow) {
                if (c.item && !c.grip.free_hands())
                    return c.Refuse(CustodyReason::HandsBusy);
                return LegalityVerdict::Start();
            }
            if (!c.item || !c.item->type || (edge.target && *edge.target != hands.object))
                return c.Refuse(CustodyReason::NotHeld);
            if (hands.charge || hands.pending_drop)
                return c.Refuse(CustodyReason::HandsBusy);
            hands.charge = edge.sequence;
            return LegalityVerdict::Start();
        }
        if (edge.verb_namespace != verbs::kModule)
            return LegalityVerdict::Start();
        if (!c.item || edge.module != feature->module || edge.target || edge.seat || edge.sector ||
            !edge.addressed)
            return c.Refuse(CustodyReason::InvalidAction);
        const auto verb = static_cast<HandVerb>(edge.verb);
        if (verb == HandVerb::Drop && *edge.addressed == hands.grab && !hands.pending_drop) {
            hands.pending_drop = edge.sequence;
            hands.charge = hands.ticks = 0;
        } else if (*edge.addressed == hands.charge && verb == HandVerb::CancelCharge) {
            hands.charge = hands.ticks = 0;
        } else if (*edge.addressed == hands.charge && verb == HandVerb::Release) {
            c.release = edge.sequence;
        } else {
            return c.Refuse(CustodyReason::InvalidAction);
        }
        return LegalityVerdict::Start();
    }

    BipedModules Modules(const Carrier& c) const {
        BipedModules modules{in.profile, in.stances};
        modules.input.load = in.load;
        if (c.item) {
            modules.input.load.supported_g = c.item->grip.mass_g;
            modules.input.posture.carried = {c.grip.solids.shapes.data(), c.grip.solids.count};
        }
        return modules;
    }

    SweepFault Decide(const DecideInput& input, BodyState& state, Decision& decision) {
        auto& c = Owner(input.key);
        if (c.fault != SweepFault::None)
            return c.fault;
        if (c.acquired) {
            // Include newly attached volumes even on the acquisition tick.
            auto& shapes = registry.Find(input.key)->shapes;
            if (shapes.count + c.grip.solids.count > kSweepShapeBudget)
                return SweepFault::ShapeBudget;
            const auto offset = Offset(in.stances, shapes, 0);
            for (auto shape : Modules(c).input.posture.carried) {
                shape.a = shape.a + offset;
                shape.b = shape.b + offset;
                shape.index = static_cast<std::uint8_t>(shapes.count);
                shapes.shapes[shapes.count++] = shape;
            }
        }
        if (c.item) {
            for (const auto& up : input.resolved.released) {
                if (up.verb_namespace == verbs::kHandling && up.verb == verbs::kGrab &&
                    !c.release) {
                    c.hands.pending_drop = up.sequence;
                    c.hands.charge = c.hands.ticks = 0;
                }
            }
            c.hands.AdvanceCharge();
            c.hands.obstruction = 0;
        }
        auto modules = Modules(c);
        if (in.handling) {
            if (auto f = in.handling(input, c.item, modules); f != SweepFault::None)
                return f;
        }
        const auto fault = in.actions && in.actions->decide
                               ? in.actions->decide(modules, input, state, decision)
                               : modules.Decide(input, state, decision);
        c.trace.mass_g = decision.mass_g;
        return fault;
    }

    SweepFault Occupied(const Carrier& c,
                        CandidateSet& set,
                        WorkBudget& budget,
                        bool include_owner = true) const {
        for (auto index : registry.SortedIndices()) {
            const auto& other = carriers[index];
            if (!include_owner && other.trace.owner == c.trace.owner)
                continue;
            auto volumes = other.shapes;
            // Only the transferring item disappears from this gather.
            // The carrier's own posture still occupies space.
            if (other.trace.owner == c.trace.owner)
                volumes.count -= c.grip.solids.count;
            if (auto f = BodyCandidates(other.trace.owner,
                                        volumes,
                                        other.end.position_mm,
                                        other.end.yaw,
                                        {},
                                        0,
                                        set,
                                        budget);
                f != SweepFault::None)
                return f;
        }
        for (std::size_t i = 0; i < graph.objects.size(); ++i) {
            const auto& object = graph.objects[i];
            if (&object == c.item || object.parent.valid())
                continue;
            if (auto f = BodyCandidates(object.key,
                                        DetachedShapes(bindings[i]),
                                        object.pose.position_mm,
                                        object.pose.yaw,
                                        {},
                                        0,
                                        set,
                                        budget);
                f != SweepFault::None)
                return f;
        }
        FinalizeCandidates(set);
        return SweepFault::None;
    }

    SweepFault Transfer(Carrier& c,
                        const BodyState& state,
                        SweepShapeSet& shapes,
                        const CandidateSet& scene_at_end,
                        WorkBudget& budget) {
        auto& item = *c.item;
        const bool thrown = c.release != 0;
        CandidateSet occupied = scene_at_end;
        if (auto f = Occupied(c, occupied, budget); f != SweepFault::None)
            return f;
        HeldPath path;
        path.pose = item.pose;
        path.velocity_mm_s = item.velocity_mm_s;
        const auto fault = thrown ? ReleaseHeld(c.grip,
                                                in.throwing,
                                                item.grip.mass_g,
                                                c.hands.ticks,
                                                occupied,
                                                budget,
                                                c.trace.held,
                                                path)
                                  : PlaceHeld(c.grip, occupied, budget, c.trace.held, path);
        if (fault != SweepFault::None)
            return fault;
        if (!path.clear()) {
            c.trace.reason = CustodyReason::Blocked;
            c.hands.obstruction = path.obstruction;
            return SweepFault::None;
        }
        if (!thrown && item.type && !storage.place(item, path.pose)) {
            c.trace.reason = CustodyReason::Storage;
            return SweepFault::None;
        }
        events.push_back({state.tick,
                          state.key,
                          item.key,
                          thrown ? c.release : c.hands.pending_drop,
                          item.pose,
                          path.pose,
                          path.velocity_mm_s,
                          thrown});
        item.parent = {};
        item.pose = path.pose;
        item.in_flight = thrown;
        item.velocity_mm_s = path.velocity_mm_s;
        for (std::size_t i = 0; i < c.grip.solids.count; ++i)
            shapes.shapes[--shapes.count] = {};
        c.hands = {};
        c.item = nullptr;
        return SweepFault::None;
    }

    SweepFault Posture(const DecideInput& input,
                       BodyState& state,
                       SweepShapeSet& shapes,
                       const CandidateSet& candidates,
                       WorkBudget& budget) {
        auto& c = Owner(input.key);
        const auto motion =
            in.actions && in.actions->posture
                ? in.actions->posture(Modules(c), input, state, shapes, candidates, budget)
                : Modules(c).Posture(input, state, shapes, candidates, budget);
        if (motion != SweepFault::None)
            return motion;
        if (c.item) {
            const auto count = c.grip.solids.count;
            const auto casts = budget.casts.accepted - c.trace.budget.casts.accepted;
            auto fault = c.trace.held.Charge(count, candidates.count, casts);
            if (fault != SweepFault::None)
                return fault;
            // Point velocity from two settled sockets includes support travel,
            // turn and lean once. Recover the fractional root travel as well.
            auto& item = *c.item;
            const auto socket = GripPose(c.grip, Offset(in.stances, shapes, count), state);
            for (std::size_t axis = 0; axis < 3; ++axis) {
                const auto delta = socket.position_mm[axis] - item.pose.position_mm[axis];
                const auto v = delta * kTickDivisor + state.position_residual[axis] -
                               input.previous.position_residual[axis];
                if (v < INT32_MIN || v > INT32_MAX)
                    return SweepFault::ArithmeticOverflow;
                item.velocity_mm_s[axis] = static_cast<std::int32_t>(v);
            }
            item.pose = socket;
        }
        c.trace.budget = budget;
        c.end = {state.position_mm, state.yaw};
        c.shapes = shapes;
        return SweepFault::None;
    }

    SweepFault Attachments(BodyState& state, SweepShapeSet& shapes) {
        auto& c = Owner(state.key);
        if (c.release || c.hands.pending_drop) {
            const auto fault = Transfer(c, state, shapes, scene, c.trace.budget);
            if (fault != SweepFault::None)
                return fault;
            c.shapes = shapes;
        }
        if (in.response) {
            auto occupied = scene;
            if (c.item) {
                if (auto f = Occupied(c, occupied, c.trace.budget, false); f != SweepFault::None)
                    return f;
            }
            if (auto f = in.response(state, c.hands, c.item, occupied, c.trace);
                f != SweepFault::None)
                return f;
        }
        if (in.actions && in.actions->pose)
            in.actions->pose(state.key,
                             c.item,
                             c.grip,
                             Offset(in.stances, shapes, c.item ? c.grip.solids.count : 0),
                             c.trace);
        return BodyHands::Write(in.profile, c.hands, state) ? SweepFault::None
                                                            : SweepFault::BadShape;
    }
};
} // namespace

const CarryObject* CarryGraph::Find(const BodyKey& key) const {
    for (const auto& item : objects)
        if (item.key == key)
            return &item;
    return nullptr;
}

bool CarryGraph::WouldCycle(BodyKey parent, BodyKey child) const {
    for (std::size_t depth = 0; depth <= objects.size(); ++depth) {
        if (parent == child)
            return true;
        const auto* item = Find(parent);
        if (!item || !item->parent.valid())
            return false;
        parent = item->parent;
    }
    return true;
}

BodyStepResult StepCarriers(BodyRegistry& registry,
                            std::uint64_t tick,
                            const CarryInputs& inputs,
                            CarryGraph& scratch,
                            const CarryStorage& storage,
                            CustodyReport& report) {
    report = {};
    Transaction tx(inputs, registry, scratch, storage);
    if (auto f = tx.Prepare(); f != SweepFault::None) {
        BodyStepResult failure;
        failure.tick = tick;
        failure.status = StepStatus::Refused;
        failure.reason = RefusalReason::Sweep;
        failure.fault = f;
        return failure;
    }
    StepHooks hooks;
    hooks.decide_modules = [&](const DecideInput& input, BodyState& state, Decision& d) {
        return tx.Decide(input, state, d);
    };
    hooks.candidates =
        [&](const BodyKey& key, const BodyState&, CandidateSet& scene, WorkBudget& budget) {
            scene = tx.scene;
            budget = tx.Owner(key).trace.budget;
            return SweepFault::None;
        };
    hooks.posture = [&](const DecideInput& input,
                        BodyState& state,
                        SweepShapeSet& shapes,
                        const CandidateSet& scene,
                        WorkBudget& budget) {
        return tx.Posture(input, state, shapes, scene, budget);
    };
    hooks.attachments = [&](BodyState& state, SweepShapeSet& shapes) {
        return tx.Attachments(state, shapes);
    };
    if (inputs.actions)
        hooks.contacts = inputs.actions->contacts;
    hooks.settle = [&](const BodyKey& key, const BodyState& state) {
        std::vector<std::uint8_t> bytes;
        return EncodeState(state, bytes).ok() &&
               bytes.size() <= inputs.profile.limits.state_bytes &&
               (!inputs.settle || inputs.settle(key, state));
    };
    auto result = StepBodies(tx.registry, tick, hooks);
    for (const auto index : tx.registry.SortedIndices())
        report.traces.push_back(tx.carriers[index].trace);
    if (result.status == StepStatus::Published) {
        for (std::size_t i = 0; i < registry.size(); ++i)
            tx.registry.entries()[i].legality = std::move(registry.entries()[i].legality);
        registry = std::move(tx.registry);
        report.transfers = std::move(tx.events);
    }
    return result;
}
} // namespace luminumbra::body
