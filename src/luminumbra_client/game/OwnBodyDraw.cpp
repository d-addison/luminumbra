#include "game/OwnBody.h"

#include "app/LocalBodySession.h"
#include "luminumbra_common/body/BodyHands.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "player/BodyView.h"
#include "rendering/RenderPipeline.h"

#include <cmath>
#include <utility>

namespace Luminumbra::Client {

namespace anim = luminumbra::animation;
namespace body = luminumbra::body;

namespace {

constexpr float kMetresPerMm = 0.001f;
constexpr float kRadiansPerUnit = 3.14159265358979f / 180.0f / 256.0f;

bool Holds(const body::BodyState& state, const body::BodyProfile& profile) {
    body::HandState hands;
    return profile.find("hands") && body::BodyHands::Read(profile, state, hands) &&
           hands.object.valid();
}

// A wall that the wall pull clip can reach for: a hit within an arm and a half at chest height
// on a surface that stands more upright than a slope that can be walked.
constexpr float kWallUprightNormalY = 0.5f;

} // namespace

bool OwnBody::WallAhead(const Systems::PhysicsSystem& physics,
                        const body::BodyState& state,
                        const luminumbra::game::WallProbe& probe) {
    const float turn = glm::radians(static_cast<float>(state.yaw) / 256.0f);
    const glm::vec3 feet(static_cast<float>(state.position_mm[0]) * kMetresPerMm,
                         static_cast<float>(state.position_mm[1]) * kMetresPerMm,
                         static_cast<float>(state.position_mm[2]) * kMetresPerMm);
    // The figure faces +Z and a yaw turns it about +Y.
    return WallAheadOf(physics, feet, glm::vec3(std::sin(turn), 0.0f, std::cos(turn)), probe);
}

bool OwnBody::WallAheadOf(const Systems::PhysicsSystem& physics,
                          const glm::vec3& feet,
                          const glm::vec3& ahead,
                          const luminumbra::game::WallProbe& probe) {
    const glm::vec3 flat(ahead.x, 0.0f, ahead.z);
    if (glm::dot(flat, flat) < 1e-8f)
        return false;
    const glm::vec3 from = feet + glm::vec3(0.0f, probe.height_m, 0.0f);
    const auto hit = physics.audio_raycast(from, from + probe.reach_m * glm::normalize(flat));
    return hit.hit && !hit.dynamic_body && std::abs(hit.surface_normal.y) < kWallUprightNormalY;
}

App::FigureMotion
OwnBody::MotionOf(const body::BodyState& state, const body::BodyProfile& profile, bool wall_ahead) {
    App::FigureMotion motion;
    const float x = static_cast<float>(state.velocity_mm_s[0]) * kMetresPerMm;
    const float z = static_cast<float>(state.velocity_mm_s[2]) * kMetresPerMm;
    motion.speed = std::sqrt(x * x + z * z);
    motion.crouched = state.posture == 1;
    motion.lying =
        state.posture == 2 || state.medium == static_cast<std::uint8_t>(body::SurfaceMode::Swim);
    motion.holding = Holds(state, profile);
    motion.wall_ahead = wall_ahead;
    motion.pitch = static_cast<float>(state.pitch) * kRadiansPerUnit;
    return motion;
}

void OwnBody::Show(entt::registry& scene,
                   Rendering::RenderPipeline& pipeline,
                   const CharacterFigure* figure,
                   const std::shared_ptr<const Rendering::BodyViewFrame>& host,
                   const App::FigureMotion& motion,
                   float seconds) {
    const auto frame = Dress(figure, host, motion, seconds);
    if (!frame) {
        Hide(scene, pipeline);
        return;
    }
    if (!Owns(scene)) {
        // The world this body was made in may be gone; its id can name something else here.
        m_entity = scene.create();
        scene.emplace<Components::TransformComponent>(m_entity);
        scene.emplace<Components::SkinnedMeshComponent>(m_entity);
        scene.emplace<anim::AnimationPlayerComponent>(m_entity);
    }
    auto& mesh = scene.get<Components::SkinnedMeshComponent>(m_entity);
    mesh.meshPath = figure->mesh();
    mesh.textureSet = figure->textureSet();
    auto& player = scene.get<anim::AnimationPlayerComponent>(m_entity);
    player.skeleton = &figure->skeleton();
    m_skeleton = player.skeleton;
    player.pose = m_pose;
    player.palette = m_palette;
    scene.patch<Components::TransformComponent>(
        m_entity, [&](auto& transform) { transform.position = glm::vec3(frame->model[3]); });
    pipeline.select_body_view(m_entity, frame, Rendering::BodyPass::Local);
}

void OwnBody::Present(entt::registry& scene,
                      Rendering::RenderPipeline& pipeline,
                      const CharacterModels& models,
                      std::string_view race,
                      const App::LocalBodySession& player,
                      float seconds,
                      bool wall_ahead,
                      CharacterRole role) {
    const auto* figure = models.Find(race, role);
    const auto& view = player.View();
    if (!figure || !view) {
        Hide(scene, pipeline);
        return;
    }
    Show(scene,
         pipeline,
         figure,
         view,
         MotionOf(player.State(), player.Profile(), wall_ahead),
         seconds);
}

void OwnBody::Hide(entt::registry& scene, Rendering::RenderPipeline& pipeline) {
    m_hand.reset();
    m_figure = nullptr;
    m_palette.clear();
    m_play = {};
    if (m_entity == entt::null)
        return;
    pipeline.select_body_view(entt::null, nullptr, Rendering::BodyPass::Local);
    if (Owns(scene))
        scene.destroy(m_entity);
    m_entity = entt::null;
    m_skeleton = nullptr;
}

void OwnBody::Forget(Rendering::RenderPipeline& pipeline) {
    m_hand.reset();
    m_figure = nullptr;
    m_palette.clear();
    m_play = {};
    if (m_entity != entt::null)
        pipeline.select_body_view(entt::null, nullptr, Rendering::BodyPass::Local);
    m_entity = entt::null;
    m_skeleton = nullptr;
}

} // namespace Luminumbra::Client
