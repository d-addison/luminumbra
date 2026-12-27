#pragma once

// Using loose props: which one the player looks at, where a held one goes and the prompt
// that says so. A player alone in a world sends the commands of world::LooseProps, a visitor
// sends the same aim to the host. Either way the simulation checks reach and ownership.

#include "luminumbra_common/world/LooseProps.h"

#include <cstdint>
#include <functional>
#include <glm/glm.hpp>
#include <optional>
#include <string>
#include <string_view>

namespace Luminumbra::world {
class GameSession;
}

namespace Luminumbra::Client::App {

inline constexpr double kPropSightMetres = 3.4;
inline constexpr double kPropStrikeMetres = 1.45; // from the eyes to what an arm hits

enum class PropVerb : std::uint8_t {
    PickUp,
    Release,
    Strike,
};

struct PropSight {
    std::uint64_t id = 0;
    double distance = 0; // along the view
    glm::dvec3 aim{0.0}; // the prop's centre, which means this prop to the host
};

// The first prop that the view ray meets. `skip` is a prop that does not count.
[[nodiscard]] std::optional<PropSight> PropInSight(const world::LooseProps& props,
                                                   const glm::dvec3& eye,
                                                   const glm::dvec3& front,
                                                   double reach = kPropSightMetres,
                                                   std::uint64_t skip = 0);

using PropGroundHeight = std::function<double(double x, double z)>;

// Where to set the held prop down: on the prop or the ground in sight when that is near,
// otherwise on the ground an arm's length ahead.
[[nodiscard]] glm::dvec3 PropSetDownAim(const world::LooseProps& props,
                                        std::uint64_t held,
                                        const PropGroundHeight& ground,
                                        const glm::dvec3& eye,
                                        const glm::dvec3& front);
// Where to throw it: ahead, never below the ground.
[[nodiscard]] glm::dvec3
PropThrowAim(const PropGroundHeight& ground, const glm::dvec3& eye, const glm::dvec3& front);

// The command for the player's own world, such as "prop.pick_up 1.000 2.000 3.000".
[[nodiscard]] std::string PropCommand(PropVerb verb, const glm::dvec3& aim);

// The avatar body of a player who is alone in a world. 0 when nobody or somebody else is.
[[nodiscard]] std::uint64_t LoneAvatar(const world::GameSession& session);
// True when the avatar body with this id is dead or waiting for its absent player.
[[nodiscard]] bool AvatarIsDown(const world::GameSession& session, std::uint64_t body);

// The labels of the keys. An empty one is not offered.
struct PropKeys {
    std::string take{};
    std::string toss{};
    std::string strike{};
};
// Inner RML of the prompt. Empty when there is nothing to do.
[[nodiscard]] std::string PropPrompt(const world::LooseProps& props,
                                     const std::optional<world::LooseProp>& held,
                                     const std::optional<PropSight>& sight,
                                     const PropKeys& keys);

} // namespace Luminumbra::Client::App
