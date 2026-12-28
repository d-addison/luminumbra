#pragma once

#include "AdapterIdentity.h"
#include "GraphicsDevice.h"

#include <array>
#include <filesystem>
#include <memory>
#include <string>

struct GLFWwindow;

namespace Luminumbra::Rendering::Rhi {

// The device and the window images of a client that does not use OpenGL. While one is open,
// current_device() is its device. Close it on the render thread before its window goes.
class ClientBackend {
public:
    virtual ~ClientBackend() = default;
    ClientBackend(const ClientBackend&) = delete;
    ClientBackend& operator=(const ClientBackend&) = delete;

    // Null while the client uses OpenGL.
    static ClientBackend* current() {
        return current_;
    }

    // Without the framebuffer size, which belongs to the window.
    [[nodiscard]] virtual AdapterIdentity identity() const = 0;
    // An empty side means that the window is minimized. False if the images cannot follow.
    virtual bool resize(Extent extent) = 0;
    virtual void clear(std::array<float, 4> color) = 0;
    // False if nothing was shown.
    virtual bool present(bool wait_for_display) = 0;
    // Why the device can take no more work. Empty while it works.
    [[nodiscard]] virtual std::string loss() const = 0;

protected:
    ClientBackend() = default;
    inline static ClientBackend* current_ = nullptr;
};

struct VulkanOptions {
    std::filesystem::path modules; // The shaders compiled with the game. May be absent.
    // A packaged game refuses to start Vulkan without them, and refuses a shader they lack.
    bool require_modules = false;
};

// For a window that GLFW made without a graphics API. Null on failure, with the reason.
std::unique_ptr<ClientBackend>
open_vulkan_client(GLFWwindow& window, std::string& error, const VulkanOptions& options = {});

} // namespace Luminumbra::Rendering::Rhi
