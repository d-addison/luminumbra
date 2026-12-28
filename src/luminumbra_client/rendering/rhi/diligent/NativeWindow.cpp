// Apart from Window.cpp because the headers of X11 and Windows define common words.
#include "Window.h"

#if defined(_WIN32)
#define GLFW_EXPOSE_NATIVE_WIN32
#else
#define GLFW_EXPOSE_NATIVE_X11
#endif
#include <GLFW/glfw3.h>
#include <GLFW/glfw3native.h>

namespace Luminumbra::Rendering::Rhi::DiligentBackend {

bool native_window(GLFWwindow& window, Diligent::NativeWindow& native) {
#if defined(_WIN32)
    if (glfwGetPlatform() != GLFW_PLATFORM_WIN32)
        return false;
    native = Diligent::NativeWindow{glfwGetWin32Window(&window)};
    return native.hWnd != nullptr;
#else
    if (glfwGetPlatform() != GLFW_PLATFORM_X11)
        return false;
    native.WindowId = static_cast<Diligent::Uint32>(glfwGetX11Window(&window));
    native.pDisplay = glfwGetX11Display();
    return native.WindowId && native.pDisplay;
#endif
}

} // namespace Luminumbra::Rendering::Rhi::DiligentBackend
