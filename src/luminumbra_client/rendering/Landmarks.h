#pragma once

#include "RenderFrameTypes.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <luminumbra/rendering/StaticScene.h>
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

inline void
OfferAuthoredLights(std::vector<Landmark>& result, const StaticDrawSnapshot& draws, glm::vec3 eye) {
    for (const auto& draw : draws.draws) {
        if (!draw.material || draw.material->landmark_radius <= 0)
            continue;
        const auto& mat = *draw.material;
        // One source per instance, independent of primitive, material and LOD.
        std::uint64_t site = 14695981039346656037ULL;
        for (char c : draw.key.instance_id)
            site = (site ^ static_cast<unsigned char>(c)) * 1099511628211ULL;
        const auto& m = draw.model;
        const auto& rgb = mat.emissive;
        OfferLandmark(
            result,
            {site,
             {{static_cast<float>(m[12]), static_cast<float>(m[13]), static_cast<float>(m[14])},
              static_cast<float>(mat.landmark_radius),
              {static_cast<float>(rgb[0]), static_cast<float>(rgb[1]), static_cast<float>(rgb[2])},
              static_cast<float>(mat.glow_intensity * mat.glow_pulse)},
             mat.landmark_hum},
            eye);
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
