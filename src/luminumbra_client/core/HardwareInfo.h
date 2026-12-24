#pragma once

#include "luminumbra_common/core/GraphicsCapabilitySettings.h"
#include "luminumbra_common/core/GraphicsPresetClassifier.h"

#include <string>

struct GLFWwindow;

namespace Luminumbra::Client {

struct HardwareInfo {
    luminumbra::core::GraphicsHardwareInputs inputs;
    luminumbra::core::GraphicsPresetRecommendation recommendation;
    bool nvxMemoryInfoAdvertised = false;
};

// The interactive client has a GL compute path. Headless Vulkan support and GPU
// model names alone do not establish presentation or vendor feature support.
inline luminumbra::core::AdapterCapabilities ClientGraphicsCapabilities(const HardwareInfo& info,
                                                                        bool temporal_aa) {
    using namespace luminumbra::core;
    AdapterCapabilities adapter;
    const auto& identity = info.recommendation;
    if (!identity.normalizedVendor.empty() && !identity.normalizedRenderer.empty() &&
        !identity.normalizedVersion.empty()) {
        adapter.fingerprint = identity.normalizedVendor + "|" + identity.normalizedRenderer + "|" +
                              identity.normalizedVersion;
    }
    // An unlisted model gets a conservative recommendation, but no measured tier limit.
    if (identity.reason.identityRule == GraphicsIdentityRule::AllowlistedModel)
        adapter.quality_ceiling = identity.reason.gpuCeiling;
    // Dedicated capacity is an upper bound. The texture allocator still owns live budgeting.
    adapter.vram_budget_bytes = info.inputs.dedicatedVideoMemoryBytes;
    adapter.gl = true;
    adapter.compute = true;
    adapter.temporal_aa = temporal_aa;
    adapter.adjustable_shadow_distance = true;
    return adapter;
}

// Call once on the context thread after GL loading, before allocating render targets.
// Reads diagnostics and recommends a preset; it never changes or persists settings.
// Drains stale and probe GL errors; failed probes leave the affected inputs unavailable.
[[nodiscard]] HardwareInfo DetectHardwareInfo(GLFWwindow* window);

// Empty by default; only an explicit opt-in formats diagnostics for logging.
// Collection and the stored recommendation are independent of this output policy.
[[nodiscard]] std::string FormatHardwareDiagnostics(const HardwareInfo& info, bool enabled = false);

} // namespace Luminumbra::Client
