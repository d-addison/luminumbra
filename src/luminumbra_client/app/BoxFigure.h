#pragma once

// Writes a skinned mesh made of boxes, for things in a visited world that have no model yet.

#include <cstdint>
#include <filesystem>
#include <span>

#include <glm/vec3.hpp>

namespace Luminumbra::Client::App::BoxFigure {

struct Joint {
    const char* name;
    int parent;   // an earlier joint, or -1
    glm::vec3 at; // in the figure, which looks along +z
};
struct Box {
    glm::vec3 low;
    glm::vec3 high;
    std::uint8_t joint;
};

// False when the file could not be written. The sphere holds the figure in every pose.
[[nodiscard]] bool Write(const std::filesystem::path& path,
                         std::span<const Joint> bones,
                         std::span<const Box> boxes,
                         const glm::vec3& middle,
                         float radius);

} // namespace Luminumbra::Client::App::BoxFigure
