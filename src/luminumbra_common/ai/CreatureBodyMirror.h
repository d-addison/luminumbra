#pragma once

// Keeps the durable body of a live creature equal to the parts that still move it.
//
// Until the common body step can drive a creature (lane A8.3), the physics avatar moves a
// full creature and the coarse step moves a distant one. The body never moves by itself: it
// follows them, carries the simulation tier, and is what saves and hashes contain.

#include "ai/CreatureBodyCodec.h"
#include "ai/LifeStage.h"

#include <entt/entity/fwd.hpp>

#include <cstddef>
#include <span>
#include <vector>

namespace luminumbra::ai {

// Gives a physics-controlled persistent creature its body on the first call, and copies its
// current state on every call. `region_runs` is false while its region is frozen: the body
// is then suspended. Any other creature has no body afterwards. Throws
// std::invalid_argument for a creature whose state no body can hold.
void MirrorCreatureBody(entt::registry& registry,
                        entt::entity entity,
                        bool region_runs,
                        const GrowthPose& pose = {});

struct CreatureOwnerCandidate {
    entt::entity entity;
    double distance_m = 0; // to the nearest player
};

// Which of these creatures get one of the free full-simulation owners. All candidates are
// near enough for full simulation. Follows PlanCreatureTiers: those in the air, then those
// that hunt or flee, then the nearest in steps of 8 m, then the lowest identity. A creature that
// needs no owner is always included. The result does not depend on the input order.
[[nodiscard]] std::vector<entt::entity>
PlanCreatureOwners(const entt::registry& registry,
                   std::span<const CreatureOwnerCandidate> candidates,
                   std::size_t free_owners);

} // namespace luminumbra::ai
