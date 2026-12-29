#include "app/CaveContent.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <numbers>
#include <set>
#include <stdexcept>
#include <utility>

namespace Luminumbra::Client::App {
namespace {
using Json = nlohmann::json;
using Point = glm::dvec3;

std::uint64_t Mix(std::uint64_t value) {
    value += 0x9e3779b97f4a7c15ull;
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ull;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebull;
    return value ^ (value >> 31);
}

// One point of a turned profile: radius and height above the mounting surface.
struct Ring {
    double radius, height;
};

// A flat-shaded solid of revolution around +Y, counterclockwise from outside. The last
// ring closes the tip; the first sits just inside the surface, so no base is needed.
void Turn(Rendering::StaticMesh& mesh,
          Point centre,
          const std::vector<Ring>& profile,
          int segments,
          std::uint64_t seed) {
    const auto at = [&](std::size_t ring, int segment) {
        const auto column = static_cast<std::uint64_t>(segment % segments);
        const double jitter =
            .82 + .18 * static_cast<double>(Mix(seed + ring * 64 + column) >> 56) / 255.;
        const double angle = 2 * std::numbers::pi * static_cast<double>(column) / segments;
        const double radius = profile[ring].radius * jitter;
        return centre +
               Point(radius * std::cos(angle), profile[ring].height, radius * std::sin(angle));
    };
    const auto triangle = [&](Point a, Point b, Point c) {
        const auto cross = glm::cross(b - a, c - a);
        if (glm::length(cross) < 1e-9)
            return;
        const auto normal = glm::normalize(cross);
        for (const Point& p : {a, b, c}) {
            auto& vertex = mesh.vertices.emplace_back();
            for (int i = 0; i < 3; ++i) {
                vertex.position[static_cast<std::size_t>(i)] = static_cast<float>(p[i]);
                vertex.normal[static_cast<std::size_t>(i)] = static_cast<float>(normal[i]);
            }
            mesh.indices.push_back(static_cast<std::uint32_t>(mesh.indices.size()));
        }
    };
    for (std::size_t ring = 0; ring + 1 < profile.size(); ++ring) {
        for (int segment = 0; segment < segments; ++segment) {
            const auto a = at(ring, segment), b = at(ring, segment + 1);
            const auto c = at(ring + 1, segment + 1), d = at(ring + 1, segment);
            triangle(a, d, c);
            triangle(a, c, b);
        }
    }
}

struct Spike {
    Point centre;
    std::vector<Ring> profile;
};

void Bound(Rendering::StaticMesh& mesh) {
    for (std::size_t i = 0; i < mesh.vertices.size(); ++i) {
        for (std::size_t axis = 0; axis < 3; ++axis) {
            const double value = mesh.vertices[i].position[axis];
            auto& low = mesh.bounds.minimum[axis];
            auto& high = mesh.bounds.maximum[axis];
            low = i ? std::min(low, value) : value;
            high = i ? std::max(high, value) : value;
        }
    }
}

// Adds one part with three levels: ten, six and four sides.
void Add(CaveSet& set,
         const std::string& id,
         World::CaveRole role,
         const std::vector<Spike>& spikes,
         const std::shared_ptr<const Rendering::StaticMaterial>& material,
         bool glows) {
    auto& part = set.kit.parts[id];
    part.kind = "prop";
    part.prop.emplace().materialId = glows ? "glass" : "stone";
    KitSocket socket;
    socket.name = "root";
    socket.frame.axes = {{{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}};
    part.prop->sockets.push_back(socket);
    constexpr std::array<int, 3> kSides{10, 6, 4};
    for (std::size_t level = 0; level < kSides.size(); ++level) {
        const auto name = id + "_lod" + std::to_string(level);
        part.lodGlbs.push_back(name);
        auto mesh = std::make_shared<Rendering::StaticMesh>();
        mesh->identity = "luminumbra/caves/" + name;
        for (std::size_t i = 0; i < spikes.size(); ++i)
            Turn(*mesh, spikes[i].centre, spikes[i].profile, kSides[level], Mix(i + 1) ^ id.size());
        Bound(*mesh);
        auto model = std::make_shared<Rendering::StaticDrawSnapshot>();
        auto& draw = model->draws.emplace_back();
        draw.key.node_id = "root";
        draw.material_id = material->identity;
        draw.mesh = std::move(mesh);
        draw.material = material;
        set.assets.models.emplace(name, std::move(model));
    }
    CaveSet::Part entry{id, role, "root", nullptr};
    if (glows)
        entry.light = std::make_shared<const Json>(
            Json{{"schema", "luminumbra.emission.v1"},
                 {"material_version", WorldContentKit::materialVersion},
                 {"kit_id", set.kit.kitId},
                 {"part", id},
                 {"material", "LuminCrystal"},
                 {"linear_rgb", {.18, .85, .62}},
                 {"masks",
                  Json::array({"luminumbra/caves/glow-mask",
                               "luminumbra/caves/glow-mask",
                               "luminumbra/caves/glow-mask"})},
                 {"intensity", 3},
                 {"radius_m", 4},
                 {"aether_response", 1},
                 {"pulse_amplitude", .06},
                 {"pulse_hz", .2}});
    set.parts.push_back(std::move(entry));
}

std::vector<Ring> Cone(double radius, double height) {
    return {{radius, -.05},
            {radius * .7, height * .22},
            {radius * .45, height * .5},
            {radius * .22, height * .78},
            {0, height}};
}

std::vector<Ring> Lump(double radius, double height) {
    return {{radius * .8, -.05}, {radius, height * .35}, {radius * .6, height * .8}, {0, height}};
}

std::vector<Ring> Bulb(double radius, double height) {
    return {{radius * .25, -.03},
            {radius * .2, height * .55},
            {radius, height * .72},
            {radius * .65, height * .93},
            {0, height}};
}
} // namespace

CaveSetPtr MakeEngineCaveSet() {
    auto set = std::make_shared<CaveSet>();
    set->kit.kitId = "luminumbra_caves";
    auto stone = std::make_shared<Rendering::StaticMaterial>();
    stone->identity = "luminumbra/caves/stone";
    stone->base_color = {.17, .155, .14, 1};
    stone->metallic = 0;
    stone->roughness = .95;
    auto glow = std::make_shared<Rendering::StaticMaterial>();
    glow->identity = "luminumbra/caves/glow";
    glow->base_color = {.04, .12, .1, 1};
    glow->metallic = 0;
    glow->roughness = .55;
    auto mask = std::make_shared<Rendering::StaticTexture>();
    mask->identity = "luminumbra/caves/glow-mask";
    mask->encoding = Rendering::StaticEncoding::Srgb;
    mask->mips.push_back({1, 1, {255, 255, 255, 255}});
    glow->textures[static_cast<std::size_t>(Rendering::StaticTextureRole::Emissive)].texture = mask;

    using Role = World::CaveRole;
    Add(*set,
        "stalagmite",
        Role::Floor,
        {{{0, 0, 0}, Cone(.17, .7)}, {{.16, 0, .08}, Cone(.08, .3)}},
        stone,
        false);
    Add(*set,
        "rubble",
        Role::Floor,
        {{{0, 0, 0}, Lump(.2, .2)},
         {{.24, 0, .06}, Lump(.11, .12)},
         {{-.15, 0, .2}, Lump(.09, .1)},
         {{-.1, 0, -.2}, Lump(.13, .14)}},
        stone,
        false);
    Add(*set,
        "floor_growth",
        Role::Floor,
        {{{0, 0, 0}, Bulb(.11, .34)},
         {{.15, 0, .05}, Bulb(.07, .2)},
         {{-.09, 0, .13}, Bulb(.05, .15)}},
        glow,
        true);
    Add(*set,
        "stalactite",
        Role::Ceiling,
        {{{0, 0, 0}, Cone(.14, .65)},
         {{-.15, 0, .06}, Cone(.07, .32)},
         {{.1, 0, -.13}, Cone(.05, .22)}},
        stone,
        false);
    Add(*set,
        "ceiling_growth",
        Role::Ceiling,
        {{{0, 0, 0}, Bulb(.08, .24)}, {{.12, 0, .09}, Bulb(.05, .14)}},
        glow,
        true);
    Add(*set,
        "wall_growth",
        Role::Wall,
        {{{0, 0, 0}, Bulb(.1, .18)},
         {{.17, 0, .1}, Bulb(.06, .12)},
         {{-.12, 0, -.14}, Bulb(.07, .13)}},
        glow,
        true);
    Add(*set,
        "wall_ledge",
        Role::Wall,
        {{{0, 0, 0}, Lump(.18, .13)}, {{.19, 0, -.05}, Lump(.1, .08)}},
        stone,
        false);
    return set;
}

namespace {
// The manifest row that puts a part's attachment frame on a surveyed mount.
Json Row(const World::CaveRoute& route,
         const World::CaveMount& mount,
         const CaveSet& set,
         const CaveSet::Part& entry,
         std::size_t index) {
    const auto& part = set.kit.parts.at(entry.part);
    if (!part.prop)
        throw std::invalid_argument("missing cave prop");
    const auto& sockets = part.prop->sockets;
    const auto socket = std::ranges::find(sockets, entry.attachment, &KitSocket::name);
    if (socket == sockets.end())
        throw std::invalid_argument("missing cave attachment");
    const auto x = glm::normalize(Point(mount.x));
    const auto z = glm::normalize(glm::cross(x, Point(mount.y)));
    const glm::dmat3 target(x, glm::cross(z, x), z);
    const auto& axes = socket->frame.axes;
    const glm::dmat3 frame(Point(axes[0][0], axes[0][1], axes[0][2]),
                           Point(axes[1][0], axes[1][1], axes[1][2]),
                           Point(axes[2][0], axes[2][1], axes[2][2]));
    const auto model = target * glm::transpose(frame);
    const Point pivot(socket->frame.origin[0], socket->frame.origin[1], socket->frame.origin[2]);
    const auto origin = Point(mount.point) - Point(route.origin) - model * pivot;

    // The exclusion box holds every level in part space.
    Point low(0), high(0);
    bool first = true;
    for (const auto& glb : part.lodGlbs) {
        for (const auto& draw : set.assets.models.at(glb)->draws) {
            const auto& bounds = draw.mesh->bounds;
            for (unsigned mask = 0; mask < 8; ++mask) {
                glm::dvec4 corner(1);
                for (int i = 0; i < 3; ++i)
                    corner[i] = (mask >> i) & 1u ? bounds.maximum[static_cast<std::size_t>(i)]
                                                 : bounds.minimum[static_cast<std::size_t>(i)];
                Point p(0);
                for (int row = 0; row < 3; ++row)
                    for (int column = 0; column < 4; ++column)
                        p[row] +=
                            draw.model[static_cast<std::size_t>(column * 4 + row)] * corner[column];
                low = first ? p : glm::min(low, p);
                high = first ? p : glm::max(high, p);
                first = false;
            }
        }
    }
    low -= Point(.001);
    high += Point(.001);

    const auto vector = [](Point v) {
        return Json::array({v.x, v.y, v.z});
    };
    const auto axis = [&](int i) {
        return vector(glm::clamp(model[i], Point(-1), Point(1)));
    };
    char id[8];
    std::snprintf(id, sizeof id, "c%03zu", index);
    Json row{{"id", id},
             {"socket", mount.socket},
             {"role",
              mount.role == World::CaveRole::Ceiling ? "ceiling"
              : mount.role == World::CaveRole::Wall  ? "wall"
                                                     : "floor"},
             {"part", entry.part},
             {"attachment", entry.attachment},
             {"placement",
              {{"origin_m", vector(origin)}, {"axes", Json::array({axis(0), axis(1), axis(2)})}}},
             {"exclusion", {{"min_m", vector(low)}, {"max_m", vector(high)}}}};
    if (entry.light)
        row["light"] = *entry.light;
    return row;
}
} // namespace

std::shared_ptr<const CaveDressing>
PlanCaveDressing(const std::shared_ptr<const World::CaveRoute>& route, const CaveSet& set) {
    if (!route || route->access != World::CaveAccess::Walkable)
        return {};
    const auto key = World::CaveOpeningKey(*route);
    std::uint64_t seed = Mix(static_cast<std::uint64_t>(route->seed));
    for (const char c : key)
        seed = Mix(seed ^ static_cast<unsigned char>(c));

    // One mount per socket and role, in seeded order, so the visible limit spreads them.
    std::set<std::pair<std::size_t, World::CaveRole>> seen;
    std::vector<std::pair<std::uint64_t, const World::CaveMount*>> mounts;
    for (const auto& mount : route->mounts) {
        if (seen.emplace(mount.socket, mount.role).second)
            mounts.emplace_back(
                Mix(seed ^ (mount.socket * 4 + static_cast<std::size_t>(mount.role))), &mount);
    }
    std::ranges::sort(mounts, {}, [](const auto& m) { return m.first; });

    const Json bank = Json::object();
    Json document{{"schema", "luminumbra.cave_dressing.v1"},
                  {"opening_key", key},
                  {"kit_id", set.kit.kitId},
                  {"clusters", Json::array()}};
    auto& rows = document["clusters"];
    std::shared_ptr<const CaveDressing> fitted;
    for (const auto& [hash, mount] : mounts) {
        if (rows.size() == kVisibleCaveClusters)
            break;
        std::vector<const CaveSet::Part*> candidates;
        for (const auto& part : set.parts)
            if (part.role == mount->role)
                candidates.push_back(&part);
        for (std::size_t i = 0; i < candidates.size(); ++i) {
            const auto& entry = *candidates[(Mix(hash) + i) % candidates.size()];
            const auto before = rows.size();
            try {
                rows.push_back(Row(*route, *mount, set, entry, before));
                fitted = FitCaveDressing(route, set.kit, set.assets, bank, document.dump());
                break;
            } catch (const std::invalid_argument&) {
                // Too large for this mount: try the next part, or leave the mount bare.
                if (rows.size() > before)
                    rows.erase(before);
            }
        }
    }
    return fitted;
}
} // namespace Luminumbra::Client::App
