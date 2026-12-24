#include "../performance/shieldrt_gl_harness.h"
#include "compute_readback.h"
#include "luminumbra_client/rendering/rhi/gl/Resources.h"
#include "rendering/Camera.h"
#include "rendering/Shader.h"
#include "rendering/ShaderSource.h"
#include "rendering/passes/AerialPass.h"
#include "rendering/passes/GodRaysPass.h"
#include "rendering/rhi/GraphicsDevice.h"
#include "rendering/rhi/diligent/FullscreenDevice.h"
#include "vulkan_test_messages.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

// Whole production passes, run once on OpenGL and once on Vulkan from the same
// inputs. A software driver is enough.
namespace {
using namespace Luminumbra::Rendering;
namespace Vk = Luminumbra::Rendering::Rhi::DiligentBackend;
using Rhi::Gl::Resources;
using VulkanTest::joined;

constexpr int width = 16;
constexpr int height = 8;
constexpr std::size_t bytes = width * height * 4;
using Pixels = std::array<unsigned char, bytes>;
constexpr std::array<float, 20> corners{-1, -1, 0, 0, 0, 1, -1, 0, 1, 0,
                                        -1, 1,  0, 0, 1, 1, 1,  0, 1, 1};

// Different in every corner, so a flipped or shifted image cannot pass.
Pixels pattern(unsigned seed) {
    Pixels result{};
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x) {
            auto* texel = &result[static_cast<std::size_t>(y * width + x) * 4];
            texel[0] = static_cast<unsigned char>(40 + x * 9 + seed);
            texel[1] = static_cast<unsigned char>(30 + y * 22);
            texel[2] = static_cast<unsigned char>(90 + ((x * 5 + y * 11 + seed) % 60));
            texel[3] = 255;
        }
    return result;
}

Pixels solid(unsigned char red) {
    Pixels result{};
    for (std::size_t i = 0; i < bytes; i += 4)
        result[i] = red;
    return result;
}

void expect_near(const Pixels& vulkan, const Pixels& gl, int tolerance, const char* what) {
    int worst = 0;
    std::size_t where = 0;
    for (std::size_t i = 0; i < bytes; ++i)
        if (const int difference = std::abs(int(vulkan[i]) - int(gl[i])); difference > worst) {
            worst = difference;
            where = i;
        }
    testing::Test::RecordProperty(std::string(what) + "_worst_level", worst);
    EXPECT_LE(worst, tolerance) << what << " at x " << where / 4 % width << " y "
                                << where / 4 / width << " channel " << where % 4;
}

// A result with no variation from row to row would hide a vertical flip.
void expect_vertical_detail(const Pixels& pixels, const char* what) {
    int most = 0;
    const std::size_t last = bytes - width * 4;
    for (std::size_t i = 0; i < width * 4; ++i)
        most = std::max(most, std::abs(int(pixels[i]) - int(pixels[last + i])));
    EXPECT_GT(most, 8) << what << " must differ between its first and last row";
}

// One OpenGL context and one Vulkan device holding the same images.
class RhiVulkanPass : public testing::Test {
protected:
    void SetUp() override {
        gl = std::make_unique<luminumbra_shieldrt::HiddenGlContext>("vulkan parity");
        ASSERT_TRUE(gl->ready()) << gl->error();
        RecordProperty("gl_renderer", luminumbra_shieldrt::GlString(GL_RENDERER));
        auto made = Vk::DeviceVk::create();
        ASSERT_TRUE(made.device) << joined(made.snapshot);
        RecordProperty("vulkan_adapter", made.snapshot.adapter.name);
        vulkan = std::move(made.device);
        draws = std::make_unique<Vk::FullscreenDevice>(*vulkan);

        glDisable(GL_DITHER);
        glCreateVertexArrays(1, &vertex_array);
        glCreateBuffers(1, &vertex_buffer);
        glNamedBufferStorage(vertex_buffer, sizeof(corners), corners.data(), 0);
        glVertexArrayVertexBuffer(vertex_array, 0, vertex_buffer, 0, 5 * sizeof(float));
        for (GLuint attribute : {0u, 1u}) {
            glEnableVertexArrayAttrib(vertex_array, attribute);
            glVertexArrayAttribBinding(vertex_array, attribute, 0);
            glVertexArrayAttribFormat(vertex_array,
                                      attribute,
                                      attribute ? 2 : 3,
                                      GL_FLOAT,
                                      GL_FALSE,
                                      attribute * 3 * sizeof(float));
        }
        quad = Resources::import_geometry(registry, "quad", vertex_array);
        ASSERT_TRUE(draws->bind_quad(quad, corners));
    }

    void TearDown() override {
        draws.reset();
        vulkan.reset();
        registry.reset();
        if (!gl || !gl->ready())
            return;
        EXPECT_EQ(glGetError(), static_cast<GLenum>(GL_NO_ERROR));
        glDeleteTextures(static_cast<GLsizei>(names.size()), names.data());
        glDeleteFramebuffers(1, &framebuffer);
        glDeleteBuffers(1, &vertex_buffer);
        glDeleteVertexArrays(1, &vertex_array);
    }

    Rhi::TextureHandle image(const char* name, const Pixels& pixels) {
        GLuint texture = 0;
        glCreateTextures(GL_TEXTURE_2D, 1, &texture);
        names.push_back(texture);
        glTextureStorage2D(texture, 1, GL_RGBA8, width, height);
        glTextureSubImage2D(
            texture, 0, 0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        glTextureParameteri(texture, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTextureParameteri(texture, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTextureParameteri(texture, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTextureParameteri(texture, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        const auto handle = Resources::import_texture(registry, name, texture);

        Diligent::TextureDesc desc;
        desc.Name = name;
        desc.Type = Diligent::RESOURCE_DIM_TEX_2D;
        desc.Width = width;
        desc.Height = height;
        desc.Format = Diligent::TEX_FORMAT_RGBA8_UNORM;
        desc.BindFlags = Diligent::BIND_SHADER_RESOURCE;
        desc.Usage = Diligent::USAGE_IMMUTABLE;
        Diligent::TextureSubResData level(pixels.data(), width * 4);
        const Diligent::TextureData data(&level, 1);
        Diligent::RefCntAutoPtr<Diligent::ITexture> copy;
        vulkan->device().CreateTexture(desc, &data, &copy);
        EXPECT_TRUE(copy) << name;
        if (copy)
            draws->bind_texture(handle, *copy, Vk::Filter::Linear);
        return handle;
    }

    Rhi::TargetHandle output(const char* name) {
        glCreateTextures(GL_TEXTURE_2D, 1, &target);
        names.push_back(target);
        glTextureStorage2D(target, 1, GL_RGBA8, width, height);
        glClearTexImage(target, 0, GL_RGBA, GL_FLOAT, nullptr);
        glCreateFramebuffers(1, &framebuffer);
        glNamedFramebufferTexture(framebuffer, GL_COLOR_ATTACHMENT0, target, 0);
        const auto handle = Resources::import_target(registry, name, framebuffer);
        drawn = vulkan->create_target(name, width, height, Diligent::TEX_FORMAT_RGBA8_UNORM);
        EXPECT_TRUE(drawn);
        if (drawn) {
            draws->bind_target(handle, *drawn);
            clear(*drawn, 0);
        }
        return handle;
    }

    void clear(Diligent::ITexture& texture, float value) {
        const float color[] = {value, value, value, value};
        auto* view = texture.GetDefaultView(Diligent::TEXTURE_VIEW_RENDER_TARGET);
        auto& context = vulkan->context();
        constexpr auto transition = Diligent::RESOURCE_STATE_TRANSITION_MODE_TRANSITION;
        context.SetRenderTargets(1, &view, nullptr, transition);
        context.ClearRenderTarget(view, color, transition);
        context.SetRenderTargets(0, nullptr, nullptr, transition);
    }

    void add(const Shader& shader) {
        std::string vertex, fragment, error;
        ASSERT_TRUE(LoadShaderSource(shader.VertexPath().c_str(), vertex, error)) << error;
        ASSERT_TRUE(LoadShaderSource(shader.FragmentPath().c_str(), fragment, error)) << error;
        ASSERT_TRUE(draws->add_program(shader.handle(), vertex, fragment, error)) << error;
    }

    Pixels gl_pixels() const {
        Pixels result{};
        ComputeTest::ReadTexture(
            target, 0, GL_RGBA, GL_UNSIGNED_BYTE, result.data(), sizeof(result));
        return result;
    }
    Pixels vulkan_pixels(Diligent::ITexture& texture) {
        Pixels result{};
        const auto pixels = vulkan->read(texture, 4);
        EXPECT_EQ(pixels.size(), bytes);
        if (pixels.size() == bytes)
            std::transform(pixels.begin(), pixels.end(), result.begin(), [](std::byte value) {
                return std::to_integer<unsigned char>(value);
            });
        return result;
    }

    std::unique_ptr<luminumbra_shieldrt::HiddenGlContext> gl;
    std::unique_ptr<Vk::DeviceVk> vulkan;
    std::unique_ptr<Vk::FullscreenDevice> draws;
    RenderResourceRegistry registry;
    Rhi::GeometryHandle quad;
    GLuint vertex_array = 0, vertex_buffer = 0, framebuffer = 0, target = 0;
    std::vector<GLuint> names;
    Diligent::RefCntAutoPtr<Diligent::ITexture> drawn;
};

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
    EXPECT_TRUE(vulkan->messages().empty()) << joined(vulkan->messages());
}

TEST_F(RhiVulkanPass, OcclusionBlurMatchesOpenGlAndKeepsUniforms) {
    const std::string root = LUMINUMBRA_SOURCE_ROOT;
    const Shader blur((root + "/res/shaders/ssao.vert").c_str(),
                      (root + "/res/shaders/ssao_blur.frag").c_str());
    ASSERT_TRUE(blur.IsValid());
    ASSERT_NO_FATAL_FAILURE(add(blur));
    const Rhi::SampledTexture inputs[] = {{"u_ssaoInput", image("occlusion", pattern(5))}};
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
