#pragma once

// The Body A capture stage (skinned_mesh_visual_smoke --body-views).
//
// Runs the shipped biped policy through one short scripted scene per evidence
// view and keeps the tick each view is about. A shot holds one BodyViewFrame, so
// the eye and the observer images always show the same pose. No GL is used here:
// the scenario runner draws the shots, and the CPU test judges the same shots.

#include "luminumbra_common/animation/BodyConstraints.h"
#include "player/BodyView.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace Luminumbra::Client::ScenarioHarness {

// A point the body has to reach, and where the submitted palette put it.
struct BodyViewSocket {
    std::string name;
    glm::vec3 expected{0.0f};
    glm::vec3 drawn{0.0f};
};

struct BodyViewShot {
    std::string name; // the evidence view id without its "view/" prefix
    std::uint64_t tick = 0;
    std::shared_ptr<const Rendering::BodyViewFrame> frame;
    glm::vec3 observer{0.0f}; // observer camera and what it looks at, metres
    glm::vec3 focus{0.0f};
    std::string stage_mesh; // the scene's solids, relative to the stage origin
    std::vector<BodyViewSocket> sockets;
    std::vector<luminumbra::animation::BodyContactEvent> contacts;
    std::size_t expected_contacts = 0;
    float stance_drift_m = 0.0f; // worst planted sole movement
    float ground_error_m = 0.0f; // worst planted sole height above its ground
    std::uint32_t joints = 0;
    std::uint32_t indices = 0;
    std::string input_sha256; // every encoded command up to the tick
};

struct BodyViewStage {
    glm::vec3 origin{0.0f};
    std::string body_mesh;
    std::vector<BodyViewShot> shots; // in evidence order
};

inline constexpr float kBodyViewPixelTolerance = 2.0f;
inline constexpr float kBodyViewFootTolerance = 0.02f; // metres

// Writes the generated meshes below `dir` and runs every scene. False leaves a
// reason: a scene that never reaches its pose is a failure, not a missing shot.
[[nodiscard]] bool BuildBodyViewStage(const std::filesystem::path& dir,
                                      luminumbra::body::Vec3i origin_mm,
                                      BodyViewStage& out,
                                      std::string& error);

// Empty when the shot is fit to capture at this size, otherwise the reason.
[[nodiscard]] std::string CheckBodyViewShot(const BodyViewShot& shot, int width, int height);

// Aim `camera` for one of the two images of a shot.
void AimBodyViewCamera(const BodyViewShot& shot, bool eye, Rendering::Camera& camera);

} // namespace Luminumbra::Client::ScenarioHarness
