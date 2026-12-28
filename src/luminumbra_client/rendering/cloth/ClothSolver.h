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

// Fixed-60 Hz presentation accumulator. Consumes 1/Solver::kRate ticks from
// uneven render intervals so 30, 60 and 120 Hz render rates execute identical
// solver ticks over equal elapsed time.
class Accumulator {
public:
    static constexpr double kStep = 1.0 / 60.0;
    static constexpr std::uint32_t kMaxTicks = 4;

    // Accumulate a render frame interval in seconds and return the number of
    // fixed 60 Hz ticks due (0 on sub-tick intervals, clamped to kMaxTicks).
    // Non-finite or non-positive intervals return 0 without altering state.
    [[nodiscard]] std::uint32_t consume(double dt_seconds) noexcept;
    [[nodiscard]] double remainder() const noexcept {
        return m_ticks * kStep;
    }
    void reset() noexcept {
        m_ticks = 0;
    }

private:
    double m_ticks = 0;
};

// One instance per independently moving surface. Inputs are world-space metres in the
// order of the immutable asset. Advance exactly once per fixed presentation tick, before
// any camera pass. The output views live until the next step.
class Solver {
public:
    static constexpr int kRate = 60;
    // Maximum residual penetration allowed when repeated contact passes stop early.
    static constexpr float kContactTolerance = 1e-4f;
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
    // True when the last Simulated step refitted state: initial fit, Frame::teleport, a jump
    // beyond the asset's teleport distance, return from Frozen or Skinned, or recovery after a
    // non-finite distance or result. A frame rejected as Invalid before simulation (mismatched
    // spans or non-finite inputs) leaves the state untouched and requests no refit, so a caller
    // that needs one sets Frame::teleport on the next frame.
    [[nodiscard]] bool refitted() const noexcept {
        return m_refitted;
    }
    // Exactly one world-space delta per binding in asset order, only on Simulated.
    [[nodiscard]] bool displacements(std::span<glm::vec3> output) const noexcept;

private:
    struct Contact {
        Segment current{}, previous{};
        glm::vec3 axis{}, low{}, high{}, swept_low{}, swept_high{};
        float inverse_length_squared = 0;
        float radius = 0;
    };

    void prepare_contacts(std::span<const Segment> body,
                          glm::vec3 origin,
                          float t,
                          bool first_substep) noexcept;
    void resolve_point_contacts(std::size_t i,
                                std::uint32_t& group_mask,
                                std::optional<float> floor,
                                glm::vec3 floor_motion) noexcept;
    void contacts(std::optional<float> floor, glm::vec3 floor_motion, bool swept) noexcept;
    void project(float scale, float h, bool detail) noexcept;
    bool limit_strain(bool detail) noexcept;
    void compute_normals() noexcept;

    Asset::Ptr m_asset;
    std::vector<glm::vec3> m_x, m_start, m_velocity, m_skin, m_next, m_target, m_normals, m_world;
    std::vector<Segment> m_body;
    std::vector<Contact> m_contacts;
    glm::vec3 m_origin{};
    bool m_reset = true;
    bool m_refitted = false;
    Result m_result = Result::Skinned;
};
} // namespace Luminumbra::Rendering::Cloth
