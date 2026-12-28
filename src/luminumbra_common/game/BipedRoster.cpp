#include "game/BipedRoster.h"

#include "animation/RigCompanion.h"

#include <algorithm>
#include <cstdlib>
#include <string_view>
#include <utility>

namespace luminumbra::game {
namespace {
// Changing any generated rig value below must change this pin. The race values are the ones
// RaceBody lets data change; the default race gives the pin every body had before races.
std::string RigPin(const RaceBody& race) {
    const auto& h = race.stance_heights_mm;
    return "luminumbra.biped.v2:base.eye:1700,90/r150/" + std::to_string(h[0]) + "," +
           std::to_string(h[1]) + "," + std::to_string(h[2]) + "/step350/paths2,3/stride" +
           std::to_string(race.stride_mm) +
           "/arm:-180,1450,0;0,-230,120;100,80,180/pole-y/grip:r60@40/swing:r60,240@300"
           "/guard:250,300,40@1250,400/hurt:body120,300@1050;head120@1700;legs100,275@375";
}

// One preset. Optional entries can be denied by a server restriction.
constexpr std::string_view kProfileHead =
    R"({"schema":"luminumbra.body_profile.v1","id":"player","revision":1,
"rig":{"plan":"biped","authority":")";
constexpr std::string_view kProfileTail = R"("},
"physical":{"mass_g":80000,"media":["ground","water"],"materials":[1]},
"capabilities":["view","biped_gait","swim","item_use"],
"features":[
{"id":"motion.balanced","module":42,"api":{"major":1,"minor":0},
 "state":{"schema":1,"bytes":52},"phase":"motion","queries":8,
 "writes":["root","posture","gait","camera","cost"],"verbs":["core.stance_step"]},
{"id":"stamina","module":2,"api":{"major":1,"minor":0},"phase":"cost"},
{"id":"ground.actions","module":5,"api":{"major":1,"minor":0},"phase":"action",
 "writes":["action","root","cost"],"verbs":["module","core.cancel"],"queries":8,
 "state":{"schema":1,"bytes":14}},
{"id":"ground.slide","module":6,"api":{"major":1,"minor":0},"phase":"action","cost":100,"optional":true},
{"id":"ground.dive","module":7,"api":{"major":1,"minor":0},"phase":"action","cost":200},
{"id":"ground.dolphin","module":8,"api":{"major":1,"minor":0},"phase":"action","cost":300},
{"id":"ground.jump","module":9,"api":{"major":1,"minor":0},"phase":"action","verbs":["core.jump"],"cost":400},
{"id":"buoyancy","module":10,"api":{"major":1,"minor":0},"phase":"motion","writes":["additive"],"queries":1,"optional":true},
{"id":"hands","module":19,"api":{"major":1,"minor":0},"phase":"constraint",
 "state":{"schema":1,"bytes":28},"queries":16,"events":1,"sockets":["grip"],
 "capabilities":["item_use"],"writes":["constraint"],
 "verbs":["handling.grab","handling.throw","module"]},
{"id":"melee","module":63,"api":{"major":1,"minor":0},"phase":"action",
 "state":{"schema":1,"bytes":274},"queries":16,"events":16,
 "writes":["constraint","cost"],"verbs":["handling.melee","handling.guard","module"]}
]})";

// Bounds one tick of any composed action: the slide cap is 7.5 m/s and the
// jump impulse 5 m/s. Existing velocity and queued impulses are added to it.
constexpr std::int64_t kActionSpeedMmS = 9000;
constexpr std::int64_t kReachMarginMm = 250;

// One right arm. It carries, swings and guards from the same rest pose.
void AddArm(body::RigGeometry& rig) {
    constexpr std::uint16_t kHand = 4;
    rig.roles.resize(5);
    rig.roles[2].id = "arm.upper";
    rig.roles[2].parent = 0;
    rig.roles[2].local.position = {-180000, 1450000, 0};
    rig.roles[3].id = "arm.lower";
    rig.roles[3].parent = 2;
    rig.roles[3].local.position = {0, -230000, 120000};
    rig.roles[kHand].id = "hand";
    rig.roles[kHand].parent = 3;
    rig.roles[kHand].local.position = {100000, 80000, 180000};
    body::RigChain arm;
    arm.id = "arm";
    arm.kind = body::ChainKind::Limb;
    arm.roles = {2, 3, kHand};
    arm.effector = kHand;
    arm.pole = {0, -body::kRigUnit, 0};
    arm.reach = 480000;
    rig.chains.push_back(std::move(arm));
    for (const char* id : {"grip", "swing", "guard"}) {
        body::RigSocket socket;
        socket.id = id;
        socket.kind = body::SocketKind::Grip;
        socket.role = kHand;
        socket.occupants = body::kOccupantItem;
        socket.chain = 0;
        socket.requiredReach = 350000;
        rig.sockets.push_back(std::move(socket));
    }
    body::RigShape shape;
    shape.kind = body::ShapeKind::Sphere;
    shape.role = kHand;
    shape.local.position = {0, 0, 40000};
    shape.dimensions = {60000, 0, 0};
    rig.heldShapes.push_back({0, shape});
    // The swinging arm and what it holds, straight ahead of the hand.
    shape.kind = body::ShapeKind::Capsule;
    shape.local.position = {0, 0, 300000};
    shape.local.rotation = {707107, 0, 0, 707107};
    shape.dimensions = {60000, 240000, 0};
    rig.heldShapes.push_back({1, shape});
    shape = {};
    shape.kind = body::ShapeKind::Box;
    shape.local.position = {0, 1250000, 400000};
    shape.dimensions = {250000, 300000, 40000};
    rig.heldShapes.push_back({2, shape});

    const auto hurt = [&](body::ShapeKind kind, int height, int radius, int half, auto region) {
        body::RigShape volume;
        volume.kind = kind;
        volume.local.position.y = height;
        volume.dimensions = {radius, half, 0};
        volume.region = region;
        rig.hurtShapes.push_back(volume);
    };
    hurt(body::ShapeKind::Capsule, 1050000, 120000, 300000, std::uint16_t{0});
    hurt(body::ShapeKind::Sphere, 1700000, 120000, 0, std::uint16_t{1});
    hurt(body::ShapeKind::Capsule, 375000, 100000, 275000, std::uint16_t{2});
}

body::RigGeometry GeneratedRig(const RaceBody& race) {
    body::RigGeometry rig;
    rig.plan = body::RigPlan::Biped;
    rig.roles.resize(2);
    rig.roles[0].id = "base";
    rig.roles[1].id = "eye";
    rig.roles[1].parent = 0;
    rig.viewOrigin = {0, 1700000, 90000};
    rig.roles[1].local.position = rig.viewOrigin;
    rig.eyeRoles = {1};
    rig.capabilities = body::kCapView | body::kCapBipedGait | body::kCapSwim | body::kCapItemUse;
    rig.envelope = {race.stance_heights_mm[0] * 1000, 150000, 350000};
    rig.actionPaths = {2, 3};
    for (const int height : race.stance_heights_mm) {
        body::RigShape shape;
        shape.local.position.y = height * 500;
        shape.dimensions = {150000, height * 500 - 150000, 0};
        rig.stances.push_back({std::to_string(height), {shape}});
    }
    // One left and one right contact per 3.6 m of full-speed walking. Tuning
    // scales it for the other gaits and for slower travel.
    body::RigGaitGroup gait;
    gait.id = "gait.biped";
    gait.stride = race.stride_mm * 1000;
    rig.gait.push_back(std::move(gait));
    AddArm(rig);
    return rig;
}
} // namespace

std::shared_ptr<const BipedPolicy> CompileBalancedBiped(std::string& error,
                                                        std::string_view server_restriction) {
    return CompileRaceBiped(DefaultRaceBody(), error, server_restriction, false);
}

std::shared_ptr<const BipedPolicy> CompileRaceBiped(const RaceBody& race,
                                                    std::string& error,
                                                    std::string_view server_restriction,
                                                    bool with_speeds) {
    auto policy = std::make_shared<BipedPolicy>();
    policy->rig = GeneratedRig(race);
    const std::string pin = body::Sha256Hex(RigPin(race));
    std::string json(kProfileHead);
    json += pin;
    json += kProfileTail;
    body::ProfileInputs inputs;
    inputs.profile = json;
    inputs.rig = &policy->rig;
    inputs.rig_authority = pin;
    inputs.server = server_restriction;
    body::ProfileError refused;
    if (!body::CompileBodyProfile(inputs, policy->profile, refused)) {
        error = refused.message;
        return {};
    }
    if (body::CompileStances(policy->rig, policy->stances) != body::SweepFault::None) {
        error = "the generated biped stances are invalid";
        return {};
    }
    if (with_speeds)
        policy->stances.speeds_mm_s = race.speeds_mm_s;
    // A server restriction may have denied the arms.
    if (policy->profile->find("hands") && policy->profile->find("melee")) {
        policy->arms = CompileCombatKit(policy->rig);
        if (!policy->arms) {
            error = "the generated biped arms are invalid";
            return {};
        }
    }
    return policy;
}

body::PathBox BipedReach(const body::BodyEntry& entry, const BipedPolicy& policy) {
    const auto& state = entry.ledger.state();
    std::array<std::int64_t, 3> speed{};
    for (std::size_t i = 0; i < 3; ++i) {
        speed[i] = kActionSpeedMmS + std::abs(static_cast<std::int64_t>(state.velocity_mm_s[i]));
        for (const auto& impulse : entry.pending)
            speed[i] += std::abs(static_cast<std::int64_t>(impulse.delta_mm_s[i]));
    }
    // Standing is the tallest and widest shape any stance change can request.
    body::BodyState still = state;
    still.velocity_mm_s = {};
    auto box = body::PathBoxOf(still, policy.stances.sets[0], kReachMarginMm);
    const auto current = body::PathBoxOf(still, entry.shapes, kReachMarginMm);
    for (std::size_t i = 0; i < 3; ++i) {
        const auto travel = speed[i] / body::kTickDivisor + 1 +
                            (i == 1 ? static_cast<std::int64_t>(body::kLayerStepMm) : 0);
        box.min_mm[i] = std::min(box.min_mm[i], current.min_mm[i]) - travel;
        box.max_mm[i] = std::max(box.max_mm[i], current.max_mm[i]) + travel;
    }
    return box;
}

bool PrepareBipedHold(const body::BodyProfile& profile,
                      const body::BodyState& begin,
                      body::ResolvedTick& held) {
    // The normal writers can be skipped on the very first tick. Read at the
    // original boundary so an authored initial posture or grip is preserved.
    if (begin.tick == 0) {
        body::BipedMemory motion;
        body::GroundMemory ground;
        body::MeleeState melee;
        if (!body::ReadBiped(profile, begin, motion) ||
            !body::WriteBiped(profile, motion, held.next) ||
            !body::ReadGround(profile, begin, ground) ||
            !body::WriteGround(profile, ground, held.next) ||
            (profile.find("melee") && (!body::ReadMelee(profile, begin, melee) ||
                                       !body::WriteMelee(profile, melee, held.next))))
            return false;
    }
    if ((begin.tick == 0 || !held.released.empty()) && profile.find("hands")) {
        body::HandState hands;
        if (!body::BodyHands::Read(profile, begin, hands))
            return false;
        RecordGrabRelease(hands, held.released);
        return body::BodyHands::Write(profile, hands, held.next);
    }
    return true;
}

bool BipedRoster::Add(body::BodyEntry& entry,
                      std::shared_ptr<const BipedPolicy> policy,
                      const body::BodyLoad& load,
                      const body::MediumView& medium,
                      const body::CollisionLease& lease,
                      body::OwnerToken token,
                      const Gather& gather) {
    const auto& key = entry.ledger.state().key;
    // A second registration or a foreign legality callback would be a second writer.
    if (!policy || !policy->profile || !gather || entry.legality || Find(key) ||
        entry.shapes.count > entry.shapes.shapes.size())
        return false;
    if (m_used == m_seats.size())
        m_seats.push_back(std::make_unique<Seat>());
    Seat& seat = *m_seats[m_used];
    seat.actions.reset();
    seat.fighter = nullptr;
    seat.policy = std::move(policy);
    seat.set = {};
    body::WorkBudget work;
    if (gather(BipedReach(entry, *seat.policy), seat.set, work) != body::SweepFault::None)
        return false;
    auto& actions = seat.actions.emplace(body::GroundActions{
        {*seat.policy->profile, seat.policy->stances, {load, {}}}, entry, seat.set, work});
    const auto& arms = seat.policy->arms;
    if (arms)
        seat.fighter = m_combat.Join(*seat.policy->profile, *arms, entry, actions);
    if ((arms && !seat.fighter) ||
        actions.Prepare(medium, lease, token) != body::SweepFault::None) {
        if (seat.fighter)
            m_combat.Leave(*seat.fighter);
        seat.fighter = nullptr;
        seat.actions.reset();
        return false;
    }
    seat.key = key;
    seat.entry = &entry;
    entry.ledger.BindSupport(seat.policy->profile->verbs);
    entry.legality = [this, &seat](const body::LegalityQuery& query) {
        return seat.fighter ? m_combat.Legal(*seat.fighter, query) : seat.actions->Legal(query);
    };
    ++m_used;
    return true;
}

BipedRoster::Seat* BipedRoster::Find(const body::BodyKey& key) {
    for (std::size_t i = 0; i < m_used; ++i) {
        auto& seat = *m_seats[i];
        if (seat.key == key)
            return seat.actions ? &seat : nullptr;
    }
    return nullptr;
}

std::function<void()> BipedRoster::Checkpoint(Seat& seat) {
    // Everything one body's modules keep outside its BodyState: the ground
    // actions, the fighter and the combat report, and the shapes the registry
    // holds for it. Restored in place so object lifetimes never end.
    if (!seat.actions)
        return {};
    const auto& ground = *seat.actions;
    std::function<void()> fighter;
    if (seat.fighter)
        fighter = m_combat.Checkpoint(*seat.fighter);
    return [&seat,
            actions = ground.Save(),
            shapes = seat.entry->shapes,
            fighter = std::move(fighter)] {
        seat.actions->Restore(actions);
        seat.entry->shapes = shapes;
        if (fighter)
            fighter();
    };
}

void BipedRoster::Bind(body::StepHooks& hooks, bool host_validates_transfers) {
    if (m_used == 0)
        return;
    const bool other_modules = bool(hooks.decide_modules) || bool(hooks.posture) ||
                               bool(hooks.attachments) || bool(hooks.contacts);
    hooks.checkpoint = [this,
                        other = hooks.checkpoint,
                        other_modules,
                        shared = bool(hooks.contacts)](const body::BodyKey& key) {
        auto* seat = Find(key);
        // Host contacts see the whole roster, even when a biped owns motion.
        auto host = other ? other(key) : body::StepCheckpoint{};
        if (!seat) {
            if (!other && !other_modules)
                return body::StepCheckpoint([] {});
            return host;
        }
        const bool covered = !shared || host.complete;
        body::StepCheckpoint saved(Checkpoint(*seat));
        if (!saved.complete) {
            host.complete = false;
            return host;
        }
        if (host.restore) {
            saved.restore = [local = std::move(saved.restore), restore = std::move(host.restore)] {
                local();
                restore();
            };
        }
        saved.complete = covered;
        return saved;
    };
    hooks.nominal_mass = [this, other = hooks.nominal_mass](const body::BodyState& begin) {
        if (auto* seat = Find(begin.key))
            return seat->actions->modifiers.mass_g;
        return other ? other(begin) : 0U;
    };
    hooks.attachment_module = [this, other = hooks.attachment_module](const body::BodyKey& key,
                                                                      std::uint16_t module) {
        if (auto* seat = Find(key)) {
            const auto* hands = body::BodyHands::Select(*seat->policy->profile);
            return hands && module == hands->module;
        }
        return !other || other(key, module);
    };
    hooks.defer_hands = [this, other = hooks.defer_hands](const body::BodyState& begin,
                                                          body::ResolvedTick& held) {
        if (auto* seat = Find(begin.key))
            return PrepareBipedHold(*seat->policy->profile, begin, held);
        return !other || other(begin, held);
    };
    if (!host_validates_transfers) {
        hooks.valid_deferred = [this, other = hooks.valid_deferred](const body::BodyKey& key,
                                                                    const body::BodyEdge& edge) {
            if (auto* seat = Find(key)) {
                if (edge.seat || !seat->policy->profile->verbs.Supports(edge))
                    return false;
                if (edge.target) {
                    const auto& report = m_combat.report();
                    // A pickup replaces the ground id with a specific custody key.
                    const auto target = *edge.target;
                    if (target.kind == body::BodyKind::Other &&
                        target != GroundItemKey(target.id) &&
                        std::ranges::find(report.taken, target.id, &CombatTake::object) !=
                            report.taken.end())
                        return false;
                    if (std::ranges::find(report.spent, target, &CombatSpent::object) !=
                            report.spent.end() ||
                        std::ranges::any_of(report.custody.transfers, [&](const auto& transfer) {
                            return transfer.object == target && transfer.thrown;
                        }))
                        return false;
                    if (!other)
                        return m_combat.KnownItem(target) || Find(target) != nullptr;
                }
            }
            return !other || other(key, edge);
        };
    }
    hooks.decide_modules =
        [this, decide = hooks.decide, other = hooks.decide_modules](
            const body::DecideInput& in, body::BodyState& state, body::Decision& out) {
            if (auto* seat = Find(in.key))
                return seat->fighter ? m_combat.Decide(*seat->fighter, in, state, out)
                                     : seat->actions->Decide(in, state, out);
            if (other)
                return other(in, state, out);
            out = decide ? decide(in) : body::DefaultDecision(in);
            return body::SweepFault::None;
        };
    hooks.candidates = [this, other = hooks.candidates](const body::BodyKey& key,
                                                        const body::BodyState& state,
                                                        body::CandidateSet& set,
                                                        body::WorkBudget& budget) {
        if (auto* seat = Find(key))
            return seat->actions->Candidates(state, set, budget);
        return other ? other(key, state, set, budget) : body::SweepFault::None;
    };
    hooks.posture = [this, other = hooks.posture](const body::DecideInput& in,
                                                  body::BodyState& state,
                                                  body::SweepShapeSet& shapes,
                                                  const body::CandidateSet& candidates,
                                                  body::WorkBudget& budget) {
        if (auto* seat = Find(in.key))
            return seat->fighter
                       ? m_combat.Posture(*seat->fighter, in, state, shapes, candidates, budget)
                       : seat->actions->Posture(in, state, shapes, candidates, budget);
        return other ? other(in, state, shapes, candidates, budget) : body::SweepFault::None;
    };
    hooks.attachments = [this, other = hooks.attachments](body::BodyState& state,
                                                          body::SweepShapeSet& shapes) {
        if (auto* seat = Find(state.key))
            return seat->fighter ? m_combat.Attachments(*seat->fighter, state, shapes)
                                 : body::SweepFault::None;
        return other ? other(state, shapes) : body::SweepFault::None;
    };
    hooks.contacts = [this, other = hooks.contacts](std::span<body::ContactBody> bodies,
                                                    body::BodyKey& refused) {
        if (other)
            if (const auto fault = other(bodies, refused); fault != body::SweepFault::None)
                return fault;
        m_combat.Contacts(bodies);
        return body::SweepFault::None;
    };
}

void BipedRoster::End() {
    for (std::size_t i = 0; i < m_used; ++i) {
        Seat& seat = *m_seats[i];
        seat.entry->legality = {};
        seat.entry = nullptr;
        seat.actions.reset();
        seat.fighter = nullptr;
        seat.policy.reset();
    }
    m_used = 0;
    m_combat.End();
}

} // namespace luminumbra::game
