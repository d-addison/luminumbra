#pragma once

#include <span>

struct ServerCliOptions;

// One thing the headless server can do in a run. The engine supplies the modes that need
// no game session. The game passes its own to RunServerMode, so no engine file names one.
struct ServerMode {
    const char* name;
    // The selected mode with the lowest order runs. Two modes may not share an order.
    int order;
    bool (*selected)(const ServerCliOptions&);
    int (*run)(ServerCliOptions&);
};

[[nodiscard]] std::span<const ServerMode> EngineServerModes();

// Runs one mode and returns its exit code. Returns 2, and runs nothing, when the table is
// invalid or the options select no mode.
[[nodiscard]] int RunServerMode(ServerCliOptions& options, std::span<const ServerMode> game_modes);
