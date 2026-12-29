#include "../performance/shieldrt_gl_harness.h"
#include "compute_readback.h"
#include "luminumbra_client/rendering/rhi/gl/ResourceTable.h"
#include "luminumbra_client/rendering/rhi/gl/Resources.h"
#include "rendering/Camera.h"
#include "rendering/Shader.h"
#include "rendering/passes/AerialPass.h"
#include "rendering/passes/FroxelPass.h"
#include "rendering/passes/GodRaysPass.h"
#include "rendering/rhi/GraphicsDevice.h"
#include "rendering/rhi/gl/Compute.h"
#include "rhi_program_probe.h"

#include <gtest/gtest.h>

#include <array>
#include <string>

namespace {
using namespace Luminumbra::Rendering;

constexpr int width = 8;
constexpr int height = 4;
using Pixels = std::array<unsigned char, width * height * 4>;

Pixels capture(GLuint target, const char* label) {
    Pixels result{};
    ComputeTest::ReadTexture(target, 0, GL_RGBA, GL_UNSIGNED_BYTE, result.data(), sizeof(result));
    // Persist the entire small readback in the test XML for parent/candidate comparisons.
    constexpr auto digits = std::to_array("0123456789abcdef");
    std::string hex;
    for (auto byte : result) {
        hex.push_back(digits[byte >> 4]);
        hex.push_back(digits[byte & 15]);
    }
    testing::Test::RecordProperty(label, hex);
    return result;
}

void expect_exit_state(bool depth, bool blend, GLenum src, GLenum dst) {
    EXPECT_EQ(glIsEnabled(GL_DEPTH_TEST) == GL_TRUE, depth);
    EXPECT_EQ(glIsEnabled(GL_BLEND) == GL_TRUE, blend);
    GLint value = 0;
    constexpr auto cleared_bindings = std::to_array<GLenum>(
        {GL_DRAW_FRAMEBUFFER_BINDING, GL_READ_FRAMEBUFFER_BINDING, GL_VERTEX_ARRAY_BINDING});
    for (GLenum name : cleared_bindings) {
        glGetIntegerv(name, &value);
        EXPECT_EQ(value, 0);
    }
    glGetIntegerv(GL_ACTIVE_TEXTURE, &value);
    EXPECT_EQ(value, GL_TEXTURE0);
    glGetIntegerv(GL_BLEND_SRC_RGB, &value);
    EXPECT_EQ(static_cast<GLenum>(value), src);
    glGetIntegerv(GL_BLEND_DST_RGB, &value);
    EXPECT_EQ(static_cast<GLenum>(value), dst);
    std::array<GLint, 4> viewport{};
    glGetIntegerv(GL_VIEWPORT, viewport.data());
    EXPECT_EQ(viewport, (std::array<GLint, 4>{0, 0, width, height}));
}

TEST(RhiFullscreen, ReportsLimitsOfTheImmediateEncoder) {
    luminumbra_shieldrt::HiddenGlContext gl("capabilities");
    ASSERT_TRUE(gl.ready()) << gl.error();
    const auto caps = Rhi::current_device().capabilities();
    EXPECT_EQ(caps.backend, Rhi::Backend::Gl);
    GLint hardware_slots = 0;
    glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &hardware_slots);
    EXPECT_GE(caps.fragment_texture_slots, 4u);
    EXPECT_LE(caps.fragment_texture_slots, static_cast<unsigned>(hardware_slots));
    EXPECT_TRUE(caps.sampled_volume);
}

TEST(RhiFullscreen, RejectsInvalidBindingsBeforeMutatingState) {
    luminumbra_shieldrt::HiddenGlContext gl("bindings");
    ASSERT_TRUE(gl.ready()) << gl.error();
    GodRaysPass rays;
    rays.init_shader(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(rays.shader() && rays.shader()->IsValid());
    GLuint quad = 0;
    glCreateVertexArrays(1, &quad);
    GLuint image = 0;
    glCreateTextures(GL_TEXTURE_2D, 1, &image);
    RenderResourceRegistry registry;
    using Rhi::Gl::Resources;
    const auto texture = Resources::import_texture(registry, "source", image);
    GLuint target = 0;
    glCreateFramebuffers(1, &target);
    auto inputs =
        std::to_array<Rhi::SampledTexture>({{"u_scene", texture}, {"u_sceneDepth", texture}});
    Rhi::Draw draw{rays.shader()->handle(),
                   registry,
                   Resources::import_target(registry, "target", target),
                   width,
                   height,
                   Resources::import_geometry(registry, "quad", quad),
                   Rhi::Blend::Additive,
                   Rhi::BindingExit::Unbind,
                   inputs,
                   {}};
    auto& encoder = Rhi::current_device().graphics();
    glViewport(1, 2, 3, 4);
    // Even a live name with the right layout cannot authorize another device.
    Rhi::ResourceTable foreign_programs;
    const auto saved = draw.program;
    const auto name = RenderProbe::Program(saved);
    ASSERT_NE(name, 0u);
    draw.program = foreign_programs.insert<Rhi::ResourceKind::Program>(name);
    ASSERT_TRUE(draw.program);
    EXPECT_EQ(RenderProbe::Program(draw.program), 0u);
    EXPECT_FALSE(encoder.draw_fullscreen(draw));
    draw.program = {};
    EXPECT_FALSE(encoder.draw_fullscreen(draw));
    draw.program = saved;
    // Retire and reuse the slot. An already prepared draw cannot follow a reload.
    ASSERT_TRUE(rays.shader()->Reload());
    ASSERT_TRUE(rays.shader()->Reload());
    EXPECT_NE(draw.program, rays.shader()->handle());
    EXPECT_EQ(RenderProbe::Program(saved), 0u);
    EXPECT_FALSE(encoder.draw_fullscreen(draw));
    draw.program = rays.shader()->handle();
    inputs[1].name = "u_scene";
    EXPECT_FALSE(encoder.draw_fullscreen(draw));
    inputs[1] = {"u_sceneDepth", texture, Rhi::ViewDimension::Volume3D};
    EXPECT_FALSE(encoder.draw_fullscreen(draw));
    inputs[1] = {"u_sceneDepth", {}};
    EXPECT_FALSE(encoder.draw_fullscreen(draw));
    draw.textures = draw.textures.first(1);
    EXPECT_FALSE(encoder.draw_fullscreen(draw));
    // Correct bindings for another program must not validate against this shader.
    const auto other = std::to_array<Rhi::SampledTexture>(
        {{"gDepth", texture},
         {"u_skyViewLut", texture},
         {"u_transmittanceLut", texture},
         {"u_froxelIntegrated", {}, Rhi::ViewDimension::Volume3D, true}});
    draw.textures = other;
    EXPECT_FALSE(encoder.draw_fullscreen(draw));
    draw.textures = inputs;
    inputs[1] = {"u_sceneDepth", texture};
    RenderResourceRegistry foreign;
    inputs[0].texture = Resources::import_texture(foreign, "source", image);
    EXPECT_FALSE(encoder.draw_fullscreen(draw));
    inputs[0].texture =
        Resources::import_texture(registry, "volume", image, Rhi::ViewDimension::Volume3D);
    EXPECT_FALSE(encoder.draw_fullscreen(draw));
    inputs[0].texture = texture;
    ASSERT_TRUE(registry.release(texture));
    inputs[0].allow_unbound = inputs[1].allow_unbound = true;
    EXPECT_FALSE(encoder.draw_fullscreen(draw));
    inputs[0].texture = inputs[1].texture = Resources::import_texture(registry, "source", image);
    ASSERT_TRUE(registry.release(draw.target));
    EXPECT_FALSE(encoder.draw_fullscreen(draw));
    draw.target = Resources::import_target(registry, "target", target);
    ASSERT_TRUE(registry.release(draw.geometry));
    EXPECT_FALSE(encoder.draw_fullscreen(draw));
    GLint program = -1;
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    EXPECT_EQ(program, 0);
    std::array<GLint, 4> viewport{};
    glGetIntegerv(GL_VIEWPORT, viewport.data());
    EXPECT_EQ(viewport, (std::array<GLint, 4>{1, 2, 3, 4}));
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
    registry.reset();
    glDeleteFramebuffers(1, &target);
    glDeleteTextures(1, &image);
    glDeleteVertexArrays(1, &quad);
}

TEST(RhiFullscreen, ActivePassesPreservePixelsStateAndBorrowedResources) {
    luminumbra_shieldrt::HiddenGlContext gl("fullscreen");
    ASSERT_TRUE(gl.ready()) << gl.error();
    RecordProperty("renderer", luminumbra_shieldrt::GlString(GL_RENDERER));
    constexpr auto vertices =
        std::to_array<float>({-1, -1, 0, 0, 0, 1, -1, 0, 1, 0, -1, 1, 0, 0, 1, 1, 1, 0, 1, 1});
    GLuint quad = 0, buffer = 0, fbo = 0;
    glGenVertexArrays(1, &quad);
    glBindVertexArray(quad);
    glGenBuffers(1, &buffer);
    glBindBuffer(GL_ARRAY_BUFFER, buffer);
    glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices.data(), GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), nullptr);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(
        1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float), reinterpret_cast<void*>(3 * sizeof(float)));
    glBindVertexArray(0);
    std::array<GLuint, 5> textures{};
    glCreateTextures(GL_TEXTURE_2D, 4, textures.data());
    glCreateTextures(GL_TEXTURE_3D, 1, &textures[4]);
    const auto [target, scene, depth, sky, volume] = textures;
    const std::array<float, 4> color{0.6f, 0.35f, 0.15f, 0.7f};
    for (GLuint texture : {target, scene, depth, sky}) {
        glTextureStorage2D(texture, 1, GL_RGBA8, width, height);
        glClearTexImage(texture, 0, GL_RGBA, GL_FLOAT, color.data());
    }
    glTextureStorage3D(volume, 1, GL_RGBA8, 1, 1, 1);
    glClearTexImage(volume, 0, GL_RGBA, GL_FLOAT, color.data());
    glCreateFramebuffers(1, &fbo);
    glNamedFramebufferTexture(fbo, GL_COLOR_ATTACHMENT0, target, 0);
    ASSERT_EQ(glCheckNamedFramebufferStatus(fbo, GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
    glDisable(GL_DITHER);
    glClearTexImage(target, 0, GL_RGBA, GL_FLOAT, nullptr);
    glClearTexImage(depth, 0, GL_RGBA, GL_FLOAT, nullptr);
    Camera camera;
    RenderContext ctx;
    ctx.camera = &camera;
    ctx.screen_width = width * 2;
    ctx.screen_height = height * 2;
    ctx.internal_width = width;
    ctx.internal_height = height;
    RenderResourceRegistry registry;
    ctx.registry = &registry;
    using Rhi::Gl::Resources;
    Resources::import_target(registry, "lighting_fbo", fbo);
    Resources::import_texture(registry, "lighting_color", target);
    Resources::import_texture(registry, "lighting_opaque_color", scene);
    Resources::import_texture(registry, "gbuffer_depth", depth);
    ctx.fullscreen = Resources::fullscreen_inputs(registry, quad);
    ctx.sky_view = Resources::import_texture(registry, "sky_view_lut", sky);
    ctx.transmittance = Resources::import_texture(registry, "transmittance_lut", scene);
    ctx.sun_uv_x = ctx.sun_uv_y = 0.5f;

    GodRaysPass rays;
    AerialPass aerial;
    rays.init_shader(LUMINUMBRA_SOURCE_ROOT);
    aerial.init_shader(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(rays.shader() && rays.shader()->IsValid());
    ASSERT_TRUE(aerial.shader() && aerial.shader()->IsValid());
    const auto rays_program = RenderProbe::Program(rays.shader()->handle());
    const auto aerial_program = RenderProbe::Program(aerial.shader()->handle());
    rays.execute(ctx);
    aerial.execute(ctx);
    EXPECT_EQ(capture(target, "disabled"), Pixels{});

    glEnable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    ctx.sun_visible = 1;
    rays.execute(ctx);
    const auto shafts = capture(target, "shafts");
    EXPECT_GT(shafts[0], 0);
    EXPECT_GT(shafts[(width + width / 2) * 4], shafts[0]);
    expect_exit_state(true, false, GL_ONE, GL_ONE);
    GLint bound = 0;
    for (GLuint slot : {0u, 1u}) {
        glGetIntegeri_v(GL_TEXTURE_BINDING_2D, slot, &bound);
        EXPECT_EQ(bound, 0);
    }

    glDisable(GL_DEPTH_TEST);
    glEnable(GL_BLEND);
    ctx.sky_lut_ready = true;
    ctx.sky_day_factor = 1;
    ctx.aerial_density = 0.04f;
    ctx.aerial_max_distance = 1600;
    ctx.inscatter_strength = 2;
    glClearTexImage(depth, 0, GL_RGBA, GL_FLOAT, (std::array<float, 4>{0.004f, 0, 0, 0}).data());
    aerial.execute(ctx);
    const auto haze = capture(target, "haze");
    EXPECT_NE(haze, shafts);
    expect_exit_state(false, true, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glGetIntegeri_v(GL_TEXTURE_BINDING_3D, 3, &bound);
    EXPECT_EQ(bound, 0);
    ctx.set_gbuffer_depth_contract(
        true, ReversedZPerspective(glm::radians(camera.Zoom), 2, 0.1f, 17408), {});
    aerial.set_froxel_input(
        1,
        Resources::import_texture(
            registry, "froxel_integrated", volume, Rhi::ViewDimension::Volume3D));
    glClearTexImage(target, 0, GL_RGBA, GL_FLOAT, nullptr);
    rays.execute(ctx);
    EXPECT_EQ(capture(target, "occluded"), Pixels{});
    aerial.execute(ctx);
    const auto froxel = capture(target, "froxel");
    EXPECT_NE(froxel, Pixels{});
    glGetIntegeri_v(GL_TEXTURE_BINDING_3D, 3, &bound);
    EXPECT_EQ(static_cast<GLuint>(bound), volume);
    glGetIntegeri_v(GL_TEXTURE_BINDING_2D, 1, &bound);
    EXPECT_EQ(static_cast<GLuint>(bound), sky);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);

    // Feed the production volume directly to the next draw. Compare the
    // checked handle with the legacy import of the very same storage.
    FroxelPass fog;
    ctx.volumetric_quality = 1;
    ctx.sun.direction = glm::vec3(0, 0, 1);
    ctx.sun.color = glm::vec3(0);
    ctx.sky_ambient_color = glm::vec3(1, 2, 4);
    ASSERT_TRUE(fog.execute_inject(ctx, LUMINUMBRA_SOURCE_ROOT));
    fog.execute_integrate(ctx);
    aerial.set_froxel_input(1, fog.integrated_texture());
    glClearTexImage(target, 0, GL_RGBA, GL_FLOAT, nullptr);
    aerial.execute(ctx);
    const auto computed = capture(target, "computed");
    EXPECT_NE(computed, Pixels{});
    const GLuint integrated = Rhi::Gl::image_name(fog.integrated_texture());
    glGetIntegeri_v(GL_TEXTURE_BINDING_3D, 3, &bound);
    EXPECT_EQ(static_cast<GLuint>(bound), integrated);
    const auto imported =
        Resources::import_texture(registry, "comparison", integrated, Rhi::ViewDimension::Volume3D);
    aerial.set_froxel_input(1, imported);
    glClearTexImage(target, 0, GL_RGBA, GL_FLOAT, nullptr);
    aerial.execute(ctx);
    EXPECT_EQ(capture(target, "imported"), computed);
    ASSERT_TRUE(registry.release(imported));
    aerial.set_froxel_input(1, registry.texture("froxel_integrated"));
    fog.destroy();

    glUseProgram(0);
    // A prepared pass must keep its captured generation, even if the
    // replacement has exactly the same GL name and registry key.
    ASSERT_TRUE(registry.release(ctx.fullscreen.scene.target));
    ASSERT_TRUE(Resources::import_target(registry, "lighting_fbo", fbo));
    glViewport(1, 2, 3, 4);
    rays.execute(ctx);
    aerial.execute(ctx);
    std::array<GLint, 4> unchanged{};
    glGetIntegerv(GL_VIEWPORT, unchanged.data());
    EXPECT_EQ(unchanged, (std::array<GLint, 4>{1, 2, 3, 4}));
    rays.reset_shader();
    aerial.reset_shader();
    EXPECT_FALSE(glIsProgram(rays_program));
    EXPECT_FALSE(glIsProgram(aerial_program));
    registry.reset();
    for (auto texture : textures) {
        EXPECT_TRUE(glIsTexture(texture));
    }
    EXPECT_TRUE(glIsFramebuffer(fbo));
    EXPECT_TRUE(glIsVertexArray(quad));
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(static_cast<GLsizei>(textures.size()), textures.data());
    glDeleteBuffers(1, &buffer);
    glDeleteVertexArrays(1, &quad);
}
} // namespace
