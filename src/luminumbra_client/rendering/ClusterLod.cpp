#include "ClusterLod.h"

#include <algorithm>
#include <cmath>
#include <glm/glm.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <tuple>
#include <utility>

namespace Luminumbra::Rendering {
namespace {
bool SameMember(const StaticDraw& a, const StaticDraw& b) {
    // Mesh and material are immutable. An intact-to-fractured replacement may
    // retain both the key and the transform, even the same number of triangles.
    return a.key == b.key && a.mesh == b.mesh && a.material == b.material && a.model == b.model &&
           a.variation == b.variation;
}

float Distance(const StaticBounds& box, glm::vec3 eye) {
    const glm::dvec3 camera(eye);
    const auto closest =
        glm::clamp(camera, glm::make_vec3(box.minimum.data()), glm::make_vec3(box.maximum.data()));
    return static_cast<float>(glm::distance(camera, closest));
}
} // namespace

void ClusterLod::Import(std::shared_ptr<const StaticDrawSnapshot> placed) {
    if (source == placed) {
        return;
    }
    selected.reset();
    auto previous = std::exchange(source, std::move(placed));
    auto oldCells = std::exchange(cells, {});
    if (!source) {
        return;
    }

    // Partition only placed geometry. Keep primitives of a given placement together.
    std::map<std::string, const StaticDraw*> pivots;
    for (const auto& draw : source->draws) {
        const auto& key = draw.key;
        auto& pivot = pivots[key.instance_id];
        if (!pivot || std::tie(key.node_id, key.primitive_index) <
                          std::tie(pivot->key.node_id, pivot->key.primitive_index)) {
            pivot = &draw;
        }
    }
    for (std::size_t i = 0; i < source->draws.size(); ++i) {
        const auto& pivot = pivots.at(source->draws[i].key.instance_id)->model;
        std::array<double, 3> key{};
        for (std::size_t axis = 0; axis < 3; ++axis) {
            key[axis] = std::floor(pivot[12 + axis] / 32 + .5);
        }
        cells[key].members.push_back(i);
    }
    for (auto& [key, cell] : cells) {
        const auto old = oldCells.find(key);
        if (old != oldCells.end() &&
            std::ranges::equal(cell.members, old->second.members, [&](auto a, auto b) {
                return SameMember(source->draws[a], previous->draws[b]);
            })) {
            cell.proxy = std::move(old->second.proxy);
            cell.history = old->second.history;
            continue;
        }
        if (cell.members.size() < 2 || cell.members.size() > budget) {
            continue;
        }
        std::vector<const StaticDraw*> parts;
        std::size_t triangles = 0;
        for (auto index : cell.members) {
            const auto& part = source->draws[index];
            parts.push_back(&part);
            if (part.mesh) {
                triangles += part.mesh->indices.size() / 3;
            }
        }
        if (std::ranges::any_of(parts, [&](const StaticDraw* part) {
                return part->key.instance_id != parts.front()->key.instance_id;
            })) {
            cell.proxy = BuildClusterProxy(parts, std::min(budget, triangles / 2));
        }
    }
}

std::shared_ptr<const StaticDrawSnapshot> ClusterLod::Select(const LodView& view, glm::vec3 eye) {
    if (!source) {
        return {};
    }
    bool anyProxy = false;
    for (auto& [key, cell] : cells) {
        if (!cell.proxy.has_value()) {
            continue;
        }
        const auto& proxy = *cell.proxy;
        const float distance = Distance(proxy.draw.world_bounds, eye);
        const auto errors = std::to_array<float>({0, proxy.max_deviation_m});
        // Zero is a measured, exact surface here. Its switch and band both collapse
        // to the box, whereas a zero in a kit manifest means missing metadata.
        const bool exact = proxy.max_deviation_m == 0 && distance > 0 && view.focalPixels > 0 &&
                           std::isfinite(view.focalPixels);
        const auto choice =
            exact ? LodChoice{1, 1} : SelectMeshLod(view, distance, 1, errors, 0, cell.history);
        if (choice.history != cell.history) {
            selected.reset();
            cell.history = choice.history;
        }
        anyProxy |= choice.level == 1;
    }
    if (!anyProxy) {
        return source;
    }
    if (!selected) {
        // Preserve input order for every unswapped draw, including transparent surfaces.
        std::vector<const StaticDraw*> draws;
        draws.reserve(source->draws.size());
        for (const auto& draw : source->draws) {
            draws.push_back(&draw);
        }
        for (const auto& [key, cell] : cells) {
            if (cell.history == 1 && cell.proxy.has_value()) {
                const StaticDraw* proxyDraw = &cell.proxy.value().draw;
                for (auto index : cell.members) {
                    draws[index] = nullptr;
                }
                draws[cell.members.front()] = proxyDraw;
            }
        }
        auto snapshot = std::make_shared<StaticDrawSnapshot>();
        snapshot->revision = source->revision;
        for (const auto* draw : draws) {
            if (draw) {
                snapshot->draws.push_back(*draw);
            }
        }
        selected = std::move(snapshot);
    }
    return selected;
}
} // namespace Luminumbra::Rendering
