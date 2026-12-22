#pragma once

#include "ClusteredLights.h"
#include "RenderFrameTypes.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <span>
#include <vector>

namespace Luminumbra::Rendering {

struct PointLightCandidate {
    PointLight light;
    float d2 = 0.0f;
};

// Model the lower channel with one point above the terrain. Its energy depends
// on the event, independent of camera distance and screen-space bolt clipping.
inline std::optional<LocalLight> StrikeLight(const LiveStrikeFlash& flash, glm::vec3 tint) {
    if (!flash.source || !(flash.pulse > 0.0f) || !std::isfinite(flash.pulse))
        return std::nullopt;
    const auto& strike = flash.source->event;
    if (!std::isfinite(strike.world_x) || !std::isfinite(strike.world_z) ||
        !std::isfinite(flash.source->ground_y) || !std::isfinite(strike.magnitude) ||
        !(strike.magnitude > 0.0f))
        return std::nullopt;

    std::uint32_t id = strike.storm_salt;
    for (const auto word : {static_cast<std::uint32_t>(strike.strike_tick),
                            static_cast<std::uint32_t>(strike.strike_tick >> 32),
                            std::bit_cast<std::uint32_t>(strike.world_x),
                            std::bit_cast<std::uint32_t>(strike.world_z)})
        id = (id ^ word) * 16777619u;
    const float strength = std::min(strike.magnitude, 1.0f);
    LocalLight light;
    light.id = id;
    light.position = {strike.world_x, flash.source->ground_y + 24.0f, strike.world_z};
    light.radius = 80.0f + 120.0f * strength;
    light.color = tint;
    light.intensity = 3.0f * strength;
    return light;
}

// ComposeLiveStrikes already ranks flashes by pulse with stable schedule ties.
// Reserve a bounded prefix for those lights and spend the remaining slots on
// the nearest ordinary lights. The same list feeds deferred and particle draws.
inline std::size_t GatherFramePointLights(std::span<PointLightCandidate> candidates,
                                          const LightningRenderState& lightning,
                                          std::vector<PointLight>& output,
                                          std::size_t budget = kLegacyUniformLightLimit) {
    output.clear();
    budget = std::min<std::size_t>(budget, kLegacyUniformLightLimit);
    if (lightning.active && lightning.pulse_intensity > 0.0f) {
        const auto count = std::min(lightning.flashes.count, kMaxLiveStrikeFlashes);
        for (std::size_t i = 0; i < count && output.size() < budget; ++i) {
            const auto light = StrikeLight(lightning.flashes.entries[i], lightning.pulse_color);
            if (light)
                output.push_back({light->position, light->radius, light->color, light->intensity});
        }
    }
    const auto flash_count = output.size();
    const auto remaining = budget - flash_count;
    if (remaining == 0)
        return flash_count;
    if (candidates.size() > remaining) {
        std::nth_element(candidates.begin(),
                         candidates.begin() + static_cast<std::ptrdiff_t>(remaining),
                         candidates.end(),
                         [](const auto& a, const auto& b) { return a.d2 < b.d2; });
        candidates = candidates.first(remaining);
    }
    for (const auto& candidate : candidates)
        output.push_back(candidate.light);
    return flash_count;
}

} // namespace Luminumbra::Rendering
