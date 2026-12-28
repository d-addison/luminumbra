#include "rendering/Camera.h"
#include "rendering/PassShaderLayouts.h"
#include "rendering/passes/AerialPass.h"
#include "rendering/passes/GodRaysPass.h"
#include "rhi_vulkan_pass_fixture.h"

#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>

// Whole production passes, run once on OpenGL and once on Vulkan from the same
// inputs. A software driver is enough.
namespace {
using namespace VulkanTest;

TEST_F(RhiVulkanPass, GodRaysAndAerialMatchOpenGl) {
    Camera camera;
    RenderContext ctx;
    ctx.camera = &camera;
    ctx.screen_width = width * 2;
    ctx.screen_height = height * 2;
    ctx.internal_width = width;
    ctx.internal_height = height;
    ctx.registry = &registry;
    output("lighting_fbo");
    Resources::import_texture(registry, "lighting_color", target);
    image("lighting_opaque_color", pattern(0));
    // Sky above, ground below: only the sky feeds the shafts.
    auto depth = solid(0);
    for (std::size_t i = 0; i < bytes / 4; i += 4)
        depth[i] = 1;
    image("gbuffer_depth", depth);
    ctx.fullscreen = Resources::fullscreen_inputs(registry, vertex_array);
    ASSERT_TRUE(draws->bind_quad(ctx.fullscreen_inputs().quad, corners));
    ctx.sky_view = image("sky_view_lut", pattern(13));
    ctx.transmittance = image("transmittance_lut", pattern(29));
    ctx.sun_uv_x = 0.4f;
    ctx.sun_uv_y = 0.7f;
    ctx.sun_visible = 1;
    GodRaysPass rays;
    AerialPass aerial;
    rays.init_shader(LUMINUMBRA_SOURCE_ROOT);
    aerial.init_shader(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(rays.shader() && rays.shader()->IsValid());
    ASSERT_TRUE(aerial.shader() && aerial.shader()->IsValid());
    ASSERT_NO_FATAL_FAILURE(add(*rays.shader()));
    ASSERT_NO_FATAL_FAILURE(add(*aerial.shader()));
    auto on_vulkan = [&](auto& pass) {
        const auto before = draws->draws();
        const Rhi::DeviceScope scope(*draws);
        EXPECT_EQ(Rhi::current_device().capabilities().backend, Rhi::Backend::Vulkan);
        pass.execute(ctx);
        EXPECT_EQ(draws->draws(), before + 1) << draws->last_refusal();
    };

    rays.execute(ctx);
    on_vulkan(rays);
    EXPECT_EQ(Rhi::current_device().capabilities().backend, Rhi::Backend::Gl);
    const auto shafts = gl_pixels();
    EXPECT_NE(shafts, Pixels{});
    expect_vertical_detail(shafts, "shafts");
    expect_near(vulkan_pixels(*drawn), shafts, 1, "shafts");

    // The haze blends over the shafts, so this also proves the second blend mode.
    ctx.sky_lut_ready = true;
    ctx.sky_day_factor = 1;
    ctx.aerial_density = 0.04f;
    ctx.aerial_max_distance = 1600;
    ctx.inscatter_strength = 2;
    aerial.execute(ctx);
    on_vulkan(aerial);
    const auto haze = gl_pixels();
    EXPECT_NE(haze, shafts);
    expect_near(vulkan_pixels(*drawn), haze, 2, "haze");

    // Force a 500 m ground ray descending through the entire 26..8 m profile.
    // Subtract black from white to isolate transmittance regardless of the sky LUT.
    camera.Position.y = 26;
    camera.Pitch = 0;
    camera.updateCameraVectors();
    ctx.far_world_ladder = true;
    ctx.gbuffer_inverse_projection = glm::mat4(0);
    ctx.gbuffer_inverse_projection[3] = {0, -18, -std::sqrt(500.f * 500.f - 324.f), 1};
    ctx.sun.direction = {0, 0, 1};
    ctx.sky_day_factor = .34f;
    ctx.aerial_density = 0;
    ctx.atmosphere_warmth = 1;
    ctx.inscatter_strength = 60;
    const auto dusk = [&](float background) {
        const std::array<float, 4> rgba{background, background, background, background};
        glClearTexImage(target, 0, GL_RGBA, GL_FLOAT, rgba.data());
        clear(*drawn, background);
        aerial.execute(ctx);
        on_vulkan(aerial);
        const auto pixels = gl_pixels();
        expect_near(vulkan_pixels(*drawn), pixels, 2, "dusk");
        return pixels;
    };
    const auto black = dusk(0);
    const auto white = dusk(1);
    // Integral of (exp(-h) - exp(-1)) / (1 - exp(-1)) over unit height.
    const double mean = 1.0 - 1.0 / std::expm1(1.0);
    const double opacity = .34 * (1.0 - std::exp(-500 * .0022 * mean));
    EXPECT_NEAR(255 - (white[0] - black[0]), 255 * opacity, 2);
    EXPECT_TRUE(vulkan->messages().empty()) << joined(vulkan->messages());
}

TEST_F(RhiVulkanPass, OcclusionBlurMatchesOpenGlAndKeepsUniforms) {
    const std::string root = LUMINUMBRA_SOURCE_ROOT;
    Shader blur((root + "/res/shaders/ssao.vert").c_str(),
                (root + "/res/shaders/ssao_blur.frag").c_str());
    ASSERT_TRUE(blur.IsValid());
    const auto* layout = Luminumbra::Rendering::FindPassExpectedLayout("ssao_blur");
    ASSERT_TRUE(layout && blur.ValidateLayout(*layout));
    ASSERT_NO_FATAL_FAILURE(add(blur));
    // The blur reads red alone, and red must change from row to row to show a flip.
    auto occlusion = pattern(5);
    for (std::size_t i = 0; i < bytes; i += 4)
        std::swap(occlusion[i], occlusion[i + 1]);
    // The game leaves this input at nearest with repeating edges, so the blur wraps
    // around the border. Clamping would change the picture there.
    const Rhi::SampledTexture inputs[] = {
        {"u_ssaoInput", image("occlusion", occlusion, Vk::Filter::Nearest, Vk::Wrap::Repeat)}};
    const Rhi::Parameter fast[] = {{"u_fastFilter", 1}};
    Rhi::Draw draw{.program = blur.handle(),
                   .resources = registry,
                   .target = output("blurred"),
                   .width = width,
                   .height = height,
                   .geometry = quad,
                   .state = Rhi::ClearColor{.set_viewport = true},
                   .binding_exit = Rhi::BindingExit::Unbind,
                   .textures = inputs,
                   .parameters = fast};
    for (const char* label : {"fast", "kept", "slow"}) {
        // The second draw sets nothing: both backends must remember the first.
        const Rhi::Parameter slow[] = {{"u_fastFilter", 0}};
        if (label == std::string_view("kept"))
            draw.parameters = {};
        else if (label == std::string_view("slow"))
            draw.parameters = slow;
        ASSERT_TRUE(Rhi::current_device().graphics().draw_fullscreen(draw)) << label;
        ASSERT_TRUE(draws->graphics().draw_fullscreen(draw))
            << label << ": " << draws->last_refusal();
        const auto expected = gl_pixels();
        expect_vertical_detail(expected, label);
        expect_near(vulkan_pixels(*drawn), expected, 1, label);
    }
    EXPECT_TRUE(vulkan->messages().empty()) << joined(vulkan->messages());
}

TEST_F(RhiVulkanPass, TransparencyMasksGatherCoverage) {
    constexpr char vertex[] = "#version 450 core\n"
                              "layout (location = 0) in vec3 aPos;\n"
                              "void main() { gl_Position = vec4(aPos, 1.0); }\n";
    constexpr char fragment[] = "#version 450 core\n"
                                "layout (location = 0) out vec4 color;\n"
                                "layout (location = 1) out vec4 reactive;\n"
                                "layout (location = 2) out vec4 composition;\n"
                                "void main() {\n"
                                "    color = vec4(1.0, 0.0, 0.0, 0.25);\n"
                                "    reactive = vec4(0.5);\n"
                                "    composition = vec4(0.25);\n"
                                "}\n";
    Rhi::ResourceTable programs;
    const auto program = programs.insert<Rhi::ResourceKind::Program>(1);
    std::string error;
    ASSERT_TRUE(draws->add_program(program, vertex, fragment, error)) << error;
    const auto masks = Rhi::TransparencyMasks{
        image("reactive", {}), image("composition", {}), image("disocclusion", {})};
    auto reactive =
        vulkan->create_target("reactive", width, height, Diligent::TEX_FORMAT_RGBA8_UNORM);
    auto composition =
        vulkan->create_target("composition", width, height, Diligent::TEX_FORMAT_RGBA8_UNORM);
    ASSERT_TRUE(reactive && composition);
    clear(*reactive, 0.5f);
    clear(*composition, 0);
    draws->bind_texture(masks.reactive, *reactive, Vk::Filter::Nearest);
    draws->bind_texture(masks.composition, *composition, Vk::Filter::Nearest);
    const auto scene = output("scene");
    clear(*drawn, 1);
    ASSERT_TRUE(draws->graphics().draw_fullscreen({.program = program,
                                                   .resources = registry,
                                                   .target = scene,
                                                   .width = width,
                                                   .height = height,
                                                   .geometry = quad,
                                                   .state = Rhi::Blend::SourceAlpha,
                                                   .binding_exit = Rhi::BindingExit::Unbind,
                                                   .textures = {},
                                                   .transparency = masks}))
        << draws->last_refusal();
    const auto color = vulkan_pixels(*drawn);
    EXPECT_EQ(color[0], 255);
    EXPECT_NEAR(color[1], 191, 1);
    EXPECT_EQ(color[3], 255) << "stored alpha stays";
    // One minus the product of what each layer lets through.
    EXPECT_NEAR(vulkan_pixels(*reactive)[0], 191, 1);
    EXPECT_NEAR(vulkan_pixels(*composition)[0], 64, 1);
    EXPECT_TRUE(vulkan->messages().empty()) << joined(vulkan->messages());
}

// The masked temporal resolve compares a stored depth with one it rounds again. If a compiler
// drops the rounding, no history ever matches.
TEST_F(RhiVulkanPass, KeepsRoundingToHalfPrecision) {
    constexpr char vertex[] = "#version 450 core\n"
                              "layout (location = 0) in vec3 aPos;\n"
                              "void main() { gl_Position = vec4(aPos, 1.0); }\n";
    constexpr char fragment[] =
        "#version 450 core\n"
        "layout (location = 0) out vec4 color;\n"
        "void main() {\n"
        "    float third = floor(gl_FragCoord.x) / 3.0;\n"
        "    float rounded = unpackHalf2x16(packHalf2x16(vec2(third, 0.0))).x;\n"
        // Every half but NaN, shared out over the pixels, must also come back as it was.
        "    uint pixel = uint(gl_FragCoord.x) + 16u * uint(gl_FragCoord.y);\n"
        "    float same = 1.0;\n"
        "    for (uint bits = pixel; bits < 65536u; bits += 128u) {\n"
        "        uint pair = bits | ((65535u - bits) << 16);\n"
        "        bool nan = (bits & 0x7FFFu) > 0x7C00u || (~bits & 0x7FFFu) > 0x7C00u;\n"
        "        if (!nan && packHalf2x16(unpackHalf2x16(pair)) != pair)\n"
        "            same = 0.0;\n"
        "    }\n"
        "    color = vec4(rounded == third ? 1.0 : 0.0, same, 0.0, 1.0);\n"
        "}\n";
    Rhi::ResourceTable programs;
    const auto program = programs.insert<Rhi::ResourceKind::Program>(1);
    std::string error;
    ASSERT_TRUE(draws->add_program(program, vertex, fragment, error)) << error;
    const auto scene = output("scene");
    ASSERT_TRUE(draws->graphics().draw_fullscreen({.program = program,
                                                   .resources = registry,
                                                   .target = scene,
                                                   .width = width,
                                                   .height = height,
                                                   .geometry = quad,
                                                   .state = Rhi::ClearColor{.set_viewport = true},
                                                   .binding_exit = Rhi::BindingExit::Unbind,
                                                   .textures = {}}))
        << draws->last_refusal();
    const auto color = vulkan_pixels(*drawn);
    for (std::size_t i = 0; i < std::size_t{width} * height; ++i) {
        EXPECT_EQ(color[i * 4], i % width % 3 == 0 ? 255 : 0) << i;
        EXPECT_EQ(color[i * 4 + 1], 255) << i;
    }
    EXPECT_TRUE(vulkan->messages().empty()) << joined(vulkan->messages());
}

TEST_F(RhiVulkanPass, RefusesUnsupportedDrawsBeforeRecording) {
    GodRaysPass rays;
    rays.init_shader(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(rays.shader() && rays.shader()->IsValid());
    ASSERT_NO_FATAL_FAILURE(add(*rays.shader()));
    const auto scene = output("scene");
    Rhi::SampledTexture inputs[] = {{"u_scene", image("color", pattern(0))},
                                    {"u_sceneDepth", image("depth", solid(0))}};
    const Rhi::Draw good{.program = rays.shader()->handle(),
                         .resources = registry,
                         .target = scene,
                         .width = width,
                         .height = height,
                         .geometry = quad,
                         .state = Rhi::Blend::Additive,
                         .binding_exit = Rhi::BindingExit::Unbind,
                         .textures = inputs};
    auto& encoder = draws->graphics();
    const auto refused = [&](const Rhi::Draw& draw) {
        EXPECT_FALSE(encoder.draw_fullscreen(draw));
        EXPECT_FALSE(draws->last_refusal().empty());
        EXPECT_EQ(draws->draws(), 0u);
    };
    auto with = [&](auto change) {
        return Rhi::Draw{.program = change == 0 ? Rhi::ProgramHandle{} : good.program,
                         .resources = registry,
                         .target = change == 1 ? Rhi::TargetHandle{} : good.target,
                         .width = change == 2 ? width + 1u : good.width,
                         .height = good.height,
                         .geometry = change == 3 ? Rhi::GeometryHandle{} : good.geometry,
                         .state = good.state,
                         .binding_exit = good.binding_exit,
                         .textures = change == 4 ? good.textures.first(1) : good.textures};
    };
    for (int change = 0; change < 5; ++change) {
        SCOPED_TRACE(change);
        refused(with(change));
    }
    const auto color = inputs[0].texture;
    inputs[0].texture = {};
    refused(good);
    // Reading the image being drawn to is undefined on both backends.
    const auto feedback = Resources::import_texture(registry, "feedback", target);
    draws->bind_texture(feedback, *drawn, Vk::Filter::Nearest);
    inputs[0].texture = feedback;
    refused(good);
    inputs[0] = {"u_scene", color, Rhi::ViewDimension::Volume3D};
    refused(good);
    inputs[0] = {"u_scene", color};
    const Rhi::Parameter wrong[] = {{"u_strength", 3}};
    auto draw = with(-1);
    draw.parameters = wrong;
    refused(draw);
    // After all that, the same draw still works and nothing reached the driver.
    EXPECT_TRUE(encoder.draw_fullscreen(good)) << draws->last_refusal();
    EXPECT_EQ(draws->draws(), 1u);
    vulkan->finish();
    EXPECT_TRUE(vulkan->messages().empty()) << joined(vulkan->messages());
}

TEST_F(RhiVulkanPass, CompilesTheOtherFullscreenShaders) {
    const std::string root = LUMINUMBRA_SOURCE_ROOT;
    Rhi::ResourceTable programs;
    for (const char* name :
         {"god_rays", "ssao", "ssao_blur", "ssao_gtao", "ssao_bilateral_upsample"}) {
        SCOPED_TRACE(name);
        std::string vertex, fragment, error;
        const auto shaders = root + "/res/shaders/";
        ASSERT_TRUE(LoadShaderSource((shaders + "ssao.vert").c_str(), vertex, error)) << error;
        ASSERT_TRUE(LoadShaderSource((shaders + name + ".frag").c_str(), fragment, error)) << error;
        EXPECT_TRUE(draws->add_program(
            programs.insert<Rhi::ResourceKind::Program>(1), vertex, fragment, error))
            << error;
    }
    EXPECT_TRUE(vulkan->messages().empty()) << joined(vulkan->messages());
}
} // namespace
