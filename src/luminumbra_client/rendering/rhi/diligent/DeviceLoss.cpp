// Volk declares the Vulkan functions that Diligent loaded. It must come first.
#include "volk.h"

#include "DeviceVk.h"

#include "CommandQueueVk.h"

#include <utility>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {

// Submitting nothing is free and must fail once the device is lost.
bool DeviceVk::working() {
    if (!loss_.empty())
        return false;
    auto* queue = context_->LockCommandQueue();
    VkResult result = VK_SUCCESS;
    if (Diligent::RefCntAutoPtr<Diligent::ICommandQueueVk> vulkan{queue,
                                                                  Diligent::IID_CommandQueueVk})
        result = vkQueueSubmit(vulkan->GetVkQueue(), 0, nullptr, VK_NULL_HANDLE);
    context_->UnlockCommandQueue();
    // Running out of memory leaves the device usable, so only this answer counts.
    if (result == VK_ERROR_DEVICE_LOST)
        lose("the driver reported VK_ERROR_DEVICE_LOST");
    return loss_.empty();
}

void DeviceVk::lose(std::string reason) {
    if (loss_.empty())
        loss_ = std::move(reason);
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
