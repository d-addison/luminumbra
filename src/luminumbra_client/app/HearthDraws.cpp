#include "app/HearthDraws.h"

#include "luminumbra_common/game/CookingTable.h"
#include "luminumbra_common/game/ItemCatalogue.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <glm/gtc/matrix_transform.hpp>
#include <numbers>
#include <string>
#include <utility>

namespace Luminumbra::Client::App {
namespace {

using Components::FuelBedState;
using Components::FuelLog;
using Components::FuelLogFire;
using Rendering::StaticDraw;
using Rendering::StaticDrawSnapshot;
using Rendering::StaticGrain;
using Rendering::StaticMaterial;
using Rendering::StaticMesh;

constexpr std::size_t kGlowSteps = 4;

using MeshPtr = std::shared_ptr<const StaticMesh>;
using MaterialPtr = std::shared_ptr<const StaticMaterial>;

// A flat-shaded triangle, wound to face away from `inside`.
void Triangle(StaticMesh& mesh, const glm::vec3& inside, std::array<glm::vec3, 3> corners) {
    glm::vec3 normal = glm::cross(corners[1] - corners[0], corners[2] - corners[0]);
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

MeshPtr Finish(StaticMesh mesh, const char* identity) {
    mesh.identity = identity;
    for (std::size_t axis = 0; axis < 3; ++axis) {
        const auto [low, high] = std::ranges::minmax_element(
            mesh.vertices, {}, [axis](const auto& vertex) { return vertex.position[axis]; });
        mesh.bounds.minimum[axis] = low->position[axis];
        mesh.bounds.maximum[axis] = high->position[axis];
    }
    return std::make_shared<const StaticMesh>(std::move(mesh));
}

// Along x, centred, resting on y = 0.
MeshPtr LogMesh() {
    constexpr int kSides = 9;
    constexpr float kHalfLength = 0.32f;
    constexpr float kRadius = 0.07f;
    StaticMesh mesh;
    const glm::vec3 inside(0.0f, kRadius, 0.0f);
    const auto rim = [&](int side, float x) {
        const float angle = 2.0f * std::numbers::pi_v<float> * static_cast<float>(side % kSides) /
                            static_cast<float>(kSides);
        return glm::vec3(x, kRadius * (1.0f + std::sin(angle)), kRadius * std::cos(angle));
    };
    for (int side = 0; side < kSides; ++side) {
        const auto a = rim(side, -kHalfLength), b = rim(side + 1, -kHalfLength);
        const auto c = rim(side, kHalfLength), d = rim(side + 1, kHalfLength);
        Triangle(mesh, inside, {a, b, c});
        Triangle(mesh, inside, {b, d, c});
        Triangle(mesh, inside, {a, b, {-kHalfLength, kRadius, 0.0f}});
        Triangle(mesh, inside, {c, d, {kHalfLength, kRadius, 0.0f}});
    }
    return Finish(std::move(mesh), "hearth/standin/log");
}

// Uneven stones around the bed, half sunk in the ground.
MeshPtr RingMesh() {
    constexpr int kStones = 11;
    constexpr int kSides = 6;
    StaticMesh mesh;
    for (int stone = 0; stone < kStones; ++stone) {
        const float turn = 2.0f * std::numbers::pi_v<float> * static_cast<float>(stone) /
                           static_cast<float>(kStones);
        const float size = 0.12f + 0.02f * static_cast<float>((stone * 7) % 4);
        const glm::vec3 centre(0.55f * std::cos(turn), 0.02f, 0.55f * std::sin(turn));
        const auto corner = [&](int side, float height, float width) {
            const float angle = turn + 2.0f * std::numbers::pi_v<float> *
                                           static_cast<float>(side % kSides) /
                                           static_cast<float>(kSides);
            return centre +
                   size * glm::vec3(width * std::cos(angle), height, width * std::sin(angle));
        };
        const glm::vec3 top = centre + glm::vec3(0.0f, size, 0.0f);
        for (int side = 0; side < kSides; ++side) {
            const auto low = corner(side, -0.8f, 1.0f), low_next = corner(side + 1, -0.8f, 1.0f);
            const auto high = corner(side, 0.6f, 0.8f), high_next = corner(side + 1, 0.6f, 0.8f);
            Triangle(mesh, centre, {low, low_next, high});
            Triangle(mesh, centre, {low_next, high_next, high});
            Triangle(mesh, centre, {high, high_next, top});
        }
    }
    return Finish(std::move(mesh), "hearth/standin/ring");
}

MeshPtr AshMesh() {
    constexpr int kSides = 14;
    StaticMesh mesh;
    const glm::vec3 below(0.0f, -1.0f, 0.0f);
    const auto rim = [](int side, float radius, float y) {
        const float angle = 2.0f * std::numbers::pi_v<float> * static_cast<float>(side % kSides) /
                            static_cast<float>(kSides);
        return glm::vec3(radius * std::cos(angle), y, radius * std::sin(angle));
    };
    for (int side = 0; side < kSides; ++side) {
        const auto a = rim(side, 0.3f, 0.05f), b = rim(side + 1, 0.3f, 0.05f);
        const auto c = rim(side, 0.5f, -0.05f), d = rim(side + 1, 0.5f, -0.05f);
        Triangle(mesh, below, {a, b, {0.0f, 0.07f, 0.0f}});
        Triangle(mesh, below, {a, c, b});
        Triangle(mesh, below, {b, c, d});
    }
    return Finish(std::move(mesh), "hearth/standin/ash");
}

// A round pot, open at the top: wall, base and inner wall.
MeshPtr PotMesh() {
    constexpr int kSides = 12;
    constexpr float kRadius = 0.17f;
    constexpr float kHeight = 0.2f;
    StaticMesh mesh;
    const glm::vec3 inside(0.0f, 0.5f * kHeight, 0.0f);
    const auto rim = [&](int side, float radius, float y) {
        const float angle = 2.0f * std::numbers::pi_v<float> * static_cast<float>(side % kSides) /
                            static_cast<float>(kSides);
        return glm::vec3(radius * std::cos(angle), y, radius * std::sin(angle));
    };
    for (int side = 0; side < kSides; ++side) {
        const auto a = rim(side, kRadius, 0.0f), b = rim(side + 1, kRadius, 0.0f);
        const auto c = rim(side, kRadius, kHeight), d = rim(side + 1, kRadius, kHeight);
        Triangle(mesh, inside, {a, b, c});
        Triangle(mesh, inside, {b, d, c});
        Triangle(mesh, inside, {a, {0.0f, 0.0f, 0.0f}, b});
        // The inner wall faces the axis: wound away from a point outside the pot.
        const auto outside = 3.0f * (a + b);
        Triangle(mesh,
                 outside,
                 {a * 0.9f + glm::vec3(0, 0.02f, 0), b * 0.9f + glm::vec3(0, 0.02f, 0), c * 0.9f});
        Triangle(mesh, outside, {b * 0.9f + glm::vec3(0, 0.02f, 0), d * 0.9f, c * 0.9f});
        // The floor inside.
        Triangle(mesh,
                 glm::vec3(0.0f, -1.0f, 0.0f),
                 {a * 0.9f + glm::vec3(0, 0.02f, 0),
                  b * 0.9f + glm::vec3(0, 0.02f, 0),
                  {0.0f, 0.02f, 0.0f}});
        // The rim joins the two walls.
        Triangle(mesh, glm::vec3(0.0f, -1.0f, 0.0f), {c, d, c * 0.9f});
        Triangle(mesh, glm::vec3(0.0f, -1.0f, 0.0f), {d, d * 0.9f, c * 0.9f});
    }
    return Finish(std::move(mesh), "hearth/standin/pot");
}

MaterialPtr Material(const char* identity,
                     std::array<double, 3> color,
                     double roughness,
                     StaticGrain grain,
                     double glow = 0.0) {
    auto material = std::make_shared<StaticMaterial>();
    material->identity = identity;
    material->base_color = {color[0], color[1], color[2], 1.0};
    material->metallic = 0.0;
    material->roughness = roughness;
    material->grain = grain;
    if (glow > 0.0) {
        material->emissive = {1.0, 0.24, 0.05};
        material->emissive_strength = glow;
    }
    return material;
}

struct Parts {
    MeshPtr log = LogMesh();
    MeshPtr ring = RingMesh();
    MeshPtr ash = AshMesh();
    MeshPtr pot = PotMesh();
    MaterialPtr iron = Material("hearth/standin/pot", {0.07, 0.07, 0.075}, 0.55, StaticGrain::None);
    // Food as it cooks: raw, done, burnt.
    std::array<MaterialPtr, 3> food{
        Material("hearth/standin/food_raw", {0.62, 0.36, 0.32}, 0.5, StaticGrain::None),
        Material("hearth/standin/food_done", {0.46, 0.27, 0.12}, 0.6, StaticGrain::None),
        Material("hearth/standin/food_burnt", {0.03, 0.027, 0.025}, 0.95, StaticGrain::None)};
    MaterialPtr stone =
        Material("hearth/standin/stone", {0.24, 0.235, 0.225}, 0.92, StaticGrain::Stone);
    MaterialPtr dry = Material("hearth/standin/wood", {0.3, 0.19, 0.11}, 0.85, StaticGrain::Wood);
    MaterialPtr wet = Material("hearth/standin/wet", {0.12, 0.075, 0.045}, 0.45, StaticGrain::Wood);
    MaterialPtr charred =
        Material("hearth/standin/char", {0.03, 0.027, 0.025}, 0.95, StaticGrain::Wood);
    MaterialPtr alight =
        Material("hearth/standin/alight", {0.04, 0.03, 0.025}, 0.95, StaticGrain::Wood, 0.8);
    // By how much the embers glow; the first is cold ash.
    std::array<MaterialPtr, kGlowSteps + 1> bed{
        Material("hearth/standin/ash", {0.16, 0.155, 0.15}, 1.0, StaticGrain::None),
        Material("hearth/standin/glow_1", {0.1, 0.09, 0.085}, 1.0, StaticGrain::None, 0.3),
        Material("hearth/standin/glow_2", {0.08, 0.07, 0.065}, 1.0, StaticGrain::None, 0.8),
        Material("hearth/standin/glow_3", {0.06, 0.05, 0.045}, 1.0, StaticGrain::None, 1.4),
        Material("hearth/standin/glow_4", {0.05, 0.04, 0.035}, 1.0, StaticGrain::None, 2.0)};
};

const Parts& SharedParts() {
    static const Parts parts;
    return parts;
}

// 0 for no log, otherwise 1..4 by the fuel left.
std::int64_t Thickness(const FuelLog& log) {
    const std::uint64_t full = world::Hearths::Rules().DryLog().fuel;
    return static_cast<std::int64_t>((std::uint64_t{4} * log.fuel + full - 1) / full);
}

bool Wet(const FuelLog& log) {
    return log.moisture > world::Hearths::Rules().Tuning().wet_moisture;
}

std::int64_t Glow(const luminumbra::sim::FuelBedReadings& bed) {
    if (bed.state == FuelBedState::Burning)
        return kGlowSteps;
    return static_cast<std::int64_t>((bed.ember_milli * kGlowSteps + 999) / 1000);
}

MaterialPtr SlotMaterial(const Components::FuelBedSlot& slot) {
    const auto& parts = SharedParts();
    if (slot.fire == FuelLogFire::Burning)
        return parts.alight;
    if (slot.fire == FuelLogFire::Smothered)
        return parts.charred;
    return Wet(slot.log) ? parts.wet : parts.dry;
}

void Add(StaticDrawSnapshot& out,
         std::string node,
         const MeshPtr& mesh,
         const MaterialPtr& material,
         const glm::dmat4& place) {
    StaticDraw draw;
    draw.key.node_id = std::move(node);
    draw.material_id = material->identity;
    draw.mesh = mesh;
    draw.material = material;
    for (int column = 0; column < 4; ++column) {
        for (int row = 0; row < 4; ++row)
            draw.model[static_cast<std::size_t>(column * 4 + row)] = place[column][row];
    }
    out.draws.push_back(std::move(draw));
}

glm::dmat4 LogPlace(const glm::dvec3& at, double yaw, double thickness) {
    const auto turned =
        glm::rotate(glm::translate(glm::dmat4(1.0), at), yaw, glm::dvec3(0.0, 1.0, 0.0));
    return glm::scale(turned, glm::dvec3(1.0, thickness, thickness));
}

// A log shape turned about z, so that it stands, or lies along x.
glm::dmat4 Put(const glm::dvec3& at, double yaw, double tilt, double length, double thickness) {
    auto place = glm::rotate(glm::translate(glm::dmat4(1.0), at), yaw, glm::dvec3(0.0, 1.0, 0.0));
    place = glm::rotate(place, tilt, glm::dvec3(0.0, 0.0, 1.0));
    return glm::scale(place, glm::dvec3(length, thickness, thickness));
}

constexpr double kHalfTurn = 0.5 * std::numbers::pi;

// How far the food of one place has cooked: 0 raw, 1 done, 2 burnt.
std::size_t StageIndex(const world::CookPlace& place,
                       std::size_t holder,
                       const luminumbra::game::CookingTable* table) {
    if (table == nullptr || place.count == 0)
        return 0;
    std::vector<std::uint32_t> types;
    for (std::size_t i = 0; i < place.count; ++i)
        types.push_back(place.items[i].type);
    std::ranges::sort(types);
    const auto* recipe = table->Complete(holder, types);
    return recipe == nullptr ? 0
                             : static_cast<std::size_t>(luminumbra::game::CookingTable::StageOf(
                                   *recipe, place.progress));
}

// A rig over the flames whenever the spit or the pot holds something, then the food on it.
void AddCooking(StaticDrawSnapshot& out,
                const world::Hearth& hearth,
                const luminumbra::game::CookingTable* table) {
    const auto& parts = SharedParts();
    const auto& cook = hearth.cook;
    if (cook[0].count == 0 && cook[2].count == 0 && cook[1].count == 0)
        return;
    if (cook[0].count != 0 || cook[2].count != 0) {
        Add(out,
            "rig_stake_0",
            parts.log,
            parts.dry,
            Put({-0.45, 0.32, 0.0}, 0.0, kHalfTurn, 1.0, 1.3));
        Add(out,
            "rig_stake_1",
            parts.log,
            parts.dry,
            Put({0.45, 0.32, 0.0}, 0.0, kHalfTurn, 1.0, 1.3));
        Add(out, "rig_bar", parts.log, parts.dry, Put({0.0, 0.64, 0.0}, 0.0, 0.0, 1.6, 0.7));
    }
    for (std::size_t holder = 0; holder < cook.size(); ++holder) {
        const auto& place = cook[holder];
        if (place.count == 0)
            continue;
        const auto& material = parts.food[StageIndex(place, holder, table)];
        const std::string base = "cook_" + std::to_string(holder);
        if (holder == 2)
            Add(out,
                base + "_pot",
                parts.pot,
                parts.iron,
                glm::translate(glm::dmat4(1.0), {-0.2, 0.3, 0.0}));
        for (std::size_t i = 0; i < place.count; ++i) {
            const double n = static_cast<double>(i);
            glm::dmat4 at(1.0);
            if (holder == 0) // hung from the bar
                at = Put({0.2, 0.44, 0.0}, 0.0, kHalfTurn, 0.7, 1.6);
            else if (holder == 1) // lying in the embers
                at = Put({-0.12 + 0.24 * n, 0.07, 0.3}, 0.3 * n, 0.0, 0.7, 1.6);
            else // in the pot, showing over the rim
                at = Put({-0.2 + 0.09 * (n - 1.5), 0.47, 0.03 * (n - 1.5)}, 0.8 * n, 0.0, 0.3, 1.5);
            Add(out, base + "_" + std::to_string(i), parts.log, material, at);
        }
    }
}

StaticDrawSnapshot Shapes(const world::Hearth& hearth,
                          const luminumbra::game::CookingTable* table) {
    const auto& parts = SharedParts();
    const auto bed = world::Hearths::Rules().Read(hearth.bed);
    StaticDrawSnapshot out;
    Add(out, "ring", parts.ring, parts.stone, glm::dmat4(1.0));
    Add(out, "ash", parts.ash, parts.bed[static_cast<std::size_t>(Glow(bed))], glm::dmat4(1.0));
    for (std::size_t i = 0; i < hearth.bed.slots.size(); ++i) {
        const auto& slot = hearth.bed.slots[i];
        if (slot.log.fuel == 0)
            continue;
        // Two crossed pairs, one on the other.
        const double side = i % 2 == 0 ? -0.12 : 0.12;
        const bool upper = i >= 2;
        const glm::dvec3 at = upper ? glm::dvec3(side, 0.19, 0.0) : glm::dvec3(0.0, 0.06, side);
        Add(out,
            "slot_" + std::to_string(i),
            parts.log,
            SlotMaterial(slot),
            LogPlace(at,
                     upper ? 0.5 * std::numbers::pi : 0.0,
                     0.55 + 0.1125 * static_cast<double>(Thickness(slot.log))));
    }
    std::size_t stacked = 0;
    for (const auto& log : hearth.pile) {
        if (log.fuel == 0)
            continue;
        // Rows of four, three and one, beside the ring.
        const std::size_t row = stacked < 4 ? 0 : (stacked < 7 ? 1 : 2);
        const std::size_t place = stacked - std::array<std::size_t, 3>{0, 4, 7}[row];
        const double shift = 0.075 * static_cast<double>(row == 2 ? 3 : row);
        Add(out,
            "pile_" + std::to_string(stacked),
            parts.log,
            Wet(log) ? parts.wet : parts.dry,
            LogPlace({1.15 + shift + 0.15 * static_cast<double>(place),
                      0.13 * static_cast<double>(row),
                      0.0},
                     0.5 * std::numbers::pi,
                     1.0));
        ++stacked;
    }
    AddCooking(out, hearth, table);
    return out;
}

void AppendKey(const world::Hearth& hearth,
               const luminumbra::game::CookingTable* table,
               std::vector<std::int64_t>& key) {
    key.push_back(hearth.id);
    key.insert(key.end(), hearth.position_mm.begin(), hearth.position_mm.end());
    key.push_back(Glow(world::Hearths::Rules().Read(hearth.bed)));
    for (const auto& slot : hearth.bed.slots) {
        key.push_back(Thickness(slot.log));
        key.push_back(static_cast<std::int64_t>(slot.fire));
        key.push_back(Wet(slot.log));
    }
    for (const auto& log : hearth.pile)
        key.push_back(log.fuel == 0 ? 0 : (Wet(log) ? 2 : 1));
    for (std::size_t holder = 0; holder < hearth.cook.size(); ++holder) {
        const auto& place = hearth.cook[holder];
        key.push_back(place.count);
        key.push_back(static_cast<std::int64_t>(StageIndex(place, holder, table)));
        for (std::size_t i = 0; i < place.count; ++i)
            key.push_back(place.items[i].type);
    }
}

} // namespace

HearthSnapshot HearthDraws::Frame(std::span<const world::Hearth> hearths,
                                  const glm::vec3& eye,
                                  const luminumbra::game::ItemCatalogue* items) {
    const auto* table = items != nullptr ? items->Cooking().get() : nullptr;
    std::vector<const world::Hearth*> shown;
    std::vector<std::int64_t> key;
    for (const auto& hearth : hearths) {
        if (glm::distance(hearth.Position(), eye) > kReachMetres)
            continue;
        shown.push_back(&hearth);
        AppendKey(hearth, table, key);
    }
    if (shown.empty()) {
        m_key.clear();
        m_hearths.reset();
        m_world.reset();
        m_combined.reset();
        return nullptr;
    }
    if (m_hearths && key == m_key)
        return m_hearths;
    auto next = std::make_shared<StaticDrawSnapshot>();
    next->revision = ++m_revision;
    for (const auto* hearth : shown) {
        const glm::dmat4 place = glm::translate(glm::dmat4(1.0), glm::dvec3(hearth->Position()));
        Rendering::StaticMatrix4 matrix{};
        for (int column = 0; column < 4; ++column) {
            for (int row = 0; row < 4; ++row)
                matrix[static_cast<std::size_t>(column * 4 + row)] = place[column][row];
        }
        const auto placed = Rendering::PlaceStaticDraws(
            Shapes(*hearth, table), "hearth_" + std::to_string(hearth->id), matrix, m_revision);
        next->draws.insert(next->draws.end(), placed->draws.begin(), placed->draws.end());
    }
    m_key = std::move(key);
    m_hearths = std::move(next);
    return m_hearths;
}

HearthSnapshot HearthDraws::AddTo(HearthSnapshot world) {
    if (!m_hearths)
        return world;
    if (!world)
        return m_hearths;
    // Copied only when either side changed: a world has thousands of draws.
    if (m_combined && m_world == world && m_combined->revision == m_revision)
        return m_combined;
    auto combined = std::make_shared<StaticDrawSnapshot>(*world);
    combined->revision = m_revision;
    combined->draws.insert(combined->draws.end(), m_hearths->draws.begin(), m_hearths->draws.end());
    m_world = std::move(world);
    m_combined = std::move(combined);
    return m_combined;
}

} // namespace Luminumbra::Client::App
