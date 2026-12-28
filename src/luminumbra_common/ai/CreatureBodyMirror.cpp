#include "ai/CreatureBodyMirror.h"

#include "ai/CreatureBrain.h"
#include "ai/CreatureTierTransfer.h"
#include "components/CoreComponents.h"
#include "components/CreatureComponents.h"
#include "props/PropCodec.h"

#include <entt/entity/registry.hpp>

#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>

namespace luminumbra::ai {
namespace {
namespace C = Luminumbra::Components;

// The capsule of PhysicsSystem::create_creature_avatar, from the feet up.
constexpr std::int64_t kAvatarRadiusMm = 400;
constexpr std::int64_t kAvatarLowMm = 400;
constexpr std::int64_t kAvatarHighMm = 2200;

const std::string& AvatarProfile() {
    static const std::string digest =
        Luminumbra::Props::Digest("luminumbra.creature_avatar.v1:capsule:400:400:2200");
    return digest;
}

CreatureBodySeed AvatarSeed(std::uint64_t tick) {
    CreatureBodySeed seed;
    seed.profile_digest = AvatarProfile();
    seed.shapes.count = 1;
    seed.shapes.shapes[0].a = {0, kAvatarLowMm, 0};
    seed.shapes.shapes[0].b = {0, kAvatarHighMm, 0};
    seed.shapes.shapes[0].radius = kAvatarRadiusMm;
    seed.tick = tick;
    return seed;
}

// The avatar reports that it stands, not on what. The common body step has to find the
// face below before it takes over a creature with this support.
body::SupportFrame UnknownGround() {
    body::SupportFrame support;
    support.kind = body::SupportKind::Terrain;
    support.support_id = 1;
    support.normal = {0, 32767, 0};
    return support;
}

std::int32_t Speed(float metres) {
    return static_cast<std::int32_t>(std::lround(static_cast<double>(metres) * 1000));
}

std::uint16_t Share(float value) {
    return static_cast<std::uint16_t>(std::lround(value * 10000));
}
} // namespace

void MirrorCreatureBody(entt::registry& registry,
                        entt::entity entity,
                        bool region_runs,
                        const GrowthPose& pose) {
    const auto* controller = registry.try_get<C::CreatureControllerComponent>(entity);
    if (!controller || !controller->physics_controlled) {
        registry.remove<CreatureBodyComponent>(entity);
        return;
    }
    const auto& owner = registry.get<C::CreatureRegionComponent>(entity);
    if (!registry.all_of<CreatureBodyComponent>(entity)) {
        auto seed = AvatarSeed(owner.region_stamp);
        seed.support = UnknownGround();
        std::string error;
        if (!AdoptCreatureBody(registry, entity, seed, error))
            throw std::invalid_argument(error);
    }
    auto& body = registry.get<CreatureBodyComponent>(entity);
    if (pose.eye_mm) {
        auto& shape = body.shapes.shapes.front();
        const auto top = pose.height_mm - pose.radius_mm;
        if (shape.radius != pose.radius_mm || shape.b.y != top) {
            shape.a = {0, pose.radius_mm, 0};
            shape.b = {0, top, 0};
            shape.radius = pose.radius_mm;
            const auto radius = std::to_string(pose.radius_mm);
            body.profile_digest =
                Luminumbra::Props::Digest("luminumbra.creature_avatar.v1:capsule:" + radius + ":" +
                                          radius + ":" + std::to_string(top));
        }
    }
    const auto& coarse = registry.get<C::CreatureCoarseComponent>(entity);
    const auto& position = registry.get<C::TransformComponent>(entity).position;
    const auto& motion = registry.get<C::CreatureLocomotionStateComponent>(entity);
    const auto& creature = registry.get<C::CreatureComponent>(entity);
    const bool distant = coarse.tier == C::CreatureTier::Coarse;
    body.tier = !region_runs ? CreatureBodyTier::Suspended
                : distant    ? CreatureBodyTier::Coarse
                             : CreatureBodyTier::Full;
    auto& state = body.state;
    // The stamp is the last tick this creature was simulated, in any tier.
    state.tick = owner.region_stamp;
    state.position_mm = distant ? std::array{coarse.x_mm, coarse.y_mm, coarse.z_mm}
                                : std::array{CreatureMillimetres(position.x),
                                             CreatureMillimetres(position.y),
                                             CreatureMillimetres(position.z)};
    state.velocity_mm_s = {
        Speed(motion.velocity_x), Speed(motion.velocity_y), Speed(motion.velocity_z)};
    if (!motion.grounded)
        state.support = {};
    else if (state.support.kind == body::SupportKind::None)
        state.support = UnknownGround();
    state.stamina = Share(creature.stamina);
    state.energy = Share(creature.energy);
}

std::vector<entt::entity> PlanCreatureOwners(const entt::registry& registry,
                                             std::span<const CreatureOwnerCandidate> candidates,
                                             std::size_t free_owners) {
    std::vector<entt::entity> chosen;
    std::vector<CreatureTierCandidate> waiting;
    std::map<std::uint64_t, entt::entity> by_id;
    for (const auto& candidate : candidates) {
        const auto* body = registry.try_get<CreatureBodyComponent>(candidate.entity);
        if (!body) {
            chosen.push_back(candidate.entity);
            continue;
        }
        const auto action = static_cast<CreatureAction>(
            registry.get<C::CreatureComponent>(candidate.entity).last_action);
        waiting.push_back(
            {.body = body,
             .region_active = true,
             .interaction = action == CreatureAction::Flee || action == CreatureAction::Hunt,
             .distance_mm = static_cast<std::int64_t>(std::floor(candidate.distance_m * 1000))});
        by_id.emplace(body->state.key.id, candidate.entity);
    }
    // The species' own distances already decided who may be full, so the plan only ranks.
    CreatureTierRules rules;
    rules.enter_mm = rules.leave_mm = std::numeric_limits<std::int64_t>::max();
    rules.owner_budget = free_owners;
    for (const auto& decision : PlanCreatureTiers(waiting, rules))
        if (decision.tier == CreatureBodyTier::Full)
            chosen.push_back(by_id.at(decision.key.id));
    return chosen;
}

} // namespace luminumbra::ai
