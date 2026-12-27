#include "game/CharacterPreview.h"

#include "luminumbra_common/animation/AnimationRuntime.h"
#include "luminumbra_common/components/CoreComponents.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace Luminumbra::Client {

namespace anim = luminumbra::animation;

namespace {

constexpr float kTwoPi = 2.0f * std::numbers::pi_v<float>;
// How much of the picture's height the figure fills, and how far off the camera stands.
constexpr float kFill = 0.88f;
constexpr float kDistanceM = 3.5f;
constexpr float kMinFrameFactor = 1.0f;

float Wrapped(float radians) {
    radians = std::fmod(radians, kTwoPi);
    return radians < 0.0f ? radians + kTwoPi : radians;
}

} // namespace

void PreviewSpin::Advance(float seconds) {
    seconds = std::max(seconds, 0.0f);
    if (m_rest > 0.0f) {
        m_rest = std::max(0.0f, m_rest - seconds);
        return;
    }
    m_yaw = Wrapped(m_yaw + kRadiansPerSecond * seconds);
}

void PreviewSpin::Drag(float pixels) {
    m_yaw = Wrapped(m_yaw + pixels * kRadiansPerPixel);
    m_rest = kRestSeconds;
}

void PreviewSpin::Reset() {
    m_yaw = 0.0f;
    m_rest = 0.0f;
}

bool PreviewFits(int frame_width, int frame_height) {
    return frame_width >= static_cast<int>(kMinFrameFactor * kPreviewWidth) &&
           frame_height >= static_cast<int>(kMinFrameFactor * kPreviewHeight);
}

PreviewShot
ShootFigure(const glm::vec3& stand, const glm::vec3& flat_front, float height_m, int frame_height) {
    PreviewShot shot;
    height_m = std::max(height_m, 0.1f);
    const float tan_crop = 0.5f * (height_m / kFill) / kDistanceM;
    // The picture is `kPreviewHeight` of the frame's `frame_height` rows.
    const float tan_frame = tan_crop * static_cast<float>(std::max(frame_height, kPreviewHeight)) /
                            static_cast<float>(kPreviewHeight);
    shot.crop_fov_degrees = glm::degrees(2.0f * std::atan(tan_crop));
    shot.frame_fov_degrees = glm::degrees(2.0f * std::atan(tan_frame));
    shot.target = stand + glm::vec3(0.0f, 0.5f * height_m, 0.0f);
    shot.eye = shot.target - flat_front * kDistanceM;
    // The Camera's front is (cos yaw, 0, sin yaw) when level.
    shot.yaw_degrees = glm::degrees(std::atan2(flat_front.z, flat_front.x));
    // The figure faces +Z, and a turn about +Y takes it to (sin, 0, cos): it faces the camera when
    // that is against the way the camera looks.
    shot.facing = std::atan2(-flat_front.x, -flat_front.z);
    return shot;
}

void CharacterPreview::Bind(const CharacterModels* models,
                            const luminumbra::game::RaceBodies* races) {
    m_models = models;
    m_races = races;
}

void CharacterPreview::Hide() {
    if (m_entity != entt::null && m_scene.valid(m_entity))
        m_scene.destroy(m_entity);
    m_entity = entt::null;
    m_figure.reset();
    m_play = {};
}

void CharacterPreview::Show(std::string_view race) {
    Select(race);
}

const CharacterFigure* CharacterPreview::Select(std::string_view race) {
    // The role other players are seen in: the head is there.
    auto figure =
        m_models && !race.empty() ? m_models->Acquire(race, CharacterRole::Visitor) : nullptr;
    if (Showing() && race == m_race && figure &&
        m_scene.get<anim::AnimationPlayerComponent>(m_entity).skeleton_owner ==
            figure->SkeletonOwner()) {
        m_figure = std::move(figure);
        return m_figure.get();
    }
    Hide();
    m_race = std::string(race);
    m_spin.Reset();
    if (!figure)
        return nullptr;
    m_figure = std::move(figure);
    m_entity = m_scene.create();
    m_scene.emplace<Components::TransformComponent>(m_entity);
    auto& mesh = m_scene.emplace<Components::SkinnedMeshComponent>(m_entity);
    mesh.meshPath = m_figure->mesh();
    mesh.textureSet = m_figure->textureSet();
    auto& player = m_scene.emplace<anim::AnimationPlayerComponent>(m_entity);
    player.BindSkeleton(m_figure->SkeletonOwner());
    return m_figure.get();
}

void CharacterPreview::Advance(float seconds) {
    m_spin.Advance(seconds);
}

float CharacterPreview::HeightMeters() const {
    if (!m_races || !m_races->Has(m_race))
        return static_cast<float>(luminumbra::game::DefaultRaceBody().body_height_mm) * 0.001f;
    return static_cast<float>(m_races->Find(m_race).body_height_mm) * 0.001f;
}

glm::quat CharacterPreview::Rotation(const glm::vec3& flat_front) const {
    const auto shot = ShootFigure(glm::vec3(0.0f), flat_front, HeightMeters(), kPreviewHeight);
    return glm::angleAxis(shot.facing + m_spin.yaw(), glm::vec3(0.0f, 1.0f, 0.0f));
}

bool CharacterPreview::Place(const glm::vec3& stand, const glm::vec3& flat_front, float seconds) {
    const auto* figure = Select(m_race);
    if (!figure)
        return false;
    auto& transform = m_scene.get<Components::TransformComponent>(m_entity);
    transform.position = stand;
    transform.rotation = Rotation(flat_front);
    transform.scale = glm::vec3(figure->scale());
    auto& player = m_scene.get<anim::AnimationPlayerComponent>(m_entity);
    // At rest: the idle clip of the model, with nothing held.
    figure->Pose(App::FigureMotion{}, std::max(seconds, 0.0f), m_play, player.pose);
    anim::ComputeJointPalette(figure->skeleton(), player.pose, player.palette);
    return true;
}

} // namespace Luminumbra::Client
