#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <glm/vec3.hpp>

namespace Luminumbra::Rendering::Cloth {

// Metres, seconds and a consistent mass unit per point. Stretch, shear, compression and
// bend are compliances (zero is rigid). Wind is air velocity in the presentation frame.
struct Material {
    float weight = 1;
    float stretch = 0;
    float shear = 0;
    float compression = 0;
    float bend = 0;
    float damping = 0;
    float air_drag = 0;
    float wetness_factor = 0;
    float recovery = 0;
    float friction = 0;
};

struct Point {
    glm::vec3 rest{};
    float excursion = 0;
    std::uint32_t vertex = 0; // Sample this vertex after morphing and skinning.
};

using Edge = std::array<std::uint32_t, 2>;
using Triple = std::array<std::uint32_t, 3>;

struct Pin {
    std::uint32_t point = 0;
    float weight = 1;
};

// Blend displacements, preserving the skinned vertex's own detail and seams.
struct Binding {
    std::uint32_t vertex = 0;
    Triple points{};
    glm::vec3 weights{};
};

struct Capsule {
    std::string joint_a, joint_b;
    glm::vec3 a{}, b{}; // Each endpoint is local to its named joint.
    float radius = 0;
};

struct Level {
    float distance = 0; // Exclusive upper bound. Beyond the last level use skin only.
    std::uint32_t substeps = 1;
    std::uint32_t strain_passes = 0;
    bool detail = true;
};

struct Pattern {
    std::uint32_t version = 1;
    std::uint32_t vertices = 0;
    Material material;
    float teleport = 0.5f;
    float inertia = 1; // Fraction of root translation that the fabric resists.
    float strain_limit = 0.04f;
    std::vector<Point> points;
    std::vector<Edge> edges, shears, tethers;
    std::vector<Triple> bends, triangles;
    std::vector<Pin> pins;
    std::vector<Binding> bindings;
    std::vector<Capsule> capsules;
    std::vector<Level> levels;
};

class Asset {
public:
    using Ptr = std::shared_ptr<const Asset>;

    // All entry points share validation. Failure returns an empty pointer and a reason.
    static Ptr Create(Pattern data, std::string& error);
    static Ptr Decode(std::string_view json, std::string& error);
    static Ptr Load(const std::filesystem::path& path, std::string& error);

    const Pattern& data() const noexcept {
        return m_data;
    }
    const Level* level(float distance) const noexcept;

private:
    friend class Solver;
    struct Link {
        std::uint16_t a, b;
        float rest;
    };
    struct Bend {
        std::uint16_t a, b, c;
        float rest;
    };
    Asset() = default;
    Pattern m_data;
    std::vector<float> m_mobility;
    std::vector<Link> m_edges, m_shears, m_tethers;
    std::vector<Bend> m_bends;
};

} // namespace Luminumbra::Rendering::Cloth
