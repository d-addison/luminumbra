#pragma once

// Static rocks, boulders and trunks that stand in a collision column. Engine values only, like
// the rest of the collision view. World::RockField and World::SceneSolids fill them.

#include <glm/glm.hpp>

#include <algorithm>
#include <compare>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace luminumbra::body {

// One collision proxy of a kit part, in part space: metres, +Y up.
struct RockSolid {
    enum class Kind : std::uint8_t {
        Box,
        Sphere,
        Capsule, // along +Y
        Hull
    };
    Kind kind = Kind::Box;
    glm::vec3 center{0.0f};        // box, sphere and capsule
    glm::vec3 half_extents{0.0f};  // box
    float radius = 0.0f;           // sphere and capsule
    float half_height = 0.0f;      // capsule cylinder
    std::vector<glm::vec3> points; // hull
};

struct RockShape {
    std::string part;
    std::vector<RockSolid> solids;
    float bottom = 0.0f;
    float height = 0.0f;
};

// Scenery hashes use all 64 bits. Keep their namespace separate from grown plant IDs.
struct RockPoseId {
    enum class Source : std::uint8_t {
        Scenery,
        Grown
    };
    std::uint64_t value;
    Source source;

    constexpr RockPoseId(std::uint64_t number, Source from = Source::Scenery)
        : value(number)
        , source(from) {}

    friend constexpr auto operator<=>(const RockPoseId&, const RockPoseId&) = default;
};

struct RockPose {
    RockPoseId id = 0;
    std::uint32_t shape = 0;
    glm::vec3 origin{0.0f}; // part origin: X and Z relative to the column corner, Y absolute
    float yaw = 0.0f;       // radians, right-handed about +Y
    float scale = 1.0f;
    float stretch = 1.0f; // of the height, on top of the scale

    bool operator==(const RockPose&) const = default;
};

struct ColumnRocks {
    std::shared_ptr<const std::vector<RockShape>> shapes;
    std::vector<RockPose> poses; // kit rocks, scenery, plants: each by ascending id
    std::uint64_t digest = 0;    // shapes and poses
};
using ColumnRocksPtr = std::shared_ptr<const ColumnRocks>;

struct RockBox {
    glm::vec3 center{0.0f};
    glm::vec3 half_extents{0.0f};
};

// The body controller only knows yawed boxes. Round proxies become the box with the same
// ground area and the same top, so a body stands at the height where Jolt puts it.
[[nodiscard]] inline RockBox BoxOf(const RockSolid& solid) {
    constexpr float kEqualArea = 0.8862269f; // sqrt(pi) / 2
    switch (solid.kind) {
        case RockSolid::Kind::Box:
            return {solid.center, solid.half_extents};
        case RockSolid::Kind::Sphere:
        case RockSolid::Kind::Capsule:
            return {solid.center,
                    {solid.radius * kEqualArea,
                     solid.radius + solid.half_height,
                     solid.radius * kEqualArea}};
        case RockSolid::Kind::Hull:
            break;
    }
    glm::vec3 low = solid.points.front();
    glm::vec3 high = low;
    for (const auto& point : solid.points) {
        low = glm::min(low, point);
        high = glm::max(high, point);
    }
    return {(low + high) * 0.5f, (high - low) * 0.5f};
}

// The same box where the pose puts it, still in part axes.
[[nodiscard]] inline RockBox BoxOf(const RockSolid& solid, const RockPose& pose) {
    RockBox box = BoxOf(solid);
    box.center *= pose.scale;
    box.half_extents *= pose.scale;
    if (pose.stretch != 1.0f) {
        box.center.y *= pose.stretch;
        box.half_extents.y *= pose.stretch;
    }
    return box;
}

} // namespace luminumbra::body
