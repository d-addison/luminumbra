#include "../performance/shieldrt_gl_harness.h"
#include "core/IsolationConfig.h"
#include "luminumbra_common/components/CoreComponents.h"
#include "pass_resource_probe.h"
#include "rendering/Camera.h"
#include "rendering/FoliageSway.h"
#include "rendering/Mesh.h"
#include "rendering/RenderResourceRegistry.h"
#include "rendering/Shader.h"
#include "rendering/StaticCasters.h"
#include "rendering/StaticTemporalView.h"
#include "rendering/passes/GBufferPass.h"
#include "rendering/passes/ShadowPass.h"
#include "rendering/passes/StaticDrawPass.h"
#include "rendering/rhi/DebugGroups.h"
#include "rendering/rhi/Replay.h"
#include "rhi_7a_fixture.h"

#include <utility>

namespace {
using namespace Luminumbra;
using namespace Luminumbra::Rendering;
using TestSupport::MigrationCapture;
namespace Panels = TestSupport::Authored;
namespace SH = Client::ScenarioHarness;

GLint value(GLenum key) {
    GLint result = 0;
    glGetIntegerv(key, &result);
    return result;
}

struct Trace {
    static inline PFNGLDRAWELEMENTSPROC draw;
    static inline std::string events;
    static inline int expected_depth;
    static void APIENTRY submit(GLenum mode, GLsizei count, GLenum type, const void* offset) {
        EXPECT_EQ(mode, GL_TRIANGLES);
        EXPECT_EQ(count, 6);
        EXPECT_EQ(type, GL_UNSIGNED_INT);
        EXPECT_EQ(offset, nullptr);
        EXPECT_TRUE(glIsEnabled(GL_DEPTH_TEST));
        EXPECT_EQ(value(GL_DEPTH_FUNC), GL_GREATER);
        EXPECT_EQ(value(GL_DEPTH_WRITEMASK), GL_TRUE);
        EXPECT_FALSE(glIsEnabled(GL_BLEND));
        EXPECT_FALSE(glIsEnabled(GL_FRAMEBUFFER_SRGB));
        EXPECT_EQ(value(GL_CULL_FACE_MODE), GL_BACK);
        EXPECT_EQ(Rhi::debug_group_depth(), expected_depth);
        events += value(GL_FRONT_FACE) == GL_CW ? 'M' : glIsEnabled(GL_CULL_FACE) ? 'C' : 'D';
        draw(mode, count, type, offset);
    }
    explicit Trace(bool external_gbuffer = false) {
        expected_depth = external_gbuffer ? 2 : 1;
        events.clear();
        draw = std::exchange(glDrawElements, submit);
    }
    ~Trace() {
        glDrawElements = draw;
    }
};

// Fail the upload check after the real texture is populated. Its name must
// retire on rollback even when all earlier bindings were cache hits.
struct UploadFailure {
    static inline PFNGLTEXIMAGE2DPROC image;
    static inline PFNGLGETERRORPROC error;
    static inline GLuint texture, first;
    static inline bool skip_first;
    static void APIENTRY upload(GLenum target,
                                GLint level,
                                GLint format,
                                GLsizei width,
                                GLsizei height,
                                GLint border,
                                GLenum channels,
                                GLenum type,
                                const void* pixels) {
        image(target, level, format, width, height, border, channels, type, pixels);
        texture = static_cast<GLuint>(value(GL_TEXTURE_BINDING_2D));
        if (!first)
            first = texture;
    }
    static GLenum APIENTRY check() {
        return texture && (!skip_first || texture != first) ? GL_OUT_OF_MEMORY : error();
    }
    explicit UploadFailure(bool after_replacement = false) {
        skip_first = after_replacement;
        first = texture = 0;
        image = std::exchange(glTexImage2D, upload);
        error = std::exchange(glGetError, check);
    }
    ~UploadFailure() {
        glTexImage2D = image;
        glGetError = error;
    }
};

struct Scene {
    RenderResourceRegistry resources;
    GBufferPass pass;
    entt::registry entities;
    Camera camera{{0, 0, 0}, {0, 1, 0}, -90, 0};
    SH::IsolationConfig isolation;
    glm::vec4 planes[6]{};
    RenderContext ctx;
    GBufferPassInput input;
    unsigned draws = 0;
    std::string order;

    Scene() {
        pass.init_geometry_shader(LUMINUMBRA_SOURCE_ROOT);
        pass.init_instanced_static_mesh(LUMINUMBRA_SOURCE_ROOT);
        pass.init_skinned_mesh(LUMINUMBRA_SOURCE_ROOT);
        ctx.camera = &camera;
        ctx.registry = &resources;
        ctx.frustum_planes = planes;
        ctx.isolation = &isolation;
        input.root_path = LUMINUMBRA_SOURCE_ROOT;
        input.authored_draws = Panels::panels();
        input.submit_terrain_chunks = [](const glm::vec4(&)[6]) {
            Trace::events += 'T';
            return TerrainSubmitStats{};
        };
        input.submit_ladder = [](const FarWorldPrepareDraw&) {
            Trace::events += 'L';
            return FarWorldSubmitStats{};
        };
        glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
        glDisable(GL_BLEND);
        glDisable(GL_DITHER);
        glClearColor(0, 0, 0, 0);
    }
    ~Scene() {
        glUseProgram(0);
        pass.reset_shaders();
        pass.destroy_skinned_mesh();
        pass.destroy_instanced_static_mesh();
        pass.destroy_gbuffer(resources);
    }

    void resize(const RenderView& view) {
        if (RenderProbe::Framebuffer(pass.gbuffer()))
            pass.destroy_gbuffer(resources);
        ctx.screen_width = view.description().width;
        ctx.screen_height = view.description().height;
        ctx.gbuffer_projection = glm::make_mat4(view.projection().data());
        for (std::size_t i = 0; i < 6; ++i)
            planes[i] = glm::make_vec4(view.frustum_planes()[i].data());
        input.authored_view = &view;
        pass.init_gbuffer(resources, ctx.screen_width, ctx.screen_height);
        glViewport(
            0, 0, static_cast<GLsizei>(ctx.screen_width), static_cast<GLsizei>(ctx.screen_height));
    }

    void frame(MigrationCapture& capture,
               const std::string& label,
               bool external,
               bool isolated = false) {
        SCOPED_TRACE(label);
        isolation.layer_mask = isolated ? SH::IsolationLayer::Foliage : SH::IsolationLayer::All;
        input.far_selection.effective = RequestedFarWorldMode(ctx.far_world_ladder);
        DiagnosticTargets targets;
        DiagnosticDrawTable table;
        GBufferDiagnosticCapture diagnostic(targets, table);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glEnable(GL_CULL_FACE);
        Trace trace(external);
        const auto stats = external ? pass.execute_external(ctx, entities, input)
                                    : pass.execute(ctx, entities, input, {.cull_enabled = GL_TRUE});
        EXPECT_EQ(stats.authored_draws, isolated ? 0u : 4u);
        EXPECT_EQ(stats.authored_indices, isolated ? 0u : 24u);
        EXPECT_EQ(trace.events, isolated ? "" : ctx.far_world_ladder ? "TLMCDD" : "TMCDD");
        order += label + "/" + trace.events + "/";
        draws += static_cast<unsigned>(stats.authored_draws);
        EXPECT_EQ(value(GL_DRAW_FRAMEBUFFER_BINDING), 0);
        EXPECT_EQ(value(GL_READ_FRAMEBUFFER_BINDING), 0);
        EXPECT_TRUE(glIsEnabled(GL_CULL_FACE));
        EXPECT_EQ(Rhi::debug_group_depth(), 0);
        ASSERT_EQ(diagnostic.complete(), !isolated);
        ASSERT_TRUE(diagnostic.snapshot_ready());
        Panels::read_panels(capture,
                            label,
                            ctx.screen_height,
                            RenderProbe::Framebuffer(pass.gbuffer()),
                            targets,
                            table,
                            isolated);
    }
};

TEST(RhiMigration, StaticAlphaAndIsolation) {
    luminumbra_shieldrt::HiddenGlContext context("authored-static");
    ASSERT_TRUE(context.ready()) << context.error();
    MigrationCapture capture(luminumbra_shieldrt::GlString(GL_RENDERER),
                             luminumbra_shieldrt::GlString(GL_VERSION));
    const auto small = Panels::view(32);
    const auto large = Panels::view(48);
    Scene scene;
    scene.resize(small);
    scene.frame(capture, "known", false);
    scene.frame(capture, "isolated", true, true);
    scene.ctx.far_world_ladder = true;
    scene.frame(capture, "ladder", true);
    scene.ctx.frozen_replay = true;
    {
        auto access = Rhi::make_replay_state();
        ReplayStateGuard guard(*access);
        scene.frame(capture, "replay", false);
    }
    scene.ctx.frozen_replay = false;
    scene.ctx.internal_width = 32;
    EXPECT_THROW(scene.pass.execute_external(scene.ctx, scene.entities, scene.input),
                 std::invalid_argument);
    scene.ctx.internal_width = 0;
    scene.resize(large);
    scene.frame(capture, "resize", false);
    capture.finish(scene.draws, 0, scene.order + "restored/fbo0/cull", glGetError());
}

// Reject a bad last material before publishing any of the valid prefix.
// Exercise an installed host's unknown state, including a bound unpack buffer.
TEST(RhiMigration, StaticRejectsPartialBatch) {
    luminumbra_shieldrt::HiddenGlContext context("authored-validation");
    ASSERT_TRUE(context.ready()) << context.error();
    const auto view = Panels::view(32);
    const auto snapshot = Panels::panels();
    RenderResourceRegistry registry;
    GBuffer target;
    CreateGBufferTargets(target, registry, 64, 32, true);
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    glViewport(0, 0, 64, 32);
    glDepthFunc(GL_LEQUAL);
    glDepthMask(GL_FALSE);
    glDisable(GL_DEPTH_TEST);
    glCullFace(GL_FRONT);
    glFrontFace(GL_CW);
    glEnable(GL_BLEND);
    glEnable(GL_FRAMEBUFFER_SRGB);
    GLuint buffer = 0, vao = 0;
    std::array<GLuint, 5> textures{}, samplers{};
    glCreateBuffers(1, &buffer);
    glBindBuffer(GL_ARRAY_BUFFER, buffer);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, buffer);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 8);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 23);
    glCreateVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glCreateTextures(GL_TEXTURE_2D, 5, textures.data());
    glGenSamplers(5, samplers.data());
    for (GLuint i = 0; i < textures.size(); ++i) {
        glBindTextureUnit(i, textures[i]);
        glBindSampler(i, samplers[i]);
    }
    glActiveTexture(GL_TEXTURE7);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    const auto restored = [&] {
        EXPECT_EQ(value(GL_DRAW_FRAMEBUFFER_BINDING), 0);
        EXPECT_EQ(value(GL_CURRENT_PROGRAM), 0);
        EXPECT_EQ(value(GL_DEPTH_FUNC), GL_LEQUAL);
        EXPECT_FALSE(value(GL_DEPTH_WRITEMASK));
        EXPECT_FALSE(glIsEnabled(GL_DEPTH_TEST));
        EXPECT_EQ(value(GL_FRONT_FACE), GL_CW);
        EXPECT_EQ(value(GL_CULL_FACE_MODE), GL_FRONT);
        EXPECT_FALSE(glIsEnabled(GL_CULL_FACE));
        EXPECT_TRUE(glIsEnabled(GL_BLEND));
        EXPECT_TRUE(glIsEnabled(GL_FRAMEBUFFER_SRGB));
        EXPECT_EQ(static_cast<GLuint>(value(GL_VERTEX_ARRAY_BINDING)), vao);
        EXPECT_EQ(static_cast<GLuint>(value(GL_ARRAY_BUFFER_BINDING)), buffer);
        EXPECT_EQ(static_cast<GLuint>(value(GL_PIXEL_UNPACK_BUFFER_BINDING)), buffer);
        EXPECT_EQ(value(GL_UNPACK_ALIGNMENT), 8);
        EXPECT_EQ(value(GL_UNPACK_ROW_LENGTH), 23);
        EXPECT_EQ(value(GL_ACTIVE_TEXTURE), GL_TEXTURE7);
        for (GLuint i = 0; i < textures.size(); ++i) {
            glActiveTexture(GL_TEXTURE0 + i);
            EXPECT_EQ(static_cast<GLuint>(value(GL_TEXTURE_BINDING_2D)), textures[i]);
            EXPECT_EQ(static_cast<GLuint>(value(GL_SAMPLER_BINDING)), samplers[i]);
        }
        glActiveTexture(GL_TEXTURE7);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };
    {
        StaticDrawPass pass(LUMINUMBRA_SOURCE_ROOT);
        restored();
        Trace trace;
        const auto first = pass.Render(view, snapshot, target);
        EXPECT_EQ(first.uploaded_meshes, 2u);
        EXPECT_EQ(first.uploaded_textures, 2u);
        EXPECT_EQ(trace.events, "MCDD");
        restored();
        trace.events.clear();
        auto invalid = std::make_shared<StaticDrawSnapshot>(*snapshot);
        auto last = std::make_shared<StaticMaterial>(*invalid->draws.back().material);
        last->textures.back().sampler.mag_filter = 0;
        invalid->draws.back().material = last;
        EXPECT_THROW(pass.Render(view, invalid, target), std::invalid_argument);
        EXPECT_TRUE(trace.events.empty()) << "partial indexed submissions: " << trace.events;
        restored();
        trace.events.clear();
        last->textures.back().sampler = {};
        auto extra = std::make_shared<StaticTexture>();
        extra->identity = "rejected-emission";
        extra->mips = {{1, 1, {255, 0, 0, 255}}};
        last->textures.back().texture = extra;
        {
            UploadFailure failure;
            EXPECT_THROW(pass.Render(view, invalid, target), std::invalid_argument);
            EXPECT_NE(failure.texture, 0u);
            EXPECT_FALSE(glIsTexture(failure.texture));
        }
        EXPECT_TRUE(trace.events.empty()) << "draws before upload failure: " << trace.events;
        restored();
        trace.events.clear();
        auto wrong = target;
        wrong.images[1] = target.albedo();
        EXPECT_THROW(pass.Render(view, snapshot, wrong), std::invalid_argument);
        EXPECT_TRUE(trace.events.empty());
        restored();
        trace.events.clear();
        const auto recovered = pass.Render(view, snapshot, target);
        EXPECT_EQ(trace.events, "MCDD");
        EXPECT_EQ(recovered.updated_instances, 0u);
        EXPECT_EQ(recovered.uploaded_meshes, 0u);
        EXPECT_EQ(recovered.uploaded_textures, 0u);
        restored();
    }
    glDeleteTextures(5, textures.data());
    glDeleteSamplers(5, samplers.data());
    glDeleteBuffers(1, &buffer);
    glDeleteVertexArrays(1, &vao);
    DestroyGBufferTargets(target, registry);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RhiMigration, FailedCasterUploadRetiresNamesAndRestoresResidentBindings) {
    luminumbra_shieldrt::HiddenGlContext context("caster-rollback");
    ASSERT_TRUE(context.ready()) << context.error();
    const auto view = Panels::view(32);
    RenderResourceRegistry registry;
    GBuffer target;
    CreateGBufferTargets(target, registry, 64, 32, true);
    StaticDrawPass pass(LUMINUMBRA_SOURCE_ROOT);
    const auto resident = Panels::panels();
    ASSERT_EQ(pass.Render(view, resident, target).uploaded_meshes, 2u);
    const auto equipment = [&] {
        auto result = std::make_shared<StaticDrawSnapshot>();
        auto& draw = result->draws.emplace_back(resident->draws[1]);
        result->equipment_count = 1;
        auto mesh = std::make_shared<StaticMesh>(*draw.mesh);
        mesh->identity = "new shadow mesh";
        draw.mesh = mesh;
        auto material = std::make_shared<StaticMaterial>(*draw.material);
        auto& binding = material->textures.front();
        auto image = std::make_shared<StaticTexture>(*binding.texture);
        image->identity = "new shadow mask";
        binding.texture = image;
        binding.sampler.wrap_s = GL_CLAMP_TO_EDGE;
        draw.material = material;
        return result;
    };
    std::weak_ptr<const StaticMesh> mesh;
    std::weak_ptr<const StaticTexture> texture;
    {
        const auto rejected = equipment();
        mesh = rejected->draws.front().mesh;
        texture = rejected->draws.front().material->textures.front().texture;
        // The resident mask shrinks before the new mask fails. Both temporary
        // names must retire and the original full mip chain must remain bound.
        rejected->draws.front().key.instance_id = "equipment";
        rejected->draws.insert(rejected->draws.begin(), resident->draws[1]);
        const TexturePoolConfig tight{.budget = 24};
        UploadFailure failure(true);
        EXPECT_THROW(pass.PrepareCasters(view, rejected, tight), std::invalid_argument);
        ASSERT_NE(failure.first, 0u);
        ASSERT_NE(failure.texture, failure.first);
        EXPECT_FALSE(glIsTexture(failure.first));
        EXPECT_FALSE(glIsTexture(failure.texture));
    }
    EXPECT_TRUE(mesh.expired());
    EXPECT_TRUE(texture.expired());
    auto caller = Rhi::authored_caller(target);
    caller.texture_pool.small_gpu = true; // Force a fresh plan to expose a stale mip index.
    const auto kept = pass.Render(view, resident, target, false, &caller);
    EXPECT_EQ(kept.draws, 4u);
    EXPECT_EQ(kept.residency.bytes, 16u);
    EXPECT_EQ(kept.uploaded_meshes, 0u);
    EXPECT_EQ(kept.uploaded_textures, 0u);
    const auto retry = equipment();
    const auto admitted = pass.PrepareCasters(view, retry, {});
    EXPECT_EQ(admitted.uploaded_meshes, 1u);
    EXPECT_EQ(admitted.uploaded_textures, 1u);
    const auto drawn = pass.Render(view, retry, target);
    EXPECT_EQ(drawn.draws, 1u);
    EXPECT_EQ(drawn.uploaded_meshes, 1u);
    EXPECT_EQ(drawn.uploaded_textures, 1u);
    EXPECT_EQ(pass.Render(view, retry, target).uploaded_textures, 0u);
    DestroyGBufferTargets(target, registry);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

// A world caller resolves over time and skips what the camera cannot see.
TEST(RhiMigration, StaticDrawsReportCameraMotionAndSkipHiddenPlacements) {
    luminumbra_shieldrt::HiddenGlContext context("authored-temporal");
    ASSERT_TRUE(context.ready()) << context.error();
    const auto view = Panels::view(32);
    auto snapshot = std::make_shared<StaticDrawSnapshot>(*Panels::panels());
    for (auto& draw : snapshot->draws)
        draw.world_bounds = {{draw.model[12] - 1, -1, draw.model[14] - 3},
                             {draw.model[12] + 1, 1, draw.model[14] - 3}};
    snapshot->draws[2].key.instance_id = "right";
    auto away = snapshot->draws[2];
    away.key.instance_id = "away";
    away.model[12] = 40;
    away.world_bounds = {{39, -1, -3}, {41, 1, -3}};
    snapshot->draws.push_back(away);
    std::swap(snapshot->draws[2], snapshot->draws[3]); // Keep each placement contiguous.

    RenderResourceRegistry registry;
    GBuffer target;
    CreateGBufferTargets(target, registry, 64, 32, true);
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    glViewport(0, 0, 64, 32);
    snapshot->equipment_count = 2;
    StaticDrawPass pass(LUMINUMBRA_SOURCE_ROOT);
    const auto motion = [&](const StaticDrawPass::CallerState* caller, StaticDrawStats& stats) {
        glBindFramebuffer(GL_FRAMEBUFFER, RenderProbe::Framebuffer(target));
        glDepthMask(GL_TRUE);
        glClearDepth(0);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        stats = pass.Render(view, snapshot, target, false, caller);
        std::vector<glm::vec2> pixels(64u * 32u);
        glGetTextureImage(RenderProbe::Name(target, target.motion()),
                          0,
                          GL_RG,
                          GL_FLOAT,
                          static_cast<GLsizei>(pixels.size() * sizeof(glm::vec2)),
                          pixels.data());
        return pixels[16 * 64 + 48]; // The right panel.
    };

    StaticDrawStats all, some;
    StaticDrawPass::CallerState caller{};
    caller.draw_framebuffer = RenderProbe::Framebuffer(target);
    EXPECT_EQ(motion(&caller, all), glm::vec2(0));
    EXPECT_EQ(all.draws, 5u);
    EXPECT_EQ(all.culled, 0u);

    // The camera moved by a tenth of the half width since the last frame.
    const glm::vec2 jitter{.02f, -.01f};
    const auto current = glm::make_mat4(view.projection().data());
    auto raster = current;
    raster[3][0] += jitter.x;
    raster[3][1] += jitter.y;
    auto previous = current;
    previous[3][0] += .1f;
    previous[3][1] += .125f;
    caller.temporal = StaticTemporalView{raster, previous, jitter};
    caller.frustum_cull = true;
    const auto moved = motion(&caller, some);
    EXPECT_NEAR(moved.x, 3.2f, 2e-3f);
    EXPECT_NEAR(moved.y, -2.f, 1e-3f);
    EXPECT_EQ(some.draws, 4u);
    EXPECT_EQ(some.culled, 1u);
    EXPECT_EQ(some.indices, 24u);
    EXPECT_EQ(some.model_detail.lod_histogram[0], 2u) << "one count for each visible placement";

    // A stationary camera sees eight render pixels per metre, with screen Y down.
    caller.temporal = StaticTemporalView{raster, current, jitter};
    snapshot->draws[3].model[12] += .5;
    snapshot->draws[3].model[13] += .25;
    const auto walking = motion(&caller, some);
    EXPECT_NEAR(walking.x, -4.f, 3e-3f);
    EXPECT_NEAR(walking.y, 2.f, 2e-3f);
    EXPECT_EQ(some.updated_instances, 1u);
    EXPECT_EQ(some.uploaded_meshes, 0u);
    caller.replay = true;
    EXPECT_EQ(motion(&caller, some), walking);
    caller.replay = false;
    EXPECT_EQ(motion(&caller, some), glm::vec2(0));
    EXPECT_EQ(some.updated_instances, 0u);

    // A membership change may relocate this draw. History follows its identity.
    snapshot = std::make_shared<StaticDrawSnapshot>(*snapshot);
    std::swap(snapshot->draws[3], snapshot->draws[4]);
    snapshot->draws.back().model[12] -= .5;
    const auto relocated = motion(&caller, some);
    EXPECT_NEAR(relocated.x, 4.f, 3e-3f);
    EXPECT_NEAR(relocated.y, 0.f, 1e-3f);
    auto& panel = snapshot->draws.back();
    panel.shadow_only = true;
    panel.model[12] += .25;
    EXPECT_EQ(motion(&caller, some), glm::vec2(0));
    EXPECT_EQ(some.draws, 3u);
    panel.shadow_only = false;
    panel.model[12] += .25;
    EXPECT_EQ(motion(&caller, some), glm::vec2(0)) << "first frame back";
    EXPECT_EQ(some.draws, 4u);
    snapshot = std::make_shared<StaticDrawSnapshot>(*snapshot);
    snapshot->draws.back().key.instance_id = "replacement";
    snapshot->draws.back().model[12] -= .5;
    EXPECT_EQ(motion(&caller, some), glm::vec2(0)) << "a new owner starts with no displacement";
    ++snapshot->draws.back().motion_generation;
    snapshot->draws.back().model[12] += .5;
    EXPECT_EQ(motion(&caller, some), glm::vec2(0)) << "recycled body id";
    EXPECT_EQ(some.updated_instances, 1u);
    caller.pending_motion = HistoryKey{1, 2, 1};
    snapshot->draws.back().model[12] -= .5;
    EXPECT_EQ(motion(&caller, some), glm::vec2(0)) << "world swap breaks continuity";
    caller.prior_motion = caller.pending_motion;
    caller.pending_motion = HistoryKey{1, 2, 2};
    snapshot->draws.back().model[12] += .5;
    EXPECT_NEAR(motion(&caller, some).x, -4.f, 3e-3f);
    DestroyGBufferTargets(target, registry);
    EXPECT_EQ(glGetError(), GL_NO_ERROR);
}

TEST(RhiMigration, StaticCastersAreTheNearestSolidDrawsWithinTheBudget) {
    auto snapshot = *Panels::panels();
    snapshot.draws.resize(3);
    const auto put = [&](std::size_t index, double x) {
        snapshot.draws[index].world_bounds = {{x - 1, 0, -1}, {x + 1, 1, 1}};
    };
    put(0, 30);
    put(1, 5);
    put(2, 41); // Its near side is exactly at the limit.
    const auto select = [&](std::size_t instances, std::size_t groups) {
        return SelectStaticCasters(snapshot, {0, 100, 0}, {40, instances, groups});
    };
    auto groups = select(8, 8);
    ASSERT_EQ(groups.size(), 3u) << "height does not count";
    EXPECT_EQ(groups[0].material, snapshot.draws[1].material) << "nearest first";
    EXPECT_TRUE(groups[1].reversed);
    EXPECT_FLOAT_EQ(groups[2].models.at(0)[3][0], 2);
    EXPECT_EQ(select(2, 8).size(), 2u);
    EXPECT_EQ(select(8, 1).size(), 1u);
    EXPECT_TRUE(select(0, 8).empty());

    put(2, 41.5);
    EXPECT_EQ(select(8, 8).size(), 2u) << "out of reach";

    snapshot.draws[2] = snapshot.draws[1];
    put(2, 6);
    groups = select(8, 8);
    ASSERT_EQ(groups.size(), 2u) << "one mesh and material make one instanced draw";
    EXPECT_EQ(groups[0].models.size(), 2u);

    auto glass = std::make_shared<StaticMaterial>(*snapshot.draws[1].material);
    glass->alpha_mode = StaticAlphaMode::Blend;
    snapshot.draws[1].material = snapshot.draws[2].material = glass;
    EXPECT_EQ(select(8, 8).size(), 1u) << "glass casts no solid shadow";
}

TEST(RhiMigration, RejectedCasterSelectionReleasesTheMeshBeforeRetry) {
    luminumbra_shieldrt::HiddenGlContext context("caster-selection");
    ASSERT_TRUE(context.ready()) << context.error();
    GBufferPass pass;
    pass.prewarm_world_draws(LUMINUMBRA_SOURCE_ROOT);
    Camera camera(glm::vec3(0));
    const auto view = Panels::view(32);
    RenderContext ctx;
    ctx.camera = &camera;
    ctx.render_view = &view;
    entt::registry registry;
    const auto equipment = [](bool valid) {
        auto result = std::make_shared<StaticDrawSnapshot>();
        result->equipment_count = 1;
        auto& draw = result->draws.emplace_back(Panels::panels()->draws.front());
        auto mesh = std::make_shared<StaticMesh>(*draw.mesh);
        if (!valid)
            mesh->indices.pop_back();
        draw.mesh = mesh;
        return result;
    };
    std::weak_ptr<const StaticMesh> source;
    {
        const auto rejected = equipment(false);
        source = rejected->draws.front().mesh;
        EXPECT_THROW(pass.prepare_shadow_casters(ctx, registry, false, rejected),
                     std::invalid_argument);
        EXPECT_FALSE(pass.has_authored_casters());
    }
    EXPECT_TRUE(source.expired());
    pass.prepare_shadow_casters(ctx, registry, false, equipment(true));
    EXPECT_TRUE(pass.has_authored_casters());
}

TEST(RhiMigration, NearbyEquipmentKeepsCasterCapacityInADenseForest) {
    luminumbra_shieldrt::HiddenGlContext context("forest-gear");
    ASSERT_TRUE(context.ready()) << context.error();
    GBufferPass pass;
    pass.prewarm_world_draws(LUMINUMBRA_SOURCE_ROOT);
    Camera camera(glm::vec3(0));
    RenderContext ctx;
    ctx.camera = &camera;
    entt::registry registry;
    constexpr auto limit = GBufferPass::kTreeCasterInstanceBudget / kTreeCasterCascades;
    constexpr auto path = "procgen://tree_resident_leaf";
    auto mesh = MeshLoader::CreateFromArrays({{{-.5f, -.5f, 0}, {0, 0, 1}, {0, 0}},
                                              {{.5f, -.5f, 0}, {0, 0, 1}, {1, 0}},
                                              {{0, .5f, 0}, {0, 0, 1}, {.5f, 1}}},
                                             {0, 1, 2});
    ASSERT_TRUE(mesh);
    pass.register_cached_mesh(path, std::move(mesh));
    const auto shaders = std::filesystem::path(LUMINUMBRA_SOURCE_ROOT) / "res/shaders";
    Shader caster((shaders / "shadow_map.vert").string().c_str(),
                  (shaders / "shadow_map.frag").string().c_str(),
                  {},
                  {"LUMIN_SHADOW_CASTER 1"});
    ASSERT_TRUE(caster.IsValid());
    pass.init_instanced_static_mesh(LUMINUMBRA_SOURCE_ROOT);
    GBufferPassInput input;
    const auto submit = [&] {
        caster.use();
        caster.setMat4("u_lightSpaceMatrix", glm::mat4(1));
        glEnable(GL_RASTERIZER_DISCARD);
        pass.draw_shadow_casters(caster, {camera.Position, 0, 0, {}, input.static_model_tex});
        glDisable(GL_RASTERIZER_DISCARD);
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
        return pass.shadow_caster_work().submitted_instances;
    };
    const auto view = Panels::view(32);
    ctx.render_view = &view;
    const auto panels = Panels::panels();
    auto snapshot = std::make_shared<StaticDrawSnapshot>();
    snapshot->draws.resize(65536, panels->draws.front());
    for (std::size_t i = 0; i < snapshot->draws.size(); ++i)
        snapshot->draws[i].key.primitive_index = static_cast<std::uint32_t>(i);
    snapshot->draws.back().material = panels->draws.back().material;
    snapshot->equipment_count = 1;
    auto& equipment = snapshot->draws.back();
    equipment.shadow_only = true;
    equipment.world_bounds = {{10, 0, 0}, {12, 1, 1}};
    const auto selected = SelectStaticCasters(*snapshot, camera.Position, {40, 1, 1});
    ASSERT_EQ(selected.size(), 1u);
    EXPECT_EQ(selected.front().material, equipment.material);
    for (const bool distinct : {false, true}) {
        registry.clear();
        for (std::uint32_t i = 0; i < limit + 1; ++i) {
            const auto entity = registry.create();
            registry.emplace<Components::TransformComponent>(entity).position = {1, 0, 0};
            auto& tree = registry.emplace<Components::StaticMeshComponent>(entity);
            tree.meshPath = path;
            tree.materialId = distinct ? i : 0;
        }
        const auto budget = distinct ? GBufferPass::kTreeCasterGroupBudget : limit;
        equipment.cast_shadow = true;
        pass.prepare_shadow_casters(ctx, registry, false, snapshot);
        EXPECT_TRUE(pass.has_authored_casters());
        EXPECT_EQ(pass.shadow_caster_positions().size(), budget - 1);
        EXPECT_EQ(pass.authored_caster_visits(), 1u);
        EXPECT_EQ(submit(), budget);
        equipment.cast_shadow = false;
        pass.prepare_shadow_casters(ctx, registry, false, snapshot);
        EXPECT_FALSE(pass.has_authored_casters());
        EXPECT_EQ(pass.shadow_caster_positions().size(), budget);
        EXPECT_EQ(pass.authored_caster_visits(), 0u);
        EXPECT_EQ(submit(), budget);
    }
    registry.clear();
    equipment.cast_shadow = true;
    pass.prepare_shadow_casters(ctx, registry, false, snapshot);
    EXPECT_EQ(pass.authored_caster_visits(), snapshot->draws.size());
    EXPECT_EQ(submit(), limit);
    pass.destroy_instanced_static_mesh();
}

TEST(RhiMigration, StaticCastersDrawResidentPanelsIntoTheNearCascades) {
    luminumbra_shieldrt::HiddenGlContext context("authored-casters");
    ASSERT_TRUE(context.ready()) << context.error();
    auto snapshot = std::make_shared<StaticDrawSnapshot>(*Panels::panels());
    snapshot->draws.resize(3); // A mirrored opaque, a cutout and a two-sided panel.
    auto swaying = std::make_shared<StaticMesh>(*snapshot->draws[2].mesh);
    swaying->identity += "/wind";
    swaying->wind.assign(swaying->vertices.size(), {255, 128, 255, 64});
    snapshot->draws[2].mesh = swaying;
    const auto groups = SelectStaticCasters(*snapshot, {}, {40, 8, 8});
    ASSERT_EQ(groups.size(), 3u);

    constexpr int resolution = 16, layer_pixels = resolution * resolution;
    RenderResourceRegistry registry;
    ShadowPass shadow;
    shadow.shadow_map().resolution = resolution;
    shadow.init_shader(LUMINUMBRA_SOURCE_ROOT);
    ASSERT_TRUE(shadow.init_shadow_map(registry));
    shadow.set_tree_casters_enabled(true);
    StaticDrawPass authored(LUMINUMBRA_SOURCE_ROOT);
    std::size_t drawn = 0;
    shadow.set_tree_caster_draw([&](Shader& caster, int) {
        for (const auto& group : groups)
            drawn += authored.DrawCasters(caster.handle(), group);
    });
    ShadowPassInput input;
    // The light looks along +Z, at the back faces that casters draw. World X runs right to left.
    input.light_space_matrices.assign(
        ShadowMap::CASCADE_COUNT,
        glm::orthoRH_NO(-4.f, 4.f, -2.f, 2.f, -9.f, 9.f) *
            glm::mat4({-1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, -1, 0}, {0, 0, 0, 1}));
    input.submit_terrain = [](const glm::vec4*) {
        return TerrainSubmitStats{};
    };
    std::vector<float> depth(layer_pixels * ShadowMap::CASCADE_COUNT);
    const auto run = [&] {
        drawn = 0;
        ++input.frame_index;
        shadow.execute_external({}, input);
        glGetTextureImage(RenderProbe::Name(shadow.shadow_map(), shadow.shadow_map().targets.depth),
                          0,
                          GL_DEPTH_COMPONENT,
                          GL_FLOAT,
                          static_cast<GLsizei>(depth.size() * sizeof(float)),
                          depth.data());
        EXPECT_EQ(glGetError(), GL_NO_ERROR);
    };
    const auto casts = [&](int cascade, int column) {
        return depth[static_cast<std::size_t>(cascade * layer_pixels + 8 * resolution + column)] <
               1.0f;
    };
    run();
    EXPECT_EQ(drawn, 0u) << "a caster never uploads a mesh";
    EXPECT_FALSE(casts(0, 4));

    snapshot->equipment_count = snapshot->draws.size();
    authored.PrepareCasters(Panels::view(32), snapshot, {});
    run();
    EXPECT_EQ(drawn, 3u * kTreeCasterCascades);
    EXPECT_TRUE(casts(0, 4)) << "first shadow precedes the first camera pass";
    EXPECT_TRUE(casts(0, 7));
    EXPECT_FALSE(casts(0, 9));

    GBuffer target;
    CreateGBufferTargets(target, registry, 64, 32, true);
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    glViewport(0, 0, 64, 32);
    ASSERT_EQ(authored.Render(Panels::view(32), snapshot, target).draws, 3u);
    glClipControl(GL_LOWER_LEFT, GL_NEGATIVE_ONE_TO_ONE);
    run();
    EXPECT_EQ(drawn, 3u * kTreeCasterCascades);
    for (int cascade = 0; cascade < ShadowMap::CASCADE_COUNT; ++cascade) {
        SCOPED_TRACE(cascade);
        const bool reached = cascade < kTreeCasterCascades;
        EXPECT_EQ(casts(cascade, 12), reached) << "mirrored panel";
        EXPECT_EQ(casts(cascade, 7), reached) << "the solid half of the cutout";
        EXPECT_FALSE(casts(cascade, 9)) << "the clear half of the cutout";
        EXPECT_EQ(casts(cascade, 4), reached) << "two-sided panel";
        EXPECT_FALSE(casts(cascade, 0)) << "open ground";
    }
    // The swaying panel draws last, with the strength of the visible mesh.
    const auto program = shadow.caster_shader()->Id();
    GLint wind = 0;
    GLfloat strength = 0;
    glGetUniformiv(program, glGetUniformLocation(program, "u_hasWind"), &wind);
    glGetUniformfv(program, glGetUniformLocation(program, "u_windStrength"), &strength);
    EXPECT_EQ(wind, 1);
    EXPECT_FLOAT_EQ(strength, StaticWind{}.strength);
    shadow.destroy_shadow_map(registry);
}

TEST(RhiMigration, StaticWindSwaysLikeCanopiesAndReportsItsMotion) {
    luminumbra_shieldrt::HiddenGlContext context("authored-wind");
    ASSERT_TRUE(context.ready()) << context.error();
    const auto view = Panels::view(32);
    auto snapshot = std::make_shared<StaticDrawSnapshot>(*Panels::panels());
    // The right panel sways. The other panels carry no weights and stand still.
    const auto right = snapshot->draws[2].model;
    auto mesh = std::make_shared<StaticMesh>(*snapshot->draws[2].mesh);
    mesh->identity += "/wind";
    mesh->wind.assign(mesh->vertices.size(), {255, 128, 255, 64});
    snapshot->draws[2].mesh = mesh;

    RenderResourceRegistry registry;
    GBuffer target;
    CreateGBufferTargets(target, registry, 64, 32, true);
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    glViewport(0, 0, 64, 32);
    StaticDrawPass::CallerState caller{};
    caller.draw_framebuffer = RenderProbe::Framebuffer(target);
    const auto projection = glm::make_mat4(view.projection().data());
    caller.temporal = StaticTemporalView{projection, projection, {}};
    const auto motion = [&](int column) {
        glBindFramebuffer(GL_FRAMEBUFFER, RenderProbe::Framebuffer(target));
        glDepthMask(GL_TRUE);
        glClearDepth(0);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        StaticDrawPass pass(LUMINUMBRA_SOURCE_ROOT);
        EXPECT_EQ(pass.Render(view, snapshot, target, false, &caller).draws,
                  snapshot->draws.size());
        std::vector<glm::vec2> pixels(64u * 32u);
        glGetTextureImage(RenderProbe::Name(target, target.motion()),
                          0,
                          GL_RG,
                          GL_FLOAT,
                          static_cast<GLsizei>(pixels.size() * sizeof(glm::vec2)),
                          pixels.data());
        return pixels[static_cast<std::size_t>(16 * 64 + column)];
    };
    EXPECT_EQ(motion(48), glm::vec2(0)) << "no wind clock";

    caller.wind = StaticWind{1.0f, 0.4f, 1.0f};
    const TreeWindParams weights{.instance_origin_xz = {right[12], right[14]},
                                 .wind_weights = {1, 128 / 255.0f, 1, 64 / 255.0f},
                                 .wind_strength = 1,
                                 .has_wind = true};
    const auto sway = [&](float time) {
        return EvaluateTreeWindSway({}, weights, time).x;
    };
    const float expected = 32.f * projection[0][0] * (sway(0.4f) - sway(1.0f));
    ASSERT_GT(std::abs(expected), 1e-3f);
    EXPECT_NEAR(motion(48).x, expected, 1e-3f);
    EXPECT_EQ(motion(16), glm::vec2(0));

    mesh->wind.pop_back();
    mesh->identity += "/short";
    EXPECT_THROW(motion(48), std::exception);
    DestroyGBufferTargets(target, registry);
}
} // namespace
