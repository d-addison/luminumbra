// Volk declares the Vulkan functions that Diligent loaded. It must come first.
#include "volk.h"

#include "DeviceVk.h"

#include "RenderDeviceVk.h"

#include <array>
#include <cstring>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {
namespace {
bool offers(VkPhysicalDevice adapter, const char* extension) {
    std::uint32_t count = 0;
    if (vkEnumerateDeviceExtensionProperties(adapter, nullptr, &count, nullptr) != VK_SUCCESS)
        return false;
    std::vector<VkExtensionProperties> all(count);
    if (vkEnumerateDeviceExtensionProperties(adapter, nullptr, &count, all.data()) != VK_SUCCESS)
        return false;
    for (const auto& each : all)
        if (std::strcmp(each.extensionName, extension) == 0)
            return true;
    return false;
}

// Bit N stands for member N of VkPhysicalDeviceFeatures, in the order that Vulkan declares.
std::uint64_t feature_bits(const VkPhysicalDeviceFeatures& features) {
    std::array<VkBool32, sizeof(VkPhysicalDeviceFeatures) / sizeof(VkBool32)> flags{};
    static_assert(sizeof(flags) == sizeof(features) && flags.size() <= 64);
    std::memcpy(flags.data(), &features, sizeof(flags));
    std::uint64_t bits = 0;
    for (std::size_t i = 0; i < flags.size(); ++i)
        if (flags[i] == VK_TRUE)
            bits |= std::uint64_t{1} << i;
    return bits;
}
} // namespace

void DeviceVk::read_driver_facts(AdapterFacts& facts) const {
    const Diligent::RefCntAutoPtr<Diligent::IRenderDeviceVk> vulkan{device_,
                                                                    Diligent::IID_RenderDeviceVk};
    if (!vulkan) {
        facts.long_integers = false;
        return;
    }
    const auto adapter = vulkan->GetVkPhysicalDevice();
    VkPhysicalDeviceFeatures features{};
    vkGetPhysicalDeviceFeatures(adapter, &features);
    facts.feature_bits = feature_bits(features);
    // Diligent has no name for this feature. cmake/diligent.cmake makes it turn the feature on
    // wherever the driver has it, so the driver's answer is also that of the device.
    facts.long_integers &= features.shaderInt64 == VK_TRUE;

    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(adapter, &properties);
    facts.driver_version = properties.driverVersion;
    if (vkGetPhysicalDeviceProperties2 &&
        (properties.apiVersion >= VK_API_VERSION_1_2 ||
         offers(adapter, VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME))) {
        VkPhysicalDeviceDriverProperties driver{};
        driver.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES;
        VkPhysicalDeviceProperties2 query{};
        query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        query.pNext = &driver;
        vkGetPhysicalDeviceProperties2(adapter, &query);
        facts.driver = driver.driverName;
        if (driver.driverInfo[0] != '\0')
            facts.driver += std::string(facts.driver.empty() ? "" : " ") + driver.driverInfo;
    }
    facts.reports_memory_use = vkGetPhysicalDeviceMemoryProperties2 &&
                               offers(adapter, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
}

std::optional<MemoryUse> DeviceVk::memory_use() const {
    const Diligent::RefCntAutoPtr<Diligent::IRenderDeviceVk> vulkan{device_,
                                                                    Diligent::IID_RenderDeviceVk};
    if (!vulkan || !snapshot_.adapter.reports_memory_use)
        return std::nullopt;
    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{};
    budget.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT;
    VkPhysicalDeviceMemoryProperties2 query{};
    query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
    query.pNext = &budget;
    vkGetPhysicalDeviceMemoryProperties2(vulkan->GetVkPhysicalDevice(), &query);
    MemoryUse use;
    const auto& memory = query.memoryProperties;
    for (std::uint32_t i = 0; i < memory.memoryHeapCount; ++i)
        if (memory.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
            use.used_bytes += budget.heapUsage[i];
            use.budget_bytes += budget.heapBudget[i];
        }
    return use;
}
} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
