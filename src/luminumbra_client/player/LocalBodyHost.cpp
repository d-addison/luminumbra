#include "player/LocalBodyHost.h"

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
    m_crouching = state.posture != 0;
    m_grounded = state.support.kind != body::SupportKind::None;
}

void LocalBodyHost::ApplyKeyBindings(const luminumbra::core::SystemConfig& config) {
    m_keys = ResolvePlayerKeys(config);
    m_keysDown.reset();
    m_capture.Rebind(m_keys);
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
    m_capture.SetPhotoMode(m_commands.PhotoActive());
}

void LocalBodyHost::ProcessKeyInput(int code, int event) {
    const bool detached = m_detached;
    for (std::size_t i = 0; i < m_keys.size(); ++i) {
        if (code != m_keys[i])
            continue;
        if (event == GLFW_RELEASE) {
            m_keysDown.reset(i);
            continue;
        }
        // A repeat is valid only after a press in this ownership interval.
        const bool held = m_keysDown.test(i);
        if (!m_capture.Open() || (event == GLFW_PRESS && held) || (event == GLFW_REPEAT && !held))
            continue;
        m_keysDown.set(i);
        ApplyInputEvent(static_cast<InputAction>(i), event);
        if (detached != m_detached)
            return;
    }
    if (!m_detached)
        m_capture.OnKey(code, event);
}

void LocalBodyHost::ApplyGamepadFrame(const Input::GamepadFrame& frame, double seconds) {
    if (!frame.connected || frame.disconnected_event) {
        m_pad = {};
        m_blockedPad.reset();
        m_capture.OnGamepadFrame(frame, seconds);
        return;
    }
    if (!m_capture.Open() || frame.dismiss_screen)
        return;
    const bool detached = m_detached;
    m_blockedPad &= frame.held;
    auto allowed = frame;
    allowed.held &= ~m_blockedPad;
    allowed.pressed &= ~m_blockedPad;
    m_pad = BodySampleFromGamepad(allowed);
    for (std::size_t i = 0; i < kInputActionCount; ++i) {
        if (allowed.pressed.test(i))
            ApplyInputEvent(static_cast<InputAction>(i), GLFW_PRESS);
        if (detached != m_detached)
            return;
    }
    if (!m_detached)
        m_capture.OnGamepadFrame(allowed, seconds);
    else if (CanFly())
        m_look.AddStick(frame.look_x, frame.look_y, m_config.stick_degrees_per_second, seconds);
}

void LocalBodyHost::OnMouseButton(int button, int event) {
    if (!m_detached)
        m_capture.OnMouseButton(button, event);
}

void LocalBodyHost::OnLook(double dx, double dy) {
    if (!m_detached)
        m_capture.OnLook(dx, dy);
    else if (CanFly())
        m_look.AddMouse(dx, dy, m_config.mouse_degrees_per_pixel);
}

void LocalBodyHost::ReleaseControls() {
    m_commands.Clear();
    m_keysDown.reset();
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
    if (gate.revision != m_gate.revision || !gate.gameplay_allowed)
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
    auto frame = Rendering::BuildBodyView(input, cover, budget);
    if (frame && !m_detached)
        frame->Apply(m_camera);
    return frame;
}

bool LocalBodyHost::PresentBiped(const body::BodyProfile& profile,
                                 const body::RigGeometry& rig,
                                 const body::BodyEntry& owner,
                                 const body::PreparedCollisionView* collision,
                                 bool apply_camera) {
    namespace anim = luminumbra::animation;
    const auto& state = owner.ledger.state();
    if (state.key != m_next.key || state.control_epoch != m_next.control_epoch ||
        state.session_epoch != m_next.session_epoch)
        return false;
    Observe(state);
    if (!apply_camera)
        return true;
    body::BipedMemory memory;
    if (!collision || !owner.shapes.count || rig.eyeRoles.empty() ||
        !body::ReadBiped(profile, state, memory))
        return false;
    body::CandidateSet cover;
    body::WorkBudget work;
    work.begin_tick();
    const glm::vec3 extent(1.0f, 2.5f, 1.0f);
    if (body::GatherCandidates(*collision, {m_feet - extent, m_feet + extent}, cover, work) !=
        body::SweepFault::None)
        return false;
    body::FinalizeCandidates(cover);
    anim::BodyRoleMap roles;
    anim::Skeleton skeleton;
    for (const auto& role : rig.roles) {
        roles.roleJoint.push_back(static_cast<std::int32_t>(skeleton.joints.size()));
        auto& joint = skeleton.joints.emplace_back();
        joint.parentIndex = role.parent;
        const auto& p = role.local.position;
        joint.bindPose.translation[0] = static_cast<float>(p.x) * 1e-6f;
        joint.bindPose.translation[1] = static_cast<float>(p.y) * 1e-6f;
        joint.bindPose.translation[2] = static_cast<float>(p.z) * 1e-6f;
    }
    const auto head = rig.eyeRoles.front();
    if (head >= skeleton.joints.size())
        return false;
    const auto& capsule = owner.shapes.shapes.front();
    const auto height = std::max(capsule.a.y, capsule.b.y) + capsule.radius;
    skeleton.joints[head].bindPose.translation[1] += static_cast<float>(height - 1800) * 0.001f;
    const auto pose = anim::MakeBindPose(skeleton);
    return Present({profile, rig, roles, skeleton, pose, state, memory, head}, cover, work) !=
           nullptr;
}

bool LocalBodyHost::ReturnToFeet() {
    const auto& standing = m_access.standing;
    if (!m_access.relocate || !m_access.gather || !standing.count ||
        standing.count > body::kSweepShapeBudget)
        return false;
    const auto feet = Player::FeetFromSpawnAnchor(m_camera.Position);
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
        !scene.count || scene.count > body::kSweepCandidateBudget)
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
    if (m_sealed || !m_capture.Open() || !m_access.permitted || !m_access.permitted())
        return false;
    if (m_detached && !ReturnToFeet())
        return false;
    // Withdraw unsealed actions and emit Up for published holds exactly once.
    m_capture.OnFocus(false);
    m_capture.OnFocus(true);
    ReleaseControls();
    m_detached = !m_detached;
    return true;
}

bool LocalBodyHost::CanFly() const {
    return m_detached && m_capture.Open() && m_access.permitted && m_access.permitted();
}

void LocalBodyHost::ProcessMouseScroll(double offset) {
    if (!m_capture.Open() || !std::isfinite(offset))
        return;
    m_camera.ProcessMouseScroll(static_cast<float>(offset));
    if (CanFly())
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
    controls.active |= m_keysDown;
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
