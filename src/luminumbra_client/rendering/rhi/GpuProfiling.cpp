#include "GpuProfiling.h"
#include "core/GlRendererInfo.h"

#include <algorithm>
#include <utility>

namespace Luminumbra::Rendering::Rhi {

std::string GpuTimingReport(const ProfilingDevice& device) {
    // Keep the historical JSON key and identity fields for the timing checker.
    const Client::GlRendererInfo identity{
        device.vendor, device.renderer, device.version, device.software};
    const nlohmann::json report = {{"schema", "luminumbra.gpu_pass_timing.v1"},
                                   {"gl_renderer", identity.report()}};
    return report.dump();
}

std::size_t AttributedPassIndex(std::string_view name) {
    const auto first = kAttributedPassNames.begin();
    const auto found = std::find(first, kAttributedPassNames.end(), name);
    return static_cast<std::size_t>(found - first);
}

GpuDebugMarkers::GpuDebugMarkers(GraphicsApi api, GpuMarkerSinks sinks) {
    switch (api) {
        case GraphicsApi::OpenGL:
            sink_ = std::move(sinks.opengl);
            break;
        case GraphicsApi::Vulkan:
            sink_ = std::move(sinks.vulkan);
            break;
        case GraphicsApi::D3D12:
            sink_ = std::move(sinks.d3d12);
            break;
    }
}

GpuDebugMarkers::~GpuDebugMarkers() {
    while (depth_ != 0)
        PopDebugGroup();
}

bool GpuDebugMarkers::PushDebugGroup(const char* name) {
    if (!name || !*name || !sink_.push || !sink_.pop || !sink_.push(name))
        return false;
    ++depth_;
    return true;
}

bool GpuDebugMarkers::PopDebugGroup() {
    if (depth_ == 0)
        return false;
    sink_.pop();
    --depth_;
    return true;
}

bool GpuDebugMarkers::LabelResource(RhiResourceKind kind,
                                    std::uint64_t id,
                                    const std::string& label) {
    if (!sink_.label || kind == RhiResourceKind::None || id == 0 || label.empty())
        return false;
    return sink_.label(kind, id, label);
}

} // namespace Luminumbra::Rendering::Rhi
