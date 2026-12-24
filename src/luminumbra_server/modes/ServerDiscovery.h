#pragma once

#include "RuntimeTcpHost.h"
#include "luminumbra_common/net/DiscoveryHost.h"

// Opens discovery for a listening host. With no discovery flag this does nothing.
[[nodiscard]] bool StartServerDiscovery(const ServerCliOptions& options,
                                        const std::string& world_name,
                                        std::uint16_t listen_port,
                                        Luminumbra::Net::DiscoveryHost& discovery);

// Runs on the tick thread and never waits.
void PollServerDiscovery(Luminumbra::Net::DiscoveryHost& discovery,
                         const Luminumbra::Net::ServerPopulation& population,
                         const Luminumbra::Net::HelloMsg& hello);

// Points a join at the first compatible server with room on the local network.
[[nodiscard]] bool FindLanServer(ServerCliOptions& options);
