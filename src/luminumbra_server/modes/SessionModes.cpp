#include "../ServerModes.h"
#include "Modes.h"
#include "ServerDiscovery.h"
#include "luminumbra_common/core/Log.h"

namespace {

int RunContinuation(const ServerCliOptions& options) {
    if (!options.SupportsRegionalCadenceWorkload() || options.regional_cadence_workload ||
        options.sim_budget || options.smoke)
        return 2;
    return RunPopulatedContinuation(options);
}

int RunSession(ServerCliOptions& options) {
    if (options.discovery.find_lan_server && !FindLanServer(options))
        return 1;
    return options.net_host ? RunSessionHost(options) : RunSessionJoin(options);
}

int RunHost(const ServerCliOptions& options) {
    if (options.udp) {
#ifdef LUMINUMBRA_ENABLE_GNS
        return RunGnsHost(options);
#else
        LUMINUMBRA_CORE_ERROR("--udp requires a build configured with -DLUMINUMBRA_ENABLE_GNS=ON");
        return 2;
#endif
    }
    if (options.steam) {
#ifdef LUMINUMBRA_ENABLE_STEAM
        return RunSteamHost(options);
#else
        LUMINUMBRA_CORE_ERROR(
            "--steam requires a build configured with -DLUMINUMBRA_ENABLE_STEAM=ON");
        return 2;
#endif
    }
    return RunNetHost(options);
}

int RunJoin(ServerCliOptions& options) {
    if (options.udp) {
#ifdef LUMINUMBRA_ENABLE_GNS
        return RunGnsJoin(options);
#else
        LUMINUMBRA_CORE_ERROR("--udp requires a build configured with -DLUMINUMBRA_ENABLE_GNS=ON");
        return 2;
#endif
    }
    if (options.steam) {
#ifdef LUMINUMBRA_ENABLE_STEAM
        return RunSteamJoin(options);
#else
        LUMINUMBRA_CORE_ERROR(
            "--steam requires a build configured with -DLUMINUMBRA_ENABLE_STEAM=ON");
        return 2;
#endif
    }
    if (options.discovery.find_lan_server && !FindLanServer(options))
        return 1;
    return RunNetJoin(options);
}

// The modes that run a game session. The engine's benches use orders 800 to 1000.
constexpr ServerMode kGameModes[] = {
    {"moving-residency",
     100,
     [](const ServerCliOptions& options) { return !options.residency_route.empty(); },
     [](ServerCliOptions& options) {
         return RunMovingResidency(options);
     }},
    {"populated-continuation",
     200,
     [](const ServerCliOptions& options) { return options.populated_continuation; },
     [](ServerCliOptions& options) {
         return RunContinuation(options);
     }},
    {"mutate-replay-fixture",
     300,
     [](const ServerCliOptions& options) { return !options.mutate_replay_fixture.empty(); },
     [](ServerCliOptions& options) {
         return RunMutateReplayFixture(options);
     }},
    {"lockstep-loopback",
     400,
     [](const ServerCliOptions& options) { return options.lockstep_loopback; },
     [](ServerCliOptions& options) {
         return RunLockstepLoopback(options);
     }},
    {"replay",
     500,
     [](const ServerCliOptions& options) { return !options.replay_path.empty(); },
     [](ServerCliOptions& options) {
         return RunReplay(options);
     }},
    {"record",
     600,
     [](const ServerCliOptions& options) { return !options.record_path.empty(); },
     [](ServerCliOptions& options) {
         return RunRecord(options);
     }},
    {"heavy",
     700,
     [](const ServerCliOptions& options) { return options.heavy; },
     [](ServerCliOptions& options) {
         return RunHeavy(options);
     }},
    {"net-soak",
     1100,
     [](const ServerCliOptions& options) { return options.net_soak; },
     [](ServerCliOptions& options) {
         return RunNetSoak(options);
     }},
    {"net-soak-client",
     1200,
     [](const ServerCliOptions& options) { return options.net_soak_client; },
     [](ServerCliOptions& options) {
         return RunNetSoakClient(options);
     }},
    {"session",
     1300,
     [](const ServerCliOptions& options) { return options.session; },
     [](ServerCliOptions& options) {
         return RunSession(options);
     }},
    {"net-host",
     1400,
     [](const ServerCliOptions& options) { return options.net_host; },
     [](ServerCliOptions& options) {
         return RunHost(options);
     }},
    {"net-join",
     1500,
     [](const ServerCliOptions& options) { return options.net_join; },
     [](ServerCliOptions& options) {
         return RunJoin(options);
     }},
    {"replicate",
     1600,
     [](const ServerCliOptions& options) { return options.replicate; },
     [](ServerCliOptions& options) {
         return RunReplicate(options);
     }},
    {"smoke",
     1700,
     [](const ServerCliOptions& options) { return options.smoke; },
     [](ServerCliOptions& options) {
         return RunSmoke(options);
     }},
    {"server",
     1800,
     [](const ServerCliOptions&) { return true; },
     [](ServerCliOptions& options) {
         return RunServer(options);
     }},
};

} // namespace

std::span<const ServerMode> GameServerModes() {
    return kGameModes;
}
