#include "game/WildlifeCapture.h"

#include "WorldScatter.h"
#include "luminumbra_common/ai/CreatureSpeciesRegistry.h"
#include "luminumbra_common/core/Log.h"
#include "luminumbra_common/systems/PhysicsSystem.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/GameSession.h"
#include "rendering/Camera.h"

#include <glm/glm.hpp>

#include <algorithm>
#include <cmath>
#include <vector>

namespace Luminumbra::Client {

bool WildlifeCapture::Frame(world::GameSession& session,
                            const entt::registry& registry,
                            const WorldScatter* scatter,
                            Rendering::Camera& camera,
                            float aspect) {
    const auto* world = session.GetWorldSystem();
    const auto* table = session.GetSpeciesTable();
    if (!world || !table)
        return false;
    std::uint16_t wanted = 0;
    if (!species.empty()) {
        const auto* kind = table->FindByName(species);
        if (!kind)
            return false;
        wanted = kind->species_id();
    }
    const auto all = DrawnWildlife(registry);
    auto subjects = all;
    std::erase_if(subjects,
                  [&](const auto& animal) { return wanted != 0 && animal.species != wanted; });
    const Vec3 origin = session.GetMetadata().spawnPoint;
    std::vector<WildlifeObstacle> obstacles;
    WildlifeSurroundings around{
        .ground = [&](float x, float z) { return world->GetTerrainHeightAt(x, z); },
        .water = [&](float x, float z) { return world->WaterLevelAt(x, z); },
        .vertical_fov_degrees = camera.Zoom,
        .aspect = aspect};
    if (const auto* physics = session.GetPhysicsSystem())
        around.blocked = [physics](const glm::vec3& from, const glm::vec3& to) {
            return physics->world_blocks(from, to);
        };
    std::ranges::stable_sort(subjects, {}, [&](const auto& animal) {
        const bool kept = shot && shot->entity == animal.entity;
        return kept ? -1.0f : glm::distance(animal.feet, origin);
    });
    // One animal at a time, so only the plants and rocks around it are looked up.
    for (const auto& subject : subjects) {
        obstacles.clear();
        if (scatter)
            AddScatterObstacles(*scatter, subject.feet, obstacles);
        around.obstacles = obstacles;
        const auto found =
            ChooseWildlifeShot({&subject, 1}, all, origin, around, shot ? &*shot : nullptr);
        if (!found)
            continue;
        if (!shot || shot->entity != found->entity) {
            const auto* kind = table->Find(found->species);
            LUMINUMBRA_CORE_INFO("Timelapse-creatures: framing {} from {:.1f} m, {:.0f} m from the "
                                 "spawn point",
                                 kind ? kind->id : std::to_string(found->species),
                                 found->distance,
                                 glm::distance(subject.feet, origin));
        }
        shot = found;
        const glm::vec3 d = glm::normalize(shot->target - shot->camera);
        camera.Position = shot->camera;
        camera.Yaw = glm::degrees(std::atan2(d.z, d.x));
        camera.Pitch = glm::degrees(std::asin(std::clamp(d.y, -1.0f, 1.0f)));
        camera.updateCameraVectors();
        return true;
    }
    return false;
}

} // namespace Luminumbra::Client
