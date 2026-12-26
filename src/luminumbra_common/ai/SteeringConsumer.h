#pragma once

//  the STEERING CONSUMER — blends the  bias systems' outputs into the creature wish
// velocity before the physics bridge applies it. This is the INTEGRATION layer between the bias
// producers (PredatorPackSystem / MigrationSystem / TerritorySystem, which run in slot 7 and
// write their component each tick) and the locomotion (which reads CreatureComponent.wish_x/z).
//
// Extracted from GameSession::TickSimulation so it is UNIT-TESTABLE on its own (a producer's
// per-system test can't catch a consumer that mis-reads the producer's output -- e.g. treating a
// unit STEER DIRECTION as a world POINT). Each creature only writes its OWN wish, so the result
// is independent of traversal order; pure registry mutation, run==replay, gated by the optional
// components (no component -> untouched).

#include <entt/entt.hpp>

#include "../components/CoreComponents.h"
#include "../components/CreatureComponents.h"
#include "../components/InstinctComponents.h"
#include "../components/MigratoryComponents.h"
#include "../components/PackHunterComponents.h"
#include "../components/TerritoryComponents.h"
#include "CreatureTickAdmission.h"

namespace luminumbra::ai {

namespace Comp = ::Luminumbra::Components;

// Select the executor's already flocked wish before mate seeking, pack,
// migration, territory and survival modify it. A missing executor means
// hold, even if an old intent component survives a profile change.
inline void SelectInstinctWish(const entt::registry& registry,
                               entt::entity e,
                               Comp::CreatureComponent& creature) {
    creature.wish_x = 0.0f;
    creature.wish_z = 0.0f;
    if (registry.all_of<Comp::ActionPlanComponent, Comp::LocomotionProfile>(e)) {
        if (const auto* intent = registry.try_get<Comp::LocomotionIntentComponent>(e)) {
            creature.wish_x = intent->wish_xz.x;
            creature.wish_z = intent->wish_xz.y;
        }
    }
}

struct SteeringConsumerStats {
    int packed = 0;   // predators steered by a pack flank direction
    int migrated = 0; // creatures given a migration drift
    int homed = 0;    // creatures given a territory homing bias
};

inline SteeringConsumerStats
RunSteeringConsumerOnTick(entt::registry& reg, const CreatureTickAdmission* admission = nullptr) {
    SteeringConsumerStats stats;
    auto sv = reg.view<Comp::CreatureComponent, Comp::TransformComponent>();
    for (auto e : sv) {
        if (admission && !admission->Allows(e)) {
            continue;
        }
        auto& cr = sv.get<Comp::CreatureComponent>(e);
        if (cr.eaten)
            continue; // a carcass is inert
        // Neither the pack nor the home range turns an animal that runs from a hit.
        if (const auto* wound = reg.try_get<Comp::CreatureWoundComponent>(e); wound && wound->flees)
            continue;
        if (const auto* threat = reg.try_get<Comp::CreatureThreatComponent>(e);
            threat && threat->steers)
            continue;

        // Pack flanking OVERRIDES the predator's wish with its flank-steer DIRECTION.
        // PackHunterComponent.coord_x/z is a UNIT vector toward the flank approach point (NOT a
        // world position), so it is used directly as the heading.
        if (cr.is_predator) {
            if (auto* pk = reg.try_get<Comp::PackHunterComponent>(e);
                pk && pk->in_pack && (pk->coord_x != 0.0f || pk->coord_z != 0.0f)) {
                const float sp = cr.move_speed * 1.5f;
                cr.wish_x = pk->coord_x * sp;
                cr.wish_z = pk->coord_z * sp;
                ++stats.packed;
            }
        }
        // Migration + territory ADD a gentle drift on top (their wishes are velocity-ish vectors).
        if (auto* mig = reg.try_get<Comp::MigratoryComponent>(e)) {
            cr.wish_x += mig->wish_x;
            cr.wish_z += mig->wish_z;
            ++stats.migrated;
        }
        if (auto* tb = reg.try_get<Comp::TerritoryBiasComponent>(e)) {
            cr.wish_x += tb->wish_x;
            cr.wish_z += tb->wish_z;
            ++stats.homed;
        }
    }
    return stats;
}

} // namespace luminumbra::ai
