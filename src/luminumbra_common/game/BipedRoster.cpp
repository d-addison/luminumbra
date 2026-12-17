#include "body/BipedStep.h"

#include "animation/RigCompanion.h"
#include "body/MeleeClock.h"
#include "body/TraversalAction.h"

#include <algorithm>
#include <stdexcept>

namespace luminumbra::game {
namespace {
using namespace body;
constexpr std::uint16_t kTraversalModule = 51;

RigGeometry MakeRig() {
    RigGeometry rig;
    rig.capabilities = kCapView | kCapBipedGait | kCapItemUse | kCapSwim;
    rig.envelope = {1800000, 300000, 350000};
    rig.roles.resize(5);
    for (std::size_t i = 0; i < rig.roles.size(); ++i) {
        auto& role = rig.roles[i];
        role.id = "frame" + std::to_string(i);
        role.parent = i == 0 ? -1 : i < 3 ? 0 : static_cast<std::int16_t>(i - 1);
    }
    rig.viewOrigin = {0, 1700000, 0};
    rig.roles[1].local.position = rig.viewOrigin;
    rig.eyeRoles = {1};
    rig.roles[2].local.position = {150000, 1350000, 0};
    rig.roles[3].local.position.z = rig.roles[4].local.position.z = 450000;
    auto& arm = rig.chains.emplace_back();
    arm.id = "arm";
    arm.roles = {2, 3, 4};
    arm.effector = 4;
    arm.reach = 900000;
    arm.pole.y = -kRigUnit;
    rig.sockets.push_back(
        {"handle", SocketKind::Grip, 2, {{0, 0, 600000}, {}}, kOccupantItem, 0, 600000});
    rig.sockets.push_back(
        {"optic", SocketKind::Sight, 2, {{-120000, 330000, 90000}, {}}, kOccupantItem});
    RigShape tip;
    tip.role = 2;
    tip.kind = ShapeKind::Sphere;
    tip.local.position.z = 600000;
    tip.dimensions.x = 40000;
    rig.heldShapes.push_back({0, tip});
    for (int height : {1800, 1200, 600}) {
        RigShape capsule;
        capsule.local.position.y = height * 500;
        capsule.dimensions = {300000, height * 500 - 300000, 0};
        rig.stances.push_back({std::to_string(height), {capsule}});
    }
    rig.hurtShapes.push_back(rig.stances.front().shapes.front());
    rig.actionPaths = {2, 3};
    return rig;
}

} // namespace

body::BipedPolicy CompileBipedPolicy() {
    using namespace body;
    body::BipedPolicy out;
    out.rig = MakeRig();
    const auto pin = Sha256Hex("biped.v1/1800,1200,600/r300/step350/eye1700/arm150,1350,0/450+450/"
                               "grip600/tip40/sight30,1680,90/paths2,3");
    const std::string prefix =
        "{\"schema\":\"luminumbra.body_profile.v1\",\"id\":\"balanced\",\"revision\":1,"
        "\"rig\":{\"plan\":\"biped\",\"authority\":\"" +
        pin +
        "\"},\"physical\":{\"mass_g\":80000,"
        "\"media\":[\"ground\",\"water\"],\"materials\":[1]},"
        "\"policy\":{\"camera\":[\"first_person\",\"free_look\"]},"
        "\"capabilities\":[\"view\",\"biped_gait\",\"swim\",\"item_use\"],"
        "\"features\":[";
    const std::string actions =
        "{\"id\":\"motion.balanced\",\"module\":42,\"api\":{\"major\":1,\"minor\":0},"
        "\"phase\":\"motion\",\"queries\":8,\"state\":{\"schema\":1,\"bytes\":52},"
        "\"writes\":[\"root\",\"posture\",\"gait\",\"camera\",\"cost\"],"
        "\"verbs\":[\"core.stance_step\"]},"
        "{\"id\":\"stamina\",\"module\":2,\"api\":{\"major\":1,\"minor\":0},\"phase\":\"cost\"},"
        "{\"id\":\"injury\",\"module\":3,\"api\":{\"major\":1,\"minor\":0},\"phase\":\"cost\"},"
        "{\"id\":\"ground.actions\",\"module\":5,\"api\":{\"major\":1,\"minor\":0},"
        "\"phase\":\"action\",\"queries\":8,\"state\":{\"schema\":1,\"bytes\":14},"
        "\"writes\":[\"action\",\"root\",\"cost\"],\"verbs\":[\"module\",\"core.cancel\"]},"
        "{\"id\":\"ground.slide\",\"module\":6,\"api\":{\"major\":1,\"minor\":0},"
        "\"phase\":\"action\",\"cost\":100},"
        "{\"id\":\"ground.dive\",\"module\":7,\"api\":{\"major\":1,\"minor\":0},\"phase\":"
        "\"action\","
        "\"cost\":200},"
        "{\"id\":\"ground.dolphin\",\"module\":8,\"api\":{\"major\":1,\"minor\":0},"
        "\"phase\":\"action\",\"cost\":300},"
        "{\"id\":\"buoyancy\",\"module\":10,\"api\":{\"major\":1,\"minor\":0},\"phase\":\"motion\","
        "\"queries\":1,\"writes\":[\"additive\"]},"
        "{\"id\":\"hands\",\"module\":19,\"api\":{\"major\":1,\"minor\":0},\"phase\":"
        "\"constraint\","
        "\"queries\":16,\"events\":1,\"sockets\":[\"handle\"],\"capabilities\":[\"item_use\"],"
        "\"state\":{\"schema\":1,\"bytes\":28},\"writes\":[\"constraint\"],"
        "\"verbs\":[\"handling.grab\",\"handling.throw\",\"handling.use\",\"module\"]},"
        "{\"id\":\"ads\",\"module\":20,\"api\":{\"major\":1,\"minor\":0},\"phase\":\"constraint\","
        "\"queries\":2,\"events\":1,\"sockets\":[\"optic\"],\"state\":{\"schema\":1,\"bytes\":55},"
        "\"writes\":[\"constraint\"]},"
        "{\"id\":\"melee\",\"module\":63,\"api\":{\"major\":1,\"minor\":0},\"phase\":\"action\","
        "\"queries\":16,\"events\":16,\"state\":{\"schema\":1,\"bytes\":274},"
        "\"writes\":[\"constraint\",\"cost\"],\"verbs\":[\"handling.melee\",\"handling.guard\","
        "\"module\"]}]}";
    // The idle owner retains the traversal slice and verbs. A root-led
    // traversal replaces ground and handling and has its own cast budget.
    const std::string route =
        "{\"id\":\"traversal\",\"module\":51,\"api\":{\"major\":1,\"minor\":0},\"phase\":"
        "\"action\","
        "\"cost\":300,\"state\":{\"schema\":1,\"bytes\":114},\"writes\":[\"root\","
        "\"action\",\"cost\"],\"verbs\":[\"core.jump\",\"core.traverse\",\"core.cancel\","
        "\"module\"]";
    const std::string document = prefix + route + "}," + actions;
    ProfileInputs input;
    input.profile = document;
    input.rig = &out.rig;
    input.rig_authority = pin;
    ProfileError error;
    auto& plan = out.spawn;
    if (!CompileBodyProfile(input, plan.profile, error))
        throw std::logic_error(error.rule + " " + error.message);
    if (CompileStances(out.rig, out.stances) != SweepFault::None)
        throw std::logic_error("Invalid biped stances");
    plan.standing = out.stances.sets.front();
    plan.player = {BodyKind::Avatar, 0, 1};
    plan.policy_epoch = 1;
    const std::string traversal = prefix + route + ",\"queries\":64}]}";
    input.profile = traversal;
    if (!CompileBodyProfile(input, out.traversal, error))
        throw std::logic_error(error.rule + " " + error.message);
    plan.module_digest = Sha256Hex("biped.v1/30/350/350/327/balanced/directional/present/" +
                                   out.traversal->authority_sha256);
    return out;
}

namespace {
struct Attempt {
    const BipedPolicy& policy;
    CandidateSet scene;
    GeometryGather geometry;
    GroundActions ground;
    TraversalView view;
    std::shared_ptr<TraversalAction> action = std::make_shared<TraversalAction>(kTraversalModule);
    FeatureRegistry graph;
    bool traversing = false;

    Attempt(const BipedPolicy& definition, const BodyEntry& entry, BodyLoad load)
        : policy(definition)
        , ground{{*policy.spawn.profile, policy.stances, {.load = load, .posture = {}}},
                 entry,
                 scene}
        , view{*policy.traversal, scene, {}, {.reach_mm = 900}} {}

    SweepFault Prepare(const BipedFrame& frame, std::size_t index) {
        const auto& state = ground.entry.ledger.state();
        GatherBox box;
        for (int axis = 0; axis < 3; ++axis) {
            const auto n = static_cast<std::size_t>(axis);
            // Cover the full standing expansion, step, landing and approach.
            const auto extent = axis == 1 ? 3000LL : 1600LL;
            const auto travel = state.velocity_mm_s[n] / kTickDivisor;
            box.min[axis] =
                static_cast<float>(state.position_mm[n] - extent + std::min(0, travel)) * 0.001f;
            box.max[axis] =
                static_cast<float>(state.position_mm[n] + extent + std::max(0, travel)) * 0.001f;
        }
        ground.work.begin_tick();
        if (auto fault = GatherCandidates(frame.collision, box, scene, ground.work);
            fault != SweepFault::None)
            return fault;
        FinalizeCandidates(scene);
        if (frame.collision.solid_count) {
            GatherGeometry(frame.collision, box, geometry);
            if (geometry.blocked())
                return SweepFault::UnknownGeometry;
            view.descriptors = geometry.descriptors;
        }
        if (auto f = action->Begin(view, ground.entry); f != SweepFault::None)
            return f;
        const auto slice =
            std::ranges::find(state.modules, kTraversalModule, &ModuleSlice::module_id);
        // The first field of traversal schema 1 is its action tag. The
        // shared action_id alone cannot distinguish a slide from a vault.
        traversing =
            slice != state.modules.end() && !slice->bytes.empty() && slice->bytes.front() != 0;
        return traversing ? SweepFault::None : ground.Prepare(frame.medium, frame.lease, index);
    }

    LegalityVerdict Legal(const LegalityQuery& q) {
        const auto& edge = q.queued.edge;
        if (edge.verb_namespace == verbs::kHandling)
            return LegalityVerdict::Refuse(static_cast<std::uint8_t>(MeleeRefusal::Equipment));
        if ((edge.verb_namespace == verbs::kCore &&
             (edge.verb == verbs::kJump || edge.verb == verbs::kTraverse)) ||
            (edge.verb_namespace == verbs::kModule && edge.module == kTraversalModule)) {
            if (!traversing &&
                (ground.entry.ledger.state().action_id || ground.water.mode == SurfaceMode::Swim))
                return LegalityVerdict::Wait();
            const auto verdict = action->Legal(q);
            if (verdict.decision == EdgeDecision::Start)
                traversing = true;
            return verdict;
        }
        return traversing ? LegalityVerdict::Wait() : ground.Legal(q);
    }

    SweepFault Decide(const DecideInput& in, BodyState& next, Decision& decision) {
        if (!traversing)
            return ground.Decide(in, next, decision);
        GraphError error;
        std::vector<ModuleSlice> initial;
        if (!graph.Bind(action, error) || !graph.Compile(policy.traversal, policy.rig, {}, error) ||
            !graph.Initialize({}, initial, error))
            return SweepFault::BadShape;
        auto others = std::move(next.modules);
        auto slice = std::ranges::find(others, kTraversalModule, &ModuleSlice::module_id);
        if (slice == others.end())
            return SweepFault::BadShape;
        next.modules = {*slice};
        const auto result = action->Decide(in, next, decision, graph);
        if (result != SweepFault::None)
            return result;
        *slice = std::move(next.modules.front());
        next.modules = std::move(others);
        return SweepFault::None;
    }

    SweepFault Finish(const DecideInput& in,
                      BodyState& next,
                      SweepShapeSet& shapes,
                      const CandidateSet& scene_now,
                      WorkBudget& work) {
        if (!traversing) {
            if (auto f = ground.Posture(in, next, shapes, scene_now, work); f != SweepFault::None)
                return f;
        }
        return action->Finish(in, next, work);
    }
};

BodyStepResult Refused(std::uint64_t tick, BodyKey key, SweepFault fault) {
    BodyStepResult result;
    result.status = StepStatus::Refused;
    result.reason = RefusalReason::Sweep;
    result.tick = tick;
    result.faulted = key;
    result.fault = fault;
    return result;
}
} // namespace

body::BodyStepResult StepBipedMotion(const body::BipedPolicy& policy,
                                     body::BodyRegistry& registry,
                                     std::uint64_t tick,
                                     body::StepHooks hooks,
                                     const body::BipedFrame& frame,
                                     const body::EquippedStep& equipped) {
    using namespace body;
    // Keep all callback captures in scratch. Refusal cannot replace the
    // caller's ledger, work order or previous continuation.
    BodyRegistry scratch = registry;
    std::vector<std::unique_ptr<Attempt>> jobs;
    const auto find = [&](BodyKey key) -> Attempt& {
        const auto i = std::ranges::find(frame.owners, key) - frame.owners.begin();
        return *jobs.at(static_cast<std::size_t>(i));
    };
    for (auto key : frame.owners) {
        auto* entry = scratch.Find(key);
        if (!entry)
            return Refused(tick, key, SweepFault::BadShape);
        if (!hooks.eligible(key)) {
            jobs.emplace_back();
            continue;
        }
        auto& job = *jobs.emplace_back(std::make_unique<Attempt>(policy, *entry, frame.load(key)));
        if (auto fault = job.Prepare(frame, jobs.size() - 1); fault != SweepFault::None)
            return Refused(tick, key, fault);
        entry->legality = [&job](const LegalityQuery& q) {
            return job.Legal(q);
        };
    }
    if (equipped) {
        CandidateSet scene;
        WorkBudget work;
        for (const auto& job : jobs) {
            if (!job)
                return Refused(tick, {}, SweepFault::UnknownGeometry);
            for (const auto& c : job->scene.view()) {
                if (std::ranges::find(scene.view(), c) != scene.view().end())
                    continue;
                if (auto f = AddCandidate(scene, c, work); f != SweepFault::None)
                    return Refused(tick, job->ground.entry.ledger.state().key, f);
            }
        }
        FinalizeCandidates(scene);
        return equipped(scene);
    }
    hooks.decide_modules = [&](const DecideInput& input, BodyState& state, Decision& decision) {
        return find(input.key).Decide(input, state, decision);
    };
    hooks.candidates =
        [&](BodyKey key, const BodyState& proposed, CandidateSet& set, WorkBudget& budget) {
            auto& job = find(key);
            return job.traversing ? job.action->Gather(set, budget)
                                  : job.ground.Candidates(proposed, set, budget);
        };
    hooks.posture = [&](const DecideInput& input,
                        BodyState& next,
                        SweepShapeSet& shapes,
                        const CandidateSet& candidates,
                        WorkBudget& budget) {
        return find(input.key).Finish(input, next, shapes, candidates, budget);
    };
    auto step = StepBodies(scratch, tick, hooks);
    if (step.status == StepStatus::Published) {
        for (auto& entry : scratch.entries())
            entry.legality = registry.Find(entry.ledger.state().key)->legality;
        registry = std::move(scratch);
    }
    return step;
}
} // namespace luminumbra::game
