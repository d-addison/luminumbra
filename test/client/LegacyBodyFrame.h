// Offline projection of the legacy per-frame player input onto the body intent bytes.
//
// The legacy controller consumes PlayerReplayInputFrame (a world-space wish vector, a
// move scale, three flags) plus a right-stick look delta applied straight to the camera.
// This header keeps an independent copy of those values and the rules that project them
// onto BodyIntentV1, so the characterization tests can compare the two at equal
// boundaries and a later retirement of the legacy path keeps the oracle.
//
// An authoritative import must carry every field the body contract needs. A record
// without a look delta or a movement mode is refused instead of completed; diagnostic
// playback keeps the gap visible and never invents the missing values.
#pragma once

#include "luminumbra_common/body/BodyIntent.h"

#include <glm/glm.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string_view>

namespace Luminumbra::Client::Testing {

// Value-only history. No production host or window owns these records.
enum class MovementMode {
    Walking,
    Noclip
};
struct PlayerReplayInputFrame {
    glm::vec3 wishDirection{0.0f};
    bool jumpPressed = false;
    bool crouchPressed = false;
    bool sprintHeld = false;
    float moveScale = 1.0f;
};

// One legacy input boundary: the replay frame plus the sampled values around it.
struct LegacyBodyFrame {
    PlayerReplayInputFrame frame;
    glm::vec3 right{1.0f, 0.0f, 0.0f};
    glm::vec3 forward{0.0f, 0.0f, -1.0f};
    std::optional<glm::vec2> look;    // right stick deflection, -1..1
    std::optional<MovementMode> mode; // controller mode when sampled
};

// The legacy camera turn rate in degrees per second at full right-stick deflection: the
// controller feeds the camera 900 stick units per second and the camera scales them by its
// 0.1 mouse sensitivity. kLegacyTickSeconds is the frame delta the projection uses to turn
// the rate into a per-tick look delta.
inline constexpr float kLegacyLookRateDegreesPerSecond = 90.0f;
inline constexpr float kLegacyTickSeconds = 1.0f / 30.0f;

// Pinned legacy movement constants (metres per second).
inline constexpr float kLegacyWalkSpeed = 8.0f;
inline constexpr float kLegacySprintSpeed = 15.0f;
inline constexpr float kLegacyCrouchSpeed = 4.0f;
inline constexpr float kLegacyJumpSpeed = 9.0f;

[[nodiscard]] inline std::int16_t QuantizeAxis(float value) {
    const float clamped = std::clamp(value, -1.0f, 1.0f);
    return static_cast<std::int16_t>(std::lround(clamped * luminumbra::body::kAxisMax));
}

[[nodiscard]] inline std::uint16_t QuantizePace(float scale) {
    const float clamped = std::clamp(scale, 0.0f, 1.0f);
    return static_cast<std::uint16_t>(std::lround(clamped * 65535.0f));
}

[[nodiscard]] inline std::int16_t QuantizeLook(float deflection) {
    const float degrees = deflection * kLegacyLookRateDegreesPerSecond * kLegacyTickSeconds;
    return luminumbra::body::ClampLookDelta(std::llround(degrees * 256.0f));
}

enum class ImportStatus : std::uint8_t {
    Ok = 0,
    MissingLook,
    MissingMode,
    WrongMode, // only Walking is an authoritative body mode
};

[[nodiscard]] inline std::string_view ImportField(ImportStatus status) {
    switch (status) {
        case ImportStatus::MissingLook:
            return "look";
        case ImportStatus::MissingMode:
        case ImportStatus::WrongMode:
            return "mode";
        case ImportStatus::Ok:
            break;
    }
    return "";
}

// The fields the legacy frame can supply to the body contract. The sprint, jump and
// crouch edges map one to one; everything else is a quantized copy of the frame.
struct LegacyProjection {
    luminumbra::body::BodyIntentV1 intent;
    bool look_known = false;
    bool mode_known = false;
};

[[nodiscard]] inline LegacyProjection ProjectFrame(const LegacyBodyFrame& source) {
    namespace body = luminumbra::body;
    LegacyProjection out;
    const PlayerReplayInputFrame& frame = source.frame;

    glm::vec3 wish = frame.wishDirection;
    if (glm::length(wish) > 0.0f) {
        wish = glm::normalize(wish);
        // The legacy camera measures right positively. The rig's +X and
        // positive yaw both point left when looking along its +Z axis.
        out.intent.axes[static_cast<std::size_t>(body::BodyAxis::Strafe)] =
            QuantizeAxis(-glm::dot(wish, source.right));
        out.intent.axes[static_cast<std::size_t>(body::BodyAxis::Forward)] =
            QuantizeAxis(glm::dot(wish, source.forward));
        out.intent.pace = QuantizePace(frame.moveScale);
    }
    if (frame.sprintHeld) {
        out.intent.held |= body::kHeldSprint;
    }
    if (source.look) {
        out.look_known = true;
        out.intent.look_yaw = QuantizeLook(-source.look->x);
        out.intent.look_pitch = QuantizeLook(source.look->y);
    }
    out.mode_known = source.mode.has_value();
    return out;
}

struct AuthoritativeImport {
    ImportStatus status = ImportStatus::Ok;
    luminumbra::body::BodyIntentV1 intent;
};

// Authoritative import refuses an incomplete record and leaves the intent empty.
[[nodiscard]] inline AuthoritativeImport ImportAuthoritative(const LegacyBodyFrame& source) {
    AuthoritativeImport out;
    if (!source.look) {
        out.status = ImportStatus::MissingLook;
        return out;
    }
    if (!source.mode) {
        out.status = ImportStatus::MissingMode;
        return out;
    }
    if (*source.mode != MovementMode::Walking) {
        out.status = ImportStatus::WrongMode;
        return out;
    }
    out.intent = ProjectFrame(source).intent;
    return out;
}

} // namespace Luminumbra::Client::Testing
