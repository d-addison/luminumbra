#pragma once

#include <luminumbra/core/SimulationClock.h>
#include <luminumbra/modules/ModuleRegistry.h>
#include <luminumbra/modules/PhaseScheduler.h>

#include <array>
#include <cstdint>
#include <iostream>
#include <string_view>

namespace fixture {

// Register the dependent first. Both hooks and the trace must reflect the
// dependency order at startup and its reverse at shutdown.
template<typename Output>
int RunHost(Output& output) {
    using namespace Luminumbra;
    struct State {
        Output& output;
        bool active = false;
        bool stopped = false;
    } state{output, false, false};
    ModuleRegistry modules;
    const ModuleDescriptor sink{"output",
                                {},
                                {"time"},
                                [](void* context) noexcept {
                                    auto& host = *static_cast<State*>(context);
                                    return host.active && host.output.start();
                                },
                                [](void* context) noexcept {
                                    auto& host = *static_cast<State*>(context);
                                    host.output.stop();
                                    host.stopped = host.active;
                                },
                                &state};
    const ModuleDescriptor time{
        "time",
        {"time"},
        {},
        [](void* context) noexcept {
            static_cast<State*>(context)->active = true;
            return true;
        },
        [](void* context) noexcept { static_cast<State*>(context)->active = false; },
        &state};
    if (modules.register_module(sink) != ModuleResult::Ok ||
        modules.register_module(time) != ModuleResult::Ok ||
        modules.startup() != ModuleResult::Ok || !modules.running() ||
        modules.startup() != ModuleResult::Ok) {
        return 1;
    }

    PhaseScheduler scheduler;
    if (scheduler.compile({"tick"}, {{"emit", "tick", {"step"}}, {"step", "tick", {}}}) !=
        ScheduleResult::Ok) {
        return 2;
    }
    luminumbra::core::SimulationClock clock;
    // Split one tick across frames, then deliver two ticks together. The clock
    // reports the end of the batch, so dispatch each tick with its own id.
    struct Frame {
        double seconds;
        std::uint32_t ticks;
    };
    constexpr auto frames =
        std::to_array<Frame>({{1.0 / 60.0, 0}, {1.0 / 60.0, 1}, {2.0 / 30.0, 2}, {1.0 / 30.0, 1}});
    std::uint64_t value = 0;
    for (const auto& frame : frames) {
        const auto ticks = clock.advance(frame.seconds);
        if (ticks != frame.ticks) {
            return 3;
        }
        for (auto remaining = ticks; remaining > 0; --remaining) {
            const auto tick = clock.tick_count() - remaining + 1;
            bool emitted = false;
            const auto result = scheduler.execute(0, [&](std::string_view task) {
                if (task == "step") {
                    value += tick;
                } else if (task == "emit") {
                    emitted = output.emit(value);
                }
            });
            if (result != ScheduleResult::Ok || !emitted) {
                return 3;
            }
        }
    }
    if (modules.shutdown() != ModuleResult::Ok || modules.running() ||
        modules.shutdown() != ModuleResult::Ok || state.active || !state.stopped ||
        clock.tick_count() != 4 || clock.dropped_frame_count() != 0 || value != 10) {
        return 4;
    }
    std::cout << "ticks=" << clock.tick_count() << " value=" << value
              << " lifecycle=" << modules.execution_trace_hash()
              << " schedule=" << scheduler.execution_trace_hash() << '\n';
    return 0;
}

} // namespace fixture
