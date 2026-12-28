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

void DetachLocalBodyView(void* target, entt::entity owner) {
    auto& pipeline = *static_cast<Rendering::RenderPipeline*>(target);
    if (pipeline.selected_body_view() == owner) {
        pipeline.select_body_view(entt::null, nullptr, Rendering::BodyPass::Local);
    }
}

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
                   float seconds,
                   const body::BodyKey& key) {
    ShowOwned(scene, pipeline, figure, {}, host, motion, seconds, key);
}

void OwnBody::ShowOwned(entt::registry& scene,
                        Rendering::RenderPipeline& pipeline,
                        const CharacterFigure* figure,
                        std::shared_ptr<const CharacterFigure> owner,
                        const std::shared_ptr<const Rendering::BodyViewFrame>& host,
                        const App::FigureMotion& motion,
                        float seconds,
                        const body::BodyKey& key) {
    if (m_sceneOwner.Attached() && (!m_sceneOwner.SameScene(scene) || m_key != key)) {
        ResetSession();
    }
    const auto frame = Dress(figure, host, motion, seconds);
    if (!frame) {
        Hide(scene, pipeline);
        return;
    }
    m_key = key;
    const App::SceneSkeletonOwner::ViewDetach detach{
        pipeline.lifetime_token(), &pipeline, &DetachLocalBodyView};
    const auto entity = m_sceneOwner.Bind(
        scene, figure->mesh(), figure->textureSet(), &figure->skeleton(), std::move(owner), detach);
    auto& player = scene.get<anim::AnimationPlayerComponent>(entity);
    if (!player.skeleton_owner) {
        player.BindSkeleton(figure->SkeletonOwner());
    }
    player.pose = m_pose;
    player.palette = frame->palette;
    scene.patch<Components::TransformComponent>(
        entity, [&](auto& transform) { transform.position = glm::vec3(frame->model[3]); });
    pipeline.select_body_view(entity, frame, Rendering::BodyPass::Local);
}

void OwnBody::Present(entt::registry& scene,
                      Rendering::RenderPipeline& pipeline,
                      const CharacterModels& models,
                      std::string_view race,
                      const App::LocalBodySession& player,
                      float seconds,
                      bool wall_ahead,
                      CharacterRole role,
                      const App::FigureAction* action) {
    const auto connection = App::BodyConnection::Of(player.State());
    if ((m_session && m_session != player.Instance()) ||
        (m_sceneOwner.Attached() && !m_sceneOwner.SameScene(scene)) ||
        (m_connection && *m_connection != connection)) {
        ResetSession();
    }
    m_session = player.Instance();
    m_connection = connection;
    auto figure = models.Acquire(race, role);
    const auto& view = player.View();
    auto motion = MotionOf(player.State(), player.Profile(), wall_ahead);
    if (!figure || !view) {
        Hide(scene, pipeline);
        m_play.cursor.ObserveExcluded(action, motion.lying);
        return;
    }
    motion.action = action;
    // Take the raw pointer first: argument evaluation order is unspecified, so the
    // moved-from owner must not be read in the same call.
    const CharacterFigure* const raw = figure.get();
    ShowOwned(scene, pipeline, raw, std::move(figure), view, motion, seconds, player.State().key);
}

void OwnBody::Hide(entt::registry&, Rendering::RenderPipeline& pipeline) {
    Forget(pipeline);
}

void OwnBody::Forget(Rendering::RenderPipeline& pipeline) {
    m_key = {};
    m_hand.reset();
    m_figure = nullptr;
    m_skeleton.reset();
    m_palette.clear();
    m_play.actions.reset();
    m_play.cursor.ClearPendingClosing();
    if (m_play.cursor.currentId.Valid()) {
        m_play.cursor.skippedSequence = m_play.cursor.sequence;
        m_play.cursor.skippedProgress = m_play.cursor.furthest;
        m_play.cursor.hidden = true;
    }
    const auto owner = m_sceneOwner.Entity();
    m_sceneOwner.Release();
    // Release detaches through the view that Bind recorded; this covers a body shown before
    // one was recorded, and still leaves another owner's selection alone.
    if (owner != entt::null && pipeline.selected_body_view() == owner) {
        pipeline.select_body_view(entt::null, nullptr, Rendering::BodyPass::Local);
    }
}

} // namespace Luminumbra::Client
