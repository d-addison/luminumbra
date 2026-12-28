#include "player/LocalBodyHost.h"

#include "luminumbra_common/body/Buoyancy.h"
#include "luminumbra_common/core/SystemConfig.h"
#include "player/BindingRules.h"
#include "player/SaveAnchor.h"
#include "rendering/Camera.h"

#include <algorithm>
#include <cmath>
#include <imgui.h>
#include <utility>

namespace Luminumbra::Client {
namespace body = luminumbra::body;
namespace {
glm::vec3 Metres(const std::array<std::int64_t, 3>& mm) {
    return glm::vec3(mm[0], mm[1], mm[2]) / 1000.0f;
}
} // namespace

LocalBodyHost::LocalBodyHost(Rendering::Camera& camera,
                             const body::BodyState& initial,
                             NoclipAccess access,
                             BodyPredictionHost* prediction,
                             BodyBindingConfig config)
    : m_camera(camera)
    , m_access(std::move(access))
    , m_prediction(prediction)
    , m_config(config)
    , m_capture(config)
    , m_next{initial.session_epoch,
             initial.key,
             initial.control_epoch,
             initial.tick + 1,
             initial.ledger.last_command_sequence + 1} {
    m_capture.OnGate(m_gate);
    Observe(initial);
}

void LocalBodyHost::Observe(const body::BodyState& state) {
    m_feet = Metres(state.position_mm);
    m_swimming = state.medium == static_cast<std::uint8_t>(body::SurfaceMode::Swim);
    m_crouching = state.posture != 0;
    m_grounded = state.support.kind != body::SupportKind::None;
}

void LocalBodyHost::ApplyKeyBindings(const luminumbra::core::SystemConfig& config) {
    m_keys = ResolvePlayerKeys(config);
    m_mouse = ResolveMouseButtons(config);
    m_lookYSign = config.user().invert_look ? -1.0f : 1.0f;
    m_commands.Clear();
    m_seedKeyArmed = false;
    m_keysDown.reset();
    m_mouseDown.reset();
    m_owners.Clear(InputDevice::Keyboard);
    m_owners.Clear(InputDevice::Mouse);
    UpdateHolds(InputDevice::Pad);
    m_mouseToolPressed = false;
    m_capture.Rebind(m_keys, m_mouse, ResolveToggles(config, m_config.toggle));
}

void LocalBodyHost::UpdateHolds(InputDevice device) {
    m_owners.Update(device, {m_keysDown, m_mouseDown, m_pad.active});
}

bool LocalBodyHost::DeviceHeld(InputAction action) const {
    const auto index = static_cast<std::size_t>(action);
    return m_capture.Open() && (m_mouseDown.test(index) || m_pad.active.test(index));
}

int LocalBodyHost::key(InputAction action) const {
    return m_keys[static_cast<std::size_t>(action)];
}

void LocalBodyHost::ApplyInputEvent(InputAction action, int event) {
    if (action == InputAction::ToggleNoclip && event == GLFW_PRESS) {
        (void)ToggleNoclip();
        return;
    }
    m_commands.ApplyInputEvent(action, event, GameplayAllowed());
}

void LocalBodyHost::ProcessKeyInput(int code, int event) {
    for (std::size_t i = 0; i < m_keys.size(); ++i) {
        // Keyboard never toggles noclip, including a binding in saved settings.
        if (code == GLFW_KEY_UNKNOWN || code != m_keys[i] ||
            i == static_cast<std::size_t>(InputAction::ToggleNoclip))
            continue;
        const auto action = static_cast<InputAction>(i);
        if (event == GLFW_RELEASE) {
            m_keysDown.reset(i);
            if (action == InputAction::FarmDropSeed)
                SeedKeyReleased();
            continue;
        }
        // A repeat is valid only after a press in this ownership interval.
        const bool held = m_keysDown.test(i);
        if (!m_capture.Open() || (event == GLFW_PRESS && held) || (event == GLFW_REPEAT && !held))
            continue;
        m_keysDown.set(i);
        if (action == InputAction::FarmDropSeed) {
            const auto key_of = [this](const InputActionDef& def) {
                return m_keys[static_cast<std::size_t>(def.action)];
            };
            if (!std::exchange(m_seedKeyArmed, false) || FindBindingConflict(action, code, key_of))
                continue;
        }
        ApplyInputEvent(action, event);
    }
    UpdateHolds(InputDevice::Keyboard);
    if (!m_detached)
        m_capture.OnKey(code, event);
}

void LocalBodyHost::ApplyGamepadFrame(const Input::GamepadFrame& frame, double seconds) {
    if (!frame.connected || frame.disconnected_event) {
        m_pad = {};
        m_owners.Clear(InputDevice::Pad);
        UpdateHolds(InputDevice::Pad);
        m_blockedPad.reset();
        m_capture.OnGamepadFrame(frame, seconds);
        return;
    }
    if (!m_capture.Open())
        return;
    const bool detached = m_detached;
    m_blockedPad &= frame.held;
    auto allowed = frame;
    allowed.held &= ~m_blockedPad;
    allowed.pressed &= ~m_blockedPad;
    m_pad = BodySampleFromGamepad(allowed);
    UpdateHolds(InputDevice::Pad);
    allowed.look_x *= static_cast<float>(LookScale());
    allowed.look_y *= static_cast<float>(LookScale()) * m_lookYSign;
    for (std::size_t i = 0; i < kInputActionCount; ++i) {
        if (allowed.pressed.test(i))
            ApplyInputEvent(static_cast<InputAction>(i), GLFW_PRESS);
        if (detached != m_detached)
            return;
    }
    if (!m_detached)
        m_capture.OnGamepadFrame(allowed, seconds);
    else if (CanFly())
        m_look.AddStick(allowed.look_x, allowed.look_y, m_config.stick_degrees_per_second, seconds);
}

void LocalBodyHost::OnMouseButton(int button, int event) {
    for (std::size_t i = 0; i < m_mouse.size(); ++i) {
        if (m_mouse[i] != button || i == static_cast<std::size_t>(InputAction::ToggleNoclip))
            continue;
        const bool press = event == GLFW_PRESS && m_capture.Open() && !m_mouseDown.test(i);
        if (press || event == GLFW_RELEASE)
            m_mouseDown.set(i, press);
        if (press) {
            if (i == static_cast<std::size_t>(InputAction::NextTool)) {
                m_mouseToolPressed = true;
            }
            ApplyInputEvent(static_cast<InputAction>(i), GLFW_PRESS);
        }
    }
    UpdateHolds(InputDevice::Mouse);
    if (!m_detached)
        m_capture.OnMouseButton(button, event);
}

bool LocalBodyHost::TakeMouseToolPress() {
    return std::exchange(m_mouseToolPressed, false);
}

double LocalBodyHost::LookScale() const {
    const double base = m_config.mouse_degrees_per_pixel;
    const double scale = base > 0 ? m_camera.MouseSensitivity / base : 1.0;
    return std::isfinite(scale) && scale >= 0 ? scale : 1.0;
}

void LocalBodyHost::OnLook(double dx, double dy) {
    dx *= LookScale();
    dy *= LookScale();
    if (!m_detached)
        m_capture.OnLook(dx, dy);
    else if (CanFly())
        m_look.AddMouse(dx, dy, m_config.mouse_degrees_per_pixel);
}

void LocalBodyHost::ReleaseControls() {
    m_commands.Clear();
    m_owners = {};
    m_seedKeyArmed = false;
    m_keysDown.reset();
    m_mouseDown.reset();
    m_mouseToolPressed = false;
    m_blockedPad |= m_pad.active;
    m_pad = {};
    m_look.Clear();
}

void LocalBodyHost::OnFocus(bool focused) {
    if (!focused)
        ReleaseControls();
    m_capture.OnFocus(focused);
}

void LocalBodyHost::OnGate(const Input::GamepadGate& gate) {
    // A closed gate can still receive UI-owned commands. Clear them on
    // the transition, not on each callback during the same ownership interval.
    if (gate.revision != m_gate.revision || (m_gate.gameplay_allowed && !gate.gameplay_allowed))
        ReleaseControls();
    m_capture.OnGate(gate);
    m_gate = gate;
}

void LocalBodyHost::SetTarget(std::optional<body::BodyKey> target,
                              std::optional<std::uint32_t> seat) {
    m_capture.SetTarget(target, seat);
}

bool LocalBodyHost::Dispatch(std::uint64_t tick, const Submit& local) {
    if (tick != m_next.tick || !tick || !m_next.command_sequence || !m_next.key.valid() ||
        (m_prediction != nullptr) == static_cast<bool>(local))
        return false;
    // Even while detached, a sealed hold must get its release. Detached
    // controls never enter BodyCapture, so subsequent commands are neutral.
    if (!m_sealed.has_value())
        m_sealed = m_capture.Seal(m_next);
    if (m_prediction) {
        // Prediction consumes the input even on packet loss. The sender owns
        // redundancy and must never advance prediction again for this tick.
        if (m_prediction->Submit(*m_sealed).status == Net::PredictionStatus::Invalid)
            return false;
    } else if (!local(*m_sealed)) {
        return false;
    }
    m_sealed.reset();
    ++m_next.tick;
    ++m_next.command_sequence;
    m_impacts.Advance();
    return true;
}

void LocalBodyHost::Resync(const body::BodyState& state) {
    if (state.key != m_next.key)
        return;
    m_sealed.reset();
    m_next = {state.session_epoch,
              state.key,
              state.control_epoch,
              state.tick + 1,
              state.ledger.last_command_sequence + 1};
    Observe(state);
}

BodyLookAccumulator::Delta LocalBodyHost::PendingLook() const {
    return m_detached ? BodyLookAccumulator::Delta{} : m_capture.PendingLook();
}

void LocalBodyHost::PumpPrediction() {
    if (m_prediction)
        m_prediction->Pump();
}

std::optional<ImpactCue> LocalBodyHost::ReceiveImpact(BodyFeedback disposition,
                                                      const body::BodyImpact& impact) {
    return m_impacts.Receive(disposition, impact);
}

std::shared_ptr<const Rendering::BodyViewFrame> LocalBodyHost::Present(
    Rendering::BodyViewInput input, const body::CandidateSet& cover, body::WorkBudget& budget) {
    if (input.state.key != m_next.key || input.state.control_epoch != m_next.control_epoch ||
        input.state.session_epoch != m_next.session_epoch)
        return {};
    Observe(input.state);
    if (m_prediction)
        input.root_correction = Metres(m_prediction->RenderPosition()) - m_feet;
    const auto look = PendingLook();
    input.look_yaw = look.yaw + m_unappliedYaw;
    input.look_pitch = look.pitch + m_unappliedPitch;
    auto frame = Rendering::BuildBodyView(input, cover, budget);
    if (frame && !m_detached) {
        frame->Apply(m_camera);
    }
    return frame;
}

bool LocalBodyHost::ReturnToFeet() {
    const auto& standing = m_access.standing;
    if (!m_access.relocate || !m_access.gather || !standing.count ||
        standing.count > body::kSweepShapeBudget)
        return false;
    auto feet = Player::FeetFromSpawnAnchor(m_camera.Position);
    if (m_access.clear)
        feet = m_access.clear(feet);
    body::SweepPose pose;
    for (int i = 0; i < 3; ++i)
        if (!body::MetresToMm(
                feet[i], body::kSweepWorldRangeMm, pose.position_mm[static_cast<std::size_t>(i)]))
            return false;
    if (!std::isfinite(m_camera.Yaw))
        return false;
    pose.yaw = static_cast<std::int32_t>(std::lround(std::fmod(90.0 - m_camera.Yaw, 360.0) * 256));
    pose.yaw = (pose.yaw + body::kYawUnitsPerTurn) % body::kYawUnitsPerTurn;
    body::CandidateSet scene;
    body::WorkBudget work;
    if (!m_access.gather(pose, scene, work) || scene.fault != body::SweepFault::None ||
        scene.count > body::kSweepCandidateBudget)
        return false;
    body::FinalizeCandidates(scene);
    body::SweepFault fault{};
    const auto gap = body::Separation(standing, pose, scene.view(), 0, fault);
    if (fault != body::SweepFault::None || gap < -body::kDistanceSlackMm - body::kContactGapMm ||
        !m_access.relocate(pose))
        return false;
    m_feet = Metres(pose.position_mm);
    m_crouching = false;
    return true;
}

bool LocalBodyHost::ToggleNoclip() {
    // The console calls this while it owns input, so the gate does not decide.
    if (!m_access.permitted || !m_access.permitted())
        return false;
    return SwitchNoclip();
}

bool LocalBodyHost::SwitchNoclip() {
    if (m_sealed)
        return false;
    if (m_detached && !ReturnToFeet())
        return false;
    // Withdraw unsealed actions and emit Up for published holds exactly once.
    // A closed gate has already done both.
    if (m_capture.Open()) {
        m_capture.OnFocus(false);
        m_capture.OnFocus(true);
    }
    ReleaseControls();
    m_detached = !m_detached;
    return true;
}

bool LocalBodyHost::CanFly() const {
    return m_detached && m_capture.Open() && m_access.permitted && m_access.permitted();
}

void LocalBodyHost::ProcessMouseScroll(double offset) {
    if (CanFly() && std::isfinite(offset))
        m_multiplier = static_cast<float>(std::clamp(m_multiplier + offset * 0.25, 0.1, 20.0));
}

void LocalBodyHost::UpdateNoclip(float seconds) {
    if (!CanFly()) {
        m_look.Clear();
        return;
    }
    const auto look = m_look.Take();
    const float yaw = 90.0f - m_camera.Yaw + static_cast<float>(look.yaw) / 256.0f;
    const float pitch = m_camera.Pitch + static_cast<float>(look.pitch) / 256.0f;
    m_camera.SetBodyFrame(
        m_camera.Position, std::fmod(yaw, 360.0f), std::clamp(pitch, -89.0f, 89.0f), 0);
    auto controls = m_pad;
    controls.active = m_owners.Of(InputDevice::Keyboard) | m_owners.Of(InputDevice::Mouse) |
                      m_owners.Of(InputDevice::Pad);
    const auto motion = ComposeBodyMotion(controls);
    const auto axis = [&](body::BodyAxis a) {
        return motion.axes[static_cast<std::size_t>(a)];
    };
    const auto atPace = [&](body::BodyAxis a) {
        return body::RoundDiv(static_cast<std::int64_t>(axis(a)) * motion.pace, 65535);
    };
    const body::Vec3i wish{atPace(body::BodyAxis::Strafe),
                           axis(body::BodyAxis::Vertical),
                           atPace(body::BodyAxis::Forward)};
    const auto world = body::RotateYaw(body::RotationOf(std::lround(yaw * 256)), wish);
    const auto scale = std::max<std::int64_t>(body::kAxisMax, body::Length(wish));
    const auto boost = controls.active.test(static_cast<std::size_t>(InputAction::Sprint)) ? 2 : 1;
    ProfileDriveNoclip(seconds,
                       glm::vec3(world.x, world.y, world.z) * static_cast<float>(boost) /
                           static_cast<float>(scale));
}

void LocalBodyHost::ProfileDriveNoclip(float seconds, const glm::vec3& wish) {
    if (CanFly() && seconds > 0 && std::isfinite(seconds))
        m_camera.Position += wish * (5.0f * m_multiplier * seconds);
}

void LocalBodyHost::ProfileFly(float seconds, const glm::vec3& wish) {
    // A profiling flight has its own gate, so it works without opening the player's free flight.
    const auto& allowed = m_access.profile_flight ? m_access.profile_flight : m_access.permitted;
    if (!allowed || !allowed() || (!m_detached && !SwitchNoclip()))
        return;
    if (seconds > 0 && std::isfinite(seconds))
        m_camera.Position += wish * (5.0f * m_multiplier * seconds);
}

glm::vec3 LocalBodyHost::GetPosition() const {
    return m_detached ? m_camera.Position : m_feet;
}

glm::vec3 LocalBodyHost::SavedSpawnAnchor() const {
    return Player::SavedSpawnAnchor(m_detached, m_feet, m_camera.Position);
}

void LocalBodyHost::DrawDebugContents() const {
    const auto at = GetPosition();
    const auto eye = m_camera.Position;
    const auto active = m_detached ? m_keysDown | m_pad.active : m_capture.Active();
    const bool sprint = active.test(static_cast<std::size_t>(InputAction::Sprint));
    ImGui::Text("Mode: %s", m_detached ? "Noclip" : "Walking");
    ImGui::Separator();
    ImGui::Text("Controller Pos: %.2f, %.2f, %.2f", at.x, at.y, at.z);
    ImGui::Text("Camera Pos:     %.2f, %.2f, %.2f", eye.x, eye.y, eye.z);
    ImGui::Separator();
    ImGui::Text("Sprinting: %s", sprint && !m_crouching ? "Yes" : "No");
    if (m_detached)
        ImGui::Text("Noclip Speed: %.2fx (Scroll Wheel)", m_multiplier);
    else {
        ImGui::Text("Crouching: %s", m_crouching ? "Yes" : "No");
        ImGui::Text("On Ground: %s", m_grounded ? "Yes" : "No");
    }
}
} // namespace Luminumbra::Client
