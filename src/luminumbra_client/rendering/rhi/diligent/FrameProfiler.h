#pragma once

#include "../../CaptureHooks.h"
#include "../GpuProfiling.h"
#include "DeviceVk.h"
#include "GpuTimestamps.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {

// The identity written beside every timing file. Diligent does not expose the
// driver's own version, so the text says so instead of guessing.
ProfilingDevice profiling_device(const CapabilitySnapshot& snapshot);

// Named groups in the command stream. There is no label callback: Diligent names an
// object when it is created and offers no way to rename it.
GpuMarkerSink marker_sink(Diligent::IDeviceContext& context);

// Sends the engine's ordinary ScopedDebugGroup scopes to Vulkan as markers and
// timestamps while a frame is open. The same reports are written as on OpenGL.
class FrameProfiler {
public:
    FrameProfiler(DeviceVk& device,
                  const ProfilingDevice& identity,
                  const std::filesystem::path& logs);
    ~FrameProfiler();
    FrameProfiler(const FrameProfiler&) = delete;
    FrameProfiler& operator=(const FrameProfiler&) = delete;

    // Both on the render thread, outside every scope.
    void begin_frame();
    bool end_frame(std::uint64_t attribution_frame = 0);
    // Waits for the GPU once, so the last frames are reported and not dropped.
    bool finish();

private:
    std::size_t begin_group(std::string_view name);
    void end_group(std::size_t pass);
    void detach();

    DeviceVk& device_;
    GpuProfilingSession<GpuTimestamps> session_;
    GpuDebugMarkers markers_;
};

// Brackets the commands that `frame` records with the requested capture tool. There
// is no swapchain, so the tool has no present call that would end the frame for it.
FrameCaptureResult capture_frame(DeviceVk& device,
                                 const std::string& scenario,
                                 const std::string& directory,
                                 const std::function<void()>& frame,
                                 CaptureBackend tool = CaptureBackend::RenderDoc);

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
