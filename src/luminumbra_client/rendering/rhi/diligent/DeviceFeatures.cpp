// Volk declares the Vulkan functions that Diligent loaded. It must come first.
#include "volk.h"

#include "DeviceVk.h"

#include "RenderDeviceVk.h"

namespace Luminumbra::Rendering::Rhi::DiligentBackend {

// Diligent has no name for this feature. cmake/diligent.cmake makes it turn the feature on
// wherever the driver has it, so the driver's answer is also that of the device.
bool DeviceVk::driver_has_long_integers() const {
    const Diligent::RefCntAutoPtr<Diligent::IRenderDeviceVk> vulkan{device_,
                                                                    Diligent::IID_RenderDeviceVk};
    if (!vulkan)
        return false;
    VkPhysicalDeviceFeatures features{};
    vkGetPhysicalDeviceFeatures(vulkan->GetVkPhysicalDevice(), &features);
    return features.shaderInt64 == VK_TRUE;
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
