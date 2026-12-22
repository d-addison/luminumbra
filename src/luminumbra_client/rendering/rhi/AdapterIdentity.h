#pragma once

#include "luminumbra_common/core/GraphicsPresetClassifier.h"

struct GLFWwindow;

namespace Luminumbra::Rendering::Rhi {

// Startup probes run independently on the current context. Missing strings
// stay empty so the preset classifier can report MissingIdentity.
struct AdapterIdentity {
    luminumbra::core::GraphicsHardwareInputs inputs;
    bool nvx_memory_info_advertised = false;

    [[nodiscard]] static AdapterIdentity read(GLFWwindow* window);
};

} // namespace Luminumbra::Rendering::Rhi
