#pragma once

#include "luminumbra_common/net/ReplicationProtocol.h"

#include <cstdint>
#include <optional>

namespace Luminumbra::Server {

struct ServerBodyPlan;
struct ServerWorldRunnerConfig;

// Gives every avatar of a transient network host the shipped Balanced body.
// Client K controls avatar K. Call it once the avatar count is final. False
// leaves the config unchanged.
[[nodiscard]] bool UseBalancedBodies(ServerWorldRunnerConfig& config);

// What a host with this plan offers during body admission.
[[nodiscard]] Net::BodyWireIdentity BodyIdentityFor(const ServerBodyPlan& plan,
                                                    std::uint32_t rules_revision);

// The offer of a joiner for a Balanced host. Empty when the policy is refused.
[[nodiscard]] std::optional<Net::BodyWireIdentity>
BalancedBodyIdentity(std::uint32_t rules_revision);

} // namespace Luminumbra::Server
