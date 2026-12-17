#pragma once

#include "animation/ActionPose.h"
#include "body/RoleContacts.h"
#include "game/BodyCustody.h"

#include <algorithm>

namespace luminumbra::game {
using body::EffectInput;
using body::MeleeEquipment;
using body::MeleeReport;

// Pure policy. Return false to refuse the entire transaction. Only published
// impacts leave the adapter, including on retry and owner reconciliation.
class BodyEffects {
public:
    virtual ~BodyEffects() = default;
    [[nodiscard]] virtual body::MeleeRules Rules() const;
    [[nodiscard]] virtual bool Evaluate(const EffectInput& input, body::BodyImpact& out) const;
};

inline body::MeleeRules BodyEffects::Rules() const {
    return {300, 500, {1, 3, 5}, {4, 5, 3, 1, 2}};
}

inline bool BodyEffects::Evaluate(const EffectInput& in, body::BodyImpact& out) const {
    using namespace body;
    const auto& c = in.contact;
    if (!in.mass_g || c.item > ItemRegion::Tip || c.closing_mm_s < 0 ||
        (c.layer != ContactLayer::World && !in.target_mass_g))
        return false;
    out = {};
    out.contact = c;
    out.defense = in.defense;
    const auto speed = std::min(20000, c.closing_mm_s);
    const auto mass = std::min(4000u, in.mass_g);
    const auto momentum = static_cast<std::int64_t>(speed) * mass;
    const bool hurt = c.layer == ContactLayer::Hurt;
    const auto weight = c.region == 1 ? 150 : c.region == 2 ? 75 : 100;
    const auto protection = in.protected_body ? 50 : 100;
    const auto energy = c.reduced ? 50 : 100;
    const bool charge = in.braced && c.item == ItemRegion::Tip && speed >= 8000;
    const auto factor = static_cast<std::int64_t>(weight) * protection * energy;
    const auto severity = std::min<std::int64_t>(kRigUnit, RoundDiv(momentum * factor, 20'000'000));
    out.severity = static_cast<std::uint16_t>(RoundDiv(severity * 65535, kRigUnit));
    out.hold = severity >= 600000 ? 2 : 1;
    if (hurt && speed) {
        constexpr std::array<int, 3> damage{100, 70, 125};
        const auto base = charge ? 175 : damage[static_cast<std::size_t>(c.item)];
        out.damage =
            static_cast<std::uint16_t>(RoundDiv(base * factor * speed, 10'000LL * kRigUnit));
        if (severity >= 900000) {
            out.reaction = Reaction::Knockdown;
            out.duration = static_cast<std::uint8_t>(ActionDuration(GroundAction::Downed));
        } else if (severity >= 600000) {
            out.reaction = Reaction::Stagger;
            out.duration = 8;
        } else {
            out.reaction = Reaction::Flinch;
            out.duration = 3;
        }
        out.leg_injury = c.region == 2 && out.damage >= 30;
    } else if ((c.layer == ContactLayer::Guard || c.layer == ContactLayer::Shield) &&
               in.defense != Defense::Open) {
        const bool parry = in.defense == Defense::Perfect || in.defense == Defense::Parry;
        out.guard_cost = parry ? 100 : c.layer == ContactLayer::Shield ? 200 : 400;
        if (in.stamina < out.guard_cost) {
            out.defense = Defense::Broken;
            out.reaction = Reaction::Stagger;
            out.duration = 8;
        }
    }
    for (std::size_t i = 0; i < 3; ++i) {
        const auto n = c.hit.normal[i];
        if (!hurt)
            out.recoil_mm_s[i] = static_cast<int>(RoundDiv(n * (c.glance ? 120 : 480), kQ15One));
        if (c.layer != ContactLayer::World) {
            const auto push =
                std::min<std::int64_t>(2000, RoundDiv(momentum * energy, 100LL * in.target_mass_g));
            out.impulse_mm_s[i] = static_cast<int>(RoundDiv(-n * push, kQ15One));
        }
    }
    return true;
}

// Explicit fixture, never installed on a live host. The A6.1 transaction
// still owns claims, socket placement, release and the ground store.
[[nodiscard]] inline body::BodyStepResult StepMelee(body::BodyRegistry& registry,
                                                    std::uint64_t tick,
                                                    const CustodyInputs& inputs,
                                                    BodyCustody& custody,
                                                    const BodyEffects& effects,
                                                    std::span<const MeleeEquipment> equipment,
                                                    MeleeReport& report) {
    body::MeleeHooks hooks;
    hooks.rules = effects.Rules();
    hooks.evaluate = [&](const EffectInput& input, body::BodyImpact& impact) {
        return effects.Evaluate(input, impact);
    };
    hooks.step = [&](const body::CarryActions& actions, body::CustodyReport& trace) {
        auto staged = inputs;
        staged.actions = &actions;
        return StepCustody(registry, tick, staged, custody, trace);
    };
    return body::ResolveMelee(registry, tick, inputs, custody, hooks, equipment, report);
}
} // namespace luminumbra::game
