#include "app/WildlifePresentation.h"

#include "core/Log.h"
#include "luminumbra_common/ai/CreatureReproductionSystem.h"
#include "luminumbra_common/ai/CreatureSpeciesRegistry.h"
#include "luminumbra_common/ai/DecompositionSystem.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/CreatureComponents.h"
#include "luminumbra_common/components/DecayComponents.h"
#include "luminumbra_common/components/ForagingComponents.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/GameSession.h"
#include "rendering/kit/CreatureCoat.h"
#include "rendering/passes/PlantProcgenPass.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <string>

#include <glm/gtc/constants.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>

namespace Luminumbra::Client {
namespace {
namespace anim = luminumbra::animation;
namespace C = Components;

// The simulation moves animals 30 times a second and frames come more often, so
// single-frame deltas alternate between zero and too fast.
constexpr float kVelocitySmoothing = 0.2f; // seconds
constexpr float kPositionSmoothing = 0.05f;
// Farther than any animal walks in one frame: a respawn or a restored save.
constexpr float kTeleportDistance = 3.0f;
constexpr float kTurnRate = 6.0f; // radians per second
// Ground speed at which the walk clip's feet do not slide: a 0.6 m leg swings
// 50 degrees in 0.4 s (tools/generate_grovestrider_gltf.py).
constexpr float kWalkClipSpeed = 1.3f;
constexpr float kFallSeconds = 0.6f;
// Body centre height and half width of the placeholder, for lying on its side.
constexpr float kBodyHeight = 0.85f;
constexpr float kBodyHalfWidth = 0.35f;

// Distant animals advance by whole steps with no body, so they are not drawn.
bool IsDistant(const entt::registry& registry, entt::entity entity) {
    const auto* coarse = registry.try_get<C::CreatureCoarseComponent>(entity);
    return coarse && coarse->tier != C::CreatureTier::Full;
}

float YawOf(const Quat& rotation) {
    const Vec3 forward = rotation * Vec3(0.0f, 0.0f, 1.0f);
    return std::atan2(forward.x, forward.z);
}

float Approach(float value, float target, float step) {
    return value < target ? std::min(value + step, target) : std::max(value - step, target);
}

double Wrapped(double time, float duration) {
    return duration > 0.0f ? std::fmod(time, static_cast<double>(duration)) : 0.0;
}

void TrackMovement(WildlifeMotion& motion, const C::TransformComponent& transform, float dt) {
    if (!motion.placed ||
        glm::distance(transform.position, motion.last_position) > kTeleportDistance) {
        if (!motion.placed)
            motion.yaw = YawOf(transform.rotation);
        motion.last_position = motion.drawn_position = transform.position;
        motion.velocity = Vec2(0.0f);
        motion.placed = true;
        return;
    }
    if (dt <= 0.0f)
        return;
    const Vec3 moved = transform.position - motion.last_position;
    motion.last_position = transform.position;
    motion.velocity += (Vec2(moved.x, moved.z) / dt - motion.velocity) *
                       (1.0f - std::exp(-dt / kVelocitySmoothing));
    motion.drawn_position +=
        (transform.position - motion.drawn_position) * (1.0f - std::exp(-dt / kPositionSmoothing));
}

void UpdateGait(WildlifeMotion& motion, float scale, float dt) {
    const float speed = glm::length(motion.velocity);
    motion.walking = speed > (motion.walking ? kWalkStopSpeed : kWalkStartSpeed);
    motion.walk_weight =
        Approach(motion.walk_weight, motion.walking ? 1.0f : 0.0f, dt / kClipBlendSeconds);
    if (motion.walking) {
        const float turn = std::remainder(
            std::atan2(motion.velocity.x, motion.velocity.y) - motion.yaw, glm::two_pi<float>());
        motion.yaw += std::clamp(turn, -kTurnRate * dt, kTurnRate * dt);
    }
    const float rate = std::clamp(speed / (kWalkClipSpeed * std::max(scale, 0.1f)), 0.6f, 2.5f);
    motion.idle_time = Wrapped(motion.idle_time + dt, motion.rig->idle.duration);
    motion.walk_time = Wrapped(motion.walk_time + dt * rate, motion.rig->walk.duration);
}

void SampleGait(const WildlifeMotion& motion, anim::AnimationPlayerComponent& player) {
    const auto& rig = *motion.rig;
    const auto sample = [&](const anim::AnimationClip& clip, double time) {
        return anim::SamplePose(rig.skeleton, clip, static_cast<float>(time));
    };
    if (motion.walk_weight <= 0.0f)
        player.pose = sample(rig.idle, motion.idle_time);
    else if (motion.walk_weight >= 1.0f)
        player.pose = sample(rig.walk, motion.walk_time);
    else
        player.pose = anim::BlendPoses(sample(rig.idle, motion.idle_time),
                                       sample(rig.walk, motion.walk_time),
                                       motion.walk_weight);
    anim::ComputeJointPalette(rig.skeleton, player.pose, player.palette);
}

// The renderer draws translate(position) * rotation * drawOffset * scale. Undo the
// simulated rotation so the drawn pose replaces it without writing it.
Mat4 DrawOffset(const WildlifeMotion& motion, const C::TransformComponent& transform, float sink) {
    const float roll = motion.fallen * glm::half_pi<float>();
    const float tipped = std::sin(roll);
    Mat4 drawn = glm::translate(Mat4(1.0f), motion.drawn_position - transform.position);
    drawn = glm::rotate(drawn, motion.yaw, Vec3(0.0f, 1.0f, 0.0f));
    drawn = glm::translate(drawn,
                           Vec3(kBodyHeight * transform.scale.y * tipped,
                                kBodyHalfWidth * transform.scale.x * (tipped - 2.0f * sink),
                                0.0f));
    drawn = glm::rotate(drawn, roll, Vec3(0.0f, 0.0f, 1.0f));
    return glm::mat4_cast(glm::inverse(transform.rotation)) * drawn;
}

// --- Ants ---
constexpr float kAntSpeed = 0.5f; // metres per second
constexpr float kAntDrawDistance = 48.0f;
constexpr float kAntLane = 0.12f; // half the gap between the two directions
constexpr Vec3 kAntColor{0.045f, 0.022f, 0.012f};
constexpr Vec3 kCrumbColor{0.75f, 0.42f, 0.10f};
constexpr auto kOctahedron = std::to_array<std::array<std::uint32_t, 3>>(
    {{0, 2, 3}, {0, 3, 4}, {0, 4, 5}, {0, 5, 2}, {1, 3, 2}, {1, 4, 3}, {1, 5, 4}, {1, 2, 5}});

void AppendOctahedron(AntMesh& mesh,
                      const Vec3& centre,
                      const Vec3& forward,
                      float length,
                      float radius,
                      Vec3 color) {
    const Vec3 up(0.0f, radius, 0.0f);
    const Vec3 ahead = forward * length;
    const Vec3 side = Vec3(forward.z, 0.0f, -forward.x) * radius;
    const auto base = static_cast<std::uint32_t>(mesh.vertices.size());
    for (const Vec3& corner : {up, -up, side, ahead, -side, -ahead})
        // A negative u selects the rigid matte surface; zero would glow like a marker.
        mesh.vertices.push_back(
            {centre + corner, glm::normalize(corner), Vec2(-1.0f, 0.0f), color});
    for (const auto& triangle : kOctahedron)
        for (const auto corner : triangle)
            mesh.indices.push_back(base + corner);
}
} // namespace

bool LoadWildlifeRig(const std::filesystem::path& root, const WildlifeModel& model, GaitRig& rig) {
    anim::SkinnedMeshAsset mesh;
    anim::AnimClipAsset idle;
    anim::AnimClipAsset walk;
    // Try every file, so one report names everything that is missing.
    bool loaded = true;
    const auto report = [&](bool ok, const char* file) {
        if (!ok)
            LUMINUMBRA_CORE_ERROR("No animals will appear: cannot load {}", (root / file).string());
        loaded = loaded && ok;
    };
    report(anim::LoadSkinnedMeshAsset((root / model.mesh).string(), mesh), model.mesh);
    report(anim::LoadAnimClipAsset((root / model.idle_clip).string(), idle), model.idle_clip);
    report(anim::LoadAnimClipAsset((root / model.walk_clip).string(), walk), model.walk_clip);
    if (loaded)
        rig = {anim::BuildSkeleton(mesh), anim::BuildClip(idle), anim::BuildClip(walk)};
    return loaded;
}

void AttachWildlifeModel(entt::registry& registry,
                         entt::entity entity,
                         const luminumbra::ai::CreatureSpecies& species,
                         const GaitRig& rig,
                         float phase) {
    C::SkinnedMeshComponent mesh;
    mesh.meshPath = WildlifeModelFor(species.species_id()).mesh;
    mesh.materialId = 3u;
    mesh.tintR = species.base_color[0];
    mesh.tintG = species.base_color[1];
    mesh.tintB = species.base_color[2];
    const auto coat = Luminumbra::Rendering::SurfaceStateModel::CoatFor(species.id);
    mesh.coatStrength = coat.strength;
    mesh.coatLay = coat.lay;
    registry.emplace<C::SkinnedMeshComponent>(entity, std::move(mesh));

    // No clip on the player: the simulation tick must not advance or resample it.
    // UpdateWildlifePresentation writes the pose.
    registry.emplace<anim::AnimationPlayerComponent>(entity).skeleton = &rig.skeleton;

    auto& motion = registry.emplace<WildlifeMotion>(entity);
    motion.rig = &rig;
    motion.idle_time = static_cast<double>(phase * rig.idle.duration);
    motion.walk_time = static_cast<double>(phase * rig.walk.duration);
}

std::size_t DressNewbornWildlife(entt::registry& registry,
                                 const luminumbra::ai::CreatureSpeciesRegistry& species,
                                 const GaitRig& rig) {
    std::vector<entt::entity> newborns;
    for (const auto entity :
         registry
             .view<luminumbra::ai::ReproductionBorn, C::CreatureComponent, C::TransformComponent>(
                 entt::exclude<C::SkinnedMeshComponent>)) {
        if (!luminumbra::ai::DecompIsDead(registry, entity) && !IsDistant(registry, entity))
            newborns.push_back(entity);
    }
    std::size_t dressed = 0;
    for (const auto entity : newborns) {
        const auto* kind = species.Find(registry.get<C::CreatureComponent>(entity).species_id);
        if (!kind)
            continue;
        const float phase = static_cast<float>(entt::to_entity(entity) % 16u) / 16.0f;
        AttachWildlifeModel(registry, entity, *kind, rig, phase);
        ++dressed;
    }
    return dressed;
}

void DressRegionalWildlife(entt::registry& registry,
                           const luminumbra::ai::CreatureSpeciesRegistry& species,
                           const GaitRig& rig,
                           std::size_t& cursor) {
    const auto& owners = registry.storage<C::CreatureRegionComponent>();
    const std::size_t visits = std::min(owners.size(), kRegionalDressBudget);
    for (std::size_t i = 0; i < visits; ++i) {
        if (cursor >= owners.size())
            cursor = 0;
        const auto entity = owners.data()[cursor++];
        if (IsDistant(registry, entity)) {
            // Only a model attached here; a scenario may have drawn its own.
            if (registry.all_of<WildlifeMotion>(entity)) {
                registry.remove<WildlifeMotion,
                                C::SkinnedMeshComponent,
                                anim::AnimationPlayerComponent>(entity);
            }
            continue;
        }
        // UpdateWildlifePresentation stops drawing a finished carcass; keep it so.
        const auto* decay = registry.try_get<C::DecayComponent>(entity);
        if ((decay && decay->fully_decomposed) ||
            registry.any_of<C::SkinnedMeshComponent, anim::AnimationPlayerComponent>(entity) ||
            !registry.all_of<C::CreatureComponent, C::TransformComponent>(entity))
            continue;
        const auto* kind = species.Find(registry.get<C::CreatureComponent>(entity).species_id);
        if (!kind)
            continue;
        const float phase = static_cast<float>(entt::to_entity(entity) % 16u) / 16.0f;
        AttachWildlifeModel(registry, entity, *kind, rig, phase);
    }
}

void UpdateWildlifePresentation(entt::registry& registry, float dt) {
    std::vector<entt::entity> gone;
    auto view = registry.view<WildlifeMotion,
                              const C::TransformComponent,
                              C::SkinnedMeshComponent,
                              anim::AnimationPlayerComponent>();
    for (const auto entity : view) {
        auto& motion = view.get<WildlifeMotion>(entity);
        const auto& transform = view.get<const C::TransformComponent>(entity);
        auto& player = view.get<anim::AnimationPlayerComponent>(entity);
        TrackMovement(motion, transform, dt);

        float sink = 0.0f;
        if (luminumbra::ai::DecompIsDead(registry, entity)) {
            const auto* decay = registry.try_get<C::DecayComponent>(entity);
            if (decay && decay->fully_decomposed) {
                gone.push_back(entity);
                continue;
            }
            motion.fallen = Approach(motion.fallen, 1.0f, dt / kFallSeconds);
            if (decay && decay->decay_duration > 0) {
                // Sink into the ground over the second half of decomposition.
                const float progress = static_cast<float>(decay->decay_ticks) /
                                       static_cast<float>(decay->decay_duration);
                sink = std::clamp(progress * 2.0f - 1.0f, 0.0f, 1.0f);
            }
            if (player.palette.empty())
                SampleGait(motion, player); // otherwise hold the last living pose
        } else {
            motion.fallen = 0.0f;
            UpdateGait(motion, transform.scale.y, dt);
            SampleGait(motion, player);
        }
        view.get<C::SkinnedMeshComponent>(entity).drawOffset = DrawOffset(motion, transform, sink);
    }
    // A finished carcass of a founder stays in the simulation; stop drawing it.
    for (const auto entity : gone)
        registry.remove<WildlifeMotion, C::SkinnedMeshComponent, anim::AnimationPlayerComponent>(
            entity);
}

AntPose AntPoseAt(double time, std::size_t index, std::size_t count, Vec2 nest, Vec2 food) {
    Vec2 along = food - nest;
    float length = glm::length(along);
    if (length < 1.0f) { // no trail to walk: circle out from the nest and back
        along = Vec2(1.0f, 0.0f);
        length = 1.0f;
    } else {
        along /= length;
    }
    const Vec2 side(along.y, -along.x);
    // Even spacing along the round trip, broken up so the line is not mechanical.
    const double jitter = std::fmod(static_cast<double>(index) * 0.618034, 1.0) * 0.6;
    const double lap = time * kAntSpeed / (2.0 * length) +
                       (static_cast<double>(index) + jitter) /
                           static_cast<double>(std::max<std::size_t>(count, 1));
    const auto phase = static_cast<float>(lap - std::floor(lap));
    const bool laden = phase >= 0.5f;
    const float way = laden ? 2.0f - 2.0f * phase : 2.0f * phase; // 0 = nest, 1 = food
    const float offset = static_cast<float>(index) * 1.7f;
    const auto across = [&](float at) {
        const float room = 4.0f * at * (1.0f - at); // the lanes meet at both ends
        return room *
               ((laden ? -kAntLane : kAntLane) + 0.08f * std::sin(at * length * 2.2f + offset));
    };
    constexpr float kStep = 0.01f;
    const float slope = (across(way + kStep) - across(way - kStep)) / (2.0f * kStep * length);
    const Vec2 heading = glm::normalize(along + side * slope);
    return {nest + along * (way * length) + side * across(way), laden ? -heading : heading, laden};
}

AntMesh BuildAntMesh(const entt::registry& registry,
                     double time,
                     const Vec3& eye,
                     const std::function<Vec2(int, int)>& cell_to_world,
                     const std::function<float(Vec2)>& ground_height) {
    AntMesh mesh;
    const auto ants = registry.view<const C::ForagerComponent, const C::TransformComponent>();
    const auto foods = registry.view<const C::FoodSourceComponent>();
    const auto count = static_cast<std::size_t>(std::distance(ants.begin(), ants.end()));
    std::size_t index = 0;
    for (const auto entity : ants) {
        const auto slot = index++;
        const auto& ant = ants.get<const C::ForagerComponent>(entity);
        const Vec2 nest = cell_to_world(ant.home_x, ant.home_z);
        if (glm::distance(nest, Vec2(eye.x, eye.z)) > kAntDrawDistance)
            continue;
        // The colony settles on the nearest food that is left.
        Vec2 food = nest;
        float nearest = std::numeric_limits<float>::max();
        for (const auto source : foods) {
            const auto& stock = foods.get<const C::FoodSourceComponent>(source);
            const Vec2 at = cell_to_world(stock.cell_x, stock.cell_z);
            const float distance = glm::distance(at, nest);
            if (stock.amount > 0 && distance < nearest) {
                nearest = distance;
                food = at;
            }
        }
        const AntPose pose = AntPoseAt(time, slot, count, nest, food);
        const float size = ants.get<const C::TransformComponent>(entity).scale.x;
        const Vec3 forward(pose.heading.x, 0.0f, pose.heading.y);
        const Vec3 body(
            pose.position.x, ground_height(pose.position) + 0.3f * size, pose.position.y);
        AppendOctahedron(
            mesh, body - forward * (0.45f * size), forward, 0.38f * size, 0.24f * size, kAntColor);
        AppendOctahedron(mesh, body, forward, 0.26f * size, 0.14f * size, kAntColor);
        AppendOctahedron(
            mesh, body + forward * (0.36f * size), forward, 0.2f * size, 0.18f * size, kAntColor);
        if (pose.laden)
            AppendOctahedron(mesh,
                             body + forward * (0.66f * size) + Vec3(0.0f, 0.12f * size, 0.0f),
                             forward,
                             0.18f * size,
                             0.18f * size,
                             kCrumbColor);
    }
    return mesh;
}

void UpdateAntMarkers(Rendering::PlantProcgenPass* pass,
                      world::GameSession& session,
                      std::unordered_map<std::uint32_t, float>& cell_heights,
                      double time,
                      const Vec3& eye) {
    auto* world = session.GetWorldSystem();
    if (!pass || !world)
        return;
    const int last_cell = session.ScentFieldCells() - 1;
    const auto cell_height = [&](int x, int z) {
        x = std::clamp(x, 0, last_cell);
        z = std::clamp(z, 0, last_cell);
        const std::uint32_t key =
            (static_cast<std::uint32_t>(x) << 16) | static_cast<std::uint32_t>(z);
        auto found = cell_heights.find(key);
        if (found == cell_heights.end())
            found = cell_heights
                        .emplace(key,
                                 world->GetTerrainHeightAt(session.ScentCellToWorldX(x),
                                                           session.ScentCellToWorldZ(z)))
                        .first;
        return found->second;
    };
    // One lookup per cell, then interpolation, so a walking ant follows the slope.
    const auto ground = [&](Vec2 at) {
        const float size = session.ScentCellSize();
        const float gx = (at.x - session.ScentCellToWorldX(0)) / size;
        const float gz = (at.y - session.ScentCellToWorldZ(0)) / size;
        const int x = static_cast<int>(std::floor(gx));
        const int z = static_cast<int>(std::floor(gz));
        const float fx = gx - static_cast<float>(x);
        const float fz = gz - static_cast<float>(z);
        return glm::mix(glm::mix(cell_height(x, z), cell_height(x + 1, z), fx),
                        glm::mix(cell_height(x, z + 1), cell_height(x + 1, z + 1), fx),
                        fz);
    };
    const AntMesh mesh = BuildAntMesh(
        session.GetRegistry(),
        time,
        eye,
        [&](int x, int z) {
            return Vec2(session.ScentCellToWorldX(x), session.ScentCellToWorldZ(z));
        },
        ground);
    pass->set_enabled(!mesh.indices.empty());
    if (pass->enabled())
        pass->set_plants(mesh.vertices, mesh.indices, pass->signature() + 1);
}

} // namespace Luminumbra::Client
