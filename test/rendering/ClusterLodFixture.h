#pragma once

#include <glm/glm.hpp>
#include <luminumbra/rendering/StaticScene.h>
#include <memory>
#include <string>
#include <utility>

namespace Luminumbra::TestSupport::Cluster {
using namespace Rendering;

// Subdivide each octahedron face once. Independent corners exercise the position weld.
inline std::shared_ptr<const StaticMesh> Stone(bool broken) {
    auto mesh = std::make_shared<StaticMesh>();
    mesh->identity = broken ? "rubble" : "stone";
    mesh->bounds = {{-1, -1, -1}, {1, broken ? .1 : 1.0, 1}};
    const auto vertex = [&](glm::vec3 point) {
        if (broken && point.y > 0) {
            point.y *= .1f;
        }
        const auto normal = glm::normalize(point);
        mesh->indices.push_back(static_cast<std::uint32_t>(mesh->vertices.size()));
        mesh->vertices.push_back({{point.x, point.y, point.z}, {normal.x, normal.y, normal.z}, {}});
    };
    for (float x : {-1.f, 1.f}) {
        for (float y : {-1.f, 1.f}) {
            for (float z : {-1.f, 1.f}) {
                glm::vec3 a(x, 0, 0), b(0, y, 0), c(0, 0, z);
                if (x * y * z < 0) {
                    std::swap(b, c);
                }
                const auto ab = glm::normalize(a + b);
                const auto bc = glm::normalize(b + c);
                const auto ca = glm::normalize(c + a);
                for (auto p : {a, ab, ca, b, bc, ab, c, ca, bc, ab, bc, ca}) {
                    vertex(p);
                }
            }
        }
    }
    return mesh;
}

inline constexpr std::size_t kBudget = 24;

inline std::shared_ptr<StaticDrawSnapshot> Reference() {
    auto scene = std::make_shared<StaticDrawSnapshot>();
    scene->revision = 1;
    const auto stone = Stone(false);
    for (int i = 0; i < 3; ++i) {
        auto& draw = scene->draws.emplace_back();
        draw.key = {"part_" + std::to_string(i), "body", 0};
        draw.mesh = stone;
        auto material = std::make_shared<StaticMaterial>();
        material->identity = i == 0 ? "masonry" : "rock";
        material->base_color = {i == 0 ? .8 : .2, .5, .3, 1};
        draw.material_id = material->identity;
        draw.material = std::move(material);
        draw.model[12] = 3 * (i - 1);
        draw.model[14] = -8;
        draw.normal = {1, 0, 0, 0, 1, 0, 0, 0, 1};
        draw.world_bounds = {{draw.model[12] - 1, -1, -9}, {draw.model[12] + 1, 1, -7}};
    }
    return scene;
}

} // namespace Luminumbra::TestSupport::Cluster
