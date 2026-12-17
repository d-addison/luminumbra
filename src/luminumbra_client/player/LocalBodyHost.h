#pragma once

#include "luminumbra_common/body/CollisionView.h"
#include "player/BodyFeedback.h"
#include "player/BodyView.h"
#include "player/PlayerCommands.h"

namespace Luminumbra::Client {

// All three operations belong to the session owner. The gather must cover
// the whole standing shape at the requested feet, including other bodies.
// A refused relocation leaves the settled body untouched.
struct NoclipAccess {
    std::function<bool()> permitted;
    luminumbra::body::SweepShapeSet standing;
    std::function<bool(const luminumbra::body::SweepPose&,
                       luminumbra::body::CandidateSet&,
                       luminumbra::body::WorkBudget&)>
        gather;
    std::function<bool(const luminumbra::body::SweepPose&)> relocate;
};

// One local control grant. No frame step and no ownership of world physics.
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
    void ProcessKeyInput(int code, int event);
    void ApplyGamepadFrame(const Input::GamepadFrame& frame, double seconds);
    void ProcessMouseScroll(double offset);
    void OnMouseButton(int button, int event);
    void OnLook(double dx, double dy);
    void OnFocus(bool focused);
    void OnGate(const Input::GamepadGate& gate);
    void SetTarget(std::optional<luminumbra::body::BodyKey> target,
                   std::optional<std::uint32_t> seat);
    [[nodiscard]] PlayerCommands& Commands() {
        return m_commands;
    }
    [[nodiscard]] std::vector<BodyCaptureFeedback> TakeFeedback() {
        return m_capture.TakeFeedback();
    }

    // A refused submission retains its sealed bytes. A successful one advances
    // the cursor once even if the host later retries collision preparation.
    [[nodiscard]] bool Dispatch(std::uint64_t tick, const Submit& local = {});
    void PumpPrediction();
    [[nodiscard]] std::optional<ImpactCue>
    ReceiveImpact(BodyFeedback disposition, const luminumbra::body::BodyImpact& impact);
    [[nodiscard]] std::shared_ptr<const Rendering::BodyViewFrame>
    Present(Rendering::BodyViewInput input,
            const luminumbra::body::CandidateSet& cover,
            luminumbra::body::WorkBudget& budget);

    // Build the presentation skeleton from the same role frames and
    // committed capsule that the fixed step used.
    bool PresentBiped(const luminumbra::body::BodyProfile& profile,
                      const luminumbra::body::RigGeometry& rig,
                      const luminumbra::body::BodyEntry& owner,
                      const luminumbra::body::PreparedCollisionView* collision,
                      bool apply_camera);
    [[nodiscard]] bool Detached() const {
        return m_detached;
    }
    [[nodiscard]] bool GameplayAllowed() const {
        return !Detached() && m_capture.Open();
    }
    [[nodiscard]] bool ToggleNoclip();
    void UpdateNoclip(float seconds);
    void ProfileDriveNoclip(float seconds, const glm::vec3& wish);
    [[nodiscard]] float SpeedMultiplier() const {
        return m_multiplier;
    }
    [[nodiscard]] glm::vec3 GetPosition() const;
    [[nodiscard]] glm::vec3 SavedSpawnAnchor() const;
    void DrawDebugContents() const;

private:
    void ReleaseControls();
    void ApplyInputEvent(InputAction action, int event);
    void Observe(const luminumbra::body::BodyState& state);
    [[nodiscard]] bool ReturnToFeet();
    [[nodiscard]] bool CanFly() const;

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
    BodyActionSet m_keysDown;
    BodyActionSet m_blockedPad;
    BodyControlSample m_pad;
    BodyLookAccumulator m_look;
    glm::vec3 m_feet{};
    bool m_detached = false;
    bool m_grounded = false;
    bool m_crouching = false;
    float m_multiplier = 3.0f;
};
} // namespace Luminumbra::Client
