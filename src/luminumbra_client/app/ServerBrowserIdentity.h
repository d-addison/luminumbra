#pragma once

#include "net/LockstepSession.h"
#include "net/ServerDiscovery.h"

#include <string>
#include <utility>

namespace Luminumbra::Client {

// Names no world: a server hosts its own, and the player loads that one to join.
// Hosts create a new world with the default calendar, so pass that configuration's identity.
inline Net::DiscoveryIdentity ClientDiscoveryIdentity(std::string system_config_identity) {
    Net::HelloMsg hello;
    hello.preset = "none";
    hello.system_config_identity = std::move(system_config_identity);
    hello.preset_content_hash = "none";
    return Net::PublicIdentity(hello);
}

} // namespace Luminumbra::Client
