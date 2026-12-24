#pragma once

#include "DeviceVk.h"
#include "rendering/rhi/GraphicsDevice.h"

#include "NativeWindow.h"
#include "PipelineState.h"
#include "ShaderResourceBinding.h"
#include "SwapChain.h"

#include <memory>
#include <string>

struct GLFWwindow;

namespace Luminumbra::Rendering::Rhi::DiligentBackend {

// What Diligent needs to know about a window that GLFW made without a graphics API.
// False on a system without such a window, for example under Wayland.
bool native_window(GLFWwindow& window, Diligent::NativeWindow& native);

// The images of one window. Commands draw to a canvas that keeps the OpenGL row order,
// and presenting turns it over. Destroy it before its device.
class Window {
public:
    // Null on failure, with the reason in `error`.
    static std::unique_ptr<Window>
    open(DeviceVk& device, const Diligent::NativeWindow& native, Extent extent, std::string& error);

    // Changes with every accepted resize: pass it to FullscreenDevice::bind_window again.
    Diligent::ITexture& canvas() const {
        return *canvas_;
    }
    bool minimized() const {
        return minimized_;
    }
    // An empty side means that the window is minimized. The canvas then stays as it was.
    // False when there is no memory for the new size, and then the old canvas also stays, or
    // when the device is lost.
    bool resize(Extent extent);
    // Shows the canvas. False while the window is minimized and once the device is lost.
    bool present(bool wait_for_display);
    // Draws the canvas to the next image of the window without showing it. For tests.
    Diligent::ITexture* compose();

private:
    explicit Window(DeviceVk& device)
        : device_(device) {}
    bool make_canvas(Extent extent);
    bool make_pipeline(std::string& error);

    DeviceVk& device_;
    Diligent::RefCntAutoPtr<Diligent::ISwapChain> chain_;
    Diligent::RefCntAutoPtr<Diligent::ITexture> canvas_;
    Diligent::RefCntAutoPtr<Diligent::ISampler> sampler_;
    Diligent::RefCntAutoPtr<Diligent::IPipelineState> pipeline_;
    Diligent::RefCntAutoPtr<Diligent::IShaderResourceBinding> resources_;
    bool minimized_ = false;
};

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
