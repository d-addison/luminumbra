#pragma once

#include "PerfLeverProbe.h"
#include "luminumbra_common/core/Environment.h"

namespace Luminumbra::Rendering {

// One immutable snapshot shared by startup validation and all rendering consumers.
inline const PerfLeverSwitches& PerformanceLevers() {
    static const auto switches =
        PerfLeverSwitches::Parse(Core::ReadEnvironment("LUMIN_PERF_LEVERS_OFF"));
    return PerfLeverProbe::current ? PerfLeverProbe::current->switches : switches;
}

} // namespace Luminumbra::Rendering
