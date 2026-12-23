//   /   -- the device-creation leg of the
// RhiDeviceBringupGpu proving signal: Diligent creates GL AND Vulkan devices
// HEADLESS under the ucrt64 GCC 15 toolchain, and LUMIN_RHI parses all three
// backends. Compile-green is not enough; these are live devices on the box.
//
// GPU lane: needs a real driver (GL 4.5 context + a Vulkan device). The GL leg
// skips loudly if a headless GL context cannot be created; the parse leg always
// runs.

#include "luminumbra_common/core/Environment.h"
#include "rendering/rhi/Device.h"
#include "rendering/rhi/RhiBackend.h"

#include <GLFW/glfw3.h>
#include <gtest/gtest.h>

#include <filesystem>
#include <iostream>
#include <string>

namespace {

using Luminumbra::Rendering::Rhi::Backend;
using Luminumbra::Rendering::Rhi::CreateHeadlessDevice;
using Luminumbra::Rendering::Rhi::ParseRhiBackend;

// Minimal hidden GL context (mirrors dual_backend_flip_test's HiddenGlContext,
// minus glad -- Diligent loads GL entry points itself; we only owe it a current
// context on this thread for AttachToActiveGLContext).
class HiddenGlContext {
public:
    HiddenGlContext() {
#if defined(__linux__)
        // Diligent attaches via GLX. A Wayland EGL context can be current for
        // GLFW but invisible to glXGetCurrentContext, even under Xvfb.
        glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_X11);
#endif
        if (!glfwInit()) {
            m_error = "glfwInit failed";
            return;
        }
        m_glfw_initialized = true;
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 4);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 5);
        glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
        m_window = glfwCreateWindow(64, 64, "rhi_device_bringup_test", nullptr, nullptr);
        if (!m_window) {
            m_error = "glfwCreateWindow failed";
            return;
        }
        glfwMakeContextCurrent(m_window);
        m_ready = true;
    }
    ~HiddenGlContext() {
        if (m_window)
            glfwDestroyWindow(m_window);
        if (m_glfw_initialized)
            glfwTerminate();
    }
    bool ready() const {
        return m_ready;
    }
    const std::string& error() const {
        return m_error;
    }

private:
    GLFWwindow* m_window = nullptr;
    bool m_glfw_initialized = false;
    bool m_ready = false;
    std::string m_error;
};

class RhiDeviceBringupGpu : public ::testing::Test {
protected:
    static HiddenGlContext* s_context;
    static void SetUpTestSuite() {
        s_context = new HiddenGlContext();
    }
    static void TearDownTestSuite() {
        delete s_context;
        s_context = nullptr;
    }
};

HiddenGlContext* RhiDeviceBringupGpu::s_context = nullptr;

void CheckKit(const Luminumbra::Rendering::Rhi::DeviceBringupResult& result,
              const std::string& mesh) {
    SCOPED_TRACE(result.backend + " " + mesh);
    const auto fixture = std::filesystem::path(mesh).stem();
    ASSERT_TRUE(result.diagnostic.empty()) << result.diagnostic;
    EXPECT_EQ(result.kit_textures, fixture == "mask" ? 5u : 4u);
    if (fixture == "mask") {
        // (32, 16) on the noisy mask ramp, with zero in the missing channels.
        ASSERT_TRUE(result.bc4_sample);
        const auto& rgba = *result.bc4_sample;
        EXPECT_NEAR(rgba[0], 160.f / 255, 8.f / 255);
        EXPECT_EQ(rgba[1], 0.f);
        EXPECT_EQ(rgba[2], 0.f);
        EXPECT_EQ(rgba[3], 1.f);
    } else if (fixture == "hdr") {
        // (8, 4) on the sky gradient. All channels exceed the UNORM ceiling.
        ASSERT_TRUE(result.bc6h_sample);
        const auto& rgba = *result.bc6h_sample;
        EXPECT_NEAR(rgba[0], 4.02f, .2f);
        EXPECT_NEAR(rgba[1], 3.3f, .2f);
        EXPECT_NEAR(rgba[2], 33.f, 1.65f);
        EXPECT_EQ(rgba[3], 1.f);
    }
}

auto BringUp(Backend backend) {
    const auto mesh = Luminumbra::Core::ReadEnvironment("LUMINUMBRA_TEST_KIT_MESH");
    auto result = CreateHeadlessDevice(backend, mesh.value_or(""));
    if (mesh.has_value()) {
        CheckKit(result, *mesh);
        std::cout << result.backend << " GPU texture uploads=" << result.kit_textures
                  << " compressed=" << result.compressed_kit_textures << '\n';
    }
    return result;
}

TEST_F(RhiDeviceBringupGpu, GlDeviceCreatesHeadless) {
    if (Luminumbra::Core::ReadEnvironment("LUMINUMBRA_TEST_KIT_MESH").has_value()) {
        ASSERT_TRUE(s_context && s_context->ready());
    }
    if (s_context == nullptr || !s_context->ready()) {
        GTEST_SKIP() << "no headless GL context: "
                     << (s_context ? s_context->error() : "context not constructed");
    }
    const auto result = BringUp(Backend::Gl);
    ASSERT_TRUE(result.created) << "GL device not created: " << result.diagnostic;
    EXPECT_EQ(result.backend, "gl");
    EXPECT_FALSE(result.adapter.empty()) << "adapter description empty -> vacuous device";
}

TEST_F(RhiDeviceBringupGpu, VulkanDeviceCreatesHeadless) {
    // Vulkan creates its own instance/device; no GL context needed.
    const auto result = BringUp(Backend::Vulkan);
    ASSERT_TRUE(result.created) << "Vulkan device not created: " << result.diagnostic;
    EXPECT_EQ(result.backend, "vulkan");
    EXPECT_FALSE(result.adapter.empty()) << "adapter description empty -> vacuous device";
}

TEST_F(RhiDeviceBringupGpu, LuminRhiParsesSupportedBackends) {
    EXPECT_EQ(ParseRhiBackend("gl"), Backend::Gl);
    EXPECT_EQ(ParseRhiBackend("vulkan"), Backend::Vulkan);
}

} // namespace
