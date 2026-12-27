#include "game/LiveCombat.h"

#include "ai/CreatureAttackParams.h"
#include "body/BodyContinuation.h"
#include "body/FallRecovery.h"

#include <algorithm>
#include <cstdlib>
#include <string_view>
#include <type_traits>
#include <utility>

namespace luminumbra::game {
using namespace body;
namespace {
// Every ground item weighs and swings the same until the catalogue describes them.
constexpr std::uint32_t kItemMassG = 1000;
constexpr std::uint64_t kItemMoment = 1'000'000;
constexpr std::uint32_t kArmMassG = 1000;
constexpr std::uint32_t kBodyMassG = 80000;
constexpr std::int32_t kSwingArc = 120 * 256;
constexpr ThrowProfile kThrow{10000, kItemMassG};
// From the shoulder to the item. A standing person bends down to the ground.
constexpr std::int64_t kPickUpReachMm = 2200;
// An item rests in the ground surface. The hand lifts it out before it moves.
constexpr std::int64_t kPickUpLiftMm = 200;
constexpr std::int64_t kSwingRangeMm = 1600;
// A swing makes at most six passes of one shape over its volumes.
constexpr std::size_t kSwingVolumes = kHeldPairBudget / 6;
constexpr std::size_t kLiftVolumes = kHeldPairBudget / 2;

struct Extent {
    std::array<std::int64_t, 3> min{};
    std::array<std::int64_t, 3> max{};
};

// A box around the whole motion of one volume. Turned volumes use a sphere.
Extent ExtentOf(const SweepCandidate& c) {
    Extent out;
    const auto one = [](const Vec3i& v) {
        return std::abs(v.x) + std::abs(v.y) + std::abs(v.z);
    };
    const std::array<std::int64_t, 3> p{c.p.x, c.p.y, c.p.z};
    const std::array<std::int64_t, 3> q{c.q.x, c.q.y, c.q.z};
    const auto round = std::max(one(c.p), one(c.q)) + one(c.half_mm) + c.radius;
    for (std::size_t i = 0; i < 3; ++i) {
        const bool triangle = c.kind == CandidateKind::Triangle;
        const auto low = triangle ? std::min({std::int64_t{0}, p[i], q[i]}) : -round;
        const auto high = triangle ? std::max({std::int64_t{0}, p[i], q[i]}) : round;
        const std::int64_t d = c.delta_mm[i];
        out.min[i] = c.origin_mm[i] + low + std::min<std::int64_t>(0, d);
        out.max[i] = c.origin_mm[i] + high + std::max<std::int64_t>(0, d);
    }
    return out;
}

// How far a point is from the box around a volume: the largest gap on one axis, then the square
// of the distance. On level ground the first is the same for many faces, the second is not.
std::pair<std::int64_t, std::int64_t> GapTo(const SweepCandidate& c,
                                            const std::array<std::int64_t, 3>& at) {
    const auto extent = ExtentOf(c);
    std::int64_t widest = 0, square = 0;
    for (std::size_t i = 0; i < 3; ++i) {
        const auto gap = std::max({std::int64_t{0}, extent.min[i] - at[i], at[i] - extent.max[i]});
        widest = std::max(widest, gap);
        // A gap out of reach is never compared, so its square need not fit.
        square += gap <= kSweepLocalRangeMm ? gap * gap : 0;
    }
    return {widest, square};
}

bool Solid(const SweepCandidate& c) {
    return c.kind != CandidateKind::Triangle || Cross(c.p, c.q) != Vec3i{};
}

// Keeps the nearest volumes when a dense scene holds more than one query may read.
CandidateSet Near(const CandidateSet& scene,
                  const std::array<std::int64_t, 3>& at,
                  std::int64_t range,
                  std::size_t limit) {
    std::vector<std::pair<std::int64_t, const SweepCandidate*>> found;
    for (const auto& c : scene.view())
        if (const auto [widest, square] = GapTo(c, at); widest <= range)
            found.emplace_back(square, &c);
    std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) {
        return a.first != b.first ? a.first < b.first
                                  : CompareTargets(a.second->target, b.second->target) < 0;
    });
    if (found.size() > limit)
        found.resize(limit);
    CandidateSet out;
    out.fault = scene.fault;
    for (const auto& [gap, c] : found)
        out.items[out.count++] = *c;
    FinalizeCandidates(out);
    return out;
}

int SocketIndex(const RigGeometry& rig, std::string_view id) {
    for (std::size_t i = 0; i < rig.sockets.size(); ++i)
        if (rig.sockets[i].id == id)
            return static_cast<int>(i);
    return -1;
}

bool Carries(const SweepShapeSet& shapes, const GripBinding& grip) {
    return shapes.count > grip.solids.count &&
           shapes.shapes[shapes.count - 1].role == grip.solids.shapes[grip.solids.count - 1].role;
}

void Detach(SweepShapeSet& shapes, const GripBinding& grip) {
    for (std::size_t i = 0; i < grip.solids.count; ++i)
        shapes.shapes[--shapes.count] = {};
}

bool Attach(SweepShapeSet& shapes, const GripBinding& grip, Vec3i offset) {
    offset = GripOffset(grip, offset);
    if (shapes.count + grip.solids.count > kSweepShapeBudget)
        return false;
    for (std::size_t i = 0; i < grip.solids.count; ++i) {
        auto shape = grip.solids.shapes[i];
        shape.a = shape.a + offset;
        shape.b = shape.b + offset;
        shape.index = static_cast<std::uint8_t>(shapes.count);
        shapes.shapes[shapes.count++] = shape;
    }
    return true;
}
} // namespace

std::optional<CombatKit> CompileCombatKit(const RigGeometry& rig) {
    const int carry = SocketIndex(rig, "grip");
    const int swing = SocketIndex(rig, "swing");
    const int guard = SocketIndex(rig, "guard");
    if (carry < 0 || swing < 0 || guard < 0 || rig.hurtShapes.empty() ||
        rig.hurtShapes.size() > kMaxRigHurtShapes)
        return std::nullopt;
    CombatKit kit;
    kit.spec = {static_cast<std::uint16_t>(carry), std::nullopt, kItemMassG, kItemMoment};
    const auto compile = [&](int socket, GripBinding& out) {
        WorkCounter work;
        auto spec = kit.spec;
        spec.primary = static_cast<std::uint16_t>(socket);
        return CompileGrip(rig, spec, out, work) == SweepFault::None;
    };
    if (!compile(carry, kit.carry) || !compile(swing, kit.swing) || !compile(guard, kit.guard))
        return std::nullopt;
    RigGeometry frames;
    frames.roles = rig.roles;
    frames.stances.resize(1);
    for (const auto& authored : rig.hurtShapes) {
        frames.stances[0].shapes = {authored};
        SweepShapeSet one;
        if (authored.sensor || CompileShapeSet(frames, 0, one) != SweepFault::None)
            return std::nullopt;
        one.shapes[0].index = static_cast<std::uint8_t>(kit.hurts.size());
        kit.hurts.push_back({one.shapes[0], authored.region});
    }
    return kit;
}

BodyKey GroundItemKey(std::uint64_t object) {
    return {BodyKind::Other, object, 1};
}

CarryObject HeldItem(const CombatKit& kit,
                     const Luminumbra::world::GroundObject& object,
                     const BodyKey& owner) {
    CarryObject item;
    item.key = GroundItemKey(object.id);
    item.type = object.type;
    item.grip = kit.spec;
    item.parent = owner;
    item.pose.position_mm = {object.x_mm, object.y_mm, object.z_mm};
    return item;
}

class LiveCombat::Fighter {
public:
    Fighter(const BodyProfile& own_profile,
            const CombatKit& own_kit,
            BodyEntry& own_entry,
            GroundActions& own_actions)
        : profile(&own_profile)
        , kit(&own_kit)
        , entry(&own_entry)
        , actions(&own_actions)
        , key(own_entry.ledger.state().key) {}

    const BodyProfile* profile = nullptr;
    const CombatKit* kit = nullptr;
    BodyEntry* entry = nullptr;
    GroundActions* actions = nullptr;
    BodyKey key;
    HandState hands;
    HandState before_transfer;
    MeleeClock clock;
    MeleeState initial_melee;
    SweepShapeSet travel_shapes;
    Reaction reacting = Reaction::None;
    CustodyReason reason = CustodyReason::None;
    Vec3i before{}; // posture offset at the start of the tick
    Vec3i after{};
    SweepPose swing; // the swinging hand at the start of the tick
    ContactBody* body = nullptr;
    std::uint32_t mass_g = kBodyMassG;
    std::uint32_t release = 0;
    bool acquired = false;
    bool glancing = false;
    bool decided = false;
    bool attached = false;

    // Reserve the block immediately, even while equal-time swing interruptions wait.
    void GuardCost(const BodyImpact& impact) {
        auto& cost = body->cost;
        cost = static_cast<std::uint16_t>(std::min<int>(UINT16_MAX, cost + impact.guard_cost));
        if (impact.defense == Defense::Broken)
            clock.state.broken = 1;
    }
    [[nodiscard]] bool holding() const {
        return hands.object.valid();
    }
    [[nodiscard]] bool down() const {
        return actions->biped.input.load.condition.inactive();
    }
    [[nodiscard]] std::uint32_t strike_mass() const {
        return kArmMassG + (holding() ? kItemMassG / 2 : 0);
    }
    [[nodiscard]] const BipedStances& stances() const {
        return actions->biped.stances;
    }
    // The ground modules read the load and the carried volumes from here.
    void Load() {
        auto& input = actions->biped.input;
        input.load.supported_g = holding() ? kItemMassG : 0;
        input.posture.carried = {};
        if (holding())
            input.posture.carried = {kit->carry.solids.shapes.data(), kit->carry.solids.count};
    }
    LegalityVerdict Refuse(CustodyReason why) {
        reason = why;
        return LegalityVerdict::Refuse(static_cast<std::uint8_t>(why));
    }
};

LiveCombat::LiveCombat() = default;
LiveCombat::~LiveCombat() = default;

void LiveCombat::Begin(const CombatWorld& world) {
    m_world = world;
    m_byKey.clear();
    m_fighters.clear();
    m_report = {};
}

void LiveCombat::End() {
    m_byKey.clear();
    m_fighters.clear();
    m_world = {};
}

LiveCombat::Fighter* LiveCombat::Find(const BodyKey& key) {
    const auto less = [](const auto& a, const auto& b) {
        return CompareKeys(a, b) < 0;
    };
    if (m_byKey.size() != m_fighters.size()) {
        m_byKey.clear();
        for (const auto& fighter : m_fighters) {
            m_byKey.push_back(fighter.get());
        }
        std::ranges::sort(m_byKey, less, &Fighter::key);
    }
    const auto found = std::ranges::lower_bound(m_byKey, key, less, &Fighter::key);
    return found != m_byKey.end() && (*found)->key == key ? *found : nullptr;
}

LiveCombat::Fighter* LiveCombat::Join(const BodyProfile& profile,
                                      const CombatKit& kit,
                                      BodyEntry& entry,
                                      GroundActions& actions) {
    const auto& state = entry.ledger.state();
    if (entry.shapes.count > entry.shapes.shapes.size() || !profile.find("hands") ||
        !profile.find("melee"))
        return nullptr;
    auto fighter = std::make_unique<Fighter>(profile, kit, entry, actions);
    if (!BodyHands::Read(profile, state, fighter->hands) ||
        !fighter->clock.Begin(
            profile, state, m_effects.Rules(), actions.biped.input.load, &fighter->initial_melee))
        return nullptr;
    // A late Up already owns this grip when the next command reaches legality.
    RecordGrabRelease(fighter->hands, state.ledger.releases);
    if (profile.physical.mass_g > 0)
        fighter->mass_g = static_cast<std::uint32_t>(profile.physical.mass_g);
    // A body that is down or suspended drops any swing, guard or charged throw.
    if (fighter->down()) {
        fighter->clock.state.Stop();
        fighter->clock.state.guard = fighter->clock.state.guard_age = 0;
        fighter->hands.charge = fighter->hands.pending_drop = 0;
        fighter->hands.ticks = 0;
    }
    fighter->reacting = fighter->clock.state.reaction;
    // A joined or forecast body has the host's hands on its own older shapes.
    const bool attached = Carries(entry.shapes, kit.carry);
    if (attached && !fighter->holding())
        Detach(entry.shapes, kit.carry);
    fighter->before = TorsoOffset(actions.biped.stances,
                                  entry.shapes,
                                  attached && fighter->holding() ? kit.carry.solids.count : 0);
    if (!attached && fighter->holding() && !Attach(entry.shapes, kit.carry, fighter->before))
        return nullptr;
    fighter->after = fighter->before;
    fighter->swing = GripPose(kit.swing, GripOffset(kit.swing, fighter->before), state);
    fighter->Load();
    m_fighters.push_back(std::move(fighter));
    return m_fighters.back().get();
}

void LiveCombat::Leave(const Fighter& fighter) {
    m_byKey.clear();
    std::erase_if(m_fighters, [&](const auto& one) { return one.get() == &fighter; });
}

bool LiveCombat::Acquire(Fighter& a, const CombatTake& take) {
    // A waiting drop moves between two owners of the same reserved place.
    if (!take.waiting) {
        if (m_world.take_limit == 0)
            return false;
        --m_world.take_limit;
    }
    a.hands.object = GroundItemKey(take.object);
    a.hands.grab = take.sequence;
    a.acquired = true;
    m_report.taken.push_back(take);
    return true;
}

bool LiveCombat::KnownItem(const BodyKey& target) const {
    if (target.kind != BodyKind::Other)
        return false;
    return (m_world.ground && m_world.ground(target.id)) ||
           (m_world.waiting &&
            std::ranges::any_of(*m_world.waiting,
                                [&](const auto& drop) { return drop.id == target.id; })) ||
           std::ranges::find(m_world.held_props, target.id) != m_world.held_props.end() ||
           std::ranges::any_of(
               m_fighters, [&](const auto& fighter) { return fighter->hands.object == target; }) ||
           std::ranges::any_of(m_report.custody.transfers, [&](const auto& transfer) {
               return transfer.object == target && !transfer.thrown;
           });
}

LegalityVerdict LiveCombat::Claim(Fighter& a, const BodyEdge& edge) {
    if (!edge.target || edge.target->kind != BodyKind::Other || !m_world.ground)
        return a.Refuse(CustodyReason::Unknown);
    if (a.holding()) {
        return a.Refuse(CustodyReason::HandsBusy);
    }
    const auto id = edge.target->id;
    if (std::ranges::any_of(m_report.taken, [&](const auto& take) { return take.object == id; }))
        return a.Refuse(CustodyReason::Claimed);
    auto object = m_world.ground(id);
    const bool waiting = !object;
    if (waiting && m_world.waiting) {
        const auto& drops = *m_world.waiting;
        const auto drop = std::ranges::find(drops, id, &Luminumbra::world::GroundObject::id);
        if (drop != drops.end())
            object = *drop;
    }
    if (!object)
        return a.Refuse(CustodyReason::Unknown);
    const auto& state = a.entry->ledger.state();
    const auto& at = state.position_mm;
    const Vec3i item{object->x_mm - at[0], object->y_mm - at[1], object->z_mm - at[2]};
    const std::int64_t range = 2 * kPickUpReachMm;
    if (std::abs(item.x) > range || std::abs(item.y) > range || std::abs(item.z) > range)
        return a.Refuse(CustodyReason::OutOfReach);
    const auto shoulder =
        RotateYaw(RotationOf(state.yaw), a.kit->carry.primary.shoulder_mm + a.before);
    if (Length(item - shoulder) > kPickUpReachMm)
        return a.Refuse(CustodyReason::OutOfReach);
    if (!CanCarry(*a.profile, a.actions->biped.input.load, kItemMassG))
        return a.Refuse(CustodyReason::Overload);
    const SweepPose from{{object->x_mm, object->y_mm + kPickUpLiftMm, object->z_mm}, state.yaw};
    HeldPath path;
    path.pose = GripPose(a.kit->carry, GripOffset(a.kit->carry, a.before), state);
    HeldWork held;
    WorkBudget budget;
    const auto scene = Near(a.actions->frozen, path.pose.position_mm, kPickUpReachMm, kLiftVolumes);
    if (LiftToGrip(a.kit->carry, from, scene, budget, held, path) != SweepFault::None ||
        !path.clear())
        return a.Refuse(CustodyReason::Blocked);
    if (!Acquire(a, {a.key, id, edge.sequence, waiting}))
        return a.Refuse(CustodyReason::HandsBusy);
    return LegalityVerdict::Start();
}

void LiveCombat::Receive(Fighter& a) {
    if (a.down() || a.holding() || a.clock.state.phase != MeleePhase::Ready || !m_world.ground) {
        return;
    }
    const auto gift = std::ranges::find(m_world.gifts, a.key, &CombatGift::owner);
    if (gift == m_world.gifts.end() ||
        std::ranges::find(m_report.taken, gift->object, &CombatTake::object) !=
            m_report.taken.end() ||
        !m_world.ground(gift->object) ||
        !CanCarry(*a.profile, a.actions->biped.input.load, kItemMassG))
        return;
    // No key was pressed for it, so it counts as the oldest press there is.
    static_cast<void>(Acquire(a, {a.key, gift->object, kHeldBeforeFirstPress, false, true}));
}

LegalityVerdict LiveCombat::Handle(Fighter& a, const BodyEdge& edge) {
    if (!a.profile->verbs.Supports(edge))
        return a.Refuse(CustodyReason::InvalidAction);
    auto& hands = a.hands;
    if (edge.verb_namespace == verbs::kHandling) {
        // The prop comes first: it fills both arms.
        if (std::ranges::find(m_world.carriers, a.key.id) != m_world.carriers.end()) {
            if (std::ranges::find(m_report.prop_releases, a.key, &CombatPropRelease::owner) !=
                m_report.prop_releases.end())
                return a.Refuse(CustodyReason::HandsBusy);
            m_report.prop_releases.push_back({a.key, edge.verb == verbs::kThrow});
            return LegalityVerdict::Start();
        }
        if (edge.verb == verbs::kGrab)
            return Claim(a, edge);
        if (!a.holding() || (edge.target && *edge.target != hands.object))
            return a.Refuse(CustodyReason::NotHeld);
        if (hands.charge || hands.pending_drop)
            return a.Refuse(CustodyReason::HandsBusy);
        hands.charge = edge.sequence;
        return LegalityVerdict::Start();
    }
    if (!a.holding() || edge.target || edge.seat || edge.sector || !edge.addressed)
        return a.Refuse(CustodyReason::InvalidAction);
    const auto verb = static_cast<HandVerb>(edge.verb);
    if (verb == HandVerb::Drop && *edge.addressed == hands.grab && !hands.pending_drop) {
        hands.pending_drop = edge.sequence;
        hands.charge = hands.ticks = 0;
    } else if (*edge.addressed == hands.charge && verb == HandVerb::CancelCharge) {
        hands.charge = hands.ticks = 0;
    } else if (*edge.addressed == hands.charge && verb == HandVerb::Release) {
        a.release = edge.sequence;
    } else {
        return a.Refuse(CustodyReason::InvalidAction);
    }
    return LegalityVerdict::Start();
}

LegalityVerdict LiveCombat::Legal(Fighter& a, const LegalityQuery& query) {
    if (a.down())
        return a.Refuse(CustodyReason::InvalidAction);
    const auto& edge = query.queued.edge;
    const auto& melee = a.clock.state;
    const bool strike = a.clock.Owns(edge);
    if (strike) {
        if (!a.profile->verbs.Supports(edge) || a.hands.charge || a.hands.pending_drop)
            return LegalityVerdict::Refuse(static_cast<std::uint8_t>(MeleeRefusal::Equipment));
        return a.clock.Legal(query);
    }
    if (melee.phase != MeleePhase::Ready || melee.remaining ||
        std::ranges::any_of(query.started_this_tick,
                            [&](const auto& started) { return a.clock.Owns(started.edge); }))
        return LegalityVerdict::Wait();
    const auto* feature = BodyHands::Select(*a.profile);
    const bool handling = edge.verb_namespace == verbs::kHandling &&
                          (edge.verb == verbs::kGrab || edge.verb == verbs::kThrow);
    if (handling ||
        (feature && edge.verb_namespace == verbs::kModule && edge.module == feature->module))
        return Handle(a, edge);
    return a.actions->Legal(query);
}

SweepFault
LiveCombat::Decide(Fighter& a, const DecideInput& in, BodyState& state, Decision& decision) {
    a.decided = true;
    if (!in.drop_attachments) {
        Receive(a);
        if (a.acquired) {
            a.travel_shapes = a.entry->shapes;
            if (!Attach(a.travel_shapes, a.kit->carry, a.before))
                return SweepFault::ShapeBudget;
        }
        if (a.holding() && !a.down()) {
            if (!a.release)
                RecordGrabRelease(a.hands, in.resolved.released);
            a.hands.AdvanceCharge();
            a.hands.obstruction = 0;
        }
    }
    a.Load();
    ResolvedTick idle;
    idle.tick = in.resolved.tick;
    if (!a.clock.Decide(a.down() ? idle : in.resolved))
        return SweepFault::BadShape;
    if (a.clock.state.phase == MeleePhase::Release)
        a.actions->biped.input.turn_cap = std::min(a.actions->biped.input.turn_cap, kReleaseTurn);
    if (const auto fault = a.actions->Decide(in, state, decision); fault != SweepFault::None)
        return fault;
    if (a.acquired && !decision.travel_shapes)
        decision.travel_shapes = &a.travel_shapes;
    decision.stamina_cost = static_cast<std::uint16_t>(
        std::min<int>(UINT16_MAX, decision.stamina_cost + a.clock.debit()));
    if (a.reacting >= Reaction::Stagger)
        ConstrainRecovery(in.previous, decision);
    if (decision.mass_g)
        a.mass_g = decision.mass_g;
    return SweepFault::None;
}

SweepFault LiveCombat::Posture(Fighter& a,
                               const DecideInput& in,
                               BodyState& state,
                               SweepShapeSet& shapes,
                               const CandidateSet& candidates,
                               WorkBudget& budget) {
    const auto settle = [&](SweepFault fault) {
        if (fault == SweepFault::None)
            a.after = TorsoOffset(a.stances(), shapes, a.holding() ? a.kit->carry.solids.count : 0);
        return fault;
    };
    if (a.reacting != Reaction::Knockdown)
        return settle(a.actions->Posture(in, state, shapes, candidates, budget));
    if (!a.actions->Interrupt(state))
        return SweepFault::BadShape;
    const auto preset = MotionPreset(*a.profile);
    BipedMemory memory;
    if (!preset || !ReadBiped(*a.profile, state, memory))
        return SweepFault::BadShape;
    const auto& durations = Tuning(*preset).stance_ticks;
    auto& modules = a.actions->biped;
    BodyPosture prone;
    prone.phase = prone.goal = 2;
    state.posture = 2;
    if (const auto fault = AdvancePosture(a.stances(),
                                          {1, 1},
                                          {},
                                          {Stance::Prone, false, modules.input.posture.carried},
                                          prone,
                                          state,
                                          shapes,
                                          candidates,
                                          budget);
        fault != SweepFault::None)
        return fault;
    if (a.clock.state.reaction == Reaction::None) {
        bool clear = false;
        if (const auto fault = RecoverStanding(modules, state, shapes, candidates, budget, clear);
            fault != SweepFault::None)
            return fault;
        if (!clear)
            a.clock.state.React(Reaction::Knockdown, 1, false, false);
    }
    memory.pose = {};
    memory.pose.goal = state.posture;
    memory.pose.phase = state.posture ? static_cast<std::uint8_t>(durations[0] + durations[1]) : 0;
    return settle(WriteBiped(*a.profile, memory, state) ? SweepFault::None : SweepFault::BadShape);
}

// Puts the item down or lets it fly. Blocked hands keep it.
void LiveCombat::Release(Fighter& a, const BodyState& state, SweepShapeSet& shapes) {
    const bool thrown = a.release != 0;
    HeldPath path;
    path.pose = GripPose(a.kit->carry, GripOffset(a.kit->carry, a.after), state);
    path.velocity_mm_s = state.velocity_mm_s;
    const auto socket = path.pose;
    const auto scene =
        Near(a.actions->frozen, socket.position_mm, kPickUpReachMm, kHeldPairBudget / 8);
    HeldWork held;
    WorkBudget budget;
    const auto fault =
        thrown ? ReleaseHeld(
                     a.kit->carry, kThrow, kItemMassG, a.hands.ticks, scene, budget, held, path)
               : PlaceHeld(a.kit->carry, scene, budget, held, path);
    if (fault != SweepFault::None || !path.clear()) {
        a.reason = CustodyReason::Blocked;
        a.hands.obstruction = path.clear() ? UINT16_MAX : path.obstruction;
        // The key is already up, so nothing else would end this charge.
        if (thrown)
            a.hands.charge = a.hands.ticks = 0;
        return;
    }
    m_report.custody.transfers.push_back({state.tick,
                                          a.key,
                                          a.hands.object,
                                          thrown ? a.release : a.hands.pending_drop,
                                          socket,
                                          path.pose,
                                          path.velocity_mm_s,
                                          thrown});
    if (Carries(shapes, a.kit->carry))
        Detach(shapes, a.kit->carry);
    a.hands = {};
}

void LiveCombat::Spend(Fighter& a, SweepShapeSet& shapes) {
    if (std::ranges::none_of(m_world.spenders, [&](const CombatSpend& spend) {
            return spend.owner == a.key && spend.object == a.hands.object;
        }))
        return;
    m_report.spent.push_back({a.key, a.hands.object, std::nullopt});
    if (Carries(shapes, a.kit->carry))
        Detach(shapes, a.kit->carry);
    a.hands = {};
}

SweepFault LiveCombat::Attachments(Fighter& a, BodyState& state, SweepShapeSet& shapes) {
    a.before_transfer = a.hands;
    a.attached = true;
    if (a.holding())
        Spend(a, shapes);
    if (a.holding() && (a.release || a.hands.pending_drop))
        Release(a, state, shapes);
    if (a.holding()) {
        if (!Carries(shapes, a.kit->carry) && !Attach(shapes, a.kit->carry, a.after))
            return SweepFault::ShapeBudget;
        m_report.carried.push_back(
            {a.key,
             a.hands.object,
             GripPose(a.kit->carry, GripOffset(a.kit->carry, a.after), state),
             state.velocity_mm_s});
    }
    CustodyTrace trace;
    trace.owner = a.key;
    trace.mass_g = a.mass_g;
    trace.reason = a.reason;
    m_report.custody.traces.push_back(trace);
    return BodyHands::Write(*a.profile, a.hands, state) ? SweepFault::None : SweepFault::BadShape;
}

bool LiveCombat::KeepHeld(BodyState& state, SweepShapeSet& shapes, CombatReport& out) {
    const auto* fighter = Find(state.key);
    if (!fighter || !fighter->before_transfer.object.valid() || fighter->holding()) {
        return false;
    }
    // A refused request ends here. A later drop still addresses the original grab.
    HandState kept;
    kept.object = fighter->before_transfer.object;
    kept.grab = fighter->before_transfer.grab;
    if (!BodyHands::Write(*fighter->profile, kept, state) ||
        !Attach(shapes, fighter->kit->carry, fighter->after)) {
        return false;
    }
    out.carried.push_back(
        {state.key,
         kept.object,
         GripPose(fighter->kit->carry, GripOffset(fighter->kit->carry, fighter->after), state),
         state.velocity_mm_s});
    return true;
}

namespace {
// One volume of a body over the whole tick, from its first to its last pose.
RoleVolume
Moving(const BodyState& a, const BodyState& b, Vec3i before, Vec3i after, const SweepShape& shape) {
    RoleVolume out;
    auto& c = out.shape;
    c.kind = c.target.kind = CandidateKind::BodyShape;
    c.priority = Obstruction::Body;
    c.target.body = a.key;
    c.target.role = shape.role;
    c.target.shape = shape.index;
    c.yaw = a.yaw;
    c.delta_yaw =
        (b.yaw - a.yaw + kYawUnitsPerTurn * 3 / 2) % kYawUnitsPerTurn - kYawUnitsPerTurn / 2;
    c.p = shape.a;
    c.q = shape.b;
    c.radius = shape.radius;
    c.half_mm = shape.half_mm;
    c.orientation = shape.orientation;
    const auto p = RotateYaw(RotationOf(a.yaw), before);
    const auto q = RotateYaw(RotationOf(b.yaw), after);
    c.origin_mm = {a.position_mm[0] + p.x, a.position_mm[1] + p.y, a.position_mm[2] + p.z};
    const std::array<std::int64_t, 3> end{
        b.position_mm[0] + q.x, b.position_mm[1] + q.y, b.position_mm[2] + q.z};
    for (std::size_t i = 0; i < 3; ++i)
        c.delta_mm[i] = static_cast<std::int32_t>(
            std::clamp<std::int64_t>(end[i] - c.origin_mm[i], INT32_MIN, INT32_MAX));
    return out;
}

RoleVolume Standing(const CombatTarget& target) {
    RoleVolume out;
    out.layer = ContactLayer::Hurt;
    auto& c = out.shape;
    c.kind = c.target.kind = CandidateKind::BodyShape;
    c.priority = Obstruction::Body;
    c.target.body = {BodyKind::Creature, target.id, 1};
    c.origin_mm = target.feet_mm;
    c.radius = std::max<std::int64_t>(target.radius_mm, 1);
    c.p.y = c.radius;
    c.q.y = std::max<std::int64_t>(c.p.y, target.height_mm - c.radius);
    return out;
}

RoleVolume Standing(const CombatProp& prop) {
    RoleVolume out;
    out.layer = ContactLayer::Hurt;
    auto& c = out.shape;
    c.kind = c.target.kind = CandidateKind::Box;
    c.priority = Obstruction::Body;
    c.target.body = {BodyKind::Other, prop.id, 1};
    c.origin_mm = prop.center_mm;
    c.half_mm = prop.half_mm;
    c.yaw = prop.yaw;
    return out;
}

// A swing goes level at the height of the hand. The arm reaches down to what stands lower on
// the same ground, so its volume counts up to that height.
RoleVolume Reached(RoleVolume low, std::int64_t feet_mm, std::int64_t hand_mm) {
    auto& c = low.shape;
    const bool box = c.kind == CandidateKind::Box;
    const auto top = c.origin_mm[1] + (box ? c.half_mm.y : c.q.y + c.radius);
    if (top >= hand_mm || top <= feet_mm)
        return low;
    if (box) {
        const auto bottom = c.origin_mm[1] - c.half_mm.y;
        c.half_mm.y = (hand_mm - bottom + 1) / 2;
        c.origin_mm[1] = bottom + c.half_mm.y;
    } else {
        c.q.y = hand_mm - c.origin_mm[1];
    }
    return low;
}

// A heavy prop stops bodies with a solid of its own. A strike meets the prop itself.
bool BelongsToProp(const SweepCandidate& c) {
    const auto& id = c.target.geometry;
    return id.kind == GeometryKind::SolidFace && id.primary == kPropProvider;
}
} // namespace

void LiveCombat::Trace(Fighter& a, std::vector<RoleContact>& all) const {
    const auto& melee = a.clock.state;
    if (melee.phase != MeleePhase::Release || !a.body)
        return;
    ReleasePath path;
    path.owner = a.key;
    path.labels.fill(ItemRegion::Blunt);
    const auto end = GripPose(a.kit->swing, GripOffset(a.kit->swing, a.after), a.body->end);
    const auto arc = kSwingArc * (melee.sector % 2 ? 1 : -1);
    if (BuildReleasePath(a.clock, a.kit->swing, a.swing, end, arc, path) != SweepFault::None) {
        a.clock.state.Stop();
        return;
    }
    std::vector<std::pair<std::int64_t, RoleVolume>> close;
    const auto add = [&](const RoleVolume& volume) {
        if (const auto [gap, square] = GapTo(volume.shape, end.position_mm); gap <= kSwingRangeMm)
            close.emplace_back(square, volume);
    };
    for (const auto& obstacle : a.actions->frozen.view())
        if (Solid(obstacle) && !BelongsToProp(obstacle))
            add({obstacle});
    for (const auto& other : m_fighters) {
        if (other.get() == &a || !other->body ||
            std::ranges::find(m_world.sheltered, other->key) != m_world.sheltered.end())
            continue;
        const auto& from = other->body->begin;
        const auto& to = other->body->end;
        for (const auto& hurt : other->kit->hurts) {
            auto volume = Moving(from, to, other->before, other->after, hurt.shape);
            volume.layer = ContactLayer::Hurt;
            volume.region = hurt.region;
            add(volume);
        }
        if (!other->clock.state.guard)
            continue;
        const auto& guard = other->kit->guard.solids;
        const auto guard_before = GripOffset(other->kit->guard, other->before);
        const auto guard_after = GripOffset(other->kit->guard, other->after);
        for (std::size_t i = 0; i < guard.count; ++i) {
            auto volume = Moving(from, to, guard_before, guard_after, guard.shapes[i]);
            volume.layer = ContactLayer::Guard;
            add(volume);
        }
    }
    const auto feet = a.body->end.position_mm[1];
    const auto hand = end.position_mm[1];
    for (const auto& creature : m_world.creatures)
        add(Reached(Standing(creature), feet, hand));
    for (const auto& prop : m_world.props)
        add(Reached(Standing(prop), feet, hand));
    std::sort(close.begin(), close.end(), [](const auto& x, const auto& y) {
        if (x.first != y.first)
            return x.first < y.first;
        if (x.second.layer != y.second.layer)
            return x.second.layer < y.second.layer;
        return CompareTargets(x.second.shape.target, y.second.shape.target) < 0;
    });
    if (close.size() > kSwingVolumes)
        close.resize(kSwingVolumes);
    std::vector<RoleVolume> scene;
    for (auto& entry : close)
        scene.push_back(entry.second);
    HeldWork held;
    WorkBudget budget;
    std::vector<RoleContact> hits;
    if (SweepRoles(path, scene, held, budget, hits) != SweepFault::None) {
        a.clock.state.Stop();
        return;
    }
    all.insert(all.end(), hits.begin(), hits.end());
}

// The whole equal-time group is judged before one of its hits interrupts another.
void LiveCombat::Resolve(std::span<const RoleContact> contacts) {
    std::vector<BodyImpact> group;
    for (auto c : contacts) {
        auto* source = Find(c.owner);
        if (!source || source->clock.state.phase != MeleePhase::Release)
            continue;
        auto& melee = source->clock.state;
        const bool world = c.layer == ContactLayer::World;
        const auto key = world ? BodyKey{} : c.hit.target.body;
        auto* target = world ? nullptr : Find(key);
        if (target) {
            // The sweep ends at the guarding arm. Once the guard breaks a later
            // contact there hits the exposed arm, even at the same time of impact.
            if (c.layer == ContactLayer::Guard &&
                (!target->clock.state.guard || target->clock.state.broken))
                c.layer = ContactLayer::Hurt;
            const MeleeHit hit{key, 0};
            if (melee.Contains(hit) || !melee.Record(hit))
                continue;
        }
        Defense defense = Defense::Open;
        int stamina = 0;
        std::uint32_t mass = kBodyMassG;
        if (target) {
            stamina = std::max(0, target->body->end.stamina - target->body->cost);
            mass = target->mass_g;
            if (c.layer == ContactLayer::Guard)
                defense = target->clock.state.Defend(melee.sector);
        } else if (!world) {
            for (const auto& creature : m_world.creatures)
                if (key.kind == BodyKind::Creature && creature.id == key.id)
                    mass = std::max<std::uint32_t>(creature.mass_g, 1);
            for (const auto& prop : m_world.props)
                if (key.kind == BodyKind::Other && prop.id == key.id)
                    mass = std::max<std::uint32_t>(prop.mass_g, 1);
        }
        BodyImpact event;
        if (!m_effects.Evaluate(
                {c, defense, source->strike_mass(), mass, static_cast<std::uint16_t>(stamina)},
                event))
            continue;
        const auto& begin = source->body->begin;
        event.contact = c;
        event.id = {{begin.key, begin.session_epoch, begin.control_epoch, melee.action},
                    key,
                    world ? c.hit.target.geometry : GeometryId{},
                    0};
        event.tick = source->body->end.tick;
        if (target)
            target->GuardCost(event);
        group.push_back(event);
    }
    for (const auto& event : group) {
        const auto& c = event.contact;
        auto& source = *Find(c.owner);
        auto* target = c.layer == ContactLayer::World ? nullptr : Find(event.id.target);
        const auto sector = source.clock.state.sector;
        if (c.layer != ContactLayer::Hurt) {
            if (c.glance)
                source.glancing = true;
            else
                source.clock.state.Stop();
            source.body->pending.push_back(
                {event.tick, BodySource(event.id.target), event.recoil_mm_s});
        } else if (!target) {
            // A creature or a prop has no slot in the strike's own hit list. The first
            // contact ends the swing, so one swing never hits it twice.
            source.clock.state.Stop();
        }
        if (target)
            Hurt(*target, event, sector);
        m_report.impacts.push_back(event);
    }
}

// An impulse names its source only when that is a body in the step. A creature or a prop is none,
// and a saved session could not resolve the name.
BodyKey LiveCombat::BodySource(const BodyKey& key) const {
    const bool known =
        std::ranges::any_of(m_fighters, [&](const auto& fighter) { return fighter->key == key; });
    return known ? key : BodyKey{};
}

void LiveCombat::Hurt(Fighter& target, const BodyImpact& impact, std::uint8_t sector) const {
    auto& melee = target.clock.state;
    if (impact.defense == Defense::Perfect || impact.defense == Defense::Parry)
        melee.Parried(sector);
    melee.React(impact.reaction, impact.duration, false, impact.defense == Defense::Broken);
    if (impact.impulse_mm_s != std::array<std::int32_t, 3>{})
        target.body->pending.push_back(
            {impact.tick, BodySource(impact.contact.owner), impact.impulse_mm_s});
}

bool ValidCreatureStrikeForce(const CreatureStrike& s, const BodyState& target) {
    if (!s.creature || s.target != target.key || s.target.kind != BodyKind::Avatar || !s.mass_g ||
        s.mass_g > luminumbra::ai::kMaxCreatureStrikeMassG || s.closing_mm_s <= 0 ||
        s.closing_mm_s > static_cast<std::int32_t>(luminumbra::ai::kMaxCreatureStrikeSpeedMmS) ||
        s.region > 2 || s.sector < 1 || s.sector > 5 || s.item > ItemRegion::Tip)
        return false;
    const auto bounded = [](std::int64_t x) {
        return x >= -kAnchorLimitMm && x <= kAnchorLimitMm;
    };
    return std::ranges::all_of(target.position_mm, bounded);
}

bool ValidCreatureContact(const CreatureStrike& s,
                          const CreatureContact& c,
                          const BodyState& target,
                          std::optional<std::array<std::int64_t, 3>> hunter_mm) {
    const auto bounded = [](std::int64_t x) {
        return x >= -kAnchorLimitMm && x <= kAnchorLimitMm;
    };
    if (!std::ranges::all_of(c.from_mm, bounded) || !std::ranges::all_of(c.at_mm, bounded) ||
        !std::ranges::all_of(target.position_mm, bounded))
        return false;
    const auto within = [](const auto& a, const auto& b, std::int64_t reach) {
        std::int64_t square = 0;
        for (std::size_t i = 0; i < 3; ++i) {
            const auto delta = a[i] - b[i];
            if (std::abs(delta) > reach)
                return false;
            square += delta * delta;
        }
        return square <= reach * reach;
    };
    const auto& feet = target.position_mm;
    const auto height = c.at_mm[1] - feet[1];
    // The occupied height falls with stance. Allow for leaning and the contact
    // radius, while keeping the reported region consistent with the hit.
    const auto top = target.posture == 2 ? 600 : target.posture == 1 ? 1200 : 1800;
    const auto level = std::array{feet[0], c.at_mm[1], feet[2]};
    if ((s.region == 1 && height < top - 350) || (s.region == 2 && height > 800) ||
        (s.region == 0 && height > top - 150))
        return false;
    // Covers maximum data reach_mm (4000) plus hunter head height and vertical strike tolerance.
    constexpr std::int64_t kMaxContactReachMm = luminumbra::ai::kMaxCreatureReachMm + 1'500;
    const bool same_column = hunter_mm && (*hunter_mm)[0] == feet[0] && (*hunter_mm)[2] == feet[2];
    const bool has_direction = c.from_mm[0] != c.at_mm[0] || c.from_mm[2] != c.at_mm[2] ||
                               (s.resolve && same_column && c.from_mm[1] != c.at_mm[1]);
    if (!(height >= 0 && height <= top + 250 && within(c.at_mm, level, 650) &&
          within(c.from_mm, feet, kMaxContactReachMm) &&
          within(c.from_mm, c.at_mm, kMaxContactReachMm) && has_direction))
        return false;
    if (hunter_mm) {
        if (!std::ranges::all_of(*hunter_mm, bounded))
            return false;
        const std::int64_t hx = (*hunter_mm)[0] - feet[0];
        const std::int64_t hz = (*hunter_mm)[2] - feet[2];
        const std::int64_t bx = c.from_mm[0] - c.at_mm[0];
        const std::int64_t bz = c.from_mm[2] - c.at_mm[2];
        const std::int64_t h2 = hx * hx + hz * hz;
        if (h2 != 0) {
            const std::int64_t dot = hx * bx + hz * bz;
            const std::int64_t b2 = bx * bx + bz * bz;
            if (dot <= 0)
                return false;
            if (h2 >= 400 * 400 && 2 * dot * dot < h2 * b2)
                return false;
        }
    }
    return true;
}

bool ValidCreatureStrike(const CreatureStrike& s, const BodyState& target) {
    return ValidCreatureStrikeForce(s, target) &&
           ValidCreatureContact(s, {s.from_mm, s.at_mm}, target);
}

// Submission has already ordered the contacts by creature number.
void LiveCombat::StruckByCreatures() {
    for (const auto& strike : m_world.strikes) {
        auto* target = Find(strike.target);
        if (!target || !target->body || !ValidCreatureStrikeForce(strike, target->body->end) ||
            std::ranges::find(m_world.sheltered, strike.target) != m_world.sheltered.end())
            continue;
        const auto& state = target->body->end;
        const auto hit = strike.resolve
                             ? strike.resolve(state, m_report.impacts)
                             : std::optional(CreatureContact{strike.from_mm, strike.at_mm});
        if (!hit)
            continue;
        if (hit->missed) {
            m_report.attempts.push_back({strike.creature, strike.target, state.tick});
            continue;
        }
        std::optional<std::array<std::int64_t, 3>> hunter_mm;
        if (const auto creature =
                std::ranges::find(m_world.creatures, strike.creature, &CombatTarget::id);
            creature != m_world.creatures.end())
            hunter_mm = creature->feet_mm;
        const auto& pose = strike.resolve ? state : target->body->begin;
        if (!ValidCreatureContact(strike, *hit, pose, hunter_mm))
            continue;
        Vec3i back{hit->from_mm[0] - hit->at_mm[0], 0, hit->from_mm[2] - hit->at_mm[2]};
        if (!strike.resolve && hunter_mm) {
            const Vec3i from_hunter{
                (*hunter_mm)[0] - pose.position_mm[0], 0, (*hunter_mm)[2] - pose.position_mm[2]};
            if (from_hunter.x != 0 || from_hunter.z != 0)
                back = from_hunter;
        }
        if (std::abs(back.x) > kSweepLocalRangeMm || std::abs(back.z) > kSweepLocalRangeMm)
            continue;
        // A guard only covers the side the body faces, and a broken one nothing.
        const auto ahead = RotateYaw(RotationOf(state.yaw), target->kit->carry.forward_q15);
        const bool faced = ahead.x * back.x + ahead.z * back.z > 0;
        const auto& melee = target->clock.state;
        const auto defense =
            faced && melee.guard && !melee.broken ? melee.Defend(strike.sector) : Defense::Open;
        RoleContact c;
        c.owner = {BodyKind::Creature, strike.creature, 1};
        c.layer = defense == Defense::Open ? ContactLayer::Hurt : ContactLayer::Guard;
        c.item = strike.item;
        c.region = strike.region;
        c.closing_mm_s = strike.closing_mm_s;
        c.hit.target.kind = CandidateKind::BodyShape;
        c.hit.target.body = strike.target;
        c.hit.point_mm = hit->at_mm;
        if (const auto length = Length(back); length > 0)
            c.hit.normal = {static_cast<std::int16_t>(RoundDiv(back.x * kQ15One, length)),
                            0,
                            static_cast<std::int16_t>(RoundDiv(back.z * kQ15One, length))};
        const auto stamina = std::max(0, state.stamina - target->body->cost);
        BodyImpact event;
        if (!m_effects.Evaluate(
                {c, defense, strike.mass_g, target->mass_g, static_cast<std::uint16_t>(stamina)},
                event))
            continue;
        event.id = {{c.owner, 0, 0, 0}, strike.target, {}, 0};
        event.tick = state.tick;
        if (strike.resolve)
            m_report.attempts.push_back({strike.creature, strike.target, state.tick});
        target->GuardCost(event);
        Hurt(*target, event, strike.sector);
        m_report.impacts.push_back(event);
    }
}

namespace {
// How long every list of the report was. Adding a member to either report
// breaks the bindings below: extend the mark and the rewind with it.
struct ReportMark {
    std::size_t traces = 0;
    std::size_t transfers = 0;
    std::size_t taken = 0;
    std::size_t carried = 0;
    std::size_t impacts = 0;
    std::size_t attempts = 0;
    std::size_t prop_releases = 0;
    std::size_t spent = 0;
};

ReportMark MarkOf(CombatReport& report) {
    auto& [custody, taken, carried, impacts, attempts, prop_releases, spent] = report;
    auto& [traces, transfers] = custody;
    return {traces.size(),
            transfers.size(),
            taken.size(),
            carried.size(),
            impacts.size(),
            attempts.size(),
            prop_releases.size(),
            spent.size()};
}

template<typename T>
void CutBack(std::vector<T>& list, std::size_t size) {
    if (list.size() > size)
        list.erase(list.begin() + static_cast<std::ptrdiff_t>(size), list.end());
}

void Rewind(CombatReport& report, const ReportMark& mark) {
    auto& [custody, taken, carried, impacts, attempts, prop_releases, spent] = report;
    auto& [traces, transfers] = custody;
    CutBack(traces, mark.traces);
    CutBack(transfers, mark.transfers);
    CutBack(taken, mark.taken);
    CutBack(carried, mark.carried);
    CutBack(impacts, mark.impacts);
    CutBack(attempts, mark.attempts);
    CutBack(prop_releases, mark.prop_releases);
    CutBack(spent, mark.spent);
}
} // namespace

std::function<void()> LiveCombat::Checkpoint(Fighter& fighter) {
    static_assert(std::is_copy_assignable_v<Fighter>);
    return [this, &fighter, saved = fighter, mark = MarkOf(m_report)] {
        fighter = saved;
        // Acquire spends the pickup budget outside the report: give back what the cut takes used.
        for (auto at = m_report.taken.begin() +
                       static_cast<std::ptrdiff_t>(std::min(mark.taken, m_report.taken.size()));
             at != m_report.taken.end();
             ++at)
            if (!at->waiting)
                ++m_world.take_limit;
        Rewind(m_report, mark);
    };
}

void LiveCombat::Contacts(std::span<ContactBody> roster) {
    std::vector<Fighter*> bound;
    bound.reserve(m_fighters.size());
    for (auto& participant : roster) {
        if (auto* fighter = Find(participant.end.key)) {
            bound.push_back(fighter);
            fighter->body = &participant;
            if (!fighter->decided) {
                fighter->clock.state = fighter->initial_melee;
                if (fighter->actions->modifiers.mass_g)
                    fighter->mass_g = fighter->actions->modifiers.mass_g;
            }
        }
    }
    std::vector<RoleContact> hits;
    for (auto* fighter : bound)
        if (!fighter->body->dropped)
            Trace(*fighter, hits);
    std::sort(hits.begin(), hits.end(), ContactBefore);
    for (auto first = hits.begin(); first != hits.end();) {
        const auto end = std::find_if(
            first, hits.end(), [&](const auto& hit) { return hit.hit.toi != first->hit.toi; });
        Resolve({first, end});
        first = end;
    }
    StruckByCreatures();
    for (auto* fighter : bound) {
        if (fighter->decided && !fighter->attached && fighter->holding())
            m_report.carried.push_back({fighter->key,
                                        fighter->hands.object,
                                        GripPose(fighter->kit->carry,
                                                 GripOffset(fighter->kit->carry, fighter->after),
                                                 fighter->body->end),
                                        fighter->body->end.velocity_mm_s});
        auto& melee = fighter->clock.state;
        auto& end = fighter->body->end;
        // Health commits after the step. End a lethal tick with no swing in its publication.
        if (melee.phase != MeleePhase::Ready && m_world.lethal &&
            m_world.lethal(*fighter->profile, end, m_report.impacts))
            melee.GoDown();
        if (fighter->decided || melee != fighter->initial_melee) {
            if (fighter->glancing)
                melee.Stop();
            // An unwritable strike keeps the last one.
            (void)WriteMelee(*fighter->profile, melee, end);
        }
        fighter->body = nullptr;
    }
}

} // namespace luminumbra::game
