#pragma once

#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/CreatureComponents.h"
#include "luminumbra_common/components/MortalComponents.h"
#include "luminumbra_common/components/SimulationIdentityComponent.h"
#include "luminumbra_common/world/GameSession.h"

namespace Luminumbra::TestSupport {
inline entt::entity Hunter(world::GameSession& session,
                           const luminumbra::game::CreatureStrike& strike) {
    auto& ledger = const_cast<world::ActiveRegionLedger&>(session.GetActiveRegionLedger());
    if (strike.creature >= ledger.next_persistent_id()) {
        (void)ledger.reserve_persistent_ids(strike.creature + 1);
    }
    auto& registry = session.GetRegistry();
    const auto e = registry.create();
    registry.emplace<Components::SimulationIdentityComponent>(e).id = strike.creature;
    auto& hunter = registry.emplace<Components::CreatureComponent>(e);
    hunter.species_id = Components::CreatureSpeciesId16("gloomstalker");
    hunter.is_predator = true;
    hunter.move_speed = 0;
    const auto& p = strike.from_mm;
    registry.emplace<Components::TransformComponent>(e).position =
        glm::dvec3(p[0], p[1], p[2]) / 1000.0;
    return e;
}

// A one-shot visitor. The world judges the contact at submission.
inline bool VisitAndStrike(world::GameSession& session,
                           const luminumbra::game::CreatureStrike& strike) {
    const auto e = Hunter(session, strike);
    const bool admitted = session.StrikeAvatar(strike);
    session.GetRegistry().destroy(e);
    return admitted;
}
} // namespace Luminumbra::TestSupport
