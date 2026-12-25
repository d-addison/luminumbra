#include "../ServerModes.h"
#include "Modes.h"
#include "luminumbra_common/core/Log.h"

#include <algorithm>
#include <iterator>
#include <span>
#include <vector>

namespace {

constexpr ServerMode kEngineModes[] = {
    {"weather-bench",
     800,
     [](const ServerCliOptions& options) { return options.weather_bench; },
     [](ServerCliOptions& options) {
         return RunWeatherBench(options);
     }},
    {"aether-bench",
     900,
     [](const ServerCliOptions& options) { return options.aether_bench; },
     [](ServerCliOptions& options) {
         return RunAetherBench(options);
     }},
    {"wind-bench",
     1000,
     [](const ServerCliOptions& options) { return options.wind_bench; },
     [](ServerCliOptions& options) {
         return RunWindBench(options);
     }},
};

} // namespace

std::span<const ServerMode> EngineServerModes() {
    return kEngineModes;
}

int RunServerMode(ServerCliOptions& options, std::span<const ServerMode> game_modes) {
    std::vector<ServerMode> modes(std::begin(kEngineModes), std::end(kEngineModes));
    modes.insert(modes.end(), game_modes.begin(), game_modes.end());
    for (const ServerMode& mode : modes) {
        if (!mode.name || !mode.selected || !mode.run) {
            LUMINUMBRA_CORE_ERROR("Server mode '{}' is incomplete",
                                  mode.name ? mode.name : "(unnamed)");
            return 2;
        }
    }
    std::sort(modes.begin(), modes.end(), [](const ServerMode& a, const ServerMode& b) {
        return a.order < b.order;
    });
    const auto tie = std::adjacent_find(
        modes.begin(), modes.end(), [](const ServerMode& a, const ServerMode& b) {
            return a.order == b.order;
        });
    if (tie != modes.end()) {
        LUMINUMBRA_CORE_ERROR("Server modes '{}' and '{}' share order {}",
                              tie->name,
                              std::next(tie)->name,
                              tie->order);
        return 2;
    }
    for (const ServerMode& mode : modes) {
        if (mode.selected(options))
            return mode.run(options);
    }
    LUMINUMBRA_CORE_ERROR("The options select no server mode");
    return 2;
}
