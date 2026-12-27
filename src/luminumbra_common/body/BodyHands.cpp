#include "body/BodyHands.h"

#include "body/BodyIntent.h"

#include <algorithm>
#include <utility>

namespace luminumbra::body {
namespace {

// Reuse the structural compiler's integer rest-frame composition. A sphere's
// coincident endpoints give a point in that same frame, even under rotated parents.
RigShape Marker(std::uint16_t role, QFrame local = {}) {
    RigShape shape;
    shape.kind = ShapeKind::Sphere;
    shape.role = role;
    shape.local = local;
    shape.dimensions.x = 1000;
    return shape;
}

bool Local(Vec3i v) {
    constexpr auto limit = kSweepLocalRangeMm / 4;
    return v.x >= -limit && v.x <= limit && v.y >= -limit && v.y <= limit && v.z >= -limit &&
           v.z <= limit;
}

bool Limb(const RigGeometry& rig, const RigSocket& socket, GripPoint& point) {
    if (socket.chain < 0 || static_cast<std::size_t>(socket.chain) >= rig.chains.size() ||
        socket.role >= rig.roles.size())
        return false;
    point.chain = static_cast<std::uint16_t>(socket.chain);
    const auto& chain = rig.chains[point.chain];
    if (chain.kind != ChainKind::Limb || chain.support || chain.roles.size() < 3 ||
        chain.roles.size() > rig.roles.size() || chain.effector != chain.roles.back() ||
        chain.reach <= 0 || chain.reach > 1000 * kSweepLocalRangeMm / 4 ||
        socket.requiredReach < 0 || socket.requiredReach > chain.reach || chain.pole == QVec3{})
        return false;
    for (std::size_t i = 0; i < chain.roles.size(); ++i) {
        const auto role = chain.roles[i];
        if (role >= rig.roles.size() || (i && rig.roles[role].parent != chain.roles[i - 1]))
            return false;
    }
    point.reach_mm = chain.reach / 1000;
    return true;
}

bool Valid(const HandState& hands) {
    if (!hands.object.valid())
        return hands == HandState{};
    return hands.grab != 0 && hands.ticks <= kMaxChargeTicks &&
           ((hands.charge != 0) == (hands.ticks != 0)) && (!hands.charge || !hands.pending_drop);
}

template<class State, class Visit>
void Fields(State& hands, Visit field) {
    field(hands.object.kind);
    field(hands.object.id);
    field(hands.object.generation);
    field(hands.grab);
    field(hands.charge);
    field(hands.pending_drop);
    field(hands.ticks);
    field(hands.obstruction);
}

bool Decode(const StateView& view, HandState& out) {
    if (view.size != kHandsBytes || !view.data)
        return false;
    HandState hands;
    std::size_t pos = 0;
    Fields(hands, [&]<class T>(T& field) {
        std::uint64_t value = 0;
        for (std::size_t i = 0; i < sizeof(T); ++i)
            value |= static_cast<std::uint64_t>(view.data[pos++]) << (8 * i);
        field = static_cast<T>(value);
    });
    if (!Valid(hands))
        return false;
    out = hands;
    return true;
}

FeatureStatus Store(const HandState& hands, StateBuffer& out) {
    if (!Valid(hands) || out.capacity < kHandsBytes || !out.data)
        return FeatureStatus::Fault;
    out.size = 0;
    Fields(hands, [&](auto field) {
        for (std::size_t i = 0; i < sizeof(field); ++i)
            out.data[out.size++] =
                static_cast<std::uint8_t>(static_cast<std::uint64_t>(field) >> (8 * i));
    });
    return FeatureStatus::Ok;
}

bool Supported(const ResolvedFeature& f) {
    return f.module && f.api_major == kFeatureApiMajor && f.api_minor <= kFeatureApiMinor &&
           f.state_schema == kHandsSchema && f.state_bytes == kHandsBytes &&
           f.residency == FeatureResidency::Authority && f.phase == 3 &&
           f.writes == kWriteConstraint && f.queries >= 16 && f.events >= 1;
}

} // namespace

SweepFault
CompileGrip(const RigGeometry& rig, const GripSpec& spec, GripBinding& out, WorkCounter& solids) {
    if (rig.heldShapes.size() > kMaxRigHeldShapes) {
        (void)WorkBudget::take(
            solids,
            kMaxRigHeldShapes,
            static_cast<std::uint32_t>(std::min<std::size_t>(rig.heldShapes.size(), UINT32_MAX)));
        return SweepFault::ShapeBudget;
    }
    if (!spec.mass_g || !spec.moment_g_mm2 || !(rig.capabilities & kCapItemUse) ||
        rig.roles.size() > kMaxRigFrames || rig.sockets.size() > kMaxRigFrames - rig.roles.size() ||
        rig.chains.size() > kMaxRigChains || rig.hurtShapes.size() > kMaxRigHurtShapes ||
        spec.primary >= rig.sockets.size())
        return SweepFault::BadShape;
    GripBinding grip;
    const auto& primary = rig.sockets[spec.primary];
    grip.shield = primary.kind == SocketKind::Shield;
    if ((!grip.shield && primary.kind != SocketKind::Grip && primary.kind != SocketKind::Carry) ||
        !(primary.occupants & kOccupantItem) || !Limb(rig, primary, grip.primary))
        return SweepFault::BadShape;

    RigGeometry frames;
    frames.roles = rig.roles;
    RigRole pivot;
    pivot.parent = static_cast<std::int16_t>(primary.role);
    pivot.local = primary.local;
    const auto role = static_cast<std::uint16_t>(frames.roles.size());
    frames.roles.push_back(pivot);
    frames.stances.resize(2);
    auto& markers = frames.stances[0].shapes;
    const auto add = [&](const GripPoint& point, const RigSocket& socket) {
        markers.push_back(Marker(rig.chains[point.chain].roles.front()));
        markers.push_back(Marker(socket.role, socket.local));
    };
    add(grip.primary, primary);
    if (spec.support) {
        if (*spec.support >= rig.sockets.size())
            return SweepFault::BadShape;
        const auto& socket = rig.sockets[*spec.support];
        auto& point = grip.support.emplace();
        if (socket.kind != SocketKind::SupportHand || !(socket.occupants & kOccupantHand) ||
            !Limb(rig, socket, point) ||
            rig.chains[point.chain].effector == rig.chains[grip.primary.chain].effector)
            return SweepFault::BadShape;
        add(point, socket);
    }
    markers.push_back(Marker(role, {{0, 0, kRigUnit}, {}}));
    SweepShapeSet points;
    if (CompileShapeSet(frames, 0, points) != SweepFault::None)
        return SweepFault::BadShape;
    const auto bind = [&](GripPoint& point, std::size_t index) {
        point.shoulder_mm = points.shapes[index].a;
        point.contact_mm = points.shapes[index + 1].a;
        const auto d = point.contact_mm - point.shoulder_mm;
        return Local(point.shoulder_mm) && Local(point.contact_mm) &&
               Dot(d, d) <= static_cast<std::int64_t>(point.reach_mm) * point.reach_mm;
    };
    if (!bind(grip.primary, 0) || (grip.support && !bind(*grip.support, 2)))
        return SweepFault::BadShape;
    const auto forward = points.shapes[points.count - 1].a - grip.primary.contact_mm;
    if (!Local(forward) || Length(forward) < 998 || Length(forward) > 1002)
        return SweepFault::BadShape;
    const auto axis = NormalQ15(forward);
    grip.forward_q15 = {axis[0], axis[1], axis[2]};

    for (const auto& held : rig.heldShapes) {
        if (held.socket != spec.primary)
            continue;
        if (held.shape.sensor || held.shape.role >= rig.roles.size())
            return SweepFault::BadShape;
        frames.stances[1].shapes.push_back(held.shape);
    }
    if (!WorkBudget::take(
            solids, kMaxRigHeldShapes, static_cast<std::uint32_t>(frames.stances[1].shapes.size())))
        return SweepFault::ShapeBudget;
    if (const auto fault = CompileShapeSet(frames, 1, grip.solids); fault != SweepFault::None)
        return fault;
    for (std::size_t i = 0; i < grip.solids.count; ++i) {
        const auto& shape = grip.solids.shapes[i];
        if (!Local(shape.a) || !Local(shape.b) || !Local(ShapeExtent(shape)))
            return SweepFault::OutOfRange;
    }
    out = grip;
    return SweepFault::None;
}

bool WithinReach(const GripBinding& grip, const SweepPose& carrier, Vec3i offset, Vec3i target) {
    const auto in_world = [](std::int64_t v) {
        return v >= -kSweepWorldRangeMm && v <= kSweepWorldRangeMm;
    };
    if (!std::all_of(carrier.position_mm.begin(), carrier.position_mm.end(), in_world) ||
        !in_world(target.x) || !in_world(target.y) || !in_world(target.z) || !Local(offset))
        return false;
    const auto& p = carrier.position_mm;
    const auto delta = target - Vec3i{p[0], p[1], p[2]};
    if (!Local(delta))
        return false;
    const auto local = UnrotateYaw(RotationOf(carrier.yaw), delta) - offset;
    const auto reachable = [&](const GripPoint& hand) {
        const auto d = local + (hand.contact_mm - grip.primary.contact_mm) - hand.shoulder_mm;
        return Dot(d, d) <= static_cast<std::int64_t>(hand.reach_mm) * hand.reach_mm;
    };
    return reachable(grip.primary) && (!grip.support || reachable(*grip.support));
}

bool SolveGripPose(const GripBinding& grip,
                   Vec3i offset,
                   const RigGeometry& rig,
                   const animation::BodyRoleMap& roles,
                   const animation::Skeleton& skeleton,
                   animation::Pose& pose,
                   std::vector<animation::BodyChainResult>& results) {
    std::vector<animation::BodyChainGoal> goals;
    const auto add = [&](const GripPoint& point) {
        if (point.chain >= rig.chains.size() || !Local(point.contact_mm) || !Local(offset))
            return false;
        const auto& chain = rig.chains[point.chain];
        auto& goal = goals.emplace_back();
        for (const auto role : chain.roles) {
            if (role >= roles.roleJoint.size())
                return false;
            goal.joints.push_back(roles.roleJoint[role]);
        }
        const auto target = point.contact_mm + offset;
        goal.goal = {static_cast<float>(target.x) * .001f,
                     static_cast<float>(target.y) * .001f,
                     static_cast<float>(target.z) * .001f};
        goal.pole = {static_cast<float>(chain.pole.x) * 1e-6f,
                     static_cast<float>(chain.pole.y) * 1e-6f,
                     static_cast<float>(chain.pole.z) * 1e-6f};
        return true;
    };
    return add(grip.primary) && (!grip.support || add(*grip.support)) &&
           animation::ApplyBodyConstraints(skeleton, goals, pose, &results);
}

void RecordGrabRelease(HandState& hands, std::span<const BodyEdge> released) {
    if (!hands.object.valid() || hands.pending_drop)
        return;
    for (const auto& up : released) {
        if (up.verb_namespace == verbs::kHandling && up.verb == verbs::kGrab &&
            up.sequence > hands.grab) {
            hands.pending_drop = up.sequence;
            hands.charge = hands.ticks = 0;
            return;
        }
    }
}

void HandState::AdvanceCharge() {
    if (charge && ticks < kMaxChargeTicks)
        ++ticks;
}

FeatureDesc BodyHands::describe() const {
    return {"hands",
            module_,
            kFeatureApiMajor,
            kFeatureApiMinor,
            kHandsSchema,
            kHandsBytes,
            FeatureResidency::Authority,
            3,
            kWriteConstraint};
}
FeatureStatus BodyHands::validate(const ResolvedFeature& f, const RigGeometry& rig) const {
    return Supported(f) && (rig.capabilities & kCapItemUse) ? FeatureStatus::Ok
                                                            : FeatureStatus::Refused;
}
FeatureStatus BodyHands::initialize(const SpawnView&, StateBuffer& out) const {
    return Store({}, out);
}
FeatureStatus
BodyHands::propose(const TickView&, const StateView& view, QueryGate&, FeatureProposal&) const {
    HandState hands;
    if (!Decode(view, hands))
        return FeatureStatus::Fault;
    return hands.charge ? FeatureStatus::Ok : FeatureStatus::Refused;
}
FeatureStatus BodyHands::settle(const ResultView& result,
                                const StateView& view,
                                StateBuffer& out,
                                EventBuffer&) const {
    HandState hands;
    if (!Decode(view, hands))
        return FeatureStatus::Fault;
    if (result.accepted)
        hands.AdvanceCharge();
    return Store(hands, out);
}
FeatureStatus BodyHands::encode(const StateView& view, StateBuffer& out) const {
    HandState hands;
    return Decode(view, hands) ? Store(hands, out) : FeatureStatus::Fault;
}
FeatureStatus
BodyHands::restore(const StateView& view, StateBuffer& out, std::uint16_t& consumed) const {
    const auto status = encode(view, out);
    if (status == FeatureStatus::Ok)
        consumed = out.size;
    return status;
}

const ResolvedFeature* BodyHands::Select(const BodyProfile& profile) {
    const auto* f = profile.find("hands");
    return f && Supported(*f) && (profile.capabilities & kCapItemUse) ? f : nullptr;
}

bool BodyHands::Read(const BodyProfile& profile, const BodyState& state, HandState& out) {
    const auto* f = Select(profile);
    if (!f)
        return false;
    for (const auto& slice : state.modules) {
        if (slice.module_id == f->module)
            return slice.version == kHandsSchema && slice.bytes.size() == kHandsBytes &&
                   Decode({slice.bytes.data(), kHandsBytes}, out);
    }
    if (state.tick)
        return false;
    out = {};
    return true;
}

bool BodyHands::Write(const BodyProfile& profile, const HandState& hands, BodyState& state) {
    const auto* f = Select(profile);
    if (!f)
        return false;
    ModuleSlice slice{f->module, kHandsSchema, std::vector<std::uint8_t>(kHandsBytes)};
    StateBuffer buffer{slice.bytes.data(), kHandsBytes, 0};
    if (Store(hands, buffer) != FeatureStatus::Ok)
        return false;
    auto& modules = state.modules;
    const auto it =
        std::lower_bound(modules.begin(), modules.end(), f->module, [](const auto& entry, auto id) {
            return entry.module_id < id;
        });
    if (it != modules.end() && it->module_id == f->module)
        *it = std::move(slice);
    else if (modules.size() < profile.limits.modules)
        modules.insert(it, std::move(slice));
    else
        return false;
    return true;
}
} // namespace luminumbra::body
