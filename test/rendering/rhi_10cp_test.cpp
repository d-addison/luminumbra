#include "pass_resource_probe.h"
#include "rhi_8_fixture.h"

#include "rendering/GBuffer.h"
#include "rendering/RenderResourceRegistry.h"
#include "rendering/rhi/GBufferDraw.h"
#include "rendering/rhi/ImGuiBackend.h"
#include "rendering/rhi/ProgramInspection.h"
#include "rendering/rhi/ReadPixels.h"
#include "rendering/rhi/WindowHost.h"

#include <array>
#include <fstream>
#include <imgui.h>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace {
using namespace Luminumbra::Rendering;
using Luminumbra::TestSupport::DiagnosticScene;

constexpr int width = 17, height = 12;
constexpr Rhi::Extent extent{width, height};

// Exercise the real renderer over a small part of the back buffer. The pixel
// at (2,7) is covered, while (13,3) must retain the scene.
void draw_overlay(DiagnosticScene& scene) {
    ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {width, height};
    io.DisplayFramebufferScale = {1, 1};
    if (!Rhi::ImGuiBackend::initialize()) {
        ImGui::DestroyContext();
        FAIL() << "ImGui renderer initialization failed";
    }
    Rhi::ImGuiBackend::new_frame();
    ImGui::NewFrame();
    ImGui::GetForegroundDrawList()->AddRectFilled({1, 2}, {5, 7}, IM_COL32(12, 34, 56, 255));
    ImGui::Render();
    const auto* data = ImGui::GetDrawData();
    EXPECT_GT(data->TotalVtxCount, 0);
    for (const auto* list : data->CmdLists) {
        for (const auto& command : list->CmdBuffer) {
            if (command.ElemCount && !command.UserCallback)
                ++scene.draws;
        }
    }
    Rhi::ImGuiBackend::render(ImGui::GetDrawData());
    Rhi::ImGuiBackend::shutdown();
    ImGui::DestroyContext();
}

// The readbacks agree with each other and with the shader's known output.
struct CapturedPixels {
    const std::vector<float>& depth;
    const std::vector<float>& positions;
    const std::vector<unsigned char>& normals;
    const std::vector<unsigned char>& albedo;
    const std::vector<unsigned char>& clean;
    const std::vector<float>& expected_normal;
    const std::vector<float>& expected_albedo;
};

void check_captured_pixels(const GBuffer& gb, const CapturedPixels& captured) {
    const auto& [depth, positions, normals, albedo, clean, expected_normal, expected_albedo] =
        captured;
    for (const auto& [x, y] : {std::pair{2u, 7u}, std::pair{13u, 3u}}) {
        const auto probe = Rhi::read_gbuffer_probe(gb, extent, x, y);
        if (!probe) {
            FAIL() << "probe is missing";
        }
        const auto pixel = y * width + x;
        const auto column = static_cast<float>(x);
        const auto row = static_cast<float>(y);
        EXPECT_EQ(probe->depth, depth[pixel]);
        EXPECT_EQ(probe->depth, 0.25f + row / 32.0f);
        EXPECT_EQ(probe->position, (std::array<float, 3>{1, row / 16.0f, column / 32.0f}));
        EXPECT_EQ(normals[pixel * 4 + 3], x < 3 ? 200 : 6);
        for (unsigned i = 0; i < 3; ++i) {
            EXPECT_EQ(probe->albedo[i], expected_albedo[pixel * 3 + i]);
            EXPECT_EQ(positions[pixel * 3 + i], probe->position[i]);
            EXPECT_EQ(albedo[pixel * 3 + i], clean[pixel * 3 + 2 - i]);
        }
        for (unsigned i = 0; i < 4; ++i)
            EXPECT_EQ(probe->normal[i], expected_normal[pixel * 4 + i]);
    }
}

// Readbacks must leave the caller's pack settings alone.
void expect_pack_state(GLuint pack) {
    EXPECT_EQ(DiagnosticScene::state(GL_READ_BUFFER), GL_COLOR_ATTACHMENT2);
    EXPECT_EQ(DiagnosticScene::state(GL_PIXEL_PACK_BUFFER_BINDING), static_cast<GLint>(pack));
    EXPECT_EQ(DiagnosticScene::state(GL_PACK_ALIGNMENT), 8);
    EXPECT_EQ(DiagnosticScene::state(GL_PACK_ROW_LENGTH), 23);
    EXPECT_EQ(DiagnosticScene::state(GL_PACK_SKIP_ROWS), 2);
}

// The overlay covers (2,7) and leaves the scene at (13,3).
void expect_overlay_pixels(const std::vector<unsigned char>& rgb,
                           const std::vector<unsigned char>& clean) {
    EXPECT_NE(rgb, clean);
    constexpr auto offset = 3 * (7 * width + 2);
    EXPECT_EQ(rgb[offset], 12);
    EXPECT_EQ(rgb[offset + 1], 34);
    EXPECT_EQ(rgb[offset + 2], 56);
    EXPECT_EQ(rgb[3 * (3 * width + 13)], 255);
}

TEST(RhiMigration, HostCaptureAfterResize) {
    Rhi::WindowHost host;
    ASSERT_TRUE(host.initialize());
    ASSERT_NE(host.create({.width = width, .height = height, .hidden = true}), nullptr);
    ASSERT_TRUE(host.load_graphics());
    DiagnosticScene scene;
    auto& shader = *scene.shader;
    ASSERT_TRUE(shader.IsValid()) << shader.Diagnostic();
    RenderResourceRegistry resources;
    GBuffer gb;
    constexpr Rhi::Extent old_extent{9, 8};
    Rhi::create_gbuffer(gb, resources, old_extent, false);
    ASSERT_TRUE(resources.valid(gb.target));
    scene.draw(RenderProbe::Framebuffer(gb), old_extent.width, old_extent.height, shader);
    ASSERT_TRUE(Rhi::read_gbuffer_probe(gb, old_extent, 2, 7));
    const auto retired = gb;
    ASSERT_TRUE(Rhi::resize_gbuffer(gb, resources, extent));
    EXPECT_FALSE(Rhi::read_gbuffer_probe(retired, old_extent, 2, 7));
    EXPECT_FALSE(Rhi::read_gbuffer_probe(gb, old_extent, 2, 7));
    EXPECT_FALSE(Rhi::read_gbuffer_probe(gb, extent, width, 0));
    EXPECT_FALSE(Rhi::read_gbuffer_probe(gb, extent, 0, height));
    std::vector<unsigned char> normals, albedo;
    std::vector<float> positions;
    EXPECT_FALSE(Rhi::read_capture_normals(gb, old_extent, normals));
    EXPECT_FALSE(Rhi::read_capture_surface(retired, old_extent, positions, albedo));

    std::ofstream(scene.fragment.Path()) << R"(#version 450 core
layout(location=0) out vec4 color;
layout(location=1) out vec4 normal;
layout(location=2) out vec4 albedo;
uniform mat4 view = mat4(1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16);
uniform vec3 u_viewPos = vec3(1,16,32);
void main() {
    vec2 p = floor(gl_FragCoord.xy);
    color = vec4(view[0][0] * u_viewPos.x, p.y / u_viewPos.y, p.x / u_viewPos.z, 1);
    normal = vec4(p.x * 10, p.y * 17, 119, p.x < 3 ? 200 : 6) / 255.0;
    albedo = color.bgra;
    gl_FragDepth = 0.25 + p.y / 32.0;
})";
    glUseProgram(0);
    ASSERT_TRUE(shader.Reload()) << shader.Diagnostic();
    const auto old_program = shader.handle();
    std::array<float, 16> view{};
    std::array<float, 3> eye{};
    ASSERT_TRUE(Rhi::inspect_constant(old_program, "view", view));
    ASSERT_TRUE(shader.Reload()) << shader.Diagnostic();
    EXPECT_FALSE(Rhi::inspect_constant(old_program, "view", view));
    EXPECT_FALSE(Rhi::inspect_constant(shader.handle(), "view", eye));
    EXPECT_FALSE(Rhi::inspect_constant(shader.handle(), "missing", eye));

    host.begin_frame();
    scene.draw(RenderProbe::Framebuffer(gb), width, height, shader);
    std::vector<float> depth(width * height);
    std::vector<float> expected_normal(width * height * 4), expected_albedo(width * height * 3);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadBuffer(GL_COLOR_ATTACHMENT1);
    glReadPixels(0, 0, width, height, GL_RGBA, GL_FLOAT, expected_normal.data());
    glReadBuffer(GL_COLOR_ATTACHMENT2);
    glReadPixels(0, 0, width, height, GL_RGB, GL_FLOAT, expected_albedo.data());
    scene.draw(0, width, height, shader);
    std::vector<unsigned char> clean;
    EXPECT_FALSE(Rhi::read_backbuffer_rgb8(host, old_extent.width, old_extent.height, clean));
    EXPECT_TRUE(clean.empty());
    for (const bool ui : {false, true}) {
        if (ui) {
            ASSERT_NO_FATAL_FAILURE(draw_overlay(scene));
        }
        glReadBuffer(GL_BACK);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        std::vector<unsigned char> reference(width * height * 3);
        glReadPixels(0, 0, width, height, GL_RGB, GL_UNSIGNED_BYTE, reference.data());
        glReadBuffer(GL_FRONT);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, RenderProbe::Framebuffer(gb));
        glReadBuffer(GL_COLOR_ATTACHMENT2);
        glPixelStorei(GL_PACK_ALIGNMENT, 8);
        glPixelStorei(GL_PACK_ROW_LENGTH, 23);
        glPixelStorei(GL_PACK_SKIP_ROWS, 2);
        GLuint pack = 0;
        glCreateBuffers(1, &pack);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, pack);
        ASSERT_EQ(glGetError(), GL_NO_ERROR);

        std::vector<unsigned char> rgb;
        ASSERT_TRUE(Rhi::read_backbuffer_rgb8(host, width, height, rgb));
        ASSERT_EQ(rgb, reference);
        if (ui) {
            expect_overlay_pixels(rgb, clean);
        } else {
            clean = rgb;
        }
        scene.capture.plane(
            ui ? "ui" : "scene", width, height, "rgb8", width * 3, std::as_bytes(std::span(rgb)));
        ASSERT_TRUE(Rhi::read_capture_depth(gb, extent, depth));
        ASSERT_TRUE(Rhi::read_capture_surface(gb, extent, positions, albedo));
        ASSERT_TRUE(Rhi::read_capture_normals(gb, extent, normals));
        ASSERT_EQ(positions.size(), clean.size());
        ASSERT_EQ(albedo.size(), clean.size());
        ASSERT_EQ(normals.size(), width * height * 4u);
        ASSERT_TRUE(Rhi::inspect_constant(shader.handle(), "view", view));
        ASSERT_TRUE(Rhi::inspect_constant(shader.handle(), "u_viewPos", eye));
        EXPECT_EQ(view,
                  (std::to_array<float>({1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16})));
        EXPECT_EQ(eye, (std::array<float, 3>{1, 16, 32}));
        ASSERT_NO_FATAL_FAILURE(check_captured_pixels(
            gb, {depth, positions, normals, albedo, clean, expected_normal, expected_albedo}));
        expect_pack_state(pack);
        glDeleteBuffers(1, &pack);
        glPixelStorei(GL_PACK_ROW_LENGTH, 0);
        glPixelStorei(GL_PACK_SKIP_ROWS, 0);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        EXPECT_EQ(DiagnosticScene::state(GL_READ_BUFFER), GL_FRONT);
    }
    scene.capture.plane("view", 4, 4, "r32f", 16, std::as_bytes(std::span(view)));
    scene.capture.plane("eye", 3, 1, "r32f", 12, std::as_bytes(std::span(eye)));
    scene.capture.plane("depth", width, height, "r32f", width * 4, std::as_bytes(std::span(depth)));
    scene.capture.plane(
        "position", width, height, "rgb32f", width * 12, std::as_bytes(std::span(positions)));
    scene.capture.plane(
        "normal", width, height, "rgba8", width * 4, std::as_bytes(std::span(normals)));
    scene.capture.plane(
        "albedo", width, height, "rgb8", width * 3, std::as_bytes(std::span(albedo)));
    ASSERT_TRUE(host.present());
    EXPECT_FALSE(Rhi::read_backbuffer_rgb8(host, width, height, clean));
    Rhi::destroy_gbuffer(gb, resources);
    scene.capture.finish(scene.draws, 0, "window/front/pack-restored", glGetError());
}

// Use real GLFW swaps and override surface observations only for conditions
// that cannot be forced reliably on a hidden window without a window manager.
class ObservedWindowHost final : public Rhi::WindowHost {
public:
    std::optional<Framebuffer> surface;
    std::vector<int> intervals;
    unsigned swaps = 0;

private:
    Framebuffer framebuffer() const override {
        return surface ? *surface : WindowHost::framebuffer();
    }
    void swap_buffers() override {
        ++swaps;
        WindowHost::swap_buffers();
    }
    void apply_swap_interval(int interval) override {
        intervals.push_back(interval);
        WindowHost::apply_swap_interval(interval);
    }
};

TEST(RhiMigration, WindowPresentOnce) {
    ObservedWindowHost host;
    ASSERT_TRUE(host.initialize());
    ASSERT_NE(host.create({.width = width, .height = height, .hidden = true}), nullptr);
    ASSERT_TRUE(host.load_graphics());
    host.set_swap_interval(0);
    host.set_swap_interval(0);
    host.set_swap_interval(1);
    host.set_swap_interval(0);
    EXPECT_EQ(host.intervals, (std::vector<int>{0, 1, 0}));
    EXPECT_FALSE(host.present());
    {
        DiagnosticScene scene;
        ASSERT_TRUE(scene.shader->IsValid());
        host.begin_frame();
        host.clear({0, 1, 0, 1});
        scene.draw(0, width, height, *scene.shader);
        ASSERT_NO_FATAL_FAILURE(draw_overlay(scene));
        std::vector<unsigned char> rgb;
        ASSERT_TRUE(Rhi::read_backbuffer_rgb8(host, width, height, rgb));
        ASSERT_EQ(rgb.size(), width * height * 3u);
        EXPECT_EQ(rgb[3 * (7 * width + 2)], 12);
        EXPECT_EQ(rgb[3 * (3 * width + 13)], 255);
        scene.capture.plane(
            "composed", width, height, "rgb8", width * 3, std::as_bytes(std::span(rgb)));
        EXPECT_EQ(host.swaps, 0u);
        ASSERT_TRUE(host.present());
        EXPECT_FALSE(host.present());
        EXPECT_EQ(host.swaps, 1u);
        scene.capture.finish(scene.draws, 0, "presented", glGetError());
    }
    host.begin_frame();
    host.surface.emplace(width, height, true);
    EXPECT_FALSE(host.present());
    host.begin_frame();
    EXPECT_FALSE(host.present());
    host.surface.emplace(0, height, false);
    host.begin_frame();
    EXPECT_FALSE(host.present());
    host.surface.emplace(width, 0, false);
    host.begin_frame();
    EXPECT_FALSE(host.present());
    host.surface.reset();
    host.begin_frame();
    host.surface.emplace(width + 1, height, false);
    std::vector<unsigned char> stale;
    EXPECT_FALSE(Rhi::read_backbuffer_rgb8(host, width, height, stale));
    EXPECT_FALSE(host.present());
    host.surface.reset();
    EXPECT_FALSE(host.present());
    EXPECT_EQ(host.swaps, 1u);
    host.begin_frame();
    host.clear();
    EXPECT_TRUE(host.present());
    EXPECT_EQ(host.swaps, 2u);
    host.shutdown();
    host.shutdown();
    ASSERT_TRUE(host.initialize());
    ASSERT_NE(host.create({.width = width, .height = height, .preview = true}), nullptr);
    ASSERT_TRUE(host.load_graphics());
    EXPECT_EQ(DiagnosticScene::state(GL_DOUBLEBUFFER), GL_FALSE);
    host.set_swap_interval(1);
    host.begin_frame();
    EXPECT_FALSE(host.present());
    EXPECT_EQ(host.intervals.size(), 3u);
    EXPECT_EQ(host.swaps, 2u);
}
} // namespace
