#include "body/BodyContinuation.h"

#include "body/BodyAim.h"
#include "body/BodyOwners.h"
#include "body/BodyRecordFields.h"
#include "body/GroundActions.h"
#include "body/MeleeClock.h"
#include "body/TraversalAction.h"
#include "props/PropCodec.h"

#include <algorithm>
#include <limits>
#include <type_traits>

namespace luminumbra::body {
namespace {
namespace binary = Luminumbra::Props::Codec;
using binary::Require;
using namespace record_fields;
using Luminumbra::world::GroundObjectStore;
constexpr auto kImpulseLimit = kSweepPairBudget + kMeleeHitLimit;

// `individual` marks a held item whose state carries a serial (a worn tool or a cell). The
// plain layout is untouched so every ordinary held item keeps its bytes and hashes; the
// extension is announced by the held flag (2) and must match the item's state exactly.
template<class Codec, class Held>
void HeldFields(Codec& codec, Held& held, bool individual) {
    auto& item = held.object;
    Address(codec, item.key);
    Address(codec, item.parent);
    Scalar(codec, item.type);
    Scalar(codec, item.grip.primary);
    auto support = item.grip.support.value_or(UINT16_MAX);
    Scalar(codec, support);
    if constexpr (std::is_same_v<Codec, binary::Reader>) {
        if (support != UINT16_MAX)
            item.grip.support = support;
        if (item.type)
            held.retained.emplace();
    }
    Scalar(codec, item.grip.mass_g);
    Scalar(codec, item.grip.moment_g_mm2);
    for (auto& axis : item.pose.position_mm) {
        Scalar(codec, axis);
        Require(axis >= -kAnchorLimitMm && axis < kAnchorLimitMm);
    }
    Scalar(codec, item.pose.yaw);
    for (auto& v : item.velocity_mm_s)
        Scalar(codec, v);
    Require(!item.in_flight && item.key.valid() && item.parent.valid() && item.key != item.parent &&
            item.grip.mass_g && item.grip.primary < kMaxRigFrames &&
            (!item.grip.support || *item.grip.support < kMaxRigFrames) && item.pose.yaw >= 0 &&
            item.pose.yaw < kYawUnitsPerTurn && (item.type != 0) == held.retained.has_value());
    if (!held.retained) {
        Require(item.key.kind == BodyKind::Avatar && !individual);
        return;
    }
    auto& ground = *held.retained;
    Scalar(codec, ground.id);
    Scalar(codec, ground.type);
    Scalar(codec, ground.x_mm);
    Scalar(codec, ground.y_mm);
    Scalar(codec, ground.z_mm);
    Scalar(codec, ground.spawn_tick);
    Scalar(codec, ground.active_age);
    Scalar(codec, ground.despawn_after);
    Scalar(codec, ground.payload);
    Scalar(codec, ground.flags);
    Scalar(codec, ground.state.condition);
    Scalar(codec, ground.state.made_tick);
    if (individual) {
        auto& cell = ground.state.cell;
        Scalar(codec, ground.state.tool_serial);
        Scalar(codec, cell.serial);
        Scalar(codec, cell.charge);
        Scalar(codec, cell.progress);
        Scalar(codec, cell.damaged);
        Scalar(codec, cell.last_turn_plus_one);
    }
    Require(ground.state.Serialized() == individual);
    Require(item.key.kind == BodyKind::Other && item.key.id == ground.id &&
            item.type == ground.type && GroundObjectStore::valid(ground));
}

bool ValidRecord(const BodyContinuation& r) {
    const auto& s = r.state;
    if (s.key.kind != BodyKind::Avatar ||
        (r.kind != ControllerKind::Avatar && r.kind != ControllerKind::Player) ||
        (r.kind == ControllerKind::Player && r.player_id != 0) || r.identity.size() != 16 ||
        r.identity.find_first_not_of("0123456789abcdef") != std::string::npos ||
        r.pending.size() > kImpulseLimit || r.commands.size() > kMaxCommandLeadTicks ||
        (r.held && r.held->object.parent != s.key) ||
        !ValidContinuationState(s, r.shapes, r.pending))
        return false;
    auto previous = s.tick;
    IntentLedger ledger(s);
    for (const auto& command : r.commands) {
        if (command.tick <= previous || ledger.Admit(command).status != AdmitStatus::Accepted)
            return false;
        previous = command.tick;
    }
    return true;
}

bool ProfileMatches(const ContinuationPlan& plan, const BodyEntry& entry, const CandidateSet& set) {
    const auto& profile = *plan.profile;
    const auto& state = entry.ledger.state();
    if (state.modules.size() > profile.limits.modules ||
        state.ledger.queue.size() > profile.limits.queued_edges)
        return false;
    for (const auto& slice : state.modules) {
        const auto it =
            std::find_if(profile.features.begin(),
                         profile.features.end(),
                         [&](const ResolvedFeature& f) { return f.module == slice.module_id; });
        if (it == profile.features.end() || it->state_schema != slice.version ||
            it->state_bytes != slice.bytes.size() || !it->state_bytes)
            return false;
    }
    BipedMemory motion;
    GroundMemory ground;
    AimState aim;
    if ((MotionPreset(profile) && !ReadBiped(profile, state, motion)) ||
        (profile.find("ground.actions") && !ReadGround(profile, state, ground)) ||
        (profile.find("ads") && !ReadAim(profile, state, aim)))
        return false;
    if (const auto* f = profile.find("traversal")) {
        TraversalAction action(f->module);
        const TraversalView view{profile, set, plan.descriptors, {}};
        if (action.Begin(view, entry) != SweepFault::None)
            return false;
    } else if (!profile.find("ground.actions") && state.action_id) {
        return false;
    }
    return true;
}

BodyClearance Clearance(const BodyState& state,
                        const SweepShapeSet& shapes,
                        std::span<const SweepCandidate> scene,
                        SweepFault& fault) {
    const SweepPose pose{state.position_mm, state.yaw};
    bool supported = state.support.kind == SupportKind::None;
    bool blocked = false;
    for (const auto& candidate : scene) {
        const auto gap = Separation(shapes, pose, {&candidate, 1}, 0, fault);
        if (fault != SweepFault::None)
            return BodyClearance::Blocked;
        blocked = blocked || gap < kObstructedGapMm;
        if (state.support.kind != SupportKind::None &&
            TargetDigest(candidate.target) == state.support.support_id) {
            const auto kind = candidate.kind == CandidateKind::BodyShape   ? SupportKind::Body
                              : candidate.priority == Obstruction::Terrain ? SupportKind::Terrain
                                                                           : SupportKind::Rigid;
            supported = state.support.kind == kind && gap <= kPerchToleranceMm &&
                        WalkableContact(candidate.target, state.support.normal);
        }
    }
    if (blocked)
        return BodyClearance::Blocked;
    return supported ? BodyClearance::Clear : BodyClearance::Unsupported;
}

// An empty scene is open air only when its reader says so.
bool SceneAdmitsBody(const ContinuationPlan& plan,
                     const BodyRegistry& roster,
                     const BodyEntry& entry,
                     std::span<const SweepCandidate> geometry,
                     bool open_air,
                     std::string& error) {
    const auto& state = entry.ledger.state();
    CandidateSet scene;
    WorkBudget work;
    error = "Incomplete body clearance geometry.";
    const auto refuse = [&](SweepFault fault) {
        error = "Body clearance failed: ";
        error += SweepFaultName(fault);
        return false;
    };
    const auto in_range = [](const BodyState& body) {
        return std::ranges::all_of(body.position_mm, [](auto value) {
            return value >= -kAnchorLimitMm && value < kAnchorLimitMm;
        });
    };
    if (!in_range(state))
        return refuse(SweepFault::OutOfRange);
    if (geometry.size() > kSweepCandidateBudget)
        return refuse(SweepFault::CandidateOverflow);
    if (geometry.empty() && !open_air)
        return false;
    for (const auto& obstacle : geometry)
        if (obstacle.kind == CandidateKind::BodyShape ||
            AddCandidate(scene, obstacle, work) != SweepFault::None)
            return false;
    FinalizeCandidates(scene);
    if (scene.count != geometry.size())
        return false;
    for (const auto& peer : roster.entries()) {
        const auto& other = peer.ledger.state();
        if (!in_range(other))
            return refuse(SweepFault::OutOfRange);
        if (other.key == state.key || !BodyBoundsOverlap(entry.shapes,
                                                         {state.position_mm, state.yaw},
                                                         peer.shapes,
                                                         {other.position_mm, other.yaw},
                                                         kPerchToleranceMm))
            continue;
        if (const auto fault = BodyCandidates(
                other.key, peer.shapes, other.position_mm, other.yaw, {}, 0, scene, work);
            fault != SweepFault::None)
            return refuse(fault);
    }
    FinalizeCandidates(scene);
    if (!ProfileMatches(plan, entry, scene)) {
        error = "Invalid body feature continuation.";
        return false;
    }
    SweepFault fault{};
    const auto clearance = Clearance(state, entry.shapes, scene.view(), fault);
    if (fault != SweepFault::None)
        return refuse(fault);
    switch (clearance) {
        case BodyClearance::Blocked:
            error = kBlockedClearance;
            return false;
        case BodyClearance::Unsupported:
            error = "Missing body support.";
            return false;
        case BodyClearance::Clear:
            break;
    }
    return true;
}

bool ValidateLinks(const ContinuationPlan& plan,
                   const RestoredBodies& bodies,
                   const GroundObjectStore& ground,
                   std::string& error) {
    CarryGraph graph;
    for (const auto& held : bodies.custody) {
        const auto& item = held.object;
        const auto* owner = bodies.roster.Find(item.parent);
        if (!owner || graph.Find(item.key) ||
            (held.retained && (held.retained->spawn_tick > owner->ledger.state().tick ||
                               std::any_of(graph.objects.begin(),
                                           graph.objects.end(),
                                           [&](const auto& prior) {
                                               return prior.key.kind == item.key.kind &&
                                                      prior.key.id == item.key.id;
                                           }))) ||
            graph.WouldCycle(item.parent, item.key) ||
            (held.retained ? ground.find(item.key.id) != nullptr : !bodies.roster.Find(item.key))) {
            error = "Conflicting body custody or missing shared owner.";
            return false;
        }
        graph.objects.push_back(item);
    }
    for (const auto index : bodies.roster.SortedIndices()) {
        const auto& entry = bodies.roster.entries()[index];
        const auto& state = entry.ledger.state();
        HandState hands;
        const auto held = std::find_if(graph.objects.begin(),
                                       graph.objects.end(),
                                       [&](const auto& item) { return item.parent == state.key; });
        if ((plan.profile->find("hands") && !BodyHands::Read(*plan.profile, state, hands)) ||
            hands.object != (held == graph.objects.end() ? BodyKey{} : held->key)) {
            error = "Body grip has no matching shared owner.";
            return false;
        }
        MeleeState melee;
        if (plan.profile->find("melee") && !ReadMelee(*plan.profile, state, melee)) {
            error = "Invalid melee continuation.";
            return false;
        }
        for (std::size_t i = 0; i < melee.hit_count; ++i) {
            const auto target = melee.hits[i].target;
            if (!bodies.roster.Find(target) && !graph.Find(target)) {
                error = "Missing body hit target.";
                return false;
            }
        }
        const CommandLinks links{&plan, bodies.roster, bodies.custody, ground};
        if (!entry.ledger.ValidCommands(
                [&](const BodyEdge& edge) { return links.Valid(entry, edge); })) {
            error = "Unknown body command owner.";
            return false;
        }
        for (const auto& p : entry.pending)
            if (p.source.valid() && !bodies.roster.Find(p.source) && !graph.Find(p.source)) {
                error = "Missing body impulse source.";
                return false;
            }
        if (!plan.host_checks_scene &&
            !SceneAdmitsBody(plan, bodies.roster, entry, plan.geometry, plan.live_scene, error))
            return false;
    }
    error.clear();
    return true;
}
} // namespace

bool CommandLinks::Owns(const BodyKey& key) const {
    return plan &&
           (key == plan->player || std::ranges::find(plan->avatars, key) != plan->avatars.end());
}

bool CommandLinks::Valid(const BodyEntry& owner, const BodyEdge& edge) const {
    const bool planned = Owns(owner.ledger.state().key);
    if (!owner.ledger.verb_support().Supports(edge) ||
        (planned && (!plan->profile || edge.seat || !plan->profile->verbs.Supports(edge))))
        return false;
    if (!edge.target)
        return true;
    const auto target = *edge.target;
    if (roster.Find(target))
        return true;
    if (planned && plan->host_checks_scene &&
        (target.kind != BodyKind::Other || edge.verb_namespace != verbs::kHandling ||
         (edge.verb != verbs::kGrab && edge.verb != verbs::kThrow)))
        return false;
    return std::ranges::any_of(custody,
                               [&](const auto& held) { return held.object.key == target; }) ||
           (target.kind == BodyKind::Other &&
            (ground.find(target.id) ||
             (extra_target && extra_target(owner.ledger.state().key, target.id)))) ||
           (planned && std::ranges::any_of(plan->descriptors, [&](const auto& descriptor) {
                return TraversalKey(descriptor.id) == target;
            }));
}

bool ValidContinuationState(const BodyState& s,
                            const SweepShapeSet& shapes,
                            std::span<const BodyImpulse> pending) {
    if (!shapes.count || shapes.count > kSweepShapeBudget ||
        s.tick > UINT64_MAX - kMaxCommandLeadTicks || s.action_start_tick > s.tick)
        return false;
    for (std::size_t i = 0; i < shapes.count; ++i)
        if (shapes.shapes[i].index != i)
            return false;
    for (const auto& queued : s.ledger.queue) {
        const auto& edge = queued.edge;
        const auto* spec = FindVerbSpec(edge.verb_namespace, edge.verb);
        if (!spec || spec->channel == VerbChannel::Control || edge.direction == EdgeDirection::Up ||
            queued.window_ticks != spec->window_ticks || queued.receipt_tick > s.tick ||
            s.tick - queued.receipt_tick >= queued.window_ticks ||
            HasTerminalResult(s.ledger, edge.sequence) ||
            edge.sequence - s.ledger.receipt_cursor > kEdgeSequenceWindow ||
            std::count_if(s.ledger.queue.begin(), s.ledger.queue.end(), [&](const auto& other) {
                return other.edge.sequence == edge.sequence;
            }) != 1)
            return false;
    }
    for (const auto v : s.position_mm)
        if (v < -kAnchorLimitMm || v >= kAnchorLimitMm)
            return false;
    for (const auto& impulse : pending)
        if (impulse.tick != s.tick || !impulse.valid_source())
            return false;
    // The support digest is resolved against its actual face in ValidateLinks.
    const bool walkable = s.support.kind == SupportKind::Terrain ? WalkableTerrain(s.support.normal)
                                                                 : Walkable(s.support.normal);
    if (s.support.kind == SupportKind::None ? s.support != SupportFrame{}
                                            : !s.support.support_id || !walkable)
        return false;
    return true;
}

BodyClearance CheckClearance(const BodyEntry& entry, std::span<const SweepCandidate> scene) {
    SweepFault fault{};
    return Clearance(entry.ledger.state(), entry.shapes, scene, fault);
}

std::string ContinuationModuleDigest(const ContinuationPlan& plan) {
    if (!Luminumbra::Props::IsDigest(plan.module_digest) || !plan.standing.count ||
        plan.standing.count > kSweepShapeBudget ||
        (plan.geometry.empty() && !plan.live_scene && !plan.host_checks_scene) ||
        plan.geometry.size() > kSweepCandidateBudget || plan.descriptors.size() > kViewSolidBudget)
        return {};
    binary::Writer writer;
    writer.bytes = plan.module_digest;
    writer.put(plan.motion.step_up_mm);
    writer.put(plan.motion.snap_down_mm);
    writer.put(plan.motion.gravity_per_tick_mm_s);
    try {
        writer.count(plan.standing.count, kSweepShapeBudget);
        for (std::size_t i = 0; i < plan.standing.count; ++i)
            ShapeFields(writer, plan.standing.shapes[i]);
    } catch (const binary::Invalid&) {
        return {};
    }
    CandidateSet sorted;
    WorkBudget work;
    for (const auto& obstacle : plan.geometry)
        if (obstacle.kind == CandidateKind::BodyShape || obstacle.kind != obstacle.target.kind ||
            AddCandidate(sorted, obstacle, work) != SweepFault::None)
            return {};
    FinalizeCandidates(sorted);
    if (sorted.count != plan.geometry.size())
        return {};
    writer.count(sorted.count, kSweepCandidateBudget);
    for (const auto& obstacle : sorted.view()) {
        writer.put(TargetDigest(obstacle.target));
        writer.put(static_cast<std::uint8_t>(obstacle.priority));
        for (auto v : obstacle.origin_mm)
            writer.put(v);
        writer.put(obstacle.yaw);
        for (const auto& point : {obstacle.p, obstacle.q, obstacle.half_mm}) {
            writer.put(point.x);
            writer.put(point.y);
            writer.put(point.z);
        }
        for (auto v : obstacle.delta_mm)
            writer.put(v);
        writer.put(obstacle.delta_yaw);
    }
    auto descriptors = plan.descriptors;
    std::sort(descriptors.begin(), descriptors.end(), [](const auto& a, const auto& b) {
        return a.id < b.id;
    });
    for (std::size_t i = 0; i < descriptors.size(); ++i) {
        const auto& d = descriptors[i];
        if (i && d.id == descriptors[i - 1].id)
            return {};
        writer.put(TargetDigest({CandidateKind::Box, d.id}));
        writer.put(static_cast<std::uint8_t>(d.tag));
    }
    // Appended only here, so the pins of every other plan keep their value.
    if (plan.host_checks_scene)
        writer.put<std::uint8_t>(1);
    return Luminumbra::Props::Digest(writer.bytes);
}

bool CheckBodyScene(const ContinuationPlan& plan,
                    const BodyRegistry& roster,
                    const BodyKey& key,
                    std::span<const SweepCandidate> geometry,
                    std::string& error) {
    const auto* entry = roster.Find(key);
    if (!plan.profile || !entry) {
        error = "Unknown restored body.";
        return false;
    }
    if (!SceneAdmitsBody(plan, roster, *entry, geometry, true, error))
        return false;
    error.clear();
    return true;
}

bool EncodeContinuation(const BodyContinuation& record,
                        std::uint32_t version,
                        std::span<std::uint8_t> output,
                        std::uint32_t& size) {
    try {
        std::vector<std::uint8_t> block;
        if (!EncodeState(record.state, block).ok() || !ValidRecord(record))
            return false;
        binary::Writer payload;
        payload.put(static_cast<std::uint8_t>(record.kind));
        payload.put(record.player_id);
        Address(payload, record.state.key);
        payload.bytes.append(record.identity);
        WriteBlock(payload, block, kMaxStateBytes);
        payload.count(record.shapes.count, kSweepShapeBudget);
        for (std::size_t i = 0; i < record.shapes.count; ++i)
            ShapeFields(payload, record.shapes.shapes[i]);
        payload.count(record.pending.size(), kImpulseLimit);
        for (const auto& p : record.pending)
            ImpulseFields(payload, p);
        payload.count(record.commands.size(), kMaxCommandLeadTicks);
        for (const auto& cmd : record.commands) {
            Require(EncodeIntent(cmd, block).ok());
            WriteBlock(payload, block, kMaxCommandBytes);
        }
        payload.put(record.load.gear_g);
        payload.put(record.load.inventory_g);
        payload.put(record.load.supported_g);
        payload.put<std::uint8_t>((record.load.leg_injured ? 1u : 0u) |
                                  (record.load.wing_incapacitated ? 2u : 0u));
        const bool individual =
            record.held && record.held->retained && record.held->retained->state.Serialized();
        payload.put<std::uint8_t>(!record.held ? 0 : individual ? 2 : 1);
        if (record.held)
            HeldFields(payload, *record.held, individual);
        binary::Writer writer;
        writer.put(version);
        writer.blob(payload.bytes, output.size());
        writer.put(HashBytes(Bytes(writer.bytes)));
        Require(writer.bytes.size() <= output.size());
        std::copy(writer.bytes.begin(), writer.bytes.end(), output.begin());
        size = static_cast<std::uint32_t>(writer.bytes.size());
        return true;
    } catch (const binary::Invalid&) {
        return false;
    }
}

bool DecodeContinuation(std::span<const std::uint8_t> bytes,
                        std::uint32_t version,
                        BodyContinuation& output) {
    try {
        binary::Reader reader{{reinterpret_cast<const char*>(bytes.data()), bytes.size()}};
        Require(reader.get<std::uint32_t>() == version);
        binary::Reader payload{reader.blob(bytes.size())};
        const auto digest = reader.get<std::uint64_t>();
        reader.finish();
        Require(digest == HashBytes(bytes.first(bytes.size() - sizeof(digest))));
        BodyContinuation r;
        r.kind = static_cast<ControllerKind>(payload.get<std::uint8_t>());
        r.player_id = payload.get<std::uint32_t>();
        BodyKey key;
        Address(payload, key);
        r.identity = payload.take(16);
        Require(DecodeState(Bytes(payload.blob(kMaxStateBytes)), r.state).ok() &&
                key == r.state.key);
        r.shapes.count = payload.count(kSweepShapeBudget);
        for (std::size_t i = 0; i < r.shapes.count; ++i)
            ShapeFields(payload, r.shapes.shapes[i]);
        const auto pending = payload.count(kImpulseLimit);
        for (std::size_t i = 0; i < pending; ++i)
            ImpulseFields(payload, r.pending.emplace_back());
        const auto commands = payload.count(kMaxCommandLeadTicks);
        for (std::size_t i = 0; i < commands; ++i)
            Require(DecodeIntent(Bytes(payload.blob(kMaxCommandBytes)), r.commands.emplace_back())
                        .ok());
        r.load.gear_g = payload.get<std::uint32_t>();
        r.load.inventory_g = payload.get<std::uint32_t>();
        r.load.supported_g = payload.get<std::uint32_t>();
        const auto injuries = payload.get<std::uint8_t>();
        Require(injuries <= 3);
        r.load.leg_injured = (injuries & 1u) != 0;
        r.load.wing_incapacitated = (injuries & 2u) != 0;
        const auto held = payload.get<std::uint8_t>();
        Require(held <= 2);
        if (held)
            HeldFields(payload, r.held.emplace(), held == 2);
        payload.finish();
        Require(ValidRecord(r));
        output = std::move(r);
        return true;
    } catch (const binary::Invalid&) {
        return false;
    }
}

bool CaptureContinuation(const ContinuationPlan& plan,
                         const BodyRegistry& roster,
                         std::span<const HeldContinuation> custody,
                         const GroundObjectStore& ground,
                         ControllerKind kind,
                         std::uint32_t player_id,
                         const std::string& identity,
                         BodyContinuation& output) {
    if (!plan.profile || (kind == ControllerKind::Avatar && player_id >= plan.avatars.size()))
        return false;
    const auto key = kind == ControllerKind::Player ? plan.player : plan.avatars[player_id];
    const auto* entry = roster.Find(key);
    if (!entry || entry->host_slot != kNoHostSlot || entry->pending.size() > kImpulseLimit ||
        entry->profile.step_up_mm != plan.motion.step_up_mm ||
        entry->profile.snap_down_mm != plan.motion.snap_down_mm ||
        entry->profile.gravity_per_tick_mm_s != plan.motion.gravity_per_tick_mm_s)
        return false;
    const CommandLinks links{&plan, roster, custody, ground};
    if (!entry->ledger.ValidCommands(
            [&](const BodyEdge& edge) { return links.Valid(*entry, edge); }))
        return false;
    const auto verbs = entry->ledger.verb_support();
    if (verbs.core_handling_mask != plan.profile->verbs.core_handling_mask ||
        verbs.modules != plan.profile->verbs.modules ||
        entry->ledger.state().ledger.queue.size() > plan.profile->limits.queued_edges)
        return false;
    const auto& state = entry->ledger.state();
    std::vector<std::uint8_t> bytes;
    if (!EncodeState(state, bytes).ok())
        return false;
    BodyContinuation result;
    result.kind = kind;
    result.player_id = player_id;
    result.identity = identity;
    result.state = state;
    result.shapes = entry->shapes;
    result.pending = entry->pending;
    for (const auto& pair : entry->ledger.pending_commands())
        result.commands.push_back(pair.second);
    for (const auto& held : custody) {
        if (held.object.parent != key)
            continue;
        if (result.held)
            return false;
        result.held = held;
    }
    if (!ValidRecord(result))
        return false;
    output = std::move(result);
    return true;
}

bool RestoreContinuations(const ContinuationPlan& plan,
                          std::span<const BodyContinuation> records,
                          std::uint64_t tick,
                          const std::string& identity,
                          const GroundObjectStore& ground,
                          RestoredBodies& output,
                          std::string& error,
                          bool joining) {
    // A headless host has avatars and no local player.
    const std::size_t local = plan.player.valid() ? 1 : 0;
    // A session host has no body at all until its first player comes.
    const bool may_be_empty = local == 0 && plan.host_checks_scene;
    if (!plan.profile || plan.profile->plan != RigPlan::Biped ||
        (records.empty() && !may_be_empty) || records.size() != plan.avatars.size() + local ||
        records.size() > kViewOwnerBudget) {
        error = "Incomplete biped roster.";
        return false;
    }
    if (plan.live_scene ||
        (plan.host_checks_scene && (!plan.geometry.empty() || !plan.descriptors.empty()))) {
        error = "A saved body needs its own geometry.";
        return false;
    }
    RestoredBodies scratch;
    for (std::size_t i = 0; i < records.size(); ++i) {
        const auto& r = records[i];
        if (r.identity != identity || r.state.tick != tick ||
            r.state.key != (i < local ? plan.player : plan.avatars[i - local]) ||
            r.kind != (i < local ? ControllerKind::Player : ControllerKind::Avatar) ||
            r.player_id != (i < local ? 0 : i - local) || !ValidRecord(r)) {
            error = "Incompatible body identity, generation or boundary.";
            return false;
        }
        std::vector<std::uint8_t> encoded;
        if (!EncodeState(r.state, encoded).ok() ||
            encoded.size() > plan.profile->limits.state_bytes) {
            error = "Invalid canonical body state.";
            return false;
        }
        for (const auto& command : r.commands) {
            if (command.edges.size() > plan.profile->limits.edges_per_command ||
                !EncodeIntent(command, encoded).ok() ||
                encoded.size() > plan.profile->limits.command_bytes) {
                error = "Invalid buffered body command.";
                return false;
            }
        }
        BodyModifiers modifiers;
        if (!ResolveResources(*plan.profile, r.load, r.state, modifiers)) {
            error = "Invalid equipment or resource state.";
            return false;
        }
        scratch.loads.push_back(r.load);
        BodyEntry entry(r.state, r.shapes);
        entry.profile = plan.motion;
        entry.pending = r.pending;
        entry.ledger = IntentLedger(r.state, plan.profile->verbs);
        for (const auto& command : r.commands)
            if (entry.ledger.Admit(command).status != AdmitStatus::Accepted ||
                entry.ledger.pending_commands().rbegin()->second != command) {
                error = "Invalid offline body command.";
                return false;
            }
        if (!scratch.roster.Add(std::move(entry))) {
            error = "Duplicate body owner.";
            return false;
        }
        if (r.held)
            scratch.custody.push_back(*r.held);
    }
    if (!ValidateLinks(plan, scratch, ground, error))
        return false;
    // First validate the complete saved group, including every queued reference.
    // Only then discard the old connection's input on a fresh join.
    if (joining && plan.join_epoch) {
        for (auto& entry : scratch.roster.entries()) {
            if (!*plan.join_epoch || !ResetBodyInput(entry, *plan.profile, *plan.join_epoch)) {
                error = "Stale body join epoch.";
                return false;
            }
        }
    }
    output = std::move(scratch);
    return true;
}

bool AdmitSpawn(const ContinuationPlan& plan,
                glm::vec3 anchor,
                std::uint64_t tick,
                RestoredBodies& output,
                std::string& error) {
    if (!plan.profile || plan.profile->plan != RigPlan::Biped || !MotionPreset(*plan.profile) ||
        !plan.standing.count || plan.standing.count > kSweepShapeBudget ||
        plan.player.kind != BodyKind::Avatar || !plan.avatars.empty() || plan.spawn_yaw < 0 ||
        plan.spawn_yaw >= kYawUnitsPerTurn) {
        error = "Missing idle biped profile or ambiguous spawn.";
        return false;
    }
    BodyState idle;
    idle.key = plan.player;
    idle.session_epoch = plan.join_epoch.value_or(1);
    idle.control_epoch = 1;
    idle.tick = tick;
    idle.yaw = plan.spawn_yaw;
    idle.stamina = 10000;
    anchor.y -= 1.8f * 0.95f;
    for (int axis = 0; axis < 3; ++axis)
        if (!MetresToMm(anchor[axis],
                        kAnchorLimitMm - 1,
                        idle.position_mm[static_cast<std::size_t>(axis)])) {
            error = "Invalid body spawn anchor.";
            return false;
        }
    // Empty action, aim and traversal slices have an all-zero v1 encoding.
    // The posture, grip and melee writers own their nonzero defaults.
    for (const auto* name : {"ground.actions", "ads", "traversal"}) {
        if (const auto* f = plan.profile->find(name))
            idle.modules.push_back(
                {f->module, f->state_schema, std::vector<std::uint8_t>(f->state_bytes)});
    }
    std::sort(idle.modules.begin(), idle.modules.end(), [](const auto& a, const auto& b) {
        return a.module_id < b.module_id;
    });
    MeleeState ready;
    BodyState initial;
    if (!WriteBiped(*plan.profile, {}, idle) ||
        (plan.profile->find("hands") && !BodyHands::Write(*plan.profile, {}, idle)) ||
        (plan.profile->find("melee") &&
         (!ReadMelee(*plan.profile, initial, ready) || !WriteMelee(*plan.profile, ready, idle)))) {
        error = "Invalid idle biped profile.";
        return false;
    }
    RestoredBodies scratch;
    scratch.loads.emplace_back();
    BodyEntry entry(idle, plan.standing);
    entry.ledger = IntentLedger(std::move(idle), plan.profile->verbs);
    entry.profile = plan.motion;
    std::vector<std::uint8_t> canonical;
    if (!EncodeState(entry.ledger.state(), canonical).ok() ||
        !scratch.roster.Add(std::move(entry)) || !ValidateLinks(plan, scratch, {}, error))
        return false;
    output = std::move(scratch);
    return true;
}

bool CanSaveSpawn(const ContinuationPlan& plan, const BodyRegistry& roster) {
    if (!plan.profile || roster.size() != 1 || !roster.Find(plan.player))
        return false;
    const auto& state = roster.entries().front().ledger.state();
    HandState hands;
    if (plan.profile->find("hands") &&
        (!BodyHands::Read(*plan.profile, state, hands) || hands.object.valid()))
        return false;
    MeleeState melee;
    if (plan.profile->find("melee") &&
        (!ReadMelee(*plan.profile, state, melee) || melee.phase != MeleePhase::Ready ||
         melee.guard || melee.hit_count))
        return false;
    return plan.avatars.empty() && roster.entries().front().pending.empty() &&
           state.support.kind != SupportKind::Body &&
           roster.entries().front().ledger.ValidCommands([&](const BodyEdge& edge) {
               return !edge.target && !edge.seat && plan.profile->verbs.Supports(edge);
           });
}
} // namespace luminumbra::body
