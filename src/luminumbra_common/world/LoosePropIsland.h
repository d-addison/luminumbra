#pragma once

// Private to LooseProps: one running solver island.

#include "LooseProps.h"

#include <map>
#include <memory>
#include <vector>

namespace Luminumbra::world {

struct LooseProps::Island {
    std::uint64_t serial = 0;
    std::uint64_t lead = 0;
    glm::dvec3 origin{0.0};
    std::uint64_t age = 0; // solver ticks
    // As opened, which is what a restore must repeat. The floor is the ground at the lead.
    Systems::PropScene scene;
    std::map<std::uint64_t, std::uint64_t> kinds; // by body
    std::unique_ptr<Systems::PropIsland> solver;
    std::vector<Systems::PropInput> inputs; // only during a tick

    // Height of the floor at a place in the world.
    [[nodiscard]] double FloorAt(double x, double z) const {
        const auto& n = scene.floor_normal;
        return origin.y + scene.floor_y -
               (n[0] * (x - origin.x) + n[2] * (z - origin.z)) / static_cast<double>(n[1]);
    }
};

struct LooseProps::Hit {
    std::uint64_t id = 0;
    double energy_j = 0;
};

inline glm::vec3 PropVec(const Systems::PropVector& v) {
    return {v[0], v[1], v[2]};
}
inline Systems::PropVector PropArray(const glm::vec3& v) {
    return {v.x, v.y, v.z};
}

// Half the size of a turned shape along a direction, and its bounds' centre from the origin.
struct PropExtent {
    glm::dvec3 center{0.0};
    double half = 0;
};
[[nodiscard]] PropExtent
ExtentAlong(const World::PropShape& shape, const glm::quat& rotation, const glm::dvec3& direction);

} // namespace Luminumbra::world
