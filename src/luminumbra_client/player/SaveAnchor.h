#pragma once

#include <glm/glm.hpp>

namespace Luminumbra::Client::Player {

// This is a saved coordinate convention. Neither the active rig nor a
// presentation offset can change the distance used by the inverse.
inline constexpr float kLegacyStandingHeight = 1.8f;
inline constexpr float kStandingEyeHeightFactor = 0.95f;
inline constexpr float kCrouchingEyeHeightFactor = 0.9f;

// Keep the legacy call signatures until the frame controller is retired.
inline constexpr float StandingEyeHeight(float = kLegacyStandingHeight) {
    return kLegacyStandingHeight * kStandingEyeHeightFactor;
}

inline glm::vec3 SavedSpawnAnchorForFeet(const glm::vec3& feet, float = kLegacyStandingHeight) {
    return feet + glm::vec3(0.0f, StandingEyeHeight(), 0.0f);
}

inline glm::vec3 FeetFromSpawnAnchor(const glm::vec3& anchor, float = kLegacyStandingHeight) {
    return anchor - glm::vec3(0.0f, StandingEyeHeight(), 0.0f);
}

inline glm::vec3 SavedSpawnAnchor(bool noclip, const glm::vec3& feet, const glm::vec3& camera) {
    return noclip ? camera : SavedSpawnAnchorForFeet(feet);
}

} // namespace Luminumbra::Client::Player
