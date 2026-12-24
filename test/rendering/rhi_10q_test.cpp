#include "core/RuntimeScenarioHarness.h"
#include "pass_resource_probe.h"
#include "rendering/GBufferTargets.h"
#include "rendering/rhi/ReadPixels.h"
#include "rhi_8_fixture.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <vector>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Client::ScenarioHarness;
using namespace Luminumbra::Rendering;
using TestSupport::DiagnosticScene;

TEST(RhiMigration, QaCaptureRegions) {
    luminumbra_shieldrt::HiddenGlContext context("qa-capture");
    ASSERT_TRUE(context.ready()) << context.error();
    DiagnosticScene scene;
    ASSERT_TRUE(scene.shader->IsValid()) << scene.shader->Diagnostic();
    constexpr int width = 17, height = 12;
    constexpr Rhi::Extent extent{width, height};
    RenderResourceRegistry resources;
    GBuffer gb;
    CreateGBufferTargets(gb, resources, width, height);
    ASSERT_NE(RenderProbe::Framebuffer(gb), 0u);
    glBindFramebuffer(GL_FRAMEBUFFER, RenderProbe::Framebuffer(gb));
    glClearDepth(1.0);
    glClearColor(1, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glClearDepth(0.0);
    glClearColor(0, 0, 1, 1);
    Rhi::clear_capture_frame();
    ASSERT_FALSE(Rhi::capture_error());
    std::array<unsigned char, 4> clear_color{};
    float clear_depth = 1.0f;
    glReadBuffer(GL_COLOR_ATTACHMENT1);
    glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, clear_color.data());
    glReadPixels(0, 0, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &clear_depth);
    EXPECT_EQ(clear_color, (std::array<unsigned char, 4>{0, 0, 255, 255}));
    EXPECT_EQ(clear_depth, 0.0f);
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    glPixelStorei(GL_PACK_ALIGNMENT, 3);
    EXPECT_TRUE(Rhi::capture_error());
    EXPECT_FALSE(Rhi::capture_error());
    scene.draw(RenderProbe::Framebuffer(gb), width, height, *scene.shader);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    std::vector<float> depth(width * height);
    glReadPixels(0, 0, width, height, GL_DEPTH_COMPONENT, GL_FLOAT, depth.data());
    ASSERT_NE(depth.front(), depth.back());
    std::vector<unsigned char> rgba(width * height * 4);
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDrawBuffer(GL_FRONT);
    glClearColor(0, 1, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glReadBuffer(GL_FRONT);
    std::vector<unsigned char> front(width * height * 3);
    glReadPixels(0, 0, width, height, GL_RGB, GL_UNSIGNED_BYTE, front.data());
    glDrawBuffer(GL_BACK);
    scene.draw(0, width, height, *scene.shader);
    // The water ROI is [3,14) x [2,9) in bottom-first storage. Paint opposite
    // corners and distinct samples just outside both vertical boundaries.
    glEnable(GL_SCISSOR_TEST);
    const auto water = [](int x, int y, float blue) {
        glScissor(x, y, 1, 1);
        glClearColor(0, 0.5f, blue, 1);
        glClear(GL_COLOR_BUFFER_BIT);
    };
    water(3, 2, 0.5f);
    water(13, 8, 0.75f);
    water(4, 1, 0.625f);
    water(5, 9, 0.625f);
    glDisable(GL_SCISSOR_TEST);
    glReadBuffer(GL_BACK);
    std::vector<unsigned char> back(front.size());
    glReadPixels(0, 0, width, height, GL_RGB, GL_UNSIGNED_BYTE, back.data());
    ASSERT_NE(front, back);
    glReadBuffer(GL_FRONT);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, RenderProbe::Framebuffer(gb));
    GLuint pack = 0;
    glCreateBuffers(1, &pack);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, pack);
    glPixelStorei(GL_PACK_ALIGNMENT, 8);
    glPixelStorei(GL_PACK_ROW_LENGTH, 23);
    glPixelStorei(GL_PACK_SKIP_ROWS, 2);
    ASSERT_EQ(glGetError(), GL_NO_ERROR);

    std::vector<float> captured_depth(depth.size());
    ASSERT_TRUE(Rhi::read_capture_depth(gb, extent, captured_depth));
    EXPECT_EQ(captured_depth, depth);
    const auto mask = BuildSkyPixelMask(captured_depth, width, height);
    ASSERT_TRUE(mask.valid_for(width, height));
    std::vector<unsigned char> rgb;
    EXPECT_FALSE(Rhi::read_backbuffer_rgb8(0, height, rgb));
    EXPECT_FALSE(Rhi::read_backbuffer_rgb8(width, -1, rgb));
    EXPECT_FALSE(Rhi::read_backbuffer_rgb8(8192, 8193, rgb));
    EXPECT_TRUE(rgb.empty());
    ASSERT_TRUE(Rhi::read_backbuffer_rgb8(width, height, rgb));
    ASSERT_EQ(rgb, back);
    std::array<unsigned char, 5 * 3 * 3> crop{};
    ASSERT_TRUE(Rhi::read_pixels(
        Rhi::WindowBackBuffer{extent}, {2, 1, {5, 3}}, Rhi::PixelFormat::RGB8, crop));
    for (int row = 0; row < 3; ++row) {
        const auto start = back.begin() + ((row + 1) * width + 2) * 3;
        EXPECT_TRUE(std::equal(start, start + 15, crop.begin() + row * 15));
    }
    const auto sample = SampleBackbufferWaterLuminance(mask, width, height, 2.5);
    ASSERT_TRUE(sample.has_value());
    if (!sample)
        return;
    EXPECT_EQ(sample->water_pixels, 2u);
    const auto luminance = [&](int x, int y) {
        const auto offset = static_cast<std::size_t>((y * width + x) * 3);
        return 0.299 * back[offset] + 0.587 * back[offset + 1] + 0.114 * back[offset + 2];
    };
    EXPECT_DOUBLE_EQ(sample->water_mean_luminance, (luminance(3, 2) + luminance(13, 8)) / 2);
    EXPECT_EQ(sample->elapsed_seconds, 2.5);

    const Rhi::TextureSlice texture{resources, gb.images[1]};
    std::vector<unsigned char> texels;
    const auto missing = SampleCausticsTextureDelta({resources, {}}, texels);
    ASSERT_TRUE(missing.has_value());
    if (!missing)
        return;
    EXPECT_EQ(*missing, -1.0);
    EXPECT_TRUE(texels.empty());
    const auto initial = SampleCausticsTextureDelta(texture, texels);
    ASSERT_TRUE(initial.has_value());
    if (!initial)
        return;
    EXPECT_EQ(*initial, -1.0);
    ASSERT_EQ(texels, rgba);
    scene.capture.plane(
        "caustics", width, height, "rgba8", width * 4, std::as_bytes(std::span(texels)));
    ASSERT_EQ(texels.front(), 0);
    texels.front() = 255;
    const auto delta = SampleCausticsTextureDelta(texture, texels);
    ASSERT_TRUE(delta.has_value());
    if (!delta)
        return;
    EXPECT_DOUBLE_EQ(*delta, 255.0 / static_cast<double>(rgba.size()));
    ASSERT_EQ(texels, rgba);

    TestSupport::ScopedTempFile image("qa-", ".ppm");
    ScreenshotPixelStats stats;
    ASSERT_TRUE(WriteBackbufferPpm(image.Path(), width, height, &stats, nullptr, &mask));
    EXPECT_EQ(stats.roi_pixels, 77u);
    EXPECT_EQ(stats.water_like_pixels, 2u);
    std::ifstream file(image.Path(), std::ios::binary);
    ASSERT_TRUE(file);
    const std::string ppm{std::istreambuf_iterator<char>(file), {}};
    std::string flipped = "P6\n17 12\n255\n";
    for (int row = height - 1; row >= 0; --row)
        flipped.append(reinterpret_cast<const char*>(back.data() + row * width * 3), width * 3);
    EXPECT_EQ(ppm, flipped);

    TestSupport::ScopedTempFile refused("refused-", ".ppm");
    stats.width = -1;
    glPixelStorei(GL_PACK_ALIGNMENT, 3);
    EXPECT_FALSE(WriteBackbufferPpm(refused.Path(), width, height, &stats, nullptr, &mask));
    EXPECT_FALSE(std::filesystem::exists(refused.Path()));
    EXPECT_EQ(stats.width, -1);
    glPixelStorei(GL_PACK_ALIGNMENT, 3);
    EXPECT_FALSE(SampleBackbufferWaterLuminance(mask, width, height, 3.5).has_value());
    texels.front() = 255;
    glPixelStorei(GL_PACK_ALIGNMENT, 3);
    EXPECT_FALSE(SampleCausticsTextureDelta(texture, texels).has_value());
    ASSERT_EQ(texels.size(), rgba.size());
    EXPECT_EQ(texels.front(), 255);
    EXPECT_EQ(DiagnosticScene::state(GL_PIXEL_PACK_BUFFER_BINDING), static_cast<GLint>(pack));
    EXPECT_EQ(DiagnosticScene::state(GL_PACK_ALIGNMENT), 8);
    EXPECT_EQ(DiagnosticScene::state(GL_PACK_ROW_LENGTH), 23);
    EXPECT_EQ(DiagnosticScene::state(GL_PACK_SKIP_ROWS), 2);
    EXPECT_EQ(DiagnosticScene::state(GL_READ_FRAMEBUFFER_BINDING),
              static_cast<GLint>(RenderProbe::Framebuffer(gb)));
    EXPECT_EQ(DiagnosticScene::state(GL_READ_BUFFER), GL_COLOR_ATTACHMENT1);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    EXPECT_EQ(DiagnosticScene::state(GL_READ_BUFFER), GL_FRONT);
    glDeleteBuffers(1, &pack);
    DestroyGBufferTargets(gb, resources);
    EXPECT_FALSE(SampleCausticsTextureDelta(texture, texels).has_value());
    ASSERT_EQ(texels.size(), rgba.size());
    EXPECT_EQ(texels.front(), 255);

    scene.capture.plane("depth",
                        width,
                        height,
                        "depth32f",
                        width * sizeof(float),
                        std::as_bytes(std::span(captured_depth)));
    scene.capture.plane("back", width, height, "rgb8", width * 3, std::as_bytes(std::span(rgb)));
    scene.capture.plane("crop", 5, 3, "rgb8", 15, std::as_bytes(std::span(crop)));
    scene.artifact("screenshot", image.Path());
    scene.capture.finish(scene.draws, 0, "window/front/restored", glGetError());
}
} // namespace
