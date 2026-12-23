#include "rhi_8_fixture.h"

#include "app/MenuScreens.h"
#include "app/WindowModeControls.h"
#include "luminumbra_common/game/PhotoMode.h"
#include "rendering/PixelIo.h"
#include "rendering/rhi/ProgramInspection.h"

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
using namespace Luminumbra::Rendering;
using TestSupport::DiagnosticScene;

TEST(RhiMigration, InspectEditAndPhoto) {
    luminumbra_shieldrt::HiddenGlContext context("inspection");
    ASSERT_TRUE(context.ready()) << context.error();
    DiagnosticScene scene;
    auto& shader = *scene.shader;
    ASSERT_TRUE(shader.IsValid()) << shader.Diagnostic();
    std::ofstream(scene.fragment.Path()) << R"(#version 450 core
layout(location=0) out vec4 color;
uniform float u_gain = 0.5;
uniform vec2 u_delta = vec2(2, 3);
uniform vec3 u_baseColor = vec3(4, 5, 6);
uniform vec4 u_rowColor = vec4(7, 8, 9, 10);
uniform int u_bias = -1;
uniform bool u_enabled = false;
uniform mat2 u_axes = mat2(1.0);
uniform float u_weights[2] = float[2](1.0, 1.0);
void main() {
    vec2 p = u_axes * floor(gl_FragCoord.xy);
    vec3 rgb = u_baseColor + vec3(u_delta, float(u_bias)) * p.x
               + u_rowColor.rgb * u_rowColor.a * p.y;
    color = vec4(u_enabled ? rgb * u_gain * u_weights[int(p.y)] / 255.0 : vec3(0), 1);
})";
    ASSERT_TRUE(shader.Reload()) << shader.Diagnostic();
    EXPECT_TRUE(Rhi::inspect_uniforms({}).empty());
    const auto generation = shader.handle();
    const auto uniforms = Rhi::inspect_uniforms(generation);
    struct UniformEditCase {
        const char* name;
        Rhi::UniformValue initial, edited;
    };
    const std::array edits{
        UniformEditCase{"u_gain", 0.5f, 1.0f},
        UniformEditCase{"u_delta", Vec2{2, 3}, Vec2{1, 2}},
        UniformEditCase{"u_baseColor", Vec3{4, 5, 6}, Vec3{11, 22, 33}},
        UniformEditCase{"u_rowColor", Vec4{7, 8, 9, 10}, Vec4{40, 50, 60, 2}},
        UniformEditCase{"u_bias", -1, 3},
        UniformEditCase{"u_enabled", false, true},
    };
    ASSERT_EQ(uniforms.size(), edits.size());
    constexpr int width = 3, height = 2;
    scene.draw(0, width, height, shader);
    std::vector<unsigned char> pixels;
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    ASSERT_TRUE(Client::App::ReadPhotoCapturePixels(width, height, pixels));
    EXPECT_EQ(pixels, std::vector<unsigned char>(18, 0));
    scene.capture.plane("disabled", width, height, "rgb8", 9, std::as_bytes(std::span(pixels)));

    glUseProgram(0);
    for (const auto& edit : edits) {
        const auto it = std::ranges::find(uniforms, edit.name, &Rhi::InspectedUniform::name);
        ASSERT_NE(it, uniforms.end()) << edit.name;
        EXPECT_EQ(it->value(), edit.initial) << edit.name;
        ASSERT_TRUE(it->edit(edit.edited)) << edit.name;
    }
    const auto edited = Rhi::inspect_uniforms(generation);
    for (const auto& edit : edits) {
        const auto it = std::ranges::find(edited, edit.name, &Rhi::InspectedUniform::name);
        ASSERT_NE(it, edited.end()) << edit.name;
        EXPECT_EQ(it->value(), edit.edited) << edit.name;
    }
    EXPECT_EQ(DiagnosticScene::state(GL_CURRENT_PROGRAM), 0);
    ASSERT_EQ(glGetError(), GL_NO_ERROR);

    scene.draw(0, width, height, shader);
    glReadBuffer(GL_FRONT);
    glPixelStorei(GL_PACK_ALIGNMENT, 8);
    glPixelStorei(GL_PACK_ROW_LENGTH, 13);
    GLuint pack = 0;
    glCreateBuffers(1, &pack);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, pack);
    const auto check_pack = [pack] {
        EXPECT_EQ(DiagnosticScene::state(GL_READ_BUFFER), GL_FRONT);
        EXPECT_EQ(DiagnosticScene::state(GL_PACK_ALIGNMENT), 8);
        EXPECT_EQ(DiagnosticScene::state(GL_PACK_ROW_LENGTH), 13);
        EXPECT_EQ(DiagnosticScene::state(GL_PIXEL_PACK_BUFFER_BINDING), static_cast<GLint>(pack));
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };
    ASSERT_EQ(glGetError(), GL_NO_ERROR);
    ASSERT_TRUE(Client::App::ReadPhotoCapturePixels(width, height, pixels));
    check_pack();
    const std::vector<unsigned char> rgb{
        11, 22, 33, 12, 24, 36, 13, 26, 39, 91, 122, 153, 92, 124, 156, 93, 126, 159};
    EXPECT_EQ(pixels, rgb);
    scene.capture.plane("photo", width, height, "rgb8", 9, std::as_bytes(std::span(pixels)));
    const TestSupport::ScopedTempFile menu("inspection-", ".ppm");
    const auto root = menu.Path().parent_path();
    PhotoCaptureAllocator allocator;
    ASSERT_EQ(allocator.Persist(root, width, height, pixels, luminumbra::game::PhotoSidecar{}), 1);
    ASSERT_TRUE(Client::App::WritePixelBufferPpm(menu.Path(), width, height));
    check_pack();
    glDeleteBuffers(1, &pack);
    const std::string header = "P6\n3 2\n255\n";
    std::vector<unsigned char> ppm(header.begin(), header.end());
    ppm.insert(ppm.end(), rgb.begin() + 9, rgb.end());
    ppm.insert(ppm.end(), rgb.begin(), rgb.begin() + 9);
    for (const auto& path : {menu.Path(), root / "photos/photo-1/image.ppm"}) {
        std::ifstream input(path, std::ios::binary);
        ASSERT_TRUE(input) << path;
        const std::vector<unsigned char> bytes{std::istreambuf_iterator<char>(input), {}};
        EXPECT_EQ(bytes, ppm) << path;
        scene.artifact(path == menu.Path() ? "menu.ppm" : "photo.ppm", path);
    }

    // A second successful swap lets the registry reuse the original slot.
    glUseProgram(0);
    ASSERT_TRUE(shader.Reload()) << shader.Diagnostic();
    ASSERT_TRUE(shader.Reload()) << shader.Diagnostic();
    EXPECT_NE(generation, shader.handle());
    EXPECT_TRUE(Rhi::inspect_uniforms(generation).empty());
    for (const auto& uniform : edited)
        EXPECT_FALSE(uniform.edit(uniform.value())) << uniform.name();
    const auto fresh = Rhi::inspect_uniforms(shader.handle());
    for (const auto& edit : edits) {
        const auto it = std::ranges::find(fresh, edit.name, &Rhi::InspectedUniform::name);
        ASSERT_NE(it, fresh.end()) << edit.name;
        EXPECT_EQ(it->value(), edit.initial) << edit.name;
    }
    const auto flag = std::ranges::find(fresh, "u_enabled", &Rhi::InspectedUniform::name);
    ASSERT_NE(flag, fresh.end());
    EXPECT_FALSE(flag->edit(1));
    EXPECT_TRUE(flag->edit(true));
    scene.capture.finish(scene.draws, 0, "window/front/pack-restored", glGetError());
}

} // namespace
