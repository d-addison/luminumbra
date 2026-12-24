#pragma once

#include "LightingRuntime.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Luminumbra::Rendering {

// One setting as text, for logs, tools and settings screens.
struct LightingReportEntry {
    std::string name;
    std::string requested;
    std::string effective;
    bool applied = false;
    std::string refusal; // LightingRefusalCodeName, "none" when applied
    std::string reason;
};

// Every setting, in declaration order.
[[nodiscard]] std::vector<LightingReportEntry>
DescribeLighting(const ResolvedLightingSettings& report);

// Comma-separated names of the settings that differ from their request.
[[nodiscard]] std::string RefusedLightingNames(const ResolvedLightingSettings& report);

// The values the passes read, short enough for a capture manifest entry.
[[nodiscard]] std::string DescribeSceneValues(const RuntimeLighting& values);
[[nodiscard]] std::string DescribeLookValues(const RuntimeLighting& values);

// Accepts low, high and ultra-rt.
[[nodiscard]] std::optional<LightingTierPreset> ParseLightingPreset(std::string_view name);

// What the OpenGL renderer can offer. It has compute shaders and no ray tracing.
[[nodiscard]] HardwareCapabilities GlLightingHardware(
    std::string_view vendor, bool software, const std::optional<std::uint64_t>& vram_bytes);

} // namespace Luminumbra::Rendering
