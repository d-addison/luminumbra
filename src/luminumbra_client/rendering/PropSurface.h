#pragma once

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
};

struct Swatch {
    glm::vec3 color;
    float opacity;
    glm::vec3 normal;
    float occlusion, roughness, metalness;
    Response response;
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
        const auto unit = [](float x) {
            return std::clamp(x, 0.0f, 1.0f);
        };
        for (const auto& stamp : ordered) {
            const auto p = stamp.uv_to_mask * glm::vec3(uv, 1);
            if (stamp.zone != zone || p.x < 0 || p.y < 0 || p.x > 1 || p.y > 1)
                continue;
            const bool exposed = stamp.layer == Stratum::Maker || stamp.layer == Stratum::Trade;
            const float alpha = stamp.opacity * stamp.mask * pixel.response.detail *
                                (exposed ? 1 - unit(e.wear) : 1);
            pixel.color = stamp.tint * alpha + pixel.color * (1 - alpha);
            const auto mixed = glm::mix(pixel.normal, stamp.normal, alpha);
            if (glm::dot(mixed, mixed) > 0)
                pixel.normal = glm::normalize(mixed);
            pixel.roughness = unit(pixel.roughness + stamp.roughness_delta * alpha);
        }
        pixel.color = glm::mix(pixel.color, finish.dirt, unit(e.dirt));
        pixel.color = glm::mix(pixel.color, finish.moss, unit(e.moss));
        pixel.color = glm::mix(pixel.color, finish.corrosion, unit(e.corrosion));
        pixel.color = glm::mix(pixel.color, finish.char_color, unit(e.char_fraction));
        const float wet = unit(e.wet + e.streak) * pixel.response.wetting;
        pixel.color *= 1 - unit(finish.wet_darkening * wet);
        pixel.roughness = unit(pixel.roughness - finish.wet_roughness_drop * wet);
        pixel.color = glm::mix(pixel.color, finish.snow, unit(e.snow));
        return pixel;
    }

private:
    Finish finish{};
    std::vector<Stamp> ordered;
};

} // namespace Luminumbra::Rendering::PropSurface
