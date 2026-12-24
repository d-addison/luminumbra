#pragma once

#include "rendering/rhi/diligent/DeviceProbe.h"

#include <string>
#include <vector>

// Failure text for the Vulkan device and pass suites.
namespace VulkanTest {
inline std::string joined(const std::vector<std::string>& lines) {
    std::string text;
    for (const auto& line : lines)
        text += line + '\n';
    return text;
}

inline std::string
joined(const Luminumbra::Rendering::Rhi::DiligentBackend::CapabilitySnapshot& snapshot) {
    std::string text = Luminumbra::Rendering::Rhi::DiligentBackend::failure_name(snapshot.failure);
    for (const auto& refusal : snapshot.refusals)
        text += "\n" + refusal.feature + ": " + refusal.reason;
    return text;
}
} // namespace VulkanTest
