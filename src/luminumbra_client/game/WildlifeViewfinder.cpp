#include "game/WildlifeViewfinder.h"

#include "WorldScatter.h"
#include "app/WildlifeLibrary.h"
#include "game/WildlifePresentation.h"
#include "luminumbra_common/ai/DecompositionSystem.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/CreatureComponents.h"

#include <glm/glm.hpp>
#include <glm/gtc/constants.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

namespace Luminumbra::Client {
namespace {
namespace C = Luminumbra::Components;

constexpr int kSides = 16;
constexpr std::array kDistances{5.0f, kNearestWildlifeShotM, kFarthestWildlifeShotM};
constexpr float kEyeShare = 0.8f;     // of the standing height
constexpr float kAboveEyesM = 0.4f;   // the camera looks slightly down
constexpr float kAboveGroundM = 0.9f; // over the grass, for the small ones
constexpr float kSteepestM = 2.0f;    // more above the eyes is a view from a hill
constexpr float kAboveWaterM = 0.3f;
constexpr float kInViewM = 60.0f;
constexpr float kSampleM = 0.5f;
constexpr float kObstacleReachM = 24.0f;
constexpr float kTrunkM = 0.8f;       // radius at a scale of one, with some room
constexpr float kLowThingM = 1.2f;    // the same for a bush or a rock
constexpr float kUnknownTopM = 10.0f; // a part without a known height counts as tall

Vec3 Eyes(const WildlifeSubject& animal) {
    const float height = animal.eye_height > 0 ? animal.eye_height : animal.height * kEyeShare;
    return animal.feet + Vec3(0.0f, height, 0.0f);
}

// Whether the segment passes through an upright cylinder.
bool Hides(const WildlifeObstacle& thing, const Vec3& from, const Vec3& to) {
    const Vec2 along(to.x - from.x, to.z - from.z);
    const Vec2 away(thing.base.x - from.x, thing.base.z - from.z);
    const float length2 = glm::dot(along, along);
    const float t = length2 > 0.0f ? std::clamp(glm::dot(away, along) / length2, 0.0f, 1.0f) : 0.0f;
    const Vec2 gap = away - along * t;
    const float y = from.y + (to.y - from.y) * t;
    return glm::dot(gap, gap) < thing.radius * thing.radius && y >= thing.base.y &&
           y <= thing.base.y + thing.height;
}

bool Clear(const WildlifeSurroundings& around, const Vec3& from, const Vec3& to) {
    const int steps = std::max(1, static_cast<int>(glm::distance(from, to) / kSampleM));
    for (int i = 0; i < steps; ++i) {
        const Vec3 at = glm::mix(from, to, static_cast<float>(i) / static_cast<float>(steps));
        if (at.y < around.ground(at.x, at.z))
            return false;
    }
    if (std::ranges::any_of(around.obstacles,
                            [&](const auto& thing) { return Hides(thing, from, to); }))
        return false;
    return !around.blocked || !around.blocked(from, to);
}

bool InPicture(const WildlifeSurroundings& around, const WildlifeShot& shot, const Vec3& at) {
    const Vec3 forward = glm::normalize(shot.target - shot.camera);
    const Vec3 right = glm::normalize(glm::cross(forward, Vec3(0.0f, 1.0f, 0.0f)));
    const Vec3 up = glm::cross(right, forward);
    const Vec3 to = at - shot.camera;
    const float depth = glm::dot(to, forward);
    const float high = depth * std::tan(glm::radians(around.vertical_fov_degrees) * 0.5f);
    return depth > 0.0f && depth <= kInViewM && std::abs(glm::dot(to, up)) <= high &&
           std::abs(glm::dot(to, right)) <= high * around.aspect;
}

// The picture from one side (radians) at one distance along the ground.
std::optional<WildlifeShot> Stand(const WildlifeSubject& subject,
                                  std::span<const WildlifeSubject> others,
                                  const WildlifeSurroundings& around,
                                  float side,
                                  float distance) {
    const Vec3 eyes = Eyes(subject);
    // The body, not the eyes, belongs in the middle of the picture.
    WildlifeShot shot{.entity = subject.entity,
                      .species = subject.species,
                      .target = subject.feet + Vec3(0.0f, subject.height * 0.5f, 0.0f)};
    const float x = eyes.x + std::cos(side) * distance;
    const float z = eyes.z + std::sin(side) * distance;
    float y = std::max(eyes.y + kAboveEyesM, around.ground(x, z) + kAboveGroundM);
    if (around.water)
        y = std::max(y, around.water(x, z) + kAboveWaterM);
    if (y > eyes.y + kSteepestM)
        return std::nullopt;
    // Rising above the eyes must not carry the camera out of reach.
    const float rise = y - shot.target.y;
    const float flat = std::sqrt(std::max(distance * distance - rise * rise, 1.0f));
    shot.camera = Vec3(eyes.x + std::cos(side) * flat, y, eyes.z + std::sin(side) * flat);
    shot.distance = glm::distance(shot.camera, shot.target);
    if (shot.distance < kNearestWildlifeShotM - 0.01f ||
        shot.distance > kFarthestWildlifeShotM + 0.01f ||
        y < around.ground(shot.camera.x, shot.camera.z) + kAboveGroundM * 0.5f)
        return std::nullopt;
    for (const auto& thing : around.obstacles) {
        const Vec2 gap(thing.base.x - shot.camera.x, thing.base.z - shot.camera.z);
        if (glm::dot(gap, gap) < thing.radius * thing.radius)
            return std::nullopt;
    }
    if (!Clear(around, shot.camera, eyes) || !Clear(around, shot.camera, shot.target))
        return std::nullopt;
    shot.in_view = 1;
    for (const auto& other : others)
        if (other.entity != subject.entity && InPicture(around, shot, Eyes(other)) &&
            Clear(around, shot.camera, Eyes(other)))
            ++shot.in_view;
    return shot;
}

} // namespace

void AddScatterObstacles(const WorldScatter& scatter,
                         const Vec3& centre,
                         std::vector<WildlifeObstacle>& obstacles) {
    for (const auto layer : {ScatterLayer::Tree, ScatterLayer::Rock, ScatterLayer::Bush})
        for (const auto cell : ScatterCellsInReach(layer, {centre.x, centre.z}, kObstacleReachM))
            for (const auto& placed : scatter.cell(cell)) {
                const float top = scatter.parts()[placed.part].top_m;
                obstacles.push_back(
                    {.base = placed.position,
                     .radius = (layer == ScatterLayer::Tree ? kTrunkM : kLowThingM) *
                               std::max(placed.scale.x, placed.scale.z),
                     .height = (top > 0.0f ? top : kUnknownTopM) * placed.scale.y});
            }
}

std::vector<WildlifeSubject> DrawnWildlife(const entt::registry& registry, std::uint16_t species) {
    std::vector<std::pair<std::uint64_t, WildlifeSubject>> found;
    const auto view = registry.view<const WildlifeMotion,
                                    const C::CreatureComponent,
                                    const C::TransformComponent,
                                    const C::SkinnedMeshComponent>();
    for (const auto entity : view) {
        const auto& motion = view.get<const WildlifeMotion>(entity);
        const auto& creature = view.get<const C::CreatureComponent>(entity);
        if (!motion.placed || !motion.look || creature.eaten ||
            luminumbra::ai::DecompIsDead(registry, entity) ||
            (species != 0 && creature.species_id != species))
            continue;
        const auto* owner = registry.try_get<C::CreatureRegionComponent>(entity);
        const float scale = view.get<const C::TransformComponent>(entity).scale.y;
        found.push_back(
            {owner ? owner->persistent_id : static_cast<std::uint64_t>(entt::to_integral(entity)),
             {.entity = entity,
              .species = creature.species_id,
              .feet = motion.drawn_position,
              .height = std::max(0.1f,
                                 2.0f * motion.look->centre_height * motion.look->scale.y * scale *
                                     (motion.build.size * 0.001f)),
              .eye_height = motion.build.eye_mm * 0.001f}});
    }
    std::ranges::sort(found, {}, [](const auto& entry) { return entry.first; });
    std::vector<WildlifeSubject> subjects;
    subjects.reserve(found.size());
    for (const auto& entry : found)
        subjects.push_back(entry.second);
    return subjects;
}

std::optional<WildlifeShot> ChooseWildlifeShot(std::span<const WildlifeSubject> subjects,
                                               std::span<const WildlifeSubject> others,
                                               const Vec3& origin,
                                               const WildlifeSurroundings& around,
                                               const WildlifeShot* previous) {
    std::vector<const WildlifeSubject*> order;
    order.reserve(subjects.size());
    for (const auto& subject : subjects)
        order.push_back(&subject);
    std::ranges::stable_sort(order, {}, [&](const WildlifeSubject* subject) {
        const bool kept = previous && subject->entity == previous->entity;
        return kept ? -1.0f : glm::distance(subject->feet, origin);
    });
    for (const auto* subject : order) {
        if (previous && subject->entity == previous->entity) {
            const Vec3 away = previous->camera - previous->target;
            if (const auto same =
                    Stand(*subject, others, around, std::atan2(away.z, away.x), previous->distance))
                return same;
        }
        std::optional<WildlifeShot> best;
        for (const float distance : kDistances)
            for (int i = 0; i < kSides; ++i) {
                const float side =
                    glm::two_pi<float>() * static_cast<float>(i) / static_cast<float>(kSides);
                const auto shot = Stand(*subject, others, around, side, distance);
                if (shot && (!best || shot->in_view > best->in_view))
                    best = shot;
            }
        if (best)
            return best;
    }
    return std::nullopt;
}

} // namespace Luminumbra::Client
