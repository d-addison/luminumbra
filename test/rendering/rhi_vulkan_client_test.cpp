// What the client needs on Vulkan around its passes: the window host, the loading screen,
// Dear ImGui, preview images, and state that OpenGL would have been asked for.
#include "luminumbra_client/app/BackendRestart.h"
#include "luminumbra_client/rendering/Camera.h"
#include "luminumbra_client/rendering/RenderResourceRegistry.h"
#include "luminumbra_common/core/Environment.h"
#include "rendering/rhi/ClientBackend.h"
#include "rendering/rhi/ImGuiOverlay.h"
#include "rendering/rhi/LoadingDraw.h"
#include "rendering/rhi/PassResources.h"
#include "rendering/rhi/PreviewImage.h"
#include "rendering/rhi/RasterState.h"
#include "rendering/rhi/ReadPixels.h"
#include "rendering/rhi/RhiBackend.h"
#include "rendering/rhi/WindowHost.h"
#include "rendering/rhi/diligent/FullscreenDevice.h"
#include "rendering/rhi/gl/CallGuard.h"
#include "vulkan_test_messages.h"

#include <glad/glad.h>
#include <gtest/gtest.h>
#include <imgui.h>

#include <GLFW/glfw3.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <optional>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
namespace Vk = Luminumbra::Rendering::Rhi::DiligentBackend;
using Texel = std::array<unsigned, 4>;

// Draws to a canvas in place of a window.
class RhiVulkanClientDraw : public testing::Test {
protected:
    static constexpr int wide = 64, high = 32;
    std::unique_ptr<Vk::DeviceVk> device;
    std::unique_ptr<Vk::FullscreenDevice> draws;
    std::optional<Rhi::DeviceScope> scope;
    Diligent::RefCntAutoPtr<Diligent::ITexture> canvas;

    void SetUp() override {
        auto made = VulkanTest::validated();
        device = std::move(made.device);
        ASSERT_TRUE(device) << VulkanTest::joined(made.snapshot);
        draws = std::make_unique<Vk::FullscreenDevice>(*device);
        canvas =
            device->create_target("client canvas", wide, high, Diligent::TEX_FORMAT_RGBA8_UNORM);
        ASSERT_TRUE(canvas);
        ASSERT_TRUE(draws->bind_window(*canvas, true));
        scope.emplace(*draws);
    }
    void TearDown() override {
        scope.reset();
        draws.reset();
        canvas.Release();
        VulkanTest::expect_clean(device);
    }

    // The lowest row comes first, as on OpenGL.
    std::vector<Texel> picture() {
        const auto raw = device->read(*canvas, 4);
        EXPECT_EQ(raw.size(), std::size_t{wide} * high * 4);
        std::vector<Texel> result(raw.size() / 4);
        for (std::size_t i = 0; i < raw.size(); ++i)
            result[i / 4][i % 4] = std::to_integer<unsigned>(raw[i]);
        return result;
    }
    static const Texel& at(const std::vector<Texel>& image, int x, int from_top) {
        return image[static_cast<std::size_t>((high - 1 - from_top) * wide + x)];
    }
};

TEST_F(RhiVulkanClientDraw, ClearsTheWindow) {
    draws->clear_window({1, 0, 0.2f, 1});
    for (const auto& texel : picture())
        ASSERT_EQ(texel, (Texel{255, 0, 51, 255}));
}

TEST_F(RhiVulkanClientDraw, DrawsTheLoadingScreen) {
    Rhi::LoadingDraw loading;
    ASSERT_TRUE(loading.startup(LUMINUMBRA_SOURCE_ROOT));
    const Camera camera(Vec3(0, 0, 45));
    const auto lit = [&] {
        const auto image = picture();
        return std::ranges::count_if(
            image, [](const auto& texel) { return texel[0] + texel[1] + texel[2] > 24; });
    };
    draws->clear_window({0, 0, 0, 1});
    ASSERT_TRUE(loading.upload({}));
    loading.draw(camera, 1.0f);
    EXPECT_EQ(lit(), 0);

    const std::array boxes{Rhi::LoadingInstance{Mat4(1.0f), Vec4(1, 1, 1, 1)}};
    ASSERT_TRUE(loading.upload(boxes));
    loading.draw(camera, 1.0f);
    const auto one = lit();
    EXPECT_GT(one, 40) << "the edges of the box are missing";
    EXPECT_LT(one, wide * high / 2) << "the box is not made of lines";

    // The second box lies beside the first, so both instances must have been read.
    const std::array pair{
        boxes[0], Rhi::LoadingInstance{glm::translate(Mat4(1.0f), Vec3(36, 0, 0)), Vec4(1)}};
    ASSERT_TRUE(loading.upload(pair));
    draws->clear_window({0, 0, 0, 1});
    loading.draw(camera, 1.0f);
    EXPECT_GT(lit(), one + 20);
}

TEST_F(RhiVulkanClientDraw, RefusesBrokenLines) {
    const std::array corners{Vec3(0), Vec3(1)};
    const std::array<u32, 2> beyond{0, 2};
    const std::array boxes{Rhi::LoadingInstance{Mat4(1.0f), Vec4(1)}};
    EXPECT_FALSE(draws->graphics().draw_lines({{}, corners, beyond, boxes}));
}

TEST_F(RhiVulkanClientDraw, DrawsImGui) {
    ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {float(wide), float(high)};
    io.DeltaTime = 1.0f / 60;
    // The two halves of this image differ.
    RenderResourceRegistry images;
    TextureDesc desc;
    desc.width = 2;
    desc.height = 1;
    desc.format = Rhi::StorageFormat::RGBA8Unorm;
    desc.min_filter = desc.mag_filter = Rhi::SamplerFilter::Nearest;
    const auto image = images.create_texture("borrowed", desc);
    ASSERT_TRUE(image);
    const auto texels = std::to_array<unsigned char>({0, 255, 0, 255, 0, 0, 255, 255});
    ASSERT_TRUE(
        Rhi::PassResources::current()->write(image, 0, 0, std::as_bytes(std::span(texels))));

    EXPECT_EQ(Rhi::ImGuiOverlay::current(), nullptr);
    ASSERT_TRUE(Rhi::ImGuiOverlay::start());
    EXPECT_FALSE(Rhi::ImGuiOverlay::start()) << "there is one already";
    auto& overlay = *Rhi::ImGuiOverlay::current();
    // The second frame reuses the font image of the first.
    for (int frame = 0; frame < 2; ++frame) {
        draws->clear_window({0, 0, 0, 1});
        overlay.new_frame();
        ImGui::NewFrame();
        auto* list = ImGui::GetBackgroundDrawList();
        list->AddRectFilled({4, 2}, {12, 10}, IM_COL32(255, 0, 0, 255));
        // Another image starts another command, further along in the indices.
        list->AddImage(static_cast<ImTextureID>(overlay.borrow(image)), {20, 2}, {40, 10});
        list->PushClipRect({44, 0}, {50, 32});
        list->AddRectFilled({40, 12}, {60, 20}, IM_COL32(255, 255, 255, 128));
        list->PopClipRect();
        ImGui::Render();
        overlay.render(*ImGui::GetDrawData());
        const auto seen = picture();
        EXPECT_EQ(at(seen, 8, 4), (Texel{255, 0, 0, 255}));
        EXPECT_EQ(at(seen, 8, 14), (Texel{0, 0, 0, 255})) << "upside down";
        EXPECT_EQ(at(seen, 24, 5), (Texel{0, 255, 0, 255}));
        EXPECT_EQ(at(seen, 36, 5), (Texel{0, 0, 255, 255}));
        EXPECT_EQ(at(seen, 42, 15), (Texel{0, 0, 0, 255})) << "outside of the clip rectangle";
        EXPECT_NEAR(at(seen, 47, 15)[0], 128, 1);
        EXPECT_EQ(at(seen, 52, 15), (Texel{0, 0, 0, 255})) << "outside of the clip rectangle";
    }
    Rhi::ImGuiOverlay::stop();
    EXPECT_EQ(Rhi::ImGuiOverlay::current(), nullptr);
    ImGui::DestroyContext();
}

TEST_F(RhiVulkanClientDraw, UploadsTheTerrainPreview) {
    Rhi::PreviewImage preview(Rhi::PreviewUse::TerrainSlice);
    ASSERT_TRUE(preview.ensure(3, 2));
    std::vector<unsigned char> rows(18);
    for (std::size_t i = 0; i < rows.size(); ++i)
        rows[i] = static_cast<unsigned char>(i * 10);
    ASSERT_TRUE(preview.upload_rgb(rows));
    EXPECT_FALSE(preview.upload_rgb(std::span(rows).first(9)));
    std::array<unsigned char, 24> stored{};
    ASSERT_TRUE(Rhi::PassResources::current()->read(
        preview.texture(), 0, std::as_writable_bytes(std::span(stored))));
    for (std::size_t i = 0; i < 6; ++i) {
        for (std::size_t c = 0; c < 3; ++c)
            EXPECT_EQ(stored[i * 4 + c], rows[i * 3 + c]);
        EXPECT_EQ(stored[i * 4 + 3], 255);
    }
}

TEST_F(RhiVulkanClientDraw, KeepsTheMenuBackdrop) {
    Rhi::PreviewImage backdrop(Rhi::PreviewUse::MenuBackdrop);
    ASSERT_TRUE(backdrop.ensure(wide, high));
    std::vector<unsigned char> pattern;
    for (int y = 0; y < high; ++y)
        for (int x = 0; x < wide; ++x)
            for (const int value : {x * 3, y * 7, 40, 255})
                pattern.push_back(static_cast<unsigned char>(value));
    const Diligent::TextureSubResData rows{pattern.data(), wide * 4ull};
    constexpr auto transition = Diligent::RESOURCE_STATE_TRANSITION_MODE_TRANSITION;
    device->context().UpdateTexture(
        canvas, 0, 0, Diligent::Box{0, wide, 0, high}, rows, transition, transition);
    const auto before = picture();
    backdrop.copy_backdrop(true);
    draws->clear_window({0, 0, 0, 1});
    EXPECT_NE(picture(), before);
    backdrop.copy_backdrop(false);
    EXPECT_EQ(picture(), before);
}

TEST_F(RhiVulkanClientDraw, CapturesTheWindow) {
    draws->clear_window({1, 0, 0.2f, 1});
    std::vector<unsigned char> rgb;
    ASSERT_TRUE(Rhi::read_backbuffer_rgb8(wide, high, rgb));
    ASSERT_EQ(rgb.size(), std::size_t{wide} * high * 3);
    for (std::size_t i = 0; i < rgb.size(); i += 3)
        ASSERT_EQ((std::array{rgb[i], rgb[i + 1], rgb[i + 2]}),
                  (std::array<unsigned char, 3>{255, 0, 51}));
    EXPECT_FALSE(Rhi::read_backbuffer_rgb8(wide, high / 2, rgb)) << "a window of another size";
    EXPECT_FALSE(Rhi::capture_error());
}

TEST_F(RhiVulkanClientDraw, CapturesRegionsOfImages) {
    RenderResourceRegistry images;
    const auto make = [&](const char* name, Rhi::StorageFormat format) {
        TextureDesc desc;
        desc.width = 3;
        desc.height = 2;
        desc.format = format;
        desc.min_filter = desc.mag_filter = Rhi::SamplerFilter::Nearest;
        return images.create_texture(name, desc);
    };
    const auto bytes = make("bytes", Rhi::StorageFormat::RGBA8Unorm);
    const auto floats = make("floats", Rhi::StorageFormat::RGBA16F);
    std::array<unsigned char, 24> stored{};
    for (std::size_t i = 0; i < stored.size(); ++i)
        stored[i] = static_cast<unsigned char>(i * 5);
    auto& device_images = *Rhi::PassResources::current();
    ASSERT_TRUE(device_images.write(bytes, 0, 0, std::as_bytes(std::span(stored))));
    std::array<float, 24> halves{};
    for (std::size_t i = 0; i < halves.size(); ++i)
        halves[i] = static_cast<float>(i) * 0.5f - 2;
    ASSERT_TRUE(device_images.write(floats, halves));

    // The right two columns of the upper row, then a row with a gap after it.
    std::array<unsigned char, 6> right{};
    const Rhi::TextureSlice source{images, bytes};
    ASSERT_TRUE(Rhi::read_pixels(source, {1, 1, {2, 1}}, Rhi::PixelFormat::RGB8, right));
    EXPECT_EQ(right, (std::array<unsigned char, 6>{80, 85, 90, 100, 105, 110}));
    std::array<unsigned char, 20> spaced{};
    ASSERT_TRUE(Rhi::read_pixels(source, {2, 0, {1, 2}, 4}, Rhi::PixelFormat::RGBA8, spaced));
    EXPECT_EQ(spaced[0], 40);
    EXPECT_EQ(spaced[4], 0) << "the gap belongs to the caller";
    EXPECT_EQ(spaced[16], 100);
    std::array<float, 3> color{};
    ASSERT_TRUE(Rhi::read_pixels(Rhi::TextureSlice{images, floats},
                                 {1, 0, {1, 1}},
                                 Rhi::PixelFormat::RGB32F,
                                 std::as_writable_bytes(std::span(color))));
    EXPECT_EQ(color, (std::array{0.0f, 0.5f, 1.0f}));
    std::vector<unsigned char> whole;
    ASSERT_TRUE(Rhi::read_texture_rgba8(source, whole));
    EXPECT_TRUE(std::ranges::equal(whole, stored));

    EXPECT_FALSE(Rhi::read_pixels(source, {2, 0, {2, 1}}, Rhi::PixelFormat::RGB8, right));
    EXPECT_FALSE(Rhi::read_pixels(source, {0, 0, {1, 1}}, Rhi::PixelFormat::Depth32F, right));
    EXPECT_FALSE(Rhi::read_pixels(source, {0, 0, {1, 1}}, Rhi::PixelFormat::RGBA32UI, spaced));
    EXPECT_FALSE(Rhi::read_pixels(
        Rhi::TextureSlice{images, bytes, 1}, {0, 0, {1, 1}}, Rhi::PixelFormat::RGB8, right));
    EXPECT_FALSE(Rhi::read_pixels(
        Rhi::TextureSlice{images, {}}, {0, 0, {1, 1}}, Rhi::PixelFormat::RGB8, right));
}

// Nobody answers for OpenGL here, so callers get what the engine sets at startup.
TEST_F(RhiVulkanClientDraw, KnowsItsStateWithoutOpenGl) {
    const auto state = Rhi::RasterState::QueryExternal();
    EXPECT_TRUE(state.valid());
    state.Restore();
}

// The whole way that the client takes, with a hidden window.
class RhiVulkanClientWindow : public testing::Test {
protected:
    Rhi::WindowHost host;
    GLFWwindow* window = nullptr;
    std::size_t said = 0;

    // The shaders compiled with the game, where this build makes them.
    static Rhi::VulkanOptions shipped() {
        Rhi::VulkanOptions options;
#ifdef LUMINUMBRA_VULKAN_MODULES
        options.modules = LUMINUMBRA_VULKAN_MODULES;
#endif
        return options;
    }
    static void ask_for_validation(const char* value) {
#ifdef _WIN32
        _putenv_s("LUMIN_GL_DEBUG", value);
#else
        setenv("LUMIN_GL_DEBUG", value, 1);
#endif
    }
    void SetUp() override {
        ask_for_validation("1");
        ASSERT_TRUE(host.initialize());
        window = host.create({.width = 96, .height = 64, .hidden = true, .opengl = false});
        ASSERT_NE(window, nullptr);
    }
    void TearDown() override {
        host.shutdown();
        ask_for_validation("");
        EXPECT_EQ(Rhi::ClientBackend::current(), nullptr);
        EXPECT_EQ(Rhi::current_device().capabilities().backend, Rhi::Backend::Gl);
        const auto messages = Vk::DeviceVk::recorded();
        EXPECT_TRUE(messages.empty()) << VulkanTest::joined(messages);
    }
};

TEST_F(RhiVulkanClientWindow, OpensDrawsAndCloses) {
    EXPECT_TRUE(Rhi::BackendRefusal(Rhi::Backend::Vulkan).empty());
    EXPECT_FALSE(host.load_graphics()) << "the window has no images yet";
    std::string error;
    auto backend = Rhi::open_vulkan_client(*window, error, shipped());
    ASSERT_TRUE(backend) << error;
    ASSERT_TRUE(host.attach(std::move(backend)));
    EXPECT_FALSE(host.attach(nullptr));
    EXPECT_TRUE(host.load_graphics());
    auto* client = Rhi::ClientBackend::current();
    ASSERT_NE(client, nullptr);
    EXPECT_EQ(Rhi::current_device().capabilities().backend, Rhi::Backend::Vulkan);
    EXPECT_TRUE(client->identity().inputs.version.starts_with("Vulkan 1."));
    EXPECT_FALSE(client->identity().inputs.renderer.empty());
    host.set_swap_interval(0);
    for (int frame = 0; frame < 4; ++frame) {
        host.begin_frame();
        host.clear({0.2f, 0.4f, 0.6f, 1});
        EXPECT_TRUE(host.present());
    }
    EXPECT_TRUE(client->loss().empty());
}

TEST_F(RhiVulkanClientWindow, RefusesToOpenWithoutTheShadersOfAPackagedGame) {
    std::string error;
    EXPECT_FALSE(Rhi::open_vulkan_client(
        *window, error, {.modules = "no/such/vulkan.modules", .require_modules = true}));
    EXPECT_NE(error.find("the compiled shaders cannot be used"), std::string::npos) << error;
    // OpenGL is still the device, so the game can go on with it.
    EXPECT_EQ(Rhi::current_device().capabilities().backend, Rhi::Backend::Gl);
}

TEST_F(RhiVulkanClientWindow, LosesTheDeviceOnRequest) {
    setenv("LUMIN_RHI_LOSE_AFTER", "2", 1);
    std::string error;
    auto backend = Rhi::open_vulkan_client(*window, error, shipped());
    unsetenv("LUMIN_RHI_LOSE_AFTER");
    ASSERT_TRUE(backend) << error;
    ASSERT_TRUE(host.attach(std::move(backend)));
    host.set_swap_interval(0);
    const auto show = [&] {
        host.begin_frame();
        return host.present();
    };
    EXPECT_TRUE(show());
    EXPECT_TRUE(Rhi::current_device().loss().empty());
    static_cast<void>(show());
    EXPECT_FALSE(Rhi::current_device().loss().empty());
    EXPECT_FALSE(show());
}

// Run only as the new process of the test below.
TEST(BackendRestart, DISABLED_IsTheNewProcess) {
    std::_Exit(Luminumbra::Core::ReadEnvironment("LUMIN_RHI") == "gl" ? 7 : 8);
}

TEST(BackendRestart, StartsTheSameProgramOnOpenGl) {
    const auto leave = [](bool lost) {
        std::string name = "test", which = "--gtest_filter=BackendRestart.DISABLED_*",
                    all = "--gtest_also_run_disabled_tests";
        char* const arguments[]{name.data(), which.data(), all.data()};
        setenv("LUMIN_RHI", "vulkan", 1);
        // A sharded run would leave the new process without its only test.
        unsetenv("GTEST_TOTAL_SHARDS");
        unsetenv("GTEST_SHARD_INDEX");
        {
            Luminumbra::Client::BackendRestart restart(3, arguments);
            if (lost)
                restart.request();
        }
        std::_Exit(9);
    };
    EXPECT_EXIT(leave(true), testing::ExitedWithCode(7), "");
    EXPECT_EXIT(leave(false), testing::ExitedWithCode(9), "");
}

TEST_F(RhiVulkanClientWindow, NamesCallsThatStillGoToOpenGl) {
    std::string error;
    ASSERT_TRUE(host.attach(Rhi::open_vulkan_client(*window, error, shipped()))) << error;
    ASSERT_NE(glHint, nullptr);
    glHint(GL_LINE_SMOOTH_HINT, GL_NICEST);
    const auto used = Rhi::Gl::CallGuard::used();
    EXPECT_NE(std::ranges::find(used, "glHint"), used.end());
}
} // namespace
