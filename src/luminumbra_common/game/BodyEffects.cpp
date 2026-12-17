#include "body/RoleContacts.h"

#include "body/FallRecovery.h"

#include <algorithm>
#include <utility>

namespace luminumbra::body {
namespace {
struct Fighter {
    MeleeEquipment equipment;
    MeleeClock clock;
    Reaction reacting = Reaction::None;
    const CarryObject* item = nullptr;
    const GripBinding* grip = nullptr;
    Vec3i offset{};
    CustodyTrace* trace = nullptr;
    ContactBody* body = nullptr;
    bool glancing = false;
};

struct HurtShape {
    SweepShape shape;
    Vec3i half{};
    std::uint16_t region = 0;
};

SweepFault CompileHurt(const RigGeometry& rig, WorkCounter& work, std::vector<HurtShape>& shapes) {
    if (!WorkBudget::take(
            work,
            kMaxRigHurtShapes,
            static_cast<std::uint32_t>(std::min<std::size_t>(UINT32_MAX, rig.hurtShapes.size()))))
        return SweepFault::ShapeBudget;
    if (rig.hurtShapes.empty() || rig.roles.size() > kMaxRigFrames ||
        rig.sockets.size() > kMaxRigFrames - rig.roles.size())
        return SweepFault::BadShape;
    RigGeometry frames;
    frames.roles = rig.roles;
    frames.stances.resize(1);
    for (auto authored : rig.hurtShapes) {
        if (authored.sensor || authored.role >= rig.roles.size())
            return SweepFault::BadShape;
        HurtShape hurt;
        hurt.region = authored.region;
        // Boxes in the fixture are aligned to their body's yaw. Refuse a
        // tilted frame instead of silently replacing the box by a capsule.
        if (authored.kind == ShapeKind::Box) {
            if (authored.local.rotation != QQuat{})
                return SweepFault::BadShape;
            for (int role = authored.role; role >= 0;) {
                const auto& frame = rig.roles[static_cast<std::size_t>(role)];
                if (frame.local.rotation != QQuat{} || frame.parent >= role)
                    return SweepFault::BadShape;
                role = frame.parent;
            }
            const auto d = authored.dimensions;
            if (d.x <= 0 || d.y <= 0 || d.z <= 0)
                return SweepFault::BadShape;
            hurt.half = {(d.x + 999LL) / 1000, (d.y + 999LL) / 1000, (d.z + 999LL) / 1000};
            authored.kind = ShapeKind::Sphere;
        }
        frames.stances[0].shapes = {authored};
        SweepShapeSet one;
        if (auto f = CompileShapeSet(frames, 0, one); f != SweepFault::None)
            return f;
        hurt.shape = one.shapes[0];
        hurt.shape.index = static_cast<std::uint8_t>(shapes.size());
        shapes.push_back(hurt);
    }
    return SweepFault::None;
}

SweepFault
Volume(const Fighter& target, const SweepShape& shape, Vec3i half, Vec3i prior, RoleVolume& out) {
    const auto& a = target.body->begin;
    const auto& b = target.body->end;
    const bool box = half != Vec3i{};
    auto& c = out.shape;
    c.kind = c.target.kind = box ? CandidateKind::Box : CandidateKind::BodyShape;
    c.priority = Obstruction::Body;
    c.target.body = a.key;
    c.target.role = shape.role;
    c.target.shape = shape.index;
    c.yaw = a.yaw;
    c.delta_yaw =
        (b.yaw - a.yaw + kYawUnitsPerTurn * 3 / 2) % kYawUnitsPerTurn - kYawUnitsPerTurn / 2;
    if (box)
        c.half_mm = half;
    else {
        c.p = shape.a;
        c.q = shape.b;
        c.radius = shape.radius;
    }
    const Vec3i center = box ? shape.a : Vec3i{};
    const auto p = RotateYaw(RotationOf(a.yaw), center + prior);
    const auto q = RotateYaw(RotationOf(b.yaw), center + target.offset);
    c.origin_mm = {a.position_mm[0] + p.x, a.position_mm[1] + p.y, a.position_mm[2] + p.z};
    const std::array<std::int64_t, 3> end{
        b.position_mm[0] + q.x, b.position_mm[1] + q.y, b.position_mm[2] + q.z};
    for (std::size_t i = 0; i < 3; ++i) {
        const auto d = end[i] - c.origin_mm[i];
        if (!std::in_range<std::int32_t>(d))
            return SweepFault::OutOfRange;
        c.delta_mm[i] = static_cast<int>(d);
    }
    return SweepFault::None;
}

struct Exchange {
    const BodyRegistry& registry;
    const CarryInputs& inputs;
    const CarryGraph& custody;
    const MeleeHooks& hooks;
    std::vector<Fighter> actors;
    std::vector<HurtShape> hurts;
    std::vector<BodyImpact> events;

    Fighter& Find(BodyKey key) {
        return *std::find_if(
            actors.begin(), actors.end(), [&](const auto& a) { return key == a.equipment.owner; });
    }

    SweepFault Prepare(std::span<const MeleeEquipment> equipment, WorkCounter& work) {
        if (equipment.size() != registry.size() || equipment.size() > kViewOwnerBudget ||
            inputs.actions || !hooks.evaluate || !hooks.step)
            return SweepFault::BadShape;
        const auto& rules = hooks.rules;
        for (auto index : registry.SortedIndices()) {
            const auto& state = registry.entries()[index].ledger.state();
            const auto it = std::find_if(equipment.begin(), equipment.end(), [&](const auto& e) {
                return e.owner == state.key;
            });
            auto& a = actors.emplace_back();
            if (it == equipment.end() || it->arc < -180 * 256 || it->arc > 180 * 256 ||
                !a.clock.Begin(inputs.profile, state, rules, inputs.load))
                return SweepFault::BadShape;
            a.equipment = *it;
            a.reacting = a.clock.state.reaction;
        }
        return CompileHurt(inputs.rig, work, hurts);
    }

    std::optional<LegalityVerdict> Legal(const BodyKey& key,
                                         const HandState& hand,
                                         const GripBinding* grip,
                                         const LegalityQuery& query) {
        const auto& clock = Find(key).clock;
        const auto& e = query.queued.edge;
        if (!clock.Owns(e)) {
            if (clock.state.phase != MeleePhase::Ready || clock.state.remaining ||
                std::any_of(query.started_this_tick.begin(),
                            query.started_this_tick.end(),
                            [&](const auto& q) { return clock.Owns(q.edge); }))
                return LegalityVerdict::Wait();
            return std::nullopt;
        }
        if (!inputs.profile.verbs.Supports(e) || !grip || hand.charge || hand.pending_drop ||
            hand.object.kind != BodyKind::Other)
            return LegalityVerdict::Refuse(static_cast<std::uint8_t>(MeleeRefusal::Equipment));
        return clock.Legal(query);
    }

    SweepFault
    Decide(BipedModules modules, const DecideInput& input, BodyState& state, Decision& d) {
        auto& a = Find(input.key);
        if (!a.clock.Decide(input.resolved))
            return SweepFault::BadShape;
        const auto& s = a.clock.state;
        modules.input.load.leg_injured |= s.injured != 0;
        if (s.phase == MeleePhase::Release)
            modules.input.turn_cap = std::min(modules.input.turn_cap, kReleaseTurn);
        if (auto f = modules.Decide(input, state, d); f != SweepFault::None)
            return f;
        d.stamina_cost =
            static_cast<std::uint16_t>(std::min<int>(UINT16_MAX, d.stamina_cost + a.clock.debit()));
        if (a.reacting >= Reaction::Stagger)
            ConstrainRecovery(input.previous, d);
        return SweepFault::None;
    }

    SweepFault Posture(BipedModules modules,
                       const DecideInput& input,
                       BodyState& state,
                       SweepShapeSet& shapes,
                       const CandidateSet& scene,
                       WorkBudget& work) {
        auto& a = Find(input.key);
        if (a.reacting != Reaction::Knockdown)
            return modules.Posture(input, state, shapes, scene, work);
        const auto preset = MotionPreset(inputs.profile);
        BipedMemory memory;
        if (!preset || !ReadBiped(inputs.profile, state, memory))
            return SweepFault::BadShape;
        const auto& durations = Tuning(*preset).stance_ticks;
        BodyPosture prone;
        prone.phase = prone.goal = 2;
        state.posture = 2;
        if (auto f = AdvancePosture(inputs.stances,
                                    {1, 1},
                                    {},
                                    {Stance::Prone, false, modules.input.posture.carried},
                                    prone,
                                    state,
                                    shapes,
                                    scene,
                                    work);
            f != SweepFault::None)
            return f;
        if (a.clock.state.reaction == Reaction::None) {
            bool clear = false;
            if (auto f = RecoverStanding(modules, state, shapes, scene, work, clear);
                f != SweepFault::None)
                return f;
            if (!clear)
                a.clock.state.React(Reaction::Knockdown, 1, false, false);
        }
        memory.pose = {};
        memory.pose.goal = state.posture;
        memory.pose.phase =
            state.posture ? static_cast<std::uint8_t>(durations[0] + durations[1]) : 0;
        return WriteBiped(inputs.profile, memory, state) ? SweepFault::None : SweepFault::BadShape;
    }

    SweepFault Scene(const Fighter& attacker, std::vector<RoleVolume>& volumes) const {
        for (const auto& obstacle : inputs.obstacles)
            volumes.push_back({obstacle});
        for (const auto& target : actors) {
            if (&target == &attacker || !target.body)
                continue;
            const auto& key = target.equipment.owner;
            const auto& shapes = registry.Find(key)->shapes;
            const auto* prior = target.item ? custody.Find(target.item->key) : nullptr;
            const auto count = inputs.stances.upper.count +
                               (prior && prior->parent == key ? target.grip->solids.count : 0);
            const auto offset = shapes.count < count ? Vec3i{}
                                                     : shapes.shapes[shapes.count - count].a -
                                                           inputs.stances.upper.shapes[0].a;
            for (const auto& hurt : hurts) {
                auto& v = volumes.emplace_back();
                v.layer = ContactLayer::Hurt;
                v.region = hurt.region;
                if (auto f = Volume(target, hurt.shape, hurt.half, offset, v);
                    f != SweepFault::None)
                    return f;
            }
            if (!target.item || (!target.grip->shield && !target.clock.state.guard))
                continue;
            const auto& grip = *target.grip;
            for (std::size_t i = 0; i < grip.solids.count; ++i) {
                auto& v = volumes.emplace_back();
                v.layer = grip.shield ? ContactLayer::Shield : ContactLayer::Guard;
                if (auto f = Volume(target, grip.solids.shapes[i], {}, offset, v);
                    f != SweepFault::None)
                    return f;
            }
        }
        return SweepFault::None;
    }

    SweepFault Trace(Fighter& a, std::vector<RoleContact>& all) const {
        const auto& s = a.clock.state;
        if (s.phase != MeleePhase::Release)
            return SweepFault::None;
        const auto* previous = a.item ? custody.Find(a.item->key) : nullptr;
        if (!previous || previous->parent != a.equipment.owner) {
            a.clock.state.Stop();
            return SweepFault::None;
        }
        ReleasePath path;
        path.owner = a.equipment.owner;
        path.labels = a.equipment.labels;
        const int arc = a.equipment.braced ? 0 : a.equipment.arc * (s.sector % 2 ? 1 : -1);
        if (auto f = BuildReleasePath(a.clock, *a.grip, previous->pose, a.item->pose, arc, path);
            f != SweepFault::None)
            return f;
        std::vector<RoleVolume> scene;
        if (auto f = Scene(a, scene); f != SweepFault::None)
            return f;
        std::vector<RoleContact> hits;
        if (auto f = SweepRoles(path, scene, a.trace->held, a.trace->budget, hits);
            f != SweepFault::None)
            return f;
        all.insert(all.end(), hits.begin(), hits.end());
        return SweepFault::None;
    }

    SweepFault Resolve(std::span<const RoleContact> contacts, BodyKey& owner) {
        // Stage the entire equal-time group before applying interruptions.
        std::vector<BodyImpact> group;
        for (const auto& c : contacts) {
            owner = c.owner;
            auto& a = Find(c.owner);
            auto& s = a.clock.state;
            if (s.phase != MeleePhase::Release)
                continue;
            const bool world = c.layer == ContactLayer::World;
            auto& target = world ? a : Find(c.hit.target.body);
            const auto& other = target.clock.state;
            const auto& begin = a.body->begin;
            const MeleeHit hit{world ? BodyKey{} : c.hit.target.body, 0};
            if (!world && s.Contains(hit))
                continue;
            if (!world && !s.Record(hit))
                return SweepFault::PairBudget;
            const auto& end = target.body->end;
            const auto available = std::max(0, end.stamina - target.body->cost);
            const auto defense = c.layer == ContactLayer::Guard || c.layer == ContactLayer::Shield
                                     ? other.Defend(s.sector)
                                     : Defense::Open;
            BodyImpact event;
            if (!hooks.evaluate({c,
                                 defense,
                                 a.item->grip.mass_g,
                                 target.trace->mass_g,
                                 static_cast<std::uint16_t>(available),
                                 target.equipment.protected_body,
                                 a.equipment.braced},
                                event))
                return SweepFault::BadShape;
            event.contact = c;
            event.id = {{begin.key, begin.session_epoch, begin.control_epoch, s.action},
                        hit.target,
                        world ? c.hit.target.geometry : GeometryId{},
                        hit.ordinal};
            event.tick = end.tick;
            group.push_back(event);
        }
        for (const auto& event : group) {
            const auto& c = event.contact;
            auto& source = Find(c.owner);
            if (c.layer != ContactLayer::Hurt) {
                if (c.glance)
                    source.glancing = true;
                else
                    source.clock.state.Stop();
                const auto blocker =
                    c.layer == ContactLayer::World ? source.item->key : c.hit.target.body;
                source.body->pending.push_back({event.tick, blocker, event.recoil_mm_s});
            }
            if (c.layer != ContactLayer::World) {
                auto& target = Find(c.hit.target.body);
                auto& s = target.clock.state;
                if (event.defense == Defense::Perfect || event.defense == Defense::Parry)
                    s.Parried(source.clock.state.sector);
                s.React(event.reaction,
                        event.duration,
                        event.leg_injury,
                        event.defense == Defense::Broken);
                auto& cost = target.body->cost;
                cost =
                    static_cast<std::uint16_t>(std::min<int>(UINT16_MAX, cost + event.guard_cost));
                if (event.impulse_mm_s != std::array<std::int32_t, 3>{})
                    target.body->pending.push_back({event.tick, c.owner, event.impulse_mm_s});
            }
            events.push_back(event);
        }
        return SweepFault::None;
    }

    SweepFault Contacts(std::span<ContactBody> roster, BodyKey& owner) {
        if (roster.size() != actors.size())
            return SweepFault::BadShape;
        std::vector<RoleContact> hits;
        for (auto& participant : roster)
            Find(participant.end.key).body = &participant;
        for (auto& participant : roster) {
            owner = participant.end.key;
            if (auto f = Trace(Find(owner), hits); f != SweepFault::None)
                return f;
        }
        std::sort(hits.begin(), hits.end(), ContactBefore);
        for (auto first = hits.begin(); first != hits.end();) {
            const auto end = std::find_if(
                first, hits.end(), [&](const auto& hit) { return hit.hit.toi != first->hit.toi; });
            if (auto f = Resolve({first, end}, owner); f != SweepFault::None)
                return f;
            first = end;
        }
        for (auto& participant : roster) {
            owner = participant.end.key;
            auto& actor = Find(owner);
            if (actor.glancing)
                actor.clock.state.Stop();
            if (!WriteMelee(inputs.profile, actor.clock.state, participant.end))
                return SweepFault::BadShape;
        }
        return SweepFault::None;
    }
};
} // namespace

BodyStepResult ResolveMelee(const BodyRegistry& registry,
                            std::uint64_t tick,
                            const CarryInputs& inputs,
                            const CarryGraph& custody,
                            const MeleeHooks& hooks,
                            std::span<const MeleeEquipment> equipment,
                            MeleeReport& report) {
    report = {};
    Exchange tx{registry, inputs, custody, hooks, {}, {}, {}};
    if (auto f = tx.Prepare(equipment, report.hurt_shapes); f != SweepFault::None) {
        BodyStepResult failure;
        failure.tick = tick;
        failure.status = StepStatus::Refused;
        failure.reason = RefusalReason::Sweep;
        failure.fault = f;
        return failure;
    }
    CarryActions actions;
    actions.legal = [&](const auto&... args) {
        return tx.Legal(args...);
    };
    actions.decide = [&](auto&&... args) {
        return tx.Decide(args...);
    };
    actions.posture = [&](auto&&... args) {
        return tx.Posture(args...);
    };
    actions.pose = [&](const BodyKey& owner,
                       const CarryObject* item,
                       const GripBinding& grip,
                       Vec3i offset,
                       CustodyTrace& trace) {
        auto& a = tx.Find(owner);
        a.item = item;
        a.grip = &grip;
        a.trace = &trace;
        a.offset = offset;
    };
    actions.contacts = [&](auto roster, BodyKey& owner) {
        return tx.Contacts(roster, owner);
    };
    auto result = hooks.step(actions, report.custody);
    if (result.status == StepStatus::Published)
        report.impacts = std::move(tx.events);
    return result;
}
} // namespace luminumbra::body
