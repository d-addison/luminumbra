#include "../performance/shieldrt_gl_harness.h"
#include "../support/UniqueTempPath.h"
#include "pass_resource_probe.h"
#include "rendering/Camera.h"
#include "rendering/DiagnosticDrawTable.h"
#include "rendering/GBufferTargets.h"
#include "rendering/Shader.h"
#include "rendering/passes/ParticlePass.h"
#include "rendering/rhi/DrawResources.h"
#include "rhi_migration_capture.h"

#include <algorithm>
#include <array>
#include <glm/gtc/packing.hpp>
#include <utility>

namespace {
using namespace Luminumbra::Rendering;
using Luminumbra::TestSupport::MigrationCapture;
using Luminumbra::TestSupport::ScopedTempFile;

GLint state(GLenum key) {
    GLint value = -1;
    glGetIntegerv(key, &value);
    return value;
}

struct BillboardProbe {
    static inline PFNGLDRAWARRAYSINSTANCEDPROC draw;
    static inline unsigned calls;
    static inline GLuint ring, target;
    static inline GLsizei instances;
    static inline bool alpha, warm;

    static void APIENTRY submit(GLenum mode, GLint first, GLsizei vertices, GLsizei count) {
        ++calls;
        EXPECT_EQ(mode, GL_TRIANGLE_STRIP);
        EXPECT_EQ(first, 0);
        EXPECT_EQ(vertices, 4);
        EXPECT_EQ(count, instances);
        EXPECT_EQ(state(GL_DRAW_FRAMEBUFFER_BINDING), static_cast<GLint>(target));
        EXPECT_TRUE(glIsEnabled(GL_BLEND));
        EXPECT_EQ(state(GL_BLEND_SRC_RGB), GL_ONE);
        EXPECT_EQ(state(GL_BLEND_DST_RGB), GL_ONE_MINUS_SRC_ALPHA);
        EXPECT_EQ(state(GL_BLEND_SRC_ALPHA), GL_ZERO);
        EXPECT_EQ(state(GL_BLEND_DST_ALPHA), GL_ONE);
        EXPECT_TRUE(glIsEnabled(GL_DEPTH_TEST));
        EXPECT_EQ(state(GL_DEPTH_FUNC), GL_GEQUAL);
        EXPECT_FALSE(state(GL_DEPTH_WRITEMASK));
        EXPECT_FALSE(glIsEnabled(GL_CULL_FACE));
        const auto program = static_cast<GLuint>(state(GL_CURRENT_PROGRAM));
        GLint batch = -1;
        glGetUniformiv(program, glGetUniformLocation(program, "u_alphaBlendBatch"), &batch);
        EXPECT_EQ(batch, static_cast<int>(alpha));
        std::array<float, 4> splits{};
        glGetUniformfv(program, glGetUniformLocation(program, "u_cascadeSplits"), splits.data());
        EXPECT_EQ(splits[3], warm ? 512.f : 0.f);
        GLint value = 0;
        glGetIntegeri_v(GL_VERTEX_BINDING_BUFFER, 0, &value);
        EXPECT_EQ(static_cast<GLuint>(value), ring);
        glGetIntegeri_v(GL_VERTEX_BINDING_STRIDE, 0, &value);
        EXPECT_EQ(value, 24);
        glGetIntegeri_v(GL_VERTEX_BINDING_DIVISOR, 0, &value);
        EXPECT_EQ(value, 1);
        GLint64 base = -1;
        glGetInteger64i_v(GL_VERTEX_BINDING_OFFSET, 0, &base);
        EXPECT_EQ(base, 0);
        draw(mode, first, vertices, count);
    }

    BillboardProbe() {
        calls = 0;
        draw = std::exchange(glDrawArraysInstanced, submit);
    }
    ~BillboardProbe() {
        glDrawArraysInstanced = draw;
    }
};

struct ParticleScene {
    MigrationCapture& capture;
    ParticlePass pass;
    Camera camera;
    RenderContext ctx;
    Luminumbra::Rendering::RenderResourceRegistry fixture_resources;
    const std::vector<PointLight> lights;
    const std::vector<glm::mat4> matrices =
        std::vector<glm::mat4>(4, glm::scale(glm::mat4(1), glm::vec3(.01f)));
    GLuint fbo = 0, color = 0, depth = 0, sample = 0, shadows = 0, normal = 0, albedo = 0;
    std::size_t ring = 0;
    unsigned side = 64;
    using Pixel = std::array<std::uint16_t, 4>;
    std::vector<Pixel> pixels;

    explicit ParticleScene(MigrationCapture& recorder)
        : capture(recorder) {
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        // Exact tie across every corner, independently of perspective interpolation.
        glDepthRange(.5, .5);
        glCreateFramebuffers(1, &fbo);
        ctx.screen_width = ctx.screen_height = 128;
        ctx.registry = &fixture_resources;
        ctx.fullscreen.scene.target = RenderProbe::Target(ctx, fbo);
        ctx.point_lights = &lights;
        ctx.sky_ambient_color = glm::vec3(1);
        ctx.sun.direction = {0, -1, 0};
        ctx.sun.color = glm::vec3(1);
        ctx.sun.intensity = 0;
        ctx.time_seconds = 3.25f;
        camera.Front = {0, 0, -1};
        camera.Right = {1, 0, 0};
        camera.Up = {0, 1, 0};
        pass.init_shader(LUMINUMBRA_SOURCE_ROOT);
        pass.init_buffers();
        resize(side);
    }

    ~ParticleScene() {
        pass.destroy_buffers();
        glDeleteFramebuffers(1, &fbo);
        for (auto name : {color, depth, sample, shadows, normal, albedo})
            glDeleteTextures(1, &name);
    }

    void resize(unsigned size) {
        side = ctx.internal_width = ctx.internal_height = size;
        const auto allocate = [&](GLuint& name, GLenum format) {
            glDeleteTextures(1, &name);
            glCreateTextures(GL_TEXTURE_2D, 1, &name);
            glTextureStorage2D(
                name, 1, format, static_cast<GLsizei>(size), static_cast<GLsizei>(size));
        };
        allocate(color, GL_RGBA16F);
        allocate(depth, GL_DEPTH_COMPONENT32F);
        allocate(sample, GL_DEPTH_COMPONENT32F);
        glClearTexImage(sample, 0, GL_DEPTH_COMPONENT, GL_FLOAT, nullptr);
        ctx.fullscreen.sampled_depth = RenderProbe::Texture(ctx, "gbuffer_depth", sample);
        glNamedFramebufferTexture(fbo, GL_COLOR_ATTACHMENT0, color, 0);
        glNamedFramebufferTexture(fbo, GL_DEPTH_ATTACHMENT, depth, 0);
        ASSERT_EQ(glCheckNamedFramebufferStatus(fbo, GL_FRAMEBUFFER), GL_FRAMEBUFFER_COMPLETE);
    }

    // A single particle per emitter. Their overlap distinguishes front/back order.
    void add(unsigned layer, float z) {
        const ScopedTempFile file("billboard-", ".json");
        std::ofstream(file.Path())
            << R"({"spawn_rate":4,"lifetime":2,"size_curve":[0.8],)"
               R"("color_r_curve":[1],"color_g_curve":[0],"color_b_curve":[0],"color_a_curve":[0.5],)"
               R"("atlas_layer":)"
            << layer << R"(,"streak_aspect":)" << (layer == 1 ? 3 : 1) << R"(,"blend":")"
            << (layer ? "alpha" : "additive") << "\"}";
        ASSERT_NE(pass.add_emitter(file.Path(), {0, 0, z}), ParticlePass::kInvalidEmitter);
    }

    void update(float dt) {
        pass.rebuild_emitter_descriptors(1337, 120);
        pass.update(dt);
        ring ^= 1;
    }

    float center(unsigned channel) const {
        return glm::unpackHalf1x16(pixels[side * (side / 2) + side / 2][channel]);
    }

    void
    frame(const std::string& label, bool alpha, bool external, bool cull, bool hidden = false) {
        SCOPED_TRACE(label);
        constexpr std::array<float, 4> clear{.5f, .5f, .5f, .25f};
        glClearTexImage(color, 0, GL_RGBA, GL_FLOAT, clear.data());
        std::vector<float> before(side * side, hidden ? .75f : .5f);
        std::fill_n(before.begin(), side * (side / 3), .75f);
        const auto size = static_cast<GLsizei>(side);
        glTextureSubImage2D(
            depth, 0, 0, 0, size, size, GL_DEPTH_COMPONENT, GL_FLOAT, before.data());
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(1, 2, 3, 4);
        glDisable(GL_DEPTH_TEST);
        glActiveTexture(GL_TEXTURE5);
        if (cull)
            glEnable(GL_CULL_FACE);
        else
            glDisable(GL_CULL_FACE);
        const auto calls = BillboardProbe::calls;
        const auto count = pass.frame_instance_count();
        BillboardProbe::instances = static_cast<GLsizei>(count);
        BillboardProbe::ring = pass.instance_buffer(ring);
        BillboardProbe::alpha = alpha;
        BillboardProbe::warm = label == "warm";
        BillboardProbe::target = fbo;
        const ParticlePass::CallerState caller{.cull_enabled = static_cast<unsigned char>(cull)};
        const auto drawn =
            external ? pass.execute_external(ctx, camera) : pass.execute(ctx, camera, caller);
        ASSERT_EQ(drawn, count);
        ASSERT_EQ(BillboardProbe::calls - calls, count ? 1u : 0u);
        EXPECT_EQ(glIsEnabled(GL_CULL_FACE), cull);
        EXPECT_EQ(glIsEnabled(GL_DEPTH_TEST), count != 0);
        EXPECT_FALSE(glIsEnabled(GL_BLEND));
        EXPECT_EQ(state(GL_DRAW_FRAMEBUFFER_BINDING), count ? static_cast<GLint>(fbo) : 0);
        EXPECT_EQ(state(GL_ACTIVE_TEXTURE), count ? GL_TEXTURE0 : GL_TEXTURE5);
        if (count) {
            EXPECT_EQ(state(GL_DEPTH_FUNC), GL_GREATER);
            EXPECT_TRUE(state(GL_DEPTH_WRITEMASK));
            EXPECT_EQ(state(GL_VERTEX_ARRAY_BINDING), 0);
            std::array<GLint, 4> viewport{};
            glGetIntegerv(GL_VIEWPORT, viewport.data());
            EXPECT_EQ(viewport, (std::array<GLint, 4>{0, 0, size, size}));
            for (unsigned i = 0; i < 4; ++i) {
                GLint binding = -1;
                glGetIntegeri_v(
                    i == 1 ? GL_TEXTURE_BINDING_2D_ARRAY : GL_TEXTURE_BINDING_2D, i, &binding);
                EXPECT_EQ(binding, 0);
            }
            std::vector<ParticlePass::InstanceRecord> records(count);
            auto bytes = std::as_writable_bytes(std::span(records));
            glGetNamedBufferSubData(
                BillboardProbe::ring, 0, static_cast<GLsizeiptr>(bytes.size()), bytes.data());
            const auto live = pass.live_particle_states();
            ASSERT_EQ(live.size(), count);
            for (std::size_t i = 0; i < count; ++i)
                EXPECT_EQ(records[i].pos[2], live[i].pos.z);
            capture.plane(label + "_instances",
                          static_cast<unsigned>(count),
                          1,
                          "Instance24",
                          bytes.size(),
                          bytes);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        pixels.resize(side * side);
        std::vector<float> after(side * side);
        glReadPixels(0, 0, size, size, GL_RGBA, GL_HALF_FLOAT, pixels.data());
        glReadPixels(0, 0, size, size, GL_DEPTH_COMPONENT, GL_FLOAT, after.data());
        EXPECT_EQ(after, before);
        const Pixel background{0x3800, 0x3800, 0x3800, 0x3400};
        bool changed = false;
        for (unsigned i = 0; i < pixels.size(); ++i) {
            if (before[i] > .5f && pixels[i] != background)
                FAIL() << "occluded pixel " << i;
            if (pixels[i][3] != background[3])
                FAIL() << "destination alpha changed at " << i;
            changed |= pixels[i] != background;
        }
        EXPECT_EQ(changed, count && !hidden);
        capture.plane(label + "_lit",
                      side,
                      side,
                      "RGBA16F",
                      side * sizeof(Pixel),
                      std::as_bytes(std::span(pixels)));
        capture.plane(label + "_depth",
                      side,
                      side,
                      "D32F",
                      side * sizeof(float),
                      std::as_bytes(std::span(after)));
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }

    void dust() {
        pass.clear_emitters();
        pass.update_ambient_motes(LUMINUMBRA_SOURCE_ROOT, {});
        update(2.25f);
        const auto live = pass.live_particle_states();
        ASSERT_FALSE(live.empty());
        camera.Position = live.front().pos + glm::vec3(0, 0, 1);
        constexpr float receiver = .002f;
        glClearTexImage(sample, 0, GL_DEPTH_COMPONENT, GL_FLOAT, &receiver);
        frame("neutral", false, true, false);
        EXPECT_GT(center(0), .5f);
        EXPECT_EQ(center(0), center(2));
        glCreateTextures(GL_TEXTURE_2D_ARRAY, 1, &shadows);
        glTextureStorage3D(shadows, 1, GL_DEPTH_COMPONENT32F, 1, 1, 4);
        constexpr float sunlit = 1;
        glClearTexImage(shadows, 0, GL_DEPTH_COMPONENT, GL_FLOAT, &sunlit);
        glCreateTextures(GL_TEXTURE_2D, 1, &normal);
        glCreateTextures(GL_TEXTURE_2D, 1, &albedo);
        for (const auto texture : {normal, albedo})
            glTextureStorage2D(texture, 1, GL_RGBA16F, 1, 1);
        constexpr std::array<float, 4> facing{.5f, 1, .5f, 1}, surface{.5f, .5f, .5f, 1};
        glClearTexImage(normal, 0, GL_RGBA, GL_FLOAT, facing.data());
        glClearTexImage(albedo, 0, GL_RGBA, GL_FLOAT, surface.data());
        ctx.sun.intensity = 1;
        ctx.shadow_depth_array = RenderProbe::Array(*ctx.registry, "shadow_depth_array", shadows);
        ctx.gbuffer_normal = RenderProbe::Texture(ctx, "gbuffer_normal", normal);
        ctx.gbuffer_albedo = RenderProbe::Texture(ctx, "gbuffer_albedo", albedo);
        ctx.light_space_matrices = &matrices;
        ctx.cascade_splits = {4, 16, 64, 512};
        ctx.gbuffer_inverse_projection = glm::mat4(1);
        frame("warm", false, false, true);
        EXPECT_GT(center(0), center(2));
        EXPECT_GT(center(2), .5f);
    }
};

TEST(RhiMigration, ParticleModesAndDepth) {
    luminumbra_shieldrt::HiddenGlContext context("particle-billboards");
    ASSERT_TRUE(context.ready()) << context.error();
    MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                             luminumbra_shieldrt::GlString(GL_VERSION));
    BillboardProbe probe;
    ParticleScene scene(capture);
    ASSERT_TRUE(scene.pass.shader() && scene.pass.shader()->IsValid());
    scene.add(0, -4);
    scene.update(.25f);
    ASSERT_EQ(scene.pass.frame_instance_count(), 1u);
    scene.frame("add", false, false, true);
    EXPECT_GT(scene.center(0), 1);
    EXPECT_EQ(scene.center(1), .5f);
    scene.pass.clear_emitters();
    scene.add(1, -4);
    scene.add(2, -3);
    scene.update(.25f);
    ASSERT_EQ(scene.pass.frame_instance_count(), 2u);
    scene.frame("rain", true, false, false);
    EXPECT_NEAR(scene.center(0), .83f, .005f);
    EXPECT_NEAR(scene.center(2), .375f, .005f);
    const auto known = scene.pixels;
    {
        DiagnosticTargets deferred, forward;
        DiagnosticDrawTable table;
        GBufferDiagnosticCapture diagnostic(deferred, table, &forward);
        GBuffer base{};
        base.owner = scene.ctx.registry;
        base.target = scene.ctx.fullscreen.scene.target;
        base.images[0] = RenderProbe::Texture(scene.ctx, "base", scene.color);
        ASSERT_TRUE(diagnostic.attach(base, {scene.side, scene.side}));
        diagnostic.detach();
        scene.frame("diagnostic", true, true, false);
        EXPECT_EQ(scene.pixels, known);
        ASSERT_TRUE(diagnostic.complete());
        ASSERT_NE(forward.texture(), 0u);
        std::vector<DiagnosticId> ids(scene.side * scene.side);
        glGetTextureImage(forward.texture(),
                          0,
                          GL_RGBA_INTEGER,
                          GL_UNSIGNED_INT,
                          static_cast<GLsizei>(ids.size() * sizeof(DiagnosticId)),
                          ids.data());
        EXPECT_EQ(ids.front(), DiagnosticId{});
        EXPECT_EQ(ids[scene.side * (scene.side / 2) + scene.side / 2],
                  (DiagnosticId{1, 1, 0, 513}));
        EXPECT_NE(table.json().find("particles/instanced-billboards"), std::string::npos);
        capture.plane("diagnostic_ids",
                      scene.side,
                      scene.side,
                      "RGBA32UI",
                      scene.side * sizeof(DiagnosticId),
                      std::as_bytes(std::span(ids)));
    }
    scene.ctx.frozen_replay = true;
    scene.frame("replay", true, true, true);
    EXPECT_EQ(scene.pixels, known);
    scene.ctx.frozen_replay = false;
    scene.frame("hidden", true, true, false, true);
    scene.resize(128);
    scene.camera.SelectFarWorldPlane(FarWorldMode::Ladder);
    scene.ctx.far_world_ladder = true;
    scene.pass.clear_emitters();
    const auto spray = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) /
                       "data/common/particles/waterfall_spray.json";
    ASSERT_NE(scene.pass.add_waterfall_spray(spray, {0, -1, -5}, 8, 4, 0),
              ParticlePass::kInvalidEmitter);
    scene.pass.set_waterfall_live_factors(std::array{0.f});
    scene.update(.25f);
    ASSERT_EQ(scene.pass.frame_instance_count(), 0u);
    scene.frame("dry", true, true, true);
    scene.pass.set_waterfall_live_factors(std::array{1.f});
    scene.update(.25f);
    ASSERT_GT(scene.pass.frame_instance_count(), 0u);
    scene.frame("spray", true, false, true);
    scene.dust();
    EXPECT_EQ(BillboardProbe::calls, 8u);
    capture.finish(BillboardProbe::calls,
                   0,
                   "billboards/lit/gequal/greater/write/cull/no-blend/unit0/vao0",
                   glGetError());
}
TEST(ParticleDraw, ForwardInputsPreserveTheScheduledFullscreenQuad) {
    RenderResourceRegistry registry;
    RenderContext fullscreen;
    fullscreen.registry = &registry;
    fullscreen.fullscreen.quad = RenderProbe::Quad(fullscreen, 7);
    const auto original = Rhi::draw_inputs(fullscreen, registry).shared.quad;
    ASSERT_TRUE(original);
    RenderContext forward;
    forward.registry = &registry;
    EXPECT_FALSE(Rhi::draw_inputs(forward, registry).shared.quad);
    EXPECT_EQ(Rhi::draw_inputs(fullscreen, registry).shared.quad, original);
}

TEST(ParticleDraw, RefusesFeedbackStaleGenerationsAndInvalidRangesBeforeBinding) {
    luminumbra_shieldrt::HiddenGlContext context("particle-validation");
    ASSERT_TRUE(context.ready()) << context.error();
    MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                             luminumbra_shieldrt::GlString(GL_VERSION));
    BillboardProbe probe;
    ParticleScene scene(capture);
    auto& registry = scene.fixture_resources;
    Rhi::ParticleBuffers buffers;
    buffers.init();
    const auto inputs = Rhi::draw_inputs(scene.ctx, registry);
    using Rhi::SampledTexture;
    using Rhi::ViewDimension;
    const Rhi::ParticleDraw command{
        .resources = registry,
        .target = inputs.shared.scene.target,
        .extent = {scene.side, scene.side},
        .program = scene.pass.shader()->handle(),
        .geometry = buffers.handle(),
        .ring = 0,
        .count = 1,
        .cull_enabled = true,
        .textures = {SampledTexture{"u_sceneDepth", inputs.shared.sampled_depth},
                     SampledTexture{"u_shadowCascades", {}, ViewDimension::Array2D, true},
                     SampledTexture{"u_dustNormal", {}, ViewDimension::Image2D, true},
                     SampledTexture{"u_dustAlbedo", {}, ViewDimension::Image2D, true}},
        .write = {},
        .diagnostic_source = scene.pass.shader().get()};
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glUseProgram(0);
    glActiveTexture(GL_TEXTURE4);
    glDisable(GL_DEPTH_TEST);
    glEnable(GL_CULL_FACE);
    const auto reject = [](const Rhi::ParticleDraw& draw) {
        EXPECT_FALSE(Rhi::current_device().graphics().draw_particles(draw));
        EXPECT_EQ(BillboardProbe::calls, 0u);
        EXPECT_EQ(state(GL_DRAW_FRAMEBUFFER_BINDING), 0);
        EXPECT_EQ(state(GL_CURRENT_PROGRAM), 0);
        EXPECT_EQ(state(GL_ACTIVE_TEXTURE), GL_TEXTURE4);
        EXPECT_FALSE(glIsEnabled(GL_DEPTH_TEST));
        EXPECT_TRUE(glIsEnabled(GL_CULL_FACE));
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };
    auto overrun = command;
    overrun.count = ParticlePass::kMaxInstances + 1;
    reject(overrun);
    auto wrong_ring = command;
    wrong_ring.ring = ParticlePass::kRingFrames;
    reject(wrong_ring);
    auto resized = command;
    ++resized.extent.width;
    reject(resized);
    auto feedback = command;
    scene.ctx.fullscreen.scene.color =
        RenderProbe::Texture(scene.ctx, "lit_scene_color", scene.color);
    feedback.textures[0].texture = Rhi::draw_inputs(scene.ctx, registry).shared.scene.color;
    ASSERT_TRUE(feedback.textures[0].texture);
    reject(feedback);
    auto partial = command;
    partial.textures[2].texture = inputs.shared.sampled_depth;
    reject(partial);
    const auto array = buffers.vao();
    const auto ring = buffers.instance_buffer(0);
    buffers.reset();
    EXPECT_FALSE(glIsVertexArray(array));
    EXPECT_FALSE(glIsBuffer(ring));
    buffers.init();
    EXPECT_NE(buffers.handle(), command.geometry);
    reject(command);
    auto retired_target = command;
    retired_target.geometry = buffers.handle();
    registry.clear_adopted();
    reject(retired_target);
}
} // namespace
