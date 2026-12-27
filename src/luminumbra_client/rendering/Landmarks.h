#pragma once

#include "RenderFrameTypes.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <luminumbra/rendering/StaticScene.h>
#include <optional>
#include <span>
#include <string>

namespace Luminumbra::Rendering {

inline constexpr std::size_t kLandmarkLights = 8;
inline constexpr float kLandmarkRadius = 6;

struct CaveLightSite {
    std::uint64_t site;
};

struct Landmark {
    std::uint64_t site;
    PointLight light;
    std::string hum;
};

// A single candidate per placement across LOD changes. PointLight is the
// unshadowed deferred type. Unrelated gameplay lights keep their own budget.
inline void OfferLandmark(std::vector<Landmark>& result, const Landmark& item, glm::vec3 eye) {
    const auto key = [eye](const Landmark& entry) {
        const auto offset = entry.light.position - eye;
        return std::pair{glm::dot(offset, offset), entry.site};
    };

    const auto& light = item.light;
    if (!(light.radius > 0 && light.radius <= kLandmarkRadius && light.intensity > 0 &&
          std::isfinite(key(item).first)))
        return;
    const auto pos = std::ranges::lower_bound(result, key(item), {}, key);
    if (pos == result.end() && result.size() == kLandmarkLights)
        return;
    if (std::ranges::find(result, item.site, &Landmark::site) != result.end())
        return;
    result.insert(pos, item);
    if (result.size() > kLandmarkLights)
        result.pop_back();
}

inline void OfferAuthoredLights(std::vector<Landmark>& result,
                                const StaticDrawSnapshot& draws,
                                glm::vec3 eye,
                                float plant_gain = 0.f) {
    // Only the nearest active bloom spills onto neighbouring surfaces.
    // More distant masks still bloom in post without additional light-loop work.
    std::optional<Landmark> nearest;
    constexpr float cutoff = 12.f;
    float nearest_distance = cutoff;
    float next_distance = cutoff + 1.f;
    for (const auto& draw : draws.draws) {
        if (!draw.material || draw.material->landmark_radius <= 0)
            continue;
        const auto& mat = *draw.material;
        if (mat.living_glow && plant_gain <= 0)
            continue;
        // One source per instance, independent of primitive, material and LOD.
        std::uint64_t site = 14695981039346656037ULL;
        for (char c : draw.key.instance_id)
            site = (site ^ static_cast<unsigned char>(c)) * 1099511628211ULL;
        const auto& m = draw.model;
        const auto& rgb = mat.emissive;
        PointLight light{
            {static_cast<float>(m[12]), static_cast<float>(m[13]), static_cast<float>(m[14])},
            static_cast<float>(mat.landmark_radius),
            {static_cast<float>(rgb[0]), static_cast<float>(rgb[1]), static_cast<float>(rgb[2])},
            static_cast<float>(mat.glow_intensity * mat.glow_pulse)};
        if (!mat.living_glow) {
            OfferLandmark(result, {site, light, mat.landmark_hum}, eye);
            continue;
        }
        if (nearest && nearest->site == site)
            continue;
        // The plant origin sits at the roots. Centre the light on its luminous mesh.
        const auto& bounds = draw.world_bounds;
        for (int axis = 0; axis < 3; ++axis) {
            const auto i = static_cast<std::size_t>(axis);
            light.position[axis] = static_cast<float>((bounds.minimum[i] + bounds.maximum[i]) * .5);
        }
        const float distance = glm::distance(light.position, eye);
        if (distance < nearest_distance) {
            if (nearest)
                next_distance = nearest_distance;
            nearest = Landmark{site, light, {}};
            nearest_distance = distance;
        } else {
            next_distance = std::min(next_distance, distance);
        }
    }
    if (nearest) {
        // Fade the spill through zero when two plants exchange places in
        // the distance order. Their emissive masks remain steady throughout.
        const float handoff = glm::smoothstep(0.f, 1.f, next_distance - nearest_distance);
        const float range = 1.f - glm::smoothstep(8.f, cutoff, nearest_distance);
        nearest->light.intensity *= plant_gain * handoff * range;
        OfferLandmark(result, *nearest, eye);
    }
}

inline std::vector<Landmark> NearbyLandmarks(std::span<const Landmark> candidates, glm::vec3 eye) {
    std::vector<Landmark> result;
    for (const auto& item : candidates)
        OfferLandmark(result, item, eye);
    return result;
}

// At most one ambient bed. Duck it completely while a traversal cue is active.
struct LandmarkHum {
    std::string event;
    std::uint64_t site{};
    template<class Audio>
    void update(Audio& audio, std::span<const Landmark> nearest, bool traversal) {
        const auto it = std::ranges::find_if(nearest, [](const auto& l) { return !l.hum.empty(); });
        if (!event.empty() && (it == nearest.end() || it->site != site || it->hum != event)) {
            audio.StopAmbientLoop(event);
            event.clear();
        }
        if (it == nearest.end())
            return;
        if (event.empty()) {
            event = it->hum;
            site = it->site;
            audio.PlayAmbientLoop(event, it->light.position, it->light.radius);
        }
        audio.SetAmbientVolume(event, traversal ? 0.f : .08f);
    }
};
} // namespace Luminumbra::Rendering
