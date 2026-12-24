#include "pass_resource_probe.h"
#include "rendering/DiagnosticCapture.h"
#include "rendering/FrameHealth.h"
#include "rendering/FrameScan.h"
#include "rendering/PixelIo.h"
#include "rendering/RenderPipeline.h"
#include "rendering/WaterfallDetect.h"
#include "rendering/rhi/ReadPixels.h"
#include "rendering/rhi/gl/Resources.h"
#include "rhi_8_fixture.h"

#include <algorithm>
#include <array>
#include <sstream>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
using TestSupport::DiagnosticScene;

TEST(RhiMigration, ScaledReadbackPacking) {
    luminumbra_shieldrt::HiddenGlContext context("scan");
    ASSERT_TRUE(context.ready()) << context.error();
    RenderPipeline pipeline;
    constexpr unsigned width = 17, height = 11;
    ASSERT_TRUE(pipeline.startup(width, height, LUMINUMBRA_SOURCE_ROOT));
    DiagnosticScene scene;
    ASSERT_TRUE(scene.shader->IsValid()) << scene.shader->Diagnostic();
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glReadBuffer(GL_BACK);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    const auto off = ScanFrame(pipeline, width, height, {});
    ASSERT_TRUE(off.ok);
    EXPECT_EQ(off.mean_frame_luminance, 0.0);
    for (const bool scaled : {false, true}) {
        const std::string label = scaled ? "half" : "full";
        pipeline.set_render_scale(scaled ? .5f : 1.f);
        const auto& gb = pipeline.gbuffer();
        const auto w = pipeline.internal_width(), h = pipeline.internal_height();
        ASSERT_EQ(w < width && h < height, scaled);
        ASSERT_NE(gb.owner, nullptr);
        scene.draw(RenderProbe::Framebuffer(gb), w, h, *scene.shader);
        scene.draw(0, width, height, *scene.shader);
        const auto scan = ScanFrame(pipeline, width, height, {});
        ASSERT_TRUE(scan.ok);
        EXPECT_GT(scan.mean_frame_luminance, off.mean_frame_luminance);
        EXPECT_EQ(scan.materials.size(), scaled ? 0u : 2u);
        EXPECT_EQ(scan.water_pixels, scaled ? 0u : 3u * height);
        TestSupport::ScopedTempFile report("scan-", ".json");
        ASSERT_TRUE(WriteFrameScanReport(scan, report.Path()));
        scene.artifact(label + ".report", report.Path());

        std::vector<unsigned char> normal(w * h * 4u);
        ASSERT_TRUE(
            Rhi::read_pixels(Rhi::ColorAttachment{*gb.owner, gb.owner->fbo("gbuffer_fbo"), 1},
                             {0, 0, {w, h}},
                             Rhi::PixelFormat::RGBA8,
                             normal));
        EXPECT_EQ(normal[3], 200);
        EXPECT_EQ(normal.back(), 6);
        scene.capture.plane(
            label + ".normal", w, h, "rgba8", w * 4u, std::as_bytes(std::span(normal)));
        std::vector<unsigned char> rgb(width * height * 3u);
        constexpr Rhi::Extent output{width, height};
        ASSERT_TRUE(Rhi::read_pixels(
            Rhi::WindowBackBuffer{output}, {0, 0, output}, Rhi::PixelFormat::RGB8, rgb));
        scene.capture.plane(
            label + ".back", width, height, "rgb8", width * 3u, std::as_bytes(std::span(rgb)));
        // Leave room for the skipped row even if pack normalization regresses.
        std::vector<unsigned char> guarded(rgb.size() + width * 3u, 0x73);
        glPixelStorei(GL_PACK_SKIP_ROWS, 1);
        ASSERT_TRUE(Rhi::read_pixels(
            Rhi::WindowBackBuffer{output}, {0, 0, output}, Rhi::PixelFormat::RGB8, guarded));
        EXPECT_EQ(DiagnosticScene::state(GL_PACK_SKIP_ROWS), 1);
        glPixelStorei(GL_PACK_SKIP_ROWS, 0);
        EXPECT_TRUE(std::equal(rgb.begin(), rgb.end(), guarded.begin())) << "retained pack skip";
        EXPECT_EQ(guarded.back(), 0x73);
        const auto health = AnalyzeFrameHealth(width, height, rgb);
        ASSERT_TRUE(health.ok);
        EXPECT_FALSE(health.verdict.anomalous);
        EXPECT_GT(health.sky_band_mean_luminance, health.ground_band_mean_luminance);
        const auto verdict = FrameHealthToJson(health);
        scene.capture.plane(label + ".health",
                            static_cast<unsigned>(verdict.size()),
                            1,
                            "json",
                            verdict.size(),
                            std::as_bytes(std::span(verdict)));
        std::ostringstream ppm;
        ASSERT_TRUE(WritePixelBufferPpmStream(ppm, width, height, rgb));
        const auto bytes = ppm.str();
        ASSERT_TRUE(bytes.starts_with("P6\n17 11\n255\n"));
        ASSERT_EQ(bytes.size(), 13u + rgb.size());
        for (unsigned row = 0; row < height; ++row) {
            const auto top = 13u + row * width * 3u;
            const auto bottom = (height - 1u - row) * width * 3u;
            EXPECT_EQ(bytes.substr(top, width * 3u),
                      std::string(reinterpret_cast<const char*>(rgb.data() + bottom), width * 3u));
        }
        scene.capture.plane(label + ".ppm",
                            static_cast<unsigned>(bytes.size()),
                            1,
                            "ppm",
                            bytes.size(),
                            std::as_bytes(std::span(bytes)));
    }
    const std::array flags{ClassifyWaterfallSheet(12, 10, 1, 1, true, 12),
                           ClassifyWaterfallSheet(12, 10, 1, 0, true, 12),
                           ClassifyWaterfallSheet(12, 10, 0, 0, false),
                           ClassifyWaterfallSheet(12, 10, 1, 0, false)};
    scene.capture.plane("survey", 4, 1, "u32", sizeof(flags), std::as_bytes(std::span(flags)));
    EXPECT_EQ(DiagnosticScene::state(GL_READ_FRAMEBUFFER_BINDING), 0);
    EXPECT_EQ(DiagnosticScene::state(GL_READ_BUFFER), GL_BACK);
    EXPECT_EQ(DiagnosticScene::state(GL_PACK_ALIGNMENT), 1);
    scene.capture.finish(scene.draws, 0, "window/back/tight", glGetError());
}

TEST(RhiMigration, ScanResizeRefreshesGenerations) {
    luminumbra_shieldrt::HiddenGlContext context("scan-resize");
    ASSERT_TRUE(context.ready()) << context.error();
    RenderPipeline pipeline;
    ASSERT_TRUE(pipeline.startup(17, 11, LUMINUMBRA_SOURCE_ROOT));
    for (const float scale : {.5f, 1.f}) {
        const auto previous = pipeline.gbuffer();
        pipeline.set_render_scale(scale);
        const auto& current = pipeline.gbuffer();
        ASSERT_NE(current.owner, nullptr);
        EXPECT_FALSE(current.owner->valid(previous.target));
        EXPECT_TRUE(current.owner->valid(current.target));
        for (std::size_t i = 0; i < current.images.size(); ++i) {
            if (previous.images[i]) {
                EXPECT_FALSE(current.owner->valid(previous.images[i]));
                EXPECT_TRUE(current.owner->valid(current.images[i])) << i;
            }
        }
    }
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RhiMigration, SliceLayoutAndRejections) {
    luminumbra_shieldrt::HiddenGlContext context("slices");
    ASSERT_TRUE(context.ready()) << context.error();
    using Rhi::PixelFormat;
    using Rhi::TextureSlice;
    using Rhi::Gl::Resources;
    RenderResourceRegistry registry;
    GLuint array = 0, depth = 0, empty = 0, pbo = 0;
    glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &array);
    glTextureStorage3D(array, 2, GL_RGBA32UI, 8, 6, 2);
    constexpr std::array<GLuint, 4> id{0x01020304, 7, 12, 257};
    glClearTexSubImage(array, 1, 1, 1, 1, 3, 2, 1, GL_RGBA_INTEGER, GL_UNSIGNED_INT, id.data());
    const auto handle =
        Resources::import_texture(registry, "ids", array, Rhi::ViewDimension::Array2D);
    const TextureSlice slice{registry, handle, 1, 1};
    glCreateTextures(GL_TEXTURE_2D, 1, &empty);
    glCreateTextures(GL_TEXTURE_2D, 1, &depth);
    glTextureStorage2D(depth, 1, GL_DEPTH_COMPONENT32F, 4, 3);
    constexpr float z = .375f;
    glClearTexImage(depth, 0, GL_DEPTH_COMPONENT, GL_FLOAT, &z);
    glCreateBuffers(1, &pbo);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 8);
    glPixelStorei(GL_PACK_ROW_LENGTH, 11);
    glPixelStorei(GL_PACK_IMAGE_HEIGHT, 7);
    glPixelStorei(GL_PACK_SKIP_PIXELS, 2);
    glPixelStorei(GL_PACK_SKIP_ROWS, 3);
    glPixelStorei(GL_PACK_SKIP_IMAGES, 1);
    glPixelStorei(GL_PACK_SWAP_BYTES, 1);
    glPixelStorei(GL_PACK_LSB_FIRST, 1);
    constexpr Rhi::PixelRegion area{1, 1, {3, 2}, 5};
    constexpr auto integer = PixelFormat::RGBA32UI;
    std::array<DiagnosticId, 8> ids{};
    auto bytes = std::as_writable_bytes(std::span(ids));
    ASSERT_TRUE(Rhi::read_pixels(slice, area, integer, bytes));
    for (std::size_t i = 0; i < ids.size(); ++i)
        EXPECT_EQ(ids[i], i == 3 || i == 4 ? DiagnosticId{} : id);
    std::array<float, 8> depths{};
    ASSERT_TRUE(Rhi::read_pixels(
        TextureSlice{registry, Resources::import_texture(registry, "depth", depth)},
        area,
        PixelFormat::Depth32F,
        std::as_writable_bytes(std::span(depths))));
    EXPECT_EQ(depths, std::to_array<float>({z, z, z, 0, 0, z, z, z}));
    EXPECT_EQ(DiagnosticScene::state(GL_PIXEL_PACK_BUFFER_BINDING), static_cast<GLint>(pbo));
    EXPECT_EQ(DiagnosticScene::state(GL_PACK_ALIGNMENT), 8);
    EXPECT_EQ(DiagnosticScene::state(GL_PACK_ROW_LENGTH), 11);
    EXPECT_EQ(DiagnosticScene::state(GL_PACK_IMAGE_HEIGHT), 7);
    EXPECT_EQ(DiagnosticScene::state(GL_PACK_SKIP_PIXELS), 2);
    EXPECT_EQ(DiagnosticScene::state(GL_PACK_SKIP_ROWS), 3);
    EXPECT_EQ(DiagnosticScene::state(GL_PACK_SKIP_IMAGES), 1);
    EXPECT_EQ(DiagnosticScene::state(GL_PACK_SWAP_BYTES), 1);
    EXPECT_EQ(DiagnosticScene::state(GL_PACK_LSB_FIRST), 1);

    std::ranges::fill(bytes, std::byte{0x73});
    const auto sentinel = ids;
    EXPECT_FALSE(Rhi::read_pixels(slice, area, integer, bytes.first(bytes.size() - 1)));
    EXPECT_FALSE(Rhi::read_pixels(slice, {1, 1, {3, 2}, 2}, integer, bytes));
    EXPECT_FALSE(Rhi::read_pixels(slice, {1, 1, {3, 2}, ~0u}, integer, bytes));
    EXPECT_FALSE(Rhi::read_pixels(slice, {~0u, 1, {3, 2}}, integer, bytes));
    EXPECT_FALSE(Rhi::read_pixels(slice, {0, 0, {~0u, ~0u}}, integer, bytes));
    EXPECT_FALSE(Rhi::read_pixels(slice, area, PixelFormat::RGB32F, bytes));
    EXPECT_FALSE(Rhi::read_pixels(TextureSlice{registry, handle, 1, 2}, area, integer, bytes));
    EXPECT_FALSE(Rhi::read_pixels(TextureSlice{registry, handle, 2, 0}, area, integer, bytes));
    EXPECT_FALSE(Rhi::read_pixels(TextureSlice{registry, handle, ~0u, 0}, area, integer, bytes));
    RenderResourceRegistry foreign;
    EXPECT_FALSE(Rhi::read_pixels(TextureSlice{foreign, handle}, area, integer, bytes));
    const auto wrong_view = Resources::import_texture(registry, "2d", array);
    EXPECT_FALSE(Rhi::read_pixels(TextureSlice{registry, wrong_view, 1, 1}, area, integer, bytes));
    const auto missing = Resources::import_texture(registry, "ids", empty);
    EXPECT_FALSE(
        Rhi::read_pixels(TextureSlice{registry, missing}, area, PixelFormat::RGBA8, bytes));
    EXPECT_FALSE(Rhi::read_pixels(slice, area, integer, bytes));
    EXPECT_EQ(ids, sentinel);
    glDeleteBuffers(1, &pbo);
    glDeleteTextures(1, &empty);
    glDeleteTextures(1, &depth);
    glDeleteTextures(1, &array);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}
} // namespace
