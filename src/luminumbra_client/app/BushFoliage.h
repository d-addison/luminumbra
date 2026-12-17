#pragma once

#include <array>
#include <cmath>
#include <glm/glm.hpp>

namespace Luminumbra::Client::App {

// A full UV quad for the existing procedural leaf cutout. Inputs are a finite
// centre, unit outward normal and positive half extents from the palette lobe.
inline std::array<glm::vec3, 4> BuildBushLeafCard(const glm::vec3& center,
                                                  const glm::vec3& normal,
                                                  float half_width,
                                                  float half_height) {
    const glm::vec3 reference = std::abs(normal.y) < 0.9f ? glm::vec3(0, 1, 0) : glm::vec3(1, 0, 0);
    // Vary the blade angle across the lobe and taper toward the tip. A
    // rectangular card's oval cutout becomes a disc when foreshortened.
    // Both the visible leaf and its shadow use this same four-vertex shape.
    const glm::vec3 tangent = glm::normalize(glm::cross(reference, normal));
    const float angle = 0.7f * normal.x + 0.45f * normal.y;
    const glm::vec3 blade =
        std::cos(angle) * tangent + std::sin(angle) * glm::cross(normal, tangent);
    const glm::vec3 right = blade * half_width;
    const glm::vec3 base = glm::cross(normal, blade) * half_height;
    const glm::vec3 tip = base * 0.35f;
    return {
        center - right - base, center + right - tip, center + right + tip, center - right + base};
}

} // namespace Luminumbra::Client::App
