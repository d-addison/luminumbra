#pragma once

#include "StormLighting.h"

#include <glm/geometric.hpp>
#include <luminumbra/rendering/LightAndEffectSubmissionQueue.h>

#include <span>

namespace Luminumbra::Rendering {

// Offer accepted mod lights beside the world's own. The nearest lights win the
// frame's fixed slots, whoever submitted them.
template<typename Candidates>
void AppendSubmittedLights(std::span<const AcceptedLightAndEffect> accepted,
                           const glm::vec3& camera,
                           Candidates& candidates) {
    for (const auto& entry : accepted) {
        const auto& request = entry.request;
        if (request.kind != LightAndEffectKind::Point)
            continue;
        const glm::vec3 position{request.position[0], request.position[1], request.position[2]};
        const PointLight light{.position = position,
                               .radius = request.radius_m,
                               .color = {request.color[0], request.color[1], request.color[2]},
                               .intensity = request.intensity,
                               .source_id = request.source_id,
                               // The queue refuses a mod's caster. Only the host's get here.
                               .casts_shadow = request.casts_shadow};
        const auto delta = position - camera;
        candidates.push_back({light, glm::dot(delta, delta)});
    }
}

} // namespace Luminumbra::Rendering
