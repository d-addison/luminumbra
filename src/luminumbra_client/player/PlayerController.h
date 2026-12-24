#pragma once

#define GLFW_INCLUDE_NONE
#include "InputActions.h"
#include "SaveAnchor.h"
#include "input/GamepadInput.h"
#include <GLFW/glfw3.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <glm/glm.hpp>
#include <optional>

namespace Luminumbra::Rendering {
class Camera;
}

namespace Luminumbra::Systems {
class PhysicsSystem;
}

namespace luminumbra::core {
class SystemConfig;
}

namespace Luminumbra::Client {

enum class MovementMode {
    Walking,
    Noclip
};

struct PlayerReplayInputFrame {
    glm::vec3 wishDirection{0.0f};
    bool jumpPressed = false;
    bool crouchPressed = false;
    bool sprintHeld = false;
    // Scales the normalised wish direction: analog stick deflection below full tilt walks
    // slower. Keyboard input always leaves this at 1, which leaves the direction unchanged.
    float moveScale = 1.0f;
};

struct PlayerReplaySnapshot {
    std::uint64_t frame = 0;
    MovementMode mode = MovementMode::Walking;
    glm::vec3 position{0.0f};
    glm::vec3 velocity{0.0f};
    bool isCrouching = false;
    bool wantsToJump = false;
    bool wantsToCrouch = false;
    bool hasInitializedPhysicsPlayer = false;
    float noclipSpeedMultiplier = 1.0f;
};

class PlayerController {
public:
    PlayerController(GLFWwindow* window,
                     Rendering::Camera* camera,
                     Systems::PhysicsSystem* physicsSystem,
                     std::optional<glm::vec3> restored_walking_feet = std::nullopt);

    void Update(float deltaTime);
    void SetLiveInputGate(std::function<bool(int)> gate);
    void ClearQueuedLiveInput();
    void ApplyReplayInput(float deltaTime, const PlayerReplayInputFrame& inputFrame);
    PlayerReplaySnapshot CaptureReplaySnapshot() const;
    void ResetReplayFrameCounter(std::uint64_t frame = 0);
    void ProcessKeyInput(int key, int action);
    // Developer console only; no keyboard key or pad button toggles noclip by default.
    void ToggleNoclip();
    // Applies one polled gamepad frame (already gated by input ownership): newly pressed
    // actions take the same handlers as key presses, held actions and the left stick feed
    // the next Update, and the right stick turns the camera. Call once per frame, before Update.
    void ApplyGamepadFrame(const Input::GamepadFrame& frame, float deltaTime);

    MovementMode GetMovementMode() const {
        return m_mode;
    }
    glm::vec3 GetPosition() const {
        return m_position;
    }
    // Stance-independent position to record as the saved-world spawn point: the
    // standing eye position over the feet when walking, the camera position otherwise.
    glm::vec3 SavedSpawnAnchor() const;
    // runtime telemetry (--profile-fly): drive the player forward at a constant noclip speed
    // without reading live input, so the headless moving profiler advances the streaming anchor at
    // a bounded rate.
    void ProfileDriveNoclip(float deltaTime, const glm::vec3& wishDir) {
        UpdateNoclip(deltaTime, wishDir, false);
    }
    void ProcessMouseScroll(double yoffset);
    void DrawDebugContents();

    // Resolve all key bindings from SystemConfig user.controls.* (action name -> key),
    // falling back to the compiled defaults (kInputActionDefs). Call after construction
    // and whenever bindings change.
    void ApplyKeyBindings(const luminumbra::core::SystemConfig& cfg);
    [[nodiscard]] int key(InputAction action) const {
        return m_keys[static_cast<std::size_t>(action)];
    }

private:
    std::function<bool(int)> m_liveInputGate;
    Input::GamepadFrame m_gamepad;
    PlayerReplayInputFrame ReadLiveInputFrame() const;
    // Shared by key presses and gamepad presses: `matches(action)` says whether the event
    // targets that action.
    void ApplyInputEvent(const std::function<bool(InputAction)>& matches, int action);
    void UpdateWalking(float deltaTime,
                       const glm::vec3& wishDir,
                       bool jumpPressed,
                       bool crouchPressed,
                       bool sprintHeld);
    void UpdateNoclip(float deltaTime, const glm::vec3& wishDir, bool sprintHeld);
    void UpdateCameraFromControllerPosition();

    GLFWwindow* m_window;
    Rendering::Camera* m_camera;
    Systems::PhysicsSystem* m_physicsSystem;

    // Resolved key code per InputAction (defaults from kInputActionDefs; overridden by config).
    std::array<int, kInputActionCount> m_keys{};

    MovementMode m_mode = MovementMode::Walking;
    glm::vec3 m_position{16.0f, 100.0f, 16.0f};
    glm::vec3 m_velocity{0.0f};

    // Player attributes
    float m_walkSpeed = 8.0f;
    float m_sprintSpeed = 15.0f;
    float m_noclipSpeed = 45.0f;
    float m_jumpForce = 9.0f;
    float m_crouchSpeed = 4.0f;
    float m_crouchHeight = 0.9f;
    float m_standingHeight = 1.8f;
    float m_noclipBaseSpeed = 5.0f;
    float m_noclipSpeedMultiplier = 3.0f;
    // Right-stick camera turn rate at full deflection, in mouse-pixel equivalents per second
    // (the camera applies its own mouse sensitivity).
    float m_gamepadLookRate = 900.0f;

    bool m_wantsToJump = false;
    bool m_isCrouching = false;
    bool m_wantsToCrouch = false;
    bool m_hasInitializedPhysicsPlayer = false;
    std::uint64_t m_replayFrameCounter = 0;
};

} // namespace Luminumbra::Client
