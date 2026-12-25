// Which mode a set of server options runs. The mode functions here only record their
// name, so every option combination can run in one process.

#include "luminumbra_server/ServerModes.h"
#include "luminumbra_server/modes/Modes.h"
#include "luminumbra_server/modes/ServerDiscovery.h"

#include <cstddef>
#include <gtest/gtest.h>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

namespace {

std::string& RanLog() {
    static std::string ran;
    return ran;
}

bool& LanServerFound() {
    static constinit thread_local bool found = true;
    return found;
}

int Ran(const char* name) {
    RanLog() += name;
    return 40;
}

} // namespace

#define LUM_STUB_MODE(name)                                                                        \
    int name(const ServerCliOptions&) {                                                            \
        return Ran(#name);                                                                         \
    }
LUM_STUB_MODE(RunPopulatedContinuation)
LUM_STUB_MODE(RunMovingResidency)
LUM_STUB_MODE(RunSmoke)
LUM_STUB_MODE(RunWindBench)
LUM_STUB_MODE(RunAetherBench)
LUM_STUB_MODE(RunWeatherBench)
LUM_STUB_MODE(RunHeavy)
LUM_STUB_MODE(RunRecord)
LUM_STUB_MODE(RunReplay)
LUM_STUB_MODE(RunMutateReplayFixture)
LUM_STUB_MODE(RunLockstepLoopback)
LUM_STUB_MODE(RunServer)
LUM_STUB_MODE(RunReplicate)
LUM_STUB_MODE(RunSessionHost)
LUM_STUB_MODE(RunSessionJoin)
LUM_STUB_MODE(RunNetSoak)
LUM_STUB_MODE(RunNetSoakClient)
LUM_STUB_MODE(RunNetHost)
LUM_STUB_MODE(RunNetJoin)
#ifdef LUMINUMBRA_ENABLE_STEAM
LUM_STUB_MODE(RunSteamHost)
LUM_STUB_MODE(RunSteamJoin)
#endif
#ifdef LUMINUMBRA_ENABLE_GNS
LUM_STUB_MODE(RunGnsHost)
LUM_STUB_MODE(RunGnsJoin)
#endif
#undef LUM_STUB_MODE

bool FindLanServer(ServerCliOptions&) {
    RanLog() += "FindLanServer ";
    return LanServerFound();
}

namespace {

// The if-chain main_server.cpp had before the mode tables, kept as the reference.
int RunOldChain(ServerCliOptions& options) {
    if (!options.residency_route.empty())
        return RunMovingResidency(options);
    if (options.populated_continuation) {
        if (!options.SupportsRegionalCadenceWorkload() || options.regional_cadence_workload ||
            options.sim_budget || options.smoke)
            return 2;
        return RunPopulatedContinuation(options);
    }
    if (!options.mutate_replay_fixture.empty())
        return RunMutateReplayFixture(options);
    if (options.lockstep_loopback)
        return RunLockstepLoopback(options);
    if (!options.replay_path.empty())
        return RunReplay(options);
    if (!options.record_path.empty())
        return RunRecord(options);
    if (options.heavy)
        return RunHeavy(options);
    if (options.weather_bench)
        return RunWeatherBench(options);
    if (options.aether_bench)
        return RunAetherBench(options);
    if (options.wind_bench)
        return RunWindBench(options);
    if (options.net_soak)
        return RunNetSoak(options);
    if (options.net_soak_client)
        return RunNetSoakClient(options);
    if (options.session) {
        if (options.discovery.find_lan_server && !FindLanServer(options))
            return 1;
        return options.net_host ? RunSessionHost(options) : RunSessionJoin(options);
    }
    if (options.net_host) {
        if (options.udp) {
#ifdef LUMINUMBRA_ENABLE_GNS
            return RunGnsHost(options);
#else
            return 2;
#endif
        }
        if (options.steam) {
#ifdef LUMINUMBRA_ENABLE_STEAM
            return RunSteamHost(options);
#else
            return 2;
#endif
        }
        return RunNetHost(options);
    }
    if (options.net_join) {
        if (options.udp) {
#ifdef LUMINUMBRA_ENABLE_GNS
            return RunGnsJoin(options);
#else
            return 2;
#endif
        }
        if (options.steam) {
#ifdef LUMINUMBRA_ENABLE_STEAM
            return RunSteamJoin(options);
#else
            return 2;
#endif
        }
        if (options.discovery.find_lan_server && !FindLanServer(options))
            return 1;
        return RunNetJoin(options);
    }
    if (options.replicate)
        return RunReplicate(options);
    return options.smoke ? RunSmoke(options) : RunServer(options);
}

using Setter = void (*)(ServerCliOptions&);
constexpr Setter kSetters[] = {
    [](ServerCliOptions& o) { o.residency_route = "route"; },
    [](ServerCliOptions& o) { o.populated_continuation = true; },
    [](ServerCliOptions& o) { o.mutate_replay_fixture = "fixture"; },
    [](ServerCliOptions& o) { o.lockstep_loopback = true; },
    [](ServerCliOptions& o) { o.replay_path = "replay"; },
    [](ServerCliOptions& o) { o.record_path = "record"; },
    [](ServerCliOptions& o) { o.heavy = true; },
    [](ServerCliOptions& o) { o.weather_bench = true; },
    [](ServerCliOptions& o) { o.aether_bench = true; },
    [](ServerCliOptions& o) { o.wind_bench = true; },
    [](ServerCliOptions& o) { o.net_soak = true; },
    [](ServerCliOptions& o) { o.net_soak_client = true; },
    [](ServerCliOptions& o) { o.session = true; },
    [](ServerCliOptions& o) { o.net_host = true; },
    [](ServerCliOptions& o) { o.net_join = true; },
    [](ServerCliOptions& o) { o.udp = true; },
    [](ServerCliOptions& o) { o.steam = true; },
    [](ServerCliOptions& o) { o.discovery.find_lan_server = true; },
    [](ServerCliOptions& o) { o.replicate = true; },
    [](ServerCliOptions& o) { o.smoke = true; },
    [](ServerCliOptions& o) { o.sim_budget = true; },
};

TEST(ServerModes, EveryPairAndTripleOfOptionsRunsTheSameModeAsTheOldChain) {
    constexpr std::size_t count = std::size(kSetters);
    std::size_t compared = 0;
    for (std::size_t a = 0; a < count; ++a) {
        for (std::size_t b = a; b < count; ++b) {
            for (std::size_t c = b; c < count; ++c) {
                for (const bool found : {true, false}) {
                    ServerCliOptions options;
                    kSetters[a](options);
                    kSetters[b](options);
                    kSetters[c](options);
                    LanServerFound() = found;
                    RanLog().clear();
                    const int old_code = RunOldChain(options);
                    const std::string old_ran = std::exchange(RanLog(), {});
                    const int code = RunServerMode(options, GameServerModes());
                    ASSERT_EQ(RanLog(), old_ran) << a << ' ' << b << ' ' << c;
                    ASSERT_EQ(code, old_code) << a << ' ' << b << ' ' << c;
                    ++compared;
                }
            }
        }
    }
    EXPECT_EQ(compared, 2u * 1771u);
}

TEST(ServerModes, NoOptionsRunTheGamesDefaultMode) {
    ServerCliOptions options;
    RanLog().clear();
    EXPECT_EQ(RunServerMode(options, GameServerModes()), 40);
    EXPECT_EQ(RanLog(), "RunServer");
}

TEST(ServerModes, TheEngineAloneRunsItsBenchesAndRefusesTheRest) {
    ServerCliOptions options;
    RanLog().clear();
    EXPECT_EQ(RunServerMode(options, {}), 2);
    options.smoke = true;
    EXPECT_EQ(RunServerMode(options, {}), 2);
    EXPECT_EQ(RanLog(), "");
    options.wind_bench = true;
    EXPECT_EQ(RunServerMode(options, {}), 40);
    EXPECT_EQ(RanLog(), "RunWindBench");
}

TEST(ServerModes, AnInvalidTableRunsNothing) {
    ServerCliOptions options;
    options.wind_bench = true;
    const auto always = [](const ServerCliOptions&) {
        return true;
    };
    const auto run = [](ServerCliOptions&) {
        return Ran("custom");
    };
    RanLog().clear();
    // The same order as an engine mode, then the same order twice, then a missing function.
    const std::vector<ServerMode> clash{{"clash", EngineServerModes().front().order, always, run}};
    EXPECT_EQ(RunServerMode(options, clash), 2);
    const std::vector<ServerMode> twice{{"one", 1, always, run}, {"two", 1, always, run}};
    EXPECT_EQ(RunServerMode(options, twice), 2);
    const std::vector<ServerMode> empty{{"empty", 1, always, nullptr}};
    EXPECT_EQ(RunServerMode(options, empty), 2);
    EXPECT_EQ(RanLog(), "");
    const std::vector<ServerMode> valid{{"valid", 1, always, run}};
    EXPECT_EQ(RunServerMode(options, valid), 40);
    EXPECT_EQ(RanLog(), "custom");
}

} // namespace
