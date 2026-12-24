#include "../AdapterIdentity.h"
#include "../ClientBackend.h"

#define GLFW_INCLUDE_NONE
#include <GLFW/glfw3.h>
#include <glad/glad.h>

#include <string>

namespace Luminumbra::Rendering::Rhi {
namespace {

bool ConsumeGlErrors() {
    bool succeeded = true;
    while (glGetError() != GL_NO_ERROR) {
        succeeded = false;
    }
    return succeeded;
}

std::string ReadIdentity(GLenum name) {
    const auto* text = reinterpret_cast<const char*>(glGetString(name));
    if (!ConsumeGlErrors() || text == nullptr) {
        return {};
    }
    // Scan at most 1024 bytes plus a terminator; copy at most 1024 bytes per field.
    for (std::size_t length = 0; length <= luminumbra::core::kMaxGraphicsIdentityBytes; ++length) {
        if (text[length] == '\0') {
            return std::string(text, length);
        }
    }
    return {};
}

} // namespace

AdapterIdentity AdapterIdentity::read(GLFWwindow* window) {
    if (const auto* backend = ClientBackend::current()) {
        auto result = backend->identity();
        glfwGetFramebufferSize(
            window, &result.inputs.framebufferWidth, &result.inputs.framebufferHeight);
        return result;
    }
    AdapterIdentity info;
    // Isolate each startup probe from stale errors and from the following renderer work.
    (void)ConsumeGlErrors();
    info.inputs.vendor = ReadIdentity(GL_VENDOR);
    info.inputs.renderer = ReadIdentity(GL_RENDERER);
    info.inputs.version = ReadIdentity(GL_VERSION);
    glfwGetFramebufferSize(window, &info.inputs.framebufferWidth, &info.inputs.framebufferHeight);
    const bool nvxAdvertised = glfwExtensionSupported("GL_NVX_gpu_memory_info") == GLFW_TRUE;
    const bool extensionQuerySucceeded = ConsumeGlErrors();
    info.nvx_memory_info_advertised = nvxAdvertised && extensionQuerySucceeded;
    if (info.nvx_memory_info_advertised) {
        // Dedicated capacity in KB. ATI_meminfo exposes free pools, never capacity.
        // Keep the enumerant local: the loader need not generate this optional extension.
        constexpr GLenum dedicatedVideoMemoryNvx = 0x9047;
        GLint dedicatedMemoryKB = 0;
        glGetIntegerv(dedicatedVideoMemoryNvx, &dedicatedMemoryKB);
        if (ConsumeGlErrors()) {
            info.inputs.dedicatedVideoMemoryBytes =
                luminumbra::core::DedicatedVideoMemoryBytesFromNvx(true, dedicatedMemoryKB);
        }
    }
    return info;
}

} // namespace Luminumbra::Rendering::Rhi
