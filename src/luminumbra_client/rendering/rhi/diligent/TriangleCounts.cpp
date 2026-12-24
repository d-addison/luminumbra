#include "TriangleCounts.h"
#include "core/Log.h"

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
using namespace Diligent;

bool TriangleCounts::begin(bool culled, bool shadow, std::uint64_t frame) {
    if (running_ ||
        device_->GetDeviceInfo().Features.PipelineStatisticsQueries != DEVICE_FEATURE_STATE_ENABLED)
        return false;
    const char* const pass = shadow ? "shadow" : "gbuffer";
    auto& ring = samples_[shadow ? 1 : 0];
    auto& sample = ring[frame % ring.size()];
    if (!sample.query) {
        QueryDesc desc;
        desc.Name = shadow ? "shadow.triangles" : "gbuffer.triangles";
        desc.Type = QUERY_TYPE_PIPELINE_STATISTICS;
        device_->CreateQuery(desc, &sample.query);
        if (!sample.query)
            return false;
    } else {
        QueryDataPipelineStatistics data;
        if (!sample.query->GetData(&data, sizeof(data)))
            return false;
        LUMINUMBRA_CORE_INFO("Hi-Z enabled={} frame={} pass={} triangles={}",
                             culled,
                             sample.frame,
                             pass,
                             data.InputPrimitives);
    }
    sample.frame = frame;
    // Vulkan wants a query to hold whole render passes, so none may be open here.
    context_->SetRenderTargets(0, nullptr, nullptr, RESOURCE_STATE_TRANSITION_MODE_NONE);
    context_->BeginQuery(sample.query);
    running_ = sample.query;
    return true;
}

void TriangleCounts::end() {
    if (running_)
        context_->EndQuery(running_);
    running_ = nullptr;
}

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
