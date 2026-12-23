#include "HardwareInfo.h"
#include "../rendering/rhi/AdapterIdentity.h"

#include <locale>
#include <sstream>
#include <string>
#include <thread>
#include <utility>

namespace Luminumbra::Client {

HardwareInfo DetectHardwareInfo(GLFWwindow* window) {
    auto adapter = Rendering::Rhi::AdapterIdentity::read(window);
    HardwareInfo info;
    info.inputs = std::move(adapter.inputs);
    info.nvxMemoryInfoAdvertised = adapter.nvx_memory_info_advertised;
    info.inputs.logicalProcessorCount = std::thread::hardware_concurrency();
    info.recommendation = luminumbra::core::ClassifyGraphicsPreset(info.inputs);
    return info;
}

std::string FormatHardwareDiagnostics(const HardwareInfo& info, bool enabled) {
    if (!enabled) {
        return {};
    }
    using luminumbra::core::GraphicsIdentityRuleName;
    using luminumbra::core::GraphicsPresetDisplayName;
    const auto& inputs = info.inputs;
    const auto& recommendation = info.recommendation;
    const auto& reason = recommendation.reason;
    std::ostringstream output;
    output.imbue(std::locale::classic());
    output << std::boolalpha << "Hardware: vendor='" << recommendation.normalizedVendor
           << "' renderer='" << recommendation.normalizedRenderer << "' version='"
           << recommendation.normalizedVersion
           << "' logical_processors=" << inputs.logicalProcessorCount
           << " nvx_memory_info=" << info.nvxMemoryInfoAdvertised << " dedicated_vram_bytes=";
    if (inputs.dedicatedVideoMemoryBytes) {
        output << *inputs.dedicatedVideoMemoryBytes;
    } else {
        output << "unknown";
    }
    output << " framebuffer=" << inputs.framebufferWidth << 'x' << inputs.framebufferHeight
           << " recommended_preset=" << GraphicsPresetDisplayName(recommendation.preset)
           << " rules_revision=" << recommendation.rulesRevision
           << " identity_rule=" << GraphicsIdentityRuleName(reason.identityRule) << " model='"
           << recommendation.matchedModel
           << "' ceilings(gpu=" << GraphicsPresetDisplayName(reason.gpuCeiling)
           << ",cpu=" << GraphicsPresetDisplayName(reason.cpuCeiling) << ",vram="
           << (reason.vramCeiling ? GraphicsPresetDisplayName(*reason.vramCeiling) : "unknown")
           << ") binding(gpu=" << reason.gpuBinding << ",cpu=" << reason.cpuBinding
           << ",vram=" << reason.vramBinding << ')';
    return output.str();
}

} // namespace Luminumbra::Client
