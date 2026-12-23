#include "pass_resource_probe.h"
#include "rendering/DiagnosticReadback.h"
#include "rendering/RenderResourceRegistry.h"
#include "rhi_8_fixture.h"

#include <algorithm>
#include <array>
#include <nlohmann/json.hpp>
#include <utility>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
using TestSupport::DiagnosticScene;

constexpr DiagnosticExtent extent{11, 7};
constexpr auto count = extent.width * extent.height;
constexpr DiagnosticCaptureOptions enabled{true, std::array{2u, 1u}};
constexpr DiagnosticSubmission opaque{.mesh_path = "models/opaque.lmesh",
                                      .shader_variant = "deferred",
                                      .lod = 3,
                                      .provenance = DiagnosticProvenance::Mesh};

struct BundleDestination {
    TestSupport::ScopedTempFile path{"bundle-", ".ppm"};
    DiagnosticBundleFrame frame{.extent = extent,
                                .frame = 42,
                                .view = {},
                                .projection = {},
                                .identity_complete = true,
                                .capture_filename = "file.ppm",
                                .manifest_filename = "file.manifest.json"};
    BundleDestination() {
        std::ofstream(path.Path()) << "completed image";
        std::ofstream(path.Path().parent_path() / frame.manifest_filename)
            << nlohmann::json{{"schema", 1},
                              {"status", "complete"},
                              {"resolution", {{"width", extent.width}, {"height", extent.height}}},
                              {"camera", {{"view", frame.view}, {"projection", frame.projection}}}};
    }
    void expect_unpublished() const {
        unsigned files = 0;
        for (const auto& file : std::filesystem::directory_iterator(path.Path().parent_path())) {
            EXPECT_TRUE(file.path() == path.Path() ||
                        file.path().filename() == frame.manifest_filename)
                << file.path().filename();
            ++files;
        }
        EXPECT_EQ(files, 2u);
    }
    void record(DiagnosticScene& scene, const std::string& label) const {
        for (const auto* suffix : {".albedo.pfm",
                                   ".normal.pfm",
                                   ".depth.pfm",
                                   ".material.pfm",
                                   ".ids.bin",
                                   ".draws.json",
                                   ".probe-2-1.json",
                                   ".diagnostics.json"})
            scene.artifact(label + suffix, path.Path().string() + suffix);
    }
};

// Exercise the actual adapter with a one-pixel-short span during publication.
// The first pass has already admitted the source and the payloads are reserved.
struct ShortIds final : DiagnosticBundleSource {
    DiagnosticBundleSource& source;
    unsigned reads = 0;
    explicit ShortIds(DiagnosticBundleSource& inner)
        : source(inner) {}
    bool read_aov(DiagnosticAov aov, std::span<float> values) override {
        return source.read_aov(aov, values);
    }
    bool read_ids(std::span<DiagnosticId> ids) override {
        return source.read_ids(++reads == 2 ? ids.first(ids.size() - 1) : ids);
    }
};

struct FailLastMaterial {
    static inline PFNGLREADPIXELSPROC read;
    static inline unsigned rows;
    static void APIENTRY pixels(
        GLint x, GLint y, GLsizei width, GLsizei height, GLenum format, GLenum type, void* output) {
        // Normal and material each use one row at a time, twice per bundle.
        if (format == GL_RGBA && type == GL_UNSIGNED_BYTE && ++rows == 4u * extent.height)
            width = -1;
        read(x, y, width, height, format, type, output);
    }
    FailLastMaterial() {
        rows = 0;
        read = std::exchange(glReadPixels, pixels);
    }
    ~FailLastMaterial() {
        glReadPixels = read;
    }
};

TEST(RhiMigration, BundleShortPlane) {
    luminumbra_shieldrt::HiddenGlContext context("bundle");
    ASSERT_TRUE(context.ready()) << context.error();
    DiagnosticScene scene;
    ASSERT_TRUE(scene.shader->IsValid()) << scene.shader->Diagnostic();
    RenderResourceRegistry resources;
    GBuffer gb;
    CreateGBufferTargets(gb, resources, extent.width, extent.height);
    DiagnosticTargets targets;
    DiagnosticDrawTable table;
    {
        GBufferDiagnosticCapture capture(targets, table);
        ASSERT_TRUE(capture.attach(gb, extent));
        auto* variant = capture.variant(scene.shader.get(), false);
        ASSERT_NE(variant, scene.shader.get());
        capture.write(*variant, opaque);
        scene.draw(RenderProbe::Framebuffer(gb), extent.width, extent.height, *variant);
        capture.detach();
        ASSERT_TRUE(capture.complete());
    }
    glNamedFramebufferReadBuffer(RenderProbe::Framebuffer(gb), GL_COLOR_ATTACHMENT3);
    glNamedFramebufferReadBuffer(targets.framebuffer(), GL_NONE);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glReadBuffer(GL_FRONT);
    GLuint pbo = 0;
    glCreateBuffers(1, &pbo);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, pbo);
    constexpr auto keys = std::to_array<GLenum>({GL_PACK_ALIGNMENT,
                                                 GL_PACK_ROW_LENGTH,
                                                 GL_PACK_SKIP_ROWS,
                                                 GL_PACK_SKIP_PIXELS,
                                                 GL_PACK_SWAP_BYTES,
                                                 GL_PACK_LSB_FIRST,
                                                 GL_PACK_IMAGE_HEIGHT,
                                                 GL_PACK_SKIP_IMAGES});
    constexpr auto values = std::to_array<GLint>({8, 19, 1, 3, 1, 1, 17, 5});
    for (std::size_t i = 0; i < keys.size(); ++i)
        glPixelStorei(keys[i], values[i]);
    const auto restored = [&] {
        EXPECT_EQ(DiagnosticScene::state(GL_READ_FRAMEBUFFER_BINDING), 0);
        EXPECT_EQ(DiagnosticScene::state(GL_READ_BUFFER), GL_FRONT);
        EXPECT_EQ(DiagnosticScene::state(GL_PIXEL_PACK_BUFFER_BINDING), static_cast<GLint>(pbo));
        for (std::size_t i = 0; i < keys.size(); ++i)
            EXPECT_EQ(DiagnosticScene::state(keys[i]), values[i]);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, RenderProbe::Framebuffer(gb));
        EXPECT_EQ(DiagnosticScene::state(GL_READ_BUFFER), GL_COLOR_ATTACHMENT3);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, targets.framebuffer());
        EXPECT_EQ(DiagnosticScene::state(GL_READ_BUFFER), GL_NONE);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };
    DiagnosticGlSource source(gb, targets, extent);
    const auto plane = [&](DiagnosticAov aov, const char* name, unsigned channels) {
        std::vector<float> samples(count * channels);
        ASSERT_TRUE(source.read_aov(aov, samples));
        EXPECT_NE(samples.front(), samples.back());
        scene.capture.plane(name,
                            extent.width,
                            extent.height,
                            channels == 3 ? "rgb32f" : "r32f",
                            extent.width * channels * sizeof(float),
                            std::as_bytes(std::span(samples)));
    };
    plane(DiagnosticAov::Albedo, "albedo", 3);
    plane(DiagnosticAov::Normal, "normal", 3);
    plane(DiagnosticAov::Depth, "depth", 1);
    plane(DiagnosticAov::Material, "material", 1);
    std::array<DiagnosticId, count> ids{};
    ASSERT_TRUE(source.read_ids(ids));
    ASSERT_NE(table.resolve(1), nullptr);
    EXPECT_TRUE(std::ranges::all_of(ids, [&](const auto& id) { return id == *table.resolve(1); }));
    scene.capture.plane("ids",
                        extent.width,
                        extent.height,
                        "rgba32ui",
                        extent.width * sizeof(DiagnosticId),
                        std::as_bytes(std::span(ids)));
    restored();
    {
        BundleDestination short_plane;
        ShortIds short_source(source);
        EXPECT_FALSE(WriteDiagnosticBundle(
            short_plane.path.Path(), enabled, short_plane.frame, table, short_source));
        EXPECT_EQ(short_source.reads, 2u);
        short_plane.expect_unpublished();
        restored();
    }
    {
        DiagnosticId unsupported{};
        ASSERT_TRUE(table.submit({.mesh_path = "",
                                  .shader_variant = "unsupported_forward",
                                  .pass = DiagnosticPass::Forward,
                                  .provenance = DiagnosticProvenance::Unsupported},
                                 unsupported));
        BundleDestination partial;
        ASSERT_TRUE(
            WriteDiagnosticBundle(partial.path.Path(), enabled, partial.frame, table, source));
        partial.record(scene, "partial");
        const auto metadata = nlohmann::json::parse(
            std::ifstream(partial.path.Path().string() + ".diagnostics.json"));
        EXPECT_EQ(metadata.at("coverage_complete"), false);
        EXPECT_EQ(metadata.at("unsupported_producers").at(0).at("id"), unsupported[0]);
        restored();
    }
    {
        DiagnosticFrameCapture frame(extent);
        auto* scope = GBufferDiagnosticCapture::Current();
        ASSERT_NE(scope, nullptr);
        ASSERT_TRUE(scope->attach(gb, extent));
        auto* variant = scope->variant(scene.shader.get(), false);
        ASSERT_NE(variant, scene.shader.get());
        scope->write(*variant, opaque);
        scene.draw(RenderProbe::Framebuffer(gb), extent.width, extent.height, *variant);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        ASSERT_TRUE(frame.ready());
        BundleDestination last;
        {
            const FailLastMaterial failure;
            EXPECT_FALSE(frame.finish(last.path.Path(), enabled, last.frame, gb))
                << "last material row";
            EXPECT_EQ(FailLastMaterial::rows, 4u * extent.height);
        }
        last.expect_unpublished();
        restored();
        BundleDestination retry;
        ASSERT_TRUE(frame.finish(retry.path.Path(), enabled, retry.frame, gb));
        ASSERT_TRUE(retry.frame.identity_complete);
        retry.record(scene, "complete");
        restored();
    }
    glDeleteBuffers(1, &pbo);
    DestroyGBufferTargets(gb, resources);
    scene.capture.finish(scene.draws, 0, "front/pack-restored/detached", glGetError());
}
} // namespace
