#pragma once

#include "ClothAsset.h"

#include <optional>
#include <span>

namespace Luminumbra::Rendering::Cloth {

struct Segment {
    glm::vec3 a{}, b{};
};

struct Frame {
    glm::vec3 gravity{0, -9.81f, 0};
    glm::vec3 wind{};
    std::optional<float> floor;
    float wetness = 0;
    float distance = 0;
    bool visible = true;
    bool teleport = false;
};

enum class Result {
    Simulated,
    Frozen,
    Skinned,
    Invalid
};

// One instance per independently moving surface. Inputs are world-space metres in the
// order of the immutable asset. Advance exactly once per fixed presentation tick, before
// any camera pass. The output views live until the next step.
class Solver {
public:
    static constexpr int kRate = 60;
    explicit Solver(Asset::Ptr asset);
    [[nodiscard]] Result step(const Frame& frame,
                              std::span<const glm::vec3> skin,
                              std::span<const Segment> body) noexcept;
    [[nodiscard]] std::span<const glm::vec3> positions() const noexcept {
        return m_world;
    }
    [[nodiscard]] std::span<const glm::vec3> velocities() const noexcept {
        return m_velocity;
    }
    [[nodiscard]] std::span<const glm::vec3> normals() const noexcept {
        return m_normals;
    }
    // Exactly one world-space delta per binding in asset order, only on Simulated.
    [[nodiscard]] bool displacements(std::span<glm::vec3> output) const noexcept;

private:
    struct Contact {
        Segment current{}, previous{};
        glm::vec3 axis{}, low{}, high{};
        float inverse_length_squared = 0;
        float radius = 0;
    };

    void prepare_contacts(std::span<const Segment> body, glm::vec3 origin, float t) noexcept;
    void contacts(std::optional<float> floor, glm::vec3 floor_motion) noexcept;
    void project(float scale, float h, bool detail) noexcept;
    bool limit_strain(bool detail) noexcept;
    void compute_normals() noexcept;

    Asset::Ptr m_asset;
    std::vector<glm::vec3> m_x, m_start, m_velocity, m_skin, m_next, m_target, m_normals, m_world;
    std::vector<Segment> m_body;
    std::vector<Contact> m_contacts;
    glm::vec3 m_origin{};
    bool m_reset = true;
    Result m_result = Result::Skinned;
};
} // namespace Luminumbra::Rendering::Cloth
