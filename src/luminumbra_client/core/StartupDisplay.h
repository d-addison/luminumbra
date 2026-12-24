#pragma once

#include "core/RuntimeScenarioConfig.h"
#include "core/StrictNumeric.h"

#include <optional>
#include <string_view>

namespace Luminumbra::Client {

struct StartupDisplayRequest {
    // A visible window for a player. Captures, scenarios and hidden runs keep their
    // command-line size, because their evidence depends on it.
    bool interactive = false;
    // Command-line values, absent when the flag was not given.
    std::optional<ScenarioHarness::WindowMode> command_mode{};
    std::string_view command_resolution{};
    std::string_view saved_mode{};
    std::string_view saved_resolution{};
};

struct StartupDisplay {
    ScenarioHarness::WindowMode mode = ScenarioHarness::WindowMode::Borderless;
    // Size of the decorated window, also restored when a player leaves borderless. It
    // must fit an ordinary monitor, so it is not the pinned capture size.
    int width = 1280;
    int height = 720;
};

// Command line first, then the saved player setting, then the built-in default.
// Returns nothing for runs that must not follow player settings.
[[nodiscard]] inline std::optional<StartupDisplay>
ResolveStartupDisplay(const StartupDisplayRequest& request) {
    using ScenarioHarness::WindowMode;
    if (!request.interactive)
        return std::nullopt;
    StartupDisplay display;
    if (request.command_mode)
        display.mode = *request.command_mode;
    else if (request.saved_mode == "windowed")
        display.mode = WindowMode::Windowed;
    else if (request.saved_mode == "fullscreen")
        display.mode = WindowMode::Fullscreen;
    if (!Core::ParseResolution(request.command_resolution, display.width, display.height))
        Core::ParseResolution(request.saved_resolution, display.width, display.height);
    return display;
}

} // namespace Luminumbra::Client
