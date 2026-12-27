#include "app/CaveDressing.h"

#include "app/WorldContentKit.h"
#include "audio/PropAudio.h"
#include "luminumbra_common/authoring/KitJson.h"
#include "luminumbra_common/body/BodySweep.h"
#include "luminumbra_common/core/IntegerPrimitives.h"
#include "rendering/AtlasEmission.h"
#include "rendering/TerrainAnchor.h"
#include "rendering/TreeLod.h"

#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <cmath>
#include <optional>
#include <set>
#include <utility>
#include <vector>

namespace Luminumbra::Client::App {
namespace {
namespace kitjson = Authoring::KitJson;
using kitjson::Json;
using kitjson::Require;
using Point = glm::dvec3;
using Rotation = glm::dmat3;

struct Cluster {
    Vec3 anchor;
    std::uint64_t id = 0;
    std::vector<CaveDraws> levels;
    std::optional<Rendering::AtlasEmission> light;
    CaveBed bed;
};

Point Vector(const Json& value) {
    const auto xyz = kitjson::Vec3(value, -100, 100, "cave coordinates");
    return glm::make_vec3(xyz.data());
}

Rotation Basis(const std::array<KitVec3, 3>& axes) {
    const Rotation basis(glm::make_vec3(axes[0].data()),
                         glm::make_vec3(axes[1].data()),
                         glm::make_vec3(axes[2].data()));
    for (int i = 0; i < 3; ++i) {
        Require(std::abs(glm::dot(basis[i], basis[i]) - 1) <= .0001, "cave axis length");
        Require(std::abs(glm::dot(basis[i], basis[(i + 1) % 3])) <= .0001, "skewed cave frame");
    }
    Require(glm::determinant(basis) > .9998, "reflected cave frame");
    const auto x = glm::normalize(basis[0]);
    const auto z = glm::normalize(glm::cross(x, basis[1]));
    return {x, glm::cross(z, x), z};
}

glm::dmat4 Fit(const World::CaveRoute& route,
               const World::CaveMount& mount,
               const KitFrame& socket,
               const Json& placement) {
    kitjson::Fields(placement, {"origin_m", "axes"});
    const auto& axes = placement.at("axes");
    Require(axes.is_array() && axes.size() == 3, "cave placement axes");
    std::array<KitVec3, 3> vectors;
    for (std::size_t i = 0; i < vectors.size(); ++i)
        vectors[i] = kitjson::Vec3(axes.at(i), -1, 1, "cave axis");
    const auto model = Basis(vectors);
    const auto pivot = glm::make_vec3(socket.origin.data());
    const auto contact = Vector(placement.at("origin_m")) + model * pivot;
    Require(glm::distance(contact, Point(mount.point) - Point(route.origin)) <= .02,
            "cave socket position");
    const auto part = Basis(socket.axes);
    const auto x = glm::normalize(Point(mount.x));
    const auto z = glm::normalize(glm::cross(x, Point(mount.y)));
    const Rotation target(x, glm::cross(z, x), z);
    const auto delta = glm::transpose(target) * model * part;
    // The trace catches twist about the normal as well as tilt.
    Require(delta[0][0] + delta[1][1] + delta[2][2] >= 1 + 2 * std::cos(glm::radians(5.0)),
            "cave socket angle");
    const auto corrected = target * glm::transpose(part);
    glm::dmat4 result(corrected);
    result[3] = glm::dvec4(Point(mount.point) - corrected * pivot, 1);
    return result;
}

struct Box {
    Point low, high;

    Box transform(const glm::dmat4& matrix) const {
        Box result{};
        for (unsigned mask = 0; mask < 8; ++mask) {
            const Point corner(
                mask & 1u ? high.x : low.x, mask & 2u ? high.y : low.y, mask & 4u ? high.z : low.z);
            const Point p(matrix * glm::dvec4(corner, 1));
            result.low = mask ? glm::min(result.low, p) : p;
            result.high = mask ? glm::max(result.high, p) : p;
        }
        return result;
    }

    bool contains(const Rendering::StaticDraw& draw) const {
        const auto& bounds = draw.mesh->bounds;
        const Box mesh{glm::make_vec3(bounds.minimum.data()),
                       glm::make_vec3(bounds.maximum.data())};
        const auto local = mesh.transform(glm::make_mat4(draw.model.data()));
        return glm::all(glm::lessThanEqual(mesh.low, mesh.high)) &&
               glm::all(glm::lessThanEqual(low, local.low)) &&
               glm::all(glm::lessThanEqual(local.high, high));
    }

    // A cardinal or vertical sweep of the capsule spine fills a rectangle.
    // Its distance to the transformed exclusion AABB tests the entire leg in
    // both directions, including the rounded crown between sample centres.
    bool clear(Point a, Point b) const {
        constexpr double radius = World::kCaveRadius;
        constexpr double height = World::kCaveClearanceMm / 1000.;
        const auto bottom = glm::min(a, b) + Point(0, radius, 0);
        const auto top = glm::max(a, b) + Point(0, height - radius, 0);
        const auto gap = glm::max(Point(0), glm::max(low - top, bottom - high));
        // Reserve the controller's fixed-point contact band as well as the geometry.
        constexpr double padding =
            (::luminumbra::body::kContactGapMm + ::luminumbra::body::kDistanceSlackMm) / 1000.;
        return glm::dot(gap, gap) > (radius + padding) * (radius + padding);
    }

    void reserve(const World::CaveRoute& route) const {
        for (std::size_t i = 0; i < route.edges.size(); ++i) {
            const auto& from = route.nodes[i];
            const auto& to = route.nodes[i + 1];
            const auto y = route.edges[i].crossing_y;
            const Point up(from.floor.x, y, from.floor.z);
            const Point over(to.floor.x, y, to.floor.z);
            if (!clear({up.x, from.feet_y, up.z}, up) || !clear(up, over) ||
                !clear(over, {over.x, to.feet_y, over.z}))
                throw std::invalid_argument("cave return path blocked at edge " +
                                            std::to_string(i));
        }
    }
};

CaveBed Sounds(const Json& row,
               const CaveAssets& assets,
               const Json& bank,
               const std::string& kit,
               const std::string& part,
               const std::string& material) {
    using PropAudio::Layer;
    kitjson::Fields(row, {"sound_id", "drip", "impact"});
    const auto it = assets.sounds.find(part);
    Require(it != assets.sounds.end() && it->second, "missing cave sounds");
    const auto& sound = *it->second;
    constexpr std::array layers{Layer::Drip, Layer::Impact};
    Require(sound.kit_id == kit && sound.part_id == part && sound.material_id == material &&
                row.at("sound_id").get<std::string>() == sound.sound_id &&
                sound.Covers(layers, assets.soundRevision),
            "cave sound binding");
    CaveBed bed;
    for (std::size_t i = 0; i < layers.size(); ++i) {
        const auto marker = kitjson::Id(row, i == 0 ? "drip" : "impact");
        const auto& recipe = sound.Require(layers[i]);
        Require(sound.events.contains(marker) && sound.events.at(marker) == layers[i] &&
                    !recipe.suppress_recording && !recipe.bank_event.empty() &&
                    !recipe.bank_event.starts_with("footstep_") && bank.at("bank_id") == "sfx_main",
                "cave sound layer");
        const auto& event = bank.at("events").at(recipe.bank_event);
        Require(event.value("is_3d", false) && !event.value("is_2d", false) &&
                    event.at("files").is_array() && !event.at("files").empty() &&
                    std::ranges::all_of(
                        event.at("files"),
                        [](const auto& file) { return file.is_string() && file != ""; }),
                "spatial cave bed");
        bed.events[i] = recipe.bank_event;
    }
    Require(bed.events[0] != bed.events[1], "duplicate cave bed");
    return bed;
}

World::CaveRole Role(const Json& role) {
    if (role == "ceiling")
        return World::CaveRole::Ceiling;
    if (role == "wall")
        return World::CaveRole::Wall;
    Require(role == "floor", "cave role");
    return World::CaveRole::Floor;
}

Cluster Bind(const World::CaveRoute& route,
             const World::CaveMount& mount,
             const WorldContentKit& kit,
             const CaveAssets& assets,
             const Json& bank,
             const Json& row,
             const std::string& instance) {
    const auto part = kitjson::Id(row, "part");
    const auto item = kit.parts.find(part);
    Require(item != kit.parts.end() && !item->second.lodGlbs.empty(), "missing cave prop");
    const auto& found = item->second.prop;
    if (!found)
        throw std::invalid_argument("missing cave prop");
    const auto& prop = *found;
    const auto socket =
        std::ranges::find(prop.sockets, kitjson::Id(row, "attachment"), &KitSocket::name);
    Require(socket != prop.sockets.end(), "missing cave attachment");
    const auto matrix = Fit(route, mount, socket->frame, row.at("placement"));
    Rendering::StaticMatrix4 model;
    std::copy_n(glm::value_ptr(matrix), model.size(), model.begin());
    const auto& bounds = row.at("exclusion");
    kitjson::Fields(bounds, {"min_m", "max_m"});
    const Box box{Vector(bounds.at("min_m")), Vector(bounds.at("max_m"))};
    Require(glm::all(glm::lessThan(box.low, box.high)), "empty cave exclusion");
    box.transform(matrix).reserve(route);

    Cluster result;
    result.anchor = mount.point;
    result.id = Core::Fnv1a64(instance.data(), instance.size(), Core::kFnv1a64StandardBasis);
    std::vector<std::shared_ptr<const Rendering::StaticMaterial>> materials;
    for (const auto& glb : item->second.lodGlbs) {
        const auto geometry = assets.models.find(glb);
        Require(geometry != assets.models.end() && geometry->second &&
                    !geometry->second->draws.empty(),
                "missing cave geometry");
        const auto& source = *geometry->second;
        materials.push_back(source.draws.front().material);
        for (const auto& draw : source.draws) {
            Require(draw.material && draw.mesh && box.contains(draw),
                    "cave geometry outside bounds");
            if (row.contains("light"))
                Require(draw.material == materials.back(), "mixed luminous cave materials");
            else
                Require(draw.material->landmark_radius == 0 &&
                            draw.material->emissive == std::array<double, 3>{},
                        "unbound cave emission");
        }
        result.levels.push_back(Rendering::PlaceStaticDraws(source, instance, model, 1));
    }
    if (row.contains("light")) {
        const auto& profile = row.at("light");
        Require(profile.at("part") == part, "cave emission part");
        result.light = Rendering::AdmitEmission(kit, profile, bank, materials);
    }
    if (row.contains("sound")) {
        result.bed = Sounds(row.at("sound"), assets, bank, kit.kitId, part, prop.materialId);
        result.bed.point = mount.point;
    }
    return result;
}
} // namespace

struct CaveDressing {
    std::shared_ptr<const World::CaveRoute> route;
    std::vector<Cluster> clusters;
};

std::shared_ptr<const CaveDressing> FitCaveDressing(std::shared_ptr<const World::CaveRoute> route,
                                                    const WorldContentKit& kit,
                                                    const CaveAssets& assets,
                                                    const Json& bank,
                                                    std::string_view manifest) try {
    Require(route && route->evidence && route->access == World::CaveAccess::Walkable &&
                !route->edges.empty() && route->nodes.size() == route->edges.size() + 1,
            "uncertified cave route");
    const auto doc = kitjson::Parse(manifest);
    kitjson::Fields(doc, {"schema", "opening_key", "kit_id", "clusters"});
    const auto key = World::CaveOpeningKey(*route);
    Require(doc.at("schema") == "luminumbra.cave_dressing.v1" && doc.at("opening_key") == key &&
                doc.at("kit_id") == kit.kitId,
            "cave dressing identity");
    const auto& rows = doc.at("clusters");
    Require(rows.is_array() && !rows.empty() && rows.size() <= route->mounts.size(),
            "cave cluster count");
    std::map<std::string, const Json*> ordered;
    std::set<std::pair<std::size_t, World::CaveRole>> used;
    auto result = std::make_shared<CaveDressing>();
    for (const auto& row : rows) {
        kitjson::FieldsOptional(
            row,
            {"id", "socket", "role", "part", "attachment", "placement", "exclusion"},
            {"sound", "light"});
        Require(ordered.emplace(kitjson::Id(row, "id"), &row).second, "duplicate cave cluster");
    }
    for (const auto& [id, entry] : ordered) {
        const auto& row = *entry;
        Require(row.at("socket").is_number_unsigned() && row.at("socket") < route->sockets.size(),
                "cave socket index");
        const auto index = row.at("socket").get<std::size_t>();
        const auto role = Role(row.at("role"));
        const auto mount = std::ranges::find_if(
            route->mounts, [&](const auto& m) { return m.socket == index && m.role == role; });
        Require(mount != route->mounts.end() && used.emplace(index, role).second,
                "missing or repeated cave mount");
        auto cluster = Bind(*route, *mount, kit, assets, bank, row, "cave_" + key + "_" + id);
        if (result->clusters.size() < kVisibleCaveClusters)
            result->clusters.push_back(std::move(cluster));
    }
    result->route = std::move(route);
    return result;
} catch (const Json::exception& e) {
    throw std::invalid_argument(e.what());
}

CaveDraws CavePresentation::Snapshot(const Systems::SHIELD_WorldSystem* world,
                                     Vec3 eye,
                                     double seconds,
                                     std::size_t lod,
                                     CaveBed& bed) {
    motes.clear();
    if (!fitted)
        return {};
    if (!world || !World::CaveRouteCurrent(*fitted->route, *world)) {
        fitted.reset();
        return {};
    }
    if (!std::isfinite(seconds))
        return {};
    auto next = std::make_shared<Rendering::StaticDrawSnapshot>();
    next->revision = ++revision;
    float nearest = Rendering::kLandmarkRadius;
    for (const auto& cluster : fitted->clusters) {
        if (Rendering::TerrainRemovesAnchor(*world, cluster.anchor))
            continue;
        const float distance = glm::distance(eye, cluster.anchor);
        if (distance <= Rendering::EffectAnchorSet::kReachM) {
            motes.push_back({.source = Rendering::EffectSource::CaveDressing,
                             .parent = cluster.id,
                             .emitter = cluster.light ? "landmark_motes.json" : "ground_dust.json",
                             .position = cluster.anchor,
                             .strength = 0.35f});
        }
        const auto level = std::min(
            std::max(lod, static_cast<std::size_t>(Rendering::SelectStaticPropLod(distance))),
            cluster.levels.size() - 1);
        const auto& source = cluster.levels[level]->draws;
        std::shared_ptr<const Rendering::StaticMaterial> material;
        if (cluster.light)
            material = std::make_shared<Rendering::StaticMaterial>(
                cluster.light->material(level, seconds));
        for (const auto& draw : source) {
            auto& placed = next->draws.emplace_back(draw);
            if (material)
                placed.material = material;
        }
        if (!cluster.bed.events.front().empty() && distance < nearest) {
            nearest = distance;
            bed = cluster.bed;
            bed.gain = .08f * (1 - distance / Rendering::kLandmarkRadius);
        }
    }
    return next->draws.empty() ? nullptr : next;
}
} // namespace Luminumbra::Client::App
