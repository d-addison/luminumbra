#pragma once

#include "player/BodyFeedback.h"
#include "player/BodyView.h"
#include "player/PlayerCommands.h"

namespace Luminumbra::Client {

// These operations belong to the session owner. The gather must cover
// the whole standing shape at the requested feet, including other bodies.
// It returns true only when all of it is known, so an empty scene is open air.
// A refused relocation leaves the settled body untouched.
struct NoclipAccess {
    std::function<bool()> permitted;
    luminumbra::body::SweepShapeSet standing;
    std::function<bool(const luminumbra::body::SweepPose&,
                       luminumbra::body::CandidateSet&,
                       luminumbra::body::WorkBudget&)>
        gather;
    std::function<bool(const luminumbra::body::SweepPose&)> relocate;
    // Moves feet that would stand inside a rock to clear ground. Optional.
    std::function<glm::vec3(const glm::vec3&)> clear = {};
    // Whether a scripted profiling flight may detach and move the camera. Empty: `permitted`
    // decides.
    std::function<bool()> profile_flight = {};
};

// One local control grant. No frame step and no ownership of world physics.
// The live camera sensitivity scales look, so the user setting applies at once.
// The camera, prediction host (when present) and session callbacks outlive it.
class LocalBodyHost {
public:
    using Intent = luminumbra::body::BodyIntentV1;
    using Submit = std::function<bool(const Intent&)>;
    LocalBodyHost(Rendering::Camera& camera,
                  const luminumbra::body::BodyState& initial,
                  NoclipAccess access = {},
                  BodyPredictionHost* prediction = nullptr,
                  BodyBindingConfig config = {});

    void ApplyKeyBindings(const luminumbra::core::SystemConfig& config);
    [[nodiscard]] int key(InputAction action) const;
    [[nodiscard]] int MouseButton(InputAction action) const {
        return m_mouse[static_cast<std::size_t>(action)];
    }
    // Physical buttons can be held even when another device owns the gesture.
    [[nodiscard]] bool DeviceHeld(InputAction action) const;
    [[nodiscard]] bool PadHeld(InputAction action) const {
        return m_capture.Open() && m_pad.active.test(static_cast<std::size_t>(action));
    }
    [[nodiscard]] bool KeyboardOrMouseHeld(InputAction action) const {
        const auto index = static_cast<std::size_t>(action);
        return m_capture.Open() && (m_keysDown.test(index) || m_mouseDown.test(index));
    }
    // World verbs follow the device that began the action until release or device loss.
    [[nodiscard]] bool HeldBy(InputAction action, InputDevice device) const {
        return m_capture.Open() && m_owners.Of(device).test(static_cast<std::size_t>(action));
    }
    void ProcessKeyInput(int code, int event);
    void SeedKeyReleased() {
        m_seedKeyArmed = GameplayAllowed();
    }
    void ApplyGamepadFrame(const Input::GamepadFrame& frame, double seconds);
    void ProcessMouseScroll(double offset);
    void OnMouseButton(int button, int event);
    [[nodiscard]] bool TakeMouseToolPress();
    void OnLook(double dx, double dy);
    void OnFocus(bool focused);
    void OnGate(const Input::GamepadGate& gate);
    void SetTarget(std::optional<luminumbra::body::BodyKey> target,
                   std::optional<std::uint32_t> seat);
    void SetHands(const BodyHandsView& hands) {
        m_capture.SetHands(hands);
    }
    [[nodiscard]] bool HoldsItem() const {
        return m_capture.Hands().holding;
    }
    [[nodiscard]] PlayerCommands& Commands() {
        return m_commands;
    }
    [[nodiscard]] std::vector<BodyCaptureFeedback> TakeFeedback() {
        return m_capture.TakeFeedback();
    }

    // A refused submission retains its sealed bytes. A successful one advances
    // the cursor once even if the host later retries collision preparation.
    [[nodiscard]] bool Dispatch(std::uint64_t tick, const Submit& local = {});
    // Continues from another committed state of the same grant, after a tick
    // ran without this host or its command was refused. Held controls stay.
    void Resync(const luminumbra::body::BodyState& state);
    void PumpPrediction();
    [[nodiscard]] std::optional<ImpactCue>
    ReceiveImpact(BodyFeedback disposition, const luminumbra::body::BodyImpact& impact);
    [[nodiscard]] std::shared_ptr<const Rendering::BodyViewFrame>
    Present(Rendering::BodyViewInput input,
            const luminumbra::body::CandidateSet& cover,
            luminumbra::body::WorkBudget& budget);

    // Look captured but not committed yet, in view units.
    [[nodiscard]] BodyLookAccumulator::Delta PendingLook() const;
    // Look that Dispatch handed over and the presented state does not contain yet, because
    // another process runs the tick. Present turns the view by it as well.
    void SetUnapplied(std::int32_t yaw, std::int32_t pitch) {
        m_unappliedYaw = yaw;
        m_unappliedPitch = pitch;
    }
    [[nodiscard]] bool Swimming() const {
        return m_swimming;
    }
    [[nodiscard]] bool Detached() const {
        return m_detached;
    }
    [[nodiscard]] bool GameplayAllowed() const {
        return !m_detached && m_capture.Open();
    }
    [[nodiscard]] bool ToggleNoclip();
    void UpdateNoclip(float seconds);
    void ProfileDriveNoclip(float seconds, const glm::vec3& wish);
    // Profile flights have no input owner, so they skip the gameplay gate.
    void ProfileFly(float seconds, const glm::vec3& wish);
    [[nodiscard]] float SpeedMultiplier() const {
        return m_multiplier;
    }
    [[nodiscard]] glm::vec3 GetPosition() const;
    [[nodiscard]] glm::vec3 SavedSpawnAnchor() const;
    void DrawDebugContents() const;

private:
    void UpdateHolds(InputDevice device);
    void ReleaseControls();
    [[nodiscard]] double LookScale() const;
    void ApplyInputEvent(InputAction action, int event);
    void Observe(const luminumbra::body::BodyState& state);
    [[nodiscard]] bool ReturnToFeet();
    [[nodiscard]] bool CanFly() const;
    // Leaves or re-enters the body. The caller has already decided that this is allowed.
    [[nodiscard]] bool SwitchNoclip();

    Rendering::Camera& m_camera;
    NoclipAccess m_access;
    BodyPredictionHost* m_prediction;
    BodyBindingConfig m_config;
    BodyCapture m_capture;
    BodyCapture::KeyMap m_keys = BodyCapture::DefaultKeys();
    PlayerCommands m_commands;
    ImpactFeedback m_impacts;
    BodyIntentHeader m_next;
    std::optional<Intent> m_sealed;
    Input::GamepadGate m_gate;
    BodyMouseMap m_mouse = DefaultMouseButtons();
    BodyActionSet m_mouseDown;
    bool m_mouseToolPressed = false;
    float m_lookYSign = 1.0f; // -1 while "invert look" is on
    BodyActionSet m_keysDown;
    ActionOwners m_owners;
    bool m_seedKeyArmed = false;
    BodyActionSet m_blockedPad;
    BodyControlSample m_pad;
    BodyLookAccumulator m_look;
    glm::vec3 m_feet{};
    std::int32_t m_unappliedYaw = 0;
    std::int32_t m_unappliedPitch = 0;
    bool m_detached = false;
    bool m_grounded = false;
    bool m_swimming = false;
    bool m_crouching = false;
    float m_multiplier = 3.0f;
};
} // namespace Luminumbra::Client
