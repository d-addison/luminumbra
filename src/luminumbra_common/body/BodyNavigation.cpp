#include "BodyNavigation.h"

#include <algorithm>
#include <map>

namespace luminumbra::body {
namespace {

bool WithinBudget(const NavigationMap& map) {
    return static_cast<std::uint64_t>(map.grid.width()) *
                   static_cast<std::uint64_t>(map.grid.height()) <=
               kNavigationCells &&
           map.links.size() <= kNavigationLinks;
}

bool Supports(const BodyProfile& profile, std::uint8_t verb) {
    BodyEdge edge;
    edge.verb_namespace = verbs::kCore;
    edge.verb = verb;
    return profile.verbs.Supports(edge);
}

RouteReason ValidateNext(const NavigationQuery& query,
                         const NavigationMap& map,
                         ai::GridCoord current,
                         const NavigationRoute& route) {
    if (!WithinBudget(map))
        return RouteReason::Budget;
    if (map.generation != route.generation)
        return RouteReason::GeometryChanged;
    if (route.limits.load_g != query.limits.load_g)
        return RouteReason::Load;
    if (route.limits.injured != query.limits.injured)
        return RouteReason::Injury;
    if (route.authority != query.profile.authority_sha256 || route.limits != query.limits)
        return RouteReason::PolicyChanged;
    if (route.reason != RouteReason::None)
        return route.reason;
    if (route.next >= route.path.size())
        return current == route.goal ? RouteReason::None : RouteReason::OffRoute;

    const auto& expected = route.path[route.next];
    if (current != expected.from)
        return RouteReason::OffRoute;
    const NavigationLink* found = nullptr;
    for (const auto& link : map.links) {
        if (link.id == expected.id) {
            if (found)
                return RouteReason::Invalid;
            found = &link;
        }
    }
    if (!found)
        return RouteReason::Blocked;
    const auto reason = CheckLink(query, map.grid, *found);
    if (reason != RouteReason::None)
        return reason;
    return expected == *found ? RouteReason::None : RouteReason::GeometryChanged;
}

} // namespace

RouteReason
CheckLink(const NavigationQuery& query, const ai::NavGrid& grid, const NavigationLink& link) {
    const auto& profile = query.profile;
    const auto& physical = profile.physical;
    const auto& limits = query.limits;
    if (link.id == 0 || link.from == link.to || link.reach_mm < 0 || link.depth_mm < 0 ||
        link.slope_mdeg < 0 || link.slope_mdeg > 90000 || limits.load_g < 0 ||
        limits.slope_mdeg < 0 || limits.slope_mdeg > 90000 || limits.reach_mm < 0 ||
        limits.depth_mm < 0 || physical.radius_mm <= 0 || physical.height_mm <= 0 ||
        profile.plan != RigPlan::Biped || link.max_load_g < 0)
        return RouteReason::Invalid;
    if (!grid.walkable(link.from.x, link.from.z) || !grid.walkable(link.to.x, link.to.z))
        return RouteReason::Blocked;
    if (link.clearance_mm < physical.height_mm || link.width_mm < 2LL * physical.radius_mm)
        return RouteReason::Clearance;
    if (link.reach_mm > limits.reach_mm)
        return RouteReason::Reach;
    if (link.slope_mdeg > limits.slope_mdeg)
        return RouteReason::Slope;
    if (link.medium != kMediumGround && link.medium != kMediumWater)
        return RouteReason::Medium;
    if (!(physical.media & link.medium))
        return RouteReason::Medium;
    if (link.depth_mm > limits.depth_mm)
        return RouteReason::Depth;
    if (limits.load_g > link.max_load_g)
        return RouteReason::Load;
    if (limits.injured && link.requires_sound_legs)
        return RouteReason::Injury;
    if (link.mode != TravelMode::Swim) {
        if (!link.takeoff || !link.landing)
            return RouteReason::Support;
        if (!(profile.capabilities & kCapBipedGait))
            return RouteReason::Disabled;
    }
    switch (link.mode) {
        case TravelMode::Walk:
            if (!grid.adjacent(link.from, link.to))
                return RouteReason::Blocked;
            if (link.rise_mm > physical.step_mm ||
                -static_cast<std::int64_t>(link.rise_mm) > physical.step_mm)
                return RouteReason::Step;
            break;
        case TravelMode::Jump:
            if (!limits.jump_enabled || !Supports(profile, verbs::kJump))
                return RouteReason::Disabled;
            break;
        case TravelMode::Traverse:
            if (!limits.traversal_enabled || !Supports(profile, verbs::kTraverse))
                return RouteReason::Disabled;
            break;
        case TravelMode::Swim:
            if (link.medium != kMediumWater || !(profile.capabilities & kCapSwim))
                return RouteReason::Disabled;
            break;
        default:
            return RouteReason::Invalid;
    }
    if (link.stamina > query.stamina)
        return RouteReason::Stamina;
    if (link.cost == 0 || link.cost > limits.max_link_cost)
        return RouteReason::Cost;
    return RouteReason::None;
}

NavigationRoute PlanRoute(const NavigationQuery& query,
                          const NavigationMap& map,
                          ai::GridCoord start,
                          ai::GridCoord goal) {
    NavigationRoute route;
    route.goal = goal;
    route.generation = map.generation;
    route.limits = query.limits;
    route.authority = query.profile.authority_sha256;
    route.links.attempted = static_cast<std::uint32_t>(
        std::min<std::size_t>(map.links.size(), std::numeric_limits<std::uint32_t>::max()));
    if (!WithinBudget(map)) {
        route.links.rejected = route.links.attempted;
        route.reason = RouteReason::Budget;
        return route;
    }

    // Visit in stable ID order, even when several blocked edges could
    // explain an unreachable destination. Reject ambiguous IDs as a unit.
    std::map<std::uint32_t, const NavigationLink*> by_id;
    for (const auto& link : map.links) {
        if (link.id == 0 || !by_id.emplace(link.id, &link).second) {
            route.links.rejected = route.links.attempted;
            route.reason = RouteReason::Invalid;
            return route;
        }
    }
    ai::GridRoutes edges;
    for (const auto& [id, link] : by_id) {
        const auto reason = CheckLink(query, map.grid, *link);
        if (reason != RouteReason::None) {
            ++route.links.rejected;
            if (route.reason == RouteReason::NoPath && link->from == start)
                route.reason = reason;
            continue;
        }
        ++route.links.accepted;
        auto& best = edges[link->from][link->to];
        const ai::GridArc candidate{link->cost, id};
        if (best.id == 0 || candidate < best)
            best = candidate;
    }
    route.links.peak = route.links.accepted;
    const auto cells = ai::FindPath(map.grid, start, goal, &edges);
    if (cells.empty())
        return route;
    route.reason = RouteReason::None;
    for (std::size_t i = 1; i < cells.size(); ++i) {
        const auto& arc = edges.at(cells[i - 1]).at(cells[i]);
        route.path.push_back(*by_id.at(arc.id));
        route.cost += arc.cost;
    }
    return route;
}

RouteReason RecheckRoute(const NavigationQuery& query,
                         const NavigationMap& map,
                         ai::GridCoord current,
                         NavigationRoute& route) {
    if (route.next < route.path.size() && route.path[route.next].to == current)
        ++route.next;
    const auto reason = ValidateNext(query, map, current, route);
    if (reason != RouteReason::None) {
        const auto peak = route.links.peak;
        route = PlanRoute(query, map, current, route.goal);
        route.links.peak = std::max(peak, route.links.peak);
    }
    return reason;
}

} // namespace luminumbra::body
