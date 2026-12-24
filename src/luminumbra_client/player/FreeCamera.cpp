#include "player/FreeCamera.h"

#include "rendering/Camera.h"

#include <utility>

namespace Luminumbra::Client {

FreeCamera::Pose FreeCamera::Read(const Rendering::Camera& camera) {
    return {camera.Position, camera.Yaw, camera.Pitch};
}

void FreeCamera::Write(Rendering::Camera& camera, const Pose& pose) {
    camera.Position = pose.position;
    camera.Yaw = pose.yaw;
    camera.Pitch = pose.pitch;
    camera.updateCameraVectors();
}

void FreeCamera::Enter(const Rendering::Camera& camera) {
    if (m_active)
        return;
    m_active = true;
    m_screenshot = false;
    m_shown = true;
    m_pose = m_player = Read(camera);
}

void FreeCamera::Exit(Rendering::Camera& camera) {
    if (!m_active)
        return;
    ShowPlayer(camera);
    m_active = false;
    m_screenshot = false;
}

void FreeCamera::Look(Rendering::Camera& camera, float dx, float dy) {
    if (!m_active)
        return;
    const Pose player = Read(camera);
    Write(camera, m_pose);
    camera.ProcessMouseMovement(dx, dy);
    m_pose = Read(camera);
    if (!m_shown)
        Write(camera, player);
}

void FreeCamera::Move(const Rendering::Camera& camera, glm::vec3 wish, bool fast, float seconds) {
    if (!m_active || !(seconds > 0.0f))
        return;
    const float length = glm::length(wish);
    if (!(length > 0.0f))
        return;
    if (length > 1.0f)
        wish /= length;
    Rendering::Camera view = camera;
    Write(view, m_pose);
    m_pose.position += (view.Right * wish.x + view.WorldUp * wish.y + view.Front * wish.z) *
                       ((fast ? kFastSpeed : kSpeed) * seconds);
}

void FreeCamera::ShowPlayer(Rendering::Camera& camera) {
    if (m_active && m_shown) {
        Write(camera, m_player);
        m_shown = false;
    }
}

void FreeCamera::Apply(Rendering::Camera& camera) {
    if (!m_active)
        return;
    if (!m_shown)
        m_player = Read(camera);
    Write(camera, m_pose);
    m_shown = true;
}

void FreeCamera::RequestScreenshot() {
    m_screenshot = m_active;
}

bool FreeCamera::TakeScreenshotRequest() {
    return std::exchange(m_screenshot, false);
}

} // namespace Luminumbra::Client
