#pragma once

#include <glm/ext/matrix_clip_space.hpp>
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include "FarWorldSelection.h"

#include <vector>

namespace Luminumbra::Rendering {

// Defines several possible options for camera movement. Used as abstraction to stay away from
// window-system specific input methods
enum Camera_Movement {
    FORWARD,
    BACKWARD,
    LEFT,
    RIGHT
};

// Default camera values
const float YAW = -90.0f;
const float PITCH = 0.0f;
const float SPEED = 2.5f;
const float SENSITIVITY = 0.1f;
const float ZOOM = 45.0f;
const float NEAR_PLANE = 0.1f;
// Legacy two-tier heightfield path: the legacy path streams F2 to 3000 m and
// fragments clip at 3050 m; the 3200 m far plane leaves projection margin.
// Far-region triangles straddling that plane can rasterize as sky-crossing
// slivers. The ladder plane is Luminumbra::World::kFarPlaneMeters and is
// selected only when the ladder renders.
const float FAR_PLANE = Luminumbra::World::kLegacyFarPlaneMeters;

// Right-handed, finite reversed-Z projection for GL_ZERO_TO_ONE: near -> 1,
// far -> 0. Swapping the planes avoids subtracting conventional depth from 1,
// which would lose the floating-point precision this convention preserves.
inline glm::mat4
ReversedZPerspective(float fov_y, float aspect, float near_plane, float far_plane) {
    return glm::perspectiveRH_ZO(fov_y, aspect, far_plane, near_plane);
}

// An abstract camera class that processes input and calculates the corresponding Euler Angles,
// Vectors and Matrices for use in OpenGL
class Camera {
public:
    // camera Attributes
    glm::vec3 Position;
    glm::vec3 Front;
    glm::vec3 Up;
    glm::vec3 Right;
    glm::vec3 WorldUp;
    // euler Angles
    float Yaw;
    float Pitch;
    // camera options
    float MovementSpeed;
    float MouseSensitivity;
    float Zoom;

    // constructor with vectors
    Camera(glm::vec3 position = glm::vec3(0.0f, 0.0f, 0.0f),
           glm::vec3 up = glm::vec3(0.0f, 1.0f, 0.0f),
           float yaw = YAW,
           float pitch = PITCH)
        : Front(glm::vec3(0.0f, 0.0f, -1.0f))
        , MovementSpeed(SPEED)
        , MouseSensitivity(SENSITIVITY)
        , Zoom(ZOOM) {
        Position = position;
        WorldUp = up;
        Yaw = yaw;
        Pitch = pitch;
        updateCameraVectors();
    }
    // constructor with scalar values
    Camera(
        float posX, float posY, float posZ, float upX, float upY, float upZ, float yaw, float pitch)
        : Front(glm::vec3(0.0f, 0.0f, -1.0f))
        , MovementSpeed(SPEED)
        , MouseSensitivity(SENSITIVITY)
        , Zoom(ZOOM) {
        Position = glm::vec3(posX, posY, posZ);
        WorldUp = glm::vec3(upX, upY, upZ);
        Yaw = yaw;
        Pitch = pitch;
        updateCameraVectors();
    }

    glm::mat4 GetViewMatrix() const {
        return glm::lookAt(Position, Position + Front, Up);
    }

    glm::mat4 GetProjectionMatrix(int screen_width, int screen_height) const {
        if (screen_height == 0)
            screen_height = 1; // Prevent division by zero
        return ReversedZPerspective(glm::radians(Zoom),
                                    (float)screen_width / (float)screen_height,
                                    GetNearPlane(),
                                    GetFarPlane());
    }

    // --- ADD THESE TWO GETTERS ---
    float GetNearPlane() const {
        return NEAR_PLANE;
    }
    float GetFarPlane() const {
        return m_frame_far_plane;
    }

    // Render metadata is selected once between frames; camera pose stays const.
    // All pass projections, inverses, frusta and captures consume this plane.
    void SelectFarWorldPlane(FarWorldMode effective) const {
        m_frame_far_plane = FarWorldPlane(effective);
    }

    // processes input received from any keyboard-like input system. Accepts input parameter in the
    // form of camera defined ENUM (to abstract it from windowing systems)
    void ProcessKeyboard(Camera_Movement direction, float deltaTime) {
        float velocity = MovementSpeed * deltaTime;
        if (direction == FORWARD)
            Position += Front * velocity;
        if (direction == BACKWARD)
            Position -= Front * velocity;
        if (direction == LEFT)
            Position -= Right * velocity;
        if (direction == RIGHT)
            Position += Right * velocity;
    }

    // processes input received from a mouse input system. Expects the offset value in both the x
    // and y direction.
    void ProcessMouseMovement(float xoffset, float yoffset, bool constrainPitch = true) {
        xoffset *= MouseSensitivity;
        yoffset *= MouseSensitivity;

        Yaw += xoffset;
        Pitch += yoffset;

        // make sure that when pitch is out of bounds, screen doesn't get flipped
        if (constrainPitch) {
            if (Pitch > 89.0f)
                Pitch = 89.0f;
            if (Pitch < -89.0f)
                Pitch = -89.0f;
        }

        // update Front, Right and Up Vectors using the updated Euler angles
        updateCameraVectors();
    }

    // processes input received from a mouse scroll-wheel event. Only requires input on the vertical
    // wheel-axis
    void ProcessMouseScroll(float yoffset) {
        Zoom -= (float)yoffset;
        if (Zoom < 1.0f)
            Zoom = 1.0f;
        if (Zoom > 45.0f)
            Zoom = 45.0f;
    }

    // Opt-in only. The body looks along +Z at yaw zero. Rebuild the basis
    // before applying the visual roll so it never accumulates between frames.
    void SetBodyFrame(glm::vec3 position, float body_yaw, float pitch, float roll) {
        Position = position;
        WorldUp = {0.0f, 1.0f, 0.0f};
        Yaw = 90.0f - body_yaw;
        Pitch = pitch;
        updateCameraVectors();
        const float angle = glm::radians(roll);
        Right = glm::normalize(Right * glm::cos(angle) + Up * glm::sin(angle));
        Up = glm::normalize(glm::cross(Right, Front));
    }

    void updateCameraVectors() {
        glm::vec3 front;
        front.x = static_cast<float>(cos(glm::radians(Yaw)) * cos(glm::radians(Pitch)));
        front.y = static_cast<float>(sin(glm::radians(Pitch)));
        front.z = static_cast<float>(sin(glm::radians(Yaw)) * cos(glm::radians(Pitch)));
        Front = glm::normalize(front);
        Right = glm::normalize(glm::cross(Front, WorldUp));
        Up = glm::normalize(glm::cross(Right, Front));
    }

private:
    mutable float m_frame_far_plane = FAR_PLANE;
};
} // namespace Luminumbra::Rendering
