#pragma once

#include "../ServerCliOptions.h"

#include <span>

struct ServerMode;

namespace Luminumbra::world {
struct OwnerContinuationOptions;
}

// The session modes this game passes to RunServerMode.
[[nodiscard]] std::span<const ServerMode> GameServerModes();

int RunPopulatedContinuation(const ServerCliOptions& options);
int RunMovingResidency(const ServerCliOptions& options);
int RunSmoke(const ServerCliOptions& options);
int RunWindBench(const ServerCliOptions& options);
int RunAetherBench(const ServerCliOptions& options);
int RunWeatherBench(const ServerCliOptions& options);
int RunHeavy(const ServerCliOptions& options);
int RunHeavy(const ServerCliOptions& options,
             const Luminumbra::world::OwnerContinuationOptions& profile);
int RunRecord(const ServerCliOptions& options);
int RunReplay(const ServerCliOptions& options);
int RunMutateReplayFixture(const ServerCliOptions& options);
int RunLockstepLoopback(const ServerCliOptions& options);
int RunServer(const ServerCliOptions& options);
int RunReplicate(const ServerCliOptions& options);
int RunNetHostServerMode(const ServerCliOptions& options);
int RunNetSoak(const ServerCliOptions& options);
int RunNetSoakClient(const ServerCliOptions& options);
int RunNetHost(const ServerCliOptions& options);
int RunNetJoin(const ServerCliOptions& options);
// A world that players join and leave while it runs. Every process simulates it.
int RunSessionHost(const ServerCliOptions& options);
int RunSessionJoin(const ServerCliOptions& options);

#ifdef LUMINUMBRA_ENABLE_STEAM
int RunSteamHost(const ServerCliOptions& options);
int RunSteamJoin(const ServerCliOptions& options);
#endif // LUMINUMBRA_ENABLE_STEAM

#ifdef LUMINUMBRA_ENABLE_GNS
int RunGnsHost(const ServerCliOptions& options);
int RunGnsJoin(const ServerCliOptions& options);
#endif // LUMINUMBRA_ENABLE_GNS
