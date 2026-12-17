#pragma once

// Read-only capability and route queries over an explicitly supplied, frozen
// grid. A link is evidence for planning only. Even on arrival, only the host's
// ordinary intent legality and sweep stages can grant and execute a request.

#include "../ai/AStarGrid.h"
#include "BodyProfile.h"
#include "BodySweep.h"

#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace luminumbra::body {

inline constexpr std::uint32_t kNavigationCells = kViewColumnBudget * kColumnCells * kColumnCells;
inline constexpr std::uint32_t kNavigationLinks = 8 * kNavigationCells;

enum class TravelMode : std::uint8_t {
    Walk,
    Jump,
    Traverse,
    Swim
};

enum class RouteReason : std::uint8_t {
    None,
    Invalid,
    Budget,
    Blocked,
    Clearance,
    Reach,
    Step,
    Slope,
    Support,
    Medium,
    Depth,
    Load,
    Injury,
    Disabled,
    Stamina,
    Cost,
    NoPath,
    PolicyChanged,
    GeometryChanged,
    OffRoute,
};

// Requirements measured for one directed corridor, including its far landing.
// Walking edges must be adjacent. Other modes can cross a gap explicitly.
struct NavigationLink {
    std::uint32_t id = 0;
    ai::GridCoord from;
    ai::GridCoord to;
    TravelMode mode = TravelMode::Walk;
    std::int32_t clearance_mm = 0;
    std::int32_t width_mm = 0;
    std::int32_t rise_mm = 0;
    std::int32_t reach_mm = 0;
    std::int32_t slope_mdeg = 0;
    BodyMedium medium = kMediumGround;
    std::int32_t depth_mm = 0;
    bool takeoff = false;
    bool landing = false;
    std::int32_t max_load_g = std::numeric_limits<std::int32_t>::max();
    bool requires_sound_legs = false;
    std::uint16_t stamina = 0;
    std::uint32_t cost = 0;
    friend bool operator==(const NavigationLink&, const NavigationLink&) = default;
};

struct NavigationMap {
    ai::NavGrid grid;
    std::uint64_t generation = 0;
    std::vector<NavigationLink> links;
};

// Current effective modifiers supplied by the host. Load includes attached
// mass. A policy revision covers equipment and module changes within a profile.
struct NavigationLimits {
    std::uint64_t policy_revision = 0;
    std::int32_t load_g = 0;
    bool injured = false;
    std::int32_t reach_mm = 0;
    std::int32_t depth_mm = 0;
    std::int32_t slope_mdeg = 45000;
    std::uint32_t max_link_cost = std::numeric_limits<std::uint32_t>::max();
    bool jump_enabled = true;
    bool traversal_enabled = true;
    friend bool operator==(const NavigationLimits&, const NavigationLimits&) = default;
};

struct NavigationQuery {
    const BodyProfile& profile;
    const NavigationLimits& limits;
    std::uint16_t stamina;
};

[[nodiscard]] RouteReason
CheckLink(const NavigationQuery& query, const ai::NavGrid& grid, const NavigationLink& link);

struct NavigationRoute {
    std::string authority;
    NavigationLimits limits;
    std::uint64_t generation = 0;
    ai::GridCoord goal;
    std::vector<NavigationLink> path;
    std::size_t next = 0;
    std::uint64_t cost = 0;
    WorkCounter links;
    RouteReason reason = RouteReason::NoPath;
};

// Optional host binding. The map provider supplies the last observed cell
// and current measurements. The route never moves the actor to a waypoint.
struct NavigationFollower {
    std::shared_ptr<const NavigationMap> map;
    NavigationLimits limits;
    ai::GridCoord current;
    NavigationRoute route;
    RouteReason replan = RouteReason::None;
    std::uint32_t requested_link = 0;
    std::uint32_t requested_sequence = 0;
};

[[nodiscard]] NavigationRoute PlanRoute(const NavigationQuery& query,
                                        const NavigationMap& map,
                                        ai::GridCoord start,
                                        ai::GridCoord goal);

// Revalidate at the observed waypoint. On invalidation replace the route
// from here, report why and return no link until the replacement is checked.
[[nodiscard]] RouteReason RecheckRoute(const NavigationQuery& query,
                                       const NavigationMap& map,
                                       ai::GridCoord current,
                                       NavigationRoute& route);

} // namespace luminumbra::body
