#pragma once

#include "body/BipedStep.h"
#include "game/BodyEffects.h"
#include "game/BodyItemProfile.h"

#include <stdexcept>

namespace luminumbra::game {

struct BipedRoster : body::BipedPolicy {
    ItemCatalogue items;
    std::shared_ptr<const body::AimItem> item;
};

// Game policy is immutable. No item catalogue or game effects in the solver.
[[nodiscard]] inline const BipedRoster& Bipeds() {
    static const auto policy = [] {
        BipedRoster out{CompileBipedPolicy(), {}, {}};
        auto& plan = out.spawn;
        std::string reason;
        if (!ItemCatalogue::parse(
                "{\"schema\":\"luminumbra.game.items.v1\",\"items\":[{\"id\":\"marker\","
                "\"despawn_after\":900,\"payload\":42}]}\n",
                out.items,
                reason))
            throw std::logic_error(reason);
        out.item = CompileBodyItemProfile(
            {ItemTypeId("marker"), {0, {}, 2000, 80000000}, 1}, out.items, *plan.profile, out.rig);
        if (!out.item)
            throw std::logic_error("Invalid biped grip or sight");
        plan.item_digest = out.item->digest;

        return out;
    }();
    return policy;
}

struct BipedFrame {
    body::BipedFrame motion;
    std::vector<body::HeldContinuation>& custody;
    Luminumbra::world::GroundObjectStore& ground;
    std::uint64_t seed;
};

namespace biped_detail {
using namespace body;
// A custody transaction owns the common step whenever a participant handles
// a game item. Gather the union in owner order, refusing an incomplete group
// before a claim can change a store or consume an edge.
inline bool
NeedsCustody(const BodyRegistry& registry, const BipedFrame& frame, std::uint64_t tick) {
    if (!frame.custody.empty())
        return true;
    for (const auto& entry : registry.entries()) {
        const auto& commands = entry.ledger.pending_commands();
        const auto current = commands.find(tick);
        if (current == commands.end())
            continue;
        for (const auto& edge : current->second.edges)
            if (edge.verb_namespace == verbs::kHandling && edge.verb == verbs::kGrab && edge.target)
                return true;
    }
    return false;
}

inline BodyStepResult StepEquipped(BodyRegistry& registry,
                                   std::uint64_t tick,
                                   const BipedFrame& frame,
                                   const CandidateSet& scene) {
    const auto& policy = Bipeds();
    const auto& profile = *policy.spawn.profile;
    BodyCustody custody;
    custody.ground = frame.ground;
    for (const auto& held : frame.custody) {
        custody.objects.push_back(held.object);
        if (held.retained)
            custody.retained.emplace(held.retained->id, *held.retained);
    }
    std::vector<MeleeEquipment> equipment;
    for (auto key : frame.motion.owners) {
        const auto& entry = *registry.Find(key);
        equipment.push_back({.owner = key});
        const auto& commands = entry.ledger.pending_commands();
        const auto current = commands.find(tick);
        if (current == commands.end())
            continue;
        for (const auto& edge : current->second.edges) {
            if (edge.verb_namespace != verbs::kHandling || edge.verb != verbs::kGrab ||
                !edge.target || edge.target->kind != BodyKind::Other ||
                edge.target->generation != 1 || custody.Find(*edge.target))
                continue;
            const auto* ground = frame.ground.find(edge.target->id);
            if (ground && ground->type == policy.item->type) {
                CarryObject object;
                object.key = *edge.target;
                object.type = ground->type;
                object.grip = policy.item->grip;
                custody.objects.push_back(object);
            }
        }
    }
    CustodyInputs inputs{{profile, policy.rig, policy.stances, {}, scene.view(), {}, {}},
                         policy.items};
    const AimInputs aim{*policy.item, frame.seed};
    AimPass pass(profile, aim);
    inputs.handling = [&](const auto& input, const auto* item, auto& modules) {
        return pass.Decide(input, item, modules);
    };
    inputs.response =
        [&](auto& state, auto& hands, const auto* item, const auto& obstacles, auto& trace) {
            return pass.Resolve(state, hands, item, obstacles, trace);
        };
    MeleeReport report;
    auto result = StepMelee(registry, tick, inputs, custody, BodyEffects{}, equipment, report);
    if (result.status != StepStatus::Published)
        return result;
    std::vector<HeldContinuation> retained;
    for (const auto& object : custody.objects) {
        if (!object.parent.valid() && !object.in_flight)
            continue;
        HeldContinuation record{object, {}};
        if (auto held = custody.retained.find(object.key.id); held != custody.retained.end())
            record.retained = held->second;
        retained.push_back(record);
    }
    frame.ground = std::move(custody.ground);
    frame.custody = std::move(retained);
    return result;
}

} // namespace biped_detail

[[nodiscard]] inline body::BodyStepResult StepBipeds(body::BodyRegistry& registry,
                                                     std::uint64_t tick,
                                                     body::StepHooks hooks,
                                                     const BipedFrame& frame) {
    body::EquippedStep equipped;
    if (biped_detail::NeedsCustody(registry, frame, tick))
        equipped = [&](const auto& scene) {
            return biped_detail::StepEquipped(registry, tick, frame, scene);
        };
    return StepBipedMotion(Bipeds(), registry, tick, std::move(hooks), frame.motion, equipped);
}
} // namespace luminumbra::game
