#include "AtlasGlowFixture.h"
#include "RouteReadability.h"
#include "core/Environment.h"
#include "pass_resource_probe.h"
#include "rendering/GBufferTargets.h"
#include "rendering/RenderResourceRegistry.h"
#include "rendering/passes/LightingPass.h"
#include "rendering/rhi/StaticPreview.h"
#include "rhi_7a_fixture.h"
#include "rhi_migration_capture.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <glad/glad.h>
#include <glm/ext/matrix_clip_space.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <gtest/gtest.h>
#include <luminumbra/rendering/StaticRenderer.h>
#include <numeric>
#include <span>
#include <stdexcept>
#include <string>

namespace {
using namespace Luminumbra::Rendering;
std::shared_ptr<StaticMesh> Quad(float uv_x = .5f) {
    auto mesh = std::make_shared<StaticMesh>();
    mesh->identity = "test-quad";
    mesh->vertices = {{{-1, -1, -3}, {0, 0, 1}, {uv_x, 0}},
                      {{1, -1, -3}, {0, 0, 1}, {uv_x, 0}},
                      {{1, 1, -3}, {0, 0, 1}, {uv_x, 1}},
                      {{-1, 1, -3}, {0, 0, 1}, {uv_x, 1}}};
    mesh->indices = {0, 1, 2, 0, 2, 3};
    return mesh;
}
std::shared_ptr<StaticTexture> Texture(std::string id,
                                       std::vector<std::uint8_t> rgba,
                                       StaticEncoding encoding = StaticEncoding::Linear) {
    auto texture = std::make_shared<StaticTexture>();
    texture->identity = std::move(id);
    texture->encoding = encoding;
    const auto width = static_cast<std::uint32_t>(rgba.size() / 4);
    texture->mips.push_back({width, 1, std::move(rgba)});
    if (width == 2)
        texture->mips.push_back({1, 1, {128, 128, 128, 255}});
    return texture;
}
std::shared_ptr<StaticMaterial> Material() {
    auto material = std::make_shared<StaticMaterial>();
    material->identity = "test-material";
    material->metallic = 0;
    material->roughness = .8;
    for (auto& binding : material->textures) {
        binding.sampler.min_filter = 9728;
        binding.sampler.mag_filter = 9728;
    }
    return material;
}
std::shared_ptr<StaticDrawSnapshot> Scene(std::shared_ptr<StaticMaterial> material = Material(),
                                          std::shared_ptr<StaticMesh> mesh = Quad()) {
    auto scene = std::make_shared<StaticDrawSnapshot>();
    scene->revision = 1;
    StaticDraw draw;
    draw.key = {"instance", "node", 0};
    draw.mesh = std::move(mesh);
    draw.material = std::move(material);
    draw.normal = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    scene->draws.push_back(std::move(draw));
    return scene;
}
RenderView View() {
    RenderViewDescription d;
    d.width = 160;
    d.height = 120;
    d.revision = 1;
    d.near_plane = .1;
    d.far_plane = 100;
    const auto projection = glm::perspectiveRH_ZO(glm::radians(45.0), 4.0 / 3.0, 100.0, .1);
    std::copy_n(glm::value_ptr(projection), 16, d.projection.begin());
    return RenderView::Validate(d);
}
RenderView OrthographicView(double half_height = 2, double center_x = 0) {
    auto d = View().description();
    const double half_width = half_height * d.width / d.height;
    const auto projection = glm::orthoRH_ZO(center_x - half_width,
                                            center_x + half_width,
                                            -half_height,
                                            half_height,
                                            d.far_plane,
                                            d.near_plane);
    std::copy_n(glm::value_ptr(projection), 16, d.projection.begin());
    return RenderView::Validate(d);
}
bool RendererMatches(bool native,
                     const std::string& expected_vendor,
                     const std::string& expected_renderer,
                     const std::string& vendor,
                     const std::string& renderer) {
    if (!native)
        return renderer.find("llvmpipe") != std::string::npos;
    if (expected_vendor.empty() || expected_renderer.empty() || vendor != expected_vendor ||
        renderer != expected_renderer)
        return false;
    std::string lower = vendor + " " + renderer;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    for (const auto software : {"llvmpipe",
                                "softpipe",
                                "swrast",
                                "swiftshader",
                                "lavapipe",
                                "software",
                                "gdi generic",
                                "microsoft basic"})
        if (lower.find(software) != std::string::npos)
            return false;
    return true;
}
size_t Coverage(const StaticFrame& frame) {
    return static_cast<size_t>(std::count(frame.coverage8.begin(), frame.coverage8.end(), 1));
}
std::uint64_t Sum(const StaticFrame& frame, size_t channel) {
    std::uint64_t result = 0;
    for (size_t i = 0; i < frame.coverage8.size(); ++i)
        if (frame.coverage8[i])
            result += frame.rgba8[i * 4 + channel];
    return result;
}
class StaticPreviewRender : public ::testing::Test {
protected:
    std::unique_ptr<StaticRenderer> renderer;
    void SetUp() override {
        OpenPreview(renderer, true);
    }

public:
    static void OpenPreview(std::unique_ptr<StaticRenderer>& output, bool record_profile) {
        const auto expected_vendor =
            Luminumbra::Core::ReadEnvironment("LUMINUMBRA_PREVIEW_EXPECT_NATIVE_VENDOR");
        const auto expected_renderer =
            Luminumbra::Core::ReadEnvironment("LUMINUMBRA_PREVIEW_EXPECT_NATIVE_RENDERER");
        const bool native = expected_vendor.has_value() || expected_renderer.has_value();
        if (native) {
            ASSERT_TRUE(expected_vendor.has_value());
            ASSERT_TRUE(expected_renderer.has_value());
            if (!expected_vendor || !expected_renderer)
                return;
            ASSERT_FALSE(expected_vendor->empty());
            ASSERT_FALSE(expected_renderer->empty());
        }
        output = std::make_unique<StaticRenderer>(STATIC_PREVIEW_RESOURCE_ROOT, !native);
        const auto* vendor = glGetString(GL_VENDOR);
        const auto* actual = glGetString(GL_RENDERER);
        ASSERT_NE(vendor, nullptr);
        ASSERT_NE(actual, nullptr);
        const std::string vendor_text(reinterpret_cast<const char*>(vendor));
        const std::string renderer_text(reinterpret_cast<const char*>(actual));
        if (record_profile) {
            RecordProperty("renderer_profile", native ? "native-exact-pins" : "forced-llvmpipe");
            RecordProperty("gpu_vendor", vendor_text);
            RecordProperty("gpu_renderer", renderer_text);
        }
        ASSERT_TRUE(RendererMatches(native,
                                    expected_vendor.value_or(""),
                                    expected_renderer.value_or(""),
                                    vendor_text,
                                    renderer_text))
            << "Unexpected GPU identity: " << vendor_text << " / " << renderer_text;
    }
};
// Keep the migration XML inventory identical to the scene harness. OpenPreview
// still enforces the software identity or the exact native pins.
TEST(RhiMigration, StaticAlphaAndIsolation) {
    namespace Panels = Luminumbra::TestSupport::Authored;
    std::unique_ptr<StaticRenderer> renderer;
    ASSERT_NO_FATAL_FAILURE(StaticPreviewRender::OpenPreview(renderer, false));
    const auto snapshot = Panels::panels();
    const auto empty = std::make_shared<StaticDrawSnapshot>();
    const auto first = renderer->Render(Panels::view(32), empty);
    Luminumbra::TestSupport::MigrationCapture capture(first.renderer, first.version);
    unsigned draws = 0;
    for (unsigned height : {32u, 48u}) {
        const auto view = Panels::view(height);
        const auto label = std::string(height == 32 ? "preview" : "resize");
        // Render leaves the real deferred target selected for its depth read.
        // Attach the existing diagnostic writer to that exact generation.
        const auto ordinary = renderer->Render(view, snapshot);
        EXPECT_EQ(ordinary.uploaded_meshes, height == 32 ? 2u : 0u);
        EXPECT_EQ(ordinary.uploaded_textures, height == 32 ? 2u : 0u);
        EXPECT_EQ(ordinary.updated_instances, height == 32 ? 4u : 0u);
        GLint bound = 0;
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &bound);
        ASSERT_NE(bound, 0);
        GBuffer target;
        Luminumbra::Rendering::RenderResourceRegistry fixture_resources;
        target.owner = &fixture_resources;
        target.target = RenderProbe::Resources::import_target(
            fixture_resources, "preview", static_cast<GLuint>(bound));
        target.images[0] = RenderProbe::Resources::import_texture(
            fixture_resources,
            "position",
            Panels::attachment(RenderProbe::Framebuffer(target), GL_COLOR_ATTACHMENT0));
        target.images[6] = RenderProbe::Resources::import_texture(
            fixture_resources,
            "authored",
            Panels::attachment(RenderProbe::Framebuffer(target), GL_COLOR_ATTACHMENT5));
        DiagnosticTargets targets;
        DiagnosticDrawTable table;
        GBufferDiagnosticCapture diagnostic(targets, table);
        const auto width = height * 2;
        ASSERT_TRUE(diagnostic.attach(target, {width, height}));
        const auto frame = renderer->Render(view, snapshot);
        diagnostic.detach();
        ASSERT_TRUE(diagnostic.complete());
        EXPECT_EQ(frame.rgba8, ordinary.rgba8);
        EXPECT_EQ(frame.depth32f, ordinary.depth32f);
        EXPECT_EQ(frame.coverage8, ordinary.coverage8);
        EXPECT_EQ(frame.scene_revision, snapshot->revision);
        EXPECT_EQ(frame.sequence, ordinary.sequence + 1);
        EXPECT_EQ(frame.updated_instances, 0u);
        EXPECT_EQ(frame.draw_count, 4u);
        EXPECT_EQ(frame.index_count, 24u);
        draws += static_cast<unsigned>(frame.draw_count + ordinary.draw_count);
        Panels::read_panels(capture,
                            label,
                            height,
                            RenderProbe::Framebuffer(target),
                            targets,
                            table,
                            false,
                            frame.depth32f);
        capture.plane(label + "_lit",
                      width,
                      height,
                      "RGBA8",
                      width * 4,
                      std::as_bytes(std::span(frame.rgba8)));
        capture.plane(label + "_coverage",
                      width,
                      height,
                      "R8",
                      width,
                      std::as_bytes(std::span(frame.coverage8)));
    }
    capture.finish(draws, 0, "ordinary/diagnostic/resize/diagnostic/read-gbuffer", glGetError());
}

TEST(StaticPreviewRendererProfile, NativeRequiresExactPinsAndRefusesSoftwareIdentities) {
    const std::string vendor = "NVIDIA Corporation", gpu = "NVIDIA GeForce RTX 5090/PCIe/SSE2";
    EXPECT_TRUE(RendererMatches(true, vendor, gpu, vendor, gpu));
    EXPECT_FALSE(RendererMatches(true, "", gpu, vendor, gpu));
    EXPECT_FALSE(RendererMatches(true, vendor, "", vendor, gpu));
    EXPECT_FALSE(RendererMatches(true, vendor, gpu, "unknown vendor", gpu));
    EXPECT_FALSE(RendererMatches(true, vendor, gpu, vendor, "unknown renderer"));
    for (const std::string software : {"llvmpipe (LLVM)",
                                       "softpipe",
                                       "SwiftShader Device",
                                       "GDI Generic",
                                       "Microsoft Basic Render Driver"})
        EXPECT_FALSE(RendererMatches(true, "pinned vendor", software, "pinned vendor", software));
    EXPECT_TRUE(RendererMatches(false, "", "", "Mesa", "llvmpipe (LLVM)"));
    EXPECT_FALSE(RendererMatches(false, "", "", vendor, gpu));
}
TEST_F(StaticPreviewRender, AdapterRoundTrip) {
    const auto view = View();
    const auto scene = Scene();
    const auto before = renderer->Render(view, scene);
    const auto width = view.description().width;
    const auto height = view.description().height;
    const auto pixels = static_cast<std::size_t>(width) * height;
    ASSERT_EQ(before.rgba8.size(), pixels * 4);
    ASSERT_EQ(before.depth32f.size(), pixels);
    ASSERT_GT(Coverage(before), 0u);
    ASSERT_LT(Coverage(before), pixels);
    ASSERT_GT(Sum(before, 0), 0u);
    ASSERT_EQ(before.draw_count, 1u);
    const auto module = StaticRenderer::ModulePath();
    ASSERT_FALSE(module.empty());
    // Refusing another owner must leave the live context exclusive.
    ASSERT_THROW(StaticRenderer(STATIC_PREVIEW_RESOURCE_ROOT), std::runtime_error);
    ASSERT_THROW(Rhi::StaticPreview(false), std::runtime_error);
    renderer.reset();

    // Reject a real context after loading the driver, even on the software profile.
    try {
        const Rhi::StaticPreview rejected(false, before.renderer + " (mismatch)");
        FAIL() << "Context setup accepted a different renderer";
    } catch (const std::runtime_error& error) {
        ASSERT_STREQ(error.what(), "Static preview renderer does not match the requested adapter");
    }
    ASSERT_NO_FATAL_FAILURE(OpenPreview(renderer, false));
    EXPECT_EQ(StaticRenderer::ModulePath(), module);
    EXPECT_EQ(glIsEnabled(GL_FRAMEBUFFER_SRGB), GL_FALSE);
    EXPECT_EQ(glIsEnabled(GL_DITHER), GL_FALSE);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    GLboolean double_buffered = GL_TRUE;
    glGetBooleanv(GL_DOUBLEBUFFER, &double_buffered);
    EXPECT_EQ(double_buffered, GL_FALSE);
    glEnable(GL_FRAMEBUFFER_SRGB);
    glEnable(GL_DITHER);
    const auto after = renderer->Render(view, scene);
    EXPECT_EQ(glIsEnabled(GL_FRAMEBUFFER_SRGB), GL_FALSE);
    EXPECT_EQ(glIsEnabled(GL_DITHER), GL_FALSE);
    EXPECT_EQ(after.sequence, 1u);
    EXPECT_EQ(after.draw_count, before.draw_count);
    EXPECT_STREQ(after.vendor.c_str(), reinterpret_cast<const char*>(glGetString(GL_VENDOR)));
    EXPECT_STREQ(after.renderer.c_str(), reinterpret_cast<const char*>(glGetString(GL_RENDERER)));
    EXPECT_STREQ(after.version.c_str(), reinterpret_cast<const char*>(glGetString(GL_VERSION)));
    EXPECT_EQ(after.vendor, before.vendor);
    EXPECT_EQ(after.renderer, before.renderer);
    EXPECT_EQ(after.version, before.version);
    EXPECT_EQ(after.rgba8, before.rgba8);
    const auto depth = std::as_bytes(std::span(after.depth32f));
    EXPECT_TRUE(std::ranges::equal(depth, std::as_bytes(std::span(before.depth32f))));

    Luminumbra::TestSupport::MigrationCapture capture(after.renderer, after.version);
    capture.plane(
        "display", width, height, "RGBA8", width * 4, std::as_bytes(std::span(after.rgba8)));
    capture.plane("depth", width, height, "D32F", width * sizeof(float), depth);
    capture.finish(static_cast<unsigned>(after.draw_count), 0, "read-gbuffer", glGetError());
}

TEST_F(StaticPreviewRender, ProductionBackgroundDepthCoverageAndShaderBindingsAgree) {
    const auto frame = renderer->Render(View(), Scene());
    EXPECT_GT(Coverage(frame), 1000u);
    EXPECT_LT(Coverage(frame), frame.coverage8.size());
    EXPECT_EQ(frame.draw_count, 1u);
    EXPECT_EQ(frame.index_count, 6u);
    for (size_t i = 0; i < frame.coverage8.size(); ++i) {
        EXPECT_EQ(frame.coverage8[i] != 0, frame.depth32f[i] > 0);
        EXPECT_EQ(frame.rgba8[i * 4 + 3], frame.coverage8[i] ? 255 : 0);
    }
}
TEST_F(StaticPreviewRender, OrthographicDepthKeepsApparentSizeAndNearestSurfaceWins) {
    const auto view = OrthographicView();
    const auto scene = Scene();
    const auto near = renderer->Render(view, scene);
    ASSERT_GT(Coverage(near), 1000u);
    auto moved = std::make_shared<StaticDrawSnapshot>(*scene);
    moved->revision = 2;
    moved->draws[0].model[14] = -27;
    const auto far = renderer->Render(view, moved);
    EXPECT_EQ(near.coverage8, far.coverage8);
    EXPECT_EQ(near.actual_projection, view.projection());
    for (size_t i = 0; i < near.coverage8.size(); ++i) {
        if (near.coverage8[i]) {
            EXPECT_NEAR(near.depth32f[i], (100.0 - 3) / 99.9, 2e-7);
            EXPECT_NEAR(far.depth32f[i], (100.0 - 30) / 99.9, 2e-7);
            EXPECT_GT(near.depth32f[i], far.depth32f[i]);
        } else {
            EXPECT_EQ(near.depth32f[i], 0);
            EXPECT_EQ(far.depth32f[i], 0);
        }
        EXPECT_EQ(far.rgba8[i * 4 + 3], far.coverage8[i] ? 255 : 0);
    }
    auto combined = std::make_shared<StaticDrawSnapshot>(*scene);
    auto behind = moved->draws[0];
    behind.key.node_id = "behind";
    auto emission = Material();
    emission->emissive = {1, 0, 0};
    behind.material = emission;
    combined->draws.push_back(behind);
    combined->revision = 3;
    const auto first = renderer->Render(view, combined);
    EXPECT_EQ(first.rgba8, near.rgba8);
    EXPECT_EQ(first.depth32f, near.depth32f);
    combined = std::make_shared<StaticDrawSnapshot>(*combined);
    std::reverse(combined->draws.begin(), combined->draws.end());
    combined->revision = 4;
    EXPECT_EQ(renderer->Render(view, combined).rgba8, near.rgba8);
    moved = std::make_shared<StaticDrawSnapshot>(*moved);
    moved->draws[0].model[14] = -100;
    moved->revision = 5;
    EXPECT_EQ(Coverage(renderer->Render(view, moved)), 0u);
}
TEST_F(StaticPreviewRender, OrthographicPanZoomAndResizeChangeActualCoverage) {
    const auto scene = Scene();
    const auto baseline = renderer->Render(OrthographicView(), scene);
    const auto shifted_view = OrthographicView(2, .5);
    const auto shifted = renderer->Render(shifted_view, scene);
    EXPECT_EQ(Coverage(shifted), Coverage(baseline));
    EXPECT_NE(shifted.coverage8, baseline.coverage8);
    EXPECT_EQ(shifted.actual_projection, shifted_view.projection());
    const auto zoomed = renderer->Render(OrthographicView(1), scene);
    EXPECT_EQ(Coverage(zoomed), 4 * Coverage(baseline));
    auto resized = OrthographicView().description();
    resized.width *= 2;
    resized.height *= 2;
    const auto larger = renderer->Render(RenderView::Validate(resized), scene);
    EXPECT_EQ(Coverage(larger), 4 * Coverage(baseline));
    EXPECT_EQ(larger.coverage8.size(), 4 * baseline.coverage8.size());
}
// Fixed studio key (-.35, .55, .75) and sky. Orthographic rays make the
// centre pixel a repeatable BRDF probe without camera-distance variation.
constexpr std::array<float, 3> Halfway{-.188f, .295f, .937f};
using Pixel = std::array<int, 3>;
Pixel Tile(StaticRenderer& renderer,
           StaticFinish finish,
           std::array<float, 3> normal = Halfway,
           double roughness = .5,
           double grey = .08,
           double metallic = 0) {
    auto mesh = Quad();
    mesh->identity = "tile";
    for (auto& vertex : mesh->vertices) {
        vertex.normal = normal;
        vertex.uv = {vertex.position[0], vertex.position[1]};
    }
    for (float axis : normal)
        mesh->identity += ":" + std::to_string(axis);
    auto material = Material();
    material->metallic = metallic;
    material->base_color = {grey, grey, grey, 1};
    material->roughness = roughness;
    material->finish = finish;
    const auto frame = renderer.Render(OrthographicView(), Scene(material, mesh));
    constexpr size_t center = 60 * 160 + 80;
    EXPECT_EQ(frame.coverage8[center], 1);
    return {frame.rgba8[4 * center], frame.rgba8[4 * center + 1], frame.rgba8[4 * center + 2]};
}

TEST_F(StaticPreviewRender, GlossyDielectricSpecularLevelControlsHighlight) {
    StaticFinish finish{.kind = StaticFinishKind::Glossy};
    const auto bright = Tile(*renderer, finish);
    finish.dielectric_f0 = .01;
    EXPECT_GT(bright[0], Tile(*renderer, finish)[0] + 20);
}

TEST_F(StaticPreviewRender, ClearcoatAddsSeparateLobeOverRoughBase) {
    StaticFinish finish{.kind = StaticFinishKind::Coat, .coat = .8, .coat_roughness = .25};
    EXPECT_GT(Tile(*renderer, finish, Halfway, .8)[0], Tile(*renderer, {}, Halfway, .8)[0] + 60);
    const auto shoulder = Tile(*renderer, finish, {0, 0, 1}, .8);
    EXPECT_LT(shoulder[0], Tile(*renderer, finish, Halfway, .8)[0] - 60);
}

TEST_F(StaticPreviewRender, EyeKeepsDarkPupilOutsideCornealGlint) {
    StaticFinish eye{.kind = StaticFinishKind::Coat, .coat = 1, .coat_roughness = .08};
    const auto peak = Tile(*renderer, eye, Halfway, .7, .002);
    EXPECT_GT(peak[0], 230);
    EXPECT_LT(Tile(*renderer, eye, {0, 0, 1}, .7, .002)[0], 65);
}

TEST_F(StaticPreviewRender, PearlFilmChangesHighlightHue) {
    StaticFinish pearl{.kind = StaticFinishKind::Pearl, .iridescence = 1};
    const auto first = Tile(*renderer, pearl, Halfway, .45);
    pearl.thickness_nm = 270;
    const auto second = Tile(*renderer, pearl, Halfway, .45);
    EXPECT_GT(std::abs((first[0] - first[2]) - (second[0] - second[2])), 12);
}

TEST_F(StaticPreviewRender, MetalFilmTintsWithoutAddingLight) {
    const auto bare = Tile(*renderer, {.kind = StaticFinishKind::Polished}, Halfway, .45, .6, 1);
    StaticFinish film{.kind = StaticFinishKind::Pearl, .iridescence = 1, .film_ior = 1.4};
    film.thickness_nm = 420;
    const auto tinted = Tile(*renderer, film, Halfway, .45, .6, 1);
    for (std::size_t channel = 0; channel < 3; ++channel)
        EXPECT_LE(tinted[channel], bare[channel] + 2);
    const auto [low, high] = std::minmax({tinted[0], tinted[1], tinted[2]});
    EXPECT_GT(high - low, 12);
}

TEST_F(StaticPreviewRender, SheenTintsTheGrazingFibreLobe) {
    StaticFinish velvet{.kind = StaticFinishKind::Sheen, .sheen = {.9, .04, .04}};
    const auto grazing = Tile(*renderer, velvet, {-.98f, 0, .2f}, .8);
    const auto front = Tile(*renderer, velvet, {0, 0, 1}, .8);
    EXPECT_GT(grazing[0] - grazing[1], front[0] - front[1] + 15);
}

TEST_F(StaticPreviewRender, ThinSheetTransfersDiffuseEnergyToBacklight) {
    StaticFinish thin{.kind = StaticFinishKind::Thin, .transmission = .65};
    constexpr std::array<float, 3> backlit{.75f, -.6f, .28f};
    EXPECT_GT(Tile(*renderer, thin, backlit)[0], Tile(*renderer, {}, backlit)[0] + 20);
    EXPECT_LT(Tile(*renderer, thin, {0, 0, 1})[0], Tile(*renderer, {}, {0, 0, 1})[0] - 5);
}

TEST_F(StaticPreviewRender, PolishedConductorRetainsSharpReflection) {
    StaticFinish metal{.kind = StaticFinishKind::Polished};
    const auto peak = Tile(*renderer, metal, Halfway, .05, .5, 1);
    EXPECT_GT(peak[0], 240);
    EXPECT_GT(peak[0], Tile(*renderer, metal, {0, 0, 1}, .05, .5, 1)[0] + 100);
}

TEST_F(StaticPreviewRender, BrushedConductorHighlightFollowsUvRotation) {
    StaticFinish metal{.kind = StaticFinishKind::Brushed, .anisotropy = .9};
    constexpr std::array<float, 3> shoulder{.14f, .295f, .945f};
    const auto along = Tile(*renderer, metal, shoulder, .25, .5, 1);
    metal.rotation = 1.57079632679;
    const auto across = Tile(*renderer, metal, shoulder, .25, .5, 1);
    EXPECT_GT(along[0], across[0] + 35);
}

std::shared_ptr<StaticMesh> MaskedTile() {
    auto mesh = Quad();
    for (auto& v : mesh->vertices)
        v.uv[0] = .5f * (v.position[0] + 1);
    return mesh;
}

// The production renderer leaves its geometry target bound for depth readback.
std::array<float, 4> AuthoredSurface(int x) {
    std::array<float, 4> value{};
    glReadBuffer(GL_COLOR_ATTACHMENT5);
    glReadPixels(x, 60, 1, 1, GL_RGBA, GL_FLOAT, value.data());
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    return value;
}

int TileRed(const StaticFrame& frame, size_t x) {
    const size_t pixel = 60 * 160 + x;
    EXPECT_EQ(frame.coverage8[pixel], 1);
    return static_cast<int>(frame.rgba8[4 * pixel]);
}

TEST_F(StaticPreviewRender, FinishTagsPreserveModerateGlowAcrossTheBloomThreshold) {
    const auto mesh = MaskedTile();
    const auto mask = Texture("red-mask", {255, 0, 0, 255, 0, 0, 0, 255}, StaticEncoding::Srgb);
    // No reflected light or field gain. Only the mask's left half emits, so
    // any light on the covered right half must have come through PostPass.
    StaticRenderOptions options;
    options.rig.sun_color = {};
    options.rig.sky_ambient = {};
    options.rig.exposure = 2;
    // Vary the response independently so confusing the tag with radiance fails.
    struct Sample {
        float intensity, response;
    };
    constexpr Sample samples[]{{.5f, 1}, {1, 0}, {1.25f, .5f}, {1.5f, 1}, {2, .25f}};
    for (const auto kind : {StaticFinishKind::Legacy, StaticFinishKind::Coat}) {
        SCOPED_TRACE(static_cast<int>(kind));
        int previous = 0;
        for (const auto [intensity, response] : samples) {
            SCOPED_TRACE(intensity);
            auto lamp = Material();
            lamp->textures[4].texture = mask;
            lamp->emissive = {1, 0, 0};
            lamp->glow_intensity = intensity;
            lamp->glow_response = response;
            lamp->finish = {.kind = kind, .coat = .8, .coat_roughness = .25};
            const auto frame = renderer->Render(OrthographicView(), Scene(lamp, mesh), options);
            // Coat packs kind * 256 plus F0 (0.04 / 0.1 in eight bits).
            const float tag = kind == StaticFinishKind::Coat ? 2 * 256 + 102.f : 1.f + response;
            const auto source = AuthoredSurface(79);
            const auto dark = AuthoredSurface(80);
            EXPECT_FLOAT_EQ(source[0], intensity);
            EXPECT_FLOAT_EQ(dark[0], 0);
            EXPECT_FLOAT_EQ(source[3], tag);
            EXPECT_FLOAT_EQ(dark[3], tag);
            const int halo = TileRed(frame, 80);
            if (intensity <= 1) {
                EXPECT_EQ(halo, 4); // Neutral display floor, even with exposure above one.
            } else {
                EXPECT_GT(halo, previous);
            }
            previous = halo;
        }
    }
}

TEST_F(StaticPreviewRender, EmissionProfileDrivesHdrInDarknessWithoutStackingSourceStrength) {
    Luminumbra::TestSupport::GlowFixture fixture;
    auto source = std::make_shared<StaticMaterial>(*fixture.levels.front());
    source->emissive_strength = 3;
    fixture.levels.front() = source;
    fixture.profile["linear_rgb"] = {1., .5, 0.};
    StaticRenderOptions options;
    options.rig.sun_color = {};
    options.rig.sky_ambient = {};
    const auto render = [&](int intensity) {
        fixture.profile["intensity"] = intensity;
        auto lamp = std::make_shared<StaticMaterial>(fixture.admit().material(0, 0));
        return renderer->Render(OrthographicView(), Scene(lamp, MaskedTile()), options);
    };
    const auto dark = render(0);
    EXPECT_FLOAT_EQ(AuthoredSurface(79)[0], 0);
    const auto lit = render(6);
    const auto hdr = AuthoredSurface(79);
    EXPECT_FLOAT_EQ(hdr[0], 6);
    EXPECT_FLOAT_EQ(hdr[1], 3);
    EXPECT_FLOAT_EQ(hdr[2], 0);
    EXPECT_GT(TileRed(lit, 79), TileRed(dark, 79) + 150);
}

TEST_F(StaticPreviewRender, LivingTipsBloomAtNightAndGoDarkByDay) {
    Luminumbra::TestSupport::GlowFixture fixture;
    auto& part = fixture.kit.parts.at("prism");
    part.prop.reset();
    part.kind = "scatter";
    fixture.profile.erase("hum");
    fixture.profile["material"] = "Bioluminescent";
    fixture.profile["linear_rgb"] = {.2, .85, .8};
    fixture.profile["intensity"] = .9;
    fixture.profile["radius_m"] = 4;
    fixture.profile["aether_response"] = 0;
    fixture.profile["pulse_amplitude"] = 0;
    fixture.profile["pulse_hz"] = 0;
    auto source = Material();
    source->textures[4].texture =
        Texture("near", {255, 255, 255, 255, 0, 0, 0, 255}, StaticEncoding::Srgb);
    fixture.levels.front() = source;
    const auto plant = std::make_shared<StaticMaterial>(fixture.admit().material(0, 0));
    const auto scene = Scene(plant, MaskedTile());
    StaticRenderOptions options;
    options.rig.sun_color = {};
    options.rig.sky_ambient = {};
    options.rig.sun_direction = {0, -1, 0};
    const auto day = renderer->Render(OrthographicView(), scene, options);
    options.rig.sun_direction = {0, 1, 0};
    const auto night = renderer->Render(OrthographicView(), scene, options);
    const auto core = AuthoredSurface(79);
    EXPECT_NEAR(core[0], .36f, .002f);
    EXPECT_NEAR(core[1], 1.53f, .002f);
    EXPECT_NEAR(core[2], 1.44f, .002f);
    EXPECT_FLOAT_EQ(AuthoredSurface(80)[1], 0);
    const auto green = [](const StaticFrame& frame, std::size_t x) {
        return frame.rgba8[4 * (60 * 160 + x) + 1];
    };
    EXPECT_EQ(green(day, 79), 4);
    EXPECT_GT(green(night, 79), TileRed(night, 79) + 25);
    // The neighbouring texel has no mask or reflected light. Only bloom reaches it.
    EXPECT_GT(green(night, 80), green(day, 80));
}

TEST_F(StaticPreviewRender, MaskedHdrTileBloomsAcrossTheUnlitEdge) {
    const auto mesh = MaskedTile();
    auto lamp = Material();
    lamp->base_color = {.04, .04, .04, 1};
    lamp->emissive = {1, 1, 0};
    lamp->textures[4].texture =
        Texture("glow-mask", {255, 128, 0, 255, 0, 0, 0, 255}, StaticEncoding::Srgb);
    const auto render = [&](double strength) {
        auto m = std::make_shared<StaticMaterial>(*lamp);
        m->emissive_strength = strength;
        return renderer->Render(OrthographicView(), Scene(m, mesh));
    };
    const auto off = render(0);
    EXPECT_FLOAT_EQ(AuthoredSurface(79)[0], 0);
    const auto unit = render(1);
    EXPECT_FLOAT_EQ(AuthoredSurface(79)[0], 1);
    EXPECT_EQ(TileRed(unit, 80), TileRed(off, 80));
    const auto medium = render(3);
    EXPECT_FLOAT_EQ(AuthoredSurface(79)[0], 3);
    const auto bright = render(8);
    const auto source = AuthoredSurface(79);
    EXPECT_FLOAT_EQ(source[0], 8);
    EXPECT_NEAR(source[1], 8 * .216, .02); // sRGB mid-grey mask, decoded once
    EXPECT_FLOAT_EQ(source[2], 0);
    EXPECT_FLOAT_EQ(AuthoredSurface(80)[0], 0);
    const int halo = TileRed(bright, 80) - TileRed(off, 80);
    RecordProperty("hdr_red", std::to_string(source[0]));
    RecordProperty("bloom_red_delta", halo);
    EXPECT_GT(TileRed(medium, 80), TileRed(unit, 80) + 5);
    EXPECT_GT(TileRed(bright, 80), TileRed(medium, 80) + 5);
    EXPECT_GT(halo, 20);
    EXPECT_GT(TileRed(bright, 80), TileRed(bright, 81));
    EXPECT_GT(TileRed(bright, 81), TileRed(bright, 88));
    // Three-level Dual-Kawase bloom in post.frag still reaches +8 px and decays by +28 px.
    EXPECT_LE(TileRed(bright, 108), TileRed(off, 108) + 1);
    EXPECT_THROW(render(8.01), std::invalid_argument);
}

std::shared_ptr<StaticMesh> Sphere() {
    auto mesh = std::make_shared<StaticMesh>();
    mesh->identity = "scatter-sphere";
    constexpr unsigned slices = 96, rows = 48;
    for (unsigned j = 0; j <= rows; ++j) {
        const float latitude = glm::radians(180.f * static_cast<float>(j) / rows - 90.f);
        for (unsigned i = 0; i <= slices; ++i) {
            const float angle = glm::radians(360.f * static_cast<float>(i) / slices);
            const float x = std::cos(latitude) * std::sin(angle), y = std::sin(latitude),
                        z = std::cos(latitude) * std::cos(angle);
            mesh->vertices.push_back({{x, y, z - 3}, {x, y, z}, {}});
            if (i && j) {
                const unsigned b = j * (slices + 1) + i;
                const unsigned a = b - slices - 2;
                mesh->indices.insert(mesh->indices.end(), {a, a + 1, b, a, b, b - 1});
            }
        }
    }
    return mesh;
}

TEST_F(StaticPreviewRender, SubsurfaceSphereWrapsTheTerminatorAndTransmitsTintedBacklight) {
    const auto mesh = Sphere();
    const auto render = [&](StaticFinish finish) {
        auto m = Material();
        m->base_color = {.32, .32, .32, 1};
        m->finish = finish;
        return renderer->Render(OrthographicView(1.25), Scene(m, mesh));
    };
    const auto matte = render({});
    StaticFinish wax{.kind = StaticFinishKind::Subsurface, .transmission = .45};
    wax.attenuation_color = {.87, .2, .08};
    wax.thickness = .01;
    wax.attenuation_distance = .01;
    const auto scatter = render(wax);
    // RGB555 starts with R=27, G=6. The odd low byte must survive the
    // binary16 spacing change, including on a tag beyond the old range.
    std::array<float, 4> authored{};
    glReadBuffer(GL_COLOR_ATTACHMENT5);
    glReadPixels(80, 60, 1, 1, GL_RGBA, GL_FLOAT, authored.data());
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    EXPECT_FLOAT_EQ(authored[3], 2048 + 2 * (27 + 6 * 32));
    const auto sheet = render({.kind = StaticFinishKind::Thin, .transmission = .45});
    wax.thickness = .1;
    const auto thick = render(wax);
    // Orthographic radius 48. Group pixels by the analytic surface normal and
    // studio key direction, independent of the shader's compressed normals.
    const auto band = [&](const StaticFrame& frame, float low, float high, size_t channel) {
        const auto light = glm::normalize(glm::vec3(-.35f, .55f, .75f));
        int sum = 0, count = 0;
        for (size_t p = 0; p < frame.coverage8.size(); ++p) {
            if (!frame.coverage8[p])
                continue;
            const float x = (static_cast<float>(p % 160) - 79.5f) / 48;
            const float y = (static_cast<float>(p / 160) - 59.5f) / 48;
            const float z2 = 1 - x * x - y * y;
            if (z2 < .02f)
                continue;
            const float nl = glm::dot(light, glm::vec3(x, y, std::sqrt(z2)));
            if (nl < low || nl > high)
                continue;
            sum += frame.rgba8[4 * p + channel];
            ++count;
        }
        EXPECT_GT(count, 20);
        return sum / std::max(1, count);
    };
    const auto edge = [&](const StaticFrame& f) {
        return band(f, -.08f, 0, 0);
    };
    const auto back = [&](const StaticFrame& f) {
        return band(f, -.55f, -.40f, 0);
    };
    RecordProperty("terminator_red_delta", edge(scatter) - edge(matte));
    RecordProperty("backlight_red_delta", back(scatter) - back(matte));
    EXPECT_GT(edge(scatter), edge(matte) + 10);
    EXPECT_GT(edge(scatter), edge(sheet) + 5);
    EXPECT_GT(back(scatter), back(matte) + 10);
    EXPECT_GT(back(scatter), back(thick) + 5);
    EXPECT_GT(back(scatter), band(scatter, -.55f, -.40f, 2) + 10);
    wax.thickness = 0;
    EXPECT_THROW(render(wax), std::invalid_argument);
}

TEST_F(StaticPreviewRender, OrthographicSpecularUsesParallelRaysAndPerspectiveRestoresPointEye) {
    auto material = Material();
    material->metallic = 1;
    material->roughness = .25;
    const auto scene = Scene(material);
    const auto before = renderer->Render(View(), scene);
    const auto orthographic = renderer->Render(OrthographicView(), scene);
    const auto variation = [](const StaticFrame& frame) {
        unsigned low = 255, high = 0;
        for (size_t i = 0; i < frame.coverage8.size(); ++i) {
            if (!frame.coverage8[i])
                continue;
            low = std::min(low, unsigned(frame.rgba8[i * 4]));
            high = std::max(high, unsigned(frame.rgba8[i * 4]));
        }
        return high - low;
    };
    ASSERT_GT(Coverage(orthographic), 1000u);
    EXPECT_LE(variation(orthographic), 1u);
    EXPECT_GT(variation(before), 5u); // Negative control for the previous point-eye lighting.
    EXPECT_EQ(renderer->Render(View(), scene).rgba8, before.rgba8);
}
TEST_F(StaticPreviewRender, DistantAuthoredPositionsRemainFiniteBeyondBinary16Range) {
    const auto near = renderer->Render(View(), Scene());
    auto mesh = Quad();
    mesh->identity = "distant-quad";
    for (auto& vertex : mesh->vertices)
        for (auto& component : vertex.position)
            component *= 100000.0f / 3.0f;
    auto description = View().description();
    description.far_plane = 1e6;
    const auto projection = glm::perspectiveRH_ZO(glm::radians(45.0), 4.0 / 3.0, 1e6, .1);
    std::copy_n(glm::value_ptr(projection), 16, description.projection.begin());
    const auto distant =
        renderer->Render(RenderView::Validate(description), Scene(Material(), mesh));
    EXPECT_EQ(near.coverage8, distant.coverage8);
    const size_t center = (description.height / 2 * description.width + description.width / 2) * 4;
    ASSERT_EQ(distant.rgba8[center + 3], 255);
    for (size_t channel = 0; channel < 3; ++channel) {
        EXPECT_GT(distant.rgba8[center + channel], 50);
        EXPECT_NEAR(distant.rgba8[center + channel], near.rgba8[center + channel], 2);
    }
}
TEST_F(StaticPreviewRender, TransformUpdatesReuseImmutableMeshAndChangeActualPixels) {
    const auto scene = Scene();
    const auto before = renderer->Render(View(), scene);
    auto changed = std::make_shared<StaticDrawSnapshot>(*scene);
    changed->revision = 2;
    changed->draws[0].model[12] = .4;
    const auto after = renderer->Render(View(), changed);
    EXPECT_NE(before.rgba8, after.rgba8);
    EXPECT_EQ(after.uploaded_meshes, 0u);
    EXPECT_EQ(after.uploaded_textures, 0u);
    EXPECT_EQ(after.updated_instances, 1u);
    EXPECT_EQ(after.scene_revision, 2u);
    EXPECT_EQ(after.sequence, 2u);
    const auto same = renderer->Render(View(), changed);
    EXPECT_EQ(after.rgba8, same.rgba8);
    EXPECT_EQ(same.updated_instances, 0u);
}
TEST_F(StaticPreviewRender, TrueSamplerWrapChangesSamplingWithoutChangingRawGeometry) {
    auto material = Material();
    material->textures[0].texture =
        Texture("wrap", {255, 0, 0, 255, 0, 0, 255, 255}, StaticEncoding::Srgb);
    const auto scene = Scene(material, Quad(1.25f));
    const auto repeat = renderer->Render(View(), scene);
    auto clamped = std::make_shared<StaticMaterial>(*material);
    clamped->textures[0].sampler.wrap_s = 33071;
    auto changed = std::make_shared<StaticDrawSnapshot>(*scene);
    changed->revision = 2;
    changed->draws[0].material = clamped;
    const auto clamp = renderer->Render(View(), changed);
    EXPECT_EQ(repeat.depth32f, clamp.depth32f);
    EXPECT_GT(Sum(repeat, 0), Sum(repeat, 2));
    EXPECT_GT(Sum(clamp, 2), Sum(clamp, 0));
    EXPECT_EQ(clamp.uploaded_meshes, 0u);
    EXPECT_EQ(clamp.uploaded_textures, 0u);
}
// Inverse of post.frag's fitted ACES curve + power-2.2 display encoding (neutral grade, exposure 1)
// so glass tint, emission and absorption ratios are checked in physical linear HDR radiance.
double DisplayToLinear(int byte) {
    const double g = std::pow(byte / 255.0, 2.2);
    const double a = 2.51 - 2.43 * g;
    const double b = 0.03 - 0.59 * g;
    const double c = -0.14 * g;
    const double disc = std::max(0.0, b * b - 4.0 * a * c);
    return (-b + std::sqrt(disc)) / (2.0 * a);
}

TEST_F(StaticPreviewRender, KitGlassTintsVisibleBackgroundWithoutWritingDepth) {
    const auto view = OrthographicView();
    const auto scene = Scene();
    const auto background = renderer->Render(view, scene);
    const auto glass = Material();
    glass->alpha_mode = StaticAlphaMode::Blend;
    glass->base_color = {0, 1, 1, .5};
    glass->textures[0].texture = Texture("glass", {255, 255, 255, 128}, StaticEncoding::Srgb);
    auto blended = std::make_shared<StaticDrawSnapshot>(*scene);
    auto front = scene->draws.front();
    front.material = glass;
    front.key.node_id = "glass";
    front.model[14] = 1;
    blended->draws.push_back(front);
    const auto tinted = renderer->Render(view, blended);
    EXPECT_EQ(tinted.depth32f, background.depth32f);
    EXPECT_EQ(tinted.coverage8, background.coverage8);
    EXPECT_EQ(tinted.draw_count, 2u);
    EXPECT_EQ(tinted.index_count, 12u);
    constexpr size_t center = 4 * (60 * 160 + 80);
    ASSERT_GT(background.rgba8[center], 40);
    // The sampled alpha multiplies the factor (0.5 * 0.5 = 0.25), so 75% of the
    // linear red radiance survives before post.frag applies ACES + power-2.2 display encoding.
    EXPECT_NEAR(DisplayToLinear(tinted.rgba8[center]),
                .75 * DisplayToLinear(background.rgba8[center]),
                .03);
    EXPECT_NEAR(tinted.rgba8[center + 1], background.rgba8[center + 1], 4);
    // Half the quad is absent. Converting the authored indices to a pane
    // would incorrectly tint the upper-left sample too.
    auto triangle = Quad();
    triangle->identity = "glass-triangle";
    triangle->indices = {0, 1, 2};
    auto partial = std::make_shared<StaticDrawSnapshot>(*blended);
    partial->draws.back().mesh = triangle;
    const auto cut = renderer->Render(view, partial);
    EXPECT_EQ(cut.index_count, 9u);
    constexpr size_t outside = 4 * (70 * 160 + 70);
    constexpr size_t inside = 4 * (50 * 160 + 90);
    EXPECT_EQ(cut.rgba8[outside], background.rgba8[outside]);
    EXPECT_EQ(cut.rgba8[inside], tinted.rgba8[inside]);
    auto luminous = std::make_shared<StaticMaterial>(*glass);
    luminous->emissive = {.125, 0, 0};
    luminous->emissive_strength = 4;
    auto lamp = std::make_shared<StaticDrawSnapshot>(*partial);
    lamp->draws.back().material = luminous;
    const auto glow = renderer->Render(view, lamp);
    // Emission adds 0.25 * (0.125 * 4) = 0.125 linear red radiance before post.frag tonemapping.
    EXPECT_NEAR(
        DisplayToLinear(glow.rgba8[inside]) - DisplayToLinear(cut.rgba8[inside]), .125, .02);
    EXPECT_EQ(glow.rgba8[outside], cut.rgba8[outside]);
    EXPECT_EQ(glow.depth32f, background.depth32f);
    auto hidden = std::make_shared<StaticDrawSnapshot>(*blended);
    hidden->draws.back().model[14] = -1;
    EXPECT_EQ(renderer->Render(view, hidden).rgba8, background.rgba8);
    auto second = Material();
    second->alpha_mode = glass->alpha_mode;
    second->base_color = {1, 0, 1, .5};
    auto layers = std::make_shared<StaticDrawSnapshot>(*blended);
    front.material = second;
    front.key.node_id = "other";
    front.model[14] = .5;
    layers->draws.push_back(front);
    const auto both = renderer->Render(view, layers);
    // Record full-frame RGBA fingerprints for comparing extension-free OIT
    // on the same driver without pinning rounding across different GPUs.
    const auto fingerprint = [](const StaticFrame& frame) {
        std::uint64_t hash = 14695981039346656037ull;
        for (auto byte : frame.rgba8)
            hash = (hash ^ byte) * 1099511628211ull;
        return std::to_string(hash);
    };
    RecordProperty("tinted_rgba", fingerprint(tinted));
    RecordProperty("cut_rgba", fingerprint(cut));
    RecordProperty("glow_rgba", fingerprint(glow));
    RecordProperty("layers_rgba", fingerprint(both));
    EXPECT_LT(both.rgba8[center + 1], tinted.rgba8[center + 1]);
    auto reversed = std::make_shared<StaticDrawSnapshot>(*layers);
    std::reverse(reversed->draws.begin(), reversed->draws.end());
    EXPECT_EQ(renderer->Render(view, reversed).rgba8, both.rgba8);
    EXPECT_EQ(renderer->Render(view, scene).rgba8, background.rgba8);
}
// At this projection a metre spans 30 pixels. The emissive chart repeats
// every 12 pixels, with a six-pixel light band followed by six dark pixels.
struct GlassChart {
    std::shared_ptr<StaticDrawSnapshot> background;
    std::shared_ptr<StaticMesh> slab;
    GlassChart() {
        auto stripes = Material();
        stripes->base_color = {0, 0, 0, 1};
        stripes->emissive = {.75, .75, .75};
        stripes->textures[4].texture =
            Texture("stripes", {255, 255, 255, 255, 0, 0, 0, 255}, StaticEncoding::Srgb);
        auto chart = Quad(0);
        chart->identity = "striped-quad";
        chart->vertices[1].uv[0] = chart->vertices[2].uv[0] = 5;
        background = Scene(stripes, chart);
        slab = Quad(0);
        slab->identity = "tilted-slab";
        for (auto& vertex : slab->vertices)
            vertex.normal = {.6f, 0, .8f};
        slab->vertices[1].uv[0] = slab->vertices[2].uv[0] = 1;
    }
    std::shared_ptr<StaticDrawSnapshot> scene(double ior,
                                              double thickness,
                                              double roughness = 0,
                                              double red = 1,
                                              bool mapped = false) const {
        auto glass = Material();
        glass->alpha_mode = StaticAlphaMode::Blend;
        glass->roughness = roughness;
        auto& volume = glass->glass.emplace();
        volume.ior = ior;
        volume.thickness = thickness;
        volume.transmission = 1;
        volume.attenuation_color = {red, 1, 1};
        volume.attenuation_distance = .5;
        if (mapped) {
            glass->textures[5].texture = Texture("width", {255, 0, 255, 255, 0, 255, 0, 255});
            glass->textures[6].texture = Texture("transmit", {255, 0, 0, 255, 128, 255, 0, 255});
            glass->textures[0].texture =
                Texture("stain", {255, 128, 255, 255}, StaticEncoding::Srgb);
        }
        auto result = std::make_shared<StaticDrawSnapshot>(*background);
        auto front = result->draws.front();
        front.key.node_id = "lens";
        front.model[14] = 1;
        front.mesh = slab;
        front.material = glass;
        result->draws.push_back(front);
        return result;
    }
};

int ChartPixel(const StaticFrame& frame, size_t x, size_t channel = 0) {
    return frame.rgba8[4 * (60 * 160 + x) + channel];
}

int StripeShift(const StaticFrame& reference, const StaticFrame& through) {
    int best = 0;
    int minimum = 100000;
    for (int shift = 0; shift <= 8; ++shift) {
        int error = 0;
        for (size_t x = 60; x < 96; ++x)
            error += std::abs(ChartPixel(through, x) -
                              ChartPixel(reference, x + static_cast<size_t>(shift)));
        if (error < minimum) {
            minimum = error;
            best = shift;
        }
    }
    return best;
}

int StripeContrast(const StaticFrame& frame) {
    int difference = 0;
    for (size_t x = 60; x < 96; ++x)
        difference += std::abs(ChartPixel(frame, x) - ChartPixel(frame, x + 6));
    return difference / 36;
}

TEST_F(StaticPreviewRender, KitGlassStripeOffsetGrowsWithIndexAndThickness) {
    const GlassChart chart;
    const auto view = OrthographicView();
    const auto background = renderer->Render(view, chart.background);
    const auto shift = [&](double ior, double thickness) {
        const auto frame = renderer->Render(view, chart.scene(ior, thickness));
        EXPECT_EQ(frame.depth32f, background.depth32f);
        return StripeShift(background, frame);
    };
    EXPECT_EQ(shift(1, .5), 0);
    EXPECT_EQ(shift(1.25, .5), 2);
    EXPECT_EQ(shift(1.8, .5), 4);
    EXPECT_EQ(shift(1.8, .75), 6);

    // Pan right up to the viewport edge. The displaced interior sample sees
    // a bright band. At x=155 the lookup would land offscreen and must show
    // the dark local band instead of stretching the bright last column.
    const auto edge = OrthographicView(2, -1.97);
    const auto local = renderer->Render(edge, chart.background);
    const auto offset = renderer->Render(edge, chart.scene(1.8, .75));
    ASSERT_GT(ChartPixel(local, 159) - ChartPixel(local, 155), 150);
    EXPECT_GT(ChartPixel(offset, 142) - ChartPixel(local, 142), 120);
    // At x=155 the slab fades back to the dark local band; only the ~0.03 linear Fresnel term
    // lifts the display byte under post.frag's power-2.2 encoding, far below the bright band.
    EXPECT_NEAR(
        DisplayToLinear(ChartPixel(offset, 155)), DisplayToLinear(ChartPixel(local, 155)), .04);
}

TEST_F(StaticPreviewRender, KitGlassAbsorbsPerChannelWithThicknessAndLinearMasks) {
    const GlassChart chart;
    const auto view = OrthographicView();
    const auto clear = renderer->Render(view, chart.scene(1, .5));
    const auto thin = renderer->Render(view, chart.scene(1, .5, 0, .5));
    const auto thick = renderer->Render(view, chart.scene(1, 1, 0, .5));
    const auto mapped = renderer->Render(view, chart.scene(1, .5, 0, .5, true));
    RecordProperty("clear_red", ChartPixel(clear, 64));
    RecordProperty("thin_red", ChartPixel(thin, 64));
    RecordProperty("thick_red", ChartPixel(thick, 64));
    for (const size_t x : {64u, 88u}) {
        const double light = DisplayToLinear(ChartPixel(clear, x));
        ASSERT_GT(ChartPixel(clear, x), 150);
        EXPECT_NEAR(DisplayToLinear(ChartPixel(thin, x)), light * .5, .02);
        EXPECT_NEAR(DisplayToLinear(ChartPixel(thick, x)), light * .25, .02);
        EXPECT_EQ(ChartPixel(thick, x, 2), ChartPixel(clear, x, 2));
        EXPECT_NEAR(DisplayToLinear(ChartPixel(mapped, x)), light * (x < 80 ? 1 : .25), .02);
        EXPECT_NEAR(DisplayToLinear(ChartPixel(mapped, x, 1)), light * (x < 80 ? .216 : .108), .02);
        EXPECT_NEAR(DisplayToLinear(ChartPixel(mapped, x, 2)), light * (x < 80 ? 1 : .5), .02);
    }
}

TEST_F(StaticPreviewRender, KitGlassFrostReducesStripeContrast) {
    const GlassChart chart;
    const auto view = OrthographicView();
    const int sharp = StripeContrast(renderer->Render(view, chart.scene(1.5, .5)));
    const int frosted = StripeContrast(renderer->Render(view, chart.scene(1.5, .5, 1)));
    RecordProperty("sharp_contrast", sharp);
    RecordProperty("frosted_contrast", frosted);
    ASSERT_GT(sharp, 150);
    EXPECT_LT(frosted, sharp / 2);

    auto mapped = chart.scene(1.5, .5, 1);
    auto surface = std::make_shared<StaticMaterial>(*mapped->draws.back().material);
    surface->textures[1].texture = Texture("smooth", {255, 0, 255, 255});
    mapped->draws.back().material = surface;
    EXPECT_EQ(StripeContrast(renderer->Render(view, mapped)), sharp);
}
TEST_F(StaticPreviewRender, MaskUsesNumericCutoffAndOpaqueIgnoresTextureAlpha) {
    auto material = Material();
    material->alpha_mode = StaticAlphaMode::Mask;
    material->textures[0].texture =
        Texture("alpha", {255, 255, 255, 0, 255, 255, 255, 255}, StaticEncoding::Srgb);
    auto mesh = Quad();
    mesh->vertices[0].uv[0] = 0;
    mesh->vertices[3].uv[0] = 0;
    mesh->vertices[1].uv[0] = 1;
    mesh->vertices[2].uv[0] = 1;
    const auto scene = Scene(material, mesh);
    const auto mask = renderer->Render(View(), scene);
    auto opaque = std::make_shared<StaticMaterial>(*material);
    opaque->alpha_mode = StaticAlphaMode::Opaque;
    auto changed = std::make_shared<StaticDrawSnapshot>(*scene);
    changed->revision = 2;
    changed->draws[0].material = opaque;
    const auto full = renderer->Render(View(), changed);
    EXPECT_GT(Coverage(full), Coverage(mask) * 18 / 10);
    auto zero = std::make_shared<StaticMaterial>(*material);
    zero->alpha_cutoff = 0;
    changed = std::make_shared<StaticDrawSnapshot>(*changed);
    changed->revision = 3;
    changed->draws[0].material = zero;
    EXPECT_EQ(Coverage(renderer->Render(View(), changed)), Coverage(full));
}
TEST_F(StaticPreviewRender, NormalBasisUsesRawUvAndNormalScaleChangesActualLighting) {
    auto material = Material();
    material->textures[2].texture = Texture("normal", {255, 128, 255, 255});
    auto mesh = Quad();
    mesh->vertices[0].uv[0] = 0;
    mesh->vertices[3].uv[0] = 0;
    mesh->vertices[1].uv[0] = 1;
    mesh->vertices[2].uv[0] = 1;
    auto scene = Scene(material, mesh);
    const auto original = renderer->Render(View(), scene);
    auto rotated = std::make_shared<StaticMaterial>(*material);
    rotated->textures[2].rotation = 1.5707963267948966;
    auto changed = std::make_shared<StaticDrawSnapshot>(*scene);
    changed->revision = 2;
    changed->draws[0].material = rotated;
    const auto rotation = renderer->Render(View(), changed);
    EXPECT_EQ(original.rgba8, rotation.rgba8);
    auto flat = std::make_shared<StaticMaterial>(*rotated);
    flat->normal_scale = 0;
    changed = std::make_shared<StaticDrawSnapshot>(*changed);
    changed->revision = 3;
    changed->draws[0].material = flat;
    EXPECT_NE(original.rgba8, renderer->Render(View(), changed).rgba8);
}
TEST_F(StaticPreviewRender, FullAffineMirrorPreservesWindingAndShearRemainsVisible) {
    auto scene = Scene();
    const auto original = renderer->Render(View(), scene);
    auto changed = std::make_shared<StaticDrawSnapshot>(*scene);
    changed->revision = 2;
    changed->draws[0].model[0] = -1;
    changed->draws[0].normal[0] = -1;
    changed->draws[0].reverse_front_face = true;
    const auto mirror = renderer->Render(View(), changed);
    EXPECT_EQ(Coverage(original), Coverage(mirror));
    changed = std::make_shared<StaticDrawSnapshot>(*changed);
    changed->revision = 3;
    changed->draws[0].model[4] = .3;
    const auto normal =
        glm::transpose(glm::inverse(glm::dmat3(glm::make_mat4(changed->draws[0].model.data()))));
    std::copy_n(glm::value_ptr(normal), 9, changed->draws[0].normal.begin());
    const auto shear = renderer->Render(View(), changed);
    EXPECT_GT(Coverage(shear), 1000u);
    EXPECT_NE(shear.coverage8, mirror.coverage8);
}
TEST_F(StaticPreviewRender, AuthoredRgbEmissionAndMaterialOcclusionReachProductionLighting) {
    auto material = Material();
    material->base_color = {0, 0, 0, 1};
    auto scene = Scene(material);
    const auto dark = renderer->Render(View(), scene);
    auto emission = std::make_shared<StaticMaterial>(*material);
    emission->emissive = {.2, 0, 0};
    auto changed = std::make_shared<StaticDrawSnapshot>(*scene);
    changed->revision = 2;
    changed->draws[0].material = emission;
    const auto glow = renderer->Render(View(), changed);
    EXPECT_GT(Sum(glow, 0), Sum(dark, 0));
    EXPECT_EQ(glow.depth32f, dark.depth32f);
    Luminumbra::TestSupport::GlowFixture fixture;
    double previous = -1;
    for (int intensity : {0, 1, 3, 8}) {
        fixture.profile["intensity"] = intensity;
        const auto profile = fixture.admit();
        double near_total = 0;
        for (std::size_t lod : {0u, 1u}) {
            auto bound = std::make_shared<StaticMaterial>(profile.material(lod, 0));
            const auto frame = renderer->Render(View(), Scene(bound));
            const auto count = Coverage(frame);
            ASSERT_GT(count, 1000u);
            std::vector<float> hdr(frame.coverage8.size());
            glReadBuffer(GL_COLOR_ATTACHMENT5);
            glReadPixels(0, 0, 160, 120, GL_RED, GL_FLOAT, hdr.data());
            const auto total = std::accumulate(hdr.begin(), hdr.end(), 0.);
            if (lod == 0) {
                EXPECT_GT(total, previous);
                EXPECT_NEAR(total / static_cast<double>(count), .1 * intensity, .001);
                previous = near_total = total;
            } else {
                EXPECT_NEAR(total, near_total, .1 * near_total);
            }
        }
    }
    auto ao = Material();
    ao->textures[3].texture = Texture("ao", {0, 0, 0, 255});
    changed = std::make_shared<StaticDrawSnapshot>(*scene);
    changed->revision = 3;
    changed->draws[0].material = ao;
    const auto occluded = renderer->Render(View(), changed);
    auto none = std::make_shared<StaticMaterial>(*ao);
    none->occlusion_strength = 0;
    changed = std::make_shared<StaticDrawSnapshot>(*changed);
    changed->revision = 4;
    changed->draws[0].material = none;
    EXPECT_GT(Sum(renderer->Render(View(), changed), 0), Sum(occluded, 0));
}
TEST_F(StaticPreviewRender, UnsupportedMaterialRefusesAndDoesNotConsumeFrameSequence) {
    auto scene = Scene();
    const auto original = renderer->Render(View(), scene);
    auto bad = Material();
    bad->alpha_mode = static_cast<StaticAlphaMode>(55);
    auto changed = std::make_shared<StaticDrawSnapshot>(*scene);
    changed->revision = 2;
    changed->draws[0].material = bad;
    EXPECT_THROW(renderer->Render(View(), changed), std::invalid_argument);
    const auto recovered = renderer->Render(View(), scene);
    EXPECT_EQ(recovered.sequence, 2u);
    EXPECT_EQ(recovered.rgba8, original.rgba8);
}
TEST_F(StaticPreviewRender, RepeatedFailedUploadsReleaseResourcesAndPreserveSuccessfulCache) {
    const auto scene = Scene();
    const auto original = renderer->Render(View(), scene);
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        std::weak_ptr<const StaticMesh> rejected_mesh;
        std::weak_ptr<const StaticTexture> rejected_texture;
        {
            auto mesh = Quad();
            mesh->identity = "rejected-mesh-" + std::to_string(attempt);
            auto material = Material();
            material->textures[0].texture =
                Texture("rejected-texture-" + std::to_string(attempt), {255, 0, 0, 255});
            // A bad last binding must not publish the new mesh or base-color texture.
            material->textures[4].sampler.mag_filter = 0;
            rejected_mesh = mesh;
            rejected_texture = material->textures[0].texture;
            EXPECT_THROW(renderer->Render(View(), Scene(material, mesh)), std::invalid_argument);
        }
        EXPECT_TRUE(rejected_mesh.expired());
        EXPECT_TRUE(rejected_texture.expired());
    }
    const auto recovered = renderer->Render(View(), scene);
    EXPECT_EQ(recovered.sequence, 2u);
    EXPECT_EQ(recovered.rgba8, original.rgba8);
    EXPECT_EQ(recovered.depth32f, original.depth32f);
    EXPECT_EQ(recovered.uploaded_meshes, 0u);
    EXPECT_EQ(recovered.uploaded_textures, 0u);
    EXPECT_EQ(recovered.updated_instances, 0u);
}
TEST_F(StaticPreviewRender, TerrainSnowPreservesAuthoredMaterialButStillAffectsLegacySurface) {
    RenderResourceRegistry resources;
    GBuffer gbuffer;
    LightingPass lighting;
    GLuint quad = 0, buffer = 0;
    struct Cleanup {
        RenderResourceRegistry& resources;
        GLuint& quad;
        GLuint& buffer;
        ~Cleanup() {
            resources.destroy_all_owned();
            glDeleteVertexArrays(1, &quad);
            glDeleteBuffers(1, &buffer);
        }
    } cleanup{resources, quad, buffer};
    constexpr unsigned width = 160, height = 120;
    CreateGBufferTargets(gbuffer, resources, width, height, true);
    glBindFramebuffer(GL_FRAMEBUFFER, RenderProbe::Framebuffer(gbuffer));
    const GLfloat position[]{0, 0, -3, 0}, normal[]{.5f, 1, 0, 0}, albedo[]{.2f, .05f, .1f, .8f},
        material[]{0, 1, 0, 0}, authored[]{0, 0, 0, 1}, zero[]{0, 0, 0, 0}, depth[]{.03f};
    for (const auto& [attachment, value] : std::array<std::pair<GLint, const GLfloat*>, 6>{
             {{0, position}, {1, normal}, {2, albedo}, {3, material}, {4, zero}, {5, authored}}})
        glClearBufferfv(GL_COLOR, attachment, value);
    glClearBufferfv(GL_DEPTH, 0, depth);
    const float vertices[]{-1, -1, 0, 0, 1, -1, 1, 0, -1, 1, 0, 1, 1, 1, 1, 1};
    glGenVertexArrays(1, &quad);
    glBindVertexArray(quad);
    glGenBuffers(1, &buffer);
    glBindBuffer(GL_ARRAY_BUFFER, buffer);
    glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);
    for (GLuint attribute = 0; attribute < 2; ++attribute) {
        glEnableVertexAttribArray(attribute);
        glVertexAttribPointer(attribute,
                              2,
                              GL_FLOAT,
                              GL_FALSE,
                              4 * sizeof(float),
                              reinterpret_cast<void*>(attribute * 2 * sizeof(float)));
    }
    lighting.init_shader(STATIC_PREVIEW_RESOURCE_ROOT);
    lighting.init_environment_brdf(resources);
    lighting.init_lighting_fbo(resources, width, height);
    const auto view = View();
    RenderContext context;
    context.render_view = &view;
    context.static_studio = true;
    context.screen_width = width;
    context.screen_height = height;
    context.registry = &resources;
    context.fullscreen.scene = resources.lit_scene();
    context.fullscreen.quad = RenderProbe::Quad(context, quad);
    context.gbuffer_position = gbuffer.position();
    context.gbuffer_normal = gbuffer.normal();
    context.gbuffer_albedo = gbuffer.albedo();
    context.gbuffer_material = gbuffer.material();
    context.fullscreen.sampled_depth = gbuffer.depth();
    context.authored_surface = gbuffer.authored();
    context.sun.direction = glm::normalize(glm::vec3(.35f, -.55f, -.75f));
    context.sun.color = glm::vec3(1);
    context.sky_ambient_color = glm::vec3(.22f);
    const auto render = [&] {
        lighting.execute(context);
        std::array<GLubyte, 4> pixel{};
        glBindFramebuffer(GL_READ_FRAMEBUFFER, RenderProbe::Framebuffer(lighting.lighting_fbo()));
        glReadPixels(width / 2, height / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel.data());
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        return pixel;
    };
    const auto baseline = render();
    context.snow_cover = 1;
    EXPECT_EQ(render(), baseline);
    glClearTexImage(RenderProbe::Name(gbuffer, gbuffer.authored()), 0, GL_RGBA, GL_FLOAT, zero);
    const auto legacy_snow = render();
    context.snow_cover = 0;
    EXPECT_NE(render(), legacy_snow);

    // The authored buffer stores linear radiance and 1 + the field response.
    // A uniform field must only brighten the explicitly responsive surface.
    context.sun.color = glm::vec3(0);
    context.sky_ambient_color = glm::vec3(.08f);
    context.aether_world_origin = {-8, -8};
    context.aether_cell_size = 16;
    context.aether_extent = 1;
    GLuint field = 0;
    glCreateTextures(GL_TEXTURE_2D, 1, &field);
    glTextureStorage2D(field, 1, GL_R32F, 1, 1);
    const float energy = 1;
    glClearTexImage(field, 0, GL_RED, GL_FLOAT, &energy);
    context.aether_field = RenderProbe::Texture(context, "aether_field", field);
    const auto field_pair = [&](float response, float radiance) {
        const GLfloat glow[]{radiance, 0, 0, 1 + response};
        glClearTexImage(RenderProbe::Name(gbuffer, gbuffer.authored()), 0, GL_RGBA, GL_FLOAT, glow);
        context.aether_active = false;
        auto off = render();
        context.aether_active = true;
        return std::pair{off, render()};
    };
    const auto soil = field_pair(0, 0);
    EXPECT_EQ(soil.first, soil.second);
    auto prior = soil;
    for (const auto level : {.03f, .09f, .24f}) {
        const auto current = field_pair(1, level);
        EXPECT_GT(current.first[0], prior.first[0]);
        EXPECT_GT(current.second[0], prior.second[0]);
        prior = current;
    }
    const auto unresponsive = field_pair(0, .09f);
    EXPECT_EQ(unresponsive.first, unresponsive.second);
    const auto crystal = field_pair(1, .09f);
    EXPECT_GT(crystal.second[0], crystal.first[0]) << "authored field response";
    // Controller-facing step risers and adjacent flat ground patches under
    // night sky and a roofed local lantern. Mark a full row on each side.
    using namespace Luminumbra::TestSupport;
    glClearTexImage(RenderProbe::Name(gbuffer, gbuffer.authored()), 0, GL_RGBA, GL_FLOAT, authored);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, RenderProbe::Framebuffer(gbuffer));
    glEnable(GL_SCISSOR_TEST);
    glScissor(0, 0, width, height / 2);
    const GLfloat riser[]{.5f, .5f, 0, 0};
    glClearBufferfv(GL_COLOR, 1, riser);
    glDisable(GL_SCISSOR_TEST);
    const std::vector<PointLight> lights{{{0, 2, -2.85f}, 6, {.7f, .9f, 1.f}, 5}};
    const auto pendant = CaveGlow().admit();
    for (bool cave : {false, true}) {
        context.point_lights = &lights;
        context.sky_ambient_color = glm::vec3(cave ? .01f : .12f);
        const auto route = [&](float reflectance) {
            const GLfloat stone[]{reflectance, reflectance, reflectance, .8f};
            glClearTexImage(
                RenderProbe::Name(gbuffer, gbuffer.albedo()), 0, GL_RGBA, GL_FLOAT, stone);
            render();
            std::array<RoutePixel, width> top{}, edge{};
            glReadPixels(0, height / 2 + 1, width, 1, GL_RGBA, GL_UNSIGNED_BYTE, top.data());
            glReadPixels(0, height / 2 - 1, width, 1, GL_RGBA, GL_UNSIGNED_BYTE, edge.data());
            std::vector<StepPair> pairs;
            for (std::size_t x = 0; x < width; ++x)
                pairs.push_back({edge[x], top[x]});
            return pairs;
        };
        const auto pairs = route(.2f);
        EXPECT_TRUE(Readable(pairs))
            << cave << " " << int(pairs[0].step[0]) << " " << int(pairs[0].ground[0]);
        // Replay the same marked patches with the admitted pendant selected
        // from authored draws at each level. Preserve the independent lamp control.
        for (std::size_t lod = 0; lod < pendant.levels.size(); ++lod) {
            StaticDrawSnapshot draws;
            auto& draw = draws.draws.emplace_back();
            draw.key.instance_id = "cave_pendant";
            draw.model[13] = 2;
            draw.model[14] = -2.85;
            draw.material = std::make_shared<StaticMaterial>(pendant.material(lod, 0));
            std::vector<Landmark> sites;
            OfferAuthoredLights(sites, draws, glm::vec3(0));
            ASSERT_EQ(sites.size(), 1u);
            const std::vector<PointLight> selected{sites.front().light};
            context.point_lights = &selected;
            EXPECT_TRUE(Readable(route(.2f))) << "cave " << cave << " LOD " << lod;
            context.point_lights = &lights;
        }
        auto clipped = pairs;
        for (std::size_t i = 0; i < 4; ++i)
            clipped[i].ground = {255, 255, 255, 255};
        EXPECT_FALSE(Readable(clipped));
        auto washed = pairs;
        for (auto& pair : washed)
            pair.step = pair.ground;
        EXPECT_FALSE(Readable(washed));
        for (auto& pair : washed)
            pair = {{0, 0, 0, 255}, {0, 0, 0, 255}};
        EXPECT_FALSE(Readable(washed));
    }
    glDeleteTextures(1, &field);
}
// Edge wear, grime, layering and macro tint (baked wear channel). Texel order is
// convex, concave, cavity (255 = open), relief (128 = flat).
using WearTexel = std::array<std::uint8_t, 4>;
constexpr WearTexel kNeutralWear{0, 0, 255, 128};
std::shared_ptr<StaticMesh> WearQuad(const std::string& identity, WearTexel texel) {
    auto mesh = Quad();
    mesh->identity = identity;
    mesh->wear.assign(mesh->vertices.size(), texel);
    return mesh;
}
StaticWearKnobs WearKnobs() {
    StaticWearKnobs knobs;
    knobs.enabled = true;
    knobs.edge_gain = 1;
    knobs.edge_threshold = .2;
    knobs.grime_gain = 1;
    knobs.grime_threshold = .2;
    knobs.layer_albedo = {.9, .9, .9};
    knobs.layer_roughness = .5;
    knobs.layer_metallic = 0;
    knobs.grime_color = {.2, .2, .2};
    knobs.grime_roughness = .2;
    knobs.layer_contrast = 2;
    knobs.layer_height_influence = .5;
    knobs.cavity_ao = .5;
    knobs.macro_amplitude = 0;
    knobs.macro_scale = 1.5;
    return knobs;
}
std::shared_ptr<StaticMaterial> WearMaterial(const StaticWearKnobs& knobs) {
    auto material = Material();
    material->base_color = {.3, .3, .3, 1};
    material->wear = knobs;
    return material;
}
std::uint64_t WearRed(StaticRenderer& renderer,
                      const std::string& identity,
                      WearTexel texel,
                      const StaticWearKnobs& knobs) {
    return Sum(renderer.Render(View(), Scene(WearMaterial(knobs), WearQuad(identity, texel))), 0);
}
TEST_F(StaticPreviewRender, WearOffRendersByteIdenticalToTheUnwornMaterial) {
    const auto plain = renderer->Render(View(), Scene(WearMaterial({}), Quad()));
    // Enabled knobs on a mesh without bake data change nothing.
    const auto unbaked = renderer->Render(View(), Scene(WearMaterial(WearKnobs()), Quad()));
    EXPECT_EQ(unbaked.rgba8, plain.rgba8);
    // A baked mesh under a material that does not enable wear changes nothing either.
    const auto disabled =
        renderer->Render(View(), Scene(WearMaterial({}), WearQuad("disabled", {255, 255, 0, 255})));
    EXPECT_EQ(disabled.rgba8, plain.rgba8);
    auto off = WearKnobs();
    off.enabled = false;
    const auto flagged =
        renderer->Render(View(), Scene(WearMaterial(off), WearQuad("flagged", {255, 255, 0, 255})));
    EXPECT_EQ(flagged.rgba8, plain.rgba8);
    // Neutral bake data with macro tint off is a no-op even when wear is on.
    const auto neutral = renderer->Render(
        View(), Scene(WearMaterial(WearKnobs()), WearQuad("neutral", kNeutralWear)));
    EXPECT_EQ(neutral.rgba8, plain.rgba8);
}
TEST_F(StaticPreviewRender, ConvexEdgesExposeTheWearLayerWithinMeasuredLimits) {
    const auto base = WearRed(*renderer, "edge-none", kNeutralWear, WearKnobs());
    const auto full = WearRed(*renderer, "edge-full", {255, 0, 255, 128}, WearKnobs());
    auto half_knobs = WearKnobs();
    half_knobs.edge_gain = .55;
    const auto half = WearRed(*renderer, "edge-half", {255, 0, 255, 128}, half_knobs);
    auto weak = WearKnobs();
    weak.edge_gain = 0;
    const auto none = WearRed(*renderer, "edge-gain-zero", {255, 0, 255, 128}, weak);
    EXPECT_EQ(none, base);
    // Measured on software GL: the exposed layer lifts the whole-frame red sum by
    // about 1.32x at full gain and about 1.26x at half gain (the lit quad is a
    // fraction of the frame); the limits leave room for rasterizer differences.
    EXPECT_GT(half * 100, base * 115);
    EXPECT_LT(half * 100, base * 140);
    EXPECT_GT(full, half);
    EXPECT_GT(full * 100, base * 125);
    EXPECT_LT(full * 100, base * 150);
}
TEST_F(StaticPreviewRender, CrevicesDarkenWithGrimeWithinMeasuredLimits) {
    const auto base = WearRed(*renderer, "grime-none", kNeutralWear, WearKnobs());
    const auto grime = WearRed(*renderer, "grime-full", {0, 255, 30, 128}, WearKnobs());
    auto no_gain = WearKnobs();
    no_gain.grime_gain = 0;
    no_gain.cavity_ao = 0;
    EXPECT_EQ(WearRed(*renderer, "grime-gain-zero", {0, 255, 30, 128}, no_gain), base);
    // Measured: full crevice grime keeps about 40 percent of the unworn frame sum.
    EXPECT_GT(grime * 100, base * 30);
    EXPECT_LT(grime * 100, base * 50);
    // Grime never touches an exposed edge layer.
    const auto edge = WearRed(*renderer, "grime-edge", {255, 255, 30, 128}, WearKnobs());
    const auto edge_only = WearRed(*renderer, "grime-edge-only", {255, 0, 255, 128}, WearKnobs());
    EXPECT_GT(edge, grime * 2);
    EXPECT_GT(edge * 100, edge_only * 95);
}
TEST_F(StaticPreviewRender, ReliefHeightBlendWearsRaisedAreasFirst) {
    const WearTexel raised{140, 0, 255, 255};
    const WearTexel sunken{140, 0, 255, 1};
    auto knobs = WearKnobs();
    knobs.layer_height_influence = 1;
    knobs.layer_contrast = 4;
    const auto high = WearRed(*renderer, "relief-high", raised, knobs);
    const auto low = WearRed(*renderer, "relief-low", sunken, knobs);
    EXPECT_GT(high, low);
    // Measured: the raised texel is worn through, the sunken one stays unworn.
    EXPECT_GT(high * 100, WearRed(*renderer, "relief-neutral", kNeutralWear, knobs) * 125);
    EXPECT_EQ(low, WearRed(*renderer, "relief-neutral-low", kNeutralWear, knobs));
    knobs.layer_height_influence = 0;
    EXPECT_EQ(WearRed(*renderer, "relief-high-flat", raised, knobs),
              WearRed(*renderer, "relief-low-flat", sunken, knobs));
}
TEST_F(StaticPreviewRender, MacroTintVariesAcrossTheSurfaceAndStaysBounded) {
    const auto plain = renderer->Render(View(), Scene(WearMaterial(WearKnobs()), Quad()));
    double previous_total = 0;
    for (const double amplitude : {.1, .2}) {
        auto knobs = WearKnobs();
        knobs.macro_amplitude = amplitude;
        knobs.macro_scale = 1.5;
        const auto tinted =
            renderer->Render(View(),
                             Scene(WearMaterial(knobs),
                                   WearQuad("macro-" + std::to_string(amplitude), kNeutralWear)));
        ASSERT_EQ(tinted.coverage8, plain.coverage8);
        size_t changed = 0;
        double total = 0;
        for (size_t i = 0; i < plain.coverage8.size(); ++i) {
            if (!plain.coverage8[i])
                continue;
            for (size_t channel = 0; channel < 3; ++channel) {
                const double before = plain.rgba8[i * 4 + channel];
                const double after = tinted.rgba8[i * 4 + channel];
                // Lighting is monotonic and sublinear in albedo, so the bound is the
                // albedo bound: 1.5 * amplitude of the untinted value, plus rounding.
                EXPECT_LE(std::abs(after - before), before * 1.5 * amplitude + 2) << i;
                total += std::abs(after - before);
            }
            changed += tinted.rgba8[i * 4] != plain.rgba8[i * 4];
        }
        // Measured: about 82 percent of covered pixels change, and the summed change
        // doubles with the amplitude.
        EXPECT_GT(changed * 100, Coverage(plain) * 70) << amplitude;
        if (previous_total > 0) {
            EXPECT_GT(total, previous_total * 1.7);
            EXPECT_LT(total, previous_total * 2.2);
        }
        previous_total = total;
    }
}
} // namespace
