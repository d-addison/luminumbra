#pragma once

// The pitch change of a sound whose source or listener moves. The mixer asks once per game
// update, on the control thread, and plays the result through the voice's pitch, which the
// audio thread already smooths. Nothing here touches the audio thread.

#include <glm/geometric.hpp>
#include <glm/vec3.hpp>

#include <algorithm>
#include <cmath>

namespace Luminumbra::Client::Audio {

inline constexpr float kSpeedOfSound = 343.0f; // m/s in air
// Anything faster than this between two updates is a jump (a teleport, a new world, a respawn),
// not motion. It takes no part in the pitch.
inline constexpr float kMaxDopplerSpeed = 120.0f;
// About four semitones either way, however fast the closing speed.
inline constexpr float kMinDopplerRatio = 0.8f;
inline constexpr float kMaxDopplerRatio = 1.25f;

// Playback-rate ratio for a sound that stood at source_from and now stands at source_to while
// the listener moved from listener_from to listener_to over dt seconds. 1 when nothing moves
// along the line between them, when dt is not positive or not finite, when any position is not
// finite, and when either side jumped.
[[nodiscard]] inline float DopplerRatio(const glm::vec3& listener_from,
                                        const glm::vec3& listener_to,
                                        const glm::vec3& source_from,
                                        const glm::vec3& source_to,
                                        float dt) noexcept {
    if (!(dt > 0.0f) || !std::isfinite(dt))
        return 1.0f;
    const glm::vec3 listener_velocity = (listener_to - listener_from) / dt;
    const glm::vec3 source_velocity = (source_to - source_from) / dt;
    const float listener_speed = glm::length(listener_velocity);
    const float source_speed = glm::length(source_velocity);
    if (!(listener_speed <= kMaxDopplerSpeed) || !(source_speed <= kMaxDopplerSpeed))
        return 1.0f; // Also false for NaN.
    const glm::vec3 line = source_to - listener_to;
    const float distance = glm::length(line);
    if (!(distance > 1e-3f))
        return 1.0f;
    const glm::vec3 toward_source = line / distance;
    const float listener_closing = glm::dot(listener_velocity, toward_source);
    const float source_closing = -glm::dot(source_velocity, toward_source);
    const float ratio = (kSpeedOfSound + listener_closing) / (kSpeedOfSound - source_closing);
    return std::clamp(ratio, kMinDopplerRatio, kMaxDopplerRatio);
}

} // namespace Luminumbra::Client::Audio
