#include "FrameProfiler.h"

#include "../DebugGroups.h"

#include <utility>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
constexpr auto no_scope = static_cast<std::size_t>(-1);
}

ProfilingDevice profiling_device(const CapabilitySnapshot& snapshot) {
    return {vendor_name(snapshot.adapter.vendor_id),
            snapshot.adapter.name,
            "Vulkan " + std::to_string(snapshot.api_major) + "." +
                std::to_string(snapshot.api_minor) + ", driver version not reported",
            snapshot.adapter.kind == AdapterKind::Software};
}

GpuMarkerSink marker_sink(Diligent::IDeviceContext& context) {
    return {[&context](const char* name) {
                context.BeginDebugGroup(name);
                return true;
            },
            [&context] { context.EndDebugGroup(); },
            {}};
}

FrameProfiler::FrameProfiler(DeviceVk& device,
                             const ProfilingDevice& identity,
                             const std::filesystem::path& logs)
    : device_(device)
    , session_(GpuTimestamps(device.device(), device.context()), identity, logs)
    , markers_(GraphicsApi::Vulkan, {.vulkan = marker_sink(device.context())}) {}

FrameProfiler::~FrameProfiler() {
    detach();
}

void FrameProfiler::begin_frame() {
    if (!device_.loss().empty())
        return;
    session_.BeginPresentation();
    group_timing() = {.owner = this,
                      .begin =
                          [](void* self, std::string_view name) {
                              return static_cast<FrameProfiler*>(self)->begin_group(name);
                          },
                      .end =
                          [](void* self, std::size_t pass) {
                              static_cast<FrameProfiler*>(self)->end_group(pass);
                          }};
}

bool FrameProfiler::end_frame(std::uint64_t attribution_frame) {
    detach();
    if (!device_.loss().empty())
        return false;
    return session_.EndPresentation(attribution_frame);
}

bool FrameProfiler::finish() {
    detach();
    device_.finish();
    if (!device_.loss().empty())
        return false;
    return session_.Finish();
}

void FrameProfiler::detach() {
    if (group_timing().owner == this)
        group_timing() = {};
}

std::size_t FrameProfiler::begin_group(std::string_view name) {
    // The marker opens before the first stamp and closes after the last one.
    markers_.PushDebugGroup(std::string(name).c_str());
    session_.BeginPass(name);
    return AttributedPassIndex(name);
}

void FrameProfiler::end_group(std::size_t pass) {
    if (pass == no_scope)
        return; // This scope opened before the frame did.
    if (pass < kAttributedPassNames.size())
        session_.EndPass(kAttributedPassNames[pass]);
    markers_.PopDebugGroup();
}

FrameCaptureResult capture_frame(DeviceVk& device,
                                 const std::string& scenario,
                                 const std::string& directory,
                                 const std::function<void()>& frame,
                                 CaptureBackend tool) {
    // Earlier commands may still sit in an open command buffer. Submit them now, or
    // the captured buffer would start before the capture.
    device.finish();
    auto session = BeginFrameCapture({scenario, tool, GraphicsApi::Vulkan}, directory);
    frame();
    device.finish();
    return EndFrameCapture(session);
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
