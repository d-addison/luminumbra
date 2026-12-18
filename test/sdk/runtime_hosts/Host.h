#pragma once

#include <luminumbra/core/SimulationClock.h>
#include <luminumbra/modules/ModuleRegistry.h>
#include <luminumbra/modules/PhaseScheduler.h>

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
    } state{output};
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
        modules.startup() != ModuleResult::Ok || !modules.running()) {
        return 1;
    }

    PhaseScheduler scheduler;
    if (scheduler.compile({"tick"}, {{"emit", "tick", {"step"}}, {"step", "tick", {}}}) !=
        ScheduleResult::Ok) {
        return 2;
    }
    luminumbra::core::SimulationClock clock;
    std::uint64_t value = 0;
    for (int frame = 0; frame < 4; ++frame) {
        bool emitted = false;
        if (clock.advance(clock.fixed_dt()) != 1 ||
            scheduler.execute(0,
                              [&](std::string_view task) {
                                  if (task == "step") {
                                      value += clock.tick_count();
                                  } else if (task == "emit") {
                                      emitted = output.emit(value);
                                  }
                              }) != ScheduleResult::Ok ||
            !emitted) {
            return 3;
        }
    }
    if (modules.shutdown() != ModuleResult::Ok || modules.running() || state.active ||
        !state.stopped || value != 10) {
        return 4;
    }
    std::cout << "ticks=" << clock.tick_count() << " value=" << value
              << " lifecycle=" << modules.execution_trace_hash()
              << " schedule=" << scheduler.execution_trace_hash() << '\n';
    return 0;
}

} // namespace fixture
