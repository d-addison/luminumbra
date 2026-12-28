#include "rendering/rhi/diligent/Window.h"
#include "vulkan_test_messages.h"

#include <gtest/gtest.h>

#include <GLFW/glfw3.h>

#include <array>
#include <chrono>
#include <thread>

// A real window on a real Vulkan swap chain. It stays hidden, so no display shows it.
namespace {
using namespace Luminumbra::Rendering;
namespace Vk = Luminumbra::Rendering::Rhi::DiligentBackend;
using VulkanTest::joined;

class RhiVulkanWindow : public testing::Test {
protected:
    GLFWwindow* window = nullptr;
    std::unique_ptr<Vk::DeviceVk> device;
    std::unique_ptr<Vk::Window> shown;

    void SetUp() override {
        ASSERT_TRUE(glfwInit());
        glfwDefaultWindowHints();
        glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        window = glfwCreateWindow(160, 90, "vulkan window", nullptr, nullptr);
        ASSERT_NE(window, nullptr);
        auto made = VulkanTest::validated();
        device = std::move(made.device);
        ASSERT_TRUE(device) << joined(made.snapshot);
        std::string error;
        shown = Vk::Window::open(*device, native(), size(), error);
        ASSERT_TRUE(shown) << error;
    }
    void TearDown() override {
        shown.reset();
        VulkanTest::expect_clean(device);
        if (window)
            glfwDestroyWindow(window);
        glfwTerminate();
    }

    Diligent::NativeWindow native() const {
        Diligent::NativeWindow result;
        EXPECT_TRUE(Vk::native_window(*window, result));
        return result;
    }
    Rhi::Extent size() const {
        int width = 0, height = 0;
        glfwGetFramebufferSize(window, &width, &height);
        return {static_cast<unsigned>(width), static_cast<unsigned>(height)};
    }

    // Each pixel tells its column and its row, counted from the bottom.
    void paint() {
        auto& canvas = shown->canvas();
        const auto& desc = canvas.GetDesc();
        std::vector<std::uint8_t> texels;
        for (unsigned y = 0; y < desc.Height; ++y)
            for (unsigned x = 0; x < desc.Width; ++x)
                for (const unsigned value : {x, y, 7u, 128u})
                    texels.push_back(static_cast<std::uint8_t>(value));
        const Diligent::TextureSubResData rows{texels.data(), desc.Width * 4ull};
        constexpr auto transition = Diligent::RESOURCE_STATE_TRANSITION_MODE_TRANSITION;
        device->context().UpdateTexture(&canvas,
                                        0,
                                        0,
                                        Diligent::Box{0, desc.Width, 0, desc.Height},
                                        rows,
                                        transition,
                                        transition);
    }

    void expect_picture() {
        auto* image = shown->compose();
        ASSERT_NE(image, nullptr);
        const auto desc = image->GetDesc();
        ASSERT_EQ(desc.Width, size().width);
        ASSERT_EQ(desc.Height, size().height);
        const bool swapped = desc.Format == Diligent::TEX_FORMAT_BGRA8_UNORM;
        const auto pixels = device->read(*image, 4);
        ASSERT_EQ(pixels.size(), std::size_t{desc.Width} * desc.Height * 4);
        std::size_t wrong = 0;
        for (unsigned y = 0; y < desc.Height; ++y)
            for (unsigned x = 0; x < desc.Width; ++x) {
                const auto* pixel = &pixels[(std::size_t{y} * desc.Width + x) * 4];
                const std::array<unsigned, 4> expected{x, desc.Height - 1 - y, 7, 255};
                for (unsigned c = 0; c < 4; ++c) {
                    const unsigned from = swapped && c < 3 ? 2 - c : c;
                    wrong += std::to_integer<unsigned>(pixel[from]) != expected[c];
                }
            }
        EXPECT_EQ(wrong, 0u) << "the window does not show the canvas the right way up";
    }
};

TEST_F(RhiVulkanWindow, ShowsTheCanvasTheRightWayUp) {
    paint();
    expect_picture();
    // More frames than the swap chain has images, with and without waiting.
    for (int frame = 0; frame < 8; ++frame)
        EXPECT_TRUE(shown->present(frame % 2 == 0));
    expect_picture();
}

TEST_F(RhiVulkanWindow, FollowsTheSizeOfTheWindow) {
    paint();
    EXPECT_TRUE(shown->present(false));
    glfwSetWindowSize(window, 200, 120);
    // X11 answers later.
    for (int wait = 0; wait < 100 && (size().width != 200 || size().height != 120); ++wait) {
        glfwPollEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ASSERT_EQ(size().width, 200u);
    ASSERT_TRUE(shown->resize(size()));
    EXPECT_EQ(shown->canvas().GetDesc().Width, 200u);
    EXPECT_EQ(shown->canvas().GetDesc().Height, 120u);
    paint();
    expect_picture();
    EXPECT_TRUE(shown->present(true));
}

TEST_F(RhiVulkanWindow, WaitsWhileMinimized) {
    paint();
    const auto* before = &shown->canvas();
    EXPECT_TRUE(shown->resize({0, 0}));
    EXPECT_TRUE(shown->minimized());
    EXPECT_FALSE(shown->present(true));
    EXPECT_EQ(shown->compose(), nullptr);
    EXPECT_EQ(&shown->canvas(), before) << "the picture was thrown away";
    EXPECT_TRUE(shown->resize(size()));
    EXPECT_FALSE(shown->minimized());
    expect_picture();
    EXPECT_TRUE(shown->present(true));
}

TEST_F(RhiVulkanWindow, ShowsNothingOnALostDevice) {
    paint();
    ASSERT_TRUE(shown->present(false));
    device->lose("removed by the test");
    EXPECT_FALSE(shown->present(true));
    EXPECT_EQ(shown->compose(), nullptr);
    EXPECT_FALSE(shown->resize(size()));
}

TEST_F(RhiVulkanWindow, RefusesAWindowWithoutASize) {
    std::string error;
    EXPECT_FALSE(Vk::Window::open(*device, native(), {0, 90}, error));
    EXPECT_EQ(error, "the window has no size yet");
}
} // namespace
