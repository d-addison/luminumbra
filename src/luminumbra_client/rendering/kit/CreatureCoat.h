#pragma once

#include "SurfaceDetail.h"

#include <cmath>
#include <glm/geometric.hpp>
#include <glm/mat4x4.hpp>
#include <glm/vec4.hpp>
#include <optional>
#include <string_view>

namespace Luminumbra::Rendering::SurfaceStateModel {

// How strongly hair or barbs stretch the highlight, and how far they lie down
// the body rather than straight back along it. Zero strength is bare skin.
struct CreatureCoat {
    float strength = 0;
    float lay = 0;
};

inline constexpr CreatureCoat kFur{.7f, .6f};
inline constexpr CreatureCoat kFeathers{.85f, .15f};

// The coat a species names in the wildlife table.
[[nodiscard]] inline std::optional<CreatureCoat> CoatNamed(std::string_view name) {
    if (name == "fur")
        return kFur;
    if (name == "feathers")
        return kFeathers;
    if (name == "none")
        return CreatureCoat{};
    return std::nullopt;
}

// World direction the coat lies along, and the strength left at this distance.
[[nodiscard]] inline glm::vec4
CoatUniform(CreatureCoat coat, const glm::mat4& model, SurfaceView view) {
    const float strength = Unit(coat.strength) * Fade(view, kFinishEnd);
    const glm::vec3 back(model[2]);
    const float length = glm::length(back);
    if (strength <= 0 || !(length > 0) || !std::isfinite(length))
        return glm::vec4(0);
    const glm::vec3 lie = back / length - glm::vec3(0, Unit(coat.lay), 0);
    const float lie_length = glm::length(lie);
    return lie_length > 1e-3f ? glm::vec4(lie / lie_length, strength) : glm::vec4(0);
}

} // namespace Luminumbra::Rendering::SurfaceStateModel
