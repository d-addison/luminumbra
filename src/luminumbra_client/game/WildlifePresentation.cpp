#include "game/WildlifePresentation.h"

#include "game/WildlifeState.h"
#include "luminumbra_common/ai/CreatureBrain.h"
#include "luminumbra_common/ai/CreatureReproductionSystem.h"
#include "luminumbra_common/ai/CreatureSpeciesRegistry.h"
#include "luminumbra_common/ai/DecompositionSystem.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "luminumbra_common/components/CreatureComponents.h"
#include "luminumbra_common/components/DecayComponents.h"
#include "luminumbra_common/components/ForagingComponents.h"
#include "luminumbra_common/components/ThirstComponents.h"
#include "luminumbra_common/systems/SHIELD_WorldSystem.h"
#include "luminumbra_common/world/GameSession.h"
#include "rendering/passes/PlantProcgenPass.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <string>
#include <tuple>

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
constexpr float kFallSeconds = 0.6f;
constexpr float kThreatRate = 4.0f;         // per second, from at ease to ready to strike
constexpr float kThreatHead = 0.7f;         // radians that the head goes down
constexpr float kThreatLow = 0.2f;          // of the height that the body goes down
constexpr float kFlightYawRate = 4.0f;      // radians per second a flyer turns to its heading
constexpr float kAttitudeSmoothing = 0.25f; // seconds to ease banking and pitch
constexpr float kGravity = 9.81f;           // m/s^2, for the bank of a coordinated turn
constexpr float kMinPitchSpeed = 0.5f;      // m/s, keeps a hover from pitching straight up

// Distant animals advance by whole steps with no body, so they are not drawn.
bool IsDistant(const entt::registry& registry, entt::entity entity) {
    const auto* coarse = WildlifeState::Read<C::CreatureCoarseComponent>(registry, entity);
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

// Faces a flyer along its heading and leans it: into a turn by the centripetal pull it feels, and
// nose up or down with its climb, within what its species can do. The lean eases out on landing.
void TrackFlight(WildlifeMotion& motion, const C::CreatureFlightComponent* flight, float dt) {
    motion.airborne = C::CreatureIsAirborne(flight);
    float bank = 0.0f;
    float pitch = 0.0f;
    if (motion.airborne && dt > 0.0f) {
        const float before = motion.yaw;
        const float want = std::atan2(flight->heading_x, flight->heading_z);
        const float turn = std::remainder(want - motion.yaw, glm::two_pi<float>());
        motion.yaw += std::clamp(turn, -kFlightYawRate * dt, kFlightYawRate * dt);
        const float yaw_rate = std::remainder(motion.yaw - before, glm::two_pi<float>()) / dt;
        const float speed = glm::length(motion.velocity);
        // Facing +Z with +Y up, a positive yaw turns to the animal's left, which a roll about +Z
        // would lift: bank the other way. A positive pitch about +X tips the nose down.
        bank = std::clamp(
            -std::atan(yaw_rate * speed / kGravity), -motion.look->max_bank, motion.look->max_bank);
        pitch = std::clamp(-std::atan2(flight->vertical_speed, std::max(speed, kMinPitchSpeed)),
                           -motion.look->max_pitch,
                           motion.look->max_pitch);
    }
    const float ease = 1.0f - std::exp(-dt / kAttitudeSmoothing);
    motion.bank += (bank - motion.bank) * ease;
    motion.pitch += (pitch - motion.pitch) * ease;
}

Vec3 GrowthScale(const WildlifeMotion& motion) {
    const float size = motion.build.size * 0.001f;
    return Vec3(size, size, size * (motion.build.trunk * 0.001f));
}

void UpdateGait(WildlifeMotion& motion, float scale, float dt) {
    const float speed = glm::length(motion.velocity);
    motion.walking =
        !motion.airborne && speed > (motion.walking ? kWalkStopSpeed : kWalkStartSpeed);
    motion.walk_weight =
        Approach(motion.walk_weight, motion.walking ? 1.0f : 0.0f, dt / kClipBlendSeconds);
    if (motion.walking) {
        const float turn = std::remainder(
            std::atan2(motion.velocity.x, motion.velocity.y) - motion.yaw, glm::two_pi<float>());
        motion.yaw += std::clamp(turn, -kTurnRate * dt, kTurnRate * dt);
    }
    const float stride = motion.look->gait_speed * std::max(scale, 0.1f);
    const float rate = std::clamp(speed * (motion.build.gait * 0.001f) / stride, 0.6f, 2.5f);
    motion.idle_time = Wrapped(motion.idle_time + dt, motion.look->rig->idle.duration);
    motion.walk_time = Wrapped(motion.walk_time + dt * rate, motion.look->rig->walk.duration);
}

// Shows what a hunter is about to do: it faces the player, lower and lower until it strikes.
void TrackThreat(WildlifeMotion& motion, const C::CreatureThreatComponent* threat, float dt) {
    using Stage = C::CreatureThreatStage;
    float want = 0.0f;
    if (threat && threat->stage == Stage::Warn)
        want = 0.6f;
    else if (threat && threat->stage == Stage::Close)
        want = 0.4f;
    else if (threat && threat->stage == Stage::WindUp)
        want = 1.0f;
    motion.threat = Approach(motion.threat, want, dt * kThreatRate);
    if (!threat || threat->stage == Stage::Leave || motion.walking ||
        (threat->aim_x_mm == 0 && threat->aim_z_mm == 0))
        return;
    const float turn = std::remainder(
        std::atan2(static_cast<float>(threat->aim_x_mm), static_cast<float>(threat->aim_z_mm)) -
            motion.yaw,
        glm::two_pi<float>());
    motion.yaw += std::clamp(turn, -kTurnRate * dt, kTurnRate * dt);
}

void LowerHead(const anim::Skeleton& skeleton, float angle, anim::Pose& pose) {
    const auto head = std::ranges::find(
        skeleton.joints, anim::HashJointName("head"), &anim::SkeletonJoint::nameHash);
    const auto index = static_cast<std::size_t>(head - skeleton.joints.begin());
    if (index >= pose.joints.size())
        return;
    auto& rotation = pose.joints[index].rotation;
    const Quat turned = glm::angleAxis(angle, Vec3(1.0f, 0.0f, 0.0f)) *
                        Quat(rotation[3], rotation[0], rotation[1], rotation[2]);
    rotation[0] = turned.x;
    rotation[1] = turned.y;
    rotation[2] = turned.z;
    rotation[3] = turned.w;
}

void SampleGait(WildlifeMotion& motion, anim::AnimationPlayerComponent& player) {
    const auto& rig = *motion.look->rig;
    const auto sample = [&](const anim::AnimationClip& clip, double time) {
        return anim::SamplePose(rig.skeleton, clip, static_cast<float>(time));
    };
    if (const auto* clip = FlightClipOf(rig.flight, motion.flight.clip))
        player.pose = sample(*clip, motion.flight.time);
    else if (motion.walk_weight <= 0.0f)
        player.pose = sample(rig.idle, motion.idle_time);
    else if (motion.walk_weight >= 1.0f)
        player.pose = sample(rig.walk, motion.walk_time);
    else
        player.pose = anim::BlendPoses(sample(rig.idle, motion.idle_time),
                                       sample(rig.walk, motion.walk_time),
                                       motion.walk_weight);
    ApplyProportions(*motion.look, player.pose);
    if (motion.threat > 0.0f)
        LowerHead(rig.skeleton, motion.threat * kThreatHead, player.pose);
    // Change limb thickness about the joint axis so the sole stays on the walk plane.
    if (motion.build.head != 1000 || motion.build.legs != 1000) {
        for (std::size_t i = 0; i < rig.skeleton.joints.size(); ++i) {
            const auto name = rig.skeleton.joints[i].nameHash;
            auto& scale = player.pose.joints[i].scale;
            if (name == anim::HashJointName("head")) {
                for (int axis = 0; axis < 3; ++axis)
                    scale[axis] *= motion.build.head * 0.001f;
            } else if (name == anim::HashJointName("leg_fl") ||
                       name == anim::HashJointName("leg_fr") ||
                       name == anim::HashJointName("leg_bl") ||
                       name == anim::HashJointName("leg_br")) {
                scale[0] *= motion.build.legs * 0.001f;
                scale[2] *= motion.build.legs * 0.001f;
            }
        }
    }
    anim::ComputeJointPalette(rig.skeleton, player.pose, player.palette);
    motion.pose_age = 0;
}

struct PoseCandidate {
    float distance = 0.0f; // squared
    std::uint32_t age = 0;
    entt::entity entity = entt::null;
};

// Puts the animals to pose this frame first and returns how many they are. Ties
// break on the entity, so the choice does not depend on storage order.
std::size_t ChoosePoses(std::vector<PoseCandidate>& animals) {
    if (animals.size() <= kDetailedWildlife)
        return animals.size();
    const auto nearer = [](const PoseCandidate& a, const PoseCandidate& b) {
        return std::tie(a.distance, a.entity) < std::tie(b.distance, b.entity);
    };
    const auto longer = [&](const PoseCandidate& a, const PoseCandidate& b) {
        return a.age != b.age ? a.age > b.age : nearer(a, b);
    };
    const auto rest =
        animals.begin() + static_cast<std::ptrdiff_t>(kDetailedWildlife - kRotatingWildlife);
    std::nth_element(animals.begin(), rest, animals.end(), nearer);
    std::nth_element(
        rest, rest + static_cast<std::ptrdiff_t>(kRotatingWildlife), animals.end(), longer);
    return kDetailedWildlife;
}

// Reports each foot that landed while the walk clip went from phase `from` to `to`.
void AddContacts(entt::entity entity,
                 const WildlifeMotion& motion,
                 const Vec3& scale,
                 float from,
                 float to,
                 std::vector<WildlifeContact>& contacts) {
    const Quat facing = glm::angleAxis(motion.yaw, Vec3(0.0f, 1.0f, 0.0f));
    for (const auto& foot : motion.look->feet)
        for (const float event : foot.events)
            if (from <= to ? from < event && event <= to : from < event || event <= to)
                contacts.push_back(
                    {entity, motion.drawn_position + facing * (foot.rest * scale), &foot});
}

// The renderer draws translate(position) * rotation * drawOffset * scale. Undo the
// simulated rotation so the drawn pose replaces it without writing it.
Mat4 DrawOffset(const WildlifeMotion& motion, const C::TransformComponent& transform, float sink) {
    const WildlifeLook& look = *motion.look;
    const Vec3 model_scale = look.scale * GrowthScale(motion);
    const Vec3 scale = transform.scale * model_scale;
    const float roll = motion.fallen * glm::half_pi<float>();
    const float tipped = std::sin(roll);
    Mat4 drawn = glm::translate(Mat4(1.0f), motion.drawn_position - transform.position);
    drawn = glm::rotate(drawn, motion.yaw, Vec3(0.0f, 1.0f, 0.0f));
    drawn = glm::translate(drawn,
                           Vec3(look.centre_height * scale.y * tipped,
                                look.half_width * scale.x * (tipped - 2.0f * sink),
                                0.0f));
    drawn = glm::rotate(drawn, roll, Vec3(0.0f, 0.0f, 1.0f));
    if (motion.bank != 0.0f || motion.pitch != 0.0f) {
        // Lean about the middle of the body, so a banking flyer does not swing its wing tips
        // through the ground nor shift its centre.
        const Vec3 middle(0.0f, look.centre_height * scale.y, 0.0f);
        drawn = glm::translate(drawn, middle);
        drawn = glm::rotate(drawn, motion.pitch, Vec3(1.0f, 0.0f, 0.0f));
        drawn = glm::rotate(drawn, motion.bank, Vec3(0.0f, 0.0f, 1.0f));
        drawn = glm::translate(drawn, -middle);
    }
    const Vec3 low(1.0f, 1.0f - kThreatLow * motion.threat, 1.0f); // the feet stay on the ground
    return glm::mat4_cast(glm::inverse(transform.rotation)) * glm::scale(drawn, model_scale * low);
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

bool LoadWildlife(const std::filesystem::path& root,
                  const luminumbra::ai::CreatureSpeciesRegistry& species,
                  WildlifeLibrary& library,
                  std::vector<std::string>& errors) {
    std::vector<WildlifeKind> kinds;
    constexpr float kRadiansPerDegree = glm::pi<float>() / 180.0f;
    for (const auto& kind : species.all()) {
        WildlifeKind entry{kind.species_id(),
                           kind.id,
                           Vec3(kind.base_color[0], kind.base_color[1], kind.base_color[2])};
        entry.growth = kind.growth;
        if (kind.flight) {
            entry.can_fly = true;
            entry.max_bank = kind.flight->max_bank_deg * kRadiansPerDegree;
            entry.max_pitch = kind.flight->max_pitch_deg * kRadiansPerDegree;
        }
        kinds.push_back(std::move(entry));
    }
    return library.Load(root, kinds, errors);
}

void AttachWildlifeModel(entt::registry& registry,
                         entt::entity entity,
                         const luminumbra::ai::CreatureSpecies& species,
                         const WildlifeLibrary& library,
                         float phase) {
    const auto look = library.Share(species.species_id());
    if (!look)
        return; // only without any models: the library holds every registered species
    C::SkinnedMeshComponent mesh;
    mesh.meshPath = look->mesh;
    mesh.materialId = 3u;
    mesh.tintR = look->tint.r;
    mesh.tintG = look->tint.g;
    mesh.tintB = look->tint.b;
    mesh.textureSet = look->texture_set;
    mesh.coatStrength = look->coat.strength;
    mesh.coatLay = look->coat.lay;
    registry.emplace<C::SkinnedMeshComponent>(entity, std::move(mesh));

    // No clip on the player: the simulation tick must not advance or resample it.
    // UpdateWildlifePresentation writes the pose.
    auto& player = registry.emplace<anim::AnimationPlayerComponent>(entity);
    player.BindSkeleton({look->rig, &look->rig->skeleton});

    auto& motion = registry.emplace<WildlifeMotion>(entity);
    motion.look = look;
    motion.idle_time = static_cast<double>(phase * look->rig->idle.duration);
    motion.walk_time = static_cast<double>(phase * look->rig->walk.duration);
}

std::size_t DressNewbornWildlife(entt::registry& registry,
                                 const luminumbra::ai::CreatureSpeciesRegistry& species,
                                 const WildlifeLibrary& library) {
    if (library.empty())
        return 0;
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
        AttachWildlifeModel(registry, entity, *kind, library, phase);
        ++dressed;
    }
    return dressed;
}

void DressRegionalWildlife(entt::registry& registry,
                           const luminumbra::ai::CreatureSpeciesRegistry& species,
                           const WildlifeLibrary& library,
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
        const auto* decay = WildlifeState::Read<C::DecayComponent>(registry, entity);
        if ((decay && decay->fully_decomposed) ||
            registry.any_of<C::SkinnedMeshComponent, anim::AnimationPlayerComponent>(entity) ||
            !registry.all_of<C::CreatureComponent, C::TransformComponent>(entity))
            continue;
        const auto* kind = species.Find(registry.get<C::CreatureComponent>(entity).species_id);
        if (!kind)
            continue;
        const float phase = static_cast<float>(entt::to_entity(entity) % 16u) / 16.0f;
        AttachWildlifeModel(registry, entity, *kind, library, phase);
    }
}

void OfferWildlifeDust(const entt::registry& scene,
                       const Vec3& eye,
                       Rendering::EffectAnchorSet& anchors) {
    const auto view = scene.view<const WildlifeMotion, const C::CreatureRegionComponent>();
    for (const auto entity : view) {
        const auto& motion = view.get<const WildlifeMotion>(entity);
        const auto id = view.get<const C::CreatureRegionComponent>(entity).persistent_id;
        if (!id || !motion.walking || motion.airborne || !motion.look ||
            motion.look->feet.empty() || IsDistant(scene, entity) ||
            glm::distance(eye, motion.drawn_position) > Rendering::EffectAnchorSet::kReachM ||
            luminumbra::ai::DecompIsDead(scene, entity))
            continue;
        anchors.offer({.source = Rendering::EffectSource::Wildlife,
                       .parent = id,
                       .emitter = "ground_dust.json",
                       .position = motion.drawn_position,
                       .strength = std::clamp(glm::length(motion.velocity) * 0.25f, 0.0f, 1.0f)});
    }
}

std::vector<WildlifeFootfall>
HeardFootfalls(std::span<const WildlifeContact> contacts,
               const Vec3& listener,
               const std::function<std::string(const Vec3&)>& surface_event) {
    std::vector<WildlifeFootfall> heard;
    for (const auto& contact : contacts)
        if (glm::distance(contact.position, listener) <= kAudibleFootfallDistance)
            heard.push_back({contact.foot->sound == kSurfaceSound ? surface_event(contact.position)
                                                                  : contact.foot->sound,
                             contact.position});
    return heard;
}

std::size_t UpdateWildlifePresentation(entt::registry& registry,
                                       float dt,
                                       const Vec3& viewer,
                                       std::vector<WildlifeContact>* contacts) {
    std::vector<entt::entity> gone;
    std::vector<PoseCandidate> unposed;
    if (contacts)
        contacts->clear();
    auto view = registry.view<WildlifeMotion,
                              const C::TransformComponent,
                              C::SkinnedMeshComponent,
                              anim::AnimationPlayerComponent>();
    for (const auto entity : view) {
        auto& motion = view.get<WildlifeMotion>(entity);
        const auto& transform = view.get<const C::TransformComponent>(entity);
        auto& player = view.get<anim::AnimationPlayerComponent>(entity);
        const auto* life = registry.try_get<C::MortalComponent>(entity);
        const auto& profile = motion.look->growth;
        const bool grows =
            profile && life && life->lifespan_ticks != luminumbra::ai::kEndlessLifespan;
        motion.stage = grows ? profile->Stage(life->age_ticks, life->lifespan_ticks)
                             : luminumbra::ai::LifeStage::Adult;
        motion.build = grows ? profile->At(life->age_ticks, life->lifespan_ticks)
                             : luminumbra::ai::GrowthPose{};
        view.get<C::SkinnedMeshComponent>(entity).coatStrength =
            std::clamp(motion.look->coat.strength * (motion.build.coat * 0.001f), 0.0f, 1.0f);
        TrackMovement(motion, transform, dt);

        float sink = 0.0f;
        if (luminumbra::ai::DecompIsDead(registry, entity)) {
            const auto* decay = WildlifeState::Read<C::DecayComponent>(registry, entity);
            if (decay && decay->fully_decomposed) {
                gone.push_back(entity);
                continue;
            }
            motion.fallen = Approach(motion.fallen, 1.0f, dt / kFallSeconds);
            motion.airborne = false; // a carcass lies where it fell
            motion.bank = motion.pitch = motion.threat = 0.0f;
            if (decay && decay->decay_duration > 0) {
                // Sink into the ground over the second half of decomposition.
                const float progress = static_cast<float>(decay->decay_ticks) /
                                       static_cast<float>(decay->decay_duration);
                sink = std::clamp(progress * 2.0f - 1.0f, 0.0f, 1.0f);
            }
        } else {
            motion.fallen = 0.0f;
            const float walk = std::max(motion.look->rig->walk.duration, 1e-3f);
            const auto phase = [&] {
                return static_cast<float>(motion.walk_time) / walk;
            };
            const float from = phase();
            const auto* flight = WildlifeState::Read<C::CreatureFlightComponent>(registry, entity);
            TrackFlight(motion, flight, dt);
            StepFlight(motion.flight,
                       motion.look->rig->flight,
                       flight ? flight->mode : C::CreatureFlightMode::Grounded,
                       dt * (motion.build.gait * 0.001f));
            const Vec3 scale = transform.scale * GrowthScale(motion);
            UpdateGait(motion, scale.y, dt);
            TrackThreat(
                motion, WildlifeState::Read<C::CreatureThreatComponent>(registry, entity), dt);
            if (contacts && motion.walking && dt > 0.0f)
                AddContacts(entity, motion, scale, from, phase(), *contacts);
        }
        // The dead hold their last living pose, and so does everything while paused.
        const bool posed = !player.palette.empty();
        if (!posed || (motion.fallen <= 0.0f && dt > 0.0f)) {
            const Vec3 away = motion.drawn_position - viewer;
            unposed.push_back({glm::dot(away, away), motion.pose_age, entity});
            if (posed)
                ++motion.pose_age;
        }
        view.get<C::SkinnedMeshComponent>(entity).drawOffset = DrawOffset(motion, transform, sink);
    }
    const std::size_t posed = ChoosePoses(unposed);
    for (std::size_t i = 0; i < posed; ++i)
        SampleGait(view.get<WildlifeMotion>(unposed[i].entity),
                   view.get<anim::AnimationPlayerComponent>(unposed[i].entity));
    // A finished carcass of a founder stays in the simulation; stop drawing it.
    for (const auto entity : gone)
        registry.remove<WildlifeMotion, C::SkinnedMeshComponent, anim::AnimationPlayerComponent>(
            entity);
    return posed;
}

std::vector<Audio::AnimalHeard> AnimalsHeard(const entt::registry& registry,
                                             const luminumbra::ai::CreatureSpeciesRegistry& species,
                                             const WildlifeLibrary& library,
                                             const Vec3& listener) {
    using Action = luminumbra::ai::CreatureAction;
    using Doing = Audio::AnimalDoing;
    using Movement = Audio::AnimalMovement;
    // The hip of an animal without a model, at a transform scale of one. An estimate.
    constexpr float kUnmodelledHipM = 0.5f;
    std::vector<Audio::AnimalHeard> heard;
    const auto view = registry.view<const C::CreatureComponent, const C::TransformComponent>();
    for (const auto entity : view) {
        const auto& creature = view.get<const C::CreatureComponent>(entity);
        const auto& transform = view.get<const C::TransformComponent>(entity);
        const auto* mortal = WildlifeState::Read<C::MortalComponent>(registry, entity);
        if (creature.eaten || (mortal && mortal->dead != 0) ||
            glm::distance(transform.position, listener) > Audio::AnimalSounds::kCallRangeM)
            continue;
        const auto* motion = registry.try_get<WildlifeMotion>(entity);
        const auto* look = motion ? motion->look.get() : library.Find(creature.species_id);
        const auto* kind = species.Find(creature.species_id);
        const auto build = luminumbra::ai::GrowthOf(kind, mortal);
        Audio::AnimalHeard animal{
            .key = static_cast<std::uint64_t>(entt::to_integral(entity)) + 1,
            .species = kind ? std::string_view(kind->id) : std::string_view(),
            .position = transform.position,
            // The middle of the standing body is close to its hips.
            .hip_height_m = transform.scale.y * (build.size * 0.001f) *
                            (look ? look->centre_height * look->scale.y : kUnmodelledHipM),
            .voice = build.voice * 0.001f};
        // Wings only while it is in the air: a flyer on the ground walks and hops like the rest.
        const auto* flight = WildlifeState::Read<C::CreatureFlightComponent>(registry, entity);
        if (look && look->flies && (!flight || C::CreatureIsAirborne(flight)))
            animal.movement = Movement::Wings;
        else if (look && look->can_fly && C::CreatureIsAirborne(flight))
            animal.movement = Movement::Wings;
        else if (motion && look && !look->feet.empty())
            animal.movement = Movement::DrawnFeet;
        switch (static_cast<Action>(creature.last_action)) {
            case Action::Graze:
                animal.doing = Doing::Eating;
                break;
            case Action::Drink: {
                // The action begins far from the water. Only the drinking itself is heard.
                const auto* thirst = WildlifeState::Read<C::ThirstComponent>(registry, entity);
                if (thirst && thirst->drinking != 0)
                    animal.doing = Doing::Drinking;
                break;
            }
            case Action::Sleep:
                animal.doing = Doing::Sleeping;
                break;
            case Action::Flee:
                animal.doing = Doing::Fleeing;
                break;
            case Action::Hunt:
                animal.doing = Doing::Hunting;
                break;
            default:
                break;
        }
        // Whatever it was doing before.
        const auto* threat = WildlifeState::Read<C::CreatureThreatComponent>(registry, entity);
        if (threat && threat->stage != C::CreatureThreatStage::Leave) {
            animal.doing = Doing::Threatening;
            if (threat->stage == C::CreatureThreatStage::Warn)
                animal.warning_tick = threat->since;
        }
        heard.push_back(animal);
    }
    return heard;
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
                      const entt::registry& registry,
                      const AntGround& ground,
                      std::unordered_map<std::uint32_t, float>& cell_heights,
                      double time,
                      const Vec3& eye) {
    auto* world = session.GetWorldSystem();
    if (!pass || !world)
        return;
    const int last_cell = ground.cells - 1;
    const auto cell_height = [&](int x, int z) {
        x = std::clamp(x, 0, last_cell);
        z = std::clamp(z, 0, last_cell);
        const std::uint32_t key =
            (static_cast<std::uint32_t>(x) << 16) | static_cast<std::uint32_t>(z);
        auto found = cell_heights.find(key);
        if (found == cell_heights.end()) {
            const Vec2 at = ground.World(x, z);
            found = cell_heights.emplace(key, world->GetTerrainHeightAt(at.x, at.y)).first;
        }
        return found->second;
    };
    // One lookup per cell, then interpolation, so a walking ant follows the slope.
    const auto height = [&](Vec2 at) {
        const float size = ground.cell_size;
        const float gx = (at.x - ground.origin_x) / size;
        const float gz = (at.y - ground.origin_z) / size;
        const int x = static_cast<int>(std::floor(gx));
        const int z = static_cast<int>(std::floor(gz));
        const float fx = gx - static_cast<float>(x);
        const float fz = gz - static_cast<float>(z);
        return glm::mix(glm::mix(cell_height(x, z), cell_height(x + 1, z), fx),
                        glm::mix(cell_height(x, z + 1), cell_height(x + 1, z + 1), fx),
                        fz);
    };
    const AntMesh mesh =
        BuildAntMesh(registry, time, eye, [&](int x, int z) { return ground.World(x, z); }, height);
    pass->set_enabled(!mesh.indices.empty());
    if (pass->enabled())
        pass->set_plants(mesh.vertices, mesh.indices, pass->signature() + 1);
}

} // namespace Luminumbra::Client
