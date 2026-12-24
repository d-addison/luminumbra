#include "rendering/rhi/RhiBackend.h"

#include <string>

namespace Luminumbra::Rendering::Rhi {

namespace {

std::string ToLowerAscii(const char* value) {
    std::string out;
    if (value == nullptr) {
        return out;
    }
    for (const char* p = value; *p != '\0'; ++p) {
        char c = *p;
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
        out.push_back(c);
    }
    return out;
}

} // namespace

Backend ParseRhiBackend(const char* value) {
    const std::string v = ToLowerAscii(value);
    if (v == "vulkan" || v == "vk") {
        return Backend::Vulkan;
    }
    // "gl", "opengl", empty, and anything unrecognized fall through to the default.
    return Backend::Gl;
}

const char* BackendName(Backend backend) {
    switch (backend) {
        case Backend::Vulkan:
            return "vulkan";
        case Backend::Gl:
        default:
            return "gl";
    }
}

BackendRequest RequestedBackend(const char* environment, Backend saved) {
    if (environment == nullptr || *environment == '\0')
        return {saved, {}};
    BackendRequest request{ParseRhiBackend(environment), {}};
    const std::string name = ToLowerAscii(environment);
    if (request.backend == Backend::Gl && name != "gl" && name != "opengl")
        request.warning = "LUMIN_RHI='" + std::string(environment) +
                          "' is not a known graphics backend; using gl. Known: gl, vulkan";
    return request;
}

std::string BackendRefusal(Backend backend) {
#ifdef LUMINUMBRA_VULKAN_CLIENT
    constexpr bool has_vulkan = true;
#else
    constexpr bool has_vulkan = false;
#endif
    if (backend == Backend::Gl || has_vulkan)
        return {};
    return "this build has no Vulkan renderer (LUMINUMBRA_ENABLE_DILIGENT is off)";
}

} // namespace Luminumbra::Rendering::Rhi
