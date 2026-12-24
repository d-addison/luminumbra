#pragma once

#include "../kit/GrainTiles.h"
#include "StaticFinishLod.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <glm/geometric.hpp>
#include <glm/vec2.hpp>
#include <glm/vec3.hpp>
#include <luminumbra/rendering/StaticScene.h>

namespace Luminumbra::Rendering {

// Metres covered by one UV unit, averaged over the surface. Zero means that the
// mesh has no usable UVs, so it takes no grain.
[[nodiscard]] inline float MetresPerUv(const StaticMesh& mesh) {
    double surface = 0, chart = 0;
    for (std::size_t i = 0; i + 2 < mesh.indices.size(); i += 3) {
        std::array<glm::dvec3, 3> p;
        std::array<glm::dvec2, 3> t;
        for (std::size_t corner = 0; corner < 3; ++corner) {
            const auto& vertex = mesh.vertices.at(mesh.indices[i + corner]);
            p.at(corner) = {vertex.position[0], vertex.position[1], vertex.position[2]};
            t.at(corner) = {vertex.uv[0], vertex.uv[1]};
        }
        surface += glm::length(glm::cross(p[1] - p[0], p[2] - p[0]));
        const auto a = t[1] - t[0], b = t[2] - t[0];
        chart += std::abs(a.x * b.y - a.y * b.x);
    }
    return chart > 1e-12 ? static_cast<float>(std::sqrt(surface / chart)) : 0.f;
}

struct MaterialGrain {
    SurfaceStateModel::Grain grain = SurfaceStateModel::Grain::None;
    bool guessed = false; // Relief is drawn, but only the id asked for it.
};

// The authored grain always wins, including an authored "none".
[[nodiscard]] inline MaterialGrain GrainOf(const StaticDraw& draw) {
    using SurfaceStateModel::Grain;
    switch (draw.material ? draw.material->grain : StaticGrain::Unset) {
        case StaticGrain::None:
            return {};
        case StaticGrain::Cloth:
            return {Grain::ClothWeave};
        case StaticGrain::Wood:
            return {Grain::WoodGrain};
        case StaticGrain::Leather:
            return {Grain::LeatherGrain};
        case StaticGrain::Stone:
            return {Grain::StoneGrain};
        case StaticGrain::Unset:
            break;
    }
    const auto guess = SurfaceStateModel::GrainFor(draw.material_id);
    return {guess, guess != Grain::None};
}

// Close-up relief of one submission. Repeats are per UV unit, ready to upload.
[[nodiscard]] inline SurfaceStateModel::DetailParameters
SelectStaticGrain(const StaticDraw& draw,
                  SurfaceStateModel::Grain grain,
                  float metres_per_uv,
                  const std::array<float, 3>& eye) {
    if (grain == SurfaceStateModel::Grain::None || !(metres_per_uv > 0))
        return {};
    const auto& m = draw.model;
    const glm::dvec3 x(m[0], m[1], m[2]), y(m[4], m[5], m[6]), z(m[8], m[9], m[10]);
    const double scale = std::cbrt(std::abs(glm::dot(x, glm::cross(y, z))));
    auto detail =
        SurfaceStateModel::Detail(SurfaceViewOf(draw, eye), SurfaceStateModel::GrainRequest(grain));
    detail.repeats_per_metre *= metres_per_uv * static_cast<float>(scale);
    return std::isfinite(detail.repeats_per_metre) ? detail : SurfaceStateModel::DetailParameters{};
}

} // namespace Luminumbra::Rendering
