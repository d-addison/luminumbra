#include "../performance/shieldrt_gl_harness.h"
#include "pass_resource_probe.h"
#include "rendering/Camera.h"
#include "rendering/Shader.h"
#include "rendering/passes/GlassOitPass.h"
#include "rendering/passes/LightingPass.h"
#include "rendering/rhi/DrawResources.h"
#include "rhi_migration_capture.h"

#include <algorithm>
#include <array>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/packing.hpp>
#include <utility>

namespace {
using namespace Luminumbra::Rendering;
using Luminumbra::TestSupport::MigrationCapture;

GLint state(GLenum key) {
    GLint value = -1;
    glGetIntegerv(key, &value);
    return value;
}

GLuint attachment(GLuint fbo, GLenum point) {
    GLint name = 0;
    glGetNamedFramebufferAttachmentParameteriv(
        fbo, point, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &name);
    return static_cast<GLuint>(name);
}

// Observe the actual draws. Only the requested completeness results are withheld,
// after the driver has confirmed the real attachments are complete.
struct GlassProbe {
    static inline PFNGLDRAWARRAYSPROC draw;
    static inline PFNGLCHECKFRAMEBUFFERSTATUSPROC check;
    static inline GLuint mrt, destination;
    static inline unsigned draws, checks, failures;
    static void blend(GLuint index, GLint source, GLint dest) {
        GLint factor = 0;
        glGetIntegeri_v(GL_BLEND_SRC_RGB, index, &factor);
        EXPECT_EQ(factor, source);
        glGetIntegeri_v(GL_BLEND_DST_RGB, index, &factor);
        EXPECT_EQ(factor, dest);
    }
    static void APIENTRY submit(GLenum mode, GLint first, GLsizei count) {
        EXPECT_EQ(mode, draws % 3 == 2 ? GL_TRIANGLE_STRIP : GL_TRIANGLES);
        ++draws;
        const auto fbo = static_cast<GLuint>(state(GL_DRAW_FRAMEBUFFER_BINDING));
        EXPECT_EQ(first, 0);
        EXPECT_TRUE(glIsEnabled(GL_BLEND));
        if (mode == GL_TRIANGLES) {
            mrt = fbo;
            EXPECT_EQ(count, 6);
            EXPECT_TRUE(glIsEnabled(GL_DEPTH_TEST));
            EXPECT_EQ(state(GL_DEPTH_FUNC), GL_GREATER);
            EXPECT_EQ(state(GL_DEPTH_WRITEMASK), GL_FALSE);
            EXPECT_FALSE(glIsEnabled(GL_CULL_FACE));
            blend(0, GL_ONE, GL_ONE);
            blend(1, GL_ZERO, GL_ONE_MINUS_SRC_ALPHA);
        } else {
            EXPECT_EQ(mode, GL_TRIANGLE_STRIP);
            EXPECT_EQ(count, 4);
            EXPECT_EQ(fbo, destination);
            EXPECT_FALSE(glIsEnabled(GL_DEPTH_TEST));
            blend(0, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        }
        draw(mode, first, count);
    }
    static GLenum APIENTRY status(GLenum target) {
        ++checks;
        const auto result = check(target);
        EXPECT_EQ(result, GL_FRAMEBUFFER_COMPLETE);
        if (!failures)
            return result;
        --failures;
        return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT;
    }
    GlassProbe() {
        draws = checks = failures = mrt = destination = 0;
        draw = std::exchange(glDrawArrays, submit);
        check = std::exchange(glCheckFramebufferStatus, status);
    }
    ~GlassProbe() {
        glDrawArrays = draw;
        glCheckFramebufferStatus = check;
    }
};

struct GlassScene {
    MigrationCapture& capture;
    RenderResourceRegistry registry;
    LightingPass lighting;
    GlassOitPass glass;
    Camera camera{glm::vec3(0, 0, 2)};
    RenderContext ctx;
    std::vector<GlassPaneItem> panes{2};
    GlassOitPassInput input;
    std::array<GLuint, 2> vaos{}, buffers{};
    GLuint donor = 0;
    unsigned width = 0, height = 0;

    explicit GlassScene(MigrationCapture& recorder)
        : capture(recorder) {
        constexpr auto pane =
            std::to_array<float>({-1, -1, 0, 1, -1, 0, 1, 1, 0, -1, -1, 0, 1, 1, 0, -1, 1, 0});
        constexpr auto quad =
            std::to_array<float>({-1, -1, 0, 0, 0, 1, -1, 0, 1, 0, -1, 1, 0, 0, 1, 1, 1, 0, 1, 1});
        glCreateVertexArrays(2, vaos.data());
        glCreateBuffers(2, buffers.data());
        glNamedBufferStorage(buffers[0], sizeof(pane), pane.data(), 0);
        glNamedBufferStorage(buffers[1], sizeof(quad), quad.data(), 0);
        for (unsigned i : {0u, 1u}) {
            glVertexArrayVertexBuffer(vaos[i], 0, buffers[i], 0, i ? 20 : 12);
            glEnableVertexArrayAttrib(vaos[i], 0);
            glVertexArrayAttribFormat(vaos[i], 0, 3, GL_FLOAT, GL_FALSE, 0);
        }
        glEnableVertexArrayAttrib(vaos[1], 1);
        glVertexArrayAttribBinding(vaos[1], 1, 0);
        glVertexArrayAttribFormat(vaos[1], 1, 2, GL_FLOAT, GL_FALSE, 12);
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        ctx.registry = &registry;
        ctx.camera = &camera;
        ctx.screen_width = 32;
        ctx.screen_height = 24;
        ctx.fullscreen.quad = RenderProbe::Quad(ctx, vaos[1]);
        ctx.projection[2][2] = -.5f;
        ctx.projection[3][2] = .5f;
        panes[0] = {glm::scale(glm::translate(glm::mat4(1), {-.25f, 0, 0}), {.625f, .75f, 1}),
                    {.25f, .75f, .5f},
                    1};
        panes[1] = {glm::scale(glm::translate(glm::mat4(1), {.25f, 0, -.25f}), {.625f, .75f, 1}),
                    {.75f, .25f, .5f},
                    2};
        input = {&panes, RenderProbe::Pane(registry, vaos[0]), LUMINUMBRA_SOURCE_ROOT};
    }
    ~GlassScene() {
        glass.destroy();
        lighting.destroy_lighting_fbo(registry);
        registry.destroy_owned("ssao_raw");
        glDeleteBuffers(2, buffers.data());
        glDeleteVertexArrays(2, vaos.data());
    }

    void resize(unsigned w, unsigned h) {
        if (donor) {
            lighting.destroy_lighting_fbo(registry);
            registry.destroy_owned("ssao_raw");
        }
        width = ctx.internal_width = w;
        height = ctx.internal_height = h;
        lighting.init_lighting_fbo(registry, w, h);
        const auto& target = lighting.lighting_fbo();
        ctx.fullscreen.scene = target.scene;
        constexpr std::array<float, 4> opaque{.75f, .5f, .25f, 1};
        glClearTexImage(RenderProbe::Name(ctx, ctx.fullscreen.scene.opaque),
                        0,
                        GL_RGBA,
                        GL_FLOAT,
                        opaque.data());
        const auto raw = Rhi::create_color(registry,
                                           "ssao_raw",
                                           {w, h},
                                           Rhi::ColorFormat::R16,
                                           Rhi::Sampling::Nearest,
                                           "ssao.raw");
        donor = RenderProbe::Resources::name(registry, raw);
        ASSERT_NE(donor, 0u);
        GlassProbe::destination = RenderProbe::Framebuffer(target);
        glass.set_borrowed_reveal_target(raw);
    }

    std::vector<std::uint16_t> read(const std::string& label, GLuint image, bool single) const {
        GLint format = 0;
        glGetTextureLevelParameteriv(image, 0, GL_TEXTURE_INTERNAL_FORMAT, &format);
        EXPECT_EQ(format, single ? GL_R16F : GL_RGBA16F);
        const unsigned channels = single ? 1u : 4u;
        std::vector<std::uint16_t> pixels(width * height * channels);
        const auto bytes = std::as_bytes(std::span(pixels));
        glGetTextureImage(image,
                          0,
                          single ? GL_RED : GL_RGBA,
                          GL_HALF_FLOAT,
                          static_cast<GLsizei>(bytes.size()),
                          pixels.data());
        capture.plane(label,
                      width,
                      height,
                      single ? "R16F" : "RGBA16F",
                      width * channels * sizeof(std::uint16_t),
                      bytes);
        return pixels;
    }

    std::vector<float> depth() const {
        std::vector<float> pixels(width * height);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, RenderProbe::Name(ctx, ctx.fullscreen.scene.target));
        glReadPixels(0,
                     0,
                     static_cast<GLsizei>(width),
                     static_cast<GLsizei>(height),
                     GL_DEPTH_COMPONENT,
                     GL_FLOAT,
                     pixels.data());
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        return pixels;
    }

    void exit_state() const {
        EXPECT_EQ(state(GL_DRAW_FRAMEBUFFER_BINDING), 0);
        EXPECT_EQ(state(GL_READ_FRAMEBUFFER_BINDING), 0);
        EXPECT_EQ(state(GL_VERTEX_ARRAY_BINDING), 0);
        EXPECT_EQ(state(GL_ACTIVE_TEXTURE), GL_TEXTURE0);
        EXPECT_TRUE(glIsEnabled(GL_DEPTH_TEST));
        EXPECT_TRUE(glIsEnabled(GL_CULL_FACE));
        EXPECT_FALSE(glIsEnabled(GL_BLEND));
        EXPECT_EQ(state(GL_DEPTH_FUNC), GL_GREATER);
        EXPECT_EQ(state(GL_DEPTH_WRITEMASK), GL_TRUE);
        for (unsigned i : {0u, 1u})
            GlassProbe::blend(i, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        std::array<GLint, 4> viewport{};
        glGetIntegerv(GL_VIEWPORT, viewport.data());
        EXPECT_EQ(
            viewport,
            (std::array<GLint, 4>{0, 0, static_cast<GLint>(width), static_cast<GLint>(height)}));
    }

    void frame(const std::string& label, bool active, bool borrowed, bool occluded = false) {
        SCOPED_TRACE(label);
        constexpr std::array<float, 4> background{.5f, .5f, .5f, .25f};
        constexpr float poison = .375f;
        glClearTexImage(donor, 0, GL_RED, GL_FLOAT, &poison);
        glBindFramebuffer(GL_FRAMEBUFFER, RenderProbe::Name(ctx, ctx.fullscreen.scene.target));
        glDepthMask(GL_TRUE);
        glClearBufferfv(GL_COLOR, 0, background.data());
        glClearDepth(occluded ? .75 : 0);
        glClear(GL_DEPTH_BUFFER_BIT);
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, 0, static_cast<GLsizei>(width), static_cast<GLsizei>(height / 2));
        glClearDepth(.75);
        glClear(GL_DEPTH_BUFFER_BIT);
        glDisable(GL_SCISSOR_TEST);
        const auto original = depth();
        glViewport(1, 2, 3, 4);
        const auto before = GlassProbe::draws;
        const auto attempts = GlassProbe::checks;
        GlassProbe::mrt = 0;
        glass.execute_accum(ctx, input);
        ASSERT_EQ(GlassProbe::draws - before, active ? 2u : 0u);
        if (active) {
            exit_state();
            ASSERT_TRUE(glass.has_targets());
            EXPECT_EQ(glass.reveal_is_borrowed(), borrowed);
            const auto fbo = GlassProbe::mrt;
            ASSERT_NE(fbo, 0u);
            EXPECT_EQ(attachment(fbo, GL_DEPTH_ATTACHMENT),
                      RenderProbe::Name(ctx, ctx.fullscreen.scene.depth));
            const GLuint accum = attachment(fbo, GL_COLOR_ATTACHMENT0);
            const GLuint reveal = attachment(fbo, GL_COLOR_ATTACHMENT1);
            EXPECT_EQ(reveal == donor, borrowed);
            const auto colors = read(label + "_accum", accum, false);
            const auto coverage = read(label + "_reveal", reveal, true);
            const unsigned middle = width * (height * 2 / 3) + width / 2;
            const unsigned single = middle - width / 4;
            for (unsigned pixel : {0u, width * (height / 3) + width / 2}) {
                EXPECT_EQ(coverage[pixel], glm::packHalf1x16(1));
                for (unsigned channel = 0; channel < 4; ++channel)
                    EXPECT_EQ(colors[4 * pixel + channel], 0);
            }
            if (occluded) {
                EXPECT_TRUE(std::ranges::all_of(colors, [](auto value) { return value == 0; }));
                EXPECT_TRUE(std::ranges::all_of(
                    coverage, [](auto value) { return value == glm::packHalf1x16(1); }));
            } else {
                EXPECT_NEAR(glm::unpackHalf1x16(coverage[single]), .15f, .001f);
                EXPECT_NEAR(glm::unpackHalf1x16(coverage[middle]), .0225f, .0001f);
                const auto weight = glm::unpackHalf1x16(colors[4 * single + 3]);
                EXPECT_GT(weight, 2000.f);
                EXPECT_EQ(glm::unpackHalf1x16(colors[4 * middle + 3]), 2 * weight);
            }
        }
        EXPECT_EQ(depth(), original);
        glass.execute_resolve(ctx, input);
        EXPECT_EQ(GlassProbe::draws - before, active ? 3u : 0u);
        if (active)
            exit_state();
        else if (attempts == GlassProbe::checks) {
            EXPECT_EQ(state(GL_DRAW_FRAMEBUFFER_BINDING),
                      static_cast<GLint>(RenderProbe::Name(ctx, ctx.fullscreen.scene.target)));
            std::array<GLint, 4> viewport{};
            glGetIntegerv(GL_VIEWPORT, viewport.data());
            EXPECT_EQ(viewport, (std::array<GLint, 4>{1, 2, 3, 4}));
        } else
            EXPECT_EQ(state(GL_DRAW_FRAMEBUFFER_BINDING), 0);
        const auto shared = depth();
        EXPECT_EQ(shared, original);
        capture.plane(label + "_depth",
                      width,
                      height,
                      "D32F",
                      width * sizeof(float),
                      std::as_bytes(std::span(shared)));
        const auto lit =
            read(label + "_lit",
                 RenderProbe::Name(lighting.lighting_fbo(), lighting.lighting_fbo().scene.color),
                 false);
        EXPECT_EQ(lit[3], glm::packHalf1x16(.25f));
        const unsigned center = 4 * (width * (height * 2 / 3) + width / 2);
        if (active && !occluded) {
            EXPECT_NE(lit[center], lit[0]);
            EXPECT_NEAR(
                glm::unpackHalf1x16(lit[center + 3]), .9775f * .9775f + .0225f * .25f, .001f);
        } else {
            EXPECT_EQ(lit[center], lit[0]);
            EXPECT_EQ(lit[center + 3], lit[3]);
        }
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }

    void release(const std::string& label, bool borrowed) {
        const auto mrt = GlassProbe::mrt;
        const auto accum = mrt ? attachment(mrt, GL_COLOR_ATTACHMENT0) : 0u;
        const auto reveal = mrt ? attachment(mrt, GL_COLOR_ATTACHMENT1) : 0u;
        glass.destroy_targets();
        EXPECT_FALSE(glass.has_targets());
        EXPECT_FALSE(glass.reveal_is_borrowed());
        EXPECT_FALSE(glIsFramebuffer(mrt));
        EXPECT_FALSE(glIsTexture(accum));
        if (!borrowed) {
            EXPECT_FALSE(glIsTexture(reveal));
        }
        ASSERT_TRUE(glIsTexture(donor)) << "glass deleted the SSAO donor";
        EXPECT_TRUE(glIsRenderbuffer(RenderProbe::Name(ctx, ctx.fullscreen.scene.depth)));
        const auto pixels = read(label + "_donor", donor, true);
        EXPECT_EQ(pixels[0], glm::packHalf1x16(borrowed ? 1.f : .375f));
    }
};

TEST(RhiMigration, GlassRevealAndResolve) {
    luminumbra_shieldrt::HiddenGlContext context("glass-oit");
    ASSERT_TRUE(context.ready()) << context.error();
    MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                             luminumbra_shieldrt::GlString(GL_VERSION));
    GlassProbe probe;
    GlassScene scene(capture);
    scene.resize(16, 12);
    auto& pass = scene.glass;
    scene.ctx.frozen_replay = true;
    scene.frame("cold", false, false);
    EXPECT_FALSE(pass.accum_shader());
    EXPECT_FALSE(pass.has_targets());
    scene.ctx.frozen_replay = false;
    scene.frame("borrowed", true, true);
    const std::vector<GlassPaneItem> empty;
    scene.input.glass_items = &empty;
    scene.frame("off", false, false);
    scene.input.glass_items = &scene.panes;
    scene.frame("occluded", true, true, true);
    scene.ctx.frozen_replay = true;
    scene.frame("replay", true, true);
    scene.release("replay", true);
    ASSERT_FALSE(testing::Test::HasFatalFailure());
    const auto program = pass.accum_shader()->handle();
    scene.resize(32, 24);
    scene.frame("prewarmed", false, false);
    EXPECT_FALSE(pass.has_targets());
    scene.ctx.frozen_replay = false;
    scene.frame("resized", true, true);
    EXPECT_EQ(pass.accum_shader()->handle(), program);
    scene.release("resized", true);
    ASSERT_FALSE(testing::Test::HasFatalFailure());
    scene.frame("private", true, false);
    scene.release("private", false);
    glTextureParameteri(scene.donor, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    pass.set_borrowed_reveal_target(scene.registry.texture("ssao_raw"));
    scene.frame("mismatch", true, false);
    scene.release("mismatch", false);
    glTextureParameteri(scene.donor, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    pass.set_borrowed_reveal_target(scene.registry.texture("ssao_raw"));
    GlassProbe::checks = 0;
    GlassProbe::failures = 1;
    scene.frame("retry", true, false);
    EXPECT_EQ(GlassProbe::checks, 2u);
    scene.release("retry", false);

    pass.set_borrowed_reveal_target(scene.registry.texture("ssao_raw"));
    GlassProbe::checks = 0;
    GlassProbe::failures = 2;
    scene.frame("failed", false, false);
    scene.frame("disabled", false, false);
    EXPECT_EQ(GlassProbe::checks, 2u);
    EXPECT_FALSE(pass.has_targets());
    scene.release("failed", false);

    // The direct host keeps its own registry alive for both stages.
    pass.set_borrowed_reveal_target(scene.registry.texture("ssao_raw"));
    scene.frame("external", true, true);
    scene.release("external", true);
    pass.destroy();
    EXPECT_EQ(GlassProbe::draws, 24u);
    capture.finish(GlassProbe::draws,
                   0,
                   "pane/pane/resolve/greater/write/cull/no-blend/unit0/vao0/fbo0",
                   glGetError());
}

TEST(GlassDraw, RejectsStaleHandlesFeedbackAndShortStreamsBeforeChangingState) {
    luminumbra_shieldrt::HiddenGlContext context("glass-command-validation");
    ASSERT_TRUE(context.ready()) << context.error();
    MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                             luminumbra_shieldrt::GlString(GL_VERSION));
    GlassProbe probe;
    GlassScene scene(capture);
    scene.resize(16, 12);
    ASSERT_TRUE(scene.glass.prewarm(scene.ctx, scene.input.root_path));
    const auto inputs = Rhi::glass_inputs(scene.ctx, scene.registry, scene.input.pane);
    const auto& shared = inputs.shared;
    Rhi::GlassTargets targets;
    targets.offer(scene.registry.texture("ssao_raw"));
    ASSERT_TRUE(targets.create(scene.registry, shared.scene, {16, 12}));
    ASSERT_TRUE(targets.borrowed());
    Rhi::GlassPaneBindings bindings;
    const Rhi::GlassAccum accum{.resources = scene.registry,
                                .targets = targets.handle(),
                                .depth = shared.scene.depth,
                                .opaque = shared.scene.opaque,
                                .pane = inputs.pane,
                                .extent = {16, 12},
                                .program = scene.glass.accum_shader()->handle(),
                                .bindings = bindings,
                                .panes = scene.panes,
                                .view = scene.ctx.view,
                                .projection = scene.ctx.projection,
                                .camera = scene.camera.Position};
    const Rhi::GlassResolve resolve{scene.registry,
                                    targets.handle(),
                                    shared.scene.target,
                                    shared.quad,
                                    {16, 12},
                                    scene.glass.resolve_shader()->handle()};
    auto& encoder = Rhi::current_device().graphics();
    const auto set_entry = [&] {
        glBindFramebuffer(GL_FRAMEBUFFER,
                          RenderProbe::Name(scene.ctx, scene.ctx.fullscreen.scene.target));
        glBindVertexArray(scene.vaos[0]);
        glViewport(1, 2, 3, 4);
        glActiveTexture(GL_TEXTURE3);
        glDisable(GL_DEPTH_TEST);
    };
    const auto unchanged = [&] {
        EXPECT_EQ(GlassProbe::draws, 0u);
        EXPECT_EQ(
            state(GL_DRAW_FRAMEBUFFER_BINDING),
            static_cast<GLint>(RenderProbe::Name(scene.ctx, scene.ctx.fullscreen.scene.target)));
        EXPECT_EQ(state(GL_VERTEX_ARRAY_BINDING), static_cast<GLint>(scene.vaos[0]));
        EXPECT_EQ(state(GL_ACTIVE_TEXTURE), GL_TEXTURE3);
        EXPECT_FALSE(glIsEnabled(GL_DEPTH_TEST));
        std::array<GLint, 4> viewport{};
        glGetIntegerv(GL_VIEWPORT, viewport.data());
        EXPECT_EQ(viewport, (std::array<GLint, 4>{1, 2, 3, 4}));
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };
    set_entry();
    auto feedback = accum;
    feedback.opaque = scene.registry.texture("ssao_raw");
    EXPECT_FALSE(encoder.draw_glass(feedback));
    auto wrong_extent = resolve;
    ++wrong_extent.extent.width;
    EXPECT_FALSE(encoder.resolve_glass(wrong_extent));
    glVertexArrayVertexBuffer(scene.vaos[0], 0, scene.buffers[0], 12, 12);
    EXPECT_FALSE(encoder.draw_glass(accum));
    glVertexArrayVertexBuffer(scene.vaos[0], 0, scene.buffers[0], 0, 12);
    glNamedFramebufferTexture(RenderProbe::Name(scene.ctx, scene.ctx.fullscreen.scene.target),
                              GL_COLOR_ATTACHMENT0,
                              scene.donor,
                              0);
    EXPECT_FALSE(encoder.resolve_glass(resolve));
    glNamedFramebufferTexture(
        RenderProbe::Name(scene.ctx, scene.ctx.fullscreen.scene.target),
        GL_COLOR_ATTACHMENT0,
        RenderProbe::Name(scene.lighting.lighting_fbo(), scene.lighting.lighting_fbo().scene.color),
        0);
    unchanged();

    // A pass label alone does not establish the sampler count or order.
    auto& pane = *scene.glass.accum_shader();
    auto& quad = *scene.glass.resolve_shader();
    const auto original = *pane.DeclaredLayout();
    auto missing = original;
    missing.samplers.clear();
    ASSERT_TRUE(pane.ValidateLayout(missing));
    auto reversed = *quad.DeclaredLayout();
    std::ranges::reverse(reversed.samplers);
    ASSERT_TRUE(quad.ValidateLayout(reversed));
    glUseProgram(0);
    EXPECT_FALSE(encoder.draw_glass(accum));
    EXPECT_FALSE(encoder.resolve_glass(resolve));
    EXPECT_EQ(state(GL_CURRENT_PROGRAM), 0);
    unchanged();
    ASSERT_TRUE(pane.ValidateLayout(original));
    std::ranges::reverse(reversed.samplers);
    ASSERT_TRUE(quad.ValidateLayout(reversed));

    targets.reset();
    ASSERT_TRUE(glIsTexture(scene.donor));
    ASSERT_TRUE(targets.create(scene.registry, shared.scene, {16, 12}));
    EXPECT_NE(targets.handle(), accum.targets);
    set_entry();
    EXPECT_FALSE(encoder.draw_glass(accum));
    EXPECT_FALSE(encoder.resolve_glass(resolve));
    unchanged();
}

TEST(GlassDraw, RefusedAccumulationCannotResolvePreviousFrame) {
    luminumbra_shieldrt::HiddenGlContext context("glass-refusal");
    ASSERT_TRUE(context.ready()) << context.error();
    MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                             luminumbra_shieldrt::GlString(GL_VERSION));
    GlassProbe probe;
    GlassScene scene(capture);
    scene.resize(16, 12);
    scene.ctx.fullscreen = Rhi::draw_inputs(scene.ctx, scene.registry).shared;
    scene.frame("valid", true, true);
    const auto snapshot = scene.ctx.fullscreen.scene.opaque;
    scene.ctx.fullscreen.scene.opaque = scene.registry.texture("ssao_raw");
    scene.frame("feedback", false, false);
    scene.ctx.fullscreen.scene.opaque = snapshot;
    scene.frame("recovered", true, true);
}
} // namespace
