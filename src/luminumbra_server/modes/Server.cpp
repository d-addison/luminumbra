#include "../BalancedBodies.h"
#include "ModeHelpers.h"
#include "Modes.h"
#include "luminumbra_common/systems/WeatherEventSystem.h"

namespace fs = std::filesystem;

int RunServer(const ServerCliOptions& options) {
    Luminumbra::Server::ServerWorldRunnerConfig runner_config = RunnerConfigFrom(options);
    runner_config.autosave_default_when_unset = !options.autosave_ticks_explicit;
    if (!Luminumbra::Server::UseDurableBodies(runner_config))
        return 1;
    Luminumbra::Server::ServerWorldRunner runner(runner_config);
    if (!runner.Boot()) {
        return 1;
    }

    auto report = runner.RunFixedTicks(options.ticks);
    runner.DrainAutosave(report);
    LUMINUMBRA_CORE_INFO("Headless server run complete: {} ticks ({:.2f}s simulated) in {:.2f}s "
                         "wall, {} autosave passes",
                         report.ticks_executed,
                         report.simulated_seconds,
                         report.wall_seconds,
                         report.autosave_passes);

    // Report the world event separately from local precipitation. Reading
    // the settled clock leaves the authoritative event cursor untouched.
    if (!report.region_fault && runner.Session()->WeatherEventsEnabled()) {
        const auto weather = runner.Session()->CurrentWeatherEvent();
        LUMINUMBRA_CORE_INFO("World weather window {}: {} (intensity {:.3f})",
                             weather.window_index,
                             luminumbra::sim::WeatherEventName(weather.event),
                             weather.intensity);
    }

    const Luminumbra::Server::ServerShutdownResult shutdown = runner.Shutdown();
    if (report.region_fault || shutdown.fault_message) {
        LUMINUMBRA_CORE_ERROR("Headless server stopped by a region scheduler fault: {}",
                              report.region_fault ? report.region_fault_message
                                                  : shutdown.fault_message.value());
        return 3;
    }
    if (shutdown.save_failed) {
        LUMINUMBRA_CORE_ERROR("Headless server could not save the world at shutdown");
        return 1;
    }
    return report.ticks_executed == options.ticks ? 0 : 1;
}
