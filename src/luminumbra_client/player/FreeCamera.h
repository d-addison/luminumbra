#pragma once

// Free camera: detach the view from the player, fly it around, and take a plain
// screenshot. It is presentation only. The player, the simulation tick and the world
// streaming anchor stay where they were, and leaving it puts the player's view back.
//
// Frame order: ShowPlayer() hands the camera back before the player update, and Apply()
// takes it again for drawing. The player never reads the detached pose, so it does not turn
// or move with it.

#include <glm/glm.hpp>

namespace Luminumbra::Rendering {
class Camera;
}

namespace Luminumbra::Client {

class FreeCamera {
public:
    static constexpr float kSpeed = 8.0f;      // metres per second
    static constexpr float kFastSpeed = 40.0f; // while Sprint is held

    [[nodiscard]] bool active() const {
        return m_active;
    }
    // Starts from the current view. Entering twice keeps the first saved view.
    void Enter(const Rendering::Camera& camera);
    // Puts the player's own view back. Does nothing when inactive.
    void Exit(Rendering::Camera& camera);

    // Mouse motion in pixels: +dx right, +dy up.
    void Look(Rendering::Camera& camera, float dx, float dy);
    // `wish` is in view axes: x right, y world up, z forward. Longer than 1 is clamped.
    void Move(const Rendering::Camera& camera, glm::vec3 wish, bool fast, float seconds);
    void ShowPlayer(Rendering::Camera& camera);
    void Apply(Rendering::Camera& camera);

    // One request is one screenshot. Refused while inactive; dropped on exit.
    void RequestScreenshot();
    [[nodiscard]] bool TakeScreenshotRequest();

private:
    struct Pose {
        glm::vec3 position{0.0f};
        float yaw = 0.0f;
        float pitch = 0.0f;
    };
    static Pose Read(const Rendering::Camera& camera);
    static void Write(Rendering::Camera& camera, const Pose& pose);

    bool m_active = false;
    bool m_screenshot = false;
    bool m_shown = false; // the camera holds the detached pose, not the player's
    Pose m_pose;
    Pose m_player;
};

} // namespace Luminumbra::Client
