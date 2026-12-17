#pragma once

#include "FarVolumeRenderMesh.h"
#include "FarWorldSelection.h"
#include <algorithm>
#include <cmath>
#include <glm/glm.hpp>
#include <limits>
#include <optional>

namespace Luminumbra::Rendering {

// Mirrors the ladder shader, including water and the jittered projection.
// A missing bound, an ambiguous edge or an unproven child keeps the draw.
struct FarTileVisibility {
    glm::mat4 projection;
    glm::mat3 rotation;
    // Preserve terrain submission evidence for possible tree impostors. A
    // visible canopy can overhang an entirely clipped patch of ground.
    struct Roots {
        glm::vec2 lo{std::numeric_limits<float>::infinity()};
        glm::vec2 hi{-std::numeric_limits<float>::infinity()};
        void Include(glm::vec3 point) {
            const glm::vec2 xz(point.x, point.z);
            lo = glm::min(lo, xz);
            hi = glm::max(hi, xz);
        }
    } roots{};

    bool Culled(const FarWorldDrawCommand& command,
                const std::optional<FarVolumeRenderBounds>& bounds) const noexcept {
        if (!bounds)
            return false;
        const float edge = command.tile_edge_meters;
        const glm::vec2 base(command.world_origin[0], command.world_origin[2]);
        if (glm::all(glm::lessThanEqual(base, roots.hi)) &&
            glm::all(glm::greaterThanEqual(base + edge, roots.lo)))
            return false;
        const auto& lo = bounds->min;
        const auto& hi = bounds->max;
        const auto& o = command.relative_origin;
        const glm::vec3 origin(o[0], o[1], o[2]);
        const glm::vec3 extent = glm::max(glm::abs(lo), glm::abs(hi)) + glm::abs(origin);
        // Include roundoff from local + origin, rotation and projection even
        // when large terms cancel near a plane.
        const float guard =
            64 * std::numeric_limits<float>::epsilon() * (1 + extent.x + extent.y + extent.z);
        const glm::vec3 radius = glm::max(glm::abs(lo + origin), glm::abs(hi + origin));
        if (command.arrival_eligible &&
            glm::length(glm::vec2(radius.x, radius.z)) + guard < FarWorldFinerOuterRadius(edge) &&
            lo.x > guard && lo.z > guard && hi.x + guard < edge && hi.z + guard < edge &&
            std::all_of(
                command.child_local_y_spans.begin(),
                command.child_local_y_spans.end(),
                [&](const auto& span) { return lo.y > span[0] + guard && hi.y + guard < span[1]; }))
            return true;

        const float margin = guard * (1 + std::abs(projection[0][0]) + std::abs(projection[1][1]));
        unsigned outside = 63;
        for (unsigned i = 0; i < 8 && outside; ++i) {
            const glm::vec3 local(i & 1 ? hi.x : lo.x, i & 2 ? hi.y : lo.y, i & 4 ? hi.z : lo.z);
            const auto p = projection * glm::vec4(rotation * (local + origin), 1);
            // GL_ZERO_TO_ONE reversed depth. Only a common separating plane
            // proves the whole box invisible, including near-plane crossings.
            outside &= (p.x < -p.w - margin ? 1u : 0u) | (p.x > p.w + margin ? 2u : 0u) |
                       (p.y < -p.w - margin ? 4u : 0u) | (p.y > p.w + margin ? 8u : 0u) |
                       (p.z < -margin ? 16u : 0u) | (p.z > p.w + margin ? 32u : 0u);
        }
        return outside != 0;
    }
};
} // namespace Luminumbra::Rendering
