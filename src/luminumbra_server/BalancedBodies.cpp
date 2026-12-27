#include "BalancedBodies.h"

#include "ServerWorldRunner.h"
#include "luminumbra_common/animation/RigCompanion.h"
#include "luminumbra_common/body/BipedGaits.h"
#include "luminumbra_common/core/Log.h"
#include "luminumbra_common/game/BipedRoster.h"

#include <string>
#include <utility>

namespace Luminumbra::Server {
namespace {
namespace body = luminumbra::body;

std::optional<ServerBodyPlan> BalancedPlan() {
    std::string error;
    auto policy = luminumbra::game::CompileBalancedBiped(error);
    if (!policy) {
        LUMINUMBRA_CORE_ERROR("The Balanced body policy was refused: {}", error);
        return std::nullopt;
    }
    ServerBodyPlan plan;
    plan.spawn.profile = policy->profile;
    plan.spawn.standing = policy->stances.sets[0];
    plan.spawn.motion = policy->motion;
    plan.spawn.policy_epoch = 1;
    plan.spawn.join_epoch = 1;
    plan.spawn.item_digest = body::Sha256Hex("none");
    plan.spawn.module_digest = body::Sha256Hex(body::kBipedMovementPolicy);
    plan.biped = std::move(policy);
    return plan;
}
} // namespace

bool UseBalancedBodies(ServerWorldRunnerConfig& config) {
    if (config.avatar_count <= 0)
        return false;
    auto plan = BalancedPlan();
    if (!plan)
        return false;
    for (std::uint32_t id = 0; id < static_cast<std::uint32_t>(config.avatar_count); ++id)
        plan->owners.push_back({id, id, {body::BodyKind::Avatar, std::uint64_t{id} + 1, 1}});
    config.body_plan = std::move(*plan);
    return true;
}

bool UseDurableBodies(ServerWorldRunnerConfig& config) {
    if (config.avatar_count == 0)
        return true;
    if (!UseBalancedBodies(config) || !config.body_plan)
        return false;
    config.body_plan->durable_world = true;
    return true;
}

bool UseSessionBodies(ServerWorldRunnerConfig& config) {
    auto plan = BalancedPlan();
    if (!plan || config.avatar_count < 0)
        return false;
    for (std::uint32_t id = 0; id < static_cast<std::uint32_t>(config.avatar_count); ++id)
        plan->owners.push_back({id, id, World::SessionBodyKey(std::uint64_t{id} + 1)});
    plan->durable_world = true;
    config.body_plan = std::move(*plan);
    return true;
}

Net::BodyWireIdentity BodyIdentityFor(const ServerBodyPlan& plan, std::uint32_t rules_revision) {
    const auto& spawn = plan.spawn;
    const auto& profile = *spawn.profile;
    // A composed biped reads the live world at each spawn instead of a fixture.
    auto module_plan = spawn;
    module_plan.live_scene = plan.biped && spawn.geometry.empty();
    Net::BodyWireIdentity wire;
    wire.rules_revision = rules_revision;
    wire.body_digest = profile.authority_sha256;
    wire.rig_digest = profile.rig_authority;
    wire.item_digest = spawn.item_digest;
    wire.module_digest = body::ContinuationModuleDigest(module_plan);
    wire.plugin_features = profile.caps.plugin_features;
    wire.state_bytes = profile.caps.state_bytes;
    wire.id_length = profile.caps.id_length;
    wire.events = profile.caps.events;
    wire.core_handling_mask = profile.verbs.core_handling_mask;
    wire.modules = profile.verbs.modules;
    wire.policy_epoch = spawn.policy_epoch;
    wire.max_command_lead_ticks = Net::kMaxBodyCommandLeadTicks;
    return wire;
}

std::optional<Net::BodyWireIdentity> BalancedBodyIdentity(std::uint32_t rules_revision) {
    const auto plan = BalancedPlan();
    if (!plan)
        return std::nullopt;
    auto wire = BodyIdentityFor(*plan, rules_revision);
    if (Net::EncodeBodyHello(wire).empty())
        return std::nullopt;
    return wire;
}

} // namespace Luminumbra::Server
