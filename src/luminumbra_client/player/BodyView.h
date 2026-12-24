#pragma once

#include "luminumbra_common/animation/BodyPose.h"
#include "luminumbra_common/body/BipedMotion.h"

#include <glm/glm.hpp>

#include <memory>

namespace Luminumbra::Rendering {
class Camera;

// The mesh author identifies a contiguous run of interior head triangles.
// No bone names, joint numbers or material guesses determine visibility.
struct BodyIndexRange {
    std::uint32_t first = 0;
    std::uint32_t count = 0;
};
enum class BodyPass {
    Local,
    Observer,
    Reflection,
    Shadow
};

struct BodyViewFrame {
    glm::mat4 model{1.0f};
    std::vector<float> palette;
    BodyIndexRange interior;
    luminumbra::body::Vec3i eye_mm;
    luminumbra::body::Vec3i camera_mm;
    std::int32_t yaw = 0;
    std::int32_t pitch = 0;
    std::int32_t roll = 0;
    bool retracted = false;
    bool third_person = false;
    bool aiming_down_sights = false;
    void Apply(Camera& camera) const;
};

// Shared by color, reflected and depth submissions. An invalid range never
// hides any geometry. Palette storage lives in the selected immutable frame.
struct BodyDrawPlan {
    std::span<const float> palette;
    std::array<BodyIndexRange, 2> ranges{};
};
[[nodiscard]] BodyDrawPlan PlanBodyDraw(const BodyViewFrame& frame,
                                        BodyPass pass,
                                        std::uint32_t joints,
                                        std::uint32_t indices);

struct BodyViewInput {
    const luminumbra::body::BodyProfile& profile;
    const luminumbra::body::RigGeometry& rig;
    const luminumbra::animation::BodyRoleMap& roles;
    const luminumbra::animation::Skeleton& skeleton;
    // Evaluated stance/trim pose before procedural head motion.
    const luminumbra::animation::Pose& pose;
    const luminumbra::body::BodyState& state;
    const luminumbra::body::BipedMemory& motion;
    std::uint16_t head_role;
    BodyIndexRange interior{};
    bool aiming = false;
    bool third_person = false;
    bool server_allows_third = false;
    std::int32_t comfort_ppm = 1'000'000;
    glm::vec3 root_correction{0.0f}; // metres, shared with the observer
    // Local look that no tick has committed yet, in view units.
    std::int32_t look_yaw = 0;
    std::int32_t look_pitch = 0;
};

// One evaluation per presented owner. Unknown cover or unusable bindings
// refuse the frame. No camera, authority state or animation clock is written.
[[nodiscard]] std::shared_ptr<const BodyViewFrame>
BuildBodyView(const BodyViewInput& input,
              const luminumbra::body::CandidateSet& cover,
              luminumbra::body::WorkBudget& budget);
} // namespace Luminumbra::Rendering
