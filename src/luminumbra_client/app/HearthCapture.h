#pragma once

// One lit hearth in front of a capture camera, so a fire can be photographed without a player.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <glm/vec3.hpp>
#include <optional>
#include <string>

namespace Luminumbra::world {
class GameSession;
}

namespace Luminumbra::Client::App {

struct HearthCaptureOptions {
    enum class Weather : std::uint8_t {
        Clear,
        LightRain, // weakens an open fire
        HeavyRain, // puts an open fire out
    };
    bool enabled = false;
    bool sheltered = false; // out of the rain; no roof is drawn
    float distance = 3.0f;  // metres from the camera's ground point
    float eye_height =
        1.6f; // metres above the ground: the capture camera stands at the player's eye
    Weather weather = Weather::Clear;
};

inline constexpr std::size_t kHearthCaptureLogs = 6;
// Lets the flames grow and the exposure adapt before the first captured frame.
inline constexpr int kHearthCaptureSettleFrames = 120;

// Reads --timelapse-hearth, --timelapse-hearth-shelter, --timelapse-hearth-distance and
// --timelapse-hearth-rain. No value, with the reason in error, for a request that is refused.
[[nodiscard]] std::optional<HearthCaptureOptions>
ParseHearthCapture(int argc, char* argv[], int timelapse_frames, std::string& error);

class HearthCapture {
public:
    struct Pose {
        glm::vec3 position{0.0f};
        float yaw = 0.0f;
        float pitch = 0.0f;
    };
    // Height of the ground at a column, or nothing while it is not loaded.
    using Ground = std::function<std::optional<float>(int x, int z)>;

    void Configure(const HearthCaptureOptions& options) {
        options_ = options;
    }
    [[nodiscard]] bool enabled() const {
        return options_.enabled;
    }
    [[nodiscard]] bool placed() const {
        return placed_;
    }

    // Before the world opens: the session's own weather, so the rain that is seen, the rain
    // that is heard and the fire agree. True without a change when the capture is off.
    [[nodiscard]] bool PinWeather(world::GameSession& session) const;
    // The view without --cam-pos: a standing person at the spawn point who looks at the fire.
    [[nodiscard]] Pose DefaultPose(const glm::vec3& spawn) const;
    // Between ticks, with the final camera. Places the hearth once, and tries again on the
    // next call while its ground is not loaded.
    void Update(world::GameSession& session, const glm::vec3& eye, const glm::vec3& front);
    void Update(world::GameSession& session,
                const glm::vec3& eye,
                const glm::vec3& front,
                const Ground& ground);

private:
    HearthCaptureOptions options_;
    bool placed_ = false;
    bool refused_ = false;
};

} // namespace Luminumbra::Client::App
