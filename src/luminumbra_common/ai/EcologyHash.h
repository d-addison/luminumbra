#pragma once

#include "CreaturePersistence.h"

#include <string>

#include <entt/entt.hpp>

#include "components/CreatureComponents.h"
#include "persistence/WorldPersistenceRoundtrip.h"

namespace luminumbra::ai {

// The empty slot is neutral for new worlds. The projection checks participant
// identities before hashing, including references across the two rosters.
inline std::string ComputeEcologySubHash(const entt::registry& registry) {
    const auto bytes = BuildEcologyProjection(registry);
    return bytes.empty() ? std::string{} : ::Luminumbra::Persistence::StableChecksum(bytes);
}

} // namespace luminumbra::ai
