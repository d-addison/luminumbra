// The Body A paired captures: skinned_mesh_visual_smoke --body-views. The stage
// decides what each view shows; this file only draws it and saves both images.
#include <glad/glad.h>
// glad must come before GLFW.
#include <GLFW/glfw3.h>

#include "core/Log.h"
#include "core/ScenarioRunnerImpl.h"
#include "core/scenarios/BodyViewStage.h"
#include "luminumbra_common/animation/AnimationRuntime.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/GameSession.h"
#include "nlohmann/json.hpp"
#include "rendering/Camera.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

using namespace Luminumbra::Client::ScenarioHarness;

namespace {
// Let temporal history settle on the new shot before its image is read.
constexpr int kSettleFrames = 8;
constexpr float kStageHeight = 30.0f; // metres above the terrain, so only sky is behind

entt::entity SpawnMesh(entt::registry& registry, std::uint32_t material) {
    const auto entity = registry.create();
    registry.emplace<Luminumbra::Components::TransformComponent>(entity);
    registry.emplace<Luminumbra::Components::SkinnedMeshComponent>(entity).materialId = material;
    registry.emplace<luminumbra::animation::AnimationPlayerComponent>(entity);
    return entity;
}

nlohmann::json Point(glm::vec3 at) {
    return {at.x, at.y, at.z};
}
} // namespace

void ScenarioRunnerImpl::failBodyViews(const std::string& reason) {
    LUMINUMBRA_CORE_ERROR("skinned_mesh_visual_smoke body views refused: {}", reason);
    body_views_failed = true;
    scenario_failed = true;
    scenario_failure_reason = "body_views: " + reason;
    exit_code = 2;
    glfwSetWindowShouldClose(window, true);
}

bool ScenarioRunnerImpl::driveBodyViews() {
    if (body_views_failed)
        return true;
    auto& registry = gameSession->GetRegistry();
    if (!body_view_stage) {
        auto stage = std::make_shared<BodyViewStage>();
        const auto at = g_camera->Position;
        const float ground = gameSession->GetWorldSystem()->GetTerrainHeightAt(at.x, at.z);
        const auto mm = [](float metres) {
            return static_cast<std::int64_t>(std::llround(metres)) * 1000;
        };
        std::string error;
        if (!BuildBodyViewStage(scenario_config.artifact_dir / "body-views" / "meshes",
                                {mm(at.x), mm(ground + kStageHeight), mm(at.z)},
                                *stage,
                                error)) {
            failBodyViews(error);
            return true;
        }
        body_view_stage = std::move(stage);
        body_view_owner = SpawnMesh(registry, 4);
        body_view_solids = SpawnMesh(registry, 1);
        registry.get<Luminumbra::Components::SkinnedMeshComponent>(body_view_owner).meshPath =
            body_view_stage->body_mesh;
        registry.patch<Luminumbra::Components::TransformComponent>(
            body_view_solids,
            [&](auto& transform) { transform.position = body_view_stage->origin; });
        registry.get<luminumbra::animation::AnimationPlayerComponent>(body_view_solids).palette = {
            1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    }
    const auto& shots = body_view_stage->shots;
    const auto image = std::min(body_view_image, shots.size() * 2 - 1);
    const auto& shot = shots[image / 2];
    const bool eye = image % 2 == 0;
    registry.get<Luminumbra::Components::SkinnedMeshComponent>(body_view_solids).meshPath =
        shot.stage_mesh;
    registry.patch<Luminumbra::Components::TransformComponent>(
        body_view_owner,
        [&](auto& transform) { transform.position = glm::vec3(shot.frame->model[3]); });
    registry.get<luminumbra::animation::AnimationPlayerComponent>(body_view_owner).palette =
        shot.frame->palette;
    renderPipeline.select_body_view(body_view_owner,
                                    shot.frame,
                                    eye ? Luminumbra::Rendering::BodyPass::Local
                                        : Luminumbra::Rendering::BodyPass::Observer);
    AimBodyViewCamera(shot, eye, *g_camera);
    return true;
}

void ScenarioRunnerImpl::captureBodyViews(double progress) {
    if (body_views_failed || !body_view_stage)
        return;
    const auto& shots = body_view_stage->shots;
    if (body_view_image == shots.size() * 2)
        return;
    if (progress >= 0.95) {
        failBodyViews("time ran out after " + std::to_string(body_view_image) + " images");
        return;
    }
    if (++body_view_held < kSettleFrames)
        return;
    int width = 0;
    int height = 0;
    glfwGetFramebufferSize(window, &width, &height);
    const auto& shot = shots[body_view_image / 2];
    const bool eye = body_view_image % 2 == 0;
    if (const auto fault = CheckBodyViewShot(shot, width, height); !fault.empty()) {
        failBodyViews(fault);
        return;
    }
    const auto draws = renderPipeline.get_last_render_pass_stats().skinned_draws;
    if (draws < 2) {
        // Either the body or its stage was not submitted. Meshes load on first use.
        return;
    }
    const auto name = "body-views/" + shot.name + (eye ? "-eye.ppm" : "-observer.ppm");
    std::vector<unsigned char> pixels;
    if (!readScenarioPixels(width, height, pixels))
        return;
    if (!writeScenarioPixels(scenario_config.artifact_dir / name, width, height, pixels)) {
        failBodyViews("could not write " + name);
        return;
    }
    if (eye)
        body_view_records.push_back({{"id", "view/" + shot.name},
                                     {"tick", shot.tick},
                                     {"contacts", shot.contacts.size()},
                                     {"input_sha256", shot.input_sha256},
                                     {"stance_drift_m", shot.stance_drift_m},
                                     {"ground_error_m", shot.ground_error_m}});
    body_view_records.back()[eye ? "eye" : "observer"] = {{"path", name},
                                                          {"frame", body_view_image},
                                                          {"skinned_draws", draws},
                                                          {"camera", Point(g_camera->Position)},
                                                          {"front", Point(g_camera->Front)},
                                                          {"fov_deg", g_camera->Zoom}};
    body_view_held = 0;
    if (++body_view_image < shots.size() * 2)
        return;
    std::ofstream out(scenario_config.artifact_dir / "body-views" / "captures.json");
    out << nlohmann::json{{"schema", "luminumbra.body_view_captures.v1"},
                          {"scenario", "skinned_mesh_visual_smoke"},
                          {"resolution", {width, height}},
                          {"overlays", false},
                          {"origin_m", Point(body_view_stage->origin)},
                          {"views", body_view_records}}
               .dump(2)
        << '\n';
    if (!out.flush())
        failBodyViews("could not write the capture index");
}
