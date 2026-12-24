#include "app/PropDraws.h"

#include "luminumbra_common/core/SimulationClock.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <span>
#include <string_view>

namespace Luminumbra::Client::App {
namespace {

using Rendering::StaticDraw;
using Rendering::StaticDrawSnapshot;
using Rendering::StaticGrain;
using Rendering::StaticMaterial;
using Rendering::StaticMesh;

// Farther than this the next level of a model is drawn.
constexpr std::array<double, 3> kLevelMetres{14.0, 32.0, 64.0};

// A flat-shaded triangle, wound to face away from `inside`.
void Triangle(StaticMesh& mesh, const glm::vec3& inside, std::array<glm::vec3, 3> corners) {
    glm::vec3 normal = glm::cross(corners[1] - corners[0], corners[2] - corners[0]);
    if (!(glm::dot(normal, normal) > 1e-12f))
        return;
    if (glm::dot(normal, corners[0] - inside) < 0.0f) {
        std::swap(corners[1], corners[2]);
        normal = -normal;
    }
    normal = glm::normalize(normal);
    for (const auto& corner : corners) {
        mesh.indices.push_back(static_cast<std::uint32_t>(mesh.vertices.size()));
        mesh.vertices.push_back({{corner.x, corner.y, corner.z},
                                 {normal.x, normal.y, normal.z},
                                 {corner.x + corner.z, corner.y}});
    }
}

void AddBox(StaticMesh& mesh,
            const glm::vec3& center,
            const glm::vec3& half,
            const glm::quat& turn) {
    const auto corner = [&](int i) {
        const glm::vec3 at((i & 1) != 0 ? half.x : -half.x,
                           (i & 2) != 0 ? half.y : -half.y,
                           (i & 4) != 0 ? half.z : -half.z);
        return center + turn * at;
    };
    constexpr std::array<std::array<int, 4>, 6> kFaces{
        {{0, 1, 3, 2}, {4, 5, 7, 6}, {0, 1, 5, 4}, {2, 3, 7, 6}, {0, 2, 6, 4}, {1, 3, 7, 5}}};
    for (const auto& face : kFaces) {
        const auto a = corner(face[0]), b = corner(face[1]);
        const auto c = corner(face[2]), d = corner(face[3]);
        Triangle(mesh, center, {a, b, c});
        Triangle(mesh, center, {a, c, d});
    }
}

// Rings of {radius, height} around the upright axis, closed at both ends.
void AddLathe(StaticMesh& mesh, std::span<const glm::vec2> rings, int sides) {
    const auto rim = [&](const glm::vec2& ring, int side) {
        const float angle = 2.0f * std::numbers::pi_v<float> * static_cast<float>(side % sides) /
                            static_cast<float>(sides);
        return glm::vec3(ring.x * std::cos(angle), ring.y, ring.x * std::sin(angle));
    };
    const float low = rings.front().y, high = rings.back().y;
    const glm::vec3 middle(0.0f, 0.5f * (low + high), 0.0f);
    for (int side = 0; side < sides; ++side) {
        for (std::size_t i = 0; i + 1 < rings.size(); ++i) {
            const glm::vec3 inside(0.0f, 0.5f * (rings[i].y + rings[i + 1].y), 0.0f);
            const auto a = rim(rings[i], side), b = rim(rings[i], side + 1);
            const auto c = rim(rings[i + 1], side), d = rim(rings[i + 1], side + 1);
            Triangle(mesh, inside, {a, b, c});
            Triangle(mesh, inside, {b, d, c});
        }
        Triangle(
            mesh, middle, {rim(rings.front(), side), rim(rings.front(), side + 1), {0, low, 0}});
        Triangle(
            mesh, middle, {rim(rings.back(), side), rim(rings.back(), side + 1), {0, high, 0}});
    }
}

StaticMesh CrateMesh() {
    StaticMesh mesh;
    const glm::quat level(1.0f, 0.0f, 0.0f, 0.0f);
    AddBox(mesh, glm::vec3(0.0f), glm::vec3(0.235f), level);
    // Twelve edge boards.
    for (int axis = 0; axis < 3; ++axis)
        for (const float u : {-0.225f, 0.225f})
            for (const float v : {-0.225f, 0.225f}) {
                glm::vec3 center(0.0f), half(0.025f);
                half[axis] = 0.25f;
                center[(axis + 1) % 3] = u;
                center[(axis + 2) % 3] = v;
                AddBox(mesh, center, half, level);
            }
    return mesh;
}

StaticMesh BarrelMesh() {
    StaticMesh mesh;
    constexpr std::array<glm::vec2, 7> kRings{{{0.23f, -0.4f},
                                               {0.262f, -0.24f},
                                               {0.278f, -0.08f},
                                               {0.28f, 0.0f},
                                               {0.278f, 0.08f},
                                               {0.262f, 0.24f},
                                               {0.23f, 0.4f}}};
    AddLathe(mesh, kRings, 14);
    return mesh;
}

StaticMesh PotMesh() {
    StaticMesh mesh;
    constexpr std::array<glm::vec2, 7> kRings{{{0.09f, -0.18f},
                                               {0.14f, -0.1f},
                                               {0.16f, 0.0f},
                                               {0.145f, 0.08f},
                                               {0.095f, 0.13f},
                                               {0.09f, 0.155f},
                                               {0.115f, 0.18f}}};
    AddLathe(mesh, kRings, 14);
    return mesh;
}

StaticMesh ShapeMesh(const World::PropShape& shape) {
    StaticMesh mesh;
    for (const auto& solid : shape.solids) {
        const auto [x, y, z] = solid.half_extent;
        glm::vec3 half(x, y, z);
        if (solid.kind == Systems::PropSolid::Kind::Sphere)
            half = glm::vec3(x);
        else if (solid.kind == Systems::PropSolid::Kind::Capsule)
            half = glm::vec3(x, x + y, x);
        AddBox(
            mesh,
            {solid.offset[0], solid.offset[1], solid.offset[2]},
            half,
            glm::quat(solid.rotation[3], solid.rotation[0], solid.rotation[1], solid.rotation[2]));
    }
    return mesh;
}

std::shared_ptr<const StaticMesh> Finish(StaticMesh mesh, std::string identity) {
    mesh.identity = std::move(identity);
    for (std::size_t axis = 0; axis < 3; ++axis) {
        const auto [low, high] = std::ranges::minmax_element(
            mesh.vertices, {}, [axis](const auto& vertex) { return vertex.position[axis]; });
        mesh.bounds.minimum[axis] = low->position[axis];
        mesh.bounds.maximum[axis] = high->position[axis];
    }
    return std::make_shared<const StaticMesh>(std::move(mesh));
}

std::shared_ptr<const StaticMaterial> MaterialFor(std::string_view physical) {
    struct Look {
        std::string_view word;
        std::array<double, 3> color;
        double roughness;
        double metallic;
        StaticGrain grain;
    };
    constexpr std::array<Look, 6> kLooks{
        {{"wood", {0.31, 0.2, 0.115}, 0.82, 0.0, StaticGrain::Wood},
         {"clay", {0.42, 0.19, 0.105}, 0.75, 0.0, StaticGrain::None},
         {"iron", {0.3, 0.29, 0.28}, 0.55, 1.0, StaticGrain::None},
         {"steel", {0.45, 0.45, 0.46}, 0.4, 1.0, StaticGrain::None},
         {"stone", {0.25, 0.245, 0.235}, 0.92, 0.0, StaticGrain::Stone},
         {"", {0.27, 0.24, 0.2}, 0.85, 0.0, StaticGrain::None}}};
    const auto& look = *std::ranges::find_if(
        kLooks, [&](const Look& row) { return physical.find(row.word) != std::string_view::npos; });
    auto material = std::make_shared<StaticMaterial>();
    material->identity = "prop/made/" + std::string(look.word.empty() ? "plain" : look.word);
    material->base_color = {look.color[0], look.color[1], look.color[2], 1.0};
    material->metallic = look.metallic;
    material->roughness = look.roughness;
    material->grain = look.grain;
    return material;
}

StaticDrawSnapshot
Make(const World::PropKind& kind, const World::PropShape& shape, std::uint64_t piece) {
    StaticMesh mesh;
    if (piece == 0 && kind.part == "engine_crate")
        mesh = CrateMesh();
    else if (piece == 0 && kind.part == "engine_barrel")
        mesh = BarrelMesh();
    else if (piece == 0 && kind.part == "engine_pot")
        mesh = PotMesh();
    else
        mesh = ShapeMesh(shape);
    StaticDraw draw;
    draw.key.node_id = "prop";
    draw.mesh = Finish(std::move(mesh), "prop/made/" + shape.key);
    draw.material = MaterialFor(kind.material_id);
    draw.material_id = draw.material->identity;
    StaticDrawSnapshot out;
    out.draws.push_back(std::move(draw));
    return out;
}

Rendering::StaticMatrix4 Matrix(const glm::dvec3& position, const glm::quat& rotation) {
    glm::dmat4 place = glm::mat4_cast(glm::normalize(glm::dquat(rotation)));
    place[3] = glm::dvec4(position, 1.0);
    Rendering::StaticMatrix4 matrix{};
    for (int column = 0; column < 4; ++column)
        for (int row = 0; row < 4; ++row)
            matrix[static_cast<std::size_t>(column * 4 + row)] = place[column][row];
    return matrix;
}

} // namespace

const StaticDrawSnapshot* PropDraws::Source(const world::LooseProps& props,
                                            const Models& models,
                                            std::uint64_t id,
                                            const Shown& at) {
    const auto* kind = props.Kinds()->Find(at.kind);
    const auto piece = World::PropPieceOf(id);
    const auto* shape = kind ? kind->Shape(piece) : nullptr;
    if (!shape)
        return nullptr;
    const auto model = models.find(piece == 0 ? kind->part : PropPieceModel(kind->part, piece));
    if (model != models.end())
        return model->second->levels[std::min(at.level, model->second->levels.size() - 1)]
            .draws.get();
    const std::pair key{at.kind, static_cast<std::uint64_t>(piece)};
    auto made = m_made.find(key);
    if (made == m_made.end())
        made = m_made.emplace(key, Make(*kind, *shape, piece)).first;
    return &made->second;
}

bool PropDraws::Follow(const world::LooseProps& props, const glm::vec3& eye, std::uint64_t tick) {
    bool changed = false;
    std::map<std::uint64_t, Shown> next;
    for (const auto& prop : props.Near(glm::dvec3(eye), kReachMetres)) {
        const Pose to{prop.position, prop.rotation};
        Shown shown{prop.kind, 0, to, to, to};
        if (const auto old = m_shown.find(prop.id); old != m_shown.end()) {
            shown.now = old->second.now;
            // A jump, as when a prop is set down, is not a flight.
            shown.from = glm::distance(shown.now.position, to.position) < 2.0 ? shown.now : to;
            shown.level = old->second.level;
        } else {
            changed = true;
        }
        const double away = glm::distance(prop.position, glm::dvec3(eye));
        const auto level = static_cast<std::size_t>(
            std::ranges::count_if(kLevelMetres, [&](double metres) { return away > metres; }));
        changed = changed || level != shown.level;
        shown.level = level;
        next.emplace(prop.id, shown);
    }
    changed = changed || next.size() != m_shown.size();
    m_shown = std::move(next);
    if (tick != m_tick)
        m_share = 0.0;
    m_known = true;
    m_tick = tick;
    m_eye = glm::dvec3(eye);
    return changed;
}

PropSnapshot PropDraws::Frame(const world::LooseProps& props,
                              const Models& models,
                              const glm::vec3& eye,
                              std::uint64_t tick,
                              double seconds) {
    if (props.Kinds() != m_kinds) {
        Clear();
        m_kinds = props.Kinds();
    }
    if (!m_kinds)
        return nullptr;
    bool changed = !m_known;
    m_share = std::min(1.0,
                       m_share + std::max(0.0, seconds) *
                                     ::luminumbra::core::SimulationClock::kCanonicalTickRateHz);
    if (!m_known || tick != m_tick || glm::distance(m_eye, glm::dvec3(eye)) > 2.0)
        changed = Follow(props, eye, tick) || changed;
    for (auto& [id, shown] : m_shown) {
        Pose now = shown.to;
        if (m_share < 1.0 && !(shown.from == shown.to))
            now = {glm::mix(shown.from.position, shown.to.position, m_share),
                   glm::slerp(shown.from.rotation, shown.to.rotation, static_cast<float>(m_share))};
        changed = changed || !(now == shown.now);
        shown.now = now;
    }
    if (!changed)
        return m_props;
    ++m_revision;
    auto next = std::make_shared<StaticDrawSnapshot>();
    next->revision = m_revision;
    for (const auto& [id, shown] : m_shown) {
        const auto* source = Source(props, models, id, shown);
        if (!source)
            continue;
        const auto placed =
            Rendering::PlaceStaticDraws(*source,
                                        "prop_" + std::to_string(id),
                                        Matrix(shown.now.position, shown.now.rotation),
                                        m_revision);
        next->draws.insert(next->draws.end(), placed->draws.begin(), placed->draws.end());
    }
    m_props = next->draws.empty() ? nullptr : std::move(next);
    return m_props;
}

PropSnapshot PropDraws::AddTo(PropSnapshot world) {
    if (!m_props)
        return world;
    if (!world)
        return m_props;
    if (m_combined && m_world == world && m_combined->revision == m_revision)
        return m_combined;
    auto combined = std::make_shared<StaticDrawSnapshot>(*world);
    combined->revision = m_revision;
    combined->draws.insert(combined->draws.end(), m_props->draws.begin(), m_props->draws.end());
    m_world = std::move(world);
    m_combined = std::move(combined);
    return m_combined;
}

void PropDraws::Clear() {
    m_shown.clear();
    m_made.clear();
    m_kinds.reset();
    m_known = false;
    m_share = 1.0;
    m_props.reset();
    m_world.reset();
    m_combined.reset();
}

} // namespace Luminumbra::Client::App
