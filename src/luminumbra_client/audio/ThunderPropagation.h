#pragma once

#include "AcousticMaterialTable.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <glm/vec3.hpp>
#include <optional>
#include <string>

namespace Luminumbra::Systems {
class PhysicsSystem;
struct StrikeEvent;
} // namespace Luminumbra::Systems

namespace Luminumbra::Client::Audio {

inline constexpr float kThunderSpeedOfSound = 343.0f;
inline constexpr std::size_t kMaxThunderReflections = 3;
inline constexpr std::size_t kThunderRayBudget = 12;

struct ThunderHit {
    glm::vec3 point{};
    glm::vec3 normal{};
    std::string material_id;
    bool dynamic_body = false;
};

using ThunderRaycast =
    std::function<std::optional<ThunderHit>(const glm::vec3& from, const glm::vec3& to)>;

struct ThunderReflection {
    float distance = 0.0f;
    float delay_seconds = 0.0f; // absolute time since flash, including wet pre-delay
    float volume_multiplier = 0.0f;
    float low_pass_hz = 0.0f;

    bool operator==(const ThunderReflection&) const = default;
};

// A value snapshot for one listener. No world references, device clock or mixer state.
struct ThunderCue {
    float delay_seconds = 0.0f;
    float distance = 0.0f;
    float volume_multiplier = 1.0f;
    float low_pass_hz = 20000.0f;
    float pre_delay_seconds = 0.0f;
    float occlusion = 0.0f;
    std::array<ThunderReflection, kMaxThunderReflections> reflections{};
    std::size_t reflection_count = 0;
    std::size_t rays_used = 0;

    bool operator==(const ThunderCue&) const = default;
};

// The returned query borrows physics for the duration of cue computation only.
[[nodiscard]] ThunderRaycast MakeThunderRaycast(const Systems::PhysicsSystem* physics);

[[nodiscard]] ThunderCue ComputeThunderCue(const glm::vec3& strike_position,
                                           const glm::vec3& listener,
                                           const AcousticMaterialTable& materials,
                                           const ThunderRaycast& raycast,
                                           float speed_of_sound = kThunderSpeedOfSound);

// The event stays owned by the simulation. Apply its strength once to every arrival.
[[nodiscard]] ThunderCue ComputeStrikeThunder(const Systems::StrikeEvent& strike,
                                              float ground_y,
                                              const glm::vec3& listener,
                                              const AcousticMaterialTable& materials,
                                              const ThunderRaycast& raycast);

// Account for time already spent in the presentation queue before scheduling on the device.
[[nodiscard]] std::uint64_t
ThunderDelayFrames(float delay_seconds, double elapsed_seconds, std::uint32_t sample_rate);

} // namespace Luminumbra::Client::Audio
