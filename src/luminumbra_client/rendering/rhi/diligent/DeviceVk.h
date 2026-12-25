#pragma once

#include "DeviceProbe.h"
#include "ShaderModules.h"

#include "Buffer.h"
#include "DeviceContext.h"
#include "RefCntAutoPtr.hpp"
#include "RenderDevice.h"
#include "Texture.h"

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

// One Vulkan device with one graphics queue. Private to the Diligent backend and its tests.
namespace Luminumbra::Rendering::Rhi::DiligentBackend {

struct DeviceRequest {
    bool validation = false;
    // Edits the facts the driver reported, before they are judged. Tests use it
    // to stand in for hardware that lacks a feature.
    std::function<void(std::vector<AdapterFacts>&)> amend_adapters;
};

// Where the shaders of a device come from. Set it before the first program.
struct ShaderSupply {
    ShaderModules modules;
    ModulePolicy policy = ModulePolicy::Prefer;
    std::size_t from_modules = 0, compiled_here = 0;
};

class DeviceVk {
public:
    struct Creation {
        std::unique_ptr<DeviceVk> device; // Null on failure.
        CapabilitySnapshot snapshot;      // Always filled in.
        std::vector<std::string> messages;
    };

    // Never throws and never leaves a half-made device behind. Diligent allows one
    // Vulkan device per process, so a second request fails while one is live.
    static Creation create(const DeviceRequest& request = {});
    ~DeviceVk();
    DeviceVk(const DeviceVk&) = delete;
    DeviceVk& operator=(const DeviceVk&) = delete;

    const CapabilitySnapshot& snapshot() const {
        return snapshot_;
    }
    Diligent::IRenderDevice& device() {
        return *device_;
    }
    Diligent::IDeviceContext& context() {
        return *context_;
    }

    ShaderSupply& shaders() {
        return shaders_;
    }

    // Warnings and errors from Diligent and the validation layer since creation.
    std::vector<std::string> messages() const;
    // The same log, readable after the device is gone and until the next one.
    static std::vector<std::string> recorded();
    // Those after the first ones, which costs nothing while there are none.
    static std::vector<std::string> recorded(std::size_t skip);

    Diligent::RefCntAutoPtr<Diligent::ITexture> create_target(const char* name,
                                                              std::uint32_t width,
                                                              std::uint32_t height,
                                                              Diligent::TEXTURE_FORMAT format);
    // Tightly packed rows of one level, first texture row first, and every depth
    // slice of a volume. Reads one layer of an array. Waits for the GPU, so it is for
    // tests and captures only. Empty on failure.
    std::vector<std::byte> read(Diligent::ITexture& texture,
                                std::size_t texel_bytes,
                                std::uint32_t level = 0,
                                std::uint32_t layer = 0);
    // The whole buffer, under the same conditions.
    std::vector<std::byte> read(Diligent::IBuffer& buffer);
    // Submits recorded work and waits for it, unless the device is lost.
    void finish();

    // Asks the driver whether the device still takes work. Diligent keeps that answer to
    // itself. Call it once per frame, between frames.
    bool working();
    // Why the device can take no more work. Empty while it works. Once set it stays set: only
    // a new device helps. From then on nothing here submits work or waits for it.
    const std::string& loss() const {
        return loss_;
    }
    void lose(std::string reason);

    // Empty where the driver does not say.
    std::optional<MemoryUse> memory_use() const;

private:
    DeviceVk() = default;
    void read_driver_facts(AdapterFacts& facts) const;

    CapabilitySnapshot snapshot_;
    std::string loss_;
    ShaderSupply shaders_;
    Diligent::RefCntAutoPtr<Diligent::IRenderDevice> device_;
    Diligent::RefCntAutoPtr<Diligent::IDeviceContext> context_;
};

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
