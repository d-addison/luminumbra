#include "pass_resource_probe.h"
#include "rendering/passes/ChunkGeometryPool.h"
#include "rendering/rhi/GBufferDraw.h"
#include "rendering/rhi/gl/Resources.h"
#include "rhi_7a_fixture.h"
#include "rhi_7g_fixture.h"

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
using TestSupport::DeferredScene;
namespace SH = Client::ScenarioHarness;

struct TerrainScene : DeferredScene {
    ChunkGeometryPool pool;
    GLuint origin = 0;
    unsigned draws = 0, ladders = 0;

    explicit TerrainScene(TestSupport::MigrationCapture& recorder)
        : DeferredScene(recorder) {
        constexpr glm::vec4 zero{};
        glCreateBuffers(1, &origin);
        glNamedBufferStorage(origin, sizeof(zero), &zero, 0);
        // Submit the nearer chunk FIRST. The far chunk extends past its edges.
        constexpr std::array indices{0u, 1u, 2u, 0u, 2u, 3u};
        for (const auto z : {-2.f, -4.f}) {
            const float x = z == -2 ? 1.f : 4.f;
            const unsigned material = z == -2 ? 6u : 200u;
            const std::array<VoxelVertex, 4> vertices{{{{-x, -1, z}, {0, 0, 1}, material},
                                                       {{x, -1, z}, {0, 0, 1}, material},
                                                       {{x, 1, z}, {0, 0, 1}, material},
                                                       {{-x, 1, z}, {0, 0, 1}, material}}};
            EXPECT_NE(pool.allocate(vertices.data(), 4, indices.data(), 6, nullptr),
                      ChunkGeometryPool::kInvalid);
        }
        input.submit_terrain_chunks = [this](const glm::vec4(&)[6]) {
            EXPECT_EQ(state(GL_DRAW_FRAMEBUFFER_BINDING),
                      static_cast<GLint>(RenderProbe::Framebuffer(pass.gbuffer())));
            EXPECT_EQ(state(GL_DEPTH_FUNC), GL_GREATER);
            EXPECT_TRUE(glIsEnabled(GL_DEPTH_TEST));
            EXPECT_EQ(state(GL_DEPTH_WRITEMASK), GL_TRUE);
            EXPECT_EQ(state(GL_ACTIVE_TEXTURE), GL_TEXTURE4);
            EXPECT_EQ(state(GL_TEXTURE_BINDING_2D_ARRAY), static_cast<GLint>(layers));
            for (const auto index : {0u, 1u}) {
                const auto& a = pool.allocation(index);
                glBindVertexArray(Rhi::Gl::Resources::terrain_names(
                                      pool, pool.blocks().at(a.block_index).geometry)
                                      .vao);
                glBindVertexBuffer(1, origin, 0, sizeof(glm::vec4));
                const auto offset = static_cast<std::uintptr_t>(a.index_offset) * sizeof(u32);
                glDrawElementsBaseVertex(GL_TRIANGLES,
                                         6,
                                         GL_UNSIGNED_INT,
                                         reinterpret_cast<const void*>(offset),
                                         static_cast<GLint>(a.vertex_offset));
                ++draws;
                pool.mark_submitted(a.block_index);
            }
            return TerrainSubmitStats{2, 2, 12};
        };
        input.submit_ladder = [this](const FarWorldPrepareDraw&) {
            ++ladders;
            return FarWorldSubmitStats{};
        };
    }
    ~TerrainScene() {
        pool.destroy();
        glDeleteBuffers(1, &origin);
    }

    void frame(const std::string& label, bool external, bool empty) {
        SCOPED_TRACE(label);
        const bool authored = input.authored_view != nullptr;
        isolation.layer_mask = empty ? 0 : SH::IsolationLayer::Terrain;
        ctx.frozen_replay = external;
        const auto& g = pass.gbuffer();
        // Simulate a previous decal pass narrowing the outputs, with stale motion and depth.
        glNamedFramebufferDrawBuffer(RenderProbe::Framebuffer(g), GL_COLOR_ATTACHMENT2);
        constexpr std::array<float, 4> poison{1, 1, 1, 1};
        glClearTexImage(RenderProbe::Name(g, g.motion()), 0, GL_RG, GL_FLOAT, poison.data());
        if (RenderProbe::Name(g, g.authored()))
            glClearTexImage(
                RenderProbe::Name(g, g.authored()), 0, GL_RGBA, GL_FLOAT, poison.data());
        glClearTexImage(RenderProbe::DepthImage(g), 0, GL_DEPTH_COMPONENT, GL_FLOAT, poison.data());
        glDisable(GL_DEPTH_TEST);
        glDepthMask(GL_FALSE);
        glClearDepth(1);
        glDepthFunc(GL_LESS);
        if (external)
            glEnable(GL_CULL_FACE);
        else
            glDisable(GL_CULL_FACE);
        const auto before = ladders;
        const auto stats = external
                               ? pass.execute_external(ctx, entities, input)
                               : pass.execute(ctx, entities, input, {.cull_enabled = GL_FALSE});
        EXPECT_EQ(stats.refusal, FarWorldRefusal::None);
        EXPECT_EQ(stats.terrain_draws, empty || authored ? 0u : 2u);
        EXPECT_EQ(stats.terrain_visible_chunks, stats.terrain_draws);
        EXPECT_EQ(stats.terrain_indices, 6 * stats.terrain_draws);
        EXPECT_EQ(stats.authored_draws, authored && !empty ? 4u : 0u);
        draws += static_cast<unsigned>(stats.authored_draws);
        EXPECT_EQ(ladders - before, !empty && ctx.far_world_ladder ? 1u : 0u);
        EXPECT_EQ(glIsEnabled(GL_CULL_FACE), external ? GL_TRUE : GL_FALSE);
        EXPECT_EQ(state(GL_DRAW_FRAMEBUFFER_BINDING), 0);
        EXPECT_EQ(state(GL_READ_FRAMEBUFFER_BINDING), 0);
        EXPECT_EQ(state(GL_DEPTH_FUNC), GL_GREATER);
        EXPECT_TRUE(glIsEnabled(GL_DEPTH_TEST));
        EXPECT_EQ(state(GL_DEPTH_WRITEMASK), GL_TRUE);
        EXPECT_EQ(state(GL_DEPTH_CLEAR_VALUE), 0);
        const auto pixels = record(label);
        EXPECT_EQ(pixels.depth.front(), 0);
        if (empty) {
            EXPECT_TRUE(std::ranges::all_of(pixels.depth, [](float z) { return z == 0; }));
            EXPECT_TRUE(std::ranges::all_of(pixels.motion, [](auto p) { return p == Pair{}; }));
        } else if (!authored) {
            const auto center = width * (height / 2) + width / 2;
            const auto side = center + width * 3 / 16;
            EXPECT_EQ(pixels.normal[center][3], 6);
            EXPECT_EQ(pixels.normal[side][3], 200);
            EXPECT_GT(pixels.depth[center], pixels.depth[side]);
            EXPECT_GT(pixels.depth[side], 0);
            const auto clip = ctx.gbuffer_projection * glm::vec4(0, 0, -2, 1);
            EXPECT_FLOAT_EQ(pixels.depth[center], clip.z / clip.w);
            EXPECT_NE(pixels.motion[center], Pair{});
        }
    }

    void missing_target() {
        pass.destroy_gbuffer(resources);
        GLuint sentinel = 0;
        glCreateFramebuffers(1, &sentinel);
        glBindFramebuffer(GL_FRAMEBUFFER, sentinel);
        glDepthFunc(GL_LESS);
        glDisable(GL_DEPTH_TEST);
        const auto before = draws;
        const auto stats = pass.execute_external(ctx, entities, input);
        EXPECT_EQ(stats.refusal, FarWorldRefusal::HostAttachFailed);
        EXPECT_EQ(draws, before);
        EXPECT_EQ(state(GL_DRAW_FRAMEBUFFER_BINDING), static_cast<GLint>(sentinel));
        EXPECT_EQ(state(GL_DEPTH_FUNC), GL_LESS);
        EXPECT_FALSE(glIsEnabled(GL_DEPTH_TEST));
        glDeleteFramebuffers(1, &sentinel);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    }
};

TEST(RhiMigration, GbufferLadderDepth) {
    luminumbra_shieldrt::HiddenGlContext context("gbuffer-terrain");
    ASSERT_TRUE(context.ready()) << context.error();
    TestSupport::MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                                          luminumbra_shieldrt::GlString(GL_VERSION));
    TerrainScene scene(capture);
    for (unsigned scale : {2u, 1u}) {
        scene.resize(scale);
        for (auto mode : {FarWorldMode::Legacy, FarWorldMode::Ladder}) {
            scene.select(mode);
            const std::string name =
                std::string(scene.ctx.far_world_ladder ? "ladder_" : "legacy_") +
                (scale == 1 ? "full_" : "half_");
            scene.frame(name + "known", false, false);
            scene.frame(name + "external", true, false);
            scene.frame(name + "sky", false, true);
        }
    }
    scene.select(FarWorldMode::Legacy);
    scene.isolation.layer_mask = SH::IsolationLayer::Terrain;
    scene.missing_target();
    scene.resize(1);
    const auto view = TestSupport::Authored::view(32);
    scene.input.authored_view = &view;
    scene.input.authored_draws = TestSupport::Authored::panels();
    scene.input.submit_terrain_chunks = [](const glm::vec4(&)[6]) {
        return TerrainSubmitStats{};
    };
    scene.frame("six_known", false, false);
    scene.frame("six_external", true, false);
    scene.frame("six_sky", false, true);
    EXPECT_EQ(scene.draws, 24u);
    capture.finish(
        scene.draws, 0, "terrain/static/greater/write/clear0/cull-restored/fbo0", glGetError());
}

TEST(GBufferDraw, RefusesStaleForeignIncompleteAndFeedbackBeforeClear) {
    luminumbra_shieldrt::HiddenGlContext context("gbuffer-validation");
    ASSERT_TRUE(context.ready()) << context.error();
    TestSupport::MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                                          luminumbra_shieldrt::GlString(GL_VERSION));
    DeferredScene scene(capture);
    scene.resize(1);
    const auto& g = scene.pass.gbuffer();
    const Rhi::GBufferBegin stage{
        scene.resources, g.target, {64, 32}, false, scene.ctx.gbuffer_samples(scene.resources)};
    auto& encoder = Rhi::current_device().graphics();
    RenderResourceRegistry other;
    const auto unchanged = [] {
        EXPECT_EQ(DeferredScene::state(GL_DRAW_FRAMEBUFFER_BINDING), 0);
        EXPECT_EQ(DeferredScene::state(GL_DEPTH_FUNC), GL_LESS);
        EXPECT_EQ(DeferredScene::state(GL_CURRENT_PROGRAM), 0);
        EXPECT_FALSE(glIsEnabled(GL_DEPTH_TEST));
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };
    glUseProgram(0);
    glDepthFunc(GL_LESS);
    glDisable(GL_DEPTH_TEST);
    EXPECT_FALSE(encoder.begin_gbuffer({other, g.target, {64, 32}, false, {}}));
    auto invalid = stage;
    --invalid.extent.width;
    EXPECT_FALSE(encoder.begin_gbuffer(invalid));
    auto feedback = stage;
    feedback.samples.material = scene.resources.texture("gbuffer_depth");
    EXPECT_FALSE(encoder.begin_gbuffer(feedback));
    auto wrong_shape = stage;
    wrong_shape.samples.terrain = stage.samples.material;
    EXPECT_FALSE(encoder.begin_gbuffer(wrong_shape));
    glNamedFramebufferTexture(RenderProbe::Framebuffer(g), GL_COLOR_ATTACHMENT4, 0, 0);
    EXPECT_FALSE(encoder.begin_gbuffer(stage));
    glNamedFramebufferTexture(
        RenderProbe::Framebuffer(g), GL_COLOR_ATTACHMENT4, RenderProbe::Name(g, g.motion()), 0);
    auto& shader = *scene.pass.geometry_shader();
    const auto original = *shader.DeclaredLayout();
    auto missing = original;
    missing.samplers.pop_back();
    ASSERT_TRUE(shader.ValidateLayout(missing));
    EXPECT_FALSE(encoder.bind_gbuffer({stage, shader.handle(), false}));
    ASSERT_TRUE(shader.ValidateLayout(original));
    unchanged();

    auto retired = g;
    scene.resize(1);
    EXPECT_NE(stage.target, g.target);
    DestroyGBufferTargets(retired, scene.resources);
    EXPECT_TRUE(scene.resources.valid(g.target));
    EXPECT_TRUE(scene.resources.valid(g.images.front()));
    EXPECT_FALSE(encoder.begin_gbuffer(stage));
    EXPECT_FALSE(encoder.bind_gbuffer({stage, shader.handle(), false}));
    unchanged();
}
} // namespace
