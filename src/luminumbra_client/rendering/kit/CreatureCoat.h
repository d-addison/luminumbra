#pragma once

#include "SurfaceDetail.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <glm/geometric.hpp>
#include <glm/mat4x4.hpp>
#include <glm/vec4.hpp>
#include <string_view>
#include <utility>

namespace Luminumbra::Rendering::SurfaceStateModel {

// How strongly hair or barbs stretch the highlight, and how far they lie down
// the body rather than straight back along it. Zero strength is bare skin.
struct CreatureCoat {
    float strength = 0;
    float lay = 0;
};

inline constexpr CreatureCoat kFur{.7f, .6f};
inline constexpr CreatureCoat kFeathers{.85f, .15f};

// The words of a species id choose its coat. Anything unknown keeps bare skin.
[[nodiscard]] inline CreatureCoat CoatFor(std::string_view species_id) {
    constexpr auto words = std::to_array<std::pair<std::string_view, CreatureCoat>>({
        {"finch", kFeathers},
        {"heron", kFeathers},
        {"corvid", kFeathers},
        {"raven", kFeathers},
        {"crow", kFeathers},
        {"owl", kFeathers},
        {"hawk", kFeathers},
        {"bird", kFeathers},
        {"stalker", kFur},
        {"gloomstalker", kFur},
        {"grovestrider", kFur},
        {"grazer", kFur},
        {"moth", kFur},
        {"wolf", kFur},
        {"fox", kFur},
        {"bear", kFur},
        {"deer", kFur},
        {"hare", kFur},
    });
    while (!species_id.empty()) {
        const auto end = species_id.find_first_of("_-. ");
        for (const auto& [name, coat] : words)
            if (species_id.substr(0, end) == name)
                return coat;
        if (end == std::string_view::npos)
            break;
        species_id.remove_prefix(end + 1);
    }
    return {};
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
