#include "CaveRoute.h"
#include "core/IntegerPrimitives.h"

#include <nlohmann/json.hpp>

#include <array>
#include <cstddef>
#include <string>

namespace Luminumbra::World {
namespace {
using Json = nlohmann::json;

auto Triple(Vec3 v) {
    return std::array{v.x, v.y, v.z};
}

Json Frames(const CaveRoute& route) {
    Json frames = Json::array();
    for (const auto& socket : route.sockets) {
        const Vec3 origin = socket.floor - Vec3(route.origin);
        const auto x = glm::normalize(glm::cross(socket.normal, Vec3(0, 0, 1)));
        const auto z = glm::cross(x, socket.normal);
        frames.push_back(
            {{"id", frames.size()},
             {"origin_m", Triple(origin)},
             {"x", Triple(x)},
             {"y", Triple(socket.normal)},
             {"z", Triple(z)},
             {"free_capsule_base_m",
              Triple({origin.x, socket.feet_y - static_cast<float>(route.origin.y), origin.z})}});
    }
    return frames;
}

Json Envelope(const CaveRoute& route) {
    Json points = Json::array();
    const auto add = [&](const CaveNode& node, float y) {
        points.push_back(Triple(Vec3(node.floor.x, y, node.floor.z) - Vec3(route.origin)));
    };
    if (!route.nodes.empty())
        add(route.nodes.front(), route.nodes.front().feet_y);
    for (std::size_t i = 0; i < route.edges.size(); ++i) {
        const auto& next = route.nodes.at(i + 1);
        add(route.nodes.at(i), route.edges[i].crossing_y);
        add(next, route.edges[i].crossing_y);
        add(next, next.feet_y);
    }
    return {{"radius_m", kCaveRadius},
            {"height_m", kCaveClearanceMm / 1000.0},
            {"keep_clear_base_path_m", points}};
}

Json Opening(const CaveRoute& route) {
    return {route.origin.x, route.origin.y, route.origin.z};
}
} // namespace

// The opaque join key survives edits without exposing world coordinates.
std::string CaveOpeningKey(const CaveRoute& route) {
    const auto data = std::to_string(route.terrain) + "/" + Opening(route).dump();
    return std::to_string(Core::Fnv1a64(data.data(), data.size(), Core::kFnv1a64StandardBasis));
}

std::string CaveMountManifest(const CaveRoute& route) {
    Json mounts = Json::array();
    for (const auto& m : route.mounts) {
        const auto role = m.role == CaveRole::Floor     ? "floor"
                          : m.role == CaveRole::Ceiling ? "ceiling"
                                                        : "wall";
        mounts.push_back({{"socket", m.socket},
                          {"role", role},
                          {"origin_m", Triple(m.point - Vec3(route.origin))},
                          {"axes", {Triple(m.x), Triple(m.y), Triple(m.z)}}});
    }
    return Json{{"schema", "luminumbra.cave_mounts.v1"},
                {"opening_key", CaveOpeningKey(route)},
                {"mounts", mounts}}
        .dump();
}

std::string CaveRouteManifest(const CaveRoute& route) {
    Json nodes = Json::array();
    Json edges = Json::array();
    Json exits = Json::array();
    for (const auto& node : route.nodes)
        nodes.push_back({{"floor_m", Triple(node.floor)},
                         {"normal", Triple(node.normal)},
                         {"feet_y_m", node.feet_y},
                         {"roofed", node.roofed}});
    for (std::size_t i = 0; i < route.edges.size(); ++i)
        edges.push_back({{"ends", {i, i + 1}}, {"crossing_y_m", route.edges[i].crossing_y}});
    const bool walkable = route.access == CaveAccess::Walkable;
    if (walkable)
        exits.push_back(0);
    return Json{{"schema", "luminumbra.cave_route.v1"},
                {"terrain", std::to_string(route.terrain)},
                {"collision", std::to_string(route.collision)},
                {"seed", route.seed},
                {"opening_key", CaveOpeningKey(route)},
                {"opening_m", Opening(route)},
                {"access", walkable ? "walkable" : "scenic_shaft"},
                {"dry_exits", exits},
                {"nodes", nodes},
                {"bidirectional_edges", edges},
                {"round_trip_m", route.round_trip_metres()},
                {"headroom_min_m", kCaveHeadroomMm / 1000.0},
                {"local_sockets", Frames(route)},
                {"clearance", Envelope(route)}}
        .dump();
}

std::string CaveSocketManifest(const CaveRoute& route) {
    return Json{{"schema", "luminumbra.cave_sockets.v1"},
                {"opening_key", CaveOpeningKey(route)},
                {"local_sockets", Frames(route)},
                {"clearance", Envelope(route)}}
        .dump();
}
} // namespace Luminumbra::World
