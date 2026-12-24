#pragma once

#include "net/LockstepSession.h"
#include "net/ServerDiscovery.h"
#include "world/GameSession.h"

namespace Luminumbra::Client {

// Names no world: a server hosts its own, and the player loads that one to join.
inline Net::DiscoveryIdentity ClientDiscoveryIdentity(const world::GameSession& session) {
    Net::HelloMsg hello;
    hello.preset = "none";
    // Hosts create a new world with the default calendar.
    hello.system_config_identity = session.SystemConfigIdentity(world::WorldCalendar{});
    hello.preset_content_hash = "none";
    return Net::PublicIdentity(hello);
}

} // namespace Luminumbra::Client
