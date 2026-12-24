#include "PlayerController.h"
#include "core/Log.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "rendering/Camera.h"
#include <imgui.h>

namespace Luminumbra::Client {

PlayerController::PlayerController(GLFWwindow* window,
                                   Rendering::Camera* camera,
                                   Systems::PhysicsSystem* physicsSystem,
                                   std::optional<glm::vec3> restored_walking_feet)
    : m_window(window)
    , m_camera(camera)
    , m_physicsSystem(physicsSystem) {
    // Seed key bindings from the compiled defaults; ApplyKeyBindings later overlays config.
    for (const auto& def : kInputActionDefs) {
        m_keys[static_cast<std::size_t>(def.action)] = def.default_key;
    }
    if (m_mode == MovementMode::Noclip) {
        m_position = m_camera->Position;
    } else {
        m_position = restored_walking_feet.value_or(
            Player::FeetFromSpawnAnchor(m_camera->Position, m_standingHeight));
        // Restored feet may be older than the kit that put a rock here.
        const auto requested = m_position;
        if (m_physicsSystem)
            m_position = m_physicsSystem->feet_clear_of_rocks(m_position);
        if (restored_walking_feet || m_position != requested)
            m_camera->Position = Player::SavedSpawnAnchorForFeet(m_position, m_standingHeight);
        if (m_physicsSystem) {
            m_hasInitializedPhysicsPlayer = m_physicsSystem->create_player_controller(m_position);
        }
    }
}

void PlayerController::ApplyKeyBindings(const luminumbra::core::SystemConfig& cfg) {
    for (const auto& def : kInputActionDefs) {
        m_keys[static_cast<std::size_t>(def.action)] = cfg.keybind(def.name, def.default_key);
    }
}

void PlayerController::DrawDebugContents() {
    // Display Movement Mode
    const char* modeStr = (m_mode == MovementMode::Walking) ? "Walking" : "Noclip";
    ImGui::Text("Mode: %s", modeStr);

    ImGui::Separator();

    // Display Position Info
    ImGui::Text("Controller Pos: %.2f, %.2f, %.2f", m_position.x, m_position.y, m_position.z);
    ImGui::Text("Camera Pos:     %.2f, %.2f, %.2f",
                m_camera->Position.x,
                m_camera->Position.y,
                m_camera->Position.z);

    ImGui::Separator();

    // Display Action States
    const int sprint = key(InputAction::Sprint);
    const bool is_sprinting =
        (!m_liveInputGate || m_liveInputGate(sprint)) && glfwGetKey(m_window, sprint) == GLFW_PRESS;
    ImGui::Text("Sprinting: %s", is_sprinting && !m_isCrouching ? "Yes" : "No");

    // Display mode-specific info
    if (m_mode == MovementMode::Walking) {
        ImGui::Text("Crouching: %s", m_isCrouching ? "Yes" : "No");
        // For this to work, you may need to add a simple `is_player_on_ground`
        // function to your PhysicsSystem.
        if (m_physicsSystem) {
            ImGui::Text("On Ground: %s", m_physicsSystem->is_player_grounded() ? "Yes" : "No");
        }
    } else { // Noclip
        ImGui::Text("Noclip Speed: %.2fx (Scroll Wheel)", m_noclipSpeedMultiplier);
    }
}

void PlayerController::SetLiveInputGate(std::function<bool(int)> gate) {
    m_liveInputGate = std::move(gate);
}
void PlayerController::ClearQueuedLiveInput() {
    m_wantsToJump = false;
    m_wantsToCrouch = false;
    m_shutterRequested = false;
    m_codexToggleRequested = false;
    m_apertureNudge = m_focusNudge = m_shutterSpeedNudge = m_isoNudge = m_todNudge = 0.0f;
    m_weatherCycle = 0;
    m_gamepad = {};
}

void PlayerController::ApplyGamepadFrame(const Input::GamepadFrame& frame, float deltaTime) {
    m_gamepad = frame;
    for (std::size_t i = 0; i < kInputActionCount; ++i) {
        if (!frame.pressed.test(i))
            continue;
        const auto pressed = static_cast<InputAction>(i);
        ApplyInputEvent([pressed](InputAction a) { return a == pressed; }, GLFW_PRESS);
    }
    if (m_camera && deltaTime > 0.0f && (frame.look_x != 0.0f || frame.look_y != 0.0f)) {
        m_camera->ProcessMouseMovement(frame.look_x * m_gamepadLookRate * deltaTime,
                                       frame.look_y * m_gamepadLookRate * deltaTime);
    }
}

void PlayerController::Update(float deltaTime) {
    ApplyReplayInput(deltaTime, ReadLiveInputFrame());
    m_wantsToJump = false;
    m_wantsToCrouch = false;
}

PlayerReplayInputFrame PlayerController::ReadLiveInputFrame() const {
    PlayerReplayInputFrame input{};
    const auto held = [&](InputAction action) {
        const int code = key(action);
        return m_gamepad.held.test(static_cast<std::size_t>(action)) ||
               ((!m_liveInputGate || m_liveInputGate(code)) &&
                glfwGetKey(m_window, code) == GLFW_PRESS);
    };

    glm::vec3 wishDir(0.0f);
    glm::vec3 forward(m_camera->Front.x, 0.0f, m_camera->Front.z);
    if (glm::length(forward) > 0.0f) {
        forward = glm::normalize(forward);
    }

    glm::vec3 right = m_camera->Right;

    if (held(InputAction::MoveForward))
        wishDir += forward;
    if (held(InputAction::MoveBack))
        wishDir -= forward;
    if (held(InputAction::MoveLeft))
        wishDir -= right;
    if (held(InputAction::MoveRight))
        wishDir += right;

    if (m_mode == MovementMode::Noclip) {
        if (held(InputAction::NoclipUp)) {
            wishDir += m_camera->WorldUp;
        }
        if (held(InputAction::NoclipDown)) {
            wishDir -= m_camera->WorldUp;
        }
    }

    // The left stick adds an analog direction. Alone, it also scales walking speed by its
    // deflection; any digital movement input keeps full speed.
    const glm::vec3 stickWish = forward * m_gamepad.move_y + right * m_gamepad.move_x;
    if (glm::length(stickWish) > 0.0f) {
        if (glm::length(wishDir) == 0.0f)
            input.moveScale = glm::min(glm::length(stickWish), 1.0f);
        wishDir += stickWish;
    }

    input.wishDirection = wishDir;
    input.jumpPressed = m_wantsToJump;
    input.crouchPressed = m_wantsToCrouch;
    input.sprintHeld = held(InputAction::Sprint);
    return input;
}

void PlayerController::ApplyReplayInput(float deltaTime, const PlayerReplayInputFrame& inputFrame) {
    glm::vec3 wishDir = inputFrame.wishDirection;
    if (glm::length(wishDir) > 0.0f) {
        wishDir = glm::normalize(wishDir) * glm::clamp(inputFrame.moveScale, 0.0f, 1.0f);
    }

    if (m_mode == MovementMode::Walking) {
        UpdateWalking(deltaTime,
                      wishDir,
                      inputFrame.jumpPressed,
                      inputFrame.crouchPressed,
                      inputFrame.sprintHeld);
    } else { // Noclip
        UpdateNoclip(deltaTime, wishDir, inputFrame.sprintHeld);
    }

    UpdateCameraFromControllerPosition();
    ++m_replayFrameCounter;
}

PlayerReplaySnapshot PlayerController::CaptureReplaySnapshot() const {
    PlayerReplaySnapshot snapshot{};
    snapshot.frame = m_replayFrameCounter;
    snapshot.mode = m_mode;
    snapshot.position = m_position;
    snapshot.velocity = m_velocity;
    snapshot.isCrouching = m_isCrouching;
    snapshot.wantsToJump = m_wantsToJump;
    snapshot.wantsToCrouch = m_wantsToCrouch;
    snapshot.hasInitializedPhysicsPlayer = m_hasInitializedPhysicsPlayer;
    snapshot.noclipSpeedMultiplier = m_noclipSpeedMultiplier;
    return snapshot;
}

void PlayerController::ResetReplayFrameCounter(std::uint64_t frame) {
    m_replayFrameCounter = frame;
}

void PlayerController::UpdateCameraFromControllerPosition() {
    if (m_mode == MovementMode::Walking) {
        const float standingEyeHeight = Player::StandingEyeHeight(m_standingHeight);
        const float crouchingEyeHeight = m_crouchHeight * Player::kCrouchingEyeHeightFactor;
        const float currentEyeHeight = m_isCrouching ? crouchingEyeHeight : standingEyeHeight;
        m_camera->Position = m_position + glm::vec3(0.0f, currentEyeHeight, 0.0f);
    } else {
        m_camera->Position = m_position;
    }
}

void PlayerController::ProcessKeyInput(int key, int action) {
    if (key == GLFW_KEY_UNKNOWN)
        return;
    // Keyboard never toggles noclip, including a ToggleNoclip binding in saved settings.
    ApplyInputEvent(
        [&](InputAction a) { return a != InputAction::ToggleNoclip && key == this->key(a); },
        action);
}

void PlayerController::ToggleNoclip() {
    ApplyInputEvent([](InputAction a) { return a == InputAction::ToggleNoclip; }, GLFW_PRESS);
}

void PlayerController::ProcessPhotoInput(InputAction control, int event) {
    if (control >= InputAction::TogglePhotoMode && control <= InputAction::PhotoWeatherCycle)
        ApplyInputEvent([control](InputAction action) { return action == control; }, event);
}

void PlayerController::ApplyInputEvent(const std::function<bool(InputAction)>& matches,
                                       int action) {
    // --- Global Controls (work in any mode) ---
    if (matches(InputAction::ToggleNoclip) && action == GLFW_PRESS) {
        if (m_mode == MovementMode::Walking) {
            m_mode = MovementMode::Noclip;
            // When entering noclip, the camera now leads.
            m_position = m_camera->Position;
            LUMINUMBRA_CORE_INFO("Noclip Enabled. Use Scroll Wheel to change speed.");
        } else { // m_mode == MovementMode::Noclip
            m_mode = MovementMode::Walking;
            // When exiting noclip, sync the physics body to the camera's position.
            m_position = Player::FeetFromSpawnAnchor(m_camera->Position, m_standingHeight);

            if (m_physicsSystem) {
                m_position = m_physicsSystem->feet_clear_of_rocks(m_position);
                // If this is the first time entering walking mode, create the physics body.
                if (!m_hasInitializedPhysicsPlayer) {
                    LUMINUMBRA_CORE_INFO("Creating physics player controller for the first time.");
                    m_hasInitializedPhysicsPlayer =
                        m_physicsSystem->create_player_controller(m_position);
                    if (!m_hasInitializedPhysicsPlayer) {
                        m_mode = MovementMode::Noclip;
                        m_position = m_camera->Position;
                        return;
                    }
                } else {
                    // Otherwise, just teleport the existing body.
                    m_physicsSystem->set_player_position(m_position);
                }
            }
            LUMINUMBRA_CORE_INFO("Noclip Disabled. Switched to Walking mode.");
        }
    }

    // --- photography photo mode (feature) — read-only w.r.t. sim ---
    // Toggle photo mode on/off; while active the shutter + lens nudges are armed.
    // None of these touch the physics body, the registry, or a tick — they only set
    // client-only flags the main loop reads after render.
    if (matches(InputAction::TogglePhotoMode) && action == GLFW_PRESS) {
        m_photoModeActive = !m_photoModeActive;
        LUMINUMBRA_CORE_INFO(m_photoModeActive
                                 ? "Photo mode ON. [/] aperture, -/= focus, Enter to shutter."
                                 : "Photo mode OFF.");
    }
    // Codex screen toggle (client-only overlay): edge-triggered, consumed by the main loop.
    if (matches(InputAction::ToggleCodex) && action == GLFW_PRESS) {
        m_codexToggleRequested = true;
    }
    if (m_photoModeActive) {
        if (matches(InputAction::Shutter) && action == GLFW_PRESS) {
            m_shutterRequested = true;
        }
        // Lens nudges fire on press AND repeat so holding ramps the value.
        const bool pressed = (action == GLFW_PRESS || action == GLFW_REPEAT);
        if (pressed && matches(InputAction::LensApertureUp))
            m_apertureNudge += 0.3f;
        if (pressed && matches(InputAction::LensApertureDown))
            m_apertureNudge -= 0.3f;
        if (pressed && matches(InputAction::LensFocusUp))
            m_focusNudge += 0.25f;
        if (pressed && matches(InputAction::LensFocusDown))
            m_focusNudge -= 0.25f;
        // Manual exposure: shutter speed + ISO in 1/3-stop steps.
        if (pressed && matches(InputAction::LensShutterUp))
            m_shutterSpeedNudge += 0.333f;
        if (pressed && matches(InputAction::LensShutterDown))
            m_shutterSpeedNudge -= 0.333f;
        if (pressed && matches(InputAction::LensIsoUp))
            m_isoNudge += 0.333f;
        if (pressed && matches(InputAction::LensIsoDown))
            m_isoNudge -= 0.333f;
        // photo-mode environment scrub. TOD ramps on press+repeat (smooth scrub);
        // weather cycles once per discrete PRESS (not repeat).
        if (pressed && matches(InputAction::PhotoTodBack))
            m_todNudge -= 0.02f;
        if (pressed && matches(InputAction::PhotoTodForward))
            m_todNudge += 0.02f;
        if (action == GLFW_PRESS && matches(InputAction::PhotoWeatherCycle))
            ++m_weatherCycle;
    }

    // --- Mode-Specific Controls ---
    if (m_mode == MovementMode::Walking) {
        // These actions are events; they set a flag that is consumed in the Update loop.
        if (matches(InputAction::Jump) && action == GLFW_PRESS) {
            m_wantsToJump = true;
        }
        if (matches(InputAction::Crouch) && action == GLFW_PRESS) {
            m_wantsToCrouch = true;
        }
    }
}

// NEW: Add a method to process scroll wheel input for noclip speed
void PlayerController::ProcessMouseScroll(double yoffset) {
    if (m_mode == MovementMode::Noclip) {
        // Increase or decrease the speed multiplier
        m_noclipSpeedMultiplier =
            static_cast<float>(static_cast<double>(m_noclipSpeedMultiplier) +
                               yoffset * 0.25f); // Adjust sensitivity as needed
        // Clamp the multiplier to a reasonable range to prevent it from becoming zero or
        // excessively fast
        m_noclipSpeedMultiplier = glm::clamp(m_noclipSpeedMultiplier, 0.1f, 20.0f);
        LUMINUMBRA_CORE_INFO("Noclip speed multiplier: {:.2f}x", m_noclipSpeedMultiplier);
    }
}

void PlayerController::UpdateWalking(float deltaTime,
                                     const glm::vec3& wishDir,
                                     bool jumpPressed,
                                     bool crouchPressed,
                                     bool sprintHeld) {
    if (!m_physicsSystem) {
        m_velocity = glm::vec3(0.0f);
        return;
    }

    if (!m_hasInitializedPhysicsPlayer) {
        m_hasInitializedPhysicsPlayer = m_physicsSystem->create_player_controller(m_position);
        if (!m_hasInitializedPhysicsPlayer) {
            m_velocity = glm::vec3(0.0f);
            return;
        }
    }

    // Crouching is a toggle. Check if the player wants to change state.
    if (crouchPressed) {
        if (m_isCrouching) { // If currently crouching, try to stand up
            if (m_physicsSystem->player_has_space_to_stand() &&
                m_physicsSystem->set_player_crouched(false)) {
                m_isCrouching = false;
            }
            // If there's no space, do nothing and remain crouched.
        } else { // If standing, crouch down
            if (m_physicsSystem->set_player_crouched(true)) {
                m_isCrouching = true;
            }
        }
    }

    // Sprinting is only possible when not crouched
    bool is_sprinting = sprintHeld && !m_isCrouching;
    float current_speed =
        m_isCrouching ? m_crouchSpeed : (is_sprinting ? m_sprintSpeed : m_walkSpeed);

    // Let the physics system handle the actual movement
    const glm::vec3 previousPosition = m_position;
    m_physicsSystem->update_player(wishDir * current_speed, jumpPressed, m_jumpForce, deltaTime);

    // Update our controller's position from the physics simulation
    m_position = m_physicsSystem->get_player_position();
    m_velocity = (deltaTime > 0.0f) ? (m_position - previousPosition) / deltaTime : glm::vec3(0.0f);
}

void PlayerController::UpdateNoclip(float deltaTime, const glm::vec3& wishDir, bool sprintHeld) {
    // Calculate speed based on the base speed, the scroll-wheel multiplier, and a sprint key boost
    float current_speed = m_noclipBaseSpeed * m_noclipSpeedMultiplier;
    if (sprintHeld) {
        current_speed *= 2.0f; // Sprinting doubles the current noclip speed
    }

    // Noclip directly modifies the position, bypassing physics
    m_velocity = wishDir * current_speed;
    m_position += m_velocity * deltaTime;
}

glm::vec3 PlayerController::SavedSpawnAnchor() const {
    if (m_mode == MovementMode::Walking) {
        return Player::SavedSpawnAnchorForFeet(m_position, m_standingHeight);
    }
    return m_camera ? m_camera->Position : m_position;
}

} // namespace Luminumbra::Client
