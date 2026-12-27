#pragma once

// Game-side adapter for the creature brain and the session's publication pass.
// The common input producer only receives a velocity, an inert flag and the
// optional host route. It has no dependency on ecology or survival components.
#include "../body/BodyNavigation.h"
#include "../body/BodyStep.h"
#include "../components/ScavengerComponent.h"
#include "../components/ThirstComponents.h"
#include "BodyWish.h"
#include "CreatureBrain.h"
#include "CreatureTickAdmission.h"

#include <algorithm>

namespace luminumbra::ai {

namespace Comp = ::Luminumbra::Components;

inline void BlendCreatureSurvivalWishes(entt::registry& registry,
                                        const CreatureTickAdmission* admission) {
    // The arbiter has already chosen Drink. Use the refreshed water direction
    // once, then add any scavenging pull before either motion host reads it.
    auto sv = registry.view<Comp::CreatureComponent>();
    for (auto e : sv) {
        if (admission && !admission->Allows(e)) {
            continue;
        }
        auto& cr = sv.get<Comp::CreatureComponent>(e);
        if (cr.eaten && registry.all_of<BodyWishSource>(e))
            continue;
        if (const auto* threat = registry.try_get<Comp::CreatureThreatComponent>(e);
            threat && threat->steers)
            continue;
        if (cr.last_action == static_cast<int>(CreatureAction::Drink)) {
            if (const auto* th = registry.try_get<Comp::ThirstComponent>(e)) {
                cr.wish_x += th->wish_x;
                cr.wish_z += th->wish_z;
            }
        }
        if (const auto* scv = registry.try_get<Comp::ScavengerComponent>(e)) {
            cr.wish_x += scv->wish_x;
            cr.wish_z += scv->wish_z;
        }
    }
}

// Called in body-key order after all wish modifiers and eligibility checks. The wish is an adult
// velocity; `speed_scale` is the stage speed (1 when growth is not simulated).
[[nodiscard]] inline bool SubmitCreatureIntent(entt::registry& registry,
                                               entt::entity e,
                                               body::BodyEntry& entry,
                                               float speed_scale = 1.0f) {
    auto* source = registry.try_get<BodyWishSource>(e);
    if (!source || !source->profile)
        return true;
    const auto* creature = registry.try_get<Comp::CreatureComponent>(e);
    if (!creature) {
        source->status = WishStatus::InvalidProfile;
        return false;
    }
    return SubmitBodyWish(*source,
                          creature->wish_x * speed_scale,
                          creature->wish_z * speed_scale,
                          creature->eaten,
                          registry.try_get<body::NavigationFollower>(e),
                          entry);
}

inline void MirrorCreatureStamina(entt::registry& registry,
                                  entt::entity e,
                                  const body::BodyPublication& publication) {
    auto* source = registry.try_get<BodyWishSource>(e);
    if (!source || source->key != publication.key || source->mirrored_tick >= publication.tick)
        return;
    if (auto* creature = registry.try_get<Comp::CreatureComponent>(e)) {
        // The biped pool is 100 points in hundredths. The ecology view is [0,1].
        creature->stamina =
            std::min(1.0f, static_cast<float>(publication.state.stamina) / 10000.0f);
        source->mirrored_tick = publication.tick;
        ++source->mirrors;
    }
}

} // namespace luminumbra::ai
