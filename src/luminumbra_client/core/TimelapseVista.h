#pragma once

// Sky camera, pan and settle policy for the timelapse capture
// harness. Header-only and GL-free so the bounds and framing are unit-tested.

#include <glm/glm.hpp>

#include "StrictNumeric.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>

namespace Luminumbra::TimelapseVista {

inline constexpr int kMaxSettleFrames = 3600;
inline constexpr float kMaxPanDegreesPerFrame = 2.0f;

// Settle frames never drop below the harness default (streaming needs them) and
// never exceed one minute at 60 fps.
inline int ClampSettleFrames(int requested, int default_frames) {
    return std::clamp(requested, default_frames, std::max(default_frames, kMaxSettleFrames));
}

// The live clock rewrites the time of day every frame. The capture applies its own
// value while it drifts, for the moon camera, and for any explicit start time, also
// with a zero step. Otherwise a timelapse shows the live clock.
inline bool PinsTimeOfDay(int frames, float day_step, bool moon, bool explicit_start) {
    return frames > 0 && (day_step > 0.0f || moon || explicit_start);
}

// Settled snow pinned for a capture. Absent means the live accumulation decides.
inline std::optional<float> SettledSnow(bool requested, int percent) {
    if (!requested)
        return std::nullopt;
    return static_cast<float>(std::clamp(percent, 0, 100)) * 0.01f;
}

// Empty, malformed or non-finite input keeps the default (nullopt).
inline std::optional<float> ParsePanDegrees(const std::string& text) {
    float parsed = 0.0f;
    if (!Core::ParseNumber(text, parsed)) {
        return std::nullopt;
    }
    return std::clamp(parsed, -kMaxPanDegreesPerFrame, kMaxPanDegreesPerFrame);
}

struct Framing {
    glm::vec3 position{};
    glm::vec3 target{};
};

// Keep the complete 20%-of-height horizon audit window in the default 45-degree
// view. A target at +2 m put the horizon at 19.82% (317.16 / 1600): the window
// began above the framebuffer. Raising the target by 1/8 m gives a small margin
// while retaining the grove composition and the fixed camera position.
inline Framing GroveFraming(const glm::vec3& spawn) {
    return {spawn + glm::vec3(0.0f, 7.0f, 20.0f), spawn + glm::vec3(0.0f, 2.125f, 0.0f)};
}

inline Framing PlantFraming(const glm::vec3& spawn) {
    return {spawn + glm::vec3(0, 4, 22), spawn + glm::vec3(0, 3, 10)};
}

// A low camera near the horizon looking far toward the sunset side (the sun
// sets toward -x), aimed a few degrees below the horizon so ground, sky and sun
// path share the frame.
inline Framing VistaFraming(const glm::vec3& spawn) {
    return {glm::vec3(spawn.x + 6.0f, spawn.y + 10.0f, spawn.z + 8.0f),
            glm::vec3(spawn.x - 120.0f, spawn.y + 2.0f, spawn.z - 40.0f)};
}

struct Aim {
    float yaw;
    float pitch;
};

// SkyboxPass uses the opposite of the moon's travel direction for its disc.
// Pitch down by the angle corresponding to +1/3 NDC at the current vertical FOV.
inline Aim MoonAim(const glm::vec3& moon_travel, float vertical_fov_degrees) {
    const glm::vec3 toward = -moon_travel;
    const float elevation = std::atan2(toward.y, std::hypot(toward.x, toward.z));
    const float offset = std::atan(std::tan(glm::radians(vertical_fov_degrees) * 0.5f) / 3.0f);
    return {glm::degrees(std::atan2(toward.z, toward.x)), glm::degrees(elevation - offset)};
}

// Yaw added on top of the framing's base yaw for captured frame `captured`.
inline float PanYawOffset(float pan_degrees_per_frame, int captured) {
    return pan_degrees_per_frame * static_cast<float>(captured);
}

// Rain and drain still run their setup when a sky camera owns the framing.
inline bool ScenarioMayFrameCamera(bool sky_camera) {
    return !sky_camera;
}

} // namespace Luminumbra::TimelapseVista
