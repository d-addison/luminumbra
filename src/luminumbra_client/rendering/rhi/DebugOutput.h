#pragma once

namespace Luminumbra::Rendering::Rhi {

// Install optional driver diagnostics on the device thread. Capture markers
// and labels remain independent of diagnostic logging.
bool install_debug_output();
void uninstall_debug_output();
bool debug_output_installed();

struct DebugCounters {
    unsigned long long total = 0;
    unsigned long long errors = 0;
    unsigned long long warnings = 0;
    unsigned long long notifications = 0;
};
DebugCounters debug_counters();

} // namespace Luminumbra::Rendering::Rhi
