#pragma once

#include "RenderFrameTypes.h"
#include "SnowCoverModel.h"
#include "kit/SurfaceStateModel.h"
#include "luminumbra_common/props/MaterialResolver.h"

#include <glm/glm.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace Luminumbra::Rendering::PropSurface {

// CPU reference for compiled swatches. Only base RGB is sRGB. A vertex
// response is a normalized data attribute, independent of tint and opacity.
using Texel = std::array<std::uint8_t, 4>;
struct Response {
    float wind, wetting, detail, transmission;
};

inline Response
Decode(std::optional<Texel> texture, std::optional<glm::vec4> vertex, bool authored_required) {
    if (texture && vertex)
        throw std::invalid_argument("Ambiguous response mask");
    if (texture)
        return {(*texture)[0] / 255.0f,
                (*texture)[1] / 255.0f,
                (*texture)[2] / 255.0f,
                (*texture)[3] / 255.0f};
    if (vertex) {
        for (int i = 0; i < 4; ++i)
            if (!((*vertex)[i] >= 0 && (*vertex)[i] <= 1))
                throw std::invalid_argument("Unnormalized vertex response");
        return {vertex->r, vertex->g, vertex->b, vertex->a};
    }
    if (authored_required)
        throw std::invalid_argument("Missing authored response");
    return {0, 1, 1, 0};
}

enum class Stratum {
    Maker,
    Trade,
    Damage,
    Repair
};

struct Stamp {
    Stratum layer;
    std::string id;
    unsigned zone;
    glm::mat3 uv_to_mask{1};
    glm::vec3 tint{1};
    float opacity = 1;
    float mask = 1; // linear mask sample
    glm::vec3 normal{0, 0, 1};
    float roughness_delta = 0;
};

struct Finish {
    glm::vec3 dirt, moss, corrosion, char_color, snow;
    float wet_roughness_drop;
    float wet_darkening;
};

struct Exposure {
    float wear = 0, dirt = 0, moss = 0, corrosion = 0, char_fraction = 0;
    float wet = 0, streak = 0, snow = 0;
    float frost = 0, ice = 0, grime = 0, ember_glow = 0;
};

// Pass surfacePrecipitation(position) as (sky visibility, collection).
// The snow cover already integrates snowfall. Never accumulate a second time.
inline Exposure WeatherExposure(const WeatherRenderState& weather,
                                SnowCover::State snow,
                                float ambient_c,
                                float normal_up,
                                glm::vec2 precipitation) {
    using SurfaceStateModel::Unit;
    const auto& history = weather.surface.global;
    const float film = weather.surface.tick ? history.film : weather.rain_intensity;
    const float pores = weather.surface.tick ? history.pores : 0.f;
    const auto frozen = SurfaceStateModel::Freeze(
        {ambient_c, precipitation.x, normal_up, precipitation.y, snow.cover01, film, pores});
    const float wet = Unit(precipitation.x) * Unit(normal_up) *
                      Unit(std::max(Unit(film), Unit(pores)) * precipitation.y);
    return {.wet = wet, .snow = frozen.snow, .frost = frozen.frost, .ice = frozen.ice};
}

struct Swatch {
    glm::vec3 color;
    float opacity;
    glm::vec3 normal;
    float occlusion, roughness, metalness;
    Response response;
    float ember_glow = 0;
};

inline float Linear(std::uint8_t channel) {
    const float x = channel / 255.0f;
    return x <= 0.04045f ? x / 12.92f : std::pow((x + 0.055f) / 1.055f, 2.4f);
}

inline Swatch Base(Texel rgba, Texel arm, glm::vec3 normal, Response mask) {
    return {{Linear(rgba[0]), Linear(rgba[1]), Linear(rgba[2])},
            rgba[3] / 255.0f,
            glm::normalize(normal),
            arm[0] / 255.0f,
            arm[1] / 255.0f,
            arm[2] / 255.0f,
            mask};
}

// Blend in a common normal frame, before deposits. Preserve prop opacity
// and response masks even when the terrain completely covers the join.
inline Swatch
BlendContact(Swatch prop, const Swatch& terrain, const SurfaceStateModel::ContactSample& contact) {
    const auto weights = SurfaceStateModel::Contact(contact);
    if (weights.material <= 0)
        return prop;
    prop.color = glm::mix(prop.color, terrain.color, weights.material);
    prop.roughness = glm::mix(prop.roughness, terrain.roughness, weights.material);
    prop.metalness = glm::mix(prop.metalness, terrain.metalness, weights.material);
    prop.occlusion = glm::mix(prop.occlusion, terrain.occlusion, weights.material);
    if (weights.normal > 0) {
        const auto mixed = glm::mix(prop.normal, terrain.normal, weights.normal);
        if (glm::dot(mixed, mixed) > 0)
            prop.normal = glm::normalize(mixed);
    }
    return prop;
}

// Resolve once per instance. Stamps live in a common UV0 and exposure zone
// across LODs. Projection bounds clip a mark before compositing at a seam.
class Layers {
public:
    Layers(const Props::MaterialResolver<Finish>& rows,
           std::string_view material_id,
           std::span<const Stamp> stamps) {
        const auto* row = rows.Resolve(material_id);
        if (!row || stamps.size() > 8)
            throw std::invalid_argument("Invalid prop surface binding");
        finish = *row;
        for (const auto& stamp : stamps) {
            if (!Props::ValidId(stamp.id) || !(stamp.opacity >= 0 && stamp.opacity <= 1) ||
                !(stamp.mask >= 0 && stamp.mask <= 1) ||
                std::ranges::find(ordered, stamp.id, &Stamp::id) != ordered.end())
                throw std::invalid_argument("Invalid prop stamp");
            ordered.push_back(stamp);
        }
        std::ranges::sort(ordered, [](const Stamp& a, const Stamp& b) {
            return std::tie(a.layer, a.id) < std::tie(b.layer, b.id);
        });
    }

    [[nodiscard]] Swatch Shade(Swatch pixel, glm::vec2 uv, unsigned zone, const Exposure& e) const {
        using SurfaceStateModel::Unit;
        for (const auto& stamp : ordered) {
            const auto p = stamp.uv_to_mask * glm::vec3(uv, 1);
            if (stamp.zone != zone || p.x < 0 || p.y < 0 || p.x > 1 || p.y > 1)
                continue;
            const bool exposed = stamp.layer == Stratum::Maker || stamp.layer == Stratum::Trade;
            const float alpha = stamp.opacity * stamp.mask * pixel.response.detail *
                                (exposed ? 1 - Unit(e.wear) : 1);
            pixel.color = stamp.tint * alpha + pixel.color * (1 - alpha);
            const auto mixed = glm::mix(pixel.normal, stamp.normal, alpha);
            if (glm::dot(mixed, mixed) > 0)
                pixel.normal = glm::normalize(mixed);
            pixel.roughness = Unit(pixel.roughness + stamp.roughness_delta * alpha);
        }
        pixel.color = glm::mix(pixel.color, finish.dirt, Unit(e.dirt));
        pixel.color = glm::mix(pixel.color, finish.moss, Unit(e.moss));
        pixel.color = glm::mix(pixel.color, finish.corrosion, Unit(e.corrosion));
        const auto modulation = SurfaceStateModel::Modulate(zone, e.grime, e.wear, e.char_fraction);
        pixel.color *= modulation.albedo_scale;
        const auto soot = glm::min(finish.char_color, pixel.color * .25f);
        pixel.color = glm::mix(pixel.color, soot, modulation.char_fraction);
        pixel.roughness += (1.f - pixel.roughness) * modulation.roughness_gain;
        const float wet = Unit(e.wet + e.streak) * pixel.response.wetting;
        pixel.color *= 1 - Unit(finish.wet_darkening * wet);
        pixel.roughness = Unit(pixel.roughness - finish.wet_roughness_drop * wet);
        pixel.roughness = glm::mix(pixel.roughness, .08f, Unit(e.ice));
        const float cover = 1.f - (1.f - .5f * Unit(e.frost)) * (1.f - Unit(e.snow));
        pixel.color = glm::mix(pixel.color, finish.snow, cover);
        pixel.roughness = glm::mix(pixel.roughness, .9f, cover);
        pixel.ember_glow = Unit(e.ember_glow) * (1.f - cover);
        return pixel;
    }

private:
    Finish finish{};
    std::vector<Stamp> ordered;
};

} // namespace Luminumbra::Rendering::PropSurface
