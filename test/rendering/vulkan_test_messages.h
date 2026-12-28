#pragma once

#include "rendering/rhi/diligent/DeviceVk.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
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
    return Luminumbra::Rendering::Rhi::DiligentBackend::capability_report(snapshot);
}

// A recorded hardware run sets LUMINUMBRA_VULKAN_VENDOR to a PCI vendor id, such as
// 0x10DE. The tests then fail on any other adapter and on every software driver.
inline void
expect_wanted_adapter(const Luminumbra::Rendering::Rhi::DiligentBackend::AdapterFacts& adapter) {
    const char* wanted = std::getenv("LUMINUMBRA_VULKAN_VENDOR");
    if (!wanted || !*wanted)
        return;
    EXPECT_EQ(adapter.vendor_id, std::strtoul(wanted, nullptr, 0)) << adapter.name;
    EXPECT_NE(adapter.kind, Luminumbra::Rendering::Rhi::DiligentBackend::AdapterKind::Software)
        << adapter.name;
}

// Every rendering test runs under the Khronos validation layer. A host without
// the layer fails here instead of passing with nothing checked.
inline Luminumbra::Rendering::Rhi::DiligentBackend::DeviceVk::Creation validated() {
    auto made = Luminumbra::Rendering::Rhi::DiligentBackend::DeviceVk::create(
        {.validation = true, .amend_adapters = {}});
    if (made.device) {
        EXPECT_TRUE(made.snapshot.validation) << joined(made.snapshot);
        expect_wanted_adapter(made.snapshot.adapter);
#ifdef LUMINUMBRA_VULKAN_MODULES
        // Draw with the modules that ship. A test's own shaders are compiled here.
        std::string error;
        auto modules = Luminumbra::Rendering::Rhi::DiligentBackend::ShaderModules::load(
            LUMINUMBRA_VULKAN_MODULES, error);
        EXPECT_TRUE(modules) << error;
        if (modules)
            made.device->shaders().modules = std::move(*modules);
#endif
    }
    return made;
}

// Destroys the device first, so mistakes made during release count too. Diligent reports
// each shader that does not compile, so a test that makes some must say how many.
inline void
expect_clean(std::unique_ptr<Luminumbra::Rendering::Rhi::DiligentBackend::DeviceVk>& device,
             std::ptrdiff_t bad_shaders = 0) {
    if (!device)
        return;
    device->finish();
    device.reset();
    auto messages = Luminumbra::Rendering::Rhi::DiligentBackend::DeviceVk::recorded();
    if (bad_shaders) {
        const auto drop = [&](std::string_view start) {
            return static_cast<std::ptrdiff_t>(
                std::erase_if(messages, [&](const auto& line) { return line.starts_with(start); }));
        };
        drop("Failed to parse shader source");
        drop("Failed to compile shader");
        EXPECT_EQ(drop("Failed to create Shader object"), bad_shaders);
    }
    EXPECT_TRUE(messages.empty()) << joined(messages);
}
} // namespace VulkanTest
