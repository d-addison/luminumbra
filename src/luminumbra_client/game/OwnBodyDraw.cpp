#include "game/OwnBody.h"

#include "app/LocalBodySession.h"
#include "luminumbra_common/body/BodyHands.h"
#include "luminumbra_common/components/CoreComponents.h"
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

} // namespace

bool OwnBody::Owns(const entt::registry& scene) const {
    if (m_entity == entt::null || !scene.valid(m_entity))
        return false;
    const auto* player = scene.try_get<anim::AnimationPlayerComponent>(m_entity);
    return player && m_skeleton && player->skeleton == m_skeleton;
}

App::FigureMotion
OwnBody::MotionOf(const body::BodyState& state, const body::BodyProfile& profile, bool wall_ahead) {
    App::FigureMotion motion;
    const float x = static_cast<float>(state.velocity_mm_s[0]) * kMetresPerMm;
    const float z = static_cast<float>(state.velocity_mm_s[2]) * kMetresPerMm;
    motion.speed = std::sqrt(x * x + z * z);
    motion.crouched = state.posture == 1;
    motion.lying = state.posture == 2 || state.medium != 0;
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
    scene.get<Components::TransformComponent>(m_entity).position = glm::vec3(frame->model[3]);
    pipeline.select_body_view(m_entity, frame, Rendering::BodyPass::Local);
}

void OwnBody::Present(entt::registry& scene,
                      Rendering::RenderPipeline& pipeline,
                      const CharacterModels& models,
                      std::string_view race,
                      const App::LocalBodySession& player,
                      float seconds) {
    const auto* figure = models.Find(race, CharacterRole::Player);
    const auto& view = player.View();
    if (!figure || !view) {
        Hide(scene, pipeline);
        return;
    }
    Show(scene, pipeline, figure, view, MotionOf(player.State(), player.Profile()), seconds);
}

void OwnBody::Hide(entt::registry& scene, Rendering::RenderPipeline& pipeline) {
    m_hand.reset();
    m_figure = nullptr;
    if (m_entity == entt::null)
        return;
    pipeline.select_body_view(entt::null, nullptr, Rendering::BodyPass::Local);
    if (Owns(scene))
        scene.destroy(m_entity);
    m_entity = entt::null;
    m_skeleton = nullptr;
}

} // namespace Luminumbra::Client
