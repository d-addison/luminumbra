#include "app/StandInShapes.h"

#include "app/KitBrowser.h"

#include "luminumbra_common/game/ItemCatalogue.h"

#include <cstdint>
#include <glm/glm.hpp>
#include <limits>
#include <map>
#include <utility>
#include <vector>

namespace Luminumbra::Client::App {
namespace {

using Rendering::StaticDraw;
using Rendering::StaticDrawSnapshot;
using Rendering::StaticGrain;
using Rendering::StaticMaterial;
using Rendering::StaticMesh;

void AddBox(StaticMesh& mesh, const StandInBox& box) {
    constexpr std::array<std::array<float, 2>, 4> kCorners{{{-1, -1}, {1, -1}, {1, 1}, {-1, 1}}};
    for (int axis = 0; axis < 3; ++axis) {
        for (const float side : {-1.0f, 1.0f}) {
            glm::vec3 normal(0.0f), along(0.0f);
            normal[axis] = side;
            along[(axis + 1) % 3] = 1.0f;
            // Seen from outside, the corners go counter-clockwise on every face.
            const glm::vec3 across = glm::cross(normal, along);
            const auto base = static_cast<std::uint32_t>(mesh.vertices.size());
            for (const auto& [u, v] : kCorners) {
                const glm::vec3 at = box.centre + box.half * (normal + u * along + v * across);
                mesh.vertices.push_back({{at.x, at.y, at.z},
                                         {normal.x, normal.y, normal.z},
                                         {0.5f + 0.5f * u, 0.5f + 0.5f * v}});
            }
            for (const std::uint32_t corner : {0u, 1u, 2u, 0u, 2u, 3u})
                mesh.indices.push_back(base + corner);
        }
    }
}

struct Look {
    const char* name;
    std::vector<StandInBox> boxes;
    std::array<double, 3> color;
    double roughness;
    StaticGrain grain = StaticGrain::None;
};

std::vector<Look> Looks() {
    return {
        {"log", {{{}, {0.3f, 0.055f, 0.055f}}}, {0.3, 0.19, 0.11}, 0.85, StaticGrain::Wood},
        {"stone",
         {{{}, {0.08f, 0.05f, 0.065f}}, {{0.01f, 0.0f, 0.0f}, {0.055f, 0.06f, 0.045f}}},
         {0.3, 0.295, 0.28},
         0.92,
         StaticGrain::Stone},
        {"root",
         {{{}, {0.1f, 0.025f, 0.025f}}, {{0.06f, 0.0f, 0.02f}, {0.03f, 0.035f, 0.035f}}},
         {0.42, 0.27, 0.14},
         0.9},
        {"fish",
         {{{}, {0.12f, 0.04f, 0.022f}}, {{-0.145f, 0.0f, 0.0f}, {0.025f, 0.05f, 0.006f}}},
         {0.36, 0.42, 0.45},
         0.35},
        {"berries",
         {{{-0.025f, 0.0f, 0.0f}, {0.02f, 0.02f, 0.02f}},
          {{0.025f, 0.0f, 0.012f}, {0.02f, 0.02f, 0.02f}},
          {{0.0f, 0.02f, -0.02f}, {0.02f, 0.02f, 0.02f}}},
         {0.33, 0.05, 0.12},
         0.4},
        {"greens",
         {{{}, {0.035f, 0.04f, 0.035f}},
          {{0.0f, 0.03f, 0.0f}, {0.08f, 0.015f, 0.03f}},
          {{0.0f, 0.03f, 0.0f}, {0.03f, 0.018f, 0.08f}}},
         {0.16, 0.33, 0.1},
         0.8},
        {"seeds", {{{}, {0.04f, 0.03f, 0.03f}}}, {0.5, 0.41, 0.25}, 0.95},
        {"power_cell",
         {{{}, {0.045f, 0.085f, 0.045f}}, {{0.0f, 0.09f, 0.0f}, {0.032f, 0.015f, 0.032f}}},
         {0.22, 0.36, 0.42},
         0.38},
        {"relic_spade",
         {{{}, {0.03f, 0.24f, 0.03f}},
          {{0.0f, -0.25f, 0.0f}, {0.085f, 0.095f, 0.02f}},
          {{0.0f, 0.23f, 0.0f}, {0.075f, 0.025f, 0.025f}}},
         {0.34, 0.36, 0.38},
         0.45},
        {"relic_tamper",
         {{{}, {0.03f, 0.22f, 0.03f}},
          {{0.0f, -0.22f, 0.0f}, {0.11f, 0.055f, 0.11f}},
          {{0.0f, 0.21f, 0.0f}, {0.08f, 0.025f, 0.025f}}},
         {0.34, 0.36, 0.38},
         0.48},
    };
}

} // namespace

std::shared_ptr<const StaticMesh> StandInMesh(std::string identity,
                                              std::span<const StandInBox> boxes) {
    StaticMesh mesh;
    mesh.identity = std::move(identity);
    mesh.bounds.minimum.fill(std::numeric_limits<float>::max());
    mesh.bounds.maximum.fill(std::numeric_limits<float>::lowest());
    for (const auto& box : boxes) {
        AddBox(mesh, box);
        for (int axis = 0; axis < 3; ++axis) {
            const auto i = static_cast<std::size_t>(axis);
            const float low = box.centre[axis] - box.half[axis];
            const float high = box.centre[axis] + box.half[axis];
            if (low < mesh.bounds.minimum[i])
                mesh.bounds.minimum[i] = low;
            if (high > mesh.bounds.maximum[i])
                mesh.bounds.maximum[i] = high;
        }
    }
    return std::make_shared<const StaticMesh>(std::move(mesh));
}

std::shared_ptr<const StaticMaterial> StandInMaterial(std::string identity,
                                                      const std::array<double, 3>& color,
                                                      double roughness,
                                                      StaticGrain grain,
                                                      double metallic) {
    StaticMaterial material;
    material.identity = std::move(identity);
    material.base_color = {color[0], color[1], color[2], 1.0};
    material.metallic = metallic;
    material.roughness = roughness;
    material.grain = grain;
    return std::make_shared<const StaticMaterial>(std::move(material));
}

StaticDraw StandInDraw(std::string node,
                       std::shared_ptr<const StaticMesh> mesh,
                       std::shared_ptr<const StaticMaterial> material) {
    StaticDraw draw;
    draw.key.node_id = std::move(node);
    draw.material_id = material->identity;
    draw.mesh = std::move(mesh);
    draw.material = std::move(material);
    return draw;
}

const StandInItem* FindStandInItem(std::string_view fallback) {
    static const auto items = [] {
        std::map<std::string, StandInItem, std::less<>> all;
        for (const auto& look : Looks()) {
            const std::string id = std::string("item/standin/") + look.name;
            auto mesh = StandInMesh(id, look.boxes);
            StandInItem item;
            item.half_height = -static_cast<double>(mesh->bounds.minimum[1]);
            auto draws = std::make_shared<StaticDrawSnapshot>();
            draws->draws.push_back(
                StandInDraw(look.name,
                            std::move(mesh),
                            StandInMaterial(id, look.color, look.roughness, look.grain)));
            item.draws = std::move(draws);
            all.emplace(look.name, std::move(item));
        }
        return all;
    }();
    const auto found = items.find(fallback);
    return found == items.end() ? nullptr : &found->second;
}

std::optional<KitPlacement> ItemModel(std::optional<KitPlacement> installed,
                                      const luminumbra::game::ItemCatalogue* items,
                                      std::uint32_t type) {
    const auto* item = items ? items->FindByType(type) : nullptr;
    if (!item)
        return installed;
    if (!installed || !installed->draws) {
        const auto* look = FindStandInItem(item->fallback);
        if (!look)
            return installed;
        installed.emplace();
        installed->draws = look->draws;
        installed->position = {0.0, -look->half_height, 0.0}; // It stands on the ground.
    }
    if (installed->material.empty())
        installed->material = item->sound;
    return installed;
}

} // namespace Luminumbra::Client::App
