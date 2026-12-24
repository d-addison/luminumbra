#pragma once

// What the player of a visited world asks its host for: where the request points, and what the
// answer says to the player.

#include "luminumbra_common/world/SessionAction.h"

#include <optional>
#include <string>
#include <string_view>

namespace Luminumbra::Systems {
class SHIELD_WorldSystem;
}

namespace Luminumbra::Client {

struct VisitRequest {
    Vec3 aim{0.0f};
    std::uint32_t subject = 0;
};
// The place in front of the eye, in the visited world as this process has it. `species` counts only
// for planting. Nothing when the hands have no other item to equip.
[[nodiscard]] std::optional<VisitRequest> AimVisitAction(world::SessionActionKind kind,
                                                         const Systems::SHIELD_WorldSystem& terrain,
                                                         const world::GroundObjectStore& items,
                                                         const Vec3& eye,
                                                         const Vec3& front,
                                                         std::string_view species,
                                                         const world::SessionHands* hands);

// One line for the player. Empty when a finished action speaks for itself.
[[nodiscard]] std::string VisitActionText(world::SessionActionKind kind,
                                          world::SessionActionResult result,
                                          const world::SessionHands& hands);

} // namespace Luminumbra::Client
