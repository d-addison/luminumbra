#include "game/BipedRoster.h"

#include "animation/RigCompanion.h"

#include <algorithm>
#include <cstdlib>
#include <string_view>
#include <utility>

namespace luminumbra::game {
namespace {
// Changing any generated rig value below must change this pin.
constexpr std::string_view kRigPin =
    "luminumbra.biped.v1:base.eye:1700,90/r150/1800,1200,600/step350/paths2,3/stride3600";

// One preset. Optional entries can be denied by a server restriction.
constexpr std::string_view kProfileHead =
    R"({"schema":"luminumbra.body_profile.v1","id":"player","revision":1,
"rig":{"plan":"biped","authority":")";
constexpr std::string_view kProfileTail = R"("},
"physical":{"mass_g":80000,"media":["ground","water"],"materials":[1]},
"capabilities":["view","biped_gait","swim"],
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
{"id":"buoyancy","module":10,"api":{"major":1,"minor":0},"phase":"motion","writes":["additive"],"queries":1,"optional":true}
]})";

// Bounds one tick of any composed action: the slide cap is 7.5 m/s and the
// jump impulse 5 m/s. Existing velocity and queued impulses are added to it.
constexpr std::int64_t kActionSpeedMmS = 9000;
constexpr std::int64_t kReachMarginMm = 250;

body::RigGeometry GeneratedRig() {
    body::RigGeometry rig;
    rig.plan = body::RigPlan::Biped;
    rig.roles.resize(2);
    rig.roles[0].id = "base";
    rig.roles[1].id = "eye";
    rig.roles[1].parent = 0;
    rig.viewOrigin = {0, 1700000, 90000};
    rig.roles[1].local.position = rig.viewOrigin;
    rig.eyeRoles = {1};
    rig.capabilities = body::kCapView | body::kCapBipedGait | body::kCapSwim;
    rig.envelope = {1800000, 150000, 350000};
    rig.actionPaths = {2, 3};
    for (const int height : {1800, 1200, 600}) {
        body::RigShape shape;
        shape.local.position.y = height * 500;
        shape.dimensions = {150000, height * 500 - 150000, 0};
        rig.stances.push_back({std::to_string(height), {shape}});
    }
    // One left and one right contact per 3.6 m of full-speed walking. Tuning
    // scales it for the other gaits and for slower travel.
    body::RigGaitGroup gait;
    gait.id = "gait.biped";
    gait.stride = 3600000;
    rig.gait.push_back(std::move(gait));
    return rig;
}
} // namespace

std::shared_ptr<const BipedPolicy> CompileBalancedBiped(std::string& error,
                                                        std::string_view server_restriction) {
    auto policy = std::make_shared<BipedPolicy>();
    policy->rig = GeneratedRig();
    const std::string pin = body::Sha256Hex(kRigPin);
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

bool BipedRoster::Add(body::BodyEntry& entry,
                      std::shared_ptr<const BipedPolicy> policy,
                      const body::BodyLoad& load,
                      const body::MediumView& medium,
                      const body::CollisionLease& lease,
                      body::OwnerToken token,
                      const Gather& gather) {
    const auto& key = entry.ledger.state().key;
    // A second registration or a foreign legality callback would be a second writer.
    if (!policy || !policy->profile || !gather || entry.legality || Find(key))
        return false;
    if (m_used == m_seats.size())
        m_seats.push_back(std::make_unique<Seat>());
    Seat& seat = *m_seats[m_used];
    seat.actions.reset();
    seat.policy = std::move(policy);
    seat.set = {};
    body::WorkBudget work;
    if (gather(BipedReach(entry, *seat.policy), seat.set, work) != body::SweepFault::None)
        return false;
    auto& actions = seat.actions.emplace(body::GroundActions{
        {*seat.policy->profile, seat.policy->stances, {load, {}}}, entry, seat.set, work});
    if (actions.Prepare(medium, lease, token) != body::SweepFault::None) {
        seat.actions.reset();
        return false;
    }
    seat.key = key;
    seat.entry = &entry;
    entry.legality = [&actions](const body::LegalityQuery& query) {
        return actions.Legal(query);
    };
    ++m_used;
    return true;
}

body::GroundActions* BipedRoster::Find(const body::BodyKey& key) {
    for (std::size_t i = 0; i < m_used; ++i) {
        auto& seat = *m_seats[i];
        if (seat.key == key)
            return seat.actions ? &*seat.actions : nullptr;
    }
    return nullptr;
}

void BipedRoster::Bind(body::StepHooks& hooks) {
    if (m_used == 0)
        return;
    hooks.decide_modules =
        [this, decide = hooks.decide, other = hooks.decide_modules](
            const body::DecideInput& in, body::BodyState& state, body::Decision& out) {
            if (auto* actions = Find(in.key))
                return actions->Decide(in, state, out);
            if (other)
                return other(in, state, out);
            out = decide ? decide(in) : body::DefaultDecision(in);
            return body::SweepFault::None;
        };
    hooks.candidates = [this, other = hooks.candidates](const body::BodyKey& key,
                                                        const body::BodyState& state,
                                                        body::CandidateSet& set,
                                                        body::WorkBudget& budget) {
        if (auto* actions = Find(key))
            return actions->Candidates(state, set, budget);
        return other ? other(key, state, set, budget) : body::SweepFault::None;
    };
    hooks.posture = [this, other = hooks.posture](const body::DecideInput& in,
                                                  body::BodyState& state,
                                                  body::SweepShapeSet& shapes,
                                                  const body::CandidateSet& candidates,
                                                  body::WorkBudget& budget) {
        if (auto* actions = Find(in.key))
            return actions->Posture(in, state, shapes, candidates, budget);
        return other ? other(in, state, shapes, candidates, budget) : body::SweepFault::None;
    };
}

void BipedRoster::End() {
    for (std::size_t i = 0; i < m_used; ++i) {
        Seat& seat = *m_seats[i];
        seat.entry->legality = {};
        seat.entry = nullptr;
        seat.actions.reset();
        seat.policy.reset();
    }
    m_used = 0;
}

} // namespace luminumbra::game
