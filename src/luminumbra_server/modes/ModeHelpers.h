#pragma once

#include "ModeIncludes.h"
#include "RuntimeTcpHost.h"

#include <cstdint>
#include <optional>
#include <string>

Luminumbra::Server::ServerWorldRunnerConfig RunnerConfigFrom(const ServerCliOptions& options);
std::string ScheduledWorkloadRefusal(const ServerCliOptions& options);
std::string ScheduledWorkloadRefusal(const ServerCliOptions& options,
                                     const Luminumbra::Replay::ReplayHeader& header);
// Empty if --packages has the packages of the recording. Otherwise names the one that differs.
std::string ReplayPackageRefusal(const ServerCliOptions& options,
                                 const Luminumbra::Replay::ReplayHeader& header);
// The same check for a booted session, with the content of the game's own modules.
std::string RecordedContentRefusal(const Luminumbra::world::GameSession& session,
                                   const Luminumbra::Replay::ReplayHeader& header);
// Refuses invalid or unmatched identities before playback can create a world.
std::optional<Luminumbra::Server::ServerWorldRunnerConfig>
ReplayRunnerConfigFrom(const ServerCliOptions& options,
                       const Luminumbra::Replay::ReplayHeader& header,
                       Luminumbra::Replay::ConfigurationRefusal* refusal = nullptr);
std::uint32_t ExpectedNetworkClients(const ServerCliOptions& options);
std::uint32_t LocalNetworkPlayerId(const ServerCliOptions& options);
bool ResolveNetworkClientPort(std::uint16_t base_port,
                              std::uint32_t client_id,
                              std::uint16_t& out_port);
// The body offer of a joiner with these options. Empty when it cannot make one.
std::optional<Luminumbra::Net::BodyWireIdentity>
RuntimeBodyIdentityFrom(const ServerCliOptions& options,
                        std::optional<Luminumbra::Containers::ItemTraitsTable>& traits);
