#pragma once

#include "DeviceContext.h"
#include "Query.h"
#include "RefCntAutoPtr.hpp"
#include "RenderDevice.h"

#include <array>
#include <cstdint>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {

// Counts the triangles that a terrain pass draws and logs them some frames later, without
// ever waiting for the GPU. For LUMIN_HIZ_STATS.
class TriangleCounts {
public:
    TriangleCounts(Diligent::IRenderDevice& device, Diligent::IDeviceContext& context)
        : device_(&device)
        , context_(&context) {}

    // False if the device cannot count, a count is running or the GPU is that far behind.
    bool begin(bool culled, bool shadow, std::uint64_t frame);
    void end();

private:
    struct Sample {
        Diligent::RefCntAutoPtr<Diligent::IQuery> query;
        std::uint64_t frame = 0;
    };
    Diligent::RefCntAutoPtr<Diligent::IRenderDevice> device_;
    Diligent::RefCntAutoPtr<Diligent::IDeviceContext> context_;
    std::array<std::array<Sample, 4>, 2> samples_{};
    Diligent::IQuery* running_ = nullptr;
};

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
